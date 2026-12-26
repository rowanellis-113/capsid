#!/usr/bin/env python3
"""Determine whether a workerlet benchmark container tag should also update :latest.

Rules:
  - Prerelease tags (e.g. v0.5.0-rc.1) never update :latest.
  - Historical stable tags older than the highest known published stable tag
    never regress :latest back to an older version.
  - Only a stable tag >= every known published stable tag updates :latest.
"""

import argparse
import json
from pathlib import Path
import re
import sys


STABLE_SEMVER_RE = re.compile(r"^v(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)$")
TAG_RE = re.compile(r"^v(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)(?:[-.][A-Za-z0-9.]+)?$")


def parse_stable_semver(tag):
    match = STABLE_SEMVER_RE.fullmatch(tag.strip())
    if match is None:
        return None
    return tuple(int(part) for part in match.groups())


def should_update_latest(tag, published_stable_tags, *, require_published_stable=False):
    if not TAG_RE.fullmatch(tag.strip()):
        raise ValueError(f"invalid release tag: {tag}")
    target = parse_stable_semver(tag)
    if target is None:
        return False
    parsed_known = []
    for candidate in published_stable_tags:
        parsed = parse_stable_semver(candidate)
        if parsed is not None:
            parsed_known.append(parsed)
    if require_published_stable and target not in parsed_known:
        return False
    if not parsed_known:
        return True
    return target >= max(parsed_known)


def _iter_release_items(payload):
    if isinstance(payload, list):
        for item in payload:
            if isinstance(item, list):
                yield from _iter_release_items(item)
            elif isinstance(item, dict):
                yield item


def load_published_stable_tags(*, releases_json=None, release_status_path=None):
    tags = []
    if releases_json is not None:
        payload = json.loads(Path(releases_json).read_text(encoding="utf-8"))
        for item in _iter_release_items(payload):
            if item.get("draft") or item.get("prerelease"):
                continue
            name = item.get("tag_name")
            if isinstance(name, str) and parse_stable_semver(name) is not None:
                tags.append(name)
    if release_status_path is not None and Path(release_status_path).is_file():
        status = json.loads(Path(release_status_path).read_text(encoding="utf-8"))
        stable = status.get("stable")
        if isinstance(stable, dict):
            name = stable.get("tag")
            if isinstance(name, str) and parse_stable_semver(name) is not None:
                tags.append(name)
    return tags


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tag", required=True, help="Release tag being packaged (e.g. v0.5.0)")
    parser.add_argument(
        "--releases-json",
        type=Path,
        default=None,
        help="Optional GitHub Releases API JSON list file",
    )
    parser.add_argument(
        "--release-status",
        type=Path,
        default=None,
        help="Optional docs/data/release-status.json fallback floor",
    )
    parser.add_argument(
        "--require-published-stable",
        action="store_true",
        help="Require --tag itself to be a published non-draft, non-prerelease release",
    )
    args = parser.parse_args(argv)
    known = load_published_stable_tags(
        releases_json=args.releases_json,
        release_status_path=args.release_status,
    )
    update = should_update_latest(
        args.tag,
        known,
        require_published_stable=args.require_published_stable,
    )
    print("true" if update else "false")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (ValueError, OSError, json.JSONDecodeError) as exc:
        print(f"bench-image-tag-policy failed: {exc}", file=sys.stderr)
        sys.exit(1)
