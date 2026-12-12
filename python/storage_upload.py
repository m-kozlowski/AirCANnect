#!/usr/bin/env python3
"""Upload files through AirCANnect's bounded storage upload API."""

from __future__ import annotations

import argparse
import base64
import hashlib
import http.client
import json
import pathlib
import socket
import sys
import time
from dataclasses import dataclass
from typing import Any
from urllib.parse import urlencode, urlparse


DEFAULT_USER = "admin"
DEFAULT_PASSWORD = "aircannect"
CONNECTION_RETRY_SECONDS = 1.0


@dataclass(frozen=True)
class Target:
    host: str
    port: int
    base_path: str


class UploadError(RuntimeError):
    def __init__(self, message: str, status: int = 0) -> None:
        super().__init__(message)
        self.status = status


def parse_target(text: str) -> Target:
    if "://" not in text:
        text = "http://" + text
    parsed = urlparse(text)
    if parsed.scheme != "http" or not parsed.hostname:
        raise UploadError("target must be an http:// host or URL")
    return Target(parsed.hostname, parsed.port or 80, parsed.path.rstrip("/"))


def auth_header(user: str | None, password: str | None) -> str | None:
    if user is None:
        return None
    value = base64.b64encode(f"{user}:{password or ''}".encode()).decode()
    return "Basic " + value


def api_path(target: Target, path: str, query: dict[str, Any] | None = None) -> str:
    result = target.base_path + path
    if query:
        result += "?" + urlencode(query)
    return result


def request(
    target: Target,
    method: str,
    path: str,
    *,
    auth: str | None,
    timeout: float,
    query: dict[str, Any] | None = None,
    body: bytes | None = None,
    content_type: str | None = None,
) -> tuple[int, dict[str, Any]]:
    headers = {"Accept": "application/json"}
    if auth:
        headers["Authorization"] = auth
    if content_type:
        headers["Content-Type"] = content_type

    connection = http.client.HTTPConnection(
        target.host, target.port, timeout=timeout
    )
    try:
        connection.request(
            method, api_path(target, path, query), body=body, headers=headers
        )
        response = connection.getresponse()
        raw = response.read()
    finally:
        connection.close()

    try:
        data = json.loads(raw.decode("utf-8") if raw else "{}")
    except json.JSONDecodeError:
        data = {"error": raw.decode("utf-8", errors="replace")}
    return response.status, data


def require_success(status: int, data: dict[str, Any]) -> dict[str, Any]:
    if status < 400:
        return data
    reason = data.get("error") or data.get("raw") or f"HTTP {status}"
    raise UploadError(str(reason), status)


def format_bytes(value: int) -> str:
    units = ("B", "KiB", "MiB", "GiB")
    amount = float(value)
    for unit in units:
        if amount < 1024 or unit == units[-1]:
            return f"{amount:.1f} {unit}" if unit != "B" else f"{value} B"
        amount /= 1024
    return f"{value} B"


def file_sha256(path: pathlib.Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as source:
        while block := source.read(1024 * 1024):
            digest.update(block)
    return digest.hexdigest()


def get_status(
    target: Target,
    upload_id: int,
    *,
    auth: str | None,
    timeout: float,
) -> dict[str, Any]:
    status, data = request(
        target,
        "GET",
        "/api/storage/upload/status",
        query={"id": upload_id},
        auth=auth,
        timeout=timeout,
    )
    return require_success(status, data)


def recover_status(
    target: Target,
    upload_id: int,
    *,
    auth: str | None,
    timeout: float,
) -> dict[str, Any]:
    while True:
        try:
            return get_status(
                target, upload_id, auth=auth, timeout=timeout
            )
        except (OSError, http.client.HTTPException, socket.timeout) as error:
            print(f"\rconnection unavailable: {error}; waiting", end="", flush=True)
            time.sleep(CONNECTION_RETRY_SECONDS)


def status_retry_seconds(status: dict[str, Any]) -> float:
    try:
        requested = float(status.get("retry_ms") or 0) / 1000.0
    except (TypeError, ValueError):
        requested = 0
    if requested <= 0:
        return 0.5
    return min(5.0, max(0.1, requested))


def wait_until_writable(
    target: Target,
    upload_id: int,
    minimum_offset: int,
    *,
    auth: str | None,
    timeout: float,
    initial_status: dict[str, Any] | None = None,
) -> dict[str, Any]:
    current = initial_status
    while True:
        if current is None:
            current = recover_status(
                target, upload_id, auth=auth, timeout=timeout
            )

        state = current.get("state")
        committed = int(current.get("committed_bytes") or 0)
        if state in ("error", "cancelled"):
            raise UploadError(str(current.get("error") or state))
        if state == "done" or (state == "ready" and committed >= minimum_offset):
            return current

        time.sleep(status_retry_seconds(current))
        current = None


def start_upload(
    target: Target,
    path: pathlib.Path,
    directory: str,
    *,
    replace: bool,
    verify: bool,
    auth: str | None,
    timeout: float,
) -> dict[str, Any]:
    payload = {
        "directory": directory,
        "filename": path.name,
        "total_size": path.stat().st_size,
        "conflict": "replace" if replace else "fail",
    }
    if verify:
        print("hashing: " + path.name)
        payload["sha256"] = file_sha256(path)

    status, data = request(
        target,
        "POST",
        "/api/storage/upload/start",
        auth=auth,
        timeout=timeout,
        body=json.dumps(payload, separators=(",", ":")).encode(),
        content_type="application/json",
    )
    return require_success(status, data)


def cancel_upload(
    target: Target,
    upload_id: int,
    *,
    auth: str | None,
    timeout: float,
) -> None:
    try:
        request(
            target,
            "POST",
            "/api/storage/upload/cancel",
            query={"id": upload_id},
            auth=auth,
            timeout=timeout,
        )
    except (OSError, http.client.HTTPException, socket.timeout):
        pass


def upload_file(
    target: Target,
    path: pathlib.Path,
    directory: str,
    *,
    replace: bool,
    verify: bool,
    auth: str | None,
    timeout: float,
) -> None:
    if not path.is_file():
        raise UploadError(f"not a file: {path}")

    session = start_upload(
        target,
        path,
        directory,
        replace=replace,
        verify=verify,
        auth=auth,
        timeout=timeout,
    )
    upload_id = int(session.get("id") or 0)
    token = str(session.get("token") or "")
    chunk_size = int(session.get("chunk_size") or 0)
    if upload_id <= 0 or not token or chunk_size <= 0:
        raise UploadError("target returned an invalid upload session")

    try:
        current = wait_until_writable(
            target,
            upload_id,
            0,
            auth=auth,
            timeout=timeout,
            initial_status=session,
        )
        committed = int(current.get("committed_bytes") or 0)
        total = path.stat().st_size

        with path.open("rb") as source:
            while current.get("state") != "done":
                source.seek(committed)
                block = source.read(min(chunk_size, total - committed))
                if not block:
                    raise UploadError("target did not finish after the final byte")

                accepted = False
                accepted_status = None
                try:
                    status, data = request(
                        target,
                        "POST",
                        "/api/storage/upload/chunk",
                        query={
                            "id": upload_id,
                            "offset": committed,
                            "token": token,
                        },
                        auth=auth,
                        timeout=timeout,
                        body=block,
                        content_type="application/octet-stream",
                    )
                    if status >= 400:
                        reason = str(data.get("error") or f"HTTP {status}")
                        if status != 409 or reason not in (
                            "paused",
                            "chunk_pending",
                        ):
                            raise UploadError(reason, status)
                    else:
                        accepted = True
                        accepted_status = data
                except (OSError, http.client.HTTPException, socket.timeout):
                    pass

                current = wait_until_writable(
                    target,
                    upload_id,
                    committed + len(block) if accepted else committed,
                    auth=auth,
                    timeout=timeout,
                    initial_status=accepted_status,
                )
                committed = int(current.get("committed_bytes") or committed)
                print(
                    f"\r{path.name}: {format_bytes(committed)} / "
                    f"{format_bytes(total)}",
                    end="",
                    flush=True,
                )

        print("\nwritten: " + directory.rstrip("/") + "/" + path.name)
    except BaseException:
        cancel_upload(
            target, upload_id, auth=auth, timeout=timeout
        )
        raise


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("target", help="AirCANnect host or http:// URL")
    parser.add_argument("files", nargs="+", type=pathlib.Path)
    parser.add_argument(
        "-d", "--directory", default="/", help="destination directory"
    )
    parser.add_argument(
        "--replace", action="store_true", help="replace existing files"
    )
    parser.add_argument(
        "--no-verify",
        action="store_true",
        help="do not send an expected SHA-256",
    )
    parser.add_argument("--user", default=DEFAULT_USER)
    parser.add_argument("--password", default=DEFAULT_PASSWORD)
    parser.add_argument("--timeout", type=float, default=30.0)
    return parser.parse_args()


def main() -> None:
    args = parse_args()
    try:
        target = parse_target(args.target)
        auth = auth_header(args.user, args.password)
        print(f"target: http://{target.host}:{target.port}{target.base_path}")
        print("destination: " + args.directory)

        for path in args.files:
            upload_file(
                target,
                path,
                args.directory,
                replace=args.replace,
                verify=not args.no_verify,
                auth=auth,
                timeout=args.timeout,
            )
    except KeyboardInterrupt:
        print("\ninterrupted", file=sys.stderr)
        raise SystemExit(130)
    except UploadError as error:
        print(f"error: {error}", file=sys.stderr)
        raise SystemExit(1)


if __name__ == "__main__":
    main()
