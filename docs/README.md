# Capsid documentation

**Start here:** [Run an application](guides/run-application.md). Capsid `v0.6.1` ships Tier 1 multi-tenant density hardening, Phase 1 large-bundle (`1M`) local bytecode caching & zero-copy read-only borrowed source mapping (`CPBCAC01` sidecars, C ABI Protocol Descriptor v3), authoritative `ListenerCors` `Allow-Credentials` stripping & multi-line preflight inspection, WAMR C-layer `permissions.engine.deny: ["wasm"]` enforcement (including `WebAssembly.validate()`), Binding User Timing scope isolation, and Web Platform Core and Runtime Utilities (`CAPSID-MIN-2025-subset-v1`: `Request`/`Response`/`Blob`/`File` `.bytes()`, `scheduler.wait()`, request-local W3C User Timing Level 3, WHATWG `Console` formatting, single-source `AbortSignal`/`Blob`/`FormData`/`SubtleCrypto` hardening, Unix Epoch `performance.timeOrigin`, User Runtime top-level timer denial, `CAPSID_PERMISSION_ENGINE` `eval`/`wasm` gates, 175-file WPT suite, and 80-file ES2022–ES2025 Test262 `workerd` differential gate) alongside `v0.5.1`–`v0.5.2` CDP debugger & Binding RPC resiliency, Native Module Worker (`capsid/app-v3`), the `txiki.js v26.11.0` + `quickjs-turbo` `1188f5e7` engine upgrade, `EventSource`, policy-isolated HTTP/1.1 + HTTP/2 client pooling, the 7-platform `manylinux_2_28` + `musl` release matrix, unified `capsid-host --app-dir .` CLI, long-stream memory stability, elastic OS process pools, RFC 6455/WHATWG WebSockets (`FetchRPC v4`), and Binding RPC v2. See [Release status](reference/release-status.md) for release identities and qualification provenance.

## Start by role

| If you want to… | Start with |
| --- | --- |
| Run or deploy a Fetch app | [Install packages](guides/install-packages.md) · [Run an application](guides/run-application.md) · [Configure an application](guides/configure-application.md) |
| Embed `libcapsid_runtime` in C/C++ | [Embedding API (ABI v8)](reference/embedding-api.md) · [Capability policy](reference/security/capability-policy.md) · [FetchRPC v4](reference/protocol/fetchrpc-v4.md) |
| Author or operate Trusted Bindings | [Use Binding RPC v2](guides/use-binding-rpc-v2.md) · [Binding permissions](reference/security/binding-permissions.md) · [Binding design](design/bindings/README.md) |
| Build, test, or contribute | [Build from source](guides/build-from-source.md) · [Build on Windows](guides/build-on-windows.md) · [Run tests](guides/run-tests.md) · [Contributing](../CONTRIBUTING.md) |

## Guides

Full index: [guides/](guides/README.md)

| Task | Guide |
| --- | --- |
| Install and run | [Install packages](guides/install-packages.md) · [Run an application](guides/run-application.md) · [Configure an application](guides/configure-application.md) |
| Features | [Use Binding RPC v2](guides/use-binding-rpc-v2.md) · [Use WebSockets](guides/use-websockets.md) |
| Build and test | [Build from source](guides/build-from-source.md) · [Build on Windows](guides/build-on-windows.md) · [Format source](guides/format-source.md) · [Run tests](guides/run-tests.md) |

## Reference

Full index: [reference/](reference/README.md)

| Domain | Contracts and data |
| --- | --- |
| APIs and configuration | [Embedding API (C/C++ ABI v8)](reference/embedding-api.md) · [Host configuration](reference/host-configuration.md) · [Runtime behavior](reference/runtime-behavior.md) · [Platform support](reference/platform-support.md) |
| Wire protocol and WebSockets | [Protocol index](reference/protocol/README.md) · [FetchRPC v4](reference/protocol/fetchrpc-v4.md) · [FetchRPC v4 channels (A2)](reference/protocol/fetchrpc-v4-channels.md) · [WebSocket semantics](reference/protocol/websocket-semantics.md) |
| Security and sandbox | [Security index](reference/security/README.md) · [Capability policy](reference/security/capability-policy.md) · [Module permissions](reference/security/module-permissions.md) · [Binding permissions](reference/security/binding-permissions.md) · [Linux sandbox](reference/security/linux-sandbox.md) |
| Compatibility and quality | [Web conformance](reference/web-conformance.md) · [Frameworks](reference/frameworks/README.md) · [Benchmarks](reference/benchmarks.md) · [Release status](reference/release-status.md) |

## Design

Full index: [design/](design/README.md). Organized by subsystem (`Delivered` vs. `Planned` status is noted per document).

| Subsystem | Specifications |
| --- | --- |
| [Runtime](design/runtime/README.md) | [Runtime architecture](design/runtime/runtime-architecture.md) *(Delivered)* · [Web API standards](design/runtime/web-api-standards.md) *(Delivered)* · [Engine foundation upgrade](design/runtime/engine-foundation-upgrade.md) *(Delivered in v0.5.0)* · [Module Worker runtime](design/runtime/module-worker-runtime.md) *(Delivered in v0.5.0)* · [Web Platform core](design/runtime/web-platform-core.md) *(Delivered in v0.6.0)* · [Worker-sunk cross-platform strict sandbox](design/runtime/worker-sunk-cross-platform-sandbox.md) *(Delivered in v0.6.2)* · [Node.js compatibility & Service Worker syntax](design/runtime/nodejs-compat.md) *(Delivered in v0.7.0)* |
| [Host and scheduling](design/host/README.md) | [Host architecture](design/host/host-architecture.md) *(Delivered)* · [Config v2 schema](design/host/config-v2-schema.md) *(Delivered)* · [Elastic pools](design/host/elastic-pools.md) *(Delivered)* · [Platform resource limits](design/host/platform-resource-limits.md) *(Delivered)* |
| [Trusted Bindings](design/bindings/README.md) | [Binding v1 architecture and sandbox](design/bindings/architecture-and-sandbox.md) *(Delivered)* · [Binding RPC v2](design/bindings/rpc-v2.md) *(Delivered)* · [Binding v1 implementation gates](design/bindings/implementation-gates.md) *(Delivered)* |
| [Debugger](design/debugger/README.md) | [Single-worker CDP debugger](design/debugger/single-worker-cdp.md) *(Delivered in v0.5.0; hardened in v0.5.1)* |

## History and supporting files

The source repository contains the review history and captured evidence. SDK packages built from this branch include the guides, reference, design pages and core manifests under `share/doc/capsid/`. [Capsid source repository](https://github.com/rowanellis-113/capsid)

| Directory | What belongs here |
| --- | --- |
| [history/](history/README.md) | Dated human reviews, plans, release qualification and original journals. Start with the [v0.3.0 qualification](history/v0.3.0/release-qualification.md) or the [v0.3.2 review](history/v0.3.2/README.md). |
| [evidence/](evidence/) | Captured outcomes for a specific version and run, including [v0.6.1 publication verification](evidence/v0.6.1/2026-12-15-v061-publication/v061-publication-final-r1.json), [v0.6.0 publication verification](evidence/v0.6.0/2026-12-13-v060-publication/v060-publication-final-r1.json), [v0.5.2 publication verification](evidence/v0.5.2/2026-12-13-v052-publication/v052-publication-final-r1.json), [v0.5.1 publication verification](evidence/v0.5.1/2026-12-12-v051-publication/v051-publication-final-r1.json), [v0.5.0 publication verification](evidence/v0.5.0/2026-12-11-v050-publication/v050-publication-final-r1.json), [v0.4.3 publication verification](evidence/v0.4.3/2026-12-05-v043-publication/v043-publication-final-r1.json), [v0.4.2 publication verification](evidence/v0.4.2/2026-12-05-v042-publication/v042-publication-final-r1.json), [v0.4.1 publication verification](evidence/v0.4.1/2026-12-04-v041-publication/v041-publication-final-r1.json), and [v0.4.0 publication verification](evidence/v0.4.0/2026-11-29-v040-publication/v040-publication-final-r1.json). |
| [data/](data/) | Machine-readable manifests, baselines and indexes consumed by builds or tools, including the [capability manifest](data/capability-manifest.json) and [documentation inventory](data/documentation-coverage.json). |

## Filing a document

Put a procedure in `guides/` and name it with a verb and an object, such as `run-tests.md`. Put a contract or lookup table in `reference/` (or under `reference/protocol/`, `reference/security/`, `reference/frameworks/`) and name it for its subject. Put an architecture decision or subsystem design under `design/<subsystem>/` (`runtime/`, `host/`, `bindings/`, `debugger/`) rather than versioned folders; mark `Delivered` or `Planned` in the document header. Append a version to a filename only when it identifies the contract itself, as in `fetchrpc-v4.md`. Dated reviews belong under `history/<version>/`.

Use lowercase names with hyphens and reserve `README.md` for indexes. Link the page here or from a linked index, update the [documentation inventory](data/documentation-coverage.json), then run the [documentation checks](guides/run-tests.md#documentation-checks).
