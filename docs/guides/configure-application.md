# Configure an application

Put a UTF-8 `capsid.json` beside the application's self-contained ESM bundle. Local startup and managed deployment both require the manifest. Choose the schema version matching your Capsid release to run `bundle.mjs` with no module or network grants:

- **Native Module Worker (`capsid/app-v3`, recommended):**

```json
{
  "apiVersion": "capsid/app-v3"
}
```

- **Legacy single-argument handler (`capsid/app-v2`, `fetch(request)` only):**

```json
{
  "apiVersion": "capsid/app-v2"
}
```

The v3 schema keeps the v2 resource limits and adds three options.

- `request.tailTimeout` sets how long `waitUntil()` work can continue after
  the response. Set `"0s"` to disable it. The Host rejects explicit values
  above 30 seconds or `maximums.request.tailTimeout`. When omitted, the
  timeout inherits `defaults.request.tailTimeout` or 30 seconds, capped by
  the Host maximum.
- `bindings.<id>.envName` names a Binding in the frozen `env` passed to
  `fetch(request, env, ctx)`. Both local and managed Hosts also expose
  `permissions.env` there without requiring the `capsid:env` module.
- `compatibility` selects optional APIs in v0.7.0. Use `nodejs_compat` for
  Node built-ins or `service_worker_syntax` for global fetch listeners.
  The v2 schema rejects both the field and the local `--compat-flag` option.

See the [Module Worker runtime](../design/runtime/module-worker-runtime.md)
and [example application](../../examples/module-worker/README.md).

Use `entry` to select another bundle in the package. The Host rejects duplicate keys, unknown fields and unsupported schema versions. To start the application locally, run `capsid-host --app-dir .`. See [Run an application](run-application.md#run-the-local-host).

## Node.js compatibility

For a v0.7.0 build, enable Node APIs in `capsid.json`.

```json
{
  "apiVersion": "capsid/app-v3",
  "compatibility": { "flags": ["nodejs_compat"] }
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

Set `worker.jsHeap` and `worker.memoryMax` with size units, and `worker.fileDescriptors` with an integer count (`4..4294967295`, built-in `64`). For `worker.jsHeap` (`64MiB` built-in) and `worker.fileDescriptors` (`64` built-in), resolution follows App → Host default → built-in default clamped down to the Host maximum. For `worker.memoryMax`, resolution follows App → Host default → Host maximum → omitted (`0`), remaining independent of `worker.jsHeap`. Whenever `worker.memoryMax` is finite, it must be at least the resolved `worker.jsHeap` (including an inherited `64MiB` heap), and `worker.jsHeap` must not exceed `INT_MAX`. On delegated Linux, `worker.memoryMax` enforces the worker cgroup leaf's `memory.max` (lifting the SDK's implicit `256MiB` `RLIMIT_AS` guard when `memoryMax > 256MiB`); on non-delegated Linux, the `256MiB` `RLIMIT_AS` guard remains active; on Windows, finite `worker.memoryMax` configures the Job Object commit limit (preserving the `256MiB` SDK default when omitted, and `fileDescriptors` sets a worker handle quota); on macOS, the worker checks its physical footprint against a configured memory limit and enforces `jsHeap` and `RLIMIT_NOFILE`. Set `request.timeout` with a duration and `request.maxInflight` with a count per worker (built-in `30s` and `64`), and in `capsid/app-v3` optionally set `request.tailTimeout` (`0ms..30s`; `"0s"` disables `ctx.waitUntil` tail extension, and omitting it falls back to Host `defaults.request.tailTimeout` or built-in `30s` clamped to `maximums.request.tailTimeout`). Deployment rejects any explicit application setting above its Host ceiling. See [platform resource limits](../design/host/platform-resource-limits.md).

Use `pool.workers` for a fixed fleet, or set `pool.minReady` and `pool.maxWorkers` for an elastic fleet. An application that can start cold can request `minReady: 0`. `pool.queueRequests` bounds queued requests and `pool.queueTimeout` bounds their wait. The listener owns the stream-idle and write deadlines. [Config v2 field reference](../design/host/config-v2-schema.md#section-4)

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

```sh
# 1. Put capsid.json and the bundle into the version directory (app id: starts with
#    a lowercase letter/digit, [a-z0-9._-], ≤63 chars; version id: starts with an
#    ASCII letter/digit, [A-Za-z0-9._-], ≤128 chars, cannot contain "..")
mkdir -p /srv/capsid/applications/orders/v2
cp capsid.json bundle.mjs /srv/capsid/applications/orders/v2/

# 2. Deploy through the Admin API (Unix socket, same euid as the Host; blue-green:
#    prewarm + health check, atomic switch, failure keeps the old version)
curl --unix-socket /run/capsid/admin.sock \
  -X POST http://localhost/v1/deploy \
  -H 'Content-Type: application/json' \
  -d '{"app":"orders","version":"v2"}'

# 3. Check that exact returned operation, within a finite client deadline
operation_id='replace-with-the-returned-operationId'
curl --unix-socket /run/capsid/admin.sock \
  "http://localhost/v1/operations/${operation_id}"
# Require the matching version and state=active before the first expected request.
# A failed state/deadline is a failure, not a reason to repeat the deploy POST.
```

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
