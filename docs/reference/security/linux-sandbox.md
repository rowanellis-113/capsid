# Linux strict sandbox

Set `strict_sandbox = 1` in the C API or run the local Host with
`--strict-sandbox on`. Only the Host can select the sandbox. See
[platform support](../platform-support.md#strict-sandbox) for macOS and
Windows controls.

## Strict baseline

Linux workers close unrelated descriptors and start with an empty process
environment. Strict workers also close the standard streams. Application
logs travel over FetchRPC. The worker validates HELLO and installs the
sandbox before parsing the bundle.

All four `WORKERLET_SANDBOX_FEATURE_STRICT_BASE` controls must succeed.

| Control | Effect |
| --- | --- |
| Resource limits | Bound process resources before execution. |
| `no_new_privs` | Prevent the worker from gaining new privileges through execution. |
| Landlock | Limit filesystem access to required runtime files and explicit grants. |
| seccomp BPF | Restrict system calls to the worker's enabled operations. |

The worker reads a configured CA bundle before installing Landlock. The
bundle path stays outside the application's file grants. When the worker
needs background operations such as hostname resolution, startup prepares
them before seccomp restricts thread creation.

A missing mandatory feature stops startup. A successful launch reports
the applied controls in READY.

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

ABI v8 `workerlet_resource_limits.enabled_fields` distinguishes "unset" from "explicitly zero". Supported fields:

- `file_descriptors` → `RLIMIT_NOFILE`;
- CPU quota/period → `cpu.max`;
- CPU weight → `cpu.weight`;
- memory high/max/swap max;
- PID max.

`WORKERLET_RESOURCE_UNLIMITED` and `WORKERLET_RESOURCE_PIDS_UNLIMITED` map to
the kernel value `max`. The runtime saves, writes and checks the values.
On failure it attempts to restore them in reverse order. It verifies
membership before HELLO. The Host owns directory cleanup.

With an enforced worker cgroup limit above 256 MiB, the managed Host can
lift the SDK's implicit address-space guard. The kernel memory limit stays
in effect. See [platform limits](../../design/host/platform-resource-limits.md).

### Network namespace

`sandbox_network_namespace_fd` accepts a host-configured Linux network namespace fd. A non-negative fd requires strict mode and implicitly requires `WORKERLET_SANDBOX_FEATURE_NETWORK_NAMESPACE`.

The runtime validates the fd type, compares the inode after entering the namespace, and leaves caller fd ownership unchanged. The host is responsible for veth, route, DNS, firewall/NAT, and namespace lifecycle; the runtime does not set up networking for the host.

## Egress network policy

When both `egress_policy` and `capability_policy->net_policy` are `NULL`, all
outbound requests are denied (and when `capability_policy != NULL`,
`capability_policy->net_policy` is mandatory; `egress_policy` intersects with it
whenever `egress_policy != NULL`). Rules can match exact ASCII hostnames,
one-label wildcards such as `*.example.com`, numeric IP addresses or
canonical IPv4 and IPv6 CIDRs.

Check the hostname, each resolved address and each redirect. Denials
take precedence for `fetch()`, outbound `EventSource` and pooled HTTP/1.1
and HTTP/2 connections. A domain grant covers addresses returned by DNS,
including protected ranges. For untrusted workloads, combine hostname
rules with CIDR restrictions, a network namespace and a firewall.

Direct requests to protected numeric addresses need an explicit IP or CIDR
grant even when `default_action` allows other destinations. These include
loopback, link-local, private and unique-local addresses, metadata-adjacent
ranges, multicast, unspecified and documentation addresses. The IPv6 list
also covers discard (`100::/64`), NAT64 (`64:ff9b::/96`, `64:ff9b:1::/48`),
SIIT (`::ffff:0:0:0/96`), former site-local (`fec0::/10`), 6to4 (`2002::/16`),
Teredo (`2001::/32`) and benchmarking (`2001:2::/48`).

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
