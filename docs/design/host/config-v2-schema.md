# Config v2 Schema and Local Development CLI

> **Status**: Shipped in `v0.4.x`–`v0.7.0` (introduced in `v0.3.2-beta.1`; worker resource-limit precedence and enforcement updated in `v0.4.2`; `capsid/app-v3`, `request.tailTimeout`, `bindings.<id>.envName`, and `--inspect*` / `--artifact-mode` local CLI flags delivered in `v0.5.0`–`v0.5.1`; `permissions.engine` `eval`/`wasm` added in `v0.6.0`; `compatibility.{date, flags}`, `defaults.compatibility`, `maximums.compatibility.allowedFlags`, and `--compat-flag` added in `v0.7.0`). This document defines the `capsid/host-v2`, `capsid/app-v2`, and `capsid/app-v3` schemas, field ownership, units, inheritance, and the managed-isomorphic local CLI (`capsid-host --app-dir`).
> **Companion docs**: [Elastic pools and tenant memory budgets](elastic-pools.md) · [Host configuration reference](../../reference/host-configuration.md) · [v0.3.2 acceptance record](../../history/v0.3.2/README.md) · [Release status](../../reference/release-status.md).

---

## Contents

- [1. Problems in the earlier configuration and CLI](#section-1)
- [2. Field ownership, units and inheritance](#section-2)
- [3. Minimal and full configuration examples](#section-3)
- [4. Capacity scopes and Host field reference](#section-4)
- [5. Use the managed package layout locally](#section-5)

---

## 1. Problems in the earlier configuration and CLI <a id="section-1"></a>

A review of `src/host/config.cc`, `src/host/host_config_model.cc`, `src/host/policy_compiler.cc` and `src/host/main.cc` identified six problems in v1 and the transitional v2 model.

| Problem | Evidence in the implementation | Operational impact |
| --- | --- | --- |
| 1. Accepted settings had no effect | The parsers accepted `worker.pidsMax`, `capacity.startupsConcurrent`, `capacity.workerMemoryCommitTotal`, `capacity.queuedRequestsTotal` and `capacity.queuedHeaderBytesTotal` without a consumer. The schema accepted `recovery.restartBackoff.stableReset`, but `host_config_model.cc` hard-coded `60000`. Only `defaults.request.timeout` reached the policy compiler out of 13 exposed defaults. | Operators could configure `defaults.pool.queueRequests` or `defaults.worker.memoryMax` and silently receive no protection. |
| 2. Internal tuning exposed as configuration | WebSocket exposed seven buffer and handshake parameters (`reassemblyBudgetBytes`, `sendBudgetBytes`, `perChannelQueueBytes`, `channelQueueBytesTotal`, `pendingDialsTotal`, `dialTimeoutMs`, `closeTimeoutMs`). Rollout exposed `activationSurgeWorkers` (default `0` blocked rollout at capacity). Recovery exposed `restartBackoff.*` and `replacementsConcurrentPerApp`. The only accepted `admin.mode` was `"0600"`. | Operators had to understand internal state machines to configure a service. |
| 3. Inconsistent units and types | `timeout`, `queueTimeout` and `listeners[].limits.streamIdleTimeout` took strings such as `"60s"`. Adjacent `request.{streamIdleTimeoutMs, writeTimeoutMs}` and `channels.*TimeoutMs` required integers such as `60000`. Most sizes used `"16MiB"`, while `channels.*Bytes` required `16777216` and `headerBytes` expected `"32KiB"`. App `fetch.allow` and Binding `net.allow` used incompatible target syntax. | Equivalent quantities needed different representations. A unit mistake could prevent loading the configuration. |
| 4. Versioned field lists diverged | `kHostMembers` (`capsid/host-v1`) included top-level `channels`. When `bindingsRoot` was added to `kHostV2Members` (`capsid/host-v2`), `channels` was omitted. | One Host configuration could not enable Bindings and set long-lived channel limits together. |
| 5. Fixed pools and platform-specific settings | The fixed pool required both `minReady` and `maxWorkers` and enforced equality. `worker.processAddressSpace` was Linux-specific and macOS rejected a manifest that supplied it. | A single pool size required two settings. Application manifests were difficult to share across platforms. |
| 6. Local and managed deployment diverged | A local Hello World required 12 arguments. The CLI split `single-worker` and `static-pool`, required `/@capsid/<app>/` for a single application, and duplicated JSON settings through 36 arguments while ignoring `capsid.json#pool`. | An application that ran with local overrides could fail in managed deployment. |

---

## 2. Field ownership, units and inheritance <a id="section-2"></a>

### 2.1 Configuration ownership

```text
┌────────────────────────────────────────────────────────────────────────────┐
│ [1] Host environment:   paths | admin | isolation | trustedBytecodeKeys    │
│                         listeners | recovery                               │
├────────────────────────────────────────────────────────────────────────────┤
│ [2] Machine capacity:   capacity.{workersTotal, channelsTotal,             │
│                                   maxChannelMessageSize, channelIdleTimeout}│
├────────────────────────────────────────────────────────────────────────────┤
│ [3] Per-app policy:     permissions (intersection of grants + union of       │
│                         engine.deny)                                         │
│                         defaults.{worker, request, pool}                   │
│                         maximums.{worker, request, pool} (hard ceilings)   │
├────────────────────────────────────────────────────────────────────────────┤
│ [4] Application:        entry | permissions | bindings | healthCheck       │
│     (capsid.json)       worker | request | pool (inherit omitted fields)   │
└────────────────────────────────────────────────────────────────────────────┘
```

### 2.2 Field changes

| Old setting | Config v2 design |
| --- | --- |
| Six unused fields (`pidsMax`, `workerMemoryCommitTotal`, `queuedRequestsTotal`, `queuedHeaderBytesTotal`, `startupsConcurrent`, `stableReset`) | Remove them. Test that every field the schema accepts has a consumer. |
| `admin.mode` (only valid value `"0600"`) | Remove it. The Host enforces `0600` and checks for the same UID with `SO_PEERCRED`. |
| `applicationsRoot`, `stateRoot`, `secretRootTemplate`, `bindingsRoot` | Group the four paths under `paths.{applications, state, secrets, bindings}`. |
| Required `listeners[].{publicScheme, publicAuthority}` | Replace both with optional `publicOrigin`, for example `"https://apps.example.com"`. The default is `"http://<tcp>"`. |
| `capacity.activationSurgeWorkers` | Automatically reserve `max(2, workersTotal * 25%)` temporary overlap slots during a blue-green rollout. |
| Seven WebSocket settings (`reassemblyBudget`, `sendBudget`, `perChannelQueue`, `channelQueue`, `pendingDials`, `dialTimeout`, `closeTimeout`) | Derive internal buffer ratios and timeouts from protocol defaults. Expose `channelsTotal`, `maxChannelMessageSize` and `channelIdleTimeout`, including in `host-v2`. |
| `recovery.restartBackoff.*` and `replacementsConcurrentPerApp` | Use exponential backoff (`100ms..10s`, `10%` jitter, reset after `60s` of stability), with serial replacement per application. Expose `crashBudget` and `healthCheck`. |
| `pool.queueHeaderBytes` | Remove it. Queued headers are bounded by `listeners[].limits.headerSize × pool.queueRequests`. |
| `request.{maxStreamingInflightPerWorker, streamIdleTimeoutMs, writeTimeoutMs}` | Move slow-connection and stream protection to `listeners[].limits`. Keep `timeout` and `maxInflight` in the application request settings. |
| `worker.processAddressSpace` | Remove it from the cross-platform `capsid.json`. In Linux managed mode with `isolation.cgroupRoot`, per-worker `worker.memoryMax` and shared tenant `tenancy.*.hardMemory` enforce physical memory via cgroup v2 `memory.max` (and when a delegated leaf enforces `memoryMax > 256MiB`, the Managed Host lifts the SDK's implicit 256 MiB `RLIMIT_AS` guard so the worker can use its full cgroup budget); on Windows, `LocalDevHost` wires finite `worker.memoryMax` to the Job Object process commit limit (preserving the 256 MiB SDK default when omitted); on macOS, a finite memory budget is checked against the worker physical footprint while JS heap and `RLIMIT_NOFILE` remain enforced. |
| Required equal `pool.{minReady, maxWorkers}` | Phase 1 uses the optional fixed-size `pool.workers`, falling back to `defaults.pool.workers ?? 1`. |

### 2.3 Units and inheritance

1. **Use one representation for each quantity.**
   - Durations use strings such as `"100ms"`, `"5s"` and `"1m"`. Remove bare `*Ms` integers.
   - Sizes use strings such as `"32KiB"`, `"256MiB"` and `"2GiB"`. Remove bare `*Bytes` integers.
   - Host `permissions.fetchTargets`, App `permissions.fetch.allow` and App `bindings.<id>.permissions.net.allow` share the `<host>[:<p1>[,<p2>...]]` parser. It accepts exact names, `*.` wildcards, IPv4/IPv6 literals and CIDR prefixes. Explicit ports are decimal numbers from 1 to 65535. Use a comma-separated list for multiple ports. An installed `capsid/binding-v1` manifest grants one explicit port per target. The compiler checks each requested Binding port against these grants and emits one Worker rule per authorized endpoint.
2. **Use the same fields in Host defaults, Host maximums and the application manifest.**
   `capsid/app-v2` shares 11 leaf fields with Host `defaults` / `maximums` under `{ worker, request, pool }` (`worker.{memoryMax, jsHeap, fileDescriptors}`, `request.{timeout, maxInflight}`, and `pool.{workers, minReady, maxWorkers, idleTimeout, queueRequests, queueTimeout}`), and `capsid/app-v3` adds the 12th shared leaf field `request.tailTimeout` (`0ms..30s`). Resolve each field in this order:

   $$\text{effective}(f) = \text{app}(f) \;\text{??}\; \text{host.defaults}(f) \;\text{??}\; \text{builtin}(f)$$

   At startup require $\text{host.defaults}(f) \le \text{host.maximums}(f)$. Reject deployment if an explicit `app(f)` exceeds `host.maximums(f)`. When the application omits `worker.jsHeap`, `worker.fileDescriptors`, or (`capsid/app-v3`) `request.tailTimeout` and `host.defaults` omits it, clamp the built-in default (`64MiB` / `64` / `30s`) to the field's Host maximum. For `worker.memoryMax` (which has no built-in numeric default), fall back from `app` → `host.defaults` → `host.maximums` → omitted (`0`), keeping `memoryMax` independent of `worker.jsHeap`.
   After resolving inheritance, every finite `worker.memoryMax` must accommodate the resolved `worker.jsHeap` (rejecting a 32 MiB budget combined with an inherited 64 MiB heap), `worker.jsHeap` must fit `INT_MAX`, and `worker.fileDescriptors` must lie in `4..UINT32_MAX`.

---

## 3. Minimal and full configuration examples <a id="section-3"></a>

### 3.1 Minimal configuration

#### Minimal `host.json`
```json
{
  "apiVersion": "capsid/host-v2",
  "paths": {
    "applications": "/srv/capsid/applications",
    "state": "/srv/capsid/state",
    "secrets": "/srv/capsid/secrets/{application}"
  },
  "admin": {
    "unix": "/run/capsid/admin.sock"
  },
  "listeners": [
    {
      "name": "public",
      "tcp": "0.0.0.0:8080",
      "routing": {
        "mode": "path"
      }
    }
  ]
}
```

#### Minimal `capsid.json` (`capsid/app-v3` on `v0.5.0+`, or `capsid/app-v2` on `v0.4.x` / `v0.5.x`)
```json
{
  "apiVersion": "capsid/app-v3"
}
```

### 3.2 Configuration using every supported field

#### Full `host.json`
```json
{
  "apiVersion": "capsid/host-v2",
  "paths": {
    "applications": "/srv/capsid/applications",
    "state": "/srv/capsid/state",
    "secrets": "/srv/capsid/secrets/{application}",
    "bindings": "/etc/capsid/bindings"
  },
  "admin": {
    "unix": "/run/capsid/admin.sock"
  },
  "isolation": {
    "mode": "strict",
    "required": [
      "cgroup-v2"
    ],
    "cgroupRoot": "/sys/fs/cgroup/capsid"
  },
  "trustedBytecodeKeys": {
    "2026-11": "/etc/capsid/keys/ed25519-2026-11.pub"
  },
  "listeners": [
    {
      "name": "public",
      "tcp": "0.0.0.0:8080",
      "publicOrigin": "https://apps.example.com",
      "trusted": false,
      "routing": {
        "mode": "subdomain",
        "suffix": ".apps.example.com"
      },
      "limits": {
        "connections": 512,
        "headerSize": "32KiB",
        "headerTimeout": "5s",
        "bodyIdleTimeout": "30s",
        "streamIdleTimeout": "60s",
        "writeTimeout": "10s",
        "channels": 128
      },
      "cors": {
        "allowedOrigins": [
          "https://dev.example.com"
        ],
        "allowedMethods": [
          "GET",
          "POST",
          "OPTIONS"
        ],
        "allowedHeaders": [
          "content-type",
          "capsid-app",
          "access-token"
        ],
        "allowCredentials": false,
        "maxAge": "86400s"
      }
    }
  ],
  "permissions": {
    "modules": [
      "capsid:env",
      "capsid:fs",
      "capsid:storage",
      "capsid:stdio"
    ],
    "environmentNames": [
      "APP_MODE",
      "DATABASE_*"
    ],
    "fsReadRoots": [
      "/srv/capsid/config"
    ],
    "fetchTargets": [
      "api.example.com:443",
      "metrics.example.com:443"
    ],
    "storageNamespaces": [
      "session"
    ],
    "stdioStreams": [
      "stdout",
      "stderr"
    ],
    "engine": {
      "deny": [
        "eval",
        "wasm"
      ]
    }
  },
  "defaults": {
    "worker": {
      "memoryMax": "256MiB",
      "jsHeap": "64MiB",
      "fileDescriptors": 64
    },
    "request": {
      "timeout": "5s",
      "tailTimeout": "15s",
      "maxInflight": 64
    },
    "pool": {
      "workers": 2,
      "queueRequests": 256,
      "queueTimeout": "10s"
    },
    "compatibility": {
      "date": "2026-12-01",
      "flags": [
        "nodejs_compat"
      ]
    }
  },
  "maximums": {
    "worker": {
      "memoryMax": "512MiB",
      "jsHeap": "256MiB",
      "fileDescriptors": 256
    },
    "request": {
      "timeout": "30s",
      "tailTimeout": "30s",
      "maxInflight": 128
    },
    "pool": {
      "workers": 16,
      "queueRequests": 1024,
      "queueTimeout": "30s"
    },
    "compatibility": {
      "allowedFlags": [
        "nodejs_compat",
        "service_worker_syntax"
      ]
    }
  },
  "capacity": {
    "workersTotal": 64,
    "memory": "2GiB",
    "channelsTotal": 1024,
    "maxChannelMessageSize": "1MiB",
    "channelIdleTimeout": "60s"
  },
  "tenancy": {
    "defaultQuota": {
      "maxWorkers": 16,
      "hardMemory": "512MiB"
    },
    "overrides": {
      "vip-acme": {
        "maxWorkers": 32,
        "minSoftMemory": "256MiB",
        "hardMemory": "1GiB"
      }
    }
  },
  "recovery": {
    "crashBudget": {
      "maxEvents": 5,
      "window": "60s"
    },
    "healthCheck": {
      "interval": "30s",
      "failures": 3
    }
  }
}
```

#### Full `capsid.json` (`capsid/app-v3`)
```json
{
  "apiVersion": "capsid/app-v3",
  "entry": "bundle.mjs",
  "permissions": {
    "modules": [
      "capsid:env",
      "capsid:fs",
      "capsid:storage",
      "capsid:stdio"
    ],
    "env": {
      "APP_MODE": {
        "value": "production"
      },
      "DATABASE_URL": {
        "valueFrom": "db-url"
      }
    },
    "fs": {
      "read": {
        "allow": [
          "/srv/capsid/config"
        ],
        "deny": [
          "/srv/capsid/config/private.json"
        ]
      }
    },
    "fetch": {
      "allow": [
        "api.example.com:443",
        "metrics.example.com:443"
      ]
    },
    "storage": {
      "namespaces": [
        "session"
      ]
    },
    "stdio": [
      "stdout",
      "stderr"
    ],
    "engine": {
      "deny": [
        "eval",
        "wasm"
      ]
    }
  },
  "bindings": {
    "redis": {
      "envName": "REDIS",
      "permissions": {
        "net": {
          "allow": [
            "10.0.1.15:6379"
          ]
        }
      },
      "config": {
        "keyPrefix": "orders:"
      },
      "secrets": {
        "password": {
          "valueFrom": "redis-password"
        }
      }
    }
  },
  "worker": {
    "memoryMax": "256MiB",
    "jsHeap": "64MiB",
    "fileDescriptors": 64
  },
  "request": {
    "timeout": "5s",
    "tailTimeout": "15s",
    "maxInflight": 64
  },
  "pool": {
    "workers": 2,
    "queueRequests": 256,
    "queueTimeout": "10s"
  },
  "healthCheck": {
    "path": "/health",
    "timeout": "2s"
  }
}
```

#### `permissions.engine` composition and schema boundary

- **Structure and allowed values**: `permissions.engine` is an optional object containing `deny`, an array of unique operation strings drawn from `["eval", "wasm"]`. Omitting `permissions.engine` (or setting `"deny": []`) leaves dynamic JavaScript string compilation (`eval`, `new Function`, and generator/async function constructors) and dynamic interpreted WAMR WebAssembly compilation and validation (`WebAssembly.Module`, `WebAssembly.compile`, `WebAssembly.instantiate(bytes)`, `WebAssembly.compileStreaming`, `WebAssembly.instantiateStreaming`, and `WebAssembly.validate`) enabled by default; denying `"wasm"` rejects the five compilation entry points with `WebAssembly.CompileError` and makes `WebAssembly.validate()` return `false` before invoking WAMR.
- **Host/application union rule**: Unlike positive resource grants (`modules`, `environmentNames`, `fsReadRoots`, `fetchTargets`, `storageNamespaces`, and `stdioStreams`), which resolve to the **intersection** of `host.json` and `capsid.json`, `permissions.engine.deny` compiles into `CAPSID_PERMISSION_ENGINE` `DENY` rules by taking the **union** of `host.json#permissions.engine.deny` and `capsid.json#permissions.engine.deny`. An application cannot re-enable an operation denied by the Host.
- **Schema version rule**: `permissions.engine` is supported in `capsid/host-v2` (`host.json`) and `capsid/app-v3` (`capsid.json`). Legacy `capsid/app-v2` application manifests reject `permissions.engine` as an unknown field, while Host-level `host.json#permissions.engine.deny` rules still enforce `CAPSID_PERMISSION_ENGINE` denials across all hosted applications (including `capsid/app-v2`).

---

## 4. Capacity scopes and Host field reference <a id="section-4"></a>

### 4.1 Per-application and machine-wide worker limits

In managed mode, one `capsid-host` hosts several applications. Size individual pools and the machine-wide process budget separately.

```text
Host capacity.workersTotal = 64 (maximum total worker processes)
 ├── orders:  capsid.json sets pool.workers = 2
 ├── payment: capsid.json omits pool and inherits host defaults.pool.workers = 2
 ├── search:  capsid.json sets pool.workers = 12, below host maximums.pool.workers = 16
 └── Slots available to other deployments: 64 - (2 + 2 + 12) = 48
```

| Setting | Scope | Effect |
| --- | --- | --- |
| `capsid.json` → `pool.workers` | One application | Number of worker processes requested by the application. |
| `host.json` → `defaults.pool.workers` | Per-application default | Allocation when the application omits `pool.workers`. |
| `host.json` → `maximums.pool.workers` | Per-application ceiling | Prevent a single pool from consuming the whole machine. |
| `host.json` → `capacity.workersTotal` | All applications on the Host | Reject a deployment that would take the sum of `pool.workers` above this limit. |

### 4.2 Host v2 field reference

| Section | Fields | Required | Default | Purpose |
| --- | --- | --- | --- | --- |
| `paths` | `applications` / `state` / `secrets` / `bindings` | First three | `bindings`: empty | Application packages, persistent state, secret path template containing `{application}`, and optional Binding plugins. |
| `admin` | `unix` | Yes | — | Local administration socket. The Host enforces mode `0600` and same-UID access. |
| `isolation` | `mode` / `required` / `cgroupRoot` | | `mode: "strict"` | Linux production sandbox mode, required kernel features and delegated cgroup root. |
| `trustedBytecodeKeys` | `<keyId>: <path>` | | `{}` | Maps signing key IDs to Ed25519 public keys for verifying precompiled bytecode. |
| `listeners[]` | `name` / `tcp` / `publicOrigin` / `trusted` / `routing` / `limits` / `cors` | `name`, `tcp`, `routing.mode` | `publicOrigin: "http://<tcp>"`, `trusted: false` | Ingress address and public origin, routing (`path`, `subdomain`, `header`, `single`; optional `routing.header`), slow-connection and concurrency limits, and gateway CORS (`allowedOrigins`, `allowedMethods`, `allowedHeaders`, `allowCredentials`, `maxAge`; wildcard `"*"` emits cache-consistent `Access-Control-Allow-Origin: *` without `Vary: Origin`, while exact allowlists stamp `Vary: Origin` across worker and Host-synthesized responses). |
| `permissions` | `modules` / `environmentNames` / `fsReadRoots` / `fetchTargets` / `storageNamespaces` / `stdioStreams` / `engine.deny` | | Resource grants empty (deny all); `engine.deny`: `[]` (allow `eval` and `wasm`) | Machine-wide grant ceiling and engine operation deny list (`["eval", "wasm"]`). Positive grants resolve to `host.json` ∩ `capsid.json`; `engine.deny` resolves to `host.json` ∪ `capsid.json` (`CAPSID_PERMISSION_ENGINE` `DENY`; app-side `permissions.engine` requires `capsid/app-v3`). |
| `defaults` / `maximums` | `worker.{memoryMax, jsHeap, fileDescriptors}`, `request.{timeout, tailTimeout, maxInflight}`, `pool.{workers, minReady, maxWorkers, idleTimeout, queueRequests, queueTimeout}`, `compatibility.{date, flags}` (`defaults` only) / `compatibility.{allowedFlags, maxDate}` (`maximums` only) | | Built-in defaults (`tailTimeout`: `30s`, `0ms..30s` for `capsid/app-v3`; `compatibility`: empty) / omitted = unlimited (`0` internally; explicit `0` in JSON is rejected for positive ceilings) | Per-application defaults and hard ceilings (`compatibility` applies only to `capsid/app-v3`; `capsid/app-v2` remains frozen without compatibility flags). |
| `capacity` | `workersTotal` / `memory` / `channelsTotal` / `maxChannelMessageSize` / `channelIdleTimeout` | | `1` / disabled / `1024` / `"1MiB"` / `"60s"` | Limits total resident workers, Host memory budget/watermarks, WebSocket channels and message size, and sets the channel idle timeout. |
| `tenancy` | `defaultQuota.{maxWorkers, minSoftMemory, hardMemory}` / `overrides.<tenant>` | | Disabled (per-app defaults) | Optional multi-tenant worker count and soft/hard memory quotas. |
| `recovery` | `crashBudget.{maxEvents, window}` / `healthCheck.{interval, failures}` | | 5 events per 60s / 30s and 3 failures | Crash quarantine threshold and active health-check interval and failure threshold. |

---

## 5. Use the managed package layout locally <a id="section-5"></a>

### 5.1 Run the managed application package locally

On Linux, macOS and Windows, the local Host mounts a version directory that can also be deployed in managed mode. Reading application settings from its manifest prevents a deployment from depending on development-only CLI overrides.

1. **Package layout and validation**
   The local directory (for example, `./dist/`) and the deployed directory `<paths.applications>/<app>/<version>/` share one layout and the same validation rules.
   ```text
   ./dist/
     ├── capsid.json     (capsid/app-v3 or capsid/app-v2 application manifest)
     └── bundle.mjs      (self-contained ESM bundle, unless capsid.json#entry specifies another file)
   ```
   The manifest specifies the entry point, permissions, Bindings, memory limits, timeouts, concurrency, `pool.workers` and health checks. Remove the 36 CLI arguments that duplicated these settings.

2. **One local mode replaces the 12-argument invocation.**
   - `single-worker` is the `workers == 1` case of `static-pool`.
   - By default, find the matching `capsid-worker` beside `capsid-host`.
   - Mount at `/` by default. The worker sees the same `request.url` path it would after the managed gateway strips `/@capsid/<app>/`. Local development does not require `--application`.
   - The remaining switches supply the local equivalent of the Host environment.

   | Local CLI argument | Default | Managed counterpart |
   | --- | --- | --- |
   | `--app-dir <dir>` | `.` (working directory) | Version directory using the managed package layout. |
   | `--app <id>` | `"local"` | Application ID used in routing, metrics, and logs. |
   | `--listen <ip:port>` | `127.0.0.1:8080` | Local counterpart of `listeners[].tcp`. |
   | `--host-config <path>` | Empty | Optional `capsid/host-v2` file for exercising Host ceilings, listener routing, and CORS locally. |
   | `--worker <path>` | Sibling `capsid-worker` | Explicit path to the `capsid-worker` binary. |
   | `--secrets-dir <dir>` | Empty | Supplies the single-app `paths.secrets` directory for testing `valueFrom`. |
   | `--bindings-dir <dir>` | Empty | Supplies the `paths.bindings` plugin directory for testing `bindings`. |
   | `--workers <n>` | `capsid.json#pool.workers` (default `1`, max `256`) | Temporary concurrency override for local load tests. |
   | `--strict-sandbox` | Optional `on`/`off` on Linux, automatically `off` on macOS/Windows | Exercise Linux production sandboxing locally. |
| `--compat-flag <flag>` | Empty (repeatable: `nodejs_compat`, `service_worker_syntax`) | Local counterpart of `capsid.json#compatibility.flags` (requires `capsid/app-v3`; rejected on frozen `capsid/app-v2`). |
   | `--artifact-mode` / `--bytecode-version` | `source` / `"local"` | Select `source`, `auto`, or `bytecode` loading and the attested version segment locally. |
   | `--inspect*` | Disabled (requires `CAPSID_ENABLE_DEBUGGER=ON` and `workers == 1`) | Loopback single-worker CDP debugging (`--inspect`, `--inspect-brk`, `--inspect-wait`, `--inspect-bindings`, `--inspect-brk-binding`, `--inspector-ready-fd`, `--inspect-attach-timeout-ms`). |
   | `--ready-fd` / `--stop-fd` | Optional in interactive terminals | Readiness and shutdown signalling for test harnesses and parent supervisors. |
   | `-h`, `--help` / `-V`, `--version` | — | Print CLI usage or `capsid-host` build version and exit `0`. |

   **Local command before and after the change**
   ```sh
   # Earlier CLI: 12 required arguments and the /@capsid/hello/ route prefix.
   capsid-host --mode single-worker --worker "$CAPSID_BIN/capsid-worker" \
     --source-bundle ./bundle.mjs --source-name "file://$PWD/bundle.mjs" \
     --application hello --listen 127.0.0.1:8080 --routing path \
     --public-scheme http --public-authority 127.0.0.1:8080 \
     --request-timeout-ms 5000 --strict-sandbox off --ready-fd 1 --capsid-json ./capsid.json

   # Config v2: run the same version directory that will be deployed in managed mode.
   capsid-host --app-dir ./dist
   ```
