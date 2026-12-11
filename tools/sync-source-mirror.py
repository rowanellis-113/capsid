#!/usr/bin/env python3
"""Synchronize a clean source tree to a mirror directory and emit a SHA-256 manifest.

This is the explicit mutating sync tool paired with the strictly read-only
`tools/verify-source-mirror.py` verifier ([G-P3-ReadOnlyVerify]).
"""

from __future__ import annotations

import sys

# Never write `tools/__pycache__/*.pyc` into a source checkout or mirror when
# invoked via the default CLI without `-B`.
sys.dont_write_bytecode = True

import argparse
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import subprocess

_TOOLS_DIR = str(Path(__file__).resolve().parent)
if _TOOLS_DIR not in sys.path:
    sys.path.insert(0, _TOOLS_DIR)

from source_mirror_common import (
    find_directory_link,
    find_git_admin_ancestry,
    find_git_metadata,
    has_git_metadata_component,
    is_git_metadata_name,
    is_link_or_junction,
    is_probably_text,
    list_directory_files,
    list_git_tracked_files,
    normalize_prefixes,
)


def validate_sync_roots(source: Path, dest: Path) -> tuple[Path, Path]:
    if not source.exists() or not source.is_dir():
        raise ValueError(f"source directory does not exist or is not a directory: {source}")
    if is_link_or_junction(dest):
        raise ValueError(f"refusing to sync into symlink/junction destination: {dest}")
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

    admin_anc = find_git_admin_ancestry(dest) or find_git_admin_ancestry(resolved_dest)
    if admin_anc is not None:
        raise ValueError(
            f"refusing to sync into Git administrative directory or descendant: {admin_anc}"
        )

    git_meta = find_git_metadata(resolved_dest)
    if git_meta is not None:
        raise ValueError(
            f"refusing to sync into destination containing Git metadata (.git): {git_meta}"
        )

    dir_link = find_directory_link(resolved_dest)
    if dir_link is not None:
        raise ValueError(
            f"refusing to sync into destination containing directory symlink/junction: {dir_link}"
        )

    return resolved_source, resolved_dest


def validate_write_target(resolved_dest: Path, rel: str) -> Path:
    """Validate that writing `resolved_dest / rel` cannot escape or traverse links."""
    rel_posix = PurePosixPath(rel)
    if rel_posix.is_absolute() or ".." in rel_posix.parts or has_git_metadata_component(rel_posix):
        raise ValueError(f"refusing unsafe mirror relative path: {rel}")

    cursor = resolved_dest
    for part in rel_posix.parts[:-1]:
        cursor = cursor / part
        if is_link_or_junction(cursor):
            raise ValueError(f"refusing to traverse symlink/junction ancestor in dest: {cursor}")
        if cursor.exists() and not cursor.is_dir():
            raise ValueError(f"destination ancestor is not a directory: {cursor}")

    dst_file = cursor / rel_posix.parts[-1]
    if is_link_or_junction(dst_file):
        raise ValueError(f"refusing to overwrite symlink/junction target in dest: {dst_file}")
    if dst_file.exists() and dst_file.is_dir():
        raise ValueError(f"destination file target is an existing directory: {dst_file}")
    if cursor.exists() and not cursor.resolve().is_relative_to(resolved_dest):
        raise ValueError(f"destination parent escapes mirror root: {cursor}")
    return dst_file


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
        list_git_tracked_files(resolved_source, norm_prefixes)
        if use_git
        else list_directory_files(resolved_source, norm_prefixes)
    )

    # Preflight every write target before the first mutation so any invalid path
    # or symlink/junction in an existing destination leaves all files untouched.
    for rel in files:
        validate_write_target(resolved_dest, rel)

    resolved_dest.mkdir(parents=True, exist_ok=True)
    expected = set(files)
    entries: dict[str, dict[str, object]] = {}

    for rel in files:
        src_file = resolved_source / rel
        if src_file.is_dir():
            expected.discard(rel)
            continue
        dst_file = validate_write_target(resolved_dest, rel)
        raw = src_file.read_bytes()
        text = is_probably_text(raw)
        out_bytes = raw.replace(b"\r\n", b"\n") if (normalize_lf and text) else raw
        dst_file.parent.mkdir(parents=True, exist_ok=True)
        if not dst_file.parent.resolve().is_relative_to(resolved_dest):
            raise ValueError(f"destination parent escapes mirror root: {dst_file.parent}")
        dst_file.write_bytes(out_bytes)
        entries[rel] = {
            "bytes": len(out_bytes),
            "sha256": hashlib.sha256(out_bytes).hexdigest(),
            "text": text,
        }

    if clean_extra:

        def _raise_clean_error(exc: OSError) -> None:
            raise exc

        for dirpath, dirnames, filenames in os.walk(
            resolved_dest, topdown=False, followlinks=False, onerror=_raise_clean_error
        ):
            current = Path(dirpath)
            rel_dir = current.relative_to(resolved_dest)
            if has_git_metadata_component(rel_dir):
                continue
            for name in sorted(filenames):
                if is_git_metadata_name(name):
                    continue
                candidate = current / name
                rel = candidate.relative_to(resolved_dest).as_posix()
                if rel not in expected:
                    candidate.unlink()
            for name in sorted(dirnames):
                if is_git_metadata_name(name):
                    continue
                candidate = current / name
                if is_link_or_junction(candidate):
                    continue
                try:
                    candidate.rmdir()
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
    except (OSError, ValueError, subprocess.CalledProcessError) as exc:
        print(json.dumps({"status": "error", "error": str(exc)}, sort_keys=True), file=sys.stderr)
        return 1

    print(json.dumps({"status": "synced", "fileCount": result["fileCount"]}, sort_keys=True))
    return 0


if __name__ == "__main__":
    sys.exit(main())
