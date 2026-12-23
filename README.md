<div align="center">

<img src="logo.png" alt="Capsid" width="200" />

**Run JavaScript workers in separate OS processes.**

Web APIs and optional [Node.js compatibility](#nodejs-compatibility) on QuickJS-Turbo. No JIT or writable executable pages.

[![Testing](https://github.com/rowanellis-113/capsid/actions/workflows/testing-validity.yml/badge.svg)](https://github.com/rowanellis-113/capsid/actions/workflows/testing-validity.yml)
[![Formatting](https://github.com/rowanellis-113/capsid/actions/workflows/format.yml/badge.svg)](https://github.com/rowanellis-113/capsid/actions/workflows/format.yml)
[![Release](https://img.shields.io/badge/release-v0.6.1-2563eb)](https://github.com/rowanellis-113/capsid/releases/tag/v0.6.1)
[![Benchmarks](https://img.shields.io/badge/benchmarks-perf--site-10b981)](https://rowanellis-113.github.io/capsid/)
[![C ABI](https://img.shields.io/badge/C_ABI-v8-0f766e)](docs/reference/embedding-api.md)
[![License](https://img.shields.io/badge/license-Apache--2.0-blue.svg)](LICENSE)

[Quick Start](#quick-start) · [Node.js](#nodejs-compatibility) · [Benchmarks](https://rowanellis-113.github.io/capsid/) · [Trusted Bindings](#trusted-bindings) · [C/C++ SDK](#architecture--cc-embedding) · [Docs](docs/README.md)

</div>

---

## Why Capsid

Capsid gives each worker a separate process. On Linux, the strict sandbox limits what that process can access.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/reference/assets/readme-why-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="docs/reference/assets/readme-why-light.svg" />
  <img alt="Capsid vs V8 Isolates vs Containers comparison" src="docs/reference/assets/readme-why-light.svg" width="100%" />
</picture>

- **Isolation.** The [Linux sandbox](docs/reference/security/linux-sandbox.md) combines namespaces, Landlock, seccomp and cgroup v2. Outbound network access requires permission.
- **Worker pools.** Set per-worker and per-tenant memory limits. [Pools](docs/design/host/elastic-pools.md) can scale idle applications to zero workers.
- **Web APIs.** Write a Fetch handler with Streams, WebSockets, EventSource, WebAssembly and `scheduler.wait()`. See the [tested versions of Hono, Elysia, H3 and itty-router](docs/reference/frameworks/README.md).
- **Trusted Bindings.** Keep credentials in a separate QuickJS heap and expose only the [methods your application needs](#trusted-bindings).

---

## Quick Start

> **Building from source?** [Capsid v0.7.0](release-notes/v0.7.0.md) adds Node.js APIs and legacy fetch listeners. The installer below provides v0.6.1.

> **Release (Latest)**: [`v0.6.1`](https://github.com/rowanellis-113/capsid/releases/tag/v0.6.1) · [Linux (`manylinux_2_28` &amp; `musl`), macOS &amp; Windows packages](docs/guides/install-packages.md) · [GHCR images (`amd64`/`arm64`)](docs/guides/install-packages.md#official-container-images-ghcr-ubuntu-2204-amd64--arm64)

Create an empty directory. Save the handler as `bundle.mjs` and the manifest as `capsid.json`.

```js
export default {
  async fetch(request, env, ctx) {
    const { name = 'world' } = await request.json();
    ctx.waitUntil(Promise.resolve());
    return Response.json({ hello: name, env: env.APP_ENV ?? 'local' });
  },
};
```

```json
{ "apiVersion": "capsid/app-v3" }
```

Install the published build on Linux or macOS and start the Host from that directory.

```sh
curl -fsSL https://github.com/rowanellis-113/capsid/releases/download/v0.6.1/install.sh \
  | CAPSID_REPO=rowanellis-113/capsid bash -s -- v0.6.1
capsid-host --app-dir . --listen 127.0.0.1:8080 --ready-fd 1
```

<details>
<summary>Run in Docker with Chrome DevTools</summary>

```sh
# Dedicated bridge (Linux or macOS Docker Desktop; omit -u on Windows PowerShell/CMD):
docker network create capsid-dev 2>/dev/null || true
docker run --rm -it --network capsid-dev -u "$(id -u):$(id -g)" \
  -e CAPSID_CONTAINER_INSPECT_BRIDGE=1 \
  -p 127.0.0.1:8080:8080 -p 127.0.0.1:9229:9229 \
  -v "$PWD:/app:ro" \
  ghcr.io/rowanellis-113/capsid:latest \
  --app-dir /app --listen 0.0.0.0:8080 --strict-sandbox off --inspect on
```

*(On Linux with `--network=host`, omit `CAPSID_CONTAINER_INSPECT_BRIDGE` so CDP stays loopback-only; when opting in to `CAPSID_CONTAINER_INSPECT_BRIDGE=1`, keep the container on a dedicated bridge with no untrusted peer containers.)*

Attach Chrome DevTools at `chrome://inspect` using `127.0.0.1:9229`.

</details>

Send a request from another terminal.

```sh
curl -sS http://127.0.0.1:8080/ -H 'Content-Type: application/json' -d '{"name":"capsid"}'
```

Add `"pool": {"minReady": 0, "maxWorkers": 8}` on Linux for scale-to-zero, or explore the full Module Worker + Trusted Bindings showcase ([example](examples/module-worker/README.md)).

<details>
<summary>Build from source (Ubuntu 24.04 / 22.04 / 20.04, macOS &amp; Windows)</summary>

```sh
git clone --branch v0.6.1 --recurse-submodules https://github.com/rowanellis-113/capsid.git
cd capsid && npm ci --ignore-scripts
cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCAPSID_BUILD_HOST=ON -DCAPSID_STATIC_PROVIDERS=OFF -DBUILD_TESTING=OFF
cmake --build build-release --parallel
cmake --install build-release --prefix "$HOME/opt/capsid-sdk"
```

Pass `-DCAPSID_ENABLE_DEBUGGER=ON` if you want local `--inspect*` CDP debugging in a source build. On **Ubuntu 20.04 / 22.04**, run `tools/bootstrap-linux-deps.sh --prefix "$HOME/.local/capsid-deps"` first and pass `-DCMAKE_PREFIX_PATH="$HOME/.local/capsid-deps"`.

[Linux / macOS guide &amp; Ubuntu 20.04/22.04 version matrix](docs/guides/build-from-source.md) · [Windows MSVC guide](docs/guides/build-on-windows.md)

</details>

---

## Node.js compatibility

**Requires a [v0.7.0 source build](docs/guides/use-nodejs-compat.md).**
Stop the Quick Start Host and keep its v3 manifest.
Replace `bundle.mjs` with this handler.

```js
import { Buffer } from 'node:buffer';

export default {
  fetch() {
    return new Response(Buffer.from('Capsid').toString('base64'));
  },
};
```

Start the v0.7.0 Host from the application directory.

```sh
capsid-host --app-dir . --listen 127.0.0.1:8080 --compat-flag nodejs_compat
```

Run `curl -fsS http://127.0.0.1:8080/` in another terminal. Expect `Q2Fwc2lk`.

Capsid supports selected APIs across 30 built-in module names. You can use
`AsyncLocalStorage`, streams and `Buffer`. File access and outbound requests
still require permissions. For a global `fetch` listener, enable
`service_worker_syntax` independently.

[Configure the flags and check your dependencies](docs/guides/use-nodejs-compat.md)

## Benchmarks

These figures come from a local Linux build of `0.6.1` at `9649f8e` with 64 keep-alive connections for throughput tests. Node.js runs as a separate comparison runtime. These results predate `nodejs_compat`.

<a href="https://rowanellis-113.github.io/capsid/">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/reference/assets/readme-bench-dark.svg" />
    <source media="(prefers-color-scheme: light)" srcset="docs/reference/assets/readme-bench-light.svg" />
    <img alt="Capsid Linux x86-64 Benchmarks (0.6.1 @ 9649f8e baseline)" src="docs/reference/assets/readme-bench-light.svg" width="100%" />
  </picture>
</a>

Run a quick comparison with Docker or the native Linux runner. [Current inputs](docs/reference/benchmarks.md#current-benchmark-inputs) differ from the published measurements.

```sh
# Docker (all 7 runtimes included; ~2-3 min quick check, or --lanes all --full)
docker run --rm --privileged --cgroupns=private ghcr.io/rowanellis-113/capsid-bench:latest
docker run --rm --privileged --cgroupns=private ghcr.io/rowanellis-113/capsid-bench:latest --lanes all --full

# Native Linux (auto-bootstraps latest release into bench/.cache/, or --bootstrap-all for all 7 stacks)
python3 bench/bench.py
python3 bench/bench.py --bootstrap-all --lanes all
```

<details>
<summary>Full numbers (all 7 stacks, cold start &amp; 2 GiB density)</summary>

| Stack | Isolation | JSON 1K | JSON 16K | Stream 1K | Dynamic API | Hono API | Trickle PSS | Loaded PSS | 1K QPS/MiB |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **Capsid** | **Strict Linux OS sandbox** | **79,938** | **30,875** | **68,977** | **47,622** | **19,552** | **15.8 MiB** | **25.2 MiB** | **3,172.1** |
| workerd | V8 Isolate | 38,885 | 25,636 | 28,241 | 28,374 | 23,807 | 59.9 MiB | 501.7 MiB | 77.5 |
| Deno | `--allow-net` | 151,809 | 50,447 | 87,863 | 58,492 | 38,092 | 43.1 MiB | 62.0 MiB | 2,448.5 |
| Node `--jitless` | No sandbox (V8 no-JIT) | 12,521 | 12,800 | 11,012 | 9,230 | 3,442 | 58.6 MiB | 131.5 MiB | 95.2 |
| Bun `--jitless` | No sandbox (JSC no-JIT) | 148,040 | 48,643 | 129,344 | 45,299 | 20,549 | 30.1 MiB | 36.8 MiB | 4,022.8 |
| Node.js | No sandbox (V8 JIT) | 115,631 | 46,487 | 91,581 | 53,803 | 22,121 | 63.1 MiB | 177.5 MiB | 651.4 |
| Bun | No sandbox (JSC JIT) | 149,385 | 50,073 | 142,085 | 80,686 | 60,822 | 32.0 MiB | 47.9 MiB | 3,118.7 |

| Runtime | 10 KiB Cold (`ms / PSS`) | 100 KiB Cold | 1 MiB Cold | 2 GiB Density (`10K / 100K / 1M` warm) |
| --- | ---: | ---: | ---: | ---: |
| **Capsid · bytecode** | **7.93 ms / 7.8 MiB** | **8.55 ms / 8.2 MiB** | **14.77 ms / 12.3 MiB** | **779 / 680 / 285** (`793 / 691 / 287` cold) |
| **Capsid · source** | **8.41 ms / 8.4 MiB** | **12.69 ms / 8.5 MiB** | **67.10 ms / 14.8 MiB** | *(C ABI cold start; others use HTTP)* |
| workerd | 21.12 ms / 61.4 MiB | 22.75 ms / 63.3 MiB | 41.70 ms / 76.1 MiB | 562 / 516 / 270 (`888 / 765 / 346` cold) |
| Bun / Bun `--jitless` | 8.47 / 8.70 ms | 13.71 / 14.03 ms | 60.25 / 60.49 ms | — |
| Deno / Node / Node `--jitless` | 51.09 / 43.33 / 68.82 ms | 55.59 / 48.26 / 74.43 ms | 122.61 / 69.03 / 94.63 ms | — |

<sub>Latest sealed `capsid-perf-lane-v4` baseline: local Release/LTO build of `0.6.1` @ `9649f8e` (`CAPSID_ENABLE_DEBUGGER=OFF`) on WSL2 (i5-12400F, CPUs 0–3), not distributed release packages. Measure a local source build with `python3 bench/bench.py --build-dir ./build-release --lanes all`.</sub>

</details>

[Methodology](docs/reference/benchmarks.md) · [Spec](bench/SPEC.md) · [Archive replay](perf-site/README.md#restore-and-independently-check-an-existing-point) · [Interactive charts ↗](https://rowanellis-113.github.io/capsid/)

---

## WebSocket &amp; Streaming Stability

The v0.6.1 soak tests tracked memory while SSE and WebSocket connections stayed open. All measured file descriptors were released on close.

<a href="https://rowanellis-113.github.io/capsid/#stability">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/reference/assets/readme-stability-dark.svg" />
    <source media="(prefers-color-scheme: light)" srcset="docs/reference/assets/readme-stability-light.svg" />
    <img alt="Capsid Long-Lived WebSocket and SSE Stability" src="docs/reference/assets/readme-stability-light.svg" width="100%" />
  </picture>
</a>

[Raw receipt](docs/data/stability-v061.json) · [SSE soak test](tests/test_long_stream_sse_managed.mjs) · [WebSocket soak test](tests/test_long_stream_ws_managed.mjs) · [Interactive timeline ↗](https://rowanellis-113.github.io/capsid/#stability)

---

## Trusted Bindings

Keep secret-holding code (signing, SQLite, internal APIs) in a **separate QuickJS heap** inside the worker — untrusted JS calls async methods without ever seeing raw keys:

```js
// Host-installed Binding (bindings/vault/index.js) — secrets stay in this isolated heap
import { createHash } from 'capsid:hashing';

export default ({ secrets }) => ({
  sign(text) {
    return createHash('sha256')
      .update(`${secrets.signingKey}:${text}`)
      .digest();
  },
});
```

```js
// Untrusted Module Worker (app/bundle.mjs) — calls env.VAULT proxy, never sees secrets
export default {
  async fetch(request, env, ctx) {
    const sig = await env.VAULT.sign(await request.text());
    ctx.waitUntil(Promise.resolve());
    return Response.json({ sig });
  },
};
```

Run with `capsid-host --app-dir ./app --bindings-dir ./bindings --secrets-dir ./secrets` *(declaring `bindings.vault.envName = "VAULT"` in `capsid.json`)*. [Guide](docs/guides/use-binding-rpc-v2.md) · [Example](examples/binding-rpc-v2/README.md) · [Permissions](docs/reference/security/binding-permissions.md)

---

## Architecture & C/C++ Embedding

```mermaid
flowchart LR
    Client["HTTP / SSE / WS"] <--> Router["capsid-host<br/>Router & Elastic Pool"]
    subgraph Worker["OS-Sandboxed Worker (NS + Landlock + seccomp)"]
        direction TB
        AppHeap["App Heap<br/>QuickJS-Turbo · 0 JIT"] <-->|"Binding RPC v2"| BindingHeap["Optional Trusted<br/>Binding Heap"]
    end
    Policy["Secrets & Tenant<br/>cgroup v2"] -.-> Worker
    Router <-->|"FetchRPC v4"| AppHeap
```

The v0.6.1 SDK uses C ABI v8. Embed `libcapsid_runtime` in your own server via `<capsid/runtime.h>` or `<capsid/runtime.hpp>` ([Embedding API](docs/reference/embedding-api.md)):

```cpp
#include <capsid/runtime.hpp>

capsid::CapabilityPolicyBuilder policy;
policy.application_identity("tenant-a/webhook").allow_module("capsid:uuid");

capsid_worker_config config;
capsid_worker_config_init(&config);
config.worker_path = "/usr/local/bin/capsid-worker";
config.strict_sandbox = 1; // Linux: rlimits + no_new_privs + Landlock + seccomp
config.capability_policy = &policy.descriptor(); // egress_policy == NULL -> deny-all

capsid::Worker worker(config);
```

<details>
<summary>Security defaults &amp; 12 built-in <code>capsid:*</code> modules</summary>

- **Linux strict sandbox:** `strict_sandbox` is off by default in the C API; enable it for untrusted code and check that `CAPSID_EVENT_READY.flags` contains the sandbox features required by the deployment. macOS/Windows builds are for trusted dev only.
- **Deny-by-default:** When `egress_policy == NULL` and `capability_policy->net_policy == NULL`, all egress Fetch requests are denied. `tjs:*` modules cannot be enabled through configuration. Load only trusted bytecode built for the matching worker.
- **Resource &amp; policy modules:** `capsid:env`, `capsid:fs`, `capsid:stdio`, `capsid:storage`, `capsid:system`, `capsid:permissions`
- **Utility modules:** `capsid:assert`, `capsid:getopts`, `capsid:hashing`, `capsid:ipaddr`, `capsid:utils`, `capsid:uuid`

</details>

---

## Documentation

| Category | Guides &amp; References |
| --- | --- |
| **Getting Started** | [Run an App](docs/guides/run-application.md) · [Install Packages](docs/guides/install-packages.md) · [Configure an App](docs/guides/configure-application.md) · [Build from Source](docs/guides/build-from-source.md) · [Build on Windows](docs/guides/build-on-windows.md) |
| **Features &amp; Examples** | [Node.js compatibility](docs/guides/use-nodejs-compat.md) · [Module Worker](examples/module-worker/README.md) · [Binding RPC v2](docs/guides/use-binding-rpc-v2.md) · [WebSockets](docs/guides/use-websockets.md) · [Frameworks](docs/reference/frameworks/README.md) · [Run Tests](docs/guides/run-tests.md) |
| **Reference** | [C/C++ Embedding (ABI v8)](docs/reference/embedding-api.md) · [Host Config](docs/reference/host-configuration.md) · [Platform Support](docs/reference/platform-support.md) · [FetchRPC v4](docs/reference/protocol/README.md) · [Security](docs/reference/security/README.md) |
| **Design** | [Design Index](docs/design/README.md) · [Runtime](docs/design/runtime/README.md) · [Host &amp; Pools](docs/design/host/README.md) · [Trusted Bindings](docs/design/bindings/README.md) · [CDP Debugger](docs/design/debugger/README.md) |
| **Quality &amp; Roadmap** | [Docs Index](docs/README.md) · [Benchmarks](docs/reference/benchmarks.md) · [Web Conformance](docs/reference/web-conformance.md) · [Release Status](docs/reference/release-status.md) · [Roadmap](ROADMAP.md) · [History](docs/history/README.md) |

---

**License**: Apache-2.0 ([`LICENSE`](LICENSE)) · [Contributing](CONTRIBUTING.md) · [Security Policy](SECURITY.md) — powered by [QuickJS-Turbo](https://github.com/rowanellis-113/quickjs-turbo).
