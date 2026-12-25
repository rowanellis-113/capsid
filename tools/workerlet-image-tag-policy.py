#!/usr/bin/env python3
"""Fail-closed tag and provenance policy for ghcr.io/rowanellis-113/workerlet."""

import argparse
import json
import re
import sys

RELEASE_TAG_RE = re.compile(r"^v[0-9]+\.[0-9]+\.[0-9]+([-.][A-Za-z0-9.]+)?$")
STABLE_RELEASE_RE = re.compile(r"^v[0-9]+\.[0-9]+\.[0-9]+$")
VALID_TAG_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]{0,127}$")
SHA40_RE = re.compile(r"^[0-9a-fA-F]{40}$")


def _parse_bool(value, default=False):
    if value is None or value == "":
        return default
    if isinstance(value, bool):
        return value
    lowered = str(value).strip().lower()
    if lowered in ("true", "1", "yes"):
        return True
    if lowered in ("false", "0", "no"):
        return False
    raise ValueError(f"invalid boolean value: {value!r}")


def resolve_image_metadata(
    *,
    event_name,
    ref_name,
    checkout_sha,
    input_release_tag="",
    input_tag="",
    input_publish="",
    tag_commit="",
):
    if not SHA40_RE.match(checkout_sha or ""):
        raise ValueError(f"invalid checkout SHA: {checkout_sha!r}")

    if input_release_tag:
        tag = input_release_tag.strip()
        if not RELEASE_TAG_RE.match(tag):
            raise ValueError(f"invalid release_tag: {tag!r}")
        should_publish = _parse_bool(input_publish, default=True)
    elif event_name == "workflow_dispatch":
        if input_tag and input_tag.strip():
            tag = input_tag.strip()
        elif ref_name == "main":
            tag = "main"
        else:
            tag = ref_name.replace("/", "-")
        should_publish = _parse_bool(input_publish, default=True)
    else:
        tag = "main" if ref_name == "main" else ref_name.replace("/", "-")
        should_publish = True

    tag_lower = tag.lower()
    if tag_lower == "latest" or tag_lower.startswith("latest-"):
        raise ValueError(
            f"reserved tag {tag!r} cannot be published directly; "
            "latest is updated exclusively by the serialized publish-latest job"
        )
    if not VALID_TAG_RE.match(tag):
        raise ValueError(f"invalid Docker image tag: {tag!r}")

    is_any_release = bool(RELEASE_TAG_RE.match(tag))
    is_stable_release = bool(STABLE_RELEASE_RE.match(tag))

    if is_any_release:
        if not SHA40_RE.match(tag_commit or ""):
            raise ValueError(
                f"release tag {tag!r} must resolve to a 40-character Git commit SHA "
                f"(got {tag_commit!r})"
            )
        if tag_commit.lower() != checkout_sha.lower():
            raise ValueError(
                f"release tag {tag!r} points to commit {tag_commit}, which does not match "
                f"build checkout SHA {checkout_sha}; refusing to publish mismatched provenance"
            )

    return {
        "image_tag": tag,
        "should_publish": should_publish,
        "is_release_tag": is_stable_release,
    }


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--event-name", required=True)
    parser.add_argument("--ref-name", required=True)
    parser.add_argument("--checkout-sha", required=True)
    parser.add_argument("--input-release-tag", default="")
    parser.add_argument("--input-tag", default="")
    parser.add_argument("--input-publish", default="")
    parser.add_argument("--tag-commit", default="")
    args = parser.parse_args(argv)

    result = resolve_image_metadata(
        event_name=args.event_name,
        ref_name=args.ref_name,
        checkout_sha=args.checkout_sha,
        input_release_tag=args.input_release_tag,
        input_tag=args.input_tag,
        input_publish=args.input_publish,
        tag_commit=args.tag_commit,
    )
    print(json.dumps(result, sort_keys=True))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except ValueError as exc:
        print(f"workerlet-image-tag-policy error: {exc}", file=sys.stderr)
        sys.exit(1)
