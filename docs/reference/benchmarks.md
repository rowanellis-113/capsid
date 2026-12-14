# Performance: Current Measurements and Methodology

Reviewed 2026-12-14 for `v0.6.1`. The latest sealed whole-session measurement
uses a **local WSL2 Release/LTO rebuild** (`CAPSID_ENABLE_DEBUGGER=OFF`) of the
tagged `v0.6.0` source `0.6.0` (`c6ca855`, 2026-12-13, powered by
`txiki.js v26.11.0` + `quickjs-turbo` `1188f5e7` / `v0.17.0` native register-frame
VM, C ABI v8, FetchRPC v4, Web Platform Core `CAPSID-MIN-2025-subset-v1`, Native Module Worker `capsid/app-v3`, `EventSource`,
policy-isolated HTTP/1.1 + HTTP/2 client pooling, single-worker CDP debugger
compiled OFF for Release, and Elastic OS Process Pools). It measures that local
build, **not any distributed release package** (including `v0.6.1`, `v0.6.0`, `v0.5.2`, `v0.5.1`, `v0.5.0`, `v0.4.3`,
and `v0.4.2`). The [current status](release-status.md) and
[generated data](../data/current-status.json) bind the release status alongside
this recorded local measurement.

## Latest Accepted Record (`capsid-perf-lane-v4`)

| Field | Recorded value |
| --- | --- |
| Measured source | `c6ca855139c2c9e608f04b09ebcaa2ddf6efe68d` (clean tagged `v0.6.0` commit; `sourceTag: "v0.6.0"`, `pointVersion: "0.6.0"`, `pointRelease: "v0.6.0"`) |
| Measured tree | `00e7f1891c4a2e0c1b99538f37e1f55463b218dc` |
| Session | `local-wsl-v060-v4-20261213T181521Z-c6ca855` |
| Contract / matrix | `capsid-perf-lane-v4` (seven-stack across three reference tiers + `dynamic-api` + `hono-api`) |
| Completed measurement date | 2026-12-13 UTC |
| Machine/lane | i5-12400F; 12 logical CPUs; measured set 0–3; WSL2 Linux |
| Runtime posture | Clean local Release/LTO (`CAPSID_ENABLE_DEBUGGER=OFF`, `CAPSID_USE_MIMALLOC=OFF`, `txiki.js v26.11.0` + `quickjs-turbo` `1188f5e7` `LINUX_X86_64` native register-frame VM, `QJS_SetTurboDefaults` PIC-only `own_bytecode_tail=OFF` + `property_ic_warmup=12` + pre-`READY` `JS_PurgePropertyIC`); strict C-ABI cold workers; managed/strict serving and density |
| Reference binaries | workerd `v1.20261202.1` (`workerd 2026-12-02`), Node.js `v26.13.1`, Bun `1.4.5`, Deno `2.9.8` |
| Record status | All three lanes and whole-session replay passed (`2092` evidence files with compact density archives) |
| Distributed packages | Not measured; release packaging checks are separate |

The earlier `0.5.0` (`e753aa3`, `v4`), `0.4.3` (`62ed82b`, `v4`), `0.4.2` (`892c1c2`, `v4`), `0.4.0-r2` (`e099b36`, `v4`), `0.4.0`
(`15156cd`, `v4`), `v0.3.1-beta.1` (`6d4cc61`, `v3`), `v0.3.0-beta.5` (`c7a80b9`,
QuickJS-NG 0.15.1, `v3`), and historical unverified `v0.2.2` records remain
preserved as separate selectable points in `perf-site/data.js` (9 selectable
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
| Capsid | T1 · Strict Linux OS sandbox (NS+Landlock+Seccomp) | 71196.1 | 30452.2 | 63296.6 | 43420.0 | 17677.6 | 14.8 | 24.4 | 2917.87 |
| workerd | T1 · V8 Isolate | 34837.8 | 22181.1 | 26176.1 | 25612.5 | 21719.1 | 60.0 | 481.5 | 72.35 |
| Deno | T1 · Permission sandbox (`--allow-net=127.0.0.1`) | 140456.9 | 43720.7 | 85042.5 | 55314.6 | 35709.2 | 42.9 | 119.8 | 1172.43 |
| Node `--jitless` | T2 · Single process (no sandbox, V8 no-JIT) | 11989.3 | 12146.9 | 10448.2 | 8756.6 | 3244.5 | 58.6 | 129.8 | 92.37 |
| Bun `--jitless` | T2 · Single process (no sandbox, `BUN_JSC_useJIT=0`) | 137920.6 | 44038.1 | 121463.1 | 43429.5 | 19620.3 | 32.5 | 39.4 | 3500.52 |
| Node.js | T3 · Single process (no sandbox, V8 JIT) | 111305.4 | 41485.8 | 85924.5 | 53018.0 | 20855.1 | 63.0 | 181.4 | 613.59 |
| Bun | T3 · Single process (no sandbox, JSC JIT) | 140484.5 | 46072.6 | 134097.1 | 77403.1 | 57358.3 | 34.7 | 50.7 | 2770.90 |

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
| Capsid · bytecode | 8.35 ms / 8.0 MiB | 8.98 ms / 8.4 MiB | 15.61 ms / 12.6 MiB | 0.041–0.042 |
| Capsid · source | 8.76 ms / 8.1 MiB | 12.46 ms / 9.0 MiB | 66.88 ms / 15.6 MiB | 0.042–0.042 |
| Bun | 13.88 ms / 31.8 MiB | 14.02 ms / 33.4 MiB | 65.82 ms / 42.4 MiB | 0.112–0.113 |
| Bun `--jitless` | 14.95 ms / 29.9 MiB | 14.47 ms / 31.3 MiB | 66.63 ms / 40.7 MiB | 0.113–0.115 |
| workerd | 22.33 ms / 60.8 MiB | 24.93 ms / 62.5 MiB | 43.02 ms / 74.8 MiB | 0.164–0.169 |
| Deno | 35.70 ms / 38.2 MiB | 41.09 ms / 38.9 MiB | 113.62 ms / 45.7 MiB | 0.118–0.130 |
| Node.js | 49.50 ms / 60.9 MiB | 48.78 ms / 61.4 MiB | 70.50 ms / 76.6 MiB | 0.187–0.203 |
| Node `--jitless` | 80.38 ms / 90.0 MiB | 80.21 ms / 90.6 MiB | 101.91 ms / 104.9 MiB | 0.177–0.196 |

The C-ABI probe itself is excluded from cold worker PSS. Other stacks use the
recorded HTTP client/transport rather than the IPC entry, so transport overhead
must not be presented as an engine-only comparison. All sizes/stacks and the
matching binary/compiler identities are in the site data and archives.

Density uses a 2048 MiB budget and original coverage/startup/request deadlines.
Every worker/cell must complete one cold or 100 warm requests; counts below are
budget-limited, not arbitrary cap-limited observations.

| Stack | Phase | 10 KiB | 100 KiB | 1 MiB |
| --- | --- | ---: | ---: | ---: |
| Capsid workers | Cold | 682 | 536 | 178 |
| Capsid workers | Warm | 672 | 531 | 177 |
| workerd cells | Cold | 887 | 765 | 346 |
| workerd cells | Warm | 562 | 516 | 270 |

These sampled windows do not prove long-duration memory retention or universal
maximum density. Heap diagnostics, service-tree PSS, individual worker cost and
pool counts are different metrics and must not be substituted for each other.

## WebSocket and SSE Long-Running Stability

Alongside the three-lane `capsid-perf-lane-v4` session, the exact same clean Release+LTO Linux binaries (`c6ca855`, `CAPSID_ENABLE_DEBUGGER=OFF`) were evaluated under open-stream and long-duration WebSocket/SSE workloads where retention is sampled **before EOF/close** as well as after cleanup on the exact same Worker PID ([machine-readable stability record](../data/stability-v060.json); earlier `0.5.0` `e753aa3` and `0.4.3` `62ed82b` records preserved in `docs/data/stability-v050.json` and `docs/data/stability-v043.json`):

| Suite | Workload | Open-Stream Retention | Cleanup &amp; Same-Worker Recovery |
| --- | --- | ---: | --- |
| **80k Streams Pipelines** (`test-long-stream-memory`) | 5 pipelines (`direct`, `manual-4`, `pipeThrough-1`, `pipeThrough-4`, `pipeTo`) × 5 repeats × 80,000 chunks | `0 B` (`0.0000 B/chunk`, 25/25 runs) | Settled delta `6,312–24,208 B`; deliberate retain-control catches `+32,460,000 B` (vs `v0.4.2` `+173,568 B` direct); backpressure, cancel, abort-pipeTo all pass |
| **30-Minute Managed SSE Soak** | 18,000 timer-paced SSE events on `capsid/app-v3` (`100 ms` interval, `1,907.0 s` active / `1,912.0 s` open) | `-512 KiB` Worker / `-596 KiB` Host PSS (`1m -> 30m`) | Worker PSS `8,284 -> 7,772 KiB` (flat `7,772 KiB` from `3m -> 30m`, `7,788 KiB` post-EOF), Host PSS `6,008 -> 5,412 KiB`, exact SHA-256, same Worker PID |
| **80k WebSocket Duplex Echo** (`test_long_stream_ws_managed.mjs`) | 40,000 text + 40,000 binary frames (`41,451 frames/s`) | `+8 KiB` (`40k -> 80k` open; `+8 KiB` `20k -> 80k`) | Worker PSS `8,604 -> 8,612 KiB`, Host PSS `5,940 KiB`, exact SHA-256, clean Close `1000`, Host FDs `17 -> 18 -> 17` |
| **32 Concurrent WebSockets** | 32 simultaneous persistent connections × 500 frames (`16,000` frames in `0.78 s`) | `9,284 KiB` peak Worker PSS | Zero cross-talk, Host FDs `17 -> 49 -> 17`, Worker FDs constant `10`, same Worker PID |
| **200 WebSocket Churn &amp; RST** | 150 clean Close `1000` + 50 abrupt TCP RST lifecycles (`0.31 s`) | `0 KiB` Host PSS delta | `200/200` close callbacks, `0` Worker/Host FD delta, same Worker PID |
| **WebSocket Slow-TCP Backpressure** | 4,000 × 4 KiB server push (`16 MiB`) with `sock.pause()` | Bounded FetchRPC v4 byte credit | Producer stalls deterministically at `1,791 === 1,791`, resumes to `4,000/4,000` intact + Close `1000` |

## Recent Session Progression (`0.4.0` → `0.4.0-r2` → `0.4.2` → `0.4.3` → `0.5.0` → `0.6.0`)

All six records below ran on the same WSL2 host as separate sessions (not paired
ABBA trials; physical Windows-host exclusivity is not claimed). `0.4.2`, `0.4.3`,
`0.5.0`, and `0.6.0` ran against identical pinned reference binaries (`workerd v1.20261202.1`,
`Node v26.13.1`, `Bun 1.4.5`, and `Deno 2.9.8`):

| Dimension | `0.4.0` (`15156cd`, `v4`) | `0.4.0-r2` (`e099b36`, `v4`) | `0.4.2` (`892c1c2`, `v4`) | `0.4.3` (`62ed82b`, `v4`) | `0.5.0` (`e753aa3`, `v4`) | `0.6.0` (`c6ca855`, `v4`) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `matrix-json-1k` QPS (64 conn) | 41,383.1 | 71,839.5 | 73,775.7 | 76,547.7 | 74,949.9 | **71,196.1** |
| `matrix-json-16k` QPS (64 conn) | 25,067.2 | 25,823.4 | 31,802.0 | 32,726.7 | 30,488.3 | **30,452.2** |
| `stream` QPS (64 conn) | 14,488.2 | 63,626.8 | 67,463.5 | 66,937.1 | 64,845.1 | **63,296.6** |
| `dynamic-api` QPS (64 conn) | 19,962.0 | 34,014.2 | 35,505.2 | 35,271.3 | 44,932.6 | **43,420.0** |
| `hono-api` QPS (64 conn) | 7,699.9 | 12,704.4 | 13,025.2 | 13,354.0 | 18,835.3 | **17,677.6** |
| Trickle PSS (10 req/s) | 17.3 MiB | 16.2 MiB | 16.1 MiB | 15.9 MiB | 14.6 MiB | **14.8 MiB** |
| Loaded PSS (64 conn) | 21.7 MiB | 25.1 MiB | 26.0 MiB | 25.9 MiB | 25.0 MiB | **24.4 MiB** |
| 1K QPS / MiB | 1,907.1 | 2,862.1 | 2,837.5 | 2,955.5 | 2,998.0 | **2,917.9** |
| 10 KiB Bytecode Cold Start / PSS | 9.35 ms / 7.7 MiB | 8.90 ms / 8.2 MiB | 8.97 ms / 7.4 MiB | 8.54 ms / 7.3 MiB | 7.80 ms / 8.1 MiB | **8.35 ms / 8.0 MiB** |
| 1 MiB Bytecode Cold Start / PSS | 23.27 ms / 14.3 MiB | 16.71 ms / 13.0 MiB | 17.13 ms / 12.4 MiB | 17.00 ms / 12.2 MiB | 14.15 ms / 12.7 MiB | **15.61 ms / 12.6 MiB** |
| 2 GiB Density `10k` (cold / warm) | 689 / 684 (99.3% warm) | 750 / 739 (98.5% warm) | 743 / 733 (98.7% warm) | 740 / 730 (98.6% warm) | 701 / 692 (98.7% warm) | **682 / 672** (98.5% warm) |
| 2 GiB Density `100k` (cold / warm) | 491 / 490 (99.8% warm) | 529 / 525 (99.2% warm) | 525 / 520 (99.0% warm) | 521 / 517 (99.2% warm) | 543 / 538 (99.1% warm) | **536 / 531** (99.1% warm) |
| 2 GiB Density `1m` (cold / warm) | 134 / 134 (100.0% warm) | 137 / 137 (100.0% warm) | 137 / 136 (99.3% warm) | 137 / 136 (99.3% warm) | 178 / 178 (100.0% warm) | **178 / 177** (99.4% warm) |

Note: across the `c6ca855` `v0.6.0` `v4` session against `workerd v1.20261202.1`, Capsid outperformed `workerd` on four of five QPS workloads (`71,196.1` vs `34,837.8` on 1 KiB JSON, `30,452.2` vs `22,181.1` on 16 KiB JSON, `63,296.6` vs `26,176.1` on 1 KiB streaming, and `43,420.0` vs `25,612.5` on `dynamic-api`), lowered loaded serving PSS to `24.4 MiB` (`14.8 MiB` trickle, `19.7×` lower loaded PSS than `workerd`'s `481.5 MiB`, `40.3×` higher 1K QPS/MiB at `2,917.87` vs `72.35`), delivered `8.35 / 8.98 / 15.61 ms` bytecode cold starts at `8.0 / 8.4 / 12.6 MiB` (`2.67×` faster 10 KiB cold start than `workerd`'s `22.33 ms`), and packed `672 / 531 / 177` warm OS-process workers inside 2 GiB (`+19.6%` higher 10 KiB warm density than `workerd`'s `562` shared-process cells) while adding the full `v0.6.0` Web Platform Core surface (`CAPSID-MIN-2025-subset-v1`, request-local User Timing, `scheduler.wait()`, `.bytes()`, WHATWG `Console` formatting, and `CAPSID_PERMISSION_ENGINE`). Notice peer runtimes also showed ~5–8% lower host throughput in the 2026-12-13 session (`workerd` 1K `34,837.8` vs `37,395.2` on 2026-12-10; `Deno` 1K `140,456.9` vs `152,830.6`), underscoring why separate sessions are not paired ABBA trials.

## Evidence and Replay

The [session review](../data/performance-review-v060.json) binds the three successful
lanes, four quiet windows, twelve density boundaries, nine executables and
clean tagged `v0.6.0` Git tree ([source manifest](../data/performance-source-manifest-v060.json)).
Physical Windows-host exclusivity is **not** claimed.

Eight complete verified archive records are indexed in
[archive-index.json](../../perf-site/archive-index.json) (24 verified archive
bundles totaling `24,122` packed files — `24,098` non-checksum evidence files
plus 24 checksum manifests, `545.8 MiB` compressed): `v0.6.0` local rebuild (`2092`
evidence files), `0.5.0` local rebuild (`2083`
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

