# Reference Documentation

Normative contracts, APIs, configuration schemas, platform matrices, and measured quality reports.

## APIs, Configuration, and Runtime

- [Embedding API (C/C++ ABI v8)](embedding-api.md) — `libcapsid_runtime` C/C++ headers, lifecycle, and event loop contract
- [Host configuration](host-configuration.md) — `capsid/host-v2`, `capsid/app-v2`, `capsid/app-v3`, and `capsid/binding-v1` schema reference
- [Runtime behavior](runtime-behavior.md) — Runtime execution invariants, request cancellation, and regression controls
- [Platform support](platform-support.md) — Linux, macOS, and Windows capabilities, sandboxing support, and package formats

## Wire Protocol and WebSockets

- [Protocol reference index](protocol/README.md)
  - [FetchRPC v4 contract](protocol/fetchrpc-v4.md)
  - [FetchRPC v4 duplex channels (A2)](protocol/fetchrpc-v4-channels.md)
  - [WebSocket semantics](protocol/websocket-semantics.md)

## Security and Sandbox

- [Security reference index](security/README.md)
  - [Capability policy](security/capability-policy.md)
  - [Module permissions](security/module-permissions.md)
  - [Binding permissions](security/binding-permissions.md)
  - [Linux sandbox](security/linux-sandbox.md)

## Compatibility, Frameworks, and Quality

- [Web conformance](web-conformance.md) — Pinned 175-file WPT profile (`CAPSID-MIN-2025-subset-v1`), 80-file ES2022–ES2025 Test262 `workerd` differential ledger, `v0.4.2`–`v0.6.0` standards alignment, `EventSource`, `scheduler.wait()`, `.bytes()`, User Timing, and `capsid/app-v3` surfaces
- [Frameworks](frameworks/README.md) — Pinned compatibility matrices for [Hono](frameworks/hono.md), [itty-router](frameworks/itty-router.md), [H3 v2](frameworks/h3-v2.md), and [Elysia](frameworks/elysia.md)
- [Benchmarks](benchmarks.md) — Cold-start latency, memory density, and HTTP throughput methodology and measurements
- [Release status](release-status.md) — `v0.6.0` runtime contract, captured GitHub Release provenance (`v0.5.1`), ABI/wire compatibility, and measured performance scope

Back to [Documentation index](../README.md).
