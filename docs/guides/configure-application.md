# Configure an application

Start with **`workerlet.json`** next to your bundle. Add **`host.json`** when
you want to set the listener, restrict what apps may request or run several
apps on Linux. The local Host only reads that file when you pass `--host-config`.

| What you want to change | Where to set it |
| --- | --- |
| Port or public URL | Local `--listen` or Host `listeners[].tcp` and `publicOrigin` |
| Entry file and Node.js APIs | App `entry` and [`compatibility.flags`](#nodejs-compatibility) |
| Environment, modules or outbound requests | App `permissions` and the corresponding Host [allowlists](#match-permissions) |
| Heap, timeout, concurrency or worker count | App `worker`, `request` and `pool`, subject to Host `maximums` |
| Strict sandbox | Local `--strict-sandbox on` or the [Linux managed Host](../reference/host-configuration.md#startup-and-operations) |

## Run the example

From a checkout with `workerlet` and `workerlet-core` on your PATH, run the
[configuration example](../../examples/configuration). To use your own directory,
create the three UTF-8 files shown below with the same layout.

```text
examples/configuration/
  app/
    bundle.mjs
    workerlet.json
  host.json
  host-managed.json
```

```sh
cd examples/configuration
workerlet --app-dir ./app --host-config ./host.json --ready-fd 1
```

When the Host reports ready, use another terminal.

```sh
curl -fsS http://127.0.0.1:8081/ping
# {"env":"demo","path":"/ping"}
```

Stop the Host with Ctrl+C before restarting it after edits. To try the
same package without a Host policy, run `workerlet --app-dir ./app`
and request `http://127.0.0.1:8080/ping`. The local Host now uses the default
port and lets the trusted app request its own grants.

### Write the handler

Save [`app/bundle.mjs`](../../examples/configuration/app/bundle.mjs).
The second argument receives the values you declare in the manifest.

```js
export default {
  fetch(request, env) {
    return Response.json({
      env: env.APP_ENV,
      path: new URL(request.url).pathname,
    });
  },
};
```

### Set application requirements

Save [`app/workerlet.json`](../../examples/configuration/app/workerlet.json).
The app asks for one worker with a 32 MiB JS heap, up to 16 concurrent requests
and a five-second deadline per request.

```json
{
  "apiVersion": "workerlet/app-v4",
  "permissions": {
    "env": {
      "APP_ENV": {
        "value": "demo"
      }
    }
  },
  "worker": {
    "jsHeap": "32MiB"
  },
  "request": {
    "timeout": "5s",
    "maxInflight": 16
  },
  "pool": {
    "workers": 1
  }
}
```

For an app that needs no grants or custom limits, keep only `apiVersion`.
The default entry is `bundle.mjs`. Use
`entry` to select a different bundle within the package.

### Set Host policy

Save [`host.json`](../../examples/configuration/host.json) outside the app.
The Host listens on port 8081 and sends every path to one app. Use exactly
one listener in local mode. An explicit `--listen` overrides its address.

```json
{
  "apiVersion": "workerlet/host-v3",
  "paths": {
    "applications": "/srv/workerlet/applications",
    "state": "/srv/workerlet/state",
    "secrets": "/srv/workerlet/secrets/{application}"
  },
  "admin": {
    "unix": "/run/workerlet/admin.sock"
  },
  "listeners": [
    {
      "name": "local",
      "tcp": "127.0.0.1:8081",
      "routing": {
        "mode": "single"
      }
    }
  ],
  "capacity": {
    "workersTotal": 8
  },
  "permissions": {
    "environmentNames": ["APP_ENV"]
  },
  "defaults": {
    "request": {
      "timeout": "3s"
    }
  },
  "maximums": {
    "worker": {
      "jsHeap": "64MiB"
    },
    "request": {
      "timeout": "10s"
    },
    "pool": {
      "workers": 4
    },
    "compatibility": {
      "allowedFlags": ["nodejs_compat"]
    }
  }
}
```

The schema requires `paths` and `admin.unix` even in local mode. The local
Host loads the package from `--app-dir`, reads secrets from `--secrets-dir`
and leaves the Admin socket closed. You can run this local example without
creating anything under `/srv` or `/run`.

**Check both worker limits.** This Host allows up to four workers per app
(`maximums.pool.workers`) and eight across the Host (`capacity.workersTotal`).
Omitting `capacity.workersTotal` in a Host file leaves a one-worker limit.
Raising only the per-app limit can still produce `pool exceeds the Host worker ceiling`.

These limits count workers. For one app, [compare warm replicas](../reference/benchmarks.md#copies-of-one-application-in-2-gib).
For multiple apps, [measure the whole service under traffic](../reference/benchmarks.md#independent-application-density).
An app can run several workers, and the JS heap is only part of each
worker’s memory.

**Try changing the timeout.** The app's `5s` overrides the Host default
of `3s`. Remove `request.timeout` to inherit `3s`. Set it to `11s` and the
Host rejects startup with `request timeout exceeds the Host maximum`.
Restore `5s` before continuing.

For multiple applications, use [`host-managed.json`](../../examples/configuration/host-managed.json)
and follow the [Linux deployment steps](../reference/host-configuration.md#startup-and-operations).
That listener uses path routing, so the same request becomes
`http://127.0.0.1:8080/@workerlet/orders/ping` for the app named `orders`.

## Match permissions

With a Host policy, each app grant must fit its Host allowlist. The Host
allowlist alone gives no app access. Match both sides before restarting.

| To allow | In `workerlet.json` | In `host.json` |
| --- | --- | --- |
| Read `env.APP_ENV` | `permissions.env.APP_ENV.value` or `valueFrom` | Include `APP_ENV` in `permissions.environmentNames` |
| Fetch an HTTPS endpoint | `permissions.fetch.allow` | Include the host and port in `permissions.fetchTargets` |
| Import `workerlet:fs` | `permissions.modules` | Include `workerlet:fs` in `permissions.modules` |
| Read files through that module | `permissions.fs.read.allow` | Allow the root in `permissions.fsReadRoots` |
| Enable Node.js APIs | `compatibility.flags` | If set, `maximums.compatibility.allowedFlags` must include `nodejs_compat` |

For example, to allow HTTPS requests to `api.example.com`, add this
field inside the app's `permissions` object.

```json
{
  "fetch": {
    "allow": ["api.example.com:443"]
  }
}
```

Add the corresponding field inside the Host's `permissions` object.

```json
{
  "fetchTargets": ["api.example.com:443"]
}
```

Keep the existing environment settings in both files. Removing `APP_ENV` from the Host list while the app requests it produces
`environment variable not covered by the Host`.

Use regular files owned by the Host account. The parser rejects unknown
fields and duplicate keys. Fix the path in the startup error first. If the
port or permissions seem unchanged, check the `--app-dir` and `--host-config`
arguments and restart the process.

## Node.js compatibility

Add `compatibility` to the v3 manifest. The legacy `workerlet/app-v4` schema
supports `fetch(request)` only and rejects compatibility flags.

```json
{
  "apiVersion": "workerlet/app-v4",
  "compatibility": {
    "flags": ["nodejs_compat"]
  }
}
```

Omit `compatibility.flags` to inherit Host defaults. Use an empty list to
opt out. The Host checks the requested flags against
`maximums.compatibility.allowedFlags`. Local development also accepts
`--compat-flag nodejs_compat`.

The [migration guide](use-nodejs-compat.md) covers both flags, environment
variables and the optional compatibility date. See the
[runtime contracts](../design/runtime/nodejs-compat.md) for isolation rules.

## Module permissions (`permissions.modules`)

List each imported `workerlet:*` module. Missing grants produce
`module is not authorized`.

```json
{
  "permissions": {
    "modules": [
      "workerlet:env",
      "workerlet:fs",
      "workerlet:storage",
      "workerlet:stdio"
    ]
  }
}
```

Include utility modules such as `workerlet:assert` and `workerlet:hashing`.
The Host rejects `tjs:*` imports. Use `permissions.fetch` for outbound
requests. See [module permissions](../reference/security/module-permissions.md)
for the complete list.

## Environment variables (`permissions.env`)

Declare each variable the app needs. Choose exactly one source per name,
either a literal value or a secret file.

```json
{
  "permissions": {
    "env": {
      "APP_MODE": {
        "value": "production"
      },
      "DATABASE_URL": {
        "valueFrom": "db-url"
      }
    }
  }
}
```

- `value`: write a literal value directly;
- `valueFrom`: references a secret file. The key id `db-url` corresponds to the
  regular file under the resolved `paths.secrets` directory. The local Host reads
  application secrets from `--secrets-dir`. [Secret files](../reference/host-configuration.md#secret-files)
- Key name grammar: **starts with a letter or `_`**, and subsequent characters
  may only be letters, digits, or `_` (no `*`, and it cannot start with a
  digit) — `1APP_MODE` and `APP*MODE` are rejected;
- The same key **cannot have both `value` and `valueFrom`**; writing both or
  neither is rejected;
- Environment value sizes are subject to runtime constraints; oversized values
  fail during snapshot compilation.

## Read-only filesystem (`permissions.fs`)

`workerlet:fs` can only read, not write. `allow` is the authorization root, and
`deny` takes precedence over `allow`:

```json
{
  "permissions": {
    "fs": {
      "read": {
        "allow": [
          "/srv/workerlet/config"
        ],
        "deny": [
          "/srv/workerlet/config/private.json"
        ]
      }
    }
  }
}
```

- Paths must be canonical absolute paths; under strict sandbox an authorization
  root cannot be a symlink;
- In managed mode, the root must also appear in host.json's
  `permissions.fsReadRoots`. A local `--host-config` applies the same Host ceiling.

## Outbound network (`permissions.fetch`)

Set `permissions.fetch` for outbound HTTP and WebSockets. Write a host name
or add an explicit list of ports, such as `api.example.com:443,8443`.

```json
{
  "permissions": {
    "fetch": {
      "allow": [
        "api.example.com:443",
        "metrics.example.com:443"
      ]
    }
  }
}
```

- Every request checks the hostname, **every address** returned by DNS
  resolution, and **every redirect**;
- In managed mode, the target must also be allowed by host.json's
  `permissions.fetchTargets`; the local Host also applies these limits when given `--host-config`;
- Omitting this section denies outbound Fetch, `EventSource`, and `WebSocket`. At
  the C API layer, when `config.capability_policy != NULL`,
  `capability_policy->net_policy` is mandatory (`NULL` denies all outbound
  network requests even if `config.egress_policy` is non-NULL) and is
  intersected with `config.egress_policy` whenever `config.egress_policy != NULL`;
  when `config.capability_policy == NULL`, a `NULL` `config.egress_policy`
  denies all outbound requests.

## In-memory storage and logging (`permissions.storage` / `permissions.stdio`)

```json
{
  "permissions": {
    "storage": {
      "namespaces": [
        "session"
      ]
    },
    "stdio": [
      "stdout",
      "stderr"
    ]
  }
}
```

- `storage.namespaces`: accepts only ASCII letters, digits, `_`, `-`, `.`, up to
  128 characters; each namespace has an independent quota and lives only in a
  single worker;
- `stdio`: accepts only the three strings `stdin`/`stdout`/`stderr`;
  `workerlet:stdio` only emits bounded stdout/stderr log events and never touches
  real fds. A parsed `stdin` grant does not implement a stdin API.

## Dynamic JavaScript and WebAssembly restrictions (`permissions.engine`)

workerlet allows dynamic code by default. Elysia's AOT compiler, for example,
uses the `Function` constructor. To disable dynamic JavaScript or WebAssembly
compilation, add one or both entries to `permissions.engine.deny`.

```json
{
  "apiVersion": "workerlet/app-v4",
  "permissions": {
    "engine": {
      "deny": [
        "eval",
        "wasm"
      ]
    }
  }
}
```

The Host combines its deny list with the app's. An app cannot remove a
Host restriction.

- `eval` blocks string evaluation and dynamic function constructors with
  `EvalError`. Non-string `eval(x)` still returns `x`.
- `wasm` blocks dynamic compilation with `WebAssembly.CompileError`.

## Resource limits, timeouts and queues

Use size strings such as `"32MiB"`, durations such as `"500ms"` or `"5s"`,
and integers for counts. These settings apply per app unless noted.

| Setting | Purpose | Default or constraint |
| --- | --- | --- |
| `worker.jsHeap` | QuickJS heap per worker | 64 MiB, capped by the Host maximum. Must fit within a finite `memoryMax` and `INT_MAX`. |
| `worker.memoryMax` | OS memory budget per worker | App value, then Host default, then Host maximum. If all are absent, [platform limits](../design/host/platform-resource-limits.md) still apply. |
| `worker.fileDescriptors` | Descriptor or Windows handle quota | 64, capped by the Host maximum. Range 4–4294967295. |
| `request.timeout` | Request deadline | 30s before Host overrides |
| `request.maxInflight` | Concurrent requests per worker | 64 before Host overrides |
| `request.tailTimeout` | Time for `ctx.waitUntil()` after the response | v3 only, up to 30s. Use `"0s"` to disable tail work. |
| `pool.queueRequests` and `pool.queueTimeout` | Number of waiting requests and how long they may wait | Separate from the worker request deadline |

For a **fixed pool**, set `pool.workers` to the number of workers you need.
Local `--workers 2` overrides the pool with two workers within the Host limit.

For an **elastic pool**, replace the fixed pool in `workerlet.json` with this one.

```json
{
  "pool": {
    "minReady": 0,
    "maxWorkers": 4,
    "idleTimeout": "60s"
  }
}
```

The first request after scale-to-zero pays for worker startup. Set
`minReady` to 1 to keep a worker ready. Combining `workers` with
`minReady`, `maxWorkers` or `idleTimeout` is invalid.

The listener controls stream-idle and write deadlines. See the
[Host field reference](../design/host/config-v2-schema.md#section-4)
for per-app limits and machine-wide capacity.

## Complete example

```json
{
  "apiVersion": "workerlet/app-v4",
  "entry": "bundle.mjs",
  "permissions": {
    "env": {
      "APP_ENV": {
        "value": "production"
      }
    },
    "fetch": {
      "allow": [
        "api.example.com:443,8443"
      ]
    }
  },
  "worker": {
    "jsHeap": "64MiB",
    "memoryMax": "256MiB"
  },
  "request": {
    "timeout": "5s",
    "tailTimeout": "10s",
    "maxInflight": 16
  },
  "pool": {
    "minReady": 1,
    "maxWorkers": 4,
    "queueRequests": 32,
    "queueTimeout": "2s"
  }
}
```

The Host must allow each target. For [outbound WebSockets](use-websockets.md),
list `ws://` or `wss://` targets and ports in `permissions.fetch.allow`.

For `bindings.<id>.permissions.net.allow`, the installed Binding manifest
must grant every port. The app can combine ports from separate manifest
entries into a single comma-separated list.

## Trusted Bindings (`bindings.<id>`)

Declare Host-installed `workerlet/binding-v2` packages under `bindings`, keyed
directly by their Binding ID (matching the directory name under `--bindings-dir`
or `paths.bindings` and the User import `workerlet:binding/<id>`; in `workerlet/app-v4`,
each declared Binding is also mounted on `env` under its optional `envName` or
`<id>`):

```json
{
  "apiVersion": "workerlet/app-v4",
  "entry": "bundle.mjs",
  "bindings": {
    "vault": {
      "envName": "VAULT",
      "config": {
        "namespace": "orders"
      },
      "secrets": {
        "signingKey": {
          "valueFrom": "signing-key"
        }
      }
    }
  }
}
```

- `envName` (`workerlet/app-v4` only, optional): mounts the frozen Binding facade at
  `env.<envName>` (`[A-Za-z_][A-Za-z0-9_]*`, `<= 256` bytes, forbidding `"__proto__"`,
  and disjoint from `permissions.env` keys and other effective Binding names;
  defaults to `<id>` when omitted; rejected in `workerlet/app-v4`);
- `config` is an opaque JSON object (up to 256 KiB) deeply frozen inside the
  Binding Runtime;
- `secrets` accepts only `{"valueFrom":"<secret-key>"}` references resolved from
  `--secrets-dir` or `paths.secrets`; inline secret literals are rejected;
- `permissions` (`net`, `fs`, `env`, `stdio`) may only narrow the Binding
  manifest maximum; omitting a class denies it;
- Bindings execute over **Binding RPC v2** with fair
  scheduling, 3-tier quotas, bidirectional credit-based streams, controlled
  `Request`/`Response` proxies, and `RpcTarget` remote object handles;
- in managed production (`workerlet/host-v3`), Binding packages and secrets are
  installed exclusively by the Host under `paths.bindings` and `paths.secrets`;
  applications may only reference already-installed Binding IDs and narrow
  permissions.

See [Use Binding RPC v2](use-binding-rpc-v2.md),
[examples/module-worker](../../examples/module-worker/README.md),
[examples/binding-rpc-v2](../../examples/binding-rpc-v2/README.md),
[Binding packages and permissions](../design/bindings/architecture-and-sandbox.md), and
[Binding RPC v2 design](../design/bindings/rpc-v2.md).

## Deployment in three steps

1. Put a versioned app package under the managed Host's `paths.applications`.
2. Start the Host and submit the app ID and version over its Admin socket.
3. Wait for that operation to reach `active` and request the routed URL.

Follow the [Linux managed example](../reference/host-configuration.md#startup-and-operations)
for the directory layout, commands and expected response. The example uses
the small app at the top of this page. To deploy the larger manifest above,
also grant the corresponding outbound targets in the Host configuration.

## Trusted bytecode selection and `artifact.json`

Choose the filenames for the Host mode. Both modes need the source bundle
and `workerlet.json`. The signature is a raw 64-byte Ed25519 signature.

| Host mode | Bytecode | Attestation | Signature |
| --- | --- | --- | --- |
| Local (`--app-dir`) | `bundle.qjsb` | `bundle.qjsb.attestation.json` | `bundle.qjsb.sig` |
| Managed | `bundle.qjsb` | `bytecode.json` | `bytecode.sig` |

For a local launch, put all three files in the app directory. Set
`trustedBytecodeKeys` in the file passed to `--host-config`. Use
`--artifact-mode bytecode` to require signed bytecode. Match `--app` and
`--bytecode-version` to the values used when signing. Both default to
`local`, so pass `--source-name file://local/local/bundle.qjsb` to the compiler
with those defaults. If the listener uses path routing, send requests to
`/@workerlet/local/`.

For a managed deployment, put the three files in the version directory.
This example signs version `v2` of the `orders` app.

```sh
# Compile the module bytecode and signing payload using the exact frozen
# sourceName URI expected by the Managed Host:
workerlet-compile \
  --source /srv/workerlet/applications/orders/v2/bundle.mjs \
  --source-name "file://orders/v2/bundle.qjsb" \
  --application orders \
  --version v2 \
  --key-id release-key-1 \
  --bytecode-out /srv/workerlet/applications/orders/v2/bundle.qjsb \
  --attestation-out /srv/workerlet/applications/orders/v2/bytecode.json \
  --signing-message-out /tmp/orders-v2-message.bin

# Sign /tmp/orders-v2-message.bin offline with the Ed25519 key matching
# key-id in host.json (trustedBytecodeKeys) and write the raw 64-byte
# signature to /srv/workerlet/applications/orders/v2/bytecode.sig.
```

The three bytecode files are **all-or-nothing**. Each committed generation
records the chosen artifact and any fallback reason in its `artifact.json`
(`selected`, `sourceName`, `attestationDigest`, and optional `reason`):

| Version directory contents | Deployment outcome | Committed `artifact.json` |
| --- | --- | --- |
| Source only (`workerlet.json` + source bundle, no bytecode files) | Succeeds using source | `selected: "source"`, `attestationDigest: ""` (no `reason`) |
| Matching signed triplet (`bundle.qjsb` + `bytecode.json` + valid `bytecode.sig` with matching `compatibilityId` and `sourceName`) | Succeeds using trusted bytecode | `selected: "trusted-bytecode"`, `attestationDigest: "<sha256>"` (no `reason`) |
| Provenance-valid triplet with a different `compatibilityId` and source bundle present | Succeeds via automatic source fallback (retaining attestation identity) | `selected: "source"`, `attestationDigest: "<sha256>"`, `reason: "compatibility-mismatch"` |
| Invalid signature, unknown/revoked key, source/bytecode hash mismatch, wrong claim, or incomplete triplet | Rejected fail-closed; the previously active version continues serving | No new generation committed |

### Source compilation and caching

When the Host selects source, a Linux managed deployment can still compile
a local cache for bundles from 4 KiB to 16 MiB. Workers share a sealed,
read-only mapping while the generation is active.

The Host checks the cache against the build, source, file identities and a
process-local authentication key. On restart or upgrade it rebuilds
`bundle.cache.qjsb` from verified source. If compilation or storage fails,
the Host can still run that source.

For local development, [artifact mode](../reference/host-configuration.md#local-bytecode-compilation)
controls compilation. Use `--artifact-mode source` to run from source.
