# Node.js compatibility and fetch listeners

[Enable the flags](../../guides/use-nodejs-compat.md) for a working app.
This page explains what the Host negotiates, how the worker isolates
requests and which APIs need porting.

## How the Host enables compatibility <a id="zero-overhead-opt-in"></a>

The Host compiles the effective flags for each `workerlet/app-v3` application.
Protocol descriptor v2 or later carries the capability bits.

| Flag | Capability | Effect in the User Runtime |
| --- | --- | --- |
| `nodejs_compat` | `WORKERLET_PROTOCOL_CAP_NODEJS_COMPAT` (bit 11) | Enables built-in imports and the globals `Buffer`, `process`, `global`, `setImmediate` and `clearImmediate`. |
| `service_worker_syntax` | `WORKERLET_PROTOCOL_CAP_SERVICE_WORKER` (bit 12) | Enables `FetchEvent` and global fetch listeners. Requires `WORKERLET_PROTOCOL_CAP_MODULE_WORKER` for tail tasks. |

The Host treats these flags independently. A frozen `workerlet/app-v2` manifest
never inherits Host compatibility defaults. It rejects explicit compatibility
settings and CLI overrides. Trusted Bindings receive neither capability.

### Startup and memory

With both flags off, the Worker skips the compatibility globals and Node
bytecode. With Node support enabled, the runtime loads built-ins from
read-only bytecode as needed. Imports and `process.getBuiltinModule()`
share module instances.

The Worker uses the existing mbedcrypto and Ed25519 implementations, C
implementations of scrypt and BLAKE2, and the operating system random
number generator. It has no OpenSSL dependency.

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

| Feature | What changes when porting |
| --- | --- |
| Compatibility dates | Use `nodejs_compat` across all accepted dates. workerlet has no separate `nodejs_compat_v2` switch. |
| `node:net` | Keep IP validation. Replace socket use with an authorized transport such as Fetch for HTTP. |
| `node:crypto` | Load existing keys for signing and verification. Check each operation. Key-pair generation, DH/ECDH and `X509Certificate` are unavailable. |
| `FetchEvent.passThroughOnException()` | Return an explicit response on failure. workerlet has no implicit upstream origin. |
| `process.env` and `AsyncLocalStorage` | Move writes and `enterWith()` into request scope. Top-level environment reads are allowed. |
| `Buffer.allocUnsafe()` | The buffer is zero-filled and has independent backing storage. |

[Supported modules](../../guides/use-nodejs-compat.md#check-your-dependencies) ·
[Worker entry and lifetime](module-worker-runtime.md) ·
[Protocol](../../reference/protocol/fetchrpc-v4.md)
