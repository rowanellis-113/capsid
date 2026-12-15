# Capsid Runtime and Compatibility Roadmap

> Updated 2026-12-15 for `v0.6.1` (`0.6.1`: Tier 1 multi-tenant density hardening,
> Phase 1 large-bundle (`1M`) local bytecode caching & zero-copy read-only borrowed
> source mapping under C ABI Protocol Descriptor v3, authoritative `ListenerCors`
> `Access-Control-Allow-Credentials` stripping & RFC 9110 multi-line preflight
> inspection, WAMR C-layer & prototype-chain `permissions.engine.deny: ["wasm"]`
> enforcement including `WebAssembly.validate()`, Binding Runtime User Timing
> scope isolation & immediate reclamation, and `Console` / `scheduler.wait()` /
> `FormData` prototype-pollution hardening; building on `0.6.0` Web Platform Core and Runtime
> Utilities under `CAPSID-MIN-2025-subset-v1` — `Request`/`Response`/`Blob`/`File`
> `.bytes()`, `scheduler.wait()`, request-local W3C User Timing Level 3, WHATWG
> `Console` formatting, single-source `AbortSignal`/`Blob`/`FormData`/`SubtleCrypto`
> hardening, Unix Epoch `performance.timeOrigin`, User Runtime top-level timer
> denial, `CAPSID_PERMISSION_ENGINE` `eval`/`wasm` gates, 175-file SHA-locked WPT
> suite, and 80-file ES2022–ES2025 Test262 `workerd` differential gate on top of
> `v0.5.0`–`v0.5.2` engine upgrade `txiki.js v26.11.0` + `quickjs-turbo` `1188f5e7`,
> Native Module Worker `capsid/app-v3`, `EventSource`, policy-isolated HTTP/1.1 +
> HTTP/2 pooling, loopback CDP debugger hardening, 7-platform `manylinux_2_28` +
> `musl` release matrix, GHCR debugger & benchmark images, and `bench/bench.py`),
> building on `v0.4.0`–`v0.4.3` (Fetch/Streams public API hardening, 0 B
> long-stream memory stability, Host
> CLI/diagnostics, cross-platform worker resource limits, Web API standards
> alignment, native HTTP/Fetch/URL/Encoding fast paths, Binding RPC v2
> `M4A`–`M4D`, Config v2, Elastic OS Process Pools, C ABI v8, FetchRPC v4-only).
> The `v0.6.1` release line supersedes `v0.6.0`, `v0.5.2`, `v0.5.1`, `v0.5.0`, `v0.4.x`, `v0.2.2`, and the `0.3.x` beta series; this roadmap
> separates delivered scope from future milestones and does not claim complete
> workerd/Cloudflare parity. See [current status](docs/reference/release-status.md).

## Purpose

Capsid runs portable Worker applications with Web-standard APIs. For the
default runtime, the applicable standards determine behavior. Comparisons
with pinned workerd builds measure application portability and identify
changes that developers may encounter when moving between runtimes.

Capsid will retain the `quickjs-turbo` engine family (QuickJS-NG derived,
zero-JIT native register-frame VM with portable C fallback), its
process-isolation model, and its deny-by-default capability boundary. The
roadmap prioritizes:

1. stable Host/Worker and cross-runtime protocol foundations (`v0.3.x`–`v0.4.x`, delivered);
2. the runtime upgrade (`txiki.js v26.11.0` + `quickjs-turbo` `1188f5e758e4`, `v0.17.0-turbo.9-28-g1188f5e`),
   loopback single-worker CDP debugging, and the Module Worker request/lifetime
   model (`v0.5.0`–`v0.5.2`, delivered);
3. Web Platform core behavior and common workerd Runtime utilities (`v0.6.0`–`v0.6.1`, current release);
4. a practical Node.js compatibility subset (`nodejs_compat`) and legacy
   Service Worker syntax (`v0.7.0`);
5. Cache, TCP sockets, Service Binding/RPC, and Assets through Binding v2 (`v0.8.0`);
6. Wrangler-compatible build, development, and Capsid deployment workflows (`v0.9.0`).

R2, D1, KV, Durable Objects, Queues, and other Cloudflare-managed products are
not part of this roadmap.

## Current Baseline

The current release target is `0.6.1` (`v0.6.1`, superseding published `v0.6.0`, `v0.5.2`, `v0.5.1`, `v0.5.0`, `v0.4.3`, `v0.4.2`, `v0.4.1`, `v0.4.0`, `v0.2.2`,
and the `0.3.x` beta line), delivering Tier 1 multi-tenant density hardening, Phase 1 large-bundle (`1M`) local bytecode caching & zero-copy read-only borrowed source mapping (`CPBCAC01` sidecars, Protocol Descriptor v3), authoritative `ListenerCors` `Allow-Credentials` stripping & multi-line preflight inspection, WAMR C-layer and prototype-chain `permissions.engine.deny: ["wasm"]` enforcement (including `WebAssembly.validate()`), Binding Runtime User Timing scope isolation and immediate reclamation, and `Console` / `scheduler.wait()` / `FormData` prototype-pollution hardening on top of `v0.6.0`'s Web Platform Core and Runtime Utilities (`CAPSID-MIN-2025-subset-v1`: `Request`/`Response`/`Blob`/`File` `.bytes()`, `scheduler.wait()`, request-local W3C User Timing Level 3, WHATWG `Console` formatting, single-source `AbortSignal`/`Blob`/`FormData`/`SubtleCrypto` hardening, Unix Epoch `performance.timeOrigin`, User Runtime top-level timer denial, `CAPSID_PERMISSION_ENGINE` `eval`/`wasm` gates, 175-file WPT suite, and 80-file ES2022–ES2025 Test262 `workerd` differential gate) on top of `v0.5.2`'s zero-copy Binding secret memory scrubbing, own-property RPC array & pure-C `BigInt` materialization, strict port/path/secret-key grammars, hoisted `bindingsRoot` scan, and `reaping_credited` eviction credit, `v0.5.1`'s CDP loopback debugger hardening (`do_accept()` resiliency, `10 s` / `64`-connection HTTP discovery bounds, `32 MiB` IPC reassembly `1009` cap, local JSON-RPC `-32700` / `-32600` rejection), fail-closed `safe_fd_read` trailing growth probes, container `--inspect*=<spec>` relay liveness and 4-layer `Dockerfile` caching, `v0.5.0`'s `txiki.js v26.11.0` + `quickjs-turbo` `1188f5e758e4` engine foundation upgrade, Native Module Worker (`capsid/app-v3`), `EventSource`, policy-isolated outbound HTTP/1.1 + HTTP/2 connection pooling, opt-in loopback single-worker CDP debugging, the 7-platform `manylinux_2_28` + `musl` release matrix, GHCR debugger & benchmark images, `bench/bench.py`, `v0.4.3` Fetch/Streams public API hardening, 0 B long-stream memory stability, Host CLI/diagnostics, cross-platform worker resource limits, Web API standards alignment, **Binding RPC v2 (`M4A`–`M4D`)**,
Config v2 (`capsid/host-v2`, `capsid/app-v2`, and `capsid/app-v3`), Elastic OS Process Pools
(scale-to-zero, two-stage tenant-fair eviction, and tenant-wide Linux
`cgroup v2` `memory.max`), unified `--app-dir` local dev, native
HTTP/Fetch/URL/Encoding/stream IPC batching fast paths, full-duplex WebSockets
(`FetchRPC v4-only`), and C ABI v8 (Build Info v2, Capability Policy v2). In `v0.6.1`, the shared runtime contains:

- a pinned `txiki.js` (`v26.11.0`, `5133e8a48d57`), `quickjs-turbo`
  (`1188f5e758e4`, `v0.17.0-turbo.9-28-g1188f5e`, QuickJS-NG 0.17.0-derived zero-JIT native
  register-frame VM with portable C fallback), and WAMR stack;
- self-contained ESM bundles exporting `fetch(request)` (`capsid/app-v2`) or
  three-argument `fetch(request, env, ctx)` with `ctx.waitUntil(promise)` and
  recursively frozen per-Generation `env` (`capsid/app-v3`);
- Fetch, Headers, Request, Response, `.bytes()`, `scheduler.wait()`,
  request-local User Timing Level 3, `EventSource` (including
  `EventSource.from(readableStream)`), Streams, URL, Encoding, Crypto,
  Compression, MessageChannel, policy-isolated outbound HTTP/1.1 + HTTP/2
  connection pooling, and a WebAssembly subset;
- request-scoped async context, bounded `waitUntil` tail execution, timeout,
  cancellation, streaming, and credit backpressure;
- opt-in single-worker loopback CDP debugging and profiling (`--inspect*` in
  `LocalDevHost` when compiled with `CAPSID_ENABLE_DEBUGGER=ON`);
- a pinned WPT profile, explicit deviations, and process-level platform tests;
- process isolation, the Linux strict sandbox, Elastic OS Process Pools,
  tenant-wide `cgroup v2` memory limits, and capability policy;
- Binding v1 and Binding RPC v2 (`M4A`–`M4D`) with isolated User and Binding
  QuickJS runtimes, credit-backed stream proxies, `Request`/`Response` proxies,
  and `RpcTarget` handles.

The frozen `v0.4.1` workerd differential profile is
[`CAPSID-WORKERD-v1.20261010.1-default-v2`](docs/reference/web-conformance.md), while
`v0.4.2` and `v0.4.3` close `CAPSID-D010`, `CAPSID-D012`, and `CAPSID-D013` under the
default Web standards profile.
The exact global surface is recorded in
[`js/profile-manifest.js`](js/profile-manifest.js), the product boundary is
documented in [runtime architecture](docs/design/runtime/runtime-architecture.md),
the current cross-runtime contracts are documented in
[Binding v1 architecture and sandbox](docs/design/bindings/architecture-and-sandbox.md) and
[Binding RPC v2](docs/design/bindings/rpc-v2.md), and the
delivered `v0.5.0`–`v0.6.1` engineering designs are documented in
[engine foundation upgrade](docs/design/runtime/engine-foundation-upgrade.md),
[single-worker CDP debugger](docs/design/debugger/single-worker-cdp.md),
[Module Worker runtime](docs/design/runtime/module-worker-runtime.md), and
[Web Platform core and runtime utilities](docs/design/runtime/web-platform-core.md).

The remaining compatibility gaps against the roadmap target are:

- `capsid/app-v3` provides bounded per-request `ctx.waitUntil()` tails (`<= 30s`),
  not arbitrary unbounded post-response background daemons or
  `ctx.passThroughOnException()`; an accepted inbound WebSocket retains its own
  bounded connection owner separate from the HTTP/`waitUntil` tail token;
- `capsid_worker_spawn_ex(&config, NULL, &worker)` is HTTP-only (`app-v2`) by
  default on FetchRPC v4; independent duplex channels, Module Worker
  (`CAPSID_PROTOCOL_CAP_MODULE_WORKER`), and internal dev inspector frames
  (`kCapInspector`) require explicit v4 capability negotiation;
- `HTMLRewriter`, `nodejs_compat`, legacy Service Worker
  `addEventListener("fetch", ...)`, and Binding-v2 platform facades (`caches`,
  `cloudflare:sockets`, Service Binding RPC, `ASSETS`) are scheduled across
  `v0.7.0`–`v0.8.0`;
- Capsid does not consume Wrangler configuration or artifacts directly yet.

## Architectural Order

Protocol foundations and core runtime semantics come before platform facades
and CLI wrappers.

```text
minimal workerd/WebSocket behavior fixtures
                    |
                    v
       lifetime and stream state machines
             /                    \
            v                      v
 Host <-> Worker FetchRPC v4   User <-> Binding RPC v2   [v0.3.x - v0.4.x, delivered]
             \                    /
              v                  v
  Runtime upgrade + CDP debugger + Module Worker         [v0.5.0 - v0.5.2, delivered]
                    |
                    v
    Web Platform core and runtime utilities              [v0.6.0 - v0.6.1, current release]
                    |
                    v
            nodejs_compat + legacy SW                    [v0.7.0]
                    |
                    v
     Cache / TCP / Service Binding RPC / Assets          [v0.8.0]
                    |
                    v
           Wrangler compatibility layer                  [v0.9.0]
```

FetchRPC and Binding RPC remain separate protocol planes:

- **FetchRPC** crosses the Host/Worker process boundary and carries HTTP,
  Upgrade, WebSocket, Host-mediated service traffic, and opt-in loopback
  developer CDP frames (`kCapInspector` in `v0.5.0`).
- **Binding RPC** crosses QuickJS runtime boundaries inside a worker and
  carries capability calls, proxied streams, and remote objects.

They may share state-machine concepts such as resource IDs, credits,
cancellation, half-close, and owner tokens. They must not be forced into one
wire format or one trust boundary.

## Compatibility Policy

### Engine strategy

- `quickjs-turbo` (QuickJS-NG-derived zero-JIT native register-frame VM with
  portable C fallback, upgraded from `v0.15.1-turbo.8` to `1188f5e758e4` /
  `v0.17.0-turbo.9-28-g1188f5e` in `v0.5.0`) remains the JavaScript engine; V8 migration and a dual-engine
  architecture are out of scope.
- Engine compatibility means a tested ECMAScript syntax and behavior subset,
  measured with selected Test262 cases, WPT, and workerd differential tests.
- V8-specific behavior, JIT characteristics, GC details, and differences that
  cannot be reproduced reliably must be listed as explicit deviations.
- A workerd profile must apply the relevant workerd security restrictions,
  including restrictions on dynamic code and dynamic WebAssembly compilation.

### Version locks

Every Capsid minor release targeting workerd compatibility must record:

- the workerd commit;
- the Cloudflare compatibility date;
- the supported compatibility flags;
- the Wrangler and Cloudflare runtime type versions;
- the WPT and Test262 revisions;
- the compatibility matrix and exact deviations.

The current reference locks use:

- workerd release `v1.20261010.1`, source commit
  `8f311ae3e3cf3064983f56a6a1c8b7ee33d6b99f`;
- compatibility date `2026-08-20`, with no explicit compatibility flags;
- platform-specific binary digests and client versions in the committed
  [reference locks](tests/fixtures/workerd-ws/reference-lock.json).

Wrangler `4.124.0` remains a research target for a future compatibility layer,
not a shipped Capsid CLI. Reference binaries are deliberately pinned; "latest"
documentation does not mean silently upgrading third-party semantics.

An unknown date or unsupported compatibility flag must produce an actionable
error. Capsid must never silently ignore it.

### Profiles and compatibility

- The native Capsid runtime is the default and primary target.
- The `v0.3.x`+ Host requires `capsid/host-v2` and accepts `capsid/app-v2` (plus
  `capsid/app-v3` starting in `v0.5.0`). Each later schema defines its own
  support window.
- `capsid/app-v3` introduces native Module Worker fields (`request.tailTimeout`
  and `bindings.<id>.envName`) without requiring a vendor profile switch,
  compatibility date, or flags. Any future vendor adapter or compatibility
  profile remains contingent on a named application or deployment consumer
  and must be reviewed separately without regressing native Capsid defaults.
- The native Capsid runtime follows the applicable Web standards. A patch
  may correct a documented conflict when the release includes a normative
  reference, an independent regression case and an application-facing change
  note. Keep the pinned workerd result as a separate portability observation.

### Required revisions in the next design review

Subsequent milestone reviews must uphold the following product boundaries
before scheduling optional compatibility or extension features.

- **Native application model.** Native `capsid/app-v3` delivers
  `fetch(request, env, ctx)`, trusted Bindings and bounded `waitUntil` tails
  directly without a vendor profile gate. Any proposal to change public
  defaults for `v1.0` must cite concrete applications that require it.
- **Dynamic loading and fallback.** Compare the existing Host deployment and
  generation APIs with a concrete use case for application-initiated child
  Workers. Defer `WorkerLoader` and its caches and quotas until that case is
  established. Require a real origin or Host fallback provider and a routing
  use case before scheduling `passThroughOnException()`.
- **Portability and platform emulation.** For legacy Workers, compatibility
  flags, Wrangler commands and platform-specific APIs, name the application
  or tool that needs each behavior. Keep Web standards and framework tests
  as independent checks. Record workerd-specific differences under their
  profile and review any change to Capsid's public defaults.
- **Deployment evidence.** Evaluate native features against Capsid's own
  use cases, including C embedding, Binding isolation and elastic pools.
  Include the effect on worker density and neighboring applications' tail
  latency when a proposed feature consumes shared resources.

## Version Roadmap

### v0.2.x (`v0.2.0`–`v0.2.2`, Delivered): Frozen HTTP Runtime Baseline

Historical stable line superseded by `v0.4.x`–`v0.6.1`:

- shipped the initial HTTP Runtime, C ABI v7, FetchRPC v3, Binding v1, and
  `CAPSID-MIN-2025-subset-v0` behavior as the compatibility and performance
  baseline for subsequent protocol work;
- published signed release packages, checksums, SBOMs, build identity, and
  hosted qualification evidence across Linux, macOS, and Windows.

### v0.3.x (`v0.3.0`–`v0.3.2`, Delivered): FetchRPC v4 WebSockets, `quickjs-turbo`, Config v2, Elastic Pools, and C ABI v8

References: [FetchRPC v4 wire reference](docs/reference/protocol/fetchrpc-v4.md) ·
[WebSocket semantics](docs/reference/protocol/websocket-semantics.md) ·
[Config v2 & elastic pools design](docs/design/host/config-v2-schema.md) ·
[v0.3.0 qualification](docs/history/v0.3.0/release-qualification.md) ·
[v0.3.2 review](docs/history/v0.3.2/README.md).

Delivered across the `0.3.x` beta series (consolidated and promoted into `v0.4.x`):

- **FetchRPC v4 & full-duplex WebSockets (`v0.3.0`)**: version/capability
  negotiation, independent `channel_id` A2 channel layout, confirmation and
  terminal barriers, inbound `WebSocketPair` / HTTP `101` Upgrade, outbound
  `ws`/`wss` under egress policy, Upgrade-fetch metadata/body fallback,
  bidirectional credit backpressure, and bounded connection-lifetime cleanup;
- **`quickjs-turbo` native register-frame VM (`v0.3.1`)**: replaced stock
  QuickJS-NG dispatch with pinned `vendor/quickjs-turbo` (`v0.15.1-turbo.8`,
  `8fcb4751`) across four native backends (`LINUX_X86_64`, `LINUX_AARCH64`,
  `MACOS_X86_64`, `WIN_X86_64`) plus portable C fallback (`PORTABLE`),
  density-preserving defaults (`QJS_SetTurboDefaults`, pre-`READY`
  `JS_PurgePropertyIC`), and five-platform native Release packaging;
- **Config v2, Elastic OS Process Pools, C ABI v8 & IPC fast paths (`v0.3.2`)**:
  orthogonal `capsid/host-v2` and `capsid/app-v2` schemas retiring legacy v1
  config and CLI modes, unified managed-isomorphic `capsid-host --app-dir`,
  per-app `minReady..maxWorkers` pools with scale-to-zero, isolated health
  probes, two-stage tenant-fair eviction (`GlobalEvictionCoordinator`,
  `85% / 75%` hysteresis), drain-safe rolling generations, tenant-wide Linux
  delegated `cgroup v2` `memory.max`, `CAPSID_ABI_VERSION == 8` (FetchRPC
  v4-only default, Build Info v2, Capability Policy v2), and HTTP/stream IPC
  batching optimizations.

### v0.4.x (`v0.4.0`–`v0.4.3`, Delivered): Binding RPC v2, Native Hot Paths, Standards Alignment, and Stream Hardening

Design spec: [Binding RPC v2](docs/design/bindings/rpc-v2.md) ·
developer guide: [docs/guides/use-binding-rpc-v2.md](docs/guides/use-binding-rpc-v2.md) ·
runnable showcase: [examples/binding-rpc-v2/README.md](examples/binding-rpc-v2/README.md) ·
benchmarks: [docs/reference/benchmarks.md](docs/reference/benchmarks.md).

Delivered in official `v0.4.0` and `v0.4.1` (C ABI v8, FetchRPC v4-only,
`capsid/binding-v1` compatible):

- **Binding RPC v2 (`M4A`–`M4D`)**:
  - bidirectional credit-based `ReadableStream` and `WritableStream` proxies
    (`64 KiB` window/chunk slicing, `2 MiB` staging ceiling, cancel/abort/error
    propagation, cross-request ownership fencing);
  - controlled `Request` and `Response` proxies (inline `<= 64 KiB` fast path,
    credit-backed streaming bodies, immutable headers, multi-value `Set-Cookie`,
    `Request.signal` propagation, atomic rollback);
  - native-branded `RpcTarget` remote object and method stubs with nested
    handles, request-bounded leases, explicit `.dispose()` /
    `[Symbol.dispose]()` / `[Symbol.asyncDispose]()`, fault-isolated bounded
    disposal, and asynchronous QuickJS GC-finalizer fallback;
  - `{ signal, timeoutMs }` call options (deadline tightening only),
    cancellation, recursive cycle-safe late-result disposal, structured remote
    errors, three-tier quota ledger (per-request / per-Binding / per-worker),
    and fair immediate shared-loop scheduling across User and Binding runtimes;
- **Native hot-path and release hardening (`v0.4.1`)**: native
  HTTP/Fetch/URL/Encoding fast paths, cross-platform CI/packaging fixes, and
  the formal `v4` local rebuild benchmark baseline (`e099b36`). Real sockets,
  files, SQLite, WASI, and future Cache handles remain strictly inside trusted
  Binding Runtimes while the zero-Binding fast path stays unaffected.

### v0.4.2 (Published Official Release): Worker Resource Limits and Web API Standards Alignment

Published across all five native platforms (`128e385c`, preserving `capsid/app-v2`, `capsid/host-v2`, C ABI v8, and FetchRPC v4):

- **Platform worker resource limits** ([design](docs/design/host/platform-resource-limits.md)):
  - resolve Host ceilings and built-in defaults once in `compile_policy` before
    spawn (`worker.memoryMax` independent of `worker.jsHeap`; `jsHeap` and
    `fileDescriptors` clamped to Host maximums; upfront validation for
    `jsHeap <= memoryMax`, `jsHeap <= INT_MAX`, and `fileDescriptors` in
    `4..UINT32_MAX`);
  - delegated Linux cgroup v2 per-worker `memory.max` (lifting the SDK's
    implicit 256 MiB `RLIMIT_AS` guard when `memoryMax > 256MiB`, verified with
    >256 MiB retention and independent 16 MiB OOM-kill isolation);
  - Windows Job Object commit limit wired to finite `worker.memoryMax` (256 MiB
    SDK default when omitted); macOS `RLIMIT_NOFILE` + JS heap enforcement with
    `process_memory_limit = 0` and ASan/TSan zero-default compatibility.
- **Web API standards alignment and ownership diagnostics** ([design](docs/design/runtime/web-api-standards.md)):
  - RFC 6455 / WHATWG WebSocket text/binary framing (`USVString` lone-surrogate
    replacement, strict cross-fragment UTF-8 `1007` close, `send(Blob)`, strict
    outbound client close codes and `bufferedAmount`);
  - Fetch `Headers` live sorted/combined iteration, Web IDL `ByteString` /
    `record<>` / `sequence<>` conversion, `RequestInit` 15-member lexicographical
    order (`duplex` and `priority`), `ResponseInit` (`unsigned short` `status`,
    `ByteString` `statusText`), mutable `HeadersInit` snapshot isolation,
    deferred HTTP header field-name fill, `Response.json` stage order, and
    `Request.referrer` (`"about:client"` default + Binding RPC propagation);
  - HTML `MessagePort` initially disabled FIFO macrotask queue with structured
    clone and atomic transfer, DOM `EventTarget` (`capture`/`passive`,
    `reportError` without aborting siblings, `isTrusted`, `CustomEvent.detail`),
    and `PromiseRejectionEvent` (shipped as `0081-standards-events-and-rejection.patch` in `v0.4.2`, now consolidated into `patches/txiki/0006-standards-event-target-and-fetch.patch`,
    closing `CAPSID-D010`, `CAPSID-D012`, and `CAPSID-D013` and passing 36/36
    `promise-rejection-events.js` with zero timeouts);
  - Capsid-owned English cross-request ownership and illegal-receiver diagnostics
    without vendor support URLs. See the
    [v0.4.2 verification runbook](docs/history/v0.4.2/implement-platform-and-web-api-fixes.md).

### v0.4.3 (Delivered): Fetch/Streams Public API Hardening, 0 B Long-Stream Stability, and Host Diagnostics

Published across all five `v0.4.x` native platforms (`12d5a313`, preserving `capsid/app-v2`, `capsid/host-v2`, C ABI v8, and FetchRPC v4):

- **Fetch, Streams, WebSocket, and SSE public API hardening** ([historical execution plan](docs/history/v0.4.3/execution-plan.md)):
  - strict Web IDL / Fetch / Streams brand checks, header and body lifecycle validation, `0 B` open-stream memory delta across 80,000-chunk stream pipelines and 30-minute SSE soaks (`62ed82b` benchmark & stability baseline);
  - handler and Binding context isolation, sanitized HTTP 500 error recovery under bounded JS heap exhaustion, post-first-chunk stream-fault connection closure, and Host CLI/secret-reader diagnostics.

> **Feature prioritization (`v0.5.0`–`v0.7.0` core runtime + debugger + `nodejs_compat` first):**
> The feature roadmap front-loads **`v0.5.0` (Runtime Upgrade,
> Single-Worker CDP Debugger, and Module Worker Runtime Model)**, **`v0.6.0`
> (Web Platform Core and Runtime Utilities)**, and **`v0.7.0` (Practical Node
> Compatibility and Legacy Workers)** before taking on **`v0.8.0` (Platform
> Capabilities on Binding v2)** and **`v0.9.0` (Wrangler-Compatible Workflow)**.

### v0.5.0–v0.5.2 (Delivered): Runtime Upgrade (`txiki.js v26.11.0` + `quickjs-turbo` `1188f5e758e4`), Single-Worker CDP Debugger, and Module Worker Runtime Model

Delivered design specs: [Engine foundation upgrade](docs/design/runtime/engine-foundation-upgrade.md) · [Single-worker CDP debugger](docs/design/debugger/single-worker-cdp.md) · [Module Worker runtime](docs/design/runtime/module-worker-runtime.md) · runnable showcase: [examples/module-worker/README.md](examples/module-worker/README.md).

Combines the runtime foundation upgrade and loopback developer CDP debugger
integration with the Module Worker runtime contract:

- **Runtime foundation upgrade & restricted-core hardening**:
  - upgrade pinned `vendor/txiki.js` to `v26.11.0` (`5133e8a48d57`) and
    `vendor/quickjs-turbo` to `1188f5e758e4` (`v0.17.0-turbo.9-28-g1188f5e`), eliminate the
    `pnpm` build dependency, adopt two-stage overlay patching, and contiguously
    renumber `patches/txiki/0001..0009`;
  - fail-closed removal of `file:` module loading and `fetch('file://...')`,
    compile-time exclusion of `mod_channel.c`/`BroadcastChannel` and
    `tjs:internal/home`, HTTP/3 and shared cookie-jar disabled;
  - enable two-tier policy-isolated outbound **HTTP/2 connection pooling**
    (independent Authority + authorized numeric IP + live peer verification,
    RFC 9113 `SID 1` cancellation semantics) and production-bounded
    **`EventSource`** (including `EventSource.from(readableStream)` and a
    `1 MiB` single-event hard cap).
- **Single-worker loopback CDP debugger & profiler (`LocalDevHost` only)**:
  - split serverless `qjs-cdp-core` statically so `capsid-worker` links zero
    `cdp-server` socket or thread symbols under LTO and non-LTO builds across
    all seven native release targets;
  - add dev-only loopback CLI flags (`--inspect`, `--inspect-brk`,
    `--inspect-wait`, `--inspect-bindings`, `--inspect-brk-binding`,
    `--inspector-ready-fd`, `--inspect-attach-timeout-ms`, `--artifact-mode`,
    `--bytecode-version`) with `Host`/`Origin` anti-rebinding/anti-CSWSH gates
    and FetchRPC v4 `kCapInspector` frames (`29..31`);
  - support breakpoints, stepping, scope inspection, bounded embedded CPU
    `Profiler`, cancelable four-class peak-bounded `HeapSnapshot`, multi-target
    in-process JS Binding debugging, pre-flush shutdown unblocking (`op = 5` /
    `op = 14`), Runtime-owned zero-allocation/zero-callback hard unwind, and
    persistent cross-turn terminal microtask isolation (`TJS_StopRuntimeMicrotasks`,
    `JSJobEntry::subscriber_origin`, pooled `RequestToken::reset()`, disjoint
    Binding `call_id` spaces).
  - in `v0.5.1`, harden `InspectorService` with transient/FD-exhaustion
    `do_accept()` resiliency (`50 ms` timer-backed backoff), `10 s` /
    `64`-connection HTTP discovery bounds, a `32 MiB` Worker-to-Host IPC
    reassembly cap (`1009`), and local JSON-RPC `-32700` / `-32600` rejection
    without inbound quota leakage, alongside fail-closed `safe_fd_read` trailing
    growth probes, `--inspect*=<spec>` container relay parsing + `socat`
    liveness checks, and 4-layer `docker/Dockerfile` caching.
- **Module Worker runtime model**:
  - introduce native `capsid/app-v3` (with `request.tailTimeout` and
    `bindings.<id>.envName`, inheriting `v0.4.2` resolved resource limits)
    without requiring a vendor profile switch, compatibility date, or flags;
  - support both `export default { fetch(request, env, ctx) {} }` (preserving
    the default-export receiver) and named `export function fetch(request, env, ctx) {}`
    with stable, recursively frozen per-Generation `env` identity (authorized
    plain vars, secrets, and Binding facades) and extensible per-request `ctx`;
  - implement `ctx.waitUntil(promise)` with a response-independent tail phase,
    all-settled behavior, cancellation, and a 30-second default upper bound
    reducible by a Host (including `0s` to suppress the tail extension), plus
    cancellation of unregistered detached work.

`v0.5.0` Module Worker implementation depends on the qualified
[v0.4.2 resource-limit baseline](docs/design/host/platform-resource-limits.md):
`capsid/app-v3` preserves `v0.4.2` resolved worker memory, JS heap, and file
descriptor limits, keeps existing per-channel send and reassembly limits
unchanged, and keeps listener raw HTTP header limits, normalized header limits,
and encoded IPC frame limits distinct.

Acceptance: all `Stage 0`–`Stage 7` exit gates in
[Engine foundation upgrade](docs/design/runtime/engine-foundation-upgrade.md) and
[Single-worker CDP debugger](docs/design/debugger/single-worker-cdp.md) plus all
`Stage M0`–`Stage M5` exit gates in
[Module Worker runtime](docs/design/runtime/module-worker-runtime.md)
pass with zero throughput or memory-density regression when `--inspect` is
disabled; concurrent requests cannot exchange `env`/context state; response
completion, streaming, `waitUntil`, disconnect, timeout, shutdown, rejection,
and worker replacement are deterministic and leak-free.

### v0.6.0–v0.6.1 (Current Release): Web Platform Core and Runtime Utilities

Delivered design spec: [Web Platform core and runtime utilities](docs/design/runtime/web-platform-core.md) · conformance & differential ledgers: [docs/reference/web-conformance.md](docs/reference/web-conformance.md).

Delivered across `v0.6.0`–`v0.6.1` (`0.6.1`, preserving `capsid/app-v2`, `capsid/app-v3`, `capsid/host-v2`, `capsid/binding-v1`, C ABI v8, Capability Policy v2, and FetchRPC v4-only):

- **WinterTC / ECMA-429 & WHATWG Web Platform core primitives (`CAPSID-MIN-2025-subset-v1`)**:
  - `Request.prototype.bytes()`, `Response.prototype.bytes()` (including Binding RPC v2 proxies), `Blob.prototype.bytes()`, and `File.prototype.bytes()` backed by strict `Uint8Array` chunk validation;
  - `Scheduler` (`Illegal constructor`) and frozen `globalThis.scheduler.wait(delay, options)` with `AbortSignal` fast-path/in-flight cancellation and `RequestToken` lifetime binding;
  - request-local W3C User Timing Level 3 (`PerformanceEntry`, `PerformanceMark`, `PerformanceMeasure`, `performance.mark`/`measure`/`clearMarks`/`clearMeasures`/`getEntries*`, capped at 256 entries per `RequestToken` with zero cross-request leakage) and WHATWG `Console` `%s/%d/%i/%f/%o/%O` cycle-safe formatting.
- **Single-source Web IDL repairs, clocks, timers, and engine policy gates**:
  - in-place `txiki-polyfills` overlay hardening for `AbortController`/`AbortSignal` (illegal direct constructor, prototype `signal` getter, single-pass `AbortSignal.any`, `[EnforceRange]` `AbortSignal.timeout` with `setTimeoutUnref` retirement), `Blob`/`File` (stream-override-immune `#parts`, `EndingType` validation, `[Clamp] long long` `slice`), `FormData` (private `#entries`, `USVString`, 3-arg `Blob` check, LF-preserving multipart serialization, 128-bit CSPRNG boundaries), `SubtleCrypto` (detached buffer copy, single-getter AES normalization, ECDSA/Ed25519 signature-length `false`, C-level `webcrypto.c` `RequestToken` error-path release), and `application/x-www-form-urlencoded` raw-byte UTF-8 decoding;
  - Unix Epoch `performance.timeOrigin`, User Runtime top-level timer denial (`CAPSID_TOP_LEVEL_IO_DENIED`), and opt-in `CAPSID_PERMISSION_ENGINE` / `permissions.engine.deny: ["eval", "wasm"]` (keeping dynamic JS and interpreted WAMR Wasm enabled by default so Elysia `1.4.32` runs out of the box).
- **Expanded WPT, Public API repair closure, and ES2022–ES2025 Test262 differential ledger**:
  - expanded pinned WPT corpus from 84 to **175** upstream files with zero new waivers;
  - closed all 12 `v0.5.0` → `v0.6.0` public API repairs (**42/42** standards rules, **45/45** design rules, **36/36** protected `v0.4.2`/`v0.5.0` repairs);
  - added SHA-256-locked 80-file ES2022–ES2025 `tests/test262/` gate (`160/160` strict/non-strict runs passing with **160/160** parity against locked `workerd v1.20261010.1` in `docs/data/test262-differential-v060.json`).

### v0.7.0: Practical Node Compatibility and Legacy Workers

- Under `nodejs_compat`, implement `Buffer`, a restricted `process`, and
  `AsyncLocalStorage`.
- Add practical subsets of `node:assert`, `node:buffer`, `node:events`,
  `node:util`, `node:path`, `node:url`, `node:querystring`, `node:timers`,
  `node:timers/promises`, `node:crypto`, and `AsyncLocalStorage` from
  `node:async_hooks`.
- Expose only the Host-provided environment snapshot through `process.env`.
- Add legacy `addEventListener("fetch", ...)`, `FetchEvent`, `respondWith()`,
  and event-side `waitUntil()` compatibility. Module Workers remain preferred.

Acceptance: selected npm and framework fixtures pass absolute assertions and
workerd differential tests. Unsupported Node modules fail explicitly instead
of providing successful no-op stubs.

### v0.8.0: Platform Capabilities on Binding v2

Implement workerd-shaped facades backed by Binding v2:

- `caches.default`, `caches.open()`, and `Cache.match/put/delete`;
- `cloudflare:sockets.connect()` with `readable`, `writable`, `opened`,
  `closed`, `close()`, and `startTls()`;
- Service Binding `fetch()`, ordinary method calls, `WorkerEntrypoint`,
  `RpcTarget`, and remote stubs;
- `env.ASSETS.fetch()` and static asset serving.

For TCP, the native socket remains in a trusted Binding Runtime. The User
Runtime's readable/writable streams proxy bytes through Binding RPC v2 with
bounded credits. A Service Binding may target a Host-provided package or a
Host-routed Capsid application, but the application cannot select an arbitrary
privileged target.

Acceptance: TLS upgrade, TCP half-close, slow consumers, streamed Cache bodies,
conditional cache behavior, RPC disposal, service failure, disconnect,
deadline, quota, and policy denial all pass end-to-end and sandbox tests.

### v0.9.0: Wrangler-Compatible Workflow

- Publish `@capsid/wrangler` with `capsid-wrangler build`, `dev`, and `deploy`.
- Use a pinned Wrangler/esbuild dry-run build rather than copying or forking
  Wrangler's bundler.
- Support TOML, JSON, and JSONC plus `name`, `main`, `compatibility_date`,
  `compatibility_flags`, environments, vars, define, tsconfig, custom build,
  rules, minify, no-bundle, assets, `.dev.vars`, and `.env` overrides.
- Make `dev` watch, rebuild, start Capsid Host (integrating with `v0.5.0`
  loopback `--inspect*` debugging), select a port, and replace the local
  Generation gracefully.
- Make `deploy` produce an immutable Capsid Generation, translate App v3
  configuration, and call the existing Capsid Admin API.
- Reject cloud-only configuration and unsupported product Bindings with exact
  field-level diagnostics.

Acceptance: representative Wrangler HTTP Worker and Assets projects complete
build, dev, and deployment to Capsid Host without source changes. A failed
build or warm-up cannot replace the active Generation.

### v0.10.0: Compatibility Convergence and Hardening

- Run real Wrangler templates and the Cloudflare build targets of Hono,
  itty-router, H3, and Elysia end to end.
- Expand WPT, Test262, compatibility date/flag, concurrency, duplex transport,
  Binding v2, and sandbox coverage.
- Generate a workerd upgrade report covering API, behavior, type, performance,
  and security-boundary changes.
- Establish regression budgets for cold start, fixed HTTP responses, streaming,
  WebSocket, Cache, TCP, and RPC.
- Publish machine-readable compatibility results and user-facing deviations.

Acceptance: the full CI, sanitizer, fuzz, privileged sandbox, soak, and
performance gates pass, and every omitted capability is visible in the
compatibility report.

### v1.0.0: Stable Native & Compatibility Contract

- Stabilize native `capsid/app-v3`, `capsid/host-v2`, the current C ABI, and
  Binding v2 under Capsid's native runtime defaults.
- Any optional vendor adapter or compatibility profile (such as a Wrangler
  compatibility subset) remains opt-in and contingent on named consumer
  requirements, without altering native Capsid defaults.
- Require every future breaking behavior change to enter through an explicit
  versioned schema or capability gate.

## Test and Release Gates

Every compatibility release must provide:

1. differential results from identical fixture bundles on pinned workerd and
   Capsid builds;
2. pinned WPT and selected Test262 results;
3. process tests for request, cancel, stream, timeout, Upgrade, duplex channel,
   and lifecycle behavior;
4. Wrangler fixtures for TOML/JSONC, environment inheritance, rebuild, assets,
   dry-run artifacts, and Admin API deployment;
5. Binding v2 backpressure, disconnect, leak, deadline, quota, ownership, and
   sandbox tests;
6. ASan, UBSan, TSan, fuzz, Linux privileged sandbox, and soak evidence;
7. machine audits of globals, modules, compatibility flags, and deviations;
8. performance comparisons with the preceding Capsid release and the pinned
   workerd baseline.

Differential tests are not sufficient by themselves. Fixtures must retain
independent absolute assertions so that identical failures in both runtimes do
not appear as compatibility.

## Explicitly Out of Scope Through v1.0

- R2, D1, KV, Durable Objects, Queues, AI, Analytics, and Email;
- Cron/Scheduled, Queue, and Email event handlers;
- Cloudflare accounts, authentication, remote resource provisioning, and
  deployment to Cloudflare;
- launching Capsid directly through the unmodified `npx wrangler dev` command;
- HTMLRewriter, inbound TCP listeners, browser DOM, Window, and Document;
- complete Node.js, child processes, worker threads, native addons, or ambient
  process/OS authority;
- V8 JIT, V8 bytecode, V8 GC, V8-specific inspector/profiler internals, or V8
  performance equivalence (Capsid's `v0.5.0` CDP debugger is loopback-only,
  single-worker, and backed by `quickjs-turbo` `qjs-cdp-core`);
- every workerd compatibility flag or every Cloudflare Runtime API.

Production isolation remains a Linux strict-sandbox contract. macOS and
Windows remain native development targets and do not claim equivalent
production isolation.

## Upstream References

- [workerd repository](https://github.com/cloudflare/workerd)
- [Workers Runtime APIs](https://developers.cloudflare.com/workers/runtime-apis/)
- [JavaScript and Web Standards](https://developers.cloudflare.com/workers/runtime-apis/web-standards/)
- [Fetch Handler and ExecutionContext](https://developers.cloudflare.com/workers/runtime-apis/handlers/fetch/)
- [Compatibility Flags](https://developers.cloudflare.com/workers/configuration/compatibility-flags/)
- [Wrangler Configuration](https://developers.cloudflare.com/workers/wrangler/configuration/)
- [Wrangler Bundling](https://developers.cloudflare.com/workers/wrangler/bundling/)
- [Cache API](https://developers.cloudflare.com/workers/runtime-apis/cache/)
- [TCP sockets](https://developers.cloudflare.com/workers/runtime-apis/tcp-sockets/)
- [Workers RPC](https://developers.cloudflare.com/workers/runtime-apis/rpc/)
- [WebSockets](https://developers.cloudflare.com/workers/runtime-apis/websockets/)
