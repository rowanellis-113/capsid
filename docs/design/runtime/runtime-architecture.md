# Architecture and Product Boundary

> This architecture describes the `v0.6.0` (`0.6.0`) runtime interface
> (C ABI v8, FetchRPC v4-only, Config v2
> `capsid/app-v3` & `capsid/app-v2`, Binding RPC v2, `txiki.js v26.11.0`, and
> `quickjs-turbo` `1188f5e7` `v0.17.0-turbo.9-28-g1188f5e`). See
> [current status](../../reference/release-status.md) for release, standards, and measured-source identities.

Capsid Runtime is a process-isolated JavaScript runtime built from a pinned txiki.js vendor tree and `quickjs-turbo` VM overlay. It targets embedded HTTP hosts and provides a versioned Minimum Common Web API subset; it does not claim full ECMA-429 conformance. Capsid is the only product name; external organization names are used only to identify standard sources and historical internal implementation.

## Deliverables and Application Model

The embeddable core has two primary artifacts:

- `capsid-worker`: a sandboxable persistent JavaScript subprocess;
- `libcapsid_runtime`: the versioned C ABI, plus a C++11 RAII wrapper in the headers.

The distribution also includes the first-party `capsid-host`, trusted-bytecode
compiler, SDK/CMake package and identity/SBOM metadata. Use the
[release guide](../../guides/install-packages.md) to select an artifact and the
[quick start](../../guides/run-application.md) to run a trusted local example.

Each worker loads a self-contained ESM bundle from memory. The regular path loads source; the host may also load trusted bytecode generated and validated by the exact same Capsid/QuickJS build. Bytecode is not a tenant input format and cannot serve as a sandbox boundary. Bundles must not depend on external, remote, or file modules, and must export either a three-argument Module Worker handler (`capsid/app-v3`, receiving a Generation-stable recursively frozen `env` and per-request `ctx` with bounded `ctx.waitUntil(promise)`) or a single-argument handler (`capsid/app-v2`):

```js
export default {
  fetch(request, env, ctx) {
    /* capsid/app-v3 (or fetch(request) in capsid/app-v2) */
  },
};
```

```js
export function fetch(request, env, ctx) {
  /* capsid/app-v3 (or fetch(request) in capsid/app-v2) */
}
```

The Runtime library does not provide an HTTP server, TLS termination, routing, worker pool, or tenant scheduling. Those responsibilities belong to the embedding host. The first-party C++ Host in this repository is an independent implementation on that boundary; its delivered local/managed modes do not move these responsibilities into the Runtime ABI. Its deployment interface remains experimental.

It is not a general-purpose POSIX application container: terminal readline,
arbitrary raw TCP, filesystem watchers and application-owned server listeners
are outside the request-worker surface. Inbound WebSocketPair/101 and outbound
ws/wss use the documented channel/Host lifecycle rather than giving application
code a listener or native socket. Persistent work remains bounded, cancelable
and attributable to its request/owner; see [Host configuration](../../reference/host-configuration.md)
and [WebSocket semantics](../../reference/protocol/websocket-semantics.md).

## Process and Data Paths

```text
Host HTTP/TLS, routing, worker pool, audit
                   │
                   │ FetchRPC v4 / negotiated channel capabilities
                   ▼
capsid-worker
  quickjs-turbo (QuickJS-NG 0.17.0-derived) + libuv
  Capsid Web API bootstrap
  in-memory application bundle
  restricted native core
    ├─ timers / encoding / URL / streams / crypto / compression
    ├─ WAMR
    └─ DNS + TLS + HTTP client (standard fetch only)
```

Inbound requests and application responses pass through length-prefixed FetchRPC. Outbound `fetch()` calls made by the application use the worker's internal txiki.js HttpClient/libwebsockets directly, bypassing the host HTTP proxy or FetchRPC broker. Hostname targets resolve through the operating system resolver (`uv_getaddrinfo` — Windows DNS Client, nsswitch, `/etc/hosts`) before connect, rather than lws's internal raw-DNS client; numeric addresses and proxied targets connect directly as-is. The egress policy still inspects the hostname, every resolved address, and every redirect.

Connections use a two-tier policy-isolated HTTP/1.1 + HTTP/2 client connection pool (`LWS_WITH_HTTP2=ON`, `LCCSCF_PIPELINE`): Tier 1 partitions `lws_vhost` instances by `(caller_policy_scope_id, tls_config_fingerprint)` (up to 32 pooled partitions plus 8 single-use overflow partitions), and Tier 2 requires normalized Authority (`cli_hostname_copy`), policy-authorized numeric peer IP (`cli_authorized_ip`, `patches/txiki/0009-httpclient-pre-resolve-and-policy-pool.patch`), live peer socket address, port, and TLS to match before reusing or handing off a warm TCP/TLS/H2 session. A pooled TLS session was verified for its original hostname, so a request for a different hostname or different authorized IP always opens a fresh connection rather than inheriting that verification. HTTP/1.1 responses carrying `Connection: close` evict the connection (`keepalive_rejected`), streaming (chunked) HTTP/1.1 request bodies stay out of the pool, and HTTP/2 client stream cancellation tracks actual wire `HEADERS` transmission (`SID 1` RFC 9113 accounting).

## Platform Contract

Platform support splits into two independent commitments: native development and production isolation.

| Platform | Native development target | Production contract |
| --- | --- | --- |
| Linux | Supported; `v0.6.0` ships `manylinux_2_28` (`linux-gnu`, `<= GLIBC_2.28`) and static `linux-musl` archives for `x86_64` and `arm64` | Strict sandbox with verified kernel/filesystem/delegation prerequisites |
| macOS | Native trusted development; published packages are `arm64` and `x86_64` | No native production isolation contract; use a qualified Linux environment for untrusted workloads |
| Windows x86_64 (MSVC) | Supported since v0.1.2 | No native production isolation contract; WSL2/native development alone is not isolation acceptance |

Native development at minimum requires that the Host and worker can build and start on the target system and complete source/trusted bytecode loading, `capsid:env`, HTTP requests, streaming, cancel, worker replacement, and integration tests. Native development modes that do not yet have production-grade isolation must be enabled explicitly, default to loopback (`127.0.0.1:8080`), and must not be described as production isolation in documentation, logs, or READY status.

Platform boundaries keep a single responsibility. The host decides which capabilities it needs and verifies the actual features at READY. The runtime implements process creation, IPC, termination/reclamation, and OS sandboxing. Linux uses seccomp, Landlock, namespace, and cgroup; a future Windows production backend will use Windows native process and security mechanisms and must not misreport Job Object, Restricted Token, or AppContainer as a Linux feature bit. The deployment environment remains responsible for additional network boundaries; the Host does not create a privileged network supervisor.

For the current ABI v8, the worker event source is a Unix fd on POSIX and a CRT fd on Windows (backed by a loopback TCP socket); spawn/reap and the worker-event adapter are implemented per platform. The Windows native development toolchain has been delivered since v0.1.2. It covers source/trusted-bytecode identity, requests, streaming, cancel, crash/reap, and configuration/registry safety controls. Multi-worker local serving (`--app-dir` with `pool.workers` / `--workers`) runs on `LocalDevHost` backed by `GenerationPool` and a pool-level shared acceptor, while strict sandbox and the managed Host remain unavailable and `capsid:fs` is degraded (drive-letter absolute paths, reparse points rejected); see the [platform support overview](../../reference/platform-support.md) and [Windows build and platform capabilities](../../guides/build-on-windows.md). The first-party Host must not leak platform differences into pool, routing, or lifecycle; only the platform worker-event adapter may access fd/HANDLE directly. Trusted bytecode remains subject to compatibility identity, and bytecode built locally on Windows must not bypass identity validation to be deployed to an incompatible Linux worker.

## JavaScript Surface

The profile name is `CAPSID-MIN-2025-subset-v1`, targeting the WinterTC
**ECMA-429 Minimum Common Web API** (first edition, December 2025). It mainly
includes:

- Event, Abort, timers, microtask, and error/rejection reporting;
- Encoding, URL/URLSearchParams/URLPattern;
- Blob, File, FormData, Fetch, `EventSource` (including `EventSource.from(readableStream)`), Streams, Compression;
- Web Crypto, Console, Performance;
- MessageChannel/MessagePort;
- WebAssembly Module, Instance, Memory, Table, Global, and compile/instantiate/validate (including streaming variants);
- `navigator.userAgent`.

Formal deviations and resource limits are documented in [standards and conformance](../../reference/web-conformance.md). The following are never exposed: txiki.js `globalThis.tjs`, `tjs:internal/*`, process/child process, server, WASI, external module loading, REPL, file execution, and host IPC control.

Frameworks are just ordinary bundles. The current validation covers Hono 4.13.23, itty-router 5.0.24, H3 2.0.8, and Elysia 1.4.32; the runtime source contains no framework detection or special branches.

## Restricted Build

The restricted **User** profile does not expose txiki.js's generic bootstrap,
private core or dangerous module specifiers. Trusted Binding runtimes have a
separate audited module set, including controlled SQLite/WASI/client primitives
where built; their presence must not be confused with User availability or a
blanket claim that every such implementation is absent from the binary.
Compile-time conditions, authenticated module/origin/resource gates and the
profile-specific final-binary positive/negative audits jointly support the
boundary. "Unreachable by convention" is not a security mechanism.

The final artifact retains `quickjs-turbo` (`1188f5e7`, `v0.17.0-turbo.9-28-g1188f5e`, QuickJS-NG 0.17.0-derived, using a zero-JIT native register-frame interpreter on Linux x86-64, Linux ARM64, macOS Intel x86-64, and Windows x86-64 non-sanitizer builds, and a portable C fallback with Hybrid GC and C-level backports on Apple Silicon and sanitizer builds), libuv, WAMR, the Web API implementation, and the DNS/TLS/HTTP/1.1+HTTP/2 client required for standard `fetch()` and `EventSource`. mimalloc is optional and disabled by default. The vendor trees (`vendor/txiki.js` at `v26.11.0` and `vendor/quickjs-turbo` at `1188f5e7`) are not modified in place: CMake creates a two-stage overlay in the build directory and applies upstream `vendor/txiki.js/patches/` followed by Capsid's `patches/txiki/0001..0009` in order.

## Security Boundary

The security policy is divided into mutually independent layers:

1. The build layer determines which capabilities exist;
2. The module loader determines whether a bundle can import them;
3. Capability/egress policy determines concrete resource operations;
4. Linux seccomp, Landlock, namespace, cgroup, and the host firewall provide the process boundary.

JavaScript cannot request or expand permissions on its own. The currently buildable modules include the read-only `capsid:permissions` and six pure utilities with no ambient authority: `capsid:assert`, `capsid:getopts`, `capsid:hashing`, `capsid:ipaddr`, `capsid:utils`, `capsid:uuid`. `capsid:env` only reads an immutable snapshot that the host explicitly provides, is authorized per key, and is isolated per worker (in `capsid/app-v3`, those `CAPSID_PERMISSION_ENV`-authorized entries are also injected directly onto the frozen `env` parameter of `fetch(request, env, ctx)` without requiring `"capsid:env"` in `permissions.modules`); it does not read the process environment. `capsid:system` only returns compile-time version and feature flags; it does not collect host system information. `capsid:storage` provides an in-memory key-value store that is authorized by namespace, has a fixed quota, and lives only within a single worker; it does not touch disk. `capsid:stdio` only routes approved stdout/stderr messages into bounded IPC log events; it does not expose real fds or stdin. `capsid:fs` provides bounded User reads through path rules and platform file-safety gates (Linux Landlock/openat2, POSIX no-follow traversal, Windows reparse rejection); User symlink/write escapes remain denied.
Every module still requires explicit host authorization; extensions not listed in the machine-readable available set remain unavailable. See [host capability policy](../../reference/security/capability-policy.md) and [Linux strict sandbox](../../reference/security/linux-sandbox.md) for the concrete contracts.

## Resource Policy

Trusted Binding v1 runtimes have separate JavaScript heaps, loaders, jobs and
native ownership gates, but share the worker process. This is not native-exploit
isolation between runtimes. Binding sandbox unions never enlarge User API
permissions; see [Binding design](../bindings/architecture-and-sandbox.md).

- A single Wasm linear memory is limited to 256 pages (16 MiB);
- A single Wasm table is limited to 1024 elements;
- IPC frames, headers, bundles, concurrent requests, queues, and per-request buffers all have explicit limits;
- A single `capsid:stdio` message is at most 16 KiB and is also bounded by the same IPC queue limit;
- `capsid:fs` files are at most 1 MiB each, and a single directory enumeration is limited to 1024 entries;
- Request/response bodies use a per-request-ID credit window;
- A synchronous CPU timeout makes the worker no longer reusable; an asynchronous timeout only cancels the corresponding request;
- Destruction is bounded: POSIX can escalate through SIGTERM/SIGKILL; Windows uses native termination/reap mechanics, not POSIX signal emulation.

Deployers can also configure JS heap, process address space, fd, cgroup CPU/memory/PID, egress body size, and network policy. The host is responsible for publishing the actual resource and isolation policy based on workload.

## Vendor Update Principles

`vendor/txiki.js`, `vendor/quickjs-turbo` and their recursive submodules must stay pinned and clean. When upgrading, you must:

1. Update the pinned version and regenerate the overlay;
2. Verify each patch applies;
3. Review native modules, global objects, and final-binary differences;
4. Run the full contract, WPT, framework, sandbox, and negative-control matrix;
5. Update conformance deviations and the upgrade report.

Overlay keys, stamps, actual-content manifests, and configure dependencies all use fail-closed validation; build trees of unknown origin or tampered with must not be reused.
