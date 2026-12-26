# Native strict sandbox and worker embedding

Enable `--strict-sandbox on` in the local Host or set `strict_sandbox = 1`
in the C API. The worker installs the platform controls before evaluating
application code. The runtime checks its READY report before admitting work.

[Platform support](../../reference/platform-support.md#strict-sandbox) ·
[Embedding API](../../reference/embedding-api.md) ·
[Compiler review](../../evidence/v0.6.2/2026-12-18-compiler-review.md)

## Choose how to launch a worker

- **Separate executable.** Link the installed `workerlet::runtime`
  target and set `worker_path` to a matching `workerlet-core`.
- **Single executable.** Link `workerlet::runtime` and
  `workerlet::worker_core` from the source tree. Include
  `<workerlet/worker_embed.h>` and dispatch worker arguments at the top of
  `main()`. Use the executable path for worker and compiler launches.

```cpp
if (workerlet_is_worker_cli(argc, argv)) {
    return workerlet_worker_cli_main(argc, argv);
}
```

Both modes start a child process. An embedded build can omit the HTTP Host
and offline compiler with `WORKERLET_BUILD_HOST=OFF` and
`WORKERLET_BUILD_BYTECODE_COMPILER=OFF`.

| Directory | Owns |
| --- | --- |
| `src/common/` | Protocol, policy, validation and READY proof checks |
| `src/runtime/` | Public C ABI, spawning, IPC and sandboxed compilation |
| `src/worker/` | JavaScript execution, Bindings and platform sandboxes |
| `src/host/` | HTTP, Admin API, routing, deployment and worker pools |

CMake includes the common objects in the runtime and worker archives. The
Host cannot include worker-private headers.

## Startup checks

1. Validate requested features for the target OS. Add the native strict
   requirements, restrict inherited descriptors and prepare the worker
   environment. Windows creates the restricted token before spawn.
2. Read the startup frames, map borrowed inputs read-only and load any
   configured CA bundle. The CA file needs no application read grant.
3. Install the OS sandbox before creating the JavaScript runtime.
4. In `workerlet_worker_next_event()`, verify `WORKERLET_EVENT_READY.flags`,
   build compatibility and any Binding proof. A mismatch returns
   `WORKERLET_PROTOCOL_ERROR`.

## Platform controls

| Platform | Strict baseline | Resource accounting |
| --- | --- | --- |
| Linux | Landlock, seccomp, `no_new_privs` and resource limits | Address-space limit, descriptor limit and optional delegated cgroup v2 memory limit |
| macOS | Seatbelt and resource limits. Attachment restrictions depend on debugger and sanitizer settings. | Sampled physical footprint and descriptor limit |
| Windows | Restricted primary token, Job Object and process mitigations | Job commit limit when configured and an internal handle quota |

See the [public masks](../../../include/workerlet/runtime.h) and
[worker limit rules](../host/platform-resource-limits.md) for exact
requirements. Linux namespaces and cgroup settings apply only on Linux.
Use a [managed Linux deployment](../../reference/security/linux-sandbox.md)
for untrusted multi-tenant workloads.

### Compiler lifetime and descriptor ownership

The compiler inherits only the three redirected standard streams.

| Platform | How the child limits inheritance |
| --- | --- |
| Linux | Duplicates the pipe ends, then calls `close_range(3, UINT_MAX, 0)` before `execve` |
| macOS | Uses `POSIX_SPAWN_CLOEXEC_DEFAULT` |
| Windows | Passes an explicit handle list |

If Linux blocks descriptor cleanup, compilation stops before the worker
starts. This also applies in local best-effort mode.

One deadline covers both pipe I/O and process exit. The runtime waits
for the child to exit even after reaching EOF. On timeout or Host
cancellation it terminates and reaps the child and discards partial output.

### Windows Binding write grants

The worker checks UTF-8 grant paths with the Windows UTF-16 file and
security APIs. A directory needs its own effective Low or lower mandatory
label. An inherit-only label applies to descendants. For a file, the worker
checks the containing directory even before file creation. The kernel
checks the token and ACL on each write.

## SDK boundaries

The ABI stays at version 8. Initialize `workerlet_protocol_options` before
setting `spawn_flags`. Windows file grants can require
`WORKERLET_SPAWN_FLAG_WIN32_USER_FS`. Unknown bits return
`WORKERLET_INVALID_ARGUMENT`.

Pair `workerlet_compile_module_bytecode()` with `workerlet_compile_result_free()`,
and `workerlet_immutable_source_create()` with `workerlet_immutable_source_close()`.
The self-spawn header belongs to the source build. The standalone SDK
provides the runtime and separate worker.

[Detailed native control matrix](https://github.com/rowanellis-113/workerlet/blob/1c5137df7edb10b3c1fefe83d2ea3325a6e090e4/docs/design/runtime/worker-sunk-cross-platform-sandbox.md#platform-enforcement-matrix)
