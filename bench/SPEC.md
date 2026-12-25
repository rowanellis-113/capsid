# Benchmark protocol

The [performance site](https://rowanellis-113.github.io/workerlet/) reports
throughput, cold start and single-app pool counts for a specific build.
The [independent app benchmark](app-density.md) measures a separate
workload under traffic and writes its own evidence. Use the
[results](../docs/reference/benchmarks.md) to check the measured commit
and the [runner guide](README.md) to try a workload locally.

## 1. Principles

1. **Run the full protocol.** Use the lane scripts below for each published
   point. Keep local observations and controller tests out of `data.js`.
2. **Stop on errors.** A wrong response, missing sample, duplicate cell,
   failed warm-up or unverified process identity invalidates the run.
   Keep the failure record.
3. **Keep the inputs.** Save the Git commit and tag, machine details, binary
   and fixture hashes, and raw samples under `bench/results/`.
4. **Preserve history.** Schema 1 stores one point per version. A second
   measurement of that version needs a separate series that retains the first.
   Label an untagged build as a development snapshot.
5. **Use strict Linux workers.** Serving and density include the managed
   coordinator. Cold start uses the public C ABI and excludes the calling
   process from worker memory.
6. **Describe each stack.** Run one serving worker per stack. Record the
   process layout, runtime flags and sandbox settings with each comparison.

## 2. Lanes

### 2.1 Serving lane — `bench/qps-lane.sh`

- **Protocol:** frozen repository loadgen, closed loop, 64 keep-alive
  connections / 64 in-flight. Each of five rounds per workload includes
  5 s of warmup followed by 15 s of measurement. A response mismatch
  fails the lane. Pin the service via `taskset` to `SUT_CPUSET` (default
  `0-3`). The parent reserves ports and verifies listener ownership.
- **Workloads:** `matrix-json-1k`, `matrix-json-16k`, `stream` (1 KiB
  frozen b/c/d thirds), `dynamic-api` (per-request `new URL` query parsing,
  request header inspection, async microtask step, 8-item dynamic order payload
  construction + FNV-1a checksum, and `JSON.stringify`), and in `schema: 4`
  (`capsid-perf-lane-v4`), `hono-api` (shared pinned Hono `5.0.5` ESM bundle
  running parameterized `/tenants/:tenant/orders/:offset` routing, two async
  middlewares with context propagation, header/query parsing, and `c.json()`
  emitting the deterministic 8-item dynamic order payload + FNV-1a checksum).
  Payload bytes are shared across all stacks and verified byte-for-byte per
  round. workerlet, workerd, Deno, and Bun invoke Hono's `app.fetch(Request)`
  directly on native Web Standard requests; Node.js and Node (`--jitless`)
  bridge `node:http` `IncomingMessage` into built-in Web `Request` and write
  the resulting `Response` back over HTTP/1.1 keep-alive.
- **Serving topology.** Count the whole service process tree. workerlet
  runs one fixed worker under the managed coordinator with strict Linux
  isolation (namespaces, Landlock and seccomp), Admin API blue-green deploys
  and default stream windows (`WORKERLET_MANAGED=1 WORKERLET_STRICT=1`).
  workerlet v0.7 uses QuickJS-Turbo v0.18.0-turbo.4 without a JIT.

  | Tier | Stack | Entry point and mode |
  | --- | --- | --- |
  | 1. Isolated | workerlet | `qps-worker.mjs` in a sandboxed process |
  | 1. Isolated | workerd | Same app in a V8 isolate, one process and a minimal Cap'n Proto config |
  | 1. Isolated | Deno | `Deno.serve` in `qps-deno.mjs` with `--allow-net=127.0.0.1 --no-prompt --no-config` |
  | 2. JIT off | Node.js | `qps-node.mjs` with `--jitless` |
  | 2. JIT off | Bun | `qps-bun.mjs` with `BUN_JSC_useJIT=0` |
  | 3. JIT on | Node.js | `node:http` with HTTP/1.1 keep-alive in `qps-node.mjs` |
  | 3. JIT on | Bun | `Bun.serve` in `qps-bun.mjs` |

  Tiers 2 and 3 run without sandboxing. Each pair uses the same binary.
- **Memory.** Measure process-tree PSS (`smaps_rollup`) by role.
  The trickle run uses 10 requests/s for 15 seconds. Start a fresh
  service for all throughput rounds. In both runs, sample after traffic
  stops. Divide each workload’s median QPS by the same after-load PSS
  for that stack.
- **Output:** `cells.txt` lines `stack [workload] qps_med/p50/p95`,
  `serving_pss_mb[=role:mb;…]`, `lowqps_pss_mb[=…]`.

Serving response evidence uses `exact-bytes-v2`: the two raw phase rows and
correctness verdict identify the workload, exact expected body SHA-256 and byte
length, dispatched requests and fully checked responses. Both counts must equal
completed requests in each successful phase. The frozen five `v4` workloads
(four in `v3`, three in legacy `v1`/`v2`) compare every byte; the stream is exactly 341 b, 341 c and 342 d bytes. Errors, timeouts,
wrong status and wrong/truncated/extra bytes cannot count as success. A failed
warm-up prevents measurement; a failed verdict exits nonzero. Formal samples
record a 30000 ms request timeout; the explicit shorter correctness-fixture
setting is rejected by publication validation.

The shell entry execs the owned Python controller. The full seven-stack pure-JS
producer (`workerlet`, `workerd`, `deno`, `node-jitless`, `bun-jitless`, `node`, `bun`) implements these
defaults, requires managed/strict posture and keeps every serving root and Go
client in separate owned sessions. An exact application-readiness response
precedes traffic and is separate from the 150 trickle responses. Low-load
cleanup completes before a fresh loaded forest; after traffic, settle for 1 s
and require two consecutive positive recursive PSS reads within `pssToleranceKb`
(`<= 32 KiB` / `0.03 MiB` in `v3`/`v4`, exact `0 KiB` in `v1`/`v2`) within twenty-four attempts at 1 s
intervals (`v2`/`v3`/`v4`; eight in archived `v1`). Every process, role, client, response, raw sample, configuration and
cleanup record is retained and sealed.

Managed QPS and density readiness retain the operation ID returned by the single
Admin deploy request. Read-only polls require that exact operation and version
to reach `state: active` before the existing App-active and owned-listener checks.
The durable `active.json` document alone can precede routing publication and is
not a serving-readiness acknowledgement. This wait stays within the original
absolute startup deadline; neither deploy nor the first exact business request
is retried. Failed or malformed operation responses abort the probe.

Formal archives emit `schema: 5` (`workerlet-perf-lane-v5`), requiring clean
measured-build/session metadata, four available CPU indices, all seven pure-JS
stacks, all five workloads (including `dynamic-api` and `hono-api`), five rounds
and independent build provenance. Historical `schema: 1` (`capsid-perf-lane-v1`),
`schema: 2` (`capsid-perf-lane-v2`), `schema: 3` (`capsid-perf-lane-v3`), and
`schema: 4` (`capsid-perf-lane-v4`, latest published `v0.7.0` record) archives
remain replayable without modification. The producer self-validates its
sealed output. Restricted `--observation` output has no `lane.json`; short
observations do not qualify a formal performance point. See
[QPS producer](perf-evidence.md#qps-producer).

### 2.2 Cold-start lane — `bench/cold-start.sh` + `bench/cold-start.cc`

- **Metric:** process start → first **validated** response. Warm
  rounds and the PSS walk are reported separately and must not leak
  into `total_ms` (historical bug: shell-measured stacks once read
  ~400 ms because a 50-request curl warm loop was inside the timer).
- **Fixtures:** real-shaped JS at 10k/100k/1m, byte-aligned across
  runtimes (`gen-cold-start-apps.py`); `node-jitless` reuses the exact
  `app-node-*.mjs` fixture with `--jitless`, `bun-jitless` reuses the exact
  `app-bun-*.mjs` fixture with `BUN_JSC_useJIT=0`, and `deno` uses
  `app-deno-*.mjs` with a fresh private `DENO_DIR` and `--allow-net=127.0.0.1 --no-prompt --no-config`;
  each cell drops one warm-up run and reports the median of five.
- **workerlet:** C-ABI tool with `--strict` (full sandbox in the spawned
  worker); source and trusted-bytecode paths both measured. Deno / Node / Node
  (`--jitless`) / Bun / Bun (`--jitless`): stdout READY plus an owned listener, then the first
  exact HTTP response. workerd: first owned-listener TCP connect (its isolate
  initializes lazily on the first request, so the ready→first-response span
  carries that cost).

The C-ABI probe now gets the spawned child's PID from the public
`workerlet_worker_pid()` API. Inherited socketpair credentials identify the socket
creator and must not select the measured process. First and warm responses
require one HTTP 200 head, the correct request ID and the exact frozen body;
any failure aborts that iteration without a success row. The default worker
posture is strict. `total_ms` stops at the first validated response, before
warm-up, settling or memory sampling. Warm latency is the median of every
successful warm request (the mean of the middle pair for an even count).

Worker-tree PSS excludes the C-ABI probe/controller itself. The outer owner
must monitor and clean that launched tree without adding the measurement
process back into the reported worker footprint.

Worker-tree membership is pinned after the first response and before warming.
Recursive PSS includes pinned reparented descendants. Missing/reaped/replaced
or additional members fail; unreadable, zero or overflowing memory fails.
After a one-second settle, the probe takes at most twenty-four PSS reads one second
apart and requires two consecutive positive readings within `pssToleranceKb` (`<= 32 KiB` in `v3`/`v4`, exact `0 KiB` in `v1`/`v2`). Raw output includes round,
correctness counts, PID/start identities, both PSS samples and warm latencies.
SIGINT/SIGTERM and request failures reap the C-ABI worker through abortive
destroy. This does not qualify graceful shutdown or complete descendant cleanup;
the implemented owned lane controller must also clean its entire launched tree.

`cold-start.sh` execs the Python controller. Every cell launches a fresh process
for one discarded run and five measured rounds. All six runs require exact
first/warm responses, pinned process membership, stable positive PSS and zero
remaining owned processes. Discarded raw/correctness records are sealed and
validated separately; a failed discarded run aborts the cell. The summary uses
only measured rounds. Reusing a measured root PID/start identity fails.

Deno, Node, Node (`--jitless`), Bun, Bun (`--jitless`), and workerd requests use a fresh Python-standard-library loopback HTTP
connection per request (`httpClient: python-http-exact-v1`). The old curl process
startup floor describes historical points only. C-ABI IPC and HTTP transports
remain different and are stated beside warm results. Both the controller/client
and SUT use SUT_CPUSET; formal runs require four available CPU indices. Calling
the producer as a library restores the caller's original affinity, even on error.

Ports are reserved by the parent, and readiness corroborates listener ownership.
Each process tree, log, runtime listener config and output archive belongs to one
controller. The common owner cleans descendants before the parent and reaps
observed orphans on failure/cancellation. C-ABI raw PSS is validated against the
outer owner's observed worker identities without including the tool's memory.

Inputs are verified against the frozen generator and snapshotted before use.
Trusted bytecode, attestation and message are freshly compiled in a private
Linux `/tmp` directory and copied into the archive; shared APPS is never written
and stale `.qjsb` files are never reused. The private native compilation directory
remains the benchmark's isolation boundary. The compiler also supports mounted
output directories via a no-replace `linkat`/`unlinkat` fallback when
RENAME_NOREPLACE is unsupported; ordinary errors remain failures. This does not
make three separate output paths atomic across a process crash or power loss;
deployment still needs an outer staging generation directory.

Formal mode requires clean measured-build/session metadata, all eight stacks
(`workerlet-source`, `workerlet-bytecode`, `workerd`, `deno`, `node-jitless`,
`bun-jitless`, `node`, `bun`) and three sizes, complete sealed
raw/correctness/identity evidence and self-validation against the collector.
The `--observation` mode omits the publication record. See the
[archive contract](perf-evidence.md) for the raw data requirements.

### 2.3 Density lane — `bench/density-lane.sh`

- **Metric.** Count copies of one source bundle whose settled service PSS
  fits the budget (default 2,048 MiB). Double the count to find the
  boundary, narrow it by binary search and verify the final pool. A count
  at the probe cap gives a lower bound. This search does not impose a
  2 GiB memory limit.
- **Phases:** each cell is reported twice — **cold** (one real request
  per worker/cell; initialization, not static loading) and **warmed**
  (100 requests through each, then settle). A pool that dies under the
  warm-up is a failed probe, never a small reading.
- **Conditioning waves:** `per-instance-waves-v2` sends one real request to
  every instance in each wave: one cold wave or 100 warm waves. The recorded
  concurrency limit remains `max(64, 128 * pool_count)`; the actual wave has
  `pool_count` requests and connection setup uses at most 64 clients. Production
  least-loaded/lowest-slot scheduling is preserved. Cold retains the ceiling
  `max(64, 8 * count)`, warm retains `max(64, 32 * count * 100)`, and conditioning
  retains its 300-second deadline, including the complete dispatch barrier.
- **workerlet dispatch barrier:** pause only the measured Host's worker children,
  selected by executable and pinned PID/start identities. The Host remains
  running. Send the wave through the original exact HTTP client, require the
  service HTTP inflight gauge to reach `pool_count`, then resume every worker.
  Every resume is attempted even if another fails; any failure rejects the
  probe and the owner cleans its whole process tree. Every wave must record
  one business execution on each original worker. Before pausing the next
  workerlet wave, readonly Admin metrics must show exact service HTTP inflight
  zero: receiving a complete client response can precede Host retirement.
  Poll only that observed state within the same original 300-second coverage
  deadline, without a fixed hold, deadline restart or business-request retry.
  Seal every raw service gauge and its reading/admission/pause timestamps;
  revalidate actual zero, previous-wave ownership and the shared deadline.
  workerd uses the same wave
  size through its individual cell sockets. This changes density prewarm
  execution timing; the clients finish before settling and PSS sampling.
  QPS remains fixed at 64 connections/in-flight and the cold-start lane retains
  its own original latency protocol.
- **Conditioning evidence:** seal and revalidate launch ports/nonce, every
  response row and exact body digest, continuous per-worker UUID counters,
  READY-before-traffic ordering, every dispatch/resume wave, and actual resume
  signal records. Every PSS attempt must contain the same pinned process set,
  with positive individual readings adding up to its total. The final pair
  must match those raw attempts and cleanup must retain every measured process
  identity with zero remaining owned PIDs. A summary or resealed aggregate
  cannot substitute for these records. Earlier burst archives do not acquire
  the v2 protocol by changing their metadata.
- **Warm-phase gating:** request failures are counted and fatal (a warm
  pass that cannot reach its targets understates a pool that is quietly
  shedding); the post-settle sample requires two consecutive **equal**
  PSS readings and a positive value. Process membership is pinned after
  readiness; a missing, reaped or replaced member fails the sample instead
  of reducing its total. The recorded count is only ever one
  whose own final probe verified under budget. PSS drift gets at most two
  fresh final-probe retries; persistent drift fails the cell. A stable but
  over-budget final probe steps down at most eight counts and verifies the
  new count again. Wrong content, unreadable/nonpositive PSS, dead processes,
  incomplete coverage or cleanup failure abort. A cell is never recorded with
  a failed reading. Shared-acceptor pools require observed per-worker request
  coverage. Doubling a total request count does not prove that every worker
  reached the target. Use benchmark-only counters; public responses and the
  production protocol must not gain diagnostic fields.
- **Stacks:** formal density compares `workerlet` and `workerd` only (budget
  fill-to-2048 MiB). Formal workerlet points require managed/strict posture; a
  static-pool diagnostic is an observation and cannot qualify publication.
  workerd uses N cells in one process (minimal capnp,
  cells touched through per-cell sockets).
- **Measurement hygiene:** PSS walks are recursive (grandchildren count).
  A Python control layer owns reserved OS ports and PID/start-time identities;
  consecutive probes use different ports and concurrent controllers cannot
  reserve each other's sockets. Readiness verifies listener ownership as well
  as application activation. Teardown freezes the owned tree, kills descendants
  before the parent and reaps observed orphans. This is benchmark teardown,
  not evidence of graceful product shutdown. Readiness requires real application
  readiness (e.g. celld
  accepts TCP before the app exists — a lesson recorded here after a
  503 storm produced flat lines). workerd also binds sockets before building
  its services. Its `--control-fd=1` `listen` events must identify every
  configured socket and exact port before the first business request; raw OS
  LISTEN ownership alone is insufficient. The same absolute 120-second startup
  deadline applies. No HTTP request, prewarming, fixed sleep or larger request
  deadline substitutes for this control-channel readiness proof.
  Before launching workerd, readonly Linux conntrack snapshots must show room
  for all original per-cell requests plus one wave: count * (target + 1), where
  target is 1 cold or 100 warm. Existing tracked connections from earlier probes
  may expire naturally; the controller does not tune sysctls, flush tables,
  change connection reuse, prewarm, retry business requests or reduce coverage.
  This state-based wait and service initialization share the same original
  120-second absolute startup deadline, starting before fixture preparation;
  the service-ready phase cannot restart that budget. Missing/malformed counters,
  insufficient native capacity or deadline expiry fail closed. Sealed raw
  network-headroom readings and startup/launch/readiness timestamps are
  independently rechecked, including actual admission and the shared deadline.
  Runtime files with legal Linux generation names such as sha256:<64 hex>
  cannot be direct portable-archive paths. Keep their exact original names and
  bytes in runtime-nonportable.tar, with a sealed runtime-nonportable.json member
  index (name, length and SHA-256). Portable runtime fixtures and barrier logs
  retain their direct paths. Validation streams every indexed regular TAR member,
  rejects traversal/drive/ADS names, links, duplicates, omitted members and byte
  mismatches, and never extracts or renames these members on Windows.
  Both observation and formal producers apply the unchanged portable-path rule
  during sealing, so the existing short prerequisite run catches a bad archive
  before a complete density search. Repackaging an already failed measurement
  cannot retroactively qualify it; a corrected source needs a fresh full session.

`density-lane.sh` now execs `density-lane.py`, using injectable control and
process/PSS helpers. Formal mode requires clean measured-build/session metadata
and the complete protocol. `--observation` is explicit and never writes a
publication envelope. Counter instrumentation is confined to generated benchmark
fixtures and their logs; public response bytes/headers and the production
protocol are unchanged. Counters record actual per-worker request totals, with
at least one cold or 100 warm requests each; a shared total is insufficient.

The density producer has small-pool managed/strict/reference smoke and
synthetic complete-archive controls, separate from the accepted real
fill-to-budget/three-lane records (`c7a80b9`, `6d4cc61`, `15156cd`, `e099b36`, `892c1c2`, `62ed82b`, `e753aa3`, `c6ca855`, `9649f8e` and `2a1a5f8`).
Each record belongs strictly to its measured local rebuild.
Do not promote the smoke or synthetic fixtures into performance conclusions.

## 3. Data pipeline

1. Each lane seals its `lane.json`, raw samples, correctness checks and
   isolation records under the [archive contract](perf-evidence.md).
2. Run `collect-perf-point.py` with `--check` first. It reconstructs metrics
   from raw samples and checks the summaries, digests and machine, source
   and binary identities across lanes. Conflicts and incomplete cells fail.
3. Use the collector to add a new version to `perf-site/data.js`. Keep
   the measured Git commit and tag distinct from the collector revision
   and generation time. Check that previous records are unchanged.
4. Run `prepare-perf-site.py`. It restores the original files, verifies
   each download and replays the verified points before staging the site.

The site reads `density[stack][phase@size]` for cold and warm counts,
units and PSS. Leave missing counts blank or mark them with a dash.
Older observations without coverage records stay unverified.
The independent app chart reads `app-density.js` and keeps its own
date and commit when the selected record changes.

## 4. Evidence

- Every run directory carries `manifest.txt` (command line, generated
  time, commit/tag, CPU/kernel, versions and SHA-256 of every binary
  and fixture), raw samples (not aggregates), correctness verdicts,
  and `sha256sums.txt`.
- Produce local session directories under `bench/results/<session>-<lane>/`
  (ignored in `.gitignore`); for publication, pack complete `.tar.gz` lane
  bundles as GitHub Release assets indexed by `perf-site/archive-index.json`
  (`workerlet-perf-packed-archives-v2`) rather than committing binary archives to Git.
- Machine fingerprints must include every stack identity the cells
  reference (the collector enforces this).

## 5. Site conventions (`perf-site/`)

- Zero external dependencies; dark and light themes (`data-theme="dark"`
  default); inline JS is ES5 (no template literals, no arrow functions); all
  wide content lives in `.scroll-x`; grid children get `min-width: 0`; labels
  never wrap.
- Tables highlight workerlet rows only (`tr.mine`); no winner/best
  highlighting anywhere. Bar values sit outside bars; axis breaks use
  INKBG slash marks with a `clipped · N× axis` note grouped with the
  value.
- The memory panel shows single-app pool counts, PSS after trickle and
  load, and worker-only readings for multi-process services. Keep the
  independent app chart separate. Use solid lines between measured
  counts and dashed lines for the 2 GiB projection.
- The lane fingerprint panel normalizes `absent`/`n/a` to
  "not measured"; the protocol copy must match the lanes as actually
  run (rounds, warm phases, sandbox posture).
- Follow the [Pages workflow](../.github/workflows/perf-pages.yml) for
  the exact path and branch filters. Only `main` pushes and manual runs
  can deploy the staged site.

## 6. Release procedure

1. Build a clean Release checkout and record the source and binary identities.
2. Run the three lanes on that build in one quiet session. Keep the
   original limits, samples and cleanup records.
3. Check the session, pack the three original directories, and verify their
   sizes and SHA-256 digests. Update the archive index and replay the local
   bundles before publishing.
4. Update the [results tables](../docs/reference/benchmarks.md) and test
   both themes at 390 and 1280 pixels. Verify the published downloads and
   the deployed source labels after the Pages workflow succeeds.

## 7. What these numbers cover

The release density lane measures copies of one source bundle after
traffic stops. The [independent app test](app-density.md) samples service
PSS during traffic to 32, 128 and 256 apps. Only the latter extrapolates
to 2 GiB. Keep its estimates outside the release lane.

The startup test measures source and trusted bytecode separately.
`10K`, `100K` and `1M` are fixture names. The [results table](../docs/reference/benchmarks.md#cold-start-and-density)
gives the source sizes in bytes and explains the two client transports.

The [earlier protocol](https://github.com/rowanellis-113/workerlet/blob/1c5137df7edb10b3c1fefe83d2ea3325a6e090e4/bench/SPEC.md#7-current-boundaries)
records a partial celld test that never completed the density comparison.
