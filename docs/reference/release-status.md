# Current Status and Data Scope

The [machine-readable release record](../data/current-status.json) binds the 2026-12-03 official `v0.4.1` publication, source locks and local benchmark to their recorded inputs.

## Published Official Release (`v0.4.1`)

The published official `v0.4.1` release (`e639a3cce2a4c3c12081c4aa1f3d37665ff16dce`, GitHub `Latest`, non-prerelease) supersedes `v0.4.0`, `v0.2.2`, and the `0.3.x` beta series. On top of `v0.4.0`'s **Binding RPC v2 (`M4A`–`M4D`)**, **C ABI v8**, **FetchRPC v4-only** (full-duplex WebSockets), Build Info v2, Capability Policy v2, Config v2 (`capsid/host-v2` / `capsid/app-v2`), and Elastic OS Process Pools, `v0.4.1` delivers native C++ `Headers` / `Request` / `Response` / `URL` / `URLSearchParams` fast paths, bodyless HTTP request dispatch, read-only native encoding tables, bytecode debug-source stripping, compact density benchmark archives, and reproducible native OpenSSL 3.5.10 / c-ares 1.34.9 provider provenance across all five release archives, powered by `vendor/quickjs-turbo` (`v0.15.1-turbo.8`, commit `8fcb4751a66986bd42b11de3012e967d77790923`) on top of pinned `vendor/txiki.js` (`v26.6.0`, 80 SDK patches). Zero-Binding workers retain the original single-runtime path with zero extra heap, scheduler, or sandbox overhead.

The current `main` checkout is a `runtime-feature-successor` (`releaseQualificationInherited:false`) carrying the signed-off **`v0.4.2` candidate** on top of qualified `v0.4.1` (`e639a3cc`) with **81 SDK patches** (adding `patches/txiki/0081-standards-events-and-rejection.patch`, cross-platform worker resource limits, and Web API standards alignment; see [platform resource limits](../design/host/platform-resource-limits.md) and [Web API standards](../design/runtime/web-api-standards.md)). Published GitHub release packages remain at `v0.4.1` until `v0.4.2` is tagged and published. The latest accepted local benchmark session is the **2026-12-04** `capsid-perf-lane-v4` WSL2 local rebuild (`0.4.2` at `892c1c2`, against `workerd v1.20261202.1`, `Node.js v26.13.1`, `Bun 1.4.5`, and `Deno 2.9.8`). See [Use Binding RPC v2](../guides/use-binding-rpc-v2.md), [Binding RPC v2 design](../design/bindings/rpc-v2.md), [Config v2 design](../design/host/config-v2-schema.md), and [Benchmarks](benchmarks.md).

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
| Official release (`Latest`) | [v0.4.1](https://github.com/rowanellis-113/capsid/releases/tag/v0.4.1) | Current official release (native HTTP/Fetch fast paths, Binding RPC v2, Config v2, Elastic Pools, C ABI v8, FetchRPC v4-only) |
| Active development branch | `main` | Signed-off `v0.4.2` `runtime-feature-successor` candidate on top of `v0.4.1` (`releaseQualificationInherited:false`; 81 SDK patches) |
| Runtime version (`CMakeLists.txt`) | `0.4.2` | `main` candidate version; published archives remain `v0.4.1` until `v0.4.2` tag publication |
| Qualified published release source | `e639a3cce2a4c3c12081c4aa1f3d37665ff16dce` | Tree `18827ef1945741d4a3d1388426d17e164f8fdb49`; 5591 tracked git entries |
| Published interface | C ABI v8; Build Info v2; capability policy v2 | Unchanged across `v0.4.1` and `v0.4.2`; rebuild embedders upgrading from `v0.2.x` against ABI v8 |
| Published protocol | FetchRPC v4-only; Binding RPC v2 | Legacy FetchRPC v3 retired; `capsid/binding-v1` manifests preserved |
| Pinned vendor (`main` / `v0.4.2` candidate) | txiki.js `v26.6.0` + quickjs-turbo `v0.15.1-turbo.8` (`8fcb4751`), 81 SDK patches | Published `v0.4.1` shipped 80 patches (up to `0080` microtask budgeting); `main` adds `0081-standards-events-and-rejection.patch` |
| Previous releases (archived) | [v0.4.0](https://github.com/rowanellis-113/capsid/releases/tag/v0.4.0) · [v0.3.2-beta.1](https://github.com/rowanellis-113/capsid/releases/tag/v0.3.2-beta.1) · [v0.2.2](https://github.com/rowanellis-113/capsid/releases/tag/v0.2.2) | Available by explicit tag |

The [read-only release capture](../data/release-status.json) records its actual UTC
observation, 11 asset IDs/sizes/digests and release flags. The
[release guide](../guides/install-packages.md) explains installation and package identity.

## Delivered Scope and Security Boundary

The `0.4.1` release includes native HTTP/Fetch/URL/Encoding fast paths and bytecode source stripping alongside **Binding RPC v2** (preserving `capsid/binding-v1`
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
The ordinary handler is still `fetch(request)`, not a complete Wrangler,
Cloudflare platform or `fetch(request, env, ctx)` compatibility layer.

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

All of these bind to the `v0.4.1` source (`e639a3cce2a4c3c12081c4aa1f3d37665ff16dce`), not to a later docs/data commit:

| Required scope | Actual GitHub Actions run |
| --- | --- |
| Branch Testing validity (all 8 hosted jobs passed, Attempt 2) | [47146874226](https://github.com/rowanellis-113/capsid/actions/runs/47146874226) |
| Pinned formatter and protected-input controls (Attempt 1) | [47146874155](https://github.com/rowanellis-113/capsid/actions/runs/47146874155) |
| Five-platform tag Release validation and native packaging (all 13 jobs passed, Attempt 2) | [47146975668](https://github.com/rowanellis-113/capsid/actions/runs/47146975668) |

All 11 published `v0.4.1` assets match the five original archives and
sidecars from run `47146975668` plus `install.sh` at `e639a3cc`, as independently
verified and recorded in
[the final publication review](../evidence/v0.4.1/2026-12-04-v041-publication/v041-publication-final-r1.json).

Earlier release records are preserved unchanged:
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
- **Published `v0.4.1` baseline (`current-status.json`)**: classified against
  `CAPSID-WORKERD-v1.20261010.1-default-v2` with five raw standard-file failures
  (rejection support including four nested-task timeouts, `PromiseRejectionEvent`
  constructor, `MessagePort` initial-disabled, `Headers` basic, and `Headers` errors;
  `ordinarySuitePassed:false`, `standardsConformanceClaimed:false`).
- **Signed-off `v0.4.2` candidate on `main`**: closes `CAPSID-D010`, `CAPSID-D012`,
  and `CAPSID-D013`, passing all five previously failing standard files (including
  36/36 tests in `promise-rejection-events.js` with zero timeouts) while retaining
  only the accepted `CAPSID-D008` (`WebAssembly` shared memory grow) expected failure
  in `tests/wpt/manifest.json` and keeping the document-scoped HTML lifecycle harness
  unexecuted under `CAPSID-D005`.

The frozen `v0.4.1` v2 comparison mapping and locked `workerd` archives remain
untouched as differential evidence. See [conformance](web-conformance.md) and
[testing](../guides/run-tests.md). Required compatibility acceptance must not be
reported as complete WPT, browser, or workerd conformance.

## Latest Accepted Local Performance Record (`0.4.2` · `892c1c2`)

The latest accepted local performance session was measured on **2026-12-04** using a clean local
Release/LTO rebuild of `892c1c20e530e593a4d45ddcd97ac1b7c7ab1cc4` (`quickjs-turbo`
`v0.15.1-turbo.8`, ABI v8) against `workerd v1.20261202.1`, `Node.js v26.13.1`,
`Bun 1.4.5`, and `Deno 2.9.8`. It does **not** measure distributed release binaries
directly. It uses `capsid-perf-lane-v4` (seven-stack matrix across
three reference tiers including `dynamic-api` and `hono-api`).

| Metric | Recorded Capsid value |
| --- | ---: |
| JSON 1 KiB QPS | 73,775.7 |
| JSON 16 KiB QPS | 31,802.0 |
| Stream 1 KiB QPS | 67,463.5 |
| Dynamic API QPS | 35,505.2 |
| Hono API QPS | 13,025.2 |
| Low-load service-tree PSS | 16.1 MiB |
| Loaded service-tree PSS | 26.0 MiB |
| Warm workers at 10 KiB / 100 KiB / 1 MiB, 2048 MiB budget | 733 / 520 / 136 |

Session: `local-wsl-v042-v4-20261204T165041Z-892c1c2`. Machine: i5-12400F, 12 logical CPUs, measured set 0–3
under WSL2. Cold, QPS, density and whole-session replay all passed (`2083`
evidence files using compact density archives). Physical Windows-host exclusivity is **not** claimed.

The earlier `0.4.0-r2` (`e099b36`), `0.4.0` (`15156cd`), `v0.3.2-dev` (`24671d9`), `v0.3.1-beta.1` (`6d4cc61`), `v0.3.0-beta.5` (`c7a80b9`, QuickJS-NG 0.15.1), untagged beta.4 `v3`
snapshot (`82eaab9`) and archived `v1` baseline (`485b29b`) are preserved
unchanged. The historical `v0.2.2` observation remains unverified under the
current archive contract. Different reference versions, different matrix
contracts and unverified historical points do not support a formal paired trend.

See the [performance reference](benchmarks.md),
[session review](../data/performance-review-v042.json), [measured source manifest](../data/performance-source-manifest-v042.json)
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
