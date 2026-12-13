# First-party Host Architecture and Review Boundary

Reviewed against the `v0.5.2` (`0.5.2`) Host (Config v2 `capsid/host-v2` + `capsid/app-v3`/`capsid/app-v2`, Elastic OS Process
Pools, Trusted Bindings, C ABI v8, FetchRPC v4, `v0.4.2` cross-platform worker resource limits, and opt-in single-worker loopback CDP debugging). This page describes the implemented Host, not a
pending M1/M2 work queue. The original milestone design and all checkpoints are
preserved in the historical snapshot linked below. Use
[current status](../../reference/release-status.md) for published release, source,
test and data identities.

## Responsibility Split

| Layer | Owns | Does not imply |
| --- | --- | --- |
| Runtime/C ABI v8 | Worker creation, IPC, bounded queues, request credit, lifecycle and OS sandbox installation | An HTTP listener, deployment policy or tenant scheduler |
| First-party Host | HTTP admission/routing, elastic worker pools, two-stage tenant-fair eviction, tenant cgroup v2 budgets, Upgrade framing, outbound channel dialer, generation rollout, Admin API and metrics | A stable deployment interface or a complete external gateway |
| Application | A self-contained ESM Fetch handler and explicitly authorized capability calls | Ambient filesystem/environment, a raw socket, listener or process |
| Deployment | TLS/gateway policy, DNS/network namespace/firewall, delegated resource roots, secrets and host hardening | Isolation merely because a process started |

[Host embedding](../../reference/embedding-api.md) defines the reusable C/C++ interface;
[configuration](../../reference/host-configuration.md) defines the executable Host input. Host behavior
must not be inferred from an old design checkbox.

## Delivered Modes

| Mode | Data plane | Configuration/authority | Platform boundary |
| --- | --- | --- | --- |
| `local` (`--app-dir`) | One package mounted at `/` with `pool.workers` or `--workers` (plus optional single-worker loopback `--inspect*` CDP debugging when built with `CAPSID_ENABLE_DEBUGGER=ON`) | Managed-isomorphic `capsid/app-v2` or `capsid/app-v3` manifest plus optional `--host-config` | Trusted local integration on Linux/macOS/Windows (Windows uses a shared acceptor, not `SO_REUSEPORT`; replaces retired `single-worker` and `static-pool` CLI modes from `v0.3.1-beta.1`) |
| `managed` | Linux coordinator, immutable generation snapshots, elastic OS process pools (`minReady..maxWorkers`, scale-to-zero, cold queueing, `active_tails`-aware idle protection, two-stage tenant-fair eviction) | `capsid/host-v2` maximums and tenancy budgets intersected with per-version `capsid/app-v2` or `capsid/app-v3` requests | Linux strict sandbox and optional delegated `cgroup v2` prerequisites; deployment API remains experimental |

Local modes with sandbox off are not production isolation. They default to
loopback (`127.0.0.1:8080`) and retain configuration/registry safety checks,
though `--listen` does not enforce loopback-only binding when `--strict-sandbox off`. A Binding grant
uses the same validated package registry and policy intersection in local mode,
but managed secrets and rollout services are not thereby available.

## HTTP and Worker Lifecycle

A worker belongs to one serialized owner loop. The Host loads only an audited
self-contained source bundle or matching trusted bytecode, then waits for READY
and verifies required sandbox/compatibility proof before scheduling requests.
It keeps request, response, deadline, cancellation and byte-credit state per ID.

A response head is forwarded without waiting for a complete streaming body.
Credit is returned after actual downstream consumption; a global queue limit
cannot replace per-request backpressure. Slow clients, client disconnect,
worker exit, timeout and protocol errors have explicit bounded cleanup. A
synchronous CPU timeout or poisoned worker requires replacement, not reuse.

Platform-specific process/event-source operations stay behind adapters. POSIX
uses a Unix socket fd; Windows uses the ABI's CRT fd backed by loopback TCP and
native process/reap mechanics. Business routing/pool code must not treat a
Windows fd as a Unix descriptor or claim Linux security feature bits.

## v4 Channels and WebSocket

The default spawn entry uses FetchRPC v4. Channel-aware hosts use the separately
sized protocol descriptor and explicitly verify effective v4 capabilities.
Matching first-party peers implement A2 layout, confirmation, final Close,
Upgrade-fetch and connection-lifetime extensions. Old peers are not silently
upgraded or downgraded.

Inbound Upgrade uses an admitted HTTP request and Host-assigned channel ID.
WebSocketPair/101 commits the independent connection; application code never
owns the listener or raw RFC 6455 socket. The Host handles frames, masking,
fragmentation, control traffic, transport validation and network write budgets.

Outbound ws/wss uses a Host-resident resolver/TCP/TLS/handshake dialer with the
application's effective egress authority. ACCEPT remains provisional until the
actual result ACK; a phase notification is not proof that ACCEPT is queued.
CANCEL/transport Close stops the real producer and drains its I/O before ACK.
Queue refusal cannot consume IDs, credit or confirmation state.

Physical channels, pending dials, queued bytes and retained incoming owners are
separate bounded resources. A retained local owner after incoming EOF is not a
live network reservation; managed generation liveness accounts for both
atomically, and its original drain deadline still overrides retention.
See the [wire contract](../../reference/protocol/fetchrpc-v4.md) and
[pinned semantics](../../reference/protocol/websocket-semantics.md) for precise behavior and
explicit compatibility/resource differences.

## Managed Generations and Readiness

The coordinator validates the complete Host/App intersection, bundle identity,
Binding/secret snapshot and capacity before staging a generation. A failed
warm-up/health/commit operation must not silently replace a serving version.
Committed generation artifacts are immutable inputs for replacement/recovery.

Admin API and disk state have distinct roles. A successful deploy POST returns
an operation identity; 202 is submission, not serving readiness. Query that
exact operation and expected version within the existing deadline. Require its
terminal active state before the expected first data-plane request. A durable
active document may precede routing publication, so disk status or Host READY
alone is insufficient. Do not conceal rollout failure through deploy/business
retries. The Admin API is local same-euid Unix-socket authority, not public HTTP.

For measurements, the Host owns bind(0) continuously and the controller proves
that child's actual listener identity. Selecting and releasing a free port and
then asking the Host to bind is not an ownership guarantee.

## Security and Bindings

Strict sandboxing is Linux-only and must be verified at READY. User authority,
Binding authority and process-wide seccomp/Landlock unions are distinct.
Trusted Binding filesystem/network profiles do not grant those resources to
User JavaScript. Native handles, runtime origins and Binding IDs remain checked
at every relevant operation; no shared JavaScript heap or native handle crosses
the runtime boundary.

The C API defaults to trusted operation: strict sandbox is off and when both
`egress_policy` and `capability_policy->net_policy` are `NULL`, all outbound Fetch
requests are denied (when `capability_policy != NULL`, `capability_policy->net_policy`
is mandatory and intersects with `egress_policy` whenever `egress_policy != NULL`). Unknown modules, schemas, fields, profiles,
invalid resources and forbidden `tjs:*` names fail closed. The Host retains
ownership, reparse/symlink, file-size and identity checks appropriate to each
platform; local development is not a reason to disable them.

[Capability policy](../../reference/security/capability-policy.md), [Binding design](../bindings/architecture-and-sandbox.md),
[Linux sandboxing](../../reference/security/linux-sandbox.md) and [security](../../../SECURITY.md) are the
normative security references.

## Validation and Performance Boundary

`v0.5.2` (`0.5.2`, building on the qualified `v0.5.1` baseline `c58ba57a` and `v0.5.0` `05953ce7`) ships zero-copy Binding secret scrubbing, prototype-setter-immune Binding RPC array & pure-C arbitrary-precision `BigInt` materialization, strict port/path/secret-key validation, single-pass `bindingsRoot` scanning, per-worker async-reaping eviction memory credits, CDP debugger listener resiliency & `32 MiB` IPC reassembly bounds, fail-closed `safe_fd_read` trailing growth probes, container `--inspect*=<spec>` relay liveness & 4-layer `Dockerfile` caching, the `txiki.js v26.11.0` + `quickjs-turbo` `1188f5e7` (`v0.17.0-turbo.9-28-g1188f5e`) engine upgrade, Native Module Worker (`capsid/app-v3`), `EventSource`, policy-isolated HTTP/1.1 + HTTP/2 client pooling, single-worker loopback CDP debugging, and the seven-platform `manylinux_2_28` + `musl` native package matrix (see [current status](../../reference/release-status.md#published-official-release-v050) and the preserved [v0.3.0 qualification record](../../history/v0.3.0/release-qualification.md)).
Known raw WPT failures and genuine skips remain visible; neither full standards
conformance nor every historical causal issue is claimed closed. Native
Windows/macOS integration is separate from production isolation.

The [latest accepted measurement](../../reference/benchmarks.md) belongs to its
recorded `0.5.0` local rebuild snapshot (`e753aa3`), not the distributed release archives. Diagnostic samples,
an implementation milestone, selected CTest success or a matching source tree
cannot stand in for the declared whole-session protocol and binary/source identity.

## Historical source

The original dated checkpoints and their numbers are preserved byte-for-byte in the
[captured document](../../history/archives/2026-11-17/host-technical-design-review.md.txt). They are not current release instructions.

