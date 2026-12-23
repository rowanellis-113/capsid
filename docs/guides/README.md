# Guides

Task-oriented guides for installing Capsid, running and configuring applications, building from source, and contributing.

## Running and Deploying Applications

- [Install packages](install-packages.md) — Download, verify SHA-256 checksums, and install prebuilt Linux, macOS, and Windows releases
- [Run an application](run-application.md) — Local development with `capsid-host --app-dir` and production Linux managed mode
- [Configure the app and Host](configure-application.md) — Run `capsid.json` with `host.json`, match permissions and set timeouts, memory and pool limits
- [Deploy a version on Linux](../reference/host-configuration.md#startup-and-operations) — Set up directories, deploy through the Admin socket and verify the route
- [Use Node.js APIs](use-nodejs-compat.md) — Enable built-ins and legacy fetch listeners
- [Use Binding RPC v2](use-binding-rpc-v2.md) — Build and call Trusted Bindings with streaming and `Request`/`Response` transfer
- [Use WebSockets](use-websockets.md) — Handle inbound WebSocket upgrades and open outbound WebSocket connections

## Building and Contributing

- [Build from source](build-from-source.md) — Linux and macOS toolchain prerequisites, submodules, and CMake presets
- [Build on Windows](build-on-windows.md) — Windows MSVC static-CRT build, local Host support, and platform differences
- [Format source](format-source.md) — Pinned `clang-format` / `ruff` / formatting checks
- [Run tests](run-tests.md) — Focused CTest suites, sanitizers, Linux sandbox gates, and documentation verification

Back to [Documentation index](../README.md).
