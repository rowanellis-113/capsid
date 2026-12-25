#!/usr/bin/env python3
"""Unified local benchmark runner for workerlet (native Linux & GHCR container).

Wraps the repository's existing bench/qps-lane.py, bench/cold-start.py, and
bench/density-lane.py producers in --observation mode so external developers
can reproduce workerlet's exact workloads, exact-bytes-v2 checks, and recursive
smaps_rollup PSS measurements with one command.

Observation runs never manufacture a sealed publication envelope; see
bench/SPEC.md for full release-qualification sessions.
"""

import argparse
import gzip
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import urllib.error
import urllib.request
import zipfile


BENCH_DIR = Path(__file__).resolve().parent
REPO_DIR = BENCH_DIR.parent
DEFAULT_REPO = os.environ.get("WORKERLET_REPO", "rowanellis-113/workerlet")
DEFAULT_CACHE_DIR = BENCH_DIR / ".cache"
RELEASE_TAG_RE = re.compile(r"^v[0-9]+\.[0-9]+\.[0-9]+([-.][A-Za-z0-9.]+)?$")

ALL_WORKLOADS = ("matrix-json-1k", "matrix-json-16k", "stream", "dynamic-api", "hono-api")
QUICK_WORKLOADS = ("matrix-json-1k", "hono-api")
ALL_SIZES = ("10k", "100k", "1m")
QUICK_SIZES = ("10k",)

QPS_STACK_ORDER = (
    "workerlet",
    "workerd",
    "deno",
    "node-jitless",
    "bun-jitless",
    "node",
    "bun",
)
COLD_STACK_ORDER = (
    "workerlet-bytecode",
    "workerlet-source",
    "workerd",
    "deno",
    "node-jitless",
    "bun-jitless",
    "node",
    "bun",
)
DENSITY_STACK_ORDER = ("workerlet", "workerd")

WORKLOAD_LABELS = {
    "matrix-json-1k": "JSON 1 KiB",
    "matrix-json-16k": "JSON 16 KiB",
    "stream": "Stream 1 KiB",
    "dynamic-api": "Dynamic API",
    "hono-api": "Hono API",
}

STACK_LABELS = {
    "workerlet": "workerlet (strict Linux sandbox)",
    "workerlet-bytecode": "workerlet (bytecode)",
    "workerlet-source": "workerlet (source)",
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


def linux_arch(machine=None):
    raw = (machine or platform.machine()).lower()
    if raw in ("x86_64", "amd64"):
        return "x86_64"
    if raw in ("aarch64", "arm64"):
        return "arm64"
    raise RuntimeError(f"unsupported Linux CPU architecture for benchmark bootstrap: {raw}")


def parse_dockerfile_runtime_versions(dockerfile_path=None):
    path = Path(dockerfile_path) if dockerfile_path is not None else (BENCH_DIR / "Dockerfile")
    text = path.read_text(encoding="utf-8")
    versions = {}
    for arg_name, key in (
        ("NODE_VERSION", "node"),
        ("BUN_VERSION", "bun"),
        ("DENO_VERSION", "deno"),
        ("WORKERD_VERSION", "workerd"),
    ):
        match = re.search(rf"^ARG {arg_name}=([^\s]+)$", text, re.MULTILINE)
        if match is None:
            raise RuntimeError(f"bench/Dockerfile missing ARG {arg_name}")
        versions[key] = match.group(1)
    return versions


def resolve_release_tag(requested=None, *, repo=DEFAULT_REPO, release_status_path=None):
    if requested:
        if not RELEASE_TAG_RE.match(requested):
            raise ValueError(f"invalid release tag: {requested}")
        return requested
    env_tag = os.environ.get("WORKERLET_BENCH_RELEASE")
    if env_tag:
        if not RELEASE_TAG_RE.match(env_tag):
            raise ValueError(f"invalid WORKERLET_BENCH_RELEASE tag: {env_tag}")
        return env_tag
    api_url = f"https://api.github.com/repos/{repo}/releases/latest"
    try:
        req = urllib.request.Request(
            api_url,
            headers={"Accept": "application/vnd.github+json", "User-Agent": "workerlet-bench/1.0"},
        )
        with urllib.request.urlopen(req, timeout=10) as resp:
            payload = json.loads(resp.read().decode("utf-8"))
        tag = payload.get("tag_name")
        if isinstance(tag, str) and RELEASE_TAG_RE.match(tag):
            return tag
    except (OSError, urllib.error.URLError, ValueError):
        pass
    status_file = (
        Path(release_status_path)
        if release_status_path is not None
        else (REPO_DIR / "docs" / "data" / "release-status.json")
    )
    if status_file.is_file():
        data = json.loads(status_file.read_text(encoding="utf-8"))
        tag = data.get("stable", {}).get("tag")
        if isinstance(tag, str) and RELEASE_TAG_RE.match(tag):
            return tag
    raise RuntimeError(
        "could not resolve latest workerlet release tag; pass --release <tag> or --build-dir <dir>"
    )


def _download_file(url, dest):
    dest.parent.mkdir(parents=True, exist_ok=True)
    tmp_path = dest.with_suffix(dest.suffix + ".part")
    req = urllib.request.Request(url, headers={"User-Agent": "workerlet-bench/1.0"})
    try:
        with urllib.request.urlopen(req, timeout=60) as resp, tmp_path.open("wb") as out:
            shutil.copyfileobj(resp, out)
        tmp_path.replace(dest)
    except Exception:
        tmp_path.unlink(missing_ok=True)
        raise


def _verify_sha256_sidecar(archive_path, sidecar_path):
    first_line = sidecar_path.read_text(encoding="utf-8").strip().splitlines()[0]
    expected = first_line.split()[0].lower()
    digest = hashlib.sha256()
    with archive_path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(chunk)
    actual = digest.hexdigest().lower()
    if actual != expected:
        raise RuntimeError(
            f"SHA-256 mismatch for {archive_path.name}: expected {expected}, got {actual}"
        )


def _extract_strip_top(tar_path, dest_dir):
    dest_dir.mkdir(parents=True, exist_ok=True)
    with tarfile.open(tar_path, "r:gz") as tf:
        for member in tf.getmembers():
            parts = Path(member.name).parts
            if len(parts) <= 1:
                continue
            rel = Path(*parts[1:])
            if rel.is_absolute() or ".." in rel.parts:
                raise RuntimeError(f"unsafe archive entry: {member.name}")
            target = dest_dir / rel
            if member.isdir():
                target.mkdir(parents=True, exist_ok=True)
            elif member.isfile():
                target.parent.mkdir(parents=True, exist_ok=True)
                src = tf.extractfile(member)
                if src is not None:
                    with src, target.open("wb") as out:
                        shutil.copyfileobj(src, out)
                    os.chmod(target, member.mode & 0o777)


def detect_linux_libc():
    override = os.environ.get("WORKERLET_LIBC", "").strip().lower()
    if override in ("gnu", "musl"):
        return override
    try:
        out = subprocess.run(["ldd", "--version"], capture_output=True, text=True, check=False)
        combined = f"{out.stdout}\n{out.stderr}".lower()
        if "musl" in combined:
            return "musl"
    except OSError:
        pass
    return "gnu"


def bootstrap_workerlet_release(tag, cache_dir, *, repo=DEFAULT_REPO, arch=None, libc=None):
    arch_name = arch or linux_arch()
    version = tag[1:] if tag.startswith("v") else tag
    version_parts = tuple(int(p) for p in version.split("-")[0].split(".")[:3] if p.isdigit())
    if len(version_parts) == 3 and version_parts < (0, 7, 1):
        raise RuntimeError(
            f"workerlet prebuilt release archives start at v0.7.1 (requested {tag}); "
            "use --build-dir for a local build or pass a v0.7.1+ --workerlet-tag."
        )
    preferred_libc = libc or detect_linux_libc()
    candidate_libcs = [preferred_libc]
    if libc is None and preferred_libc == "gnu":
        # v0.4.x releases ship linux-musl only; v0.5.0+ ship both linux-gnu (manylinux_2_28) and linux-musl.
        candidate_libcs.append("musl")

    selected_slug = None
    install_dir = None
    for cand_libc in candidate_libcs:
        slug = f"linux-{cand_libc}-{arch_name}"
        cand_dir = Path(cache_dir) / "workerlet" / f"{tag}-{slug}"
        if _is_executable(cand_dir / "bin" / "workerlet") and _is_executable(
            cand_dir / "bin" / "workerlet-core"
        ):
            selected_slug = slug
            install_dir = cand_dir
            break

    if install_dir is None:
        base_url = f"https://github.com/{repo}/releases/download/{tag}"
        last_err = None
        for cand_libc in candidate_libcs:
            slug = f"linux-{cand_libc}-{arch_name}"
            cand_dir = Path(cache_dir) / "workerlet" / f"{tag}-{slug}"
            asset = f"workerlet-{version}-{slug}.tar.gz"
            try:
                print(f"Bootstrapping workerlet {tag} ({slug}) into {cand_dir}...", flush=True)
                with tempfile.TemporaryDirectory(prefix="workerlet-dl-") as dl_tmp:
                    dl = Path(dl_tmp)
                    archive = dl / asset
                    sidecar = dl / f"{asset}.sha256"
                    _download_file(f"{base_url}/{asset}", archive)
                    _download_file(f"{base_url}/{asset}.sha256", sidecar)
                    _verify_sha256_sidecar(archive, sidecar)
                    stage = Path(cache_dir) / "workerlet" / f".stage-{tag}-{slug}-{os.getpid()}"
                    shutil.rmtree(stage, ignore_errors=True)
                    _extract_strip_top(archive, stage)
                    shutil.rmtree(cand_dir, ignore_errors=True)
                    stage.replace(cand_dir)
                selected_slug = slug
                install_dir = cand_dir
                break
            except urllib.error.HTTPError as exc:
                last_err = exc
                if exc.code == 404 and cand_libc != candidate_libcs[-1]:
                    continue
                raise
        if install_dir is None:
            raise RuntimeError(f"failed to bootstrap workerlet {tag}: {last_err}")

    platform_slug = selected_slug
    bin_dir = install_dir / "bin"

    if not (_is_executable(bin_dir / "loadgen") and _is_executable(bin_dir / "cold-start")):
        tools_asset = f"workerlet-bench-tools-{version}-{platform_slug}.tar.gz"
        base_url = f"https://github.com/{repo}/releases/download/{tag}"
        try:
            with tempfile.TemporaryDirectory(prefix="workerlet-tools-dl-") as dl_tmp:
                dl = Path(dl_tmp)
                archive = dl / tools_asset
                sidecar = dl / f"{tools_asset}.sha256"
                _download_file(f"{base_url}/{tools_asset}", archive)
                _download_file(f"{base_url}/{tools_asset}.sha256", sidecar)
                _verify_sha256_sidecar(archive, sidecar)
                _extract_strip_top(archive, install_dir)
                print(f"Bootstrapped static bench tools ({tools_asset}).", flush=True)
        except urllib.error.HTTPError as exc:
            if exc.code != 404:
                raise
            # Older releases (e.g. v0.4.3) ship libworkerlet_runtime.a without a
            # separate bench-tools archive; build cold-start locally if c++ is present.
            if (
                not _is_executable(bin_dir / "cold-start")
                and (install_dir / "lib" / "libworkerlet_runtime.a").is_file()
                and (BENCH_DIR / "cold-start.cc").is_file()
            ):
                cxx = shutil.which("g++") or shutil.which("c++")
                if cxx:
                    print("Building bench/cold-start against cached SDK...", flush=True)
                    subprocess.run(
                        [
                            cxx,
                            "-std=c++20",
                            "-O2",
                            f"-I{install_dir / 'include'}",
                            f"-I{BENCH_DIR}",
                            str(BENCH_DIR / "cold-start.cc"),
                            str(install_dir / "lib" / "libworkerlet_runtime.a"),
                            "-lpthread",
                            "-o",
                            str(bin_dir / "cold-start"),
                        ],
                        check=False,
                    )
    return install_dir


def reference_runtime_bin_dir(cache_dir, arch_name, tool, version):
    return Path(cache_dir) / "runtimes" / arch_name / f"{tool}-{version}" / "bin"


def pinned_reference_runtime_dirs(cache_dir, *, arch=None, dockerfile_path=None):
    arch_name = arch or linux_arch()
    versions = parse_dockerfile_runtime_versions(dockerfile_path=dockerfile_path)
    return {
        tool: reference_runtime_bin_dir(cache_dir, arch_name, tool, versions[tool])
        for tool in ("node", "bun", "deno", "workerd")
    }


def bootstrap_reference_runtimes(cache_dir, *, arch=None, dockerfile_path=None):
    arch_name = arch or linux_arch()
    versions = parse_dockerfile_runtime_versions(dockerfile_path=dockerfile_path)
    dirs = pinned_reference_runtime_dirs(cache_dir, arch=arch_name, dockerfile_path=dockerfile_path)
    for out_bin in dirs.values():
        out_bin.mkdir(parents=True, exist_ok=True)

    node_arch = "x64" if arch_name == "x86_64" else "arm64"
    bun_arch = "x64" if arch_name == "x86_64" else "aarch64"
    deno_arch = "x86_64" if arch_name == "x86_64" else "aarch64"
    workerd_arch = "64" if arch_name == "x86_64" else "arm64"

    with tempfile.TemporaryDirectory(prefix="workerlet-rt-dl-") as dl_tmp:
        dl = Path(dl_tmp)
        node_bin = dirs["node"]
        if not _is_executable(node_bin / "node"):
            ver = versions["node"]
            url = f"https://nodejs.org/dist/v{ver}/node-v{ver}-linux-{node_arch}.tar.xz"
            print(f"Bootstrapping Node.js v{ver} into {node_bin}...", flush=True)
            arc = dl / "node.tar.xz"
            _download_file(url, arc)
            with tarfile.open(arc, "r:xz") as tf:
                member = tf.getmember(f"node-v{ver}-linux-{node_arch}/bin/node")
                src = tf.extractfile(member)
                assert src is not None
                with src, (node_bin / "node").open("wb") as out:
                    shutil.copyfileobj(src, out)
            os.chmod(node_bin / "node", 0o755)

        bun_bin = dirs["bun"]
        if not _is_executable(bun_bin / "bun"):
            ver = versions["bun"]
            url = (
                f"https://github.com/oven-sh/bun/releases/download/"
                f"bun-v{ver}/bun-linux-{bun_arch}.zip"
            )
            print(f"Bootstrapping Bun {ver} into {bun_bin}...", flush=True)
            arc = dl / "bun.zip"
            _download_file(url, arc)
            with zipfile.ZipFile(arc) as zf:
                entry = next(name for name in zf.namelist() if name.endswith("/bun"))
                with zf.open(entry) as src, (bun_bin / "bun").open("wb") as out:
                    shutil.copyfileobj(src, out)
            os.chmod(bun_bin / "bun", 0o755)

        deno_bin = dirs["deno"]
        if not _is_executable(deno_bin / "deno"):
            ver = versions["deno"]
            url = (
                f"https://github.com/denoland/deno/releases/download/"
                f"v{ver}/deno-{deno_arch}-unknown-linux-gnu.zip"
            )
            print(f"Bootstrapping Deno {ver} into {deno_bin}...", flush=True)
            arc = dl / "deno.zip"
            _download_file(url, arc)
            with zipfile.ZipFile(arc) as zf:
                with zf.open("deno") as src, (deno_bin / "deno").open("wb") as out:
                    shutil.copyfileobj(src, out)
            os.chmod(deno_bin / "deno", 0o755)

        workerd_bin = dirs["workerd"]
        if not _is_executable(workerd_bin / "workerd"):
            ver = versions["workerd"]
            url = (
                f"https://github.com/cloudflare/workerd/releases/download/"
                f"{ver}/workerd-linux-{workerd_arch}.gz"
            )
            print(f"Bootstrapping workerd {ver} into {workerd_bin}...", flush=True)
            arc = dl / "workerd.gz"
            _download_file(url, arc)
            with gzip.open(arc, "rb") as src, (workerd_bin / "workerd").open("wb") as out:
                shutil.copyfileobj(src, out)
            os.chmod(workerd_bin / "workerd", 0o755)

    return list(dirs.values())


def cgroup_v2_leaf_dir(*, proc_root=Path("/proc"), cgroup_root=Path("/sys/fs/cgroup")):
    cgroup_file = Path(proc_root) / "self" / "cgroup"
    if not cgroup_file.is_file():
        return None
    try:
        for line in cgroup_file.read_text(encoding="utf-8").splitlines():
            parts = line.split(":", 2)
            if len(parts) == 3 and parts[0] == "0" and parts[1] == "":
                rel = parts[2].strip("/")
                return Path(cgroup_root) / rel if rel else Path(cgroup_root)
    except OSError:
        return None
    return None


def has_delegated_cgroup_v2(*, proc_root=Path("/proc"), cgroup_root=Path("/sys/fs/cgroup")):
    leaf = cgroup_v2_leaf_dir(proc_root=proc_root, cgroup_root=cgroup_root)
    if leaf is None or not leaf.is_dir():
        return False
    controllers_file = leaf / "cgroup.controllers"
    subtree_file = leaf / "cgroup.subtree_control"
    if not controllers_file.is_file() or not subtree_file.is_file():
        return False
    try:
        controllers = set(controllers_file.read_text(encoding="utf-8").split())
    except OSError:
        return False
    if not {"memory", "pids"}.issubset(controllers):
        return False
    return os.access(leaf, os.W_OK) and os.access(subtree_file, os.W_OK)


def maybe_reexec_under_systemd_run(argv, *, in_container=None):
    if sys.platform != "linux":
        return None
    if os.environ.get("WORKERLET_BENCH_DELEGATED") == "1" or os.geteuid() == 0:
        return None
    is_container = Path("/.dockerenv").exists() if in_container is None else in_container
    if is_container or has_delegated_cgroup_v2():
        return None
    systemd_run = shutil.which("systemd-run")
    if systemd_run is None:
        return None
    probe = subprocess.run(
        [systemd_run, "--user", "--scope", "--quiet", "-p", "Delegate=yes", "--", "true"],
        capture_output=True,
        text=True,
        check=False,
    )
    if probe.returncode != 0:
        detail = (probe.stderr or probe.stdout or "").strip()
        if detail:
            print(
                f"systemd-run --user unavailable ({detail}); falling back to direct cgroup check.",
                file=sys.stderr,
                flush=True,
            )
        return None
    cmd = [
        systemd_run,
        "--user",
        "--scope",
        "--quiet",
        "-p",
        "Delegate=yes",
        "--",
        sys.executable,
        "-B",
        str(Path(__file__).resolve()),
        *argv,
    ]
    env = dict(os.environ)
    env["WORKERLET_BENCH_DELEGATED"] = "1"
    print(
        "Delegating cgroup v2 scope via systemd-run --user --scope -p Delegate=yes...",
        file=sys.stderr,
        flush=True,
    )
    run = subprocess.run(cmd, env=env, check=False)
    return run.returncode


def check_linux_managed_posture(*, proc_root=Path("/proc"), cgroup_root=Path("/sys/fs/cgroup")):
    in_container = Path("/.dockerenv").exists()
    if not has_delegated_cgroup_v2(proc_root=proc_root, cgroup_root=cgroup_root):
        if in_container:
            raise RuntimeError(
                "strict Linux sandbox inside Docker requires cgroup v2 delegation and namespaces.\n"
                "Re-run the container with --privileged --cgroupns=private:\n"
                "  docker run --rm --privileged --cgroupns=private "
                "ghcr.io/rowanellis-113/workerlet-bench:latest"
            )
        raise RuntimeError(
            "workerlet --mode managed requires a writable delegated cgroup v2 scope with "
            "memory and pids controllers.\n"
            "Run under systemd delegation:\n"
            "  systemd-run --user --scope -p Delegate=yes -- python3 bench/bench.py\n"
            "Or run the multi-arch GHCR benchmark container:\n"
            "  docker run --rm --privileged --cgroupns=private "
            "ghcr.io/rowanellis-113/workerlet-bench:latest"
        )
    apparmor_userns = Path(proc_root) / "sys/kernel/apparmor_restrict_unprivileged_userns"
    if os.geteuid() != 0 and apparmor_userns.is_file():
        try:
            restricted = apparmor_userns.read_text(encoding="utf-8").strip() == "1"
        except OSError:
            restricted = False
        if restricted:
            probe = subprocess.run(
                ["unshare", "-Ur", "true"],
                capture_output=True,
                check=False,
            )
            if probe.returncode != 0:
                raise RuntimeError(
                    "Ubuntu AppArmor restricts unprivileged user namespaces "
                    "(kernel.apparmor_restrict_unprivileged_userns=1), which blocks workerlet's "
                    "strict OS sandbox for unprivileged shells.\n"
                    "Run the multi-arch GHCR container instead:\n"
                    "  docker run --rm --privileged --cgroupns=private "
                    "ghcr.io/rowanellis-113/workerlet-bench:latest\n"
                    "Or configure an AppArmor userns profile (see docs/reference/security/linux-sandbox.md)."
                )


def detect_binaries(
    args,
    *,
    priority_search_dirs=(),
    extra_search_dirs=(),
    dockerfile_path=None,
    arch=None,
):
    search_dirs = []
    for pdir in priority_search_dirs:
        if pdir is not None:
            search_dirs.append(Path(pdir))
    if args.build_dir is not None:
        search_dirs.append(args.build_dir)
    env_build = os.environ.get("BUILD_DIR")
    if env_build:
        search_dirs.append(Path(env_build))
    env_bin_dir = os.environ.get("WORKERLET_BENCH_BIN_DIR")
    if env_bin_dir:
        search_dirs.append(Path(env_bin_dir))
    for extra in extra_search_dirs:
        if extra is not None:
            search_dirs.append(Path(extra))
    cache_root = Path(getattr(args, "cache_dir", None) or DEFAULT_CACHE_DIR)
    if (cache_root / "runtimes").is_dir():
        try:
            for rt_bin in pinned_reference_runtime_dirs(
                cache_root, arch=arch, dockerfile_path=dockerfile_path
            ).values():
                if rt_bin.is_dir():
                    search_dirs.append(rt_bin)
        except (RuntimeError, OSError):
            pass
    search_dirs.append(BENCH_DIR / "bin")

    return {
        "workerlet": find_executable("workerlet", explicit=args.host, search_dirs=search_dirs),
        "workerlet-core": find_executable(
            "workerlet-core", explicit=args.worker, search_dirs=search_dirs
        ),
        "workerlet-compile": find_executable(
            "workerlet-compile", explicit=args.compiler, search_dirs=search_dirs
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
    available = ["workerlet"]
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
        if stack == "workerlet":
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
    if binaries.get("workerlet-core") is not None and binaries.get("cold-start") is not None:
        available.append("workerlet-source")
        if binaries.get("workerlet-compile") is not None:
            available.insert(0, "workerlet-bytecode")
        else:
            skipped.append("workerlet-bytecode")
    else:
        skipped.extend(["workerlet-bytecode", "workerlet-source"])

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
        if item == "workerlet":
            expanded.extend(["workerlet-bytecode", "workerlet-source"])
        elif item in COLD_STACK_ORDER:
            expanded.append(item)
        else:
            raise ValueError(f"unknown cold-start stack: {item}")

    missing = []
    for stack in expanded:
        if stack == "workerlet-source" and (
            binaries.get("workerlet-core") is None or binaries.get("cold-start") is None
        ):
            missing.append("workerlet-source (missing workerlet-core or cold-start)")
        elif stack == "workerlet-bytecode" and (
            binaries.get("workerlet-core") is None
            or binaries.get("cold-start") is None
            or binaries.get("workerlet-compile") is None
        ):
            missing.append(
                "workerlet-bytecode (missing workerlet-core, cold-start, or workerlet-compile)"
            )
        elif stack not in ("workerlet-source", "workerlet-bytecode"):
            needed = (
                "node" if stack.startswith("node") else "bun" if stack.startswith("bun") else stack
            )
            if binaries.get(needed) is None:
                missing.append(f"{stack} (missing executable '{needed}')")
    if missing:
        raise RuntimeError("requested cold-start stacks are not installed: " + ", ".join(missing))
    return expanded, []


def resolve_density_stacks(requested, binaries):
    available = ["workerlet"]
    skipped = []
    if binaries.get("workerd") is not None:
        available.append("workerd")
    else:
        skipped.append("workerd")

    if requested == ["auto"]:
        return available, skipped

    selected = [s for s in requested if s in DENSITY_STACK_ORDER]
    if not selected:
        raise ValueError("density lane supports only: workerlet, workerd")
    if "workerd" in selected and binaries.get("workerd") is None:
        raise RuntimeError("requested density stack 'workerd' is not installed")
    return selected, []


def ensure_loadgen(binaries, tmp_dir):
    if binaries.get("loadgen") is not None:
        return binaries["loadgen"]
    go_bin = shutil.which("go")
    if go_bin is None:
        raise RuntimeError(
            "missing loadgen binary and 'go' is not on PATH; pass --loadgen / --build-dir, "
            "install Go to build bench/loadgen automatically, use a v0.5.0+ release with "
            "workerlet-bench-tools, or run ghcr.io/rowanellis-113/workerlet-bench:latest"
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
        if stack == "workerlet":
            label = f"**{label}**"
        cells = [label]
        for workload in workloads:
            entry = qps[stack].get(workload)
            if entry is None:
                cells.append("—")
            else:
                val = f"{entry['qps_med']:,.1f}"
                cells.append(f"**{val}**" if stack == "workerlet" else val)
        mem = memory.get(stack, {})
        trickle = mem.get("trickle_pss_mb")
        loaded = mem.get("loaded_pss_mb")
        cells.append(f"{trickle:.1f} MiB" if trickle is not None else "—")
        loaded_str = f"{loaded:.1f} MiB" if loaded is not None else "—"
        cells.append(
            f"**{loaded_str}**" if stack == "workerlet" and loaded is not None else loaded_str
        )
        if include_efficiency:
            one_k = qps[stack].get("matrix-json-1k")
            if one_k is not None and loaded and loaded > 0:
                eff = f"{one_k['qps_med'] / loaded:,.1f}"
                cells.append(f"**{eff}**" if stack == "workerlet" else eff)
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
        if parts[0] == "workerlet" and parts[1] in ("source", "bytecode"):
            stack = f"workerlet-{parts[1]}"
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
        if stack.startswith("workerlet"):
            label = f"**{label}**"
        cells = [label]
        warm_vals = []
        for size in sizes:
            entry = results[stack].get(size)
            if entry is None:
                cells.append("—")
            else:
                text = f"{entry['total_ms']:.2f} ms / {entry['pss_mb']:.1f} MiB"
                cells.append(f"**{text}**" if stack.startswith("workerlet") else text)
                if "warm_ms" in entry:
                    warm_vals.append(entry["warm_ms"])
        if warm_vals:
            lo, hi = min(warm_vals), max(warm_vals)
            warm_text = f"{lo:.3f} ms" if abs(hi - lo) < 0.0005 else f"{lo:.3f}–{hi:.3f} ms"
            cells.append(f"**{warm_text}**" if stack.startswith("workerlet") else warm_text)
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
            if stack == "workerlet":
                label = f"**{label}**"
            cells = [label, phase]
            for size in sizes:
                entry = results[key].get(size)
                if entry is None or entry["count"] is None:
                    cells.append("—")
                else:
                    text = f"{entry['count']} ({entry['pss_mb']:.1f} MiB, {entry['note']})"
                    cells.append(f"**{text}**" if stack == "workerlet" else text)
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
        str(binaries["workerlet"]),
        "--worker",
        str(binaries["workerlet-core"]),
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
        ("--worker", "workerlet-core"),
        ("--cold", "cold-start"),
        ("--compiler", "workerlet-compile"),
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
    workerd_path = binaries.get("workerd") or binaries["workerlet-core"]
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
        str(binaries["workerlet"]),
        "--worker",
        str(binaries["workerlet-core"]),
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
            "One-command local benchmark runner for workerlet (native Linux & GHCR container). "
            "Runs bench/qps-lane.py, bench/cold-start.py, and bench/density-lane.py in "
            "--observation mode with exact-bytes-v2 verification and recursive smaps_rollup PSS."
        )
    )
    profile = parser.add_mutually_exclusive_group()
    profile.add_argument(
        "--quick",
        action="store_true",
        help="run the quick observation profile (~25s for workerlet only, ~2-3 min for all 7 stacks; default)",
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
            "stacks to measure: 'auto' (workerlet + any installed reference runtimes) or explicit "
            "names such as workerlet workerd deno node-jitless bun-jitless node bun"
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
        help="workerlet CMake build directory or installed prefix",
    )
    parser.add_argument(
        "--bootstrap",
        action="store_true",
        help="download and verify workerlet release binaries + bench tools into --cache-dir",
    )
    parser.add_argument(
        "--bootstrap-all",
        action="store_true",
        help=(
            "download and verify workerlet release binaries, bench tools, and pinned "
            "workerd/deno/node/bun reference runtimes into --cache-dir"
        ),
    )
    parser.add_argument(
        "--no-bootstrap",
        action="store_true",
        help="do not auto-download workerlet release binaries when local binaries are missing",
    )
    parser.add_argument(
        "--release",
        default=None,
        help="workerlet GitHub Release tag to bootstrap (default: latest published stable release)",
    )
    parser.add_argument(
        "--libc",
        choices=("gnu", "musl"),
        default=None,
        help="Linux release libc to bootstrap (default: auto-detect gnu/manylinux_2_28 or musl)",
    )
    parser.add_argument(
        "--cache-dir",
        type=Path,
        default=Path(os.environ.get("WORKERLET_BENCH_CACHE_DIR", str(DEFAULT_CACHE_DIR))),
        help="cache directory for bootstrapped binaries (default: bench/.cache)",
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
    raw_argv = list(sys.argv[1:] if argv is None else argv)
    args = parse_args(raw_argv)
    extra_dirs = []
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
            "ghcr.io/rowanellis-113/workerlet-bench:latest",
            file=sys.stderr,
        )
        return 2

    if args.release is not None and args.build_dir is not None:
        raise ValueError("cannot combine --release with --build-dir; choose one workerlet source")

    needs_workerlet = binaries["workerlet"] is None or binaries["workerlet-core"] is None
    explicit_workerlet_selection = args.bootstrap or args.release is not None
    should_fetch_workerlet = (
        explicit_workerlet_selection
        or (
            args.bootstrap_all
            and args.build_dir is None
            and args.host is None
            and args.worker is None
        )
        or (
            needs_workerlet
            and not args.no_bootstrap
            and args.build_dir is None
            and args.host is None
            and args.worker is None
        )
    )
    priority_dirs = []
    if should_fetch_workerlet:
        tag = resolve_release_tag(args.release)
        workerlet_dir = bootstrap_workerlet_release(tag, args.cache_dir, libc=args.libc)
        if explicit_workerlet_selection or args.bootstrap_all:
            priority_dirs.append(workerlet_dir)
        else:
            extra_dirs.append(workerlet_dir)
    if args.bootstrap_all:
        rt_bins = bootstrap_reference_runtimes(args.cache_dir)
        priority_dirs.extend(rt_bins)
    if priority_dirs or extra_dirs:
        binaries = detect_binaries(
            args, priority_search_dirs=priority_dirs, extra_search_dirs=extra_dirs
        )

    if binaries["workerlet"] is None or binaries["workerlet-core"] is None:
        print(
            "Missing workerlet or workerlet-core executable.\n"
            "Run without --no-bootstrap to auto-download the latest Linux release, "
            "install a workerlet Linux release onto PATH, or pass --build-dir /path/to/build.",
            file=sys.stderr,
        )
        return 2

    if "qps" in args.lanes or "density" in args.lanes:
        delegated_rc = maybe_reexec_under_systemd_run(raw_argv)
        if delegated_rc is not None:
            return delegated_rc
        check_linux_managed_posture()

    cpuset = args.cpuset or default_cpuset()
    workloads = list(args.workloads or (ALL_WORKLOADS if args.full else QUICK_WORKLOADS))
    sizes = list(args.sizes or (ALL_SIZES if args.full else QUICK_SIZES))

    env = dict(os.environ)
    env["WORKERLET_MANAGED"] = "1"
    env["WORKERLET_STRICT"] = "1"

    summary = {
        "profile": "full-observation" if args.full else "quick-observation",
        "publicationEligible": False,
        "cpu": cpu_model_name(),
        "kernel": platform.release(),
        "architecture": platform.machine(),
        "cpuset": cpuset,
        "binaries": {},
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
        owned_tmp = tempfile.TemporaryDirectory(prefix="workerlet-bench-")
        out_root = Path(owned_tmp.name)

    try:
        print(
            f"workerlet Local Benchmark ({summary['profile']}) | "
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
                    "no cold-start stacks available (pass --cold / --build-dir for workerlet C-ABI cold-start)"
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

        summary["binaries"] = {
            name: {
                "path": str(path),
                "version": probe_version(name, path),
            }
            for name, path in binaries.items()
            if path is not None
        }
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
