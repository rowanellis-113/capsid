# Design Documentation

Architectural and engineering specifications organized by subsystem. Implementation status (`Delivered` vs. `Planned`) is recorded per document rather than by versioned folders.

## Subsystems

- **[Runtime](runtime/README.md)** — Worker execution model, engine foundation, Web API alignment, and native Module Worker (`capsid/app-v3`):
  - [Runtime architecture](runtime/runtime-architecture.md) *(Delivered)*
  - [Web API standards](runtime/web-api-standards.md) *(Delivered)*
  - [Engine foundation upgrade](runtime/engine-foundation-upgrade.md) *(Delivered)*
  - [Module Worker runtime](runtime/module-worker-runtime.md) *(Delivered)*
  - [Web Platform core and runtime utilities](runtime/web-platform-core.md) *(Delivered)*
- **[Host and scheduling](host/README.md)** — `capsid-host`, configuration contracts, elastic process pools, and OS resource enforcement:
  - [Host architecture](host/host-architecture.md) *(Delivered)*
  - [Config v2 schema and local CLI](host/config-v2-schema.md) *(Delivered)*
  - [Elastic pools and tenant memory budgets](host/elastic-pools.md) *(Delivered)*
  - [Platform resource limits](host/platform-resource-limits.md) *(Delivered)*
- **[Trusted Bindings](bindings/README.md)** — Dual-runtime capability packages, Linux sandbox profiles, and Binding RPC v2:
  - [Binding v1 architecture and sandbox](bindings/architecture-and-sandbox.md) *(Delivered)*
  - [Binding RPC v2](bindings/rpc-v2.md) *(Delivered)*
  - [Binding v1 implementation gates](bindings/implementation-gates.md) *(Delivered)*
- **[Debugger](debugger/README.md)** — Local single-worker Chrome DevTools Protocol integration:
  - [Single-worker CDP debugger](debugger/single-worker-cdp.md) *(Delivered)*

Back to [Documentation index](../README.md) · [Roadmap](../../ROADMAP.md).
