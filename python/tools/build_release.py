#!/usr/bin/env python3
"""Build and package firmware release artifacts."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import pathlib
import re
import shutil
import subprocess
import zipfile
import zlib


PROJECT_DIR = pathlib.Path(__file__).resolve().parents[2]
DEFAULT_ENVIRONMENTS = (
    "xiao-esp32s3-plus-sdmmc4",
    "xiao-esp32s3-plus-spisd",
    "waveshare-esp32s3-touch-lcd-1-54",
    "waveshare-esp32s3-geek",
)
MANIFEST_FILENAME = "aircannect-release.json"
RELEASE_NOTES_FILENAME = "RELEASE_NOTES.md"
MANIFEST_SCHEMA = 1
READ_CHUNK_BYTES = 256 * 1024


def git_output(*args: str) -> str:
    return subprocess.check_output(
        ["git", *args], cwd=PROJECT_DIR, text=True
    ).strip()


def source_identity() -> tuple[str, str, int]:
    version = git_output("describe", "--tags", "--always", "--dirty")
    commit = git_output("rev-parse", "HEAD")
    commit_epoch = int(git_output("show", "-s", "--format=%ct", "HEAD"))
    return version, commit, commit_epoch


def filename_component(value: str) -> str:
    sanitized = re.sub(r"[^A-Za-z0-9._-]+", "-", value).strip("-.")
    return sanitized or "unknown"


def manifest_version(source_version: str) -> str:
    release_pattern = (
        r"v\d+\.\d+\.\d+"
        r"(?:-[0-9A-Za-z.-]+)?"
        r"(?:\+[0-9A-Za-z.-]+)?"
    )
    if re.fullmatch(release_pattern, source_version):
        return source_version[1:]
    return source_version


def sha256_file(path: pathlib.Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as source:
        while chunk := source.read(READ_CHUNK_BYTES):
            digest.update(chunk)
    return digest.hexdigest()


def compress_zlib(source_path: pathlib.Path,
                  destination_path: pathlib.Path) -> None:
    compressor = zlib.compressobj(level=6)
    with source_path.open("rb") as source, destination_path.open("wb") as destination:
        while chunk := source.read(READ_CHUNK_BYTES):
            destination.write(compressor.compress(chunk))
        destination.write(compressor.flush())


def validate_esp32_image(path: pathlib.Path) -> None:
    if not path.is_file() or path.stat().st_size == 0:
        raise RuntimeError(f"firmware image is missing or empty: {path}")
    with path.open("rb") as source:
        if source.read(1) != b"\xe9":
            raise RuntimeError(f"not an esp32 image: {path}")


def build_firmware(
    pio: str, environment_name: str,
    source_date_epoch: int, version: str,
) -> tuple[pathlib.Path, pathlib.Path]:
    build_env = os.environ.copy()
    build_env["AIRCANNECT_VERSION"] = version
    build_env["SOURCE_DATE_EPOCH"] = str(source_date_epoch)

    subprocess.run(
        [pio, "run", "-e", environment_name, "-t", "initialbin"],
        cwd=PROJECT_DIR,
        env=build_env,
        check=True,
    )

    build_dir = PROJECT_DIR / ".pio" / "build" / environment_name
    firmware_path = build_dir / "firmware.bin"
    initial_path = build_dir / "firmware.factory.bin"

    validate_esp32_image(firmware_path)
    validate_esp32_image(initial_path)
    if initial_path.stat().st_size <= firmware_path.stat().st_size:
        raise RuntimeError(
            f"initial image does not contain the complete flash layout: {initial_path}"
        )

    return firmware_path, initial_path


def artifact_record(path: pathlib.Path) -> dict[str, object]:
    return {
        "file": path.name,
        "size": path.stat().st_size,
        "sha256": sha256_file(path),
    }


def package_firmware(
    firmware_path: pathlib.Path,
    initial_image_path: pathlib.Path,
    output_dir: pathlib.Path,
    environment_name: str,
    version: str,
) -> tuple[dict[str, object], list[dict[str, object]]]:
    stem = "-".join((
        "aircannect",
        filename_component(version),
        filename_component(environment_name),
    ))
    compressed_path = output_dir / f"{stem}.bin.zlib"
    initial_path = output_dir / f"{stem}-initial.zip"

    compress_zlib(firmware_path, compressed_path)
    with zipfile.ZipFile(
        initial_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6
    ) as archive:
        archive.write(initial_image_path, arcname=f"{stem}-initial.bin")

    raw = artifact_record(firmware_path)
    compressed = artifact_record(compressed_path)
    initial = artifact_record(initial_path)

    target = {
        "zlib": {
            "url": compressed["file"],
            "size": compressed["size"],
            "sha256": compressed["sha256"],
            "decoded_size": raw["size"],
            "decoded_sha256": raw["sha256"],
        },
    }
    return target, [compressed, initial]


def write_checksums(output_dir: pathlib.Path, artifacts: list[dict[str, object]]) -> None:
    checksum_lines = [
        f"{artifact['sha256']}  {artifact['file']}" for artifact in artifacts
    ]
    (output_dir / "SHA256SUMS").write_text(
        "\n".join(checksum_lines) + "\n", encoding="utf-8"
    )


def write_release_manifest(
    output_dir: pathlib.Path, version: str,
    targets: dict[str, dict[str, object]],
    migrate_url: list[str] | None = None,
    source_commit: str | None = None,
) -> pathlib.Path:
    manifest = {
        "schema": MANIFEST_SCHEMA,
        "product": "aircannect",
        "version": manifest_version(version),
        "release_notes_url": RELEASE_NOTES_FILENAME,
        "targets": targets,
    }
    if source_commit:
        manifest["source_commit"] = source_commit

    if migrate_url:
        old, new = migrate_url
        manifest["migrate_url"] = {"from": old, "to": new}

    manifest_path = output_dir / MANIFEST_FILENAME
    manifest_path.write_text(
        json.dumps(manifest, indent=2) + "\n", encoding="utf-8"
    )
    return manifest_path


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--env",
        action="append",
        dest="environments",
        metavar="NAME",
        help="PlatformIO environment to build; repeat to select multiple targets",
    )
    parser.add_argument("--dev-version", help="development version embedded in firmware and its OTA manifest")
    parser.add_argument("--pio", default="pio",
                        help="PlatformIO executable")
    parser.add_argument("--output", type=pathlib.Path,
                        default=PROJECT_DIR / "dist",
                        help="artifact output directory")
    parser.add_argument("--migrate-url", nargs="+", metavar="URL",
                        help="TO or FROM TO; omitted FROM matches any source")
    args = parser.parse_args()
    if args.migrate_url:
        if len(args.migrate_url) == 1:
            args.migrate_url.insert(0, "*")
        elif len(args.migrate_url) != 2:
            parser.error("--migrate-url expects TO or FROM TO")
    elif new := os.getenv("OTA_MIGRATE_TO"):
        args.migrate_url = [os.getenv("OTA_MIGRATE_FROM") or "*", new]

    return args


def main() -> None:
    args = parse_args()
    output_dir = args.output.resolve()
    version, commit, source_date_epoch = source_identity()
    if args.dev_version:
        if not re.fullmatch(r"v[0-9]+\.[0-9]+\.[0-9]+-dev\.[0-9]+", args.dev_version):
            raise ValueError(f"invalid development version: {args.dev_version}")
        version = args.dev_version

    environments = args.environments or DEFAULT_ENVIRONMENTS

    if output_dir.exists():
        shutil.rmtree(output_dir)
    output_dir.mkdir(parents=True)

    artifacts = []
    targets = {}
    for environment_name in environments:
        firmware_path, initial_image_path = build_firmware(
            args.pio, environment_name, source_date_epoch, version
        )
        target, target_artifacts = package_firmware(
            firmware_path,
            initial_image_path,
            output_dir,
            environment_name,
            version,
        )
        targets[environment_name] = target
        artifacts.extend(target_artifacts)

    write_checksums(output_dir, artifacts)
    write_release_manifest(output_dir, version, targets, args.migrate_url,
                           source_commit=commit if args.dev_version else None)

    print(
        f"packaged {version} ({commit[:12]}) for "
        f"{', '.join(environments)} in {output_dir}"
    )


if __name__ == "__main__":
    main()
