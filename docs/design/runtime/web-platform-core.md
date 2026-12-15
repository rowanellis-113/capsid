# Web Platform Core and Runtime Utilities (`v0.6.0`)

> **Status**: Delivered in `v0.6.0` (`0.6.0`, signed-off engineering design `v2.0`, 2026-12-12).  
> **Repository baseline**: Qualified Capsid **`v0.5.0`** (`05953ce7cc1d368d0d50a2362565cd45b38234db`: `txiki.js v26.11.0` + `quickjs-turbo` `1188f5e7`, Native Module Worker `capsid/app-v3`, single-worker loopback CDP debugger, C ABI v8, Capability Policy v2, and FetchRPC v4-only).  
> **Portability comparison reference**: `workerd v1.20261010.1` (commit `8f311ae3e3cf3064983f56a6a1c8b7ee33d6b99f`; see [reference-lock.json](../../../tests/fixtures/workerd-ws/reference-lock.json)), used as portability differential evidence rather than a vendor emulation target.

---

## 1. Scope, Goals, and Non-Goals

### 1.1 Goals

`v0.6.0` completes the core WinterTC / ECMA-429 and WHATWG Web Platform behavior on top of `v0.5.0` without introducing a new `apiVersion`, breaking C ABI v8 / Capability Policy v2, or changing FetchRPC v4 wire framing:

1. **Missing ECMA-429 / WHATWG core primitives**:
   - `Request.prototype.bytes()`, `Response.prototype.bytes()` (including Binding RPC v2 `Request`/`Response` proxies), `Blob.prototype.bytes()`, and `File.prototype.bytes()`, backed by strict `Uint8Array` chunk validation in `readAllChunks()` with zero extra buffer copies;
   - `Scheduler` (`Illegal constructor`) and frozen `globalThis.scheduler.wait(delay, options)` integrated with `AbortSignal` and `RequestToken` timer lifetime ownership;
   - Request-local, bounded W3C User Timing Level 3 (`PerformanceEntry`, `PerformanceMark`, `PerformanceMeasure`, and `performance.mark` / `measure` / `clearMarks` / `clearMeasures` / `getEntries*`, capped per active `RequestToken` without cross-request leakage or heavy `PerformanceObserver` machinery);
   - Console Standard `%s`, `%d`, `%i`, `%f`, `%o`, and `%O` placeholder formatting with cycle-safe value serialization.
2. **Single-module-source Web IDL & standards repairs**:
   - In-place `txiki-polyfills` overlay hardening for `AbortController` / `AbortSignal` (`patches/txiki/0005` & `0006`): forbid direct `new AbortSignal()`, convert `AbortController.prototype.signal` to a brand-checked prototype getter, perform single-pass `sequence<AbortSignal>` snapshot and brand validation in `AbortSignal.any()`, and enforce `[EnforceRange] unsigned long long` with `setTimeoutUnref` in `AbortSignal.timeout(ms)`;
   - In-place `txiki-polyfills` overlay hardening for `Blob`, `File`, and `FormData` (`patches/txiki/0005`): private `#entries` brand checks on `FormData`, `TypeError` on `new FormData(arg)` when `arg !== undefined`, Web IDL `USVString` normalization, 3-argument `Blob` overload validation, exact `\n` preservation during multipart serialization, 128-bit CSPRNG multipart boundaries, direct `#parts` consumption in `Blob`, `EndingType` enum validation, and `[Clamp] long long` `Blob.prototype.slice()` indices.
3. **Clock, top-level timer, and engine capability boundaries**:
   - Fix `JS_AddPerformance` (`patches/txiki/0001`) so `performance.timeOrigin` reports the realm's Unix Epoch creation timestamp in milliseconds (`origin_realtime_us / 1000.0`) rather than host monotonic uptime (`js__now_ms()`), while `performance.now()` continues measuring `CLOCK_MONOTONIC` elapsed milliseconds from that origin;
   - Reject top-level timer registration (`setTimeout`, `setInterval`, `AbortSignal.timeout`, and `scheduler.wait`) during User Runtime `load_application()` module evaluation with `TypeError` (`CAPSID_TOP_LEVEL_IO_DENIED`), and execute the adapted WPT suite inside an active `fetch()` request context;
   - Extend C ABI v8's existing `CAPSID_PERMISSION_ENGINE = 10` domain with `"eval"` and `"wasm"` operations (default-granted in native `capsid/app-v2` and `capsid/app-v3` to preserve full backward compatibility including Elysia `1.4.32` default AOT compilation; explicitly deniable via `CAPSID_PERMISSION_DENY`, `capsid/app-v3` / `capsid/host-v2` `permissions.engine.deny`, or restricted `workerd` comparison profiles).
4. **Dual-track standards and engine differential qualification**:
   - Upgrade the default global profile identifier to `CAPSID-MIN-2025-subset-v1`, expand high-signal pinned WPT coverage, capture `tools/public-api-baselines/v0.5.0.json` from the official `v0.5.0` release binaries, and add a pinned ES2022–ES2025 Test262 runner with a machine-readable `quickjs-turbo` vs `workerd` (V8) differential ledger.

### 1.2 Explicit Non-Goals

- Dual C++ clock modes or virtual I/O-stepped clock freezing (Capsid isolates tenants across separate OS processes with zero JIT and separate QuickJS heaps), `PerformanceObserver` / `PerformanceObserverEntryList`, OS-dependent `\r\n` mutation for `Blob` `endings: "native"`, and browser CSS `%c` console styling;
- `nodejs_compat` (`Buffer`, `process`, `AsyncLocalStorage`, `node:*`) and legacy Service Worker `addEventListener("fetch", ...)` (`v0.7.0`);
- `caches`, `cloudflare:sockets`, cross-application Service Binding RPC, and `env.ASSETS` (`v0.8.0`);
- `@capsid/wrangler` CLI workflows (`v0.9.0`).

---

## 2. Engine Policy Gates, Clocks, and Request-Context Timers

### 2.1 Dynamic Code (`eval` / `Function`) and Dynamic WebAssembly Policy (`CAPSID_PERMISSION_ENGINE`)

1. **C ABI v8 & `CapabilityPolicy` integration (`src/capability_policy.cc`)**:
   - Do not modify `capsid_capability_policy_t.reserved` or `env_reserved` (which must remain zero under Policy v2).
   - Extend `CAPSID_PERMISSION_ENGINE` (`include/capsid/runtime.h:215`) resource normalization from `{"gc", "snapshot", "profiler"}` to `{"gc", "snapshot", "profiler", "eval", "wasm"}`.
   - `"gc"`, `"snapshot"`, and `"profiler"` remain `CAPSID_PERMISSION_STATE_UNAVAILABLE`. `"eval"` and `"wasm"` represent ambient standard ECMAScript/WebAssembly operations: `CapabilityPolicy::query(CAPSID_PERMISSION_ENGINE, "eval" | "wasm", 0)` returns `CAPSID_PERMISSION_STATE_DENIED` (with the matching `rule_id`) when an explicit `CAPSID_PERMISSION_DENY` rule matches, and `CAPSID_PERMISSION_STATE_GRANTED` otherwise.
   - `capsid/app-v3` and `capsid/host-v2` optionally accept `permissions.engine.deny` (`["eval"]`, `["wasm"]`, or `["eval", "wasm"]`), compiled into `CAPSID_PERMISSION_DENY` rules with host-ceiling intersection. Omitting `permissions.engine` preserves existing `app-v2` and `app-v3` behavior and canonical config digests.
2. **QuickJS C enforcement (`patches/txiki/0001-quickjs-capsid-embedder-and-hard-unwind.patch`)**:
   - Store `bool allow_dynamic_code` on `JSContext` (initialized to `true`, toggled via `JS_SetAllowDynamicCode(JSContext *ctx, bool allow)` after internal bootstrap and before user module evaluation).
   - **Direct and indirect `eval` (`JS_EvalObject`, ECMA-262 §19.2.1.1 `PerformEval`)**: place the `!ctx->allow_dynamic_code` check **after** `if (!JS_IsString(val)) return js_dup(val);` so non-string arguments such as `eval(42)` or `eval({})` return unchanged without throwing, while string `eval("...")` throws `EvalError("Code generation from strings disallowed for this context")`.
   - **Dynamic function constructors (`js_function_constructor`, ECMA-262 §20.2.1.1.1 `CreateDynamicFunction`)**: place the `!ctx->allow_dynamic_code` check **at function entry before parameter `ToString` coercion** across `Function`, `GeneratorFunction`, `AsyncFunction`, and `AsyncGeneratorFunction`, throwing `EvalError` before observable argument `.toString()` side effects can execute.
   - Module loading (`JS_Eval` / `JS_EvalFunction`) and loopback CDP evaluation (`JS_EvalInternal` in `Runtime.evaluate` / `Debugger.evaluateOnCallFrame`) remain unaffected.
3. **WebAssembly dynamic compilation gate (`js/wasm.js`)**:
   - When `CAPSID_PERMISSION_ENGINE` `"wasm"` is denied, `new WebAssembly.Module(bytes)`, `WebAssembly.compile(bytes)`, `WebAssembly.instantiate(bytes, imports)`, `WebAssembly.compileStreaming(...)`, and `WebAssembly.instantiateStreaming(...)` fail closed with `WebAssembly.CompileError("Wasm code generation disallowed by embedder")`, and `WebAssembly.validate(bytes)` deterministically returns `false` before entering WAMR. Under native defaults, interpreted WAMR compilation remains enabled within the existing 256-page (`16 MiB`) linear-memory and 1,024-element table ceilings.

### 2.2 `performance.timeOrigin` Unix Epoch Anchor

At `JSContext` initialization (`JS_AddPerformance` in `quickjs.c`):
- Sample `origin_monotonic_ns = js__hrtime_ns()` and `origin_realtime_us = js__gettimeofday_us()` once per realm;
- Expose `performance.timeOrigin = (double)origin_realtime_us / 1000.0` (Unix Epoch milliseconds with microsecond fractional precision, per W3C High Resolution Time §5.1);
- Compute `performance.now() = (double)(js__hrtime_ns() - origin_monotonic_ns) / 1e6`.

`CAPSID-D004` in [web-conformance.md](../../reference/web-conformance.md) remains documented as an environment clock-stability observation when host `CLOCK_REALTIME` experiences multi-second NTP jumps during a live process window.

### 2.3 Top-Level Timer Denial and Request-Scoped WPT Evaluation

1. **User Runtime top-level module evaluation gate**:
   - `WorkerRuntime` tracks `in_user_top_level_eval_` exclusively while evaluating the user application's entry module graph in `load_application()` (prior to `READY`).
   - Calling `setTimeout` or `setInterval` (`!(magic & 2)` in `timers.c`) or `AbortSignal.timeout` while `in_user_top_level_eval_` is active synchronously throws `TypeError("CAPSID_TOP_LEVEL_IO_DENIED: Timers are not allowed during top-level module evaluation")`.
   - Calling `scheduler.wait()` while `in_user_top_level_eval_` is active returns a Promise rejected with the same `TypeError` (per Web IDL rules for Promise-returning operations).
   - Internal cleanup timers (`tjs_queue_async_cleanup`, `magic & 2`), Trusted Binding runtime initialization, and standalone `TJSRuntime` C++ unit tests are unaffected.
2. **Request-scoped WPT execution (`tests/wpt/app.js`)**:
   - WPT realm bundles defer test body execution into a thunk invoked on the initial `fetch()` turn in `tests/wpt/app.js`, ensuring WPT timer and async tests execute under a live `RequestToken` identical to production traffic.

---

## 3. Single-Source Web Platform Core Contracts

### 3.1 Single-Module-Source Rule for `txiki-polyfills` Overlay Classes

`txiki-polyfills/fetch/*`, `file.js`, and `event-target.js` import `../abort-controller.js`, `./blob.js`, and `../form-data.js` via relative paths and share module-private helpers (`getAbortException`, `registerAbortSignal`, `getBlobParts`, `getFormDataBlob`). To prevent `esbuild` from bundling duplicate class definitions with incompatible `#private` fields, all repairs to `AbortController`/`AbortSignal`, `Blob`, `File`, and `FormData` are applied **in place** within the `txiki-polyfills` overlay patches (`patches/txiki/0005` and `0006`).

### 3.2 `Scheduler`, `AbortSignal`, `Body.bytes()`, `Blob`/`FormData`, User Timing, and `Console`

1. **`Scheduler` and `scheduler.wait(delay = 0, options = undefined)` (`js/scheduler.js`)**:
   - `new Scheduler()` throws `TypeError("Illegal constructor")`; `globalThis.scheduler` is frozen and inherits `Scheduler.prototype` (`[Symbol.toStringTag] === "Scheduler"`).
   - Converts `delay` via Web IDL `double` (`NaN` or `< 0` clamped to `0`), validates `options` as an object dictionary, and brand-checks `options.signal` when present.
   - Pre-aborted signals return `Promise.reject(signal.reason)` without allocating a timer; active signals attach a one-shot abort listener that clears the `RequestToken`-bound timer and rejects with `signal.reason` verbatim.
2. **`AbortController` and `AbortSignal` (`patches/txiki/0005` & `0006`)**:
   - Guard `new AbortSignal(token)` with a module-private symbol; external `new AbortSignal()` throws `TypeError`.
   - Move `signal` to a brand-checked getter on `AbortController.prototype`; enforce brand checks on `abort()`, `aborted`, `reason`, `throwIfAborted()`, and `onabort`.
   - `AbortSignal.timeout(ms)` validates `ms` as `[EnforceRange] unsigned long long` and schedules via `core.setTimeoutUnref`.
   - `AbortSignal.any(signals)` consumes `signals` in a **single iteration pass**, validating that every yielded element is a genuine `AbortSignal` before inspecting `aborted` state or subscribing to flattened root signals.
3. **`Body.bytes()`, `Blob`, `File`, and `FormData` (`js/fetch.js`, `patches/txiki/0005`)**:
   - `readAllChunks(stream)` in `js/fetch.js` verifies every non-empty stream chunk is an `instanceof Uint8Array` (rejecting with `TypeError` otherwise) and returns the concatenated `Uint8Array` directly; `Request.prototype.bytes()` and `Response.prototype.bytes()` (and Binding RPC proxies) share the existing `consumeBody` lock/disturbed state machine.
   - `Blob.prototype.bytes()`, `text()`, and `arrayBuffer()` read internal `#parts` directly without dispatching through user-overridable `this.stream()`; `Blob` validates `options.endings` against `"transparent" | "native"` (retaining deterministic byte preservation across platforms) and clamps `slice(start, end)` as `[Clamp] long long`.
   - `FormData` encapsulates `#entries` privately, rejects `new FormData(arg)` when `arg !== undefined` with `TypeError`, converts names/values/filenames to `USVString`, rejects 3-argument `append`/`set` when argument 2 is not a `Blob`, preserves raw `\n` in string values during multipart serialization, and generates 128-bit `core.random` multipart boundaries.
4. **Request-local User Timing and `Console` formatting (`js/bootstrap.js`)**:
   - Expose `PerformanceEntry`, `PerformanceMark`, and `PerformanceMeasure` alongside `performance.mark()`, `measure()`, `clearMarks()`, `clearMeasures()`, `getEntries()`, `getEntriesByType()`, and `getEntriesByName()`. Store entries in a per-`RequestToken` buffer capped at `256` entries (evicting or dropping excess entries deterministically and releasing on request settlement so pooled workers never leak or share marks across requests).
   - Upgrade `Console` output formatting to process WHATWG `%s`, `%d`, `%i`, `%f`, `%o`, and `%O` format specifiers with cycle-safe object formatting.
5. **Outbound `fetch()` redirect security verification**:
   - Audit and lock the redirect sanitization already delivered in `patches/txiki/0005` (cross-origin `authorization` / `cookie` / `proxy-authorization` stripping, `301`/`302`/`303` `GET` rewrite and `Content-*` header removal, and per-hop `NativeHttpClient` DNS/egress policy re-verification) with WPT `fetch/api/redirect/` cases and negative loopback/private-network redirect escape tests.

---

## 4. Staged Delivery Gates (`Stage W0`–`Stage W6`)

| Stage | Scope | Mandatory Exit Gate |
| :--- | :--- | :--- |
| **Stage W0** | Cut `dev/v0.6.0`, commit this specification, and capture `tools/public-api-baselines/v0.5.0.json` against the official `v0.5.0` release binaries | `audit-current-docs.mjs`, workflow controls, and `check-public-api.mjs` pass |
| **Stage W1** | Land `CAPSID_PERMISSION_ENGINE` (`"eval"`, `"wasm"`), QuickJS `allow_dynamic_code` gate, Unix Epoch `performance.timeOrigin`, User Runtime top-level timer denial, and request-scoped WPT execution | `ctest -L elysia` passes 100% under default `capsid/app-v3`; explicit `DENY` rules throw `EvalError` / `WebAssembly.CompileError` (`eval(42) === 42`, `new Function(badToString)` throws `EvalError` first); 84/84 baseline WPT pass |
| **Stage W2** | Land `js/scheduler.js`, single-source `AbortController`/`AbortSignal`, request-local User Timing, and `CAPSID-MIN-2025-subset-v1` profile synchronization | Cross-module `AbortSignal` private-brand tests, concurrent-request `performance.mark()` isolation tests, and ASan/LSan cancellation loops pass |
| **Stage W3** | Land `Request`/`Response`/`Blob`/`File` `.bytes()`, single-source `Blob`/`FormData` repairs, `Console` formatter, and redirect security regressions | WPT `response-error-from-stream.any.js` passes 14/14; Binding RPC `.bytes()` round-trips pass; `FormData` LF preservation and cross-origin 302 egress-denial tests pass |
| **Stage W4** | Add `assert_object_equals` to WPT adapter, expand high-signal pinned WPT corpus, and close any exposed `SubtleCrypto` / Streams / URL edge discrepancies | Expanded WPT corpus passes across Linux (incl. ASan/UBSan/TSan), macOS, and Windows with zero unregistered failures |
| **Stage W5** | Land pinned ES2022–ES2025 `tests/test262/` suite, generate `docs/data/test262-differential-v060.json` against `workerd v1.20261010.1`, and close all `v0.6.0` public API repair rules (`open: false`) | Test262 gate and `check-public-api.mjs --release v0.6.0` pass 100% |
| **Stage W6** | Run `bench/bench.py` (QPS, cold start, 64-worker density), 80k-chunk `0 B` stream / 30-min SSE / WebSocket stability gates, sync docs, and run 7-platform `Release` preflight | No performance or density regression (`~8.5 ms` cold start, `~1.05 MiB` incremental worker PSS, `0 B` open-stream delta); full CI and 7-platform packaging green |
