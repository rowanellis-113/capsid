# Host and application configuration

The Capsid Host (`v0.6.2`, Config v2) accepts `capsid/host-v2` in `host.json` and `capsid/app-v3` or `capsid/app-v2` in `capsid.json`. A Binding package has its own `capsid/binding-v1` manifest.

## Host modes

| | Local | Linux managed |
| --- | --- | --- |
| Start | `capsid-host --app-dir ./dist` | `capsid-host --mode managed --host-config /etc/capsid/host.json --worker /opt/capsid/bin/capsid-worker` |
| Application | One package with a required `capsid.json` and bundle | Versioned packages under `paths.applications/<app>/<version>/` |
| Host policy | Optional `--host-config`, with a single configured listener | Required Host configuration, enforced during deployment and recovery |
| Operations | The listener and pool run for the lifetime of the local Host | Admin socket, generation activation, retirement and recovery |

Local mode finds the worker beside the Host by default. Use `--listen` to select a local address, `--app` to set the application ID, `--secrets-dir` or `--bindings-dir` to supply local resources, `--workers` to override the local pool size within its ceiling, `--compat-flag <nodejs_compat|service_worker_syntax>` (repeatable; requires `capsid/app-v3`), `--strict-sandbox <on|off>` on Linux, `--artifact-mode <source|auto|bytecode>` / `--bytecode-version <ver>`, `--ready-fd` / `--stop-fd`, and `-h`/`--help` or `-V`/`--version`. When no signed trusted-bytecode triplet is active and the CDP inspector is disabled, `--artifact-mode auto` (or omitting `--artifact-mode` when the effective `workers > 1` and the source bundle is `4 KiB..16 MiB`) compiles the ESM source bundle once through an isolated, sandboxed `capsid-worker --compile-module` subprocess (`10 s` deadline, zero QuickJS linkage in `capsid-host`) and shares one immutable read-only OS source mapping (`CAPSID_PROTOCOL_DESCRIPTOR_VERSION_3`) across all workers in the pool, falling back cleanly to source on compile failure; pass `--artifact-mode source` explicitly to force raw source loading. In Linux managed mode, source-only deployments (`4 KiB..16 MiB`) likewise pre-compile an HMAC-SHA256-authenticated `CPBCAC02` `bundle.cache.qjsb` sidecar inside the committed generation directory (keyed with a process-ephemeral 256-bit RAM-only key and verified against runtime `compatibilityId`, `bundle.bin` SHA-256, `CommittedBundleMeta` for both files, and `sourceName`) and share one generation-scoped sealed read-only `memfd` across active workers (`0` persistent Host FDs once idle or scaled to zero), automatically rebuilding stale sidecars on recovery or falling back cleanly to `bundle.bin`. When compiled with `-DCAPSID_ENABLE_DEBUGGER=ON` and running a single worker (`workers == 1`), local mode also accepts loopback CDP inspector flags (`--inspect <on|loopback:port>`, `--inspect-brk <on|loopback:port>`, `--inspect-wait <on|loopback:port>`, `--inspect-bindings <off|on|id1,id2>`, `--inspect-brk-binding <id>`, `--inspector-ready-fd <fd>`, `--inspect-attach-timeout-ms <ms>`). See [getting started](../guides/run-application.md#run-the-local-host).

### Local bytecode compilation in `v0.6.2`

On Linux, omitting `--strict-sandbox` keeps the local application workers permissive and requires strict isolation for precompilation. Explicit `on` requires strict isolation for both. Explicit `off` runs the local workers without strict enforcement and makes Landlock and seccomp best-effort for the compiler. The compiler still applies resource limits and closes unrelated file descriptors before executing the worker. macOS and Windows always require strict isolation for local precompilation.

When precompilation or read-only source mapping fails, the local Host loads the original source and emits a single `startup` warning with `result=fallback` and `stage=bytecode_compile` or `stage=source_mapping`. The warning omits compiler output, which can contain application source.

## host.json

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

`paths` names the package, state and secret roots. `admin.unix` selects the management socket. Each listener has its own address, routing policy and limits. `permissions` sets the maximum authority an application may request. The Host applies `defaults` and `maximums` to worker, request and pool settings. `capacity` limits shared resources, while `tenancy` configures tenant budgets. See the [complete examples and field tables](../design/host/config-v2-schema.md#section-3).

For worker resource limits, `compile_policy` resolves each field before worker spawn:
- `worker.memoryMax`: explicit application value → Host `defaults` → Host `maximums` → omitted (`0`), remaining **independent of `worker.jsHeap`** (configuring only `maximums.worker.jsHeap` never sets `memoryMax`).
- `worker.jsHeap` and `worker.fileDescriptors`: explicit application value → Host `defaults` → built-in default (`64 MiB` / `64`), clamped down only when a configured Host maximum is lower than the built-in default.
- Validation rejects `Host default > Host maximum`, `app > Host maximum`, `jsHeap > memoryMax` (whenever `memoryMax` is finite, including inherited `64 MiB`), `jsHeap > INT_MAX`, or `fileDescriptors` outside the inclusive `4..4294967295` (`UINT32_MAX`) range before spawn. See [platform resource limits](../design/host/platform-resource-limits.md) for OS-level enforcement details.
- For `capsid/app-v3` Module Workers, `defaults.request.tailTimeout` and `maximums.request.tailTimeout` configure the Host default and hard ceiling (`0ms..30s`; `"0s"` disables `ctx.waitUntil` tail extension, and `defaults > maximums` fails closed).
- Optional `permissions.engine.deny` (`["eval"]`, `["wasm"]`, or `["eval", "wasm"]`) in `host.json` (`capsid/host-v2`) or `capsid.json` (`capsid/app-v3`) compiles into `CAPSID_PERMISSION_ENGINE` `DENY` rules (host and app deny lists union together; omitting `permissions.engine` leaves dynamic JS evaluation and interpreted WAMR WebAssembly compilation enabled by default). A Host Wasm denial covers application and Binding runtimes. An application-only denial leaves trusted Bindings independent.
- Optional `defaults.compatibility` (`{ date, flags }`) and `maximums.compatibility` (`{ allowedFlags }`) in `host.json` (`capsid/host-v2`) control default and permitted compatibility flags (`"nodejs_compat"`, `"service_worker_syntax"`) for `capsid/app-v3` applications. Frozen `capsid/app-v2` applications never inherit Host `defaults.compatibility.*`. A `capsid/app-v3` application that explicitly declares `"compatibility": { "flags": [] }` opts out of `defaults.compatibility.flags`.

## capsid.json

The application declares its schema (`capsid/app-v2` for single-argument `fetch(request)`, or `capsid/app-v3` for three-argument `fetch(request, env, ctx)` with `ctx.waitUntil()`), entry point, permissions, Bindings, optional `compatibility` (`{ date, flags }` on `capsid/app-v3` only; `date` in `YYYY-MM-DD` up to `2030-12-31`, `flags` subset of `["nodejs_compat", "service_worker_syntax"]`), and per-worker and pool settings. `capsid/app-v3` adds optional `request.tailTimeout` (`0ms..30s`, inheriting Host `defaults.request.tailTimeout` or built-in `30s` clamped to `maximums.request.tailTimeout`; explicit values above `30s` or the Host maximum fail closed), optional `bindings.<id>.envName` (`[A-Za-z_][A-Za-z0-9_]*`, `<= 256` bytes, forbidding `"__proto__"`, defaulting to `<id>` on `env`, up to 64 explicit aliases / `8192` bytes in `kHello`, disjoint from `permissions.env` keys and other effective Binding names), and injects `permissions.env` onto the recursively frozen `env` object without requiring `"capsid:env"` in `permissions.modules`. A missing manifest fails at startup or deployment. A minimal manifest explicitly opts into the defaults. [Application configuration and example](../guides/configure-application.md#complete-example)

## Secret files

After substituting `{application}` in `paths.secrets`, the result is the secret
directory for that app; the key id referenced by `valueFrom` is the file name inside
that directory:

```sh
# The source is an operator-provided private file; never paste live secrets into shell history.
install -d -m 0700 /srv/capsid/secrets/orders
install -m 0600 /path/to/private/db-url /srv/capsid/secrets/orders/db-url
```

- Key id grammar `[A-Za-z0-9._-]`, no `..`, has a length limit;
- Secret files must be regular files (symlinks are rejected); size/ctime are verified
  before and after reading, and modification in between fails; values enter an
  immutable worker environment snapshot (exposed via `capsid:env` when authorized,
  and on the frozen `env` argument in `capsid/app-v3`), never the worker OS process environment.

## Startup and operations

```sh
./build-release/capsid-host --mode managed \
  --host-config /etc/capsid/host.json \
  --worker ./build-release/capsid-worker
```

`--host-config` must be a regular file owned by the Host user (O_NOFOLLOW, euid check,
≤1 MiB, mtime verified before and after reading).

The Admin API only uses a Unix socket (same euid as the Host). A deploy request
requires `app` and `version` and optionally accepts `tenant`. The tenant defaults
to the application ID. The response identifies the app as `application`. Unknown request keys, including `application`, are rejected.

HTTP 202 acknowledges submission, not routing readiness. Query that operation's
`state` and `version` within a finite client deadline; require the matching
operation to reach `active`. A `failed` state or deadline expiry is a failure,
not a reason to repeat the deploy POST. A Host READY record or on-disk
active App status alone does not prove that this version is serving requests.
When validating rollout, check the matching terminal operation and then the
expected data-plane response without concealing failures through retries.

```sh
# Deploy (blue-green: staging/warm-up/health check first, atomic switch, old version kept on failure)
curl --unix-socket /run/capsid/admin.sock \
  -X POST http://localhost/v1/deploy \
  -H 'Content-Type: application/json' \
  -d '{"app":"orders","version":"v2"}'
# → 202 {"operationId":"...","application":"orders","version":"v2","status":"..."}

# Query the exact operationId returned above (replace this value)
operation_id='replace-with-the-returned-operationId'
curl --unix-socket /run/capsid/admin.sock \
  "http://localhost/v1/operations/${operation_id}"

# App status
curl --unix-socket /run/capsid/admin.sock http://localhost/v1/apps/orders

# Explicitly retire (management action; expressed as a tombstone, not by deleting the directory)
curl --unix-socket /run/capsid/admin.sock \
  -X POST http://localhost/v1/apps/orders/retire

# Metrics
curl --unix-socket /run/capsid/admin.sock http://localhost/metrics
```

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
| `path` | The `/@capsid/<app>/` prefix in the URL | Strip the routing prefix, then hand the path to the worker |
| `subdomain` | The single DNS label before `suffix` in the Host | `suffix` must be a valid, portless domain starting with a dot, such as `.apps.example.com` |
| `header` | The sole configured routing header (default `Capsid-App`) | The listener must explicitly set `trusted: true`; duplicate or invalid App IDs are rejected |
| `single` | Single-application local Host mount at `/` | For local single-app serving (`capsid-host --app-dir`); managed mode rejects `single` when `single_app` is unset |

Each mode requires exactly one valid Host header. `path`, `header`, and `single`
use the listener's `publicOrigin` to construct the worker-visible URL. For
subdomain routing the Host uses the selected scheme, extracted application and
configured suffix. In `header` mode, `routing.header` customizes the routing
header name (lowercased at parse time, defaulting to `Capsid-App` when omitted;
if `header` is omitted and `suffix` is set, `suffix` is used as a fallback).

`trusted: true` is an explicit declaration of a security boundary in front of the
listener, not TLS, authentication, or a firewall automatically established by Capsid.
Before enabling header routing, deployers must ensure that only a controlled reverse
proxy or trusted source can reach the listener, and that the proxy removes or
overwrites the configured routing header (`Capsid-App` by default) carried by external requests. The typical approach is binding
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
