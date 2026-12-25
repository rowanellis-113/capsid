#!/usr/bin/env python3
"""Record exact built library SHA-256 digests alongside verified provider provenance."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import stat
import sys

ROOT = Path(__file__).resolve().parents[1]
SHA256_RE = re.compile(r"^[0-9a-f]{64}$")
SAFE_BASENAME_RE = re.compile(r"^[A-Za-z0-9._+-]+$")

PROVIDER_ROLES = {
    "openssl": ("crypto", "ssl"),
    "cares": ("cares",),
}

PREFIX_CANDIDATES = {
    "crypto": ("libcrypto.a", "libcrypto.lib"),
    "ssl": ("libssl.a", "libssl.lib"),
    "cares": ("libcares.a", "libcares_static.a", "cares.lib", "libcares.lib"),
}


def require(condition, message):
    if not condition:
        raise ValueError(message)


def unique_object(pairs):
    result = {}
    for key, value in pairs:
        require(key not in result, f"duplicate JSON key: {key}")
        result[key] = value
    return result


def read_json(path):
    return json.loads(Path(path).read_text(encoding="utf-8"), object_pairs_hook=unique_object)


def regular_file(path):
    path = Path(path).resolve(strict=True)
    info = path.lstat()
    require(stat.S_ISREG(info.st_mode), f"provider library must be a regular file: {path}")
    return path


def resolve_from_prefix(prefix, role):
    prefix = Path(prefix).resolve(strict=True)
    matches = []
    for subdir in ("lib", "lib64"):
        base = prefix / subdir
        if not base.is_dir():
            continue
        for candidate in PREFIX_CANDIDATES[role]:
            path = base / candidate
            if path.exists():
                matches.append(regular_file(path))
    unique = sorted(set(matches))
    require(
        len(unique) == 1,
        f"expected exactly one installed {role} library under {prefix}/{{lib,lib64}}, "
        f"found {[str(p) for p in unique]}",
    )
    return unique[0]


def parse_explicit_libraries(specs):
    mapping = {}
    for spec in specs:
        require("=" in spec, f"--library requires ROLE=PATH: {spec}")
        role, raw_path = spec.split("=", 1)
        require(role not in mapping, f"duplicate --library role: {role}")
        mapping[role] = regular_file(raw_path)
    return mapping


def record_install(args):
    manifest_file = args.manifest.resolve(strict=True)
    lock = read_json(manifest_file)
    require(
        lock.get("schema") == "workerlet-qualified-native-providers-v1",
        "unsupported provider manifest",
    )
    entry = lock["providers"][args.provider]
    prep = read_json(args.preparation_report.resolve(strict=True))
    require(
        prep.get("schema") == "workerlet-native-provider-preparation-v1",
        "preparation report must have schema workerlet-native-provider-preparation-v1",
    )
    require(prep.get("provider") == args.provider, "preparation report provider mismatch")
    require(
        prep.get("status") in {"corrections-applied", "patched-source-verified"},
        f"unexpected preparation status: {prep.get('status')!r}",
    )
    require(prep.get("version") == entry["version"], "preparation report version mismatch")
    require(
        prep.get("upstreamArchiveSHA256") == entry["source"]["sha256"],
        "preparation report upstream archive digest mismatch",
    )
    require(
        prep.get("patchSHA256") == entry["patchSHA256"],
        "preparation report patch digest mismatch",
    )

    required_roles = PROVIDER_ROLES[args.provider]
    if args.library:
        require(args.prefix is None, "cannot combine --prefix and --library")
        role_paths = parse_explicit_libraries(args.library)
        require(
            tuple(sorted(role_paths)) == tuple(sorted(required_roles)),
            f"provider {args.provider} requires roles {list(required_roles)}, "
            f"got {sorted(role_paths)}",
        )
    else:
        require(args.prefix is not None, "either --prefix or --library is required")
        role_paths = {role: resolve_from_prefix(args.prefix, role) for role in required_roles}

    libraries = []
    for role in required_roles:
        lib_path = role_paths[role]
        name = lib_path.name
        require(
            name not in {".", ".."} and SAFE_BASENAME_RE.fullmatch(name) is not None,
            f"unsafe library filename: {name}",
        )
        digest = hashlib.sha256(lib_path.read_bytes()).hexdigest()
        require(SHA256_RE.fullmatch(digest) is not None, f"invalid library digest for {name}")
        libraries.append({"role": role, "file": name, "sha256": digest})

    document = {
        "schema": "workerlet-native-provider-install-v1",
        "provider": args.provider,
        "version": entry["version"],
        "status": prep["status"],
        "upstreamArchiveSHA256": entry["source"]["sha256"],
        "patchSHA256": entry["patchSHA256"],
        "libraries": libraries,
    }
    encoded = json.dumps(document, indent=2, sort_keys=True) + "\n"
    if args.output is not None:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(encoded, encoding="utf-8", newline="\n")
    return encoded


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--provider", required=True, choices=sorted(PROVIDER_ROLES))
    parser.add_argument("--preparation-report", required=True, type=Path)
    parser.add_argument("--prefix", type=Path)
    parser.add_argument("--library", action="append", default=[])
    parser.add_argument(
        "--manifest", type=Path, default=ROOT / "patches/native-providers/manifest.json"
    )
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    try:
        sys.stdout.write(record_install(args))
    except (OSError, ValueError, KeyError, TypeError) as error:
        print("FAIL native provider install record: " + str(error), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
