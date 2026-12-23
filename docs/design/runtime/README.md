# Runtime Design

Architecture and engineering specifications for the Capsid worker runtime, embedded JavaScript engine, Web API surface, and Module Worker execution model.

| Document | Status | Scope |
| --- | --- | --- |
| [Runtime architecture](runtime-architecture.md) | v0.7.0 source | Worker isolation, QuickJS-Turbo, QBC v2, startup and module loading |
| [Web API standards](web-api-standards.md) | Delivered (`v0.4.2`) | Standards alignment for `WebSocket`, `Headers`, `Request`/`Response`/`Response.json`, `URLSearchParams`, `MessagePort`, `EventTarget`, `PromiseRejectionEvent`, ownership diagnostics, and WPT profile closure |
| [Engine foundation upgrade](engine-foundation-upgrade.md) | Delivered (`v0.5.0`) | Upgrade to `txiki.js v26.11.0` + `quickjs-turbo` `1188f5e7` (`v0.17.0-turbo.9-28-g1188f5e`), `qjs-cdp-core` split, HTTP/2 dual-key pooling, and hard-unwind engine contracts |
| [Module Worker runtime](module-worker-runtime.md) | Delivered (`v0.5.0`) | Native `capsid/app-v3` Module Worker (`export default { fetch(request, env, ctx) }`), `ctx.waitUntil()`, binding `env`, and multi-request concurrency |
| [Web Platform core and runtime utilities](web-platform-core.md) | Delivered (`v0.6.0`–`v0.6.1`) | `Body`/`Blob` `.bytes()`, `scheduler.wait()`, single-source `AbortSignal`/`Blob`/`FormData` hardening, Unix Epoch `performance.timeOrigin`, request-local User Timing, top-level timer denial, `CAPSID_PERMISSION_ENGINE` (`eval`/`wasm`), and WPT + Test262 qualification |
| [Native strict sandbox and worker embedding](worker-sunk-cross-platform-sandbox.md) | v0.7.0 source | Linux, macOS and Windows enforcement, READY checks and single-binary embedding |
| [Node.js compatibility and fetch listeners](nodejs-compat.md) | v0.7.0 source | Module lookup, request isolation, supported APIs and differences from workerd |

Back to [Design index](../README.md) · [Documentation index](../../README.md).
