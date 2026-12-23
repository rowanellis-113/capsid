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
| Measured source | `9649f8e19cb40ffd29c397a110cd9ee7a93c6a0f` (clean untagged `release/v0.6.1` `0.6.1` commit; `sourceTag: ""`, `pointVersion: "0.6.1"`, `pointRelease: "v0.6.1"`) |
| Measured tree | `9330016816ae784fac2a9056d7c52081f1ea01eb` |
| Session | `local-wsl-v061-v4-20261215T103209Z-9649f8e` |
| Contract / matrix | `capsid-perf-lane-v4` (seven-stack across three reference tiers + `dynamic-api` + `hono-api`) |
| Completed measurement date | 2026-12-15 UTC |
| Machine/lane | i5-12400F; 12 logical CPUs; measured set 0–3; WSL2 Linux |
| Runtime posture | Clean local Release/LTO (`CAPSID_ENABLE_DEBUGGER=OFF` with `tjsc -m -s -s` stripped bootstrap, `CAPSID_USE_MIMALLOC=OFF`, Tier 1 IPC/Host/Worker memory hygiene + Phase 1 `CPBCAC01` local bytecode cache & borrowed RO source mapping, `txiki.js v26.11.0` + `quickjs-turbo` `1188f5e7` `LINUX_X86_64` native register-frame VM, `QJS_SetTurboDefaults` PIC-only `own_bytecode_tail=OFF` + `property_ic_warmup=12` + pre-`READY` `JS_PurgePropertyIC`); strict C-ABI cold workers; managed/strict serving and density |
| Reference binaries | workerd `v1.20261202.1` (`workerd 2026-12-02`), Node.js `v26.13.1`, Bun `1.4.5`, Deno `2.9.8` |
| Record status | All three lanes and whole-session replay passed (`2094` evidence files with compact density archives) |
| Distributed packages | Not measured; release packaging checks are separate |

The earlier `v0.6.0` (`c6ca855`, `v4`), `0.5.0` (`e753aa3`, `v4`), `0.4.3` (`62ed82b`, `v4`), `0.4.2` (`892c1c2`, `v4`), `0.4.0-r2` (`e099b36`, `v4`), `0.4.0`
(`15156cd`, `v4`), `v0.3.1-beta.1` (`6d4cc61`, `v3`), `v0.3.0-beta.5` (`c7a80b9`,
QuickJS-NG 0.15.1, `v3`), and historical unverified `v0.2.2` records remain
preserved as separate selectable points in `perf-site/data.js` (10 selectable
points total; the intermediate `0.3.2-dev` `24671d9`, untagged `beta.4` `82eaab9`,
and `v1` `485b29b` review/source manifests remain preserved in `docs/data/`).

## Serving and Memory (Three-Tier Pure-JS + Hono Matrix)

These are medians of five 15-second measured rounds, after five seconds of
warm-up, using 64 keep-alive connections and 64 in-flight requests. Each round
verifies exact frozen bytes (`exact-bytes-v2`, zero errors/timeouts/mismatches).
`dynamic-api` executes per-request `new URL` query parsing, header reads, an
`async` microtask boundary, dynamic 8-item JSON order construction, FNV-1a
checksum calculation (`x-bench-checksum`), and `JSON.stringify`; `hono-api`
benchmarks Hono `4.13.23` routing, middleware headers, parameters, and JSON serialization.

| Stack | Reference tier / isolation | JSON 1 KiB | JSON 16 KiB | Stream 1 KiB | Dynamic API | Hono API | Trickle PSS MiB | Loaded PSS MiB | 1K QPS/MiB |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Capsid | T1 · Strict Linux OS sandbox (NS+Landlock+Seccomp) | 79937.7 | 30875.1 | 68977.2 | 47621.5 | 19552.1 | 15.8 | 25.2 | 3172.13 |
| workerd | T1 · V8 Isolate | 38885.1 | 25636.1 | 28241.4 | 28374.2 | 23806.5 | 59.9 | 501.7 | 77.51 |
| Deno | T1 · Permission sandbox (`--allow-net=127.0.0.1`) | 151808.8 | 50447.2 | 87862.6 | 58491.9 | 38091.8 | 43.1 | 62.0 | 2448.53 |
| Node `--jitless` | T2 · Single process (no sandbox, V8 no-JIT) | 12520.6 | 12800.2 | 11011.8 | 9230.3 | 3442.2 | 58.6 | 131.5 | 95.21 |
| Bun `--jitless` | T2 · Single process (no sandbox, `BUN_JSC_useJIT=0`) | 148040.2 | 48642.7 | 129343.8 | 45298.9 | 20548.7 | 30.1 | 36.8 | 4022.83 |
| Node.js | T3 · Single process (no sandbox, V8 JIT) | 115630.8 | 46486.9 | 91580.9 | 53803.1 | 22121.4 | 63.1 | 177.5 | 651.44 |
| Bun | T3 · Single process (no sandbox, JSC JIT) | 149384.7 | 50072.9 | 142084.7 | 80686.3 | 60821.9 | 32.0 | 47.9 | 3118.68 |

Trickle is 15 seconds at 10 req/s on a fresh forest, **before** loaded traffic.
PSS includes the complete owned service forest; rounded roles need not sum to
the independently rounded total. Latency percentiles in the raw summaries are
from the last measured round, not medians across five rounds.

## Cold Start and Density

Cold start ends at the first validated response. Each cell has one discarded
run plus five measured rounds; 50 warm requests and stable worker-tree PSS are
recorded separately (under `v3`/`v4`, cold and QPS PSS settle checks allow an
explicit `32 KiB` allocator page-flap tolerance while density remains exact
`0 KiB`).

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

The C-ABI probe itself is excluded from cold worker PSS. Other stacks use the
recorded HTTP client/transport rather than the IPC entry, so transport overhead
must not be presented as an engine-only comparison. All sizes/stacks and the
matching binary/compiler identities are in the site data and archives.

Density uses a 2048 MiB budget and original coverage/startup/request deadlines.
Every worker/cell must complete one cold or 100 warm requests; counts below are
budget-limited, not arbitrary cap-limited observations.

| Stack | Phase | 10 KiB | 100 KiB | 1 MiB |
| --- | --- | ---: | ---: | ---: |
| Capsid workers | Cold | 793 | 691 | 287 |
| Capsid workers | Warm | 779 | 680 | 285 |
| workerd cells | Cold | 888 | 765 | 346 |
| workerd cells | Warm | 562 | 516 | 270 |

These sampled windows do not prove long-duration memory retention or universal
maximum density. Heap diagnostics, service-tree PSS, individual worker cost and
pool counts are different metrics and must not be substituted for each other.

## WebSocket and SSE Long-Running Stability

Alongside the three-lane `capsid-perf-lane-v4` session, the exact same clean Release+LTO Linux binaries (`9649f8e`, `CAPSID_ENABLE_DEBUGGER=OFF`) were evaluated under open-stream and long-duration WebSocket/SSE workloads where retention is sampled **before EOF/close** as well as after cleanup on the exact same Worker PID ([machine-readable stability record](../data/stability-v061.json); earlier `v0.6.0` `c6ca855`, `0.5.0` `e753aa3`, and `0.4.3` `62ed82b` records preserved in `docs/data/stability-v060.json`, `docs/data/stability-v050.json`, and `docs/data/stability-v043.json`):

| Suite | Workload | Open-Stream Retention | Cleanup &amp; Same-Worker Recovery |
| --- | --- | ---: | --- |
| **80k Streams Pipelines** (`test-long-stream-memory`) | 5 pipelines (`direct`, `manual-4`, `pipeThrough-1`, `pipeThrough-4`, `pipeTo`) × 5 repeats × 80,000 chunks | `0 B` max (`0.0000 B/chunk`, 25/25 runs) | Settled delta `6,312–24,208 B`; deliberate retain-control catches `+32,460,000 B` (vs `v0.4.2` `+173,568 B` direct); backpressure, cancel, abort-pipeTo all pass |
| **30-Minute Managed SSE Soak** | 18,000 timer-paced SSE events on `capsid/app-v3` (`100 ms` interval, `1,957.9 s` active / `1,962.9 s` open) | `-168 KiB` Worker / `-916 KiB` Host PSS (`1m -> 30m`) | Worker PSS `8,071 -> 7,903 KiB` (flat `7,777–7,779 KiB` across `10m -> 25m`, `7,903 KiB` post-EOF), Host PSS `7,687 -> 6,771 KiB`, exact SHA-256, same Worker PID |
| **80k WebSocket Duplex Echo** (`test_long_stream_ws_managed.mjs`) | 40,000 text + 40,000 binary frames (`39,604 frames/s`) | `+16 KiB` Worker (`40k -> 80k`; `+24 KiB` `20k -> 80k`) / `0 KiB` Host | Worker PSS flat `8,232 KiB` from `60k -> 80k -> settled`, Host PSS `7,776 KiB`, exact SHA-256, clean Close `1000`, Host FDs `17 -> 18 -> 17` |
| **32 Concurrent WebSockets** | 32 simultaneous persistent connections × 500 frames (`16,000` frames in `0.79 s`) | `9,124 KiB` peak Worker PSS | Zero cross-talk, Host FDs `17 -> 49 -> 17`, Worker FDs constant `10`, same Worker PID |
| **200 WebSocket Churn &amp; RST** | 150 clean Close `1000` + 50 abrupt TCP RST lifecycles (`0.33 s`) | `0 KiB` Host PSS delta | `200/200` close callbacks, `0` Worker/Host FD delta, same Worker PID |
| **WebSocket Slow-TCP Backpressure** | 4,000 × 4 KiB server push (`16 MiB`) with `sock.pause()` | Bounded FetchRPC v4 byte credit | Producer stalls deterministically at `1,783 === 1,783`, resumes to `4,000/4,000` intact + Close `1000` |

## Recent Session Progression (`0.4.0` → `0.4.2` → `0.4.3` → `0.5.0` → `0.6.0` → `0.6.1`)

All seven records below ran on the same WSL2 host as separate sessions (not paired
ABBA trials; physical Windows-host exclusivity is not claimed). `0.4.2`, `0.4.3`,
`0.5.0`, `0.6.0`, and `0.6.1` ran against identical pinned reference binaries (`workerd v1.20261202.1`,
`Node v26.13.1`, `Bun 1.4.5`, and `Deno 2.9.8`):

| Dimension | `0.4.0` (`15156cd`, `v4`) | `0.4.2` (`892c1c2`, `v4`) | `0.4.3` (`62ed82b`, `v4`) | `0.5.0` (`e753aa3`, `v4`) | `0.6.0` (`c6ca855`, `v4`) | `0.6.1` (`9649f8e`, `v4`) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `matrix-json-1k` QPS (64 conn) | 41,383.1 | 73,775.7 | 76,547.7 | 74,949.9 | 71,196.1 | **79,937.7** |
| `matrix-json-16k` QPS (64 conn) | 25,067.2 | 31,802.0 | 32,726.7 | 30,488.3 | 30,452.2 | **30,875.1** |
| `stream` QPS (64 conn) | 14,488.2 | 67,463.5 | 66,937.1 | 64,845.1 | 63,296.6 | **68,977.2** |
| `dynamic-api` QPS (64 conn) | 19,962.0 | 35,505.2 | 35,271.3 | 44,932.6 | 43,420.0 | **47,621.5** |
| `hono-api` QPS (64 conn) | 7,699.9 | 13,025.2 | 13,354.0 | 18,835.3 | 17,677.6 | **19,552.1** |
| Trickle PSS (10 req/s) | 17.3 MiB | 16.1 MiB | 15.9 MiB | 14.6 MiB | 14.8 MiB | **15.8 MiB** |
| Loaded PSS (64 conn) | 21.7 MiB | 26.0 MiB | 25.9 MiB | 25.0 MiB | 24.4 MiB | **25.2 MiB** |
| 1K QPS / MiB | 1,907.1 | 2,837.5 | 2,955.5 | 2,998.0 | 2,917.9 | **3,172.1** |
| 10 KiB Bytecode Cold Start / PSS | 9.35 ms / 7.7 MiB | 8.97 ms / 7.4 MiB | 8.54 ms / 7.3 MiB | 7.80 ms / 8.1 MiB | 8.35 ms / 8.0 MiB | **7.93 ms / 7.8 MiB** |
| 1 MiB Bytecode Cold Start / PSS | 23.27 ms / 14.3 MiB | 17.13 ms / 12.4 MiB | 17.00 ms / 12.2 MiB | 14.15 ms / 12.7 MiB | 15.61 ms / 12.6 MiB | **14.77 ms / 12.3 MiB** |
| 2 GiB Density `10k` (cold / warm) | 689 / 684 (99.3% warm) | 743 / 733 (98.7% warm) | 740 / 730 (98.6% warm) | 701 / 692 (98.7% warm) | 682 / 672 (98.5% warm) | **793 / 779** (98.2% warm) |
| 2 GiB Density `100k` (cold / warm) | 491 / 490 (99.8% warm) | 525 / 520 (99.0% warm) | 521 / 517 (99.2% warm) | 543 / 538 (99.1% warm) | 536 / 531 (99.1% warm) | **691 / 680** (98.4% warm) |
| 2 GiB Density `1m` (cold / warm) | 134 / 134 (100.0% warm) | 137 / 136 (99.3% warm) | 137 / 136 (99.3% warm) | 178 / 178 (100.0% warm) | 178 / 177 (99.4% warm) | **287 / 285** (99.3% warm) |

Note: across the `9649f8e` `0.6.1` `v4` session against `workerd v1.20261202.1`, combining Tier 1 multi-tenant memory hygiene (`tjsc -m -s -s` stripped bootstrap in non-debugger builds, startup IPC buffer compaction, `128 KiB` steady-state high-watermark shrink, `8→64 KiB` adaptive `Parser`, `BoundedIdSet` on-demand doubling, post-GC `malloc_trim(0)`, and capability-gated DNS/threadpool warmup) with Phase 1 large-bundle local bytecode caching (`CPBCAC01` sidecars compiled via sandboxed `capsid-worker --compile-module`, `JS_WRITE_OBJ_SOURCE_OFFSETS` + inline `pc2line_buf`, and pre-sandbox `CAPSID_PROTOCOL_DESCRIPTOR_VERSION_3` borrowed read-only `MAP_SHARED` source mappings) lifted 2 GiB warm OS-process density to **`779 / 680 / 285`** (`+15.9% / +28.1% / +61.0%` over `v0.6.0`'s `672 / 531 / 177`, exceeding `workerd`'s `562 / 516 / 270` shared-process cells across all three bundle tiers by `+38.6%` at 10 KiB, `+31.8%` at 100 KiB, and `+5.6%` at 1 MiB), accelerated bytecode cold starts to `7.93 / 8.55 / 14.77 ms` at `7.8 / 8.2 / 12.3 MiB` (`2.66×` faster 10 KiB and `2.82×` faster 1 MiB cold start than `workerd`'s `21.12 / 41.70 ms`), and lifted QPS across all five workloads (`79,937.7` on 1 KiB JSON, `30,875.1` on 16 KiB JSON, `68,977.2` on 1 KiB streaming, `47,621.5` on `dynamic-api`, and `19,552.1` on `hono-api`; `19.9×` lower loaded PSS than `workerd`'s `501.7 MiB` and `40.9×` higher 1K QPS/MiB at `3,172.13` vs `77.51`).

## Evidence and Replay

The [session review](../data/performance-review-v061.json) binds the three successful
lanes, four quiet windows, twelve density boundaries, nine executables and
clean `release/v0.6.1` `0.6.1` Git tree ([source manifest](../data/performance-source-manifest-v061.json)).
Physical Windows-host exclusivity is **not** claimed.

Nine complete verified archive records are indexed in
[archive-index.json](../../perf-site/archive-index.json) (27 verified archive
bundles totaling `26,216` packed files — `26,189` non-checksum evidence files
plus 27 checksum manifests, `560.9 MiB` compressed): `0.6.1` local rebuild (`2094`
evidence files), `v0.6.0` local rebuild (`2092`
evidence files; [review](../data/performance-review-v060.json),
[source manifest](../data/performance-source-manifest-v060.json)), `0.5.0` local rebuild (`2083`
evidence files; [review](../data/performance-review-v050.json),
[source manifest](../data/performance-source-manifest-v050.json)), `0.4.3` local rebuild (`2092`
evidence files; [review](../data/performance-review-v043.json),
[source manifest](../data/performance-source-manifest-v043.json)), `0.4.2` local rebuild (`2083` evidence files;
[review](../data/performance-review-v042.json),
[source manifest](../data/performance-source-manifest-v042.json)), `0.4.0-r2`
local rebuild (`2083` evidence files;
[review](../data/performance-review-v041.json),
[source manifest](../data/performance-source-manifest-v041.json)), `0.4.0`
local rebuild (`4662` files;
[review](../data/performance-review-v040.json),
[source manifest](../data/performance-source-manifest-v040.json)),
`v0.3.1-beta.1` local rebuild (`4481` files;
[review](../data/performance-review-v031-beta1.json),
[source manifest](../data/performance-source-manifest-v031-beta1.json)), and
`v0.3.0-beta.5` local rebuild (`4546` files;
[review](../data/performance-review-v030-beta5.json)). Earlier review and source
manifests for `0.3.2-dev` ([review](../data/performance-review-v032.json),
[source manifest](../data/performance-source-manifest-v032.json)), untagged
`beta.4` ([review](../data/performance-review.json)), and the `v1` cross-language
point ([source manifest](../data/performance-source-manifest.json)) remain
preserved in `docs/data/`.
The [transport index](../../perf-site/archive-index.json) records every bundle
SHA-256 digest, file count, compressed byte size, uncompressed length, and
GitHub Release download URL. Site preparation (`bench/prepare-perf-site.py`):

1. verifies every archive digest (fetching missing `.tar.gz` bundles from the recorded GitHub Release URLs);
2. restores only bounded regular portable members into a new scratch directory;
3. runs the unchanged complete lane/point validation and replays raw metrics across `v4` and `v3`;
4. verifies every original checksum and stages `data.js` plus static dashboard files (raw `.tar.gz` archives stay hosted on GitHub Releases rather than copied into the Pages artifact).

Compression changes transport, not the accepted source, samples, counts, budgets
or verdict. It is not permission to repair a failed run. The
[site instructions](../../perf-site/README.md) describe replay/downloads.

## Historical Comparisons and Limits

The archived `v1` point (`485b29b`, 2026-11-16, cross-language Capsid / workerd /
FastAPI / Flask / PHP Slim: Capsid `9341.6 / 8090.2 / 6491.7 QPS`, `14.0 / 18.0 MiB`
PSS, `738 / 509 / 128` warm workers) and the historical unverified `v0.2.2` point
(`9489.7 / 7109.1 / 6523.2 QPS`, `882 / 568 / 132` warm workers) are preserved
unchanged. Do not infer a formal paired gain or single-variable causal attribution
across different matrix contracts (`v1` vs `v3`) or unverified historical points.

Beta.4 and beta.5 are separate sessions; the reference versions changed, so the
charts do not establish a paired optimization gain between them. Physical-host
equivalence and engine-only attribution are not claimed. Diagnostic ABBA
percentages cannot be added to this result.

The normative protocol is [bench/SPEC.md](../../bench/SPEC.md); the
[archive contract](../../bench/perf-evidence.md) defines failure and provenance
rules. Source, fixture, controller, configuration and environment changes need
their own matching evidence. Required CI acceptance alone is not a benchmark.

## Reproducing Benchmarks Locally

For a quick comparison on Linux, run the CLI from the repository root.
The first command downloads the latest available Capsid release into
`bench/.cache/`. The second adds all reference runtimes and all three tests.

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

