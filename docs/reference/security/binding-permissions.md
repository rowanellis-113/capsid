# Binding modules and permissions

Host-installed `workerlet/binding-v1` packages have their own grants.
Check the [application module list](module-permissions.md) separately.
A Binding grant does not authorize the calling app or enable Node.js
compatibility inside a Binding.

Use the [module table](#complete-grantable-module-set) to choose an import,
then check [resource permissions](#resource-permissions) and the
[package recipes](#package-recipes).

The Host validates the manifest in `src/host/config.cc`. The worker compiles
the policy in `src/common/capability_policy.cc`. The
[registry test](../../../tests/test_worker_zero_binding.cc) imports every
grantable module in a real Binding runtime.

The restricted filesystem API omits link creation, ownership, mode and timestamp
changes. After cancellation, a Binding can close existing file and directory
handles but cannot use them for new I/O.

## Authority model

A module import is permitted only when both conditions hold:

```text
module import
    = module built into this workerlet/TJS build
    ∩ module named in the Binding manifest
```

Import permission is not operation permission. A native operation is permitted
only when every relevant layer agrees:

```text
native operation
    = permitted runtime origin and Binding ID
    ∩ permitted module surface
    ∩ required sandbox profile
    ∩ resource inside the manifest maximum
    ∩ resource inside the App's narrower grant
    ∩ process sandbox, namespace, and deployment policy
```

The App cannot add modules or profiles. It can only narrow the manifest's
`net`, `fs`, `env`, and `stdio` resources. Omitting a resource class
means deny all resources in that class. Unknown modules, duplicate entries,
unknown profiles, and inconsistent profile/resource combinations fail closed.

The module loader checks every import, including transitive imports. Listing a
top-level module does not implicitly authorize its dependencies.

Package source and manifests use only `workerlet:*`. After the public name is
authorized, the Binding loader maps it to the pinned TJS implementation inside
the worker. A small audited edge table resolves implementation imports such as
the hashing module's core dependency back to the corresponding public policy
grant. Package code cannot name or grant the private `tjs:*` side directly.

## Complete grantable module set

Exactly these twelve module specifiers are grantable in Binding v1:

| Module | Intended use | Manifest dependencies | Profiles and resource gates | Security notes |
| --- | --- | --- | --- | --- |
| `workerlet:assert` | Assertions used by package code | None | None | Pure JavaScript utility; module gate still applies. |
| `workerlet:getopts` | Argument-like option parsing | None | None | Pure JavaScript utility. Binding factories do not receive process arguments. |
| `workerlet:hashing` | Incremental cryptographic hashes exposed by TJS | `workerlet:internal/core` | None beyond the module gates | The internal-core dependency must be listed explicitly. This does not grant network or file access. |
| `workerlet:internal/core` | Hardened client I/O, filesystem, timer, crypto, compression, WebAssembly, and runtime primitives used by trusted package code | None | The individual operation determines whether `network-client`, `filesystem-read`, `filesystem-write`, or `filesystem-watch` and a matching resource grant is required | This is a workerlet-hardened surface, not unrestricted upstream TJS core. Server, raw-FD, process, FFI, and ambient stdio surfaces are removed or denied. |
| `workerlet:internal/path` | Low-level path parsing and manipulation | None | None | String/path computation only; it does not access the filesystem. |
| `workerlet:ipaddr` | IP address parsing and CIDR operations | None | None | Pure JavaScript utility; it does not grant egress. |
| `workerlet:path` | Public path manipulation API | `workerlet:internal/path` | None | Both the public module and its internal dependency must be listed. |
| `workerlet:readline` | Line-oriented transformation over caller-provided Web Streams | None | No ambient stdio grant | workerlet removes ambient `tjs`/process stdio access. The module can only use streams the caller already possesses. |
| `workerlet:sqlite` | SQLite databases | `workerlet:internal/core` | `sqlite`; database paths must also be covered by effective `fs.read`/`fs.write` grants as required | Extension loading is forbidden. File ownership and path gates remain active for the lifetime of each database handle. |
| `workerlet:utils` | Formatting and inspection helpers | None | None | Pure JavaScript utility. |
| `workerlet:uuid` | UUID generation and parsing | None | None | Does not grant other ambient authority. |
| `workerlet:wasi` | WASI execution with controlled preopens and streams | `workerlet:internal/core` | `wasi`; preopens require matching effective filesystem grants; conventional streams require exact `stdio` grants | No unrestricted host filesystem or inherited process descriptors are exposed. |

There is no wildcard module grant. A package should list only the modules its
single-file `index.js` and all of its transitive imports require.

## Hardened `workerlet:internal/core`

`workerlet:internal/core` is broad because several useful TJS libraries depend on
it, but broad import surface does not mean broad authority.

While Binding code is running, workerlet derives the current Binding ID from
unforgeable native runtime state. Client TCP, TLS, UDP, DNS, global
`fetch`, HTTP/1.1 + HTTP/2 client pooling, redirects, and WebSocket
connections are checked against that Binding's effective egress policy.
`new EventSource(url)` currently runs only inside application request / Module
Worker scopes (calling `new EventSource(url)` inside a Binding RPC throws
`WORKERLET_TOP_LEVEL_IO_DENIED`; Bindings should use `fetch()` to consume outbound
HTTP/SSE streams). DNS names are preflight-checked before `uv_getaddrinfo` via
zero-port host evaluation (`decide_host_any_port`, blocking all-port `DENY`
rules and unmatched numeric protected IPv4/IPv6 literals before resolution);
the selected address and port are checked again after resolution. Reconnects
and async continuations retain the Binding owner token.

Filesystem opens, reads, writes, directory operations, and watches are checked
against the current Binding's effective path policy. Native handles record
their runtime domain, Binding ID, and access mode. A handle cannot be cloned to
the User Runtime or operated by another Binding.

The Binding core surface does not expose a usable server or descriptor escape:

- no TCP, TLS, UDP, HTTP, or WebSocket listener;
- no `bind`, `listen`, `accept`, or arbitrary local bind address;
- no raw `fileno`, `createFromFD`, Pipe, TTY, or raw `core.fs.File`;
- no inherited stdin/stdout/stderr descriptor constants or direct print path;
- no `guessHandle`, process control, signals, worker creation, or FFI.

The frozen `log` object passed to the Binding factory is independent of
`permissions.stdio`. It emits authenticated Binding log frames and performs
secret redaction; it is not an ambient file descriptor.

## Sandbox profiles

Profiles are versioned workerlet capabilities. Packages select profile names;
they never provide raw syscall lists.

| Profile | Required when | Kernel-level effect |
| --- | --- | --- |
| `network-client` | `net.allow` is non-empty or package code performs DNS/TCP/TLS/UDP/HTTP/WebSocket client I/O | Enables the fixed client-side syscall subset. It never enables `bind`, listeners, Unix sockets, or raw sockets. |
| `filesystem-read` | `fs.read` is non-empty | Adds fixed read operations and the effective read paths to the process sandbox union. |
| `filesystem-write` | `fs.write` is non-empty | Adds controlled create/write/sync/rename/remove operations and effective write paths. |
| `filesystem-watch` | Package code watches filesystem paths | Adds the fixed watch syscall subset. Each watched path still needs an effective `fs.read` grant. |
| `sqlite` | `workerlet:sqlite` is listed | Adds SQLite locking, positional I/O, truncate, and synchronization operations. Files remain path-gated. |
| `wasi` | `workerlet:wasi` is listed | Enables the controlled WASI execution profile. Preopens and streams remain resource-gated. |

Profile consistency is validated before a worker starts:

- non-empty `net.allow` requires `network-client`;
- non-empty `fs.read` requires `filesystem-read`;
- non-empty `fs.write` requires `filesystem-write`;
- `workerlet:sqlite` requires `sqlite`;
- `workerlet:wasi` requires `wasi`.

The process-level seccomp and Landlock policy is the union of User requirements
and all loaded Binding requirements. This union never becomes the authorization
decision for JavaScript. User operations still consult only the User policy,
and Binding operations consult only the current Binding policy.

## Resource permissions

### Network

`permissions.net.allow` in a Binding manifest grants a host, IP, or CIDR and one exact port per entry:

```text
db.example.com:27017
*.internal.example.com:443
10.0.0.0/8:3306
[::1]:6379
*:27017
```

An App may request several ports in one entry, such as `db.example.com:443,8443`.
The Host checks each port and its host against the manifest grants. One uncovered
endpoint rejects the deployment. The check uses the configured names and CIDR prefixes. A wildcard is intentionally broad,
including private, loopback, link-local, metadata, and IPv6 destinations;
deployments should prefer narrow targets and use network namespaces/firewalls
as an additional boundary.

### Filesystem

`permissions.fs.read` and `permissions.fs.write` contain canonical absolute
paths. The App may select an equal path or a provable descendant of a manifest
path. The native operation gate and Landlock both enforce the resulting paths.
Granting a Binding path never grants that path to User JavaScript.

`filesystem-watch` is an operation profile, not a path grant. A watched path
also needs an effective read path.

### Standard streams

`permissions.stdio` uses exact stream names. In v1 it is consumed by
`workerlet:wasi` when attaching conventional streams. `workerlet:readline` has no
ambient stdio and the factory's `log` object does not use this grant.

### Environment variables: reserved in v1

The manifest and App schemas currently parse, intersect, serialize, and store
`permissions.env`, but Binding Runtime v1 exposes no gated environment
accessor and the Host does not inject environment values. A non-empty list
therefore grants no usable capability.

Packages should keep `env: []`. This field must not be documented as working
until workerlet provides a copied, immutable Host-supplied environment snapshot
and a per-Binding native accessor. A future hardening change may reject
non-empty lists explicitly; it must not silently expose the Host process
environment.

## Permanently forbidden modules and capabilities

The following known module specifiers are permanently ungrantable:

- `workerlet:ffi`;
- `workerlet:worker`;
- `workerlet:http-server`;
- `workerlet:process`;
- `workerlet:signals`;
- `workerlet:internal/worker`;
- `workerlet:posix-socket`.

All `tjs:*`, workerlet modules outside the exact twelve-entry grantable set,
relative/absolute paths, `file:`, and remote URLs are denied in Binding package
source. Packages must be bundled as one self-contained `index.js`. A dynamic
import is not an escape hatch: it can resolve only a manifest-granted
`workerlet:*` module while an authenticated Binding context is active.

`workerlet:posix-socket` is not grantable even for database clients because its
upstream surface combines client operations with `createFromFD`, listeners,
AF_UNIX, and sensitive socket options. A future client-only facade would need
independent egress, owner, and negative-capability tests before becoming
grantable.

These capabilities remain forbidden regardless of profile unions:

- server/listener operations;
- raw and Unix-domain sockets;
- FFI, native add-ons, and dynamic libraries;
- spawn, exec, worker creation, signals, and process control;
- SQLite extension loading;
- cross-runtime or cross-Binding native handles.

## Package recipes

### Pure computation

```json
{
  "apiVersion": "workerlet/binding-v1",
  "permissions": {
    "modules": [
      "workerlet:assert",
      "workerlet:utils",
      "workerlet:uuid"
    ],
    "net": {
      "allow": []
    },
    "fs": {
      "read": [],
      "write": []
    },
    "env": [],
    "stdio": []
  }
}
```

No sandbox profile is required.

### MongoDB, Redis, or MySQL client

```json
{
  "apiVersion": "workerlet/binding-v1",
  "sandbox": {
    "requires": [
      "network-client",
      "filesystem-read"
    ]
  },
  "permissions": {
    "modules": [
      "workerlet:internal/core",
      "workerlet:utils"
    ],
    "net": {
      "allow": [
        "db.internal.example.com:27017"
      ]
    },
    "fs": {
      "read": [
        "/etc/workerlet/db/ca.pem"
      ],
      "write": []
    },
    "env": [],
    "stdio": []
  }
}
```

Use the database's actual port: MongoDB commonly uses 27017, Redis 6379, and
MySQL 3306. Those are examples, not protocol-specific workerlet syntax. If TLS
credentials arrive through managed secrets and no CA file is read, omit the
filesystem profile and paths.

### SQLite

Only a granted Binding can open `workerlet:sqlite`. Create databases inside a
Binding call. A connection may be retained for later calls by that Binding.
A single existing file grant on Linux permits file operations on that inode.
Grant a dedicated directory when SQLite needs to create a database, journal,
WAL or shared-memory file. An exact file grant never includes siblings.

`new Database(path, { create, readOnly })` defaults to an in-memory database
with creation enabled and read-only mode disabled when options are omitted.
Use `exec(sql)`, `prepare(sql)`, `transaction(fn)`, `inTransaction`, and `close()`.
Image transfer uses `serialize()` and the static `Database.deserialize(bytes)`.

A prepared statement accepts positional values, an array, or a named parameter
object. A single `null` binds SQL NULL and a single `Uint8Array` binds a BLOB.
BigInt inputs must fit a signed 64-bit integer or binding throws `RangeError`.
While parameters are being read, re-entering the same statement throws
`TypeError`. The statement remains usable after a failed bind.
`all(...args)` returns an array of rows. Use its first element for a single row.
There is no `get()`. `run(...args)` returns `undefined`. Use `toString()` for
expanded SQL and `finalize()` to release the statement.

Each Binding runtime can hold 16 SQLite connections. A pending close continues
to count until SQLite releases the connection, including its last statement.
Each connection starts with a suggested 2,000 KiB page cache, no file mapping
and the SQLite default temporary store. Values and rows are limited to 16 MiB,
SQL text to 1 MiB and expression depth to 256. Connection policy rejects
changes to protected cache, mapping, temporary-store and busy settings, external
database attachment and dynamic extensions. Setting the journal mode to
MEMORY is denied, including abbreviated spellings. In-memory databases
retain their default journal mode. These limits do not cap total
memory across connections or result rows.

After a Binding call times out or is canceled, its continuations cannot open,
serialize, prepare or execute SQL on a connection. This does not undo prior
writes. Active calls check the deadline on entry and about every 1,000 SQLite
VM instructions during execution. A busy lock can wait up to two seconds
within the same deadline.
An expired per-call timeout rejects with `TimeoutError`. Inside the Binding, the SQLite interruption reports `errno === 9`. The request deadline
still applies separately. Synchronous I/O and long native extension operations
can delay the next check. The Host retains its process watchdog.

The static `cjk_bigram` FTS5 tokenizer indexes overlapping pairs in Han,
kana and Hangul runs and single characters for one-character runs. Other
text uses SQLite's `unicode61` tokenizer. A one-character query does not
match a character inside a longer bigram run. The built-in sqlite-vec
v0.1.9 module provides `vec0` and distance functions. The file and raw
pointer extensions are unavailable.

`db.serialize()` returns a new `Uint8Array`. `Database.deserialize(bytes)`
copies a rollback-journal SQLite image into a new writable in-memory
connection with the same resource policy. Both operations limit the
image to 16 MiB. The returned copy must also fit in the remaining JS heap of
the exporting Binding. Serialization preserves the caller's transaction.
Use rollback-journal mode for portable snapshots.
The importing Binding owns the new handle.

```js
import { Database } from 'workerlet:sqlite';

export default () => ({
  search(text, query) {
    const db = new Database();
    try {
      db.exec("CREATE VIRTUAL TABLE docs USING fts5(body, tokenize='cjk_bigram')");
      const insert = db.prepare('INSERT INTO docs VALUES (?)');
      const search = db.prepare('SELECT rowid FROM docs WHERE docs MATCH ?');
      try {
        insert.run(text);
        return search.all(query);
      } finally {
        search.finalize();
        insert.finalize();
      }
    } finally {
      db.close();
    }
  },
});
```

Example manifest for file-backed databases

```json
{
  "apiVersion": "workerlet/binding-v1",
  "sandbox": {
    "requires": [
      "filesystem-read",
      "filesystem-write",
      "sqlite"
    ]
  },
  "permissions": {
    "modules": [
      "workerlet:internal/core",
      "workerlet:sqlite"
    ],
    "fs": {
      "read": [
        "/var/lib/workerlet/orders"
      ],
      "write": [
        "/var/lib/workerlet/orders"
      ]
    },
    "env": [],
    "stdio": []
  }
}
```

### WASI

```json
{
  "apiVersion": "workerlet/binding-v1",
  "sandbox": {
    "requires": [
      "filesystem-read",
      "wasi"
    ]
  },
  "permissions": {
    "modules": [
      "workerlet:internal/core",
      "workerlet:wasi"
    ],
    "fs": {
      "read": [
        "/opt/workerlet/wasm"
      ],
      "write": []
    },
    "env": [],
    "stdio": [
      "stdout",
      "stderr"
    ]
  }
}
```

A preopen needs an effective read or write grant. The directory descriptor and
its inheritable rights are restricted to the granted operations. Read-only
preopens do not grant creation or writes. Write-only preopens do not grant
file reads or directory listings. Only exact granted stream names may be
attached.

### Files and native work

In strict mode, name an existing file or directory for each write grant.
Grant an existing parent directory to allow creation of children. Windows
checks the Low Mandatory Integrity Label on the named target itself.
Permission checks reject linked paths, including redirected intermediate
directories. Keep the tree under operator control. A separate process that
can replace a directory during a path operation can race a preflight check.

The restricted core omits ZIP archive helpers. Its asynchronous
`fs.readFile` accepts regular files up to 16 MiB and charges the output to
the Binding heap. It reads the size observed on the open descriptor and
rejects a short read. See [deployment limits](../web-conformance.md#deployment-resource-policy)
for WebAssembly and Web Crypto limits shared with the application.

## Review checklist

Before installing a Binding package, the Host operator should verify:

1. every listed module is imported directly or transitively;
2. no unused module or sandbox profile remains;
3. every network target has the narrowest practical host/CIDR and exact port;
4. every filesystem path is canonical and no broader than required;
5. `env` is empty in v1;
6. the package contains only `manifest.json` and a self-contained
   `index.js`;
7. positive integration tests exercise each requested capability;
8. negative tests prove adjacent targets, paths, server operations, and handle
   transfer remain denied.
