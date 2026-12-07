#!/usr/bin/env python3
"""Shared policy helpers for `sync-source-mirror.py` and `verify-source-mirror.py`.

Provides one canonical definition for:
- Prefix normalization and matching.
- Case-insensitive Git administrative entry recognition (`.git`, `.GiT`, etc.)
  across case-sensitive and case-insensitive filesystems.
- Symlink/junction-safe tree inspection (`followlinks=False`).
- Shared git-mode and directory-mode source enumeration so sync and verification
  always agree on the selected source file set.
"""

from __future__ import annotations

import os
from pathlib import Path, PurePosixPath
import subprocess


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


def find_git_metadata(root: Path) -> Path | None:
    """Return the first `.git` (any case; file, directory, or link) under root."""
    if not root.exists():
        return None
    for dirpath, dirnames, filenames in os.walk(root, topdown=True, followlinks=False):
        current = Path(dirpath)
        for name in sorted(dirnames):
            if is_git_metadata_name(name):
                return current / name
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
    for dirpath, dirnames, _filenames in os.walk(root, topdown=True, followlinks=False):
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
    for dirpath, dirnames, filenames in os.walk(source, topdown=True, followlinks=False):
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
