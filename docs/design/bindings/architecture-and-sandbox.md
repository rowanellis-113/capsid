# Capsid Binding v1 Architecture and Sandbox

> **Status**: Shipped in `v0.4.x`–`v0.6.1` (introduced in `v0.4.0`; `bindings.<id>.envName` `env` mounting added in `v0.5.0`). This document specifies the Trusted Binding package contract, dual-runtime isolation, Linux sandbox profiles, asynchronous RPC boundary, and Generation identity.
> **Companion docs**: [Binding RPC v2](rpc-v2.md) · [Binding v1 implementation gates and acceptance evidence](implementation-gates.md) · [Binding permissions](../../reference/security/binding-permissions.md) · [Release status](../../reference/release-status.md).

## 1. Purpose and decisions

A Binding hosts capability-bearing code written, installed, and trusted by the
Host operator, such as a MongoDB, MySQL, or Redis client. Untrusted application
code can call only methods explicitly returned by the Binding factory. It
cannot directly or indirectly acquire the Binding Runtime's network,
filesystem, socket, or other native authority.

Binding v1 makes these decisions:

- One worker process contains a User Runtime and, when needed, one Binding
  Runtime per Binding package. Every Binding Runtime has an independent
  QuickJS heap, global, module loader, module cache, and job queue, isolated
  from the User Runtime and from every other Binding.
- Binding Runtimes are created only when the worker declares at least one
  Binding. A zero-Binding worker retains the existing single-runtime path,
  loads no Binding code, allocates no Binding heap, and adds no Binding sandbox
  requirements.
- The package directory name is the Binding ID. The same ID is used as the App
  configuration key and import specifier. There is no `db -> provider:
  mongo` alias layer.
- An App can configure one instance of each Binding ID in v1. Multiple
  instances of one provider require a future protocol version.
- Every User-to-Binding call is asynchronous. The runtimes communicate only
  through bounded C++ neutral values and queues. QuickJS `JSValue` objects,
  object references, and native handles never cross the boundary.
- A package explicitly declares high-level resources and versioned Capsid
  sandbox profiles. Capsid does not infer syscalls from source, imports, or a
  trace, and packages cannot supply raw syscall lists.
- Seccomp, Landlock, namespaces, cgroups, and rlimits are process boundaries.
  Unforgeable native operation gates enforce the finer User/Binding split.
- Servers, listeners, raw sockets, FFI, dynamic libraries, process creation,
  and workers remain permanently unavailable.

```text
capsid-worker process
├── User Runtime
│   ├── untrusted application JavaScript
│   ├── capsid:* User facades
│   └── UserCapabilityPolicy
├── Binding Runtimes                         one per Binding ID, non-empty set
│   ├── Binding A: Host-trusted index.js
│   │   ├── explicitly authorized capsid:* modules
│   │   └── BindingCapabilityPolicy[A]
│   ├── Binding B: Host-trusted index.js
│   │   ├── explicitly authorized capsid:* modules
│   │   └── BindingCapabilityPolicy[B]
│   └── ...
└── Process Sandbox
    ├── seccomp: User requirements ∪ Binding profiles
    ├── Landlock: User paths ∪ Binding paths
    ├── namespace and firewall
    ├── cgroup v2
    └── rlimit
```

The User Runtime plus one runtime per Binding isolate JavaScript objects and
capabilities. They do not provide native-exploit isolation. A threat model that
must survive memory corruption in QuickJS, TJS, or Capsid C++ requires a
separate Binding process; that is outside v1.

## 2. Package and configuration contracts

### 2.1 Host registry

In a `capsid/host-v2` Host configuration, set the optional `paths.bindings` directory alongside
`paths.applications`, `paths.state` and `paths.secrets`. For example, add
`"bindings": "/etc/capsid/bindings"` to `paths`. [Host configuration](../../reference/host-configuration.md)

The directory layout is fixed:

```text
/etc/capsid/bindings/
  mongo/
    manifest.json
    index.js
  redis/
    manifest.json
    index.js
```

The directory name is the public Binding ID:

```text
Package: /etc/capsid/bindings/mongo
Config:  bindings.mongo
Import:  capsid:binding/mongo
```

An ID must match `[a-z][a-z0-9-]{0,62}`. The Host scans direct children only,
and each package contains exactly `manifest.json` and `index.js`.

The scanner enforces these rules:

- symbolic links, hard links, FIFOs, sockets, devices, and extra files are
  rejected;
- the root, package directories, and files must be owned by root or the Host's
  effective UID and cannot be group/world writable;
- scanning starts from an `O_NOFOLLOW` root descriptor, and packages/files
  are opened through `openat` and
  `fstatat(AT_SYMLINK_NOFOLLOW)`;
- device, inode, owner, mode, link count, size, mtime, and ctime are checked
  before and after reads; final directory entries and complete directory
  listings are checked again, so rename/replace, in-place mutation, and entry
  insertion/removal fail closed;
- `manifest.json` is limited to 1 MiB, `index.js` to 16 MiB, and all source
  loaded by one Generation to 64 MiB;
- malformed manifests or directory layouts fail Host startup; JavaScript
  syntax, factory, or method-table failures reject the referencing
  Generation during warm-up;
- startup produces an immutable registry snapshot. v1 has no watcher or live
  package reload; changing a package requires a Host restart;
- the committed `bindings.json` Generation artifact is canonical, sorted by
  ID, strictly bounded, and rejects duplicate/extra fields. Recovery reads
  that snapshot and revalidates manifest, App subset, derived modules and
  profiles, config, secret revisions, and aggregate limits; it does not rescan
  `paths.bindings`;
- `index.js` is one self-contained ESM file. Third-party dependencies must be
  bundled. Relative, absolute, `file:`, and remote imports are denied. Dynamic
  imports can resolve only a manifest-granted `capsid:*` module under the
  current authenticated Binding context.

Discovering a package does not load it into every worker. Only Bindings
declared by the App enter its Generation and startup protocol.

#### Local development

Run the application package with a Binding registry:

```sh
capsid-host --app-dir ./dist --bindings-dir ./bindings
```

The Host validates `dist/capsid.json` and compiles its declared Bindings against the
installed manifests before starting the pool. Each worker uses the same snapshot.
Provide the registry with `--bindings-dir` or `paths.bindings` in a local `--host-config`.
Use `--secrets-dir` when a Binding references a local secret through `valueFrom`.

An application with no Binding declarations starts without loading a Binding Runtime.
Local registry scanning is available on Linux, macOS and Windows.
Windows uses reparse-point (symlink/junction) and hard-link rejection plus
an ownership allow-list of the process identity and Administrators/SYSTEM
(broad groups such as Everyone, Users and Authenticated Users are never
trusted), and Everyone/Users writable ACL checks. Sandbox
profiles remain Linux kernel capabilities: Windows runs the same Binding
Runtime and native gates, but profile enforcement must still be validated on
Linux; a Windows-run package should not claim seccomp/Landlock profile
protection.

### 2.2 Binding manifest

```json
{
  "apiVersion": "capsid/binding-v1",
  "sandbox": {
    "requires": [
      "network-client",
      "filesystem-read"
    ]
  },
  "permissions": {
    "modules": [
      "capsid:internal/core",
      "capsid:utils"
    ],
    "net": {
      "allow": [
        "*:27017"
      ]
    },
    "fs": {
      "read": [
        "/etc/capsid/mongo"
      ],
      "write": []
    },
    "env": [],
    "stdio": []
  }
}
```

The manifest is the package's Host-approved maximum authority. It does not
declare the Binding ID, method list, config schema, User-side JavaScript, or an
App instance name. Installing the package in the Host-controlled registry
approves this maximum.

`permissions.modules` is required. Other permissions default to deny.
Unknown fields, duplicate keys, duplicate permissions, unknown modules, and
modules unavailable in the current build are rejected.

The exact module, dependency, profile, and resource rules are normative in
[Binding permissions](../../reference/security/binding-permissions.md). The v1 grantable set contains twelve
explicit `capsid:*` modules; there is no wildcard grant and no public `tjs:*`
contract.

### 2.3 App declaration

`capsid/app-v3` and `capsid/app-v2` key `bindings` directly by Binding ID (with optional `envName` mounting onto `env` in `capsid/app-v3`; omit `envName` in `capsid/app-v2`):

```json
{
  "apiVersion": "capsid/app-v3",
  "entry": "bundle.mjs",
  "bindings": {
    "mongo": {
      "envName": "MONGO",
      "permissions": {
        "net": {
          "allow": [
            "127.0.0.1:27017"
          ]
        },
        "fs": {
          "read": [
            "/etc/capsid/mongo/ca.pem"
          ],
          "write": []
        },
        "env": [],
        "stdio": []
      },
      "config": {
        "database": "orders",
        "tls": true
      },
      "secrets": {
        "password": {
          "valueFrom": "mongo-password"
        }
      }
    }
  },
  "pool": {
    "minReady": 1,
    "maxWorkers": 1
  }
}
```

Rules:

- every key must match a Binding ID in the immutable Host registry;
- `provider`, `alias`, and `instance` do not exist and are rejected as
  unknown fields;
- one App can configure one entry per Binding ID in v1;
- `config` is an opaque JSON object. The Host validates JSON depth and size
  but does not interpret members. Omission supplies an empty object. The limit is 256 KiB per Binding;
- a secret reference is exactly `{"valueFrom":"<secret-key>"}`; inline secret
  values are forbidden;
- App `net`, `fs`, `env`, and `stdio` entries must be statically
  provable subsets of the manifest. Omission means deny all in that class;
- the manifest, not the App, selects required Capsid modules and sandbox profiles;
- in `capsid/app-v3`, each Binding entry optionally accepts `"envName"` (`[A-Za-z_][A-Za-z0-9_]*`, `<= 256` bytes, forbidding `"__proto__"`, defaulting to `<id>`) to mount the frozen Binding facade onto `env`; `"envName"` is rejected in `capsid/app-v2`;
- the Host and App configuration validators require Config v2 (`capsid/host-v2` with `capsid/app-v2` or `capsid/app-v3`).

Each Binding manifest rule grants a host, IP or CIDR and one exact port. The App may request a list such as `db.example.com:443,8443`. Every port must be covered by a manifest rule. Database
schemes such as `mongo://` and `mysql://` are not policy syntax:

```text
db.example.com:27017
*.internal.example.com:443
127.0.0.1:6379
10.0.0.0/8:3306
[::1]:6379
[2001:db8::/32]:443
*:27017
```

The App rule must be statically contained by a manifest rule. DNS answers are
not used to prove containment. `*` includes loopback, private, link-local,
metadata, and IPv6 destinations; it still cannot bypass the deployment's
network namespace, routing, or firewall.

The `env` field is reserved in v1: it is parsed and intersected, but the
Binding Runtime has no gated accessor and the Host injects no values. It should
remain empty until a copied immutable environment API exists.

### 2.4 JavaScript package interface

```js
export default function createBinding({ config, secrets, log, onShutdown }) {
  let client;

  return {
    async find(input, call) {
      client ??= await createClient({
        ...config,
        password: secrets.password,
      });

      return client.find(input, { signal: call.signal });
    },
  };
}
```

- The default export is a synchronous factory and cannot return a Promise.
- Factory initialization can perform pure JavaScript computation only. Native
  I/O and timers require an active Binding call token.
- `config` and `secrets` are deeply frozen null-prototype objects.
- `log` is frozen and provides
  `debug/info/warn/error(message, fields?)`; Capsid attaches App,
  Generation, Binding, and request metadata. The object belongs to exactly one
  Binding and carries its Binding ID; a call from any other Binding is rejected.
  Because Binding globals are not shared, another Binding cannot obtain the
  object through JavaScript at all.
- Own enumerable functions in the returned object become public methods. A
  package exports 1–128 methods.
- Method names are valid JavaScript identifiers no longer than 64 bytes.
  `constructor`, `prototype`, `__proto__`, `then`, `catch`, and
  `finally` are rejected.
- A User method takes zero or one structured input. The implementation receives
  `(input, call)`.
- `call` is frozen and contains `requestId`, `deadline`, and a
  Binding-Runtime `AbortSignal`.
- A method may return a value or Promise; User-side completion is always
  asynchronous.
- A closure may own a connection pool. Native handles are owned by the Binding
  ID and can survive across requests for that Binding, but cannot cross to
  another Binding.
- `onShutdown(fn)` registers up to 64 cleanup callbacks per Binding (callable
  during factory init or inside method execution; runs in reverse Binding
  creation order and LIFO within each Binding on graceful worker `SHUTDOWN`,
  under the Binding's own capability context). Callback execution (starting
  after User/RPC queues and existing channels are quiesced) is bounded by a
  hard 1,000 ms worker ceiling (QuickJS interrupt handler + libuv timer).
  Independently, the Host's 2,000 ms `kShutdownGrace` starts at
  `request_shutdown()` (even under command backpressure) and escalates to
  `SIGKILL` / `TerminateProcess` at the deadline, followed by process exit and
  reap.

The worker generates the User facade; packages do not provide `user.js`:

```js
import mongo from 'capsid:binding/mongo';

const rows = await mongo.find({
  collection: 'users',
  filter: { active: true },
});
```

The synthetic ESM has one frozen, null-prototype default export. Calls outside
an active request async context return a rejected Promise. Binding code cannot
import `capsid:binding/*` or call another Binding.

### 2.5 Logging boundary

Binding logs do not reuse forgeable User text. The worker sends an exact,
dedicated frame:

```text
binding-id:u16 | level:u16 | message:u32 | fields-json:u32
```

- `fields` must be a plain object. Arrays, proxies, unserializable values,
  and message/fields payloads over 16 KiB are rejected.
- Before emission, current Binding secret plaintext is redacted from both the
  message and JSON-escaped fields.
- The log function authenticates its caller: the Binding ID captured in the
  function must match the authoritative Binding identity (the dispatch window,
  or the loading Binding during factory warm-up). A mismatch throws and emits
  nothing.
- The Host requires the exact frame flag, no trailing bytes, valid ID/level,
  and duplicate-rejecting JSON. It canonicalizes fields as one JSON object, so
  fields cannot inject a second log line.
- Only the Host adds `application` and `generation`; the authenticated frame
  supplies `binding`, and the protocol header supplies `request`.
- Warm-up uses the same decoder. A malformed Binding log fails warm-up and is
  never downgraded to ordinary text. Secret values enter neither snapshots nor
  logs.

## 3. Runtime and capability isolation

### 3.1 Three distinct policy layers

```text
ProcessSandbox
    = User OS requirements
    ∪ every Binding sandbox profile loaded in this worker

UserCapabilityPolicy
    = Host User policy ∩ App User permissions

BindingCapabilityPolicy[bindingId]
    = Binding manifest maximum ∩ App Binding resources
```

Every native operation performs:

```cpp
authorize(origin, operation, resource);
```

The origin comes from native state attached to the `JSContext` or handle:

- User Runtime code consults only `UserCapabilityPolicy`;
- each Binding Runtime has its own `JSContext`; Binding code consults the
  policy for the Binding ID of that context's current dispatch window;
- a missing runtime origin or Binding context fails closed;
- JavaScript arguments cannot set or override origin or Binding ID;
- native handles record runtime domain, Binding ID, and access mode at creation
  and recheck ownership on later operations.

### 3.2 Process union does not grant User authority

Seccomp and Landlock are process-level controls. A Binding filesystem-write
profile can enlarge the worker's kernel syscall/path union, but cannot enlarge
the User JavaScript API:

- User code cannot import Binding-only core, filesystem, SQLite, WASI, or
  POSIX-socket modules;
- `capsid:fs` remains the existing User facade and still needs Host User
  policy authorization;
- a Binding grant adds no method to a User facade;
- User filesystem gates consult only the User policy even when Landlock admits
  a Binding path;
- Binding filesystem gates consult only the current Binding policy;
- File, Socket, SQLite, WASI, and Stream handles cannot be structured-cloned;
- FFI, native add-ons, raw sockets, `createFromFD`, and User WASI remain
  forbidden.

For example, the process Landlock union may include:

```text
User:
  read /srv/apps/orders/public

Mongo Binding:
  read  /etc/capsid/mongo
  write /var/lib/capsid/mongo
```

The User native gate still rejects both Mongo paths, and the Mongo gate rejects
the User path.

### 3.3 Modules and permanently denied capabilities

Module authorization and operation authorization are independent.
`capsid:internal/core` is a hardened Binding surface: client network,
filesystem, watch, SQLite, WASI, global `fetch`, and WebSocket operations
still pass the current Binding policy and native-handle owner checks.

The exact twelve grantable modules and their transitive dependencies are
defined in [Binding permissions](../../reference/security/binding-permissions.md). Known forbidden examples
include `capsid:ffi`, `capsid:worker`, `capsid:http-server`,
`capsid:process`, `capsid:signals`, `capsid:internal/worker`, and
`capsid:posix-socket`.

Listeners, `bind/listen/accept`, AF_UNIX, raw sockets, arbitrary descriptors,
dynamic libraries, spawn/exec, workers, process control, signals, and SQLite
extension loading remain unavailable regardless of manifest content.

## 4. Linux sandbox profiles

### 4.1 Explicit profiles, never inferred syscalls

Static source scanning cannot reliably derive all syscalls. Dynamic code paths,
TJS/libc versions, CPU architectures, and error paths make traces incomplete.
Therefore `sandbox.requires` selects only Capsid-defined, versioned profiles:

| Profile | Capability |
| --- | --- |
| `network-client` | DNS and IPv4/IPv6 TCP/TLS/UDP clients |
| `filesystem-read` | read-only files and directories |
| `filesystem-write` | write/create/truncate/sync and controlled rename/remove |
| `filesystem-watch` | inotify/fswatch operations |
| `sqlite` | SQLite file I/O, locks, positional I/O, sync, and truncate |
| `wasi` | controlled WASI preopens and execution |

Profile names and meaning are fixed by the build. Unknown, unsupported, or
unimplemented profiles reject startup. Profiles are tied to the Capsid/TJS
compatibility identity; a vendor upgrade requires a new audit.

`strace` and seccomp audit logs can discover omissions but never generate a
production allowlist automatically. A syscall absent from a profile stays
denied at runtime. Resource/profile consistency is checked before spawn; see
[Binding permissions](../../reference/security/binding-permissions.md).

### 4.2 Seccomp and Landlock boundaries

The strict sandbox supports the client-side stream/datagram sockets,
`connect`, send/receive, DNS, TLS, event-loop, and memory operations needed
by ordinary MongoDB, MySQL, and Redis clients under `network-client`.

Every profile union still denies:

- `bind`, `listen`, and `accept`;
- Unix-domain and raw sockets;
- clone, fork, and exec;
- ptrace, BPF, perf, and io_uring;
- mount and namespace mutation;
- executable memory.

Seccomp starts with permanent denies and adds a fixed syscall subset per
profile; no profile overrides a permanent deny. Landlock uses explicit read
and write masks and installs the union of User and Binding path rules.
Directory write access can create, update, delete, and rename ordinary files
inside the authorized directory, but cannot create devices, FIFOs, Unix
sockets, or escape the directory.

`filesystem-write` requires a Landlock ABI that can express the required
mask. An older kernel fails startup instead of weakening protection. Client
profiles do not enable user-selected local bind addresses and do not open the
process-wide `bind` syscall.

Privileged Linux conformance tests execute real read, write, rename, unlink,
mkdir, watch, SQLite, TCP connect, and WASI workloads. Each profile also proves
that fork, AF_UNIX, raw sockets, bind, and executable mappings are denied. CI
runs `ctest -L sandbox` as root and treats Skip 77 as failure.

Network namespaces, firewalls, and cgroups are prepared by the deployment.
Binding manifests cannot create or mutate them.

### 4.3 Startup proof

Before spawn, the Host computes:

```text
EffectiveBindingPolicies
EffectiveSandboxProfiles
LandlockPathRules
SandboxProfileDigest
```

Profiles and kernel paths are unioned across Bindings, but runtime native
policies remain separate. Startup proceeds in this order:

1. receive and validate `HELLO`;
2. receive zero or more Binding descriptors and the App bundle as bounded
   bytes, without executing JavaScript;
3. recanonicalize sandbox requirements and compare the Host digest;
4. enter configured namespaces and set rlimits and `no_new_privs`;
5. install Landlock and the seccomp TSYNC filter;
6. run side-effect-free negative sandbox probes;
7. create the User Runtime plus one Binding Runtime per Binding (or only the
   User Runtime for a zero-Binding worker) and load code;
8. return READY with the sandbox proof.

READY (FetchRPC v4) includes sandbox proof fields (before the mandatory 8-byte v4 capability tail):

```text
applied_feature_bits
seccomp_mode
landlock_abi
network_namespace_identity (when configured)
sandbox_profile_digest
```

The Host compares every required field. A successful install and proof show
that the intended profile was applied; profile conformance and Binding
integration tests are still required to prove application behavior. A
zero-Binding worker retains the existing baseline sandbox identity.

## 5. Dual runtimes and asynchronous RPC

### 5.1 Event loop and async ownership

With Bindings, the TJS overlay supports one Capsid-owned `uv_loop_t`, one
independent TJS/QuickJS runtime per Binding attached to that shared loop, plus
the User runtime. Each runtime has a separate Promise-job pump and runtime
teardown that does not close the shared loop. The scheduler pumps User and
Binding jobs fairly and enters only one runtime at a time.

No second thread is created; `clone/clone3` remains denied. Runtime/context
opaque state replaces process-global runtime assumptions. Per-Binding RPC
state (captured Promise/AbortController intrinsics, method table, factory
object) lives in a table keyed by Binding ID; no `JSValue` is stored or
decoded in a runtime that did not create it.

A Binding async context carries:

```text
BindingToken
Optional BindingCallToken
```

The Binding token controls capability and handle ownership. The call token
controls request metadata, deadline, abort, and the result receiver.
Connection-pool continuations retain the Binding token across requests.

### 5.2 Call queues

C++ owns `user_to_binding` and `binding_to_user` queues:

1. the User facade creates a Promise;
2. Capsid validates the active request, Binding, method, deadline, and quotas;
3. input is cloned into a C++ neutral value;
4. the call is queued and the Promise is returned immediately;
5. the scheduler invokes the method in that Binding's own Runtime;
6. `Promise.resolve()` normalizes synchronous and asynchronous returns;
7. result or error is cloned into the return queue;
8. the User Runtime resolves or rejects the original Promise.

Binding code never synchronously re-enters the User Runtime and cannot invoke
another Binding.

### 5.3 Structured clone

Allowed values:

- `undefined`, `null`, Boolean, Number, BigInt, String, and Date;
- ArrayBuffer copied without transfer/detach, and Uint8Array;
- Array, plain object, and null-prototype object.

Rejected values:

- Function, Promise, and Symbol;
- getters and setters; inspection never invokes a getter;
- cycles, Map, Set, and weak collections;
- Error, RegExp, and custom class instances;
- proxies that cannot be safely enumerated;
- every socket, file, SQLite, WASI, stream, or other native handle.

Fixed bounds:

- 1 MiB encoded value in either direction;
- maximum depth 64;
- at most 10,000 aggregate nodes/properties;
- at most 64 outstanding Binding calls per request;
- at most 1,024 outstanding Binding calls per worker;
- each Binding Runtime has an independent heap capped by the smaller of 64 MiB
  and the effective User heap limit. A worker with no Bindings creates no
  additional runtimes and skips the separate RPC bridge bytecode.

Managed and local hosts pass the configured Worker memory budget to workers
with Bindings, including local inspector sessions. For a finite Worker memory
budget or address-space guard, apply each ceiling
independently. Reserve the configured User heap and 8 MiB for native startup
allocations, then divide the rest equally across all configured Bindings.
This can only reduce the per-runtime cap. A cap below 2 MiB fails startup
before creating any Binding runtime. A heap that passes this check can still
be too small for bootstrap. A Binding bootstrap failure rejects startup before
READY. The reserve is a planning allowance.
Native memory, file mappings and SQLite caches are outside QuickJS accounting.
A cgroup can still run out of memory. `CAPSID_PERF_DIAG` reports the effective
Binding count and per-runtime byte limit in `BINDING_HEAP_DIAG`.

A synchronous native operation may return between timer ticks. Recheck
an explicit call deadline before delivering a result. SQLite VM progress
and lock contention use the active call scope, including after an await.
A timed-out SQLite statement may be retried on the same connection after
reset. Check transaction state before continuing after an interrupt.

Cancellation or deadline expiry aborts related calls. Undispatched calls are
removed; late results from dispatched calls are discarded without destroying a
shared connection pool. An ordinary throw/rejection fails one call. Binding
Runtime OOM, an uninterruptible loop, or fatal runtime error poisons the worker
and uses normal recovery replacement.

## 6. ABI, protocol, and Generation identity

The Host loads bindings through ABI v8.
Bindings use an additive, versioned descriptor API:

```c
typedef struct capsid_binding_descriptor {
    uint32_t struct_size;
    uint32_t version;
    const char *binding_name;
    capsid_bytes source;
    capsid_bytes config_json;
    const capsid_binding_secret *secrets;
    uint32_t secret_count;
    const capsid_binding_policy *policy;
    const capsid_sandbox_requirements *sandbox;
} capsid_binding_descriptor;

capsid_result capsid_worker_load_binding(
    capsid_worker *worker,
    const capsid_binding_descriptor *binding);
```

The API copies descriptors, source, config, secrets, and policy before return.
`capsid_worker_load_binding()` is valid only before the App bundle.

Worker protocol (FetchRPC v4):

```text
HELLO
LOAD_BINDING(mongo...)
LOAD_BINDING(redis...)
LOAD_BUNDLE(app...)
READY + sandbox proof
```

`LOAD_BUNDLE` seals the Binding set. Zero `LOAD_BINDING` messages use the
existing single-runtime path.

Generation Identity v2 includes a sorted `binding_set_digest` over:

- Binding ID;
- manifest and source digests;
- canonical config digest;
- effective permission digest;
- sandbox requirement/profile digest;
- secret key ID and opaque secret revision;
- Binding Runtime compatibility version.

Secret values enter neither digest, disk, logs, nor audit records. Worker
replacement and Host recovery use the committed immutable Binding snapshot,
not later registry contents.
