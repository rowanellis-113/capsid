#!/usr/bin/env python3
"""Synchronize a clean source tree to a mirror directory and emit a SHA-256 manifest.

This is the explicit mutating sync tool paired with the strictly read-only
`tools/verify-source-mirror.py` verifier ([G-P3-ReadOnlyVerify]).
"""

from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys


def list_tracked_files(source: Path, prefixes: list[str] | None) -> list[str]:
    cmd = ["git", "-C", str(source), "ls-files", "-z"]
    if prefixes:
        cmd.extend(["--", *prefixes])
    raw = subprocess.check_output(cmd)
    return sorted(name for name in raw.decode("utf-8").split("\0") if name)


def list_directory_files(source: Path) -> list[str]:
    files: list[str] = []
    for path in sorted(source.rglob("*")):
        if not path.is_file():
            continue
        rel = path.relative_to(source).as_posix()
        if rel == ".git" or rel.startswith(".git/"):
            continue
        files.append(rel)
    return files


def is_probably_text(data: bytes) -> bool:
    return b"\x00" not in data


def sync_mirror(
    source: Path,
    dest: Path,
    *,
    use_git: bool,
    prefixes: list[str] | None,
    normalize_lf: bool,
    clean_extra: bool,
    manifest_path: Path | None,
) -> dict[str, object]:
    source = source.resolve()
    dest = dest.resolve()
    if source == dest:
        raise ValueError("source and dest must be distinct directories")
    files = list_tracked_files(source, prefixes) if use_git else list_directory_files(source)
    dest.mkdir(parents=True, exist_ok=True)
    expected = set(files)
    entries: dict[str, dict[str, object]] = {}

    for rel in files:
        src_file = source / rel
        if src_file.is_dir():
            # Skip git submodule directory entries (gitlink 160000).
            expected.discard(rel)
            continue
        raw = src_file.read_bytes()
        text = is_probably_text(raw)
        out_bytes = raw.replace(b"\r\n", b"\n") if (normalize_lf and text) else raw
        dst_file = dest / rel
        dst_file.parent.mkdir(parents=True, exist_ok=True)
        dst_file.write_bytes(out_bytes)
        entries[rel] = {
            "bytes": len(out_bytes),
            "sha256": hashlib.sha256(out_bytes).hexdigest(),
            "text": text,
        }

    if clean_extra:
        for existing in sorted(dest.rglob("*"), reverse=True):
            if existing.is_file() or existing.is_symlink():
                rel = existing.relative_to(dest).as_posix()
                if rel not in expected:
                    existing.unlink()
            elif existing.is_dir():
                try:
                    existing.rmdir()
                except OSError:
                    pass

    manifest: dict[str, object] = {
        "schema": 1,
        "normalizeLf": normalize_lf,
        "fileCount": len(entries),
        "files": entries,
    }
    if manifest_path is not None:
        manifest_path.parent.mkdir(parents=True, exist_ok=True)
        manifest_path.write_text(
            json.dumps(manifest, indent=2, sort_keys=True) + "\n",
            encoding="utf-8",
            newline="\n",
        )
    return manifest


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, required=True)
    parser.add_argument("--dest", type=Path, required=True)
    parser.add_argument("--manifest", type=Path, default=None)
    parser.add_argument(
        "--no-git", action="store_true", help="Walk --source instead of git ls-files"
    )
    parser.add_argument("--prefix", action="append", default=None)
    parser.add_argument("--no-normalize-lf", action="store_true")
    parser.add_argument("--clean-extra", action="store_true")
    args = parser.parse_args()

    result = sync_mirror(
        args.source,
        args.dest,
        use_git=not args.no_git,
        prefixes=args.prefix,
        normalize_lf=not args.no_normalize_lf,
        clean_extra=args.clean_extra,
        manifest_path=args.manifest,
    )
    print(json.dumps({"status": "synced", "fileCount": result["fileCount"]}, sort_keys=True))
    return 0


if __name__ == "__main__":
    sys.exit(main())
