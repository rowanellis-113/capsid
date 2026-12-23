# Current Status and Data Scope

## v0.7.0 source checkout

The [v0.7.0 release notes](../../release-notes/v0.7.0.md) cover the changes since
`v0.6.1`. The checkout builds as `0.7.0` with C ABI v8 and FetchRPC v4.
It includes the [native strict sandbox](platform-support.md#strict-sandbox)
for Linux, macOS and Windows, QuickJS-Turbo v0.18.0-turbo.4, and
[optional Node.js APIs](../guides/use-nodejs-compat.md).

The published packages, qualification runs and benchmark records below belong
to the versions named in each record. Qualification for this checkout is pending.

## Published evidence

The [machine-readable release record](../data/current-status.json) binds the 2026-12-15 official `v0.6.1` publication, source locks and local benchmark to their recorded inputs.

## `v0.6.1` Published Official Release Scope

Capsid `v0.6.1` (`runtimeVersion: 0.6.1`, profile `CAPSID-MIN-2025-subset-v1`, public C ABI v8, Capability Policy v2, Protocol Descriptor v3, FetchRPC v4-only) delivers Tier 1 multi-tenant memory density hardening (`tjsc -m -s -s`, high-water IPC buffer shrinking, dynamic `BoundedIdSet`, and capability-aware `worker_startup_policy.h`) and Phase 1 large-bundle (`1M`) local bytecode caching (`quickjs-turbo` patch `0010` with `QJS_SetImmutableSource` / `JS_WRITE_OBJ_SOURCE_OFFSETS` / 4-byte-aligned inline `pc2line_buf`, pure-compute sandboxed `capsid-worker --compile-module`, C ABI `CAPSID_PROTOCOL_DESCRIPTOR_VERSION_3` read-only borrowed source handles, and `CPBCAC01` sidecars in `ManagedHost` and `LocalDevHost`), enforces `CAPSID_PERMISSION_ENGINE` `"wasm"` denial at the native C/WAMR boundary across both `tjs_wasm_parsemodule` and `tjs_wasm_validate` alongside prototype-chain `WebAssembly.Module` (`Function.prototype`) and `WebAssembly` (`Object.prototype`) hardening, enforces authoritative Host-owned `Access-Control-Allow-Credentials` stripping and RFC 9110 §5.3 multi-line `Access-Control-Request-Headers` validation in `ListenerCors`, captures per-Binding `clearUserTimingScope` callbacks to isolate and immediately reclaim Binding Runtime User Timing scopes across RPC calls, startup, cancellations, and handle/stream callbacks, hardens `Console`, `scheduler.wait()`, `FormData`, and `WebAssembly.compileStreaming()` against prototype pollution and large-delay wraparound, and completes `permissions.engine.deny` schema documentation on top of `v0.6.0` (`c6ca8551`).

Capsid `v0.6.0` (`runtimeVersion: 0.6.0`, qualified at `c6ca855139c2c9e608f04b09ebcaa2ddf6efe68d`, non-prerelease, profile `CAPSID-MIN-2025-subset-v1`, public C ABI v8, Capability Policy v2, FetchRPC v4-only, superseding `v0.5.2`, `v0.5.1`, `v0.5.0`, `v0.4.3`, `v0.4.2`, `v0.4.1`, `v0.4.0`, `v0.2.2`, and `0.3.x`) delivers Web Platform Core and Runtime Utilities (`Request`/`Response`/`Blob`/`File` `.bytes()`, `scheduler.wait()`, request-local W3C User Timing Level 3, WHATWG `Console` formatting, single-source `AbortSignal`/`Blob`/`FormData`/`SubtleCrypto` hardening, Unix Epoch `performance.timeOrigin`, User Runtime top-level timer denial, `CAPSID_PERMISSION_ENGINE` `eval`/`wasm` gates, 175-file SHA-locked WPT suite, and 80-file ES2022–ES2025 Test262 `workerd` differential gate) while preserving 100% backward compatibility with `capsid/app-v2`, `capsid/app-v3`, `capsid/host-v2`, and `capsid/binding-v1`.

It retains `v0.5.2`'s (`1661d04f`) zero-copy Binding secret memory scrubbing (`WorkerStartupState` + `WorkerRuntime`), prototype-setter-immune Binding RPC array materialization (`JS_DefinePropertyValueUint32`), pure-C arbitrary-precision `BigInt` materialization without `JS_Eval` or `<binding-bigint>` CDP pollution, strict port/path/secret-key validation, single-pass Managed Host `bindingsRoot` startup scanning, and per-worker `reaping_credited` eviction memory admission, building on `v0.5.1` (`c58ba57a`), which hardens the single-worker loopback CDP debugger (`do_accept()` resiliency across transient/FD-exhaustion errors, `10 s` / `64`-connection HTTP discovery bounds, `32 MiB` Worker-to-Host IPC fragment reassembly `1009` cap, and local JSON-RPC `-32700` / `-32600` rejection without inbound quota leakage), fail-closes `safe_fd_read` trailing growth-probe I/O errors, and upgrades `docker/capsid-entrypoint.sh` (`--inspect*=<spec>` + `socat` liveness checks) and 4-layer `docker/Dockerfile` caching on top of `v0.5.0` (`05953ce7`).

It retains `v0.5.0`'s embedded engine foundation (`vendor/txiki.js` `v26.11.0` `5133e8a4` + `vendor/quickjs-turbo` `1188f5e7` `v0.17.0-turbo.9-28-g1188f5e` with 9 contiguous SDK patches `0001..0009`), global `EventSource` client support, policy-isolated HTTP/1.1 + HTTP/2 client connection pooling, single-worker loopback CDP debugging (`--inspect*`, FetchRPC wire `v4` frames `29..31`, `CAPSID_ENABLE_DEBUGGER=ON|OFF`), and the Native Module Worker runtime (`capsid/app-v3`, FetchRPC wire `v4` `kCapModuleWorker` bit 9 & `kTailLifecycle` frame `32`, C ABI v8 `CAPSID_PROTOCOL_DESCRIPTOR_VERSION_2` / `CAPSID_PROTOCOL_CAP_MODULE_WORKER` / `CAPSID_EVENT_TAIL_LIFECYCLE`, recursively frozen `env`, `ExecutionContext.waitUntil`, dual-branch `101` owner split, and Host `active_tails` / dual-path local cancel / probe occupancy / EXIT lease ownership) alongside the 7-platform `manylinux_2_28` (`linux-gnu`) + static `linux-musl` release matrix, multi-arch GHCR runtime/benchmark images, and `bench/bench.py`.

The latest captured GitHub Release record in [`docs/data/release-status.json`](../data/release-status.json) is official `v0.6.1` (`372b29874dfadecafc5f6639ab58add64cd3cd00`, non-prerelease, 23 verified assets, plus multi-arch `linux/amd64` + `linux/arm64` public GHCR images `ghcr.io/rowanellis-113/capsid:v0.6.1` and `ghcr.io/rowanellis-113/capsid-bench:v0.6.1`). It builds directly on `v0.6.0`, `v0.5.2`, `v0.5.1`, `v0.5.0`, and `v0.4.3` Fetch/Streams public API hardening (45/45 design rules, 42/42 standards rules, 36/36 historical `v0.4.2`/`v0.5.0` repair checks), 0 B open-stream memory growth across 80k-chunk Streams pipelines, 30-minute continuous SSE soaks, and 80k-frame WebSocket stability tests, and `--help`/`--version` plus `fields.resourceLimits` diagnostics. The latest accepted local benchmark session is the **2026-12-15** `capsid-perf-lane-v4` WSL2 local rebuild (`0.6.1` at `9649f8e`, `CAPSID_ENABLE_DEBUGGER=OFF`, against `workerd v1.20261202.1`, `Node.js v26.13.1`, `Bun 1.4.5`, and `Deno 2.9.8`), accompanied by same-build Release+LTO WebSocket, 80k Streams, and 30-minute SSE stability evidence (`docs/data/stability-v061.json`). See [Engine foundation upgrade](../design/runtime/engine-foundation-upgrade.md), [Single-worker CDP debugger](../design/debugger/single-worker-cdp.md), [Native Module Worker runtime](../design/runtime/module-worker-runtime.md), [Use Binding RPC v2](../guides/use-binding-rpc-v2.md), [Binding RPC v2 design](../design/bindings/rpc-v2.md), [Config v2 design](../design/host/config-v2-schema.md), and [Benchmarks](benchmarks.md).

Via the upstream `quickjs-turbo::qjs` CMake target (with local LTO isolation),
non-sanitizer builds auto-enable the zero-JIT native register-frame interpreter
across all four source-level native backends supported by `quickjs-turbo`:
Linux x86-64 (`LINUX_X86_64`, GCC 13+, glibc/musl), Linux ARM64
(`LINUX_AARCH64`, GCC 13+, glibc/musl without default BTI/PAC), macOS Intel
x86-64 (`MACOS_X86_64`, AppleClang/Clang), and Windows x86-64 (`WIN_X86_64`,
MSVC `cl.exe` + `ml64.exe` or `clang-cl`, zero GNU binutils), with automatic
fallback to the portable C backend (`PORTABLE`, retaining Hybrid GC and C-level
backports) on Apple Silicon and sanitizers. Worker startup configures
`quickjs-turbo` explicitly via `quickjs-turbo.h` (`QJS_SetTurboDefaults` in
`src/worker_main.cc`) with `own_bytecode_tail = QJS_TURBO_OFF` and
`property_ic = QJS_TURBO_ON` (`property_ic_warmup = 12`), plus a pre-`READY`
`JS_PurgePropertyIC(rt)` pass in `src/worker_runtime.cc`.
See [source formatting](../guides/format-source.md) for exact-byte
exclusions and [package architecture](../guides/install-packages.md#development-package-matrix)
for the seven-platform archive matrix.

## Release and Development Channels

| Item | Current recorded value | Boundary |
| --- | --- | --- |
| Official release (`Latest`) | [v0.6.1](https://github.com/rowanellis-113/capsid/releases/tag/v0.6.1) | Official non-prerelease GitHub `Latest`, published 2026-12-15 (`releaseId: 483769304`, 23 assets + 2 multi-arch GHCR images) |
| Qualified `v0.6.1` release source | `372b29874dfadecafc5f6639ab58add64cd3cd00` | Tree `56bb088174cb37e5f8948f58a1f3936da3549dcb` |
| Public C/C++ interface | C ABI v8; Build Info v2; capability policy v2; Protocol Descriptor v3 | Preserves ABI v8 across `v0.4.0`–`v0.6.1` (`v0.5.0` adds additive `CAPSID_PROTOCOL_DESCRIPTOR_VERSION_2` / `CAPSID_PROTOCOL_CAP_MODULE_WORKER` / `CAPSID_EVENT_TAIL_LIFECYCLE`; `v0.6.0` adds `CAPSID_PERMISSION_ENGINE`; `v0.6.1` adds additive `CAPSID_PROTOCOL_DESCRIPTOR_VERSION_3` borrowed read-only source handles); rebuild embedders upgrading from `v0.2.x` against ABI v8 |
| Wire and Binding protocols | FetchRPC v4-only; Binding RPC v2 | Legacy FetchRPC v3 retired; `capsid/binding-v1` and `capsid/app-v2` preserved alongside `capsid/app-v3` and FetchRPC v4 frames `29..32` |
| Pinned vendor (`v0.5.0`–`v0.6.1`) | txiki.js `v26.11.0` (`5133e8a4`) + quickjs-turbo `1188f5e7` (`v0.17.0-turbo.9-28-g1188f5e`), 10 contiguous SDK patches (`0001..0010`) | Upgraded from `v0.4.3` (txiki.js `v26.6.0` + quickjs-turbo `v0.15.1-turbo.8`, 81 patches); `v0.6.1` adds patch `0010` (`QJS_SetImmutableSource`, `JS_WRITE_OBJ_SOURCE_OFFSETS`, 4-byte-aligned inline `pc2line_buf`) |
| Previous releases (archived) | [v0.6.0](https://github.com/rowanellis-113/capsid/releases/tag/v0.6.0) · [v0.5.2](https://github.com/rowanellis-113/capsid/releases/tag/v0.5.2) · [v0.5.1](https://github.com/rowanellis-113/capsid/releases/tag/v0.5.1) · [v0.5.0](https://github.com/rowanellis-113/capsid/releases/tag/v0.5.0) · [v0.4.3](https://github.com/rowanellis-113/capsid/releases/tag/v0.4.3) · [v0.4.2](https://github.com/rowanellis-113/capsid/releases/tag/v0.4.2) · [v0.4.1](https://github.com/rowanellis-113/capsid/releases/tag/v0.4.1) · [v0.4.0](https://github.com/rowanellis-113/capsid/releases/tag/v0.4.0) · [v0.3.2-beta.1](https://github.com/rowanellis-113/capsid/releases/tag/v0.3.2-beta.1) · [v0.2.2](https://github.com/rowanellis-113/capsid/releases/tag/v0.2.2) | Available by explicit tag |

The [read-only release capture](../data/release-status.json) records its actual UTC
observation, 23 asset IDs/sizes/digests and release flags. The
[release guide](../guides/install-packages.md) explains installation and package identity.

## Delivered Scope and Security Boundary

The `0.4.3` release includes Fetch/Streams public API contract hardening, zero-growth long-stream memory stability, Host CLI/diagnostics, Web API standards alignment (zero WPT ordinary-suite failures), cross-platform worker resource limits, native HTTP/Fetch/URL/Encoding fast paths, and bytecode source stripping alongside **Binding RPC v2** (preserving `capsid/binding-v1`
manifests and the zero-Binding single-runtime path, with Host-governed Binding
registries under `paths.bindings` / `paths.secrets`, fair multi-runtime
scheduling, three-tier quotas, bidirectional credit-based stream proxies,
controlled `Request`/`Response` proxies, and `RpcTarget` remote object handles),
Config v2 (`capsid/host-v2` / `capsid/app-v2`), Elastic OS Process Pools
(scale-to-zero, bounded cold queueing, two-stage tenant-fair eviction, and
delegated tenant `cgroup v2` `memory.max`), C ABI v8, and FetchRPC v4-only
WebSocket support (inbound `WebSocketPair`/101, outbound `ws`/`wss`,
channel/result/terminal confirmation, Upgrade-fetch metadata/body fallback and
retained incoming connection ownership).
`capsid/app-v3` provides native three-argument `fetch(request, env, ctx)` with a recursively frozen `env` and bounded `ctx.waitUntil()` tail lifecycle (while `capsid/app-v2` retains single-argument `fetch(request)`), without claiming a complete Wrangler or Cloudflare platform emulation layer.

The unified local dev Host (`capsid-host --app-dir`) supports trusted development and
integration on Linux, macOS and native Windows. Linux managed mode is the
first-party production path, where Host-owned `paths.bindings` and `paths.secrets`
govern Trusted Bindings independently of deployed applications.
Untrusted workloads require a verified Linux strict sandbox and surrounding
policy/resource/network boundaries. Native macOS/Windows do not provide that
production isolation guarantee. Successful startup or CI is not a substitute.

Use [architecture](../design/runtime/runtime-architecture.md), [embedding](embedding-api.md),
[Host configuration](host-configuration.md), [Linux sandboxing](security/linux-sandbox.md) and
[security policy](../../SECURITY.md) for the exact boundaries.

<a id="published-official-release-v061"></a>
<a id="published-official-release-v060"></a>
<a id="published-official-release-v052"></a>
<a id="published-official-release-v051"></a>
<a id="published-official-release-v050"></a>
## Published Official Release Qualification (`v0.6.1`)

All of these bind to the captured `v0.6.1` GitHub Release source (`372b29874dfadecafc5f6639ab58add64cd3cd00`):

| Required scope | Actual GitHub Actions run |
| --- | --- |
| Release PR Testing validity (all hosted jobs passed, Attempt 1) | [49556296413](https://github.com/rowanellis-113/capsid/actions/runs/49556296413) |
| Pinned formatter and protected-input controls (Attempt 1) | [49581807219](https://github.com/rowanellis-113/capsid/actions/runs/49581807219) |
| Seven-platform tag Release validation, native packaging, and multi-arch GHCR publish (all 23 jobs passed, Attempt 2) | [49581889981](https://github.com/rowanellis-113/capsid/actions/runs/49581889981) |

All 23 published `v0.6.1` assets and both multi-arch GHCR images (`ghcr.io/rowanellis-113/capsid:v0.6.1`/`:latest` and `ghcr.io/rowanellis-113/capsid-bench:v0.6.1`/`:latest`, verified HTTP 200 anonymous pull) are recorded from the read-only GitHub API release capture in
[the v0.6.1 publication record](../evidence/v0.6.1/2026-12-15-v061-publication/v061-publication-final-r1.json).

Earlier release records are preserved unchanged as historical evidence:
[`v0.6.0` (`c6ca8551`, runs `49113625502` / `49113625447` / `49113701373`)](../evidence/v0.6.0/2026-12-13-v060-publication/v060-publication-final-r1.json),
[`v0.5.2` (`1661d04f`, runs `49085041830` / `49085041883` / `49085181950`)](../evidence/v0.5.2/2026-12-13-v052-publication/v052-publication-final-r1.json),
[`v0.5.1` (`c58ba57a`, runs `48952928774` / `48952928876` / `48952988013`)](../evidence/v0.5.1/2026-12-12-v051-publication/v051-publication-final-r1.json),
[`v0.5.0` (`05953ce7`, runs `48761782129` / `48761782002` / `48761807812`)](../evidence/v0.5.0/2026-12-11-v050-publication/v050-publication-final-r1.json),
[`v0.4.3` (`12d5a313`, runs `47541248655` / `47541248700` / `47541257076`)](../evidence/v0.4.3/2026-12-05-v043-publication/v043-publication-final-r1.json),
[`v0.4.2` (`128e385c`, runs `47442677883` / `47442678051` / `47443838770`)](../evidence/v0.4.2/2026-12-05-v042-publication/v042-publication-final-r1.json),
[`v0.4.1` (`e639a3cc`)](../evidence/v0.4.1/2026-12-04-v041-publication/v041-publication-final-r1.json),
[`v0.4.0` (`0522d0d7`)](../evidence/v0.4.0/2026-11-29-v040-publication/v040-publication-final-r1.json),
[`v0.3.2-beta.1` (`2889551`)](../evidence/v0.3.2/2026-11-28-beta1-publication/beta1-publication-final-r1.json),
[`v0.3.1-beta.1` (`845ae5d`)](../evidence/v0.3.1/2026-11-22-beta1-publication/beta1-publication-final-r1.json),
[`v0.3.0-beta.5` (`c7a80b9`)](../evidence/v0.3.0/2026-11-21-beta5-publication/beta5-publication-final-r1.json),
`v0.3.0-beta.4` (`07db439`, no published Release),
[`v0.3.0-beta.3`](../evidence/v0.3.0/2026-11-18-beta3-publication/beta3-publication-final-r1.json),
`v0.3.0-beta.2` (`87ed4630fa57e360ac0a3a8158218398250c8035`, marked Pre-release, with
[beta2-publication-final-r1.json](../evidence/v0.3.0/2026-11-13-ci-resumption/beta2-publication-final-r1.json))
and the failed `v0.3.0-beta.1` tag (`16f4354d353e6ab044394efe85438f040741c033`,
whose checkout failed before product builds/tests).

## Standards and Compatibility Data

- Profile: `CAPSID-MIN-2025-subset-v1`.
- WPT commit: `1985b47aa8972a970f005957f2bfa036da1787c6`; 175 selected files.
- **Current published `v0.6.1` (`current-status.json`, 175/175 WPT, 80 ES2022–ES2025 Test262 files)**: preserves the `v0.4.2` closure of `CAPSID-D010`,
  `CAPSID-D012`, and `CAPSID-D013`, passing all 175/175 executed WPT files in the
  ordinary suite (`ordinarySuitePassed:true`, including 36/36 tests in
  `promise-rejection-events.js` with zero timeouts) while retaining only the
  accepted `CAPSID-D008` (`WebAssembly` shared memory grow) expected failure in
  `tests/wpt/manifest.json` and keeping the document-scoped HTML lifecycle
  harness unexecuted under `CAPSID-D005` (`standardsConformanceClaimed:false`).
- **Frozen `v0.4.1` `workerd` differential reference**: preserved unchanged in
  `CAPSID-WORKERD-v1.20261010.1-default-v2` (recording the five historical raw
  conflict files against `workerd v1.20261010.1`).

The frozen `v0.4.1` v2 comparison mapping and locked `workerd` archives remain
untouched as differential evidence. See [conformance](web-conformance.md) and
[testing](../guides/run-tests.md). Required compatibility acceptance must not be
reported as complete WPT, browser, or workerd conformance.

## Latest Accepted Local Performance Record (`0.6.1` · `9649f8e`)

The latest accepted local performance session was measured on **2026-12-15** using a clean local
Release/LTO rebuild (`CAPSID_ENABLE_DEBUGGER=OFF`) of `release/v0.6.1` `0.6.1` (`9649f8e19cb40ffd29c397a110cd9ee7a93c6a0f`,
`txiki.js v26.11.0` + `quickjs-turbo` `1188f5e7` / `v0.17.0`, ABI v8, Protocol Descriptor v3, `CAPSID-MIN-2025-subset-v1`, plus Tier 1 multi-tenant memory hygiene and Phase 1 `CPBCAC01` local bytecode cache & borrowed RO source mapping) against
`workerd v1.20261202.1`, `Node.js v26.13.1`, `Bun 1.4.5`, and `Deno 2.9.8`. It does **not**
measure distributed release binaries directly (`publishedReleasePerformanceMeasured: false`). It uses `capsid-perf-lane-v4` (seven-stack matrix
across three reference tiers including `dynamic-api` and `hono-api`).

| Metric | Recorded Capsid value |
| --- | ---: |
| JSON 1 KiB QPS | 79,937.7 |
| JSON 16 KiB QPS | 30,875.1 |
| Stream 1 KiB QPS | 68,977.2 |
| Dynamic API QPS | 47,621.5 |
| Hono API QPS | 19,552.1 |
| Low-load service-tree PSS | 15.8 MiB |
| Loaded service-tree PSS | 25.2 MiB |
| Warm workers at 10 KiB / 100 KiB / 1 MiB, 2048 MiB budget | 779 / 680 / 285 |

Session: `local-wsl-v061-v4-20261215T103209Z-9649f8e`. Machine: i5-12400F, 12 logical CPUs, measured set 0–3
under WSL2. Cold, QPS, density and whole-session replay all passed (`2094`
evidence files using compact density archives). Physical Windows-host exclusivity is **not** claimed.

The earlier `v0.6.0` (`c6ca855`), `0.5.0` (`e753aa3`), `0.4.3` (`62ed82b`), `0.4.2` (`892c1c2`), `0.4.0-r2` (`e099b36`), `0.4.0` (`15156cd`), `v0.3.2-dev` (`24671d9`), `v0.3.1-beta.1` (`6d4cc61`), `v0.3.0-beta.5` (`c7a80b9`, QuickJS-NG 0.15.1), untagged beta.4 `v3`
snapshot (`82eaab9`) and archived `v1` baseline (`485b29b`) are preserved
unchanged. The historical `v0.2.2` observation remains unverified under the
current archive contract. Different reference versions, different matrix
contracts and unverified historical points do not support a formal paired trend.

See the [performance reference](benchmarks.md),
[session review](../data/performance-review-v061.json), [measured source manifest](../data/performance-source-manifest-v061.json)
and [site/transport instructions](../../perf-site/README.md).

## Documentation Coverage and Historical Records

The [coverage inventory](../data/documentation-coverage.json) classifies every page as a
current guide/reference, dated plan/journal or immutable evidence snapshot. A
link audit is not a claim that every page was rewritten or every example run.
Current references are checked against the source/profile above; dated evidence
is checked for preservation, not updated to different numbers.

Large execution journals formerly prepended to current reference pages are
preserved as exact text snapshots with a hash inventory under `docs/history/archives/2026-11-17/`.
The [history index](../history/README.md) explains their scope. No old
handoff is an instruction to restart a completed release or benchmark campaign.
