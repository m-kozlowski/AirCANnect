"""Compile the pinned FatFs core; keep the SDK disk I/O and VFS adapters."""
from pathlib import Path
import shutil

from library_patches import apply_patches, patch_files


def configure(env):
    definitions = dict(item for item in env["CPPDEFINES"] if isinstance(item, (tuple, list)))
    if not any(str(definitions.get(name)) == "1" for name in
               ("AC_STORAGE_SDMMC_ENABLED", "AC_STORAGE_SPI_SD_ENABLED")):
        return
    project = Path(env["PROJECT_DIR"])
    generated = Path(env.subst("$BUILD_DIR")) / "generated/fatfs"
    generated.mkdir(parents=True, exist_ok=True)
    # Build from a private generated copy, never modify the installed SDK.
    # The original libfatfs.a still supplies diskio/VFS; its ff.c.o is not
    # extracted because this object supplies the complete FatFs core.
    import tempfile
    with tempfile.TemporaryDirectory(dir=generated.parent) as temporary:
        staging = Path(temporary)
        original = project / "third_party/fatfs/ff.c"
        shutil.copyfile(original, staging / "ff.c")
        apply_patches(staging, patch_files(project / "patches/fatfs"))
        content = (staging / "ff.c").read_bytes()
    output = generated / "ff.c"
    if not output.exists() or output.read_bytes() != content:
        output.write_bytes(content)
    core_env = env.Clone()
    core_env.AppendUnique(CPPPATH=[str(project / "include")])
    core = core_env.BuildLibrary(env.subst("$BUILD_DIR/fatfs-core"), str(generated))
    env.Prepend(LIBS=core)


if "Import" in globals():
    from SCons.Script import COMMAND_LINE_TARGETS
    Import("env")
    if "nobuild" not in COMMAND_LINE_TARGETS:
        configure(env)
