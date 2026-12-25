#!/usr/bin/env python3
"""Generate the fail-closed txiki.js upgrade evidence report."""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import re
import subprocess
import xml.etree.ElementTree as ET
from datetime import datetime, timezone
from pathlib import Path
from typing import Any


SCHEMA_VERSION = 1
WORKERD_PROFILE = "WORKERLET-WORKERD-v1.20261010.1-default-v2"
# An independent, version-bound boundary. A summary cannot add native failures
# or expand this set of retained standard results.
WORKERD_STANDARD_FAILURES = {
    "worker_wpt_html_webappapis_scripting_processing_model_2_unhandled_promise_rejections_promise_rejection_event_constructor_html",
    "worker_wpt_html_webappapis_scripting_processing_model_2_unhandled_promise_rejections_support_promise_rejection_events_js",
    "worker_wpt_webmessaging_MessagePort_initial_disabled_any_js",
    "worker_wpt_fetch_api_headers_headers_basic_any_js",
    "worker_wpt_fetch_api_headers_headers_errors_any_js",
}
WORKERD_ARGUMENTS = (
    "acceptance",
    "last_test",
    "registration",
    "gate",
    "context",
    "wpt_root",
    "ctest_exit_code",
)
REQUIRED_AUDIT_TESTS = {
    "txiki_vendor_patch_integrity",
    "txiki_overlay_audit_negative_controls",
    "txiki_overlay_key_canonicalization",
    "txiki_upgrade_report_contract_controls",
    "worker_binary_audit",
    "worker_binary_audit_negative_controls",
    "worker_global_surface",
    "worker_denies_public_native_module",
    "worker_denies_internal_native_module",
    "worker_denies_capability_manifest_modules",
    "wpt_metadata_manifest",
    "wpt_metadata_negative_controls",
}


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run(arguments: list[str], cwd: Path | None = None) -> str:
    result = subprocess.run(
        arguments,
        cwd=cwd,
        check=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )
    return result.stdout.strip()


def cache_values(path: Path) -> dict[str, str]:
    values: dict[str, str] = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        if not line or line.startswith(("#", "//")) or "=" not in line:
            continue
        key_type, value = line.split("=", 1)
        key = key_type.split(":", 1)[0]
        values[key] = value
    return values


def artifact(path: Path, root: Path) -> dict[str, Any]:
    try:
        display = str(path.resolve().relative_to(root.resolve()))
    except ValueError:
        display = str(path.resolve())
    return {
        "path": display,
        "bytes": path.stat().st_size,
        "sha256": sha256(path),
    }


def vendor_evidence(root: Path, build: Path) -> dict[str, Any]:
    vendor = root / "vendor/txiki.js"
    tag = run(
        ["git", "describe", "--tags", "--exact-match", "HEAD"],
        cwd=vendor,
    )
    commit = run(["git", "rev-parse", "HEAD"], cwd=vendor)
    status = run(
        [
            "git",
            "status",
            "--porcelain=v1",
            "--untracked-files=all",
            "--ignore-submodules=none",
        ],
        cwd=vendor,
    )
    if status:
        raise RuntimeError(f"vendor checkout is dirty:\n{status}")
    submodules = run(
        ["git", "submodule", "status", "--recursive"],
        cwd=vendor,
    ).splitlines()
    allowed_uninitialized = (
        " deps/quickjs/test262 ",
        " deps/libwebsockets/minimal-examples-lowlevel/api-tests/api-test-qpack/qifs ",
    )
    bad_submodules = [
        line
        for line in submodules
        if line.startswith(("+", "U"))
        or (line.startswith("-") and not any(tok in f" {line} " for tok in allowed_uninitialized))
    ]
    if bad_submodules:
        raise RuntimeError(f"vendor submodules are not pinned: {bad_submodules}")
    patches = sorted((root / "patches/txiki").glob("*.patch"))
    patch_records = [
        {"name": patch.name, "bytes": patch.stat().st_size, "sha256": sha256(patch)}
        for patch in patches
    ]
    stamp_path = build / "vendor-overlay/txiki.js/.workerlet-overlay-key"
    stamp_lines = stamp_path.read_text(encoding="utf-8").splitlines()
    if (
        len(stamp_lines) != 3
        or stamp_lines[0] != "schema=workerlet-txiki-overlay-stamp-v1"
        or not re.fullmatch(r"key=[0-9a-f]{64}", stamp_lines[1])
        or not re.fullmatch(r"manifest=[0-9a-f]{64}", stamp_lines[2])
    ):
        raise RuntimeError("invalid txiki overlay stamp")
    stamp_sha256 = sha256(stamp_path)
    # AuditTxikiVendor owns the pinned patch count and fresh sequential
    # application. Reuse the build's exact PrepareTxiki/git-apply semantics;
    # a second copy/patch implementation can silently disagree with the build.
    audit = run_vendor_audit(root, build, tag)
    after = [
        {"name": patch.name, "bytes": patch.stat().st_size, "sha256": sha256(patch)}
        for patch in sorted((root / "patches/txiki").glob("*.patch"))
    ]
    if after != patch_records or sha256(stamp_path) != stamp_sha256:
        raise RuntimeError("vendor patch inputs or overlay stamp changed during audit")
    return {
        "tag": tag,
        "commit": commit,
        "clean": True,
        "submodules": submodules,
        "patch_count": len(patch_records),
        "patches": patch_records,
        "combined_apply_check": "passed",
        "audit": audit,
        "overlay": {
            "key": stamp_lines[1].split("=", 1)[1],
            "manifest": stamp_lines[2].split("=", 1)[1],
            "stamp_sha256": stamp_sha256,
        },
    }


def run_vendor_audit(
    root: Path,
    build: Path,
    current_tag: str,
) -> dict[str, Any]:
    vendor_command = [
        "cmake",
        f"-DWORKERLET_TXIKI_VENDOR={root / 'vendor/txiki.js'}",
        f"-DWORKERLET_TXIKI_PATCH_DIR={root / 'patches/txiki'}",
        f"-DWORKERLET_TXIKI_EXPECTED_TAG={current_tag}",
        (
            f"-DWORKERLET_TXIKI_OVERLAY_STAMP={build / 'vendor-overlay/txiki.js/.workerlet-overlay-key'}"
        ),
        (f"-DWORKERLET_TXIKI_PREPARE_SCRIPT={root / 'cmake/PrepareTxiki.cmake'}"),
        # The audit applies the patch series to a fresh copy in this
        # scratch dir (mirroring the test registration, which passes
        # Testing/txiki-patch-probe).
        f"-DWORKERLET_TXIKI_PROBE_DIR={build / 'Testing/txiki-upgrade-probe'}",
        "-P",
        str(root / "cmake/AuditTxikiVendor.cmake"),
    ]
    return {
        "passed": True,
        "command": vendor_command,
        "output": run(vendor_command),
        "scripts": {
            name: sha256(root / "cmake" / name)
            for name in [
                "AuditTxikiVendor.cmake",
                "PrepareTxiki.cmake",
                "ComputeTxikiOverlayKey.cmake",
            ]
        },
    }


def run_cmake_audits(
    root: Path,
    build: Path,
    cache: dict[str, str],
    vendor_audit: dict[str, Any],
) -> dict[str, Any]:
    if vendor_audit.get("passed") is not True:
        raise RuntimeError("fresh vendor audit did not pass")
    restricted_command = [
        "cmake",
        f"-DWORKERLET_WORKER={build / 'workerlet-core'}",
        f"-DWORKERLET_TJS_ARCHIVE={build / 'txiki-build/libtjs_core.a'}",
        f"-DWORKERLET_NM={cache['CMAKE_NM']}",
        f"-DWORKERLET_AR={cache['CMAKE_AR']}",
        f"-DWORKERLET_EXPECT_LTO={cache['WORKERLET_ENABLE_LTO']}",
        "-P",
        str(root / "cmake/AuditRestrictedWorker.cmake"),
    ]
    return {
        "vendor_source_patch_overlay": vendor_audit,
        "restricted_worker_symbols": {
            "passed": True,
            "output": run(restricted_command),
        },
    }


def source_configuration(
    root: Path,
    build: Path,
    cache: dict[str, str],
) -> dict[str, Any]:
    expected = {
        "BUILD_TJS_RESTRICTED_CORE": "ON",
        "BUILD_WITH_FFI": "OFF",
        "BUILD_WITH_SQLITE": "ON",
        "WORKERLET_ENABLE_LTO": "ON",
        "WORKERLET_USE_MIMALLOC": "OFF",
    }
    actual = {key: cache.get(key) for key in expected}
    if actual != expected:
        raise RuntimeError(f"restricted Release configuration mismatch: {actual}")
    sources = [
        root / "src/worker/txiki_restricted_core.c",
        root / "src/worker/worker_binding_rpc.cc",
        root / "src/worker/worker_channels.cc",
        root / "src/worker/worker_lifecycle_reclaim.cc",
        root / "src/worker/worker_runtime.cc",
        root / "src/worker/worker_runtime_internal.h",
        root / "src/worker/worker_stream_pump.cc",
        root / "js/bootstrap.js",
        root / "js/profile-manifest.js",
        root / "docs/data/capability-manifest.json",
        build / "generated/bootstrap.js",
    ]
    return {
        "passed": True,
        "cache": actual,
        "source_artifacts": [artifact(path, root) for path in sources],
    }


def ctest_evidence(
    build: Path,
    junit_path: Path,
    compatibility: dict[str, Any] | None = None,
) -> dict[str, Any]:
    catalog = json.loads(run(["ctest", "--test-dir", str(build), "--show-only=json-v1"]))
    tests = catalog.get("tests")
    if not isinstance(tests, list) or not tests:
        raise RuntimeError("empty or invalid CTest catalog")
    names = [test.get("name") for test in tests]
    if any(not isinstance(name, str) or not name for name in names) or len(set(names)) != len(
        names
    ):
        raise RuntimeError("missing or duplicate CTest catalog names")
    registered = dict(zip(names, tests))
    if "wpt_conformance_not_configured" in registered:
        raise RuntimeError("full matrix was configured without pinned WPT")
    xml_root = ET.parse(junit_path).getroot()
    if xml_root.tag != "testsuite":
        raise RuntimeError("expected a complete CTest JUnit testsuite")
    elements = xml_root.findall("testcase")
    names = [case.get("name") for case in elements]
    if any(not name for name in names) or len(set(names)) != len(names):
        raise RuntimeError("missing or duplicate JUnit case names")
    cases = dict(zip(names, elements))
    missing = sorted(set(registered) - set(cases))
    extra = sorted(set(cases) - set(registered))
    if missing or extra:
        raise RuntimeError(f"JUnit/catalog mismatch: missing={missing}, extra={extra}")
    failed: list[str] = []
    skipped: list[str] = []
    passed: list[str] = []
    allowed_skips = {
        name
        for name, test in registered.items()
        if any(
            prop.get("name") == "SKIP_RETURN_CODE" and str(prop.get("value")) == "77"
            for prop in test.get("properties", [])
        )
    }
    for name, case in cases.items():
        failure = case.find("failure") is not None or case.find("error") is not None
        skip = case.find("skipped") is not None
        expected_status = "fail" if failure else "notrun" if skip else "run"
        if case.get("status") != expected_status or failure and skip:
            raise RuntimeError(f"contradictory or missing execution status: {name}")
        try:
            elapsed = float(case.attrib["time"])
        except (KeyError, ValueError) as error:
            raise RuntimeError(f"missing or invalid elapsed time: {name}") from error
        if not math.isfinite(elapsed) or elapsed < 0:
            raise RuntimeError(f"invalid elapsed time: {name}")
        if failure:
            failed.append(name)
        elif case.find("skipped") is not None:
            skipped.append(name)
        else:
            passed.append(name)
    counts = {"tests": len(cases), "failures": len(failed), "skipped": len(skipped), "disabled": 0}
    for key, count in counts.items():
        if xml_root.get(key) != str(count):
            raise RuntimeError(f"JUnit summary disagrees with executed cases: {key}")
    unexpected_skips = sorted(set(skipped) - allowed_skips)
    if unexpected_skips or failed and compatibility is None:
        raise RuntimeError(f"full matrix failed={failed}, unexpected_skips={unexpected_skips}")
    if compatibility is not None:
        flags = {
            "complete": True,
            "compatibilityQualified": True,
            "standardsConformanceClaimed": True,
            "ordinarySuitePassed": True,
            "privilegedSandboxAndOtherHostedJobsStillMandatory": True,
        }
        if (
            compatibility.get("schema") != "workerlet-workerd-release-replay-v1"
            or compatibility.get("profile") != WORKERD_PROFILE
            or any(compatibility.get(k) is not v for k, v in flags.items())
        ):
            raise RuntimeError("complete versioned workerd replay is required")
        if failed:
            raise RuntimeError("compatible report permits zero ordinary-suite failures")
        if compatibility.get("registration") != catalog:
            raise RuntimeError(
                "workerd replay and upgrade report must use the same complete catalog"
            )
        if (
            compatibility.get("junitSHA256") != sha256(junit_path)
            or Path(compatibility.get("junit", "")).resolve() != junit_path.resolve()
            or Path(compatibility.get("build", "")).resolve() != build.resolve()
        ):
            raise RuntimeError("workerd replay must bind the same actual build and raw JUnit")
        ordinary = compatibility.get("ordinary", {})
        if (
            ordinary.get("selected") != len(cases)
            or ordinary.get("failed") != sorted(failed)
            or sorted(ordinary.get("skipped", [])) != sorted(skipped)
        ):
            raise RuntimeError("workerd replay must retain every actual failed and skipped case")
    missing_audits = sorted(REQUIRED_AUDIT_TESTS - set(passed))
    if missing_audits:
        raise RuntimeError(f"required audit tests did not pass: {missing_audits}")
    wpt = sorted(name for name in registered if name.startswith("worker_wpt_"))
    if len(wpt) < 80:
        raise RuntimeError(f"expected fixed WPT matrix, found {len(wpt)} tests")
    return {
        "catalog_sha256": hashlib.sha256(json.dumps(catalog, sort_keys=True).encode()).hexdigest(),
        "junit": {
            "path": str(junit_path.resolve()),
            "sha256": sha256(junit_path),
        },
        "registered": len(registered),
        "passed": len(passed),
        "passed_tests": sorted(passed),
        "skipped": sorted(skipped),
        "allowed_environment_skips": sorted(allowed_skips),
        "failed": sorted(failed),
        "ordinary_suite_passed": not failed,
        **(
            {
                "compatibility_evidence": {
                    k: v for k, v in compatibility.items() if k != "registration"
                }
            }
            if compatibility is not None
            else {}
        ),
        "wpt_files": len(wpt),
        "required_audit_tests": sorted(REQUIRED_AUDIT_TESTS),
    }


def deviations(root: Path, baseline: dict[str, Any]) -> dict[str, Any]:
    path = root / "docs/reference/web-conformance.md"
    current: dict[str, str] = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        if not line.startswith("| WORKERLET-D"):
            continue
        cells = [cell.strip() for cell in line.split("|")[1:-1]]
        current[cells[0]] = cells[2]
    previous = baseline["conformance_deviations"]
    added = {key: current[key] for key in sorted(set(current) - set(previous))}
    removed = {key: previous[key] for key in sorted(set(previous) - set(current))}
    changed = {
        key: {"before": previous[key], "after": current[key]}
        for key in sorted(set(previous) & set(current))
        if previous[key] != current[key]
    }
    return {
        "source_sha256": sha256(path),
        "current": current,
        "diff": {
            "added": added,
            "removed": removed,
            "changed": changed,
        },
        "unchanged": not added and not removed and not changed,
    }


def surface_inventory(root: Path) -> dict[str, Any]:
    profile_path = root / "js/profile-manifest.js"
    profile_text = profile_path.read_text(encoding="utf-8")
    profile_match = re.search(r"profileId\s*=\s*'([^']+)'", profile_text)
    block_match = re.search(
        r"\bprofileGlobalNames\s*=\s*Object\s*\.\s*freeze\s*\(\s*"
        r"\[(.*?)\]\s*\.\s*sort\s*\(\s*\)\s*,?\s*\)",
        profile_text,
        re.DOTALL,
    )
    if not profile_match or not block_match:
        raise RuntimeError("cannot parse profile manifest")
    globals_block = block_match.group(1)
    # Accept source formatting, not arbitrary JavaScript expressions. Never
    # silently omit dynamic/spread elements from the claimed public surface.
    if not re.fullmatch(r"\s*'[^'\\\r\n]+'(?:\s*,\s*'[^'\\\r\n]+')*\s*,?\s*", globals_block):
        raise RuntimeError("profile globals must be a nonempty static string array")
    globals_list = re.findall(r"'([^']+)'", globals_block)
    if len(globals_list) != len(set(globals_list)):
        raise RuntimeError("duplicate profile globals")

    capability_path = root / "docs/data/capability-manifest.json"
    capability = json.loads(capability_path.read_text(encoding="utf-8"))
    native_path = root / "src/worker/txiki_restricted_core.c"
    native_text = native_path.read_text(encoding="utf-8")
    native_helpers = sorted(set(re.findall(r"\bworkerlet_[a-z0-9_]+(?=\s*\()", native_text)))
    if not native_helpers:
        raise RuntimeError("restricted native helper inventory is empty")
    return {
        "profile": profile_match.group(1),
        "globals": {
            "count": len(globals_list),
            "names": sorted(globals_list),
            "manifest_sha256": sha256(profile_path),
            "contract_test": "worker_global_surface",
        },
        "modules": {
            "application_visible": capability["modules"]["built_and_available"],
            "known_not_built": capability["modules"]["known_but_not_built"],
            "permanently_forbidden": capability["modules"]["permanently_forbidden"],
            "manifest_sha256": sha256(capability_path),
            "contract_tests": [
                "worker_denies_public_native_module",
                "worker_denies_internal_native_module",
                "worker_denies_capability_manifest_modules",
                "worker_global_surface",
            ],
        },
        "native": {
            "restricted_helper_count": len(native_helpers),
            "restricted_helpers": native_helpers,
            "source_sha256": sha256(native_path),
            "application_native_module": {
                "specifier": "workerlet:permissions",
                "exports": ["permissions"],
                "methods": ["permissions.query"],
            },
            "bootstrap_only_module": "tjs:internal/core",
        },
    }


def render_report(document: dict[str, Any]) -> str:
    tests = document["tests"]
    deviation = document["conformance"]["deviations"]
    inventory = document["surface_inventory"]
    return "\n".join(
        [
            "# txiki.js upgrade qualification report",
            "",
            f"> Generated at: {document['generated_at']}",
            f"> Vendor: `{document['vendor']['tag']}` / `{document['vendor']['commit']}`",
            "",
            "## Outcome",
            "",
            (
                "The workerd version compatibility and Web Standards checks passed with zero ordinary-suite failures. "
                "The complete reference and context evidence was rechecked. The privileged matrix and remaining hosted jobs must still pass."
                if tests.get("compatibility_evidence")
                else "Qualification passed. The JSON report records the vendor revision, patches, overlay, restricted sources and symbols, "
                "full test matrix, changes in conformance deviations, and runtime API inventory."
            ),
            "",
            "## Tests",
            "",
            f"- Registered: {tests['registered']}",
            f"- Passed: {tests['passed']}",
            f"- Original failures: {len(tests['failed'])} ({', '.join(tests['failed']) or 'none'})",
            f"- Environment-dependent skips: {len(tests['skipped'])} ({', '.join(tests['skipped']) or 'none'})",
            f"- Pinned WPT files: {tests['wpt_files']}",
            "",
            "## Conformance and API inventory",
            "",
            f"- Deviations: {len(deviation['current'])} relative to the baseline ("
            f"{'unchanged' if deviation['unchanged'] else 'changed, see the JSON diff'}).",
            f"- Globals: {inventory['globals']['count']}. The `worker_global_surface` test checks the exact set.",
            f"- Application-visible native modules: {', '.join(inventory['modules']['application_visible'])}.",
            f"- Restricted native helpers: {inventory['native']['restricted_helper_count']}.",
            "",
            "The accompanying JSON file contains the hashes, patch list, audit output, "
            "complete global, module and native inventories, and JUnit summary.",
            "",
        ]
    )


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser()
    parser.add_argument("--source-root", type=Path, required=True)
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--junit", type=Path, required=True)
    parser.add_argument("--baseline", type=Path, required=True)
    parser.add_argument("--output-json", type=Path, required=True)
    parser.add_argument("--output-md", type=Path, required=True)
    for name in WORKERD_ARGUMENTS:
        parser.add_argument("--workerd-" + name.replace("_", "-"), type=Path)
    parser.add_argument("--node-executable", type=Path)
    parser.add_argument("--workerd-python", type=Path)
    return parser.parse_args()


def compatible_release_evidence(
    args: argparse.Namespace, root: Path, build: Path, cache: dict[str, str]
) -> dict[str, Any] | None:
    values = {name: getattr(args, "workerd_" + name, None) for name in WORKERD_ARGUMENTS}
    if not values["acceptance"]:
        if any(values.values()) or getattr(args, "workerd_python", None):
            raise RuntimeError("workerd evidence inputs require explicit --workerd-acceptance")
        return None
    if any(value is None for value in values.values()):
        raise RuntimeError("compatible reports require every original workerd evidence input")
    node = getattr(args, "node_executable", None) or cache.get("WORKERLET_HOST_TEST_NODE")
    if not node or not Path(node).is_file():
        raise RuntimeError("compatible reports require the configured Node executable")
    helper = Path(__file__).with_name("replay-workerd-release-acceptance.mjs")
    command = [
        str(node),
        str(helper),
        "--source-root",
        str(root),
        "--build",
        str(build),
        "--junit",
        str(args.junit.resolve()),
    ]
    for name, file in values.items():
        command.extend(["--" + name.replace("_", "-"), str(file.resolve())])
    python = getattr(args, "workerd_python", None)
    if python:
        command.extend(["--python", str(python)])
    try:
        result = json.loads(run(command))
    except subprocess.CalledProcessError as error:
        raise RuntimeError(
            "workerd acceptance replay failed: " + str(error.output)[-12000:]
        ) from error
    if result.get("sourceRoot") != str(root) or result.get("build") != str(build):
        raise RuntimeError("workerd replay must bind the requested source and build")
    return result


def collect_report(args: argparse.Namespace) -> dict[str, Any]:
    root = args.source_root.resolve()
    build = args.build_dir.resolve()
    cache = cache_values(build / "CMakeCache.txt")
    baseline = json.loads(args.baseline.read_text(encoding="utf-8"))
    compatibility = compatible_release_evidence(args, root, build, cache)
    vendor = vendor_evidence(root, build)
    document: dict[str, Any] = {
        "schema_version": 2 if compatibility is not None else SCHEMA_VERSION,
        "state": "complete",
        "generated_at": datetime.now(timezone.utc).isoformat(),
        "baseline": {
            "path": str(args.baseline),
            "sha256": sha256(args.baseline),
        },
        "vendor": vendor,
        "restricted_source": source_configuration(root, build, cache),
        "audits": run_cmake_audits(root, build, cache, vendor["audit"]),
        "tests": ctest_evidence(build, args.junit, compatibility),
        "conformance": {
            "deviations": deviations(root, baseline),
            "wpt_manifest": artifact(root / "tests/wpt/manifest.json", root),
        },
        "surface_inventory": surface_inventory(root),
        "artifacts": {
            "worker": artifact(build / "workerlet-core", root),
            "tjs_archive": artifact(build / "txiki-build/libtjs_core.a", root),
            "runtime_archive": artifact(build / "libworkerlet_runtime.a", root),
        },
    }
    expected_vendor = baseline["vendor"]
    document["vendor"]["baseline_diff"] = {
        "tag_changed": document["vendor"]["tag"] != expected_vendor["tag"],
        "commit_changed": (document["vendor"]["commit"] != expected_vendor["commit"]),
    }
    return document


def write_document(args: argparse.Namespace, document: dict[str, Any]) -> None:
    for path in [args.output_json, args.output_md]:
        path.parent.mkdir(parents=True, exist_ok=True)
    args.output_json.write_text(
        json.dumps(document, indent=2, sort_keys=True) + "\n",
        encoding="utf-8",
    )
    text = (
        render_report(document)
        if document["state"] == "complete"
        else (
            "# Incomplete txiki.js upgrade report\n\n"
            f"State: {document['state']}.\n\n{document.get('error', 'Qualification is still running.')}\n"
        )
    )
    args.output_md.write_text(text, encoding="utf-8")


def main() -> None:
    args = parse_args()
    outputs = [args.output_json.resolve(), args.output_md.resolve()]
    inputs = {
        args.junit.resolve(),
        args.baseline.resolve(),
        (args.build_dir / "CMakeCache.txt").resolve(),
        Path(__file__).resolve(),
    }
    inputs.add(Path(__file__).with_name("replay-workerd-release-acceptance.mjs").resolve())
    for name in WORKERD_ARGUMENTS:
        value = getattr(args, "workerd_" + name, None)
        if value is not None:
            inputs.add(value.resolve())
    protected_trees = [getattr(args, "workerd_" + name, None) for name in ("gate", "wpt_root")]
    if (
        outputs[0] == outputs[1]
        or any(path in inputs or path.is_dir() for path in outputs)
        or any(
            path.is_relative_to(tree.resolve())
            for path in outputs
            for tree in protected_trees
            if tree is not None
        )
    ):
        raise RuntimeError("report outputs must be distinct files and cannot replace report inputs")
    status = {
        "schema_version": SCHEMA_VERSION,
        "state": "incomplete",
        "generated_at": datetime.now(timezone.utc).isoformat(),
    }
    # A failed attempt must not leave an earlier successful report at the
    # requested output paths. Keep a concrete failed/incomplete artifact.
    write_document(args, status)
    try:
        document = collect_report(args)
    except Exception as error:
        write_document(
            args, {**status, "state": "failed", "error": f"{type(error).__name__}: {error}"}
        )
        raise
    write_document(args, document)


if __name__ == "__main__":
    main()
