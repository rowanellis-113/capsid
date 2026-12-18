# Standards and Conformance

> Reviewed against `v0.6.1` (`0.6.1`, building on
> `v0.5.2`, `v0.5.1`, `v0.5.0`, `v0.4.3`, `v0.4.2`, `v0.4.1`, `v0.4.0`, `v0.2.2`, and `0.3.x`). Required compatibility acceptance is **not**
> full WPT or ECMA-429 conformance. See [current status](release-status.md).


Target profile: `CAPSID-MIN-2025-subset-v1`. This document combines the standard source lock, conformance deviations, and capability tracking matrix; the machine-readable WPT selection is [`tests/wpt/manifest.json`](../../tests/wpt/manifest.json). Maintained execution instructions are in the [testing guide](../guides/run-tests.md).

## 1. Standard Source Lock

### Specification Baseline

- Standards body: ECMA TC55 (WinterTC), Web-interoperable Runtimes Community Group;
- Standard: ECMA-429 *Minimum common web API*, first edition, December 2025;
- Capsid profile: `CAPSID-MIN-2025-subset-v1` (a versioned, testable subset of
  ECMA-429; full conformance is not claimed outside the profile);
- published document:
  `https://ecma-international.org/wp-content/uploads/ECMA-429_1st_edition_december_2025.pdf`;
- PDF SHA-256:
  `9f8abe3fa86517675cb8388b8b2b3a4024bb6d5d9e3467b89ae4013d20ae30b5`;
- editorial source referenced when locking: `WinterTC55/proposal-minimum-common-api` commit `fe94bc2b0e349d7aae635c27c653b5165039ab66`.

The online editor draft is for reference only and cannot silently replace the published version. Living standards referenced by ECMA-429 are made reproducible through a pinned WPT revision; moving the WPT commit is itself a conformance update requiring review.

### WinterTC Alignment

Capsid follows the WinterTC runtime model: applications export a Web-standard
`fetch(request)` (`capsid/app-v2`) or `fetch(request, env, ctx)` (`capsid/app-v3`)
handler and receive `Request`/`Response`, `EventSource`, Web Streams, `URL` and
`URLPattern`, Text Encoding, Web Crypto, timers and microtasks, `AbortController`,
`MessageChannel`/`MessagePort`, frozen `navigator` (`navigator.userAgent === "capsid-runtime"`),
and WebAssembly through the profile listed above.
The profile is enforced by the restricted build and is evidenced by the pinned
WPT batch plus process-level contract tests. Anything outside the profile (for
example a Node-style server API) is an intentional product boundary, not a hidden
conformance gap; see the capability tracking matrix below.

### WPT Lock

- Repo: `https://github.com/web-platform-tests/wpt.git`;
- commit: `1985b47aa8972a970f005957f2bfa036da1787c6`;
- exact path: `tests/wpt/manifest.json`;
- branch names cannot be build or CI inputs;
- test files and transitive resources must come from the same commit;
- WPT checkout is only a test input and is not linked into the runtime.

The current profile executes the 175 paths in `executedProfile` in the manifest. Each file runs in an independent worker/realm after being combined with the project adapter. CMake rejects checkouts whose `HEAD` does not equal the pinned commit. Build and CTest source-integrity gates also compare the actual selected files and their declared transitive inputs byte-for-byte against that commit, including the official test harness used by adapter controls. A matching `HEAD` alone is insufficient.

HTML inputs extract only the original inline script; assertions are not modified. Each bundle uses the fixed WPT URL as the logical source name to make error location easier.

The document-scoped harness in `promise-rejection-events.html` is not suitable for the current one-file-per-worker-realm model, so the manifest lists it as `notExecuted`. The worker support source runs with two declared supplemental callback-count assertions: each affected delayed-handling case must observe exactly one matching `rejectionhandled` callback. All upstream statements and reason assertions remain unchanged. The manifest records this augmentation, and byte-restoration controls verify its scope. It is an augmented upstream run, not an unmodified standards-conformance result; in `v0.4.2`, all 36/36 tests in the worker support source (including both delayed-handling `reason` assertions and all nested-task cases) pass with zero timeouts while the document-scoped HTML harness remains unexecuted under `CAPSID-D005`.

### Test262 Lock (ES2022–ES2025)

- Repo: `https://github.com/tc39/test262.git`;
- commit: `5ef1e5723be95296f36afb0386676fed0205869c`;
- manifest: [`tests/test262/manifest.json`](../../tests/test262/manifest.json);
- differential ledger against locked `workerd v1.20261010.1` (`2026-08-20`, flags `[]`): [`docs/data/test262-differential-v060.json`](../../docs/data/test262-differential-v060.json).

The pinned `tests/test262/` corpus vendors 80 unmodified upstream Test262 files and 9 required upstream harness files across ten ES2022–ES2025 feature families (`Object.hasOwn` / `Error` `cause` / `at`, `change-array-by-copy` / `findLast`, `Object.groupBy` / `Map.groupBy` / `isWellFormed` / `toWellFormed`, `Promise.withResolvers` / `Promise.try` / `Array.fromAsync`, `ArrayBuffer` transfer and resize, `Set` methods, `Iterator` helpers, `RegExp.escape` / `Error.isError`, `Float16Array` / `Math.f16round` / `DataView` Float16 / `Uint8Array` Base64 & Hex, and Explicit Resource Management `DisposableStack` / `AsyncDisposableStack` / `SuppressedError` / `using` / `await using`). Cross-realm `$262.createRealm` tests and `SharedArrayBuffer` / `Atomics` (`CAPSID-D008`) are excluded for single-realm headless Workers.

[`tools/run-test262-gate.mjs`](../../tools/run-test262-gate.mjs) verifies every `LICENSE`, `harness/*.js`, and `test/**/*.js` SHA-256 digest before executing all 160 strict and non-strict mode runs inside dedicated per-run `capsid-host` + `capsid-worker` realms (`test262_es2022_es2025_gate`, plus real-worker negative controls in `test262_differential_contract_controls`). Both `capsid-worker` (`quickjs-turbo`) and locked `workerd v1.20261010.1` pass **160/160** runs with **160/160** parity and zero divergences.

### Evidence Layers

1. `worker_p1_platform_contract`: the project's own process-level regression, not marked as WPT;
2. adapted WPT: preserves upstream assertions and metadata; the adapter only provides harness, pinned resources, and result transport;
3. host integration: covers IPC, lifecycle, network, resource limits, and the C ABI.

Passing the first layer cannot imply passing the second. The capability matrix records them separately.

The adapter supports the sync/async/promise test primitives required by the current selection. Any unsupported harness capability must fail the batch, not silently skip. Test-only `location.href`, the pinned resource map, and rejection triggers exist only in the test realm and do not enter the product surface.

Reviewed mechanical adaptations include:

- classic-script resources are concatenated in fixed order before ESM bundling;
- helper tails that would create duplicate declarations after concatenation are removed;
- the rest parameter `arguments`, illegal in strict ESM, is renamed to `importArguments`;
- under CAPSID-D009, a problematic QuickJS Proxy constructor probe is replaced with an equivalent `Reflect.construct` probe.

Expected failures must specify path, subtest, registered deviation, error class,
and the exact first diagnostic line. Only an assertion during the test phase can
use a waiver; timeout, cleanup failure, an unrelated exception, an unexpected
pass, or a changed diagnostic fails the result. Reports retain the complete
diagnostic and status of accepted failures. Native report validation checks the
top-level success fields and empty failure arrays, rejects duplicate keys and
invalid JSON scalars, and requires a positive subtest count.

The adapter's numeric, array and exception assertions have independent controls
against the locked upstream `resources/testharness.js`. These controls detect
NaN comparisons, sparse-array differences, error subclass mismatches and nested
assertion failures that previously could report success. This comparison covers
the exercised helper contracts, not every upstream harness capability.

### Selection and Exclusion

- Only APIs that belong to ECMA-429 and are included in this profile are in scope;
- if an in-profile test does not run, it must reference a deviation or an open gap ID;
- harness incompatibility is work to fix, not a semantic expected failure;
- out-of-profile APIs such as Window, Document, ServiceWorker, and WASI do not need a deviation ID;
- tentative tests are not selected by default unless there is a clear, stable profile need;
- tests must not be edited to accommodate current txiki.js behavior;
- network tests must use deterministic local fixtures; the public internet is not a conformance dependency.

### Update Process

Updates must record old/new commits, review all selected file changes, run the full contract/WPT/integration matrix, confirm vendor clean, and sync the capability matrix and deviation table. CI must reject WPT checkouts inconsistent with the manifest commit.

## 2. Conformance Deviations

The `v0.4.2` release uses Web standards for the default Capsid profile.
Its [delivered standards record](../design/runtime/web-api-standards.md) closes
`CAPSID-D010`, `CAPSID-D012`, `CAPSID-D013`, and the worker-scope rejection-reporting
cases under `CAPSID-D005`. The table below records the current status alongside
historical `v0.4.1` comparison evidence.

This table distinguishes actively accepted profile exclusions from implementation gaps that have already been closed. Open implementation bugs cannot be treated as supported deviations and also block the conformance claim for the corresponding capability.

| ID | Capability | Classification | Current behavior | Impact | Exit criteria |
| --- | --- | --- | --- | --- | --- |
| CAPSID-D001 | `WebAssembly.Tag`, `WebAssembly.Exception`, `WebAssembly.JSTag` | Accepted profile exclusion | The pinned WAMR/txiki combination does not expose exception-handling JS interfaces. | Wasm depending on the exception-handling proposal is unsupported; full ECMA-429 Wasm conformance must not be claimed. | Adopt an engine/configuration with the required semantics and pass pinned Wasm JS API tests. |
| CAPSID-D002 | WebAssembly fixed-width SIMD | Accepted profile exclusion | `WAMR_BUILD_SIMD=0`; the process contract confirms SIMD modules are rejected by `WebAssembly.validate()`. | SIMD modules fail validation or compilation. | Enable SIMD without uncontrolled dependency downloads, pass pinned tests, and publish a new profile version. |
| CAPSID-D003 | Console Standard | Closed implementation gap | Method names, representative operations, and `console-is-a-namespace.any.js` pass. | No known gap in the selected batch. | Closed 2026-07-25; reopen if extended tests expose a semantic gap. |
| CAPSID-D004 | `Performance` interface | Open verification gap | A bounded diagnostic captured a failing HR-Time run with Date minus performance elapsed time of 1972.974 ms and an independently sampled realtime/monotonic offset jump of 1973.158 ms inside that same process window (difference about 0.18 ms). Six earlier windows without such jumps passed. | This establishes an environment clock cause for that captured failure, not every historical failure or stable behavior on all targets. The original upstream assertion and failures remain intact. | Run in a clock-stable environment and retain timestamped evidence; do not increase tolerance or retry a failed CTest into a passing result. |
| CAPSID-D005 | Error and rejection reporting | Open upstream lifecycle gap | `v0.4.2` aligns `PromiseRejectionEvent` public construction, `cancelable: true` on `unhandledrejection`, `reason` delivery on `rejectionhandled`, and HTML macrotask `MessagePort` delivery so all 36/36 tests in the selected `promise-rejection-events.js` support source and the `PromiseRejectionEvent` constructor WPT pass with zero timeouts. The document-scoped HTML lifecycle harness remains unexecuted in this non-DOM runtime. | Non-document rejection lifecycle tests pass; document-scoped HTML lifecycle coverage remains out of scope for a headless worker runtime. | Execute or explicitly bound any document-scoped HTML lifecycle assertions while retaining upstream sources and differential controls. |
| CAPSID-D006 | TextDecoder legacy multibyte encoding | Closed implementation gap | GBK, GB18030, Big5, EUC-JP, EUC-KR, ISO-2022-JP, and Shift_JIS are implemented by project standard state machines and compact indexes; the selected decode/stream/EOF/fatal corpus passes. | No known gap in the selected Encoding batch. | Closed 2026-07-25; reopen if an extended corpus exposes a gap. |
| CAPSID-D007 | Compression Streams brotli | Accepted profile exclusion | Only gzip, deflate, and deflate-raw are supported; `brotli` is rejected. | Applications depending on Compression Streams brotli are unsupported. | Implement brotli without adding ambient capability, pass pinned tests, and revise the profile. |
| CAPSID-D008 | WebAssembly shared memory/threads | Accepted profile exclusion | `WAMR_BUILD_SHARED_MEMORY=0`; shared Memory lacks compliant grow semantics, and the corresponding precise WPT is an expected failure. | Wasm thread/shared linear memory applications are unsupported; non-shared behavior passes the selected corpus. | Enable WAMR shared memory and host primitives, remove the expected failure, and pass pinned tests. |
| CAPSID-D009 | QuickJS Proxy constructor probe | Provisional engine deviation | QuickJS rejects the standard Proxy-based `IsConstructor` probe even when the target is constructible; the Encoding IDL harness uses an equivalent `Reflect.construct` and continues checking all interface constructors. | User code relying on that Proxy constructibility pattern observes non-standard behavior. | Fix/upgrade QuickJS, restore the original probe, and pass the pinned IDL harness. |
| CAPSID-D010 | MessagePort queue starts before `start()` | Closed implementation gap | `v0.4.2` aligns `MessagePort` with the HTML Standard: each port's FIFO macrotask message queue starts disabled and is enabled by `start()` or assigning `onmessage`; `MessageEvent.source` is `null`, port state is private, and `postMessage` performs atomic structured-clone/transfer checks before neutering. The pinned initial-disabled WPT and `promise-rejection-events.js` nested-task tests pass without waivers. The locked `workerd` v1.20261010.1 reference still delivers before `start()` via Promise microtasks; historical comparison records are preserved. | Applications migrating from `workerd` that rely on implicit `addEventListener('message', ...)` delivery without calling `port.start()` must call `port.start()` or assign `port.onmessage`. | Closed in v0.4.2; reopen if MessagePort WPT or transfer invariants regress. |
| CAPSID-D011 | GB18030 four-byte range mapping | Closed implementation gap | The former four-byte fallback depended on platform conversion tables: Linux mapped 18 WHATWG pointers to private-use characters, while native Windows and the locked workerd returned the standard code points. Decoding now uses all 207 manifest-pinned WHATWG ranges, the U+E7C7 exception, and a content-locked 23,940-entry WHATWG two-byte index. A fresh Managed Worker also uses this index: the former platform converter reported host encoding is unavailable there. All 18 expected-failure entries are removed without changing upstream assertions. | The selected 275-case upstream GB18030 batch and exact workerd observations cover these mappings; full standards conformance is not implied. | Keep the pinned range-generation audit, streaming/error/reset cases, and exact four-byte/two-byte pointer comparisons across Linux and Windows. |
| CAPSID-D012 | Default workerd event behavior | Closed implementation gap | `v0.4.2` aligns `EventTarget`, `Event`, `CustomEvent`, `PromiseRejectionEvent`, and HTML event-handler attributes with the DOM/HTML standards: `capture` and `passive` options are accepted, object `handleEvent` is resolved at dispatch, listener exceptions are reported via `reportError` without aborting sibling listeners, `currentTarget` resets to `null` and stop flags clear after dispatch, `timeStamp` uses high-resolution timing, `isTrusted` is an own non-configurable `[LegacyUnforgeable]` getter, `CustomEvent.detail` defaults to `null`, arbitrary `self['on' + type]` reflection is removed, `unhandledrejection` is `cancelable: true`, and `rejectionhandled` carries `reason`. The `EventTarget-constructible.any.js` waiver has been removed and all pinned Event/Rejection WPT files pass. | Applications migrating from `workerd` that relied on synchronous exception throw-out from `dispatchEvent()`, post-dispatch `currentTarget`, or arbitrary `on<custom>` properties must follow standard DOM/HTML behavior. | Closed in v0.4.2; retain historical locked `workerd` v1.20261010.1 comparison artifacts. |
| CAPSID-D013 | Headers default-workerd behavior | Closed implementation gap | `v0.4.2` aligns `Headers`, `URLSearchParams`, `Request`, `Response`, and `Response.json` with the Fetch, URL, and Web IDL standards: `Headers` iteration (`entries`/`keys`/`values`/`forEach`) observes live mutations in sorted/combined order, enforces Web IDL `ByteString` validation (`U+0080..U+00FF` allowed in values, `> U+00FF` throws `TypeError`, header names reject empty strings and `>= 0x80`), honors custom `[Symbol.iterator]` consistently across `Headers`/`Request`/`Response`, uses `Reflect.ownKeys` + `Reflect.getOwnPropertyDescriptor` for `record<>` initialization, snapshots mutable `HeadersInit` during conversion while deferring HTTP field-name validation to header fill, converts all 15 `RequestInit` dictionary members (including `duplex` and `priority`) in lexicographical Web IDL order, converts `ResponseInit.status` as `unsigned short` (`ToUint16`) and `statusText` as `ByteString`, aligns `Response.json` argument-conversion/serialization/initialization stage order, and defaults `Request.referrer` to `"about:client"` with validation and Binding RPC propagation. Both pinned Fetch `Headers` WPT files (`headers-basic` and `headers-errors`) pass without waivers, and the 99-case `Headers` contract gate explicitly tracks all 32 standard-vs-locked-workerd differences while keeping raw workerd archives intact. | Applications migrating from `workerd` that passed non-ByteString (`> U+00FF`) header values or relied on snapshot `Headers` iteration now observe standard Fetch behavior. | Closed in v0.4.2; preserve raw locked `workerd` v1.20261010.1 fixture archives and contract controls. |

For historical context on `CAPSID-D010`, the [WHATWG MessagePort definition](https://html.spec.whatwg.org/multipage/web-messaging.html#message-ports)
requires an initially disabled port message queue. The earlier `0.3.x`/`v0.4.1`
workerd compatibility profile retained Promise-microtask delivery and did not
accept `capture: true` in listener registration (see the
[listener audit](../history/v0.3.0/takeover-review.md#section-22)). In `v0.4.2`,
both `CAPSID-D010` and `CAPSID-D012` are closed: `MessagePort` uses an initially
disabled HTML macrotask FIFO queue, `EventTarget` accepts `capture`/`passive`
options, and the pinned upstream WPT files pass without waivers.

### Deployment Resource Policy

The following limits reject some spec-valid workloads, so deployers must publish them, but they are not new JavaScript APIs:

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
- `max_fetch_request_body_bytes` / `max_fetch_response_body_bytes` can limit aggregate egress Fetch bodies; default `0` means no additional total limit is imposed;
- strict sandbox, namespace, cgroup, CPU/memory/swap/PID/fd can cause startup or workload failure.

WASI, vendor-specific `ExecutionContext` globals or `passThroughOnException` (while `capsid/app-v3` provides per-request `env` and `ctx.waitUntil()`), txiki `tjs:*`, process, raw socket, HTTP server, FFI, SQLite, and Capsid's own read-only file module are product capability boundaries, not ECMA-429 conformance deviations.

#### Candidate qualification against v0.6.1

The Linux comparison used a local build of the v0.6.1 tag. These checks cover
Capsid deployment policy and Binding contracts outside the standards inventory.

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

### `v0.5.0`–`v0.6.1` Runtime and Module Worker (`capsid/app-v3`) Surfaces

| Surface | Status in `v0.6.1` | Manifest / Profile | Application impact |
| --- | --- | --- | --- |
| Global `EventSource` client | Delivered (`new EventSource(url, init)` and `EventSource.from(readableStream)` with `1 MiB` single-event hard cap, HTML per-event task ordering, and response-finality cleanup) | `capsid/app-v2` & `capsid/app-v3` | Outbound SSE consumption is available directly in request contexts; top-level outbound I/O remains forbidden. |
| Policy-isolated HTTP/1.1 + HTTP/2 client pool | Delivered (`LWS_WITH_HTTP2=ON`, Tier-1 32+8 `lws_vhost` pool, dual-key Authority + authorized IP pooling, RFC 9113 `SID 1` accounting) | `capsid/app-v2` & `capsid/app-v3` | Transparent HTTP/1.1 + HTTP/2 reuse and multiplexing under the existing `fetch()` egress and TLS policy boundaries. |
| Module Worker `env` (`fetch(request, env, ctx)`) | Delivered in `capsid/app-v3`: Generation-stable recursively frozen `env` exposing `permissions.env` values/secrets (without requiring `capsid:env`) and frozen Binding facades at `bindings.<id>.envName` or `<id>` (`undefined` in 1-arg `capsid/app-v2`) | `capsid/app-v3` | Portable 3-argument handlers read secrets, vars, and Bindings directly from `env`, while `capsid/app-v2` keeps 1-argument `fetch(request)`. |
| `ExecutionContext` / `ctx.waitUntil()` | Delivered in `capsid/app-v3`: per-request `ctx` with `ctx.waitUntil(promise)` (up to 64 promises per invocation, bounded by `request.tailTimeout` `0ms..30s`; `typeof globalThis.ExecutionContext === "undefined"`, `undefined` in `capsid/app-v2`) | `capsid/app-v3` | Bounded post-response background work runs cleanly after the HTTP response or alongside an upgraded `101` WebSocket without poisoning the worker. |
| `navigator.userAgent` | Delivered (`Object.freeze({ userAgent: "capsid-runtime" })`) | `capsid/app-v2` & `capsid/app-v3` | Standard runtime identification per WinterTC / ECMA-429. |

## Qualifying public API changes

Every PR that changes what an application can observe owns a contract decision and a permanent assertion. The author identifies the changed input, output, exception, event order or resource lifetime. The reviewer checks the expected outcome against the applicable standard or the published Capsid design and verifies the state after failure. For a workerd difference, record the application impact and the decision. A Capsid-only feature such as the handler signature belongs in the design inventory. Preserve a passing neighboring case when adding a rejection. [Contribution checklist](../../CONTRIBUTING.md#pull-request-checklist)

**Choose an assertion that can see the outcome.** Use an upstream WPT subtest where it expresses the rule. Use a real Worker for constructor, object and native/JS dispatch behavior, a real peer for WebSocket and SSE delivery, and in-flight plus post-cleanup measurements for a memory bound. For a stateful interaction, retain the seed and smallest sequence that produces a wrong observation. Link the assertion and the baseline and candidate receipts in the PR. When the upstream selection, harness or standard revision changes, review the added and lost subtests, recorded exceptions and environment requirements.

### Run the public API check

The executable [rule inventory](../../tools/public-api-contracts.mjs) contains a stable ID, API family, source, expected value and observation for each registered rule. [Testing validity](../../.github/workflows/testing-validity.yml) runs the same [driver](../../tools/check-public-api.mjs) on Linux, macOS and Windows with the Host and Worker from that build. It exercises GET and body-bearing POST on the local Host and both plain and accessor init dictionaries for Request. Each successful run writes raw path observations, binary digests and totals per family to `public-api-contracts.json` in the corresponding hosted evidence artifact. A missing observation or unexpected value fails the job. Protocol, Binding VM and long-stream evidence comes from their respective suites.

```sh
node tools/check-public-api.mjs BUILD --output BUILD/public-api-contracts.json
node tools/check-public-api.mjs BUILD --release vX.Y.Z --output BUILD/public-api-release.json
```

Replace `BUILD` with the directory containing both executables and `vX.Y.Z` with the target tag. Tag builds automatically use the tag's version. The release workflow already requires Testing validity on the release commit before packaging. A prerelease checks repairs due for its major, minor and patch version.

### Add a rule or close a discrepancy

1. For an application JS rule, add an observation and its independent expected result to the inventory. Cite a pinned standard clause where available. For a Capsid-specific rule, cite the design. For an approved departure, also supply `standardExpected`, the design decision and `impact`. Use the narrowest public observation that distinguishes the alternatives. Add tests for other affected runtimes or transports in their own suites.
2. For a verified difference, record the released value, baseline tag and target release in the rule's `repair` entry. Verify the original package checksum and that the executables match the package. Run the current probe against that release. The following command writes a proposed receipt to a new path. Compare it with any existing receipt before retaining it in [the baseline directory](../../tools/public-api-baselines). Preserve the old output in review evidence if a probe changes.

   ```sh
   node tools/check-public-api.mjs OLD_BUILD --capture-baseline vX.Y.Z --output new-baseline.json
   ```

3. During implementation, `open: true` admits only the exact recorded old outcome or the expected value on each exercised path. A third outcome fails immediately. Once all paths match, CI asks the author to set `open: false` in the same change. After closure the old behavior fails on ordinary PRs too. A tag fails on any open discrepancy due by that release. The driver checks the old observation and the identity of its probe for each repair. Removing a recorded repair requires an explicit inventory and evidence review.
4. At sign-off, publish the inventory revision and per-family numerators and denominators. **Standards alignment** counts rules that match the applicable standard on every required path. **Design fidelity** counts rules that match the documented design, including Capsid-specific rules. **Regression protection** counts due repairs with a recorded historical failure and a passing, closed candidate assertion. A deliberate deviation can satisfy the design while differing from the standard. List unmeasured rules, harness blocks and unavailable platforms alongside the results. A zero denominator is inapplicable. Deduplicate a rule observed by multiple platforms or suites when combining reports.

The initial executable inventory covers the application JS paths described above. The first 14 repair receipts came from the v0.4.2 Windows x64 package (archive SHA-256 `e6abd784e4ab3ba95d2cffaaac47adc5d94cbb5de4072a372f01b5f75c303e3c`). Use the capability matrix below to identify additional families and name their existing gates or missing evidence before making broader release claims.

## 3. Capability Tracking Matrix

A capability can only be marked complete when both its conformance test and process integration test pass.

| Capability group | Spec/conformance evidence | Process evidence | Status |
| --- | --- | --- | --- |
| Global surface and txiki isolation | versioned profile manifest | `worker_global_surface`, module denial, `worker_p1_platform_contract` | Selected surface and isolation pass |
| Event and rejection reporting | 3 EventTarget files, 4 AbortSignal files, `reportError`, `PromiseRejectionEvent` constructor, `promise-rejection-events.js` (36/36) | `worker_p1_platform_contract`, `v060_stage_w2_contracts`, and `worker_wpt_*` | All selected EventTarget, AbortSignal, `PromiseRejectionEvent`, and `promise-rejection-events.js` WPT files pass (`CAPSID-D012` closed); document-scoped HTML lifecycle remains under `CAPSID-D005` |
| Timer, microtask, and Scheduler | 2 timer files, 1 `queueMicrotask` file, 1 `Scheduler` file | `worker_p1_platform_contract`, `v060_stage_w1_contracts`, `v060_stage_w2_contracts` | Pass (`scheduler.wait` and request-scoped timers verified) |
| Encoding | 39 pinned files, including Web IDL, stream, legacy multibyte corpus | `worker_p1_platform_contract` | Selected corpus passes; CAPSID-D006 closed |
| URL / URLPattern | 20 URL / URLSearchParams / URLPattern files | `worker_p1_platform_contract`, `v060_stage_w3_contracts` | 20/20 files pass, including URL constructor/origin vectors, WHATWG `application/x-www-form-urlencoded` byte parsing, and Web IDL `record<USVString, USVString>` semantics |
| Streams / MessageChannel | 17 Streams, 4 MessageChannel/Port files | `worker_p1_platform_contract`, `worker_wpt_*`, `worker_long_stream_memory_smoke`, `worker_long_stream_sse_smoke`, `v043_fetch_and_api_contracts` | 21/21 selected WPT files pass (`CAPSID-D010` closed). The Linux x64 candidate stayed within the measured open-heap allowance (`0 B` excursion above 20k) across five 80,000-chunk SDK pipelines. Both local and managed Linux Hosts delivered 80,000 ordered SSE events with separate Host/Worker sampling and demonstrably stalled the producer under real loopback TCP backpressure. |
| Blob / File / FormData | 10 Blob/File files, 9 FormData files | `worker_p1_platform_contract`, `v043_fetch_and_api_contracts`, `v060_stage_w3_contracts` | 19/19 WPT files pass; `.bytes()`, `[Clamp] long long` `slice()`, `EndingType` validation, FormData multipart/url-encoded/LF-preserving serialization, and Blob snapshot isolation verified |
| Compression | compression-stream and pinned resources | `worker_p1_platform_contract` | gzip/deflate/deflate-raw pass; brotli is CAPSID-D007 |
| Console | 4 Console namespace, label, and symbol WPT files | `worker_p1_platform_contract`, `v060_stage_w3_contracts` | 4/4 WPT files and `%s/%d/%i/%f/%o/%O` cycle-safe formatting pass; CAPSID-D003 closed |
| Web Crypto | 11 getRandomValues, randomUUID, digest, AES-CBC/CTR/GCM, HMAC, ECDSA, Ed25519, and CryptoKey WPT files | `worker_p1_platform_contract` | 11/11 files and digest/cipher/sign/verify process behavior pass |
| Fetch | 17 selected Headers/Body/Request/Response files and the 45-rule public API inventory | direct fetch, cancel, HTTP/HTTPS, egress, netns, `headers_compatibility_actual_vms`, `headers_fastpath_boundaries_actual_vm`, `worker_p1_platform_contract`, `v043_fetch_and_api_contracts`, `v060_stage_w3_contracts`, `fetch_seeded_sequences` | 17/17 selected Fetch WPT files pass (`CAPSID-D013` closed). Candidate passes `--release v0.6.0` with 42/42 standards rules, 45/45 design rules, and 36/36 protected `v0.4.2`/`v0.5.0` repairs. |
| Performance | 2 HR-Time (`basic`, `monotonic-clock`) and 14 User Timing Level 3 files | `worker_p1_platform_contract`, `v060_stage_w1_contracts`, `v060_stage_w2_contracts` | 16/16 selected HR-Time and request-local User Timing WPT files pass, with Unix Epoch `performance.timeOrigin` and bounded 256-entry per-request User Timing timelines. `CAPSID-D004` remains open for host `CLOCK_REALTIME` NTP jump sensitivity. |
| WebAssembly subset | 12 compile/instantiate/validate, Memory/Table/Global and streaming files | `worker_wasm_minimal` and shared/exported resource regressions | 12/12 files pass; CAPSID-D001/002/008 are accepted exclusions |
| ECMAScript ES2022–ES2025 core | 80 pinned Test262 files (160 strict/non-strict runs) and `docs/data/test262-differential-v060.json` | `test262_es2022_es2025_gate`, `test262_differential_contract_controls` | 160/160 runs pass with 160/160 parity against locked `workerd v1.20261010.1` |
| Host capability policy (non-conformance extension) | capability manifest, module contract, policy/audit/parser and fuzz | permissions, utility, env, system, storage, stdio, fs real worker contracts, per-module denial matrix and final binary audit | ABI v8 / policy v2 three-layer gates pass; the twelve `capsid:` modules can be authorized item by item, with known deferred modules and operations staying `unavailable` |

Expected failures in [`tests/wpt/manifest.json`](../../tests/wpt/manifest.json) require an exact test name, AssertionError diagnostic, test phase, and deviation ID. Upstream assertions remain unchanged. In `v0.4.2`, the `CAPSID-D010` and `CAPSID-D012` waivers were removed and only the accepted `CAPSID-D008` (`WebAssembly` shared memory grow) expected failure remains.

### MessagePort scheduling and historical `workerd` baseline

In `v0.4.2`, Capsid's `MessagePort` implementation (`js/message-channel.js`)
follows the HTML Standard: each port starts with a disabled FIFO macrotask
message queue enabled by `start()` or assigning `onmessage`, `MessageEvent.source`
defaults to `null`, payloads are structured-cloned with atomic transfer validation
before neutering, and all 36/36 tests in the selected `promise-rejection-events.js`
support source (including the four previously timing-out nested-task cases) pass
with zero timeouts.

For migration reference, the pinned [workerd implementation](https://github.com/cloudflare/workerd/blob/8f311ae3e3cf3064983f56a6a1c8b7ee33d6b99f/src/workerd/api/messagechannel.c%2B%2B)
(which Capsid mirrored in `v0.3.x`–`v0.4.1`) delivers `MessagePort` callbacks
immediately via Promise microtasks without waiting for `start()`. That microtask
timing caused the four nested-task ten-second timeouts recorded in the historical
`v0.4.1` comparison profile below.

### Historical locked-`workerd` differential baseline (`v0.4.1`)

The frozen differential baseline from the `v0.3.x`–`v0.4.1` workerd-default profile is
[`workerd-default-profile-v2.json`](../../tests/wpt/workerd-default-profile-v2.json),
`CAPSID-WORKERD-v1.20261010.1-default-v2`. It binds platform-specific reference
binary digests, source commit, compatibility date/flags, WPT commit, and exact
original file digests for the five raw standard files that failed under the
locked `workerd` default behavior:

- rejection support source (including its four declared nested-task timeouts);
- `PromiseRejectionEvent` constructor;
- `MessagePort` initial-disabled;
- `Headers` basic;
- `Headers` errors.

In `v0.4.2`, Capsid's default runtime passes all five of those pinned files on
the unmodified upstream assertions (plus the declared `promise-rejection-events.js`
callback-count augmentation under `CAPSID-D005`). The frozen `workerd-default-profile-v2.json`
record and the older [v1 declaration](../../tests/wpt/workerd-default-profile.json)
are preserved untouched as historical differential evidence alongside
`node tools/workerd-wpt-profile-v2.mjs metadata` and `tools/workerd-wpt-acceptance.mjs audit`.

The current adapted batch executes 175 upstream files in separate realms. Passing
the pinned batch proves only those 175 files, not all of WPT or full ECMA-429
conformance.

## WebSocket scope

Capsid exposes `WebSocketPair`, `WebSocket`, and `CloseEvent` over **ABI v8 and
FetchRPC v4-only** (inbound 101 and User-origin outbound `ws`/`wss` via Host-owned
framing and DNS/egress enforcement). In `v0.4.2`, default WebSocket text/binary
framing, `Blob` send, strict cross-fragment UTF-8 validation (`1007` close), and
outbound client `close()` / `send()` / `bufferedAmount` transitions follow RFC 6455
and the WHATWG WebSockets Standard. See [current status](release-status.md),
the [WebSocket semantics dossier](protocol/websocket-semantics.md), and the
[v0.4.2 Web API standards record](../design/runtime/web-api-standards.md). This
addition does not constitute a WebSocket WPT certification.

### CAPSID-D013: `Headers` differential against the locked `workerd` archive

In `v0.3.x`–`v0.4.1`, public `Headers` mirrored locked `workerd v1.20261010.1`
snapshot iteration and non-ByteString handling. In `v0.4.2`, `CAPSID-D013` is
closed: public `Headers` conforms to Fetch live sorted/combined iteration, RFC 9110
non-empty ASCII token names, and Web IDL `ByteString` / `record<>` / `sequence<>`
conversion rules across both User and Binding runtimes.

The 99-case `Headers` diagnostic suite (`tests/fixtures/workerd-headers.mjs`,
198 User/Binding VM rows and 99 structured RPC calls) and the raw locked
`workerd` archive (`tests/fixtures/workerd-headers-report.json`) remain preserved
unchanged; `tools/headers-contract.mjs` (`headers_compatibility_actual_vms` and
`headers_contract_controls`) explicitly enumerates all 32 standard-vs-locked-workerd
differences while asserting exact parity on the remaining 67 cases. The separate
`headers_fastpath_boundaries_actual_vm` test verifies all 128 ASCII name/value
boundaries, empty-name rejection, and `ByteString` rejection (`> U+00FF`).

### `v0.4.3` Fetch Standard Alignment, `workerd` Differences, and Boundaries

`v0.4.3`, `v0.5.0`, `v0.5.1`, `v0.5.2`, `v0.6.0`, and `v0.6.1` pass `--release v0.4.3` across the full 33-rule
inventory with **32/32** standards matches, **33/33** design matches, and **24/24** protected
v0.4.2 repairs. Explicit `ReadableStream`
`init.body` uploads reject `keepalive: true` (`REQ-09`), while a copy inheriting an unread
stream body in `cors` mode accepts `{ keepalive: true }` and delivers the bytes (`REQ-11`).
Null-source stream uploads reject `mode: "no-cors"` (`REQ-10`), while fixed string and `Blob`
bodies retain their non-null source across `.body` materialization and copies (`REQ-12`).
Internal clone body-source metadata is scoped strictly to each private clone init object via
`WeakMap` so unrelated requests created inside subclass getters remain unaffected (`REQ-13`).
Copying a request transfers body ownership through an identity `TransformStream` proxy via
intrinsic `pipeThrough` after materializing any lazy inline body onto the source (`REQ-14`–`REQ-19`):
the source stream is acquired internally without calling subclass `getReader()`, synchronously
locked and marked disturbed across all wrappers of that stream, holds its source lock while an
asynchronous cancellation cleanup Promise is pending, and releases the reader once EOF, error,
or cancellation (fulfilled or rejected) finalizes. Inline bodies first accessed after transfer
cannot be read twice. Each rule runs under GET and body-bearing POST. Request rules exercise
plain and accessor init dictionaries.
[R6 independent verification and remaining release evidence](../history/v0.4.3/execution-plan.md#12-r6-sign-off-review)

An absent body declared as multipart now rejects `formData()` with `TypeError` and retains
`bodyUsed === false` (BODY-05). The separate pinned WPT subtests for consuming an empty
`FormData` body as text expect zero bytes, whereas RFC 7578 §4.1 / RFC 2046 §5.1.1 and
independent Node.js v24.18.0 (`undici`) serialization emit a non-empty closing multipart
boundary delimiter (`--<boundary>--` / `--<boundary>--\r\n`). Capsid retains closing-delimiter
serialization so `new Response(new FormData()).formData()` round-trips as an empty `FormData`,
and classifies all 54 unselected `fetch/api/{request,response,headers}` WPT files (25 executed
standalone on R6, 29 server/DOM/helper-dependent) in
[Section 13 of the execution plan](../history/v0.4.3/execution-plan.md#13-unselected-fetch-wpt-classification-empty-formdata-disposition-and-local-ga-evidence).

**Differences from locked `workerd` (`v1.20261010.1`) and application impact:**

- **Disturbed-body `clone()` (`BODY-03`)**: Per WHATWG Fetch, once any chunk has been read from
  a `Response` or `Request` body (including after `reader.releaseLock()` or EOF drain),
  `clone()` throws `TypeError`. Locked `workerd` permitted cloning a disturbed, unlocked
  `Response` and returned an empty clone (`ordinary-clone-used-unlocked`,
  `ordinary-clone-eof-unlocked` in `tools/workerd-ordinary-fetch-contract.mjs`). Applications
  migrating from `workerd` must clone before reading the body.
- **`request-no-cors` header guard (`HDR-01`)**: Per WHATWG Fetch, a `Request` constructed with
  `mode: "no-cors"` restricts methods to `GET`/`HEAD`/`POST` and silently drops non-safelisted
  headers at construction and mutation. Applications needing custom headers must use `cors` or
  `same-origin` mode.
- **Immutable `Response.error()` and `Response.redirect()` headers (`RES-03`, `RES-04`)**:
  Mutating `.headers` on `Response.error()`, `Response.redirect()`, or their clones throws
  `TypeError`. Applications needing additional headers on redirects should construct
  `new Response(null, { status: 302, headers: { location: ... } })`.

**Documented transport and Binding transfer boundaries:**

- **Cache storage & subresource integrity (SRI) transport**: `v0.4.3` preserves exact URLs for
  all `Request.cache` modes, enforces `only-if-cached` + `same-origin` construction/fetch
  validation, and stores/reads back `cache`, `keepalive`, `referrerPolicy`, `integrity`, and
  `duplex` (`"half"`) on `Request`. Outbound egress transport does not implement an HTTP cache
  store or response-body SRI digest enforcement; those capabilities are not claimed.
- **Binding RPC `Request` projection**: Crossing the User-to-Binding RPC boundary transfers
  only the documented Binding v2 HTTP object projection (method, URL, headers, body, referrer);
  the [direct Binding VM fixture](../../tests/test_v043_fetch_contracts.mjs) checks URL
  preservation, cache, keepalive, integrity, duplex and read-only response status. The same
  suite also exercises application code with zero Bindings and with one installed.
