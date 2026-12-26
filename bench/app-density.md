# Independent application density

How many different apps could share a 2 GiB memory budget? This Linux
benchmark runs workerlet and workerd one at a time. It measures latency
and proportional set size (PSS) for the whole service at three app
counts, then fits a line to each runtime’s median PSS.

The [release density lane](SPEC.md#23-density-lane--benchdensity-lanesh)
measures copies of a single application. This separate observation uses
different programs with private module state. The runner writes local files.
[View the results](../docs/reference/benchmarks.md#independent-application-density)
or [switch sampling phases](https://rowanellis-113.github.io/workerlet/#economics).

## Prepare the workload

Use Linux with readable `/proc/*/smaps_rollup`, `taskset`, Python 3.12,
Node.js and npm. Reserve at least two CPUs. Eight available logical CPUs
give the service four and the client four. The runner splits smaller sets
evenly. Keep the machine otherwise idle. The benchmark does not impose
a 2 GiB limit. Leave room for both the service and the load generator.

`bench/bench.py --lanes all` runs the single-app pool search. Run
`bench/app-density.py` from the checkout for this test.

From the repository root, install the locked JavaScript dependencies once.

```sh
npm ci --ignore-scripts
npm ci --ignore-scripts --prefix examples/hono-reference
npm ci --ignore-scripts --prefix examples/itty-router-reference
```

Use a [Release build](../docs/guides/build-from-source.md) containing
`workerlet` and `workerlet-core`. Choose the workerd version pinned in
[the benchmark image](Dockerfile) for comparable runs. The runner also
accepts executables on `PATH` or the `BUILD_DIR` and `WORKERD_BIN` environment
variables. It records binary and source hashes.

## Run and replay

Check the setup with four apps, one pair of launches and two seconds
of active traffic. This run skips the extrapolation.

```sh
python3 bench/app-density.py --smoke \
  --build-dir build-release \
  --workerd /path/to/workerd
```

Use a new output directory for each full run. Omit `--out` to create a
timestamped directory under `bench/results/`.

```sh
python3 bench/app-density.py \
  --build-dir build-release \
  --workerd /path/to/workerd \
  --out bench/results/apps-run-1

python3 bench/app-density.py --verify bench/results/apps-run-1
```

Read `report.md` for the comparison and `summary.json` for the individual
rounds and fit coefficients. Keep the entire directory. Offline replay uses
the saved templates, manifest and per-launch observations. It rebuilds
the expected sources and response checks, sums process PSS, recomputes
the fit and verifies both reports. It starts no services.

## What runs

| Apps | Paired rounds | Requests per second | Active time per launch |
| ---: | ---: | ---: | ---: |
| 32 | 4 | 32 | 60 s |
| 128 | 2 | 128 | 60 s |
| 256 | 2 | 256 | 60 s |

Each larger set keeps every earlier app. Each block of four contains
the [Hono handler](../examples/hono-reference/src/entry-default.js),
the [itty-router handler](../examples/itty-router-reference/src/entry-router.js),
the [orders API](bench-apps/qps-worker.mjs) and a generated pricing program.
The first three cycle through five routes.
The pricing program cycles through 20 groups of 21 functions. Each
deployment uses its own fee calculation and counter. Apps within a
family share code. The results apply to this four-family mix. A fleet of
unrelated codebases or tenants sharing one program can use different
amounts of memory.

Both runtimes use the same JS sources, IDs, inputs and one HTTP listener.
workerlet uses the managed Host and one strict worker per application.
workerd uses one service per application and a JS gateway in the same
process. Memory includes routing and the full service tree. The client
and sampler run on separate CPUs outside that tree.

1. Alternate launch order within each size. Start fresh for every trial.
   Check readiness and pin the service PIDs and their start times.
2. Send one request to each app, then 99 more per app. After each phase,
   take five PSS readings a second apart and use their median.
3. Stagger one request per app per second. Measure latency from the
   scheduled start until the last response byte. Sample PSS every second.
   A client dispatch p99 above 5 ms invalidates the full comparison.
4. Verify every response, including the final continuity check. Require
   the exact status, body, binding ID, module counter and computed fee.
   Reject a changed process tree, missed sample or incomplete cleanup.

A full `independent-apps-v1` run checks 288,512 responses across 16
launches. The benchmark records traffic percentiles, median active PSS
and the highest one-second sample for each launch. The
[`benchmark_app_density` tests](../tests/test_benchmark_app_density.py)
check the workload, timing, replay and fit without running a service.

## Read the estimate

For each launch, use the median PSS during traffic. For each app count,
take the median across launches. The highest-sample view uses the
median of the per-launch maxima. Neither value captures every peak.

Each count receives equal weight. The model fits total memory in MiB as
`fixed + per_app × apps`. Estimated density is `(2048 − fixed) / per_app`.
The last column refits only the 128- and 256-app results. Large differences
indicate that the estimate depends on the chosen counts.

**Only the three measured counts are observations.** The projection assumes
that the same marginal cost holds beyond 256 applications. A hard memory
limit, a different working set, startup peaks or CPU contention can change
the result. PSS snapshots can miss short peaks. Compare runs with the same
protocol, sources, CPU allocation and load before attributing a change
to a runtime.

## Refresh the charts

The README, [benchmark reference](../docs/reference/benchmarks.md#independent-application-density)
and [performance site](../perf-site/README.md) share one set of trial
summaries. For the v0.7.0 charts, use the binaries from the verified density
record and reserve CPUs 0–3 for the service and 4–7 for the client.

After a full run, replay the evidence and regenerate the charts.

```sh
python3 tools/refresh-documentation-data.py --app-density bench/results/apps-run-1
python3 tools/generate-readme-charts.py
python3 tools/refresh-documentation-data.py --check
python3 tools/generate-readme-charts.py --check
```

Check the figures in the benchmark reference and the README against
`report.md`. Keep the raw directory for replay. The refresh saves the trial summaries in
[`app-density-v070.json`](../docs/data/app-density-v070.json) and leaves
the three release archives unchanged.
