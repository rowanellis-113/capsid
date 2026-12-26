# Platform Support Overview

workerlet supports native strict sandboxing and both Host modes (local and
`--mode managed`) on **Linux, macOS and Windows**. All three run embedded
workers, the local Host and the managed Host control plane backed by each
operating system's native kernel isolation.

See [release status](release-status.md) for package and qualification records.

## Strict sandbox

Enable strict mode with [`--strict-sandbox on`](../guides/run-application.md#enable-the-strict-sandbox)
or set `config.strict_sandbox = 1` in the C API. Both the local Host and
the C API default to off. The runtime verifies the worker's platform-specific
sandbox features before reporting READY.

| OS | Strict worker controls | Resource accounting |
| --- | --- | --- |
| Linux | Landlock, seccomp, `no_new_privs`, resource limits | Address-space limits or delegated cgroup v2 memory limits |
| macOS | XNU Seatbelt, `PT_DENY_ATTACH`, descriptor limits | The worker checks its physical footprint |
| Windows | Low-integrity restricted primary token, Job Object, process mitigations | Job Object commit limits and a handle quota |

The same switch works for a separate worker executable and a program that
spawns itself as the worker. Embedded callers can require the portable
`WORKERLET_SANDBOX_FEATURE_PLATFORM_STRICT_BASE` mask and check any additional
features in `WORKERLET_EVENT_READY.flags`. See the [embedding API](embedding-api.md#cross-platform-strict-sandbox-and-automatic-ready-proof-verification)
and [sandbox design](../design/runtime/worker-sunk-cross-platform-sandbox.md).

For untrusted multi-tenant production deployments requiring Linux namespaces
and cgroup v2 tenant memory limits, use the Linux managed Host and verify
[namespace, network and cgroup prerequisites](security/linux-sandbox.md).
The macOS and Windows managed Hosts run the same immutable generation,
zero-downtime rollout, crash recovery and Admin API lifecycle backed by
Seatbelt / `darwin-phys-footprint` (macOS) and Job Objects / restricted
tokens / `windows-job-commit` (Windows), and fail closed at startup if
Linux-only `isolation.cgroupRoot` or Linux-only `isolation.required` features
are configured. The [security policy](../../SECURITY.md) defines the supported
production boundary.

## Local Host and embedded workers

Run one application with `--app-dir` on any platform. Use `pool.workers` or
`--workers` for multiple workers behind one port. The pool routes requests
to the least busy worker, rotates ties and replaces workers after a crash.
If no worker is ready, the Host returns HTTP 503, including for WebSocket
handshakes, until shutdown closes the listener.

All three platforms support Module Workers, [Node.js compatibility flags](../guides/use-nodejs-compat.md),
Fetch, WebSockets, CORS, trusted bytecode and local Bindings. The loopback
[debugger](../design/debugger/single-worker-cdp.md) requires a debugger build
and one local worker.

### Platform differences

| Feature | Linux | macOS | Windows |
| --- | --- | --- | --- |
| Managed Host and Admin API (`--mode managed`) | `AF_UNIX` + `SO_PEERCRED` + `0700`/`0600` | `AF_UNIX` + `getpeereid()` + `0700`/`0600` + barrier `F_FULLFSYNC` | `AF_UNIX` + `SIO_AF_UNIX_GETPEERPID` Peer-SID + allowlist NTFS DACL |
| Read-only `workerlet:fs` paths | `openat2` checks | Component-by-component directory walk | Absolute drive paths, no reparse points |
| Local Binding registry | Owner and mode checks | Owner and mode checks | Allowlist owner SIDs and non-owner write-ACE checks |
| CPU affinity | Supported | Unavailable | Current processor group |
| Native packages | x86_64 and arm64, glibc or static musl | Separate Intel and Apple Silicon builds | x86_64, MSVC static CRT |

All three reject symbolic links in protected paths. Linux namespace and
cgroup controls apply only on Linux. In managed mode a delegated memory
limit above 256 MiB can replace the SDK address-space guard. See
[platform resource limits](../design/host/platform-resource-limits.md).

## Build and verify

[Install packages](../guides/install-packages.md#development-package-matrix) ·
[Build on Linux or macOS](../guides/build-from-source.md) ·
[Build on Windows](../guides/build-on-windows.md)

The [validity workflow](../../.github/workflows/testing-validity.yml) runs
Release/LTO, WPT and delegated sandbox tests on Linux, plus sanitizers,
fuzzing and native macOS and Windows jobs. Record platform skips separately.
For the commands and required evidence, see [Run tests](../guides/run-tests.md).
