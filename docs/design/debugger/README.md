# Debugger Design

Engineering specification for Capsid's loopback-only single-worker developer debugger.

| Document | Status | Scope |
| --- | --- | --- |
| [Single-worker CDP debugger](single-worker-cdp.md) | Delivered (`v0.5.0`–`v0.5.1`) | Loopback `InspectorService` (`do_accept()` resiliency, HTTP discovery bounds, `32 MiB` IPC reassembly cap, local JSON-RPC `-32700` / `-32600` rejection), FetchRPC wire `v4` inspector frames (`29..31`), pre-flush shutdown unblocking, and four-class heap-snapshot memory accounting |

Companion engine foundation spec: [Engine foundation upgrade](../runtime/engine-foundation-upgrade.md).

Back to [Design index](../README.md) · [Documentation index](../../README.md).
