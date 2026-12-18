# Capsid v0.5.0 Native Module Worker Runtime Design (`v11.0`)

> **Status**: Delivered in `v0.5.0` (final signed-off engineering design `v11.0`, 2026-12-04).  
> **Repository baseline**: Qualified Capsid **`v0.4.3`** (`12d5a3139334c518881ae8befeef8ad6105f8d85`: C ABI v8, FetchRPC v4-only, Config v2, elastic process pools, Binding RPC v2 `M4A`–`M4D`, and the `v0.4.2` resource-limit and delegated cgroup contract in [Platform resource limits](../host/platform-resource-limits.md)) + the `v0.5.0` runtime foundation upgrade and single-worker CDP debugger ([Engine foundation upgrade](engine-foundation-upgrade.md) · [Single-worker CDP debugger](../debugger/single-worker-cdp.md), `quickjs-turbo` `1188f5e758e4a0f9384f45160e47f1cb00d7e6b4`).  
> **Portability comparison reference**: `workerd v1.20261010.1` (commit `8f311ae3e3cf3064983f56a6a1c8b7ee33d6b99f`, `workerd-linux-64` SHA-256 `50f31156a9a4c7d549f1b4753dd61eb527e1b6b0cd416e5ba3d02d64dfdee5dd`; see [reference-lock.json](../../../tests/fixtures/workerd-ws/reference-lock.json)), used solely as portability differential evidence in `Stage M5` and not as a vendor emulation target.

---

## 1. Background, Goals, and Non-Goals

### 1.1 Problem Statement (Pre-`v0.5.0` Baseline)

Prior to `v0.5.0`, the qualified `v0.4.2`/`v0.4.3` baseline already provided OS process isolation, FetchRPC v4 full-duplex channels, Binding RPC v2, Config v2, elastic worker pools, and platform resource-limit enforcement, while three core gaps remained for standard three-argument Module Worker entry points and post-response background task lifetimes (all closed by this specification in `v0.5.0`):

1. **No three-argument `(request, env, ctx)` handler invocation**: `capsid/app-v2` invokes handlers with a single argument `handler.call(handlerThis, request)` across `WorkerRuntime::load_application`, the C++ bodyless fast path `dispatch_request_job`, and the JS body slow path `beginRequest`, without injecting a Generation-stable immutable `env` object or a per-request `ExecutionContext` (`ctx`).
2. **No post-response tail lifecycle (`ctx.waitUntil`)**: Prior to `v0.5.0`, there was no tail-ownership handoff across `settle_request`, `erase_response`, and `pump_channels`. Completing a response aborted pending Binding calls and outbound `HttpClient` requests, and `reclaim_settled_tokens` treated post-response timers or microtasks as leaks and triggered `enter_poison()`, terminating the entire worker process.
3. **Missing tail timeout and Binding `env` alias configuration**: `capsid/app-v2` lacked a request tail timeout limit (`request.tailTimeout`) and a Binding environment alias field (`bindings.<id>.envName`).

### 1.2 Final Review Closure Summary (`v10.0 → v11.0`)

This final revision retains all design elements approved through `v10.0` (including the channel-scoped cancel barrier for in-flight WebSocket upgrade handshakes, ordinary HTTP local cancel and watchdog preservation, per-ID managed probe occupancy, pre-conversion `waitUntil` quota reservation, dual golden canonical fixtures, and sparse alias wire encoding), and closes the last remaining review item:

1. **Monotonic non-reusable `channel_id` assertion and model after zero-byte withdrawal (§4.1, §5.3, §7 Stage M1/M3)**: Aligned with FetchRPC v4 §3.1 ([fetchrpc-v4-channels.md](../../reference/protocol/fetchrpc-v4-channels.md#31-identity-and-lifecycle)) and `src/channel_registry.cc:843–862, 987–1005`. After an `offset == 0` zero-byte local withdrawal of an upgrade handshake, local HTTP accounting and the local channel capacity slot are released once, zero request/cancel frames are emitted on the wire, and no peer ACK is required. The same `request_id` and released channel capacity are reusable immediately, **but every new channel on that IPC connection must allocate a strictly monotonic new numeric `channel_id`** (`last_channel_id_` high-water mark is preserved: retrying the withdrawn channel ID `begin_upgrade(5, 4)` must fail with `CAPSID_PROTOCOL_ERROR`, whereas the next monotonic ID `begin_upgrade(5, 5)` immediately succeeds with `CAPSID_OK`). §4.1 also cross-references the Path B2 `kChannelAck(kind = 1)` retirement exception.

### 1.3 Explicit Non-Goals

- `v0.4.2` platform resource limits and delegated cgroup implementation/acceptance: owned by [Platform resource limits](../host/platform-resource-limits.md); inherited as a prerequisite baseline here rather than duplicated.
- `scheduler.wait()`, core Web Platform additions, and dynamic code/WASM refinements: deferred to `v0.6.0`.
- `nodejs_compat` (`Buffer`, restricted `process`, `AsyncLocalStorage`, `node:*`) and legacy Service Worker `addEventListener("fetch", ...)`: deferred to `v0.7.0`.
- `caches`, `cloudflare:sockets`, cross-application Service Bindings, and static `env.ASSETS`: deferred to `v0.8.0`.
- `@capsid/wrangler` CLI and build adapters: deferred to `v0.9.0`.
- Code Mode / Dynamic Worker Loader, vendor emulation toggles, and `passThroughOnException`: out of scope for this release; any future consideration requires a separate design review driven by concrete application and deployment requirements.

---

## 2. Configuration Model: `capsid/app-v3`, Minimal `capsid/host-v2` Extension, and Dual-Digest Boundaries

### 2.1 Schema Versions and Backward-Compatibility Contract

Extend the application `apiVersion` allowlist in `src/host/config.cc:141`:

- **`capsid/app-v2`** (frozen; inherits the qualified `v0.4.2` resource-limit contract): `kAppV2Schema` fields remain unchanged, single-argument `(request)` entry semantics remain unchanged, `tailTimeout` is implicitly `0ms`, and `kCapModuleWorker` is never negotiated.
- **`capsid/app-v3`** (native Module Worker configuration): Inherits all of `app-v2` (including `v0.4.2` `memoryBytes`, `jsHeapBytes`, `fileDescriptors`, and existing channel/header limit rules) and adds only two native fields under Config v2's recursive allowlist and three-phase fail-closed validator (**no** `runtime` block, compatibility date, flags, or vendor imports):

| JSON path (`capsid/app-v3`) | Type and syntax | Constraints and defaults |
| :--- | :--- | :--- |
| `/apiVersion` | `string` | Required; literal `"capsid/app-v3"` |
| `/request/tailTimeout` | `string` (`non-negative-duration`, e.g., `"30s"`, `"5s"`, `"0s"`, `<= 30s`) | Optional; explicit values above `30s` or above `Host maximums.request.tailTimeout` fail closed, while omitting it inherits Host `defaults.request.tailTimeout` or the `"30s"` built-in fallback clamped to `Host maximums.request.tailTimeout`; `"0s"` explicitly disables tail extension |
| `/bindings/<id>/envName` | `string` (`environment-name`: `[A-Za-z_][A-Za-z0-9_]*`, `<= 256 B`, forbidding `"__proto__"`) | Optional; when omitted, the Binding mounts on `env` under its raw `<id>` (`binding-id` permits hyphens such as `foo-bar`, accessible via `env["foo-bar"]`, or set `envName: "FOO_BAR"` for dot access) |

**Symmetric minimal `capsid/host-v2` extension** (fully compatible with existing `host-v2` files):
- `defaults.request.tailTimeout` (optional `non-negative-duration`, `<= 30s`): Host-wide default tail timeout; rejected fail-closed if greater than `maximums.request.tailTimeout`.
- `maximums.request.tailTimeout` (optional `non-negative-duration`, `<= 30s`): Host-wide hard ceiling; `"0s"` disables tail extension Host-wide.

**Three independent header/frame and channel limit boundaries (`v0.4.2` semantics unchanged)**:
1. Inbound HTTP listener raw header byte limits, normalized header count/byte limits (`max_header_bytes`), and encoded IPC frame header+payload limits (`24 + payload_size <= max_queued_bytes`) remain strictly separate.
2. Channels continue to enforce `ChannelIO` per-channel and aggregate budgets (`reassembly_budget_bytes`, `send_budget_bytes`, `per_channel_queue_bytes`) without override or relaxation.
3. **Triple fail-closed `kHello` size check at deploy and startup time**: enforced before `compile_policy` finishes and in `src/client.cc:1633–1634` / `src/ipc_validation.cc:947`:
   - `ext_body_size <= 8192` (`kMaxModuleWorkerHelloExtBytes = 8192`);
   - `hello_payload_size <= kMaxPayloadSize (65536)`;
   - `24 + hello_payload_size <= config.max_queued_bytes` (negotiating `kCapModuleWorker` requires `max_queued_bytes >= 4096`; e.g., a `4,096 B` queue accepts at most `4,072 B` of complete `kHello` payload).

#### Minimal Native `capsid/app-v3` Example

```json
{
  "apiVersion": "capsid/app-v3",
  "entry": "worker.js",
  "permissions": {
    "env": {
      "PUBLIC_ORIGIN": { "value": "https://api.example.com" },
      "API_TOKEN": { "valueFrom": "prod.api_token" }
    },
    "fetch": { "allow": ["telemetry.example.com:443"] }
  },
  "bindings": {
    "sqlite": {
      "envName": "DB",
      "config": { "database": "app" }
    }
  },
  "request": {
    "timeout": "10s",
    "tailTimeout": "15s",
    "maxInflight": 64
  }
}
```

### 2.2 `env` Key Uniqueness, Capability Gate, and Dual-Digest / Golden Canonical Bytes

1. **Unified collision check across both `env` member sources (compile-time + Worker assembly-time)**:
   - Under `capsid/app-v3`, `permissions.env` keys and effective Binding names (`envName.empty() ? id : envName`) share a single `env` namespace. Every name must be pairwise distinct and never `"__proto__"`; collisions fail closed with `"env/binding name collision: <name>"`.
2. **Decouple `capsid:env` module requirement while retaining the `CAPSID_PERMISSION_ENV` gate**:
   - `CapabilityPolicy::compile(..., bool allow_injected_env)` (`src/capability_policy.cc:477`) permits `env_entries` without `"capsid:env"` module authorization when `app-v3` (`kCapModuleWorker`) is active. Every `env_entry` must still be covered by an active `CAPSID_PERMISSION_ENV` allow rule, and `import 'capsid:env'` continues to throw `ReferenceError` unless `"capsid:env"` is explicitly granted.
3. **Dual-digest specification for `app-v2` and `app-v3` (anchored to qualified `v0.4.2`, `src/host/policy_compiler.cc:749–910`)**:
   - **`capsid/app-v2` cross-version identity boundary**:
     - Preserves the qualified `v0.4.2` `app_stream` and `effective_json` byte layouts verbatim (zero bytes added or altered), so `app_config_digest` stays identical for the same `app-v2` input;
     - With all non-config identity inputs held fixed (including `runtime_compatibility_id`, build, and package digests), `effective_digest` and `generation_digest` are byte-identical to qualified `v0.4.2`; changing `runtime_compatibility_id` independently always produces a new `generation_digest`.
   - **`capsid/app-v3` `app_stream` → `app_config_digest` (canonical explicit app request, excluding secret values)**: appends a fixed-order `;v3:1` suffix to the existing `app-v2` `app_stream`:
     - `;hasTailTimeout:<0|1>;tailTimeoutMs:<explicit_ms_or_0>`
     - `;bindingEnvNames:<sorted by binding_id: id=explicit_env_name,>` (records only entries that explicitly declared `envName`)
   - **`capsid/app-v3` `effective_json` → `effective_digest` (single canonical byte representation, no optional omission branches)**: follows the fixed emission order in `src/host/policy_compiler.cc:749–860` and **always** appends two top-level fields immediately after `"strictSandbox":...` (and optional `"healthCheck":{...}`), before the closing `}`:
     - `,"tailTimeoutMs":<effective_u32>`
     - `,"bindingsEnvNames":{<sorted by binding_id: "id":"effectiveEnvName">}`
   - **Shared valid `capsid/host-v2` base envelope for reproducible golden fixtures (strictly matching `src/host/config.cc:331–351, 518–532`, using `"isolation":{"mode":"strict"}` rather than output field `strictSandbox`)**:
     `{"apiVersion":"capsid/host-v2","paths":{"applications":"/srv/apps","state":"/var/lib/capsid","secrets":"/var/lib/capsid/secrets/{application}","bindings":"/srv/bindings"},"admin":{"unix":"/run/capsid/admin.sock"},"listeners":[{"name":"public","tcp":"127.0.0.1:8080","routing":{"mode":"path"}}],"isolation":{"mode":"strict"},"maximums":{"pool":{"maxWorkers":1}}}`
   - **Reproducible Golden Canonical Fixture A (explicit resources + explicit Binding alias, `385 B`)**:
     - Complete `capsid/host-v2` input: the shared base envelope above plus `"defaults":{"worker":{"memoryMax":"256MiB","jsHeap":"64MiB","fileDescriptors":64},"request":{"timeout":"10s","maxInflight":64,"tailTimeout":"30s"},"pool":{"maxWorkers":1,"minReady":1}}` (the `v2` projection omits `tailTimeout`);
     - Complete `capsid/app-v3` input: `{"apiVersion":"capsid/app-v3","entry":"worker.js","bindings":{"sqlite":{"envName":"DB","config":{"database":"app"}}},"worker":{"memoryMax":"256MiB","jsHeap":"64MiB","fileDescriptors":64},"request":{"timeout":"10s","maxInflight":64},"pool":{"maxWorkers":1,"minReady":1}}` (corresponding `v2` projection sets `apiVersion:"capsid/app-v2"` and omits `envName`, producing an exact `328 B` `effective.json` with `sha256:309d16079fe2ceef2ac6e61fbd286d2cf1e54ea5b3adf3f096751ef376f1e4e8`);
     - Canonical JSON (exact `385` bytes, single line, no whitespace; first `327` bytes match the `328 B` `v2` projection byte-for-byte):
       `{"modules":[],"env":[],"fsRead":[],"fsDeny":[],"fetch":[],"storage":false,"storageNamespaces":[],"stdio":false,"stdioStreams":[],"requestsPerWorker":64,"requestTimeoutMs":10000,"queueRequests":0,"queueTimeoutMs":0,"memoryBytes":268435456,"jsHeapBytes":67108864,"fileDescriptors":64,"workers":1,"minReady":1,"strictSandbox":true,"tailTimeoutMs":30000,"bindingsEnvNames":{"sqlite":"DB"}}`
     - Exact `effective_digest`: `sha256:4fd61492707442b3ae28fe7879444fc6b11afeb2bd5a950b661e094f55ab3d6a`
   - **Reproducible Golden Canonical Fixture B (all-omitted input preserving `v0.4.2` zero sentinels, `356 B`)**:
     - Complete `capsid/host-v2` input: the shared base envelope above directly (omitting all `defaults.worker`, `maximums.worker`, `defaults.request`, and `defaults.pool` fields);
     - Complete `capsid/app-v3` input: `{"apiVersion":"capsid/app-v3","entry":"worker.js"}` (omitting all `worker`, `request`, `pool`, and `bindings` fields; retains zero sentinels `memoryBytes:0, jsHeapBytes:0, fileDescriptors:0` and built-in `requestsPerWorker:64, requestTimeoutMs:30000, workers:1, minReady:1` per `policy_compiler.cc:289–293, 558–625` and [Platform resource limits](../host/platform-resource-limits.md), appending only the `v3` fields);
     - Canonical JSON (exact `356` bytes, single line, no whitespace; first `311` bytes match the corresponding `312 B` `app-v2` output `sha256:2ceb89142d45878c2921b04133e2889f8253b87617dd3041fa136cd13dd500bd` except for the closing `}`):
       `{"modules":[],"env":[],"fsRead":[],"fsDeny":[],"fetch":[],"storage":false,"storageNamespaces":[],"stdio":false,"stdioStreams":[],"requestsPerWorker":64,"requestTimeoutMs":30000,"queueRequests":0,"queueTimeoutMs":0,"memoryBytes":0,"jsHeapBytes":0,"fileDescriptors":0,"workers":1,"minReady":1,"strictSandbox":true,"tailTimeoutMs":30000,"bindingsEnvNames":{}}`
     - Exact `effective_digest`: `sha256:1cd6d31921be1b7fb80a5ec979c660413c5aa1098959fd6bbca794bc6e9a5649`

---

## 3. Native Entry Contract, `env` Identity, and `ExecutionContext`

### 3.1 Native Global Surface and Dual-Form Entry Resolution

1. **Preserve Capsid's native global surface (zero vendor emulation)**:
   - `js/bootstrap.js` and `js/profile-manifest.js` preserve Capsid's native behavior and standard Web APIs (`navigator.userAgent === "capsid-runtime"`; existing `MessageChannel`/`MessagePort` and trusted Binding `RpcTarget` remain unchanged).
   - `ExecutionContext` is not exposed on `globalThis` (`typeof globalThis.ExecutionContext === "undefined"`, while `ctx.constructor.name === "ExecutionContext"` and `new ctx.constructor()` throws `TypeError`).
2. **Dual-form entry resolution (`WorkerRuntime::load_application`, `src/worker_runtime.cc:13943`)**:
   - `capsid/app-v2` (`kCapModuleWorker` not negotiated): retains existing `default.fetch` or named `fetch` resolution with single-argument `(request)` invocation and zero new heap allocations.
   - **Native `capsid/app-v3` (`kCapModuleWorker` negotiated)**: **supports both existing export forms** and dispatches every request with three arguments `(request, env_, ctx_obj)`:
     1. **Default export object** `export default { fetch(request, env, ctx) {} }`: read `default.fetch` once after module evaluation, verify `JS_IsFunction`, and **preserve `this === defaultExport`** on every invocation;
     2. **Named export function** `export function fetch(request, env, ctx) {}`: if no default export object exists or `default.fetch` is absent, resolve named export `fetch`, verify `JS_IsFunction`, and invoke with standard ESM `this === undefined`.
   - If neither form exists or is callable, fail closed at startup without sending `kReady`.

### 3.2 Generation-Stable, Recursively Frozen `env` Identity

1. **Assembly and recursive freezing (after all static Bindings load, before `load_application`)**:
   - Allocate `env_ = JS_NewObject(ctx_)` (prototype `Object.prototype`).
   - Define properties via `JS_DefinePropertyValueStr(..., JS_PROP_ENUMERABLE)`:
     1. Host-authorized plain environment variables and secret strings (immutable primitive `JSString`);
     2. Binding facades built by the shared helper `build_binding_facade(ctx_, table_index)` under `envName.empty() ? binding_id : envName` (so hyphenated IDs like `foo-bar` are directly accessible via `env["foo-bar"]`): **call `JS_FreezeObject(ctx_, fn)` on every C method function object on the facade**, then call `JS_FreezeObject(ctx_, facade)`.
   - Finally call `JS_FreezeObject(ctx_, env_)` on the top-level `env_`.
2. **Guarantees and boundaries**:
   - `env_req1 === env_req2` (stable reference within a Generation; zero per-request allocation);
   - Top-level `env`, every Binding facade, and every facade method function are recursively frozen (`Object.isFrozen(env) && Object.isFrozen(env.DB) && Object.isFrozen(env.DB.query)` is always `true`; strict ESM writes throw `TypeError`);
   - Module-top-level ordinary JS bindings continue to follow standard ESM isolate semantics.

### 3.3 Per-Request `ExecutionContext` (`ctx`) Implementation

Implemented as a lightweight native QuickJS C class (`JSClassID execution_context_class_id_`, ~48 B/request, zero JS closure allocations):

```cpp
struct ExecutionContextData {
    uint64_t request_id;
    uint64_t owner_generation; // Bound to RequestToken::generation; never stores a raw RequestToken*
};
```

- **Frozen prototype/method, extensible per-request instance**: `execution_context_proto_`, its sole method `waitUntil`, its non-global `constructor` (`.name === "ExecutionContext"`, `new` throws `TypeError`), and `[Symbol.toStringTag] = "ExecutionContext"` are all frozen via `JS_FreezeObject`. Each `begin_request` allocates a fresh independent `ctx` instance (`ctx_req1 !== ctx_req2`, `Object.isExtensible(ctx) === true`).
- **Strict identity validation**: receiver brand check → `!poisoned_` → `current_token_ != nullptr && current_token_->generation == data->owner_generation` → token not in `kFinalized` and `!terminal && !hard_terminated`. Using a stale `ctx` across requests or after pooled token reuse throws `TypeError` synchronously.
- **Unified three-argument dispatch on both paths**: when `kCapModuleWorker` (`app-v3`) is negotiated, both the C++ bodyless fast path `dispatch_request_job` (`src/worker_runtime.cc:7552`) and the JS body slow path `beginRequest` (`js/bootstrap.js:817`) invoke the handler with `(request, env_, ctx_obj)` (preserving `this === defaultExport` for object exports); `app-v2` retains single-argument `(request)` with zero added allocations.

---

## 4. `ctx.waitUntil(promise)`, Tail Lifecycle State Machine, and Independent Resource Ownership

### 4.1 Four-State Invocation Lifecycle, Segregated Tables, Event-Boundary Counting Invariants, and Unified Admission Entry

Lock a monotonic four-state lifecycle enum and control fields on `RequestToken` (`src/worker_runtime.cc:523`), **all explicitly reset inside `RequestToken::reset()`**:

```cpp
enum class InvocationPhase : uint8_t {
    kHttpActive   = 0, // HTTP execution active; governed by HTTP request_timeout_ms absolute deadline
    kHttpDraining = 1, // JS logic settled, but HTTP terminal frame awaits credit/outbound queue space;
                       // strictly remains on the original HTTP absolute deadline!
    kTailActive   = 2, // HTTP terminal frame committed to outbound wire queue (with kTailEntered enqueued first);
                       // switches to monotonic, non-extendable tail_deadline_ns!
    kFinalized    = 3, // Root invocation finalized; all orphan work for root token actively canceled, awaiting reclaim
};

// New RequestToken fields (all must be zeroed in RequestToken::reset()):
InvocationPhase phase = InvocationPhase::kHttpActive;
bool tail_active = false;
bool http_failed_hard = false;          // Set by kCancel / HTTP timeout / CDP op=4; permanently disqualifies tail admission
bool hard_terminated = false;           // Shared gate with signed-off v11.0 hard unwind
uint32_t wait_until_registered = 0;     // Cumulative successful registrations for this invocation (hard cap 64; persists across empty candidate map until finalize/reset)
uint32_t wait_until_settled = 0;        // Cumulative settled waitUntil promises (all waves before & after Entered)
uint32_t wait_until_rejected = 0;       // Cumulative rejected waitUntil promises (always <= wait_until_settled)
```

Maintain **three strictly segregated flat tables** inside `WorkerRuntime` (never conflating unpublished candidates with published tails):

1. **`candidate_tail_groups_` (`FlatU64Map<TailGroup>`, keyed by `root_request_id`)**:
   - Holds root requests that have **not yet published `kTailEntered` to the Host** and currently have unsettled tasks (`kHttpActive` or `kHttpDraining`). Tracks active `pending_count` (`pending_count: 0 → 1` acquires one `http_token` owner ref; `1 → 0` releases it and erases the candidate entry).
   - **Invocation-level history decoupled from the candidate table**: cumulative counts (`wait_until_registered`, `wait_until_settled`, `wait_until_rejected`) live on `RequestToken` until `finalize_invocation` / `RequestToken::reset()`, so emptying `candidate_tail_groups_` never loses the 64-call cap or cross-wave settlement totals.
   - **Hard invariant**: entries in `candidate_tail_groups_` **never count toward** `published_tail_groups_.size()`, **never consume** a `max_active_tails_` slot, and when `pending_count` drops to zero before HTTP terminal commit they are silently erased with **zero `kTailLifecycle` frames emitted**.
2. **`published_tail_groups_` (`FlatU64Map<TailGroup>`, keyed by `root_request_id`)**:
   - The **sole** table holding externally active tails for which `kTailEntered` has been enqueued and no paired terminal event has been enqueued yet.
   - `published_tail_groups_.size()` is the sole denominator for the `max_active_tails_` admission check (`published_tail_groups_.size() < max_active_tails_`), ensuring the 16th candidate when `15/16` groups are published never rejects itself.
   - Each entry tracks:
     - `bool awaiting_http_terminal` (`true` only during the Step 1 → Step 2 gap of a two-step segmented `101`);
     - `uint8_t pending_terminal_kind` (initially `0`; latched to `kTailCompleted` if `pending_count` reaches `0` while `awaiting_http_terminal == true`, never rolling back to zero frames).
3. **`pending_tail_terminals_` (bounded FIFO queue holding only 40-byte `kTailCompleted | kTailTimedOut | kTailCancelled` frames)**:
   - Buffers 40-byte terminal tail frames (capturing the exact `active_tails_total` snapshot at termination time) in FIFO order whenever `outbound_` temporarily has `< 40 B` free, drained with priority in `pump_response_output()` / `flush_output()`.

#### Event-Boundary Counting Invariants, Deterministic Local-Cancel Retirement, and Managed Probe Occupancy

Because the Worker–Host IPC transport is an asynchronous FIFO byte stream, there is no instantaneous cross-process wall-clock equality. Instead, this design locks exact, provable **processed-event-boundary and local-cancel retirement invariants**:

1. **Event-boundary snapshot equality**: For any processed prefix of the `kTailLifecycle` event stream, `WorkerExecutor::active_tails_` observed by the Host after consuming the $k$-th `kTailLifecycle` frame is **strictly equal** to `published_tail_groups_.size()` written into `event.credit = active_tails_total` by the Worker right after updating `published_tail_groups_` for that $k$-th frame.
2. **In-flight window safety (zero premature `is_idle()` false positives)**:
   - **Tail-entry window** (after Worker enqueues `kTailEntered`, before Host consumes it): Worker `published == 1` while Host `active_tails_ == 0` is a normal in-flight window. **The Host must retain the request's HTTP claim (`request_claims_ >= 1`, or `active_probe_occupancy_count_ >= 1` for managed probes) until the Host actually consumes the matching deterministic terminal event (`kResponseEnd` / `kError` for ordinary HTTP, `101` for uncanceled upgrades, or terminal `kChannelAck(kind = 1)` for in-flight canceled upgrades under Path B2 below)**. Because the Worker strictly enqueues `kTailEntered` **before** that terminal frame on the single FIFO stream, the Host always consumes `kTailEntered` (`active_tails_ >= 1`) before releasing `request_claims_` or the probe occupancy ID, eliminating any window where `request_claims_ == 0 && active_probe_occupancy_count_ == 0 && active_tails_ == 0`.
   - **Tail-exit window** (after Worker erases `published_tail_groups_[id]` and enqueues the terminal tail event, before Host consumes it): Worker `published == 0` while Host `active_tails_ == 1` is a conservative overestimate that safely blocks premature scale-down or eviction until the Host consumes the terminal event and converges back to `0`.
3. **Dual-path deterministic local cancel retirement and watchdog preservation for negotiated `app-v3` (compatible with `v11.0` zero-byte withdrawal; see [Single-worker CDP debugger §7.4.4](../debugger/single-worker-cdp.md#744-pre-flush-shutdown-unblocking-consumption-acks-and-four-class-snapshot-accounting), `src/client.cc:3672–3702`)**:
   - **Why zero-byte withdrawal must be distinguished from wire-transmitted requests**: When `kCapModuleWorker` and `kCapInspector` are enabled together, a request accepted by the SDK can still have **`0` bytes of `kRequestHead` written to the socket** (`current_wire_offset_ == 0`) after initial `WOULD_BLOCK`. Under the signed-off CDP design, canceling withdraws the entire request atomically and sends `0` request frames and `0` `kCancel` frames—a live Worker never saw that ID and will never emit an HTTP terminal frame.
   - **Observable dual-path cancel disposition (internal C++ entry `capsid::cancel_request_with_disposition(worker, id, &withdrawn_locally)`; frozen C ABI v8 `capsid_worker_cancel` signature unchanged)**:
     - **Path A — Zero-byte local withdrawal (`offset == 0` and withdrawal succeeds, covering both ordinary HTTP and WebSocket upgrade handshakes)**: The SDK atomically clears all unwritten frames for `id` from `current_wire_frame_` and `runtime_lane_`, refunds `runtime_tx_bytes_total_` / `runtime_tx_frames_total_`, emits `0` request frames and `0` cancel frames on the wire (if `state->upgrade_channel_id != 0`, also calls `worker->channel_registry.teardown_channel(upgrade_channel_id, CAPSID_CANCEL_REASON_LOCAL)` once to release the local channel entry and channel capacity slot per `src/client.cc:2503` and `src/channel_registry.cc:987–1005`, with no peer ACK needed because the peer never saw the handshake), erases `id` from `worker->requests` **without inserting into `worker->pending_cancel_requests`**, and returns **`withdrawn_locally = true`** to `WorkerExecutor`. Upon `withdrawn_locally == true`, `WorkerExecutor` **immediately releases once** `inflight_ids_` / `inflight_` / `request_claims_` (or probe `active_probe_occupancy_ids_[probe_id]`)—zero duplicate peer termination, zero stranded count, zero handler invocations. After withdrawal, **the same `request_id` and released channel capacity are reusable immediately**, but per FetchRPC v4 §3.1 ([fetchrpc-v4-channels.md](../../reference/protocol/fetchrpc-v4-channels.md#31-identity-and-lifecycle), `src/channel_registry.cc:843–862`), the local registry retains the IPC connection's `last_channel_id_` high-water mark so every new channel must allocate a strictly increasing numeric `channel_id` (e.g., after withdrawing `(req=5, ch=4)`, retrying `begin_upgrade(5, 4)` must fail with `CAPSID_PROTOCOL_ERROR`, while the next monotonic ID `begin_upgrade(5, 5)` succeeds immediately with `CAPSID_OK`).
     - **Path B1 — Ordinary HTTP request already on the wire (`upgrade_channel_id == 0` and `offset >= 1` or first frame already sent)**: finish physical transmission of `kRequestHead`, drop unwritten follow-up frames, append `kCancel(id)`, return **`withdrawn_locally = false`**, and move `id` together with its **original `deadline` and `observed_watchdog_deadline`** from `worker->requests` into **`worker->pending_cancel_requests` (`FlatU64Map<PendingCancelState>`, never a bare ID set)**:
       - **Worker deterministic termination**: every wire-transmitted `app-v3` ordinary HTTP request produces exactly one HTTP terminal frame while the Worker is alive (`kCancel` before publish emits `0` tail frames + `kError("request canceled")`; `kCancel` arriving after `kResponseEnd`/`kError` commit is an idempotent no-op that never disturbs a published tail).
       - **Hard-deadline watchdog preservation (`src/client.cc:3672–3702`)**: the SDK's `EAGAIN` watchdog loop **scans both `worker->requests` and `worker->pending_cancel_requests`** under the identical `soft_deadline` / `observed_watchdog_deadline` / `kWorkerTimeoutGraceMs` rules; if a canceled Worker stalls, the watchdog still kills it on its original hard deadline and reclaims all counts and IDs via `CAPSID_EVENT_EXIT`.
       - **ID reuse blocking and `WorkerExecutor` settlement**: `begin_request` and `begin_bodyless_request` return `CAPSID_INVALID_ARGUMENT` if `id` is in `requests ∪ pending_cancel_requests ∪ active_tail_ids`. Non-terminal data frames for an ordinary HTTP ID in `pending_cancel_requests` are dropped, **`kTailLifecycle` is never dropped**, and consuming the deterministic HTTP terminal frame erases `pending_cancel_requests[id]` and delivers the terminal event. Under `app-v3`, `WorkerExecutor::mark_canceled(id)` marks `canceled_` to suppress forwarding without prematurely decrementing `inflight_ids_` / `request_claims_`, settling once only on Path A (`withdrawn_locally == true`), on peer deterministic HTTP terminal, or on `CAPSID_EVENT_EXIT`. `app-v2` preserves existing `mark_canceled()` and `test_p0_integration.cc:223–227` immediate-reuse semantics.
     - **Path B2 — WebSocket upgrade handshake already on the wire (`upgrade_channel_id != 0` and `offset >= 1` or first frame already sent; aligned with [fetchrpc-v4.md](../../reference/protocol/fetchrpc-v4.md) and `src/client.cc:1043–1056, 2511–2519, 3422–3425`)**:
       - Finish physical transmission of the upgrade `kRequestHead`, drop unwritten follow-up frames, emit **`kChannelCancel(channel_id = upgrade_channel_id, reason = CAPSID_CANCEL_REASON_LOCAL)`** on that channel (never ordinary HTTP `kCancel(request_id)`), return **`withdrawn_locally = false`**, and move `id` along with its original `deadline`, `observed_watchdog_deadline`, and **`upgrade_channel_id`** into `worker->pending_cancel_requests` (also recording `remember_canceled_request(worker, id)`, still guarded by the `EAGAIN` watchdog). `WorkerExecutor` records `canceled_upgrade_request_by_channel_[upgrade_channel_id] = id` and retains `inflight_ids_` / `request_claims_`.
       - **Worker handling of `kChannelCancel(upgrade_channel_id)`**: (1) If `101` has not been committed yet (including the segmented `101` Step 1 → Step 2 gap): abort the handshake (never emitting `101`), cancel any unpublished candidate tail (`0` tail frames) or emit `kTailLifecycle(kTailCancelled)` for a Step 1 published group, then emit the existing terminal acknowledgement **`kChannelAck(upgrade_channel_id, kind = 1)`**. (2) If the Worker had already committed `101` (crossing-`101` race, including with a published `waitUntil` tail): the Worker already split the connection and root tail into `conn_origin_token` (`generation_C`) and `http_token` (`generation_T`), so `kChannelCancel` **closes only the connection owner (`generation_C`) and emits `kChannelAck(upgrade_channel_id, kind = 1)`**, leaving the independent root tail (`generation_T`) untouched until its own terminal event.
       - **SDK validation, suppression, and exact retirement**: (1) Any `kTailLifecycle(kTailEntered, id)` arriving before a crossing `101` is **never suppressed**; it enters `active_tail_ids` and is delivered to `WorkerExecutor` (`active_tails_ >= 1`). (2) A crossing canceled `101` is validated by `channel_registry.apply` and then silently suppressed per `src/client.cc:1043–1056` (returning `CAPSID_EVENT_NONE`, **never surfaced to callers**), keeping `id` in `pending_cancel_requests` until the channel barrier completes. (3) Upon terminal **`kChannelAck(upgrade_channel_id, kind = 1)`**, the SDK disassociates `upgrade_channel_id ↔ id`, erases `id` from `pending_cancel_requests` (if `kTailEntered` arrived earlier, `id` stays in `active_tail_ids` blocking reuse until the tail ends), and surfaces `CAPSID_EVENT_CHANNEL_ACK` (`kind = 1`). `WorkerExecutor` resolves `id` via `canceled_upgrade_request_by_channel_[ch_id]` and uses the single-shot guard `inflight_ids_.erase(id) == 1` to **release the HTTP claim exactly once** (any racing non-`101` HTTP terminal/`kError` or `CAPSID_EVENT_EXIT` uses the same `inflight_ids_.erase(id) == 1` guard so HTTP claims can never double-decrement).
       - **Worker-side timeout during the segmented `101` gap (`expire_requests()`)**: when Worker timeout (not Host cancel) fires, abort the handshake (`0` `101` frames), emit `kTailCancelled(id)`, and emit deterministic `kError(id, kErrorFlagTimeout)` to retire the Host's HTTP claim and pending handshake (aligned with `fetchrpc-v4.md`).
4. **Managed health probes (`kProbeRequest`): native tail policy, local release on non-admission, and per-ID isolated occupancy (`worker_executor.cc:363–379, 1242–1275, 1341–1383`, `worker_supervisor.cc:156–162`)**:
   - Health probes enter `fetch(request, env, ctx)` as real `GET` requests and follow identical native `ctx.waitUntil` semantics.
   - **Decouple readable health verdict from pool occupancy**: retain `probe_id_` / `probe_in_flight_` / `probe_complete_` / `probe_healthy_` for `WorkerSupervisor::probe_state()` to read the HTTP health verdict, and maintain a separate **`std::unordered_set<uint64_t> active_probe_occupancy_ids_`** keyed by `probe_id` plus atomic mirror **`std::atomic<uint32_t> active_probe_occupancy_count_{0}`** (`is_idle()` also requires `active_probe_occupancy_count_.load(std::memory_order_acquire) == 0`):
     1. **Register on submission**: `submit_probe()` assigns a unique `probe_id` and inserts it into `active_probe_occupancy_ids_` (`count++`).
     2. **Immediate local release on non-admission or zero-byte withdrawal**: if `capsid_worker_begin_bodyless_request` returns non-`CAPSID_OK` (e.g., `WOULD_BLOCK` or `CAPSID_CLOSED`, `worker_executor.cc:1253`) or `kProbeCancel` takes Path A (`withdrawn_locally == true`), **immediately erase that `probe_id` from `active_probe_occupancy_ids_` (`count--`) and clear `probe_in_flight_ = false`** (preserving the `worker_supervisor.cc:156–162` skip path with zero stale occupancy).
     3. **Exact per-`probe_id` retirement for wire-transmitted probes**: a wire-transmitted probe (including `kProbeCancel` Path B `withdrawn_locally == false`) keeps its `probe_id` in `active_probe_occupancy_ids_` until a deterministic HTTP terminal matching **`event.request_id`** (`RESPONSE_END` / `REQUEST_TIMEOUT` / `ERROR`) or `CAPSID_EVENT_EXIT` arrives. A late terminal from an older probe erases only the old ID and **never clears a newer probe's occupancy**.
     4. **Pre-filter routing for `CAPSID_EVENT_TAIL_LIFECYCLE`**: `WorkerExecutor::handle_worker_protocol_event()` must consume `CAPSID_EVENT_TAIL_LIFECYCLE` **before** the probe response filter (`worker_executor.cc:1341`) (updating `active_tails_` and waking `GenerationPool::pump_loop`), never letting it fall into the probe `default` drop branch. For a healthy `200` probe with a registered `waitUntil`, `Entered` arrives before `RESPONSE_END` (`active_tails_ >= 1`); `RESPONSE_END` records the healthy verdict and clears that `probe_id`'s occupancy while `active_tails_ >= 1` continues protecting the Worker until the tail completes.
5. **Strict cross-`request_id` FIFO ordering with `pending_tail_terminals_`**:
   - Whenever `pending_tail_terminals_` is non-empty, the Worker **must flush all pending terminal tail frames into `outbound_` before any other `request_id` may emit a new `kTailEntered`**. This single FIFO barrier guarantees that cross-`request_id` `kTailLifecycle` wire order matches the exact causal order in which `published_tail_groups_` was mutated, so every `kTailEntered` pairs with exactly one terminal event and drains cleanly to `0`.

#### Unified Admission Entry and Both Real HTTP Exits

**Both real HTTP terminal exits** invoke the single entry `admit_or_publish_tail_before_terminal(id, terminal_wire_size, is_upgrade, &step1_published_only)`:
- **Exit A (ordinary HTTP `kResponseEnd` / `kError`)**: `try_send_terminal()` (`src/worker_runtime.cc:14916`);
- **Exit B (`101 Switching Protocols` Upgrade)**: `pump_channels()` (`src/worker_runtime.cc:6063`, immediately **before** `channels_->transmit(owner.handshake, channel_writer, this, &error)`, followed at the same site by `owner.committed = true; erase_response(response); remember_terminal(owner.request_id);`).

**Four inviolable responsibility boundaries**:

| Responsibility | Single execution site | Exact ownership, capacity, clock, and pairing contract |
| :--- | :--- | :--- |
| **1. Logical settlement** | `settle_request(id)` (`worker_runtime.cc:2795`) | When `kCapModuleWorker` is negotiated: **never** clear `ResponseState::token` or set `token->terminal = true` while `responses_[id]` still exists (`erase_response` becomes the sole release point of `ResponseState::token`). If `responses_[id]` remains buffered under backpressure, set only `ResponseState::settled = true` and `token->phase = kHttpDraining`, **retain the original HTTP `deadline_ns`**, and keep the `http_token` owner ref in `candidate_tail_groups_[id]` so `waitUntil` progresses legally. If `responses_[id]` was already erased by point 2, return idempotently. |
| **2. Sole admission & irrevocable publish** | `admit_or_publish_tail_before_terminal()` (called by `try_send_terminal` and `pump_channels`) | Check `published_tail_groups_.find(id)` first:<br>• **If already in Step 1 published state (`group.awaiting_http_terminal == true`)**: skip slot check and duplicate `kTailEntered`; attempt commit under real `has_output_capacity(terminal_wire_size)` (Exit B calls `channels_->transmit(owner.handshake, ...)`). If capacity is occupied by other queued frames, stay in `pump_channels()` and retry on next `POLLOUT` without re-emitting `kTailEntered`; `owner.committed` guarantees `101` commits at most once. On commit success, set `group.awaiting_http_terminal = false`: if all `waitUntil` tasks settled during the gap (`group.pending_count == 0`), immediately enqueue the latched paired terminal (`kTailCompleted`) into `outbound_` or `pending_tail_terminals_` and erase `published_tail_groups_[id]`; otherwise anchor `tail_deadline_ns` and enter `kTailActive`.<br>• **If not yet published**: check `candidate_tail_groups_.find(id)` exists with `pending_count > 0`, `!token->http_failed_hard && !state.cancelled && !poisoned_ && !shutting_down_`, eligible terminal kind (ordinary `kResponseEnd`, `101`, or ordinary uncaught exception `kError`; timeout/cancel/hard-termination are never eligible), `effective_tail_timeout_ms > 0`, and `published_tail_groups_.size() < max_active_tails_`.<br>  - **Not eligible**: erase `candidate_tail_groups_[id]`, emit only the HTTP terminal frame (`0` tail frames), and run `finalize_invocation(token, id)` (ordinary failure guarantees exactly one HTTP terminal frame and full orphan cleanup).<br>  - **If `pending_tail_terminals_` is non-empty**: drain `pending_tail_terminals_` first (remain in `kHttpDraining` awaiting `POLLOUT` if insufficient space); never jump ahead with a new `kTailEntered`.<br>  - **Eligible (fast path `40 + S <= max_queued_bytes`)**: once `has_output_capacity(40 + S)` holds, move `candidate_tail_groups_[id]` into `published_tail_groups_[id]`, write `kTailEntered` (40 B) then the HTTP terminal (`S` B), anchor `tail_deadline_ns`, and enter `kTailActive`.<br>  - **Eligible (two-step segmented path, e.g., large-header `101`: `S <= max_queued_bytes < 40 + S`)**: once `has_output_capacity(40)` holds, **immediately and irrevocably** move `candidate_tail_groups_[id]` into `published_tail_groups_[id]` (consuming `1` `max_active_tails_` slot immediately, with `awaiting_http_terminal = true`), emit 40 B `kTailEntered`, set `*step1_published_only = true` (deferring `101`), and let `pump_channels()` execute Step 2 once `S` bytes of capacity are free. |
| **3. Draining / segmented-gap abort** | `expire_requests()` (`14726`) and `cancel_request()` (`14601`) / `handle_channel_cancel()` | Immediately set `token->http_failed_hard = true` and `state.cancelled = true`.<br>• **If still in `candidate_tail_groups_[id]` (unpublished)**: cancel all root `waitUntil` work, erase `candidate_tail_groups_[id]`, emit **`0` tail frames**. For ordinary HTTP without a prior terminal frame under `kCapModuleWorker`, enqueue exactly one `kError` (timeout sets `kErrorFlagTimeout`; local cancel uses `flags = 0, "request canceled"`). For a wire-transmitted upgrade handshake receiving `kChannelCancel`, emit `kChannelAck(ch_id, kind = 1)` (or `kError(kErrorFlagTimeout)` on Worker-side timeout to release the pending handshake); then run `finalize_invocation(token, id)`.<br>• **If already promoted to `published_tail_groups_[id]` with `awaiting_http_terminal == true` (aborted in the segmented `101` Step 1 → Step 2 gap)**: abort `owner.handshake` (never emitting `101`), cancel all root `waitUntil` work, enqueue paired `kTailLifecycle(kTailCancelled)` into `outbound_` / `pending_tail_terminals_`, and erase `published_tail_groups_[id]`. Follow with **`kChannelAck(ch_id, kind = 1)`** when triggered by Host `kChannelCancel(ch_id)`, or **`kError(id, kErrorFlagTimeout)`** when triggered by Worker-side HTTP timeout, guaranteeing every emitted `Entered` has exactly one `Cancelled`, `0` `101` frames, and clean retirement of both Host HTTP and tail claims. |
| **4. Permanent IPC disconnect** | `shutdown()` and Host `CAPSID_EVENT_EXIT` | If IPC closes permanently (`EPIPE`/`EOF`) after Step 1, the Worker stops writing, cleans up locally, and exits. On `CAPSID_EVENT_EXIT` / `CAPSID_CLOSED`, `WorkerExecutor` settles **strictly by ownership** (aligned with `src/host/worker_executor.cc:885–890, 909`):<br>1. Atomically zero Worker-owned mirrors `active_tails_.store(0, std::memory_order_release)`, clear `active_probe_occupancy_ids_` with `active_probe_occupancy_count_.store(0, std::memory_order_release)`, and call `publish_channels(0)`;<br>2. Subtract from `request_claims_` only the Worker-adopted `cleared_inflight = inflight_ids_.size()` (zeroing `inflight_` and clearing `inflight_ids_`), **never forcing `request_claims_ = 0`**;<br>3. Any in-flight `DispatchLease` not yet handed off (tracked in `pending_dispatches_`) keeps its single `release_dispatch()` return right—whether via late `~DispatchLease()` destruction or rejected `submit_begin_from_dispatch()`, both `pending_dispatches_` and `request_claims_` decrement together to `0` (zero `UINT64_MAX` underflow). |

### 4.2 `ctx.waitUntil(value)` Semantics, Pre-Conversion Quota Reservation, and Invocation-Level Counting

1. **Exact validation and pre-conversion quota reservation (preventing single-threaded re-entrancy overflow; aligned with ECMA-262 `PromiseResolve` and QuickJS `quickjs.c:55918–55924`)**:
   - Execute strictly in order:
     - (a) Receiver brand, active token, and owner-generation check (throws `TypeError` without touching quota);
     - (b) `argc < 1` throws `TypeError` without touching quota;
     - (c) **Check and reserve quota before any application-observable Promise conversion**: if `token->wait_until_registered >= kMaxWaitUntilPromisesPerInvocation (64)`, throw `RangeError("ctx.waitUntil limit exceeded")` synchronously (zero conversion, zero mutation); otherwise **immediately increment `token->wait_until_registered++` to reserve the slot** (in-flight reservations count against the `64` cap—so starting at `63`, an outer call reserves slot `64` first, and a re-entrant `ctx.waitUntil()` inside a thenable's `get then()` immediately observes `== 64` and throws `RangeError`, capping admitted registrations strictly at `64`, never `65`);
     - (d) Invoke startup-captured `intrinsic_promise_resolve_(value)` and attach the native settlement callback via `intrinsic_promise_then_` (capturing only `(request_id, owner_generation)`):
       - **Standard throwing getter behavior**: per ECMA-262 `PromiseResolve` (QuickJS `quickjs.c:55918–55924`), a throwing `get then()` on a thenable does **not** throw synchronously; it returns a **rejected Promise** with that error as its reason. If `intrinsic_promise_then_` attaches cleanly, the call is a valid committed registration (retaining the reserved slot, incrementing `pending_count`, and recording `1` `rejected` upon settlement).
       - **True synchronous failure rollback**: only if conversion or attachment itself fails synchronously (e.g., C-level OOM causing `intrinsic_promise_resolve_` or `intrinsic_promise_then_` to return `JS_EXCEPTION`) is **that single reserved slot rolled back (`token->wait_until_registered--`)**, with zero `pending_count` increment, zero candidate/owner-ref leak, and synchronous exception propagation.
     - (e) Upon successful attachment, commit to `candidate_tail_groups_[id]` (or `published_tail_groups_[id]`) and increment `pending_count++` (acquiring `1` `http_token` owner ref only on `0 → 1`).
2. **Eager built-in settlement callbacks and cross-wave persistence**:
   - Settling in any phase immediately increments `token->wait_until_settled++`. Rejections are consumed by the built-in callback, logged via `kLog`, and increment `token->wait_until_rejected++`—never firing `unhandledrejection`, aborting HTTP, canceling sibling `waitUntil` promises, or poisoning the Worker.
   - **Cross-wave persistence**: emptying `candidate_tail_groups_[id]` releases the candidate owner ref and erases the entry silently, while `token->wait_until_registered` / `wait_until_settled` / `wait_until_rejected` remain on `RequestToken` until `finalize_invocation` / `RequestToken::reset()`. Consequently: (a) settling 64 promises before response end empties the table, yet the 65th call still hits `>= 64` and throws `RangeError` while emitting `0` tail frames on HTTP completion; (b) rejecting 1 promise in Wave 1 before `Entered` (emptying the candidate table) and registering 1 promise in Wave 2 that fulfills after `ResponseEnd` emits `kTailEntered(settled=0, rejected=0)` and `kTailCompleted(settled=2, rejected=1)` (cumulative invocation totals); (c) a subsequent request reusing the pooled `RequestToken` starts cleanly from `0`.
3. **Settlement timing branches**:
   - Group in `candidate_tail_groups_` reaches `pending_count == 0`: release candidate owner ref and silently erase entry (preserving `RequestToken` cumulative totals); if no further registration occurs, HTTP commit emits **`0` `kTailLifecycle` frames**.
   - Group in `published_tail_groups_` with `awaiting_http_terminal == true` (settled during segmented `101` gap): latch `pending_terminal_kind = kTailCompleted` (no rollback to zero frames) and emit the paired `kTailCompleted` (carrying invocation-level `wait_until_settled` / `wait_until_rejected`) immediately after Step 2 commits `101`.
   - Group in `published_tail_groups_` with `awaiting_http_terminal == false`: reaching `pending_count == 0` immediately emits paired `kTailLifecycle(kTailCompleted)` and erases the group; hitting `tail_deadline_ns` emits `kTailTimedOut`; shutdown/cancel emits `kTailCancelled`.
4. **Nested registration**: calling `ctx.waitUntil(p2)` during `kTailActive` shares the same `token->wait_until_registered <= 64` cumulative cap and never refreshes or extends `tail_deadline_ns`.

### 4.3 Independent Dual Ownership for `101 WebSocket Upgrade` + `ctx.waitUntil()` and Exact Binding Cancellation

#### 1. Exact Ownership Split for Both `101` Cases

| Tail state at initial `101` admission | Connection owner | Tail owner | Behavior and cleanup contract |
| :--- | :--- | :--- | :--- |
| **A. No unsettled root `waitUntil` and `kTailEntered` never published** (including no `ctx.waitUntil` calls) | Original `http_token` promoted in place to `ConnectionOwner` (existing `v0.4.2` path) | None (`0` tail frames; if `kTailEntered` was published in segmented `101` Step 1 and settled in the gap, emit the latched paired terminal after `101` commits per §4.1 / §5.3) | 100% compatible with existing WebSocket unit tests |
| **B. Unsettled root `ctx.waitUntil()` exists** (including immediate tail rejection due to `tailTimeout == 0` or tail concurrency saturation) | **New independent `conn_origin_token`** (new `generation_C`, `connection_id = channel_id`, `origin_generation = generation_C`, `deadline_ns = 0`) | **Original `http_token`** (`generation_T != generation_C`, `connection_id = 0`, `deadline_ns = tail_deadline_ns`) | Connection events (`open`/`message`/`close`/`error`) and all timers/`fetch`/Binding RPCs/streams/handles created in them bind to `generation_C`. Handshake and `waitUntil` chain timers/`fetch`/Binding RPCs/streams/handles/`kOwnerTailTask` channels bind to `generation_T`. If `tailTimeout == 0` or saturated, `finalize_invocation(http_token, id)` cleans only `generation_T` **without disturbing `conn_origin_token` (`generation_C`)**! |

#### 2. Exact `owner_generation` Cancellation for Binding RPCs, Streams, and Handles (Zero Sentinel Conflict Eliminated; `src/worker_runtime.cc:1503, 5870–5878, 13907–13940, 14437`)

Because `next_token_generation_` initializes to `0` and post-increments, a fresh Worker's **first root request legally receives `generation == 0`**. Therefore, no `0` wildcard sentinel is permitted:

1. Add **`uint64_t owner_generation`** to `PendingBindingCall`, `BindingStream`, and `BindingHandleEntry`, captured at enqueue time:
   - Ordinary HTTP / root tail token (`connection_id == 0`): `owner_generation = token->generation` (legally `0` for the first request);
   - WebSocket connection event token (`connection_id != 0`): `owner_generation = token->origin_generation` (always distinct from `generation_T`, e.g., `1`).
2. Split cleanly into **two separate function families**:
   - **Exact-owner cleanup entries** (called by `finalize_invocation()`, non-tail `erase_response()`, and `close_connection_resources()`):
     - `cancel_binding_calls_for_owner(uint64_t request_id, uint64_t owner_generation)`
     - `teardown_binding_streams_for_owner(uint64_t request_id, uint64_t owner_generation)`
     - `teardown_binding_handles_for_owner(uint64_t request_id, uint64_t owner_generation)`
     - **Uniform exact-match rule**: unconditionally matches `entry.request_id == request_id && entry.owner_generation == owner_generation`, treating `owner_generation == 0` as an ordinary exact generation (never a wildcard).
   - **Full-request teardown entries** (allowed **only** from `enter_poison()` and `begin_graceful_shutdown()`):
     - `cancel_all_binding_calls_for_request(uint64_t request_id)`
     - `teardown_all_binding_streams_for_request(uint64_t request_id)`
     - `teardown_all_binding_handles_for_request(uint64_t request_id)`
3. **First-request bidirectional verification**: On a fresh Worker's first root request (`generation_T = 0`) establishing `101 + waitUntil` (`generation_C = 1`), both sides hold concurrent Binding RPCs, streams, handles, and timers under the same `request_id`: tail timeout cancels only `generation == 0` while the connection side completes once; connection close cancels only `generation == 1` while the tail completes once with `kTailCompleted`.

### 4.4 Active Orphan Cancellation and the 7 `responses_` Assumption Sites

When `kCapModuleWorker` is negotiated, a single entry `finalize_invocation(RequestToken* token, uint64_t request_id)` finalizes the root token (strictly isolated from `conn_origin_token` by `generation`):

1. **Seal state**: `token->phase = kFinalized; token->terminal = true; token->hard_terminated = true; token->tail_active = false; token->deadline_ns = 0;`.
2. **Cancel orphan resources strictly by `token` / `token->generation`**:
   - `tjs_cancel_context_timers(ctx_, resource_matches_exact_token, token)`;
   - `tjs_cancel_context_httpclients(ctx_, resource_matches_exact_token, token)`;
   - `cancel_binding_calls_for_owner(request_id, token->generation)`, `teardown_binding_streams_for_owner(request_id, token->generation)`, `teardown_binding_handles_for_owner(request_id, token->generation)` (exact `owner_generation` matching including `0`; only `enter_poison()` and `begin_graceful_shutdown()` call `*_all_*_for_request(request_id)`);
   - `abandon_tail_channels(request_id, token->generation)`.
3. **Pure-C queued microtask cancellation (strictly aligned with the signed-off `v11.0` four-parameter prototype in [Engine foundation upgrade §4.3](engine-foundation-upgrade.md#43-qjs-cdp-core-split-runtime-owned-hard-unwind-persistent-terminal-stop-integer-atom-diagnostics-and-jsjobentry-subscriber-guard))**: `JS_CancelJobsMatching(JS_GetRuntime(ctx_), matches_job_token, matches_subscriber_token, token)`, matching and single-releasing both `job_ctx` and `subscriber_origin`.
4. **Poison-free reclamation with poison safety net**: release the owner ref and call `request_reclaim(token)`. On normal paths, the next reclaim/GC cycle returns `refs` to `1` and reclaims without triggering `enter_poison()` or disturbing sibling requests.

#### Modification Checklist for the 7 `responses_` Assumption Sites in `src/worker_runtime.cc`

| Source site | Prior behavior (`v0.4.2`) | `v0.5.0` contract |
| :--- | :--- | :--- |
| `worker_runtime.cc:1913` (`run()` exit check) | `!poisoned_ && responses_.empty()` | `!poisoned_ && responses_.empty() && candidate_tail_groups_.empty() && published_tail_groups_.empty() && pending_tail_terminals_.empty()`; `begin_graceful_shutdown()` calls `cancel_all_tails()` first |
| `worker_runtime.cc:1951` (`interrupt_handler`) | Interrupts on `token->deadline_ns` | `kHttpDraining` retains original HTTP `deadline_ns`; `kTailActive` uses `tail_deadline_ns`; CPU-spinning tails use `v11.0` zero-alloc hard unwind and settle as `kTailTimedOut` |
| `worker_runtime.cc:2159` (`promise_scope_can_run`) | Requires `responses_.find(id) != end()` | Returns `true` when `!token->terminal && !token->hard_terminated && (token->phase == kHttpDraining \|\| token->tail_active)` |
| `worker_runtime.cc:3009, 3198` (`reclaim_settled_tokens` / `has_token_needing_gc_reclaim`) | `response_gone` triggers reclaim/poison | Treats `!token->terminal && (token->phase == kHttpDraining \|\| token->tail_active)` as healthy in-flight work, skipping reclaim and poison |
| `worker_runtime.cc:3125, 3137, 3166` (`erase_response`) | Unconditionally cancels Binding calls and `HttpClient` | Skips both when `token && token->tail_active` (handed off to `finalize_invocation()`); non-tail path calls `cancel_binding_calls_for_owner(id, token->generation)`; becomes the sole release point of `ResponseState::token` |
| `worker_runtime.cc:3205, 3278` (`is_timer_idle` / `deadline_timer_callback`) | Checks only `responses_.empty()` and `expire_requests()` | Adds `&& published_tail_groups_.empty() && pending_tail_terminals_.empty()`; tick appends `expire_tails()` and `pump_pending_tail_terminals()` |
| `worker_runtime.cc:10111, 11635` (`enqueue_binding_rpc_call` / `RpcTarget` lease) | Rejects Binding calls when `responses_.find(id) == end()` | Allows Binding RPC when `(token->phase == kHttpDraining \|\| token->tail_active)` and `!terminal && !hard_terminated`, clamping deadlines/leases to `token->deadline_ns` and recording `owner_generation` |

### 4.5 Tail Concurrency Ceiling and Backpressure Policy

- Deterministic per-worker maximum published active tails: $\text{max\_active\_tails} = \min(\max(\text{max\_inflight} \times 2, 16), 1024)$ (counting `published_tail_groups_.size()` only).
- Receiving `kResponseEnd` at the Host releases the HTTP concurrency slot `inflight_`; `GenerationPool::select_best_worker_locked` prefers the healthy Worker with the lowest `(inflight + active_tails)`. Tail saturation safely declines tail admission without crashing or poisoning and immediately cancels the candidate group (`0` tail frames).

---

## 5. FetchRPC v4 Wire Extensions, C ABI v8 Mapping, and Host Pool Lifecycle Integration

### 5.1 Capability Bits, Frame Types, and Frozen C ABI v8 Boundary

| Namespace | Used in `v0.4.2` | `v0.5.0` CDP (signed off) | `v0.5.0` Native Module Worker (this design) |
| :--- | :--- | :--- | :--- |
| FetchRPC v4 capability bits | `bit 0..7` (`1u..128u`) | `bit 8` (`256u`, `kCapInspector`) | **`bit 9` (`512u`, `kCapModuleWorker`)** |
| FetchRPC v4 frame types | `1..28` (`kConnectionLifetime = 28`) | `29..31` (`kInspector*`) | **`32` (`kTailLifecycle = 32`)** |
| `capsid_event_type` | `0..19` (`CONNECTION_LIFETIME = 19`) | No `capsid_event` layout extension | **`20` (`CAPSID_EVENT_TAIL_LIFECYCLE = 20`)** |
| `kError` `flags` | `bit 0` (`kErrorFlagTimeout = 1u`) | — | **Unchanged (`kErrorFlagTimeout = 1u` only; no added or reserved flags)** |

- The internal mask is `0x7ffu` including Worker memory bit 10. `kCapModuleWorker` is independent of A2, the inspector and that memory extension.
- `CAPSID_ABI_VERSION` remains `8u`, and `capsid_worker_config` and `capsid_event` byte layouts remain frozen. `capsid_protocol_options` carries a compact native `const capsid_module_worker_options*` via its existing bidirectional `struct_size` + `descriptor_version == 2u` (containing only `tail_timeout_ms`, `max_active_tails`, and the `binding_env_entries` array, deep-copied synchronously; `descriptor_version == 1u` remains 100% compatible).

### 5.2 Compact Native `kHello` Module Worker Extension Wire Format

Appended if and only if `kCapModuleWorker` is set in `capabilities`, immediately after the optional 52-byte A2 extension and before the optional Worker memory extension and mandatory 8-byte capability tail (all little-endian; **no profile, date, flags, or loader fields**):

```text
[ startup payload (variable) ]
[ optional A2 limits extension (52 bytes, iff kCapChannelLayoutA2 set) ]
[ optional Module Worker extension (iff kCapModuleWorker set): ]
  u32   ext_size                       // Extension body size in bytes (<= 8192; checked at deploy & decode)
  u16   ext_version                    // Must be 1
  u16   reserved16                     // Must be 0
  u32   tail_timeout_ms                // 0 ..= 30000 (0 disables tail extension)
  u32   max_active_tails               // 1 ..= 1024
  u16   binding_env_count              // 0 ..= 64 (sparse explicit alias list: only Bindings with explicit envName, sorted by binding_id ascending)
  repeat binding_env_count:
    u16 binding_id_len                 // 1 ..= 63 (must match a loaded Binding ID; no duplicates or unknown IDs)
    u8[] binding_id_bytes
    u16 env_name_len                   // 1 ..= 256 (environment-name syntax; forbids "__proto__" and duplicate aliases)
    u8[] env_name_bytes
[ mandatory 8-byte v4 capability tail: u32 capabilities, u32 reserved(0) ]
```

- **Sparse explicit alias rule (compatible with hyphenated Binding IDs like `foo-bar`)**: `binding_env_entries` **encodes only Bindings that explicitly declared `envName`** (e.g., mounting an unaliased `foo-bar` alongside an aliased `sqlite → DB` encodes only `binding_env_count = 1` with `("sqlite", "DB")`). After all `kLoadBinding` frames finish, the Worker verifies that `binding_env_entries` has no duplicate `binding_id`, no duplicate `env_name`, and every `binding_id` belongs to the loaded Binding set (rejecting fail-closed before `kReady` otherwise). Remaining loaded Bindings mount under their raw `binding_id` (e.g., `env["foo-bar"]`), followed by the unified `env` key collision check. `effective.json`'s `"bindingsEnvNames"` still emits the full effective map (e.g., `{"foo-bar":"foo-bar","sqlite":"DB"}`).
- `src/ipc_validation.cc:915` slices strictly by `kHelloA2ExtensionTotalSize` (52 B) before decoding the Module Worker extension. Negotiating `kCapModuleWorker` requires `max_queued_bytes >= 4096` and retains baseline `hello_payload_size <= 65536` and `24 + hello_payload_size <= max_queued_bytes` (`src/client.cc:1633–1634`, `src/ipc_validation.cc:947`).
- Whenever the Host requests `kCapModuleWorker` in `kHello`, the Worker's `kReady` must echo `kCapModuleWorker`; otherwise startup fails closed.

### 5.3 `kTailLifecycle (32)`, Deadlock-Free Segmented Commit, C Client ID-Reuse Guard, and C ABI v8 Event Mapping

**Frame format (Worker → Host only; `type = 32`, `flags = 0`, `request_id = root_request_id > 0`, fixed `16`-byte payload, total `40` bytes)**:

| Offset | Size | Field | Semantics and constraints |
| :--- | :--- | :--- | :--- |
| `0` | `1` | `u8 event_kind` | `1 = kTailEntered`, `2 = kTailCompleted`, `3 = kTailTimedOut`, `4 = kTailCancelled` |
| `1` | `3` | `u8 reserved[3]` | Must be all `0` |
| `4` | `4` | `u32 active_tails_total` | Post-update `published_tail_groups_.size()` when constructing this frame (`>= 1` for `kTailEntered`) |
| `8` | `4` | `u32 settled_count` | Cumulative settled `waitUntil` count for this root request (`0` for `kTailEntered`) |
| `12` | `4` | `u32 rejected_count` | Cumulative rejected `waitUntil` count for this root request (`0` for `kTailEntered`; always `<= settled_count`) |

#### 1. Deadlock-Free Combined Capacity and Two-Step Segmented Commit

- **Effective `kError` payload cap when accompanied by tail admission**: `min(kMaxPayloadSize, max(0, max_queued_bytes - 24 - 40))` (`4,032 B` for a `4,096 B` queue, guaranteeing `40 + 24 + 4,032 = 4,096 B` atomic single-shot enqueue). Ordinary uncaught failures still emit exactly one HTTP terminal frame and propagate the error under existing rules.
- **Large-header `101` (`S <= max_queued_bytes < 40 + S`) two-step irrevocable commit** (via the unified §4.1 entry and `pump_channels()`): drain `pending_tail_terminals_` first if non-empty; Step 1 emits 40 B `kTailEntered` and irrevocably moves the group to `published_tail_groups_` (consuming a slot with `awaiting_http_terminal = true`); Step 2 retries `channels_->transmit(owner.handshake, ...)` in `pump_channels()` once `has_output_capacity(S)` holds (`owner.committed` guarantees `101` commits once). If root `waitUntil` settles during the gap, latch `pending_terminal_kind = kTailCompleted` and emit `Entered → 101 → Completed` after `101` commits. If aborted in the gap, never emit `101`, emit `kTailCancelled` first, and follow with `kChannelAck(ch_id, kind = 1)` (on Host `kChannelCancel`) or `kError(kErrorFlagTimeout)` (on Worker timeout) to retire Host HTTP claims. On permanent IPC disconnect, Host `CAPSID_EVENT_EXIT` zeroes `active_tails_` / `active_probe_occupancy_count_` and subtracts only adopted `inflight_ids_.size()`.

#### 2. Frozen C ABI v8 `capsid_event` Mapping, Dual-Path Local Cancel Retirement Table, and Active-Tail `request_id` Reuse Guard

The C client (`src/client.cc`) adds `std::unordered_set<uint64_t> active_tail_ids` and **`FlatU64Map<PendingCancelState> pending_cancel_requests`** (retaining original `deadline`, `observed_watchdog_deadline`, and optional `upgrade_channel_id`; cleared on `CAPSID_EVENT_EXIT` / `destroy`):

- On `kTailLifecycle(kTailEntered)`: verify `kCapModuleWorker` was negotiated, payload is valid, and `request_id` is not already in `active_tail_ids` (duplicate `Entered` returns `CAPSID_PROTOCOL_ERROR`); insert into `active_tail_ids` (never dropped even if `request_id` is in `pending_cancel_requests`).
- On `kTailLifecycle(kTailCompleted | kTailTimedOut | kTailCancelled)`: verify `request_id` is in `active_tail_ids` (unknown ID returns `CAPSID_PROTOCOL_ERROR`); erase from `active_tail_ids`.
- **Negotiated `app-v3` dual-path local cancel, upgrade channel barrier, and watchdog preservation**: when canceling with `kCapModuleWorker` negotiated: (a) **`offset == 0` zero-byte withdrawal**: erase directly from `worker->requests` without adding to `pending_cancel_requests` (if `upgrade_channel_id != 0`, call `channel_registry.teardown_channel(upgrade_channel_id, CAPSID_CANCEL_REASON_LOCAL)` once to release the local channel slot while preserving `last_channel_id_`; `0` request frames, `0` cancel frames, no peer ACK, `withdrawn_locally = true`; same `request_id` and channel capacity are reusable immediately while new channels allocate strictly increasing `channel_id`); (b) **Ordinary HTTP `offset >= 1` wire-transmitted**: finish the first frame, append `kCancel(id)`, move `id` with its original hard deadline into `worker->pending_cancel_requests` (`withdrawn_locally = false`), continue `EAGAIN` watchdog scanning, and erase/surface upon consuming the peer's deterministic HTTP terminal (`kResponseEnd` / `kError`); (c) **WebSocket upgrade handshake `offset >= 1` wire-transmitted**: finish the first frame, send **`kChannelCancel(upgrade_channel_id, CAPSID_CANCEL_REASON_LOCAL)`** (`src/client.cc:3422–3425`), move `id` (with original hard deadline and `upgrade_channel_id`) into `worker->pending_cancel_requests` and call `remember_canceled_request(worker, id)`; validate and suppress any crossing `101` to `CAPSID_EVENT_NONE` (`src/client.cc:1043–1056`); on terminal **`kChannelAck(upgrade_channel_id, kind = 1)`**, disassociate the handshake, erase `pending_cancel_requests[id]`, and surface `CAPSID_EVENT_CHANNEL_ACK` (`kind = 1`) so `WorkerExecutor` retires the HTTP claim via `canceled_upgrade_request_by_channel_[ch_id]` and `inflight_ids_.erase(id) == 1`. (`app-v2` retains immediate-erasure semantics unchanged.)
- **Forbid `request_id` reuse across wire-transmitted retirement and active tails**: `capsid_worker_begin_request` and `capsid_worker_begin_bodyless_request` must check `worker->requests.contains(id) || worker->pending_cancel_requests.contains(id) || worker->active_tail_ids.count(id) != 0`, returning **`CAPSID_INVALID_ARGUMENT`** (`"request_id is retiring or has an active tail"`) on hit. Worker `begin_request()` also asserts `published_tail_groups_.find(frame.request_id) == end()`, failing with protocol error on violation.

Valid `kTailLifecycle` frames populate the frozen `capsid_event` struct as follows (paired with helper `capsid_tail_lifecycle_decode()`):

| `capsid_event` field | Exact assignment |
| :--- | :--- |
| `event->type` | `CAPSID_EVENT_TAIL_LIFECYCLE` (`20`) |
| `event->request_id` | `frame.request_id` (`root_request_id > 0`) |
| `event->status` | `event_kind` (`1=ENTERED, 2=COMPLETED, 3=TIMED_OUT, 4=CANCELLED`) |
| `event->flags` | `0u` |
| `event->credit` | `active_tails_total` (`uint32_t`, mirroring `CAPSID_EVENT_CONNECTION_LIFETIME`'s `event->credit` convention) |
| `event->payload` | Borrowed 16-byte raw little-endian payload (valid until the next `capsid_worker_next_event`) |

```c
#define CAPSID_TAIL_LIFECYCLE_VERSION 1u
#define CAPSID_TAIL_EVENT_ENTERED   1u
#define CAPSID_TAIL_EVENT_COMPLETED 2u
#define CAPSID_TAIL_EVENT_TIMED_OUT 3u
#define CAPSID_TAIL_EVENT_CANCELLED 4u

typedef struct capsid_tail_lifecycle {
    uint32_t struct_size;
    uint32_t version;
    uint32_t event_kind;
    uint32_t active_tails_total;
    uint32_t settled_count;
    uint32_t rejected_count;
} capsid_tail_lifecycle;

capsid_result capsid_tail_lifecycle_decode(const capsid_event* event,
                                           capsid_tail_lifecycle* out,
                                           uint32_t caller_size);
```

- **Host `WorkerExecutor::is_idle()` gap-free coverage, pre-filter probe routing, per-ID probe occupancy, and exit ownership settlement**: `WorkerExecutor::handle_worker_protocol_event()` consumes `CAPSID_EVENT_TAIL_LIFECYCLE` **before** the probe filter (`worker_executor.cc:1341`), atomically updates `active_tails_.store(event.credit, std::memory_order_release)`, and wakes `GenerationPool::pump_loop`. Ordinary requests release `request_claims_` once on Path A zero-byte withdrawal (`withdrawn_locally == true`) or on consuming the deterministic HTTP terminal ordered after `kTailEntered`. Wire-transmitted canceled upgrade handshakes release `request_claims_` once via `canceled_upgrade_request_by_channel_[ch_id]` and `inflight_ids_.erase(id) == 1` on terminal `CAPSID_EVENT_CHANNEL_ACK` (`kind = 1`) (or racing non-`101` terminal/`EXIT`). Probes release their ID from `active_probe_occupancy_ids_` on non-admission (non-`CAPSID_OK`), Path A zero-byte withdrawal, or exact `event.request_id` HTTP terminal match (late events from older probes never clear newer probes). `is_idle()` requires `request_claims_ == 0 && connection_owners_ == 0 && active_tails_ == 0 && active_probe_occupancy_count_.load(std::memory_order_acquire) == 0`. On `CAPSID_EVENT_EXIT` / `CAPSID_CLOSED`, zero `active_tails_`, `active_probe_occupancy_ids_` / `active_probe_occupancy_count_`, `canceled_upgrade_request_by_channel_`, and `publish_channels(0)`, while deducting only adopted `inflight_ids_.size()` from `request_claims_` (preserving each in-flight `DispatchLease`'s single `release_dispatch()` return).
- **`kOwnerTailTask = 5` channel authorization (`src/channel_registry.cc:244`)**: allow `owner_kind == kOwnerTailTask` dials when `kCapModuleWorker` is negotiated; reject with `reason = 0` otherwise.

### 5.4 Fixed Little-Endian Wire Test Vectors (Locked in Protocol Unit Tests)

- **Vector M1 (Worker → Host, `kTailLifecycle = 32`, `kTailEntered = 1`, `request_id = 42 (0x2a)`, `active_tails_total = 1`, `settled = 0`, `rejected = 0`, `payload_len = 16 = 0x10`, total `40` bytes)**:
  - 24B Header: `57 52 54 43  04 00  20 00  00 00 00 00  2a 00 00 00 00 00 00 00  10 00 00 00`
  - 16B Payload: `01 00 00 00  01 00 00 00  00 00 00 00  00 00 00 00`
- **Vector M2 (Worker → Host, `kTailLifecycle = 32`, `kTailCompleted = 2`, `request_id = 42 (0x2a)`, `active_tails_total = 0`, `settled = 3`, `rejected = 1`, `payload_len = 16 = 0x10`, total `40` bytes)**:
  - 24B Header: `57 52 54 43  04 00  20 00  00 00 00 00  2a 00 00 00 00 00 00 00  10 00 00 00`
  - 16B Payload: `02 00 00 00  00 00 00 00  03 00 00 00  01 00 00 00`
- **Vector M3 (Host → Worker, native `kHello` Module Worker Extension block, `ext_version = 1`; config mounts unaliased `foo-bar` plus explicit alias `sqlite → DB`, so sparse wire encoding carries only `binding_env_entries = [("sqlite", "DB")]` and final assembled `env` keys are `{"foo-bar", "DB"}`: `tail_timeout_ms = 30000 (0x7530)`, `max_active_tails = 128 (0x80)`, `ext_size = 26 = 0x1a`, total extension block `30` bytes)**:
  - 4B `ext_size`: `1a 00 00 00`
  - 26B Body: `01 00 00 00 30 75 00 00 80 00 00 00 01 00 06 00 73 71 6c 69 74 65 02 00 44 42`

---

## 6. Orthogonality with the Signed-Off `v11.0` Engine Upgrade and CDP Debugger Design

| Intersection | Signed-off `v11.0` Engine Upgrade & CDP contract | Native Module Worker integration contract (zero conflict) |
| :--- | :--- | :--- |
| **FetchRPC v4 capabilities & frame IDs** | `kCapInspector = 1u << 8 (256u)`, frames `29..31` | `kCapModuleWorker = 1u << 9 (512u)`, frame `32`; orthogonal composition |
| **Debugger pause clock shifting** ([Single-worker CDP debugger §7.4.5](../debugger/single-worker-cdp.md#745746-cpu-profiler-clock-shifting-enqueued-subscriber-guard-pooled-token-reset-and-disjoint-call-id-spaces)) | Saturating shift of `ResponseState`, `RequestToken`, Binding leases, and channel clocks on resume | Simultaneously saturating-shifts `tail_deadline_ns` for every group in `published_tail_groups_` so breakpoint pauses never cause spurious tail timeouts |
| **Four-step isolated hard unwind** ([Single-worker CDP debugger §7.4.6](../debugger/single-worker-cdp.md#745746-cpu-profiler-clock-shifting-enqueued-subscriber-guard-pooled-token-reset-and-disjoint-call-id-spaces)) | Unique `rt->hard_unwind_active != 0` consumer, `JS_ConsumeHardUnwindException`, 4-arg `JS_CancelJobsMatching`, `JS_JOB_UNWIND_CONTINUE` | `kTailActive` timeout or CDP `op = 4` termination reuses the identical four-step flow, settling that tail (`kTailTimedOut`/`kTailCancelled`) while sibling requests continue unimpaired |
| **Pooled `RequestToken::reset()`** | Resets `hard_terminated = false` and detaches old `PromiseCreationScope` | Also resets `phase = kHttpActive`, `tail_active = false`, `http_failed_hard = false`, `wait_until_registered = 0`, `wait_until_settled = 0`, `wait_until_rejected = 0`; `ExecutionContext` never holds a reusable raw `RequestToken*` |
| **Performance and memory-density baseline** | Zero throughput or memory-density regression vs. qualified `v0.4.3` with `--inspect` disabled | Measured per schema: (1) `capsid/app-v2` adds zero heap allocations and zero wire frames vs. qualified `v0.4.3`; (2) native `capsid/app-v3` adds only one ~48 B native `ExecutionContext` per request (zero closures), with zero resident entries in `candidate_tail_groups_` / `published_tail_groups_` and `0` `kTailLifecycle` frames whenever no unsettled root `waitUntil` exists at initial admission and `kTailEntered` was never published |

---

## 7. Staged Implementation Roadmap and Permanent Regression Gates

| Stage | Core deliverables | Permanent regression exit criteria |
| :--- | :--- | :--- |
| **Stage M0** *(0.5d)* | Prerequisite qualified `v0.4.2` baseline ([Platform resource limits](../host/platform-resource-limits.md)); `capsid/app-v3` (`request.tailTimeout`, `bindings.<id>.envName` only) and `host-v2` (`defaults/maximums.request.tailTimeout`); unified `env`/Binding collision check; `CapabilityPolicy` `allow_injected_env`; `app-v3` dual digests and triple fail-closed `kHello` size check | **[G-MW-ConfigAndIdentity]** Anchored to qualified `v0.4.2` (which owns privileged kernel evidence): validate and compile both `app-v2` and `app-v3` from the §2.2 shared legal `capsid/host-v2` envelope (`"isolation":{"mode":"strict"}`), verifying: (a) explicit-resource Fixture A (`app-v3` `385 B` `sha256:4fd61492707442b3ae28fe7879444fc6b11afeb2bd5a950b661e094f55ab3d6a`, `v2` projection `328 B` `sha256:309d16079fe2ceef2ac6e61fbd286d2cf1e54ea5b3adf3f096751ef376f1e4e8`); (b) all-omitted zero-sentinel Fixture B (`app-v3` `356 B` `sha256:1cd6d31921be1b7fb80a5ec979c660413c5aa1098959fd6bbca794bc6e9a5649`, `v2` projection `312 B` `sha256:2ceb89142d45878c2921b04133e2889f8253b87617dd3041fa136cd13dd500bd`); (c) Host setting only `maximums.worker` still resolves per `v0.4.2`; `app-v2` `app_config_digest` remains stable and changing `runtime_compatibility_id` produces a new Generation; explicit vs. inherited equal `tailTimeout` yields identical `effective_digest` and distinct `app_config_digest`; `ext_body_size == 8192 B` passes, `8193 B` fails, and a `4096 B` queue rejects `> 4072 B` full `kHello` |
| **Stage M1** *(0.75d)* | FetchRPC v4 `kCapModuleWorker (512u)`, compact native `kHello` extension codec (sparse explicit alias list + startup rejection of duplicate/unknown `binding_id`, exact slicing at `ipc_validation.cc:915`), `kTailLifecycle (32)`, `capsid_protocol_options` v2, `CAPSID_EVENT_TAIL_LIFECYCLE (20)` + `capsid_tail_lifecycle_decode()`, C client `pending_cancel_requests` (with original hard-deadline watchdog and `upgrade_channel_id` link) + `active_tail_ids` dual reuse guard and ordinary/upgrade cancel dual-path disposition, `ChannelRegistry` `kOwnerTailTask` allowlist | **[G-MW-WireAndAbi]** All 3 fixed wire vectors (`M1` 40 B, `M2` 40 B, `M3` 30 B covering unaliased `foo-bar` + aliased `sqlite→DB`) round-trip cleanly; negative controls verify fail-closed startup rejection on duplicate or unknown `binding_id`; `kError` retains only `kErrorFlagTimeout = 1u`; C ABI v8 `descriptor_version == 1` compatibility and `descriptor_version == 2` full readback of `capsid_event` and `capsid_tail_lifecycle_decode()`; while a tail is active after HTTP End or a wire-transmitted ordinary/upgrade cancel is still retiring, reusing `request_id` via either `capsid_worker_begin_request` or `capsid_worker_begin_bodyless_request` fails with `CAPSID_INVALID_ARGUMENT` (zero-byte withdrawal immediately frees the request and channel capacity slot, allows immediate `request_id` reuse, and allocates strictly monotonic `channel_id` for new channels; `app-v2` preserves `test_p0_integration.cc:223–227` immediate-reuse compatibility) |
| **Stage M2** *(0.75d)* | Native `capsid/app-v3` dual-form entry resolution (`export default { fetch(request, env, ctx) }` preserving `this` + `export function fetch(request, env, ctx)`); recursively frozen `env_` (including facade method functions and `env["foo-bar"]`); prototype-frozen, instance-extensible `ExecutionContext` (`waitUntil` only) and unified 3-argument C++ fast-path / JS slow-path dispatch | **[G-MW-NativeEntryAndCtx]** Using a **minimal native `capsid/app-v3`** (no compatibility date, no flags, no vendor imports), send **bodyless `GET` and bodied `POST`** to both `export default { fetch }` (asserting `this === defaultExport`) and `export function fetch`: observe authorized Bindings (both `envName` and raw `<id>` such as `env["foo-bar"]`), `env_req1 === env_req2`, `Object.isFrozen(env) && Object.isFrozen(env.DB) && Object.isFrozen(env.DB.query) === true`, independent extensible `ctx` (`ctx_req1 !== ctx_req2`, `globalThis.ExecutionContext === undefined`, `ctx.constructor.name === "ExecutionContext"`, `navigator.userAgent === "capsid-runtime"`); stale/cross-request `ctx` throws `TypeError` |
| **Stage M3** *(1.5d)* | Four-state machine, `RequestToken` invocation-level `waitUntil` counters and pre-conversion quota reservation, segregated `candidate_tail_groups_` / `published_tail_groups_` / `pending_tail_terminals_` tables (with cross-`request_id` FIFO barrier), unified admission entry (`try_send_terminal` + `pump_channels`), `4,032 B` error truncation and large-header `101` two-step irrevocable commit (including gap cancel `kChannelAck` / timeout `kError` retirement), dual-branch `101` owner split and channel-scoped cancel barrier, zero-sentinel-free `*_for_owner(id, owner_generation)` + `*_all_*_for_request(id)` families, 4-arg `JS_CancelJobsMatching` orphan cleanup, and all 7 `responses_` sites | **[G-MW-WaitUntilLifetimeAndBackpressure]** (1) Starting at `63` registrations, synchronously re-enter `ctx.waitUntil` inside a thenable's `get then()` → outer call already reserved slot `64`, inner call throws `RangeError` synchronously, final admitted total is strictly `64`, never `65`; (2) separately verify a throwing `get then()` (produces a rejected Promise per ECMA-262, attaches cleanly, counts `1` slot and `1` rejection) vs. a true synchronous attachment failure (rolls back only that reserved slot, zero candidate leaks); (3) after 64 settled promises in one request, the 65th throws `RangeError` and HTTP end emits `0` tail frames; two-wave single request (Wave 1 rejects 1 before `Entered` emptying table; Wave 2 registers 1 fulfilling after `ResponseEnd`) emits `Entered(0, 0)` and `Completed(2, 1)`; pooled token reuse starts from `0`; (4) zero-tail fast path, `tailTimeout: "0s"` suppression, backpressure branches, and ordinary exception/timeout/cancel single HTTP terminal + tail cleanup.<br>**[G-MW-Segmented101AndError]** Under `max_queued_bytes = 4096`, verify `4032 B` error truncation and `4080 B` large-header `101` in the Step 1 → Step 2 gap: (1) root `waitUntil` settles normally → `Entered → 101 → Completed` (`101` commits once); (2) Host gap cancel via `kChannelCancel` → `Entered → Cancelled` + `kChannelAck(kind = 1)` with `0` `101` frames, or Worker gap timeout → `Entered → Cancelled` + `kError(kErrorFlagTimeout)` with `0` `101` frames, retiring both HTTP and tail claims to `0`; (3) sibling request competing for the last `max_active_tails_` slot is rejected; (4) queue-full retry recovers cleanly.<br>**[G-MW-UpgradeOwnerSplitAndCancel]** (1) On a **fresh Worker's first root request (`generation_T == 0`, connection `generation_C == 1`)** running `101 + waitUntil` with concurrent Binding RPCs, streams, handles, and timers on both sides under the same `request_id`, terminate each side first in turn and assert only that side cancels while the other completes once and all resources reach `0`; also verify `tailTimeout == 0` cleans only `generation_T` without affecting the connection. (2) **Extend `tests/test_worker_websocket.cc:873–902` to negotiated `app-v3`**: (a) **upgrade `offset == 0` zero-byte withdrawal** (demonstrated with `(req=5, ch=4)`: single release of HTTP claim and local channel capacity slot, `0` request/cancel frames on the wire, no peer ACK; same `request_id` and channel capacity are reusable immediately while the monotonic high-water mark stays intact: `begin_upgrade(5, 4) == CAPSID_PROTOCOL_ERROR` and `begin_upgrade(5, 5) == CAPSID_OK`); (b) **cancel before `101`** and **crossing `101` (no tail)** (exactly 1 `CAPSID_EVENT_CHANNEL_ACK` `kind = 1`, zero canceled upgrades surfaced, single HTTP claim release, subsequent healthy HTTP returns `200`); (c) **crossing `101` with controlled published `waitUntil`** (`kTailEntered` arrives first, crossing `101` is validated and suppressed, `kChannelAck(kind = 1)` closes only the connection, releases HTTP claim, and disassociates the handshake while the tail keeps `active_tails_ >= 1` until `kTailCompleted`, serving subsequent HTTP requests normally with single-shot accounting on every counter) |
| **Stage M4** *(1.0d)* | `WorkerExecutor::active_tails_` / `active_probe_occupancy_ids_` and `is_idle()` event-boundary integration, `CAPSID_EVENT_TAIL_LIFECYCLE` routed before probe filter, negotiated `app-v3` dual-path local cancel and watchdog preservation, ownership-based `CAPSID_EVENT_EXIT` settlement, `GenerationPool` draining/scale-to-zero/eviction integration, and CDP pause clock shifting + `op = 4`/`op = 5` coordination | **[G-MW-LocalCancelDualPathAndWatchdog]** On a single live Worker with both `kCapModuleWorker` and `kCapInspector` enabled: (1) **first-write blocked `offset == 0` withdrawal**: `0` request frames, `0` `kCancel` frames, `0` handler invocations, immediate HTTP claim return, and successful ID reuse across separate runs of `begin_request` and `begin_bodyless_request`; (2) **partial first-write `offset >= 1` cancel**: block Host read side then cancel locally; stays `is_idle() == false` and both begin APIs reject reuse until released; after release, protects in-flight tail until completion, then reuses ID with a distinguishable response; (3) **pre-publish cancel and peer exit (`EXIT`)**; (4) **wire-transmitted cancel against a wedged peer**: verifies `pending_cancel_requests` preserves the original hard-deadline watchdog and kills the Worker on deadline to reclaim counts; (5) preserves `app-v2` control and cross-`request_id` `pending_tail_terminals_` FIFO ordering.<br>**[G-MW-HealthProbeTail]** Sequentially on the same live Worker: (1) probe admission failure (`WOULD_BLOCK`) → zero stranded occupancy, Worker remains healthy; (2) wire-transmitted probe timeout overlapping a newer probe → old probe's late terminal never clears the newer probe's occupancy; (3) healthy `200` probe registering a gated `ctx.waitUntil` → healthy HTTP verdict recorded, kept open across pool drain check (`is_idle() == false`), released to emit single `kTailCompleted` and return to idle; plus zero-tail probe control.<br>**[G-MW-ExitDispatchLeaseOwnership]** Exercise a `DispatchLease` across `CAPSID_EVENT_EXIT` on both (1) late `~DispatchLease()` destruction and (2) post-exit rejected `submit_begin_from_dispatch()`, asserting `active_tails_ == 0`, `active_probe_occupancy_count_ == 0`, `inflight_ == 0`, and after lease return `pending_dispatches_ == 0` and `request_claims_ == 0` (never wrapping to `UINT64_MAX`) |
| **Stage M5** *(1.0d)* | Full native end-to-end and ASan/UBSan/TSan stress suites, same-machine A/B throughput and memory-density benchmarks against qualified `v0.4.3`, locked `workerd v1.20261010.1` differential fixture recorded as portability evidence, and docs/data audit sign-off | **[G-MW-NativeContractAndPerf]** Gates Capsid's native Module Worker contract directly (zero throughput or memory-density regression vs. qualified `v0.4.3` on both `app-v2` and zero-tail `app-v3`); zero sanitizer leaks or races; `workerd` differential fixture records explicit portability differences (recursively frozen `env`, native `navigator.userAgent`, no `passThroughOnException`, no `workerLoaders`); `tests/audit-current-docs.mjs` and `refresh-documentation-data.py --check` green |
