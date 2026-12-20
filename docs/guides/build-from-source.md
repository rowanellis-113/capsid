# Building from Source

Use a [prebuilt release](install-packages.md) if you only need to run an application.
This guide is for runtime development, custom builds and SDK integration.
Building successfully is not the same as passing the release qualification
matrix or proving production isolation.

If an existing build directory still caches the former Txiki baseline path, reconfigure once with `cmake -S . -B <build-dir> -U CAPSID_LOCKED_IDENTITY_MANIFEST` to select the checked-in default. If you intentionally set a custom manifest, pass its path with `-DCAPSID_LOCKED_IDENTITY_MANIFEST=...`.

## Requirements

CMake runs an upfront prerequisite check (`cmake/CheckBuildPrerequisites.cmake`) at
configure time and reports all missing or outdated toolchains in a single summary.

| Component | Hard Minimum | Recommended / CI Baseline | Notes |
| --- | --- | --- | --- |
| Source | Git checkout with recursive submodules | Recursive clone (`vendor/txiki.js`, `vendor/quickjs-turbo`) | Run `git submodule update --init --recursive` |
| CMake | `3.18` (`3.20+` for native ASM VM) | `3.28+` | `3.18–3.19` falls back to portable C VM |
| C / C++ Compiler | GCC `12+`, Clang `16+`, AppleClang `15+`, or MSVC `19.38+` (VS 2022 17.8+) | **GCC `13+`** on Linux, Clang on macOS, MSVC on Windows | First-party Host requires C++20; Linux `quickjs-turbo` native register-frame ASM VM requires **GCC `13+`** + GNU binutils (`readelf`, `objdump`) + CMake `3.20+` (GCC 12 and Linux Clang compile cleanly using the portable C VM) |
| Python 3 | `3.10+` | `3.12.3` | Used by `quickjs-turbo` VM code generation and build/test scripts |
| JavaScript tooling | Node.js `20.19.0+` / npm | Node.js `24.14.0` | Required at build time so `esbuild` from root `package.json` bundles the worker JS prelude |
| OpenSSL | `3.0+` | `3.5.10` (static) | Default `CAPSID_STATIC_PROVIDERS=ON` links static archives (`libssl.a`/`libcrypto.a`); pass `-DCAPSID_STATIC_PROVIDERS=OFF` for local dynamic-library dev builds on distros without `.a` packages |
| Boost (Asio + Beast + System) | `1.81+` (with `<boost/beast/http.hpp>`) | `1.83+` / `1.87.0` header-only | Required when `CAPSID_BUILD_HOST=ON` |
| c-ares | `1.27.0+` | `1.34.9` (static) | Required when `CAPSID_BUILD_HOST=ON` |
| Linux Kernel (runtime strict sandbox) | `5.13+` (Landlock ABI v1) + unified cgroup v2 | `6.1+` / `6.8+` | Older kernels (such as Ubuntu 20.04 GA `5.4`) lack Landlock; upgrade to HWE `5.15+` + unified cgroup v2 for strict sandbox or pass `--strict-sandbox off` for trusted local dev |
| Full interoperability tests | CPython `3.12.3` (`venv`/`pip`), Node `24.14.0`, OpenSSL CLI, locked `workerd` | Matches `.github/workflows/testing-validity.yml` | Required for full qualification suites |

### Linux Distribution Compatibility (Ubuntu 20.04 / 22.04 / 24.04)

Ubuntu 20.04 (`focal`) and Ubuntu 22.04 (`jammy`) default `apt` repositories ship
older compilers and Host libraries than Capsid requires:

| Dependency | Capsid Minimum | Ubuntu 20.04 Default (`apt`) | Ubuntu 22.04 Default (`apt`) | Ubuntu 24.04 Default (`apt`) |
| --- | --- | --- | --- | --- |
| CMake | `3.18` (`3.20+` native VM) | `3.16.3` (too old) | `3.22.1` (OK) | `3.28.3` (OK) |
| GCC | `12+` (`13+` native VM) | `9.4` (too old) | `11.4` (too old) | `13.3` (OK) |
| OpenSSL | `3.0+` | `1.1.1f` (too old) | `3.0.2` (OK) | `3.0.13` (OK) |
| Boost | `1.81+` | `1.71.0` (too old) | `1.74.0` (too old) | `1.83.0` (OK) |
| c-ares | `1.27.0+` | `1.15.0` (too old) | `1.18.1` (too old) | `1.27.0` (OK) |
| Python 3 | `3.10+` | `3.8.10` (too old) | `3.10.12` (OK) | `3.12.3` (OK) |
| Node.js | `20.19.0+` | `10.19` (too old) | `12.22` (too old) | Install `20.19+` via nvm/NodeSource |
| Kernel (strict sandbox) | `5.13+` + cgroup v2 | `5.4` GA (`5.15` HWE OK) | `5.15` / `6.8` HWE (OK) | `6.8` (OK) |

If you are on Ubuntu 20.04 or 22.04, you do **not** need to upgrade the whole OS to
run or debug Capsid—use either:

1. **Prebuilt Linux binaries (`manylinux_2_28` `linux-gnu` or static `linux-musl`)** ([install guide](install-packages.md)): `linux-gnu` (`<= GLIBC_2.28`) and fully static `linux-musl` both run directly on Ubuntu 20.04+ / Debian 10+ / RHEL 8+.
2. **Official Ubuntu 22.04 multi-arch GHCR container** (`ghcr.io/rowanellis-113/capsid`, `linux/amd64` + `linux/arm64`, built with `-DCAPSID_ENABLE_DEBUGGER=ON`): zero host compiler setup required.
3. **Native host build with `tools/bootstrap-linux-deps.sh`**: see the Ubuntu 20.04 / 22.04 instructions in Section 2 below.

The CMake dependency minimum is not a claim that every provider version has the
same qualification. CI uses pinned, audited provider sources and instrumentation;
copying an ordinary system-library build does not reproduce sanitizer coverage.
See [testing](run-tests.md) and the
[workflow](../../.github/workflows/testing-validity.yml) for the exact profile.

## 1. Prepare a Checkout

For the `v0.6.1` release (Tier 1 multi-tenant density hardening, Phase 1 large-bundle local bytecode caching & Protocol Descriptor v3 zero-copy read-only source mapping, authoritative `ListenerCors` `Allow-Credentials` stripping, WAMR C-layer `engine.wasm` enforcement, Web Platform Core `CAPSID-MIN-2025-subset-v1`, `Request`/`Response`/`Blob`/`File` `.bytes()`, `scheduler.wait()`, request-local W3C User Timing Level 3, WHATWG `Console` formatting, single-source `AbortSignal`/`Blob`/`FormData`/`SubtleCrypto` hardening, Unix Epoch `performance.timeOrigin`, User Runtime top-level timer denial, `CAPSID_PERMISSION_ENGINE` `eval`/`wasm` gates, 175-file WPT + 80-file ES2022–ES2025 Test262 suite, CDP debugger listener resiliency & bounded `32 MiB` IPC reassembly, Native Module Worker `capsid/app-v3`, `txiki.js v26.11.0` + `quickjs-turbo` `1188f5e7`, `EventSource`, HTTP/1.1 + HTTP/2 client pooling, Binding RPC v2, Config v2, Elastic OS Process Pools, C ABI v8):

```sh
git clone --branch v0.6.1 --recurse-submodules \
  https://github.com/rowanellis-113/capsid.git
cd capsid
```

Omit `--branch v0.6.1` (or use `--branch main`) if you are working on the latest mainline branch.

For an existing checkout, preserve your work and select the intended revision
before building. Do not reset or clean a working tree merely to satisfy the
Release identity gate.

```sh
git submodule update --init --recursive
```

Recursive submodule initialization populates both `vendor/txiki.js` and
`vendor/quickjs-turbo`.

The development checkout pins QuickJS-Turbo
[`v0.18.0-turbo.4`](https://github.com/rowanellis-113/quickjs-turbo/releases/tag/v0.18.0-turbo.4)
(`c5b166d0`). The private build overlay takes both the QuickJS-NG 0.18.0 core and
the VM from that checkout. Capsid retains its request and Promise hooks and
extends QBC v2 with a module descriptor. The normal module linker resolves
imports and live exports while cold function bodies stay in the image.
Module evaluation, including top-level side effects and top-level `await`,
still runs during startup. Use
`capsid-bytecode-compile` from the matching build for application bytecode.
Upstream QuickJS tools do not implement the Capsid module descriptor.

The build emits QBC v2 for the bootstrap, optional Binding bridge, and SQLite
wrapper. It also repacks the ten pinned txiki utility bundles without evaluating
their code or resolving npm dependencies. The Host packs each locally compiled
application image and its source into one read-only mapping when they fit the
16 MiB descriptor limit. Workers verify the
image against the trusted launch bytes before releasing their private copy.
Larger pairs share the source and retain the image in each Worker. Explicit
source evaluation and source-only Binding packages keep their normal compiler
path. Startup GC windows respect the runtime heap limit and close before the
final collection and the Worker READY signal.

Workers initialize Streams, URLPattern, WebAssembly and EventSource on first
use. Reading a lazy global's property descriptor also initializes its value.
Streams keeps the realm's original property definition operations, Promise
constructor and reader proxy constructor for deferred initialization.
Each application and Binding runtime initializes Streams independently.
Plain RPC calls do not require Streams. Receiving a stream proxy can trigger
initialization even if the receiver never reads a global constructor.
Built-in compression, text encoding, text decoding and Blob streams use the
realm's own constructors even if the application replaces the globals.
TextDecoder loads legacy decoding tables on demand. These choices reduce
idle memory but move some allocation and execution cost to the first request
that uses a feature. After successful module evaluation, the
Turbo patch drops the module's entry function. Live exports and closures
retain their bindings, while unreachable module locals can be collected.

For ordinary, non-computed class methods defined directly in a QBC v2 module
without captured variables, Capsid keeps a reference to the bytecode image
and function index. The first property or descriptor lookup creates the
persistent function object. Constructors, accessors and methods that capture
local variables keep their original evaluation path. Applications that use
every method incur the allocation cost on first access. Once loaded, a
function reuses its lazy metadata slot for the bytecode payload pointer.
Objects with up to 32 properties can share a resolved layout when their
prototype, property order and attributes match. Values remain independent.
The QuickJS integration test checks layout sharing, independent mutations,
method identity, descriptors, source text, superclass calls and retry after
allocation failure with both borrowed and copied bytecode images.

Install all locked JavaScript dependency trees when preparing a build or test checkout:

```sh
for directory in \
  . \
  examples/hono-reference \
  examples/itty-router-reference \
  examples/h3-v2-reference \
  examples/elysia-reference
do
  npm ci --ignore-scripts --prefix "$directory"
done
```

The framework dependencies are required when their test targets are configured;
missing inputs are errors, not a reason to omit the corresponding gates.
On Windows PowerShell, use `npm.cmd`:

```powershell
$directories = @(
  '.',
  'examples/hono-reference',
  'examples/itty-router-reference',
  'examples/h3-v2-reference',
  'examples/elysia-reference'
)
foreach ($directory in $directories) {
  npm.cmd ci --ignore-scripts --prefix $directory
  if ($LASTEXITCODE -ne 0) { throw "Dependency install failed: $directory" }
}
```

## 2. Install Native Dependencies

### Ubuntu 24.04

With Node.js `20.19+` (`24.14.0` in CI) prepared separately via `nvm` or NodeSource:

```sh
sudo apt-get update
sudo apt-get install -y build-essential cmake ninja-build git binutils \
  python3 libboost-dev libboost-system-dev libssl-dev libc-ares-dev
```

These are ordinary development dependencies, not the pinned/instrumented
providers used by full CI. Linux sandbox tests additionally need the kernel,
filesystem and delegation prerequisites described in [Linux sandboxing](../reference/security/linux-sandbox.md).

### Ubuntu 20.04 and Ubuntu 22.04

Install GCC 13+, Ninja, Python 3.10+, CMake 3.20+, and Node.js 20.19+ (`24.x` recommended),
then build the pinned static OpenSSL 3.5.10, static c-ares 1.34+, and header-only Boost 1.87.0
into a self-contained prefix with `tools/bootstrap-linux-deps.sh`:

```sh
# 1. Toolchain prerequisites (Ubuntu 22.04; on 20.04 also upgrade cmake >= 3.20 and python3 >= 3.10)
sudo apt-get update
sudo apt-get install -y software-properties-common curl git ninja-build binutils perl make
sudo add-apt-repository -y ppa:ubuntu-toolchain-r/test
sudo apt-get update
sudo apt-get install -y gcc-13 g++-13

# 2. Install pinned OpenSSL 3.5.10 + c-ares 1.34+ + Boost 1.87.0 headers into ~/.local/capsid-deps
tools/bootstrap-linux-deps.sh --prefix "$HOME/.local/capsid-deps"

# 3. Configure Capsid with GCC 13 and the bootstrapped dependency prefix
cmake -S . -B build-release -G Ninja \
  -DCMAKE_C_COMPILER=gcc-13 -DCMAKE_CXX_COMPILER=g++-13 \
  -DCMAKE_BUILD_TYPE=Release -DCAPSID_BUILD_HOST=ON -DBUILD_TESTING=OFF \
  -DCMAKE_PREFIX_PATH="$HOME/.local/capsid-deps"
cmake --build build-release --parallel
```

On distros whose system packages provide OpenSSL 3.0+ and Boost 1.81+ only as
shared libraries (no `.a` archives), pass `-DCAPSID_STATIC_PROVIDERS=OFF` for
local development builds (`cmake --build` / `cmake --install` work locally;
CPack `--target package` fails closed unless `CAPSID_STATIC_PROVIDERS=ON` so no
archive with undeclared dynamic OpenSSL/Boost dependencies is produced).

### macOS

```sh
brew install cmake ninja boost openssl@3.5 c-ares
```

Use the locked Node/Python runtimes when running the reference suites. Native
builds support trusted development; they do not enable Linux strict sandboxing
or managed mode.

### Windows

Use a Visual Studio developer shell with MSVC, the Windows SDK, Ninja and
vcpkg available. Capsid does not support a MinGW build.

```powershell
vcpkg install openssl c-ares boost-system boost-asio boost-beast --triplet x64-windows-static
if ($LASTEXITCODE -ne 0) { throw 'vcpkg install failed' }
```

The static triplet and CRT must match. Full native-test prerequisites and the
separate OpenSSL certificate-fixture CLI are described in [Windows](build-on-windows.md).

## 3. Configure and Build

Use a separate build directory per toolchain, configuration and sanitizer.
Do not reuse objects from a different profile.

### Development Build

Linux or macOS (adding `-DCAPSID_STATIC_PROVIDERS=OFF` so system shared OpenSSL/c-ares packages work without static `.a` archives):

```sh
cmake -S . -B build-dev -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug -DCAPSID_ENABLE_LTO=OFF \
  -DCAPSID_STATIC_PROVIDERS=OFF \
  -DCAPSID_BUILD_HOST=ON -DBUILD_TESTING=ON
cmake --build build-dev --parallel 2
```

Windows PowerShell, after preparing dependencies and the developer shell:

```powershell
cmake -S . -B build-dev -G Ninja `
  -DCMAKE_C_COMPILER=cl -DCMAKE_CXX_COMPILER=cl `
  -DCMAKE_BUILD_TYPE=Debug -DCAPSID_BUILD_HOST=ON `
  -DBUILD_TESTING=ON `
  "-DCMAKE_TOOLCHAIN_FILE=$env:VCPKG_INSTALLATION_ROOT/scripts/buildsystems/vcpkg.cmake" `
  -DVCPKG_TARGET_TRIPLET=x64-windows-static
if ($LASTEXITCODE -ne 0) { throw 'CMake configure failed' }
cmake --build build-dev --parallel 2
if ($LASTEXITCODE -ne 0) { throw 'Build failed' }
```

See the [testing guide](run-tests.md) before interpreting missing reference
prerequisites, WPT results or platform skips.

### Optional Single-Worker CDP Debugger

The Chrome DevTools Protocol (CDP) debugger is disabled by default
(`CAPSID_ENABLE_DEBUGGER=OFF`) so production release tarballs omit debugger
hooks and reject `--inspect`, `--inspect-brk`, and `--inspect-wait` fail-closed.

To debug an application **without building from source**, pull the official
Ubuntu 22.04 multi-arch (`linux/amd64`, `linux/arm64`) GHCR image built with
`-DCAPSID_ENABLE_DEBUGGER=ON` (`ghcr.io/rowanellis-113/capsid`):

```sh
# Dedicated bridge (Linux or macOS/Windows Docker Desktop; omit -u on Windows PowerShell/CMD)
docker network create capsid-dev 2>/dev/null || true
docker run --rm -it --network capsid-dev -u "$(id -u):$(id -g)" \
  -e CAPSID_CONTAINER_INSPECT_BRIDGE=1 \
  -p 127.0.0.1:8080:8080 -p 127.0.0.1:9229:9229 \
  -v "$PWD:/app:ro" \
  ghcr.io/rowanellis-113/capsid:latest \
  --app-dir /app --listen 0.0.0.0:8080 --strict-sandbox off --inspect-brk on
```

Open `chrome://inspect` on the host browser and attach to `127.0.0.1:9229`. The
bridge relay is **off by default** (`CAPSID_CONTAINER_INSPECT_BRIDGE=0`, so
Linux `--network=host` stays strictly loopback-only). When explicitly opted in
with `CAPSID_CONTAINER_INSPECT_BRIDGE=1`, the entrypoint refuses host
networking, binds only the container's isolated `veth` IPv4 address to relay to
`capsid-host`'s loopback listener (`127.0.0.1` or `[::1]`), and preserves `Host`
and `Origin` anti-DNS-rebinding / anti-CSWSH checks; isolate the container on a
dedicated bridge without untrusted peer containers.

To enable local source debugging in your own build, configure with
`-DCAPSID_ENABLE_DEBUGGER=ON`. Even when compiled with
`CAPSID_ENABLE_DEBUGGER=ON`, the inspector is restricted to single-worker local
development (`LocalDevHost`) and cannot be enabled in multi-worker pools or
managed production mode.

### Release Build

Release configuration requires resolvable Git provenance and a **clean source
worktree**. Release packaging rejects development provenance. Use a separate
clean checkout of the selected source; do not disable the identity check.

For Linux/macOS, from that prepared checkout:

```sh
cmake -S . -B build-release -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DCAPSID_BUILD_HOST=ON \
  -DBUILD_TESTING=OFF
cmake --build build-release --parallel 2
```

On Windows, use the compiler/toolchain/triplet arguments from the development
example with `Release`, a new build directory and the intended `BUILD_TESTING`
setting. CMake disables MSVC LTO for the project's replaceable-allocation
contract; do not describe that build as Linux Release/LTO.

`BUILD_TESTING=OFF` is suitable for producing tools without the test targets.
It is not a release qualification command. On Linux, `CAPSID_BUILD_BENCH_TOOLS`
defaults to `ON`, so Release builds also produce `build-release/cold-start` (and
`build-release/benchmark-tools/loadgen` when Go is on `PATH`), allowing
`python3 bench/bench.py --build-dir build-release --lanes all` immediately.
Pass `-DCAPSID_BUILD_BENCH_TOOLS=OFF` to omit the benchmark helper binaries.

## 4. Install or Package

From a clean, appropriately configured Release build:

```sh
cmake --install build-release --prefix "$HOME/opt/capsid-sdk"
cmake --build build-release --target package
```

Keep the install prefix outside the source worktree so installation does not
make a clean Release checkout dirty before packaging. Use a separate prefix for
each build you want to keep. CPack emits the configured archive
and SHA-256 sidecar; use the [release guide](install-packages.md) to understand package
identity, SBOM scope and supported published architectures. Current Linux package
names contain both libc and target CPU:
`capsid-<version>-linux-gnu-x86_64.tar.gz` / `capsid-<version>-linux-gnu-arm64.tar.gz`
(`manylinux_2_28`, glibc `<= 2.28`, static C++/OpenSSL/c-ares/Boost) and
`capsid-<version>-linux-musl-x86_64.tar.gz` / `capsid-<version>-linux-musl-arm64.tar.gz`
(fully static musl).
CMake canonicalizes `AMD64`/`x86_64` and `aarch64`/`arm64` from the target
processor, not the build host. The Release workflow uses native runners for both
Linux CPUs and both macOS CPUs, and retains validation-before-packaging.
macOS Intel emits `capsid-<version>-darwin-x86_64.tar.gz`; Apple Silicon keeps
`capsid-<version>-darwin-arm64.tar.gz`. These are distinct native archives, not
universal binaries.

The examples use single-configuration Ninja. With a supported multi-config
generator, select the same configuration for build, tests and installation using
`--config Release` / `ctest -C Release` as appropriate.

## Consume the SDK

An installed package exposes `<capsid/runtime.h>`, `<capsid/runtime.hpp>` and
its CMake package:

```cmake
cmake_minimum_required(VERSION 3.18)
project(my_host LANGUAGES C CXX)
find_package(Capsid CONFIG REQUIRED)
add_executable(my_host main.cc)
target_link_libraries(my_host PRIVATE Capsid::capsid_runtime)
```

Configure the consuming project with
`-DCMAKE_PREFIX_PATH=/absolute/path/to/capsid-sdk`, pointing at the prefix you
installed.
The runtime is implemented in C++, so a C application still needs the C++ linker.
On Windows, match the package's static CRT; see the complete consumer example in
[Windows](build-on-windows.md).

For an in-tree integration, the project also provides `capsid::runtime`:

```cmake
add_subdirectory(path/to/capsid EXCLUDE_FROM_ALL)
target_link_libraries(my_host PRIVATE capsid::runtime)
```

The [Host integration contract](../reference/embedding-api.md) defines request/credit,
cancellation, READY and process ownership. Linking the target alone does not
implement these responsibilities.
