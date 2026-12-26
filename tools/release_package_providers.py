"""Release-package native provider provenance and SBOM binding gate."""

import hashlib
import json
from pathlib import Path
import re

SHA256_RE = re.compile(r"^[0-9a-f]{64}$")
SAFE_BASENAME_RE = re.compile(r"^[A-Za-z0-9._+-]+$")
WINICONV_FILES = ("iconv.h", "readme.txt", "win_iconv.c")


def _require(condition, message):
    if not condition:
        raise ValueError(message)


def _unique_object(pairs):
    result = {}
    for key, value in pairs:
        _require(key not in result, f"duplicate JSON key: {key}")
        result[key] = value
    return result


def _load_json(path):
    return json.loads(Path(path).read_text(encoding="utf-8"), object_pairs_hook=_unique_object)


def _require_sha256(value, label):
    _require(
        isinstance(value, str) and SHA256_RE.fullmatch(value) is not None,
        f"release provider {label} must be a 64-hex SHA256 digest: {value!r}",
    )


def _require_safe_basename(value, label):
    _require(
        isinstance(value, str)
        and value not in {".", ".."}
        and SAFE_BASENAME_RE.fullmatch(value) is not None,
        f"release provider {label} must be a plain filename: {value!r}",
    )


def load_winiconv_lock(source):
    vendor_dir = Path(source) / "vendor/win-iconv"
    text = (vendor_dir / "VENDOR.txt").read_text(encoding="utf-8")
    tag_match = re.search(r"Locked tag:[ \t]+(v([0-9]+\.[0-9]+\.[0-9]+))", text)
    commit_match = re.search(r"Locked commit:[ \t]+([0-9a-f]{40})\b", text)
    _require(tag_match is not None, "cannot parse locked tag from vendor/win-iconv/VENDOR.txt")
    _require(
        commit_match is not None,
        "cannot parse 40-hex locked commit from vendor/win-iconv/VENDOR.txt",
    )
    files = []
    for name in WINICONV_FILES:
        file_path = vendor_dir / name
        _require(file_path.is_file(), f"missing vendored win-iconv source: {name}")
        files.append(
            {
                "file": name,
                "sha256": hashlib.sha256(file_path.read_bytes()).hexdigest(),
            }
        )
    return {
        "version": tag_match.group(2),
        "tag": tag_match.group(1),
        "vendorCommit": commit_match.group(1),
        "files": files,
    }


def _canonical_provider_comment(name, entry):
    if name in {"openssl", "c-ares"}:
        parts = [f"provenance={entry['provenance']}"]
        if entry["provenance"] == "patched-source":
            parts.append(f"upstream_sha256={entry['upstreamArchiveSHA256']}")
            parts.append(f"patch_sha256={entry['patchSHA256']}")
        for lib in entry["libraries"]:
            parts.append(f"{lib['role']}:{lib['file']}=sha256:{lib['sha256']}")
        return " ".join(parts)
    if name == "win-iconv":
        parts = [
            f"provenance={entry['provenance']}",
            f"tag={entry['tag']}",
            f"commit={entry['vendorCommit']}",
        ]
        for item in entry["files"]:
            parts.append(f"{item['file']}=sha256:{item['sha256']}")
        return " ".join(parts)
    raise ValueError(f"unsupported provider name: {name}")


def _validate_install_report(report, pkg_name, lock_key, lock, required_roles):
    _require(isinstance(report, dict), f"{pkg_name} install report must be a JSON object")
    _require(
        set(report.keys())
        == {
            "schema",
            "provider",
            "version",
            "status",
            "upstreamArchiveSHA256",
            "patchSHA256",
            "libraries",
        },
        f"{pkg_name} install report has unexpected fields: {sorted(report.keys())}",
    )
    _require(
        report["schema"] == "workerlet-native-provider-install-v1",
        f"{pkg_name} install report must have schema workerlet-native-provider-install-v1",
    )
    _require(report["provider"] == lock_key, f"{pkg_name} install report provider mismatch")
    _require(
        report["status"] in {"corrections-applied", "patched-source-verified"},
        f"{pkg_name} install report has invalid status: {report['status']!r}",
    )
    _require(report["version"] == lock["version"], f"{pkg_name} install report version mismatch")
    _require(
        report["upstreamArchiveSHA256"] == lock["source"]["sha256"],
        f"{pkg_name} install report upstream archive SHA256 mismatch",
    )
    _require(
        report["patchSHA256"] == lock["patchSHA256"],
        f"{pkg_name} install report patch SHA256 mismatch",
    )
    libs = report["libraries"]
    _require(isinstance(libs, list), f"{pkg_name} install report libraries must be a list")
    by_role = {}
    for lib in libs:
        _require(
            isinstance(lib, dict) and set(lib.keys()) == {"role", "file", "sha256"},
            f"{pkg_name} install report library must have role, file, sha256",
        )
        role = lib["role"]
        _require(role in required_roles and role not in by_role, f"invalid install role: {role!r}")
        _require_safe_basename(lib["file"], f"{pkg_name}.install.{role}.file")
        _require_sha256(lib["sha256"], f"{pkg_name}.install.{role}.sha256")
        by_role[role] = lib
    _require(
        tuple(by_role.keys()) == required_roles,
        f"{pkg_name} install report must record roles {list(required_roles)}",
    )
    return by_role


def verify_release_providers_data(
    metadata,
    sbom,
    provider_manifest,
    winiconv_lock,
    expected_platform,
    install_reports=None,
):
    _require(isinstance(metadata, dict), "native-providers.json must be a JSON object")
    _require(
        set(metadata.keys()) == {"schema", "providers"},
        "native-providers.json requires exactly schema and providers",
    )
    _require(
        metadata["schema"] == "workerlet-native-providers-v1",
        f"unsupported native-providers.json schema: {metadata['schema']!r}",
    )
    providers = metadata["providers"]
    _require(isinstance(providers, dict), "native-providers.json providers must be an object")

    is_windows = expected_platform.startswith("windows-")
    expected_keys = {"openssl", "c-ares", "win-iconv"} if is_windows else {"openssl", "c-ares"}
    _require(
        set(providers.keys()) == expected_keys,
        f"release package for {expected_platform} must declare providers "
        f"{sorted(expected_keys)}, got {sorted(providers.keys())}",
    )

    locked = provider_manifest["providers"]
    expected_sbom = {}

    for pkg_name, lock_key, spdx_id, license_id, required_roles in [
        ("openssl", "openssl", "SPDXRef-Package-OpenSSL", "Apache-2.0", ("crypto", "ssl")),
        ("c-ares", "cares", "SPDXRef-Package-CAres", "MIT", ("cares",)),
    ]:
        entry = providers[pkg_name]
        lock = locked[lock_key]
        _require(isinstance(entry, dict), f"{pkg_name} provider entry must be an object")
        actual_version = entry.get("version")
        _require(
            actual_version == lock["version"],
            f"release {pkg_name} version mismatch: expected {lock['version']}, "
            f"got {actual_version!r}",
        )
        provenance = entry.get("provenance")
        _require(
            provenance == "patched-source",
            f"release {pkg_name} requires patched-source provenance, got {provenance!r}",
        )
        _require(
            set(entry.keys())
            == {"version", "provenance", "upstreamArchiveSHA256", "patchSHA256", "libraries"},
            f"release {pkg_name} metadata has unexpected fields: {sorted(entry.keys())}",
        )
        _require_sha256(entry["upstreamArchiveSHA256"], f"{pkg_name}.upstreamArchiveSHA256")
        _require_sha256(entry["patchSHA256"], f"{pkg_name}.patchSHA256")
        _require(
            entry["upstreamArchiveSHA256"] == lock["source"]["sha256"],
            f"release {pkg_name} upstream archive SHA256 differs from locked manifest",
        )
        _require(
            entry["patchSHA256"] == lock["patchSHA256"],
            f"release {pkg_name} patch SHA256 differs from locked manifest",
        )
        libraries = entry.get("libraries")
        _require(isinstance(libraries, list), f"{pkg_name}.libraries must be a list")
        seen_roles = []
        for lib in libraries:
            _require(
                isinstance(lib, dict) and set(lib.keys()) == {"role", "file", "sha256"},
                f"{pkg_name} library record must have role, file, sha256",
            )
            role = lib["role"]
            _require(role in required_roles, f"unexpected {pkg_name} library role: {role!r}")
            _require(role not in seen_roles, f"duplicate {pkg_name} library role: {role!r}")
            seen_roles.append(role)
            _require_safe_basename(lib["file"], f"{pkg_name}.{role}.file")
            _require_sha256(lib["sha256"], f"{pkg_name}.{role}.sha256")
        _require(
            tuple(seen_roles) == required_roles,
            f"release {pkg_name} must record roles {list(required_roles)}, got {seen_roles}",
        )
        if install_reports is not None:
            _require(
                pkg_name in install_reports and install_reports[pkg_name] is not None,
                f"missing built provider install report for {pkg_name}",
            )
            expected_libs = _validate_install_report(
                install_reports[pkg_name], pkg_name, lock_key, lock, required_roles
            )
            for lib in libraries:
                expected_lib = expected_libs[lib["role"]]
                _require(
                    lib["file"] == expected_lib["file"] and lib["sha256"] == expected_lib["sha256"],
                    f"release {pkg_name} {lib['role']} library "
                    f"({lib['file']}, sha256={lib['sha256']}) differs from built provider digest "
                    f"({expected_lib['file']}, sha256={expected_lib['sha256']})",
                )
        expected_sbom[pkg_name] = {
            "SPDXID": spdx_id,
            "versionInfo": actual_version,
            "licenseConcluded": license_id,
            "comment": _canonical_provider_comment(pkg_name, entry),
        }

    if is_windows:
        entry = providers["win-iconv"]
        _require(isinstance(entry, dict), "win-iconv provider entry must be an object")
        _require(
            set(entry.keys()) == {"version", "provenance", "tag", "vendorCommit", "files"},
            f"release win-iconv metadata has unexpected fields: {sorted(entry.keys())}",
        )
        _require(
            entry["provenance"] == "vendored",
            f"release win-iconv requires vendored provenance, got {entry['provenance']!r}",
        )
        _require(
            entry["version"] == winiconv_lock["version"]
            and entry["tag"] == winiconv_lock["tag"]
            and entry["vendorCommit"] == winiconv_lock["vendorCommit"],
            "release win-iconv version/tag/commit differs from vendor/win-iconv/VENDOR.txt",
        )
        _require(
            entry["files"] == winiconv_lock["files"],
            "release win-iconv file digests differ from vendor/win-iconv",
        )
        expected_sbom["win-iconv"] = {
            "SPDXID": "SPDXRef-Package-WinIconv",
            "versionInfo": entry["version"],
            "licenseConcluded": "NOASSERTION",
            "comment": _canonical_provider_comment("win-iconv", entry),
        }

    _require(isinstance(sbom, dict), "SBOM.spdx.json must be a JSON object")
    sbom_packages = {
        pkg.get("name"): pkg for pkg in sbom.get("packages", []) if isinstance(pkg, dict)
    }
    relationships = {
        (rel.get("spdxElementId"), rel.get("relationshipType"), rel.get("relatedSpdxElement"))
        for rel in sbom.get("relationships", [])
        if isinstance(rel, dict)
    }
    for pkg_name, expected in expected_sbom.items():
        actual = sbom_packages.get(pkg_name)
        _require(actual is not None, f"SBOM is missing native provider package: {pkg_name}")
        for field, value in expected.items():
            _require(
                actual.get(field) == value,
                f"SBOM {pkg_name}.{field} mismatch: expected {value!r}, got {actual.get(field)!r}",
            )
        rel = ("SPDXRef-Package-workerlet", "DEPENDS_ON", expected["SPDXID"])
        _require(rel in relationships, f"SBOM is missing DEPENDS_ON relationship for {pkg_name}")

    return providers


def verify_release_providers(
    root,
    source,
    expected_platform,
    openssl_install_report=None,
    cares_install_report=None,
):
    root = Path(root)
    source = Path(source)
    metadata_path = root / "share/workerlet/native-providers.json"
    sbom_path = root / "share/workerlet/SBOM.spdx.json"
    _require(metadata_path.is_file(), "package is missing share/workerlet/native-providers.json")
    _require(sbom_path.is_file(), "package is missing share/workerlet/SBOM.spdx.json")
    metadata_bytes = metadata_path.read_bytes()
    metadata = json.loads(metadata_bytes.decode("utf-8"), object_pairs_hook=_unique_object)
    sbom = _load_json(sbom_path)
    provider_manifest = _load_json(source / "patches/native-providers/manifest.json")
    winiconv_lock = load_winiconv_lock(source)
    install_reports = None
    if openssl_install_report is not None or cares_install_report is not None:
        _require(
            openssl_install_report is not None and cares_install_report is not None,
            "both openssl and c-ares install reports are required when cross-checking built libraries",
        )
        install_reports = {
            "openssl": _load_json(openssl_install_report),
            "c-ares": _load_json(cares_install_report),
        }
    providers = verify_release_providers_data(
        metadata,
        sbom,
        provider_manifest,
        winiconv_lock,
        expected_platform,
        install_reports=install_reports,
    )
    return {
        "nativeProvidersSHA256": hashlib.sha256(metadata_bytes).hexdigest(),
        "nativeProviders": providers,
    }
