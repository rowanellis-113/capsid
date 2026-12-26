# Host and application configuration

For one local app, start with the [three-file walkthrough](../guides/configure-application.md#run-the-example).
For a managed service that hosts versioned apps on Linux, macOS or Windows, use
the [managed setup](#startup-and-operations) below. Both modes accept the same
application package.

## Host modes

| | Local development | Managed service |
| --- | --- | --- |
| Platforms | Linux, macOS, Windows | Linux, macOS, Windows |
| Start | `workerlet --app-dir ./app` | `workerlet --mode managed --host-config ./host-managed.json --worker /opt/workerlet/bin/workerlet-core` |
| App location | One directory with `workerlet.json` and a bundle | `paths.applications/<app>/<version>/` |
| Host policy | Optional `--host-config` with one listener | Required, enforced on deploy and recovery |
| Route to the sample app | `/ping` with `single` | `/@workerlet/orders/ping` with `path` |
| Change a version | Restart the local Host | Deploy through the Admin socket |
| Readiness &amp; stop hooks | `--ready-fd`, `--stop-fd` | `--ready-fd`, `--stop-fd`, `SIGTERM`/`SIGINT` or Windows console control events |

### Local options

The Host looks for `workerlet-core` beside its own executable. Run
`workerlet --help` for the complete list.

| Option | When to use it |
| --- | --- |
| `--listen 127.0.0.1:8080` | Set the local address or override the configured listener. |
| `--app orders` | Give the app a local ID. The default is `local`. |
| `--host-config ./host.json` | Apply permissions, defaults and limits. Use [the local template](../../examples/configuration/host.json). |
| `--workers 2` | Run a fixed pool within the Host ceiling. |
| `--secrets-dir ./secrets` and `--bindings-dir ./bindings` | Supply local secret files and installed Binding packages. |
| `--strict-sandbox on` | Enable [native worker restrictions](platform-support.md#strict-sandbox) on Linux, macOS or Windows. A local Host file alone does not turn them on. |
| `--compat-flag nodejs_compat` | Add a v3 compatibility flag. Repeat for `service_worker_syntax`. Host limits still apply. |
| `--inspect on` | Attach a [debugger](../design/debugger/single-worker-cdp.md) to one worker in a debugger build. |
| `--ready-fd 1` | Print the startup record to stdout. |

### Local bytecode compilation

Use `--artifact-mode source` to run source directly. With no active signed
bytecode and no inspector, `--artifact-mode auto` can precompile a bundle
once for the pool. The default selects this optimization for multiple
workers and sources from 4 KiB through 16 MiB. The Host runs an isolated
compiler with a 10-second deadline and shares a read-only mapping across
workers. See [bytecode selection](../guides/configure-application.md#trusted-bytecode-selection-and-artifactjson)
for signing, `--bytecode-version` and the managed Host cache.

| Local strict setting | Linux app worker | Linux compiler |
| --- | --- | --- |
| Omitted | Off | Strict |
| `--strict-sandbox on` | Strict | Strict |
| `--strict-sandbox off` | Off | Best-effort Landlock and seccomp. Resource limits and descriptor cleanup still apply. |

macOS and Windows require strict isolation for local precompilation.
If compilation or source mapping fails, the Host loads the original
source. Look for a `startup` warning with `result=fallback` and
`stage=bytecode_compile` or `stage=source_mapping`.

## host.json

This [portable managed template](../../examples/configuration/host-managed.json)
runs unmodified across Linux, macOS, and Windows when paired with `--data-dir <root>`
(or use explicit host paths as shown in the
[macOS](../../examples/configuration/host-managed-macos.json) and
[Windows](../../examples/configuration/host-managed-windows.json) templates).
`workerlet v0.7.2` adopts the single-version clean-cut schema triad:
`workerlet/host-v3` (`host.json`), `workerlet/app-v4` (`workerlet.json`), and
`workerlet/binding-v2` (`manifest.json`), rejecting prior schema versions at
`/apiVersion`.

- **Portable host topology (`--data-dir`)**: When `--mode managed` receives
  `--data-dir <root>`, omitted `paths.applications`, `paths.state`,
  `paths.secrets`, and `admin.unix` default to `<root>/applications`,
  `<root>/state`, `<root>/secrets/{application}`, and `<root>/run/admin.sock`
  (explicit `host.json` fields override individual defaults; `paths.bindings`
  stays explicit opt-in; bare filenames in `trustedBytecodeKeys` resolve
  strictly inside `<root>/keys/`). On Windows, explicit paths and `--data-dir`
  must be canonical drive-letter absolute paths (`C:\...` or `C:/...`; UNC
  shares, `\\?\`, `\\.\`, and drive-relative paths are rejected).
- **Cross-platform isolation (`isolation.required` & `isolation.{linux,macos,windows}`)**:
  Top-level `isolation.required` accepts portable security guarantees
  (`platform-strict`, `fs-isolation`, `syscall-filter`, `process-containment`)
  that expand per OS via `platform_strict_base_features(inspector_enabled)`, as
  well as canonical OS mechanism tokens (`rlimits`, `no_new_privs`, `seccomp`,
  `landlock`, `cgroup_v2`, `user_namespace`, `mount_namespace`,
  `ipc_namespace`, `uts_namespace`, `seatbelt`, `job_object`,
  `restricted_token`, `mitigations`). Top-level mechanism tokens unsupported on
  the running OS fail closed at startup. OS-specific controls such as
  `isolation.linux.cgroupRoot` and `isolation.{linux,macos,windows}.required`
  are schema-validated on every platform (using canonical POSIX paths for
  `cgroupRoot`) and activated only on the matching OS without perturbing
  `policy_digest` on other platforms.

```json
{
  "apiVersion": "workerlet/host-v3",
  "listeners": [
    {
      "name": "public",
      "tcp": "127.0.0.1:8080",
      "routing": {
        "mode": "path"
      }
    }
  ],
  "isolation": {
    "mode": "strict",
    "required": ["platform-strict", "fs-isolation", "syscall-filter"]
  },
  "capacity": {
    "workersTotal": 8
  },
  "permissions": {
    "environmentNames": ["APP_ENV"]
  },
  "defaults": {
    "worker": {
      "memoryMax": "64MiB"
    },
    "request": {
      "timeout": "3s"
    }
  },
  "maximums": {
    "worker": {
      "memoryMax": "128MiB",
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

### How Host settings affect an app

| Change | Edit in `host.json` | Check in `workerlet.json` |
| --- | --- | --- |
| Serve another address | `listeners[].tcp`, `publicOrigin` and `routing` | No app change |
| Allow access to a resource | `permissions` | Request the matching grant under `permissions` |
| Set a worker budget | `defaults.worker` and `maximums.worker` | `worker.jsHeap` must fit the effective `worker.memoryMax` |
| Limit work after a response | `maximums.request.tailTimeout` | `request.tailTimeout` ranges from 0 to 30s |
| Enable Node.js or fetch events | `defaults.compatibility.flags` and `maximums.compatibility.allowedFlags` | Set `compatibility.flags` explicitly or use `[]` to opt out |
| Disable dynamic code | `permissions.engine.deny` | App denials add restrictions. A Host Wasm denial also applies to Bindings. |

The Host rejects a default or app value above a maximum. A heap limit alone
does not set the OS memory budget. See the [field reference](../design/host/config-v2-schema.md#section-4)
for machine capacity, tenant budgets and [per-field defaults](../design/host/config-v2-schema.md#section-2).

When [sizing a pool](../design/host/elastic-pools.md#size-a-pool), count
every live worker across all apps. The [independent app test](benchmarks.md#independent-application-density)
includes the Host and runs one worker per app. If your apps use more
workers, measure that layout under your own traffic.

## workerlet.json

Every app needs a manifest. Save this as `workerlet.json` beside `bundle.mjs`.

```json
{
  "apiVersion": "workerlet/app-v3"
}
```

The Host passes declared environment values and
Bindings to `fetch(request, env, ctx)`. Legacy `workerlet/app-v2` handlers
receive only the request.

- [Write the manifest and match Host permissions](../guides/configure-application.md#match-permissions).
- [Set worker, request and pool limits](../guides/configure-application.md#resource-limits-timeouts-and-queues).
- [Use Node.js APIs or global fetch listeners](../guides/use-nodejs-compat.md).
- [Install a Binding and name it on `env`](../guides/configure-application.md#trusted-bindings-bindingsid).

## Secret files

After substituting `{application}` in `paths.secrets`, the result is the secret
directory for that app; the key id referenced by `valueFrom` is the file name inside
that directory:

```sh
# The source is an operator-provided private file; never paste live secrets into shell history.
install -d -m 0700 /srv/workerlet/secrets/orders
install -m 0600 /path/to/private/db-url /srv/workerlet/secrets/orders/db-url
```

- Key id grammar `[A-Za-z0-9._-]`, no `..`, has a length limit;
- Secret files must be regular files (symlinks are rejected); size/ctime are verified
  before and after reading, and modification in between fails; values enter an
  immutable worker environment snapshot (exposed via `workerlet:env` when authorized,
  and on the frozen `env` argument in `workerlet/app-v3`), never the worker OS process environment.

## Startup and operations

### Prepare a managed service

Use a fresh service directory and a Host account with matching
`workerlet` and `workerlet-core` binaries on its PATH. Have the operator
provision the applications, state, secrets and runtime socket directories
with owner-only permissions (mode `0700` on Linux/macOS; protected allowlist
NTFS DACL granting access only to the Host user, `SYSTEM` and `Administrators`
on Windows). Committed generations are stored on disk under colon-free
`state/apps/<app>/generations/sha256-<64-hex>/` across all three platforms,
while `active.json` and the Admin API keep the logical `"sha256:<64-hex>"`
generation digest. Pass `--ready-fd` to receive a `"1\n"` readiness line after
recovery and listener bind, and `--stop-fd` (or `SIGTERM`/`SIGINT` / Windows
console control events) for graceful shutdown and socket cleanup. Run the
Linux commands below as the Host account from
[`examples/configuration`](../../examples/configuration) (or adapt
[`host-managed-macos.json`](../../examples/configuration/host-managed-macos.json) /
[`host-managed-windows.json`](../../examples/configuration/host-managed-windows.json)
and use `curl.exe --unix-socket` on Windows):

The managed Host discovers app directories when it starts. Create
`orders/v2` **before** launching the Host. It also checks the state root
and the secrets parent even if the app has no secrets.

```sh
umask 077
install -d -m 0700 /srv/workerlet/applications /srv/workerlet/applications/orders \
  /srv/workerlet/applications/orders/v2 /srv/workerlet/state \
  /srv/workerlet/secrets /srv/workerlet/secrets/orders
install -m 0600 app/workerlet.json app/bundle.mjs /srv/workerlet/applications/orders/v2/
install -m 0600 host-managed.json /srv/workerlet/host.json
workerlet --mode managed --host-config /srv/workerlet/host.json \
  --worker "$(command -v workerlet-core)"
```

Use regular files and real directories owned by the Host user. The Host
rejects group or other access to the applications, state and secrets roots.
Keep the configuration under 1 MiB. For production, review
[Linux isolation](security/linux-sandbox.md) and [tenant budgets](../design/host/elastic-pools.md)
before granting access to untrusted code.

### Deploy and verify

In a second terminal as the same user, submit the app and version once.
The Unix socket accepts `app`, `version` and an optional `tenant` (defaults
to the app ID). The response uses `application` for the app ID.

```sh
curl -fsS --unix-socket /run/workerlet/admin.sock http://localhost/v1/deploy \
  -H 'Content-Type: application/json' -d '{"app":"orders","version":"v2"}'
```

HTTP 202 means the operation is queued. Copy the returned `operationId`.
Check that operation until its `state` is `active` and its `version` is
`v2`. Stop on `failed` or when your deployment deadline expires. Inspect
the operation and Host logs before submitting another deployment.

```sh
operation_id='replace-with-the-returned-operationId'
curl -fsS --unix-socket /run/workerlet/admin.sock \
  "http://localhost/v1/operations/${operation_id}"
```

Now verify the actual response. The path router removes `/@workerlet/orders`
before passing the URL to the handler.

```sh
curl -fsS http://127.0.0.1:8080/@workerlet/orders/ping
# {"env":"demo","path":"/ping"}
```

### Inspect the service

```sh
curl --unix-socket /run/workerlet/admin.sock http://localhost/v1/apps/orders
curl --unix-socket /run/workerlet/admin.sock http://localhost/metrics
```

To retire an app, explicitly request `POST /v1/apps/orders/retire` over the
Admin socket. Deleting its directory does not perform this operation.

All endpoint responses are bounded JSON/text; unknown paths return 404, non-deploy
requests with a body return 400, wrong methods return 405, and unauthorized peers
return 403. The HTTP/1 transport accepts fragmented headers and fixed-length or
chunked request bodies, and sends one response with `Connection: close`.
Header and decoded-body ceilings default to 64 KiB each; header and body phase
deadlines do not restart on each fragment. Pending wire metadata is bounded by
`max(max_header_bytes, 4096)` bytes, including unfinished chunk extensions.
Invalid framing returns 400 without dispatch; header/body limit violations
return 431/413 respectively.

## Request routing

The `routing` object defines `mode`, `suffix`, and optional `header`; `mode`
supports four values:

| mode | App source | Constraint |
| --- | --- | --- |
| `path` | The `/@workerlet/<app>/` prefix in the URL | Strip the routing prefix, then hand the path to the worker |
| `subdomain` | The single DNS label before `suffix` in the Host | `suffix` must be a valid, portless domain starting with a dot, such as `.apps.example.com` |
| `header` | The sole configured routing header (default `workerlet-app`) | The listener must explicitly set `trusted: true`; duplicate or invalid App IDs are rejected |
| `single` | Single-application local Host mount at `/` | For local single-app serving (`workerlet --app-dir`); managed mode rejects `single` when `single_app` is unset |

Each mode requires exactly one valid Host header. `path`, `header`, and `single`
use the listener's `publicOrigin` to construct the worker-visible URL. For
subdomain routing the Host uses the selected scheme, extracted application and
configured suffix. In `header` mode, `routing.header` customizes the routing
header name (lowercased at parse time, defaulting to `workerlet-app` when omitted;
if `header` is omitted and `suffix` is set, `suffix` is used as a fallback).

`trusted: true` is an explicit declaration of a security boundary in front of the
listener, not TLS, authentication, or a firewall automatically established by workerlet.
Before enabling header routing, deployers must ensure that only a controlled reverse
proxy or trusted source can reach the listener, and that the proxy removes or
overwrites the configured routing header (`workerlet-app` by default) carried by external requests. The typical approach is binding
to loopback/controlled internal network addresses with network ACLs; simply setting
`trusted: true` after exposing the listener to the public Internet is not safe. A
header listener with `trusted: false` fails closed before bind; path and subdomain
routing do not require that declaration.

External reverse proxies (nginx/Caddy/Envoy) handle TLS/H2 termination and external
path, Host, or header mapping. To exercise a managed listener's routing policy
locally, provide it through `--host-config`.

## Listener CORS

The optional `listeners[].cors` object makes the listener itself answer
browser CORS preflights — **before routing** — and stamp the matched
`Access-Control-Allow-Origin` on every response the listener serves. It is an
edge/trust-boundary concern, exactly like `trusted`, and exists because a
preflight can never carry the header-routing control field: the custom header
is precisely what the preflight asks about, so without listener-level CORS
header routing is unreachable from any CORS-enforcing browser client.

| Field | Required | Description |
| --- | --- | --- |
| `allowedOrigins` | ✓ | `"*"` (any origin) or exact `http(s)://host[:port]` origins; `"*"` cannot be mixed with exact entries; scheme/host matching is ASCII case-insensitive |
| `allowedMethods` | ✓ | HTTP method tokens; matched case-insensitively |
| `allowedHeaders` | ✓ | Header names; matched case-insensitively |
| `maxAge` | | Preflight cache lifetime (`Access-Control-Max-Age`); omitted = no caching hint |
| `allowCredentials` | | Boolean; emits `Access-Control-Allow-Credentials: true` on both preflight and actual responses for exact allowed origins; rejected when `allowedOrigins` contains `"*"` |

Semantics:

- `OPTIONS` with `Origin` and `Access-Control-Request-Method` is a preflight:
  the listener answers it itself. Origin, requested method and every requested
  header must match the config; a match is `204` with
  `Access-Control-Allow-Origin` (literal `"*"` for wildcard configs or the
  matched exact origin), `Allow-Methods`, `Allow-Headers`, optional
  `Access-Control-Allow-Credentials: true` (exact origins with
  `allowCredentials: true`), `Vary: Origin` (for non-wildcard configs), and the
  optional `Max-Age`. A mismatch is `403` with `Vary: Origin` (when `Origin` was
  present) and **no** `Access-Control-Allow-*` field — the browser reports the
  CORS failure and no CORS decision leaks.
- Any other request records whether its `Origin` is allowed; both response
  paths (Host-synthesized and worker responses) are then normalized by the
  listener. When `cors` is configured the listener owns the
  `Access-Control-Allow-Origin` field: an App-supplied value is removed and
  replaced with literal `"*"` (wildcard — emitted consistently on every
  non-preflight response, with or without `Origin`, so shared caches never
  store two incompatible representations for the same public URL) or the
  matched Origin (exact-origin allowed requests) or removed entirely
  (disallowed/absent Origin on exact-origin configs), so the Host allow-list
  cannot be bypassed by App headers and wildcard configs never reflect
  arbitrary unvalidated `Origin` strings. `Access-Control-Allow-Credentials`
  is likewise strictly Host-owned when `cors` is configured: the listener emits
  `Access-Control-Allow-Credentials: true` if and only if
  `allowCredentials: true` for an exact allowed origin, and always strips any
  App-supplied `Access-Control-Allow-Credentials` header (including when
  `allowCredentials` is `false` or omitted, or when `allowedOrigins` is `"*"`
  or the request `Origin` is disallowed/absent), so an untrusted application
  cannot smuggle credentialed CORS past listener policy. Wildcard `"*"` omits
  `Vary: Origin` on `204` preflights and all non-preflight responses; for
  non-wildcard (exact-origin) configs, `Vary` is merged token-wise with `Origin`
  across every worker response and Host-synthesized response (such as `404`/`503`,
  including when `Origin` is absent or disallowed), so an App-supplied
  `Vary: Accept-Encoding` or cached unauthenticated error cannot suppress the
  required `Vary: Origin`.
- A duplicate `Origin` header is malformed control input and is rejected
  with `400` before routing.
- An `OPTIONS` without the preflight fields is not a preflight and routes
  normally (the App may handle it).
- Absent `cors`, nothing changes: the App owns CORS entirely.
