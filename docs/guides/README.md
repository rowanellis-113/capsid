# Guides

Task-oriented guides for installing Capsid, running and configuring applications, building from source, and contributing.

## Running and Deploying Applications

- [Install packages](install-packages.md) — Download, verify SHA-256 checksums, and install prebuilt Linux, macOS, and Windows releases
- [Run an application](run-application.md) — Local development with `capsid-host --app-dir` and production Linux managed mode
- [Configure an application](configure-application.md) — Author `capsid.json` (`capsid/app-v3` and `capsid/app-v2`), permissions, pool sizing, and secrets
- [Use Binding RPC v2](use-binding-rpc-v2.md) — Build and call Trusted Bindings with streaming and `Request`/`Response` transfer
- [Use WebSockets](use-websockets.md) — Handle inbound WebSocket upgrades and open outbound WebSocket connections

## Building and Contributing

- [Build from source](build-from-source.md) — Linux and macOS toolchain prerequisites, submodules, and CMake presets
- [Build on Windows](build-on-windows.md) — Windows MSVC static-CRT build, local Host support, and platform differences
- [Format source](format-source.md) — Pinned `clang-format` / `ruff` / formatting checks
- [Run tests](run-tests.md) — Focused CTest suites, sanitizers, Linux sandbox gates, and documentation verification

## Maintainer Runbooks

- [Execute the v0.4.3 patch plan](maintainers/v0-4-3-execution-plan.md) — Fetch objects, WebSocket and SSE, handler and Binding contexts, Host diagnostics and streaming memory checks
- [Verify platform and Web API fixes](maintainers/implement-platform-and-web-api-fixes.md) — Maintainer verification runbook for the `v0.4.2` resource-limit and Web API standards fixes

Back to [Documentation index](../README.md).
