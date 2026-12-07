#!/usr/bin/env python3
"""Shared policy helpers for `sync-source-mirror.py` and `verify-source-mirror.py`.

Provides one canonical definition for:
- Prefix normalization and matching.
- Case-insensitive Git administrative entry recognition (`.git`, `.GiT`, etc.)
  and Git administrative directory ancestry detection across filesystems.
- Symlink/junction-safe tree inspection (`followlinks=False`).
- Shared git-mode and directory-mode source enumeration so sync and verification
  always agree on the selected source file set.
- Dedicated mirror inventory inspection that flags any unexpected Git metadata,
  symlink/junction (directory or file), or non-regular entry.
"""

from __future__ import annotations

import sys

sys.dont_write_bytecode = True

import os
from pathlib import Path, PurePosixPath
import subprocess


def _raise_walk_error(exc: OSError) -> None:
    raise exc


def is_probably_text(data: bytes) -> bool:
    return b"\x00" not in data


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


def is_git_metadata_name(name: str) -> bool:
    """Recognize Git administrative entries consistently across filesystems.

    Uses case-insensitive matching (`.git`, `.GiT`, `.GIT`) everywhere so
    case-insensitive volumes (Windows NTFS/FAT, macOS APFS) and POSIX volumes
    enforce the exact same safeguard. On Windows, trailing dots/spaces stripped
    by the Win32 path layer are also normalized.
    """
    normalized = name.rstrip(". ") if os.name == "nt" else name
    return normalized.casefold() == ".git"


def has_git_metadata_component(rel: Path | PurePosixPath | str) -> bool:
    parts = PurePosixPath(str(rel).replace("\\", "/")).parts
    return any(is_git_metadata_name(part) for part in parts)


def is_link_or_junction(path: Path) -> bool:
    if path.is_symlink():
        return True
    is_junction = getattr(path, "is_junction", None)
    if callable(is_junction):
        try:
            return bool(is_junction())
        except OSError:
            return False
    return False


def is_git_admin_directory(directory: Path) -> bool:
    """Return True if `directory` itself is a Git administrative directory.

    Detects `.git` / `.GiT` directories, detached/bare GIT_DIR layouts
    (`HEAD` + `objects/` + `refs/`), and linked worktree admin directories
    (`HEAD` + `commondir`).
    """
    if is_git_metadata_name(directory.name):
        return True
    if not directory.exists() or not directory.is_dir():
        return False
    head = directory / "HEAD"
    if not head.is_file():
        return False
    if (directory / "objects").is_dir() and (directory / "refs").is_dir():
        return True
    return (directory / "commondir").is_file()


def find_git_admin_ancestry(path: Path) -> Path | None:
    """Return the nearest Git administrative directory at or above `path`.

    Checks every path component from `path` upward (even when `path` does not
    yet exist), catching admin roots (e.g. `repo/.git`, bare `repo.git`) and
    any descendant inside them (e.g. `repo/.git/objects` or `repo/.git/new`).
    """
    for candidate in (path, *path.parents):
        if is_git_metadata_name(candidate.name) or is_git_admin_directory(candidate):
            return candidate
    return None


def find_git_metadata(root: Path) -> Path | None:
    """Return the first `.git` entry or Git administrative directory under root."""
    if not root.exists():
        return None
    if is_git_admin_directory(root):
        return root
    for dirpath, dirnames, filenames in os.walk(
        root, topdown=True, followlinks=False, onerror=_raise_walk_error
    ):
        current = Path(dirpath)
        for name in sorted(dirnames):
            candidate = current / name
            if is_git_metadata_name(name):
                return candidate
            if not is_link_or_junction(candidate) and is_git_admin_directory(candidate):
                return candidate
        for name in sorted(filenames):
            if is_git_metadata_name(name):
                return current / name
        # Never descend into directory symlinks or Windows junctions.
        dirnames[:] = [d for d in sorted(dirnames) if not is_link_or_junction(current / d)]
    return None


def find_directory_link(root: Path) -> Path | None:
    """Return the first directory symlink or Windows junction under root."""
    if not root.exists():
        return None
    for dirpath, dirnames, _filenames in os.walk(
        root, topdown=True, followlinks=False, onerror=_raise_walk_error
    ):
        current = Path(dirpath)
        kept: list[str] = []
        for name in sorted(dirnames):
            candidate = current / name
            if is_link_or_junction(candidate):
                return candidate
            kept.append(name)
        dirnames[:] = kept
    return None


def list_directory_files(source: Path, prefixes: list[str] | None = None) -> list[str]:
    """Enumerate ordinary files under source, excluding Git metadata at any depth."""
    norm_prefixes = normalize_prefixes(prefixes)
    files: list[str] = []
    for dirpath, dirnames, filenames in os.walk(
        source, topdown=True, followlinks=False, onerror=_raise_walk_error
    ):
        current = Path(dirpath)
        dirnames[:] = [
            d
            for d in sorted(dirnames)
            if not is_git_metadata_name(d) and not is_link_or_junction(current / d)
        ]
        for name in sorted(filenames):
            if is_git_metadata_name(name):
                continue
            path = current / name
            if is_link_or_junction(path) or not path.is_file():
                continue
            rel = path.relative_to(source).as_posix()
            if matches_prefixes(rel, norm_prefixes):
                files.append(rel)
    files.sort()
    return files


def walk_mirror_inventory(mirror: Path) -> tuple[set[str], list[str], list[str], list[str]]:
    """Inspect a mirror tree read-only without following symlinks or junctions.

    Returns `(regular_files, git_entries, link_entries, non_regular_entries)`.
    Unlike `list_directory_files`, this explicitly records every symlink/junction
    (directory or file), Git metadata or bare-repository directory, and
    non-regular file that `sync-source-mirror.py` would never produce.
    """
    regular_files: set[str] = set()
    git_entries: list[str] = []
    link_entries: list[str] = []
    non_regular_entries: list[str] = []

    for dirpath, dirnames, filenames in os.walk(
        mirror, topdown=True, followlinks=False, onerror=_raise_walk_error
    ):
        current = Path(dirpath)
        kept_dirs: list[str] = []
        for name in sorted(dirnames):
            candidate = current / name
            rel = candidate.relative_to(mirror).as_posix()
            if is_git_metadata_name(name):
                git_entries.append(rel)
                continue
            if is_link_or_junction(candidate):
                link_entries.append(rel)
                continue
            if is_git_admin_directory(candidate):
                git_entries.append(rel)
                continue
            kept_dirs.append(name)
        dirnames[:] = kept_dirs

        for name in sorted(filenames):
            candidate = current / name
            rel = candidate.relative_to(mirror).as_posix()
            if is_git_metadata_name(name):
                git_entries.append(rel)
                continue
            if is_link_or_junction(candidate):
                link_entries.append(rel)
                continue
            if not candidate.is_file():
                non_regular_entries.append(rel)
                continue
            regular_files.add(rel)

    return regular_files, git_entries, link_entries, non_regular_entries


def list_git_tracked_files(source: Path, prefixes: list[str] | None = None) -> list[str]:
    norm_prefixes = normalize_prefixes(prefixes)
    cmd = ["git", "-C", str(source), "ls-files", "-z"]
    if norm_prefixes:
        cmd.extend(["--", *norm_prefixes])
    raw = subprocess.check_output(cmd)
    files: list[str] = []
    for name in sorted(n for n in raw.decode("utf-8").split("\0") if n):
        if has_git_metadata_component(name):
            continue
        if not matches_prefixes(name, norm_prefixes):
            continue
        candidate = source / name
        if candidate.is_dir():
            # Skip git submodule directory entries (gitlink 160000).
            continue
        files.append(name)
    return files
