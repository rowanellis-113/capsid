# Performance: Current Measurements and Methodology

Reviewed 2026-12-03. The latest accepted measurement uses a **local WSL2
Release/LTO rebuild** of the untagged `main` snapshot `0.4.0-r2` (`e099b36`,
powered by `quickjs-turbo v0.15.1-turbo.8` native register-frame VM, C ABI v8,
native C++ `Headers`/`Request`/`Response`/`URL`/`URLSearchParams` fast paths,
bodyless HTTP dispatch, read-only native encoding tables, bytecode debug-source
stripping, and Elastic OS Process Pools). It
measures that build, **not any distributed release package** (including `v0.4.1`). The
[current status](release-status.md) and [generated data](../data/current-status.json)
bind the published official `v0.4.1` release status alongside this recorded
local measurement.

## Latest Accepted Record (`capsid-perf-lane-v4`)

| Field | Recorded value |
| --- | --- |
| Measured source | `e099b36e89579071ca59f202083ae3a5c6a32ee2` (clean untagged `main` commit; `sourceTag: ""`, `pointVersion: "0.4.0-r2"`, `pointRelease: "v0.4.0"`) |
| Measured tree | `61ffd280f642370db5ed6ba106c8ec91abca4b40` |
| Session | `local-wsl-v040-v4-20261203T085026Z-e099b36` |
| Contract / matrix | `capsid-perf-lane-v4` (seven-stack across three reference tiers + `dynamic-api` + `hono-api`) |
| Completed measurement date | 2026-12-03 UTC |
| Machine/lane | i5-12400F; 12 logical CPUs; measured set 0–3; WSL2 Linux |
| Runtime posture | Clean local Release/LTO (`CAPSID_USE_MIMALLOC=OFF`, `quickjs-turbo v0.15.1-turbo.8` `LINUX_X86_64` native register-frame VM, `QJS_SetTurboDefaults` PIC-only `own_bytecode_tail=OFF` + `property_ic_warmup=12` + pre-`READY` `JS_PurgePropertyIC`); strict C-ABI cold workers; managed/strict serving and density |
| Reference binaries | workerd `v1.20261121.1`, Node.js `v26.13.1`, Bun `1.4.5`, Deno `2.9.8` |
| Record status | All three lanes and whole-session replay passed (`2083` evidence files with compact density archives) |
| Distributed packages | Not measured; release packaging checks are separate |

The earlier `0.4.0` (`15156cd`, `v4`), `0.3.2-dev` (`24671d9`, `v3`), `v0.3.1-beta.1` (`6d4cc61`, `v3`),
`v0.3.0-beta.5` (`c7a80b9`, QuickJS-NG 0.15.1, `v3`), and untagged `v0.3.0-beta.4`
development snapshot (`82eaab9`, `v3`) records remain preserved as separate
selectable points in `perf-site/data.js`.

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
| Capsid | T1 · Strict Linux OS sandbox (NS+Landlock+Seccomp) | 71839.5 | 25823.4 | 63626.8 | 34014.2 | 12704.4 | 16.2 | 25.1 | 2862.13 |
| workerd | T1 · V8 Isolate | 25218.8 | 19761.3 | 18925.7 | 18031.4 | 15239.9 | 57.0 | 520.2 | 48.48 |
| Deno | T1 · Permission sandbox (`--allow-net=127.0.0.1`) | 136286.1 | 41991.4 | 81797.7 | 53797.5 | 34503.2 | 42.9 | 59.3 | 2298.25 |
| Node `--jitless` | T2 · Single process (no sandbox, V8 no-JIT) | 11462.8 | 11691.1 | 9993.0 | 8440.0 | 3034.1 | 58.4 | 132.4 | 86.58 |
| Bun `--jitless` | T2 · Single process (no sandbox, `BUN_JSC_useJIT=0`) | 132552.6 | 41624.6 | 116707.6 | 41153.7 | 18897.7 | 35.7 | 41.1 | 3225.12 |
| Node.js | T3 · Single process (no sandbox, V8 JIT) | 99938.3 | 38471.6 | 84298.4 | 49019.5 | 19787.0 | 61.2 | 174.0 | 574.36 |
| Bun | T3 · Single process (no sandbox, JSC JIT) | 135640.8 | 41180.2 | 127679.0 | 75171.8 | 56234.4 | 37.9 | 53.5 | 2535.34 |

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
| Capsid · bytecode | 8.90 ms / 8.2 MiB | 9.93 ms / 8.5 MiB | 16.71 ms / 13.0 MiB | 0.050 |
| Capsid · source | 9.53 ms / 8.2 MiB | 14.33 ms / 9.0 MiB | 73.89 ms / 19.3 MiB | 0.050–0.051 |
| Bun | 14.21 ms / 35.2 MiB | 19.31 ms / 36.9 MiB | 66.32 ms / 45.8 MiB | 0.114–0.116 |
| Bun `--jitless` | 14.39 ms / 33.3 MiB | 14.63 ms / 34.7 MiB | 66.69 ms / 44.1 MiB | 0.113–0.115 |
| workerd | 18.48 ms / 57.6 MiB | 20.21 ms / 59.6 MiB | 39.94 ms / 73.5 MiB | 0.220–0.222 |
| Deno | 35.34 ms / 37.9 MiB | 40.91 ms / 39.2 MiB | 114.29 ms / 46.1 MiB | 0.127–0.132 |
| Node.js | 49.59 ms / 60.8 MiB | 54.74 ms / 61.2 MiB | 71.03 ms / 76.4 MiB | 0.186–0.202 |
| Node `--jitless` | 74.93 ms / 90.0 MiB | 80.45 ms / 90.5 MiB | 101.64 ms / 104.9 MiB | 0.183–0.188 |

The C-ABI probe itself is excluded from cold worker PSS. Other stacks use the
recorded HTTP client/transport rather than the IPC entry, so transport overhead
must not be presented as an engine-only comparison. All sizes/stacks and the
matching binary/compiler identities are in the site data and archives.

Density uses a 2048 MiB budget and original coverage/startup/request deadlines.
Every worker/cell must complete one cold or 100 warm requests; counts below are
budget-limited, not arbitrary cap-limited observations.

| Stack | Phase | 10 KiB | 100 KiB | 1 MiB |
| --- | --- | ---: | ---: | ---: |
| Capsid workers | Cold | 750 | 529 | 137 |
| Capsid workers | Warm | 739 | 525 | 137 |
| workerd cells | Cold | 948 | 809 | 254 |
| workerd cells | Warm | 572 | 524 | 264 |

These sampled windows do not prove long-duration memory retention or universal
maximum density. Heap diagnostics, service-tree PSS, individual worker cost and
pool counts are different metrics and must not be substituted for each other.

## Recent Session Progression (`dev/v0.3.2` → `0.4.0` → `0.4.0-r2`)

All three records below ran on the same WSL2 host with the same pinned
reference binaries (`workerd v1.20261121.1`, `Node v26.13.1`, `Bun 1.4.5`,
`Deno 2.9.8`), as separate sessions (not paired
ABBA trials; physical Windows-host exclusivity is not claimed):

| Dimension | `dev/v0.3.2` (`24671d9`, `v3`) | `0.4.0` (`15156cd`, `v4`) | `0.4.0-r2` (`e099b36`, `v4`) |
| --- | ---: | ---: | ---: |
| `matrix-json-1k` QPS (64 conn) | 41,124.8 | 41,383.3 | **71,839.5** |
| `matrix-json-16k` QPS (64 conn) | 23,202.4 | 25,067.4 | **25,823.4** |
| `stream` QPS (64 conn) | 14,675.0 | 14,487.8 | **63,626.8** |
| `dynamic-api` QPS (64 conn) | 19,511.5 | 19,962.2 | **34,014.2** |
| `hono-api` QPS (64 conn) | — | 7,700.0 | **12,704.4** |
| Trickle PSS (10 req/s) | 16.1 MiB | 17.3 MiB | **16.2 MiB** |
| Loaded PSS (64 conn) | 19.3 MiB | 21.7 MiB | **25.1 MiB** |
| 1K QPS / MiB | 2,130.8 | 1,907.1 | **2,862.1** |
| 1 MiB Bytecode Cold Start / PSS | 21.43 ms / 14.7 MiB | 23.27 ms / 14.3 MiB | **16.71 ms / 13.0 MiB** |
| 2 GiB Density `10k` (cold / warm) | 709 / 705 (99.4% warm) | 689 / 684 (99.3% warm) | **750 / 739** (98.5% warm) |
| 2 GiB Density `100k` (cold / warm) | 502 / 501 (99.8% warm) | 491 / 490 (99.8% warm) | **529 / 525** (99.2% warm) |
| 2 GiB Density `1m` (cold / warm) | 135 / 135 (100.0% warm) | 134 / 134 (100.0% warm) | **137 / 137** (100.0% warm) |

Note: across the `e099b36` `0.4.0-r2` `v4` session, Capsid outperformed `workerd` on four of five QPS workloads (`71,839.5` vs `25,218.8` on 1 KiB JSON, `25,823.4` vs `19,761.3` on 16 KiB JSON, `63,626.8` vs `18,925.7` on 1 KiB streaming, and `34,014.2` vs `18,031.4` on `dynamic-api`) while preserving `16.2 / 25.1 MiB` PSS (`20.7×` lower loaded PSS than `workerd`'s `520.2 MiB`) and `739 / 525 / 137` warm workers inside 2 GiB (`+29.2%` higher 10 KiB warm density than `workerd`'s `572`).

## Evidence and Replay

The [session review](../data/performance-review-v041.json) binds the three successful
lanes, four quiet windows, twelve density boundaries, nine executables and
clean untagged Git tree ([source manifest](../data/performance-source-manifest-v041.json)).
Physical Windows-host exclusivity is **not** claimed.

Seven complete verified records are retained: `0.4.0-r2` local rebuild (`2083`
evidence files), `0.4.0` local rebuild (`4662` files;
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
[source manifest](../data/performance-source-manifest.json)). All `29961` packed
files (`29940` non-checksum evidence files plus 21 checksum manifests) are
replayed from 21 verified packed transports.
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
