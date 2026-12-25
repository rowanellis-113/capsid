#!/usr/bin/env python3
"""Measure independent applications on workerlet and workerd. Linux observations only."""

import argparse
import hashlib
import os
import platform
import shutil
import signal
import subprocess
import sys
from datetime import UTC, datetime
from pathlib import Path

from app_density_probe import run_trial
from app_density_report import markdown, replay, trial_name, validate
from app_density_workload import (
    ESBUILD,
    FAMILIES,
    REPO,
    ROUTER,
    build_templates,
    duration,
    programs,
    trials,
)
from density_probe import write_json
from perf_evidence import read_json, sha256

from bench import find_executable, format_cpuset, probe_version

PROTOCOL = "independent-apps-v1"


def binaries(args):
    names = {"workerlet": None, "workerlet-core": None, "workerd": args.workerd}
    bins = {}
    for name, path in names.items():
        if args.build_dir and name in ("workerlet", "workerlet-core"):
            path = args.build_dir / name
        exe = find_executable(name, explicit=path)
        if not exe:
            raise ValueError(f"Cannot find executable {path or name}")
        bins[name] = exe
    return bins


def fingerprints(sources):
    return {key: hashlib.sha256(code.encode()).hexdigest() for key, code in sources.items()}


def corpus(templates, smoke):
    count = max(n for n, *_ in trials(smoke))
    sources = programs(templates, count)
    if len(set(sources.values())) != count:
        raise ValueError("Every deployment must have its own program")
    return sources


def run(args, root):
    if sys.platform != "linux" or not shutil.which("taskset"):
        raise RuntimeError("Live runs require Linux with procfs and taskset")
    bins = binaries(args)
    available = sorted(os.sched_getaffinity(0))
    width = min(4, len(available) // 2)
    if not width:
        raise ValueError("Reserve at least one service CPU and one load generator CPU")
    service, client = available[:width], available[width : width * 2]
    templates = build_templates()
    sources = corpus(templates, args.smoke)
    root.mkdir(parents=True, exist_ok=False)
    for name, code in zip(FAMILIES[:3], templates, strict=True):
        (root / f"{name}.mjs").write_text(code, encoding="utf-8")
    manifest = {
        "protocol": PROTOCOL,
        "smoke": args.smoke,
        "publicationEligible": False,
        "startedUTC": datetime.now(UTC).isoformat(),
        "system": platform.platform(),
        "serviceCPUs": service,
        "clientCPUs": client,
        "seconds": duration(args.smoke),
        "binarySHA256": {name: sha256(p) for name, p in bins.items()},
        "workerd": probe_version("workerd", bins["workerd"]),
        "esbuild": subprocess.check_output([ESBUILD, "--version"], text=True).strip(),
        "sourceSHA256": fingerprints(sources),
        "routerSHA256": hashlib.sha256(ROUTER.encode()).hexdigest(),
    }
    write_json(root / "manifest.json", manifest)
    print(f"Recording {PROTOCOL} in {root}", flush=True)
    try:
        os.sched_setaffinity(0, client)
        for key in trials(args.smoke):
            count, number, position, stack = key
            bundles = dict(list(sources.items())[:count])
            name = trial_name(*key)
            print(f"Running {name}", flush=True)
            row = run_trial(
                root / name,
                bins,
                format_cpuset(service),
                bundles,
                manifest["seconds"],
                number,
                position,
                stack,
            )
            stats = validate(row, *key, manifest["seconds"])
            print(
                f"  {stats['responses']} verified responses, active PSS {stats['activeMiB']:.2f} MiB, p99 {stats['p99Ms']:.2f} ms",
                flush=True,
            )
            del row
    finally:
        os.sched_setaffinity(0, available)
    if manifest["binarySHA256"] != {k: sha256(p) for k, p in bins.items()}:
        raise ValueError("Binaries changed during measurement")


def review(root, verify_only):
    manifest = read_json(root / "manifest.json")
    smoke = manifest["smoke"]
    if (
        manifest["protocol"] != PROTOCOL
        or manifest["publicationEligible"] is not False
        or type(smoke) is not bool
        or manifest["seconds"] != duration(smoke)
        or set(manifest["clientCPUs"]) & set(manifest["serviceCPUs"])
    ):
        raise ValueError("Invalid independent application protocol")
    templates = [(root / f"{name}.mjs").read_text(encoding="utf-8") for name in FAMILIES[:3]]
    if (
        manifest["sourceSHA256"] != fingerprints(corpus(templates, smoke))
        or manifest["routerSHA256"] != hashlib.sha256(ROUTER.encode()).hexdigest()
    ):
        raise ValueError("Application or router sources changed")
    summary = replay(root, smoke)
    summary["protocol"] = PROTOCOL
    summary["manifestSHA256"] = sha256(root / "manifest.json")
    text = markdown(summary)
    if verify_only:
        if (
            read_json(root / "summary.json") != summary
            or (root / "report.md").read_text(encoding="utf-8") != text
        ):
            raise ValueError("Saved report differs from the raw observations")
    else:
        write_json(root / "summary.json", summary)
        (root / "report.md").write_text(text, encoding="utf-8")
    print(text)


def interrupted(signum, _frame):
    raise InterruptedError(f"Measurement interrupted by signal {signum}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--build-dir",
        type=Path,
        default=os.environ.get("BUILD_DIR"),
        help="Directory containing workerlet and workerlet-core",
    )
    parser.add_argument(
        "--workerd", type=Path, default=os.environ.get("WORKERD_BIN"), help="Path to workerd"
    )
    parser.add_argument(
        "--out", type=Path, help="New output directory (defaults to bench/results/app-density-UTC)"
    )
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument(
        "--smoke", action="store_true", help="Four applications, one pair, no estimate"
    )
    mode.add_argument(
        "--verify",
        type=Path,
        metavar="DIR",
        help="Replay observations offline without starting services",
    )
    args = parser.parse_args()
    if args.verify and args.out:
        parser.error("--verify reads an existing directory and cannot use --out")
    if args.verify:
        review(args.verify, True)
        return
    path = args.out or REPO / "bench" / "results" / datetime.now(UTC).strftime(
        "app-density-%Y%m%dT%H%M%SZ"
    )
    # Managed deployment roots and their input files must be private.
    os.umask(0o077)
    signal.signal(signal.SIGTERM, interrupted)
    run(args, path)
    review(path, False)


if __name__ == "__main__":
    try:
        main()
    except (
        ValueError,
        OSError,
        RuntimeError,
        subprocess.SubprocessError,
        KeyError,
        TypeError,
    ) as exc:
        sys.exit(f"app-density: {exc}")
