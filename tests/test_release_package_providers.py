"""Negative and positive controls for release-package native provider verification."""

import copy
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
RECORDER = ROOT / "tools/record-native-provider-install.py"
SPEC = importlib.util.spec_from_file_location(
    "release_package_providers", ROOT / "tools/release_package_providers.py"
)
PROVIDERS = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(PROVIDERS)

LOCK = json.loads((ROOT / "patches/native-providers/manifest.json").read_text(encoding="utf-8"))
WINICONV = PROVIDERS.load_winiconv_lock(ROOT)


def make_fixture(platform):
    openssl_lock = LOCK["providers"]["openssl"]
    cares_lock = LOCK["providers"]["cares"]
    is_windows = platform.startswith("windows-")
    crypto_name = "libcrypto.lib" if is_windows else "libcrypto.a"
    ssl_name = "libssl.lib" if is_windows else "libssl.a"
    cares_name = "cares.lib" if is_windows else "libcares.a"
    providers = {
        "openssl": {
            "version": openssl_lock["version"],
            "provenance": "patched-source",
            "upstreamArchiveSHA256": openssl_lock["source"]["sha256"],
            "patchSHA256": openssl_lock["patchSHA256"],
            "libraries": [
                {"role": "crypto", "file": crypto_name, "sha256": "1" * 64},
                {"role": "ssl", "file": ssl_name, "sha256": "2" * 64},
            ],
        },
        "c-ares": {
            "version": cares_lock["version"],
            "provenance": "patched-source",
            "upstreamArchiveSHA256": cares_lock["source"]["sha256"],
            "patchSHA256": cares_lock["patchSHA256"],
            "libraries": [
                {"role": "cares", "file": cares_name, "sha256": "3" * 64},
            ],
        },
    }
    if is_windows:
        providers["win-iconv"] = {
            "version": WINICONV["version"],
            "provenance": "vendored",
            "tag": WINICONV["tag"],
            "vendorCommit": WINICONV["vendorCommit"],
            "files": copy.deepcopy(WINICONV["files"]),
        }
    metadata = {"schema": "workerlet-native-providers-v1", "providers": providers}
    sbom = build_matching_sbom(providers)
    return metadata, sbom


def build_matching_sbom(providers):
    packages = [
        {"SPDXID": "SPDXRef-Package-workerlet", "name": "workerlet", "versionInfo": "0.4.0"}
    ]
    relationships = [
        {
            "spdxElementId": "SPDXRef-DOCUMENT",
            "relationshipType": "DESCRIBES",
            "relatedSpdxElement": "SPDXRef-Package-workerlet",
        }
    ]
    specs = [
        ("openssl", "SPDXRef-Package-OpenSSL", "Apache-2.0"),
        ("c-ares", "SPDXRef-Package-CAres", "MIT"),
        ("win-iconv", "SPDXRef-Package-WinIconv", "NOASSERTION"),
    ]
    for name, spdx_id, license_id in specs:
        if name not in providers:
            continue
        entry = providers[name]
        packages.append(
            {
                "SPDXID": spdx_id,
                "name": name,
                "versionInfo": entry["version"],
                "licenseConcluded": license_id,
                "comment": PROVIDERS._canonical_provider_comment(name, entry),
            }
        )
        relationships.append(
            {
                "spdxElementId": "SPDXRef-Package-workerlet",
                "relationshipType": "DEPENDS_ON",
                "relatedSpdxElement": spdx_id,
            }
        )
    return {"packages": packages, "relationships": relationships}


def install_report(metadata, provider, lock_key):
    entry = metadata["providers"][provider]
    return {
        "schema": "workerlet-native-provider-install-v1",
        "provider": lock_key,
        "status": "corrections-applied",
        **{key: entry[key] for key in ("version", "upstreamArchiveSHA256", "patchSHA256")},
        "libraries": copy.deepcopy(entry["libraries"]),
    }


class ReleaseProviderControlsTests(unittest.TestCase):
    def test_all_seven_release_platforms_pass_with_locked_patched_providers(self):
        for platform in [
            "linux-gnu-x86_64",
            "linux-gnu-arm64",
            "linux-musl-x86_64",
            "linux-musl-arm64",
            "darwin-arm64",
            "darwin-x86_64",
            "windows-x86_64",
        ]:
            with self.subTest(platform=platform):
                metadata, sbom = make_fixture(platform)
                with tempfile.TemporaryDirectory(prefix="workerlet-rel-prov-") as tmp:
                    workerlet_dir = Path(tmp) / "share/workerlet"
                    workerlet_dir.mkdir(parents=True)
                    (workerlet_dir / "native-providers.json").write_text(
                        json.dumps(metadata, indent=2) + "\n", encoding="utf-8"
                    )
                    (workerlet_dir / "SBOM.spdx.json").write_text(
                        json.dumps(sbom, indent=2) + "\n", encoding="utf-8"
                    )
                    reports = {}
                    for name, key in (("openssl", "openssl"), ("c-ares", "cares")):
                        report = Path(tmp) / f"{key}-install.json"
                        report.write_text(
                            json.dumps(install_report(metadata, name, key)), encoding="utf-8"
                        )
                        reports[key] = report
                    result = PROVIDERS.verify_release_providers(
                        Path(tmp),
                        ROOT,
                        platform,
                        openssl_install_report=reports["openssl"],
                        cares_install_report=reports["cares"],
                    )
                    self.assertEqual(len(result["nativeProvidersSHA256"]), 64)
                    self.assertEqual(
                        result["nativeProviders"]["openssl"]["version"],
                        LOCK["providers"]["openssl"]["version"],
                    )
                    self.assertEqual(
                        result["nativeProviders"]["c-ares"]["version"],
                        LOCK["providers"]["cares"]["version"],
                    )
                    if platform.startswith("windows-"):
                        self.assertEqual(
                            result["nativeProviders"]["win-iconv"]["vendorCommit"],
                            WINICONV["vendorCommit"],
                        )
                    drift = install_report(metadata, "c-ares", "cares")
                    drift["libraries"][0]["sha256"] = "0" * 64
                    reports["cares"].write_text(json.dumps(drift), encoding="utf-8")
                    with self.assertRaisesRegex(ValueError, "differs from built provider digest"):
                        PROVIDERS.verify_release_providers(
                            Path(tmp),
                            ROOT,
                            platform,
                            openssl_install_report=reports["openssl"],
                            cares_install_report=reports["cares"],
                        )

    def test_rejects_observed_windows_vcpkg_combination_openssl_363_and_cares_1348(self):
        # Negative control matching the unpinned Windows build observed in review:
        # OpenSSL 3.6.3 (vcpkg/system) + c-ares 1.34.8 (vcpkg/system).
        metadata, _ = make_fixture("windows-x86_64")
        metadata["providers"]["openssl"] = {
            "version": "3.6.3",
            "provenance": "system",
            "libraries": [
                {"role": "crypto", "file": "libcrypto.lib", "sha256": "a" * 64},
                {"role": "ssl", "file": "libssl.lib", "sha256": "b" * 64},
            ],
        }
        metadata["providers"]["c-ares"] = {
            "version": "1.34.8",
            "provenance": "system",
            "libraries": [
                {"role": "cares", "file": "cares.lib", "sha256": "c" * 64},
            ],
        }
        sbom = build_matching_sbom(metadata["providers"])
        with self.assertRaisesRegex(
            ValueError, "openssl version mismatch: expected 3.5.10, got '3.6.3'"
        ):
            PROVIDERS.verify_release_providers_data(
                metadata, sbom, LOCK, WINICONV, "windows-x86_64"
            )

    def test_rejects_older_cares_1348_even_when_openssl_is_locked_patched_3510(self):
        metadata, _ = make_fixture("windows-x86_64")
        metadata["providers"]["c-ares"] = {
            "version": "1.34.8",
            "provenance": "system",
            "libraries": [
                {"role": "cares", "file": "cares.lib", "sha256": "c" * 64},
            ],
        }
        sbom = build_matching_sbom(metadata["providers"])
        with self.assertRaisesRegex(
            ValueError, "c-ares version mismatch: expected 1.34.9, got '1.34.8'"
        ):
            PROVIDERS.verify_release_providers_data(
                metadata, sbom, LOCK, WINICONV, "windows-x86_64"
            )

    def test_rejects_unpatched_openssl_3510_and_unpatched_cares_1349(self):
        for target, platform in [("openssl", "linux-musl-x86_64"), ("c-ares", "darwin-arm64")]:
            with self.subTest(target=target, platform=platform):
                metadata, _ = make_fixture(platform)
                metadata["providers"][target]["provenance"] = "system"
                metadata["providers"][target].pop("upstreamArchiveSHA256")
                metadata["providers"][target].pop("patchSHA256")
                sbom = build_matching_sbom(metadata["providers"])
                with self.assertRaisesRegex(ValueError, "requires patched-source provenance"):
                    PROVIDERS.verify_release_providers_data(
                        metadata, sbom, LOCK, WINICONV, platform
                    )

    def test_rejects_homebrew_openssl_359_and_wrong_patch_digest(self):
        metadata, _ = make_fixture("darwin-arm64")
        metadata["providers"]["openssl"]["version"] = "3.5.9"
        sbom = build_matching_sbom(metadata["providers"])
        with self.assertRaisesRegex(ValueError, "openssl version mismatch"):
            PROVIDERS.verify_release_providers_data(metadata, sbom, LOCK, WINICONV, "darwin-arm64")

        metadata, _ = make_fixture("linux-musl-arm64")
        metadata["providers"]["openssl"]["patchSHA256"] = "0" * 64
        sbom = build_matching_sbom(metadata["providers"])
        with self.assertRaisesRegex(ValueError, "patch SHA256 differs"):
            PROVIDERS.verify_release_providers_data(
                metadata, sbom, LOCK, WINICONV, "linux-musl-arm64"
            )

    def test_rejects_missing_ssl_library_digest_or_sbom_drift(self):
        metadata, _ = make_fixture("linux-musl-x86_64")
        metadata["providers"]["openssl"]["libraries"].pop()
        sbom = build_matching_sbom(metadata["providers"])
        with self.assertRaisesRegex(ValueError, "must record roles"):
            PROVIDERS.verify_release_providers_data(
                metadata, sbom, LOCK, WINICONV, "linux-musl-x86_64"
            )

        metadata, sbom = make_fixture("darwin-x86_64")
        for pkg in sbom["packages"]:
            if pkg["name"] == "c-ares":
                pkg["comment"] = "tampered"
        with self.assertRaisesRegex(ValueError, "SBOM c-ares.comment mismatch"):
            PROVIDERS.verify_release_providers_data(metadata, sbom, LOCK, WINICONV, "darwin-x86_64")

    def test_rejects_missing_or_tampered_winiconv_on_windows_and_unexpected_on_posix(self):
        metadata, _ = make_fixture("windows-x86_64")
        del metadata["providers"]["win-iconv"]
        sbom = build_matching_sbom(metadata["providers"])
        with self.assertRaisesRegex(ValueError, "must declare providers"):
            PROVIDERS.verify_release_providers_data(
                metadata, sbom, LOCK, WINICONV, "windows-x86_64"
            )

        metadata, _ = make_fixture("windows-x86_64")
        metadata["providers"]["win-iconv"]["vendorCommit"] = "f" * 40
        sbom = build_matching_sbom(metadata["providers"])
        with self.assertRaisesRegex(ValueError, "win-iconv version/tag/commit differs"):
            PROVIDERS.verify_release_providers_data(
                metadata, sbom, LOCK, WINICONV, "windows-x86_64"
            )

        metadata, _ = make_fixture("linux-musl-x86_64")
        metadata["providers"]["win-iconv"] = {
            "version": WINICONV["version"],
            "provenance": "vendored",
            "tag": WINICONV["tag"],
            "vendorCommit": WINICONV["vendorCommit"],
            "files": copy.deepcopy(WINICONV["files"]),
        }
        sbom = build_matching_sbom(metadata["providers"])
        with self.assertRaisesRegex(ValueError, "must declare providers"):
            PROVIDERS.verify_release_providers_data(
                metadata, sbom, LOCK, WINICONV, "linux-musl-x86_64"
            )

    def test_preupload_gate_rejects_library_digest_mismatch_against_built_install_reports(self):
        metadata, sbom = make_fixture("windows-x86_64")
        install_reports = {
            "openssl": install_report(metadata, "openssl", "openssl"),
            "c-ares": install_report(metadata, "c-ares", "cares"),
        }
        PROVIDERS.verify_release_providers_data(
            metadata, sbom, LOCK, WINICONV, "windows-x86_64", install_reports=install_reports
        )
        # Swap the packaged c-ares library digest (e.g. mixed 1.34.9 header + 1.34.8 static lib).
        swapped = copy.deepcopy(metadata)
        swapped["providers"]["c-ares"]["libraries"][0]["sha256"] = "9" * 64
        swapped_sbom = build_matching_sbom(swapped["providers"])
        with self.assertRaisesRegex(ValueError, "c-ares cares library .* differs from built"):
            PROVIDERS.verify_release_providers_data(
                swapped,
                swapped_sbom,
                LOCK,
                WINICONV,
                "windows-x86_64",
                install_reports=install_reports,
            )

    def test_cmake_metadata_module_rejects_mixed_old_static_libraries(self):
        cmake_bin = os.environ.get("WORKERLET_CMAKE_EXECUTABLE") or shutil.which("cmake")
        self.assertTrue(cmake_bin, "cmake executable required for NativeProviderMetadata controls")
        openssl_lock = LOCK["providers"]["openssl"]
        cares_lock = LOCK["providers"]["cares"]

        with tempfile.TemporaryDirectory(prefix="workerlet-cmake-provider-ctrl-") as tmp:
            base = Path(tmp)
            prefix = base / "prefix"
            lib_dir = prefix / "lib"
            inc_dir = prefix / "include"
            share_dir = prefix / "share"
            lib_dir.mkdir(parents=True)
            inc_dir.mkdir(parents=True)
            share_dir.mkdir(parents=True)

            crypto_good = lib_dir / "libcrypto.lib"
            ssl_good = lib_dir / "libssl.lib"
            cares_good = lib_dir / "cares.lib"
            crypto_good.write_bytes(b"built patched openssl 3.5.10 crypto\n")
            ssl_good.write_bytes(b"built patched openssl 3.5.10 ssl\n")
            cares_good.write_bytes(b"built patched c-ares 1.34.9 static\n")
            (inc_dir / "ares_version.h").write_text(
                f'#define ARES_VERSION_STR "{cares_lock["version"]}"\n', encoding="utf-8"
            )

            openssl_prep = base / "openssl-source.json"
            cares_prep = base / "cares-source.json"
            openssl_prep.write_text(
                json.dumps(
                    {
                        "schema": "workerlet-native-provider-preparation-v1",
                        "provider": "openssl",
                        "version": openssl_lock["version"],
                        "status": "corrections-applied",
                        "upstreamArchiveSHA256": openssl_lock["source"]["sha256"],
                        "patchSHA256": openssl_lock["patchSHA256"],
                    }
                )
                + "\n",
                encoding="utf-8",
            )
            cares_prep.write_text(
                json.dumps(
                    {
                        "schema": "workerlet-native-provider-preparation-v1",
                        "provider": "cares",
                        "version": cares_lock["version"],
                        "status": "corrections-applied",
                        "upstreamArchiveSHA256": cares_lock["source"]["sha256"],
                        "patchSHA256": cares_lock["patchSHA256"],
                    }
                )
                + "\n",
                encoding="utf-8",
            )

            openssl_install = share_dir / "workerlet-provider-openssl.json"
            cares_install = share_dir / "workerlet-provider-cares.json"
            for prov, prep, out in [
                ("openssl", openssl_prep, openssl_install),
                ("cares", cares_prep, cares_install),
            ]:
                rec = subprocess.run(
                    [
                        sys.executable,
                        "-I",
                        "-B",
                        str(RECORDER),
                        "--provider",
                        prov,
                        "--preparation-report",
                        str(prep),
                        "--prefix",
                        str(prefix),
                        "--output",
                        str(out),
                    ],
                    capture_output=True,
                    text=True,
                    encoding="utf-8",
                    timeout=15,
                )
                self.assertEqual(rec.returncode, 0, rec.stderr)

            old_dir = base / "old-libs"
            old_dir.mkdir()
            cares_old = old_dir / "cares.lib"
            ssl_old = old_dir / "libssl.lib"
            cares_old.write_bytes(b"older unpatched c-ares 1.34.8 static\n")
            ssl_old.write_bytes(b"older unpatched openssl 3.5.9 ssl\n")

            src_dir = base / "cmake-src"
            src_dir.mkdir()
            (src_dir / "CMakeLists.txt").write_text(
                "\n".join(
                    [
                        "cmake_minimum_required(VERSION 3.20)",
                        "project(NativeProviderControl NONE)",
                        'set(WORKERLET_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")',
                        'file(MAKE_DIRECTORY "${WORKERLET_GENERATED_DIR}")',
                        "add_custom_target(workerlet)",
                        "add_custom_target(workerlet-compile)",
                        "add_library(OpenSSL::Crypto STATIC IMPORTED)",
                        'set_target_properties(OpenSSL::Crypto PROPERTIES IMPORTED_LOCATION "${TEST_CRYPTO_LIB}")',
                        "add_library(OpenSSL::SSL STATIC IMPORTED)",
                        'set_target_properties(OpenSSL::SSL PROPERTIES IMPORTED_LOCATION "${TEST_SSL_LIB}")',
                        "add_library(c-ares::cares STATIC IMPORTED)",
                        'set_target_properties(c-ares::cares PROPERTIES IMPORTED_LOCATION "${TEST_CARES_LIB}")',
                        "add_library(c-ares::cares_static INTERFACE IMPORTED)",
                        "set_target_properties(c-ares::cares_static PROPERTIES INTERFACE_LINK_LIBRARIES c-ares::cares)",
                        'set(OPENSSL_VERSION "' + openssl_lock["version"] + '")',
                        "set(WORKERLET_CARES_TARGET c-ares::cares_static)",
                        'set(WORKERLET_CARES_PROVIDER_DIR "${TEST_CARES_INCLUDE}")',
                        f'include("{ROOT.as_posix()}/cmake/NativeProviderMetadata.cmake")',
                    ]
                )
                + "\n",
                encoding="utf-8",
            )

            def configure(case_name, crypto_lib, ssl_lib, cares_lib, ossl_rep, cares_rep):
                build_dir = base / f"build-{case_name}"
                return (
                    subprocess.run(
                        [
                            cmake_bin,
                            "-S",
                            str(src_dir),
                            "-B",
                            str(build_dir),
                            f"-DTEST_CRYPTO_LIB={crypto_lib.as_posix()}",
                            f"-DTEST_SSL_LIB={ssl_lib.as_posix()}",
                            f"-DTEST_CARES_LIB={cares_lib.as_posix()}",
                            f"-DTEST_CARES_INCLUDE={inc_dir.as_posix()}",
                            f"-DWORKERLET_OPENSSL_PROVIDER_REPORT={ossl_rep.as_posix()}",
                            f"-DWORKERLET_CARES_PROVIDER_REPORT={cares_rep.as_posix()}",
                        ],
                        capture_output=True,
                        text=True,
                        encoding="utf-8",
                        timeout=30,
                    ),
                    build_dir,
                )

            # Positive control: matching 1.34.9 header + built 1.34.9 lib + 3.5.10 libs.
            ok, ok_build = configure(
                "matching", crypto_good, ssl_good, cares_good, openssl_install, cares_install
            )
            self.assertEqual(ok.returncode, 0, ok.stdout + ok.stderr)
            generated = json.loads(
                (ok_build / "generated/native-providers.json").read_text(encoding="utf-8")
            )
            self.assertEqual(
                generated["providers"]["c-ares"]["libraries"][0]["sha256"],
                hashlib.sha256(cares_good.read_bytes()).hexdigest(),
            )
            self.assertEqual(generated["providers"]["c-ares"]["provenance"], "patched-source")

            # Mixed c-ares negative control: 1.34.9 header + real 1.34.9 report + 1.34.8 static lib.
            bad_cares, _ = configure(
                "mixed-cares", crypto_good, ssl_good, cares_old, openssl_install, cares_install
            )
            self.assertNotEqual(bad_cares.returncode, 0, bad_cares.stdout)
            cares_err = " ".join(bad_cares.stderr.split())
            self.assertIn("Linked c-ares cares library", cares_err)
            self.assertIn("differs from built provider digest", cares_err)

            # Mixed OpenSSL negative control: 3.5.10 header + real report + swapped libssl.
            bad_ssl, _ = configure(
                "mixed-ssl", crypto_good, ssl_old, cares_good, openssl_install, cares_install
            )
            self.assertNotEqual(bad_ssl.returncode, 0, bad_ssl.stdout)
            ssl_err = " ".join(bad_ssl.stderr.split())
            self.assertIn("Linked openssl ssl library", ssl_err)
            self.assertIn("differs from built provider digest", ssl_err)

            # Bare preparation-v1 report without built library digests must be rejected.
            bad_prep, _ = configure(
                "bare-prep", crypto_good, ssl_good, cares_good, openssl_install, cares_prep
            )
            self.assertNotEqual(bad_prep.returncode, 0, bad_prep.stdout)
            self.assertIn(
                "requires schema workerlet-native-provider-install-v1",
                " ".join(bad_prep.stderr.split()),
            )

    def test_incremental_build_refreshes_provider_digests_after_reinstall(self):
        cmake_bin = os.environ.get("WORKERLET_CMAKE_EXECUTABLE") or shutil.which("cmake")
        self.assertTrue(cmake_bin, "cmake executable required for incremental provider regression")
        generator = os.environ.get("WORKERLET_TEST_GENERATOR", "")
        make_program = os.environ.get("WORKERLET_TEST_MAKE_PROGRAM", "")
        if not generator and shutil.which("ninja"):
            generator = "Ninja"

        openssl_lock = LOCK["providers"]["openssl"]
        cares_lock = LOCK["providers"]["cares"]
        is_windows = os.name == "nt"
        platform = "windows-x86_64" if is_windows else "linux-musl-x86_64"
        crypto_name = "libcrypto.lib" if is_windows else "libcrypto.a"
        ssl_name = "libssl.lib" if is_windows else "libssl.a"
        cares_name = "cares.lib" if is_windows else "libcares.a"

        with tempfile.TemporaryDirectory(prefix="workerlet-cmake-reinstall-ctrl-") as tmp:
            base = Path(tmp)
            prefix = base / "prefix"
            lib_dir = prefix / "lib"
            inc_dir = prefix / "include"
            share_dir = prefix / "share"
            lib_dir.mkdir(parents=True)
            inc_dir.mkdir(parents=True)
            share_dir.mkdir(parents=True)

            crypto_lib = lib_dir / crypto_name
            ssl_lib = lib_dir / ssl_name
            cares_lib = lib_dir / cares_name
            crypto_lib.write_bytes(b"openssl 3.5.10 crypto build 1\n")
            ssl_lib.write_bytes(b"openssl 3.5.10 ssl build 1\n")
            cares_lib.write_bytes(b"c-ares 1.34.9 static build 1\n")
            (inc_dir / "ares_version.h").write_text(
                f'#define ARES_VERSION_STR "{cares_lock["version"]}"\n', encoding="utf-8"
            )

            openssl_prep = base / "openssl-source.json"
            cares_prep = base / "cares-source.json"
            openssl_prep.write_text(
                json.dumps(
                    {
                        "schema": "workerlet-native-provider-preparation-v1",
                        "provider": "openssl",
                        "version": openssl_lock["version"],
                        "status": "corrections-applied",
                        "upstreamArchiveSHA256": openssl_lock["source"]["sha256"],
                        "patchSHA256": openssl_lock["patchSHA256"],
                    }
                )
                + "\n",
                encoding="utf-8",
            )
            cares_prep.write_text(
                json.dumps(
                    {
                        "schema": "workerlet-native-provider-preparation-v1",
                        "provider": "cares",
                        "version": cares_lock["version"],
                        "status": "corrections-applied",
                        "upstreamArchiveSHA256": cares_lock["source"]["sha256"],
                        "patchSHA256": cares_lock["patchSHA256"],
                    }
                )
                + "\n",
                encoding="utf-8",
            )

            openssl_install = share_dir / "workerlet-provider-openssl.json"
            cares_install = share_dir / "workerlet-provider-cares.json"

            def record(prov, prep, out):
                res = subprocess.run(
                    [
                        sys.executable,
                        "-I",
                        "-B",
                        str(RECORDER),
                        "--provider",
                        prov,
                        "--preparation-report",
                        str(prep),
                        "--prefix",
                        str(prefix),
                        "--output",
                        str(out),
                    ],
                    capture_output=True,
                    text=True,
                    encoding="utf-8",
                    timeout=15,
                )
                self.assertEqual(res.returncode, 0, res.stderr)

            record("openssl", openssl_prep, openssl_install)
            record("cares", cares_prep, cares_install)

            src_dir = base / "cmake-src"
            build_dir = base / "cmake-build"
            src_dir.mkdir()
            (src_dir / "CMakeLists.txt").write_text(
                "\n".join(
                    [
                        "cmake_minimum_required(VERSION 3.20)",
                        "project(NativeProviderIncrementalControl NONE)",
                        'set(WORKERLET_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")',
                        'file(MAKE_DIRECTORY "${WORKERLET_GENERATED_DIR}")',
                        "add_custom_target(workerlet ALL)",
                        "add_custom_target(workerlet-core ALL)",
                        "add_custom_target(workerlet-compile ALL)",
                        "add_library(OpenSSL::Crypto STATIC IMPORTED)",
                        f'set_target_properties(OpenSSL::Crypto PROPERTIES IMPORTED_LOCATION "{crypto_lib.as_posix()}")',
                        "add_library(OpenSSL::SSL STATIC IMPORTED)",
                        f'set_target_properties(OpenSSL::SSL PROPERTIES IMPORTED_LOCATION "{ssl_lib.as_posix()}")',
                        "add_library(c-ares::cares STATIC IMPORTED)",
                        f'set_target_properties(c-ares::cares PROPERTIES IMPORTED_LOCATION "{cares_lib.as_posix()}")',
                        "add_library(c-ares::cares_static INTERFACE IMPORTED)",
                        "set_target_properties(c-ares::cares_static PROPERTIES INTERFACE_LINK_LIBRARIES c-ares::cares)",
                        f'set(OPENSSL_VERSION "{openssl_lock["version"]}")',
                        "set(WORKERLET_CARES_TARGET c-ares::cares_static)",
                        f'set(WORKERLET_CARES_PROVIDER_DIR "{inc_dir.as_posix()}")',
                        f'include("{ROOT.as_posix()}/cmake/NativeProviderMetadata.cmake")',
                        'install(CODE "',
                        "    execute_process(",
                        '        COMMAND \\"${CMAKE_COMMAND}\\"',
                        "            -DWORKERLET_SBOM_NAME=workerlet-0.4.0-incremental",
                        "            -DWORKERLET_SBOM_VERSION=0.4.0",
                        "            -DWORKERLET_SBOM_BUILD_ID=sha256:0000000000000000000000000000000000000000000000000000000000000000",
                        "            -DWORKERLET_SBOM_COMPAT_ID=sha256:1111111111111111111111111111111111111111111111111111111111111111",
                        "            -DWORKERLET_SBOM_COMMIT=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
                        "            -DWORKERLET_SBOM_COMMIT_DATE=2026-12-03T00:00:00Z",
                        "            -DWORKERLET_SBOM_QUICKJS=bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
                        "            -DWORKERLET_SBOM_OVERLAY_KEY=2222222222222222222222222222222222222222222222222222222222222222",
                        "            -DWORKERLET_SBOM_OVERLAY_MANIFEST=3333333333333333333333333333333333333333333333333333333333333333",
                        "            -DWORKERLET_SBOM_PREFIX=\\${CMAKE_INSTALL_PREFIX}",
                        f'            -P \\"{ROOT.as_posix()}/cmake/GeneratePackageArtifacts.cmake\\"',
                        "        RESULT_VARIABLE sbom_rc)",
                        '    if(NOT \\"\\${sbom_rc}\\" EQUAL 0)',
                        '        message(FATAL_ERROR \\"SBOM generation failed\\")',
                        "    endif()",
                        '")',
                    ]
                )
                + "\n",
                encoding="utf-8",
            )

            configure_cmd = [
                cmake_bin,
                "-S",
                str(src_dir),
                "-B",
                str(build_dir),
                f"-DWORKERLET_OPENSSL_PROVIDER_REPORT={openssl_install.as_posix()}",
                f"-DWORKERLET_CARES_PROVIDER_REPORT={cares_install.as_posix()}",
            ]
            if generator:
                configure_cmd.extend(["-G", generator])
            if make_program:
                configure_cmd.append(f"-DCMAKE_MAKE_PROGRAM={make_program}")

            # Step 1: configure once, build, and install initial artifacts.
            cfg = subprocess.run(
                configure_cmd, capture_output=True, text=True, encoding="utf-8", timeout=30
            )
            self.assertEqual(cfg.returncode, 0, cfg.stdout + cfg.stderr)

            def build(expected_error=None):
                result = subprocess.run(
                    [cmake_bin, "--build", str(build_dir)],
                    capture_output=True,
                    text=True,
                    encoding="utf-8",
                    timeout=30,
                )
                output = " ".join((result.stdout + result.stderr).split())
                if expected_error is None:
                    self.assertEqual(result.returncode, 0, output)
                else:
                    self.assertNotEqual(result.returncode, 0, output)
                    self.assertIn(expected_error, output)
                    self.assertIn("differs from built provider digest", output)

            def install_and_verify():
                destination = base / "install"
                result = subprocess.run(
                    [cmake_bin, "--install", str(build_dir), "--prefix", str(destination)],
                    capture_output=True,
                    text=True,
                    encoding="utf-8",
                    timeout=30,
                )
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                evidence = PROVIDERS.verify_release_providers(
                    destination,
                    ROOT,
                    platform,
                    openssl_install_report=openssl_install,
                    cares_install_report=cares_install,
                )
                for name, role, library in (
                    ("openssl", "crypto", crypto_lib),
                    ("openssl", "ssl", ssl_lib),
                    ("c-ares", "cares", cares_lib),
                ):
                    entries = evidence["nativeProviders"][name]["libraries"]
                    self.assertEqual(
                        next(x["sha256"] for x in entries if x["role"] == role),
                        hashlib.sha256(library.read_bytes()).hexdigest(),
                    )

            build()
            install_and_verify()
            # Normal reinstall: both installed bytes and report advance together.
            time.sleep(1.1)
            cares_lib.write_bytes(b"same-version c-ares reinstall\n")
            record("cares", cares_prep, cares_install)
            build()
            install_and_verify()
            # Leave generator timestamps intact. Only the one input under test may
            # cause the next ordinary build to reconfigure.
            for provider, role, library, prep, report in (
                ("cares", "cares", cares_lib, cares_prep, cares_install),
                ("openssl", "ssl", ssl_lib, openssl_prep, openssl_install),
                ("openssl", "crypto", crypto_lib, openssl_prep, openssl_install),
            ):
                with self.subTest(library=role):
                    name = "c-ares" if provider == "cares" else "openssl"
                    error = f"Linked {name} {role} library"
                    time.sleep(1.1)  # allow for second-resolution build timestamps
                    library.write_bytes(library.read_bytes() + b"reinstalled\n")
                    build(error)
                    record(provider, prep, report)
                    build()
                    install_and_verify()
                with self.subTest(report=role):
                    valid = report.read_bytes()
                    changed = json.loads(valid)
                    next(x for x in changed["libraries"] if x["role"] == role)["sha256"] = "0" * 64
                    time.sleep(1.1)
                    report.write_text(json.dumps(changed), encoding="utf-8")
                    build(error)
                    report.write_bytes(valid)
                    build()
                    install_and_verify()


if __name__ == "__main__":
    unittest.main()
