# Performance: Current Measurements and Methodology

Reviewed 2026-12-04. The latest accepted measurement uses a **local WSL2
Release/LTO rebuild** of the untagged `main` snapshot `0.4.2` (`892c1c2`,
powered by `quickjs-turbo v0.15.1-turbo.8` native register-frame VM, C ABI v8,
native C++ `Headers`/`Request`/`Response`/`URL`/`URLSearchParams` fast paths,
bodyless HTTP dispatch, read-only native encoding tables, bytecode debug-source
stripping, Web API standards alignment, cross-platform worker resource limits,
and Elastic OS Process Pools). It measures that build, **not any distributed
release package** (including `v0.4.1`). The [current status](release-status.md)
and [generated data](../data/current-status.json) bind the published official
release status alongside this recorded local measurement.

## Latest Accepted Record (`capsid-perf-lane-v4`)

| Field | Recorded value |
| --- | --- |
| Measured source | `892c1c20e530e593a4d45ddcd97ac1b7c7ab1cc4` (clean untagged `main` commit; `sourceTag: ""`, `pointVersion: "0.4.2"`, `pointRelease: "v0.4.2"`) |
| Measured tree | `d5e4435e6706b5a0c82f7b3b7aa3966e81ec45c5` |
| Session | `local-wsl-v042-v4-20261204T165041Z-892c1c2` |
| Contract / matrix | `capsid-perf-lane-v4` (seven-stack across three reference tiers + `dynamic-api` + `hono-api`) |
| Completed measurement date | 2026-12-04 UTC |
| Machine/lane | i5-12400F; 12 logical CPUs; measured set 0–3; WSL2 Linux |
| Runtime posture | Clean local Release/LTO (`CAPSID_USE_MIMALLOC=OFF`, `quickjs-turbo v0.15.1-turbo.8` `LINUX_X86_64` native register-frame VM, `QJS_SetTurboDefaults` PIC-only `own_bytecode_tail=OFF` + `property_ic_warmup=12` + pre-`READY` `JS_PurgePropertyIC`); strict C-ABI cold workers; managed/strict serving and density |
| Reference binaries | workerd `v1.20261202.1` (`workerd 2026-12-02`), Node.js `v26.13.1`, Bun `1.4.5`, Deno `2.9.8` |
| Record status | All three lanes and whole-session replay passed (`2083` evidence files with compact density archives) |
| Distributed packages | Not measured; release packaging checks are separate |

The earlier `0.4.0-r2` (`e099b36`, `v4`), `0.4.0` (`15156cd`, `v4`), `0.3.2-dev`
(`24671d9`, `v3`), `v0.3.1-beta.1` (`6d4cc61`, `v3`), `v0.3.0-beta.5` (`c7a80b9`,
QuickJS-NG 0.15.1, `v3`), and untagged `v0.3.0-beta.4` development snapshot
(`82eaab9`, `v3`) records remain preserved as separate selectable points in
`perf-site/data.js`.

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
| Capsid | T1 · Strict Linux OS sandbox (NS+Landlock+Seccomp) | 73775.7 | 31802.0 | 67463.5 | 35505.2 | 13025.2 | 16.1 | 26.0 | 2837.53 |
| workerd | T1 · V8 Isolate | 36449.9 | 23496.1 | 27145.6 | 26761.5 | 22403.1 | 59.4 | 501.0 | 72.75 |
| Deno | T1 · Permission sandbox (`--allow-net=127.0.0.1`) | 143640.2 | 46958.3 | 81986.1 | 54497.8 | 35697.4 | 42.9 | 114.9 | 1250.13 |
| Node `--jitless` | T2 · Single process (no sandbox, V8 no-JIT) | 11866.7 | 12101.8 | 10464.2 | 8748.3 | 3271.5 | 58.4 | 132.3 | 89.70 |
| Bun `--jitless` | T2 · Single process (no sandbox, `BUN_JSC_useJIT=0`) | 139333.3 | 43318.9 | 121415.1 | 43072.2 | 19667.4 | 35.8 | 40.0 | 3483.33 |
| Node.js | T3 · Single process (no sandbox, V8 JIT) | 107431.2 | 43011.3 | 87687.0 | 53141.6 | 21710.5 | 62.8 | 172.9 | 621.35 |
| Bun | T3 · Single process (no sandbox, JSC JIT) | 144477.5 | 47214.7 | 138263.0 | 79630.5 | 59723.2 | 37.8 | 53.1 | 2720.86 |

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
| Capsid · bytecode | 8.97 ms / 7.4 MiB | 9.85 ms / 7.8 MiB | 17.13 ms / 12.4 MiB | 0.049 |
| Capsid · source | 10.18 ms / 7.6 MiB | 14.43 ms / 8.5 MiB | 76.90 ms / 18.5 MiB | 0.050 |
| Bun | 13.65 ms / 35.2 MiB | 14.22 ms / 36.9 MiB | 66.22 ms / 45.8 MiB | 0.109–0.113 |
| Bun `--jitless` | 14.28 ms / 33.3 MiB | 15.18 ms / 34.7 MiB | 66.58 ms / 44.1 MiB | 0.108–0.111 |
| workerd | 23.16 ms / 60.6 MiB | 25.39 ms / 62.2 MiB | 43.19 ms / 75.5 MiB | 0.168–0.180 |
| Deno | 30.31 ms / 38.1 MiB | 40.70 ms / 39.1 MiB | 119.10 ms / 46.1 MiB | 0.126–0.128 |
| Node.js | 48.57 ms / 60.7 MiB | 48.26 ms / 61.2 MiB | 70.78 ms / 76.3 MiB | 0.186–0.194 |
| Node `--jitless` | 74.26 ms / 57.0 MiB | 79.59 ms / 57.6 MiB | 106.15 ms / 71.9 MiB | 0.181–0.188 |

The C-ABI probe itself is excluded from cold worker PSS. Other stacks use the
recorded HTTP client/transport rather than the IPC entry, so transport overhead
must not be presented as an engine-only comparison. All sizes/stacks and the
matching binary/compiler identities are in the site data and archives.

Density uses a 2048 MiB budget and original coverage/startup/request deadlines.
Every worker/cell must complete one cold or 100 warm requests; counts below are
budget-limited, not arbitrary cap-limited observations.

| Stack | Phase | 10 KiB | 100 KiB | 1 MiB |
| --- | --- | ---: | ---: | ---: |
| Capsid workers | Cold | 743 | 525 | 137 |
| Capsid workers | Warm | 733 | 520 | 136 |
| workerd cells | Cold | 888 | 765 | 346 |
| workerd cells | Warm | 562 | 516 | 270 |

These sampled windows do not prove long-duration memory retention or universal
maximum density. Heap diagnostics, service-tree PSS, individual worker cost and
pool counts are different metrics and must not be substituted for each other.

## Recent Session Progression (`dev/v0.3.2` → `0.4.0` → `0.4.0-r2` → `0.4.2`)

All four records below ran on the same WSL2 host as separate sessions (not paired
ABBA trials; physical Windows-host exclusivity is not claimed). The `0.4.2`
session updated the pinned `workerd` reference from `v1.20261121.1` to
`v1.20261202.1` while keeping `Node v26.13.1`, `Bun 1.4.5`, and `Deno 2.9.8`
unchanged:

| Dimension | `dev/v0.3.2` (`24671d9`, `v3`) | `0.4.0` (`15156cd`, `v4`) | `0.4.0-r2` (`e099b36`, `v4`) | `0.4.2` (`892c1c2`, `v4`) |
| --- | ---: | ---: | ---: | ---: |
| `matrix-json-1k` QPS (64 conn) | 41,124.8 | 41,383.3 | 71,839.5 | **73,775.7** |
| `matrix-json-16k` QPS (64 conn) | 23,202.4 | 25,067.4 | 25,823.4 | **31,802.0** |
| `stream` QPS (64 conn) | 14,675.0 | 14,487.8 | 63,626.8 | **67,463.5** |
| `dynamic-api` QPS (64 conn) | 19,511.5 | 19,962.2 | 34,014.2 | **35,505.2** |
| `hono-api` QPS (64 conn) | — | 7,700.0 | 12,704.4 | **13,025.2** |
| Trickle PSS (10 req/s) | 16.1 MiB | 17.3 MiB | 16.2 MiB | **16.1 MiB** |
| Loaded PSS (64 conn) | 19.3 MiB | 21.7 MiB | 25.1 MiB | **26.0 MiB** |
| 1K QPS / MiB | 2,130.8 | 1,907.1 | 2,862.1 | **2,837.5** |
| 1 MiB Bytecode Cold Start / PSS | 21.43 ms / 14.7 MiB | 23.27 ms / 14.3 MiB | 16.71 ms / 13.0 MiB | **17.13 ms / 12.4 MiB** |
| 2 GiB Density `10k` (cold / warm) | 709 / 705 (99.4% warm) | 689 / 684 (99.3% warm) | 750 / 739 (98.5% warm) | **743 / 733** (98.7% warm) |
| 2 GiB Density `100k` (cold / warm) | 502 / 501 (99.8% warm) | 491 / 490 (99.8% warm) | 529 / 525 (99.2% warm) | **525 / 520** (99.0% warm) |
| 2 GiB Density `1m` (cold / warm) | 135 / 135 (100.0% warm) | 134 / 134 (100.0% warm) | 137 / 137 (100.0% warm) | **137 / 136** (99.3% warm) |

Note: across the `892c1c2` `0.4.2` `v4` session against `workerd v1.20261202.1`, Capsid outperformed `workerd` on four of five QPS workloads (`73,775.7` vs `36,449.9` on 1 KiB JSON, `31,802.0` vs `23,496.1` on 16 KiB JSON, `67,463.5` vs `27,145.6` on 1 KiB streaming, and `35,505.2` vs `26,761.5` on `dynamic-api`) while preserving `16.1 / 26.0 MiB` PSS (`19.3×` lower loaded PSS than `workerd`'s `501.0 MiB`, `39.0×` higher 1K QPS/MiB) and `733 / 520 / 136` warm workers inside 2 GiB (`+30.4%` higher 10 KiB warm density than `workerd`'s `562`).

## Evidence and Replay

The [session review](../data/performance-review-v042.json) binds the three successful
lanes, four quiet windows, twelve density boundaries, nine executables and
clean untagged Git tree ([source manifest](../data/performance-source-manifest-v042.json)).
Physical Windows-host exclusivity is **not** claimed.

Eight complete verified records are retained: `0.4.2` local rebuild (`2083`
evidence files), `0.4.0-r2` local rebuild (`2083` evidence files;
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
[source manifest](../data/performance-source-manifest.json)). All `32044` packed
files (`32020` non-checksum evidence files plus 24 checksum manifests) are
replayed from 24 verified packed transports.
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
