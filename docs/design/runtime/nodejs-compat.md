# Node.js Compatibility Layer and Service Worker Syntax

For setup and a runnable example, see [Use Node.js APIs in a Worker](../../guides/use-nodejs-compat.md).
This page describes the v0.7.0 runtime contracts and the differences that
matter when porting an application.

> **Companion docs**: [Module Worker runtime](module-worker-runtime.md) · [FetchRPC v4](../../reference/protocol/fetchrpc-v4.md) · [Embedding API](../../reference/embedding-api.md) · [Host configuration](../../reference/host-configuration.md) · [Module permissions](../../reference/security/module-permissions.md).

## How the Host enables compatibility <a id="zero-overhead-opt-in"></a>

The Host compiles the effective flags for each `capsid/app-v3` application.
Protocol descriptor v2 or later carries the capability bits.

| Flag | Capability | Effect in the User Runtime |
| --- | --- | --- |
| `nodejs_compat` | `CAPSID_PROTOCOL_CAP_NODEJS_COMPAT` (bit 11) | Enables built-in imports and the globals `Buffer`, `process`, `global`, `setImmediate` and `clearImmediate`. |
| `service_worker_syntax` | `CAPSID_PROTOCOL_CAP_SERVICE_WORKER` (bit 12) | Enables `FetchEvent` and global fetch listeners. Requires `CAPSID_PROTOCOL_CAP_MODULE_WORKER` for tail tasks. |

The Host treats these flags independently. A frozen `capsid/app-v2` manifest
never inherits Host compatibility defaults. It rejects explicit compatibility
settings and CLI overrides. Trusted Bindings receive neither capability.

### Startup and memory

With both flags off, the Worker skips the compatibility globals and Node
bytecode. With Node support enabled, the runtime loads built-ins from
read-only bytecode as needed. Imports and `process.getBuiltinModule()`
share module instances.

The Worker uses the existing mbedcrypto and Ed25519 implementations, C
implementations of scrypt and BLAKE2, and the operating system random
number generator. It has no OpenSSL dependency. The
[benchmark records](../../reference/benchmarks.md) cover earlier builds.

## Request isolation

The permanent assertions live in [test_nodejs_compat.cc](../../../tests/test_nodejs_compat.cc).
Run `ctest --test-dir build -R '^worker_nodejs_compat_contract$' --output-on-failure`
after building the test target.

### Data and callbacks

- **Buffers (`BUF-ISO-01`).** `Buffer.allocUnsafe()` and
  `Buffer.allocUnsafeSlow()` zero-fill independent backing stores. Accessing
  `buf.buffer` cannot expose another request's slab.
- **Environment (`ENV-ISO-01`).** The Worker reads length-delimited values
  from the Host snapshot. It never looks up OS environment variables.
  Top-level code gets read-only access. A request can write up to 512 entries
  and 256 KiB in a private overlay. The overlay expires with its `RequestToken`.
- **Scheduling (`NEXTTICK-01`).** `process.nextTick()` uses `JS_EnqueueJob`.
  Jobs inherit the request token, async context, microtask budget and cancellation.
  Catchable callback exceptions go through `scoped_microtask_exception`.
- **Async context (`ALS-ISO-01`).** The Worker saves the `JSContext` snapshot
  with `JS_GetAsyncLocalSnapshot` and restores it with `JS_SwapAsyncLocalSnapshot`.
  Promises, async functions and generators, timers, `MessageChannel` and async
  key derivation callbacks carry the snapshot. Host bridge calls clear ambient
  context. Top-level `enterWith()` throws. `disable()` affects the current context.
- **Built-ins (`PROTO-ISO-01`).** Modules capture Web Streams, URI encoding,
  map iteration and typed-array operations at startup. They check options with
  `Object.hasOwn` and pass raw `ArrayBuffer` values through native bridges.

### Cryptographic operations (`CRYPTO-SEC-01`)

AES-GCM accepts tags of 4, 8, 12, 13, 14, 15 or 16 bytes. The default is
16 bytes. Tags must match the configured `authTagLength`. ChaCha20-Poly1305
requires a 12-byte IV and a 16-byte tag.

`createPublicKey(privKey)` strips private material. `createPrivateKey(pubKey)`
rejects public keys. Memory and concurrency quotas bound key derivation.
Worker teardown cancels pending jobs and releases their request tokens.

### Fetch listeners (`SW-SYNTAX-01`)

The Host dispatches a trusted `FetchEvent` that extends `Event`. User-created
events have `isTrusted === false`. A listener must call `respondWith()` during
dispatch. The first successful call stops later listeners. A second call throws
`InvalidStateError`. The request's `ExecutionContext` tracks `waitUntil()` work.

Declared Bindings become read-only, non-enumerable globals. Name collisions
fail startup. Values from `permissions.env` stay off `globalThis`.

## Module lookup

The [module list](../../guides/use-nodejs-compat.md#check-your-dependencies)
groups all 30 names by task. The resolver in `src/common/node_builtin_modules.h`
recognizes both `node:buffer` and `buffer` as names for the same module.

For a reserved but unavailable built-in such as `node:fs`, `node:child_process`,
`node:http`, `node:tls`, `node:vm` or `node:worker_threads`, an import or
`createRequire().resolve()` fails with `ERR_UNSUPPORTED_NODE_MODULE`.
`module.isBuiltin()` recognizes the name. `process.getBuiltinModule()`
returns `undefined`.

## Porting from workerd

| Area | `workerd` Behavior | Capsid `v0.7.0` Behavior | Application Impact & Rationale |
| --- | --- | --- | --- |
| `compatibility.date` & `nodejs_compat_v2` split | Splits `nodejs_compat` globals/bare-specifiers behavior around `2024-09-23` (`nodejs_compat_v2` flag). | Applies uniform modern `nodejs_compat` globals (`Buffer`, `process`, `global`, `setImmediate`, `clearImmediate`) and bare built-in specifiers across all accepted `compatibility.date` values (`2020-01-01`..`2030-12-31`). | Use `nodejs_compat` for all supported dates. |
| `node:net` | Exposes brokered `Socket` / `connect` backed by `cloudflare:sockets`. | Implements pure IP validators (`isIP`, `isIPv4`, `isIPv6`); `Socket`, `Server`, `connect`, `createConnection`, `createServer`, `BlockList`, `SocketAddress` fail closed with `ERR_METHOD_NOT_IMPLEMENTED`. | Use Fetch for HTTP. Packages that require TCP sockets need a different transport. |
| `node:crypto` asymmetric surface | Links BoringSSL with full keygen, DH/ECDH, X.509 certificate inspection, and legacy ciphers. | Uses vendored `mbedcrypto` + `ed25519` + pure-C `scrypt`/`BLAKE2`: covers MD5/SHA1/SHA2/SHA3/BLAKE2 digests, HMAC, AES-CBC/CTR/ECB/GCM, ChaCha20-Poly1305, PBKDF2, scrypt, HKDF, RSA/ECDSA/Ed25519 sign/verify (PEM/DER/JWK), and `timingSafeEqual`. `generateKeyPair*`, DH/ECDH, and `X509Certificate` fail closed (`ERR_UNSUPPORTED_OPERATION`). | Check each operation used by your package. Load existing keys for signing and verification. |
| `FetchEvent.passThroughOnException()` | Forwards failed requests to an upstream Cloudflare origin server. | Fails closed with `ERR_UNSUPPORTED_OPERATION`. | Capsid has no implicit origin passthrough layer. |
| `process.env` mutation & top-level `AsyncLocalStorage.enterWith()` | Allows top-level mutations in some configurations. | `process.env` is read-only during top-level module evaluation and isolated per-request via a bounded COW overlay; `als.enterWith()` throws `TypeError` at top level. | Prevents cross-request state contamination across pooled workers. |
| `Buffer.allocUnsafe()` | Uses a pooled slab allocator in Node.js. | Always zero-fills into an independent `ArrayBuffer` (`BUF-ISO-01`). | Eliminates cross-request memory disclosure through uninitialized bytes or `buf.buffer`. |
