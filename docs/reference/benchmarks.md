# Capsid benchmarks

[Run a benchmark](#reproducing-benchmarks-locally) · [Explore charts](https://rowanellis-113.github.io/capsid/) · [Replay a record](#evidence-and-replay)

The README and performance site use the latest complete Linux measurement
that passed archive replay. Check the [measured build](#latest-accepted-record-capsid-perf-lane-v4)
before comparing it with a local run. The source checkout, published
binaries and measured build can differ.

| Question | Measurement | How to read it |
| --- | --- | --- |
| How much traffic can it serve? | Requests per second (QPS) | Compare the same workload and connection count. Check latency alongside throughput. |
| What memory does it use? | Proportional set size (PSS) | Each process counts its share of shared pages. Serving PSS includes the Host and workers. |
| How quickly does it start? | Time to the first validated response | Capsid uses its C ABI. Other stacks use HTTP. The times include the respective transports. |
| How many apps fit? | Live apps within 2 GiB | Each cold app handles one request. Each warm app handles 100. A workerd cell shares a process with other cells. |

The Node.js rows measure Node.js as a separate runtime. To try Node APIs
in Capsid, see the [compatibility guide](../guides/use-nodejs-compat.md).

## Current benchmark inputs

The v0.7 checkout pins workerd `v1.20261217.1`
(`workerd 2026-12-17`), Node.js `v26.15.1`, Bun `1.5.0` and Deno `2.9.10`.
The serving workload uses Hono `5.0.5` on all seven stacks. The workerd
compatibility date remains `2026-08-20`. The binary version and the
application compatibility date are independent.

The Hono upgrade changes the routing implementation under test. Compare new
results with a fresh baseline using the same inputs. The measurements below
retain their original runtime and framework versions.

## Latest Accepted Record (`capsid-perf-lane-v4`)

| Field | Recorded value |
| --- | --- |
| Measured source | `9649f8e19cb40ffd29c397a110cd9ee7a93c6a0f` (untagged v0.6.1 candidate) |
| Measured tree | `9330016816ae784fac2a9056d7c52081f1ea01eb` |
| Session | `local-wsl-v061-v4-20261215T103209Z-9649f8e` |
| Date and machine | 2026-12-15 UTC, WSL2 Linux on i5-12400F, CPUs 0–3 of 12 |
| Build | Release with LTO, debugger and mimalloc off, txiki.js v26.11.0 and QuickJS-Turbo `1188f5e7` |
| Sandbox | Strict Linux workers through the C ABI for cold start and through the managed Host for serving and density |
| Reference binaries | workerd `v1.20261202.1` (`workerd 2026-12-02`), Node.js `v26.13.1`, Bun `1.4.5`, Deno `2.9.8` |
| Evidence | All three tests passed replay across 2,094 files. This session measured a local build. |

## Serving and memory

The table shows median requests per second over five 15-second rounds
with 64 keep-alive connections, 64 requests in flight and five seconds of
warm-up. Every response matched the expected bytes (`exact-bytes-v2`).

**Dynamic API** parses the URL and headers, awaits a microtask, builds an
eight-item order, computes an FNV-1a checksum and serializes the JSON.
**Hono API** uses Hono §4.13.23` for routing, middleware, parameters and JSON.

| Stack | Reference tier / isolation | JSON 1 KiB | JSON 16 KiB | Stream 1 KiB | Dynamic API | Hono API | Trickle PSS MiB | Loaded PSS MiB | 1K QPS/MiB |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Capsid | T1 · Strict Linux OS sandbox (NS+Landlock+Seccomp) | 79937.7 | 30875.1 | 68977.2 | 47621.5 | 19552.1 | 15.8 | 25.2 | 3172.13 |
| workerd | T1 · V8 Isolate | 38885.1 | 25636.1 | 28241.4 | 28374.2 | 23806.5 | 59.9 | 501.7 | 77.51 |
| Deno | T1 · Permission sandbox (`--allow-net=127.0.0.1`) | 151808.8 | 50447.2 | 87862.6 | 58491.9 | 38091.8 | 43.1 | 62.0 | 2448.53 |
| Node `--jitless` | T2 · Single process (no sandbox, V8 no-JIT) | 12520.6 | 12800.2 | 11011.8 | 9230.3 | 3442.2 | 58.6 | 131.5 | 95.21 |
| Bun `--jitless` | T2 · Single process (no sandbox, `BUN_JSC_useJIT=0`) | 148040.2 | 48642.7 | 129343.8 | 45298.9 | 20548.7 | 30.1 | 36.8 | 4022.83 |
| Node.js | T3 · Single process (no sandbox, V8 JIT) | 115630.8 | 46486.9 | 91580.9 | 53803.1 | 22121.4 | 63.1 | 177.5 | 651.44 |
| Bun | T3 · Single process (no sandbox, JSC JIT) | 149384.7 | 50072.9 | 142084.7 | 80686.3 | 60821.9 | 32.0 | 47.9 | 3118.68 |

Trickle measures a fresh service at 10 requests per second for 15 seconds
before load. PSS includes the entire service process tree. Each total
rounds independently. Raw latency percentiles come from the last round.

## Cold start and density

Cold start ends at the first validated response. Each configuration runs
once before the five measured rounds. The probe then measures 50 warm
requests. Cold and serving PSS readings can differ by up to 32 KiB while
settling. Density requires an exact match.

| Runtime | 10 KiB total ms / PSS | 100 KiB total ms / PSS | 1 MiB total ms / PSS | Warm request ms |
| --- | ---: | ---: | ---: | ---: |
| Capsid · bytecode | 7.93 ms / 7.8 MiB | 8.55 ms / 8.2 MiB | 14.77 ms / 12.3 MiB | 0.040–0.043 |
| Capsid · source | 8.41 ms / 8.4 MiB | 12.69 ms / 8.5 MiB | 67.10 ms / 14.8 MiB | 0.043 |
| Bun | 8.47 ms / 29.3 MiB | 13.71 ms / 30.9 MiB | 60.25 ms / 39.8 MiB | 0.104–0.106 |
| Bun `--jitless` | 8.70 ms / 27.5 MiB | 14.03 ms / 28.9 MiB | 60.49 ms / 38.3 MiB | 0.104 |
| workerd | 21.12 ms / 61.4 MiB | 22.75 ms / 63.3 MiB | 41.70 ms / 76.1 MiB | 0.158–0.172 |
| Deno | 51.09 ms / 39.5 MiB | 55.59 ms / 40.4 MiB | 122.61 ms / 47.7 MiB | 0.114–0.123 |
| Node.js | 43.33 ms / 61.0 MiB | 48.26 ms / 61.4 MiB | 69.03 ms / 76.6 MiB | 0.174–0.197 |
| Node `--jitless` | 68.82 ms / 85.8 MiB | 74.43 ms / 86.4 MiB | 94.63 ms / 100.7 MiB | 0.169–0.177 |

Cold PSS excludes the C ABI test client. The other runtimes use HTTP.
These timings include transport overhead.

Density uses a 2 GiB budget with fixed startup, coverage and request
deadlines. Each app completes one cold or 100 warm requests. The memory
budget determined the counts in this session.

| Stack | Phase | 10 KiB | 100 KiB | 1 MiB |
| --- | --- | ---: | ---: | ---: |
| Capsid workers | Cold | 793 | 691 | 287 |
| Capsid workers | Warm | 779 | 680 | 285 |
| workerd cells | Cold | 888 | 765 | 346 |
| workerd cells | Warm | 562 | 516 | 270 |

These counts describe resident applications after each workload. They do
not predict how many tenants can sustain traffic at the same time.

## WebSocket and SSE stability

The [stability tests](../data/stability-v061.json) used the same Linux
build. They sampled memory with streams open and checked recovery
on the same worker after cleanup.

| Test | During the run | After cleanup |
| --- | --- | --- |
| Five stream pipelines, 80,000 chunks each | No retained bytes across 25 runs. The retention control detected 32,460,000 B. | Settled change of 6,312–24,208 B |
| 30-minute SSE, 18,000 events | From minutes 1 to 30, worker PSS fell 168 KiB and Host PSS fell 916 KiB. | Worker PSS 7,903 KiB, response digest matched |
| WebSocket echo, 80,000 frames | Worker PSS rose 16 KiB over the last 40,000 frames. Host PSS held steady. | Clean close, Host file descriptors returned to 17 |
| 32 concurrent WebSockets | 16,000 frames with no cross-talk, peak worker PSS 9,124 KiB | Host file descriptors returned to 17, worker stayed at 10 |
| 150 clean closes and 50 resets | Host PSS unchanged | All 200 callbacks ran, no net change in file descriptors |
| Slow TCP reader, 4,000 messages of 4 KiB | The sender paused at 1,783 messages until the reader resumed. | All 4,000 arrived intact, close code 1000 |

## Evidence and replay

- Check the [session review](../data/performance-review-v061.json) and
  [source manifest](../data/performance-source-manifest-v061.json) for the
  exact inputs, binary identities and run conditions.
- Find the original files in the [archive index](../../perf-site/archive-index.json)
  and [replay the record](../../perf-site/README.md#restore-and-independently-check-an-existing-point)
  to verify the summaries without running the workloads again.
- Use the [chart selector](https://rowanellis-113.github.io/capsid/) for earlier
  sessions. The [original comparison tables](https://github.com/rowanellis-113/capsid/blob/1c5137df7edb10b3c1fefe83d2ea3325a6e090e4/docs/reference/benchmarks.md)
  preserve the detailed history. Changes in hardware, reference runtimes or
  workload versions can affect the results. Use matched runs to measure
  the effect of a code change.

## Reproducing Benchmarks Locally

For a quick comparison on Linux, run the CLI from the repository root.
The first command uses a local installation or downloads the latest release
into `bench/.cache/`. The second adds all pinned runtimes and all three tests.

```sh
python3 bench/bench.py
python3 bench/bench.py --bootstrap-all --lanes all
```

To measure a build from this checkout, point the runner at its build directory.

```sh
python3 bench/bench.py --build-dir ./build-release --lanes all
```

The benchmark container includes the reference runtimes. It requires a
privileged Linux container with a private cgroup namespace. Use a dedicated
benchmark machine. The ordinary application image has different requirements.

```sh
docker run --rm --privileged --cgroupns=private \
  ghcr.io/rowanellis-113/capsid-bench:latest

docker run --rm --privileged --cgroupns=private \
  ghcr.io/rowanellis-113/capsid-bench:latest --lanes all --full
```

Check the versions in the output. A local run, even with `--full`, produces
an observation. A [publishable record](../../bench/SPEC.md) requires all
three tests from one session and replay of the archived evidence. Use
`python3 bench/bench.py --help` for runtime selection and cache options.

## Historical source

Read the dated checkpoints and their recorded measurements in the
[English journal](../history/archives/2026-11-17/performance-benchmarks.md.txt). They are not current release instructions.
