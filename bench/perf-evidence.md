# Performance archive contract

A release measurement needs three runs from the same build and session.
The controllers write one archive each for [throughput](#qps-producer),
[cold start](#cold-producer) and [density](#density-producer).
The current format is `workerlet-perf-lane-v5` (`CURRENT_SCHEMA = 5`);
historical `v0.7.0` and earlier records (`schema 1..4`, including
`capsid-perf-lane-v4`) remain replayable without modification.

Use `collect-perf-point.py` to [check a session](#collection-and-site-staging).
It compares the raw responses, samples, process records and original budgets
with the summaries. A `cells.txt` file alone cannot establish that a run passed.
See the [recorded results](../docs/reference/benchmarks.md) for the exact
build covered by each record.

Keep supplemental comparisons and stream soaks outside the three
archives. The [session review](../docs/data/performance-review-v070.json)
identifies the two builds used for the fixed-bundle comparison. The
[stability record](../docs/data/stability-v070.json) keeps the original
echo timeline and the later throughput samples separate.

The [independent application benchmark](app-density.md) records PSS at
fixed app counts. Its [trial summaries](../docs/data/app-density-v070.json)
feed the density chart. The linear estimates stay outside the density lane,
which measures copies of one application.

## Lane envelope

Each lane writes `lane.json`, `manifest.txt`, `cells.txt`, raw JSONL samples,
exact-response correctness JSON, fixture bytes and an isolation/cleanup
record during its run. Seal every regular file except `sha256sums.txt` with
one lowercase SHA-256 entry, using POSIX paths relative to the lane archive.
Duplicate entries, absolute paths, parent traversal, symlinks, missing files,
unlisted late files and digest mismatches are errors. Old absolute digest
labels are retained as historical evidence; they do not meet this contract.

`lane.json` has these required fields:

| Field | Meaning |
|---|---|
| `schema`, `lane`, `status` | Integer `5` (`workerlet-perf-lane-v5`, current 7-stack pure-JS + `dynamic-api` + `hono-api` using `workerlet` binary/stack keys), `4` (`capsid-perf-lane-v4`, historical `v0.7.0` 7-stack pure-JS + `dynamic-api` + `hono-api` replay), `3` (`capsid-perf-lane-v3`, 7-stack pure-JS + `dynamic-api` replay), `2` (`capsid-perf-lane-v2`, 5-stack pure-JS replay), or legacy `1` (`capsid-perf-lane-v1`, historical replay only); `cold-start`, `qps` or `density`; `complete` |
| `session` | Shared measurement session identity, recorded by every lane |
| `startedAt`, `completedAt` | Measurement interval with timezone; intervals must not overlap |
| `origin` | Measured workerlet `commit`, `tag`, `version`, `release`, `clean: true` |
| `machine` | `cpu`, `kernel`, `architecture`, positive integer `logicalCpus`, stable `hostId` |
| `command` | Exact command string, including the selected environment parameters |
| `posture` | Linux/strict; `managed` for QPS/density, `c-abi` for cold start |
| `protocol` | Frozen lane parameters below, plus explicit `sutCpuSet` |
| `stackFlags` | Schema `3`/`4` (`cold-start` and `qps`): explicit per-stack runtime flags (`{"deno": ["--allow-net=127.0.0.1", "--no-prompt", "--no-config"], "node-jitless": ["--jitless"], "bun-jitless": ["env:BUN_JSC_useJIT=0"]}`); schema `2`: `{"node-jitless": ["--jitless"]}` |
| `summary`, `isolation` | `cells.txt`; path to the sealed isolation/cleanup JSON |
| `binaries` | Named measured binary identities, described below |
| `fixtures` | Named `{file, sha256}` entries with archived fixture bytes |
| `records` | One record for every required summary cell |
| `memory` | QPS only: path to the sealed memory phase records |
| `runtimeDependencies` | Legacy schema `1` QPS archives only (historical replay); omitted in schema `2`/`3`/`4` pure-JS archives |

`origin.commit` describes the measured build. The collector's checkout and
generation time are stored separately in `generation`, together with hashes
of the collector implementation. A nonempty measured tag must match the
requested release. The workerlet binaries, cold tool and load generator must
match the measured source identity. Other binaries require a version plus
source commit or tag and SHA-256. An optional binary `file` is rehashed when
the executable bytes are archived. Otherwise the hash is a **recorded binary
identity**, not a claim that the collector independently rebuilt that binary.

The isolation JSON binds `session`, `origin`, `machine`, `posture`,
`quietSession: true`, and integer `ownedPidsRemaining: 0`. The validator checks
these sealed records for agreement; the measurement controller remains
responsible for observing the actual processes and isolation state.

`manifest.txt` is the readable counterpart. Its `commit`, `tag`, `cpu`,
`uname`, `nproc`, `generated_at`, `command`, `binary.<name>.sha256` and
`fixture.<name>.sha256` fields must agree with `lane.json`. Lane-specific
commands and times remain separate. CPU/kernel, session, source, shared
binary and shared fixture identities must agree across all supplied lanes,
including density. There is no mixed-origin publication mode.

## Protocol and raw records

| Lane | Required coverage (`capsid-perf-lane-v4`) | Frozen parameters |
|---|---|---|
| Cold start | workerlet source/bytecode, workerd, Deno, Node (`--jitless`), Bun (`--jitless`), Node, Bun × 10k/100k/1m | five measured rounds after one discard; 50 warm requests |
| QPS | workerlet, workerd, Deno, Node (`--jitless`), Bun (`--jitless`), Node, Bun × JSON 1k/16k/stream/`dynamic-api`/`hono-api` (`v3` omits `hono-api`) | 64 connections/inflight; five rounds of 5 s warmup + 15 s measurement; fresh 10 req/s trickle for 15 s |
| Density | Copies of one application on workerlet and workerd × 10k/100k/1m × cold/warm | 2,048 MiB service PSS after 1 or 100 requests per copy, two identical reads, two verification retries |

Density uses `warmupConcurrencyPolicy: per-instance-waves-v2`, base
`parallelRequests: 64` and `warmupConcurrencyFactor: 128`. Each cell's conditioning
limit is `max(64, 128 * count)`; its correctness file records that limit and the
largest actual wave. All conditioning completes before settling and PSS reads.
Cold/warm attempts are bounded by `max(64, 8 * count)` and
`max(64, 32 * count * 100)` respectively, with a 300-second deadline.
Correctness files bind `maximumRequestsAllowed` and `coverageTimeoutSeconds`
to those declared parameters; every response and per-worker target is checked.
This changes density conditioning only; QPS retains 64 connections/in-flight.
Archives using the earlier density protocol remain historical observations;
the collector does not fill the new policy or wave claims into old records.

Each manifest record identifies `stack`, `size` or `workload`, and density
`phase`. It lists `samples`, `correctness`, `binaries`, and `fixtures`.
Every required cell must occur exactly once. Sample and correctness files
cannot be reused across cells. Binary roles are checked for each stack.

QPS manifests require `responseValidation: "exact-bytes-v2"` and
`requestTimeoutMilliseconds: 30000`. Both raw phases and their verdict require
`workload`, `response_validation`, `payload_bytes`, `expected_body_sha256`,
`requests_attempted` and `responses_checked`; each raw row also records
`request_timeout_ms`. The validator independently reconstructs all five frozen `v4`
payloads (four in `v3`, three in legacy `v1`/`v2`), rejects missing/swapped claims and requires all attempts/responses to
match completed requests with zero errors/timeouts/mismatches. Legacy archives
are not filled in retrospectively. The QPS controller now binds each round to
its actual Go PID/start identity and sealed sample/verdict files, and the
validator requires those identities to match the loaded phase.

- **QPS:** five raw JSONL files, each containing `warmup` then `measured`
  records in the load generator's format. Stack, round, connections,
  inflight, duration, completed requests, zero errors/timeouts and ordered
  p50/p95/p99 must agree. QPS is replayed from completed/duration; summary
  QPS is the median of five. Summary p50/p95 use the explicitly recorded
  `latencyRound: "last"`, matching the producer output. They must not be
  described as medians across rounds. Duration tolerance is 10% for process
  scheduling overhead, never a shortened measurement window.
- **Cold start:** one JSONL file with rounds 1–5, each carrying `ok: true`,
  `warm_n: 50`, `ready_ms`, `total_ms`, `warm_ms`, positive `pss_kb`, and two
  consecutive `pss_readings_kb` within `pssToleranceKb` (`<= 32 KiB` in `v3`/`v4`, exact equality in `v1`/`v2`). The summary is replayed from the five rounds;
  total must include readiness and end at the first validated response.
- **Density:** one final verification JSONL record per cell, with explicit
  stack/size/phase, `status: "ok"`, `finalVerification: true`, count/unit,
  two equal positive `pss_readings_kb`, and `requestsPerWorker` keyed by
  worker/cell identity. Every worker must reach one cold or 100 warm
  requests. `limit: "cap"` is distinct from `"budget"`; a capped observation
  cannot establish the largest possible pool. Keep search probes, including
  failures, in the sealed `probes.jsonl` trace (while pruning bulky non-final
  intermediate probe directories once the cell's final verification probe is
  sealed with its complete raw logs and cleanup records). A failed final probe
  cannot be a cell.
  `protocol.caps` explicitly records positive caps for `workerlet` and `workerd`;
  a cap-reached count must equal its configured cap. The generated density
  cell carries this limit status into the page.
- **Correctness:** sealed JSON has `ok: true`, `errors_as_success: false`,
  positive `responses_checked`, zero `mismatches`, `errors`, and `timeouts`.
  Counts must agree with QPS completed requests, cold/warm coverage, or
  density per-worker coverage. Record the actual response validation;
  do not infer correctness from an HTTP status or a summary.
- **QPS memory:** `memory.json` keys every stack, then `lowLoad` and
  `serving`, with `method: "recursive-process-tree-pss"`, pinned roots/members,
  per-process positive PSS samples, role sums, readiness and cleanup evidence.
  Protocol fields require `memoryProtocol: "fresh-owned-forest-v1"`,
  `readinessProtocol: "exact-http-before-traffic-v1"`, two settled reads
  (`pssToleranceKb: 32` in `v3`/`v4`, exact `0 KiB` in `v1`/`v2`), at most
  twenty-four reads (`v2`/`v3`/`v4`; eight in archived `v1`), 1 s intervals and 1 s settle. Each phase references its sealed
  `resultFile`, whose bytes must reproduce the memory record. Low load has
  `beforeMeasuredLoad: true`, all 150 individually verified JSON-1k requests,
  paced dispatch/completion times, and `duration_s >= 15`. Its exact readiness
  response is separate. The service PSS for the loaded phase comes from
  after the final workload. It excludes the probe and all per-round
  Go clients (25 in `v4`, 20 in `v3`, 15 in `v1`/`v2`); those client identities must match the workload records. All phase
  intervals are disjoint, use one controller and fresh service identities, and
  completely reap their owned forests. Totals/roles must reproduce the summary.
  These are observations in the sampling window. Loaded QPS differs across
  stacks; it does not establish equal work performed or a steady-state bound.

All numbers must be finite, correctly typed and within their allowed range.
Failed/malformed rows, `pss_mb=fail`, duplicates and missing rows abort
collection. The validator applies only documented decimal-rounding tolerance
when comparing the shell summary with raw values.

## Collection and site staging

Run the collector from the repository root. Set `SESSION` to the common
directory prefix in `bench/results/`, `VERSION` to the measured version
without a leading `v` and `GENERATED_AT` to a fixed UTC timestamp in ISO 8601.
Use the actual release label if it differs from `v$VERSION`.

```sh
python3 -B bench/collect-perf-point.py \
  --cold-start "bench/results/${SESSION}-cold" \
  --qps "bench/results/${SESSION}-qps" \
  --density "bench/results/${SESSION}-density" \
  --version "$VERSION" --release "v$VERSION" \
  --generated-at "$GENERATED_AT" --check
```

- **Check first.** `--check` validates the inputs without writing `data.js`.
  The parser allows an omitted density lane. A release needs all three.
- **Add a new version.** Repeat the command without `--check` to update
  `perf-site/data.js` atomically. Schema 1 replaces a repeated version.
  Preserve earlier results and use a separate series for remeasurements.
- **Replay the site.** Follow the [staging instructions](../perf-site/README.md#prepare-the-site).
  The stager restores the original evidence, rechecks every verified record
  and rejects changed files or metrics. It writes to a new local directory.

Keep older observations without complete evidence marked unverified.
Archive checks cover only the measured build. Each new build needs
independent qualification and its own complete session.

## QPS producer

`qps-lane.sh` execs `qps-lane.py`. Its default is the complete pure-JS
seven-stack (`workerlet`, `workerd`, `deno`, `node-jitless`, `bun-jitless`, `node`, `bun`),
five-workload (`matrix-json-1k`, `matrix-json-16k`, `stream`, `dynamic-api`, `hono-api`) protocol above.
workerlet always uses managed/strict with a fixed one-worker pool. The maintained
`qps-worker.mjs` is shared by workerlet and locked workerd; `qps-deno.mjs` runs
on Deno's `Deno.serve` under `--allow-net=127.0.0.1 --no-prompt --no-config`;
`qps-node.mjs` (built-in `node:http` with keep-alive, no third-party framework)
is shared by `node` and `node-jitless` (`--jitless`); `qps-bun.mjs` (`Bun.serve`)
is shared by `bun` and `bun-jitless` (`BUN_JSC_useJIT=0`). All non-default
runtime flags/environment controls are recorded in `launch.json` and `lane.json`.
Parent port leases, per-phase native temporary paths and pinned recursive
ownership keep unrelated jobs out of measurements and cleanup. A single
subreaper lease covers serving roots and transient clients; each tree retains
its own private session. Only serving roots enter PSS. Cleanup continues across
roots after an error and cannot claim success until all owned members have been
reaped.

Each stack first runs a fresh trickle forest, completely closes it, then starts
a different loaded forest. Owned listeners and the single-worker topology must
be ready before one exact JSON-1k response is checked. Wrong status/body fails;
there is no retry that hides a wrong response. The readiness response does not
count toward trickle. Trickle uses monotonic 10 Hz scheduling, flushes every
response record and fails if dispatch falls more than 0.1 s behind. Every
measured round starts the real Go load generator in a separate owned session;
both raw rows and its successful verdict are checked before the next round.

Runner bytes, fixtures (`qps-worker.mjs`, `qps-deno.mjs`, `qps-node.mjs`, `qps-bun.mjs`, `hono-api-bundle.mjs`) and
selected executables are snapshotted before probes and rechecked at the end.
Runtime files are retained with each path component percent-encoded, including
managed filenames that contain a colon. The mapping is recorded in
`runtime-files.json`.

For an actual short Linux observation:

```sh
bash bench/qps-lane.sh --observation --out /tmp/qps-observation \
  --host /path/workerlet --worker /path/workerlet-core \
  --deno /path/deno --node /path/node --bun /path/bun --workerd /path/workerd \
  --loadgen /path/BUILD/benchmark-tools/loadgen \
  --rounds 1 --warmup 1 --duration 1 --connections 2 --inflight 2 \
  --trickle-seconds 1 --trickle-rate 10
```

OUT must be new. This writes sealed `observation.json`, `memory.json`, verified
`cells.txt`, per-phase results and raw client files; it has no publication
`lane.json`. Errors and SIGINT/SIGTERM preserve `failed.json`, phase logs and
cleanup records and cannot publish partial cells as success.

Formal mode uses the frozen defaults, all seven pure-JS stacks and five
workloads, four available CPU indices, `--metadata`/`WORKERLET_BENCH_METADATA`,
and an OUT below `bench/results/`. Metadata follows the density schema below
and requires actual identities for `workerlet`, `workerlet-core`, `loadgen`,
`deno`, `node`, `bun` and `workerd`; product/loadgen identity must match the clean
measured source. The coordination lock is acquired before fixture preparation
and held through self-validation. It does not prove an otherwise quiet machine.
The formal producer emits `schema: 5` (`workerlet-perf-lane-v5`), seals and replays
the real archive validator before success. Synthetic 35-cell/175-client tests
use private temporary repositories and explicit injected probes only; short
observations and signal tests are recorded separately. Neither substitutes for
clean Release/LTO, full matrix or quiet-session formal performance
qualification.

## Density producer

`density-lane.sh` execs the Python controller without command-substitution
ownership. It always launches workerlet in managed/strict mode. Its workerd config,
fixture wrapper, requests, counters, PSS samples and cleanup records live in
unique probe directories; generated files never overwrite the shared APPS.
Every response must match the frozen generator's exact body. Benchmark-only
request nonces distinguish these requests from managed health activity, and
worker-local counters are sent through ordinary logs. No diagnostic data is
added to public responses or production IPC. Dropped/malformed counter records
fail coverage.

The current `per-instance-waves-v2` protocol uses one request per worker/cell
in every cold/warm conditioning wave. workerlet briefly pauses only its pinned
worker children until the running Host has dispatched the complete wave, then
resumes all of them before reading responses or sampling memory. workerd uses
the same wave size through its per-cell sockets. The 300-second deadline,
original request ceilings and fixed QPS protocol remain in force.

The archive retains every dispatch/resume wave and signal record. Validation
reparses exact response digests, request ordering, UUID/nonce business counters,
readiness ordering, the pinned process membership and each individual PSS sum.
Resealing altered summaries, incomplete waves or missing resumes does not make
them acceptable. Synthetic validator fixtures and restricted observations
remain separate from formal performance measurements.

For a restricted Linux smoke using already generated fixtures:

```sh
OUT=/tmp/density-observation HOST_BIN=/path/workerlet \
WORKER=/path/workerlet-core WORKERD_BIN=/path/workerd \
APPS=/path/generated-apps bash bench/density-lane.sh \
  --observation --sizes 10k --max-workers 2 --max-cells 2
```

OUT must be new. The output is `observation.json`, typed `probes.jsonl`,
verified `cells.txt` and a complete digest inventory. It deliberately has no
publication `lane.json`. A measurement failure or cancellation records
`failed.json`; that archive cannot qualify publication. Creating OUT is atomic; a controller that loses
that creation race cannot write failure records into the winner's directory.

Formal mode requires `--metadata /path/run-metadata.json` (or
`WORKERLET_BENCH_METADATA`) and an OUT under the selected repository's
`bench/results/`. Required metadata fields are:

- integer `schema: 1`, `session`, `quietSession: true`;
- `sourceRoot`, the actual clean measured-source checkout;
- `origin` with actual `commit`, `tag`, `version`, `release`, `clean: true`;
- `machine`, matching `perf_run.machine_identity()` on the measurement host;
- `binaries`, with commit/tag/version/SHA-256 records for `workerlet`,
  `workerlet-core`, and `workerd`, derived from the actual build artifacts.

The producer verifies the clean source commit/version/tag and measured binary
bytes before starting. It must not be given a manually invented identity for
an old or dirty binary. The release measurement controller remains responsible
for the build-to-binary provenance and actual quiet-machine prerequisites.
A kernel-backed session lock rejects overlapping coordinated formal lanes;
it does not prove the absence of unrelated machine activity.

Before success, executable bytes and runner/launcher bytes are checked again.
Runner scripts and the fixture generator are archived, with Python/taskset
identities separate from measured product identities. Formal output includes
the isolation record, human/structured manifests, final raw/correctness files
and every search artifact. The producer invokes the real density archive
validator on its own sealed output.

Generated inputs must exactly match the frozen fixture generator. Their
verified bytes are copied into the owned archive before any probe; every probe
uses that snapshot. Changes to shared APPS after that point cannot alter the
active lane, and the private fixture hashes are checked again before success.

The process helper holds an unreaped root identity, observes recursive
descendants, and uses a Linux
[child subreaper](https://man7.org/linux/man-pages/man2/PR_SET_CHILD_SUBREAPER.2const.html)
to reap its orphaned descendants. Cleanup signals only matching PID/start-time
identities, in descendant-before-parent order. Membership is pinned after
readiness and checked through warm-up and both PSS samples; an exited/reaped
worker cannot silently disappear from the total. Interrupted initialization is
also responsible for already created descendants. Unit tests exercise real
three-generation processes, unrelated children/listeners, parent exit and
SIGINT/SIGTERM; portable tests cover ports, parsing and search failures.

Formal producer tests inject synthetic probes only in a temporary repository.
They execute the real metadata checks, search, archive writer and validator,
and never create checked-in performance data. Actual small-pool smoke remains
separate from the real accepted 2 GiB/three-lane snapshot and from any future
source's required measurements.

## Cold producer

`cold-start.cc` now emits complete per-iteration response verdicts, round IDs,
warm counts/latencies, actual public worker PID/start identities and two equal
positive recursive PSS samples. It rejects wrong status/content, request identity
or ordering, incomplete warm phases, deadlines and changed/missing process members.
Timing ends before warm-up and PSS; strict worker posture is mandatory.

Portable C++ model tests exercise process/response/memory boundaries. Real Linux
tests run valid and deliberately wrong apps through the actual C ABI and check
that the tool itself reaps its worker before any outer test cleanup. A separate
source/trusted-bytecode smoke covers all three generated fixture sizes. These
are observations, not five-round lane archives or workerd comparisons.

`cold-start.sh` now execs the Python producer. The common outer process owner
cleans its complete observed tree, including descendants, on completion, failure
or interruption. For C-ABI probes the measured tree starts at the public worker
PID; the outer C-ABI tool is owned for cleanup and excluded from PSS. HTTP stacks
measure their serving process trees. The CPU selection pins both client and SUT
and restores the caller's affinity on every exit.

Each cell has `samples`/`correctness` for five measured rounds and mandatory
`discardedSamples`/`discardedCorrectness` for its independently launched round 0.
All first and 50 warm responses are validated, including the discarded run.
Raw records include warm latencies, pinned members, PID/start identities and both
recursive PSS samples. A declared total cannot replace those records; measured
root identities must be distinct across all six runs. A `failed.json` marker
always prevents publication, even if a stale complete envelope remains.

The frozen protocol now records `httpClient: python-http-exact-v1`. HTTP clients
use fresh loopback connections without a curl subprocess. IPC and HTTP timings
still have different transport costs; the site renders that actual protocol
and retains the old curl-floor explanation for historical points.

All generated apps are verified and snapshotted. Port-specific listener copies
and configs are private to a probe. Bytecode and its two companion outputs are
freshly compiled on private Linux native temporary storage, then archived and
hashed. The compiler's no-replace contract is preserved on WSL mounts that reject
that filesystem operation. No lane writes shared APPS or reuses old bytecode.

Formal cold metadata follows the density schema above and requires binary
records for `workerlet-core`, `cold-start`, `workerlet-compile`, `deno`,
`node`, `bun` and `workerd` (`node-jitless` reuses the `node` binary and
`app-node-*.mjs` fixtures with `--jitless`; `bun-jitless` reuses the `bun` binary
and `app-bun-*.mjs` fixtures with `BUN_JSC_useJIT=0`). The first three must match
the measured clean source commit/tag/version. Formal mode emits `schema: 5`
(`workerlet-perf-lane-v5`) and requires all eight stacks (`workerlet-source`,
`workerlet-bytecode`, `workerd`, `deno`, `node-jitless`, `bun-jitless`, `node`,
`bun`), all three sizes, five rounds, one discarded run, 50 warm requests and
four available CPU indices. Source/binary/runner/input identities are rechecked
before sealing. The actual sealed archive is replayed through the real cold
validator before success.

For a restricted smoke, provide actual binary paths and frozen generated apps:

```sh
OUT=/tmp/cold-observation APPS=/path/generated-apps \
WORKER=/path/workerlet-core COLD=/path/cold-start \
COMPILE=/path/workerlet-compile DENO_BIN=/path/deno \
NODE_BIN=/path/node BUN_BIN=/path/bun WORKERD_BIN=/path/workerd \
bash bench/cold-start.sh --observation --sizes 10k --rounds 1 --warm 2
```

OUT must be new. Observation mode writes no `lane.json`; formal mode additionally
requires metadata and an OUT under `bench/results/`. Missing stacks or metadata
fail before any SUT launch. Synthetic full-archive tests stay in temporary
repositories and do not qualify an actual performance point. Existing accepted
sessions are separate original local-rebuild measurements, not the output of
these fixtures or benchmarks of distributed release packages.

## Compressed publication transport

The [archive index](../perf-site/archive-index.json) uses
`workerlet-perf-packed-archives-v2`. Each entry identifies one original lane
directory, the release tag and asset URL, file count, compressed and expanded
sizes, and SHA-256 digest. GitHub Releases hosts the original `.tar.gz` files.

1. `perf_archive.py` reads the indexed URL, an offline `--archive-dir` or
   a verified `--cache-dir`. It checks size and SHA-256 before extracting
   into a new scratch directory. Allow at least 14 GiB for full replay.
2. Extraction admits bounded regular files with unique portable names.
   Links, devices, absolute paths, traversal, alternate data streams, case
   collisions, undeclared counts and excess bytes fail. The validator
   streams the nested `runtime-nonportable.tar` without creating its Linux
   filenames on Windows. Failed runs leave the inputs and scratch for review.
3. `prepare-perf-site.py` checks every original file digest and reconstructs
   metrics from the restored records. The same response, process ownership,
   round and budget checks apply to compressed and unpacked records.
4. The staged `evidence-index.json` maps each file digest to its download
   and measured session. The archive bytes stay on GitHub Releases.
