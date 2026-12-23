# Capsid Examples

## Configure the Host and app

Run the [configuration example](../docs/guides/configure-application.md#run-the-example)
to see how [`host.json`](configuration/host.json) limits the settings in
[`capsid.json`](configuration/app/capsid.json). Use the
[managed template](configuration/host-managed.json) for the
[Linux deployment walkthrough](../docs/reference/host-configuration.md#startup-and-operations).

## Runnable Host Showcases (`capsid/app-v3`)

Start `capsid-host` in one terminal as shown in each showcase's README, then run its `verify.py` in a second terminal:

| Example | Highlights | Verify command (against running `capsid-host`) |
| --- | --- | --- |
| [module-worker](module-worker/README.md) | Native `fetch(request, env, ctx)`, recursively frozen `env` (`value`, `valueFrom` secrets without `capsid:env`, explicit `bindings.<id>.envName`, raw hyphenated Binding IDs), per-request `ExecutionContext` / `ctx.waitUntil()` tails bounded by `request.tailTimeout`, and dual-branch `101 WebSocketPair + ctx.waitUntil()` | `python3 ./examples/module-worker/verify.py` |
| [binding-rpc-v2](binding-rpc-v2/README.md) | Full Binding RPC v2 (`M4A`–`M4D`) through `env.VAULT` and `env.TELEMETRY`: fair multi-Binding scheduling, typed errors, `{ signal, timeoutMs }`, 3-tier quotas, credit-based `ReadableStream`/`WritableStream` proxies, inline & streaming `Request`/`Response` proxies, and `RpcTarget` handles | `python3 ./examples/binding-rpc-v2/verify.py` |
| [websocket-showcase](websocket-showcase/README.md) | Inbound `WebSocketPair` (`101`), subprotocol negotiation, `allowHalfOpen`, delayed `accept()`, `Blob` vs `ArrayBuffer` binary modes, outbound `new WebSocket()` under `permissions.fetch.allow`, and gzip Upgrade fallback | `python3 ./examples/websocket-showcase/verify.py` |

## Minimal Single-File Snippets

- [websocket.js](websocket.js) — Minimal inbound `WebSocketPair` echo handler (`fetch(request, _env, _ctx)`)
- [websocket-outbound.js](websocket-outbound.js) — Minimal outbound `new WebSocket()` client (`fetch(request, _env, _ctx)`)

## Framework Reference Apps

Pinned, offline-reproducible npm reference suites used by the framework
compatibility gates (see [Framework guides](../docs/reference/frameworks/README.md)):

- [hono-reference](hono-reference/README.md)
- [itty-router-reference](itty-router-reference/README.md)
- [h3-v2-reference](h3-v2-reference/README.md)
- [elysia-reference](elysia-reference/README.md) ([Elysia guide](../docs/reference/frameworks/elysia.md))

## C11 SDK Embedding

- [c11-embed/channel_probe.c](c11-embed/channel_probe.c) — Direct C ABI v8 (`<capsid/runtime.h>`) channel probe
