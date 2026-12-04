"""Build the SD driver and Arduino FAT file fixes from private sources."""

from pathlib import Path

from library_patches import build_patched_source


def build_source(env, node):
    env.AppendUnique(CPPPATH=[env["PROJECT_INCLUDE_DIR"]])
    name = Path(node.srcnode().get_abspath()).name
    return build_patched_source(env, node, {"sd_diskio.cpp": "sd-spi", "vfs_api.cpp": "arduino-fs"}[name])


if "Import" in globals():
    Import("env")
    env.AddBuildMiddleware(build_source, "*/libraries/SD/src/sd_diskio.cpp")
    env.AddBuildMiddleware(build_source, "*/libraries/FS/src/vfs_api.cpp")
