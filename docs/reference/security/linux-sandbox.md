# Linux strict sandbox

> Reviewed against `v0.6.1` (`0.6.1`). Release acceptance
> and its limits are recorded in [current status](../release-status.md).
>
> For a cross-platform capability overview and selection guidance, see [Platform Support Overview](../platform-support.md).

The Linux sandbox is configured by the host only through the C ABI; it is not exposed as a JavaScript global, module, or permission prompt.

## Strict baseline

All workers close unrelated inherited fds before initializing txiki.js and start with an explicitly empty environment. Strict mode also closes inherited stdin/stdout/stderr; application logs continue to go through FetchRPC. The bundle is parsed only after HELLO frame and field validation and sandbox installation complete.

`strict_sandbox = 1` requires every item in `CAPSID_SANDBOX_FEATURE_STRICT_BASE` to succeed:

- rlimit;
- `no_new_privs`;
- default-deny Landlock filesystem rules;
- seccomp BPF syscall allowlist.

Landlock opens only resolver/hosts configuration, system CAs, timezone data, the kernel random device, and any User `capsid:fs` `CAPSID_PERMISSION_READ` allow paths read-only. Explicit `tls_ca_bundle_path` PEM files are pre-loaded into worker memory before `apply_sandbox()` and passed directly to `libwebsockets` (never added to Landlock read rules). The application bundle always stays in memory.

seccomp allows the process memory, event loop, DNS, TLS, and IPv4/IPv6 stream/datagram operations required by txiki.js standard `fetch()`; it denies listeners, Unix/raw sockets, process/thread creation, exec, ptrace, namespace/mount changes after sandbox installation, filesystem writes, executable mappings, and kernel interfaces such as key/BPF/perf. Because thread creation is denied after installation, the libuv work pool that `fetch()` hostname pre-resolution runs on is warmed — and the system resolver primed — before the sandbox installs.

Strict mode on Linux requires a supported kernel with usable Landlock and seccomp.
`v0.6.1` Linux packages include both `manylinux_2_28` (`linux-gnu`, `<= GLIBC_2.28`)
and static `linux-musl` archives for `x86_64` and `arm64` (hosted delegated
sandbox CI runs on Ubuntu `x86_64`). If a
mandatory feature is missing, startup fails; READY cannot report a partially
strict worker. For native macOS (Seatbelt + `phys_footprint`) and Windows (Restricted Token + Nested Job + Mitigations) strict sandbox enforcement, see [Worker-sunk cross-platform strict sandbox](../../design/runtime/worker-sunk-cross-platform-sandbox.md).

The operations above describe the **User/zero-Binding baseline**. Explicit
trusted Binding profiles can add client or filesystem operations and paths to
the process-wide seccomp/Landlock union. The User and each Binding still pass
separate native origin/resource gates. A widened Binding process union is not
a User permission grant; see [Binding profiles](binding-permissions.md#sandbox-profiles).

## Optional isolation

`sandbox_required_features` can require:

- user namespace;
- private mount namespace;
- IPC namespace;
- UTS namespace;
- cgroup v2 membership;
- entering a host-preconfigured network namespace.

When a preconfigured network namespace fd is supplied, the runtime enters it via `setns(CLONE_NEWNET)` first before unsharing user/mount/IPC/UTS namespaces (establishing a user namespace first when required without a preconfigured netns fd); all namespace setup happens before Landlock/seccomp.

### cgroup v2

`sandbox_cgroup_path` must be an existing, absolute, delegated cgroup v2 directory. The host is responsible for creating the directory and enabling controllers at the parent level; the runtime does not modify `cgroup.subtree_control`.

ABI v8 `capsid_resource_limits.enabled_fields` distinguishes "unset" from "explicitly zero". Supported fields:

- `file_descriptors` → `RLIMIT_NOFILE`;
- CPU quota/period → `cpu.max`;
- CPU weight → `cpu.weight`;
- memory high/max/swap max;
- PID max.

`CAPSID_RESOURCE_UNLIMITED` and `CAPSID_RESOURCE_PIDS_UNLIMITED` write the kernel `max`. The runtime saves old values, writes each item, and reads back; any failed step triggers a best-effort rollback in reverse order, and it verifies before HELLO that the child PID has entered the target cgroup. Directory cleanup is the host's responsibility. In `v0.4.2`, when a Managed Host delegated cgroup leaf enforces a finite `worker.memoryMax > 256 MiB`, the Host lifts the SDK's implicit `256 MiB` `RLIMIT_AS` guard (`process_memory_limit = 0`) so the worker can use its full cgroup budget while preserving kernel cgroup enforcement (see [platform resource limits](../../design/host/platform-resource-limits.md)).

### Network namespace

`sandbox_network_namespace_fd` accepts a host-configured Linux network namespace fd. A non-negative fd requires strict mode and implicitly requires `CAPSID_SANDBOX_FEATURE_NETWORK_NAMESPACE`.

The runtime validates the fd type, compares the inode after entering the namespace, and leaves caller fd ownership unchanged. The host is responsible for veth, route, DNS, firewall/NAT, and namespace lifecycle; the runtime does not set up networking for the host.

## Egress network policy

When both `egress_policy` and `capability_policy->net_policy` are `NULL`, all
outbound requests are denied (and when `capability_policy != NULL`,
`capability_policy->net_policy` is mandatory; `egress_policy` intersects with it
whenever `egress_policy != NULL`). Rule targets support:

- exact ASCII hostname;
- single-label wildcards of the form `*.example.com`;
- numeric IP;
- canonical IPv4/IPv6 CIDR.

Deny always takes precedence across `fetch()`, outbound `EventSource`, and the policy-isolated HTTP/1.1 + HTTP/2 client pool. Even when `default_action` is allow, protected addresses — including loopback, link-local, private/unique-local, metadata-adjacent, multicast, unspecified, documentation, discard (`100::/64`), NAT64 (`64:ff9b::/96`, `64:ff9b:1::/48`), SIIT (`::ffff:0:0:0/96`), deprecated site-local (`fec0::/10`), 6to4 (`2002::/16`), Teredo (`2001::/32`), and benchmarking (`2001:2::/48`) — still require an explicit IP/CIDR allow for direct numeric targets.

The policy checks the original hostname, every DNS-resolved address, and every redirect. Once a domain and port are allowed at the host stage, the addresses that domain actually resolves to — including private, loopback, link-local, and other protected ranges — are authorized as part of the domain allow (the authoritative resolved-address path). Explicit IP/CIDR deny rules still take precedence, and requests made directly to a numeric protected address still require an explicit IP/CIDR allow. Deployers running untrusted code should not rely on a hostname allowlist alone as a DNS-rebinding boundary; combine it with explicit CIDR deny, network namespace isolation, and host firewall policy. If the capability policy also provides `net_policy`, both must allow.

CA bundle and request/response body limits are host configuration and are not exposed to JavaScript. Certificate chain and hostname verification are not disabled by a custom CA.

## Explicit limitations

- Allowing standard Fetch means seccomp cannot forbid all socket syscalls;
- Landlock is not a network boundary; a network namespace/firewall provides stronger network isolation;
- cgroup/namespace prerequisites are provided by the deployment environment; the runtime does not acquire extra privileges;
- strict sandbox is not a multi-tenant scheduler and does not replace the host's worker pool and auditing;
- capability policy and the OS sandbox complement each other and cannot replace each other.

## Testing and CI

Process tests cover strict enforcement, fd hygiene, namespace, cgroup controller write/read-back/rollback, network namespace inode, direct HTTP/HTTPS Fetch, and custom CA.

When ordinary hosts lack delegation or namespace permissions, the corresponding tests return CTest skip 77. This is not positive evidence. The hosted validity workflow runs `tests/sandbox/run-delegated-sandbox-tests.sh` in a `--privileged --cgroupns=private` container and treats any 77 as a failure.

For maintained commands and the difference between ordinary skips and required
delegated gates, see the [testing guide](../../guides/run-tests.md). The
[testing journal](../../history/archives/2026-11-17/testing.md.txt) preserves earlier commands/results as history.
