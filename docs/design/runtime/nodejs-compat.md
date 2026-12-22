# Node.js Compatibility Layer and Service Worker Syntax

> **Status**: Delivered (`v0.7.0`).
> **Companion docs**: [Module Worker runtime](module-worker-runtime.md) · [FetchRPC v4](../../reference/protocol/fetchrpc-v4.md) · [Embedding API](../../reference/embedding-api.md) · [Host configuration](../../reference/host-configuration.md) · [Module permissions](../../reference/security/module-permissions.md).

## 1. Architecture and Zero-Overhead Opt-In <a id="zero-overhead-opt-in"></a>

Capsid `v0.7.0` adds opt-in `nodejs_compat` and `service_worker_syntax` compatibility layers strictly scoped to `capsid/app-v3` User Runtimes:

- **Zero-cost default**: When neither `CAPSID_PROTOCOL_CAP_NODEJS_COMPAT` (`1u << 11`) nor `CAPSID_PROTOCOL_CAP_SERVICE_WORKER` (`1u << 12`) is negotiated, `capsid-worker` instantiates zero Node.js globals (`Buffer`, `process`, `global`, `setImmediate`, `clearImmediate`, `FetchEvent`), deserializes zero Node.js bytecode slices, and keeps plain Web Worker PSS within `< 2%` of `v0.6.x`.
- **Lazy `.rodata` bytecode slices**: Node.js built-ins are compiled into five read-only QuickJS-Turbo lazy bytecode slices (`globals`, `core`, `crypto`, `zlib`, `stream`) loaded zero-copy via `QJS_ReadLazyBytecode()` only when first imported or retrieved via `process.getBuiltinModule()`.
- **No OpenSSL linkage in `capsid-worker`**: `src/worker/node_crypto.cc` reuses the vendored `mbedcrypto` (`vendor/txiki.js/deps/mbedtls`) and `ed25519` (`vendor/txiki.js/src/ed25519.c`) already linked into `capsid-worker`, paired with minimal RFC 7914 `scrypt`, RFC 7693 `BLAKE2b-512`/`BLAKE2s-256`, and OS CSPRNG (`getrandom` / `arc4random_buf` / `BCryptGenRandom`). This eliminates the `+567 KiB/worker` static `libcrypto.a` `.data.rel.ro` relocation tax on plain Web Workers.
- **Trusted Binding Runtime isolation**: Trusted Binding Runtimes never negotiate `nodejs_compat` or `service_worker_syntax` and never receive `Buffer`, `process`, `FetchEvent`, or `node:*` modules.
- **Frozen `capsid/app-v2` isolation**: `capsid/app-v2` applications never inherit Host `defaults.compatibility.*` and reject explicit `compatibility.*` fields or `--compat-flag` CLI overrides.

## 2. Security and Isolation Invariants

| Contract ID | Invariant | Permanent Assertion |
| --- | --- | --- |
| `BUF-ISO-01` | `Buffer.allocUnsafe()` and `Buffer.allocUnsafeSlow()` always zero-fill and allocate independent backing `ArrayBuffer`s (no shared 8 KiB slab pool). | `tests/test_nodejs_compat.cc` |
| `ENV-ISO-01` | `process.env` reads only the authorized Host environment snapshot (never OS `getenv()`), uses NUL-safe length-delimited keys, is read-only at top-level evaluation, and stores per-request writes in a bounded COW overlay (`<= 512` entries, `<= 256 KiB`) reclaimed when the `RequestToken` dies. | `tests/test_nodejs_compat.cc` |
| `NEXTTICK-01` | `process.nextTick()` enqueues through QuickJS `JS_EnqueueJob`, inheriting the active `RequestToken`, `AsyncLocalStorage` snapshot, microtask budget, and hard-unwind cancellation. Catchable per-request exceptions route through `scoped_microtask_exception` without killing the worker. | `tests/test_nodejs_compat.cc` |
| `ALS-ISO-01` | `AsyncLocalStorage` snapshots live on `JSContext`'s tail slot (`JS_GetAsyncLocalSnapshot` / `JS_SwapAsyncLocalSnapshot`), propagate across Promises, async/await, async generators, timers, `MessageChannel`, and async KDF callbacks, forbid top-level `enterWith()`, clear ambient snapshots across host bridge calls, and scope `disable()` to the current async context only. | `tests/test_nodejs_compat.cc` |
| `PROTO-ISO-01` | All Node.js modules capture startup primordials (including Web Streams, `encodeURIComponent`, `Map.prototype.forEach`, and species-free `Uint8Array` slicing) into a private non-global table, guard option reads with `Object.hasOwn`, and return raw `ArrayBuffer`s across native C++ bridges. | `tests/test_nodejs_compat.cc` |
| `CRYPTO-SEC-01` | AES-GCM enforces valid tag lengths (`{4,8,12,13,14,15,16}`, default 16) and exact `authTagLength` matching; ChaCha20-Poly1305 enforces 12-byte IV and 16-byte tag; `createPublicKey(privKey)` strips private material; `createPrivateKey(pubKey)` rejects public keys; `scrypt`/`scryptSync`/`pbkdf2` enforce bounded memory/concurrency quotas and cancel cleanly on worker teardown without UAF or `RequestToken` leaks. | `tests/test_nodejs_compat.cc` |
| `SW-SYNTAX-01` | `service_worker_syntax` requires `CAPSID_PROTOCOL_CAP_MODULE_WORKER`, installs a genuine `Event`-subclass `FetchEvent`, dispatches via `dispatchTrustedEvent` (`event.isTrusted === true` for host events, `false` for user-constructed events), enforces synchronous `respondWith()` window and single-claim semantics, wires `waitUntil()` to the request `ExecutionContext`, mounts declared Bindings as non-enumerable read-only globals while failing closed on collisions with existing globals, and never mounts `permissions.env` onto `globalThis`. | `tests/test_nodejs_compat.cc` |

## 3. Supported `node:*` Module Matrix

30 canonical `node:*` modules (and matching bare specifiers when `nodejs_compat` is active; both forms resolve to the same singleton):

`node:assert`, `node:assert/strict`, `node:async_hooks`, `node:buffer`, `node:console`, `node:constants`, `node:crypto`, `node:diagnostics_channel`, `node:events`, `node:module`, `node:net`, `node:os`, `node:path`, `node:path/posix`, `node:path/win32`, `node:perf_hooks`, `node:process`, `node:querystring`, `node:stream`, `node:stream/consumers`, `node:stream/promises`, `node:stream/web`, `node:string_decoder`, `node:timers`, `node:timers/promises`, `node:tty`, `node:url`, `node:util`, `node:util/types`, `node:zlib`.

Unsupported standard Node.js built-ins (such as `node:fs`, `node:child_process`, `node:http`, `node:tls`, `node:vm`, `node:worker_threads`) fail closed on `import` and `createRequire().resolve()` with `ERR_UNSUPPORTED_NODE_MODULE`, while `process.getBuiltinModule()` returns `undefined` (Node.js 22.3+ contract) and `module.isBuiltin()` returns `true`.

## 4. `workerd` Differential Ledger (`AGENTS.md` #10)

The table below records intentional differences between Capsid `v0.7.0` and Cloudflare `workerd` along with application impact:

| Area | `workerd` Behavior | Capsid `v0.7.0` Behavior | Application Impact & Rationale |
| --- | --- | --- | --- |
| `compatibility.date` & `nodejs_compat_v2` split | Splits `nodejs_compat` globals/bare-specifiers behavior around `2024-09-23` (`nodejs_compat_v2` flag). | Applies uniform modern `nodejs_compat` globals (`Buffer`, `process`, `global`, `setImmediate`, `clearImmediate`) and bare built-in specifiers across all accepted `compatibility.date` values (`2020-01-01`..`2030-12-31`). | Simpler, predictable migration with zero date-cliff surprises; no legacy `nodejs_compat_v2` toggle needed. |
| `node:net` | Exposes brokered `Socket` / `connect` backed by `cloudflare:sockets`. | Implements pure IP validators (`isIP`, `isIPv4`, `isIPv6`); `Socket`, `Server`, `connect`, `createConnection`, `createServer`, `BlockList`, `SocketAddress` fail closed with `ERR_METHOD_NOT_IMPLEMENTED`. | Preserves Capsid's strict egress policy boundary until brokered TCP sockets are separately designed. |
| `node:crypto` asymmetric surface | Links BoringSSL with full keygen, DH/ECDH, X.509 certificate inspection, and legacy ciphers. | Uses vendored `mbedcrypto` + `ed25519` + pure-C `scrypt`/`BLAKE2`: covers MD5/SHA1/SHA2/SHA3/BLAKE2 digests, HMAC, AES-CBC/CTR/ECB/GCM, ChaCha20-Poly1305, PBKDF2, scrypt, HKDF, RSA/ECDSA/Ed25519 sign/verify (PEM/DER/JWK), and `timingSafeEqual`. `generateKeyPair*`, DH/ECDH, and `X509Certificate` fail closed (`ERR_METHOD_NOT_IMPLEMENTED`). | Keeps `capsid-worker` free of `libcrypto.a` `.data.rel.ro` bloat (`+567 KiB/worker` saved) while covering JWT, webhook HMAC, OAuth/OIDC verification, and password hashing. |
| `FetchEvent.passThroughOnException()` | Forwards failed requests to an upstream Cloudflare origin server. | Fails closed with `ERR_UNSUPPORTED_OPERATION`. | Capsid has no implicit origin passthrough layer. |
| `process.env` mutation & top-level `AsyncLocalStorage.enterWith()` | Allows top-level mutations in some configurations. | `process.env` is read-only during top-level module evaluation and isolated per-request via a bounded COW overlay; `als.enterWith()` throws `TypeError` at top level. | Prevents cross-request state contamination across pooled workers. |
| `Buffer.allocUnsafe()` | Uses a pooled slab allocator in Node.js. | Always zero-fills into an independent `ArrayBuffer` (`BUF-ISO-01`). | Eliminates cross-request memory disclosure through uninitialized bytes or `buf.buffer`. |
