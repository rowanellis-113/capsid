# Runtime Design

Architecture and engineering specifications for the Capsid worker runtime, embedded JavaScript engine, Web API surface, and Module Worker execution model.

| Document | Status | Scope |
| --- | --- | --- |
| [Runtime architecture](runtime-architecture.md) | Delivered (`v0.4.x`–`v0.6.1`) | Worker isolation, zero-JIT engine architecture, sandboxing layers, and Web/framework boundaries |
| [Web API standards](web-api-standards.md) | Delivered (`v0.4.2`) | Standards alignment for `WebSocket`, `Headers`, `Request`/`Response`/`Response.json`, `URLSearchParams`, `MessagePort`, `EventTarget`, `PromiseRejectionEvent`, ownership diagnostics, and WPT profile closure |
| [Engine foundation upgrade](engine-foundation-upgrade.md) | Delivered (`v0.5.0`) | Upgrade to `txiki.js v26.11.0` + `quickjs-turbo` `1188f5e7` (`v0.17.0-turbo.9-28-g1188f5e`), `qjs-cdp-core` split, HTTP/2 dual-key pooling, and hard-unwind engine contracts |
| [Module Worker runtime](module-worker-runtime.md) | Delivered (`v0.5.0`) | Native `capsid/app-v3` Module Worker (`export default { fetch(request, env, ctx) }`), `ctx.waitUntil()`, binding `env`, and multi-request concurrency |
| [Web Platform core and runtime utilities](web-platform-core.md) | Delivered (`v0.6.0`–`v0.6.1`) | `Body`/`Blob` `.bytes()`, `scheduler.wait()`, single-source `AbortSignal`/`Blob`/`FormData` hardening, Unix Epoch `performance.timeOrigin`, request-local User Timing, top-level timer denial, `CAPSID_PERMISSION_ENGINE` (`eval`/`wasm`), and WPT + Test262 qualification |
| [Worker-sunk cross-platform strict sandbox and Host/Worker split](worker-sunk-cross-platform-sandbox.md) | Delivered (`v0.6.2`) | Four-directory `src/{common,worker,runtime,host}/` split, zero-dependency embedded CMake build & single-binary `worker_embed.h`, macOS Seatbelt + `phys_footprint` ceiling, and Windows Restricted Token + Nested Job + Exploit Guard Mitigations + `HandleQuota` |
| [Node.js compatibility layer and Service Worker syntax](nodejs-compat.md) | Delivered (`v0.7.0`) | Opt-in `nodejs_compat` (30 lazy `.rodata` `node:*` modules, `mbedcrypto`+`ed25519`+`scrypt` backend, `BUF-ISO-01`, `ENV-ISO-01`, `NEXTTICK-01`, `ALS-ISO-01`, `PROTO-ISO-01`) and `service_worker_syntax` (`FetchEvent`, trusted dispatch, read-only Binding globals) with `workerd` differential ledger |

Back to [Design index](../README.md) · [Documentation index](../../README.md).
