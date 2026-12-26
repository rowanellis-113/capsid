# Run workerlet benchmarks

Run these commands from the repository root on Linux. Start with a short
throughput test. The runner uses workerlet on your path or downloads and
verifies the latest Linux release in `bench/.cache/`. It also tests
reference runtimes it finds locally.

```sh
python3 bench/bench.py
```

To compare the pinned runtimes, run all three standard lanes. Throughput
and startup cover seven stacks. Density compares copies of one app on
workerlet and workerd.

```sh
python3 bench/bench.py --bootstrap-all --lanes all
```

The default quick profile tests the 10K bundle at 512 MiB with 20
requests per warm copy. Add `--full` for 10K, 100K and 1M at 2 GiB with
100 requests per warm copy. Both profiles check service PSS after traffic.
Run [independent apps](#measure-independent-applications) separately.

To measure your own [Release build](../docs/guides/build-from-source.md),
select its directory and disable downloads.

```sh
python3 bench/bench.py --build-dir ./build-release --lanes all --no-bootstrap
```

The native runner can request cgroup v2 delegation through
`systemd-run --user --scope -p Delegate=yes`. For a prebuilt environment,
use the privileged benchmark image on a dedicated Linux machine.
Append `--lanes all --full` for all workloads and rounds.

```sh
docker run --rm --privileged --cgroupns=private \
  ghcr.io/rowanellis-113/workerlet-bench:latest
```

Each command produces a local observation. See the [published results](../docs/reference/benchmarks.md)
for measured versions and the [protocol](SPEC.md) for release runs.

## Measure independent applications

[Application density](app-density.md) runs workerlet and workerd separately at
32, 128 and 256 applications. It reports service memory, request latency
and a linear estimate at 2 GiB. The existing density lane still measures
copies of one application. [Compare the results](../docs/reference/benchmarks.md#independent-application-density).

After [preparing the three locked dependencies](app-density.md#prepare-the-workload),
start with a four-application smoke test. Remove `--smoke` for the full run.

```sh
python3 bench/app-density.py \
  --build-dir build-release \
  --workerd /path/to/workerd \
  --smoke
```

## Refresh the benchmark inputs

The [current benchmark inputs](../docs/reference/benchmarks.md#current-benchmark-inputs)
are separate from the versions recorded in each published session. The local
runner reads its runtime pins from `bench/Dockerfile`. Check both Linux
architectures for downloadable binaries before changing those pins.

The Hono serving workload shares the exact dependency pinned by
`examples/hono-reference`. After changing its package and lockfile, run the
following from the repository root.

```sh
npm ci --ignore-scripts
npm ci --ignore-scripts --prefix examples/hono-reference
node bench/build-qps-hono.mjs
node bench/build-qps-hono.mjs --check
```

Commit both generated bundles together. The independent app benchmark
also builds the Hono and itty-router examples from their own package locks.
The [compatibility suite](../docs/reference/frameworks/README.md) covers
those frameworks plus H3 and Elysia.

## Choose a tool

| Task | Entry point | What it checks |
| --- | --- | --- |
| Measure independent apps | [`app-density.py`](app-density.md) | Service PSS and latency under staggered traffic at fixed app counts |
| Run a local comparison | `bench.py`, `Dockerfile` | Available runtimes, workloads and command options |
| Generate load | `build.sh`, `loadgen/` | Fixed concurrency, warm-up and exact response bytes |
| Measure throughput | `qps-lane.sh` | Five JavaScript workloads across seven stacks, including Hono. The runner counts the whole service process tree. |
| Measure cold start | `cold-start.sh` | Time to a valid response for source, bytecode and reference runtimes |
| Count copies of one app | `density-lane.sh` | Cold and warm copy counts within a service PSS budget |
| Check a session | `collect-perf-point.py` | Lane completeness, matching source and binaries, raw samples and derived metrics |
| Replay a record | `perf_archive.py`, `prepare-perf-site.py` | Archive contents, checksums and site data |

Use `--help` on a controller for its options. The [workload sources](bench-apps/)
include the shared Hono app. Node.js and Bun each use the same binary for
both modes. Node.js takes `--jitless` and Bun uses `BUN_JSC_useJIT=0`.
Deno runs with `--allow-net=127.0.0.1 --no-prompt --no-config`.

## Test the tools

With a Linux testing build in `BUILD`, run the following checks.
They exercise the clients and fixtures without collecting a release session.

```sh
cmake --build BUILD --target benchmark-loadgen
ctest --test-dir BUILD --no-tests=error --output-on-failure \
  -R '^benchmark_(loadgen_correctness|qps_control|qps_producer|qps_probe)$'

cmake --build BUILD --target benchmark-cold-start test-benchmark-cold-measurement
ctest --test-dir BUILD --no-tests=error --output-on-failure \
  -R '^benchmark_cold_(measurement|tool)$'

ctest --test-dir BUILD --no-tests=error --output-on-failure \
  -R '^benchmark_(app_density|density_control|density_producer|tool_boundaries)$'
```

The build creates `BUILD/benchmark-tools/loadgen` and `BUILD/cold-start`.
The separate A/B tests in `tests/test_host_single_worker_ab_evidence.mjs`
use `run-ab.sh` and fake components to check how the harness handles errors.

## Compare builds

For a runtime comparison, keep the application bundle, load generator,
CPU set and request schedule fixed. Record the order of the builds.
The [v0.7.0 comparison](../docs/reference/benchmarks.md#what-changed-between-builds)
shows why results taken on different days can tell a different story.
The [session review](../docs/data/performance-review-v070.json) records
the bundle checksum, per-round QPS and last-round latency.

## Review a result

For a release, run all three lanes in one quiet Linux session. Record the
build and tool identities, CPU set, four quiet windows, exact responses,
raw rounds, process-tree PSS and cleanup. Keep failed probes and the
original limits. Guest readings alone cannot establish host exclusivity.

Follow the [archive contract](perf-evidence.md) to collect a new version
or the [site instructions](../perf-site/README.md#restore-and-independently-check-an-existing-point)
to replay a recorded run. Replay needs at least 14 GiB of scratch space.
It restores the original files without running the workloads again.
