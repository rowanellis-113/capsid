# Performance: Current Measurements and Methodology

Reviewed 2026-12-13 for `v0.6.0`. The latest sealed whole-session measurement
uses a **local WSL2 Release/LTO rebuild** (`CAPSID_ENABLE_DEBUGGER=OFF`) of the
untagged `dev/v0.5.0` snapshot `0.5.0` (`e753aa3`, 2026-12-10, powered by
`txiki.js v26.11.0` + `quickjs-turbo` `1188f5e7` / `v0.17.0` native register-frame
VM, C ABI v8, FetchRPC v4, Native Module Worker `capsid/app-v3`, `EventSource`,
policy-isolated HTTP/1.1 + HTTP/2 client pooling, single-worker CDP debugger
compiled OFF for Release, and Elastic OS Process Pools). It measures that
build, **not any distributed release package** (including `v0.6.0`, `v0.5.2`, `v0.5.1`, `v0.5.0`, `v0.4.3`,
and `v0.4.2`). The [current status](release-status.md) and
[generated data](../data/current-status.json) bind the release status alongside
this recorded local measurement.

## Latest Accepted Record (`capsid-perf-lane-v4`)

| Field | Recorded value |
| --- | --- |
| Measured source | `e753aa3ada7626b3c45759cfcfacbd7b4c8a4f5e` (clean untagged `dev/v0.5.0` commit; `sourceTag: ""`, `pointVersion: "0.5.0"`, `pointRelease: "v0.5.0"`) |
| Measured tree | `9b1577125fb3b61cba9bbaae71923055dd82f317` |
| Session | `local-wsl-v050-v4-20261210T040137Z-e753aa3` |
| Contract / matrix | `capsid-perf-lane-v4` (seven-stack across three reference tiers + `dynamic-api` + `hono-api`) |
| Completed measurement date | 2026-12-10 UTC |
| Machine/lane | i5-12400F; 12 logical CPUs; measured set 0–3; WSL2 Linux |
| Runtime posture | Clean local Release/LTO (`CAPSID_ENABLE_DEBUGGER=OFF`, `CAPSID_USE_MIMALLOC=OFF`, `txiki.js v26.11.0` + `quickjs-turbo` `1188f5e7` `LINUX_X86_64` native register-frame VM, `QJS_SetTurboDefaults` PIC-only `own_bytecode_tail=OFF` + `property_ic_warmup=12` + pre-`READY` `JS_PurgePropertyIC`); strict C-ABI cold workers; managed/strict serving and density |
| Reference binaries | workerd `v1.20261202.1` (`workerd 2026-12-02`), Node.js `v26.13.1`, Bun `1.4.5`, Deno `2.9.8` |
| Record status | All three lanes and whole-session replay passed (`2083` evidence files with compact density archives) |
| Distributed packages | Not measured; release packaging checks are separate |

The earlier `0.4.3` (`62ed82b`, `v4`), `0.4.2` (`892c1c2`, `v4`), `0.4.0-r2` (`e099b36`, `v4`), `0.4.0`
(`15156cd`, `v4`), `v0.3.1-beta.1` (`6d4cc61`, `v3`), `v0.3.0-beta.5` (`c7a80b9`,
QuickJS-NG 0.15.1, `v3`), and historical unverified `v0.2.2` records remain
preserved as separate selectable points in `perf-site/data.js` (8 selectable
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
| Capsid | T1 · Strict Linux OS sandbox (NS+Landlock+Seccomp) | 74949.9 | 30488.3 | 64845.1 | 44932.6 | 18835.3 | 14.6 | 25.0 | 2998.00 |
| workerd | T1 · V8 Isolate | 37395.2 | 23119.3 | 27100.7 | 27578.0 | 23393.5 | 59.8 | 486.4 | 76.88 |
| Deno | T1 · Permission sandbox (`--allow-net=127.0.0.1`) | 152830.6 | 48763.3 | 89145.6 | 58347.7 | 38273.0 | 42.7 | 121.5 | 1257.87 |
| Node `--jitless` | T2 · Single process (no sandbox, V8 no-JIT) | 12445.3 | 12761.8 | 10998.8 | 9324.3 | 3457.9 | 58.6 | 131.0 | 95.00 |
| Bun `--jitless` | T2 · Single process (no sandbox, `BUN_JSC_useJIT=0`) | 144521.2 | 46733.6 | 129115.7 | 45332.8 | 20907.8 | 33.5 | 37.7 | 3833.45 |
| Node.js | T3 · Single process (no sandbox, V8 JIT) | 115000.7 | 46337.8 | 90168.1 | 55497.7 | 21986.6 | 62.7 | 175.5 | 655.27 |
| Bun | T3 · Single process (no sandbox, JSC JIT) | 145446.6 | 48373.9 | 142698.3 | 82911.2 | 57182.5 | 35.5 | 51.1 | 2846.31 |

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
| Capsid · bytecode | 7.80 ms / 8.1 MiB | 8.13 ms / 8.6 MiB | 14.15 ms / 12.7 MiB | 0.040–0.042 |
| Capsid · source | 8.15 ms / 8.2 MiB | 12.20 ms / 8.9 MiB | 63.63 ms / 15.7 MiB | 0.040–0.042 |
| Bun | 9.24 ms / 32.8 MiB | 14.05 ms / 34.4 MiB | 60.34 ms / 43.4 MiB | 0.107–0.111 |
| Bun `--jitless` | 13.88 ms / 30.8 MiB | 14.46 ms / 32.2 MiB | 60.64 ms / 41.6 MiB | 0.106–0.108 |
| workerd | 21.99 ms / 60.7 MiB | 23.24 ms / 62.9 MiB | 40.90 ms / 75.6 MiB | 0.159–0.167 |
| Deno | 45.46 ms / 37.9 MiB | 55.83 ms / 39.2 MiB | 133.52 ms / 46.0 MiB | 0.119–0.123 |
| Node.js | 48.44 ms / 60.9 MiB | 48.46 ms / 61.4 MiB | 69.80 ms / 76.5 MiB | 0.183–0.195 |
| Node `--jitless` | 73.99 ms / 90.0 MiB | 74.17 ms / 90.6 MiB | 94.62 ms / 104.9 MiB | 0.173–0.184 |

The C-ABI probe itself is excluded from cold worker PSS. Other stacks use the
recorded HTTP client/transport rather than the IPC entry, so transport overhead
must not be presented as an engine-only comparison. All sizes/stacks and the
matching binary/compiler identities are in the site data and archives.

Density uses a 2048 MiB budget and original coverage/startup/request deadlines.
Every worker/cell must complete one cold or 100 warm requests; counts below are
budget-limited, not arbitrary cap-limited observations.

| Stack | Phase | 10 KiB | 100 KiB | 1 MiB |
| --- | --- | ---: | ---: | ---: |
| Capsid workers | Cold | 701 | 543 | 178 |
| Capsid workers | Warm | 692 | 538 | 178 |
| workerd cells | Cold | 887 | 759 | 346 |
| workerd cells | Warm | 562 | 516 | 270 |

These sampled windows do not prove long-duration memory retention or universal
maximum density. Heap diagnostics, service-tree PSS, individual worker cost and
pool counts are different metrics and must not be substituted for each other.

## WebSocket and SSE Long-Running Stability

Alongside the three-lane `capsid-perf-lane-v4` session, the exact same clean Release+LTO Linux binaries (`e753aa3`, `CAPSID_ENABLE_DEBUGGER=OFF`) were evaluated under open-stream and long-duration WebSocket/SSE workloads where retention is sampled **before EOF/close** as well as after cleanup on the exact same Worker PID ([machine-readable stability record](../data/stability-v050.json); earlier `0.4.3` `62ed82b` record preserved in `docs/data/stability-v043.json`):

| Suite | Workload | Open-Stream Retention | Cleanup &amp; Same-Worker Recovery |
| --- | --- | ---: | --- |
| **80k Streams Pipelines** (`test-long-stream-memory`) | 5 pipelines (`direct`, `manual-4`, `pipeThrough-1`, `pipeThrough-4`, `pipeTo`) × 5 repeats × 80,000 chunks | `0 B` (`0.0000 B/chunk`, 25/25 runs) | Settled delta `6,312–28,304 B`; deliberate retain-control catches `+32,460,000 B` (vs `v0.4.2` `+173,568 B` direct); backpressure, cancel, abort-pipeTo all pass |
| **30-Minute Managed SSE Soak** | 18,000 timer-paced SSE events on `capsid/app-v3` (`100 ms` interval, `1,944.6 s` active / `1,949.6 s` open) | `0 KiB` Worker &amp; Host PSS (`1m -> 30m`) | Worker PSS `8,221 -> 8,221 KiB` (`8,221 KiB` post-EOF), Host PSS `5,843 -> 5,843 KiB`, exact SHA-256, same Worker PID |
| **80k WebSocket Duplex Echo** (`test_long_stream_ws_managed.mjs`) | 40,000 text + 40,000 binary frames (`40,609 frames/s`) | `0 KiB` (`40k -> 80k` open; `+24 KiB` `20k -> 80k`) | Worker PSS `8,532 KiB`, Host PSS `5,984 KiB`, exact SHA-256, clean Close `1000`, Host FDs `17 -> 18 -> 17` |
| **32 Concurrent WebSockets** | 32 simultaneous persistent connections × 500 frames (`16,000` frames in `0.78 s`) | `9,440 KiB` peak Worker PSS | Zero cross-talk, Host FDs `17 -> 49 -> 17`, Worker FDs constant `10`, same Worker PID |
| **200 WebSocket Churn &amp; RST** | 150 clean Close `1000` + 50 abrupt TCP RST lifecycles (`0.31 s`) | `0 KiB` Host PSS delta | `200/200` close callbacks, `0` Worker/Host FD delta, same Worker PID |
| **WebSocket Slow-TCP Backpressure** | 4,000 × 4 KiB server push (`16 MiB`) with `sock.pause()` | Bounded FetchRPC v4 byte credit | Producer stalls deterministically at `1,762 === 1,762`, resumes to `4,000/4,000` intact + Close `1000` |

## Recent Session Progression (`0.4.0` → `0.4.0-r2` → `0.4.2` → `0.4.3` → `0.5.0`)

All five records below ran on the same WSL2 host as separate sessions (not paired
ABBA trials; physical Windows-host exclusivity is not claimed). `0.4.2`, `0.4.3`,
and `0.5.0` ran against identical pinned reference binaries (`workerd v1.20261202.1`,
`Node v26.13.1`, `Bun 1.4.5`, and `Deno 2.9.8`):

| Dimension | `0.4.0` (`15156cd`, `v4`) | `0.4.0-r2` (`e099b36`, `v4`) | `0.4.2` (`892c1c2`, `v4`) | `0.4.3` (`62ed82b`, `v4`) | `0.5.0` (`e753aa3`, `v4`) |
| --- | ---: | ---: | ---: | ---: | ---: |
| `matrix-json-1k` QPS (64 conn) | 41,383.1 | 71,839.5 | 73,775.7 | 76,547.7 | **74,949.9** |
| `matrix-json-16k` QPS (64 conn) | 25,067.2 | 25,823.4 | 31,802.0 | 32,726.7 | **30,488.3** |
| `stream` QPS (64 conn) | 14,488.2 | 63,626.8 | 67,463.5 | 66,937.1 | **64,845.1** |
| `dynamic-api` QPS (64 conn) | 19,962.0 | 34,014.2 | 35,505.2 | 35,271.3 | **44,932.6** |
| `hono-api` QPS (64 conn) | 7,699.9 | 12,704.4 | 13,025.2 | 13,354.0 | **18,835.3** |
| Trickle PSS (10 req/s) | 17.3 MiB | 16.2 MiB | 16.1 MiB | 15.9 MiB | **14.6 MiB** |
| Loaded PSS (64 conn) | 21.7 MiB | 25.1 MiB | 26.0 MiB | 25.9 MiB | **25.0 MiB** |
| 1K QPS / MiB | 1,907.1 | 2,862.1 | 2,837.5 | 2,955.5 | **2,998.0** |
| 10 KiB Bytecode Cold Start / PSS | 9.35 ms / 7.7 MiB | 8.90 ms / 8.2 MiB | 8.97 ms / 7.4 MiB | 8.54 ms / 7.3 MiB | **7.80 ms / 8.1 MiB** |
| 1 MiB Bytecode Cold Start / PSS | 23.27 ms / 14.3 MiB | 16.71 ms / 13.0 MiB | 17.13 ms / 12.4 MiB | 17.00 ms / 12.2 MiB | **14.15 ms / 12.7 MiB** |
| 2 GiB Density `10k` (cold / warm) | 689 / 684 (99.3% warm) | 750 / 739 (98.5% warm) | 743 / 733 (98.7% warm) | 740 / 730 (98.6% warm) | **701 / 692** (98.7% warm) |
| 2 GiB Density `100k` (cold / warm) | 491 / 490 (99.8% warm) | 529 / 525 (99.2% warm) | 525 / 520 (99.0% warm) | 521 / 517 (99.2% warm) | **543 / 538** (99.1% warm) |
| 2 GiB Density `1m` (cold / warm) | 134 / 134 (100.0% warm) | 137 / 137 (100.0% warm) | 137 / 136 (99.3% warm) | 137 / 136 (99.3% warm) | **178 / 178** (100.0% warm) |

Note: across the `e753aa3` `0.5.0` `v4` session against `workerd v1.20261202.1`, Capsid outperformed `workerd` on four of five QPS workloads (`74,949.9` vs `37,395.2` on 1 KiB JSON, `30,488.3` vs `23,119.3` on 16 KiB JSON, `64,845.1` vs `27,100.7` on 1 KiB streaming, and `44,932.6` vs `27,578.0` on `dynamic-api`) while advancing `dynamic-api` (`+27.4%`) and `hono-api` (`+41.0%`) over `0.4.3`, lowering serving PSS to `14.6 / 25.0 MiB` (`19.5×` lower loaded PSS than `workerd`'s `486.4 MiB`, `39.0×` higher 1K QPS/MiB), cutting 10 KiB / 1 MiB bytecode cold starts to `7.80 / 14.15 ms`, and packing `692 / 538 / 178` warm workers inside 2 GiB (`+23.1%` higher 10 KiB warm density than `workerd`'s `562` and `+30.9%` more 1 MiB warm workers than `0.4.3`).

## Evidence and Replay

The [session review](../data/performance-review-v050.json) binds the three successful
lanes, four quiet windows, twelve density boundaries, nine executables and
clean untagged Git tree ([source manifest](../data/performance-source-manifest-v050.json)).
Physical Windows-host exclusivity is **not** claimed.

Seven complete verified archive records are indexed in
[archive-index.json](../../perf-site/archive-index.json) (21 verified archive
bundles totaling `22,030` packed files — `22,009` non-checksum evidence files
plus 21 checksum manifests, `531.4 MiB` compressed): `0.5.0` local rebuild (`2083`
evidence files), `0.4.3` local rebuild (`2092`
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

Use the Ubuntu 22.04 multi-arch (`linux/amd64`, `linux/arm64`) GHCR benchmark
image (which bundles verified Capsid binaries, `loadgen`, `cold-start`, and the
exact pinned `workerd`, `deno`, `node`, and `bun` runtimes above) or the
self-bootstrapping native Linux CLI:

```sh
# Docker (Linux / macOS / Windows — all 7 stacks included)
docker run --rm --privileged --cgroupns=private ghcr.io/rowanellis-113/capsid-bench:latest
docker run --rm --privileged --cgroupns=private ghcr.io/rowanellis-113/capsid-bench:latest --lanes all --full

# Native Linux (auto-bootstraps latest release into bench/.cache/ + delegates cgroup v2)
python3 bench/bench.py
python3 bench/bench.py --bootstrap-all --lanes all
python3 bench/bench.py --build-dir ./build-release --lanes all
```

Observation runs reproduce the exact workloads, `exact-bytes-v2` verification,
strict Linux sandbox, and recursive `smaps_rollup` PSS, but do not produce a
sealed `bench/SPEC.md` publication archive. Run `python3 bench/bench.py --help`
for all CLI flags (`--release`, `--cache-dir`, `--no-bootstrap`, `--stacks`).

## Historical source

Read the dated checkpoints and their recorded measurements in the
[English journal](../history/archives/2026-11-17/performance-benchmarks.md.txt). They are not current release instructions.

