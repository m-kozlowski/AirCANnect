"""Carry the live development OTA feed into a new Pages deployment."""

import argparse
import hashlib
import json
from pathlib import Path
import re
from time import time_ns
from urllib.error import HTTPError
from urllib.request import Request, urlopen

from build_release import MANIFEST_FILENAME, MANIFEST_SCHEMA, RELEASE_NOTES_FILENAME


def restore_dev_feed(base: str, dest: Path) -> None:
    base = base.rstrip("/") + "/"
    fresh = f"?deployment={time_ns()}"
    try:
        with urlopen(base + MANIFEST_FILENAME + fresh, timeout=60) as response:
            manifest_bytes = response.read()
    except HTTPError as error:
        if error.code != 404:
            raise

        # Every published dev build includes release notes alongside its manifest.
        notes = Request(base + RELEASE_NOTES_FILENAME + fresh, method="HEAD")
        try:
            with urlopen(notes, timeout=60):
                pass
        except HTTPError as notes_error:
            if notes_error.code != 404:
                raise
            print("No development feed to carry into this deployment")
            return

        raise ValueError("published development feed is missing its manifest") from error


    manifest = json.loads(manifest_bytes)
    if (manifest["schema"] != MANIFEST_SCHEMA or manifest["product"] != "aircannect"
            or not manifest["targets"] or not re.fullmatch(r"[a-f0-9]{40}", manifest["source_commit"])
            or manifest["release_notes_url"] != RELEASE_NOTES_FILENAME):
        raise ValueError("invalid published development feed")

    dest.mkdir(parents=True, exist_ok=False)
    for target in manifest["targets"].values():
        image = target["zlib"]
        name = image["url"]
        if not re.fullmatch(r"aircannect-[A-Za-z0-9._-]+\.bin\.zlib", name):
            raise ValueError(f"invalid development firmware filename: {name!r}")

        with urlopen(base + name, timeout=60) as response:
            data = response.read()
        if len(data) != image["size"] or hashlib.sha256(data).hexdigest() != image["sha256"]:
            raise ValueError(f"published firmware does not match manifest: {name}")
        (dest / name).write_bytes(data)

    with urlopen(base + RELEASE_NOTES_FILENAME + fresh, timeout=60) as response:
        (dest / RELEASE_NOTES_FILENAME).write_bytes(response.read())
    (dest / MANIFEST_FILENAME).write_bytes(manifest_bytes)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("base", help="URL of the published development feed directory")
    parser.add_argument("dest", type=Path, help="new directory in the staged site")
    args = parser.parse_args()
    restore_dev_feed(args.base, args.dest)
