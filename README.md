<div align="center">

<img src="logo.png" alt="Capsid" width="240" />

### Process-isolated JavaScript at isolate density.

Run untrusted AI-generated code, customer plugins, and webhooks in **dedicated Linux OS sandboxes** — zero JIT, ~20 MiB serving memory, scale-to-zero pools, and zero external dependencies.

<p>
  <a href="https://rowanellis-113.github.io/capsid/"><img src="https://img.shields.io/badge/benchmarks-interactive_charts-059669?style=flat-square" alt="Interactive Benchmarks" /></a>
  <a href="https://github.com/rowanellis-113/capsid/releases/tag/v0.4.3"><img src="https://img.shields.io/badge/release-v0.4.3-2563EB?style=flat-square" alt="Release v0.4.3" /></a>
  <a href="docs/reference/embedding-api.md"><img src="https://img.shields.io/badge/C_ABI-v8-0F766E?style=flat-square" alt="Public C ABI v8" /></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-Apache--2.0-475569?style=flat-square" alt="Apache-2.0 License" /></a>
</p>

</div>

- **OS process per worker, Zero-JIT** — `quickjs-turbo` inside Linux `namespaces` + `Landlock` + `seccomp` + `cgroup v2`, no RWX pages
- **`25.9 MiB` loaded PSS · `730` warm OS workers in 2 GiB** — **19.1&times; lower memory** and **+29.9% higher warm density** than `workerd` (`495.4 MiB`, `562` cells)
- **`8.54 ms` cold start (`7.3 MiB` PSS) · `76,548` 1K JSON QPS** — **2.09&times; faster** than `workerd` (`v1.20261202.1`) with Web `fetch(Request)`, WebSockets, Hono/Elysia/H3/itty-router, and isolated **Trusted Bindings**

**[Explore interactive charts &amp; replayable evidence &rarr;](https://rowanellis-113.github.io/capsid/)**

---

## Quick Start

> **Release (Latest)**: [`v0.4.3`](https://github.com/rowanellis-113/capsid/releases/tag/v0.4.3) &middot; [Windows packages](docs/guides/install-packages.md#install-on-windows)

```sh
curl -fsSL https://github.com/rowanellis-113/capsid/releases/download/v0.4.3/install.sh \
  | CAPSID_REPO=rowanellis-113/capsid bash -s -- v0.4.3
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
<summary><strong>Build <code>v0.4.3</code> from source</strong></summary>

<br />

[Linux / macOS guide](docs/guides/build-from-source.md) &middot; [Windows MSVC guide](docs/guides/build-on-windows.md)

```sh
git clone --branch v0.4.3 --recurse-submodules https://github.com/rowanellis-113/capsid.git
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
| **Loaded PSS (64c)** | `495.4 MiB` | Tens–hundreds of MiB | **`25.9 MiB`** (19.1&times; lower than `workerd`) |
| **2 GiB warm density** | `562` cells (`10 KiB`) | Dozens | **`730` OS workers** (`98.6%` retention) |
| **Cold start (10 KiB)** | `21.87 ms` / `61.3 MiB` | `100 ms – 1 s+` | **`8.54 ms` / `7.3 MiB`** (C ABI bytecode) |
| **Memory reclaim** | Shared process heap | Process / VM exit | **OS exit returns 100% private pages** |

- **Hard OS isolation, zero JIT** — Deny-by-default egress, no RWX pages, no ambient credentials or filesystem ([Linux sandbox](docs/reference/security/linux-sandbox.md)).
- **Elastic OS process pools &amp; resource limits** — Scale to zero when idle, tenant-fair eviction, draining blue-green deploys, per-worker/tenant `cgroup v2` `memory.max` limits on Linux, Windows Job Object commit limits, and macOS `RLIMIT_NOFILE` + JS heap limits ([Config v2](docs/design/host/config-v2-schema.md) &middot; [Platform resource limits](docs/design/host/platform-resource-limits.md)).
- **Dual-runtime Trusted Bindings** — Host-installed capability packages run in isolated per-Binding QuickJS heaps with zero overhead when unused ([Binding RPC v2](docs/guides/use-binding-rpc-v2.md)).
- **Web-native &amp; embeddable** — Standalone `capsid-host` or embeddable C/C++ library (`libcapsid_runtime`) with no external coordinator or storage dependency ([Embedding API](docs/reference/embedding-api.md)).

---

## Benchmarks

Latest verified `capsid-perf-lane-v4` session (`62ed82b`, **2,092 replayable evidence files**, `exact-bytes-v2`, zero errors, against `workerd v1.20261202.1`, `Node.js v26.13.1`, `Bun 1.4.5`, and `Deno 2.9.8`). Medians of five 15 s rounds at 64 keep-alive connections:

| Stack | 1K JSON | Hono API | Loaded PSS | 1K QPS / MiB |
| :--- | ---: | ---: | ---: | ---: |
| **Capsid** *(Strict Linux OS sandbox)* | **76,548** | **13,354** | **25.9 MiB** | **2,955.5** |
| workerd *(V8 Isolate)* | 36,712 | 22,059 | 495.4 MiB | 74.1 |
| Deno *(Permission sandbox)* | 142,229 | 36,249 | 117.3 MiB | 1,212.5 |
| Node `--jitless` *(No sandbox)* | 11,966 | 3,314 | 131.7 MiB | 90.9 |

**2.09&times;** higher 1K JSON throughput (**2.47&times;** on 1K streaming) than `workerd` at **39.9&times; higher QPS/MiB** (**2.44&times;** higher QPS/MiB than `Deno`), with **+29.9% more warm 10 KiB workers** in 2 GiB (`730` vs `562`). **[Interactive charts &amp; downloads &rarr;](https://rowanellis-113.github.io/capsid/)**

<details>
<summary><strong>Reproduce on your machine (Docker / GHCR or native Linux)</strong></summary>

<br />

**Option 1 &middot; Multi-arch Docker image (`linux/amd64` &amp; `linux/arm64`, all 7 pinned runtimes included):**

```sh
# Quick 7-stack QPS + PSS check (~2–3 min; add --stacks capsid for ~25 s).
# --privileged --cgroupns=private is required so Capsid can create its nested
# Linux namespaces / Landlock / seccomp sandbox inside Docker.
docker run --rm --privileged --cgroupns=private \
  ghcr.io/rowanellis-113/capsid-bench:latest

# Optional: full 5-workload QPS + cold-start + density lanes
docker run --rm --privileged --cgroupns=private \
  ghcr.io/rowanellis-113/capsid-bench:latest --lanes all --full
```

**Option 2 &middot; Native Linux (no Docker, auto-detects installed `node`/`deno`/`bun`/`workerd`):**

```sh
git clone --depth 1 https://github.com/rowanellis-113/capsid.git && cd capsid
python3 bench/bench.py                     # uses capsid-host/capsid-worker on PATH
python3 bench/bench.py --build-dir ./build # or point at a local CMake build directory
```

Both paths run the exact same [`bench/bench-apps/`](bench/bench-apps/) workloads, closed-loop Go `loadgen`, `exact-bytes-v2` verification, and recursive `smaps_rollup` PSS collector via `--observation` mode (local observation, not a sealed [`bench/SPEC.md`](bench/SPEC.md) publication session). To verify the published charts without re-running benchmarks, see the [archive replay guide](perf-site/README.md#restore-and-independently-check-an-existing-point).

</details>

<details>
<summary><strong>Full 7-stack tables, cold start, 2 GiB density &amp; provenance</strong></summary>

<br />

#### Serving Throughput &amp; Memory (64 Keep-Alive Connections)

| Stack | Tier &amp; Isolation | JSON 1 KiB | JSON 16 KiB | Stream 1 KiB | Dynamic API | Hono API | Trickle PSS | Loaded PSS | 1K QPS / MiB |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **Capsid** | **T1 &middot; Strict Linux OS sandbox** | **76,548** | **32,727** | **66,937** | **35,271** | **13,354** | **15.9 MiB** | **25.9 MiB** | **2,955.5** |
| workerd | T1 &middot; V8 Isolate | 36,712 | 24,714 | 27,136 | 27,147 | 22,059 | 59.6 MiB | 495.4 MiB | 74.1 |
| Deno | T1 &middot; Permission sandbox (`--allow-net`) | 142,229 | 48,398 | 84,532 | 53,965 | 36,249 | 42.7 MiB | 117.3 MiB | 1,212.5 |
| Node `--jitless` | T2 &middot; No sandbox (V8 no-JIT) | 11,966 | 12,140 | 10,528 | 8,819 | 3,314 | 58.4 MiB | 131.7 MiB | 90.9 |
| Bun `--jitless` | T2 &middot; No sandbox (JSC no-JIT) | 140,858 | 44,006 | 120,821 | 43,195 | 19,685 | 35.7 MiB | 42.4 MiB | 3,322.1 |
| Node.js | T3 &middot; No sandbox (V8 JIT) | 109,262 | 43,030 | 87,461 | 52,211 | 20,743 | 62.8 MiB | 173.4 MiB | 630.1 |
| Bun | T3 &middot; No sandbox (JSC JIT) | 144,274 | 47,012 | 135,664 | 79,021 | 55,276 | 37.8 MiB | 54.0 MiB | 2,671.7 |

#### Cold Start Latency (Spawn to First Validated Response)

| Runtime | 10 KiB (ms / PSS) | 100 KiB (ms / PSS) | 1 MiB (ms / PSS) | Warm Request |
| :--- | ---: | ---: | ---: | ---: |
| **Capsid &middot; bytecode** | **8.54 ms / 7.3 MiB** | **10.44 ms / 7.8 MiB** | **17.00 ms / 12.2 MiB** | **0.046–0.050 ms** |
| **Capsid &middot; source** | **9.41 ms / 7.4 MiB** | **13.70 ms / 8.5 MiB** | **74.97 ms / 18.6 MiB** | **0.046–0.049 ms** |
| Bun | 14.20 ms / 35.2 MiB | 13.90 ms / 36.9 MiB | 66.18 ms / 45.8 MiB | 0.110–0.111 ms |
| Bun `--jitless` | 14.65 ms / 33.3 MiB | 19.15 ms / 34.6 MiB | 66.54 ms / 44.1 MiB | 0.105–0.121 ms |
| workerd | 21.87 ms / 61.3 MiB | 25.26 ms / 62.1 MiB | 40.11 ms / 75.1 MiB | 0.158–0.168 ms |
| Deno | 30.20 ms / 38.0 MiB | 35.41 ms / 38.8 MiB | 113.75 ms / 45.8 MiB | 0.117–0.123 ms |
| Node.js | 48.29 ms / 60.7 MiB | 54.10 ms / 61.3 MiB | 69.72 ms / 76.4 MiB | 0.177–0.188 ms |
| Node `--jitless` | 74.19 ms / 57.0 MiB | 79.09 ms / 57.5 MiB | 101.42 ms / 71.9 MiB | 0.178–0.187 ms |

#### 2 GiB Multi-Tenant Density *(Budget-Limited, Host + Entire Worker Pool)*

| Stack | Phase | 10 KiB | 100 KiB | 1 MiB |
| :--- | :--- | ---: | ---: | ---: |
| **Capsid workers** *(Strict Linux OS sandbox)* | Cold (1 req) | **740** | **521** | **137** |
| **Capsid workers** *(Strict Linux OS sandbox)* | Warm (100 req) | **730** | **517** | **136** |
| workerd cells *(V8 Isolates)* | Cold (1 req) | 888 | 765 | 346 |
| workerd cells *(V8 Isolates)* | Warm (100 req) | 562 | 516 | 270 |

> **Provenance &amp; trade-offs:** Local Release/LTO build of `0.4.3` commit `62ed82b` (2026-12-05 UTC) on an i5-12400F under WSL2 (logical CPUs 0–3); does not measure distributed release archives. Capsid's cold-start lane measures spawn-to-first-response over the C ABI whereas reference stacks use HTTP; do not read it as an engine-only comparison. On unconstrained single-process peak throughput, JIT runtimes (`Bun`, `Deno`, `Node.js`) remain faster. [Methodology](docs/reference/benchmarks.md) &middot; [Density spec](bench/SPEC.md) &middot; [Replay guide](perf-site/README.md#restore-and-independently-check-an-existing-point)

</details>

---

## WebSocket &amp; SSE Stability

Long-lived AI SDK streams, Server-Sent Events (SSE), and bidirectional WebSockets are measured **while connections remain open** (plus post-close recovery on the same Worker PID) on clean Release+LTO Linux Managed Host binaries (`62ed82b`, [machine-readable record](docs/data/stability-v043.json) &middot; [interactive stability view](https://rowanellis-113.github.io/capsid/#stability)):

| Scenario | Workload | Open-Stream Memory Delta | Recovery &amp; Verification |
| :--- | :--- | ---: | :--- |
| **80k Streams Pipelines** *(5 modes &times; 5 runs)* | `direct`, `manual-4`, `pipeThrough-1/4`, `pipeTo` (80,000 chunks each) | **`0 B`** (`0.0000 B/chunk`) | 25/25 passed, same Worker PID; retain-control catches `+32.46 MB` (vs `v0.4.2` `+173.6 KiB` direct) |
| **30-Minute Managed SSE Soak** | 18,000 timer-paced events (`30.9 min` active / `35.7 min` open) | **`0 KiB`** Worker &amp; Host PSS | `7,363 &rarr; 7,363 KiB` Worker PSS (`7,359 KiB` post-EOF), exact SHA-256, same Worker PID |
| **80k WebSocket Duplex Echo** | 40k text + 40k binary frames (`30,888 frames/s`) | **`0 KiB`** (40k&rarr;80k open) | `7,932 KiB` Worker / `7,635 KiB` Host PSS plateau, exact SHA-256, clean Close `1000` |
| **32 Concurrent WebSockets** | 32 simultaneous channels &times; 500 frames (`16,000` frames) | **`9.0 MiB`** peak Worker PSS | Zero cross-talk, Host FDs `17 &rarr; 49 &rarr; 17` (`100%` reclaimed), same Worker PID |
| **200 WebSocket Churn &amp; RST** | 150 clean Close `1000` + 50 abrupt TCP RST waves | **`0 KiB`** Host PSS delta | `200/200` close callbacks, **`0`** Worker/Host FD leaks, same Worker PID |
| **WebSocket &amp; SSE TCP Backpressure** | Slow TCP reader (`sock.pause()`) on 4,000 &times; 4 KiB push | Bounded credit window | Producer stalls deterministically (`1,785 === 1,785`), resumes to `4,000/4,000` intact |

Reproduce directly on Linux with [`tests/test_long_stream_sse_managed.mjs`](tests/test_long_stream_sse_managed.mjs) and [`tests/test_long_stream_ws_managed.mjs`](tests/test_long_stream_ws_managed.mjs) ([full stability methodology](docs/reference/benchmarks.md#websocket-and-sse-long-running-stability)).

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

The v0.4.3 SDK uses C ABI v8. Embed `libcapsid_runtime` via `<capsid/runtime.h>` (C11) or `<capsid/runtime.hpp>` (C++11 RAII) and register `capsid_worker_fd()` with your POSIX event loop:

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
