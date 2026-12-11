#!/usr/bin/env python3
"""Strictly read-only verifier for a synced source mirror ([G-P3-ReadOnlyVerify]).

Never writes, unlinks, chmods, emits bytecode caches, or mutates any file in
--mirror, --source, or --manifest. Rejects absent/non-directory roots,
symlink/junction mirror roots, unexpected Git administrative metadata or any
symlink/junction inside --mirror, divergent copies, stale manifests missing
newly added source files, unexpected CRLF bytes in LF-normalized text files,
wrong SHA-256 digests, and missing/extra files.
"""

from __future__ import annotations

import sys

# Never write `tools/__pycache__/*.pyc` into --source or --mirror when invoked
# via the default CLI without `-B`.
sys.dont_write_bytecode = True

import argparse
import hashlib
import json
from pathlib import Path
import subprocess

_TOOLS_DIR = str(Path(__file__).resolve().parent)
if _TOOLS_DIR not in sys.path:
    sys.path.insert(0, _TOOLS_DIR)

from source_mirror_common import (
    find_git_admin_ancestry,
    is_link_or_junction,
    is_probably_text,
    list_directory_files,
    list_git_tracked_files,
    normalize_prefixes,
    walk_mirror_inventory,
)


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def list_source_selection(source: Path, mode: str, prefixes: list[str]) -> set[str]:
    if mode == "git":
        return set(list_git_tracked_files(source, prefixes))
    return set(list_directory_files(source, prefixes))


def verify_mirror(
    mirror: Path,
    *,
    manifest_path: Path | None = None,
    source: Path | None = None,
    reject_crlf: bool = True,
    use_git: bool = False,
    prefixes: list[str] | None = None,
) -> tuple[bool, list[str]]:
    errors: list[str] = []

    if manifest_path is None and source is None:
        return False, ["either --manifest or --source must be provided"]

    # Validate the mirror root before resolving aliases so a root symlink or
    # Windows junction is rejected consistently with `sync-source-mirror.py`.
    if is_link_or_junction(mirror):
        return False, [f"mirror root must not be a symlink or junction: {mirror}"]

    if not mirror.exists() or not mirror.is_dir():
        return False, [f"mirror directory does not exist or is not a directory: {mirror}"]

    resolved_mirror = mirror.resolve()

    admin_anc = find_git_admin_ancestry(mirror) or find_git_admin_ancestry(resolved_mirror)
    if admin_anc is not None:
        return False, [f"mirror root lies inside a Git administrative directory: {admin_anc}"]

    resolved_source: Path | None = None
    if source is not None:
        if not source.exists() or not source.is_dir():
            return False, [f"source directory does not exist or is not a directory: {source}"]
        resolved_source = source.resolve()

    manifest_entries: dict[str, dict[str, object]] | None = None
    selection_mode = "git" if use_git else "directory"
    selection_prefixes = normalize_prefixes(prefixes)

    if manifest_path is not None:
        if not manifest_path.exists() or not manifest_path.is_file():
            return False, [f"manifest does not exist or is not a file: {manifest_path}"]
        try:
            raw_manifest = manifest_path.read_bytes()
            data = json.loads(raw_manifest.decode("utf-8"))
        except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
            return False, [f"cannot read mirror manifest: {exc}"]
        if data.get("schema") != 1 or not isinstance(data.get("files"), dict):
            return False, ["invalid mirror manifest schema"]
        manifest_entries = data["files"]
        raw_selection = data.get("selection")
        if raw_selection is not None:
            if (
                not isinstance(raw_selection, dict)
                or raw_selection.get("mode") not in {"git", "directory"}
                or not isinstance(raw_selection.get("prefixes"), list)
                or not all(isinstance(p, str) for p in raw_selection["prefixes"])
            ):
                return False, ["invalid mirror manifest selection metadata"]
            selection_mode = raw_selection["mode"]
            selection_prefixes = normalize_prefixes(raw_selection["prefixes"])
        elif not use_git:
            selection_mode = "directory"

    try:
        (
            actual_mirror_files,
            mirror_git_entries,
            mirror_link_entries,
            mirror_non_regular_entries,
        ) = walk_mirror_inventory(resolved_mirror)
    except OSError as exc:
        return False, [
            f"failed to enumerate mirror tree ({exc.filename or resolved_mirror}): {exc}"
        ]

    for rel_meta in mirror_git_entries:
        errors.append(f"unexpected Git metadata in mirror: {rel_meta}")
    for rel_link in mirror_link_entries:
        errors.append(f"unexpected symlink/junction in mirror: {rel_link}")
    for rel_other in mirror_non_regular_entries:
        errors.append(f"unexpected non-regular entry in mirror: {rel_other}")

    source_files: set[str] | None = None
    if resolved_source is not None:
        try:
            source_files = list_source_selection(
                resolved_source, selection_mode, selection_prefixes
            )
        except (OSError, subprocess.CalledProcessError) as exc:
            detail = getattr(exc, "filename", None) or resolved_source
            return False, [f"failed to enumerate source tree ({selection_mode}, {detail}): {exc}"]

    if manifest_entries is not None:
        manifest_files = set(manifest_entries.keys())
        if source_files is not None:
            for rel in sorted(source_files - manifest_files):
                errors.append(f"source file missing from manifest: {rel}")
            for rel in sorted(manifest_files - source_files):
                errors.append(f"manifest entry missing from source: {rel}")
        expected_mirror_files = manifest_files
    else:
        assert source_files is not None
        expected_mirror_files = source_files

    for rel in sorted(expected_mirror_files - actual_mirror_files):
        errors.append(f"missing file in mirror: {rel}")
    for rel in sorted(actual_mirror_files - expected_mirror_files):
        errors.append(f"unexpected extra file in mirror: {rel}")

    files_to_compare = sorted(expected_mirror_files & actual_mirror_files)
    for rel in files_to_compare:
        try:
            mirror_bytes = (resolved_mirror / rel).read_bytes()
        except OSError as exc:
            errors.append(f"failed to read mirror file {rel}: {exc}")
            continue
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

        if resolved_source is not None and source_files is not None and rel in source_files:
            try:
                src_bytes = (resolved_source / rel).read_bytes()
            except OSError as exc:
                errors.append(f"failed to read source file {rel}: {exc}")
                continue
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
    parser.add_argument(
        "--git",
        action="store_true",
        help="Enumerate --source via git ls-files when no manifest is given",
    )
    parser.add_argument("--prefix", action="append", default=None)
    parser.add_argument("--allow-crlf", action="store_true")
    args = parser.parse_args()

    ok, errors = verify_mirror(
        args.mirror,
        manifest_path=args.manifest,
        source=args.source,
        reject_crlf=not args.allow_crlf,
        use_git=args.git,
        prefixes=args.prefix,
    )
    print(json.dumps({"ok": ok, "errorCount": len(errors), "errors": errors}, sort_keys=True))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
