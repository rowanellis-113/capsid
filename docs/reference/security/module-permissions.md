# Application modules and permissions

Use the [module table](#complete-api-to-permission-mapping) to find the
import and grant each operation needs. The [configuration guide](../../guides/configure-application.md#match-permissions)
shows how to set both app and Host permissions.

| You need | Where to configure it |
| --- | --- |
| A public `workerlet:*` import | App `permissions.modules` and the Host module allowlist |
| Files, storage, environment or logs | The resource grant for that operation |
| Node.js built-ins | [`nodejs_compat`](../../guides/use-nodejs-compat.md#check-your-dependencies) in an app v3 manifest |
| Outbound Fetch, EventSource or WebSockets | Egress policy for the target |
| An installed package | [Binding permissions](binding-permissions.md) and the app's Binding declaration |

Explicit denies take precedence. Invalid policies stop startup.
`workerlet:permissions` lets code query the result. A script cannot grant or
revoke access. Inbound WebSocket upgrades remain under Host control.

[Capability manifest](../../data/capability-manifest.json) ·
[Public header](../../../include/workerlet/runtime.h)

## How module specifiers are determined

| Specifier in the bundle | Configurable? | Result |
| --- | --- | --- |
| Built `workerlet:*` | Yes | Must be listed in `allowed_modules`, otherwise `module is not authorized` |
| Known but not built `workerlet:*` | Can be listed but cannot be used | `module is not authorized` when omitted from `allowed_modules`; `module is unavailable` when listed in `allowed_modules` |
| Permanently forbidden `workerlet:*` (`workerlet:internal`, `workerlet:internal/*`, `workerlet:process`, `workerlet:worker`, `workerlet:http-server`, `workerlet:ipc`, `workerlet:wasi`) | No | Permanently `module is forbidden` |
| Any `tjs:*` | No | Permanently `module is forbidden` |
| `tjs:internal/*` | No | Permanently `module is forbidden` |
| `node:*` or a supported bare built-in | App v3 with `nodejs_compat` | [30 names](../../guides/use-nodejs-compat.md#check-your-dependencies) load on demand. Unsupported built-ins report `ERR_UNSUPPORTED_NODE_MODULE`. Trusted Bindings lack this flag. |
| `file:`, `http:`, `https:`, `data:` | No | Permanently `module is forbidden` |
| `/absolute/path`, `./relative/path`, `../relative/path` | No | Permanently `module is forbidden` |
| Unknown specifier | No | `module is unavailable` |

Therefore the following is not a valid configuration:

```cpp
workerlet::CapabilityPolicyBuilder policy;
policy.allow_module("tjs:assert"); // error: spawn returns WORKERLET_INVALID_ARGUMENT
```

The correct approach is to use a public workerlet name:

```cpp
workerlet::CapabilityPolicyBuilder policy;
policy.allow_module("workerlet:assert");
```

The equivalent C configuration is:

```c
const char *modules[] = {
    "workerlet:assert",
    "workerlet:hashing"
};

workerlet_capability_policy capability;
workerlet_capability_policy_init(&capability);
capability.application_identity = "report-worker";
capability.allowed_modules = modules;
capability.allowed_module_count = 2;

workerlet_worker_config config;
workerlet_worker_config_init(&config);
config.capability_policy = &capability;
```

If `allowed_modules` contains `tjs:*`, unknown modules, duplicate modules, or
permanently forbidden items, it does not wait for a JavaScript import to fail;
instead `workerlet_worker_spawn_ex()` returns `WORKERLET_INVALID_ARGUMENT` directly.

Applications must be bundled as self-contained ESM at release time. Relative,
absolute, remote, or npm runtime imports left in the bundle are rejected.

## Public mapping for txiki.js utility modules

The workerlet restricted runtime internally reuses six txiki.js utility
implementations that carry no ambient authority, but applications may only use
the corresponding `workerlet:*` names:

| Forbidden direct application import | Authorizable public module | Public exports | Operation permission |
| --- | --- | --- | --- |
| `tjs:assert` | `workerlet:assert` | Default assertion object: `equal`, `notEqual`, `is`, `isNot`, `ok`, `notOk`, `fail`, `throws`, `doesNotThrow`, and aliases | None |
| `tjs:getopts` | `workerlet:getopts` | Default `getopts(args, options)` | None |
| `tjs:hashing` | `workerlet:hashing` | `SUPPORTED_TYPES`, `createHash()`; hash objects provide `update()`, `digest()`, `bytes()` | None |
| `tjs:ipaddr` | `workerlet:ipaddr` | Default ipaddr.js object | None |
| `tjs:utils` | `workerlet:utils` | `format()`, `inspect()` | None |
| `tjs:uuid` | `workerlet:uuid` | Default uuid object | None |

"Operation permission: none" is not the same as "module automatically visible."
These six modules still need to be listed individually in `allowed_modules`;
only after a successful import do their pure computation APIs avoid a resource
rule.

`workerlet:hashing`'s implementation needs `tjs:internal/core` once. The loader
only allows `tjs:hashing` to obtain that module while resolving its own
dependencies; an application directly or dynamically importing
`tjs:internal/core` is always rejected, including when it is already in the
module cache. `globalThis.tjs`, `Deno` and `Bun` are absent. Only workers
with [Node.js compatibility](../../guides/use-nodejs-compat.md) expose `process`.

## Complete API-to-permission mapping

| JavaScript API | Module that must be authorized | C/C++ permission configuration | rule resource | Match semantics |
| --- | --- | --- | --- | --- |
| `permissions.query()` | `workerlet:permissions` | No operation rule | Determined by the query descriptor | Query only; grants no permission |
| `env.get(name)` | `workerlet:env` | `WORKERLET_PERMISSION_ENV` | Environment variable name, e.g. `APP_MODE` | exact; a rule may use a single trailing `*` |
| `system.get("runtimeVersion")` | `workerlet:system` | `WORKERLET_PERMISSION_SYS` | `runtimeVersion` | exact |
| `system.get("featureFlags")` | `workerlet:system` | `WORKERLET_PERMISSION_SYS` | `featureFlags` | exact |
| `storage.get/set/delete/clear/keys(namespace, ...)` | `workerlet:storage` | `WORKERLET_PERMISSION_STORAGE` | namespace | exact |
| `stdio.write("stdout", message)` | `workerlet:stdio` | `WORKERLET_PERMISSION_STDIO` | `stdout` | exact |
| `stdio.write("stderr", message)` | `workerlet:stdio` | `WORKERLET_PERMISSION_STDIO` | `stderr` | exact |
| `fs.readText(path)` | `workerlet:fs` | `WORKERLET_PERMISSION_READ` | canonical absolute path | This path and its subtree |
| `fs.stat(path)` | `workerlet:fs` | `WORKERLET_PERMISSION_READ` | canonical absolute path | This path and its subtree |
| `fs.list(path)` | `workerlet:fs` | `WORKERLET_PERMISSION_READ` | canonical absolute path | This path and its subtree |
| Global `fetch(url, init)` | None | Capability `net_policy` (mandatory when `capability_policy != NULL`) intersected with optional `workerlet_egress_policy` (`workerlet_egress_policy` required when `capability_policy == NULL`) | hostname/IP/CIDR + port | Two-layer intersection when both are set (HTTP/1.1 + HTTP/2 pooled) |
| Global `new EventSource(url, init)` | None | Capability `net_policy` (when `capability_policy != NULL`) intersected with optional `workerlet_egress_policy` | hostname/IP/CIDR + port | Same egress gate as `fetch()`; forbidden at top-level module evaluation |
| `EventSource.from(readableStream)` | None | No operation rule | Caller-supplied `ReadableStream` | Pure stream SSE parser (`1 MiB` single-event cap) |
| Global `new WebSocket(url, protocols)` | None | Host-mediated outbound channel with effective egress policy | ws/wss target and port | Requires the negotiated v4 path; no raw socket authority |
| `WebSocketPair` and Response 101 | None | Host listener/Upgrade admission and channel ownership | An admitted inbound request | No application-owned server/listener |
| `workerlet/app-v4` `fetch(request, env, ctx)` | None (`workerlet:env` not required for `env.<KEY>`) | `WORKERLET_PROTOCOL_CAP_MODULE_WORKER` + `WORKERLET_PERMISSION_ENV` (for `env.<KEY>`) + declared `bindings.<id>` (for `env.<BINDING>`) | Environment key / Binding ID / bounded `ctx.waitUntil()` tail | Recursively frozen per-Generation `env` and per-request `ctx` |
| `process.env` | None | `WORKERLET_PROTOCOL_CAP_NODEJS_COMPAT` and `WORKERLET_PERMISSION_ENV` for injected keys | Environment key | Host snapshot with request-local writes |
| Six pure utility modules | Corresponding `workerlet:*` | No operation rule | None | Module gate only |
| Dynamic JS (`eval` / `new Function`) and dynamic `WebAssembly` | None | `WORKERLET_PERMISSION_ENGINE` (`engine`) | `"eval"`, `"wasm"` | Granted by default; explicit `DENY` throws `EvalError` / `WebAssembly.CompileError` |

`WORKERLET_PERMISSION_NET` cannot be written into an ordinary
`workerlet_permission_rule`. Network rules must use `workerlet_egress_rule` /
`workerlet_egress_policy`; the C++ builder counterpart is `.net()`.

The following permission names can be parsed or queried by policy, but currently
have no corresponding product API:

| Permission | C enum | Current status |
| --- | --- | --- |
| `write` | `WORKERLET_PERMISSION_WRITE` | unavailable; no file write, delete, rename, or mkdir |
| `ffi` | `WORKERLET_PERMISSION_FFI` | unavailable |
| `rawSocket` | `WORKERLET_PERMISSION_RAW_SOCKET` | unavailable |
| Other `engine` operations (`gc`, `snapshot`, `profiler`) | `WORKERLET_PERMISSION_ENGINE` | unavailable |
| Other `sys` kinds | `WORKERLET_PERMISSION_SYS` | unavailable |
| `stdio`'s `stdin` | `WORKERLET_PERMISSION_STDIO` | unavailable |

Adding allow rules for these does not make the operations appear;
`permissions.query()` still returns `unavailable`.

## Host configuration recipes

### Expose pure utilities only

```cpp
workerlet::CapabilityPolicyBuilder capability;
capability
    .application_identity("formatter")
    .allow_module("workerlet:assert")
    .allow_module("workerlet:hashing")
    .allow_module("workerlet:utils")
    .allow_module("workerlet:uuid");
```

No `allow(WORKERLET_PERMISSION_...)` is needed here, and the application does not
gain file, environment, or network access from this configuration.

### Environment variables

The module, operation rule, and environment snapshot are all required:

```cpp
workerlet::CapabilityPolicyBuilder capability;
capability
    .application_identity("orders-api")
    .allow_module("workerlet:env")
    .allow(WORKERLET_PERMISSION_ENV, "APP_MODE", 1001)
    .environment("APP_MODE", "production");
```

```js
import { env } from 'workerlet:env';

env.get('APP_MODE'); // "production"
```

The worker does not read the host process environment. If `.environment()` has
no matching `WORKERLET_PERMISSION_ENV` allow rule or contains duplicate keys, spawn
fails closed. Module Workers receive the frozen `env` argument. With
`nodejs_compat`, the app can also read the snapshot through `process.env`.
Either capability allows a nonempty snapshot without `.allow_module("workerlet:env")`.
Other workers need the grant to receive entries. An explicit `workerlet:env`
import always needs it.

### Read-only directory with one denied subdirectory

```cpp
workerlet::CapabilityPolicyBuilder capability;
capability
    .allow_module("workerlet:fs")
    .allow(
        WORKERLET_PERMISSION_READ,
        "/srv/workerlet/orders",
        1101)
    .deny(
        WORKERLET_PERMISSION_READ,
        "/srv/workerlet/orders/secrets",
        1102);
```

`/srv/workerlet/orders/config.json` is allowed;
`/srv/workerlet/orders/secrets/token` is denied. Paths must be canonical absolute
paths; deny takes precedence over allow. Strict sandbox also writes effective
read-only roots into Landlock; if an authorization root itself is a symlink,
startup fails.

### storage namespace

```cpp
capability
    .allow_module("workerlet:storage")
    .allow(WORKERLET_PERMISSION_STORAGE, "tenant-a", 1201);
```

```js
import { storage } from 'workerlet:storage';

storage.set('tenant-a', 'session', 'value');
storage.get('tenant-a', 'session');
storage.keys('tenant-a');
storage.delete('tenant-a', 'session');
storage.clear('tenant-a');
```

Namespaces must be individually authorized exactly. Data exists only in a single
worker's memory, is not shared across workers, and is lost when the worker is
destroyed.

### Outbound Fetch

When `config.capability_policy != NULL`, `capability.net(...)` (`net_policy`) is
mandatory (`NULL` denies outbound requests even if `config.egress_policy` is
set); setting `config.egress_policy` as well enforces the intersection of both
layers (leaving `config.egress_policy = NULL` uses `net_policy` alone):

```cpp
workerlet_egress_rule direct_rule;
workerlet_egress_rule_init(&direct_rule);
direct_rule.action = WORKERLET_EGRESS_ALLOW;
direct_rule.target = "api.example.com";
direct_rule.port_start = 443;
direct_rule.port_end = 443;
direct_rule.rule_id = 2001;

workerlet_egress_policy direct;
workerlet_egress_policy_init(&direct);
direct.rules = &direct_rule;
direct.rule_count = 1;

workerlet::CapabilityPolicyBuilder capability;
capability.net(WORKERLET_EGRESS_ALLOW, "api.example.com", 443, 443, 2002);

workerlet_worker_config config;
workerlet_worker_config_init(&config);
config.egress_policy = &direct;
config.capability_policy = &capability.descriptor();
```

When both policies exist, the intersection applies. Every request checks the
initial hostname, every DNS-resolved address, and every redirect. Once a
domain and port are allowed at the host stage, the addresses that domain
resolves to — including private, loopback, and link-local — are authorized
by that domain rule; explicit IP/CIDR deny still wins, and direct numeric
protected addresses still require explicit IP/CIDR allows.

## JavaScript permission query

First authorize the query module:

```cpp
capability.allow_module("workerlet:permissions");
```

Then the application can query the effective state:

```js
import { permissions } from 'workerlet:permissions';

permissions.query({
  name: 'net',
  host: 'api.example.com',
  port: 443,
});

permissions.query({
  name: 'read',
  path: '/srv/workerlet/orders/config.json',
});

permissions.query({
  name: 'env',
  variable: 'APP_MODE',
});

permissions.query({
  name: 'sys',
  kind: 'runtimeVersion',
});

permissions.query({
  name: 'stdio',
  stream: 'stdout',
});

permissions.query({
  name: 'storage',
  namespace: 'tenant-a',
});
```

Queries return `"granted"`, `"denied"`, `"partial"`, or `"unavailable"`. The
supported descriptor fields are:

| `name` | Resource field |
| --- | --- |
| `read`, `write`, `ffi` | `path` |
| `net` | `host` and `port` together for one target, or neither for an aggregate query |
| `env` | `variable` |
| `sys` | `kind` |
| `stdio` | `stream` |
| `storage` | `namespace` |
| `engine` | `operation` |
| `rawSocket` | None |

Only `net` supports omitting both `host` and `port` to query the aggregate
status of the two-layer network policy; in that case `"partial"` may be
returned. Other permissions should provide the resource field shown in the
table. Queries do not request permission and do not change the result of later
operations.

## Global APIs that do not go through capability rules

The fixed Web profile includes the following categories that need neither a
module allowlist nor operation rules:

- Request, Response, Headers, `EventSource.from(readableStream)`, URL, Streams, Encoding, Events;
- timers, queueMicrotask, structuredClone, Compression;
- Web Crypto and random numbers;
- WebAssembly within fixed limits;
- frozen `navigator` (`navigator.userAgent === "workerlet-runtime"`) and `console.*`.

Among these, `console.*` produces bounded `WORKERLET_EVENT_LOG` events, but it is
not equivalent to `workerlet:stdio.write()`: console is part of the fixed Web
profile, while `workerlet:stdio` is a stdout/stderr channel that requires an
explicit module + stream rule. The host still needs to keep draining or dropping
log events and handle redaction and rate limiting itself.

Global `fetch()` and `new EventSource(url, init)` use the worker's direct native
Fetch egress path (and policy-isolated HTTP/1.1 + HTTP/2 client pool). The global
`WebSocket` constructor and Upgrade-fetch channel path are Host-mediated and
have their own effective egress and ownership checks. The unbuilt
`workerlet:websocket` module is not required to use these v4 APIs. No path grants
untrusted code an ambient listener or a native descriptor.

## Errors and audit

Module rejections fall into three categories:

- `module is forbidden`: the specifier is permanently forbidden; no
  configuration can open it;
- `module is unavailable`: the current build does not have the module or the
  specifier is unknown;
- `module is not authorized`: the module is built but is not in this worker's
  allowlist.

Module, operation, and query decisions all produce `WORKERLET_EVENT_AUDIT`. Hosts
can use `workerlet_audit_record_decode()` to read the stage, decision, rule ID,
application identity, resource, and manifest hash.
