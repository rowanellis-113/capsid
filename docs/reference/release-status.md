# Current Status and Data Scope

The [machine-readable release record](../data/current-status.json) binds the 2026-12-05 official `v0.4.3` publication, source locks and local benchmark to their recorded inputs.

## Published Official Release (`v0.4.3`)

The published official `v0.4.3` release (`12d5a3139334c518881ae8befeef8ad6105f8d85`, GitHub `Latest`, non-prerelease) supersedes `v0.4.2`, `v0.4.1`, `v0.4.0`, `v0.2.2`, and the `0.3.x` beta series. Building on `v0.4.2`'s Web API standards alignment, cross-platform worker resource limits, **Binding RPC v2**, **C ABI v8**, **FetchRPC v4-only**, Config v2, Elastic OS Process Pools, and native HTTP/Fetch fast paths, `v0.4.3` hardens public `Request`/`Response`/`Headers`/`ReadableStream` contracts (33/33 design rules, 32/32 standards rules, 24/24 historical `v0.4.2` repair checks), achieves 0 B open-stream memory growth across 80k-chunk Streams pipelines, 30-minute continuous SSE soaks, and 80k-frame WebSocket stability tests, and adds `--help`/`--version` and structured `fields.resourceLimits` diagnostics.

The current `dev/v0.5.0` development checkout is a `runtime-feature-successor` (`0.5.0`, `releaseQualificationInherited:false`) on top of qualified `v0.4.3` (`12d5a313`), upgrading the embedded engine foundation to `vendor/txiki.js` (`v26.11.0`, `5133e8a4`) + `vendor/quickjs-turbo` (`v0.17.0-turbo.8`, `1188f5e7`) with 9 contiguous SDK patches (`0001..0009`), adding global `EventSource` client support, policy-isolated HTTP/1.1 + HTTP/2 client connection pooling, the single-worker loopback CDP debugger (`--inspect*`, FetchRPC wire `v4` frames `29..31`, `CAPSID_ENABLE_DEBUGGER=ON|OFF`), and the Native Module Worker runtime (`capsid/app-v3`, FetchRPC wire `v4` `kCapModuleWorker` bit 9 & `kTailLifecycle` frame `32`, C ABI v8 `CAPSID_PROTOCOL_DESCRIPTOR_VERSION_2` / `CAPSID_PROTOCOL_CAP_MODULE_WORKER` / `CAPSID_EVENT_TAIL_LIFECYCLE`, recursively frozen `env`, `ExecutionContext.waitUntil`, dual-branch `101` owner split, and Host `active_tails` / dual-path local cancel / probe occupancy / EXIT lease ownership) alongside the native `bench/bench.py` + GHCR image pipeline, the read-only source-mirror verifier, and Waves 1–3 DRY consolidation. The latest accepted local benchmark session remains the **2026-12-05** `capsid-perf-lane-v4` WSL2 local rebuild (`0.4.3` at `62ed82b`, against `workerd v1.20261202.1`, `Node.js v26.13.1`, `Bun 1.4.5`, and `Deno 2.9.8`), accompanied by clean Release+LTO WebSocket and 30-minute SSE stability evidence. See [Engine foundation upgrade](../design/runtime/engine-foundation-upgrade.md), [Single-worker CDP debugger](../design/debugger/single-worker-cdp.md), [Native Module Worker runtime](../design/runtime/module-worker-runtime.md), [Use Binding RPC v2](../guides/use-binding-rpc-v2.md), [Binding RPC v2 design](../design/bindings/rpc-v2.md), [Config v2 design](../design/host/config-v2-schema.md), and [Benchmarks](benchmarks.md).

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
for the five-platform archive matrix.

## Release and Development Channels

| Item | Current recorded value | Boundary |
| --- | --- | --- |
| Official release (`Latest`) | [v0.4.3](https://github.com/rowanellis-113/capsid/releases/tag/v0.4.3) | Current official release (Fetch/Streams public API hardening, 0 B long-stream memory stability, Host CLI/diagnostics, Web API standards alignment, cross-platform worker resource limits, Binding RPC v2, Config v2, Elastic Pools, C ABI v8, FetchRPC v4-only) |
| Active development branch | `dev/v0.5.0` | Post-publication `runtime-feature-successor` (`0.5.0`) on top of `v0.4.3` (`releaseQualificationInherited:false`; declared engine, build, and runtime changes) |
| Runtime version (`CMakeLists.txt`) | `0.5.0` | Development successor to published `v0.4.3` archives |
| Qualified published release source | `12d5a3139334c518881ae8befeef8ad6105f8d85` | Tree `8ff1343c5a5456c8188c99f8f13b19d02ea356f4` |
| Published interface | C ABI v8; Build Info v2; capability policy v2 | Unchanged across `v0.4.0`–`v0.4.3` (`dev/v0.5.0` adds additive ABI v8 `CAPSID_PROTOCOL_DESCRIPTOR_VERSION_2` / `CAPSID_PROTOCOL_CAP_MODULE_WORKER` / `CAPSID_EVENT_TAIL_LIFECYCLE`); rebuild embedders upgrading from `v0.2.x` against ABI v8 |
| Published protocol | FetchRPC v4-only; Binding RPC v2 | Legacy FetchRPC v3 retired; `capsid/binding-v1` manifests preserved (`dev/v0.5.0` adds `capsid/app-v3` and FetchRPC v4 frames `29..32`) |
| Pinned vendor (`dev/v0.5.0` / `v0.4.3`) | `dev/v0.5.0`: txiki.js `v26.11.0` + quickjs-turbo `v0.17.0-turbo.8` (`1188f5e7`), 9 contiguous SDK patches (`0001..0009`); `v0.4.3`: txiki.js `v26.6.0` + quickjs-turbo `v0.15.1-turbo.8` (`8fcb4751`), 81 SDK patches | Engine foundation upgraded on `dev/v0.5.0` |
| Previous releases (archived) | [v0.4.2](https://github.com/rowanellis-113/capsid/releases/tag/v0.4.2) · [v0.4.1](https://github.com/rowanellis-113/capsid/releases/tag/v0.4.1) · [v0.4.0](https://github.com/rowanellis-113/capsid/releases/tag/v0.4.0) · [v0.3.2-beta.1](https://github.com/rowanellis-113/capsid/releases/tag/v0.3.2-beta.1) · [v0.2.2](https://github.com/rowanellis-113/capsid/releases/tag/v0.2.2) | Available by explicit tag |

The [read-only release capture](../data/release-status.json) records its actual UTC
observation, 11 asset IDs/sizes/digests and release flags. The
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
Published `v0.4.3` and `capsid/app-v2` use single-argument `fetch(request)`; on `dev/v0.5.0`, `capsid/app-v3` adds native three-argument `fetch(request, env, ctx)` with a recursively frozen `env` and bounded `ctx.waitUntil()` tail lifecycle, without claiming a complete Wrangler or Cloudflare platform emulation layer.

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

## Latest Published Binary Qualification

All of these bind to the `v0.4.3` source (`12d5a3139334c518881ae8befeef8ad6105f8d85`), not to a later development commit on `dev/v0.5.0`:

| Required scope | Actual GitHub Actions run |
| --- | --- |
| Branch Testing validity (all hosted jobs passed, Attempt 1) | [47541248655](https://github.com/rowanellis-113/capsid/actions/runs/47541248655) |
| Pinned formatter and protected-input controls (Attempt 1) | [47541248700](https://github.com/rowanellis-113/capsid/actions/runs/47541248700) |
| Five-platform tag Release validation and native packaging (all 13 jobs passed, Attempt 1) | [47541257076](https://github.com/rowanellis-113/capsid/actions/runs/47541257076) |

All 11 published `v0.4.3` assets are recorded from the read-only GitHub API release capture in
[the v0.4.3 publication record](../evidence/v0.4.3/2026-12-05-v043-publication/v043-publication-final-r1.json).

Earlier release records are preserved unchanged as historical evidence:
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

- Profile: `CAPSID-MIN-2025-subset-v0`.
- WPT commit: `1985b47aa8972a970f005957f2bfa036da1787c6`; 84 selected files.
- **Published `v0.4.3` (`current-status.json`)**: preserves the `v0.4.2` closure of `CAPSID-D010`,
  `CAPSID-D012`, and `CAPSID-D013`, passing all 84/84 executed WPT files in the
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

## Latest Accepted Local Performance Record (`0.4.3` · `62ed82b`)

The latest accepted local performance session was measured on **2026-12-05** using a clean local
Release/LTO rebuild of `62ed82bb343b974e242f236bf7ad963d9f5598f9` (`quickjs-turbo`
`v0.15.1-turbo.8`, ABI v8) against `workerd v1.20261202.1`, `Node.js v26.13.1`,
`Bun 1.4.5`, and `Deno 2.9.8`. It does **not** measure distributed release binaries
directly. It uses `capsid-perf-lane-v4` (seven-stack matrix across
three reference tiers including `dynamic-api` and `hono-api`).

| Metric | Recorded Capsid value |
| --- | ---: |
| JSON 1 KiB QPS | 76,547.7 |
| JSON 16 KiB QPS | 32,726.7 |
| Stream 1 KiB QPS | 66,937.1 |
| Dynamic API QPS | 35,271.3 |
| Hono API QPS | 13,354.0 |
| Low-load service-tree PSS | 15.9 MiB |
| Loaded service-tree PSS | 25.9 MiB |
| Warm workers at 10 KiB / 100 KiB / 1 MiB, 2048 MiB budget | 730 / 517 / 136 |

Session: `local-wsl-v043-v4-20261205T112203Z-62ed82b`. Machine: i5-12400F, 12 logical CPUs, measured set 0–3
under WSL2. Cold, QPS, density and whole-session replay all passed (`2092`
evidence files using compact density archives). Physical Windows-host exclusivity is **not** claimed.

The earlier `0.4.2` (`892c1c2`), `0.4.0-r2` (`e099b36`), `0.4.0` (`15156cd`), `v0.3.2-dev` (`24671d9`), `v0.3.1-beta.1` (`6d4cc61`), `v0.3.0-beta.5` (`c7a80b9`, QuickJS-NG 0.15.1), untagged beta.4 `v3`
snapshot (`82eaab9`) and archived `v1` baseline (`485b29b`) are preserved
unchanged. The historical `v0.2.2` observation remains unverified under the
current archive contract. Different reference versions, different matrix
contracts and unverified historical points do not support a formal paired trend.

See the [performance reference](benchmarks.md),
[session review](../data/performance-review-v043.json), [measured source manifest](../data/performance-source-manifest-v043.json)
and [site/transport instructions](../../perf-site/README.md).

## Documentation Coverage and Historical Records

The [coverage inventory](../data/documentation-coverage.json) classifies every page as a
current guide/reference, dated plan/journal or immutable evidence snapshot. A
link audit is not a claim that every page was rewritten or every example run.
Current references are checked against the source/profile above; dated evidence
is checked for preservation, not updated to different numbers.

Large execution journals formerly prepended to current reference pages are
preserved as exact text snapshots with a hash inventory and legacy-anchor
links. The [history index](../history/README.md) explains their scope. No old
handoff is an instruction to restart a completed release or benchmark campaign.
