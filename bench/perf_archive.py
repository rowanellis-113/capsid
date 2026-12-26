#!/usr/bin/env python3
"""Restore complete sealed performance archives from Release-hosted, hashed transports.

Compression is only transport: callers must still run the ordinary lane/point
validators. No measured metadata, raw bytes, checksums or budgets are repaired.
The destination is new and retained on failure for inspection.
"""

import argparse
import gzip
import hashlib
import json
import os
from pathlib import Path
import re
import tarfile
import tempfile
import time
import urllib.error
import urllib.request

from perf_evidence import EvidenceError, SHA256, is_link, need, object_pairs, relative_name, sha256

MAX_BUNDLES = 60
MAX_FILES = 40000
MAX_MEMBER_BYTES = 256 * 1024 * 1024
MAX_TOTAL_BYTES = 16 * 1024 * 1024 * 1024
MAX_TRANSPORT_BYTES = 512 * 1024 * 1024

RELEASE_URL_PREFIX = "https://github.com/rowanellis-113/workerlet/releases/download/"
RELEASE_TAG_RE = re.compile(r"^(?:v[0-9]+\.[0-9]+\.[0-9]+(?:-[A-Za-z0-9.]+)?|perf-archives)$")
ASSET_NAME_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9_.-]*\.tar\.gz$")


def positive(value, label, maximum):
    need(type(value) is int and 0 < value <= maximum, f"{label}: invalid bound")
    return value


def load_index(repo):
    repo = Path(repo).resolve()
    path = repo / "perf-site/archive-index.json"
    need(
        path.is_file()
        and not is_link(path)
        and path.resolve().is_relative_to(repo)
        and not is_link(path.parent)
        and path.stat().st_size <= 1024 * 1024,
        "missing or oversized packed performance index",
    )
    index = json.loads(path.read_text(encoding="utf-8"), object_pairs_hook=object_pairs)
    need(
        isinstance(index, dict)
        and index.get("schema") == 2
        and index.get("contract")
        in ("workerlet-perf-packed-archives-v2", "capsid-perf-packed-archives-v2"),
        "unsupported packed performance contract",
    )
    bundles = index.get("bundles")
    need(
        isinstance(bundles, list) and 0 < len(bundles) <= MAX_BUNDLES,
        "invalid packed performance bundle list",
    )
    prefixes, assets_seen, urls_seen = set(), set(), set()
    total_files = total_bytes = 0
    for bundle in bundles:
        need(isinstance(bundle, dict), "invalid packed bundle")
        prefix = bundle.get("prefix")
        relative_name(prefix)
        need(
            prefix.startswith("bench/results/") and prefix not in prefixes,
            "duplicate or non-performance archive prefix",
        )
        prefixes.add(prefix)
        need(bundle.get("lane") in ("cold-start", "qps", "density"), "unknown packed lane")
        release = bundle.get("release")
        need(
            isinstance(release, str) and bool(RELEASE_TAG_RE.fullmatch(release)),
            "invalid packed release tag",
        )
        asset = bundle.get("asset")
        need(
            isinstance(asset, str)
            and bool(ASSET_NAME_RE.fullmatch(asset))
            and asset not in assets_seen,
            "duplicate or invalid transport asset name",
        )
        assets_seen.add(asset)
        expected_url = f"{RELEASE_URL_PREFIX}{release}/{asset}"
        url = bundle.get("url")
        need(
            isinstance(url, str) and url == expected_url and url not in urls_seen,
            "invalid or duplicate release transport URL",
        )
        urls_seen.add(url)
        total_files += positive(bundle.get("files"), "packed file count", MAX_FILES)
        total_bytes += positive(
            bundle.get("uncompressedBytes"), "uncompressed bytes", MAX_TOTAL_BYTES
        )
        positive(bundle.get("bytes"), "compressed bytes", MAX_TRANSPORT_BYTES)
        need(SHA256.fullmatch(str(bundle.get("sha256", ""))), "invalid compressed digest")
    need(
        total_files <= MAX_FILES and total_bytes <= MAX_TOTAL_BYTES,
        "packed archive aggregate exceeds bound",
    )
    return index


def _verify_file(path, expected_bytes, expected_sha256):
    need(
        path.is_file() and not is_link(path) and path.stat().st_size == expected_bytes,
        "missing or changed transport archive",
    )
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        while data := stream.read(1024 * 1024):
            digest.update(data)
    need(digest.hexdigest() == expected_sha256, "transport archive digest mismatch")


def _fetch_release_asset(bundle, target_path, attempts=3):
    target_path.parent.mkdir(parents=True, exist_ok=True)
    headers = {"User-Agent": "workerlet-perf-archive/2"}
    token = os.environ.get("GH_TOKEN") or os.environ.get("GITHUB_TOKEN")
    if token:
        headers["Authorization"] = f"Bearer {token}"
    last_exc = None
    for attempt in range(1, attempts + 1):
        req = urllib.request.Request(bundle["url"], headers=headers)
        fd, tmp_name = tempfile.mkstemp(prefix=".download-", dir=target_path.parent)
        tmp_path = Path(tmp_name)
        try:
            with os.fdopen(fd, "wb") as output:
                try:
                    with urllib.request.urlopen(req, timeout=120) as response:
                        digest, written = hashlib.sha256(), 0
                        while chunk := response.read(1024 * 1024):
                            written += len(chunk)
                            need(written <= bundle["bytes"], "downloaded transport exceeds bound")
                            digest.update(chunk)
                            output.write(chunk)
                except (urllib.error.URLError, TimeoutError, OSError) as exc:
                    last_exc = exc
                    tmp_path.unlink(missing_ok=True)
                    if attempt < attempts:
                        time.sleep(attempt * 2)
                        continue
                    raise EvidenceError(f"failed to fetch {bundle['url']}: {exc}") from exc
            need(
                written == bundle["bytes"] and digest.hexdigest() == bundle["sha256"],
                "downloaded transport digest mismatch",
            )
            os.replace(tmp_path, target_path)
            return
        except Exception:
            tmp_path.unlink(missing_ok=True)
            raise
    raise EvidenceError(f"failed to fetch {bundle['url']}: {last_exc}")


def _resolve_transport(bundle, joined_root, archive_dir=None, cache_dir=None):
    if archive_dir is not None:
        base = Path(archive_dir).resolve()
        source = base / bundle["asset"]
        need(
            source.is_file()
            and not is_link(source)
            and source.resolve().is_relative_to(base)
            and not any(
                is_link(parent) for parent in source.parents if parent.is_relative_to(base)
            ),
            "missing or unsafe local transport archive",
        )
        _verify_file(source, bundle["bytes"], bundle["sha256"])
        return source

    effective_cache = cache_dir
    if effective_cache is None:
        env_cache = (
            os.environ.get("WORKERLET_PERF_ARCHIVE_CACHE_DIR", "").strip()
            or os.environ.get("CAPSID_PERF_ARCHIVE_CACHE_DIR", "").strip()
        )
        if env_cache:
            effective_cache = Path(env_cache)
    if effective_cache is not None:
        cache_root = Path(effective_cache).resolve()
        cache_root.mkdir(parents=True, exist_ok=True)
        cached = cache_root / f"{bundle['sha256']}-{bundle['asset']}"
        if cached.is_file() and not is_link(cached):
            _verify_file(cached, bundle["bytes"], bundle["sha256"])
            return cached
        _fetch_release_asset(bundle, cached)
        _verify_file(cached, bundle["bytes"], bundle["sha256"])
        return cached

    dest = joined_root / bundle["asset"]
    _fetch_release_asset(bundle, dest)
    _verify_file(dest, bundle["bytes"], bundle["sha256"])
    return dest


def materialize(repo, destination, required_prefixes=None, cache_dir=None, archive_dir=None):
    """Restore regular files to a new owned root; never execute/extract links."""
    repo, destination = Path(repo).resolve(), Path(destination).absolute()
    index = load_index(repo)
    prefixes = {b["prefix"] for b in index["bundles"]}
    if required_prefixes is not None:
        need(prefixes == set(required_prefixes), "packed archives do not match verified points")
    need(not destination.exists() and not is_link(destination), "archive destination must be new")
    destination.mkdir(parents=True)
    joined_root = destination / ".transport"
    joined_root.mkdir()
    inventory, reports, portable_inventory = {}, [], set()
    for bundle in index["bundles"]:
        joined = _resolve_transport(
            bundle, joined_root, archive_dir=archive_dir, cache_dir=cache_dir
        )
        names, portable_names, total = set(), set(), 0
        try:
            with joined.open("rb") as raw, gzip.GzipFile(fileobj=raw, mode="rb") as decoded:
                # Bound padding/headers and trailing decompression, not just files.
                maximum = bundle["uncompressedBytes"] + bundle["files"] * 4096 + 1024 * 1024

                class BoundedStream:
                    size = 0

                    def read(self, count):
                        need(count >= 0, "unbounded archive read")
                        data = decoded.read(min(count, maximum - self.size + 1))
                        self.size += len(data)
                        need(self.size <= maximum, "decompressed transport exceeds bound")
                        return data

                bounded = BoundedStream()

                class BoundedTarInfo(tarfile.TarInfo):
                    # CPython's processing extension point runs before PAX
                    # payload allocation. Some patched 3.12 builds bypass the
                    # public frombuf method internally; do not hook only that.
                    pending_pax = False
                    headers = 0

                    def _proc_member(self, archive):
                        cls = type(self)
                        cls.headers += 1
                        need(cls.headers <= bundle["files"] * 2, "too many packed headers")
                        if self.type == tarfile.XHDTYPE:
                            need(
                                not cls.pending_pax and 0 <= self.size <= 8192,
                                "oversized or repeated packed metadata header",
                            )
                            cls.pending_pax = True
                        else:
                            need(
                                self.type in (tarfile.REGTYPE, tarfile.AREGTYPE),
                                "non-regular packed member",
                            )
                            need(0 <= self.size <= MAX_MEMBER_BYTES, "packed member too large")
                            cls.pending_pax = False
                        return super()._proc_member(archive)

                with tarfile.open(fileobj=bounded, mode="r|", tarinfo=BoundedTarInfo) as archive:
                    for member in archive:
                        name = member.name
                        relative_name(name)
                        need(
                            name.startswith(bundle["prefix"] + "/"),
                            "member outside declared archive",
                        )
                        need(member.isfile() and not member.issparse(), "non-regular packed member")
                        need(
                            name not in names
                            and name.casefold() not in portable_names
                            and name.casefold() not in portable_inventory,
                            "duplicate or case-aliased packed member",
                        )
                        need(0 <= member.size <= MAX_MEMBER_BYTES, "packed member too large")
                        names.add(name)
                        portable_names.add(name.casefold())
                        portable_inventory.add(name.casefold())
                        total += member.size
                        need(
                            len(names) <= bundle["files"] and total <= bundle["uncompressedBytes"],
                            "packed archive exceeds declared bounds",
                        )
                        target = destination / name
                        target.parent.mkdir(parents=True, exist_ok=True)
                        need(
                            target.resolve().is_relative_to(destination.resolve())
                            and not any(
                                is_link(parent)
                                for parent in target.parents
                                if parent.is_relative_to(destination)
                            ),
                            "unsafe archive destination",
                        )
                        stream = archive.extractfile(member)
                        need(stream is not None, "missing packed member content")
                        digest, written = hashlib.sha256(), 0
                        with stream, target.open("xb") as output:
                            while data := stream.read(1024 * 1024):
                                written += len(data)
                                need(written <= member.size, "packed member size mismatch")
                                digest.update(data)
                                output.write(data)
                        need(
                            written == member.size and sha256(target) == digest.hexdigest(),
                            "restored member bytes changed",
                        )
                        inventory[name] = digest.hexdigest()
                # Consume the gzip trailer and verify its CRC too.
                while tail := bounded.read(1024 * 1024):
                    need(not any(tail), "unexpected non-padding archive trailer")
        except (tarfile.TarError, gzip.BadGzipFile, EOFError) as exc:
            raise EvidenceError("invalid packed archive stream") from exc
        need(
            len(names) == bundle["files"] and total == bundle["uncompressedBytes"],
            "packed archive omitted declared files or bytes",
        )
        reports.append({"prefix": bundle["prefix"], "files": len(names), "bytes": total})
    return {"root": str(destination), "files": inventory, "bundles": reports, "index": index}


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--repo", type=Path, default=Path(__file__).resolve().parent.parent)
    ap.add_argument("--output", type=Path, required=True)
    ap.add_argument("--cache-dir", type=Path)
    ap.add_argument("--archive-dir", type=Path)
    args = ap.parse_args()
    report = materialize(
        args.repo, args.output, cache_dir=args.cache_dir, archive_dir=args.archive_dir
    )
    print(
        json.dumps({"restoredFiles": len(report["files"]), "root": report["root"]}, sort_keys=True)
    )


if __name__ == "__main__":
    try:
        main()
    except (EvidenceError, OSError, ValueError, TypeError, KeyError) as exc:
        raise SystemExit(f"packed performance archive rejected: {exc}") from exc
