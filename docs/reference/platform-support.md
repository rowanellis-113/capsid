# Platform Support Overview

Reviewed against `v0.6.1` (`0.6.1`; see [Config v2 schema](../design/host/config-v2-schema.md)).
[Current status](release-status.md) distinguishes current interfaces and
source-bound results from historical execution counts.

Capsid's commitments for Linux, macOS, and Windows are split into two independent levels:

- **Native development (native dev)**: the runtime, worker, bytecode compiler, and first-party Host can build, start, and pass platform-neutral tests natively on that platform;
- **Production isolation**: whether untrusted code can be run on that platform. Currently only the Linux strict sandbox fulfills this commitment.

Being able to build does not mean being able to isolate in production. Native builds on macOS and Windows are for development, integration debugging, CI, and benchmarks; production deployments involving untrusted code should use Linux containers or VMs.

## Unified Capability Contract (Three-Platform Intersection)

**The unified local dev Host (`--app-dir`, single or multi-worker) is committed to uniform behavior across the three platforms**: local single-worker and multi-worker pools (`pool.workers` / `--workers`) are available on Linux, macOS, and Windows with identical external behavior (same public port, same READY/drain/request contract). All three run `LocalDevHost` on `GenerationPool` with one pool-owned shared acceptor, least-inflight worker selection with round-robin tie-breaking, and automatic worker replacement on crash/exit, while keeping managed multi-app rollout and Admin control planes Linux-only. If no worker is ready to serve, the endpoint remains available for HTTP 503 responses, including failed WebSocket handshakes, until stop/drain closes it. Only capabilities whose behavior is consistent across all three platforms enter the ✅ list; any capability that is missing, semantically inconsistent, or only partially implemented on any platform is listed separately as a difference.

Unified commitments:

- Runtime C ABI (spawn/request/credit/streaming) ✅
- `capsid-worker` (txiki.js + `quickjs-turbo` + restricted core) ✅
- `capsid-bytecode-compile` (trusted bytecode) ✅
- Unified local dev Host (`--app-dir`, single or multi-worker via `pool.workers` / `--workers`, `capsid/app-v2` and `capsid/app-v3`) ✅
- Native Module Worker (`capsid/app-v3`: three-argument `fetch(request, env, ctx)`, recursively frozen `env`, and bounded `ctx.waitUntil()`) ✅
- Global `EventSource` client & policy-isolated HTTP/1.1 + HTTP/2 outbound connection pooling ✅
- Listener-level CORS (`listeners[].cors` via `--host-config` locally and in managed `host.json`; shared engine) ✅
- Egress network policy (egress host/address rules) ✅
- Capability policy (modules/permissions/environment snapshot) ✅

**Not part of the three-platform unified contract** (therefore treated as unsupported unless a single-platform capability is explicitly used):

- Host `--mode managed` (coordinator/Admin/multi-App): Linux only; macOS/Windows exit after a direct CLI message
- `capsid:fs` (read/stat/list): fully supported on Linux; degraded but usable on macOS/Windows, and always rejects symlink/reparse paths (macOS: `openat(O_NOFOLLOW)` dirfd walk; Windows: drive-letter absolute paths, reparse points rejected)
- strict sandbox: worker-sunk OS sandboxing is available on all three platforms via `strict_sandbox = 1` / `--strict-sandbox on` (Linux: Landlock + seccomp-bpf + `RLIMIT_*` + optional namespaces/cgroup v2; macOS: XNU Seatbelt + `PT_DENY_ATTACH` + `RLIMIT_NOFILE` + in-worker `phys_footprint` ceiling; Windows: `Low IL` Restricted Primary Token + Nested Job Object + Exploit Guard Mitigations + calibrated `HandleQuota`). Multi-tenant untrusted production hosting with namespaces and cgroup v2 remains Linux-only; see [worker-sunk cross-platform strict sandbox](../design/runtime/worker-sunk-cross-platform-sandbox.md)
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

For consistent cross-platform behavior, rely only on the ✅ list; before using any capability from the differences list, branch by platform or pin the deployment to an explicitly supported platform.

## Platform Builds

Use [building from source](../guides/build-from-source.md) for shared setup and commands,
[releases](../guides/install-packages.md) for published asset architectures, and
[getting started](../guides/run-application.md) for a trusted local application.

### Linux

- `v0.6.1` ships four Linux native archives across `x86_64` and `arm64`: `manylinux_2_28` glibc packages (`capsid-<version>-linux-gnu-x86_64.tar.gz` and `capsid-<version>-linux-gnu-arm64.tar.gz`, `<= GLIBC_2.28` with static `libstdc++`/`libgcc`/OpenSSL/c-ares/Boost) and fully static musl packages (`capsid-<version>-linux-musl-x86_64.tar.gz` and `capsid-<version>-linux-musl-arm64.tar.gz`), plus matching `capsid-bench-tools` archives. See [release selection](../guides/install-packages.md#development-package-matrix);
- `CAPSID_ENABLE_LTO`, `CAPSID_ENABLE_ASAN/UBSAN/TSAN`, fuzz, and `CAPSID_GENERATE_LINK_MAP` are available; under ASan/TSan builds `capsid_worker_config_init` defaults `process_memory_limit` to `0` so sanitizer shadow memory is not blocked by `RLIMIT_AS`;
- strict sandbox requires the kernel to provide seccomp and Landlock; cgroup/namespace capabilities are delegated by the host. When a delegated cgroup v2 leaf enforces `memory.max` and the effective `worker.memoryMax` exceeds the 256 MiB default SDK `RLIMIT_AS` guard, the Managed Host lifts `RLIMIT_AS` to `0` (`unlimited`) so the worker can retain more than 256 MiB inside its cgroup budget; without a delegated cgroup leaf, the 256 MiB `RLIMIT_AS` guard remains active and higher `worker.jsHeap` requests fail closed before spawn. See [Linux strict sandbox](security/linux-sandbox.md) and [platform resource limits](../design/host/platform-resource-limits.md) for the detailed contract.

### macOS

- Built natively with system Clang. `v0.6.1` ships separate thin native archives for Apple Silicon (`capsid-<version>-darwin-arm64.tar.gz`) and Intel (`capsid-<version>-darwin-x86_64.tar.gz`), built on native runners rather than as universal binaries;
- The unified local dev Host (`--app-dir`, single or multi-worker) is part of the three-platform unified contract and uses one pool-owned shared acceptor;
- `capsid:fs` is degraded but usable: readText/stat/list behave consistently with Linux, implemented as a component-by-component `openat(O_NOFOLLOW)` dirfd walk; symlinks are always rejected;
- There is no API equivalent to `sched_setaffinity`; CPU affinity tests are skipped with CTest 77;
- Resource limits (`v0.6.2`): `process_memory_limit` unifies with Linux/Windows at the **256 MiB** SDK default (`0` under ASan/TSan), enforced in-worker via `task_info(mach_task_self(), TASK_VM_INFO)` `phys_footprint` checks (`_exit(137)` on breach), alongside `worker.jsHeap` (QuickJS heap limit) and `worker.fileDescriptors` (`RLIMIT_NOFILE`);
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
| Running untrusted code | **Linux only**, with strict sandbox enabled and READY feature bits verified |
| Need a Windows native host | Windows unified local dev Host (`--app-dir`, single or multi-worker), trusted code only |
| Need managed multi-App / Admin / blue-green deployment | Linux |

When facts conflict, public headers, `docs/data/capability-manifest.json`, build configuration, and CI workflows take precedence; Markdown is only for navigation and explanation.
