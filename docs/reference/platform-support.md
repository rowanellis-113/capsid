# Platform Support Overview

Capsid v0.7.0 supports native strict sandboxing on **Linux, macOS and Windows**.
All three run the local Host and embedded workers. Linux also supports the
managed Host for multi-tenant production deployments.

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
`CAPSID_SANDBOX_FEATURE_PLATFORM_STRICT_BASE` mask and check any additional
features in `CAPSID_EVENT_READY.flags`. See the [embedding API](embedding-api.md#cross-platform-strict-sandbox-and-automatic-ready-proof-verification)
and [sandbox design](../design/runtime/worker-sunk-cross-platform-sandbox.md).

For untrusted multi-tenant production deployments, use the Linux managed
Host and verify [namespace, network and cgroup prerequisites](security/linux-sandbox.md).
The macOS and Windows backends provide native worker isolation for embedding
and local use. The [security policy](../../SECURITY.md) defines the supported
production boundary.

## Unified Capability Contract (Three-Platform Intersection)

Run one application with `--app-dir` on any platform. Use `pool.workers` or
`--workers` for multiple workers behind one port. The pool routes requests
to the least busy worker, rotates ties and replaces workers after a crash.
If no worker is ready, the Host returns HTTP 503, including for WebSocket
handshakes, until shutdown closes the listener.

Shared capabilities include the following.

- Runtime C ABI (spawn/request/credit/streaming)
- Native strict sandbox for local and embedded workers
- `capsid-worker` (txiki.js + `quickjs-turbo` + restricted core)
- `capsid-bytecode-compile` (trusted bytecode)
- Unified local dev Host (`--app-dir`, single or multi-worker via `pool.workers` / `--workers`, `capsid/app-v2` and `capsid/app-v3`)
- Native Module Worker (`capsid/app-v3`: three-argument `fetch(request, env, ctx)`, recursively frozen `env`, and bounded `ctx.waitUntil()`)
- Global `EventSource` client & policy-isolated HTTP/1.1 + HTTP/2 outbound connection pooling
- Listener-level CORS (`listeners[].cors` via `--host-config` locally and in managed `host.json`; shared engine)
- Egress network policy (egress host/address rules)
- Capability policy (modules/permissions/environment snapshot)

### Platform differences

- Host `--mode managed` (coordinator/Admin/multi-App): Linux only; macOS/Windows exit after a direct CLI message
- `capsid:fs` (read/stat/list): fully supported on Linux; degraded but usable on macOS/Windows, and always rejects symlink/reparse paths (macOS: `openat(O_NOFOLLOW)` dirfd walk; Windows: drive-letter absolute paths, reparse points rejected)
- The Host verifies the native strict mask for each OS. Linux namespace and cgroup flags apply only to Linux.
- `SO_REUSEPORT` socket option: available on Linux/macOS only; the local Host uses a pool-owned shared acceptor on all platforms
- Worker CPU affinity: full on Linux; current processor group only on Windows; none on macOS
- `RLIMIT_AS` / `RLIMIT_NOFILE` / `RLIMIT_CORE`: semantics differ by platform, so there is no unified commitment
- Secure `bindingsRoot` scanning for local Binding development: Linux/macOS
  (POSIX owner/mode + fd-relative scan) and Windows native-dev
  (reparse-point/hard-link rejection, token-derived trusted-owner SID checks
  including Administrators/SYSTEM only when the token permits, and broad-group
  writable ACL rejection). Windows runs the Binding Runtime and native gates,
  but Linux sandbox profile enforcement remains Linux-only
- Single-worker loopback CDP inspector (`--inspect*` in `LocalDevHost` with `workers == 1`): build-gated via `-DCAPSID_ENABLE_DEBUGGER=ON` (`OFF` by default in release and production builds)

Use the platform controls above when choosing which features to require at READY.

## Platform Builds

Use [building from source](../guides/build-from-source.md) for shared setup and commands,
[releases](../guides/install-packages.md) for published asset architectures, and
[getting started](../guides/run-application.md) for a trusted local application.

### Linux

- Linux builds produce four native archives across `x86_64` and `arm64`: `manylinux_2_28` glibc packages (`capsid-<version>-linux-gnu-x86_64.tar.gz` and `capsid-<version>-linux-gnu-arm64.tar.gz`, `<= GLIBC_2.28` with static `libstdc++`/`libgcc`/OpenSSL/c-ares/Boost) and fully static musl packages (`capsid-<version>-linux-musl-x86_64.tar.gz` and `capsid-<version>-linux-musl-arm64.tar.gz`), plus matching `capsid-bench-tools` archives. See [release selection](../guides/install-packages.md#development-package-matrix);
- `CAPSID_ENABLE_LTO`, `CAPSID_ENABLE_ASAN/UBSAN/TSAN`, fuzz, and `CAPSID_GENERATE_LINK_MAP` are available; under ASan/TSan builds `capsid_worker_config_init` defaults `process_memory_limit` to `0` so sanitizer shadow memory is not blocked by `RLIMIT_AS`;
- strict sandbox requires the kernel to provide seccomp and Landlock; cgroup/namespace capabilities are delegated by the host. When a delegated cgroup v2 leaf enforces `memory.max` and the effective `worker.memoryMax` exceeds the 256 MiB default SDK `RLIMIT_AS` guard, the Managed Host lifts `RLIMIT_AS` to `0` (`unlimited`) so the worker can retain more than 256 MiB inside its cgroup budget; without a delegated cgroup leaf, the 256 MiB `RLIMIT_AS` guard remains active and higher `worker.jsHeap` requests fail closed before spawn. See [Linux strict sandbox](security/linux-sandbox.md) and [platform resource limits](../design/host/platform-resource-limits.md) for the detailed contract.

### macOS

- Built natively with system Clang. macOS builds produce separate archives for Apple Silicon (`capsid-<version>-darwin-arm64.tar.gz`) and Intel (`capsid-<version>-darwin-x86_64.tar.gz`), built on native runners rather than as universal binaries;
- The unified local dev Host (`--app-dir`, single or multi-worker) is part of the three-platform unified contract and uses one pool-owned shared acceptor;
- `capsid:fs` is degraded but usable: readText/stat/list behave consistently with Linux, implemented as a component-by-component `openat(O_NOFOLLOW)` dirfd walk; symlinks are always rejected;
- There is no API equivalent to `sched_setaffinity`; CPU affinity tests are skipped with CTest 77;
- Resource limits. `process_memory_limit` unifies with Linux/Windows at the **256 MiB** SDK default (`0` under ASan/TSan), enforced in-worker via `task_info(mach_task_self(), TASK_VM_INFO)` `phys_footprint` checks (`_exit(137)` on breach), alongside `worker.jsHeap` (QuickJS heap limit) and `worker.fileDescriptors` (`RLIMIT_NOFILE`);
- `--strict-sandbox on` / `strict_sandbox = 1` installs default-deny XNU Seatbelt (`sandbox_init_with_parameters`), `PT_DENY_ATTACH`, and `POSIX_SPAWN_CLOEXEC_DEFAULT` (`CAPSID_SANDBOX_FEATURE_DARWIN_STRICT_BASE`; see [worker-sunk cross-platform strict sandbox](../design/runtime/worker-sunk-cross-platform-sandbox.md)). `--mode managed` remains Linux-only and fails directly at the CLI ("managed coordinator requires Linux strict sandbox").

### Windows

- Built with MSVC + Ninja + vcpkg (static CRT); the Release package is `capsid-<version>-windows-x86_64.zip`;
- The unified local dev Host (`--app-dir`, single or multi-worker) is part of the three-platform unified contract; there is no `SO_REUSEPORT`, and multi-worker serving is dispatched by a pool-level shared acceptor;
- `capsid:fs` is degraded but usable: readText/stat/list behave consistently with Linux; paths accept only `C:/...` (also `C:\...`) drive-letter absolute paths, opened component by component, and reparse points (symlink/junction) are rejected; UNC paths are not supported;
- `--strict-sandbox on` / `strict_sandbox = 1` spawns the worker with a `Low IL` (`S-1-16-4096`) Restricted Primary Token (`CurrentUser` and `Administrators` disabled by default; `%USERPROFILE%` reads and all Medium/High-IL disk/registry writes fail with `ERROR_ACCESS_DENIED`), outer + inner Nested Job Object (`ActiveProcessLimit = 1`, `KILL_ON_JOB_CLOSE`, UI restrictions), and Windows Exploit Guard Mitigations (`CAPSID_SANDBOX_FEATURE_WINDOWS_STRICT_BASE`; see [worker-sunk cross-platform strict sandbox](../design/runtime/worker-sunk-cross-platform-sandbox.md)). Managed Host (`--mode managed`) remains Linux-only and fails directly at the CLI;
- CPU affinity is implemented via `SetProcessAffinityMask`, but only covers the current processor group;
- The worker memory limit constrains **committed memory** via Job Object's `JOB_OBJECT_LIMIT_PROCESS_MEMORY`, wired on non-instrumented first-party Host launches to the resolved finite `worker.memoryMax` (allowing workers configured above 256 MiB, such as `512MiB` / `384MiB`, to retain more than 256 MiB) while preserving the **256 MiB** SDK default Job Object ceiling when `worker.memoryMax` is omitted (and `0` under ASan). `worker.fileDescriptors` is enforced on Windows via a calibrated worker-internal `HandleQuota` above a 16-handle internal reserve (`capsid:fs`, channels, and Binding handles/streams), and Job Object commit limits are semantically different from Linux `RLIMIT_AS` (virtual address space). See [Windows build and platform capabilities](../guides/build-on-windows.md) and [platform resource limits](../design/host/platform-resource-limits.md) for full prerequisites and differences.

## CI Coverage

`.github/workflows/testing-validity.yml` provides five categories of hosted evidence:

- Ubuntu 24.04 Release/LTO + pinned WPT + delegated sandbox;
- Ubuntu ASan, UBSan, TSan;
- Twelve Clang/libFuzzer gates (nine fuzz harnesses plus three corpus checks);
- macOS 15 (`macos-15`) POSIX host-library and native worker contracts;
- `windows-latest` MSVC host-library (platform-neutral matrix + JUnit evidence).

Unsupported scenarios on each platform follow the "skip unless registered" principle or CTest `SKIP_RETURN_CODE 77`; silent green must not substitute for missing coverage. See the [testing guide](../guides/run-tests.md) for current validation instructions and the [dated journal archive](../history/archives/2026-11-17/testing.md.txt) for historical execution logs.

## Selection Recommendations

| Scenario | Recommended platform |
| --- | --- |
| Local development and AI code-generation integration | Linux, macOS, or Windows, any |
| Benchmark reproduction | Linux, using the exact recorded source/build/protocol; a newer release is not the historical baseline |
| Host untrusted applications in production | Linux managed Host with strict mode, verified READY flags and deployment controls |
| Embed a worker with native OS restrictions | Linux, macOS or Windows with strict mode enabled |
| Need managed multi-App / Admin / blue-green deployment | Linux |

When facts conflict, public headers, `docs/data/capability-manifest.json`, build configuration, and CI workflows take precedence; Markdown is only for navigation and explanation.
