<div align="center">

<img src="logo.png" alt="Capsid" width="200" />

**Every untrusted JS request gets a real Linux OS sandbox — at isolate speed and memory.**

`Zero JIT` · `0 RWX` · `8.06 ms` cold start · `25.8 MiB` loaded · Web `fetch()`, WebSockets &amp; Hono/Elysia

[![Testing](https://github.com/rowanellis-113/capsid/actions/workflows/testing-validity.yml/badge.svg)](https://github.com/rowanellis-113/capsid/actions/workflows/testing-validity.yml)
[![Formatting](https://github.com/rowanellis-113/capsid/actions/workflows/format.yml/badge.svg)](https://github.com/rowanellis-113/capsid/actions/workflows/format.yml)
[![Release](https://img.shields.io/badge/release-v0.6.1-2563eb)](https://github.com/rowanellis-113/capsid/releases/tag/v0.6.1)
[![Benchmarks](https://img.shields.io/badge/benchmarks-perf--site-10b981)](https://rowanellis-113.github.io/capsid/)
[![C ABI](https://img.shields.io/badge/C_ABI-v8-0f766e)](docs/reference/embedding-api.md)
[![License](https://img.shields.io/badge/license-Apache--2.0-blue.svg)](LICENSE)

[Quick Start](#quick-start) · [Benchmarks](https://rowanellis-113.github.io/capsid/) · [Trusted Bindings](#trusted-bindings) · [C/C++ SDK](#architecture--cc-embedding) · [Docs](docs/README.md)

</div>

---

## Why Capsid

V8 isolates share one JIT process across tenants; containers and microVMs isolate at the OS level, but boot slow and eat memory. Capsid gives each worker its own Linux-sandboxed OS process on [QuickJS-Turbo](https://github.com/rowanellis-113/quickjs-turbo):

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/reference/assets/readme-why-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="docs/reference/assets/readme-why-light.svg" />
  <img alt="Capsid vs V8 Isolates vs Containers comparison" src="docs/reference/assets/readme-why-light.svg" width="100%" />
</picture>

- **OS process per worker, `0 RWX`** — `namespaces` + `Landlock` + `seccomp` + `cgroup v2`, zero JIT, deny-by-default network ([sandbox](docs/reference/security/linux-sandbox.md)).
- **Scale to zero in `~8.1 ms`** — On-demand worker pools with per-worker and per-tenant memory caps ([pools](docs/design/host/elastic-pools.md)).
- **Standard Web JS** — `fetch()`, `EventSource`, `scheduler.wait()`, Streams, `.bytes()`, WebSockets, Wasm; **Hono**, **Elysia**, **H3**, and **itty-router** run as-is ([frameworks](docs/reference/frameworks/README.md)).
- **Isolated secrets** — **Trusted Bindings** run in a separate QuickJS heap so untrusted code never sees raw keys ([Bindings](docs/guides/use-binding-rpc-v2.md)).

---

## Quick Start

> **Release (Latest)**: [`v0.6.1`](https://github.com/rowanellis-113/capsid/releases/tag/v0.6.1) · [Linux (`manylinux_2_28` &amp; `musl`), macOS &amp; Windows packages](docs/guides/install-packages.md) · [GHCR images (`amd64`/`arm64`)](docs/guides/install-packages.md#official-container-images-ghcr-ubuntu-2204-amd64--arm64)

Write `bundle.mjs` and `capsid.json` (native `capsid/app-v3` Module Worker):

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

**Option 1 — Docker (Ubuntu 22.04 `amd64`/`arm64`, CDP `--inspect` debugger enabled):**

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

**Option 2 — Prebuilt native binaries (`install.sh`):**

```sh
curl -fsSL https://github.com/rowanellis-113/capsid/releases/download/v0.6.1/install.sh \
  | CAPSID_REPO=rowanellis-113/capsid bash -s -- v0.6.1
capsid-host --app-dir . --listen 127.0.0.1:8080 --ready-fd 1
```

Test it (and attach Chrome DevTools at `chrome://inspect` → `127.0.0.1:9229` when using Docker `--inspect` / `--inspect-brk on`):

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

## Benchmarks

Same-host Linux comparison at 64 keep-alive connections *(when OS process isolation isn't needed, JIT runtimes like `Bun`/`Deno`/`Node` deliver higher single-process peak QPS)*:

<a href="https://rowanellis-113.github.io/capsid/">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/reference/assets/readme-bench-dark.svg" />
    <source media="(prefers-color-scheme: light)" srcset="docs/reference/assets/readme-bench-light.svg" />
    <img alt="Capsid Linux x86-64 Benchmarks (0.6.1 @ 1b4bd83 baseline)" src="docs/reference/assets/readme-bench-light.svg" width="100%" />
  </picture>
</a>

Reproduce locally in one command (GHCR Ubuntu 22.04 `amd64`/`arm64` image with all 7 runtimes, or native Linux `bench/bench.py`):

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
| **Capsid** | **Strict Linux OS sandbox** | **72,063** | **28,535** | **64,920** | **45,112** | **18,112** | **16.3 MiB** | **25.8 MiB** | **2,793.2** |
| workerd | V8 Isolate | 36,577 | 24,143 | 26,543 | 26,635 | 22,192 | 60.2 MiB | 489.0 MiB | 74.8 |
| Deno | `--allow-net` | 140,060 | 45,149 | 83,231 | 55,427 | 36,397 | 43.0 MiB | 120.4 MiB | 1,163.3 |
| Node `--jitless` | No sandbox (V8 no-JIT) | 12,053 | 12,341 | 10,460 | 8,795 | 3,272 | 58.6 MiB | 130.5 MiB | 92.4 |
| Bun `--jitless` | No sandbox (JSC no-JIT) | 140,550 | 45,475 | 120,016 | 42,711 | 19,905 | 30.3 MiB | 34.4 MiB | 4,085.8 |
| Node.js | No sandbox (V8 JIT) | 107,484 | 43,620 | 88,149 | 51,486 | 20,533 | 62.9 MiB | 175.7 MiB | 611.8 |
| Bun | No sandbox (JSC JIT) | 143,044 | 46,800 | 137,166 | 78,569 | 58,530 | 31.9 MiB | 47.6 MiB | 3,005.1 |

| Runtime | 10 KiB Cold (`ms / PSS`) | 100 KiB Cold | 1 MiB Cold | 2 GiB Density (`10K / 100K / 1M` warm) |
| --- | ---: | ---: | ---: | ---: |
| **Capsid · bytecode** | **8.06 ms / 7.7 MiB** | **8.23 ms / 8.1 MiB** | **15.38 ms / 12.4 MiB** | **769 / 607 / 202** (`783 / 616 / 202` cold) |
| **Capsid · source** | **8.38 ms / 7.9 MiB** | **11.83 ms / 8.6 MiB** | **63.53 ms / 15.3 MiB** | *(C ABI cold start; others use HTTP)* |
| workerd | 23.23 ms / 61.2 MiB | 25.61 ms / 62.8 MiB | 44.42 ms / 75.7 MiB | 562 / 516 / 270 (`888 / 765 / 346` cold) |
| Bun / Bun `--jitless` | 13.97 / 14.27 ms | 19.14 / 14.38 ms | 66.15 / 65.97 ms | — |
| Deno / Node / Node `--jitless` | 30.64 / 48.70 / 80.26 ms | 41.07 / 54.51 / 84.73 ms | 118.84 / 70.60 / 106.56 ms | — |

<sub>Latest sealed `capsid-perf-lane-v4` baseline: local Release/LTO build of `0.6.1` @ `1b4bd83` (`CAPSID_ENABLE_DEBUGGER=OFF`) on WSL2 (i5-12400F, CPUs 0–3), not distributed release packages. Measure a local source build with `python3 bench/bench.py --build-dir ./build-release --lanes all`.</sub>

</details>

[Methodology](docs/reference/benchmarks.md) · [Spec](bench/SPEC.md) · [Archive replay](perf-site/README.md#restore-and-independently-check-an-existing-point) · [Interactive charts ↗](https://rowanellis-113.github.io/capsid/)

---

## WebSocket &amp; Streaming Stability

Measured **while connections stay open** — flat memory on long AI/SSE/WebSocket streams, 100% FD recovery on close:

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
| **Features &amp; Examples** | [Module Worker](examples/module-worker/README.md) · [Binding RPC v2](docs/guides/use-binding-rpc-v2.md) · [WebSockets](docs/guides/use-websockets.md) · [Frameworks](docs/reference/frameworks/README.md) · [Run Tests](docs/guides/run-tests.md) |
| **Reference** | [C/C++ Embedding (ABI v8)](docs/reference/embedding-api.md) · [Host Config](docs/reference/host-configuration.md) · [Platform Support](docs/reference/platform-support.md) · [FetchRPC v4](docs/reference/protocol/README.md) · [Security](docs/reference/security/README.md) |
| **Design** | [Design Index](docs/design/README.md) · [Runtime](docs/design/runtime/README.md) · [Host &amp; Pools](docs/design/host/README.md) · [Trusted Bindings](docs/design/bindings/README.md) · [CDP Debugger](docs/design/debugger/README.md) |
| **Quality &amp; Roadmap** | [Docs Index](docs/README.md) · [Benchmarks](docs/reference/benchmarks.md) · [Web Conformance](docs/reference/web-conformance.md) · [Release Status](docs/reference/release-status.md) · [Roadmap](ROADMAP.md) · [History](docs/history/README.md) |

---

**License**: Apache-2.0 ([`LICENSE`](LICENSE)) · [Contributing](CONTRIBUTING.md) · [Security Policy](SECURITY.md) — powered by [QuickJS-Turbo](https://github.com/rowanellis-113/quickjs-turbo).
