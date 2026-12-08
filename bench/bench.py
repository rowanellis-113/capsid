#!/usr/bin/env python3
"""Unified local benchmark runner for Capsid (native Linux & GHCR container).

Wraps the repository's existing bench/qps-lane.py, bench/cold-start.py, and
bench/density-lane.py producers in --observation mode so external developers
can reproduce Capsid's exact workloads, exact-bytes-v2 checks, and recursive
smaps_rollup PSS measurements with one command.

Observation runs never manufacture a sealed publication envelope; see
bench/SPEC.md for full release-qualification sessions.
"""

import argparse
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile


BENCH_DIR = Path(__file__).resolve().parent
REPO_DIR = BENCH_DIR.parent

ALL_WORKLOADS = ("matrix-json-1k", "matrix-json-16k", "stream", "dynamic-api", "hono-api")
QUICK_WORKLOADS = ("matrix-json-1k", "hono-api")
ALL_SIZES = ("10k", "100k", "1m")
QUICK_SIZES = ("10k",)

QPS_STACK_ORDER = (
    "capsid",
    "workerd",
    "deno",
    "node-jitless",
    "bun-jitless",
    "node",
    "bun",
)
COLD_STACK_ORDER = (
    "capsid-bytecode",
    "capsid-source",
    "workerd",
    "deno",
    "node-jitless",
    "bun-jitless",
    "node",
    "bun",
)
DENSITY_STACK_ORDER = ("capsid", "workerd")

WORKLOAD_LABELS = {
    "matrix-json-1k": "JSON 1 KiB",
    "matrix-json-16k": "JSON 16 KiB",
    "stream": "Stream 1 KiB",
    "dynamic-api": "Dynamic API",
    "hono-api": "Hono API",
}

STACK_LABELS = {
    "capsid": "Capsid (strict Linux sandbox)",
    "capsid-bytecode": "Capsid (bytecode)",
    "capsid-source": "Capsid (source)",
    "workerd": "workerd",
    "deno": "Deno",
    "node-jitless": "Node --jitless",
    "bun-jitless": "Bun --jitless",
    "node": "Node.js",
    "bun": "Bun",
}


def format_cpuset(cpus):
    ordered = sorted(set(int(c) for c in cpus))
    if not ordered:
        raise ValueError("CPU affinity set is empty")
    ranges = []
    start = prev = ordered[0]
    for cpu in ordered[1:]:
        if cpu == prev + 1:
            prev = cpu
            continue
        ranges.append(f"{start}" if start == prev else f"{start}-{prev}")
        start = prev = cpu
    ranges.append(f"{start}" if start == prev else f"{start}-{prev}")
    return ",".join(ranges)


def default_cpuset(affinity=None, max_cpus=4):
    if affinity is None:
        if hasattr(os, "sched_getaffinity"):
            affinity = os.sched_getaffinity(0)
        else:
            count = os.cpu_count() or 1
            affinity = range(count)
    selected = sorted(set(int(c) for c in affinity))[:max_cpus]
    return format_cpuset(selected)


def _is_executable(path):
    return path is not None and path.is_file() and os.access(path, os.X_OK)


def find_executable(name, *, explicit=None, search_dirs=(), extra_relpaths=()):
    if explicit is not None:
        resolved = Path(explicit).expanduser().resolve()
        return resolved if _is_executable(resolved) else None
    for base in search_dirs:
        if base is None:
            continue
        base_path = Path(base).expanduser()
        for rel in (name, f"bin/{name}", *extra_relpaths):
            candidate = (base_path / rel).resolve()
            if _is_executable(candidate):
                return candidate
    found = shutil.which(name)
    return Path(found).resolve() if found else None


def detect_binaries(args):
    search_dirs = []
    if args.build_dir is not None:
        search_dirs.append(args.build_dir)
    env_build = os.environ.get("BUILD_DIR")
    if env_build:
        search_dirs.append(Path(env_build))
    env_bin_dir = os.environ.get("CAPSID_BENCH_BIN_DIR")
    if env_bin_dir:
        search_dirs.append(Path(env_bin_dir))
    search_dirs.append(BENCH_DIR / "bin")

    return {
        "capsid-host": find_executable("capsid-host", explicit=args.host, search_dirs=search_dirs),
        "capsid-worker": find_executable(
            "capsid-worker", explicit=args.worker, search_dirs=search_dirs
        ),
        "capsid-bytecode-compile": find_executable(
            "capsid-bytecode-compile", explicit=args.compiler, search_dirs=search_dirs
        ),
        "loadgen": find_executable(
            "loadgen",
            explicit=args.loadgen,
            search_dirs=search_dirs,
            extra_relpaths=("benchmark-tools/loadgen",),
        ),
        "cold-start": find_executable("cold-start", explicit=args.cold, search_dirs=search_dirs),
        "workerd": find_executable("workerd", explicit=args.workerd, search_dirs=search_dirs),
        "deno": find_executable("deno", explicit=args.deno, search_dirs=search_dirs),
        "node": find_executable("node", explicit=args.node, search_dirs=search_dirs),
        "bun": find_executable("bun", explicit=args.bun, search_dirs=search_dirs),
    }


def probe_version(name, path):
    if path is None:
        return None
    if name in ("cold-start", "loadgen"):
        return "present"
    try:
        run = subprocess.run(
            [str(path), "--version"],
            capture_output=True,
            text=True,
            timeout=5,
            check=False,
        )
    except OSError:
        return None
    if run.returncode != 0:
        return None
    output = (run.stdout or run.stderr or "").strip()
    if not output:
        return "present"
    return output.splitlines()[0].strip()


def resolve_qps_stacks(requested, binaries):
    available = ["capsid"]
    skipped = []
    for stack, binary in (
        ("workerd", "workerd"),
        ("deno", "deno"),
        ("node-jitless", "node"),
        ("bun-jitless", "bun"),
        ("node", "node"),
        ("bun", "bun"),
    ):
        if binaries.get(binary) is not None:
            available.append(stack)
        else:
            skipped.append(stack)

    if requested == ["auto"]:
        return available, skipped

    missing = []
    for stack in requested:
        if stack not in QPS_STACK_ORDER:
            raise ValueError(f"unknown QPS stack: {stack}")
        if stack == "capsid":
            continue
        needed = "node" if stack.startswith("node") else "bun" if stack.startswith("bun") else stack
        if binaries.get(needed) is None:
            missing.append(f"{stack} (missing executable '{needed}')")
    if missing:
        raise RuntimeError("requested stacks are not installed: " + ", ".join(missing))
    return list(requested), []


def resolve_cold_stacks(requested, binaries):
    available = []
    skipped = []
    if binaries.get("capsid-worker") is not None and binaries.get("cold-start") is not None:
        available.append("capsid-source")
        if binaries.get("capsid-bytecode-compile") is not None:
            available.insert(0, "capsid-bytecode")
        else:
            skipped.append("capsid-bytecode")
    else:
        skipped.extend(["capsid-bytecode", "capsid-source"])

    for stack, binary in (
        ("workerd", "workerd"),
        ("deno", "deno"),
        ("node-jitless", "node"),
        ("bun-jitless", "bun"),
        ("node", "node"),
        ("bun", "bun"),
    ):
        if binaries.get(binary) is not None:
            available.append(stack)
        else:
            skipped.append(stack)

    if requested == ["auto"]:
        return available, skipped

    expanded = []
    for item in requested:
        if item == "capsid":
            expanded.extend(["capsid-bytecode", "capsid-source"])
        elif item in COLD_STACK_ORDER:
            expanded.append(item)
        else:
            raise ValueError(f"unknown cold-start stack: {item}")

    missing = []
    for stack in expanded:
        if stack == "capsid-source" and (
            binaries.get("capsid-worker") is None or binaries.get("cold-start") is None
        ):
            missing.append("capsid-source (missing capsid-worker or cold-start)")
        elif stack == "capsid-bytecode" and (
            binaries.get("capsid-worker") is None
            or binaries.get("cold-start") is None
            or binaries.get("capsid-bytecode-compile") is None
        ):
            missing.append(
                "capsid-bytecode (missing capsid-worker, cold-start, or capsid-bytecode-compile)"
            )
        elif stack not in ("capsid-source", "capsid-bytecode"):
            needed = (
                "node" if stack.startswith("node") else "bun" if stack.startswith("bun") else stack
            )
            if binaries.get(needed) is None:
                missing.append(f"{stack} (missing executable '{needed}')")
    if missing:
        raise RuntimeError("requested cold-start stacks are not installed: " + ", ".join(missing))
    return expanded, []


def resolve_density_stacks(requested, binaries):
    available = ["capsid"]
    skipped = []
    if binaries.get("workerd") is not None:
        available.append("workerd")
    else:
        skipped.append("workerd")

    if requested == ["auto"]:
        return available, skipped

    selected = [s for s in requested if s in DENSITY_STACK_ORDER]
    if not selected:
        raise ValueError("density lane supports only: capsid, workerd")
    if "workerd" in selected and binaries.get("workerd") is None:
        raise RuntimeError("requested density stack 'workerd' is not installed")
    return selected, []


def ensure_loadgen(binaries, tmp_dir):
    if binaries.get("loadgen") is not None:
        return binaries["loadgen"]
    go_bin = shutil.which("go")
    if go_bin is None:
        raise RuntimeError(
            "missing loadgen binary and 'go' is not on PATH; either pass --loadgen / --build-dir "
            "or install Go to build bench/loadgen automatically"
        )
    out_path = Path(tmp_dir) / "loadgen"
    print("Building bench/loadgen with Go...", file=sys.stderr, flush=True)
    run = subprocess.run(
        [go_bin, "build", "-o", str(out_path), "."],
        cwd=str(BENCH_DIR / "loadgen"),
        capture_output=True,
        text=True,
        check=False,
    )
    if run.returncode != 0:
        raise RuntimeError(f"failed to build bench/loadgen:\n{run.stderr or run.stdout}")
    binaries["loadgen"] = out_path
    return out_path


def _read_cgroup_int(path):
    try:
        raw = path.read_text(encoding="utf-8").strip()
    except OSError:
        return None
    if not raw or raw == "max":
        return None
    try:
        return int(raw)
    except ValueError:
        return None


def _ancestor_cgroup_dirs(root, rel_path):
    cleaned = rel_path.strip("/")
    current = root / cleaned if cleaned else root
    dirs = [current]
    while current != root and current.parent != current:
        current = current.parent
        dirs.append(current)
    return dirs


def cgroup_remaining_memory_bytes(*, proc_root=Path("/proc"), cgroup_root=Path("/sys/fs/cgroup")):
    cgroup_file = Path(proc_root) / "self" / "cgroup"
    if not cgroup_file.is_file():
        return None
    try:
        lines = cgroup_file.read_text(encoding="utf-8").splitlines()
    except OSError:
        return None

    root = Path(cgroup_root)
    min_remaining = None
    unlimited_v1_threshold = 1 << 60

    for line in lines:
        parts = line.split(":", 2)
        if len(parts) != 3:
            continue
        hierarchy, controllers, rel_path = parts
        if hierarchy == "0" and controllers == "":
            for cg_dir in _ancestor_cgroup_dirs(root, rel_path):
                limit = _read_cgroup_int(cg_dir / "memory.max")
                if limit is None:
                    continue
                usage = _read_cgroup_int(cg_dir / "memory.current")
                if usage is None:
                    continue
                remaining = max(0, limit - usage)
                if min_remaining is None or remaining < min_remaining:
                    min_remaining = remaining
        elif "memory" in controllers.split(","):
            v1_root = root / "memory"
            if not v1_root.is_dir():
                continue
            for cg_dir in _ancestor_cgroup_dirs(v1_root, rel_path):
                limit = _read_cgroup_int(cg_dir / "memory.limit_in_bytes")
                if limit is None or limit >= unlimited_v1_threshold:
                    continue
                usage = _read_cgroup_int(cg_dir / "memory.usage_in_bytes")
                if usage is None:
                    continue
                remaining = max(0, limit - usage)
                if min_remaining is None or remaining < min_remaining:
                    min_remaining = remaining

    return min_remaining


def available_memory_mb(*, proc_root=Path("/proc"), cgroup_root=Path("/sys/fs/cgroup")):
    host_bytes = None
    meminfo = Path(proc_root) / "meminfo"
    if meminfo.is_file():
        for line in meminfo.read_text(encoding="utf-8").splitlines():
            if line.startswith("MemAvailable:"):
                parts = line.split()
                if len(parts) >= 2 and parts[1].isdigit():
                    host_bytes = int(parts[1]) * 1024
                    break
    cgroup_bytes = cgroup_remaining_memory_bytes(proc_root=proc_root, cgroup_root=cgroup_root)
    candidates = [v for v in (host_bytes, cgroup_bytes) if v is not None]
    if not candidates:
        return None
    return min(candidates) // (1024 * 1024)


def parse_qps_cells(text):
    qps = {}
    memory = {}
    for raw in text.splitlines():
        line = raw.strip()
        if not line:
            continue
        parts = line.split()
        if len(parts) < 2:
            continue
        stack = parts[0]
        kv = {}
        for token in parts[1:]:
            if "=" in token:
                key, value = token.split("=", 1)
                kv[key] = value
        if "qps_med" in kv and len(parts) >= 3:
            workload = parts[1]
            qps.setdefault(stack, {})[workload] = {
                "qps_med": float(kv["qps_med"]),
                "p50_ms": float(kv.get("p50_ms", 0.0)),
                "p95_ms": float(kv.get("p95_ms", 0.0)),
            }
        elif "lowqps_pss_mb" in kv:
            memory.setdefault(stack, {})["trickle_pss_mb"] = float(kv["lowqps_pss_mb"])
        elif "serving_pss_mb" in kv:
            memory.setdefault(stack, {})["loaded_pss_mb"] = float(kv["serving_pss_mb"])
    return qps, memory


def format_qps_markdown(qps, memory, stacks, workloads):
    include_efficiency = "matrix-json-1k" in workloads
    headers = ["Stack"] + [WORKLOAD_LABELS.get(w, w) for w in workloads]
    headers += ["Trickle PSS", "Loaded PSS"]
    if include_efficiency:
        headers.append("1K QPS / MiB")
    align = [":---"] + ["---:"] * (len(headers) - 1)
    rows = [
        "| " + " | ".join(headers) + " |",
        "| " + " | ".join(align) + " |",
    ]
    for stack in stacks:
        if stack not in qps:
            continue
        label = STACK_LABELS.get(stack, stack)
        if stack == "capsid":
            label = f"**{label}**"
        cells = [label]
        for workload in workloads:
            entry = qps[stack].get(workload)
            if entry is None:
                cells.append("—")
            else:
                val = f"{entry['qps_med']:,.1f}"
                cells.append(f"**{val}**" if stack == "capsid" else val)
        mem = memory.get(stack, {})
        trickle = mem.get("trickle_pss_mb")
        loaded = mem.get("loaded_pss_mb")
        cells.append(f"{trickle:.1f} MiB" if trickle is not None else "—")
        loaded_str = f"{loaded:.1f} MiB" if loaded is not None else "—"
        cells.append(
            f"**{loaded_str}**" if stack == "capsid" and loaded is not None else loaded_str
        )
        if include_efficiency:
            one_k = qps[stack].get("matrix-json-1k")
            if one_k is not None and loaded and loaded > 0:
                eff = f"{one_k['qps_med'] / loaded:,.1f}"
                cells.append(f"**{eff}**" if stack == "capsid" else eff)
            else:
                cells.append("—")
        rows.append("| " + " | ".join(cells) + " |")
    return "\n".join(rows)


def parse_cold_cells(text):
    results = {}
    for raw in text.splitlines():
        line = raw.strip()
        if not line:
            continue
        parts = line.split()
        if len(parts) < 5:
            continue
        if parts[0] == "capsid" and parts[1] in ("source", "bytecode"):
            stack = f"capsid-{parts[1]}"
            size = parts[2]
            kv_tokens = parts[3:]
        else:
            stack = parts[0]
            size = parts[1]
            kv_tokens = parts[2:]
        kv = {}
        for token in kv_tokens:
            if "=" in token:
                key, value = token.split("=", 1)
                kv[key] = float(value)
        results.setdefault(stack, {})[size] = kv
    return results


def format_cold_markdown(results, stacks, sizes):
    headers = ["Runtime"] + [f"{s} (ms / PSS)" for s in sizes] + ["Warm Request"]
    align = [":---"] + ["---:"] * (len(headers) - 1)
    rows = [
        "| " + " | ".join(headers) + " |",
        "| " + " | ".join(align) + " |",
    ]
    for stack in stacks:
        if stack not in results:
            continue
        label = STACK_LABELS.get(stack, stack)
        if stack.startswith("capsid"):
            label = f"**{label}**"
        cells = [label]
        warm_vals = []
        for size in sizes:
            entry = results[stack].get(size)
            if entry is None:
                cells.append("—")
            else:
                text = f"{entry['total_ms']:.2f} ms / {entry['pss_mb']:.1f} MiB"
                cells.append(f"**{text}**" if stack.startswith("capsid") else text)
                if "warm_ms" in entry:
                    warm_vals.append(entry["warm_ms"])
        if warm_vals:
            lo, hi = min(warm_vals), max(warm_vals)
            warm_text = f"{lo:.3f} ms" if abs(hi - lo) < 0.0005 else f"{lo:.3f}–{hi:.3f} ms"
            cells.append(f"**{warm_text}**" if stack.startswith("capsid") else warm_text)
        else:
            cells.append("—")
        rows.append("| " + " | ".join(cells) + " |")
    return "\n".join(rows)


def parse_density_cells(text):
    results = {}
    for raw in text.splitlines():
        line = raw.strip()
        if not line:
            continue
        parts = line.split()
        if len(parts) < 5:
            continue
        stack = parts[0]
        size = parts[1]
        kv = {}
        count = None
        for token in parts[2:]:
            if "=" in token:
                key, value = token.split("=", 1)
                if key in ("workers", "cells"):
                    count = int(value)
                else:
                    kv[key] = value
        phase = kv.get("phase", "unknown")
        results.setdefault((stack, phase), {})[size] = {
            "count": count,
            "pss_mb": float(kv.get("pss_mb", 0.0)),
            "note": kv.get("note", ""),
        }
    return results


def format_density_markdown(results, stacks, sizes, budget_mb):
    headers = ["Stack", "Phase"] + [f"{s} ({budget_mb} MiB)" for s in sizes]
    align = [":---", ":---"] + ["---:"] * len(sizes)
    rows = [
        "| " + " | ".join(headers) + " |",
        "| " + " | ".join(align) + " |",
    ]
    for stack in stacks:
        for phase in ("cold", "warm"):
            key = (stack, phase)
            if key not in results:
                continue
            label = STACK_LABELS.get(stack, stack)
            if stack == "capsid":
                label = f"**{label}**"
            cells = [label, phase]
            for size in sizes:
                entry = results[key].get(size)
                if entry is None or entry["count"] is None:
                    cells.append("—")
                else:
                    text = f"{entry['count']} ({entry['pss_mb']:.1f} MiB, {entry['note']})"
                    cells.append(f"**{text}**" if stack == "capsid" else text)
            rows.append("| " + " | ".join(cells) + " |")
    return "\n".join(rows)


def build_qps_command(args, binaries, stacks, workloads, cpuset, out_dir):
    rounds = args.rounds if args.rounds is not None else (5 if args.full else 1)
    warmup = args.warmup if args.warmup is not None else (5 if args.full else 2)
    duration = args.duration if args.duration is not None else (15 if args.full else 5)
    trickle = args.trickle_seconds if args.trickle_seconds is not None else (15 if args.full else 3)
    cmd = [
        sys.executable,
        "-B",
        str(BENCH_DIR / "qps-lane.py"),
        "--observation",
        "--out",
        str(out_dir),
        "--cpuset",
        cpuset,
        "--host",
        str(binaries["capsid-host"]),
        "--worker",
        str(binaries["capsid-worker"]),
        "--loadgen",
        str(binaries["loadgen"]),
        "--rounds",
        str(rounds),
        "--warmup",
        str(warmup),
        "--duration",
        str(duration),
        "--trickle-seconds",
        str(trickle),
        "--connections",
        str(args.connections),
        "--inflight",
        str(args.inflight),
        "--stacks",
        *stacks,
        "--workloads",
        *workloads,
    ]
    for flag, key in (
        ("--node", "node"),
        ("--bun", "bun"),
        ("--deno", "deno"),
        ("--workerd", "workerd"),
    ):
        if binaries.get(key) is not None:
            cmd.extend([flag, str(binaries[key])])
    return cmd


def build_cold_command(args, binaries, stacks, sizes, cpuset, out_dir, apps_dir):
    rounds = args.rounds if args.rounds is not None else (5 if args.full else 3)
    warm = 50 if args.full else 20
    cmd = [
        sys.executable,
        "-B",
        str(BENCH_DIR / "cold-start.py"),
        "--observation",
        "--out",
        str(out_dir),
        "--apps",
        str(apps_dir),
        "--cpuset",
        cpuset,
        "--rounds",
        str(rounds),
        "--warm",
        str(warm),
        "--sizes",
        *sizes,
        "--stacks",
        *stacks,
    ]
    for flag, key in (
        ("--worker", "capsid-worker"),
        ("--cold", "cold-start"),
        ("--compiler", "capsid-bytecode-compile"),
        ("--node", "node"),
        ("--bun", "bun"),
        ("--deno", "deno"),
        ("--workerd", "workerd"),
    ):
        if binaries.get(key) is not None:
            cmd.extend([flag, str(binaries[key])])
    return cmd


def build_density_command(args, binaries, stacks, sizes, cpuset, out_dir, apps_dir):
    budget_mb = args.budget_mb if args.budget_mb is not None else (2048 if args.full else 512)
    warm_reqs = 100 if args.full else 20
    workerd_path = binaries.get("workerd") or binaries["capsid-worker"]
    cmd = [
        sys.executable,
        "-B",
        str(BENCH_DIR / "density-lane.py"),
        "--observation",
        "--out",
        str(out_dir),
        "--apps",
        str(apps_dir),
        "--cpuset",
        cpuset,
        "--host",
        str(binaries["capsid-host"]),
        "--worker",
        str(binaries["capsid-worker"]),
        "--workerd",
        str(workerd_path),
        "--budget-mb",
        str(budget_mb),
        "--warm-requests",
        str(warm_reqs),
        "--sizes",
        *sizes,
        "--stacks",
        *stacks,
    ]
    return cmd, budget_mb


def run_checked(cmd, env):
    run = subprocess.run(cmd, env=env, check=False)
    if run.returncode != 0:
        raise RuntimeError(f"command exited with status {run.returncode}: {' '.join(cmd)}")


def parse_args(argv=None):
    parser = argparse.ArgumentParser(
        description=(
            "One-command local benchmark runner for Capsid (native Linux & GHCR container). "
            "Runs bench/qps-lane.py, bench/cold-start.py, and bench/density-lane.py in "
            "--observation mode with exact-bytes-v2 verification and recursive smaps_rollup PSS."
        )
    )
    profile = parser.add_mutually_exclusive_group()
    profile.add_argument(
        "--quick",
        action="store_true",
        help="run the quick observation profile (~25s for capsid only, ~2-3 min for all 7 stacks; default)",
    )
    profile.add_argument(
        "--full",
        action="store_true",
        help="run full workload/round counts (still --observation, not a sealed SPEC.md session)",
    )
    parser.add_argument(
        "--lanes",
        nargs="+",
        choices=("qps", "cold-start", "density", "all"),
        default=["qps"],
        help="benchmark lanes to run (default: qps)",
    )
    parser.add_argument(
        "--stacks",
        nargs="+",
        default=["auto"],
        help=(
            "stacks to measure: 'auto' (capsid + any installed reference runtimes) or explicit "
            "names such as capsid workerd deno node-jitless bun-jitless node bun"
        ),
    )
    parser.add_argument(
        "--workloads",
        nargs="+",
        choices=ALL_WORKLOADS,
        default=None,
        help="QPS workloads (default: matrix-json-1k hono-api in --quick; all 5 in --full)",
    )
    parser.add_argument(
        "--sizes",
        nargs="+",
        choices=ALL_SIZES,
        default=None,
        help="bundle sizes for cold-start / density (default: 10k in --quick; all 3 in --full)",
    )
    parser.add_argument("--rounds", type=int, default=None, help="override round count")
    parser.add_argument("--warmup", type=int, default=None, help="override QPS warmup seconds")
    parser.add_argument("--duration", type=int, default=None, help="override QPS round seconds")
    parser.add_argument(
        "--trickle-seconds", type=int, default=None, help="override QPS trickle phase seconds"
    )
    parser.add_argument("--connections", type=int, default=64, help="QPS keep-alive connections")
    parser.add_argument("--inflight", type=int, default=64, help="QPS inflight requests")
    parser.add_argument(
        "--budget-mb",
        type=int,
        default=None,
        help="density memory budget in MiB (default: 512 quick / 2048 full)",
    )
    parser.add_argument(
        "--cpuset", default=None, help="CPU affinity list (default: first <=4 CPUs)"
    )
    parser.add_argument(
        "--build-dir",
        type=Path,
        default=None,
        help="Capsid CMake build directory or installed prefix",
    )
    for flag in ("host", "worker", "compiler", "loadgen", "cold", "node", "bun", "deno", "workerd"):
        parser.add_argument(f"--{flag}", type=Path, default=None, help=f"explicit {flag} binary")
    parser.add_argument(
        "--out",
        type=Path,
        default=None,
        help="save raw observation outputs into this new directory",
    )
    parser.add_argument("--json", action="store_true", help="print JSON summary after tables")
    parser.add_argument(
        "--list-runtimes",
        action="store_true",
        help="print detected binaries and exit without running benchmarks",
    )
    args = parser.parse_args(argv)
    if "all" in args.lanes:
        args.lanes = ["qps", "cold-start", "density"]
    else:
        seen = []
        for lane in args.lanes:
            if lane not in seen:
                seen.append(lane)
        args.lanes = seen
    return args


def cpu_model_name():
    cpuinfo = Path("/proc/cpuinfo")
    if cpuinfo.is_file():
        for line in cpuinfo.read_text(encoding="utf-8", errors="replace").splitlines():
            if line.startswith("model name"):
                return line.partition(":")[2].strip()
    return platform.processor() or platform.machine()


def main(argv=None):
    args = parse_args(argv)
    binaries = detect_binaries(args)

    if args.list_runtimes:
        report = {
            name: {
                "path": str(path) if path else None,
                "version": probe_version(name, path) if path else None,
            }
            for name, path in binaries.items()
        }
        print(json.dumps(report, indent=2, sort_keys=True))
        return 0

    if sys.platform != "linux":
        print(
            "bench/bench.py requires Linux (strict OS sandbox + /proc/*/smaps_rollup PSS).\n"
            "On macOS or Windows, run the multi-arch GHCR benchmark container via Docker:\n"
            "  docker run --rm --privileged --cgroupns=private "
            "ghcr.io/rowanellis-113/capsid-bench:latest",
            file=sys.stderr,
        )
        return 2

    if binaries["capsid-host"] is None or binaries["capsid-worker"] is None:
        print(
            "Missing capsid-host or capsid-worker executable.\n"
            "Install a Capsid Linux release onto PATH or pass --build-dir /path/to/build.",
            file=sys.stderr,
        )
        return 2

    cpuset = args.cpuset or default_cpuset()
    workloads = list(args.workloads or (ALL_WORKLOADS if args.full else QUICK_WORKLOADS))
    sizes = list(args.sizes or (ALL_SIZES if args.full else QUICK_SIZES))

    env = dict(os.environ)
    env["CAPSID_MANAGED"] = "1"
    env["CAPSID_STRICT"] = "1"

    summary = {
        "profile": "full-observation" if args.full else "quick-observation",
        "publicationEligible": False,
        "cpu": cpu_model_name(),
        "kernel": platform.release(),
        "architecture": platform.machine(),
        "cpuset": cpuset,
        "lanes": {},
    }

    owned_tmp = None
    if args.out is not None:
        out_root = args.out.resolve()
        if out_root.exists():
            print(f"--out directory already exists: {out_root}", file=sys.stderr)
            return 2
        out_root.mkdir(parents=True)
    else:
        owned_tmp = tempfile.TemporaryDirectory(prefix="capsid-bench-")
        out_root = Path(owned_tmp.name)

    try:
        print(
            f"Capsid Local Benchmark ({summary['profile']}) | "
            f"{summary['cpu']} ({summary['architecture']}, kernel {summary['kernel']}) | "
            f"cpuset={cpuset}",
            flush=True,
        )
        print(
            "Note: local --observation run (exact-bytes-v2 + strict Linux sandbox + "
            "recursive smaps_rollup PSS; not a sealed bench/SPEC.md publication session).\n",
            flush=True,
        )

        sections = []
        apps_dir = out_root / "cold-start-apps"
        if "cold-start" in args.lanes or "density" in args.lanes:
            run_checked(
                [sys.executable, "-B", str(BENCH_DIR / "gen-cold-start-apps.py"), str(apps_dir)],
                env,
            )

        if "qps" in args.lanes:
            ensure_loadgen(binaries, out_root)
            stacks, skipped = resolve_qps_stacks(args.stacks, binaries)
            if skipped:
                print(
                    f"[qps] stacks={', '.join(stacks)} | skipped (not installed): {', '.join(skipped)}",
                    flush=True,
                )
            else:
                print(f"[qps] stacks={', '.join(stacks)}", flush=True)
            qps_out = out_root / "qps"
            cmd = build_qps_command(args, binaries, stacks, workloads, cpuset, qps_out)
            run_checked(cmd, env)
            qps_data, mem_data = parse_qps_cells(
                (qps_out / "cells.txt").read_text(encoding="utf-8")
            )
            summary["lanes"]["qps"] = {
                "stacks": stacks,
                "workloads": workloads,
                "connections": args.connections,
                "inflight": args.inflight,
                "qps": qps_data,
                "memory": mem_data,
            }
            sections.append(
                f"### QPS & Memory ({args.connections} Keep-Alive Connections)\n\n"
                + format_qps_markdown(qps_data, mem_data, stacks, workloads)
            )

        if "cold-start" in args.lanes:
            stacks, skipped = resolve_cold_stacks(args.stacks, binaries)
            if not stacks:
                raise RuntimeError(
                    "no cold-start stacks available (pass --cold / --build-dir for Capsid C-ABI cold-start)"
                )
            if skipped:
                print(
                    f"[cold-start] stacks={', '.join(stacks)} | skipped (not installed): {', '.join(skipped)}",
                    flush=True,
                )
            else:
                print(f"[cold-start] stacks={', '.join(stacks)}", flush=True)
            cold_out = out_root / "cold-start"
            cmd = build_cold_command(args, binaries, stacks, sizes, cpuset, cold_out, apps_dir)
            run_checked(cmd, env)
            cold_data = parse_cold_cells((cold_out / "cells.txt").read_text(encoding="utf-8"))
            summary["lanes"]["cold-start"] = {
                "stacks": stacks,
                "sizes": sizes,
                "results": cold_data,
            }
            sections.append(
                "### Cold Start Latency\n\n" + format_cold_markdown(cold_data, stacks, sizes)
            )

        if "density" in args.lanes:
            stacks, skipped = resolve_density_stacks(args.stacks, binaries)
            avail_mb = available_memory_mb()
            budget_mb = (
                args.budget_mb if args.budget_mb is not None else (2048 if args.full else 512)
            )
            if avail_mb is not None and avail_mb < budget_mb + 256:
                raise RuntimeError(
                    f"insufficient available memory for {budget_mb} MiB density lane "
                    f"(effective available={avail_mb} MiB including cgroup limits; "
                    f"lower --budget-mb or allocate more RAM)"
                )
            if skipped:
                print(
                    f"[density] stacks={', '.join(stacks)} | skipped (not installed): {', '.join(skipped)}",
                    flush=True,
                )
            else:
                print(f"[density] stacks={', '.join(stacks)}", flush=True)
            density_out = out_root / "density"
            cmd, used_budget = build_density_command(
                args, binaries, stacks, sizes, cpuset, density_out, apps_dir
            )
            run_checked(cmd, env)
            density_data = parse_density_cells(
                (density_out / "cells.txt").read_text(encoding="utf-8")
            )
            summary["lanes"]["density"] = {
                "stacks": stacks,
                "sizes": sizes,
                "budgetMb": used_budget,
                "results": {f"{k[0]}:{k[1]}": v for k, v in density_data.items()},
            }
            sections.append(
                f"### Multi-Tenant Density ({used_budget} MiB Budget)\n\n"
                + format_density_markdown(density_data, stacks, sizes, used_budget)
            )

        print("\n" + "\n\n".join(sections) + "\n", flush=True)
        if args.out is not None:
            (out_root / "summary.json").write_text(
                json.dumps(summary, indent=2, sort_keys=True) + "\n",
                encoding="utf-8",
                newline="\n",
            )
            print(f"Saved observation artifacts to {out_root}", flush=True)
        if args.json:
            print(json.dumps(summary, indent=2, sort_keys=True), flush=True)
        return 0
    finally:
        if owned_tmp is not None:
            owned_tmp.cleanup()


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (RuntimeError, ValueError, OSError) as exc:
        print(f"bench.py failed: {exc}", file=sys.stderr)
        sys.exit(1)
