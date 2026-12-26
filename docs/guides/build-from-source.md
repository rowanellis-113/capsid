# Build workerlet from source

Build the v0.7 checkout to use Node.js compatibility, native strict mode and
QBC v2. On Windows, follow the [MSVC instructions](build-on-windows.md).
For a packaged build, see [Install workerlet](install-packages.md).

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
| OpenSSL | `3.0+` | `3.5.10` (static) | Default `WORKERLET_STATIC_PROVIDERS=ON` links static archives (`libssl.a`/`libcrypto.a`); pass `-DWORKERLET_STATIC_PROVIDERS=OFF` for local dynamic-library dev builds on distros without `.a` packages |
| Boost (Asio + Beast + System) | `1.81+` (with `<boost/beast/http.hpp>`) | `1.83+` / `1.87.0` header-only | Required when `WORKERLET_BUILD_HOST=ON` |
| c-ares | `1.27.0+` | `1.34.9` (static) | Required when `WORKERLET_BUILD_HOST=ON` |
| Linux Kernel (runtime strict sandbox) | `5.13+` (Landlock ABI v1) + unified cgroup v2 | `6.1+` / `6.8+` | Older kernels (such as Ubuntu 20.04 GA `5.4`) lack Landlock; upgrade to HWE `5.15+` + unified cgroup v2 for strict sandbox or pass `--strict-sandbox off` for trusted local dev |
| Full interoperability tests | CPython `3.12.3` (`venv`/`pip`), Node `24.14.0`, OpenSSL CLI, locked `workerd` | Matches `.github/workflows/testing-validity.yml` | Required for full qualification suites |

### Linux Distribution Compatibility (Ubuntu 20.04 / 22.04 / 24.04)

Ubuntu 20.04 (`focal`) and Ubuntu 22.04 (`jammy`) default `apt` repositories ship
older compilers and Host libraries than workerlet requires:

| Dependency | workerlet Minimum | Ubuntu 20.04 Default (`apt`) | Ubuntu 22.04 Default (`apt`) | Ubuntu 24.04 Default (`apt`) |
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
run or debug workerlet—use either:

1. **Prebuilt Linux binaries (`manylinux_2_28` `linux-gnu` or static `linux-musl`)** ([install guide](install-packages.md)): `linux-gnu` (`<= GLIBC_2.28`) and fully static `linux-musl` both run directly on Ubuntu 20.04+ / Debian 10+ / RHEL 8+.
2. **Official Ubuntu 22.04 multi-arch GHCR container** (`ghcr.io/rowanellis-113/workerlet`, `linux/amd64` + `linux/arm64`, built with `-DWORKERLET_ENABLE_DEBUGGER=ON`): zero host compiler setup required.
3. **Native host build with `tools/bootstrap-linux-deps.sh`**: see the Ubuntu 20.04 / 22.04 instructions in Section 2 below.

The CMake dependency minimum is not a claim that every provider version has the
same qualification. CI uses pinned, audited provider sources and instrumentation;
copying an ordinary system-library build does not reproduce sanitizer coverage.
See [testing](run-tests.md) and the
[workflow](../../.github/workflows/testing-validity.yml) for the exact profile.

## 1. Prepare a Checkout

Clone with both engine submodules. If you need an exact release, add
`--branch <tag>` using a tag in the [release record](../reference/release-status.md).

```sh
git clone --recurse-submodules \
  https://github.com/rowanellis-113/workerlet.git
cd workerlet
```

For an existing checkout, select your revision and update the dependencies.

```sh
git submodule update --init --recursive
```

Use the pinned [QuickJS-Turbo v0.18.0-turbo.4](https://github.com/rowanellis-113/quickjs-turbo/releases/tag/v0.18.0-turbo.4)
and the bytecode compiler from the matching build.
[Runtime architecture](../design/runtime/runtime-architecture.md#bytecode-and-first-use)
explains what the build compiles and what loads on first use.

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

# 2. Install pinned OpenSSL 3.5.10 + c-ares 1.34+ + Boost 1.87.0 headers into ~/.local/workerlet-deps
tools/bootstrap-linux-deps.sh --prefix "$HOME/.local/workerlet-deps"

# 3. Configure workerlet with GCC 13 and the bootstrapped dependency prefix
cmake -S . -B build-release -G Ninja \
  -DCMAKE_C_COMPILER=gcc-13 -DCMAKE_CXX_COMPILER=g++-13 \
  -DCMAKE_BUILD_TYPE=Release -DWORKERLET_BUILD_HOST=ON -DBUILD_TESTING=OFF \
  -DCMAKE_PREFIX_PATH="$HOME/.local/workerlet-deps"
cmake --build build-release --parallel
```

On distros whose system packages provide OpenSSL 3.0+ and Boost 1.81+ only as
shared libraries (no `.a` archives), pass `-DWORKERLET_STATIC_PROVIDERS=OFF` for
local development builds (`cmake --build` / `cmake --install` work locally;
CPack `--target package` fails closed unless `WORKERLET_STATIC_PROVIDERS=ON` so no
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
vcpkg available. workerlet does not support a MinGW build.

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

Linux or macOS (adding `-DWORKERLET_STATIC_PROVIDERS=OFF` so system shared OpenSSL/c-ares packages work without static `.a` archives):

```sh
cmake -S . -B build-dev -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug -DWORKERLET_ENABLE_LTO=OFF \
  -DWORKERLET_STATIC_PROVIDERS=OFF \
  -DWORKERLET_BUILD_HOST=ON -DBUILD_TESTING=ON
cmake --build build-dev --parallel 2
```

[Windows build steps](build-on-windows.md) cover the static CRT and vcpkg.
Use the [testing guide](run-tests.md) to run platform and framework checks.

### Optional Single-Worker CDP Debugger

Add `-DWORKERLET_ENABLE_DEBUGGER=ON` to your development build for a local,
single-worker inspector. A standard build rejects `--inspect`, `--inspect-brk`
and `--inspect-wait`. Managed mode and multi-worker pools cannot enable CDP.
For a prebuilt debugger, see [Chrome DevTools in Docker](run-application.md#debug-with-chrome-devtools-ghcriorowanellis-113workerlet).

### Release Build

Release configuration requires resolvable Git provenance and a **clean source
worktree**. Release packaging rejects development provenance. Use a separate
clean checkout of the selected source; do not disable the identity check.

For Linux/macOS, from that prepared checkout:

```sh
cmake -S . -B build-release -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DWORKERLET_BUILD_HOST=ON \
  -DBUILD_TESTING=OFF
cmake --build build-release --parallel 2
```

On Windows, use the compiler/toolchain/triplet arguments from the development
example with `Release`, a new build directory and the intended `BUILD_TESTING`
setting. CMake disables MSVC LTO for the project's replaceable-allocation
contract; do not describe that build as Linux Release/LTO.

`BUILD_TESTING=OFF` is suitable for producing tools without the test targets.
It is not a release qualification command. On Linux, `WORKERLET_BUILD_BENCH_TOOLS`
defaults to `ON`, so Release builds also produce `build-release/cold-start` (and
`build-release/benchmark-tools/loadgen` when Go is on `PATH`), allowing
`python3 bench/bench.py --build-dir build-release --lanes all` immediately.
Pass `-DWORKERLET_BUILD_BENCH_TOOLS=OFF` to omit the benchmark helper binaries.

## 4. Install or Package

From a clean, appropriately configured Release build:

```sh
cmake --install build-release --prefix "$HOME/opt/workerlet-sdk"
cmake --build build-release --target package
```

Keep the install prefix outside the source worktree so installation does not
make a clean Release checkout dirty before packaging. Use a separate prefix for
each build you want to keep. CPack emits the configured archive
and SHA-256 sidecar; use the [release guide](install-packages.md) to understand package
identity, SBOM scope and supported published architectures. Current Linux package
names contain both libc and target CPU:
`workerlet-<version>-linux-gnu-x86_64.tar.gz` / `workerlet-<version>-linux-gnu-arm64.tar.gz`
(`manylinux_2_28`, glibc `<= 2.28`, static C++/OpenSSL/c-ares/Boost) and
`workerlet-<version>-linux-musl-x86_64.tar.gz` / `workerlet-<version>-linux-musl-arm64.tar.gz`
(fully static musl).
CMake canonicalizes `AMD64`/`x86_64` and `aarch64`/`arm64` from the target
processor, not the build host. The Release workflow uses native runners for both
Linux CPUs and both macOS CPUs, and retains validation-before-packaging.
macOS Intel emits `workerlet-<version>-darwin-x86_64.tar.gz`; Apple Silicon keeps
`workerlet-<version>-darwin-arm64.tar.gz`. These are distinct native archives, not
universal binaries.

The examples use single-configuration Ninja. With a supported multi-config
generator, select the same configuration for build, tests and installation using
`--config Release` / `ctest -C Release` as appropriate.

## Consume the SDK

An installed package exposes `<workerlet/runtime.h>`, `<workerlet/runtime.hpp>` and
its CMake package:

```cmake
cmake_minimum_required(VERSION 3.18)
project(my_host LANGUAGES C CXX)
find_package(workerlet CONFIG REQUIRED)
add_executable(my_host main.cc)
target_link_libraries(my_host PRIVATE workerlet::runtime)
```

Configure the consuming project with
`-DCMAKE_PREFIX_PATH=/absolute/path/to/workerlet-sdk`, pointing at the prefix you
installed.
The runtime is implemented in C++, so a C application still needs the C++ linker.
On Windows, match the package's static CRT; see the complete consumer example in
[Windows](build-on-windows.md).

For an in-tree integration, the project also provides `workerlet::runtime`:

```cmake
add_subdirectory(path/to/workerlet EXCLUDE_FROM_ALL)
target_link_libraries(my_host PRIVATE workerlet::runtime)
```

The [Host integration contract](../reference/embedding-api.md) defines request/credit,
cancellation, READY and process ownership. Linking the target alone does not
implement these responsibilities.
