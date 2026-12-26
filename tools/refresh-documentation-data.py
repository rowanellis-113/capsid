#!/usr/bin/env python3
"""Derive reader-facing status from committed source locks and captured evidence.

Does not contact GitHub, run a benchmark, qualify binaries, or change historical
records. Refresh release-status.json through a separately reviewed read-only
capture before regenerating. --check is the CI/read-only consistency mode.
"""

import argparse
import hashlib
import importlib.util
import json
import re
import subprocess
import sys
from pathlib import Path


def load(path):
    return json.loads(path.read_text(encoding="utf-8"))


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def derive(root):
    release = load(root / "docs/data/release-status.json")
    published = (
        release["prerelease"] if release.get("prerelease") is not None else release["stable"]
    )
    github_latest = release["githubLatest"]
    publication_path = published["publicationEvidence"]
    publication = load(root / publication_path)
    wpt = load(root / "tests/wpt/manifest.json")
    reference = load(root / "tests/wpt/workerd-default-profile-v2.json")
    capability = load(root / "docs/data/capability-manifest.json")
    baseline = load(root / "docs/data/txiki-upgrade-baseline.json")
    review_path = "docs/data/performance-review-v070.json"
    review = load(root / review_path)
    measured_source = load(root / review["measuredSourceManifest"])
    header = (root / "include/workerlet/runtime.h").read_text(encoding="utf-8")
    protocol = (root / "src/common/protocol.h").read_text(encoding="utf-8")
    cmake = (root / "CMakeLists.txt").read_text(encoding="utf-8")
    version = re.search(r"\bVERSION\s+([0-9]+\.[0-9]+\.[0-9]+)", cmake)[1]
    abi = int(re.search(r"#define WORKERLET_ABI_VERSION\s+(\d+)", header)[1])
    wire = int(re.search(r"\bkVersion\s*=\s*(\d+)", protocol)[1])
    assert release["readOnly"] is True and release["noReleaseOrTagMutation"] is True
    assert publication["published"] and publication["allRequiredCiGatesAndNativePackagesPassed"]
    assert publication["productCheckout"] == published["sourceCommit"]
    assert publication["productTree"] == published["sourceTree"]
    for key in ("tag", "releaseId", "draft", "prerelease", "githubLatest", "assets"):
        assert publication[key] == published[key], (
            f"release capture differs from verified publication: {key}"
        )
    assert published["draft"] is False and len(published["assets"]) == 23
    assert published["githubLatest"] == (github_latest["tag"] == published["tag"])
    assert not (published["prerelease"] and published["githubLatest"])
    assert abi == 8 and wire == 4
    # Bind the API/source description to its declared release, rather than just
    # relabeling a changed runtime tree with the old qualified commit.
    source_paths = ["src", "include", "js", "patches", "cmake", "CMakeLists.txt", "vendor"]
    source_manifest = load(root / "docs/data/runtime-source-manifest.json")
    assert source_manifest["schema"] == 2
    assert source_manifest["sourceCommit"] == publication["productCheckout"]
    assert source_manifest["sourceTree"] == publication["productTree"]
    checkout = source_manifest["checkout"]
    if checkout["kind"] == "runtime-feature-successor":
        assert re.fullmatch(r"0\.[3-7]\.\d+", version)
    elif checkout["kind"] == "engine-integration-successor":
        assert re.fullmatch(r"0\.3\.\d+", version)
    else:
        assert version == published["runtimeVersion"]
    assert checkout["kind"] in {
        "docs-successor",
        "formatting-successor",
        "packaging-successor",
        "test-harness-successor",
        "runtime-optimization-successor",
        "engine-integration-successor",
        "runtime-feature-successor",
    }
    assert checkout["baseCommit"] == publication["productCheckout"]
    assert checkout["releaseQualificationInherited"] is False
    qualified_files = source_manifest["qualifiedReleaseFiles"]
    current_files = source_manifest["files"]
    declared_build_changes = checkout.get("buildInputChanges", {})
    declared_runtime_changes = checkout.get("runtimeInputChanges", {})
    declared_vendor_patch_changes = checkout.get("vendorPatchChanges", {})
    if checkout["kind"] in {"docs-successor", "formatting-successor"}:
        assert not declared_build_changes, "docs/formatting cannot change build inputs"
        assert not declared_runtime_changes, "docs/formatting cannot change runtime inputs"
        assert not declared_vendor_patch_changes, (
            "docs/formatting cannot change vendor/patch inputs"
        )
    elif checkout["kind"] == "runtime-optimization-successor":
        assert not declared_build_changes, "runtime JS optimization cannot change build inputs"
        assert not declared_vendor_patch_changes, (
            "runtime JS optimization cannot change vendor/patch inputs"
        )
        assert declared_runtime_changes, (
            "runtime-optimization-successor requires explicit runtimeInputChanges"
        )
        assert all(name.startswith("js/") for name in declared_runtime_changes), (
            "runtime-optimization-successor scope is restricted to js/ hot-path files"
        )
        assert checkout.get("changeScope"), "runtime optimization scope must be described"
    elif checkout["kind"] == "engine-integration-successor":
        assert declared_vendor_patch_changes, (
            "engine-integration-successor requires explicit vendorPatchChanges"
        )
        assert declared_build_changes, (
            "engine-integration-successor requires explicit buildInputChanges"
        )
        assert checkout.get("changeScope"), "engine integration scope must be described"
    elif checkout["kind"] == "runtime-feature-successor":
        assert declared_runtime_changes, (
            "runtime-feature-successor requires explicit runtimeInputChanges"
        )
        assert checkout.get("changeScope"), "runtime feature scope must be described"
    elif checkout["kind"] == "test-harness-successor":
        assert not declared_runtime_changes, "test harness changes cannot change runtime inputs"
        assert not declared_vendor_patch_changes, (
            "test harness changes cannot change vendor/patch inputs"
        )
        assert set(declared_build_changes) == {"cmake/build_tests.cmake"}, (
            "test harness changes are restricted to cmake/build_tests.cmake"
        )
        assert checkout.get("changeScope"), "test harness scope must be described separately"
    else:
        assert not declared_runtime_changes, "packaging cannot change runtime inputs"
        assert not declared_vendor_patch_changes, "packaging cannot change vendor/patch inputs"
        assert set(declared_build_changes) == {
            "cmake/workerlet-package.cmake",
            "cmake/workerlet-package-platform.cmake",
            "cmake/build_tests.cmake",
        }, "packaging changes require their explicit reviewed build-input scope"
        assert checkout.get("changeScope"), "packaging scope must be described separately"
    declared_all = (
        set(declared_build_changes)
        | set(declared_runtime_changes)
        | set(declared_vendor_patch_changes)
    )
    added_files = declared_all - set(qualified_files)
    removed_files = {
        name
        for name in declared_all & set(qualified_files)
        if (
            declared_build_changes.get(name)
            or declared_runtime_changes.get(name)
            or declared_vendor_patch_changes.get(name)
        ).get("currentGitObject")
        is None
    }
    assert current_files.keys() == (qualified_files.keys() | added_files) - removed_files
    actual_build_changes = set()
    actual_runtime_changes = set()
    actual_vendor_patch_changes = set()
    for name in removed_files:
        original = qualified_files[name]
        expected_decl = {
            "qualifiedGitObject": original["gitObject"],
            "currentGitObject": None,
        }
        if name.startswith(("patches/", "vendor/")):
            assert checkout["kind"] in {
                "engine-integration-successor",
                "runtime-feature-successor",
            }, "locked vendor/patch input removed"
            actual_vendor_patch_changes.add(name)
            assert declared_vendor_patch_changes.get(name) == expected_decl, (
                "vendor/patch removal differs from its reviewed change declaration"
            )
        elif name == "CMakeLists.txt" or name.startswith("cmake/"):
            actual_build_changes.add(name)
            assert declared_build_changes.get(name) == expected_decl, (
                "build input removal differs from its reviewed change declaration"
            )
        else:
            actual_runtime_changes.add(name)
            assert declared_runtime_changes.get(name) == expected_decl, (
                "runtime input removal differs from its reviewed change declaration"
            )
    for name, current in current_files.items():
        original = qualified_files.get(name)
        if original is not None:
            assert current["mode"] == original["mode"]
        if name.startswith(("patches/", "vendor/")):
            if current != original:
                assert checkout["kind"] in {
                    "engine-integration-successor",
                    "runtime-feature-successor",
                }, "locked vendor/patch input changed"
                actual_vendor_patch_changes.add(name)
                assert declared_vendor_patch_changes.get(name) == {
                    "qualifiedGitObject": original["gitObject"] if original else None,
                    "currentGitObject": current["gitObject"],
                }, "vendor/patch input differs from its reviewed change declaration"
        elif name == "CMakeLists.txt" or name.startswith("cmake/"):
            if current != original:
                actual_build_changes.add(name)
                assert declared_build_changes.get(name) == {
                    "qualifiedGitObject": original["gitObject"] if original else None,
                    "currentGitObject": current["gitObject"],
                }, "build input differs from its reviewed change declaration"
        elif current != original:
            actual_runtime_changes.add(name)
            assert declared_runtime_changes.get(name) == {
                "qualifiedGitObject": original["gitObject"] if original else None,
                "currentGitObject": current["gitObject"],
            }, "runtime input differs from its reviewed change declaration"
    assert actual_build_changes == set(declared_build_changes)
    assert actual_runtime_changes == set(declared_runtime_changes)
    assert actual_vendor_patch_changes == set(declared_vendor_patch_changes)
    entries = subprocess.check_output(
        ["git", "-C", str(root), "ls-files", "--stage", "-z", "--", *source_paths]
    ).decode("utf-8")
    current_entries = {}
    for record in entries.split("\0"):
        if record:
            fields, name = record.split("\t", 1)
            mode, oid, stage = fields.split()
            assert stage == "0", "unmerged runtime input"
            current_entries[name] = (mode, oid)
    assert current_entries == {
        name: (entry["mode"], entry["gitObject"])
        for name, entry in source_manifest["files"].items()
    }, "indexed runtime inputs differ from the reviewed development snapshot"
    check = subprocess.run(
        ["git", "-C", str(root), "diff", "--quiet", "--", *source_paths], check=False
    )
    assert check.returncode == 0, (
        "working runtime inputs changed; update the qualification boundary explicitly"
    )
    sys.path.insert(0, str(root / "bench"))
    spec = importlib.util.spec_from_file_location(
        "documentation_perf_collector", root / "bench/collect-perf-point.py"
    )
    collector = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(collector)
    history = collector.load_existing(root / "perf-site/data.js")
    points = [p for p in history["points"] if p.get("verification", {}).get("status") == "verified"]
    assert points, "no validated measurement point to describe"
    point = max(points, key=lambda p: (p["date"], p["version"]))
    assert (
        review["wholeLocalSessionAccepted"] and review["productCheckout"] == point["git"]["commit"]
    )
    assert review["session"] == point["verification"]["session"]
    assert review["sourceTag"] == point["git"]["tag"] == measured_source["sourceTag"]
    assert measured_source["sourceCommit"] == point["git"]["commit"]
    assert measured_source["sourceTree"] == review["productTree"]
    assert measured_source["checkoutClean"] is True
    assert measured_source["gitEntries"] == review["measuredSourceFilesVerified"]
    assert review["pointVersion"] == point["version"] and review["pointRelease"] == point["release"]
    assert review["evidenceFiles"] == len(point["evidence"])
    assert review["measurementBuild"] == "local-rebuild"
    assert set(review["lanes"]) == set(point["verification"]["archives"])
    for lane, receipt in review["lanes"].items():
        prefix = point["verification"]["archives"][lane] + "/"
        assert receipt["passed"] and receipt["evidenceFiles"] == sum(
            path.startswith(prefix) for path in point["evidence"]
        )
    comparison = review["matchedComparison"]
    assert comparison["profile"] == "observation" and not comparison["publicationEligible"]
    serving = point["origins"]["qps"]
    assert comparison["protocol"] == serving["protocol"]
    assert comparison["bundleSHA256"] == serving["fixtures"]["qps-worker.mjs"]["sha256"]
    binaries = serving["observedBinarySHA256"]
    assert comparison["loadgenSHA256"] == binaries["loadgen"]
    earlier, candidate = comparison["runs"]
    bin_keys = (
        ("workerlet", "workerlet-core", "loadgen")
        if "workerlet" in binaries
        else ("capsid-host", "capsid-worker", "loadgen")
    )
    assert candidate["observedBinarySHA256"] == {name: binaries[name] for name in bin_keys}
    assert candidate["commit"] == point["git"]["commit"]
    assert candidate["version"] == point["version"]
    assert any(
        p["git"]["commit"] == earlier["commit"] and p["version"] == earlier["version"]
        for p in points
    )
    stack_key = "workerlet" if "workerlet" in point["qps"]["lowLoadPssMb"] else "capsid"
    workloads = {cell["workload"] for cell in point["qps"]["cells"] if cell["stack"] == stack_key}
    for run in comparison["runs"]:
        assert run["observedBinarySHA256"]["loadgen"] == comparison["loadgenSHA256"]
        assert set(run["workloads"]) == workloads
        for cell in run["workloads"].values():
            rounds = sorted(cell["qpsByRound"])
            assert len(rounds) == comparison["protocol"]["rounds"] == 5
            assert round(rounds[2], 1) == cell["medianQps"]
    assert review["publishedReleaseAssetsMeasured"] is False
    matches_published_source = (
        point["git"]["commit"] == published["sourceCommit"]
        and point["git"]["tag"] == published["tag"]
        and measured_source["sourceTree"] == published["sourceTree"]
    )
    assert reference["wpt"]["commit"] == wpt["commit"]
    conflicts = [
        {"path": row["path"], "subtests": row["total"], "recordedConflicts": len(row["failures"])}
        for row in reference["conflicts"]
    ]
    runtime = {
        "sourceCommit": publication["productCheckout"],
        "sourceTree": publication["productTree"],
        "version": version,
        "publicAbi": abi,
        "defaultWireVersion": wire,
        "negotiatedWireVersion": 4,
        "txiki": baseline["vendor"],
        "quickjsCommit": baseline["quickjs"]["commit"],
        "sdkPatchCount": len(list((root / "patches/txiki").glob("*.patch"))),
        "userModules": capability["modules"]["built_and_available"],
        "capabilityPolicyVersion": capability["policy_version"],
        "headerSHA256": source_manifest["qualifiedReleaseDigests"]["headerSHA256"],
        "protocolSHA256": source_manifest["qualifiedReleaseDigests"]["protocolSHA256"],
        "sourceScope": f"qualified {published['channel']} interface baseline ({published['tag']}); "
        + (
            "current checkout has declared engine, build, and runtime changes"
            if actual_vendor_patch_changes
            else (
                "current checkout has declared build and runtime changes"
                if actual_runtime_changes and actual_build_changes
                else (
                    "current checkout has declared JS runtime changes"
                    if actual_runtime_changes
                    and checkout["kind"] == "runtime-optimization-successor"
                    else (
                        "current checkout has declared runtime changes"
                        if actual_runtime_changes
                        else "current checkout runtime inputs match"
                    )
                )
            )
        ),
        "sourceManifest": "docs/data/runtime-source-manifest.json",
        "appPidLimitFieldEnforced": False,
    }
    qps = {
        cell["workload"]: cell["qps"]
        for cell in point["qps"]["cells"]
        if cell["stack"] == stack_key
    }
    status = {
        "schema": 1,
        "asOfUTC": release["observedAtUTC"],
        "developmentBranch": checkout.get("branch", release["developmentBranch"]),
        "sourceChangeScope": checkout.get(
            "changeScope",
            "mechanical source formatting and development tooling; no new runtime binary qualification",
        ),
        "checkout": {
            **checkout,
            "headerSHA256": hashlib.sha256(header.encode("utf-8")).hexdigest(),
            "protocolSHA256": hashlib.sha256(protocol.encode("utf-8")).hexdigest(),
            "inputManifest": "docs/data/runtime-source-manifest.json",
        },
        "stable": release["stable"],
        "githubLatest": github_latest,
        "prerelease": release.get("prerelease"),
        "runtime": runtime,
        "qualification": {
            "sourceCommit": publication["productCheckout"],
            "sourceFiles": publication["sourceFileCount"],
            "allRequiredCiGatesAndNativePackagesPassed": publication[
                "allRequiredCiGatesAndNativePackagesPassed"
            ],
            "sourceQualificationRuns": publication["sourceQualificationRuns"],
            "ordinarySuitePassed": publication["ordinarySuitePassed"],
            "standardsConformanceClaimed": publication["standardsConformanceClaimed"],
            "evidence": publication_path,
        },
        "conformance": {
            "profile": wpt["profile"],
            "wptCommit": wpt["commit"],
            "executedFiles": len(wpt["executedProfile"]),
            "referenceProfile": reference["id"],
            "rawFailingFiles": conflicts,
            "standardsConformanceClaimed": False,
        },
        "performance": {
            "date": point["date"],
            "sourceCommit": point["git"]["commit"],
            "sourceTree": review["productTree"],
            "sourceTag": point["git"]["tag"],
            "archiveReleaseLabel": point["release"],
            "displayLabel": f"{point['release']} local rebuild · {point['git']['commit'][:7]}",
            "measurementBuild": review["measurementBuild"],
            "matchesPublishedReleaseSource": matches_published_source,
            "representsPublishedRelease": review["publishedReleaseAssetsMeasured"],
            "publishedReleasePerformanceMeasured": review["publishedReleaseAssetsMeasured"]
            and matches_published_source,
            "session": point["verification"]["session"],
            "machine": point["machine"],
            "cpuSet": point["origins"]["cold-start"]["protocol"]["sutCpuSet"],
            "physicalHostExclusivityClaimed": not review[
                "physicalWindowsHostExclusivityNotClaimed"
            ],
            "contract": point["verification"]["contract"],
            "evidenceFiles": len(point["evidence"]),
            "qps": qps,
            "lowLoadPssMiB": point["qps"]["lowLoadPssMb"][stack_key],
            "servingPssMiB": point["qps"]["servingPssMb"][stack_key],
            "density": point["density"][stack_key],
            "independentReview": review_path,
            "servingResponsesChecked": review["servingResponsesChecked"],
            "matchedComparison": comparison,
            "sourceBytes": review["sourceBytes"],
            "build": review["build"],
            "measuredSourceManifest": review["measuredSourceManifest"],
        },
        "historicalPerformancePoints": [
            {
                "version": p["version"],
                "release": p.get("release"),
                "date": p["date"],
                "status": p.get("verification", {}).get(
                    "status", "unverified-historical-observation"
                ),
            }
            for p in history["points"]
            if p is not point
        ],
    }
    return status, point


def application_density(root, run, point):
    """Keep this fixed-count observation outside the release-lane archive."""
    from app_density_report import summarize, trial_name
    from app_density_workload import HISTORICAL_STACKS, STACKS, WARM, duration, trials

    path = root / "docs/data/app-density-v070.json"
    if run is not None:
        subprocess.run(
            [sys.executable, "-B", str(root / "bench/app-density.py"), "--verify", str(run)],
            check=True,
        )
        manifest = load(run / "manifest.json")
        summary = load(run / "summary.json")
        if manifest["smoke"] or manifest["publicationEligible"]:
            raise ValueError("App density charts require a full independent application run")
        snapshot = {
            "version": point["version"],
            "commit": point["git"]["commit"],
            "protocol": manifest["protocol"],
            "publicationEligible": False,
            "manifestSHA256": summary["manifestSHA256"],
            "inputs": {
                name: manifest[name]
                for name in (
                    "startedUTC",
                    "system",
                    "seconds",
                    "serviceCPUs",
                    "clientCPUs",
                    "workerd",
                    "esbuild",
                    "binarySHA256",
                    "routerSHA256",
                )
            },
            "trials": summary["trials"],
        }
    else:
        snapshot = load(path)

    assert snapshot["version"] == point["version"] and snapshot["commit"] == point["git"]["commit"]
    assert (
        snapshot["protocol"] == "independent-apps-v1" and snapshot["publicationEligible"] is False
    )
    inputs = snapshot["inputs"]
    origin = point["origins"]["density"]
    if inputs["binarySHA256"] != origin["observedBinarySHA256"]:
        raise ValueError("App density binaries differ from the verified release density run")
    assert inputs["seconds"] == duration(False)
    if inputs["serviceCPUs"] != [0, 1, 2, 3] or inputs["clientCPUs"] != [4, 5, 6, 7]:
        raise ValueError("The v0.7.0 charts use CPUs 0–3 for service and 4–7 for traffic")
    rows = snapshot["trials"]
    trial_stacks = HISTORICAL_STACKS if any(r.get("stack") == "capsid" for r in rows) else STACKS
    for row, key in zip(rows, trials(False, stacks=trial_stacks), strict=True):
        count, number, _, stack = key
        assert row["trial"] == trial_name(*key)
        assert (row["apps"], row["round"], row["stack"]) == (count, number, stack)
        assert row["scheduled"] == count * inputs["seconds"]
        assert row["responses"] == count * (WARM + 1) + row["scheduled"]
        assert re.fullmatch("[0-9a-f]{64}", row["sha256"])
        assert 0 < row["activeMiB"] <= row["highestSampleMiB"]
    results = summarize(rows, False)
    assert results["modelBudgetMiB"] == origin["protocol"]["budgetMb"]

    # Export rounded display data so the site is stable across Python builds.
    def display(value):
        if isinstance(value, dict):
            return {k: display(v) for k, v in value.items()}
        if isinstance(value, list):
            return [display(v) for v in value]
        return round(value, 6) if isinstance(value, float) else value

    site = display(
        {
            "version": snapshot["version"],
            "commit": snapshot["commit"],
            "date": inputs["startedUTC"][:10],
            "seconds": inputs["seconds"],
            "budgetMiB": results["modelBudgetMiB"],
            "observed": results["observed"],
            "fits": results["linearEstimate"],
        }
    )
    return {
        path: json.dumps(snapshot, indent=2, sort_keys=True) + "\n",
        root / "perf-site/app-density.js": (
            "// Generated from docs/data/app-density-v070.json. Fixed-count observation only.\n"
            "window.WORKERLET_APP_DENSITY = " + json.dumps(site, indent=2, sort_keys=True) + ";\n"
        ),
    }


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--repo", type=Path, default=Path(__file__).resolve().parent.parent)
    ap.add_argument("--check", action="store_true")
    ap.add_argument(
        "--app-density",
        type=Path,
        metavar="DIR",
        help="Replay a full independent application run and refresh its snapshot",
    )
    args = ap.parse_args()
    root = args.repo.resolve()
    status, point = derive(root)
    encoded = json.dumps(status, indent=2, sort_keys=True, ensure_ascii=False) + "\n"
    archive_index = load(root / "perf-site/archive-index.json")
    assert archive_index["measurementCommit"] == status["performance"]["sourceCommit"]
    assert archive_index["session"] == status["performance"]["session"]
    stability = load(root / "docs/data/stability-v070.json")
    assert stability["commit"] == status["performance"]["sourceCommit"]
    pairs = status["performance"]["matchedComparison"]["runs"]
    binaries = pairs[1]["observedBinarySHA256"]
    worker_bin_key = "workerlet-core" if "workerlet-core" in binaries else "capsid-worker"
    host_bin_key = "workerlet" if "workerlet" in binaries else "capsid-host"
    for scenario in ("websocket", "sse30m", "streams80k"):
        assert stability[scenario]["workerSha256"] == binaries[worker_bin_key]
    for scenario in ("websocket", "sse30m"):
        assert stability[scenario]["hostSha256"] == binaries[host_bin_key]
    for run in pairs:
        echo = stability["websocket"]["echoRepeats"][run["version"]]
        assert len(echo["framesPerSec"]) == 5
        assert sorted(echo["framesPerSec"])[2] == echo["medianFramesPerSec"]
    outputs = {
        root / "docs/data/current-status.json": encoded,
        root
        / "perf-site/status.js": "// Generated by tools/refresh-documentation-data.py; not a new measurement.\nwindow.WORKERLET_SITE_STATUS = "
        + encoded.rstrip()
        + ";\n",
        root
        / "perf-site/archive-index.js": "// Generated from archive-index.json; transport alone is not acceptance.\nwindow.WORKERLET_PERF_ARCHIVES = "
        + json.dumps(archive_index, indent=2, sort_keys=True)
        + ";\n",
        root
        / "perf-site/stability.js": "// Generated from docs/data/stability-v070.json (clean Release+LTO stability measurements).\nwindow.WORKERLET_PERF_STABILITY = "
        + json.dumps(stability, indent=2, sort_keys=True)
        + ";\n",
    }
    outputs.update(application_density(root, args.app_density, point))
    for path, content in outputs.items():
        if args.check:
            assert path.read_text(encoding="utf-8") == content, (
                f"{path}: stale generated documentation data"
            )
        else:
            path.write_text(content, encoding="utf-8", newline="\n")
    print(
        json.dumps(
            {
                "status": "consistent" if args.check else "generated",
                "runtimeVersion": status["runtime"]["version"],
                "measuredCommit": status["performance"]["sourceCommit"],
                "rawWptFailureFiles": len(status["conformance"]["rawFailingFiles"]),
            },
            sort_keys=True,
        )
    )


if __name__ == "__main__":
    main()
