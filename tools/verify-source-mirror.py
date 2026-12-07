#!/usr/bin/env python3
"""Strictly read-only verifier for a synced source mirror ([G-P3-ReadOnlyVerify]).

Never writes, unlinks, chmods, or mutates any file in --mirror, --source, or
--manifest. Rejects divergent copies, unexpected CRLF bytes in LF-normalized
text files, wrong SHA-256 digests, and missing/extra files.
"""

from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import sys


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def is_probably_text(data: bytes) -> bool:
    return b"\x00" not in data


def walk_mirror(mirror: Path) -> set[str]:
    found: set[str] = set()
    for path in sorted(mirror.rglob("*")):
        if not path.is_file():
            continue
        rel = path.relative_to(mirror).as_posix()
        if rel == ".git" or rel.startswith(".git/"):
            continue
        found.add(rel)
    return found


def verify_mirror(
    mirror: Path,
    *,
    manifest_path: Path | None = None,
    source: Path | None = None,
    reject_crlf: bool = True,
) -> tuple[bool, list[str]]:
    mirror = mirror.resolve()
    errors: list[str] = []

    if manifest_path is None and source is None:
        return False, ["either --manifest or --source must be provided"]

    manifest_entries: dict[str, dict[str, object]] | None = None
    if manifest_path is not None:
        raw_manifest = manifest_path.read_bytes()
        data = json.loads(raw_manifest.decode("utf-8"))
        if data.get("schema") != 1 or not isinstance(data.get("files"), dict):
            return False, ["invalid mirror manifest schema"]
        manifest_entries = data["files"]

    actual_files = walk_mirror(mirror)

    if manifest_entries is not None:
        expected_files = set(manifest_entries.keys())
    else:
        assert source is not None
        expected_files = walk_mirror(source.resolve())

    missing = sorted(expected_files - actual_files)
    extra = sorted(actual_files - expected_files)
    for rel in missing:
        errors.append(f"missing file in mirror: {rel}")
    for rel in extra:
        errors.append(f"unexpected extra file in mirror: {rel}")

    for rel in sorted(expected_files & actual_files):
        mirror_bytes = (mirror / rel).read_bytes()
        mirror_digest = sha256_bytes(mirror_bytes)

        if manifest_entries is not None:
            entry = manifest_entries[rel]
            expected_digest = entry.get("sha256")
            expected_size = entry.get("bytes")
            is_text = bool(entry.get("text", is_probably_text(mirror_bytes)))
            if reject_crlf and is_text and b"\r\n" in mirror_bytes:
                errors.append(f"unexpected CRLF in mirror file: {rel}")
            if mirror_digest != expected_digest or len(mirror_bytes) != expected_size:
                errors.append(
                    f"sha256/size mismatch for {rel}: mirror={mirror_digest} ({len(mirror_bytes)}B) "
                    f"expected={expected_digest} ({expected_size}B)"
                )

        if source is not None:
            src_bytes = (source.resolve() / rel).read_bytes()
            is_text = is_probably_text(src_bytes)
            expected_bytes = (
                src_bytes.replace(b"\r\n", b"\n") if (reject_crlf and is_text) else src_bytes
            )
            if reject_crlf and is_text and b"\r\n" in mirror_bytes:
                errors.append(f"unexpected CRLF in mirror file: {rel}")
            if mirror_bytes != expected_bytes:
                errors.append(
                    f"divergent copy for {rel}: mirror={mirror_digest} "
                    f"expected={sha256_bytes(expected_bytes)}"
                )

    return len(errors) == 0, errors


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mirror", type=Path, required=True)
    parser.add_argument("--manifest", type=Path, default=None)
    parser.add_argument("--source", type=Path, default=None)
    parser.add_argument("--allow-crlf", action="store_true")
    args = parser.parse_args()

    ok, errors = verify_mirror(
        args.mirror,
        manifest_path=args.manifest,
        source=args.source,
        reject_crlf=not args.allow_crlf,
    )
    print(json.dumps({"ok": ok, "errorCount": len(errors), "errors": errors}, sort_keys=True))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
