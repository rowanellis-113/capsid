# Worker-Sunk Cross-Platform Strict Sandbox and Host/Worker Split

> This design covers the `v0.6.2` development tree, C ABI v8 and FetchRPC v4. See the [release status](../../reference/release-status.md) for published packages and the [compiler and sandbox review](../../evidence/v0.6.2/2026-12-18-compiler-review.md) for the verification scope.

This specification covers two changes in the `v0.6.2` tree.

1. **Physical Host / Worker / Runtime / Common directory and CMake target separation** so external C/C++ embedders can integrate Capsid with **zero external dependencies** (no Boost, OpenSSL, c-ares, or Jansson) in either sidecar (`capsid-worker`) or single-binary self-spawn (`Capsid::capsid_worker_core` + `include/capsid/worker_embed.h`) mode.
2. **Worker-sunk three-platform OS strict sandbox alignment** (`strict_sandbox = 1` / `--strict-sandbox on`) across Linux, macOS, and Windows, eliminating Host-side sandbox duplication and enforcing kernel-level isolation directly inside `capsid-worker` and `Capsid::capsid_runtime`.

## 1. Directory and CMake Target Architecture

The flat `src/` layout is partitioned into four responsibility-scoped directories with a configure-time include firewall:

| Directory | CMake Target | External Dependencies | Responsibility |
| --- | --- | --- | --- |
| `src/common/` | `capsid_common` (`OBJECT`) | None (OS APIs only) | Wire protocol (`protocol.*`), IPC validation & READY proof verification (`ipc_validation.*`), capability & egress policies (`capability_policy.*`, `egress_policy.*`), channels (`channel_io.*`, `channel_registry.*`), response headers, Win32 compat & strict token/job helpers (`sandbox_win32_token.*`) |
| `src/worker/` | `capsid_worker_core` (`STATIC`, in-tree `Capsid::capsid_worker_core`) + `capsid-worker` (`worker_entry.cc`, 5-line `main`) | Vendored txiki.js / QuickJS-Turbo / WAMR / SQLite / mbedTLS / libwebsockets / libuv | Worker runtime (`worker_runtime.cc`), CLI & compile-module entry (`worker_main.cc`), Binding RPC v2, restricted core (`txiki_restricted_core.c`), and OS sandboxes (`sandbox.cc`, `sandbox_darwin.cc`, `sandbox_win32.cc`) |
| `src/runtime/` | `capsid_runtime` (`STATIC`, installed `Capsid::capsid_runtime`) | None (`capsid_common` OBJECTs baked into single self-contained `libcapsid_runtime.a` / `capsid_runtime.lib`) | C ABI v8 spawner & FetchRPC v4 client (`client.cc`), zero-dep sandboxed bytecode compiler & immutable RO source API (`sandboxed_compile.cc`), audit & memory metrics decoders, CPU topology |
| `src/host/` | `capsid_host_core` + `capsid-host` (`-DCAPSID_BUILD_HOST=ON`) | Boost.Asio/Beast, OpenSSL, c-ares, Jansson | First-party HTTP/Admin server, elastic pools, Config v2 policy compiler, managed rollout, local dev host |

### Key Boundary Invariants

- **Zero-dependency embedded build**: With `-DCAPSID_BUILD_HOST=OFF -DCAPSID_BUILD_BYTECODE_COMPILER=OFF`, the source tree provides `capsid-worker`, `Capsid::capsid_worker_core` and `capsid::runtime`. The installed SDK exports `Capsid::capsid_runtime` without Boost, OpenSSL, c-ares or Jansson.
- **Single-archive install compatibility**: `capsid_common` is an `OBJECT` library whose objects compile directly into `capsid_runtime` and `capsid_worker_core`, preserving a single self-contained `libcapsid_runtime.a` / `capsid_runtime.lib` archive in `install(EXPORT CapsidTargets)`.
- **Single-binary self-spawn embedding**: In-tree CMake consumers can link both `capsid::runtime` and `Capsid::capsid_worker_core`, include `<capsid/worker_embed.h>`, dispatch `if (capsid_is_worker_cli(argc, argv)) return capsid_worker_cli_main(argc, argv);` at the top of `main()`, and pass `argv[0]` as `config.worker_path` / `compile_options.worker_path` so the application spawns itself as an OS-sandboxed child worker process.
- **Configure-time `#include` firewall**: `cmake/build_host.cmake` scans every source file under `src/host/` at configure time and aborts if any file includes `"worker/..."`. Shared validation, READY proof verification (`verify_worker_ready_proof()`), and capability policy logic live in `src/common/`.

## 2. Three-Platform Strict Sandbox Alignment

All three platforms share a unified startup lifecycle:

1. **Pre-spawn setup (`src/runtime/client.cc`)**: validates `sandbox_required_features` against `platform_valid_sandbox_feature_mask()`, expands `strict_sandbox = 1` with `platform_strict_base_features(inspector_enabled)`, creates a minimal environment, restricts inherited descriptors (`POSIX_SPAWN_CLOEXEC_DEFAULT` on macOS, `PROC_THREAD_ATTRIBUTE_HANDLE_LIST` on Windows), and on Windows spawns strict workers via `CreateProcessAsUserA` with a Restricted Primary Token (`Low IL` `S-1-16-4096`, `CurrentUser` & `Administrators` disabled by default, `DETACHED_PROCESS`) attached to an outer `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE` Job Object. On Linux, the regular IPC worker closes unrelated descriptors at Worker entry before processing messages.
2. **Pre-sandbox resource preload (`src/worker/worker_runtime.cc`)**: receives `HELLO`, `LOAD_BINDING`, and `LOAD_BUNDLE` over IPC (no JavaScript executed), maps any `borrowed_source_handle` read-only and closes the handle, and pre-reads any explicit `tls_ca_bundle_path` (from `--tls-ca-fd` on Windows or the filesystem on POSIX) into an in-memory PEM buffer passed to `libwebsockets` via `capsid_tjs_set_ca_bundle_pem()`. The CA bundle path is never added to Landlock or Seatbelt read allowlists.
3. **Kernel sandbox installation (`capsid::apply_sandbox`)**: irreversibly installs OS isolation before `TJS_NewRuntimeOptions()` initializes QuickJS/WAMR/User JS.
4. **Automatic READY verification (`src/runtime/client.cc`)**: verifies `CAPSID_EVENT_READY.flags`, the 71-byte `CAPSID_BUILD_COMPATIBILITY_ID`, and (when Bindings are loaded) the full `WorkerReadyProof` automatically inside `capsid_worker_next_event()`, failing closed with `CAPSID_PROTOCOL_ERROR` on any mismatch.

### Platform Enforcement Matrix

| Control Surface | Linux (`src/worker/sandbox.cc`) | macOS (`src/worker/sandbox_darwin.cc`) | Windows (`src/common/sandbox_win32_token.cc`, `src/worker/sandbox_win32.cc`) |
| --- | --- | --- | --- |
| Mandatory `PLATFORM_STRICT_BASE` bits | `RLIMITS \| NO_NEW_PRIVS \| LANDLOCK \| SECCOMP` (`0x000Fu`) | `RLIMITS \| NO_NEW_PRIVS \| SEATBELT` (`0x0403u`; `NO_NEW_PRIVS` omitted under inspector/sanitizers) | `JOB_OBJECT \| RESTRICTED_TOKEN \| MITIGATIONS` (`0x3800u`; plus `RLIMITS` when `process_memory_limit != 0`) |
| Filesystem read/write isolation | Default-deny Landlock V1–V5 (explicit User/Binding allowlists only) | Default-deny XNU Seatbelt (`sandbox_init_with_parameters`, `realpath()` parameterized rules; `libuv` literal `"/"` dummy open only) | Restricted Primary Token (`CurrentUser` & `Administrators` disabled, `S-1-16-4096` `Low IL` `NO_WRITE_UP`); `%USERPROFILE%` reads and all Medium/High-IL writes fail with `ERROR_ACCESS_DENIED (5)`. Explicit `%USERPROFILE%` `capsid:fs` opts in via `CAPSID_SPAWN_FLAG_WIN32_USER_FS`; Binding write directories require Low Mandatory Label (`icacls <dir> /setintegritylevel Low`) |
| Process / exec / debug denial | `PR_SET_NO_NEW_PRIVS`, seccomp denies `fork`/`clone`/`execve`/`ptrace` | `ptrace(PT_DENY_ATTACH)` + Seatbelt `(deny process-fork)` `(deny process-exec*)` | Outer + inner nested Job Object (`ActiveProcessLimit = 1`, `JOB_OBJECT_UILIMIT_*`, immediate `CloseHandle(inner_job)`) + `ProcessChildProcessPolicy` (`NoChildProcessCreation`) |
| Dynamic code / RWX denial | seccomp filters `mmap`/`mprotect` `PROT_EXEC` | Seatbelt `(deny dynamic-code-generation)` (blocks `MAP_JIT` everywhere and anonymous RWX on `arm64`/Hardened Runtime) | `ProcessDynamicCodePolicy` (`ProhibitDynamicCode = 1`, `VirtualAlloc(RWX)` fails with `ERROR_DYNAMIC_CODE_BLOCKED = 1655`) + `DisableExtensionPoints` + `NoRemoteImages` / `NoLowMandatoryLabelImages` |
| Inbound / outbound network | seccomp denies `bind`/`listen`/`accept`; `EgressPolicy` gates outbound | Seatbelt `(deny network-inbound)` `(deny network-bind)`; outbound `remote ip` + `mDNSResponder` + `/private/etc/protocols` only when `allow_network_client` is true | `EgressPolicy` gates outbound; Job Object UI restrictions + Restricted Token |
| Memory ceiling (`256 MiB` unified default) | `RLIMIT_AS` (+ optional delegated cgroup v2 `memory.max`) | In-worker `task_info(mach_task_self(), TASK_VM_INFO)` `phys_footprint` check in QuickJS/Binding interrupt handlers (`& 15u` cadence) + timer + WASM gate (`_exit(137)` on breach) | Job Object `JOB_OBJECT_LIMIT_PROCESS_MEMORY` (committed bytes) |
| File descriptor / handle cap | `RLIMIT_NOFILE` | `RLIMIT_NOFILE` | Calibrated worker-internal `HandleQuota` above a 16-handle internal reserve (`capsid:fs`, channels, Binding handles/streams) |
| Pure-compute bytecode compile (`--compile-module --strict-sandbox`) | `RLIMIT_FSIZE=0` + `RLIMIT_AS` + zero-path Landlock + compute-only seccomp | `RLIMIT_FSIZE=0` + `PT_DENY_ATTACH` + pure-compute Seatbelt (zero FS, zero network, zero Mach lookup) | Single-hop `CreateProcessAsUserA` from `sandboxed_compile.cc` (`--compile-trampolined`) or self-trampoline in `worker_main.cc` (forged `--compile-trampolined` without restricted token exits `108`) |

### Compiler lifetime and descriptor ownership

The compiler receives only the three redirected standard streams. On Linux the child duplicates the pipe ends, then calls `close_range(3, UINT_MAX, 0)` before `execve`. If the kernel or container blocks descriptor cleanup, compilation fails before the worker image starts. This applies even when the local developer explicitly selects best-effort sandbox enforcement. macOS uses `POSIX_SPAWN_CLOEXEC_DEFAULT` and Windows uses a handle list.

The runtime tracks one deadline across pipe I/O and process exit. End-of-file on the pipes does not complete a compilation. The Host may cancel a pending compilation during shutdown. On timeout or cancellation, the runtime terminates and reaps the child and discards partial output.

### Windows Binding write grants

The worker checks each UTF-8 grant through the UTF-16 Windows file and security APIs. A directory needs its own effective Low or lower mandatory label. An inherit-only label applies to descendants. A file grant uses the containing directory, including when the file is yet to be created. The kernel still enforces the token and ACL on each actual write.

## 3. Additive C ABI v8 Surface (`include/capsid/runtime.h` & `include/capsid/worker_embed.h`)

All additions preserve binary compatibility with `CAPSID_ABI_VERSION == 8` and `FetchRPC v4`:

- **Sandbox feature bits `10..13`**: `CAPSID_SANDBOX_FEATURE_SEATBELT` (`1u << 10`), `CAPSID_SANDBOX_FEATURE_JOB_OBJECT` (`1u << 11`), `CAPSID_SANDBOX_FEATURE_RESTRICTED_TOKEN` (`1u << 12`), `CAPSID_SANDBOX_FEATURE_MITIGATIONS` (`1u << 13`), composite `CAPSID_SANDBOX_FEATURE_DARWIN_STRICT_BASE`, `CAPSID_SANDBOX_FEATURE_WINDOWS_STRICT_BASE`, `CAPSID_SANDBOX_FEATURE_PLATFORM_STRICT_BASE`, and widened `CAPSID_SANDBOX_FEATURE_ALL` (`0x3FFFu`).
- **Non-wire `spawn_flags`**: `capsid_protocol_options.reserved16` is renamed to `spawn_flags` (`uint16_t`, zero-initialized by `capsid_protocol_options_init()`), defining `CAPSID_SPAWN_FLAG_WIN32_USER_FS` (`1u << 0`). Unknown bits fail closed with `CAPSID_INVALID_ARGUMENT`.
- **Zero-dep compile & borrowed-source C API**: `capsid_compile_options_init()`, `capsid_compile_module_bytecode()`, `capsid_compile_result_free()`, `capsid_immutable_source_create()`, and `capsid_immutable_source_close()` in `src/runtime/sandboxed_compile.cc`.
- **Single-binary embed header (source-tree CMake only)**: `include/capsid/worker_embed.h` declaring `capsid_is_worker_cli()` and `capsid_worker_cli_main()` for in-tree / `FetchContent` consumers linking `Capsid::capsid_worker_core` (intentionally excluded from standalone binary SDK tarballs).

## 4. Production Isolation Guidance

Enabling `--strict-sandbox on` / `strict_sandbox = 1` on macOS and Windows provides real kernel-enforced defense-in-depth for native desktop embedding, AI agent tools, and local development. Multi-tenant untrusted production hosting with strict network namespace and cgroup v2 resource accounting remains anchored on Linux (see [Linux strict sandbox](../../reference/security/linux-sandbox.md) and [Platform Support Overview](../../reference/platform-support.md)).
