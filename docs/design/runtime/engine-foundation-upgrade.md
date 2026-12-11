# Runtime Foundation Upgrade (`txiki.js v26.11.0` + `quickjs-turbo` `1188f5e7`)

> **Status**: Delivered in `v0.5.0` (signed-off engineering design `v11.0`, 2026-12-04).  
> **Repository baseline**: `rowanellis-113/capsid` `v0.4.3` (`12d5a3139334c518881ae8befeef8ad6105f8d85`, C ABI `v8`, FetchRPC wire `v4`, Web standards default profile with frozen `CAPSID-WORKERD-v1.20261010.1-default-v2` differential archive).  
> **Pinned upstream targets**: `txiki.js` `v26.11.0` (`5133e8a48d57`), `quickjs-turbo` `1188f5e758e4` (`v0.17.0-turbo.9-28-g1188f5e`), `libwebsockets` (`ac23cae706b9`).  
> **Consolidated `v0.5.0` patch stack**: Historical 81-patch references (`0012`, `0015`–`0017`, `0030`, `0050`, `0055`, `0062`, `0080`, `0081`) below refer to the pre-consolidation baseline; in `v0.5.0` they live in `patches/txiki/0001..0009` (`0001`–`0004` QuickJS/async-context/microtasks, `0005` restricted build & module gates, `0006` EventTarget/Fetch brand bridge, `0007` WASM, `0008` LWS H1/H2, `0009` HttpClient pre-resolve & two-tier policy pool), and `src/tjs.h` / `src/vm.c` / `src/mod_*.c` paths refer to `vendor/txiki.js/src/`.  
> **Companion & related docs**: [Single-worker CDP debugger](../debugger/single-worker-cdp.md) · [Module Worker runtime](module-worker-runtime.md) · [Runtime architecture](runtime-architecture.md) · [Host architecture](../host/host-architecture.md) · [Binding RPC v2](../bindings/rpc-v2.md) · [FetchRPC v4](../../reference/protocol/fetchrpc-v4.md).

---

## 0. Sign-Off Baseline and Design Principles

This document locks the engineering specification for upgrading Capsid's restricted worker runtime to `txiki.js v26.11.0` and `quickjs-turbo` `1188f5e758e4` (`v0.17.0-turbo.9-28-g1188f5e`) and integrating a loopback-only, single-worker Chrome DevTools Protocol (CDP) developer debugger.

Every design decision follows the repository's core principles:

- Remove obsolete interfaces, superseded patches, and dead compatibility shims outright rather than layering fallback paths.
- Choose the simplest sound implementation that holds up over time; address root causes directly in the engine, overlay, and transport layers rather than deferring known races.
- Build and qualify in vertical stages (`Stage 0` through `Stage 7`) with permanent, automated regression gates for every reviewed invariant.

### Locked Invariants Across Independent Design Sign-Off

The following contracts were audited and locked prior to implementation:

1. **Two-phase readiness and watchdog suspension**: Separate inspector-ready (`kInspectorReady`) from application-ready (`kReady`) so `--inspect-brk` / `--inspect-wait` attach waits never trip the host startup timeout.
2. **Serverless `qjs-cdp-core` split**: Physically separate `qjs-cdp-core` from `cdp-server.c` so `capsid-worker` links zero listener socket or debugger-thread symbols under both LTO and non-LTO builds across all target platforms (7 native release archives across Linux `gnu`/`musl`, macOS, and Windows).
3. **Loopback security boundary**: Bind only loopback (`127.0.0.1`, `[::1]`, `localhost`), validate `Host` and `Origin` (blocking DNS rebinding and CSWSH), require CSPRNG UUIDv4 target paths, and reserve dedicated unblock-command quota so frontend WebSocket reads never silently stall.
4. **Dual-key HTTP/2 pooling and RFC 9113 `SID 1` accounting**: Partition `lws_vhost` by `(caller_policy_scope_id, tls_config_fingerprint)`, independently match normalized Authority (`cli_hostname_copy`) and `0030`-authorized numeric IP (`cli_authorized_ip`) plus live peer IP across early-return and handoff paths, and defer `highest_sid_opened` updates on client pre-bound streams until wire `HEADERS` transmission.
5. **Production-bounded `EventSource` and dual-brand `Request`/`Response`**: Tie `EventSource` cleanup to response production finality with a `1 MiB` per-event cap; preserve `HttpObjectSlot` (Brand 1) as the public boundary and adapt internal `VendorResponse` (Brand 2) directly via upstream `takeBodyStream`.
6. **Three-lane IPC scheduling, pre-flush shutdown, and explicit consumption accounting**: Run first-time shutdown preparation in `WorkerExecutor::pump_io()` (`src/host/worker_executor.cc`) strictly before the turn's first `batch_flush()`, withdraw `offset == 0` requests in full while finishing `offset >= 1` frames, unblock paused workers via dedicated `op = 5` (`kShutdownPrepare`), track `8 MiB / 1,024`-frame inflight windows via cumulative `op = 14` (`kRuntimeConsumptionAck`), and eliminate belated deferred `op = 3` pause re-emission.
7. **Runtime-owned OOM-proof zero-callback hard unwind and persistent terminal stop**: Pre-allocate a prototype-null uncatchable `rt->oom_interrupt_error` (explicitly initialized to `JS_UNINITIALIZED` in `JS_NewRuntime2` and published only after full staged construction in `JS_NewContextRaw`), gate `on_hard_unwind` strictly on `rt->hard_unwind_active != 0` (never matching app-thrown `InternalError`), short-circuit `build_backtrace` (`Error.prepareStackTrace` delta `== 0`), handle tagged integer `JSAtom` filenames and UTF-8 codepoint-boundary truncation with full-name FNV-1a64 digests, propagate `JS_JOB_TERMINAL_STOP (-2)` into persistent `TJS_StopRuntimeMicrotasks(qrt)` (`qrt->microtasks_stopped = true` + stopped `prepare`/`check`/`idle` handles), preserve `JSJobEntry::subscriber_origin` across queueing for untagged module Promises, reset `RequestToken::hard_terminated = false` in `RequestToken::reset()`, and partition ordinary vs. synthetic Binding `call_id` spaces by bit 63.
8. **Four-class observable heap-snapshot memory ledger**: Separate fresh allocations, explicit dual-table hash rebuilds, contiguous array growth (in-place net delta vs. observable relocating coexistence), and failed/shrink resizes.

---

## 1. Production Architecture Context and Hard Invariants

Based on `rowanellis-113/capsid` `v0.4.3` (`12d5a313`), this design preserves six non-negotiable invariants:

1. **Multi-process host/worker isolation**:
   - **`capsid-host`** (C++20, Boost.Asio + OpenSSL 3.5 + c-ares 1.34): Sole owner of inbound listening ports (HTTP/1.1, WebSocket, Admin UDS, and local loopback CDP in dev mode), routing tables, and lifecycle supervision (`GenerationPool` / `LocalDevHost` / `ManagedHost`).
   - **`capsid-worker`** (C11/C++20, restricted `txiki.js` core + `quickjs-turbo`): Executes tenant JS/WASM inside OS sandboxes (`RLIMIT`, `PR_SET_NO_NEW_PRIVS`, `Landlock`, `seccomp`, namespaces, and `cgroup v2` on Linux). **Worker binaries never link any inbound listening socket server or background debugger network thread.**
2. **Host ↔ Worker binary IPC protocol (FetchRPC wire `v4`, `src/protocol.h`, `src/client.cc:1699`)**:
   - Transport uses `socketpair(AF_UNIX, SOCK_STREAM)` on POSIX and loopback TCP sockets wrapped as CRT fds on Windows (unified via `capsid_poll` over `poll()` / `WSAPoll()` in `src/win32_compat.h:690`).
   - Fixed 24-byte little-endian frame header (`magic=0x43545257`, `version=4`, `type:u16`, `flags:u32`, `request_id:u64`, `payload_len:u32`), max single-frame payload `kMaxPayloadSize = 64 KiB`, parser raw buffer ceiling `kMaxBufferedBytes = 4 MiB` (`src/protocol.cc:99`). On `v0.4.x`, frame types ran through `28` and capability bits through `kCapConnectionLifetime = 128u` (`1u << 7`); `v0.5.0` extends FetchRPC v4 through frame `32` (`29..31` for `kCapInspector = 256u` and `32` `kTailLifecycle` for `kCapModuleWorker = 512u`).
3. **Single-worker multi-runtime / Binding topology (`src/worker_runtime.cc`)**:
   - **User application runtime**: `runtime_` (`TJSRuntime*`) and `ctx_` (`JSContext*`), executing trusted internal `bootstrap` bytecode first, then the user bundle.
   - **In-process trusted JS Bindings (`capsid/binding-v1` packages over Binding RPC v2)**: Each mounted JS Binding owns an **independent `TJSRuntime*` and `JSContext*`** (`table.runtime` / `table.ctx`, independent `64 MiB` QuickJS heap ceiling, isolated global object, compiled `BindingPolicy`), running on the **same OS thread and shared `uv_loop_t`** as the user runtime and communicating solely through C++ `BindingRpc` / `BindingScheduler`.
4. **Dual-track outbound networking and anti-DNS-rebinding (SSRF) invariant**:
   - **Track A — Direct HTTP/HTTPS `fetch()` (`patches/txiki/0030-capsid-http-pre-resolve.patch:139,261`)**: Resolves hostnames inside `capsid-worker` via a pre-sandbox warmed `uv_getaddrinfo` pool (`src/worker_runtime.cc:1689`), validates each candidate IP against the caller's compiled egress policy (`0017`/`0055`), and passes only **authorized numeric IPs** to `lws_client_connect_info.address`. LWS never performs internal DNS resolution.
   - **Track B — Outbound WebSocket / Fetch Upgrade (`src/worker_runtime.cc:3558` → `src/host/async_resolver.cc:172`)**: Worker sends `kChannelOpen`; `capsid-host` resolves via `c-ares`, enforces policy, and dials.
5. **Read-only clean vendor submodules and build-time overlay (`cmake/PrepareTxiki.cmake`)**:
   - `vendor/txiki.js` (including recursive submodules) and `vendor/quickjs-turbo` must remain clean (`git status --porcelain` empty, enforced by `AuditTxikiVendor.cmake`). Build-time patches apply into `${CMAKE_BINARY_DIR}/vendor-overlay/txiki.js` and are statically audited by `AuditRestrictedWorker.cmake`.
6. **Two operating modes**:
   - **`LocalDevHost`** (default local CLI on Linux/macOS/Windows): Loads an application directory with `capsid.json`.
   - **`ManagedHost`** (`--mode managed`, Linux production): Loads `host.json` with strict sandboxing and elastic process pools.

---

## 2. Upgrade Targets and Scope

| Dimension | Baseline (`v0.4.3`) | Target (`v0.5.0`) | Key Changes and Facts |
| :--- | :--- | :--- | :--- |
| `vendor/txiki.js` | `v26.6.0` (`1a230d31183f`) | **`v26.11.0`** (`5133e8a48d57`) | 163 commits / 300 files; adds HTTP/2, HTTP/3/QUIC, native LWS connection pooling, Happy Eyeballs racing, `EventSource`, `BroadcastChannel`/`MessageChannel`, `file://` modules and `fetch`, and `Symbol('bodyState')` Body mixin |
| `vendor/quickjs-turbo` | `v0.15.1-turbo.8` (`8fcb4751`) | **`1188f5e758e4`** (`v0.17.0-turbo.9-28-g1188f5e`) | Matches the exact `deps/quickjs` commit (`7b5f588e0f9b`) pinned by `txiki.js v26.11.0`; adds 4-platform assembly interpreter optimizations and the **Layer 1/2/3 Debug & CDP engine** |
| `deps/libuv` | `aabb7651` | **`dd9f081c`** (`v1.53.0-56`) | Async handle and cross-platform event-loop fixes |
| `deps/libwebsockets` | `d3290564` | **`ac23cae7`** + 12 upstream `patches/lws-*.patch` | Upstream enables `LWS_WITH_EVENT_LIBS`, `LWS_WITH_HTTP2`, `LWS_WITH_HTTP3`, `LWS_ROLE_QUIC` |
| `deps/mbedtls` | `0bebf8b8` | **`068ff080`** + upstream `patches/mbedtls-quic.patch` | Enables threading locks (including Windows `mbedtls_threading_win32.c`) and QUIC patches |
| Build-time JS package manager | `npm` (`package-lock.json`) | Upstream switches to `pnpm@11.28.8` (`pnpm-lock.yaml`) | **Capsid decision**: Consolidate `esbuild` and `urlpattern-polyfill` into root `package.json`; zero `pnpm` dependency |
| Overlay patch stack | **81 patches** (including `0081` standards events/rejection; duplicate `0011`, missing `0042`) | Contiguous **`0001..0009`** (9 SDK patches, Buckets A–D) | Drop upstream-absorbed patches and legacy H1 pool (`0031..0033`); retain hostname + peer IP dual verification; split serverless `qjs-cdp-core` |
| New capability | No built-in source debugger | **Single-worker loopback dev CDP debugger & profiler** | Breakpoints, stepping, scope eval, bounded embedded CPU profiler, cancelable peak-bounded Heap Snapshot, and opt-in in-process JS Binding debugging |

---

## 3. Security and `workerd` Alignment Matrix for New Upstream Capabilities

Evaluated against reference binary **`workerd v1.20261010.1` (`compatibilityDate = "2026-08-20"`)**:

| ID | Upstream Capability / Change | `txiki.js v26.11.0` Default | `workerd` (`2026-08-20`) Baseline | Locked Capsid Decision |
| :---: | :--- | :--- | :--- | :--- |
| **C1** | **`globalThis.EventSource`** (`src/js/polyfills/eventsource.js`) | Exposes `new EventSource(url)` with unbounded 3s reconnects; no `EventSource.from` | Exposes constructor and **`EventSource.from(readableStream)`**; cleans up with request lifecycle | **Enable and align with `workerd`**: Implement controlled `js/eventsource.js` with constructor + `EventSource.from(stream)`, response-production-finality auto-close, unref'd reconnect timer, and a `1 MiB` single-event hard cap (§6.1) |
| **C2** | **`EventTarget.dispatchEvent` exception propagation** (`#1023`, `event-target.js`) | Catches listener exceptions, forwards to `reportError`, and continues later listeners | Synchronously rethrows the first listener exception (`CAPSID-D012`, closed in `v0.4.2`) | **Keep `v0.4.2` DOM Standard contract**: Adopt upstream `#1023` (`reportError` + continue sibling listeners, matching `0081-standards-events-and-rejection.patch`) and retain `v0.4.2` `EventTarget`/`PromiseRejectionEvent` standards invariants |
| **C3** | **Outbound HTTP/2 client and connection pool** (`#1007`, `#1038`) | `LWS_WITH_HTTP2=ON`, per-`vhost` connection reuse | TLS ALPN negotiates `h2`/`http/1.1`; no shared subrequest cookie jar | **Enable with two-tier hard isolation**: Enable `LWS_WITH_HTTP2=ON` + `LWS_WITH_EVENT_LIBS=ON`, force `LWS_WITH_CACHE_NSCOOKIEJAR=OFF`; partition `lws_vhost` by policy scope, independently verify Authority and authorized numeric IP, cancel H2 streams strictly by wire `HEADERS` state, and retire `0031..0033` (§6.2) |
| **C4** | **`MessageChannel` / `MessagePort`** (`ef4d64ac`, `message-channel.js`) | Depends on native cross-thread `mod_channel.c` | In-instance entangled ports with microtask delivery (`CAPSID-D010`, closed in `v0.4.2`) | **Keep Capsid's pure-JS HTML-standard implementation** (`js/message-channel.js`, initially disabled FIFO macrotask queues with structured clone/transfer); do not mount upstream cross-thread channel |
| **C5** | **`BroadcastChannel` and `mod_channel.c`** (`ef4d64ac`) | Process-global channel table broadcasting across `TJSRuntime`s | `typeof BroadcastChannel === "undefined"` | **Disabled / compiled out**: Exclude `src/mod_channel.c` and `broadcast-channel.js` from restricted core |
| **C6** | **`file://` module loading and `fetch('file://...')`** (`#1185`, `src/modules.c`, `src/vm.c`, `fetch/fetch.js:272`) | Allows `import('file:///...')`, `TJS_EvalModule`, and `fetch('file:///...')` to read host disk | Permanently disallows dynamic local-file modules and `file:` `fetch` | **Fail-closed**: Remove and reject `file:` in both the restricted module normalizer/loader/`TJS_EvalModule` and `fetch/fetch.js` |
| **C7** | **`tjs:internal/home` builtin** (`27c083c5`, `src/builtins.c`) | Exposes `TJS_HOME` and host home directory | Absent | **Disabled / compiled out**: Remove from restricted `builtins[]` and forbid in static binary string audit |
| **C8** | **HTTP/3 (QUIC), `Alt-Svc`, and multi-address race dialing** (`#1046`, `#1059`, `6dc58461`) | `LWS_WITH_HTTP3=ON`, `LWS_ROLE_QUIC=ON`, automatic UDP QUIC upgrades and parallel racing | Worker does not send uncontrolled raw UDP QUIC | **Disabled by default**: Set `LWS_WITH_HTTP3=OFF`, `LWS_ROLE_QUIC=OFF`, `LWS_WITH_SOCKS5=OFF`; keep `0030` serial dialing over authorized IPs only, disabling Happy Eyeballs racing and internal LWS DNS |
| **C9** | **UDP `SO_BROADCAST` / raw FFI pointers** (`f1c3289c`, `#1028`) | Adds UDP broadcast option and raw pointer FFI APIs | Absent | **Disabled by default**: Restricted core excludes UDP/FFI; optional `CAPSID_ENABLE_RAW_SOCKET_CAPABILITY` still denies `SO_BROADCAST` in `0017` |

*Note: Three upstream security fixes are absorbed in full: (1) rejecting `CR`/`LF`/`NUL` header values and stripping hop-by-hop headers in `fetch`/`XHR`; (2) pinning buffers during async I/O to prevent `ArrayBuffer` transfer UAF; and (3) fixing WASM `memory.grow` UAF and cross-instance `funcref` validation.*

---

## 4. Build System, Two-Stage Overlay, and `quickjs-turbo` Engine Contracts

### 4.1 Eliminating the `pnpm` Build Dependency (`package.json` + `cmake/build_worker.cmake`)
Move exact pinned versions of `esbuild` and `urlpattern-polyfill` into the root `package.json` and lock them in root `package-lock.json`. Update `cmake/build_worker.cmake` to reference `${CMAKE_CURRENT_SOURCE_DIR}/node_modules/...` directly, removing sub-tree package installs and any `pnpm` requirement.

### 4.2 Two-Stage Patch Application in `cmake/PrepareTxiki.cmake`
Copy upstream sources into `${CAPSID_VENDOR_OVERLAY}` and initialize an isolated scratch repo with `git init -q` (never symlinking `vendor/`'s real gitdir):

- **Stage 1**: Apply upstream `vendor/txiki.js/patches/*.patch` with `--directory=deps/{mbedtls,libwebsockets}`.
- **Stage 2**: Apply Capsid's `patches/txiki/*.patch` in order.
- Skip `tjs_apply_patches()` when `BUILD_TJS_RESTRICTED_CORE=ON`, include upstream patches in `ComputeTxikiOverlayKey.cmake` hash inputs, and update `AuditTxikiVendor.cmake` to enforce the `v26.11.0` tag.

### 4.3 `qjs-cdp-core` Split, Runtime-Owned Hard Unwind, Persistent Terminal Stop, Integer-Atom Diagnostics, and `JSJobEntry` Subscriber Guard
Implemented in `quickjs-turbo-integration.patch` (`quickjs.h`, `quickjs.c`, `vm/src/common/call/quickjs-interpreter-loop.inc`, `vm/tools/common/backports/debugger.py`, `debug-core.inc`, `debug-heap.inc`, `cdp-protocol.c`) together with `0012`/`0016`/`0050`/`0080` extensions:

1. **Physical CMake split of serverless protocol core**:
   - **`qjs-cdp-core` (`STATIC`)**: Compiles only `cdp-json.c`, `cdp-remote-object.c`, `cdp-profiler.c`, and `cdp-protocol.c`. **Excludes `cdp-server.c`, `Threads::Threads`, and all socket libraries** (`nm -u` has zero `cdp_server_*` symbols). `capsid-worker` links only `qjs-cdp-core`.
   - **`qjs-cdp` (`STATIC`)**: Compiles `cdp-server.c` and links `qjs-cdp-core` `PUBLIC`.
2. **Engine, runtime, and embedder C interfaces (`quickjs.h`, `src/tjs.h`, `quickjs-turbo-debug.h`)**:
   ```c
   /* quickjs.h: zero-heap-allocation unwind diagnostics (tagged int atoms + UTF-8 boundary truncation) */
   typedef struct JSHardUnwindDiag {
       int      has_frame;          /* 1 = valid bytecode frame & PC found; 0 = no bytecode frame */
       int      has_line_info;      /* 1 = non-empty pc2line_buf decoded; 0 = no line table (line=-1, col=-1) */
       uint32_t script_id;          /* unique non-zero debugger scriptId if registered, else 0 */
       int      line_num;           /* 1-based line when has_line_info == 1; strictly -1 otherwise */
       int      col_num;            /* 1-based col when has_line_info == 1; strictly -1 otherwise */
       uint32_t filename_utf8_len;  /* full untruncated UTF-8 byte length (including int atom decimal text) */
       uint64_t filename_fnv1a64;   /* streaming FNV-1a 64-bit digest of full untruncated UTF-8 filename */
       uint8_t  filename_truncated; /* 1 = full UTF-8 length > 255; prefix stops at first overflowing code point */
       char     filename[256];      /* NUL-terminated valid UTF-8 prefix */
   } JSHardUnwindDiag;

   /* JS_ExecutePendingJob extended return codes (never overloaded with 0 = queue empty) */
   #define JS_JOB_TERMINAL_STOP  (-2) /* on_hard_unwind requested terminal stop -> latch qrt->microtasks_stopped */
   #define JS_JOB_UNWIND_STOP     0   /* on_hard_unwind return: terminal stop -> JS_ExecutePendingJob returns -2 */
   #define JS_JOB_UNWIND_CONTINUE 1   /* on_hard_unwind return: scoped handled -> JS_ExecutePendingJob returns 1 */

   typedef int (*JSJobHardUnwindHook)(JSContext *ctx, void *job_context,
                                      const JSHardUnwindDiag *diag, void *opaque);

   JS_EXTERN int JS_ConsumeHardUnwindException(JSContext *ctx, JSHardUnwindDiag *out_diag);
   /* Pure-C removal matching either job_ctx or subscriber_origin, releasing both fields once */
   JS_EXTERN size_t JS_CancelJobsMatching(JSRuntime *rt,
                                          bool (*match_job)(void *job_ctx, void *opaque),
                                          bool (*match_subscriber)(void *subscriber_origin, void *opaque),
                                          void *opaque);

   /* src/tjs.h: persistently latch terminal stop on a TJSRuntime and stop its loop job handles */
   void TJS_StopRuntimeMicrotasks(TJSRuntime *qrt);
   bool TJS_AreRuntimeMicrotasksStopped(const TJSRuntime *qrt);

   /* quickjs-turbo-debug.h */
   typedef enum QJSDebugResumeAction {
       QJS_DEBUG_RESUME_CONTINUE  = 0,
       QJS_DEBUG_RESUME_STEP_INTO = 1,
       QJS_DEBUG_RESUME_STEP_OVER = 2,
       QJS_DEBUG_RESUME_STEP_OUT  = 3,
       QJS_DEBUG_RESUME_TERMINATE = 4, /* exit pause into zero-allocation, zero-callback hard unwind */
   } QJSDebugResumeAction;

   typedef struct QJSDebugSnapshotAllocator {
       void *(*malloc_fn)(void *opaque, size_t size);
       void *(*calloc_fn)(void *opaque, size_t count, size_t elem_size);
       int   (*try_expand_in_place_fn)(void *opaque, void *ptr, size_t old_size, size_t new_size);
       void  (*free_fn)(void *opaque, void *ptr, size_t size);
       void  *opaque;
   } QJSDebugSnapshotAllocator;

   typedef void (*QJSCdpSignalUpdateFn)(QJSDebugSignal *sig, void *opaque);
   typedef void (*QJSCdpSamplingFn)(int active, uint32_t interval_us, void *opaque);
   typedef void (*QJSCdpPauseStateFn)(QJSCdpSession *session, int is_paused, void *opaque);
   typedef int (*QJSDebugSnapshotAbortCheckFn)(void *opaque);

   typedef struct QJSCdpEmbedderHooks {
       uint32_t struct_size;
       QJSCdpSignalUpdateFn on_signal_update;
       QJSCdpSamplingFn on_sampling_change;
       QJSCdpPauseStateFn on_pause_state_change;
       QJSDebugSnapshotAbortCheckFn should_abort_snapshot;
       size_t max_snapshot_native_bytes; /* live C-heap cap: 128 MiB app / 64 MiB Binding */
       const QJSDebugSnapshotAllocator *snapshot_allocator; /* NULL uses default allocator */
   } QJSCdpEmbedderHooks;

   QJS_CDP_EXTERN void QJS_CdpSetEmbedderHooks(QJSCdpSession *session,
                                               const QJSCdpEmbedderHooks *hooks,
                                               void *opaque);
   QJS_CDP_EXTERN void QJS_CdpAbortOutput(QJSCdpSession *session);
   QJS_CDP_EXTERN int QJS_CdpRequestFastPause(QJSCdpSession *session);
   QJS_CDP_EXTERN void QJS_CdpTerminateFromPause(QJSCdpSession *session);
   JS_EXTERN int QJS_DebugCheckAndThrowPendingTerminate(JSContext *ctx, JSValue *inout_val);
   JS_EXTERN void QJS_DebugClearPendingTerminate(JSRuntime *rt);
   JS_EXTERN int QJS_DebugGetHeapSnapshotMemoryStats(JSRuntime *rt,
                                                     size_t *out_last_peak_bytes,
                                                     size_t *out_persistent_id_bytes);
   ```
3. **`QJS_DebugDetach` heap-ID cleanup and connect/reconnect attach-failure contract**:
   - Both `QJS_DebugDetach(rt)` and `qjs_debug_on_runtime_free(rt)` invoke `qjs_dbg_heap_ids_free(host)` and reset `host->persistent_heap_id_bytes = 0` (**never** freeing `rt->oom_interrupt_error` in `QJS_DebugDetach`, so ordinary timeouts work across all four attachment states: Inspector disabled, `QJS_CdpCreate` never connected, connected, and disconnected).
   - If `QJS_CdpOnClientConnected` fails (`QJS_DebugAttach < 0`, e.g., under memory pressure on initial connect or reconnect), `session->attached` and `session->client_connected` remain `0`, `JSRuntime` and active traffic keep running normally, and the worker emits `op = 13` (`ws_close_code = 1011`, `reason = "attach failed"`) so the host closes only that inspector WebSocket.
4. **Runtime-owned resident error publication, diagnostic boundaries, hard-unwind handoff, and persistent terminal stop** (anchored to `quickjs.c:2322, 2527, 3833, 8080, 8210, 8285-8313, 20938, 33073, 37168, 37248, 42858`, `0012`, `0015`, `0016`, `0050`, `0080`):
   - **Explicit empty-slot initialization and two-phase first-context publication**:
     1. Because `js_calloc` in `JS_NewRuntime2` (`quickjs.c:2322`) zeroes memory—producing `JS_TAG_INT == 0` rather than `JS_UNDEFINED` (`tag == 3`)—`JS_NewRuntime2` explicitly initializes `rt->oom_interrupt_error = JS_UNINITIALIZED` (`tag == 4`) and zeroes `rt->last_hard_unwind_loc`.
     2. `JS_NewContextRaw` constructs the resident object **if and only if `JS_IsUninitialized(rt->oom_interrupt_error)`** (so a second `JSContext` on the same `rt` reuses the existing resident object). Construction builds in a local `tmp_err = JS_NewObjectProtoClass(ctx, JS_NULL, JS_CLASS_ERROR)` (`proto == NULL`, zero `JSContext*` prototype references so `JS_FreeContext`'s `assert(JS_REF_COUNT(ctx) == 0)` holds), sets `p->u.object_data = JS_NewStringLen(ctx, "", 0)`, defines readonly own properties `name = "InternalError"`, `message = "interrupted"`, `stack = ""`, and calls `JS_SetUncatchableError(ctx, tmp_err)`. **If any step fails**, local objects are freed, `rt->current_exception` is drained, `rt->oom_interrupt_error` remains `JS_UNINITIALIZED`, `JS_FreeContext(ctx)` runs with zero leaks, and `JS_NewContextRaw` returns `NULL`. Only after all steps succeed is `rt->oom_interrupt_error = tmp_err` published. `JS_FreeRuntime(rt)` is the sole release site (prior to `JS_RunGC`).
   - **Frame vs. line-table separation, integer `JSAtom` priority, and UTF-8 codepoint-boundary truncation**:
     1. **Unconditional reset on entry**: Unified `JS_ThrowInterrupted(ctx)` / `qjs_dbg_throw_uncatchable_interrupt(ctx)` first calls `js_clear_hard_unwind_loc(rt)` (`JS_FreeAtomRT` on any prior `filename`, resetting `has_frame = 0, has_line_info = 0, script_id = 0, line_num = -1, col_num = -1`).
     2. **Nearest valid bytecode frame walk**: Walk `sf = rt->current_stack_frame` outward, skipping native C frames, selecting the first frame where `JS_VALUE_GET_TAG(sf->cur_func) == JS_TAG_OBJECT && js_class_has_bytecode(p->class_id) && b && b->byte_code_buf && sf->cur_pc > b->byte_code_buf && sf->cur_pc <= b->byte_code_buf + b->byte_code_len` (stopping at `b->backtrace_barrier`). Set `has_frame = 1`, retain `JS_DupAtomRT(rt, b->filename)` (surviving bytecode destruction/GC at `quickjs.c:37248`), and record `script_id` if registered. **Only when `b->pc2line_buf != NULL && b->pc2line_len > 0`** run checked line decoding to set `has_line_info = 1` and 1-based `(line_num, col_num)`; when debug tables are stripped (`STRIP_DEBUG`), skip `find_line_num` so output is strictly `has_line_info = 0, line_num = -1, col_num = -1` (never `(0, 1)`).
     3. **Zero-allocation sentinel throw and `build_backtrace` short-circuit**: Move and single-free `old_exc`, increment `rt->suppress_debug_throw_depth++`, set `rt->hard_unwind_active = 1`, unconditionally throw `JS_DupValue(ctx, rt->oom_interrupt_error)` (never calling `JS_NewInternalError`, whether memory is plentiful or exhausted), null-guard `if (s) s->deferred_resume_throw = 0`, and decrement `rt->suppress_debug_throw_depth--`. At `build_backtrace` entry (`quickjs.c:8210`, before `error_stack_trace_limit` conversion and `Error.prepareStackTrace` `JS_Call` at `8360`), immediately return if `rt->in_build_stack_trace || rt->hard_unwind_active || is_oom_interrupt_sentinel(rt, error_val)`—blocking user callbacks during hard unwind without interfering with app-thrown `InternalError` stack traces.
     4. **Zero-allocation diagnostic formatting and immediate `JSAtom` release**: `JS_ConsumeHardUnwindException(ctx, out_diag)` drains `rt->current_exception`, clears `rt->hard_unwind_active = 0` (and null-guarded `terminate_requested = 0`), and when `out_diag != NULL && has_frame == 1 && loc.filename != JS_ATOM_NULL`:
        - **Check `__JS_AtomIsTaggedInt(loc.filename)` first** (`quickjs.c:3833`, handling numeric module names such as `"123"` → immediate atom `0x8000007b`): format decimal text via `snprintf` (`"123"` → `filename = "123"`, `filename_utf8_len = 3`, `filename_fnv1a64 = 0x456fc2181822c4db`, `filename_truncated = 0`).
        - **Otherwise scan string `JSAtomStruct`** (`str8`/`str16` with proper UTF-16 surrogate-pair decoding into UTF-8 codepoint bytes `cp_bytes[0..cp_len-1]`): continuously accumulate `filename_utf8_len += cp_len` and stream into `filename_fnv1a64` across the entire filename; maintain `bool prefix_open = true`, appending to `out_diag->filename` while `pos + cp_len <= 255`, and **on the first code point that does not fit**, set `prefix_open = false` and `filename_truncated = 1` (stopping prefix appends cleanly without splitting multi-byte characters or appending later ASCII bytes), NUL-terminating at `pos`. Immediately invoke `js_clear_hard_unwind_loc(rt)` to release `JSAtom` (`JS_FreeRuntime` also cleans up as fallback).
   - **Sole host hard-unwind predicate (`rt->hard_unwind_active != 0`) and persistent cross-turn terminal stop**:
     1. **Synchronous top-level entries** (`JS_Call`/`JS_Eval`/`JS_EvalFunction`): Call `QJS_DebugCheckAndThrowPendingTerminate(ctx, &result)`; consume via `JS_ConsumeHardUnwindException(ctx, &diag)` **only when `JS_IsException(result) && rt->hard_unwind_active != 0`**. If this enters `startup_hard_terminated_`, `poisoned_`, or `binding_shutdown_timed_out_`, immediately call `TJS_StopRuntimeMicrotasks(qrt)`.
     2. **Microtask entry (`JS_ExecutePendingJob`)**: After `e->job_func` returns and **before `leave`/`release`** (while `e->job_ctx` is still live), call `QJS_DebugCheckAndThrowPendingTerminate(ctx, &res)`. Trigger `on_hard_unwind` **strictly on `JS_IsException(res) && rt->hard_unwind_active != 0`** (never `|| JS_IsUncatchableError(...)`): app-thrown `InternalError` and `TypeError` both have `rt->hard_unwind_active == 0`, invoke `on_hard_unwind` `0` times, leave their original exception in `rt->current_exception`, and return `-1`. When `on_hard_unwind` runs, `JS_ExecutePendingJob` is the sole consumer (`JS_ConsumeHardUnwindException`), invokes `action = on_hard_unwind(ctx, e->job_ctx, &diag, opaque)`, executes `leave`/`release`, and returns `action == JS_JOB_UNWIND_CONTINUE ? 1 : JS_JOB_TERMINAL_STOP (-2)` (never overloading `0` = queue empty).
     3. **Persistent runtime terminal stop across shared-loop turns (`0016` + `0080` + `src/vm.c`)**:
        - `TJS_StopRuntimeMicrotasks(TJSRuntime *qrt)` latches `qrt->microtasks_stopped = true` until teardown and explicitly calls `uv_prepare_stop(&qrt->jobs.prepare)`, `uv_check_stop(&qrt->jobs.check)`, and `uv_idle_stop(&qrt->jobs.idle)` (leaving other shared-loop handles, native IPC shutdown, log flushing, and `TJS_FreeRuntime` close-draining unaffected).
        - `tjs__drain_microtasks_budget`, `tjs__drain_microtasks_turn`, `tjs__execute_jobs_budget`, `uv__prepare_cb`, `uv__check_cb`, `uv__maybe_idle`, and `WorkerRuntime::drain_jobs()` all check `qrt->microtasks_stopped` first and return `TJS_DRAIN_TERMINAL_STOP` immediately (zero residual business jobs, zero `pending_rejections` dispatches).
        - `tjs__drain_microtasks_budget` returns three-state `TJSDrainStatus { TJS_DRAIN_EMPTY, TJS_DRAIN_BUDGET_PAUSED, TJS_DRAIN_TERMINAL_STOP }`: `JS_ExecutePendingJob == JS_JOB_TERMINAL_STOP (-2)` or fatal `err == -1` calls `TJS_StopRuntimeMicrotasks(qrt)` and returns `TJS_DRAIN_TERMINAL_STOP`; `TJS_DRAIN_BUDGET_PAUSED` defers `pending_rejections` and re-arms `uv__maybe_idle(qrt)` for normal next-turn resumption; only `TJS_DRAIN_EMPTY` dispatches `pending_rejections`.
5. **Default build flag**: `CAPSID_ENABLE_DEBUGGER` defaults to `OFF`; enabling `-DCAPSID_ENABLE_DEBUGGER=ON` defines `QJS_DEBUGGER=1` and restricts debugging strictly to single-worker `LocalDevHost` mode (`workers = 1`). `ComputeBuildIdentity.cmake` records `debugger=ON|OFF`.

---

## 5. Disposition of the 81 Historical Patches and Restricted Symbol Audit

### 5.1 Four-Bucket Patch Stack Disposition (A–D)
Eliminate numbering gaps and consolidate contiguously as `0001..0009`:

1. **Bucket A — QuickJS core and `quickjs-turbo` integration**: Regenerate integration patch implementing §4.3; drop `0036`/`0060`/`0061`/`0074`/`0077` absorbed by `7b5f588e`; rebase AsyncContext, Date safe slots, 53 KB value-frame cap, connection async drain, and fair job-budget patches.
2. **Bucket B — Build, module allowlists, and capability gates**: Fail-closed removal of `file:` in modules and `fetch`; exclude `src/mod_channel.c` and `tjs:internal/home` from restricted core; deny `SO_BROADCAST` in optional raw-socket mode.
3. **Bucket C — `EventTarget`, Fetch brand bridge, and WASM**: Preserve `v0.4.2` DOM/HTML-standard `EventTarget` (`reportError` + sibling continuation) and `PromiseRejectionEvent` semantics (retiring superseded workerd-override hunks from `0037..0040`/`0072` in favor of upstream `#1023` + rebased `0081`); simplify `0006` by reusing upstream `takeBodyStream`; slim WASM `0008`/`0076`.
4. **Bucket D — LWS and HTTP/1.1 + HTTP/2 client**: Retire `0031..0033`, `0035`, `0054`; migrate independent Authority + authorized numeric IP verification, handoff re-check, and `h2_headers_sent` / deferred `highest_sid_opened` stream cancellation (§6.2); retain `0030`, `0041`, `0051`, `0053`, `0055`, `0058`, `0065..0071`, `0075`.

### 5.2 Multi-Platform Dual-Mode Static Gate in `cmake/AuditRestrictedWorker.cmake`
Across all seven native release targets under **both LTO and non-LTO** builds and link maps, forbid symbols `tjs__mod_channel_init`, `tjs__channel_port_new`, `tjs__file_url_to_path`, `QJS_CdpStartServer`, `QJS_CdpStartFromEnv`, `QJS_CdpStopServer`, `cdp_server_update_signal`, `cdp_server_set_sampling`; forbid compilation units `mod_channel` and `cdp-server`; and extend module-name regex bans to cover `tjs:channel` and `tjs:internal/home`.

---

## 6. `EventSource`, Policy-Isolated HTTP/2 Pool, and `Request`/`Response` Brand Contract

### 6.1 `js/eventsource.js`
Provides `new EventSource(url, init)` and `EventSource.from(readableStream)`; forbids top-level outbound I/O; binds closure by `request_id` to response production finality (`kResponseEnd`/`kError` enqueue, downstream cancel, or shutdown idempotently triggers `close()`, compatible with post-settle `token == NULL`); uses unref'd reconnect timers; streams UTF-8 decoding with an independent non-zero `1 MiB` single-event hard limit (`maxFetchResponseBodyBytes == 0` means only unbounded cumulative stream length).

### 6.2 HTTP/2 Client, Independent Dual-Key Pooling, and First-Stream `SID 1` Accounting
1. **Compile-time flags**: `LWS_WITH_HTTP2=ON`, `LWS_WITH_EVENT_LIBS=ON`, `LWS_WITH_EVLIB_PLUGINS=OFF`, `LWS_WITH_HTTP3=OFF`, `LWS_ROLE_QUIC=OFF`, `LWS_WITH_CACHE_NSCOOKIEJAR=OFF`, `LWS_WITH_SOCKS5=OFF`.
2. **Two-tier pool isolation and handoff re-verification**:
   - **Tier 1**: Partition `lws_vhost` by `(caller_policy_scope_id, tls_config_fingerprint)` (cap `32`, destroying partitions count toward budget, evict only when `count_bound_wsi == 0 && !being_destroyed`; overflow uses up to `8` single-use non-pooled partitions with exact policy/TLS).
   - **Tier 2**: Store normalized Authority `cli_hostname_copy` (`CIS_HOST`) and `0030`-authorized numeric IP `cli_authorized_ip` (`CIS_ADDRESS`) independently on `struct lws`. Both `lws_vhost_active_conns` (including queued/reused early-return paths) and queued-child handoff after handshake must verify `cli_hostname_copy`, `cli_authorized_ip`, and live socket `lws_get_peer_simple` match, otherwise falling back to `solo` or closing.
3. **Wire-state H2 stream cancellation and `SID 1` accounting (RFC 9113 §5.1.1 & §6.4, `http2.c:304, 528, 1696, 2798-3045`)**:
   - **RFC 9113 §5.1.1 / §6.4**: Client-initiated H2 streams use strictly increasing odd stream IDs opened on wire `HEADERS`; `RST_STREAM` must never be sent for `idle` streams (before `HEADERS`).
   - **Strict peer compatibility constraint**: The first client `HEADERS` frame actually written on a new H2 connection must use `SID 1` (`http2.c:2803`).
   - **Root fix**: Patch `http2.c:304` so pre-binding a client child stream (`!lwsi_role_server(parent_wsi)`) does **not** advance `h2n->highest_sid_opened` (leaving it `0`). `h2n->highest_sid_opened = sid` updates atomically only in `lws_h2_client_handshake` (`http2.c:2820, 3011`) when `HEADERS` is written and `wsi->h2_headers_sent = 1`.
   - **Three cancellation outcomes**:
     1. `!wsi->h2_headers_sent` (pre-bound `my_sid == 1` or queued `my_sid == 0`): Detach locally with **zero `RST_STREAM`**; if `my_sid == 1`, reset `my_sid = 0` (`highest_sid_opened` is still `0`) and wake queued siblings so the first sibling sending `HEADERS` takes `SID 1`.
     2. Already `CLOSED` or `wsi->h2_rst_queued == 1`: Idempotent local async cleanup only.
     3. `wsi->h2_headers_sent && !wsi->h2_rst_queued`: Remove the erroneous `h2n->swsi != wsi` skip at `http2.c:528`, set `wsi->h2_rst_queued = 1` after `LWS_H2_PPS_RST_STREAM(my_sid, H2_ERR_CANCEL)` queues into `nwsi->h2.h2n->pps`, and clear `h2n->type = LWS_H2_FRAME_TYPE_COUNT` only when `h2n->swsi == wsi`.

### 6.3 Dual-Brand `Request`/`Response` Body Boundary
Public objects and bidirectional Binding 2PC state belong strictly to **Brand 1 (C++ `HttpObjectSlot`)**. Internal `VendorResponse` (**Brand 2**) is checked via `instanceof VendorResponse` in `js/fetch.js` and converted directly using upstream `body.js:181` `takeBodyStream(vendorRes)`.


---

## 7. Engine Upgrade Implementation Stages and Permanent Exit Criteria

> Debugger stages (`Stage 5A` and `Stage 5B`) are specified in [Single-Worker Developer CDP Debugger](../debugger/single-worker-cdp.md#staged-implementation-roadmap-and-permanent-exit-criteria).

| Stage | Core Deliverables | Permanent Regression Exit Criteria |
| :--- | :--- | :--- |
| **Stage 0**<br>*(0.5d)* | Branch cut; bump `vendor/txiki.js` (`v26.11.0`) and `vendor/quickjs-turbo` (`1188f5e758e4`, `v0.17.0-turbo.9-28-g1188f5e`); move `esbuild` + `urlpattern-polyfill` into root `package.json`; upgrade `PrepareTxiki.cmake` to two-stage overlay patching | Overlay builds with zero `pnpm`; three-platform `AuditTxikiVendor` passes; `vendor/` tree has empty `git status --porcelain` |
| **Stage 1**<br>*(1.0d)* | Land `quickjs-turbo-integration.patch` and `0012`/`0016`/`0050`/`0080` extensions: split **`qjs-cdp-core`**, `JS_NewRuntime2` `JS_UNINITIALIZED` slot + staged publication, `rt->hard_unwind_active != 0` predicate, `JS_JOB_TERMINAL_STOP (-2)` + `TJS_StopRuntimeMicrotasks`, `JSPromiseReactionData` → `JSJobEntry::subscriber_origin` ownership move, integer-atom/UTF-8 `JSHardUnwindDiag`, dual-field `JS_CancelJobsMatching`, and 4-class snapshot ledger | Multi-platform (7 native release targets) LTO and non-LTO link maps & symbol audits confirm zero `cdp-server` units/symbols in `capsid-worker`; four-platform native assembly VM tests and existing `test-quickjs-job-context` (including `L441`) pass |
| **Stage 2**<br>*(1.0d)* | Restricted-core hardening: fail-closed `file:` removal in modules & `fetch`; exclude `mod_channel.c` & `tjs:internal/home`; disable HTTP/3 & NSCOOKIEJAR; upgrade `AuditRestrictedWorker.cmake` | `AuditRestrictedWorker` green; `import('file:///etc/passwd')` and `fetch('file:///etc/passwd')` rejected; `typeof BroadcastChannel === 'undefined'` |
| **Stage 3**<br>*(1.0d)* | Implement `js/eventsource.js` (response-finality cleanup + `1 MiB` single-event hard cap); preserve `v0.4.2` DOM/HTML-standard `EventTarget`/`PromiseRejectionEvent` dispatch; adopt upstream `takeBodyStream` for dual-brand body conversion | Credit pause/resume & exact finality, zero reconnect after close, `maxFetchResponseBodyBytes=0` with `>1 MiB` event rejection, split UTF-8; bidirectional 6-state proxy & 2PC commit tests green |
| **Stage 4**<br>*(1.5d)* | Retire `0031..0033`; land two-tier H1/H2 pool (`count_bound_wsi == 0` eviction, independent Authority + `cli_authorized_ip`/peer IP matching, handoff re-check, deferred client `highest_sid_opened` + `h2_headers_sent` cancellation) | Controlled H2 peer verifies: (1) switching authorized IP with identical host/cert/policy opens a new connection while unchanged IP reuses, including queued handoff; (2) pre-`HEADERS` cancel of pre-bound first stream emits `0` `RST_STREAM`/`GOAWAY` and next sibling sends `HEADERS` on `SID 1`; (3) post-`HEADERS` cancel emits `1` `RST_STREAM(CANCEL)` idempotently |
| **Stage 6–7**<br>*(1.5d)* | Renumber `patches/txiki/0001..0009`; update maintained docs & metadata; run full Sanitizers/Fuzz, 7-archive multi-platform package dry-runs, formal v4 same-machine A/B benchmarks, and read-only sign-off verification | `format.py --check`, `tests/audit-current-docs.mjs`, `refresh-documentation-data.py --check`, and `generate-txiki-upgrade-report.py` green; **[G-P3-ReadOnlyVerify]** separate sync tool vs. strictly read-only verifier rejecting divergent copies, CRLF, and wrong SHA-256 with `0` file mutations; WPT frozen baseline zero regression; ASan/UBSan/TSan/Fuzz green; formal v4 A/B confirms zero throughput or memory-density regression when `--inspect` is disabled |
