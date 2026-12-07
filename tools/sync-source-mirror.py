#!/usr/bin/env python3
"""Synchronize a clean source tree to a mirror directory and emit a SHA-256 manifest.

This is the explicit mutating sync tool paired with the strictly read-only
`tools/verify-source-mirror.py` verifier ([G-P3-ReadOnlyVerify]).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys


def normalize_prefixes(prefixes: list[str] | None) -> list[str]:
    if not prefixes:
        return []
    result: list[str] = []
    for raw in prefixes:
        cleaned = raw.replace("\\", "/").strip("/")
        if cleaned:
            result.append(cleaned)
    return sorted(set(result))


def matches_prefixes(rel: str, prefixes: list[str]) -> bool:
    if not prefixes:
        return True
    return any(rel == prefix or rel.startswith(prefix + "/") for prefix in prefixes)


def list_tracked_files(source: Path, prefixes: list[str]) -> list[str]:
    cmd = ["git", "-C", str(source), "ls-files", "-z"]
    if prefixes:
        cmd.extend(["--", *prefixes])
    raw = subprocess.check_output(cmd)
    files: list[str] = []
    for name in sorted(n for n in raw.decode("utf-8").split("\0") if n):
        if matches_prefixes(name, prefixes):
            files.append(name)
    return files


def list_directory_files(source: Path, prefixes: list[str]) -> list[str]:
    files: list[str] = []
    for path in sorted(source.rglob("*")):
        if not path.is_file():
            continue
        rel_path = path.relative_to(source)
        if ".git" in rel_path.parts:
            continue
        rel = rel_path.as_posix()
        if matches_prefixes(rel, prefixes):
            files.append(rel)
    return files


def find_git_metadata(root: Path) -> Path | None:
    if not root.exists():
        return None
    top_git = root / ".git"
    if top_git.exists() or top_git.is_symlink():
        return top_git
    for dirpath, dirnames, filenames in os.walk(root, followlinks=False):
        if ".git" in dirnames or ".git" in filenames:
            return Path(dirpath) / ".git"
    return None


def is_probably_text(data: bytes) -> bool:
    return b"\x00" not in data


def validate_sync_roots(source: Path, dest: Path) -> tuple[Path, Path]:
    if not source.exists() or not source.is_dir():
        raise ValueError(f"source directory does not exist or is not a directory: {source}")
    if dest.exists() and not dest.is_dir():
        raise ValueError(f"destination exists and is not a directory: {dest}")

    resolved_source = source.resolve()
    resolved_dest = dest.resolve()

    if (
        resolved_source == resolved_dest
        or resolved_dest.is_relative_to(resolved_source)
        or resolved_source.is_relative_to(resolved_dest)
    ):
        raise ValueError(
            "source and dest must be strictly disjoint directories (no identical or nested roots)"
        )

    git_meta = find_git_metadata(resolved_dest)
    if git_meta is not None:
        raise ValueError(
            f"refusing to sync into destination containing Git metadata (.git): {git_meta}"
        )

    return resolved_source, resolved_dest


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
    resolved_source, resolved_dest = validate_sync_roots(source, dest)
    norm_prefixes = normalize_prefixes(prefixes)

    if manifest_path is not None:
        resolved_manifest = manifest_path.resolve()
        if resolved_manifest.is_relative_to(resolved_source) or resolved_manifest.is_relative_to(
            resolved_dest
        ):
            raise ValueError("manifest path must lie outside both source and dest directories")

    files = (
        list_tracked_files(resolved_source, norm_prefixes)
        if use_git
        else list_directory_files(resolved_source, norm_prefixes)
    )
    resolved_dest.mkdir(parents=True, exist_ok=True)
    expected = set(files)
    entries: dict[str, dict[str, object]] = {}

    for rel in files:
        src_file = resolved_source / rel
        if src_file.is_dir():
            # Skip git submodule directory entries (gitlink 160000).
            expected.discard(rel)
            continue
        raw = src_file.read_bytes()
        text = is_probably_text(raw)
        out_bytes = raw.replace(b"\r\n", b"\n") if (normalize_lf and text) else raw
        dst_file = resolved_dest / rel
        dst_file.parent.mkdir(parents=True, exist_ok=True)
        dst_file.write_bytes(out_bytes)
        entries[rel] = {
            "bytes": len(out_bytes),
            "sha256": hashlib.sha256(out_bytes).hexdigest(),
            "text": text,
        }

    if clean_extra:
        for existing in sorted(resolved_dest.rglob("*"), reverse=True):
            rel_path = existing.relative_to(resolved_dest)
            if ".git" in rel_path.parts:
                continue
            rel = rel_path.as_posix()
            if existing.is_file() or existing.is_symlink():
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
        "selection": {
            "mode": "git" if use_git else "directory",
            "prefixes": norm_prefixes,
        },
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

    try:
        result = sync_mirror(
            args.source,
            args.dest,
            use_git=not args.no_git,
            prefixes=args.prefix,
            normalize_lf=not args.no_normalize_lf,
            clean_extra=args.clean_extra,
            manifest_path=args.manifest,
        )
    except (ValueError, subprocess.CalledProcessError) as exc:
        print(json.dumps({"status": "error", "error": str(exc)}, sort_keys=True), file=sys.stderr)
        return 1

    print(json.dumps({"status": "synced", "fileCount": result["fileCount"]}, sort_keys=True))
    return 0


if __name__ == "__main__":
    sys.exit(main())
