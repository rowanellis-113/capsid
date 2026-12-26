#!/usr/bin/env python3
"""Unit tests and workflow/container audits for bench/bench.py and GHCR image."""

import importlib.util
import json
import re
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
BENCH_SCRIPT = REPO_ROOT / "bench" / "bench.py"
TAG_POLICY_SCRIPT = REPO_ROOT / "tools" / "bench-image-tag-policy.py"
DOCKERFILE = REPO_ROOT / "bench" / "Dockerfile"
WORKFLOW = REPO_ROOT / ".github" / "workflows" / "bench-image.yml"
RELEASE_WORKFLOW = REPO_ROOT / ".github" / "workflows" / "release.yml"


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class BenchCliTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.bench = load_module("workerlet_bench_cli", BENCH_SCRIPT)
        cls.tag_policy = load_module("workerlet_bench_tag_policy", TAG_POLICY_SCRIPT)

    def test_cpuset_formatting_and_cap(self):
        self.assertEqual(self.bench.format_cpuset([0, 1, 2, 3]), "0-3")
        self.assertEqual(self.bench.format_cpuset([0, 2, 3, 5]), "0,2-3,5")
        self.assertEqual(self.bench.default_cpuset(affinity={0, 1}, max_cpus=4), "0-1")
        self.assertEqual(self.bench.default_cpuset(affinity=range(16), max_cpus=4), "0-3")
        self.assertEqual(self.bench.default_cpuset(affinity={0, 2, 4, 6, 8}, max_cpus=4), "0,2,4,6")

    def test_qps_stack_auto_detection_and_fail_closed_explicit(self):
        binaries = {
            "workerlet": Path("/usr/local/bin/workerlet"),
            "workerlet-core": Path("/usr/local/bin/workerlet-core"),
            "node": Path("/usr/bin/node"),
            "workerd": None,
            "deno": None,
            "bun": None,
        }
        stacks, skipped = self.bench.resolve_qps_stacks(["auto"], binaries)
        self.assertEqual(stacks, ["workerlet", "node-jitless", "node"])
        self.assertEqual(skipped, ["workerd", "deno", "bun-jitless", "bun"])

        with self.assertRaisesRegex(RuntimeError, "workerd"):
            self.bench.resolve_qps_stacks(["workerlet", "workerd"], binaries)

        with self.assertRaisesRegex(ValueError, "unknown QPS stack"):
            self.bench.resolve_qps_stacks(["workerlet", "python"], binaries)

    def test_cold_and_density_stack_resolution(self):
        binaries = {
            "workerlet-core": Path("/usr/local/bin/workerlet-core"),
            "workerlet-compile": Path("/usr/local/bin/workerlet-compile"),
            "cold-start": Path("/usr/local/bin/cold-start"),
            "workerd": Path("/usr/local/bin/workerd"),
            "deno": None,
            "node": None,
            "bun": None,
        }
        cold_stacks, cold_skipped = self.bench.resolve_cold_stacks(["auto"], binaries)
        self.assertEqual(cold_stacks, ["workerlet-bytecode", "workerlet-source", "workerd"])
        self.assertEqual(cold_skipped, ["deno", "node-jitless", "bun-jitless", "node", "bun"])

        density_stacks, density_skipped = self.bench.resolve_density_stacks(["auto"], binaries)
        self.assertEqual(density_stacks, ["workerlet", "workerd"])
        self.assertEqual(density_skipped, [])

    def test_command_builders_always_use_observation_mode(self):
        args_quick = self.bench.parse_args(["--quick"])
        args_full = self.bench.parse_args(["--full"])
        binaries = {
            "workerlet": Path("/bin/workerlet"),
            "workerlet-core": Path("/bin/workerlet-core"),
            "workerlet-compile": Path("/bin/workerlet-compile"),
            "loadgen": Path("/bin/loadgen"),
            "cold-start": Path("/bin/cold-start"),
            "node": Path("/bin/node"),
            "bun": None,
            "deno": None,
            "workerd": None,
        }
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            quick_cmd = self.bench.build_qps_command(
                args_quick,
                binaries,
                ["workerlet", "node"],
                ["matrix-json-1k", "hono-api"],
                "0-3",
                out,
            )
            self.assertIn("--observation", quick_cmd)
            self.assertIn("--rounds", quick_cmd)
            self.assertEqual(quick_cmd[quick_cmd.index("--rounds") + 1], "1")
            self.assertEqual(quick_cmd[quick_cmd.index("--duration") + 1], "5")

            full_cmd = self.bench.build_qps_command(
                args_full, binaries, ["workerlet"], list(self.bench.ALL_WORKLOADS), "0-3", out
            )
            self.assertIn("--observation", full_cmd)
            self.assertEqual(full_cmd[full_cmd.index("--rounds") + 1], "5")
            self.assertEqual(full_cmd[full_cmd.index("--duration") + 1], "15")

            cold_cmd = self.bench.build_cold_command(
                args_quick, binaries, ["workerlet-bytecode"], ["10k"], "0-3", out, out / "apps"
            )
            self.assertIn("--observation", cold_cmd)
            self.assertEqual(cold_cmd[cold_cmd.index("--warm") + 1], "20")

            density_cmd, budget = self.bench.build_density_command(
                args_quick, binaries, ["workerlet"], ["10k"], "0-3", out, out / "apps"
            )
            self.assertIn("--observation", density_cmd)
            self.assertEqual(budget, 512)
            self.assertEqual(density_cmd[density_cmd.index("--warm-requests") + 1], "20")
            self.assertEqual(tuple(self.bench.QUICK_SIZES), ("10k",))
            full_density, full_budget = self.bench.build_density_command(
                args_full,
                binaries,
                ["workerlet"],
                list(self.bench.ALL_SIZES),
                "0-3",
                out,
                out / "apps",
            )
            self.assertEqual(full_budget, 2048)
            self.assertEqual(full_density[full_density.index("--warm-requests") + 1], "100")
            self.assertEqual(tuple(self.bench.ALL_SIZES), ("10k", "100k", "1m"))

    def test_markdown_formatters_for_all_lanes(self):
        qps_text = (
            "workerlet matrix-json-1k qps_med=76548.0 p50_ms=0.7 p95_ms=1.1\n"
            "workerlet hono-api qps_med=18162.3 p50_ms=3.2 p95_ms=5.4\n"
            "workerlet lowqps_pss_mb=15.9\n"
            "workerlet serving_pss_mb=25.9\n"
            "workerd matrix-json-1k qps_med=36712.0 p50_ms=1.5 p95_ms=2.3\n"
            "workerd hono-api qps_med=22059.0 p50_ms=2.8 p95_ms=4.1\n"
            "workerd lowqps_pss_mb=59.6\n"
            "workerd serving_pss_mb=495.4\n"
        )
        qps, mem = self.bench.parse_qps_cells(qps_text)
        md = self.bench.format_qps_markdown(
            qps, mem, ["workerlet", "workerd"], ["matrix-json-1k", "hono-api"]
        )
        self.assertIn("**76,548.0**", md)
        self.assertIn("**18,162.3**", md)
        self.assertIn("**2,955.5**", md)
        self.assertIn("495.4 MiB", md)

        cold_text = (
            "workerlet bytecode 10k total_ms=8.54 ready_ms=8.00 warm_ms=0.048 pss_mb=7.3\n"
            "workerd 10k total_ms=21.87 ready_ms=20.00 warm_ms=0.160 pss_mb=61.3\n"
        )
        cold_md = self.bench.format_cold_markdown(
            self.bench.parse_cold_cells(cold_text), ["workerlet-bytecode", "workerd"], ["10k"]
        )
        self.assertIn("**8.54 ms / 7.3 MiB**", cold_md)
        self.assertIn("21.87 ms / 61.3 MiB", cold_md)

        density_text = (
            "workerlet 10k workers=723 pss_mb=2046.2 phase=cold note=budget_limit\n"
            "workerlet 10k workers=713 pss_mb=2047.1 phase=warm note=budget_limit\n"
        )
        density_md = self.bench.format_density_markdown(
            self.bench.parse_density_cells(density_text), ["workerlet"], ["10k"], 2048
        )
        self.assertIn("**723 (2046.2 MiB, budget_limit)**", density_md)
        self.assertIn("**713 (2047.1 MiB, budget_limit)**", density_md)

    def test_cgroup_aware_available_memory_mb(self):
        mib = 1024 * 1024
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            proc = root / "proc"
            cg = root / "cgroup"
            (proc / "self").mkdir(parents=True)
            (proc / "meminfo").write_text(
                f"MemAvailable:   {16 * 1024 * 1024} kB\n", encoding="utf-8"
            )

            # Cgroup v2: child is unlimited, ancestor limits memory to 512 MiB with 64 MiB used.
            (proc / "self" / "cgroup").write_text("0::/parent/child\n", encoding="utf-8")
            (cg / "parent" / "child").mkdir(parents=True)
            (cg / "parent" / "memory.max").write_text(f"{512 * mib}\n", encoding="utf-8")
            (cg / "parent" / "memory.current").write_text(f"{64 * mib}\n", encoding="utf-8")
            (cg / "parent" / "child" / "memory.max").write_text("max\n", encoding="utf-8")
            (cg / "parent" / "child" / "memory.current").write_text(
                f"{32 * mib}\n", encoding="utf-8"
            )
            self.assertEqual(
                self.bench.available_memory_mb(proc_root=proc, cgroup_root=cg),
                448,
                "ancestor cgroup v2 remaining quota must cap available memory below 512+256 MiB",
            )

            # Child tighter than ancestor: 256 MiB limit, 56 MiB used -> 200 MiB remaining.
            (cg / "parent" / "child" / "memory.max").write_text(f"{256 * mib}\n", encoding="utf-8")
            (cg / "parent" / "child" / "memory.current").write_text(
                f"{56 * mib}\n", encoding="utf-8"
            )
            self.assertEqual(self.bench.available_memory_mb(proc_root=proc, cgroup_root=cg), 200)

            # Cgroup v1 memory controller with 512 MiB limit and 128 MiB usage -> 384 MiB.
            cg1 = root / "cgroup_v1"
            (cg1 / "memory" / "docker" / "ctr1").mkdir(parents=True)
            (proc / "self" / "cgroup").write_text("4:memory:/docker/ctr1\n", encoding="utf-8")
            (cg1 / "memory" / "memory.limit_in_bytes").write_text(
                "9223372036854771712\n", encoding="utf-8"
            )
            (cg1 / "memory" / "memory.usage_in_bytes").write_text(f"{10 * mib}\n", encoding="utf-8")
            (cg1 / "memory" / "docker" / "ctr1" / "memory.limit_in_bytes").write_text(
                f"{512 * mib}\n", encoding="utf-8"
            )
            (cg1 / "memory" / "docker" / "ctr1" / "memory.usage_in_bytes").write_text(
                f"{128 * mib}\n", encoding="utf-8"
            )
            self.assertEqual(self.bench.available_memory_mb(proc_root=proc, cgroup_root=cg1), 384)

            # Unlimited cgroup falls back to host MemAvailable (400 MiB).
            (proc / "meminfo").write_text(f"MemAvailable:   {400 * 1024} kB\n", encoding="utf-8")
            (cg1 / "memory" / "docker" / "ctr1" / "memory.limit_in_bytes").write_text(
                "9223372036854771712\n", encoding="utf-8"
            )
            self.assertEqual(self.bench.available_memory_mb(proc_root=proc, cgroup_root=cg1), 400)

    def test_bench_image_latest_tag_policy(self):
        self.assertTrue(self.tag_policy.should_update_latest("v0.5.0", ["v0.4.3"]))
        self.assertTrue(self.tag_policy.should_update_latest("v0.5.0", ["v0.4.3", "v0.5.0"]))
        self.assertFalse(
            self.tag_policy.should_update_latest("v0.4.3", ["v0.4.3", "v0.5.0"]),
            "republishing an older stable tag must not regress :latest",
        )
        self.assertFalse(self.tag_policy.should_update_latest("v0.9.0", ["v0.10.0"]))
        self.assertTrue(self.tag_policy.should_update_latest("v0.10.0", ["v0.9.0", "v0.10.0"]))
        self.assertFalse(
            self.tag_policy.should_update_latest("v0.6.0-rc.1", ["v0.5.0"]),
            "prereleases must never update :latest",
        )
        with tempfile.TemporaryDirectory() as tmp:
            rel_json = Path(tmp) / "releases.json"
            rel_json.write_text(
                json.dumps(
                    [
                        [
                            {"tag_name": "v0.6.0", "draft": False, "prerelease": True},
                            {"tag_name": "v0.6.1-rc.1", "draft": False, "prerelease": True},
                            {"tag_name": "v0.7.0", "draft": True, "prerelease": False},
                            {"tag_name": "v0.5.0", "draft": False, "prerelease": False},
                        ],
                        [
                            {"tag_name": "v0.4.3", "draft": False, "prerelease": False},
                        ],
                    ]
                ),
                encoding="utf-8",
            )
            stable = self.tag_policy.load_published_stable_tags(releases_json=rel_json)
            self.assertEqual(stable, ["v0.5.0", "v0.4.3"])
            self.assertFalse(self.tag_policy.should_update_latest("v0.4.3", stable))
            self.assertTrue(self.tag_policy.should_update_latest("v0.5.0", stable))
            # Pure-numeric tag marked prerelease=true on GitHub is excluded from `stable`,
            # so --require-published-stable rejects it even though its semver looks stable.
            self.assertFalse(
                self.tag_policy.should_update_latest(
                    "v0.6.0", stable, require_published_stable=True
                ),
                "pure-numeric prerelease/draft tag must not update :latest",
            )
            self.assertTrue(
                self.tag_policy.should_update_latest(
                    "v0.5.0", stable, require_published_stable=True
                )
            )

    def test_dockerfile_and_ghcr_workflow_contracts(self):
        dockerfile = DOCKERFILE.read_text(encoding="utf-8")
        workflow = WORKFLOW.read_text(encoding="utf-8")
        release_workflow = RELEASE_WORKFLOW.read_text(encoding="utf-8")
        bench_source = BENCH_SCRIPT.read_text(encoding="utf-8")
        readme = (REPO_ROOT / "README.md").read_text(encoding="utf-8")
        benchmarks_doc = (REPO_ROOT / "docs" / "reference" / "benchmarks.md").read_text(
            encoding="utf-8"
        )

        current_inputs = benchmarks_doc.split("## Current benchmark inputs", 1)[1].split(
            "## Latest Accepted Record", 1
        )[0]
        for label, arg_name, doc_pattern in (
            ("Node.js", "NODE_VERSION", r"Node\.js `v([0-9.]+)`"),
            ("Bun", "BUN_VERSION", r"Bun `([0-9.]+)`"),
            ("Deno", "DENO_VERSION", r"Deno `([0-9.]+)`"),
            ("workerd", "WORKERD_VERSION", r"workerd `(v[0-9.]+)`"),
        ):
            doc_match = re.search(doc_pattern, current_inputs)
            docker_match = re.search(rf"^ARG {arg_name}=([^\s]+)$", dockerfile, re.MULTILINE)
            self.assertIsNotNone(doc_match, f"benchmarks.md missing {label} version")
            self.assertIsNotNone(docker_match, f"Dockerfile missing {arg_name}")
            self.assertEqual(
                docker_match.group(1),
                doc_match.group(1),
                f"Dockerfile {arg_name} must match docs/reference/benchmarks.md",
            )

        self.assertIn(
            'ENTRYPOINT ["python3", "-B", "/opt/workerlet-bench/bench/bench.py"]', dockerfile
        )
        self.assertIn("FROM ubuntu:22.04 AS runtime", dockerfile)
        self.assertIn("AS builder-workerlet-gnu", dockerfile)
        self.assertIn("AS builder-workerlet-musl", dockerfile)
        self.assertIn("amd64)", dockerfile)
        self.assertIn("arm64)", dockerfile)

        # Verify GHCR workflow pins all third-party actions to immutable 40-char SHAs,
        # uses workflow_call (not suppressed release: published), verifies release archive checksums,
        # guards :latest via bench-image-tag-policy.py, covers both amd64 and arm64, and smoke-tests before push.
        uses = re.findall(r"^\s*uses:\s*([^@\s]+)@([^\s#]+)", workflow, re.MULTILINE)
        self.assertGreater(len(uses), 0, "bench-image.yml must pin its actions")
        for action, rev in uses:
            self.assertRegex(
                rev, r"^[0-9a-f]{40}$", f"{action} must be pinned to a 40-character commit SHA"
            )
        self.assertNotIn("types: [published]", workflow)
        self.assertNotIn("--slurp --jq", workflow)
        self.assertNotIn("--jq 'add // []'", workflow)
        for required in (
            "workflow_call:",
            "linux-musl-x86_64",
            "linux-musl-arm64",
            "sha256sum -c",
            "publish-latest:",
            "group: bench-image-latest",
            "cancel-in-progress: false",
            "tools/bench-image-tag-policy.py",
            "--require-published-stable",
            "--privileged --cgroupns=private",
            "docker buildx imagetools create",
            "packages: write",
        ):
            self.assertIn(required, workflow)

        # Verify release.yml invokes bench-image.yml and workerlet-image.yml after package matrix
        # finishes on stable tags, and packages static Linux bench helper tools.
        self.assertRegex(
            release_workflow,
            r"  bench_image:\r?\n    needs: package\r?\n"
            r"    if: \$\{\{ github\.event_name == 'push' && startsWith\(github\.ref, 'refs/tags/v'\) && !contains\(github\.ref_name, '-'\) \}\}\r?\n"
            r"    uses: \./\.github/workflows/bench-image\.yml",
        )
        self.assertRegex(
            release_workflow,
            r"  workerlet_image:\r?\n    needs: package\r?\n"
            r"    if: \$\{\{ github\.event_name == 'push' && startsWith\(github\.ref, 'refs/tags/v'\) && !contains\(github\.ref_name, '-'\) \}\}\r?\n"
            r"    uses: \./\.github/workflows/workerlet-image\.yml",
        )
        self.assertIn("release_tag: ${{ github.ref_name }}", release_workflow)
        self.assertIn("workerlet-bench-tools-", release_workflow)
        self.assertIn("linux-gnu-x86_64", release_workflow)
        self.assertIn("linux-gnu-arm64", release_workflow)
        self.assertIn("quay.io/pypa/manylinux_2_28_x86_64", release_workflow)
        self.assertIn("quay.io/pypa/manylinux_2_28_aarch64", release_workflow)
        self.assertIn('-u "$(id -u):$(id -g)"', release_workflow)
        self.assertIn('test -x "${verify_dir}/workerlet-bench-tools-', release_workflow)

        # Dynamic QPS connection header, summary.json fields, and README all-lanes example consistency.
        self.assertIn("### QPS & Memory ({args.connections} Keep-Alive Connections)", bench_source)
        self.assertNotIn("### QPS & Memory (64 Keep-Alive Connections)", bench_source)
        self.assertIn('"connections": args.connections', bench_source)
        self.assertIn('"inflight": args.inflight', bench_source)
        self.assertIn("workerlet-bench:latest --lanes all --full", readme)

    def test_workerlet_debugger_image_and_bootstrap_contracts(self):
        debug_dockerfile = (REPO_ROOT / "docker" / "Dockerfile").read_text(encoding="utf-8")
        debug_entrypoint = (REPO_ROOT / "docker" / "workerlet-entrypoint.sh").read_text(
            encoding="utf-8"
        )
        debug_workflow = (REPO_ROOT / ".github" / "workflows" / "workerlet-image.yml").read_text(
            encoding="utf-8"
        )
        release_workflow = RELEASE_WORKFLOW.read_text(encoding="utf-8")
        deps_script = (REPO_ROOT / "tools" / "bootstrap-linux-deps.sh").read_text(encoding="utf-8")

        self.assertIn("FROM ubuntu:22.04 AS runtime", debug_dockerfile)
        self.assertIn("quay.io/pypa/manylinux_2_28_x86_64", debug_dockerfile)
        self.assertIn("quay.io/pypa/manylinux_2_28_aarch64", debug_dockerfile)
        self.assertIn("-static-libstdc++ -static-libgcc", debug_dockerfile)
        self.assertIn("-DWORKERLET_ENABLE_DEBUGGER=ON", debug_dockerfile)
        self.assertIn("workerlet-entrypoint.sh", debug_dockerfile)
        self.assertIn("TCP4:127.0.0.1:${inspect_port}", debug_entrypoint)
        self.assertIn("TCP6:[::1]:${inspect_port}", debug_entrypoint)
        self.assertIn('bridge_mode="${WORKERLET_CONTAINER_INSPECT_BRIDGE:-0}"', debug_entrypoint)

        # Provider SHA-256 locks must stay synchronized across release.yml, docker/Dockerfile,
        # and tools/bootstrap-linux-deps.sh.
        openssl_sha = re.search(r"OPENSSL_SHA256:\s*([0-9a-f]{64})", release_workflow)
        cares_sha = re.search(r"CARES_SHA256:\s*([0-9a-f]{64})", release_workflow)
        boost_sha = re.search(r"BOOST_SHA256:\s*([0-9a-f]{64})", release_workflow)
        self.assertIsNotNone(openssl_sha)
        self.assertIsNotNone(cares_sha)
        self.assertIsNotNone(boost_sha)
        self.assertIn(openssl_sha.group(1), debug_dockerfile)
        self.assertIn(cares_sha.group(1), debug_dockerfile)
        self.assertIn(boost_sha.group(1), debug_dockerfile)
        self.assertIn(openssl_sha.group(1), deps_script)
        self.assertIn(cares_sha.group(1), deps_script)
        self.assertIn(boost_sha.group(1), deps_script)

        # Verify workerlet-image.yml pins all third-party actions to 40-char SHAs, covers both
        # amd64 and arm64, enforces tag-to-commit provenance via workerlet-image-tag-policy.py,
        # smoke-tests host-network refusal + bridged CDP WebSocket attach, and publishes /workerlet.
        uses = re.findall(r"^\s*uses:\s*([^@\s]+)@([^\s#]+)", debug_workflow, re.MULTILINE)
        self.assertGreater(len(uses), 0, "workerlet-image.yml must pin its actions")
        for action, rev in uses:
            self.assertRegex(
                rev, r"^[0-9a-f]{40}$", f"{action} must be pinned to a 40-character commit SHA"
            )
        for required in (
            "linux/amd64",
            "linux/arm64",
            "/workerlet",
            "tools/workerlet-image-tag-policy.py",
            "WORKERLET_CONTAINER_INSPECT_BRIDGE=1",
            "--network=host",
            "/json/list",
            "Runtime.enable",
            'msg.get("id") == 1',
            "docker buildx imagetools create",
            "packages: write",
        ):
            self.assertIn(required, debug_workflow)

        # Verify workerlet-package.cmake fails closed on CPack packaging when WORKERLET_STATIC_PROVIDERS=OFF.
        pkg_cmake = (REPO_ROOT / "cmake" / "workerlet-package.cmake").read_text(encoding="utf-8")
        self.assertIn("if(NOT WORKERLET_STATIC_PROVIDERS)", pkg_cmake)
        self.assertIn("CPACK_INSTALL_SCRIPTS", pkg_cmake)

    def test_workerlet_image_tag_policy_provenance_and_reserved_tags(self):
        policy = load_module(
            "workerlet_image_tag_policy", REPO_ROOT / "tools" / "workerlet-image-tag-policy.py"
        )
        sha_a = "a" * 40
        sha_b = "b" * 40

        # Reserved latest tags must never be published directly by publish-manifest.
        for reserved in ("latest", "LATEST", "latest-dev"):
            with self.assertRaisesRegex(ValueError, "reserved tag"):
                policy.resolve_image_metadata(
                    event_name="workflow_dispatch",
                    ref_name="dev/v0.5.0",
                    checkout_sha=sha_a,
                    input_tag=reserved,
                    input_publish="true",
                )

        # Release tags must match the exact checkout commit SHA.
        with self.assertRaisesRegex(ValueError, "mismatched provenance"):
            policy.resolve_image_metadata(
                event_name="workflow_dispatch",
                ref_name="dev/v0.5.0",
                checkout_sha=sha_a,
                input_tag="v0.4.3",
                input_publish="true",
                tag_commit=sha_b,
            )
        with self.assertRaisesRegex(ValueError, "40-character Git commit SHA"):
            policy.resolve_image_metadata(
                event_name="workflow_call",
                ref_name="v0.5.0",
                checkout_sha=sha_a,
                input_release_tag="v0.5.0",
                input_publish="true",
                tag_commit="",
            )

        # Matching stable release tag succeeds and marks is_release_tag=True.
        ok_release = policy.resolve_image_metadata(
            event_name="workflow_call",
            ref_name="v0.5.0",
            checkout_sha=sha_a,
            input_release_tag="v0.5.0",
            input_publish="true",
            tag_commit=sha_a,
        )
        self.assertEqual(
            ok_release,
            {"image_tag": "v0.5.0", "should_publish": True, "is_release_tag": True},
        )

        # Branch push produces non-release branch tag.
        ok_branch = policy.resolve_image_metadata(
            event_name="push",
            ref_name="dev/v0.5.0",
            checkout_sha=sha_a,
        )
        self.assertEqual(
            ok_branch,
            {"image_tag": "dev-v0.5.0", "should_publish": True, "is_release_tag": False},
        )

    def test_entrypoint_opt_in_relay_ipv6_and_signal_forwarding(self):
        import os
        import signal
        import subprocess
        import sys
        import time

        if sys.platform != "linux":
            self.skipTest("entrypoint POSIX bash/signal test requires Linux")

        entrypoint = REPO_ROOT / "docker" / "workerlet-entrypoint.sh"
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            fake_bin = root / "bin"
            fake_bin.mkdir()
            sys_net = root / "sys_net"
            (sys_net / "eth0").mkdir(parents=True)
            log_file = root / "trace.log"

            # Fake `ip` supports both `addr show` and `-o -d link show dev <iface>`.
            fake_ip = fake_bin / "ip"
            fake_ip.write_text(
                "#!/bin/sh\n"
                'if [ "$1" = "-4" ]; then\n'
                '  if [ "${FAKE_IP_MODE:-veth}" = "vlan" ]; then\n'
                "    echo '6: eth0.100    inet 192.168.10.20/24 scope global eth0.100'\n"
                '  elif [ "${FAKE_IP_MODE:-veth}" = "multi" ]; then\n'
                "    echo '2: eth0    inet 172.17.0.2/16 scope global eth0'\n"
                "    echo '3: eth1    inet 10.0.0.5/24 scope global eth1'\n"
                "  else\n"
                "    echo '2: eth0    inet 172.17.0.2/16 brd 172.17.255.255 scope global eth0'\n"
                "  fi\n"
                "  exit 0\n"
                "fi\n"
                'if [ "${FAKE_IP_MODE:-veth}" = "vlan" ]; then\n'
                "  echo '6: eth0.100@eth0: <BROADCAST,UP> mtu 1500 vlan protocol 802.1Q id 100'\n"
                'elif [ "${FAKE_IP_MODE:-veth}" = "hostnic" ]; then\n'
                "  echo '2: eth0: <BROADCAST,UP> mtu 1500 qdisc fq_codel'\n"
                "else\n"
                "  echo '2: eth0@if5: <BROADCAST,UP> mtu 1500 veth addrgenmode eui64'\n"
                "fi\n",
                encoding="utf-8",
            )
            fake_ip.chmod(0o755)

            # Fake `socat` records its arguments and either fails immediately or sleeps until killed.
            fake_socat = fake_bin / "socat"
            fake_socat.write_text(
                f"#!/bin/sh\n"
                f"echo \"SOCAT:$1|$2\" >> '{log_file}'\n"
                f"if [ \"${{FAKE_SOCAT_FAIL:-0}}\" = '1' ]; then\n"
                f"  echo 'socat: E bind(172.17.0.2:9229): Address already in use' >&2\n"
                f"  exit 1\n"
                f"fi\n"
                f"exec sleep 30\n",
                encoding="utf-8",
            )
            fake_socat.chmod(0o755)

            # Fake `workerlet` logs invocation and optionally waits for TERM.
            fake_host = fake_bin / "fake-workerlet"
            fake_host.write_text(
                f"#!/bin/sh\n"
                f"echo \"HOST:$*\" >> '{log_file}'\n"
                f"if [ \"${{WAIT_TERM:-0}}\" = '1' ]; then\n"
                f"  trap 'echo HOST_GOT_TERM >> \"{log_file}\"; sleep 0.1; exit 42' TERM\n"
                f"  while true; do sleep 0.05; done\n"
                f"fi\n"
                f"exit 0\n",
                encoding="utf-8",
            )
            fake_host.chmod(0o755)

            base_env = dict(os.environ)
            base_env["PATH"] = f"{fake_bin}:{base_env.get('PATH', '')}"
            base_env["WORKERLET_HOST_BIN"] = str(fake_host)
            base_env["WORKERLET_SYS_NET_DIR"] = str(sys_net)

            # 1. Default (WORKERLET_CONTAINER_INSPECT_BRIDGE unset): no relay even with --inspect on.
            (sys_net / "eth0" / "ifindex").write_text("4\n", encoding="utf-8")
            (sys_net / "eth0" / "iflink").write_text("5\n", encoding="utf-8")
            res = subprocess.run(
                ["bash", str(entrypoint), "--inspect", "on"],
                env=base_env,
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            trace = log_file.read_text(encoding="utf-8")
            self.assertIn("HOST:--inspect on", trace)
            self.assertNotIn("SOCAT:", trace)

            # 2. Opt-in with host-network NIC (ifindex == iflink, non-veth): refused fail-closed.
            log_file.write_text("", encoding="utf-8")
            (sys_net / "eth0" / "ifindex").write_text("2\n", encoding="utf-8")
            (sys_net / "eth0" / "iflink").write_text("2\n", encoding="utf-8")
            env_bridge = dict(base_env, WORKERLET_CONTAINER_INSPECT_BRIDGE="1")
            res = subprocess.run(
                ["bash", str(entrypoint), "--inspect", "on"],
                env=dict(env_bridge, FAKE_IP_MODE="hostnic"),
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("refused", res.stderr)
            self.assertEqual(log_file.read_text(encoding="utf-8"), "")

            # 2b. Opt-in with host VLAN (ifindex != iflink, but vlan kind + lower_* + DEVTYPE=vlan):
            #     must be refused fail-closed even though ifindex != iflink.
            (sys_net / "eth0.100").mkdir(parents=True)
            (sys_net / "eth0.100" / "ifindex").write_text("6\n", encoding="utf-8")
            (sys_net / "eth0.100" / "iflink").write_text("2\n", encoding="utf-8")
            (sys_net / "eth0.100" / "uevent").write_text("DEVTYPE=vlan\n", encoding="utf-8")
            (sys_net / "eth0.100" / "lower_eth0").mkdir()
            res = subprocess.run(
                ["bash", str(entrypoint), "--inspect", "on"],
                env=dict(env_bridge, FAKE_IP_MODE="vlan"),
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("refused", res.stderr)
            self.assertEqual(log_file.read_text(encoding="utf-8"), "")

            # 2c. Opt-in with multiple global IPv4 interfaces: refused fail-closed.
            (sys_net / "eth0" / "ifindex").write_text("4\n", encoding="utf-8")
            (sys_net / "eth0" / "iflink").write_text("5\n", encoding="utf-8")
            res = subprocess.run(
                ["bash", str(entrypoint), "--inspect", "on"],
                env=dict(env_bridge, FAKE_IP_MODE="multi"),
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("refused", res.stderr)
            self.assertEqual(log_file.read_text(encoding="utf-8"), "")

            # 3. Opt-in with container veth + IPv6 [::1]:9230 selects TCP6:[::1]:9230.
            log_file.write_text("", encoding="utf-8")
            (sys_net / "eth0" / "ifindex").write_text("4\n", encoding="utf-8")
            (sys_net / "eth0" / "iflink").write_text("5\n", encoding="utf-8")
            res = subprocess.run(
                ["bash", str(entrypoint), "--inspect", "[::1]:9230"],
                env=env_bridge,
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            trace = log_file.read_text(encoding="utf-8")
            self.assertIn(
                "SOCAT:TCP4-LISTEN:9230,bind=172.17.0.2,reuseaddr,fork|TCP6:[::1]:9230",
                trace,
            )

            # 4. SIGTERM forwards to child, waits for child shutdown, and propagates exit 42.
            log_file.write_text("", encoding="utf-8")
            env_term = dict(env_bridge, WAIT_TERM="1")
            with subprocess.Popen(
                ["bash", str(entrypoint), "--inspect", "on"],
                env=env_term,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            ) as proc:
                deadline = time.monotonic() + 5.0
                while time.monotonic() < deadline:
                    if "HOST:--inspect on" in log_file.read_text(encoding="utf-8"):
                        break
                    time.sleep(0.05)
                proc.send_signal(signal.SIGTERM)
                proc.communicate(timeout=5)
                rc = proc.returncode
            self.assertEqual(rc, 42, "entrypoint must wait for child and propagate its exit code")
            trace = log_file.read_text(encoding="utf-8")
            self.assertIn("HOST_GOT_TERM", trace)
            self.assertIn(
                "SOCAT:TCP4-LISTEN:9229,bind=172.17.0.2,reuseaddr,fork|TCP4:127.0.0.1:9229",
                trace,
            )

            # 5. `--inspect*=...` (`=`-joined syntax) activates the opt-in bridge relay across all
            #    three inspector flags (`--inspect=`, `--inspect-brk=`, `--inspect-wait=`).
            for eq_flag, expected_socat in (
                (
                    "--inspect-brk=on",
                    "SOCAT:TCP4-LISTEN:9229,bind=172.17.0.2,reuseaddr,fork|TCP4:127.0.0.1:9229",
                ),
                (
                    "--inspect=127.0.0.1:9231",
                    "SOCAT:TCP4-LISTEN:9231,bind=172.17.0.2,reuseaddr,fork|TCP4:127.0.0.1:9231",
                ),
                (
                    "--inspect-wait=[::1]:9232",
                    "SOCAT:TCP4-LISTEN:9232,bind=172.17.0.2,reuseaddr,fork|TCP6:[::1]:9232",
                ),
            ):
                log_file.write_text("", encoding="utf-8")
                res = subprocess.run(
                    ["bash", str(entrypoint), "--app-dir", "/app", eq_flag],
                    env=env_bridge,
                    capture_output=True,
                    text=True,
                    check=False,
                )
                self.assertEqual(res.returncode, 0, f"{eq_flag} failed: {res.stderr}")
                trace = log_file.read_text(encoding="utf-8")
                self.assertIn(expected_socat, trace, f"{eq_flag} did not start socat relay")
                self.assertIn(f"HOST:--app-dir /app {eq_flag}", trace)

            # 6. Fail-closed socat bind failure preserves socat stderr, skips workerlet, and exits 2.
            log_file.write_text("", encoding="utf-8")
            res = subprocess.run(
                ["bash", str(entrypoint), "--inspect-brk=on"],
                env=dict(env_bridge, FAKE_SOCAT_FAIL="1"),
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(res.returncode, 2)
            self.assertIn("Address already in use", res.stderr)
            self.assertIn("failed to start socat CDP bridge relay", res.stderr)
            self.assertNotIn("opt-in CDP bridge relay active", res.stderr)
            self.assertNotIn("HOST:", log_file.read_text(encoding="utf-8"))

    def test_debugger_dockerfile_layered_cache_order(self):
        debugger_dockerfile = (REPO_ROOT / "docker" / "Dockerfile").read_text(encoding="utf-8")
        debugger_dockerignore = (REPO_ROOT / "docker" / "Dockerfile.dockerignore").read_text(
            encoding="utf-8"
        )

        pos_dnf = debugger_dockerfile.find("dnf install -y perl-core")
        pos_providers_copy = debugger_dockerfile.find("COPY patches/native-providers/")
        pos_openssl = debugger_dockerfile.find("./config --prefix=/opt/workerlet-providers")
        pos_pkg_copy = debugger_dockerfile.find("COPY package.json package-lock.json /src/")
        pos_npm_ci = debugger_dockerfile.find("npm ci --ignore-scripts")
        pos_src_copy = debugger_dockerfile.find("COPY . /src")
        pos_cmake = debugger_dockerfile.find("cmake -S . -B /tmp/workerlet-build")

        for label, pos in (
            ("dnf system layer", pos_dnf),
            ("native-providers COPY", pos_providers_copy),
            ("OpenSSL build", pos_openssl),
            ("package.json COPY", pos_pkg_copy),
            ("npm ci layer", pos_npm_ci),
            ("COPY . /src", pos_src_copy),
            ("workerlet CMake build", pos_cmake),
        ):
            self.assertGreaterEqual(pos, 0, f"docker/Dockerfile missing {label}")

        self.assertLess(pos_dnf, pos_providers_copy)
        self.assertLess(pos_providers_copy, pos_openssl)
        self.assertLess(pos_openssl, pos_pkg_copy)
        self.assertLess(pos_pkg_copy, pos_npm_ci)
        self.assertLess(pos_npm_ci, pos_src_copy)
        self.assertLess(pos_src_copy, pos_cmake)
        self.assertIn("node_modules/", debugger_dockerignore)
        self.assertIn("workerlet_*_audit_report*.md", debugger_dockerignore)

    def test_bench_bootstrap_and_cgroup_helpers(self):
        versions = self.bench.parse_dockerfile_runtime_versions()
        self.assertEqual(set(versions.keys()), {"node", "bun", "deno", "workerd"})
        self.assertEqual(self.bench.resolve_release_tag("v0.5.0"), "v0.5.0")
        with self.assertRaisesRegex(ValueError, "invalid release tag"):
            self.bench.resolve_release_tag("not-a-tag")

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            arc = root / "sample.tar.gz"
            arc.write_bytes(b"workerlet-bench-sha-test")
            import hashlib

            good = hashlib.sha256(b"workerlet-bench-sha-test").hexdigest()
            sidecar = root / "sample.tar.gz.sha256"
            sidecar.write_text(f"{good}  sample.tar.gz\n", encoding="utf-8")
            self.bench._verify_sha256_sidecar(arc, sidecar)

            sidecar.write_text(f"{'0' * 64}  sample.tar.gz\n", encoding="utf-8")
            with self.assertRaisesRegex(RuntimeError, "SHA-256 mismatch"):
                self.bench._verify_sha256_sidecar(arc, sidecar)

            proc = root / "proc"
            cg = root / "cgroup"
            (proc / "self").mkdir(parents=True)
            (proc / "self" / "cgroup").write_text("0::/user.slice/app.scope\n", encoding="utf-8")
            leaf = cg / "user.slice" / "app.scope"
            leaf.mkdir(parents=True)
            (leaf / "cgroup.controllers").write_text("cpu memory pids\n", encoding="utf-8")
            (leaf / "cgroup.subtree_control").write_text("memory pids\n", encoding="utf-8")
            self.assertTrue(self.bench.has_delegated_cgroup_v2(proc_root=proc, cgroup_root=cg))

            (leaf / "cgroup.controllers").write_text("cpu io\n", encoding="utf-8")
            self.assertFalse(self.bench.has_delegated_cgroup_v2(proc_root=proc, cgroup_root=cg))

            # Versioned reference runtime cache paths must change when Dockerfile pins change.
            df_a = root / "Dockerfile.a"
            df_b = root / "Dockerfile.b"
            df_a.write_text(
                "ARG NODE_VERSION=26.13.1\nARG BUN_VERSION=1.4.5\n"
                "ARG DENO_VERSION=2.9.8\nARG WORKERD_VERSION=v1.20261202.1\n",
                encoding="utf-8",
            )
            df_b.write_text(
                "ARG NODE_VERSION=26.15.1\nARG BUN_VERSION=1.5.0\n"
                "ARG DENO_VERSION=2.9.10\nARG WORKERD_VERSION=v1.20261217.1\n",
                encoding="utf-8",
            )
            dirs_a = self.bench.pinned_reference_runtime_dirs(
                root / "cache", arch="x86_64", dockerfile_path=df_a
            )
            dirs_b = self.bench.pinned_reference_runtime_dirs(
                root / "cache", arch="x86_64", dockerfile_path=df_b
            )
            for tool in ("node", "bun", "deno", "workerd"):
                self.assertNotEqual(dirs_a[tool], dirs_b[tool])
            self.assertIn("node-26.13.1", str(dirs_a["node"]))
            self.assertIn("node-26.15.1", str(dirs_b["node"]))
            self.assertIn("workerd-v1.20261217.1", str(dirs_b["workerd"]))

            # Populating old pin cache must NOT be picked up once Dockerfile pin changes.
            dirs_a["node"].mkdir(parents=True)
            old_node = dirs_a["node"] / "node"
            old_node.write_text("#!/bin/sh\necho v26.13.1\n", encoding="utf-8")
            old_node.chmod(0o755)
            args = self.bench.parse_args(["--cache-dir", str(root / "cache")])
            detected = self.bench.detect_binaries(args, dockerfile_path=df_b, arch="x86_64")
            self.assertNotEqual(detected["node"], old_node.resolve())

            # Explicit --release must take precedence over an existing PATH workerlet.
            import os
            from unittest import mock

            fake_path_dir = root / "on_path"
            fake_path_dir.mkdir()
            for name in ("workerlet", "workerlet-core"):
                b = fake_path_dir / name
                b.write_text("#!/bin/sh\necho path-ver\n", encoding="utf-8")
                b.chmod(0o755)

            fetched_dir = root / "fetched_v043"
            (fetched_dir / "bin").mkdir(parents=True)
            for name in ("workerlet", "workerlet-core"):
                b = fetched_dir / "bin" / name
                b.write_text("#!/bin/sh\necho v0.4.3\n", encoding="utf-8")
                b.chmod(0o755)

            rt_dir = dirs_a["node"]
            called = {"release": None, "rt": 0}

            def fake_bootstrap_workerlet(tag, cache_dir, **kwargs):
                called["release"] = tag
                return fetched_dir

            def fake_bootstrap_rt(cache_dir, **kwargs):
                called["rt"] += 1
                return [rt_dir]

            with (
                mock.patch.object(self.bench.sys, "platform", "linux"),
                mock.patch.dict(os.environ, {"PATH": str(fake_path_dir)}),
                mock.patch.object(
                    self.bench, "bootstrap_workerlet_release", side_effect=fake_bootstrap_workerlet
                ),
                mock.patch.object(
                    self.bench, "bootstrap_reference_runtimes", side_effect=fake_bootstrap_rt
                ),
                mock.patch.object(self.bench, "maybe_reexec_under_systemd_run", return_value=None),
                mock.patch.object(
                    self.bench,
                    "check_linux_managed_posture",
                    side_effect=RuntimeError("stop-after-selection"),
                ),
            ):
                with self.assertRaisesRegex(RuntimeError, "stop-after-selection"):
                    self.bench.main(
                        [
                            "--bootstrap-all",
                            "--release",
                            "v0.4.3",
                            "--cache-dir",
                            str(root / "cache"),
                        ]
                    )
                self.assertEqual(called["release"], "v0.4.3")
                self.assertEqual(called["rt"], 1)

            # Contradictory --release and --build-dir must fail closed.
            with (
                mock.patch.object(self.bench.sys, "platform", "linux"),
                self.assertRaisesRegex(ValueError, "cannot combine --release with --build-dir"),
            ):
                self.bench.main(["--release", "v0.4.3", "--build-dir", str(root)])

            # systemd-run failure (no user bus) must fall through cleanly instead of exiting 1.
            fake_sr = mock.Mock(returncode=1, stdout="", stderr="Failed to connect to bus")
            with (
                mock.patch.object(self.bench.sys, "platform", "linux"),
                mock.patch.object(self.bench.os, "geteuid", return_value=1000, create=True),
                mock.patch.object(self.bench, "has_delegated_cgroup_v2", return_value=False),
                mock.patch.object(self.bench.shutil, "which", return_value="/usr/bin/systemd-run"),
                mock.patch.object(self.bench.subprocess, "run", return_value=fake_sr),
            ):
                self.assertIsNone(
                    self.bench.maybe_reexec_under_systemd_run(["--quick"], in_container=False)
                )

            # Auto-built loadgen from ensure_loadgen() must appear in final summary.json binaries.
            out_dir = root / "summary-out"
            built_loadgen = out_dir / "loadgen"

            def fake_ensure_loadgen(bins, tmp_dir):
                built_loadgen.parent.mkdir(parents=True, exist_ok=True)
                built_loadgen.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
                built_loadgen.chmod(0o755)
                bins["loadgen"] = built_loadgen
                return built_loadgen

            def fake_run_checked(cmd, env):
                qps_dir = Path(cmd[cmd.index("--out") + 1])
                qps_dir.mkdir(parents=True, exist_ok=True)
                (qps_dir / "cells.txt").write_text(
                    "workerlet matrix-json-1k qps_med=50000.0 p50_ms=0.8 p95_ms=1.2\n"
                    "workerlet lowqps_pss_mb=15.0\n"
                    "workerlet serving_pss_mb=25.0\n",
                    encoding="utf-8",
                )

            with (
                mock.patch.object(self.bench.sys, "platform", "linux"),
                mock.patch.dict(os.environ, {"PATH": str(fake_path_dir)}),
                mock.patch.object(self.bench, "maybe_reexec_under_systemd_run", return_value=None),
                mock.patch.object(self.bench, "check_linux_managed_posture", return_value=None),
                mock.patch.object(self.bench, "ensure_loadgen", side_effect=fake_ensure_loadgen),
                mock.patch.object(self.bench, "run_checked", side_effect=fake_run_checked),
            ):
                rc = self.bench.main(
                    [
                        "--no-bootstrap",
                        "--lanes",
                        "qps",
                        "--stacks",
                        "workerlet",
                        "--workloads",
                        "matrix-json-1k",
                        "--out",
                        str(out_dir),
                    ]
                )
                self.assertEqual(rc, 0)
            saved = json.loads((out_dir / "summary.json").read_text(encoding="utf-8"))
            self.assertIn("loadgen", saved["binaries"])
            self.assertEqual(saved["binaries"]["loadgen"]["path"], str(built_loadgen))

    def test_readme_svg_charts_stay_synchronized_with_receipts(self):
        import subprocess
        import sys
        import xml.etree.ElementTree as ET

        generator = REPO_ROOT / "tools" / "generate-readme-charts.py"
        self.assertTrue(generator.is_file(), "missing tools/generate-readme-charts.py")
        proc = subprocess.run(
            [sys.executable, "-B", str(generator), "--check"],
            cwd=str(REPO_ROOT),
            check=False,
            capture_output=True,
            text=True,
        )
        self.assertEqual(
            proc.returncode,
            0,
            f"README SVG charts out of sync:\nstdout={proc.stdout}\nstderr={proc.stderr}",
        )
        readme = (REPO_ROOT / "README.md").read_text(encoding="utf-8")
        assets_dir = REPO_ROOT / "docs" / "reference" / "assets"
        reference = (assets_dir.parent / "benchmarks.md").read_text(encoding="utf-8")
        for name in (
            "readme-why-dark.svg",
            "readme-why-light.svg",
            "readme-why-mobile-dark.svg",
            "readme-why-mobile-light.svg",
            "readme-density-dark.svg",
            "readme-density-light.svg",
            "readme-density-mobile-dark.svg",
            "readme-density-mobile-light.svg",
            "readme-bench-dark.svg",
            "readme-bench-light.svg",
            "readme-stability-dark.svg",
            "readme-stability-light.svg",
        ):
            svg_path = assets_dir / name
            self.assertTrue(svg_path.is_file(), f"missing generated SVG: {name}")
            self.assertIn(f"docs/reference/assets/{name}", readme)
            svg = ET.fromstring(svg_path.read_text(encoding="utf-8"))
            if name.startswith("readme-density-"):
                self.assertIn(f"assets/{name}", reference)
                self.assertEqual(len(svg.findall("{*}polyline")), 2)
                self.assertIn("Est. at 2 GiB", "".join(svg.itertext()))


if __name__ == "__main__":
    unittest.main()
