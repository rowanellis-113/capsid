<div align="center">

<img src="logo.png" alt="workerlet" width="144" />

**Self-hosted JS workers, one per process.**

[![Testing](https://github.com/rowanellis-113/workerlet/actions/workflows/testing-validity.yml/badge.svg)](https://github.com/rowanellis-113/workerlet/actions/workflows/testing-validity.yml)
[![Formatting](https://github.com/rowanellis-113/workerlet/actions/workflows/format.yml/badge.svg)](https://github.com/rowanellis-113/workerlet/actions/workflows/format.yml)
[![workerlet v0.7](https://img.shields.io/badge/workerlet-v0.7-2563eb)](release-notes/v0.7.1.md)
[![Benchmarks](https://img.shields.io/badge/benchmarks-perf--site-10b981)](https://rowanellis-113.github.io/workerlet/)
[![C ABI](https://img.shields.io/badge/C_ABI-v8-0f766e)](docs/reference/embedding-api.md)
[![License](https://img.shields.io/badge/license-Apache--2.0-blue.svg)](LICENSE)

[Quick Start](#quick-start) · [Config](#configuration) · [Bindings](#trusted-bindings) · [C/C++](#architecture--cc-embedding) · [Benchmarks](#benchmarks) · [Docs](docs/README.md)

</div>

---

## Why workerlet

Run user scripts and AI-generated JavaScript on your own servers.

- **Isolation.** Your Host starts and stops each worker. [Strict mode](#strict-sandbox) applies OS restrictions.
- **Permissions.** Outbound requests are blocked by default. A [Binding](#trusted-bindings) can sign data without sharing the key.
- **Integration.** Run `workerlet` or [embed workerlet](#architecture--cc-embedding) in your server through its C ABI.

<picture>
  <source media="(max-width: 640px) and (prefers-color-scheme: dark)" srcset="docs/reference/assets/readme-why-mobile-dark.svg" />
  <source media="(max-width: 640px)" srcset="docs/reference/assets/readme-why-mobile-light.svg" />
  <source media="(prefers-color-scheme: dark)" srcset="docs/reference/assets/readme-why-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="docs/reference/assets/readme-why-light.svg" />
  <img alt="workerlet and workerd measurements alongside the factors that affect container and microVM costs." src="docs/reference/assets/readme-why-light.svg" width="100%" />
</picture>

<sub>[Linux tests](docs/reference/benchmarks.md) · Cold start uses bytecode via C ABI for workerlet and HTTP for workerd. Container and microVM costs are illustrative.</sub>

## Quick Start

Run this local example in an empty directory with Docker on Linux, macOS or WSL.
Use the [Linux managed Host](#strict-sandbox) for untrusted apps.

```sh
cat > workerlet.json <<'JSON'
{
  "apiVersion": "workerlet/app-v3"
}
JSON

cat > bundle.mjs <<'JS'
export default {
  fetch() {
    return new Response('Hello, workerlet!');
  },
};
JS

docker run --rm -it -u "$(id -u):$(id -g)" \
  -p 127.0.0.1:8080:8080 \
  -v "$PWD:/app:ro" ghcr.io/rowanellis-113/workerlet:latest \
  --app-dir /app --listen 0.0.0.0:8080 --ready-fd 1
```

Open [127.0.0.1:8080](http://127.0.0.1:8080/) or run this in another terminal.

```sh
curl -fsS http://127.0.0.1:8080/
# Hello, workerlet!
```

**Native install** · Use the same two files and start the [local Host](docs/guides/run-application.md).

```sh
workerlet --version
workerlet --app-dir . --listen 127.0.0.1:8080 --ready-fd 1
```

[Install packages](docs/guides/install-packages.md) or
[build from source](docs/guides/build-from-source.md).

### Edit the handler

Stop the server with Ctrl+C. Replace `bundle.mjs` with this handler.

```js
export default {
  fetch(request) {
    const url = new URL(request.url);
    const name = url.searchParams.get('name');
    const hello = name ?? 'world';
    return Response.json({ hello });
  },
};
```

Restart with just the `docker run` or `workerlet` command, then try a name.

```sh
curl -fsS 'http://127.0.0.1:8080/?name=Ada'
# {"hello":"Ada"}
```

<details>
<summary>Debug with Chrome DevTools in Docker</summary>

Stop the running server and restart it with the inspector enabled.

```sh
# Use a dedicated bridge. Omit -u in PowerShell or CMD.
docker network create workerlet-dev 2>/dev/null || true
docker run --rm -it --network workerlet-dev -u "$(id -u):$(id -g)" \
  -e WORKERLET_CONTAINER_INSPECT_BRIDGE=1 \
  -p 127.0.0.1:8080:8080 -p 127.0.0.1:9229:9229 \
  -v "$PWD:/app:ro" ghcr.io/rowanellis-113/workerlet:latest \
  --app-dir /app --listen 0.0.0.0:8080 --strict-sandbox off --inspect on
```

Open `chrome://inspect` and configure `127.0.0.1:9229`. Keep the bridge
private to this container. See the [debugging guide](docs/guides/run-application.md#debug-with-chrome-devtools-ghcriorowanellis-113workerlet).

</details>

<details>
<summary>Build from source (Ubuntu 24.04 / 22.04 / 20.04, macOS &amp; Windows)</summary>

```sh
# From the root of your workerlet checkout
git submodule update --init --recursive
npm ci --ignore-scripts
cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DWORKERLET_BUILD_HOST=ON -DWORKERLET_STATIC_PROVIDERS=OFF -DBUILD_TESTING=OFF
cmake --build build-release --parallel
cmake --install build-release --prefix "$HOME/opt/workerlet-sdk"
```

For local debugging, add `-DWORKERLET_ENABLE_DEBUGGER=ON` to the CMake command.
On Ubuntu 20.04 or 22.04, run
`tools/bootstrap-linux-deps.sh --prefix "$HOME/.local/workerlet-deps"` first.
Then add `-DCMAKE_PREFIX_PATH="$HOME/.local/workerlet-deps"` to CMake.

[Linux / macOS guide &amp; Ubuntu 20.04/22.04 version matrix](docs/guides/build-from-source.md) · [Windows MSVC guide](docs/guides/build-on-windows.md)

</details>

## Configuration

| File | Who sets it | What it controls |
| --- | --- | --- |
| [`workerlet.json`](examples/configuration/app/workerlet.json) | App developer | Requested permissions, timeouts and pool size |
| [`host.json`](examples/configuration/host.json) | Platform operator | Allowed destinations, limits and defaults |

Put `workerlet.json` beside `bundle.mjs`. This app requests one worker and a five-second timeout.

```json
{
  "apiVersion": "workerlet/app-v3",
  "request": {
    "timeout": "5s"
  },
  "pool": {
    "workers": 1
  }
}
```

Keep `host.json` outside the app directory. The local Host reads it only
with `--host-config`. A Host limit of `10s` accepts the `5s` above and rejects
`11s`. Outbound targets must appear in [both allowlists](docs/guides/configure-application.md#match-permissions)
when a Host policy applies.

Run [the two-file example](docs/guides/configure-application.md#run-the-example)
from the repo root.

```sh
cd examples/configuration
workerlet --app-dir ./app --host-config ./host.json --ready-fd 1
```

Open [127.0.0.1:8081/ping](http://127.0.0.1:8081/ping) to see `{"env":"demo","path":"/ping"}`.

[Host options](docs/reference/host-configuration.md#local-options) · [Memory and timeouts](docs/guides/configure-application.md#resource-limits-timeouts-and-queues) · [Managed apps](docs/reference/host-configuration.md#startup-and-operations)

## Strict sandbox

**`--mode managed` runs on Linux, macOS and Windows; for untrusted multi-tenant deployments requiring namespaces and cgroup v2, use the [Linux managed Host](docs/reference/security/linux-sandbox.md).**
It adds namespaces, cgroup v2 accounting and [scale-to-zero pools](docs/design/host/elastic-pools.md).

The local Host and C API leave strict mode off by default. Enable it explicitly.

```sh
workerlet --app-dir . --listen 127.0.0.1:8080 --strict-sandbox on
```

| Platform | Worker controls |
| --- | --- |
| Linux | Landlock, seccomp, resource limits and `no_new_privs` |
| macOS | Seatbelt, debugger attachment restrictions and resource limits |
| Windows | Low-integrity restricted token, Job Object and process mitigations |

C and C++ embedders set `config.strict_sandbox = 1`.
[Check platform requirements](docs/reference/platform-support.md) before deployment.

## Trusted Bindings

Let an app sign a quote without reading the signing key.
The Host exposes the [signer](docs/guides/use-binding-rpc-v2.md#1-create-the-files) as `env.VAULT`.

```js
export default {
  async fetch(request, env) {
    const text = await request.text();
    const sig = await env.VAULT.sign(text);
    return Response.json({ sig });
  },
};
```

The Binding has its own JavaScript heap inside the worker process.
Store durable state outside the worker and expose it through a Binding.

[Run the signer](docs/guides/use-binding-rpc-v2.md#2-run-the-signer) · [Streams and remote objects](examples/binding-rpc-v2/README.md) · [Permissions](docs/reference/security/binding-permissions.md)

## Node.js compatibility

Stop the Quick Start server. Keep `workerlet.json` and replace `bundle.mjs`
with this handler.

```js
import { Buffer } from 'node:buffer';

export default {
  fetch() {
    const bytes = Buffer.from('workerlet');
    const text = bytes.toString('base64');
    return new Response(text);
  },
};
```

Check that `workerlet --version` reports 0.7.x. If `:latest` still points to
an earlier release, [build from source](docs/guides/build-from-source.md).
Add `--compat-flag nodejs_compat` to the Docker command or run the local Host.

```sh
workerlet --app-dir . \
  --listen 127.0.0.1:8080 \
  --compat-flag nodejs_compat
```

Run `curl -fsS http://127.0.0.1:8080/` in another terminal. Expect `d29ya2VybGV0`.

workerlet supports selected APIs across 30 built-in module names. You can use
`AsyncLocalStorage`, streams and `Buffer`. File access and outbound requests
still require permissions. For a global `fetch` listener, enable
`service_worker_syntax` independently.

[Bundle Hono and TypeScript](docs/guides/use-nodejs-compat.md#bundle-a-typescript-app) · [Supported modules](docs/guides/use-nodejs-compat.md#check-your-dependencies) · [Port a fetch listener](docs/guides/use-nodejs-compat.md#port-a-fetch-listener)

## Benchmarks

### Independent application density

At **256 active apps**, workerlet used **726.89 MiB** of service PSS and workerd
used **1,467.05 MiB**. Both ran the same mix of Hono, itty-router, orders
and pricing apps. Each app served one request per second for 60 seconds
after warmup.

<a href="https://rowanellis-113.github.io/workerlet/#economics">
  <picture>
    <source media="(max-width: 640px) and (prefers-color-scheme: dark)" srcset="docs/reference/assets/readme-density-mobile-dark.svg" />
    <source media="(max-width: 640px)" srcset="docs/reference/assets/readme-density-mobile-light.svg" />
    <source media="(prefers-color-scheme: dark)" srcset="docs/reference/assets/readme-density-dark.svg" />
    <source media="(prefers-color-scheme: light)" srcset="docs/reference/assets/readme-density-light.svg" />
    <img alt="Measured service memory at 32, 128 and 256 independent applications. Dashed lines project the app count at 2 GiB." src="docs/reference/assets/readme-density-light.svg" width="100%" />
  </picture>
</a>

Solid lines show measured service PSS through 256 apps. Dashed lines show
linear estimates at 2 GiB.

[Switch sampling phases](https://rowanellis-113.github.io/workerlet/#economics) · [Read the method](docs/reference/benchmarks.md#independent-application-density) · [Run the app benchmark](bench/app-density.md)

### Cold start and throughput

On Linux, the **1M bundle** reached its first response in **8.10 ms** from
bytecode and **61.94 ms** from source.

With 64 keep-alive connections, workerlet served **71,738.6 requests/s** for
1 KiB JSON. It led workerd on four workloads. On Hono, workerd served
20,576.4 requests/s to workerlet’s 17,425.4. See the
[version comparison](docs/reference/benchmarks.md#what-changed-between-builds)
for the results with a fixed Hono bundle.

<a href="https://rowanellis-113.github.io/workerlet/#overview">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/reference/assets/readme-bench-dark.svg" />
    <source media="(prefers-color-scheme: light)" srcset="docs/reference/assets/readme-bench-light.svg" />
    <img alt="Linux throughput, memory, cold start and copies of one application. Open interactive charts." src="docs/reference/assets/readme-bench-light.svg" width="100%" />
  </picture>
</a>

Cloudflare [recommends an additional sandbox for standalone workerd](https://github.com/cloudflare/workerd#security)
when running potentially malicious code. Its managed service adds other isolation layers.

### Run the standard benchmarks

For a quick throughput check from a Linux checkout, run the native CLI.
The CLI uses a local installation or downloads the latest release into
`bench/.cache/`.

```sh
python3 bench/bench.py
```

On a dedicated machine, this privileged container runs throughput and
startup tests across seven stacks. Its density test counts copies of
one application on workerlet and workerd. Omit `--lanes all --full` for a
quick throughput check.

```sh
docker run --rm --privileged --cgroupns=private \
  ghcr.io/rowanellis-113/workerlet-bench:latest --lanes all --full
```

[Check the current inputs](docs/reference/benchmarks.md#current-benchmark-inputs)
or [measure a local build](docs/reference/benchmarks.md#reproducing-benchmarks-locally).

<details>
<summary>Full numbers (all 7 stacks, cold start &amp; copies in 2 GiB)</summary>

**Throughput and memory.** Median requests per second over five rounds.
PSS covers the service process tree after traffic stops. The two
columns use fresh services for 10 requests/s and for the full
64-connection run. QPS/MiB uses the latter reading.
The Node.js rows run Node itself. workerlet uses Web APIs with `nodejs_compat` off.

| Stack | Execution | JSON 1 KiB | JSON 16 KiB | Stream 1 KiB | Dynamic API | Hono API | After trickle (MiB) | After load (MiB) | JSON 1 KiB QPS/MiB |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **workerlet** | Strict Linux sandbox | 71,738.6 | 28,006.3 | 63,478.5 | 44,501.4 | 17,425.4 | 16.5 | 28.3 | 2,534.9 |
| workerd | V8 isolate | 36,359.8 | 24,086.8 | 24,802.4 | 25,045.3 | 20,576.4 | 62.9 | 500.6 | 72.6 |
| Deno | `--allow-net=127.0.0.1` | 137,570.9 | 42,973.4 | 81,629.5 | 53,820.0 | 33,970.0 | 42.2 | 130.7 | 1,052.6 |
| Node `--jitless` | V8 without JIT | 11,999.4 | 11,951.1 | 10,464.7 | 8,759.3 | 3,241.6 | 63.5 | 138.4 | 86.7 |
| Bun `--jitless` | JSC without JIT | 132,075.8 | 42,646.1 | 132,065.8 | 47,213.5 | 21,504.0 | 18.6 | 21.5 | 6,143.1 |
| Node.js | V8 with JIT | 109,940.0 | 40,119.8 | 90,901.9 | 53,616.6 | 21,570.0 | 65.3 | 183.6 | 598.8 |
| Bun | JSC with JIT | 137,830.1 | 47,139.1 | 143,602.4 | 102,067.7 | 67,409.0 | 19.3 | 39.4 | 3,498.2 |

**Cold start.** Each cell shows milliseconds to the first validated
response and PSS in MiB after 50 more requests. workerlet uses the C ABI.
Other stacks use loopback HTTP.

| Startup | 10K | 100K | 1M |
| --- | ---: | ---: | ---: |
| workerlet source | 4.99 / 7.2 | 8.70 / 7.3 | 61.94 / 7.4 |
| workerlet bytecode | 4.26 / 7.0 | 4.52 / 7.3 | 8.10 / 8.7 |
| workerd | 24.04 / 62.7 | 28.30 / 64.4 | 43.55 / 77.3 |
| Deno | 35.97 / 38.5 | 41.03 / 39.1 | 108.21 / 46.0 |
| Node `--jitless` | 79.28 / 60.6 | 78.45 / 61.1 | 106.47 / 75.8 |
| Bun `--jitless` | 9.20 / 16.0 | 14.56 / 16.9 | 56.10 / 27.0 |
| Node.js | 48.52 / 63.5 | 52.98 / 64.0 | 69.35 / 79.3 |
| Bun | 9.01 / 17.5 | 14.29 / 18.4 | 51.11 / 28.7 |

**Copies of one application.** Each copy handles one request for the
cold count or 100 for the warm count. After traffic stops, the test
checks which pools stay within 2 GiB of service PSS. workerlet runs one
process per worker. The workerd cells share a process.

| Pool | Phase | 10K | 100K | 1M |
| --- | --- | ---: | ---: | ---: |
| **workerlet** workers | cold | 1,137 | 1,123 | 1,031 |
| **workerlet** workers | warm | 1,106 | 1,094 | 1,007 |
| workerd cells | cold | 859 | 743 | 340 |
| workerd cells | warm | 563 | 505 | 267 |

<sub>The measurements use a local Release/LTO build on WSL2 (i5-12400F, CPUs 0–3)
with the debugger off. [See the measured commit and binary versions](docs/reference/benchmarks.md#latest-accepted-record-capsid-perf-lane-v4).</sub>

</details>

[Methodology](docs/reference/benchmarks.md) · [Spec](bench/SPEC.md) · [Archive replay](perf-site/README.md#restore-and-independently-check-an-existing-point) · [Interactive charts ↗](https://rowanellis-113.github.io/workerlet/#overview)

## WebSocket &amp; Streaming Stability

One worker delivered 18,000 SSE events over 30 minutes. Its PSS fell
568 KiB between minutes 1 and 30. With 32 WebSockets open, the Host used
49 file descriptors and returned to 17 after close. The
[stability results](docs/reference/benchmarks.md#websocket-and-sse-stability)
include the first echo run and all five repeats.

<a href="https://rowanellis-113.github.io/workerlet/#stability">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/reference/assets/readme-stability-dark.svg" />
    <source media="(prefers-color-scheme: light)" srcset="docs/reference/assets/readme-stability-light.svg" />
    <img alt="workerlet Long-Lived WebSocket and SSE Stability" src="docs/reference/assets/readme-stability-light.svg" width="100%" />
  </picture>
</a>

[Raw receipt](docs/data/stability-v070.json) · [SSE soak test](tests/test_long_stream_sse_managed.mjs) · [WebSocket soak test](tests/test_long_stream_ws_managed.mjs) · [Interactive timeline ↗](https://rowanellis-113.github.io/workerlet/#stability)

## Architecture & C/C++ Embedding

The Host routes requests. The runtime starts each worker and checks its
sandbox at READY. Embedders can ship a separate
`workerlet-core` or [spawn their own executable as the worker](docs/design/runtime/worker-sunk-cross-platform-sandbox.md).
Both paths support the native strict sandbox.

```mermaid
flowchart LR
    Client["HTTP / SSE / WS"] <--> Router["workerlet<br/>Router & Elastic Pool"]
    subgraph Worker["Worker process (platform sandbox)"]
        direction TB
        AppHeap["App Heap<br/>QuickJS-Turbo · 0 JIT"] <-->|"Binding RPC v2"| BindingHeap["Optional Trusted<br/>Binding Heap"]
    end
    Policy["Host policy &amp; limits"] -.-> Worker
    Router <-->|"FetchRPC v4"| AppHeap
```

The v0.7.1 SDK uses C ABI v8. Link `libworkerlet_runtime` and include
`<workerlet/runtime.h>` for C or `<workerlet/runtime.hpp>` for C++.
Use this example inside your [server startup function](docs/reference/embedding-api.md).

```cpp
#include <workerlet/runtime.hpp>

workerlet::CapabilityPolicyBuilder policy;
policy.application_identity("tenant-a/webhook");
policy.allow_module("workerlet:uuid");

workerlet_worker_config config;
workerlet_worker_config_init(&config);
config.worker_path = "/usr/local/bin/workerlet-core";
config.strict_sandbox = 1;
config.capability_policy = &policy.descriptor();

workerlet::Worker worker(config);
```

<details>
<summary>Security defaults &amp; 12 built-in <code>workerlet:*</code> modules</summary>

- **Strict mode.** `strict_sandbox` is off by default in the C API. Check that `WORKERLET_EVENT_READY.flags` contains the sandbox features required by the deployment. Use `WORKERLET_SANDBOX_FEATURE_PLATFORM_STRICT_BASE` with v0.7.1 headers.
- **Deny-by-default:** When `egress_policy == NULL` and `capability_policy->net_policy == NULL`, all egress Fetch requests are denied. `tjs:*` modules cannot be enabled through configuration. Load only trusted bytecode built for the matching worker.
- **Resource &amp; policy modules:** `workerlet:env`, `workerlet:fs`, `workerlet:stdio`, `workerlet:storage`, `workerlet:system`, `workerlet:permissions`
- **Utility modules:** `workerlet:assert`, `workerlet:getopts`, `workerlet:hashing`, `workerlet:ipaddr`, `workerlet:utils`, `workerlet:uuid`

</details>

## Documentation

[Guides](docs/README.md) · [Frameworks](docs/reference/frameworks/README.md) · [Host configuration](docs/reference/host-configuration.md) · [C/C++ API](docs/reference/embedding-api.md) · [Platform support](docs/reference/platform-support.md)

[Architecture](docs/design/README.md) · [Web conformance](docs/reference/web-conformance.md) · [Release notes](release-notes/v0.7.1.md) · [Roadmap](ROADMAP.md)

---

**License**: Apache-2.0 ([`LICENSE`](LICENSE)) · [Contributing](CONTRIBUTING.md) · [Security Policy](SECURITY.md) — powered by [QuickJS-Turbo](https://github.com/rowanellis-113/quickjs-turbo).
