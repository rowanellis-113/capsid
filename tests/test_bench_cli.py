#!/usr/bin/env python3
"""Unit tests and workflow/container audits for bench/bench.py and GHCR image."""

import importlib.util
from pathlib import Path
import re
import tempfile
import unittest


REPO_ROOT = Path(__file__).resolve().parent.parent
BENCH_SCRIPT = REPO_ROOT / "bench" / "bench.py"
DOCKERFILE = REPO_ROOT / "bench" / "Dockerfile"
WORKFLOW = REPO_ROOT / ".github" / "workflows" / "bench-image.yml"


def load_bench_module():
    spec = importlib.util.spec_from_file_location("capsid_bench_cli", BENCH_SCRIPT)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class BenchCliTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.bench = load_bench_module()

    def test_cpuset_formatting_and_cap(self):
        self.assertEqual(self.bench.format_cpuset([0, 1, 2, 3]), "0-3")
        self.assertEqual(self.bench.format_cpuset([0, 2, 3, 5]), "0,2-3,5")
        self.assertEqual(self.bench.default_cpuset(affinity={0, 1}, max_cpus=4), "0-1")
        self.assertEqual(self.bench.default_cpuset(affinity=range(16), max_cpus=4), "0-3")
        self.assertEqual(self.bench.default_cpuset(affinity={0, 2, 4, 6, 8}, max_cpus=4), "0,2,4,6")

    def test_qps_stack_auto_detection_and_fail_closed_explicit(self):
        binaries = {
            "capsid-host": Path("/usr/local/bin/capsid-host"),
            "capsid-worker": Path("/usr/local/bin/capsid-worker"),
            "node": Path("/usr/bin/node"),
            "workerd": None,
            "deno": None,
            "bun": None,
        }
        stacks, skipped = self.bench.resolve_qps_stacks(["auto"], binaries)
        self.assertEqual(stacks, ["capsid", "node-jitless", "node"])
        self.assertEqual(skipped, ["workerd", "deno", "bun-jitless", "bun"])

        with self.assertRaisesRegex(RuntimeError, "workerd"):
            self.bench.resolve_qps_stacks(["capsid", "workerd"], binaries)

        with self.assertRaisesRegex(ValueError, "unknown QPS stack"):
            self.bench.resolve_qps_stacks(["capsid", "python"], binaries)

    def test_cold_and_density_stack_resolution(self):
        binaries = {
            "capsid-worker": Path("/usr/local/bin/capsid-worker"),
            "capsid-bytecode-compile": Path("/usr/local/bin/capsid-bytecode-compile"),
            "cold-start": Path("/usr/local/bin/cold-start"),
            "workerd": Path("/usr/local/bin/workerd"),
            "deno": None,
            "node": None,
            "bun": None,
        }
        cold_stacks, cold_skipped = self.bench.resolve_cold_stacks(["auto"], binaries)
        self.assertEqual(cold_stacks, ["capsid-bytecode", "capsid-source", "workerd"])
        self.assertEqual(cold_skipped, ["deno", "node-jitless", "bun-jitless", "node", "bun"])

        density_stacks, density_skipped = self.bench.resolve_density_stacks(["auto"], binaries)
        self.assertEqual(density_stacks, ["capsid", "workerd"])
        self.assertEqual(density_skipped, [])

    def test_command_builders_always_use_observation_mode(self):
        args_quick = self.bench.parse_args(["--quick"])
        args_full = self.bench.parse_args(["--full"])
        binaries = {
            "capsid-host": Path("/bin/capsid-host"),
            "capsid-worker": Path("/bin/capsid-worker"),
            "capsid-bytecode-compile": Path("/bin/capsid-bytecode-compile"),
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
                args_quick, binaries, ["capsid", "node"], ["matrix-json-1k", "hono-api"], "0-3", out
            )
            self.assertIn("--observation", quick_cmd)
            self.assertIn("--rounds", quick_cmd)
            self.assertEqual(quick_cmd[quick_cmd.index("--rounds") + 1], "1")
            self.assertEqual(quick_cmd[quick_cmd.index("--duration") + 1], "5")

            full_cmd = self.bench.build_qps_command(
                args_full, binaries, ["capsid"], list(self.bench.ALL_WORKLOADS), "0-3", out
            )
            self.assertIn("--observation", full_cmd)
            self.assertEqual(full_cmd[full_cmd.index("--rounds") + 1], "5")
            self.assertEqual(full_cmd[full_cmd.index("--duration") + 1], "15")

            cold_cmd = self.bench.build_cold_command(
                args_quick, binaries, ["capsid-bytecode"], ["10k"], "0-3", out, out / "apps"
            )
            self.assertIn("--observation", cold_cmd)
            self.assertEqual(cold_cmd[cold_cmd.index("--warm") + 1], "20")

            density_cmd, budget = self.bench.build_density_command(
                args_quick, binaries, ["capsid"], ["10k"], "0-3", out, out / "apps"
            )
            self.assertIn("--observation", density_cmd)
            self.assertEqual(budget, 512)

    def test_markdown_formatters_for_all_lanes(self):
        qps_text = (
            "capsid matrix-json-1k qps_med=76548.0 p50_ms=0.7 p95_ms=1.1\n"
            "capsid hono-api qps_med=18162.3 p50_ms=3.2 p95_ms=5.4\n"
            "capsid lowqps_pss_mb=15.9\n"
            "capsid serving_pss_mb=25.9\n"
            "workerd matrix-json-1k qps_med=36712.0 p50_ms=1.5 p95_ms=2.3\n"
            "workerd hono-api qps_med=22059.0 p50_ms=2.8 p95_ms=4.1\n"
            "workerd lowqps_pss_mb=59.6\n"
            "workerd serving_pss_mb=495.4\n"
        )
        qps, mem = self.bench.parse_qps_cells(qps_text)
        md = self.bench.format_qps_markdown(
            qps, mem, ["capsid", "workerd"], ["matrix-json-1k", "hono-api"]
        )
        self.assertIn("**76,548.0**", md)
        self.assertIn("**18,162.3**", md)
        self.assertIn("**2,955.5**", md)
        self.assertIn("495.4 MiB", md)

        cold_text = (
            "capsid bytecode 10k total_ms=8.54 ready_ms=8.00 warm_ms=0.048 pss_mb=7.3\n"
            "workerd 10k total_ms=21.87 ready_ms=20.00 warm_ms=0.160 pss_mb=61.3\n"
        )
        cold_md = self.bench.format_cold_markdown(
            self.bench.parse_cold_cells(cold_text), ["capsid-bytecode", "workerd"], ["10k"]
        )
        self.assertIn("**8.54 ms / 7.3 MiB**", cold_md)
        self.assertIn("21.87 ms / 61.3 MiB", cold_md)

        density_text = (
            "capsid 10k workers=723 pss_mb=2046.2 phase=cold note=budget_limit\n"
            "capsid 10k workers=713 pss_mb=2047.1 phase=warm note=budget_limit\n"
        )
        density_md = self.bench.format_density_markdown(
            self.bench.parse_density_cells(density_text), ["capsid"], ["10k"], 2048
        )
        self.assertIn("**723 (2046.2 MiB, budget_limit)**", density_md)
        self.assertIn("**713 (2047.1 MiB, budget_limit)**", density_md)

    def test_dockerfile_and_ghcr_workflow_contracts(self):
        dockerfile = DOCKERFILE.read_text(encoding="utf-8")
        workflow = WORKFLOW.read_text(encoding="utf-8")
        benchmarks_doc = (REPO_ROOT / "docs" / "reference" / "benchmarks.md").read_text(
            encoding="utf-8"
        )

        # Verify Dockerfile pins the exact same reference runtime versions as docs/reference/benchmarks.md.
        for label, arg_name, doc_pattern in (
            ("Node.js", "NODE_VERSION", r"Node\.js `v([0-9.]+)`"),
            ("Bun", "BUN_VERSION", r"Bun `([0-9.]+)`"),
            ("Deno", "DENO_VERSION", r"Deno `([0-9.]+)`"),
            ("workerd", "WORKERD_VERSION", r"workerd `(v[0-9.]+)`"),
        ):
            doc_match = re.search(doc_pattern, benchmarks_doc)
            docker_match = re.search(rf"^ARG {arg_name}=([^\s]+)$", dockerfile, re.MULTILINE)
            self.assertIsNotNone(doc_match, f"benchmarks.md missing {label} version")
            self.assertIsNotNone(docker_match, f"Dockerfile missing {arg_name}")
            self.assertEqual(
                docker_match.group(1),
                doc_match.group(1),
                f"Dockerfile {arg_name} must match docs/reference/benchmarks.md",
            )

        self.assertIn(
            'ENTRYPOINT ["python3", "-B", "/opt/capsid-bench/bench/bench.py"]', dockerfile
        )
        self.assertIn("amd64)", dockerfile)
        self.assertIn("arm64)", dockerfile)

        # Verify GHCR workflow pins all third-party actions to immutable 40-char SHAs,
        # verifies release archive checksums, covers both amd64 and arm64, and smoke-tests before push.
        uses = re.findall(r"^\s*uses:\s*([^@\s]+)@([^\s#]+)", workflow, re.MULTILINE)
        self.assertGreater(len(uses), 0, "bench-image.yml must pin its actions")
        for action, rev in uses:
            self.assertRegex(
                rev, r"^[0-9a-f]{40}$", f"{action} must be pinned to a 40-character commit SHA"
            )
        for required in (
            "linux-musl-x86_64",
            "linux-musl-arm64",
            "sha256sum -c",
            "--privileged --cgroupns=private",
            "docker buildx imagetools create",
            "packages: write",
        ):
            self.assertIn(required, workflow)


if __name__ == "__main__":
    unittest.main()
