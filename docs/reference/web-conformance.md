# Web conformance

workerlet implements `WORKERLET-MIN-2025-subset-v1`, a selected subset of ECMA-429.
The [capability matrix](#3-capability-tracking-matrix) lists the tests for
each API. A passing result covers the selected inputs and adaptations.

[Known differences](#2-conformance-deviations) · [Resource limits](#deployment-resource-policy) ·
[Review a public API change](#qualifying-public-api-changes) · [Run tests](../guides/run-tests.md)

## 1. Standard Source Lock

### WinterTC Alignment

Apps normally export `fetch(request, env, ctx)`. The Web profile covers
Fetch, EventSource, streams, URLs and URLPattern, text encoding, Web Crypto,
events, timers, messaging and selected WebAssembly APIs. The worker exposes
a frozen `navigator` with `navigator.userAgent === "workerlet-runtime"`.
[Node.js compatibility and fetch listeners](../guides/use-nodejs-compat.md)
are optional extensions.

| Source | Pinned input |
| --- | --- |
| ECMA-429 | [Minimum common web API, first edition, December 2025](https://ecma-international.org/wp-content/uploads/ECMA-429_1st_edition_december_2025.pdf) |
| PDF SHA-256 | `9f8abe3fa86517675cb8388b8b2b3a4024bb6d5d9e3467b89ae4013d20ae30b5` |
| WinterTC editorial source | `WinterTC55/proposal-minimum-common-api` at `fe94bc2b0e349d7aae635c27c653b5165039ab66` |
| [Web Platform Tests](../../tests/wpt/manifest.json) | `web-platform-tests/wpt` at `1985b47aa8972a970f005957f2bfa036da1787c6` |
| [Test262](../../tests/test262/manifest.json) | `tc39/test262` at `5ef1e5723be95296f36afb0386676fed0205869c` |

Use the published edition for normative text. Review changes to the
editor's draft, living standards and test revisions before adopting them.

### WPT Lock

Run each of the 175 selected paths in its own worker realm. CMake checks
the pinned commit. Build and CTest checks compare the selected files,
harness and transitive resources against their original bytes.

For HTML fixtures, extract the original inline script and use the WPT URL
as its source name. The document-scoped `promise-rejection-events.html`
harness remains outside the worker model (`WORKERLET-D005`). The worker
support source runs with two additional callback-count assertions. Each
delayed case must receive exactly one matching `rejectionhandled` event.
All upstream reason assertions stay intact.

### Test262 Lock (ES2022–ES2025)

The selected corpus has 80 upstream files and nine harness files. The
[runner](../../tools/run-test262-gate.mjs) checks their digests, then runs
strict and non-strict variants in fresh workers. Cross-realm cases,
`SharedArrayBuffer` and `Atomics` are outside the selection.

The [comparison ledger](../data/test262-differential-v060.json) records
160 matching results with workerd `v1.20261010.1`, compatibility date
`2026-08-20` and no flags. See [release status](release-status.md) for
the build under review.

### Evidence Layers

| Check | What it covers |
| --- | --- |
| `worker_p1_platform_contract` | workerlet's own process-level assertions |
| Adapted WPT | Upstream assertions and metadata with a worker harness, pinned resources and result transport |
| Host integration | IPC, lifecycle, network, limits and the C ABI |

Run each layer independently. The WPT adapter supports synchronous,
asynchronous and Promise tests. Unsupported harness operations fail
the batch. Test URLs, resource maps and rejection triggers stay in the
test realm.

The adapter concatenates classic scripts in a fixed order, removes duplicate
helper declarations and renames the illegal strict-mode rest parameter
`arguments` to `importArguments`. The constructor probe uses
`Reflect.construct` under `WORKERLET-D009`.

An expected failure needs the exact path, subtest, registered deviation,
error class and first diagnostic line. Only test-phase assertion failures
qualify. A timeout, cleanup error, different diagnostic or unexpected
pass fails the run. Reports retain each accepted failure and diagnostic.

The validator checks success fields and empty failure arrays, rejects
duplicate keys and invalid JSON scalars, and requires a positive subtest
count. Independent comparisons with `resources/testharness.js` cover
NaN, sparse arrays, exception subclasses and nested assertion failures.

### Selection and Exclusion

Use deterministic local fixtures. Preserve upstream tests. Every unexecuted
in-profile test needs a deviation or gap ID. Fix harness incompatibilities
separately. Window, Document, ServiceWorker and WASI fall outside this
profile. Include tentative tests only for an explicit, stable requirement.

### Update Process

Review the changes between pinned commits, run all three test layers,
check that vendor sources stayed clean and update both tables below.
CI rejects any WPT checkout that differs from the manifest.

## 2. Conformance Deviations

The [Web API design](../design/runtime/web-api-standards.md) describes
the default behavior. An open implementation gap blocks a conformance
claim for that capability. The [original comparison](https://github.com/rowanellis-113/workerlet/blob/1c5137df7edb10b3c1fefe83d2ea3325a6e090e4/docs/reference/web-conformance.md#2-conformance-deviations)
retains the detailed observations and closure dates.

| ID | API and status | Application impact | Verification |
| --- | --- | --- | --- |
| WORKERLET-D001 | Wasm exceptions excluded | `Tag`, `Exception` and `JSTag` are unavailable. | Enable engine support and pass the pinned JS API tests before expanding the profile. |
| WORKERLET-D002 | Wasm SIMD excluded | SIMD modules fail validation or compilation. | `WAMR_BUILD_SIMD=0`. A new profile needs passing SIMD tests. |
| WORKERLET-D003 | Console closed | Selected methods and namespace checks pass. | Preserve `console-is-a-namespace.any.js` and format tests. |
| WORKERLET-D004 | HR-Time verification open | A realtime clock jump affected a captured test. | Retain the failing window and test on a stable clock with the original tolerance. |
| WORKERLET-D005 | Rejection lifecycle coverage open | Worker cases pass. The document-scoped HTML harness remains untested. | Keep the constructor test, 36 worker cases and explicit HTML gap. |
| WORKERLET-D006 | Legacy encodings closed | Selected streaming, EOF and fatal cases pass for seven multibyte encodings. | Keep the pinned state-machine corpus. |
| WORKERLET-D007 | Brotli excluded | Use gzip, deflate or deflate-raw with Compression Streams. | Require implementation and pinned tests to add Brotli. |
| WORKERLET-D008 | Shared Wasm memory excluded | Threaded modules cannot rely on shared memory growth. | `WAMR_BUILD_SHARED_MEMORY=0`. Retain the specific expected failure. |
| WORKERLET-D009 | Proxy constructor probe provisional | QuickJS can reject a constructible Proxy target. | Retain the alternate IDL probe until the original passes. |
| WORKERLET-D010 | MessagePort closed | Call `start()` or assign `onmessage` to enable the FIFO task queue. | Keep initial-disabled, transfer and rejection ordering tests. |
| WORKERLET-D011 | GB18030 closed | Linux and Windows now use the same 207 ranges, U+E7C7 exception and 23,940-entry index. | Preserve all 275 cases, including the 18 corrected mappings. |
| WORKERLET-D012 | DOM events closed | Listener exceptions go to `reportError`. `currentTarget` resets after dispatch. | Keep EventTarget and rejection WPT plus locked workerd comparisons. |
| WORKERLET-D013 | Fetch headers closed | Iteration sees live mutations. Invalid ByteString input can throw. | Preserve both Headers WPT files, 99 contract cases and all 32 recorded differences. |

### Deployment Resource Policy

Operators should publish the limits that can reject otherwise valid inputs.

- Wasm linear memory is capped at 256 pages (16 MiB) and tables at 1024 elements.
  Live instances reserve their maximum linear memory plus a 512 KiB execution
  stack against a separate per-runtime budget of the smaller of 64 MiB and
  the configured JS heap limit. This can reject an instance before it grows.
  It does not account for every native allocation. The interpreter checks
  active request and Binding deadlines at intervals of 1,024 instructions.
  Dynamic Wasm compilation honors Host denials in both runtimes. Application
  denials apply only to the application runtime.
- Web Crypto PBKDF2 accepts at most 1,000,000 iterations and 65,536 output
  bytes. The product of iterations and output bytes must not exceed
  64,000,000. RSA generation accepts at most 4096 bits. Excess work is
  rejected before submission to the shared thread pool. These deployment
  limits apply to both application and Binding calls.
- Set `max_fetch_request_body_bytes` or `max_fetch_response_body_bytes`
  to cap aggregate egress bodies. Zero imposes no additional total limit.
- Sandbox setup and OS limits can reject startup or interrupt work.
  See [platform support](platform-support.md).

workerlet defines its own policies for WASI, module access, files, SQLite,
native sockets and process APIs. See [module permissions](security/module-permissions.md)
and [Binding permissions](security/binding-permissions.md) for availability.

#### Candidate qualification against v0.6.1

On Linux x86-64, the published v0.6.1 binaries and the v0.7.0 candidate
both passed all 42 standard checks and 46 design checks in
`tools/check-public-api.mjs`. All 36 repair assertions passed. The table
distinguishes changes from behavior already present in v0.6.1.

| Contract | v0.6.1 observation | Candidate and permanent check |
| --- | --- | --- |
| HTML MessagePort queue (`WORKERLET-D010`) | Posting A and B before assigning `onmessage`, then C immediately after, delivered ABC. All three Host modes passed. | `native_message_port_order_*` preserves Web ordering. `worker_nodejs_compat_contract` also checks that A, B and C retain their respective `AsyncLocalStorage` values. |
| Streams reader and workerlet response bridge | A custom `getReader()` returning `null` produced HTTP 500 and logged `[uninitialized]`. | `worker_response_stream_adversarial` requires a `TypeError` for GET and POST. The HTTP status stays 500. |
| Console formatting (`WORKERLET-D003`) | A throwing property getter left sibling values readable and the handler returned 200. | `v061_audit_contracts` checks the `[Thrown: TypeError]` marker and readable fields in objects, arrays and errors. |
| Gzip members (RFC 1952 §2.2) | All eight native Fetch cases passed. `node:zlib` was unavailable. | `native_fetch_gzip_members` checks Fetch delivery. `worker_nodejs_compat_contract` checks that `gunzipSync` joins members, rejects a bad trailer and applies `maxOutputLength` to the combined result. |
| [Listener CORS](host-configuration.md#listener-cors) | Early 413 and 431 responses on reused connections repeated the preceding request’s allowed origin and credentials. | `host_managed_listener_contract` checks that neither 413 nor 431 inherits CORS headers from the prior request. |
| [Opt-in globals](../design/runtime/nodejs-compat.md#zero-overhead-opt-in) | All six optional globals were absent. The Host rejected `--compat-flag`. | `COMPAT-01` keeps them absent by default. `worker_nodejs_compat_contract` tests Node.js and FetchEvent dispatch with the flags enabled. |

The listener and native Fetch comparisons used local builds of the
v0.6.1 tag with the candidate test cases. Each listener case ran separately
on the prior build because its first failed assertion ends the suite.
The two 413 cases cover fixed-length and chunked bodies. The 431 case
covers oversized headers.

The following checks cover deployment policy and Binding contracts outside
the standards inventory.

| Contract | v0.6.1 observation | Candidate assertion |
| --- | --- | --- |
| Host and application engine policy in [Host configuration](host-configuration.md) | With a Host Wasm denial, the Binding validated and compiled the module. | `v061_audit_contracts` requires false and CompileError for Host denial. The same test requires the Binding to return 42 under application-only denial. |
| [Binding SQLite](security/binding-permissions.md#sqlite) | A 17th connection opened. Single null and byte-array arguments failed. Excess BigInt values wrapped. | `worker_binding_sqlite` checks rejection, slot reuse, exact SQL values and integer range errors. |
| Instance and crypto limits above | A Binding with 64 MiB of heap created four instances with 256-page maxima and accepted 1,000,001 PBKDF2 iterations. | `worker_binding_sqlite` checks the fourth allocation fails, bounded computation times out, and excess PBKDF2 and RSA work rejects. |
| [Binding access](security/binding-permissions.md#files-and-native-work) | A canceled continuation could still access a file. | `worker_zero_binding_regression` checks denied reads and writes, successful close, bounded file reads and both preopen modes. |

The `worker_binding_v2` regression creates an instance with exported memory and
a function on each of ten requests. The v0.6.1 build returned ten successful
responses. At `31e6b90a`, requests four through ten returned HTTP 500. The
candidate returns HTTP 200 with the expected export values on every request.
The same suite requires clean shutdown with a hostname fetch pending in a
Binding shutdown hook.

The candidate also has a session-lifetime timer assertion in
`inspector_cdp_e2e` and network profile assertions in the Linux Binding
sandbox tests. No new standards deviations are proposed. Native macOS
evidence and prior-release results for every platform-specific check are
outstanding. These observations do not constitute signed release receipts.

### Application behavior

| Feature | Default or requirement |
| --- | --- |
| EventSource | Open in request scope. Each event is limited to 1 MiB. |
| Outbound HTTP | Connections can be reused when authority, TLS and egress checks match. |
| [Module Workers](../design/runtime/module-worker-runtime.md) | App v3 supplies frozen `env` and request-local `ctx`. The older single-argument entry receives only the request. |
| `ctx.waitUntil()` | Up to 64 registrations per invocation. The post-response deadline is at most 30s. |
| [Node.js built-ins](../guides/use-nodejs-compat.md) | App v3 with `nodejs_compat`. Each module exposes a subset of APIs. |
| Legacy fetch events | App v3 with `service_worker_syntax`. A successful `respondWith()` stops later listeners. |
| `navigator.userAgent` | `workerlet-runtime` |

## Qualifying public API changes

1. Name the changed input, output, exception, event sequence or resource
   lifetime. Cite the standard or workerlet contract. For a workerd difference,
   record its effect on applications and the review decision.
2. Add a permanent assertion. Use WPT for a matching standard, a real
   worker for JavaScript dispatch and a real peer for network delivery.
   Measure memory both in flight and after cleanup.
3. For a fix, run the prior release and the candidate. Check the failure
   state and a neighboring success case. Retain the seed and smallest
   reproducing sequence for stateful behavior.
4. Link the tests and results in the [PR checklist](../../CONTRIBUTING.md#pull-request-checklist).
   Record confirmed differences, approved deviations and missing evidence.
   Review additions and losses when inputs, harnesses or standards change.

### Run the public API check

Use the build directory containing both `workerlet` and `workerlet-core`.
For release checks, replace `vX.Y.Z` with the target tag.

```sh
node tools/check-public-api.mjs BUILD --output BUILD/public-api-contracts.json
node tools/check-public-api.mjs BUILD --release vX.Y.Z --output BUILD/public-api-release.json
```

[Testing validity](../../.github/workflows/testing-validity.yml) runs the
[driver](../../tools/check-public-api.mjs) on Linux, macOS and Windows.
It sends GET and body-bearing POST requests and checks both plain and
accessor-based `RequestInit` dictionaries. The report includes raw
observations, binary digests and totals by API family. Missing or unexpected
observations fail CI. Protocol, Binding VM and long-stream tests run separately.

### Add a rule or close a discrepancy

1. Give each [rule](../../tools/public-api-contracts.mjs) a stable ID,
   family, source, observation and independent expected result. For an
   approved departure from a standard, include `standardExpected`,
   the design decision and `impact`.
2. For a repair, record the released value, baseline tag and target release
   in `repair`. Verify the prior archive checksum and extracted binaries.
   Run the current probe against them and compare the new result with the
   [stored baseline](../../tools/public-api-baselines). Preserve the prior
   evidence when the probe changes.

   ```sh
   node tools/check-public-api.mjs OLD_BUILD \
     --capture-baseline vX.Y.Z --output new-baseline.json
   ```

3. While `open: true`, each path must reproduce the recorded behavior or
   the expected value. A third result fails. Set `open: false` in the same
   change once all paths pass. CI then rejects the old result. Removing a
   repair requires an inventory and evidence review.
4. Tags enforce repairs due by that release. Prereleases use the same
   major, minor and patch numbers. Report the inventory revision, results
   by family, approved deviations, missing tests and unavailable platforms.
   Count each rule once and mark zero denominators inapplicable.

| Metric | What counts | v0.7.0 Linux check |
| --- | --- | ---: |
| Standards alignment | Matches the standard on every required path | 42/42 |
| Design fidelity | Matches the documented design, including workerlet extensions | 46/46 |
| Regression protection | Due repairs with a recorded failure and a closed passing assertion | 36/36 |

These figures cover a local Linux build with `--release v0.7.0`.
`COMPAT-01` checks that the default Web worker omits the opt-in Node.js
and FetchEvent globals. A deliberate deviation can meet the design while
differing from the standard. See the [original qualification record](https://github.com/rowanellis-113/workerlet/blob/1c5137df7edb10b3c1fefe83d2ea3325a6e090e4/docs/reference/web-conformance.md#qualifying-public-api-changes)
for the first 14 repair receipts and archive digest.

### v0.7.1 public contract cutover (`capsid` -> `workerlet`)

Per [AGENTS.md](../../AGENTS.md) #1 and #11, `v0.7.1` renames all active public
contracts outright without legacy shims or fallback aliases:

- **Affected contracts**: Public C/C++ SDK (`include/workerlet/*`, `workerlet_*`
  ABI v8, `namespace workerlet`), CMake package (`find_package(workerlet 0.7.1
  EXACT CONFIG REQUIRED)` exporting `workerlet::runtime`), executable trio
  (`workerlet`, `workerlet-core`, `workerlet-compile`), app/host/binding configs
  (`workerlet.json`, `workerlet/app-v3`, `workerlet/host-v2`,
  `workerlet/binding-v1`), default path route (`/@workerlet/<app>`), JS built-in
  module namespace (`workerlet:*`), `navigator.userAgent` (`"capsid-runtime"` ->
  `"workerlet-runtime"`), Prometheus metrics (`workerlet_*`), and authenticated
  local bytecode sidecar magic (`WLBCAC02`, `memfd_create("workerlet-source")`).
- **Permanent assertions**: `cmake/test-workerlet-product-names.cmake`
  (case-sensitive lowercase `workerlet` + legacy name ban),
  `tests/package_consumer/` + `tests/test_package_consumer_controls.cmake`,
  `tools/check-public-api.mjs --release v0.7.1` (preserving all historical
  `repair` probe hashes; local WSL2 Linux x86-64 candidate verified `42/42` Web
  standard, `46/46` design fidelity, and `36/36` regression protection against
  prior published `v0.6.1`), `tests/test_host_local_bytecode_cache.cc`,
  `tests/test_local_bytecode_cache_e2e.mjs`, and `tests/audit-current-docs.mjs`.
- **Preserved historical evidence**: Pre-`v0.7.1` release notes,
  `docs/evidence/**`, `docs/history/**`, `tools/public-api-baselines/*.json`,
  SHA-256-locked `workerd` reference fixtures, and sealed `<= v0.7.0`
  `perf-archives` (`schema 1..4`) remain untouched per [AGENTS.md](../../AGENTS.md) #9.
- **Pending release evidence**: Hosted CI platform verification (`linux-gnu`,
  `linux-musl`, `darwin-arm64`, `darwin-x86_64`, `windows-x86_64`, Linux ARM64
  release/image workflows) is pending branch push and release tagging.

### v0.7.2 public contract expansion (3-platform `--mode managed` & schema triad)

Per [AGENTS.md](../../AGENTS.md) #1 and #11, `v0.7.2` expands the managed
Host control plane across Linux, macOS, and Windows and cuts Host/App/Binding
JSON schemas cleanly to a single portable triad without legacy compatibility
shims:

- **Affected contracts**:
  - Single-version clean-cut schema triad (`workerlet/host-v3`,
    `workerlet/app-v4`, `workerlet/binding-v2`), retiring `host-v2`, `app-v2`,
    `app-v3`, and `binding-v1` at `/apiVersion` with actionable diagnostics;
    Host JSON applications run unconditionally on Native Module Worker
    (`CTX-01` upgraded to 3-arg `fetch(request, env, ctx)`), while the frozen
    C Embedding SDK (`WORKERLET_ABI_VERSION = 8`) keeps `kCapModuleWorker`
    capability-gated.
  - Portable `host.json` isolation guarantees (`platform-strict`,
    `fs-isolation`, `syscall-filter`, `process-containment`) routed through
    `platform_strict_base_features(inspector_enabled)`, canonical OS mechanism
    tokens (`rlimits`, `no_new_privs`, `seccomp`, `landlock`, `cgroup_v2`,
    `user_namespace`, `mount_namespace`, `ipc_namespace`, `uts_namespace`,
    `seatbelt`, `job_object`, `restricted_token`, `mitigations`), OS-scoped
    `isolation.{linux,macos,windows}` blocks (with platform-independent POSIX
    canonical validation for `isolation.linux.cgroupRoot` and active-OS-only
    `host_policy_identity()` hashing), and removal of fake `pid_namespace` and
    C-SDK-only `network_namespace` from `host.json`.
  - Optional `--data-dir <root>` topology derivation for `--mode managed`
    (explicit per-field `host.json` overrides, opt-in-only `paths.bindings`,
    and bare `trustedBytecodeKeys` filenames anchored strictly inside
    `<data-dir>/keys/`), plus path-free `host.json` support in `LocalDevHost`.
  - `workerlet --mode managed` availability on macOS and Windows (in addition
    to Linux), `--ready-fd` / `--stop-fd`, Windows Admin `AF_UNIX`
    `SIO_AF_UNIX_GETPEERPID` Peer-SID authentication with owner-only allowlist
    NTFS DACL and `IO_REPARSE_TAG_AF_UNIX` stale-socket protection, and
    colon-free on-disk `generations/sha256-<64-hex>` storage.
- **Authoritative references**: [platform-support.md](platform-support.md),
  [host-configuration.md](host-configuration.md), and
  [build-on-windows.md](../guides/build-on-windows.md).
- **Permanent assertions**: `host_config` (`tests/test_host_config.cc`),
  `host_config_model` (`tests/test_host_config_model.cc`),
  `host_managed_fs` (`tests/test_host_managed_fs.cc`),
  `host_managed_cross_platform` (`tests/test_host_managed_cross_platform.mjs`),
  and `tools/check-public-api.mjs` (`CTX-01`) registered on Linux, macOS, and
  Windows in `cmake/build_tests.cmake` and gated in
  `.github/workflows/testing-validity.yml`.

## 3. Capability Tracking Matrix

Require both the selected tests and process integration checks before
claiming coverage. The matrix describes the pinned suites. Consult the
[release status](release-status.md) for evidence on a particular build.

| Capability group | Spec/conformance evidence | Process evidence | Status |
| --- | --- | --- | --- |
| Global surface and txiki isolation | versioned profile manifest | `worker_global_surface`, module denial, `worker_p1_platform_contract` | Selected surface and isolation pass |
| Event and rejection reporting | 3 EventTarget files, 4 AbortSignal files, `reportError`, `PromiseRejectionEvent` constructor, `promise-rejection-events.js` (36/36) | `worker_p1_platform_contract`, `v060_stage_w2_contracts`, and `worker_wpt_*` | All selected EventTarget, AbortSignal, `PromiseRejectionEvent`, and `promise-rejection-events.js` WPT files pass (`WORKERLET-D012` closed); document-scoped HTML lifecycle remains under `WORKERLET-D005` |
| Timer, microtask, and Scheduler | 2 timer files, 1 `queueMicrotask` file, 1 `Scheduler` file | `worker_p1_platform_contract`, `v060_stage_w1_contracts`, `v060_stage_w2_contracts` | Pass (`scheduler.wait` and request-scoped timers verified) |
| Encoding | 39 pinned files, including Web IDL, stream, legacy multibyte corpus | `worker_p1_platform_contract` | Selected corpus passes; WORKERLET-D006 closed |
| URL / URLPattern | 20 URL / URLSearchParams / URLPattern files | `worker_p1_platform_contract`, `v060_stage_w3_contracts` | 20/20 files pass, including URL constructor/origin vectors, WHATWG `application/x-www-form-urlencoded` byte parsing, and Web IDL `record<USVString, USVString>` semantics |
| Streams / MessageChannel | 17 Streams, 4 MessageChannel/Port files | `worker_p1_platform_contract`, `worker_wpt_*`, `worker_long_stream_memory_smoke`, `worker_long_stream_sse_smoke`, `v043_fetch_and_api_contracts` | 21/21 selected WPT files pass (`WORKERLET-D010` closed). The Linux x64 candidate stayed within the measured open-heap allowance (`0 B` excursion above 20k) across five 80,000-chunk SDK pipelines. Both local and managed Linux Hosts delivered 80,000 ordered SSE events with separate Host/Worker sampling and demonstrably stalled the producer under real loopback TCP backpressure. |
| Blob / File / FormData | 10 Blob/File files, 9 FormData files | `worker_p1_platform_contract`, `v043_fetch_and_api_contracts`, `v060_stage_w3_contracts` | 19/19 WPT files pass; `.bytes()`, `[Clamp] long long` `slice()`, `EndingType` validation, FormData multipart/url-encoded/LF-preserving serialization, and Blob snapshot isolation verified |
| Compression | compression-stream and pinned resources | `worker_p1_platform_contract` | gzip/deflate/deflate-raw pass; brotli is WORKERLET-D007 |
| Console | 4 Console namespace, label, and symbol WPT files | `worker_p1_platform_contract`, `v060_stage_w3_contracts` | 4/4 WPT files and `%s/%d/%i/%f/%o/%O` cycle-safe formatting pass; WORKERLET-D003 closed |
| Web Crypto | 11 getRandomValues, randomUUID, digest, AES-CBC/CTR/GCM, HMAC, ECDSA, Ed25519, and CryptoKey WPT files | `worker_p1_platform_contract` | 11/11 files and digest/cipher/sign/verify process behavior pass |
| Fetch | 17 Headers, Body, Request and Response files | Direct Fetch, HTTP/HTTPS, cancel, network policy, `headers_compatibility_actual_vms`, `headers_fastpath_boundaries_actual_vm`, `worker_p1_platform_contract`, `v043_fetch_and_api_contracts`, `v060_stage_w3_contracts` and `fetch_seeded_sequences` | 17/17 selected files pass. WORKERLET-D013 is closed. |
| Performance | 2 HR-Time (`basic`, `monotonic-clock`) and 14 User Timing Level 3 files | `worker_p1_platform_contract`, `v060_stage_w1_contracts`, `v060_stage_w2_contracts` | 16/16 selected HR-Time and request-local User Timing WPT files pass, with Unix Epoch `performance.timeOrigin` and bounded 256-entry per-request User Timing timelines. `WORKERLET-D004` remains open for host `CLOCK_REALTIME` NTP jump sensitivity. |
| WebAssembly subset | 12 compile/instantiate/validate, Memory/Table/Global and streaming files | `worker_wasm_minimal` and shared/exported resource regressions | 12/12 files pass; WORKERLET-D001/002/008 are accepted exclusions |
| ECMAScript ES2022–ES2025 core | 80 pinned Test262 files (160 strict/non-strict runs) and `docs/data/test262-differential-v060.json` | `test262_es2022_es2025_gate`, `test262_differential_contract_controls` | 160/160 runs pass with 160/160 parity against locked `workerd v1.20261010.1` |
| Host capability policy (non-conformance extension) | capability manifest, module contract, policy/audit/parser and fuzz | permissions, utility, env, system, storage, stdio, fs real worker contracts, per-module denial matrix and final binary audit | ABI v8 / policy v2 three-layer gates pass; the twelve `workerlet:` modules can be authorized item by item, with known deferred modules and operations staying `unavailable` |

The [WPT manifest](../../tests/wpt/manifest.json) lists one expected
failure, shared WebAssembly memory growth (`WORKERLET-D008`). Keep upstream
assertions unchanged.

### Differences from the pinned workerd build

| Area | workerlet behavior | Application impact |
| --- | --- | --- |
| MessagePort | A disabled FIFO queue starts on `start()` or `onmessage` assignment. Delivery uses tasks. | Call `start()` when registering listeners with `addEventListener()`. The pinned workerd build delivers via Promise microtasks. |
| Headers | Iteration is live, sorted and combined. Names must be valid HTTP tokens and values obey ByteString conversion. | Mutating during iteration can affect later entries. Invalid names and values can throw. |
| WebSocket | The Host owns framing and checks fragmented UTF-8. Invalid text closes with 1007. | Use [WebSocket semantics](protocol/websocket-semantics.md) for client states and close codes. |

The [comparison profile](../../tests/wpt/workerd-default-profile-v2.json)
preserves five historical differences covering rejection events, MessagePort
and Headers. It pins the binaries, compatibility settings, WPT inputs and
original digests. The ordinary suite checks standard behavior independently.

The [Headers fixtures](../../tests/fixtures/workerd-headers.mjs) retain 99
cases. The [contract check](../../tools/headers-contract.mjs) distinguishes
32 expected differences from 67 matches. Separate boundary tests cover
ASCII names and values, empty names and ByteString rejection.

### Fetch behavior

The [original Fetch review](../history/v0.4.3/execution-plan.md) covers
the first 33 rules. The [independent verification](../history/v0.4.3/execution-plan.md#12-r6-sign-off-review)
records the release evidence for those changes.

| Contract | Behavior |
| --- | --- |
| `REQ-09–12` | Explicit stream uploads reject `keepalive: true`. A copy inheriting an unread stream in `cors` mode accepts it. Streams with null source reject `no-cors`. String and Blob sources survive reads of `.body` and copies. |
| `REQ-13` | Each clone keeps its source metadata in a private WeakMap entry. Subclass getters cannot affect unrelated requests. |
| `REQ-14–19` | Copying transfers a body through an identity TransformStream. The source locks immediately without calling a subclass's `getReader()`. EOF, error or completed cancellation releases it. All wrappers see the disturbed stream. |
| `BODY-05` | An absent multipart body rejects `formData()` with `TypeError` and keeps `bodyUsed === false`. |

workerlet serializes empty FormData with a closing multipart delimiter so it
round-trips through `new Response(new FormData()).formData()`. The upstream
empty-body text tests expect zero bytes. See the [multipart decision and
54 unselected files](../history/v0.4.3/execution-plan.md#13-unselected-fetch-wpt-classification-empty-formdata-disposition-and-local-ga-evidence)
for the RFC references, Node.js comparison and 25 standalone runs.

### Porting from workerd `v1.20261010.1`

- **Clone before reading.** A disturbed body throws `TypeError` on
  `clone()`, including after EOF or lock release (`BODY-03`). The pinned
  workerd build returned an empty clone for an unlocked, used response.
- **Choose the request mode.** `no-cors` restricts methods to GET, HEAD
  and POST and drops headers outside the safelist (`HDR-01`). Use `cors`
  or `same-origin` for custom headers.
- **Construct redirects with custom headers.** Headers on `Response.error()`,
  `Response.redirect()` and their clones are immutable (`RES-03`, `RES-04`).

### Transport and Binding limits

workerlet preserves URLs and the `cache`, `keepalive`, `referrerPolicy`,
`integrity` and `duplex` fields. `only-if-cached` requires `same-origin`.
Outbound Fetch has no HTTP cache store or response-body SRI enforcement.

Binding RPC transfers the method, URL, headers, body and referrer.
The [Binding VM test](../../tests/test_v043_fetch_contracts.mjs) checks
the projection, read-only response status and app behavior with zero and
one Binding.
