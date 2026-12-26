# Build workerlet on Windows

Use an x64 Visual Studio developer shell to build the runtime, worker,
bytecode compiler and Host (both local and `--mode managed`). For the prebuilt
SDK, see [Install on Windows](install-packages.md#install-on-windows).

Windows supports [native strict mode](../reference/platform-support.md#strict-sandbox)
with a restricted token, Job Objects and process mitigations in both local and
managed Host modes. Linux remains required for Linux namespaces and cgroup v2
tenant limits.

## Build

### Prerequisites

- Windows 10 1803 or newer, Visual Studio 2022 17.8+ with Desktop development
  with C++, Windows SDK, CMake 3.18+, Ninja and vcpkg.
- Node.js 20.19+ and Python 3.10+ for ordinary builds. The test commands below
  require Node.js 24.14.0, Python 3.12.3 with `venv` and `pip`, and the OpenSSL
  executable on `PATH`.
- A [checkout with submodules](build-from-source.md#1-prepare-a-checkout).
  Use CMake 3.20+ for the x86_64 assembly VM.

### Steps

The Release example requires a prepared **clean Git checkout** and the locked
runtimes above. Use a separate Debug build for an edited working tree; do not
reset work or bypass provenance checks. The local CTest command below explicitly
omits the missing-WPT sentinel and is not a substitute for full hosted CI.

```powershell
# 1. Dependencies: static OpenSSL and Boost.System/Asio (Boost ≥1.87 is header-only;
#    boost-asio is a separate port; the Host data plane needs <boost/asio.hpp>)
vcpkg install openssl c-ares boost-system boost-asio boost-beast --triplet x64-windows-static

# 2. Lock JS dependencies (esbuild in root package.json plus framework fixtures)
npm.cmd ci --ignore-scripts --prefix .
npm.cmd ci --ignore-scripts --prefix examples/hono-reference
npm.cmd ci --ignore-scripts --prefix examples/itty-router-reference
npm.cmd ci --ignore-scripts --prefix examples/h3-v2-reference
npm.cmd ci --ignore-scripts --prefix examples/elysia-reference

# 3. Install the locked independent clients, using the full Python 3.12.3
#    installation and Node 24.14.0 on PATH. The setup verifies package digests.
$interop_root = Join-Path $env:TEMP 'workerlet-ws-interop'
python tools/setup-ws-interop-python.py $interop_root
if ($LASTEXITCODE -ne 0) { throw 'WebSocket client setup failed' }
$env:WORKERLET_WS_INTEROP_PYTHON = Join-Path $interop_root 'Scripts/python.exe'
$env:WORKERLET_WS_INTEROP_NODE_PACKAGE = Join-Path $interop_root 'node-ws'
openssl version
if ($LASTEXITCODE -ne 0) { throw 'OpenSSL CLI for fixtures is unavailable' }

# 4. Configure (the static CRT and x64-windows-static triplet must match)
cmake -S . -B build -G Ninja `
  -DCMAKE_C_COMPILER=cl `
  -DCMAKE_CXX_COMPILER=cl `
  -DCMAKE_BUILD_TYPE=Release `
  -DWORKERLET_BUILD_HOST=ON `
  -DWORKERLET_BUILD_WORKER=ON `
  -DWORKERLET_STRICT_WARNINGS=ON `
  -DWORKERLET_USE_MIMALLOC=OFF `
  -DBUILD_TESTING=ON `
  "-DWORKERLET_WS_INTEROP_PYTHON=$env:WORKERLET_WS_INTEROP_PYTHON" `
  "-DWORKERLET_WS_INTEROP_NODE_PACKAGE=$env:WORKERLET_WS_INTEROP_NODE_PACKAGE" `
  -DCMAKE_TOOLCHAIN_FILE="$env:VCPKG_INSTALLATION_ROOT/scripts/buildsystems/vcpkg.cmake" `
  -DVCPKG_TARGET_TRIPLET=x64-windows-static
if ($LASTEXITCODE -ne 0) { throw 'CMake configure failed' }

# 5. Build and execute the broad local native profile (without configured WPT)
cmake --build build --parallel 2
if ($LASTEXITCODE -ne 0) { throw 'Build failed' }
ctest --test-dir build --no-tests=error --output-on-failure -E '^wpt_conformance_not_configured$'
if ($LASTEXITCODE -ne 0) { throw 'CTest failed; preserve its raw reports' }

# 6. Package (the build command does not establish package smoke acceptance)
cmake --build build --target package   # Produces build/workerlet-<version>-windows-x86_64.zip + .sha256
```

### Build issues

| Symptom | Check |
| --- | --- |
| Ninja selects MinGW | Start the x64 developer shell and select `cl` for C and C++. |
| Link error `LNK2038` | Match `x64-windows-static` with `/MT` for Release or `/MTd` for Debug. |
| Missing Boost headers | Install the Asio, Beast and System ports for the same triplet. |
| ASan fails to start | Disable mimalloc and check the MSVC runtime DLLs described below. |

MSVC uses `/W4 /WX` by default. LTO stays off so the ABI tests can intercept
allocation failures. MSVC rejects UBSan, TSan, fuzz targets and GNU link maps.
The build uses [win-iconv](../../vendor/win-iconv/VENDOR.txt) and copies the
txiki.js overlay when Windows cannot create symlinks.

### Consuming an extracted package

The archive contains `workerlet-config.cmake` and a version file, so an independent
CMake project can consume the exported runtime target:

```cmake
cmake_minimum_required(VERSION 3.18)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
project(my_workerlet_app LANGUAGES C CXX)
find_package(workerlet CONFIG REQUIRED)
add_executable(my_app main.cc)
target_compile_features(my_app PRIVATE cxx_std_17)
target_link_libraries(my_app PRIVATE workerlet::runtime)
if(workerlet_RUNTIME_DLLS)
    add_custom_command(TARGET my_app POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            ${workerlet_RUNTIME_DLLS} "$<TARGET_FILE_DIR:my_app>"
        VERBATIM)
endif()
```

Configure with `-DCMAKE_PREFIX_PATH=<extracted-package>` and use a build
configuration matching the package. The C header also needs the C++ linker
because the runtime library is implemented in C++; enable both languages for
a C executable. Sanitizer compilation requirements come from the exported
target.

Ordinary Windows packages use the static CRT. An MSVC ASan package additionally
carries its selected toolchain's ASan DLL and the two VC runtime DLLs it
imports. `workerlet_RUNTIME_DLLS` exposes these files for an embedding application;
the packaged worker/compiler/Host load them from `bin`. Their names, compiler
identity and SHA-256 values are recorded in `share/workerlet/asan-runtime.json`,
the file manifest and the SBOM. `find_package` checks the DLL checksums after
relocation. Package smoke tests run with the developer toolchain removed from
PATH and verify that the consumer actually loaded the three local DLLs.

This follows the current [MSVC ASan runtime model](https://learn.microsoft.com/en-us/cpp/sanitizers/asan-runtime?view=msvc-170):
even `/MT` instrumented programs require the ASan runtime DLL. A nonstandard
toolchain layout can supply `WORKERLET_MSVC_ASAN_RUNTIME`; the selected DLL and its
VC runtime companions must come from the matching toolchain directory.

### Runtime stack budgets

MSVC executables embedding TJS reserve 8 MiB of native stack, matching the
upstream txiki CLI. This provides room to construct and catch a JavaScript
stack-limit exception before the operating-system stack is exhausted. The
public `workerlet_worker_config_init()` JavaScript stack default remains 1 MiB.
`worker_js_stack_limits_default` and `worker_js_stack_limits_262144` exercise
actual recursive calls, catch `RangeError`, and then serve another request,
twice, under the default and an explicit 256 KiB JavaScript limit.

Both ordinary and instrumented Hono functional profiles run on the public 1 MiB
JavaScript stack default (`1048576` bytes); bytecode value helpers keep
instrumented interpreter frames within the default stack budget. Default-limit
recovery remains a separate required test.

## Windows runtime behavior

### Limits and files

- The Job Object limits committed memory. A finite `worker.memoryMax`
  overrides the SDK default (256 MiB, or zero under ASan). A required Job
  Object assignment failure stops startup. The runtime reports the resource
  limit flag only when it applies a nonzero process memory limit.
- `HandleQuota` accounts for app files, channels and Binding handles above
  a reserve of 16 internal handles. `SetErrorMode` suppresses crash dialogs.
- Use absolute drive paths such as `C:/data/file.txt` for `workerlet:fs`.
  UNC paths, symbolic links and junctions are rejected. The local Host sets
  `WORKERLET_SPAWN_FLAG_WIN32_USER_FS` for explicit user file grants.
- Use a dedicated low-integrity directory for Binding writes. Linux namespace
  and cgroup settings are invalid on Windows. See the
  [native sandbox design](../design/runtime/worker-sunk-cross-platform-sandbox.md).

### Local and Managed Host

Run [`workerlet --app-dir`](run-application.md#run-the-local-host) with
`--workers` to share a listener, or run
`workerlet --mode managed --host-config host-managed-windows.json --worker workerlet-core.exe`
using [the Windows managed template](../../examples/configuration/host-managed-windows.json).
Ctrl+C, console close/shutdown events (bounded drain wait), or closing an
inherited `--stop-fd` pipe triggers graceful shutdown and removes the Host's
own `AF_UNIX` Admin socket. Active WebSockets receive Close 1001 and have one
second to reply. A forced process exit skips this sequence.

In managed mode on Windows:
- `paths.applications`, `paths.state`, `paths.secrets` (ending in `\{application}`
  or `/{application}`), and `admin.unix` must be canonical drive-letter paths
  owned by the Host user with a protected allowlist NTFS DACL (granting access
  only to the Host user, `SYSTEM`, and `Administrators` — blocking `Everyone`,
  `Users`, and `Authenticated Users`).
- The Admin control plane listens on a Winsock `AF_UNIX` socket, verifies
  `IO_REPARSE_TAG_AF_UNIX` before stale-socket cleanup (never deleting regular
  files), and authenticates peers via `SIO_AF_UNIX_GETPEERPID` with a
  process-creation-time PID-reuse fence and `TokenUser` SID match. Call it
  from the same user account with built-in `curl.exe --unix-socket`.
- Linux-only `isolation.cgroupRoot` and Linux-only `isolation.required`
  features fail closed at startup; `worker.memoryMax` is enforced via the
  Job Object commit limit (`windows-job-commit`).

Use `--bindings-dir` for local packages and `--secrets-dir` for
`secrets.valueFrom`. The registry checks owner SIDs, allowlist write ACLs
(blocking non-owner writes including `Everyone`, `Users`, and
`Authenticated Users`), file identities and size limits, and rejects reparse
points and hard links. Linux Binding profiles need a Linux run.

### Native tests

The `windows-host-library` job tests local pools, managed host storage/Admin
`AF_UNIX` security (`host_managed_fs`), full strict-sandbox managed lifecycle
(`host_managed_cross_platform`), worker shutdown, package consumers, the
registry and Binding calls. `worker_windows_environment`
checks that only the OS-provided `SystemRoot` reaches the worker process.
Applications receive their environment from the Host.

IPC uses Winsock loopback and explicit handle inheritance. A reset can appear
as EOF. Check the worker exit event when diagnosing a disconnect. Forced
termination reports exit code 1.

For WPT results, configure `WORKERLET_WPT_ROOT` and verify the selected files.
A run excluding `wpt_conformance_not_configured` supplies no WPT evidence.
Keep package tests enabled. POSIX shell, `/proc` and Linux admission tests
run on their native platforms. See [Run tests](run-tests.md) for the
required logs and skipped-test policy.
