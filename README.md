<div align="center">

<img src="logo.png" alt="Capsid" width="200" />

**Run JavaScript HTTP handlers in isolated processes on Linux, macOS and Windows.**

[![Testing](https://github.com/rowanellis-113/capsid/actions/workflows/testing-validity.yml/badge.svg)](https://github.com/rowanellis-113/capsid/actions/workflows/testing-validity.yml)
[![Formatting](https://github.com/rowanellis-113/capsid/actions/workflows/format.yml/badge.svg)](https://github.com/rowanellis-113/capsid/actions/workflows/format.yml)
[![Capsid v0.7](https://img.shields.io/badge/Capsid-v0.7-2563eb)](release-notes/v0.7.0.md)
[![Benchmarks](https://img.shields.io/badge/benchmarks-perf--site-10b981)](https://rowanellis-113.github.io/capsid/)
[![C ABI](https://img.shields.io/badge/C_ABI-v8-0f766e)](docs/reference/embedding-api.md)
[![License](https://img.shields.io/badge/license-Apache--2.0-blue.svg)](LICENSE)

[Quick Start](#quick-start) · [Configuration](#configuration) · [Node.js](#nodejs-compatibility) · [Benchmarks](#benchmarks) · [Trusted Bindings](#trusted-bindings) · [C/C++ SDK](#architecture--cc-embedding) · [Docs](docs/README.md)

</div>

---

## Why Capsid

Write a Fetch handler and run it with `capsid-host`, or embed Capsid in a
[C or C++ server](#architecture--cc-embedding).

- **Isolation.** Each worker has its own OS process. Enable the
  [strict sandbox](#strict-sandbox) on Linux, macOS or Windows.
- **Startup.** QuickJS-Turbo runs without a JIT and loads QBC v2 functions
  and selected Web APIs on demand.
- **Applications.** Use Web APIs, [Node.js built-ins](#nodejs-compatibility)
  or [Hono, Elysia, H3 and itty-router](docs/reference/frameworks/README.md).
- **Trusted Bindings.** Keep credentials in a separate heap and expose
  [only the methods an app needs](#trusted-bindings).

<picture>
  <source media="(max-width: 640px) and (prefers-color-scheme: dark)" srcset="docs/reference/assets/readme-why-mobile-dark.svg" />
  <source media="(max-width: 640px)" srcset="docs/reference/assets/readme-why-mobile-light.svg" />
  <source media="(prefers-color-scheme: dark)" srcset="docs/reference/assets/readme-why-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="docs/reference/assets/readme-why-light.svg" />
  <img alt="Capsid and workerd measurements alongside the factors that affect container and microVM costs." src="docs/reference/assets/readme-why-light.svg" width="100%" />
</picture>

<sub>[Linux measurements](docs/reference/benchmarks.md) cover Capsid and workerd.
Capsid starts the 10K fixture from bytecode. The first memory row shows
settled PSS after the throughput run. The second shows median PSS while
[256 apps](#independent-application-density) serve traffic. The container
and microVM column lists cost factors.</sub>

## Quick Start

### Start a service

In an empty directory, paste this block into a Linux, macOS or WSL shell
with Docker running. It creates a Fetch handler and starts the server.

```sh
cat > capsid.json <<'JSON'
{
  "apiVersion": "capsid/app-v3"
}
JSON

cat > bundle.mjs <<'JS'
export default {
  fetch() {
    return new Response('Hello, Capsid!');
  },
};
JS

docker run --rm -it -u "$(id -u):$(id -g)" \
  -p 127.0.0.1:8080:8080 \
  -v "$PWD:/app:ro" ghcr.io/rowanellis-113/capsid:latest \
  --app-dir /app --listen 0.0.0.0:8080 --ready-fd 1
```

Open [127.0.0.1:8080](http://127.0.0.1:8080/) or run this in another terminal.

```sh
curl -fsS http://127.0.0.1:8080/
# Hello, Capsid!
```

**Already have Capsid installed?** Create the same two files and run
the [local Host](docs/guides/run-application.md) in place of `docker run`.

```sh
capsid-host --version
capsid-host --app-dir . --listen 127.0.0.1:8080 --ready-fd 1
```

[Install packages](docs/guides/install-packages.md) or
[build from source](docs/guides/build-from-source.md).

### Write your handler

Stop the server with Ctrl+C. Replace `bundle.mjs` with this handler.

```js
export default {
  fetch(request) {
    const url = new URL(request.url);
    const name = url.searchParams.get('name') ?? 'world';
    return Response.json({ hello: name });
  },
};
```

Restart with just the `docker run` or `capsid-host` command, then try a name.

```sh
curl -fsS 'http://127.0.0.1:8080/?name=Ada'
# {"hello":"Ada"}
```

<details>
<summary>Debug with Chrome DevTools in Docker</summary>

Stop the running server and restart it with the inspector enabled.

```sh
# Dedicated bridge (Linux or macOS Docker Desktop; omit -u on Windows PowerShell/CMD):
docker network create capsid-dev 2>/dev/null || true
docker run --rm -it --network capsid-dev -u "$(id -u):$(id -g)" \
  -e CAPSID_CONTAINER_INSPECT_BRIDGE=1 \
  -p 127.0.0.1:8080:8080 -p 127.0.0.1:9229:9229 \
  -v "$PWD:/app:ro" ghcr.io/rowanellis-113/capsid:latest \
  --app-dir /app --listen 0.0.0.0:8080 --strict-sandbox off --inspect on
```

Open `chrome://inspect` and configure `127.0.0.1:9229`. Keep the bridge
private to this container. See the [debugging guide](docs/guides/run-application.md#debug-with-chrome-devtools-ghcriorowanellis-113capsid).

</details>

<details>
<summary>Build from source (Ubuntu 24.04 / 22.04 / 20.04, macOS &amp; Windows)</summary>

```sh
# From the root of your Capsid checkout
git submodule update --init --recursive
npm ci --ignore-scripts
cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCAPSID_BUILD_HOST=ON -DCAPSID_STATIC_PROVIDERS=OFF -DBUILD_TESTING=OFF
cmake --build build-release --parallel
cmake --install build-release --prefix "$HOME/opt/capsid-sdk"
```

For local debugging, add `-DCAPSID_ENABLE_DEBUGGER=ON` to the CMake command.
On Ubuntu 20.04 or 22.04, run
`tools/bootstrap-linux-deps.sh --prefix "$HOME/.local/capsid-deps"` first.
Then add `-DCMAKE_PREFIX_PATH="$HOME/.local/capsid-deps"` to CMake.

[Linux / macOS guide &amp; Ubuntu 20.04/22.04 version matrix](docs/guides/build-from-source.md) · [Windows MSVC guide](docs/guides/build-on-windows.md)

</details>

## Configuration

Put **`capsid.json` beside `bundle.mjs`**. This example runs one worker and
gives each request five seconds. Replace the Quick Start manifest and restart.

```json
{
  "apiVersion": "capsid/app-v3",
  "request": {
    "timeout": "5s"
  },
  "pool": {
    "workers": 1
  }
}
```

**`host.json` is optional locally.** Pass it with `--host-config` to set the
listener, default limits and the permissions apps may request. For example,
a Host timeout ceiling of `10s` allows the app's `5s` and rejects `11s`.

Try [both files together](docs/guides/configure-application.md#run-the-example)
from the repository root with Capsid on your PATH.

```sh
capsid-host \
  --app-dir examples/configuration/app \
  --host-config examples/configuration/host.json \
  --ready-fd 1
```

Open [127.0.0.1:8081/ping](http://127.0.0.1:8081/ping) to see
`{"env":"demo","path":"/ping"}`. The Linux managed Host requires a Host file
and serves [versioned apps](docs/reference/host-configuration.md#startup-and-operations).

[Permissions](docs/guides/configure-application.md#match-permissions) · [Memory, timeouts and pools](docs/guides/configure-application.md#resource-limits-timeouts-and-queues) · [Host options](docs/reference/host-configuration.md#local-options)

## Strict sandbox

Run a worker with native restrictions from your application directory.

```sh
capsid-host --app-dir . --listen 127.0.0.1:8080 --strict-sandbox on
```

| Platform | Worker controls |
| --- | --- |
| Linux | Landlock, seccomp, resource limits and `no_new_privs` |
| macOS | Seatbelt, debugger attachment restrictions and resource limits |
| Windows | Low-integrity restricted token, Job Object and process mitigations |

The local Host and C API default to strict mode off. Embedded applications
enable it with `config.strict_sandbox = 1`. Check the
[platform requirements](docs/reference/platform-support.md) before deployment.

For untrusted multi-tenant hosting, use the [Linux managed Host](docs/reference/security/linux-sandbox.md).
It adds the coordinator, Admin API, namespaces and cgroup v2 accounting.
[Elastic pools](docs/design/host/elastic-pools.md) can scale idle apps to zero.

## Node.js compatibility

Stop the Quick Start server. Keep `capsid.json` and replace `bundle.mjs`
with this handler.

```js
import { Buffer } from 'node:buffer';

export default {
  fetch() {
    const bytes = Buffer.from('Capsid');
    const text = bytes.toString('base64');
    return new Response(text);
  },
};
```

Enable `nodejs_compat` in Capsid v0.7. Add `--compat-flag nodejs_compat`
to the Docker command with a v0.7 image, or run the local Host.

```sh
capsid-host --app-dir . \
  --listen 127.0.0.1:8080 \
  --compat-flag nodejs_compat
```

Run `curl -fsS http://127.0.0.1:8080/` in another terminal. Expect `Q2Fwc2lk`.

Capsid supports selected APIs across 30 built-in module names. You can use
`AsyncLocalStorage`, streams and `Buffer`. File access and outbound requests
still require permissions. For a global `fetch` listener, enable
`service_worker_syntax` independently.

[Bundle Hono and TypeScript](docs/guides/use-nodejs-compat.md#bundle-a-typescript-app) · [Supported modules](docs/guides/use-nodejs-compat.md#check-your-dependencies) · [Port a fetch listener](docs/guides/use-nodejs-compat.md#port-a-fetch-listener)

## Benchmarks

On Linux, the **1M bundle** reached its first response in **8.10 ms** from
bytecode and **61.94 ms** from source.

With 64 keep-alive connections, Capsid served **71,738.6 requests/s** for
1 KiB JSON. It led workerd on four workloads. On Hono, workerd served
20,576.4 requests/s to Capsid’s 17,425.4. See the
[version comparison](docs/reference/benchmarks.md#what-changed-between-builds)
for the results with a fixed Hono bundle.

<a href="https://rowanellis-113.github.io/capsid/">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/reference/assets/readme-bench-dark.svg" />
    <source media="(prefers-color-scheme: light)" srcset="docs/reference/assets/readme-bench-light.svg" />
    <img alt="Linux throughput, memory, cold start and copies of one application. Open interactive charts." src="docs/reference/assets/readme-bench-light.svg" width="100%" />
  </picture>
</a>

### Independent application density

At **256 active apps**, Capsid used about **half the memory** of workerd
in this Linux test. Both runtimes served the same mix of Hono, itty-router,
orders and pricing apps. Each app had its own state and received one
request per second for a minute after warmup.

<a href="https://rowanellis-113.github.io/capsid/#economics">
  <picture>
    <source media="(max-width: 640px) and (prefers-color-scheme: dark)" srcset="docs/reference/assets/readme-density-mobile-dark.svg" />
    <source media="(max-width: 640px)" srcset="docs/reference/assets/readme-density-mobile-light.svg" />
    <source media="(prefers-color-scheme: dark)" srcset="docs/reference/assets/readme-density-dark.svg" />
    <source media="(prefers-color-scheme: light)" srcset="docs/reference/assets/readme-density-light.svg" />
    <img alt="Measured service memory at 32, 128 and 256 independent applications. Dashed lines project the app count at 2 GiB." src="docs/reference/assets/readme-density-light.svg" width="100%" />
  </picture>
</a>

Solid lines connect measured service PSS. Dashed lines project how many
apps would fit in 2 GiB if memory grew at the same rate beyond 256 apps.

[Switch sampling phases](https://rowanellis-113.github.io/capsid/#economics) · [Read the method](docs/reference/benchmarks.md#independent-application-density) · [Run the app benchmark](bench/app-density.md)

### Run the standard benchmarks

For a quick throughput check from a Linux checkout, run the native CLI.
The CLI uses a local installation or downloads the latest release into
`bench/.cache/`.

```sh
python3 bench/bench.py
```

On a dedicated machine, this privileged container runs throughput and
startup tests across seven stacks. Its density test counts copies of
one application on Capsid and workerd. Omit `--lanes all --full` for a
quick throughput check.

```sh
docker run --rm --privileged --cgroupns=private \
  ghcr.io/rowanellis-113/capsid-bench:latest --lanes all --full
```

[Check the current inputs](docs/reference/benchmarks.md#current-benchmark-inputs)
or [measure a local build](docs/reference/benchmarks.md#reproducing-benchmarks-locally).

<details>
<summary>Full numbers (all 7 stacks, cold start &amp; copies in 2 GiB)</summary>

**Throughput and memory.** Median requests per second over five rounds.
PSS covers the service process tree after traffic stops. The two
columns use fresh services for 10 requests/s and for the full
64-connection run. QPS/MiB uses the latter reading.
The Node.js rows run Node itself. Capsid uses Web APIs with `nodejs_compat` off.

| Stack | Execution | JSON 1 KiB | JSON 16 KiB | Stream 1 KiB | Dynamic API | Hono API | After trickle (MiB) | After load (MiB) | JSON 1 KiB QPS/MiB |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **Capsid** | Strict Linux sandbox | 71,738.6 | 28,006.3 | 63,478.5 | 44,501.4 | 17,425.4 | 16.5 | 28.3 | 2,534.9 |
| workerd | V8 isolate | 36,359.8 | 24,086.8 | 24,802.4 | 25,045.3 | 20,576.4 | 62.9 | 500.6 | 72.6 |
| Deno | `--allow-net=127.0.0.1` | 137,570.9 | 42,973.4 | 81,629.5 | 53,820.0 | 33,970.0 | 42.2 | 130.7 | 1,052.6 |
| Node `--jitless` | V8 without JIT | 11,999.4 | 11,951.1 | 10,464.7 | 8,759.3 | 3,241.6 | 63.5 | 138.4 | 86.7 |
| Bun `--jitless` | JSC without JIT | 132,075.8 | 42,646.1 | 132,065.8 | 47,213.5 | 21,504.0 | 18.6 | 21.5 | 6,143.1 |
| Node.js | V8 with JIT | 109,940.0 | 40,119.8 | 90,901.9 | 53,616.6 | 21,570.0 | 65.3 | 183.6 | 598.8 |
| Bun | JSC with JIT | 137,830.1 | 47,139.1 | 143,602.4 | 102,067.7 | 67,409.0 | 19.3 | 39.4 | 3,498.2 |

**Cold start.** Each cell shows milliseconds to the first validated
response and PSS in MiB after 50 more requests. Capsid uses the C ABI.
Other stacks use loopback HTTP.

| Startup | 10K | 100K | 1M |
| --- | ---: | ---: | ---: |
| Capsid source | 4.99 / 7.2 | 8.70 / 7.3 | 61.94 / 7.4 |
| Capsid bytecode | 4.26 / 7.0 | 4.52 / 7.3 | 8.10 / 8.7 |
| workerd | 24.04 / 62.7 | 28.30 / 64.4 | 43.55 / 77.3 |
| Deno | 35.97 / 38.5 | 41.03 / 39.1 | 108.21 / 46.0 |
| Node `--jitless` | 79.28 / 60.6 | 78.45 / 61.1 | 106.47 / 75.8 |
| Bun `--jitless` | 9.20 / 16.0 | 14.56 / 16.9 | 56.10 / 27.0 |
| Node.js | 48.52 / 63.5 | 52.98 / 64.0 | 69.35 / 79.3 |
| Bun | 9.01 / 17.5 | 14.29 / 18.4 | 51.11 / 28.7 |

**Copies of one application.** Each copy handles one request for the
cold count or 100 for the warm count. After traffic stops, the test
checks which pools stay within 2 GiB of service PSS. Capsid runs one
process per worker. The workerd cells share a process.

| Pool | Phase | 10K | 100K | 1M |
| --- | --- | ---: | ---: | ---: |
| **Capsid** workers | cold | 1,137 | 1,123 | 1,031 |
| **Capsid** workers | warm | 1,106 | 1,094 | 1,007 |
| workerd cells | cold | 859 | 743 | 340 |
| workerd cells | warm | 563 | 505 | 267 |

<sub>The measurements use a local Release/LTO build on WSL2 (i5-12400F, CPUs 0–3)
with the debugger off. [See the measured commit and binary versions](docs/reference/benchmarks.md#latest-accepted-record-capsid-perf-lane-v4).</sub>

</details>

[Methodology](docs/reference/benchmarks.md) · [Spec](bench/SPEC.md) · [Archive replay](perf-site/README.md#restore-and-independently-check-an-existing-point) · [Interactive charts ↗](https://rowanellis-113.github.io/capsid/)

## WebSocket &amp; Streaming Stability

One worker delivered 18,000 SSE events over 30 minutes. Its PSS fell
568 KiB between minutes 1 and 30. With 32 WebSockets open, the Host used
49 file descriptors and returned to 17 after close. The
[stability results](docs/reference/benchmarks.md#websocket-and-sse-stability)
include the first echo run and all five repeats.

<a href="https://rowanellis-113.github.io/capsid/#stability">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/reference/assets/readme-stability-dark.svg" />
    <source media="(prefers-color-scheme: light)" srcset="docs/reference/assets/readme-stability-light.svg" />
    <img alt="Capsid Long-Lived WebSocket and SSE Stability" src="docs/reference/assets/readme-stability-light.svg" width="100%" />
  </picture>
</a>

[Raw receipt](docs/data/stability-v070.json) · [SSE soak test](tests/test_long_stream_sse_managed.mjs) · [WebSocket soak test](tests/test_long_stream_ws_managed.mjs) · [Interactive timeline ↗](https://rowanellis-113.github.io/capsid/#stability)

## Trusted Bindings

Keep a key in a Host-installed Binding and give the app a method that
uses it. The [signer example](docs/guides/use-binding-rpc-v2.md#1-create-the-files)
exposes `vault` as `env.VAULT`. The app receives only the authentication tag.

```js
export default {
  async fetch(request, env) {
    const text = await request.text();
    const sig = await env.VAULT.sign(text);
    return Response.json({ sig });
  },
};
```

Each Binding runs in a separate QuickJS heap inside the worker. Workers
without Bindings skip the RPC bridge at startup.

[Run the signer](docs/guides/use-binding-rpc-v2.md#2-run-the-signer) · [Streams and remote objects](examples/binding-rpc-v2/README.md) · [Permissions](docs/reference/security/binding-permissions.md)

## Architecture & C/C++ Embedding

The Host routes requests. The runtime starts each worker and checks its
sandbox at READY. Embedders can ship a separate
`capsid-worker` or [spawn their own executable as the worker](docs/design/runtime/worker-sunk-cross-platform-sandbox.md).
Both paths support the native strict sandbox.

```mermaid
flowchart LR
    Client["HTTP / SSE / WS"] <--> Router["capsid-host<br/>Router & Elastic Pool"]
    subgraph Worker["Worker process (platform sandbox)"]
        direction TB
        AppHeap["App Heap<br/>QuickJS-Turbo · 0 JIT"] <-->|"Binding RPC v2"| BindingHeap["Optional Trusted<br/>Binding Heap"]
    end
    Policy["Host policy &amp; limits"] -.-> Worker
    Router <-->|"FetchRPC v4"| AppHeap
```

The v0.7.0 SDK uses C ABI v8. Link `libcapsid_runtime` and include
`<capsid/runtime.h>` for C or `<capsid/runtime.hpp>` for C++.
Use this example inside your [server startup function](docs/reference/embedding-api.md).

```cpp
#include <capsid/runtime.hpp>

capsid::CapabilityPolicyBuilder policy;
policy.application_identity("tenant-a/webhook");
policy.allow_module("capsid:uuid");

capsid_worker_config config;
capsid_worker_config_init(&config);
config.worker_path = "/usr/local/bin/capsid-worker";
config.strict_sandbox = 1;
config.capability_policy = &policy.descriptor();

capsid::Worker worker(config);
```

<details>
<summary>Security defaults &amp; 12 built-in <code>capsid:*</code> modules</summary>

- **Strict mode.** `strict_sandbox` is off by default in the C API. Check that `CAPSID_EVENT_READY.flags` contains the sandbox features required by the deployment. Use `CAPSID_SANDBOX_FEATURE_PLATFORM_STRICT_BASE` with v0.7.0 headers.
- **Deny-by-default:** When `egress_policy == NULL` and `capability_policy->net_policy == NULL`, all egress Fetch requests are denied. `tjs:*` modules cannot be enabled through configuration. Load only trusted bytecode built for the matching worker.
- **Resource &amp; policy modules:** `capsid:env`, `capsid:fs`, `capsid:stdio`, `capsid:storage`, `capsid:system`, `capsid:permissions`
- **Utility modules:** `capsid:assert`, `capsid:getopts`, `capsid:hashing`, `capsid:ipaddr`, `capsid:utils`, `capsid:uuid`

</details>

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
