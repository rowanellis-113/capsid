# Performance: Current Measurements and Methodology

Reviewed 2026-12-05. The latest accepted measurement uses a **local WSL2
Release/LTO rebuild** of the untagged `main` snapshot `0.4.3` (`62ed82b`,
powered by `quickjs-turbo v0.15.1-turbo.8` native register-frame VM, C ABI v8,
FetchRPC v4, WHATWG Fetch `Request`/`Response`/`Headers`/`Body` contract
alignment, bounded long-stream memory and async cancellation lock retention,
Host `--help`/`--version` and `resourceLimits` diagnostics, cross-platform
worker resource limits, and Elastic OS Process Pools). It measures that build,
**not any distributed release package** (including `v0.4.3` and `v0.4.2`). The
[current status](release-status.md) and [generated data](../data/current-status.json)
bind the published official release status alongside this recorded local measurement.

## Latest Accepted Record (`capsid-perf-lane-v4`)

| Field | Recorded value |
| --- | --- |
| Measured source | `62ed82bb343b974e242f236bf7ad963d9f5598f9` (clean untagged `main` commit; `sourceTag: ""`, `pointVersion: "0.4.3"`, `pointRelease: "v0.4.3"`) |
| Measured tree | `c084dca7da3d3fc979b4d467ecea8ce8dc6b5ae7` |
| Session | `local-wsl-v043-v4-20261205T112203Z-62ed82b` |
| Contract / matrix | `capsid-perf-lane-v4` (seven-stack across three reference tiers + `dynamic-api` + `hono-api`) |
| Completed measurement date | 2026-12-05 UTC |
| Machine/lane | i5-12400F; 12 logical CPUs; measured set 0–3; WSL2 Linux |
| Runtime posture | Clean local Release/LTO (`CAPSID_USE_MIMALLOC=OFF`, `quickjs-turbo v0.15.1-turbo.8` `LINUX_X86_64` native register-frame VM, `QJS_SetTurboDefaults` PIC-only `own_bytecode_tail=OFF` + `property_ic_warmup=12` + pre-`READY` `JS_PurgePropertyIC`); strict C-ABI cold workers; managed/strict serving and density |
| Reference binaries | workerd `v1.20261202.1` (`workerd 2026-12-02`), Node.js `v26.13.1`, Bun `1.4.5`, Deno `2.9.8` |
| Record status | All three lanes and whole-session replay passed (`2092` evidence files with compact density archives) |
| Distributed packages | Not measured; release packaging checks are separate |

The earlier `0.4.2` (`892c1c2`, `v4`), `0.4.0-r2` (`e099b36`, `v4`), `0.4.0`
(`15156cd`, `v4`), `0.3.2-dev` (`24671d9`, `v3`), `v0.3.1-beta.1` (`6d4cc61`,
`v3`), `v0.3.0-beta.5` (`c7a80b9`, QuickJS-NG 0.15.1, `v3`), and untagged
`v0.3.0-beta.4` development snapshot (`82eaab9`, `v3`) records remain preserved
as separate selectable points in `perf-site/data.js`.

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
| Capsid | T1 · Strict Linux OS sandbox (NS+Landlock+Seccomp) | 76547.7 | 32726.7 | 66937.1 | 35271.3 | 13354.0 | 15.9 | 25.9 | 2955.51 |
| workerd | T1 · V8 Isolate | 36711.6 | 24713.5 | 27136.4 | 27147.0 | 22058.6 | 59.6 | 495.4 | 74.10 |
| Deno | T1 · Permission sandbox (`--allow-net=127.0.0.1`) | 142229.3 | 48398.0 | 84532.1 | 53964.6 | 36249.3 | 42.7 | 117.3 | 1212.53 |
| Node `--jitless` | T2 · Single process (no sandbox, V8 no-JIT) | 11965.8 | 12139.6 | 10528.4 | 8819.2 | 3314.4 | 58.4 | 131.7 | 90.86 |
| Bun `--jitless` | T2 · Single process (no sandbox, `BUN_JSC_useJIT=0`) | 140858.0 | 44005.8 | 120820.7 | 43194.9 | 19684.9 | 35.7 | 42.4 | 3322.12 |
| Node.js | T3 · Single process (no sandbox, V8 JIT) | 109262.1 | 43030.1 | 87461.2 | 52211.2 | 20742.6 | 62.8 | 173.4 | 630.12 |
| Bun | T3 · Single process (no sandbox, JSC JIT) | 144273.6 | 47012.4 | 135664.1 | 79021.4 | 55276.3 | 37.8 | 54.0 | 2671.73 |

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
| Capsid · bytecode | 8.54 ms / 7.3 MiB | 10.44 ms / 7.8 MiB | 17.00 ms / 12.2 MiB | 0.046–0.050 |
| Capsid · source | 9.41 ms / 7.4 MiB | 13.70 ms / 8.5 MiB | 74.97 ms / 18.6 MiB | 0.046–0.049 |
| Bun | 14.20 ms / 35.2 MiB | 13.90 ms / 36.9 MiB | 66.18 ms / 45.8 MiB | 0.110–0.111 |
| Bun `--jitless` | 14.65 ms / 33.3 MiB | 19.15 ms / 34.6 MiB | 66.54 ms / 44.1 MiB | 0.105–0.121 |
| workerd | 21.87 ms / 61.3 MiB | 25.26 ms / 62.1 MiB | 40.11 ms / 75.1 MiB | 0.158–0.168 |
| Deno | 30.20 ms / 38.0 MiB | 35.41 ms / 38.8 MiB | 113.75 ms / 45.8 MiB | 0.117–0.123 |
| Node.js | 48.29 ms / 60.7 MiB | 54.10 ms / 61.3 MiB | 69.72 ms / 76.4 MiB | 0.177–0.188 |
| Node `--jitless` | 74.19 ms / 57.0 MiB | 79.09 ms / 57.5 MiB | 101.42 ms / 71.9 MiB | 0.178–0.187 |

The C-ABI probe itself is excluded from cold worker PSS. Other stacks use the
recorded HTTP client/transport rather than the IPC entry, so transport overhead
must not be presented as an engine-only comparison. All sizes/stacks and the
matching binary/compiler identities are in the site data and archives.

Density uses a 2048 MiB budget and original coverage/startup/request deadlines.
Every worker/cell must complete one cold or 100 warm requests; counts below are
budget-limited, not arbitrary cap-limited observations.

| Stack | Phase | 10 KiB | 100 KiB | 1 MiB |
| --- | --- | ---: | ---: | ---: |
| Capsid workers | Cold | 740 | 521 | 137 |
| Capsid workers | Warm | 730 | 517 | 136 |
| workerd cells | Cold | 888 | 765 | 346 |
| workerd cells | Warm | 562 | 516 | 270 |

These sampled windows do not prove long-duration memory retention or universal
maximum density. Heap diagnostics, service-tree PSS, individual worker cost and
pool counts are different metrics and must not be substituted for each other.

## WebSocket and SSE Long-Running Stability

Alongside the three-lane `capsid-perf-lane-v4` session, clean Release+LTO Linux binaries (`62ed82b`) were evaluated under open-stream and long-duration WebSocket/SSE workloads where retention is sampled **before EOF/close** as well as after cleanup on the exact same Worker PID ([machine-readable stability record](../data/stability-v043.json)):

| Suite | Workload | Open-Stream Retention | Cleanup &amp; Same-Worker Recovery |
| --- | --- | ---: | --- |
| **80k Streams Pipelines** (`test-long-stream-memory`) | 5 pipelines (`direct`, `manual-4`, `pipeThrough-1`, `pipeThrough-4`, `pipeTo`) × 5 repeats × 80,000 chunks | `0 B` (`0.0000 B/chunk`, 25/25 runs) | Settled delta `784–20,096 B`; deliberate retain-control catches `+32,460,000 B` (vs `v0.4.2` `+173,568 B` direct); backpressure, cancel, abort-pipeTo all pass |
| **30-Minute Managed SSE Soak** | 18,000 timer-paced SSE events (`100 ms` interval, `1,854.6 s` active / `2,142.8 s` open) | `0 KiB` Worker &amp; Host PSS (`1m -> 30m`) | Worker PSS `7,363 -> 7,363 KiB` (`7,359 KiB` post-EOF), Host PSS `7,800 -> 7,800 KiB`, exact SHA-256, same Worker PID |
| **80k WebSocket Duplex Echo** (`test_long_stream_ws_managed.mjs`) | 40,000 text + 40,000 binary frames (`30,888 frames/s`) | `0 KiB` (`40k -> 80k` open; `+8 KiB` `20k -> 80k`) | Worker PSS `7,932 KiB`, Host PSS `7,635 KiB`, exact SHA-256, clean Close `1000`, Host FDs `18 -> 17` |
| **32 Concurrent WebSockets** | 32 simultaneous persistent connections × 500 frames (`16,000` frames) | `9,032 KiB` peak Worker PSS | Zero cross-talk, Host FDs `17 -> 49 -> 17`, Worker FDs constant `10`, same Worker PID |
| **200 WebSocket Churn &amp; RST** | 150 clean Close `1000` + 50 abrupt TCP RST lifecycles | `0 KiB` Host PSS delta | `200/200` close callbacks, `0` Worker/Host FD delta, same Worker PID |
| **WebSocket Slow-TCP Backpressure** | 4,000 × 4 KiB server push (`16 MiB`) with `sock.pause()` | Bounded FetchRPC v4 byte credit | Producer stalls deterministically at `1,785 === 1,785`, resumes to `4,000/4,000` intact + Close `1000` |

## Recent Session Progression (`0.4.0` → `0.4.0-r2` → `0.4.2` → `0.4.3`)

All four records below ran on the same WSL2 host as separate sessions (not paired
ABBA trials; physical Windows-host exclusivity is not claimed). Both `0.4.2` and
`0.4.3` ran against identical pinned reference binaries (`workerd v1.20261202.1`,
`Node v26.13.1`, `Bun 1.4.5`, and `Deno 2.9.8`):

| Dimension | `0.4.0` (`15156cd`, `v4`) | `0.4.0-r2` (`e099b36`, `v4`) | `0.4.2` (`892c1c2`, `v4`) | `0.4.3` (`62ed82b`, `v4`) |
| --- | ---: | ---: | ---: | ---: |
| `matrix-json-1k` QPS (64 conn) | 41,383.3 | 71,839.5 | 73,775.7 | **76,547.7** |
| `matrix-json-16k` QPS (64 conn) | 25,067.4 | 25,823.4 | 31,802.0 | **32,726.7** |
| `stream` QPS (64 conn) | 14,487.8 | 63,626.8 | 67,463.5 | **66,937.1** |
| `dynamic-api` QPS (64 conn) | 19,962.2 | 34,014.2 | 35,505.2 | **35,271.3** |
| `hono-api` QPS (64 conn) | 7,700.0 | 12,704.4 | 13,025.2 | **13,354.0** |
| Trickle PSS (10 req/s) | 17.3 MiB | 16.2 MiB | 16.1 MiB | **15.9 MiB** |
| Loaded PSS (64 conn) | 21.7 MiB | 25.1 MiB | 26.0 MiB | **25.9 MiB** |
| 1K QPS / MiB | 1,907.1 | 2,862.1 | 2,837.5 | **2,955.5** |
| 10 KiB Bytecode Cold Start / PSS | 9.97 ms / 7.5 MiB | 8.75 ms / 7.3 MiB | 8.97 ms / 7.4 MiB | **8.54 ms / 7.3 MiB** |
| 1 MiB Bytecode Cold Start / PSS | 23.27 ms / 14.3 MiB | 16.71 ms / 13.0 MiB | 17.13 ms / 12.4 MiB | **17.00 ms / 12.2 MiB** |
| 2 GiB Density `10k` (cold / warm) | 689 / 684 (99.3% warm) | 750 / 739 (98.5% warm) | 743 / 733 (98.7% warm) | **740 / 730** (98.6% warm) |
| 2 GiB Density `100k` (cold / warm) | 491 / 490 (99.8% warm) | 529 / 525 (99.2% warm) | 525 / 520 (99.0% warm) | **521 / 517** (99.2% warm) |
| 2 GiB Density `1m` (cold / warm) | 134 / 134 (100.0% warm) | 137 / 137 (100.0% warm) | 137 / 136 (99.3% warm) | **137 / 136** (99.3% warm) |

Note: across the `62ed82b` `0.4.3` `v4` session against `workerd v1.20261202.1`, Capsid outperformed `workerd` on four of five QPS workloads (`76,547.7` vs `36,711.6` on 1 KiB JSON, `32,726.7` vs `24,713.5` on 16 KiB JSON, `66,937.1` vs `27,136.4` on 1 KiB streaming, and `35,271.3` vs `27,147.0` on `dynamic-api`) while preserving `15.9 / 25.9 MiB` PSS (`19.1×` lower loaded PSS than `workerd`'s `495.4 MiB`, `39.9×` higher 1K QPS/MiB) and `730 / 517 / 136` warm workers inside 2 GiB (`+29.9%` higher 10 KiB warm density than `workerd`'s `562`).

## Evidence and Replay

The [session review](../data/performance-review-v043.json) binds the three successful
lanes, four quiet windows, twelve density boundaries, nine executables and
clean untagged Git tree ([source manifest](../data/performance-source-manifest-v043.json)).
Physical Windows-host exclusivity is **not** claimed.

Nine complete verified records are retained: `0.4.3` local rebuild (`2092`
evidence files), `0.4.2` local rebuild (`2083` evidence files;
[review](../data/performance-review-v042.json),
[source manifest](../data/performance-source-manifest-v042.json)), `0.4.0-r2`
local rebuild (`2083` evidence files;
[review](../data/performance-review-v041.json),
[source manifest](../data/performance-source-manifest-v041.json)), `0.4.0`
local rebuild (`4662` files;
[review](../data/performance-review-v040.json),
[source manifest](../data/performance-source-manifest-v040.json)),
`dev/v0.3.2` local rebuild (`4533` files;
[review](../data/performance-review-v032.json),
[source manifest](../data/performance-source-manifest-v032.json)), `v0.3.1-beta.1` local rebuild (`4481` files;
[review](../data/performance-review-v031-beta1.json),
[source manifest](../data/performance-source-manifest-v031-beta1.json)),
`v0.3.0-beta.5` local rebuild (`4546` files;
[review](../data/performance-review-v030-beta5.json)), the earlier untagged beta.4
`v3` point (`4533` files; [review](../data/performance-review.json)), and the
archived `v1` cross-language point (`5123` files;
[source manifest](../data/performance-source-manifest.json)). All `34139` packed
files (`34112` non-checksum evidence files plus 27 checksum manifests) are
replayed from 27 verified packed transports.
The [transport index](../../perf-site/archive-index.json) records every part digest,
file count and uncompressed length. Site preparation:

1. verifies part and complete transport digests;
2. restores only bounded regular portable members into a new scratch directory;
3. runs the unchanged complete lane/point validation and replays raw metrics across `v4`, `v3`, and `v1`;
4. verifies every original checksum and the exact bytes published for download.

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

## Historical source and preserved anchors

Read the dated checkpoints and their recorded measurements in the
[English journal](../history/archives/2026-11-17/performance-benchmarks.md.txt). They are not current release instructions.

<details>
<summary>Legacy section links</summary>

<a id="performance-evidence-rules-and-current-state"></a>
[Historical section](../history/archives/2026-11-17/performance-benchmarks.md.txt#L1) — performance-evidence-rules-and-current-state

<a id="capsid-review-phase-93"></a>
[Historical section](../history/archives/2026-11-17/performance-benchmarks.md.txt#L11) — capsid-review-phase-93

<a id="archived-section-173"></a>
[Historical section](../history/archives/2026-11-17/performance-benchmarks.md.txt#L13) — Round 93 (2026-10-20): Five-stack QPS controller and archive connected

<a id="capsid-review-phase-92"></a>
[Historical section](../history/archives/2026-11-17/performance-benchmarks.md.txt#L24) — capsid-review-phase-92

<a id="archived-section-179"></a>
[Historical section](../history/archives/2026-11-17/performance-benchmarks.md.txt#L26) — Round 92 Status (2026-10-20): QPS load correctness and original-evidence fixes; full producer continues

<a id="capsid-review-phase-91"></a>
[Historical section](../history/archives/2026-11-17/performance-benchmarks.md.txt#L35) — capsid-review-phase-91

<a id="archived-section-185"></a>
[Historical section](../history/archives/2026-11-17/performance-benchmarks.md.txt#L36) — Round 91 Status (2026-10-20): Bytecode compiler mount-compatibility fixes; full lane targets continue

<a id="capsid-review-phase-90"></a>
[Historical section](../history/archives/2026-11-17/performance-benchmarks.md.txt#L45) — capsid-review-phase-90

<a id="archived-section-191"></a>
[Historical section](../history/archives/2026-11-17/performance-benchmarks.md.txt#L46) — Round 90 Status (2026-10-20): Cold-start controller and archiving enabled; full targets continue

<a id="capsid-review-phase-89"></a>
[Historical section](../history/archives/2026-11-17/performance-benchmarks.md.txt#L59) — capsid-review-phase-89

<a id="archived-section-197"></a>
[Historical section](../history/archives/2026-11-17/performance-benchmarks.md.txt#L60) — Round 89 Status (2026-10-20): Cold probe fixed; full lane with strict targets not yet completed

<a id="1-evidence-rules"></a>
[Historical section](../history/archives/2026-11-17/performance-benchmarks.md.txt#L96) — 1-evidence-rules

<a id="conclusion-threshold"></a>
[Historical section](../history/archives/2026-11-17/performance-benchmarks.md.txt#L98) — conclusion-threshold

<a id="measurements-that-must-not-be-mixed"></a>
[Historical section](../history/archives/2026-11-17/performance-benchmarks.md.txt#L112) — measurements-that-must-not-be-mixed

<a id="result-storage-format"></a>
[Historical section](../history/archives/2026-11-17/performance-benchmarks.md.txt#L116) — result-storage-format

<a id="current-optimization-principles"></a>
[Historical section](../history/archives/2026-11-17/performance-benchmarks.md.txt#L120) — current-optimization-principles

<a id="2-test-environment-2026-10-10"></a>
[Historical section](../history/archives/2026-11-17/performance-benchmarks.md.txt#L130) — 2-test-environment-2026-10-10

<a id="3-five-stack-serving-matrix-2026-10-10-c64-5-rounds"></a>
[Historical section](../history/archives/2026-11-17/performance-benchmarks.md.txt#L156) — 3-five-stack-serving-matrix-2026-10-10-c64-5-rounds

<a id="reading-the-matrix"></a>
[Historical section](../history/archives/2026-11-17/performance-benchmarks.md.txt#L186) — reading-the-matrix

<a id="measured-density-fill-a-pool-to-2-gb-2026-10-10"></a>
[Historical section](../history/archives/2026-11-17/performance-benchmarks.md.txt#L194) — measured-density-fill-a-pool-to-2-gb-2026-10-10

<a id="4-cold-start-comparison-2026-10-10-median-ms-5-rounds"></a>
[Historical section](../history/archives/2026-11-17/performance-benchmarks.md.txt#L206) — 4-cold-start-comparison-2026-10-10-median-ms-5-rounds

<a id="5-retired-checkpoints"></a>
[Historical section](../history/archives/2026-11-17/performance-benchmarks.md.txt#L222) — 5-retired-checkpoints

</details>
