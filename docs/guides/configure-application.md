# Configure an application

Start with **`capsid.json`** next to your bundle. Add **`host.json`** when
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

From a checkout with `capsid-host` and `capsid-worker` on your PATH, run the
[configuration example](../../examples/configuration). To use your own directory,
create the three UTF-8 files shown below with the same layout.

```text
examples/configuration/
  app/
    bundle.mjs
    capsid.json
  host.json
  host-managed.json
```

```sh
cd examples/configuration
capsid-host --app-dir ./app --host-config ./host.json --ready-fd 1
```

When the Host reports ready, use another terminal.

```sh
curl -fsS http://127.0.0.1:8081/ping
# {"env":"demo","path":"/ping"}
```

Stop the Host with Ctrl+C before restarting it after edits. To try the
same package without a Host policy, run `capsid-host --app-dir ./app`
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

Save [`app/capsid.json`](../../examples/configuration/app/capsid.json).
The app asks for one worker with a 32 MiB JS heap, up to 16 concurrent requests
and a five-second deadline per request.

```json
{
  "apiVersion": "capsid/app-v3",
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

**Try changing the timeout.** The app's `5s` overrides the Host default
of `3s`. Remove `request.timeout` to inherit `3s`. Set it to `11s` and the
Host rejects startup with `request timeout exceeds the Host maximum`.
Restore `5s` before continuing.

For multiple applications, use [`host-managed.json`](../../examples/configuration/host-managed.json)
and follow the [Linux deployment steps](../reference/host-configuration.md#startup-and-operations).
That listener uses path routing, so the same request becomes
`http://127.0.0.1:8080/@capsid/orders/ping` for the app named `orders`.

## Match permissions

With a Host policy, each app grant must fit its Host allowlist. The Host
allowlist alone gives no app access. Match both sides before restarting.

| To allow | In `capsid.json` | In `host.json` |
| --- | --- | --- |
| Read `env.APP_ENV` | `permissions.env.APP_ENV.value` or `valueFrom` | Include `APP_ENV` in `permissions.environmentNames` |
| Fetch an HTTPS endpoint | `permissions.fetch.allow` | Include the host and port in `permissions.fetchTargets` |
| Import `capsid:fs` | `permissions.modules` | Include `capsid:fs` in `permissions.modules` |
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

Add `compatibility` to the v3 manifest. The legacy `capsid/app-v2` schema
supports `fetch(request)` only and rejects compatibility flags.

```json
{
  "apiVersion": "capsid/app-v3",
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

For every `capsid:` module the app `import`s, you must list it here, otherwise
the import fails directly (`module is not authorized`):

```json
{
  "permissions": {
    "modules": [
      "capsid:env",
      "capsid:fs",
      "capsid:storage",
      "capsid:stdio"
    ]
  }
}
```

Available modules are listed in the
[Modules and Permissions Reference](../reference/security/module-permissions.md). Rules:

- Only public `capsid:*` names are accepted; writing `tjs:*` or `tjs:internal/*`
  is **directly rejected** — these are permanently forbidden, not open items;
- Pure utility modules (`capsid:assert`, `capsid:hashing`, etc.) must also be
  listed individually;
- Standard `fetch()` does not go through this section — outbound networking uses
  `permissions.fetch` below.

## Environment variables (`permissions.env`)

The environment variables the app reads **come only from here** (the worker
process environment is cleared). There are two sources, **exactly one of which
must be chosen**:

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

`capsid:fs` can only read, not write. `allow` is the authorization root, and
`deny` takes precedence over `allow`:

```json
{
  "permissions": {
    "fs": {
      "read": {
        "allow": [
          "/srv/capsid/config"
        ],
        "deny": [
          "/srv/capsid/config/private.json"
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

Controls application Fetch egress; the Host-mediated outbound WebSocket/v4
path also uses effective application egress authority. It does not expose a raw
socket or listener. The syntax is `host` or
`host:p1,p2` (port list):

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
  `capsid:stdio` only emits bounded stdout/stderr log events and never touches
  real fds. A parsed `stdin` grant does not implement a stdin API.

## Dynamic JavaScript and WebAssembly restrictions (`permissions.engine`)

In `capsid/app-v3` (and at the Host ceiling layer in `capsid/host-v2`), dynamic JavaScript code generation (`eval("...")`, `new Function(...)`, `GeneratorFunction`, `AsyncFunction`, `AsyncGeneratorFunction`) and dynamic WebAssembly compilation (`new WebAssembly.Module`, `WebAssembly.compile*`, `WebAssembly.instantiate*`) are **allowed by default** so frameworks such as Elysia AOT work out of the box without JIT RWX memory. Operators or applications that require strict `workerd`-style dynamic-code denial can explicitly block `"eval"`, `"wasm"`, or both:

```json
{
  "apiVersion": "capsid/app-v3",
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

- Denying `"eval"` throws `EvalError` on string `eval(...)` and dynamic `Function` constructors (prior to argument `ToString` coercion per ECMA-262 §20.2.1.1.1, while non-string `eval(x)` still returns `x` per ECMA-262 §19.2.1.1);
- Denying `"wasm"` throws or rejects with `WebAssembly.CompileError`;
- Host-level `permissions.engine.deny` in `host.json` unions with application-level `permissions.engine.deny` during policy compilation.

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

For an **elastic pool**, replace the fixed pool in `capsid.json` with this one.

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
  "apiVersion": "capsid/app-v3",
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

Each requested target must fit the Host's egress ceiling. For `bindings.<id>.permissions.net.allow`, every requested port must also be granted by the installed Binding's manifest. The application can use one comma-separated list for ports granted by separate manifest entries. For outbound WebSocket connections, `permissions.fetch.allow` governs the allowed `ws://` / `wss://` host and port targets; see [Use WebSockets](use-websockets.md).

## Trusted Bindings (`bindings.<id>`)

Declare Host-installed `capsid/binding-v1` packages under `bindings`, keyed
directly by their Binding ID (matching the directory name under `--bindings-dir`
or `paths.bindings` and the User import `capsid:binding/<id>`; in `capsid/app-v3`,
each declared Binding is also mounted on `env` under its optional `envName` or
`<id>`):

```json
{
  "apiVersion": "capsid/app-v3",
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

- `envName` (`capsid/app-v3` only, optional): mounts the frozen Binding facade at
  `env.<envName>` (`[A-Za-z_][A-Za-z0-9_]*`, `<= 256` bytes, forbidding `"__proto__"`,
  and disjoint from `permissions.env` keys and other effective Binding names;
  defaults to `<id>` when omitted; rejected in `capsid/app-v2`);
- `config` is an opaque JSON object (up to 256 KiB) deeply frozen inside the
  Binding Runtime;
- `secrets` accepts only `{"valueFrom":"<secret-key>"}` references resolved from
  `--secrets-dir` or `paths.secrets`; inline secret literals are rejected;
- `permissions` (`net`, `fs`, `env`, `stdio`) may only narrow the Binding
  manifest maximum; omitting a class denies it;
- Bindings execute over **Binding RPC v2** with fair
  scheduling, 3-tier quotas, bidirectional credit-based streams, controlled
  `Request`/`Response` proxies, and `RpcTarget` remote object handles;
- in managed production (`capsid/host-v2`), Binding packages and secrets are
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

At managed deployment time, the Host checks the version directory for the
optional bytecode triplet `bundle.qjsb`, `bytecode.json`, and `bytecode.sig`
alongside `capsid.json` and the source bundle (`bundle.mjs` or `entry`):

```sh
# Compile the module bytecode and signing payload using the exact frozen
# sourceName URI expected by the Managed Host:
capsid-bytecode-compile \
  --source /srv/capsid/applications/orders/v2/bundle.mjs \
  --source-name "file://orders/v2/bundle.qjsb" \
  --application orders \
  --version v2 \
  --key-id release-key-1 \
  --bytecode-out /srv/capsid/applications/orders/v2/bundle.qjsb \
  --attestation-out /srv/capsid/applications/orders/v2/bytecode.json \
  --signing-message-out /tmp/orders-v2-message.bin

# Sign /tmp/orders-v2-message.bin offline with the Ed25519 key matching
# key-id in host.json (trustedBytecodeKeys) and write the raw 64-byte
# signature to /srv/capsid/applications/orders/v2/bytecode.sig.
```

The three bytecode files are **all-or-nothing**. Each committed generation
records the chosen artifact and any fallback reason in its `artifact.json`
(`selected`, `sourceName`, `attestationDigest`, and optional `reason`):

| Version directory contents | Deployment outcome | Committed `artifact.json` |
| --- | --- | --- |
| Source only (`capsid.json` + source bundle, no bytecode files) | Succeeds using source | `selected: "source"`, `attestationDigest: ""` (no `reason`) |
| Matching signed triplet (`bundle.qjsb` + `bytecode.json` + valid `bytecode.sig` with matching `compatibilityId` and `sourceName`) | Succeeds using trusted bytecode | `selected: "trusted-bytecode"`, `attestationDigest: "<sha256>"` (no `reason`) |
| Provenance-valid triplet with a different `compatibilityId` and source bundle present | Succeeds via automatic source fallback (retaining attestation identity) | `selected: "source"`, `attestationDigest: "<sha256>"`, `reason: "compatibility-mismatch"` |
| Invalid signature, unknown/revoked key, source/bytecode hash mismatch, wrong claim, or incomplete triplet | Rejected fail-closed; the previously active version continues serving | No new generation committed |

When a committed generation uses `selected: "source"` (`4 KiB..16 MiB`), the Linux Managed Host pre-compiles an internal `CPBCAC02`-framed `bundle.cache.qjsb` sidecar inside the generation directory (authenticated with a process-ephemeral 256-bit RAM-only HMAC-SHA256 key and verified against the runtime `compatibilityId`, `bundle.bin` SHA-256, `CommittedBundleMeta` for both `bundle.bin` and `bundle.cache.qjsb`, and `sourceName`) and shares one generation-scoped sealed read-only `memfd` (`CAPSID_PROTOCOL_DESCRIPTOR_VERSION_3`) across active workers so every worker executes pre-compiled bytecode while remaining immune to on-disk `bundle.bin` truncation or overwrite (`0` persistent Host FDs once idle or scaled to zero). On Host restart or binary upgrade (`compatibilityId` or ephemeral HMAC key rotation), recovery automatically rebuilds `bundle.cache.qjsb` atomically from the verified `bundle.bin` inside the pure-compute compile sandbox, falling back cleanly to `bundle.bin` if recompilation or write fails. In `LocalDevHost` (`capsid-host --app-dir`), `--artifact-mode auto` — or omitting `--artifact-mode` when `workers > 1`, the source bundle is `4 KiB..16 MiB`, and `--inspect*` is disabled — performs the same one-shot sandboxed `capsid-worker --compile-module` compilation and read-only borrowed source sharing across Linux, macOS, and Windows (use `--artifact-mode source` to opt out).
