# Host Capability Policy

The Host supplies an immutable `workerlet_capability_policy` at worker
startup. Applications can query the result. Only the Host can grant access.

[Configure an app](../../guides/configure-application.md#match-permissions) ·
[Embed a policy](#c-embedding-example) · [Look up a module](module-permissions.md)

## Three-layer gate

Capabilities are evaluated independently in the following order:

1. The specifier must not be permanently forbidden (for example `tjs:*` or
   `workerlet:process`);
2. The module must appear in `allowed_modules` (otherwise import fails with
   `module is not authorized`);
3. The module or operation must exist in the restricted build (otherwise import
   fails with `module is unavailable`, even if listed in `allowed_modules`);
4. The concrete resource must match an allow rule and must not match any deny
   rule.

Unknown descriptors, unknown modules in `allowed_modules`, duplicate or zero
rule IDs, non-canonical resources, and unsupported policy versions all make
`workerlet_worker_spawn_ex()` return `WORKERLET_INVALID_ARGUMENT`. spawn validates
synchronously and copies all nested strings and rules before returning, so a
policy change requires creating a new worker.

`allowed_modules` accepts only known public `workerlet:*` names. All `tjs:*` and
`tjs:internal/*` are permanently forbidden implementation namespaces and cannot
be opened through policy; writing them into the allowlist makes spawn fail. For
the complete specifier determination and API→permission mapping, see the
[JavaScript Modules and Permissions Reference](module-permissions.md).

## Currently available scope

The current restricted build provides twelve explicitly authorizable modules:

- `workerlet:permissions`: read-only query of the host capability policy;
- `workerlet:env`: reads the immutable environment snapshot the host explicitly
  provides, authorized per key;
- `workerlet:system`: reads only the compile-time runtime version and feature
  flags;
- `workerlet:storage`: in-memory key-value storage authorized per namespace, alive
  only in a single worker;
- `workerlet:stdio`: converts allowed stdout/stderr writes into bounded host log
  events;
- `workerlet:fs`: reads allowed canonical host paths; no write or watcher support;
- `workerlet:assert`, `workerlet:getopts`, `workerlet:hashing`, `workerlet:ipaddr`,
  `workerlet:utils`, `workerlet:uuid`: pure utilities with no ambient authority.

Utility modules still must be listed one by one in `allowed_modules`; "built" is
not the same as "importable by an application." They have no resource
operations, so they cannot bypass the third-layer operation gate, and they gain
no `globalThis.tjs`, process, filesystem, environment, or network capabilities.
`workerlet:hashing` only lets the loader resolve the trusted
`tjs:internal/core` hashing primitive on its behalf once; direct application
import of that internal module is always rejected, including when it is already
in the module cache.

Standard `fetch()` and outbound `new EventSource(url, init)` reach the operation
gate through `net_policy` (sharing the policy-isolated HTTP/1.1 + HTTP/2 client
pool with dual-key Authority + authorized peer IP verification);
`workerlet:env.get()` (and `workerlet/app-v3` frozen `env` injection, plus `process.env` when `nodejs_compat` is negotiated — `globalThis.process` is never installed in pure Web Workers or Trusted Binding Runtimes),
`workerlet:system.get()`, `workerlet:storage`, and `workerlet:stdio.write()` operations
reach the same gate through `WORKERLET_PERMISSION_ENV`, `WORKERLET_PERMISSION_SYS`,
`WORKERLET_PERMISSION_STORAGE`, and `WORKERLET_PERMISSION_STDIO` rules respectively.

`fetch()` and `EventSource` domain rules are the authorization boundary: after a domain and port
are allowed at the host stage (with zero-port `decide_host_any_port` DNS
preflight honoring all-port `DENY` rules while letting port-scoped denies resolve
for other authorized ports), the addresses that client-side DNS resolves for
that domain (including private, loopback, and link-local addresses) are also
considered allowed; callers do not need to — and should not — enumerate IPs that
change with DNS. Resolved addresses still match explicit IP/CIDR rules, and any
explicit deny takes precedence over a domain allow. Requests made directly to a
numeric IP continue to undergo protected-range protection; private, loopback,
link-local, multicast, unspecified, documentation, and reserved IPv6 transition/translation
prefixes (`::/96`, `::ffff:0:0/96` mapped protected IPv4, `fc00::/7` ULA,
`fe80::/10` link-local, `ff00::/8` multicast, `100::/64` discard, `2001:db8::/32`
documentation, `64:ff9b::/96` & `64:ff9b:1::/48` NAT64, `::ffff:0:0:0/96` SIIT,
`fec0::/10` deprecated site-local, `2002::/16` 6to4, `2001::/32` Teredo, and
`2001:2::/48` benchmarking) need an explicit IP/CIDR allow to be accessed
directly by numeric IP. Therefore, regardless of whether
`internal-api.example:443` is treated as an internal or public domain, as long
as it has been authorized, all addresses it actually resolves to — including
protected ranges such as `10/8` — are accessible; this determination does not
depend on a "public/internal" classification of the domain.

Rejected `fetch()` errors distinguish three causes: the host/port has no
matching authorization rule, the address is in a protected range and was not
explicitly authorized, or an explicit deny rule was hit. Error text is for
diagnostics only; policy decisions still follow the rules and deny precedence,
and applications should not parse error strings to enforce authorization.

The `write`, `ffi`, and `rawSocket` matchers can already be parsed and
tested, but the corresponding operations are not built; JavaScript queries
return `unavailable`. `read`, `env`, and `storage` are built; `stdio` provides
only stdout/stderr output, stdin remains `unavailable`; `sys` has only
`runtimeVersion` and `featureFlags` available, other resources remain
`unavailable`; `engine` gates standard dynamic code generation (`eval`) and
dynamic WebAssembly byte compilation and validation (`wasm`) — when `wasm` is
denied, `new WebAssembly.Module()`, `WebAssembly.compile()`,
`WebAssembly.instantiate()`, `WebAssembly.compileStreaming()`, and
`WebAssembly.instantiateStreaming()` reject with `WebAssembly.CompileError` and
`WebAssembly.validate()` deterministically returns `false` before invoking the
native WAMR loader (both `eval` and `wasm` are granted by default unless an
explicit deny rule matches, while `gc`, `snapshot`, and `profiler` remain
`unavailable`).

ABI v8 accepts Capability Policy v2. An enabled policy requires the complete descriptor and a HELLO environment section. Use an empty environment list when the application receives no variables.

The machine-readable authoritative list is
[`capability-manifest.json`](../../data/capability-manifest.json). CMake computes SHA-256 at
configure time and writes that value into every audit record.

Applications cannot create OS processes, workers or servers, import
private runtime modules or WASI, or load code from a URL or filesystem.
The restricted Node.js `process` object does not grant OS access. `workerlet:path` is not built yet because the full
upstream API's `resolve()`/`relative()` would implicitly read `tjs.cwd`; it can
be reconsidered only after a capability-scoped virtual cwd is introduced.

All other known extensions remain fail closed, and the reasons and reopening
conditions are also recorded in the machine manifest:

- `workerlet:net` does not reuse the upstream POSIX socket; it would bypass the
  resolved-address egress hook. HTTP(S) client needs should use standard
  `fetch()`, which already covers the hostname, every DNS address, and every
  redirect;
- the separate `workerlet:websocket` module remains unbuilt. This does **not**
  mean WebSocket is absent: the public global `WebSocket` and
  `WebSocketPair`/101 path use negotiated FetchRPC v4 and Host-owned channels,
  with egress, queue, cancellation and ownership checks. Applications still
  cannot open a raw server/listener; see [WebSocket semantics](../protocol/websocket-semantics.md);
- Only a [Trusted Binding](binding-permissions.md#sqlite) with the
  `workerlet:sqlite` module and `sqlite` sandbox grant can open a database.
  File-backed databases also need the corresponding `fs.read` and `fs.write`
  grants. The application calls the Binding through RPC.
- `workerlet:readline` depends on terminal stdin, which is explicitly closed; input
  should be provided by the host through FetchRPC;
- `workerlet:fs.write` would reopen the seccomp/Landlock write boundary, and
  `workerlet:fs.watch` would introduce cross-request callbacks; both remain
  unavailable until their mutation/ownership designs are complete.

These entries are not "allowed but not yet documented"; they are explicit
non-provision conclusions guaranteed by manifest audit, per-module startup
rejection tests, and final binary negative controls.

## C embedding example

```c
workerlet_egress_rule net_rule;
workerlet_egress_rule_init(&net_rule);
net_rule.action = WORKERLET_EGRESS_ALLOW;
net_rule.target = "api.example.com";
net_rule.port_start = net_rule.port_end = 443;
net_rule.rule_id = 1001;

workerlet_egress_policy net;
workerlet_egress_policy_init(&net);
net.rules = &net_rule;
net.rule_count = 1;

const char *modules[] = {
    "workerlet:permissions",
    "workerlet:env",
    "workerlet:hashing"
};
workerlet_permission_rule env_rule;
workerlet_permission_rule_init(&env_rule);
env_rule.action = WORKERLET_PERMISSION_ALLOW;
env_rule.permission = WORKERLET_PERMISSION_ENV;
env_rule.resource = "APP_MODE";
env_rule.rule_id = 1002;

workerlet_env_entry environment;
workerlet_env_entry_init(&environment);
environment.name = "APP_MODE";
environment.value = "production";

workerlet_capability_policy capability;
workerlet_capability_policy_init(&capability);
capability.application_identity = "tenant-a";
capability.allowed_modules = modules;
capability.allowed_module_count = 3;
capability.rules = &env_rule;
capability.rule_count = 1;
capability.env_entries = &environment;
capability.env_entry_count = 1;
capability.net_policy = &net;

workerlet_worker_config config;
workerlet_worker_config_init(&config);
config.worker_path = "/path/to/workerlet-core";
config.egress_policy = &net;      /* Optional when capability.net_policy is set; intersected when non-NULL. */
config.capability_policy = &capability; /* capability.net_policy is mandatory: NULL denies all outbound Fetch. */
```

The C++11 header provides `workerlet::CapabilityPolicyBuilder` to hold temporary
strings and descriptors before calling `workerlet_worker_spawn_ex()`; environment
snapshots are added with `.environment("APP_MODE", "production")`.

When `workerlet_worker_config.capability_policy != NULL`,
`workerlet_capability_policy.net_policy` is mandatory (`NULL` denies all outbound
Fetch, `EventSource`, and `WebSocket` requests even if `config.egress_policy` is
non-`NULL`). If `config.egress_policy` is `NULL`, `capability_policy->net_policy`
alone governs outbound requests; if both `config.egress_policy` and
`capability_policy->net_policy` are non-`NULL`, the effective policy is their
intersection (the request hostname, every DNS-resolved address, and every
redirect must all be allowed by both). When `config.capability_policy == NULL`,
`config.egress_policy == NULL` denies all outbound requests. The native HTTP client remains inside the worker
and does not introduce a host HTTP broker.

## JavaScript query

An authorized bundle can only query the immutable effective state:

```js
import { permissions } from 'workerlet:permissions';

permissions.query({
  name: 'net',
  host: 'api.example.com',
  port: 443,
}); // "granted", "denied", "partial" or "unavailable"
```

The exported object is frozen and provides no `request()`, `revoke()`, prompt,
or mutation API. Import errors distinguish:

- `module is forbidden`: the category can never be enabled;
- `module is unavailable`: the category is known, but the current build does not
  implement it;
- `module is not authorized`: the module exists but is not in `allowed_modules`.

## Environment snapshot

```js
import { env } from 'workerlet:env';

env.get('APP_MODE'); // "production", "" or undefined
```

The application environment is an explicit snapshot, never an ambient fallback.
The native Windows child also receives the OS-resolved `SystemRoot` needed by
Winsock; that process-bootstrap value is not a `workerlet:env` grant. Only keys explicitly
provided in `workerlet_env_entry` and simultaneously covered by a valid allow rule
can enter HELLO. deny rules take precedence; unauthorized keys, duplicate keys,
wildcard key names, null pointers, and oversized values all make spawn fail.

The negotiated protocol capabilities determine how the app sees those keys.

- `WORKERLET_PROTOCOL_CAP_MODULE_WORKER` supplies the recursively frozen `env`
  argument to `fetch(request, env, ctx)`.
- `WORKERLET_PROTOCOL_CAP_NODEJS_COMPAT` exposes `process.env`. Writes stay
  local to the request.

Either capability permits Host injection without a `workerlet:env` module
grant. Without either, a nonempty snapshot requires `"workerlet:env"` in
`allowed_modules`. Importing that module always requires the grant.

Values are deep-copied before
spawn returns, so later modifications to the caller's original buffers do not
affect the worker; different workers hold independent snapshots.

`env.get()` re-executes the operation gate on every access: authorized-but-not-
provided keys return `undefined`, denied keys throw, and neither falls back to
the host ambient environment.

## Runtime metadata

```js
import { system } from 'workerlet:system';

system.get('runtimeVersion'); // Semantic version without the tag prefix
system.get('featureFlags'); // frozen compile-time capability object
```

This module does not call uname/gethostname and does not read users, network
interfaces, load, uptime, or memory state. Even if such sys allow rules exist in
the policy, the operations still return `unavailable`; this keeps "the rule
parser recognizes a resource" from being mistaken for "the build implements it."

## Worker in-memory storage

```js
import { storage } from 'workerlet:storage';

storage.set('tenant-a', 'session', 'value');
storage.get('tenant-a', 'session'); // "value" or undefined
storage.keys('tenant-a'); // frozen array sorted by key
storage.delete('tenant-a', 'session');
storage.clear('tenant-a');
```

Each operation revalidates the exact namespace rule; namespaces allow only ASCII
letters, digits, `_`, `-`, `.`, at most 128 bytes, and no wildcards. Keys must be
non-empty, at most 256 UTF-8 bytes, and cannot contain NUL; values are at most
16 KiB. Each namespace holds at most 256 entries, with keys and values totaling
at most 64 KiB. Unauthorized access, invalid input, single-value overruns, and
quota rejections all produce operation deny audits. Successful access records an
allow only the first time each worker uses that namespace, so normal key-value
operations do not drown out subsequent denial events.

State lives only in `workerlet-core`'s private memory: subsequent requests in the
same worker can see it, different workers do not share it, and destroying the
worker clears it. The module does not open files, read paths, or reuse
txiki.js's SQLite-backed localStorage, so there is no implicit disk or directory
permission.

## Bounded standard output

```js
import { stdio } from 'workerlet:stdio';

stdio.write('stdout', 'started');
stdio.write('stderr', 'warning');
```

`write()` never touches the worker's real fds. It encodes the stream name and at
most 16 KiB of string into a `WORKERLET_EVENT_LOG` carrying the current request ID;
the host decides whether and how to persist it. stdout and stderr must each have
an exact allow rule; stdin stays `unavailable` even if configured with allow.
Invalid streams, over-limit messages, and unauthorized writes all fail closed and
produce audit. A successful stream records allow only once per worker to keep
log churn from crowding out denial events.

Messages are measured in UTF-8 bytes and embedded NULs are preserved. Output is
also bounded by the worker's bounded IPC queue; when the queue is full, writes
throw synchronously rather than blocking the process or falling through to real
standard output.

## Read-only filesystem

```js
import { fs } from 'workerlet:fs';

fs.readText('/srv/app/config.json');
fs.stat('/srv/app/config.json'); // frozen { type, size }
fs.list('/srv/app/assets'); // frozen sorted name array
```

Only canonical absolute paths are accepted, and every call performs
`WORKERLET_PERMISSION_READ` allow/deny matching. Strict sandbox synchronously adds
effective allow roots to read-only Landlock rules; if a configuration root is a
symlink, the worker fails startup before executing the bundle. Actual opens use
`openat2(RESOLVE_NO_SYMLINKS|RESOLVE_NO_MAGICLINKS)` on Linux, a descriptor-relative
`O_NOFOLLOW` walk on macOS, and reparse-point rejection on Windows. Symlink/reparse
components are not followed. Windows accepts drive-letter absolute paths, not UNC;
see [platform details](../../guides/build-on-windows.md).

`readText()` accepts only regular files and reads at most 1 MiB; `stat()` reports
type and size only for regular files or directories; `list()` returns at most
1024 entries and does not follow directory entries. All APIs are synchronous and
bounded, and returned objects are frozen. Writing, deletion, rename, mkdir, and
fswatch are not in this User module; `WORKERLET_PERMISSION_WRITE` continues to query
as `unavailable`. A trusted Binding may widen its process sandbox union through
an explicit filesystem-write profile, but its native gates remain Binding-owned
and never grant User JavaScript those paths or operations.

## Audit events

Capability decisions are delivered to the host through `WORKERLET_EVENT_AUDIT` and
decoded with `workerlet_audit_record_decode()`. Records include worker, application
identity, request ID, stage, decision, rule ID, policy version, module,
capability, canonical resource, and capability manifest SHA-256.

The audit view points into the event buffer and is valid only until the same
worker's next event API call. For the same consecutive non-allow decision, a
worker records at most 8 occurrences and caps the overall rate at 64 per second.
The host must keep draining events and must not treat this channel as an
unbounded log.

The capability rule is the application authorization boundary; seccomp,
Landlock, namespaces, cgroups, and host firewall are independent and stronger
process boundaries. If FFI or raw sockets are opened in the future, the host
must accept that they can bypass ordinary JavaScript policy.

### Escape-level capability gate

`workerlet:ffi` and `workerlet:raw-socket` are not ordinary capabilities. They can
bypass path, DNS, redirect, and per-operation authorization, so the current
security conclusion is "not provided," not "open cautiously with rules."

- `WORKERLET_ENABLE_FFI_CAPABILITY` and
  `WORKERLET_ENABLE_RAW_SOCKET_CAPABILITY` explicitly exist and default to `OFF`;
  setting either switch to `ON` fails closed at configure time because the
  project has no standalone ABI, OS sandbox profile, or complete negative
  controls yet;
- Passing `BUILD_WITH_FFI=ON` directly to txiki is also rejected by the
  top-level configuration and cannot bypass the workerlet switch; the restricted
  txiki overlay does not package FFI, POSIX sockets, or related bytecode, and
  the final worker must additionally pass symbol, translation unit, and module
  specifier audits.

Automated evidence: `escape_capability_defaults` (both switches default OFF and
txiki FFI is not silently enabled),
`escape_capability_configure_negative_controls` (enabling fails configure),
`worker_binary_audit` and its negative controls (dangerous
initializers/translation units/loader specifiers do not enter the final worker,
and the auditor can catch injection), `worker_sandbox_enforcement` (real process
strict seccomp/Landlock, including raw socket denial), and the capability
manifest rejection matrix (importing either module from an application returns
`module is not authorized` when omitted from `allowed_modules`, and
`module is unavailable` even when listed in `allowed_modules`).

If the product genuinely needs either capability in the future, a new security
design and ABI version should be opened, covering at least library path and
symbol constraints, socket family/type/protocol, DNS/redirect bypass, fd
passing, resource quotas, cross-request/cross-tenant isolation, and a standalone
OS sandbox. The current fail-closed switches cannot be changed to
"experimentally available" to circumvent these prerequisites.
