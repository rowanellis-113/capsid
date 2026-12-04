<div align="center">

<img src="logo.png" alt="Capsid" width="240" />

### Process-isolated JavaScript at isolate density.

Run untrusted AI-generated code, customer plugins, and webhooks in **dedicated Linux OS sandboxes** — zero JIT, ~20 MiB serving memory, scale-to-zero pools, and zero external dependencies.

<p>
  <a href="https://rowanellis-113.github.io/capsid/"><img src="https://img.shields.io/badge/benchmarks-interactive_charts-059669?style=flat-square" alt="Interactive Benchmarks" /></a>
  <a href="https://github.com/rowanellis-113/capsid/releases/tag/v0.4.1"><img src="https://img.shields.io/badge/release-v0.4.1-2563EB?style=flat-square" alt="Release v0.4.1" /></a>
  <a href="docs/reference/embedding-api.md"><img src="https://img.shields.io/badge/C_ABI-v8-0F766E?style=flat-square" alt="Public C ABI v8" /></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-Apache--2.0-475569?style=flat-square" alt="Apache-2.0 License" /></a>
</p>

</div>

- **OS process per worker, Zero-JIT** — `quickjs-turbo` inside Linux `namespaces` + `Landlock` + `seccomp` + `cgroup v2`, no RWX pages
- **`26.0 MiB` loaded PSS · `733` warm OS workers in 2 GiB** — **19.3&times; lower memory** and **+30.4% higher warm density** than `workerd` (`501.0 MiB`, `562` cells)
- **`8.97 ms` cold start (`7.4 MiB` PSS) · `73,776` 1K JSON QPS** — **2.02&times; faster** than `workerd` (`v1.20261202.1`) with Web `fetch(Request)`, WebSockets, Hono/Elysia/H3/itty-router, and isolated **Trusted Bindings**

**[Explore interactive charts &amp; replayable evidence &rarr;](https://rowanellis-113.github.io/capsid/)**

---

## Quick Start

> **Release (Latest)**: [`v0.4.1`](https://github.com/rowanellis-113/capsid/releases/tag/v0.4.1) &middot; [Windows packages](docs/guides/install-packages.md#install-on-windows)

```sh
curl -fsSL https://github.com/rowanellis-113/capsid/releases/download/v0.4.1/install.sh \
  | CAPSID_REPO=rowanellis-113/capsid bash -s -- v0.4.1
```

Create `bundle.mjs` and `capsid.json` in an empty directory:

```js
export default {
  async fetch(request) {
    const event = await request.json();
    const queue = event.type === 'incident.opened' ? 'on-call' : 'inbox';
    return Response.json({ queue });
  },
};
```

```json
{
  "apiVersion": "capsid/app-v2"
}
```

```sh
capsid-host --app-dir . --listen 127.0.0.1:8080 --ready-fd 1

# Second terminal (after capsid-host-ready-v1)
curl -sS http://127.0.0.1:8080/ \
  -H 'Content-Type: application/json' \
  -d '{"type":"incident.opened"}'
# {"queue":"on-call"}
```

Add `"pool":{"minReady":0,"maxWorkers":8,"idleTimeout":"60s"}` in Linux managed mode for scale-to-zero pools. **Hono**, **itty-router**, **H3**, and **Elysia** run out of the box ([framework matrix](docs/reference/frameworks/README.md) &middot; [WebSockets](docs/guides/use-websockets.md)).

<details>
<summary><strong>Build <code>v0.4.1</code> from source</strong></summary>

<br />

[Linux / macOS guide](docs/guides/build-from-source.md) &middot; [Windows MSVC guide](docs/guides/build-on-windows.md)

```sh
git clone --branch v0.4.1 --recurse-submodules https://github.com/rowanellis-113/capsid.git
cd capsid && npm ci --ignore-scripts --prefix vendor/txiki.js
cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release -DCAPSID_BUILD_HOST=ON -DBUILD_TESTING=OFF
cmake --build build-release --parallel
cmake --install build-release --prefix "$HOME/opt/capsid-sdk"
export PATH="$HOME/opt/capsid-sdk/bin:$PATH"
```

</details>

---

## Why Capsid

V8 isolates share one JIT address space and grow rapidly under concurrent load; containers and microVMs isolate at the OS level but pay `100 ms – 1 s+` cold starts and tens of MiB per tenant. Capsid combines kernel process isolation with isolate-class density:

| | V8 Isolates (`workerd`) | Containers / microVMs | **Capsid** |
| :--- | :--- | :--- | :--- |
| **Isolation** | Shared V8 JIT process | OS / VM kernel | **OS process** (`NS`/`Landlock`/`seccomp`/`cgroup v2`, Zero-JIT) |
| **Loaded PSS (64c)** | `501.0 MiB` | Tens–hundreds of MiB | **`26.0 MiB`** (19.3&times; lower than `workerd`) |
| **2 GiB warm density** | `562` cells (`10 KiB`) | Dozens | **`733` OS workers** (`98.7%` retention) |
| **Cold start (10 KiB)** | `23.16 ms` / `60.6 MiB` | `100 ms – 1 s+` | **`8.97 ms` / `7.4 MiB`** (C ABI bytecode) |
| **Memory reclaim** | Shared process heap | Process / VM exit | **OS exit returns 100% private pages** |

- **Hard OS isolation, zero JIT** — Deny-by-default egress, no RWX pages, no ambient credentials or filesystem ([Linux sandbox](docs/reference/security/linux-sandbox.md)).
- **Elastic OS process pools &amp; resource limits** — Scale to zero when idle, tenant-fair eviction, draining blue-green deploys, and per-worker/tenant `cgroup v2` `memory.max` limits on Linux (with Windows Job Object commit limits and macOS `RLIMIT_NOFILE` + JS heap limits on `main` / `v0.4.2`; [Config v2](docs/design/host/config-v2-schema.md) &middot; [Platform resource limits](docs/design/host/platform-resource-limits.md)).
- **Dual-runtime Trusted Bindings** — Host-installed capability packages run in isolated per-Binding QuickJS heaps with zero overhead when unused ([Binding RPC v2](docs/guides/use-binding-rpc-v2.md)).
- **Web-native &amp; embeddable** — Standalone `capsid-host` or embeddable C/C++ library (`libcapsid_runtime`) with no external coordinator or storage dependency ([Embedding API](docs/reference/embedding-api.md)).

---

## Benchmarks

Latest verified `capsid-perf-lane-v4` session (`892c1c2`, **2,083 replayable evidence files**, `exact-bytes-v2`, zero errors, against `workerd v1.20261202.1`, `Node.js v26.13.1`, `Bun 1.4.5`, and `Deno 2.9.8`). Medians of five 15 s rounds at 64 keep-alive connections:

| Stack | 1K JSON | Hono API | Loaded PSS | 1K QPS / MiB |
| :--- | ---: | ---: | ---: | ---: |
| **Capsid** *(Strict Linux OS sandbox)* | **73,776** | **13,025** | **26.0 MiB** | **2,837.5** |
| workerd *(V8 Isolate)* | 36,450 | 22,403 | 501.0 MiB | 72.8 |
| Deno *(Permission sandbox)* | 143,640 | 35,697 | 114.9 MiB | 1,250.1 |
| Node `--jitless` *(No sandbox)* | 11,867 | 3,272 | 132.3 MiB | 89.7 |

**2.02&times;** higher 1K JSON throughput (**2.49&times;** on 1K streaming) than `workerd` at **39.0&times; higher QPS/MiB** (**2.27&times;** higher QPS/MiB than `Deno`), with **+30.4% more warm 10 KiB workers** in 2 GiB (`733` vs `562`). **[Interactive charts &amp; downloads &rarr;](https://rowanellis-113.github.io/capsid/)**

<details>
<summary><strong>Full 7-stack tables, cold start, 2 GiB density &amp; provenance</strong></summary>

<br />

#### Serving Throughput &amp; Memory (64 Keep-Alive Connections)

| Stack | Tier &amp; Isolation | JSON 1 KiB | JSON 16 KiB | Stream 1 KiB | Dynamic API | Hono API | Trickle PSS | Loaded PSS | 1K QPS / MiB |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **Capsid** | **T1 &middot; Strict Linux OS sandbox** | **73,776** | **31,802** | **67,464** | **35,505** | **13,025** | **16.1 MiB** | **26.0 MiB** | **2,837.5** |
| workerd | T1 &middot; V8 Isolate | 36,450 | 23,496 | 27,146 | 26,762 | 22,403 | 59.4 MiB | 501.0 MiB | 72.8 |
| Deno | T1 &middot; Permission sandbox (`--allow-net`) | 143,640 | 46,958 | 81,986 | 54,498 | 35,697 | 42.9 MiB | 114.9 MiB | 1,250.1 |
| Node `--jitless` | T2 &middot; No sandbox (V8 no-JIT) | 11,867 | 12,102 | 10,464 | 8,748 | 3,272 | 58.4 MiB | 132.3 MiB | 89.7 |
| Bun `--jitless` | T2 &middot; No sandbox (JSC no-JIT) | 139,333 | 43,319 | 121,415 | 43,072 | 19,667 | 35.8 MiB | 40.0 MiB | 3,483.3 |
| Node.js | T3 &middot; No sandbox (V8 JIT) | 107,431 | 43,011 | 87,687 | 53,142 | 21,711 | 62.8 MiB | 172.9 MiB | 621.3 |
| Bun | T3 &middot; No sandbox (JSC JIT) | 144,478 | 47,215 | 138,263 | 79,631 | 59,723 | 37.8 MiB | 53.1 MiB | 2,720.9 |

#### Cold Start Latency (Spawn to First Validated Response)

| Runtime | 10 KiB (ms / PSS) | 100 KiB (ms / PSS) | 1 MiB (ms / PSS) | Warm Request |
| :--- | ---: | ---: | ---: | ---: |
| **Capsid &middot; bytecode** | **8.97 ms / 7.4 MiB** | **9.85 ms / 7.8 MiB** | **17.13 ms / 12.4 MiB** | **0.049 ms** |
| **Capsid &middot; source** | **10.18 ms / 7.6 MiB** | **14.43 ms / 8.5 MiB** | **76.90 ms / 18.5 MiB** | **0.050 ms** |
| Bun | 13.65 ms / 35.2 MiB | 14.22 ms / 36.9 MiB | 66.22 ms / 45.8 MiB | 0.109–0.113 ms |
| Bun `--jitless` | 14.28 ms / 33.3 MiB | 15.18 ms / 34.7 MiB | 66.58 ms / 44.1 MiB | 0.108–0.111 ms |
| workerd | 23.16 ms / 60.6 MiB | 25.39 ms / 62.2 MiB | 43.19 ms / 75.5 MiB | 0.168–0.180 ms |
| Deno | 30.31 ms / 38.1 MiB | 40.70 ms / 39.1 MiB | 119.10 ms / 46.1 MiB | 0.126–0.128 ms |
| Node.js | 48.57 ms / 60.7 MiB | 48.26 ms / 61.2 MiB | 70.78 ms / 76.3 MiB | 0.186–0.194 ms |
| Node `--jitless` | 74.26 ms / 57.0 MiB | 79.59 ms / 57.6 MiB | 106.15 ms / 71.9 MiB | 0.181–0.188 ms |

#### 2 GiB Multi-Tenant Density *(Budget-Limited, Host + Entire Worker Pool)*

| Stack | Phase | 10 KiB | 100 KiB | 1 MiB |
| :--- | :--- | ---: | ---: | ---: |
| **Capsid workers** *(Strict Linux OS sandbox)* | Cold (1 req) | **743** | **525** | **137** |
| **Capsid workers** *(Strict Linux OS sandbox)* | Warm (100 req) | **733** | **520** | **136** |
| workerd cells *(V8 Isolates)* | Cold (1 req) | 888 | 765 | 346 |
| workerd cells *(V8 Isolates)* | Warm (100 req) | 562 | 516 | 270 |

> **Provenance &amp; trade-offs:** Local Release/LTO build of `0.4.2` commit `892c1c2` (2026-12-04 UTC) on an i5-12400F under WSL2 (logical CPUs 0–3); does not measure distributed release archives. Capsid's cold-start lane measures spawn-to-first-response over the C ABI whereas reference stacks use HTTP; do not read it as an engine-only comparison. On unconstrained single-process peak throughput, JIT runtimes (`Bun`, `Deno`, `Node.js`) remain faster. [Methodology](docs/reference/benchmarks.md) &middot; [Density spec](bench/SPEC.md) &middot; [Replay guide](perf-site/README.md#restore-and-independently-check-an-existing-point)

</details>

---

## Trusted Bindings

Give untrusted code safe access to secrets, SQLite, or internal APIs without leaking credentials or adding an external sidecar. Host-installed `capsid/binding-v1` packages run in **separate per-Binding QuickJS heaps** inside the same OS-sandboxed worker; untrusted JS receives only async proxies (credit streams, `Request`/`Response`, and lease-bounded `RpcTarget` handles) — with **zero cost** when unused.

```js
// Host-installed Binding (bindings/vault/index.js) — secrets stay inside this isolated heap
import { createHash } from 'capsid:hashing';

class Signer extends RpcTarget {
  constructor(key) {
    super({ leaseMs: 5000 });
    this.key = key;
  }

  sign(text) {
    return createHash('sha256').update(`${this.key}:${text}`).digest();
  }
}

export default ({ secrets }) => ({
  open() {
    return new Signer(secrets.signingKey);
  },
});
```

```js
// Untrusted App (app/bundle.mjs) — calls the Binding by ID, never sees secrets or raw handles
import vault from 'capsid:binding/vault';

export default {
  async fetch(request) {
    const signer = await vault.open(null, { timeoutMs: 1000 });
    try {
      const sig = await signer.sign(await request.text());
      return Response.json({ sig });
    } finally {
      signer.dispose();
    }
  },
};
```

Run locally with `capsid-host --app-dir ./app --bindings-dir ./bindings --secrets-dir ./secrets` (or configure `paths.bindings` / `paths.secrets` in `capsid/host-v2`). [Guide](docs/guides/use-binding-rpc-v2.md) &middot; [Full runnable example](examples/binding-rpc-v2/README.md) &middot; [Permissions](docs/reference/security/binding-permissions.md)

---

## Embed the C/C++ SDK

The v0.4.1 SDK uses C ABI v8. Embed `libcapsid_runtime` via `<capsid/runtime.h>` (C11) or `<capsid/runtime.hpp>` (C++11 RAII) and register `capsid_worker_fd()` with your POSIX event loop:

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

---

## Security, Architecture &amp; Docs

<details>
<summary><strong>Security contract &amp; 12 built-in modules</strong></summary>

<br />

- **Linux strict mode (opt-in in C API):** `strict_sandbox` is off by default in the C API. For untrusted applications, enable Linux strict mode and verify that `CAPSID_EVENT_READY.flags` contains the sandbox features required by the deployment.
- **Egress deny-by-default:** When `egress_policy == NULL`, all egress Fetch requests are denied.
- **No legacy `tjs:*` exposure:** `tjs:*` modules cannot be enabled through configuration.
- **Boundaries:** Load only trusted bytecode compiled for the matching worker build. macOS and Windows support trusted development.
- **Resource &amp; Policy modules:** `capsid:env`, `capsid:fs`, `capsid:stdio`, `capsid:storage`, `capsid:system`, `capsid:permissions`
- **Utility modules:** `capsid:assert`, `capsid:getopts`, `capsid:hashing`, `capsid:ipaddr`, `capsid:utils`, `capsid:uuid`

[Linux sandbox](docs/reference/security/linux-sandbox.md) &middot; [Capability policy](docs/reference/security/capability-policy.md) &middot; [Module permissions](docs/reference/security/module-permissions.md) &middot; [Security policy](SECURITY.md)

</details>

<details>
<summary><strong>Architecture overview</strong></summary>

<br />

```mermaid
flowchart LR
    Client["HTTP / SSE / WS"] <--> Router["Host Router & Elastic Pool"]
    Policy["Credentials & Tenant cgroup v2"] -.-> Worker
    subgraph Worker["OS-Sandboxed Worker (NS + Landlock + Seccomp)"]
        AppHeap["App Heap (quickjs-turbo Zero-JIT)"] <--> BindingHeap["Optional Trusted Binding Heap"]
    end
    Router <-->|"FetchRPC v4 (Credits)"| AppHeap
```

- **Lazy property inline caches** — Startup inline caches are purged before `READY` to keep idle workers compact.
- **Credit-based IPC backpressure** — Explicit byte credits on [FetchRPC v4](docs/reference/protocol/fetchrpc-v4.md) bound Host–worker buffers across HTTP, SSE, and WebSockets.
- **Zero-cost Trusted Bindings** — Per-Binding heaps and sandbox profiles are only created when declared ([Binding RPC v2](docs/design/bindings/rpc-v2.md)).
- **Delegated tenant `cgroup v2`** — Shared `memory.max` ceilings cover sibling apps and blue-green rollouts ([Config v2](docs/design/host/config-v2-schema.md)).

</details>

## Documentation

Browse the full [documentation index](docs/README.md), or jump directly by topic:

| Category | Links |
| --- | --- |
| **Get Started** | [Run an app](docs/guides/run-application.md) &middot; [Install packages](docs/guides/install-packages.md) &middot; [Configure an app](docs/guides/configure-application.md) &middot; [Build from source](docs/guides/build-from-source.md) &middot; [Windows guide](docs/guides/build-on-windows.md) |
| **Features &amp; Frameworks** | [Binding RPC v2](docs/guides/use-binding-rpc-v2.md) &middot; [WebSockets](docs/guides/use-websockets.md) &middot; [Frameworks](docs/reference/frameworks/README.md) &middot; [Run tests](docs/guides/run-tests.md) |
| **Reference** | [C/C++ API (ABI v8)](docs/reference/embedding-api.md) &middot; [Host config](docs/reference/host-configuration.md) &middot; [Platform support](docs/reference/platform-support.md) &middot; [Protocol &amp; FetchRPC v4](docs/reference/protocol/README.md) &middot; [Security &amp; Sandbox](docs/reference/security/README.md) |
| **Design** | [Design index](docs/design/README.md) &middot; [Runtime](docs/design/runtime/README.md) &middot; [Host &amp; Pools](docs/design/host/README.md) &middot; [Trusted Bindings](docs/design/bindings/README.md) &middot; [Debugger](docs/design/debugger/README.md) |
| **Quality &amp; Roadmap** | [Benchmarks](docs/reference/benchmarks.md) &middot; [Web conformance](docs/reference/web-conformance.md) &middot; [Release status](docs/reference/release-status.md) &middot; [Roadmap](ROADMAP.md) &middot; [History](docs/history/README.md) |

<div align="center">
  <a href="CONTRIBUTING.md">Contributing</a> &nbsp;&middot;&nbsp;
  <a href="SECURITY.md">Security Policy</a> &nbsp;&middot;&nbsp;
  <a href="LICENSE">Apache-2.0 License</a>
</div>
