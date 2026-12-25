# workerlet examples

Start with the [app and Host walkthrough](../docs/guides/configure-application.md#run-the-example).
It runs [`workerlet.json`](configuration/app/workerlet.json) and
[`host.json`](configuration/host.json) together. Use
[`host-managed.json`](configuration/host-managed.json) for the
[Linux deployment](../docs/reference/host-configuration.md#startup-and-operations).

## Run and verify

Run the Host in one terminal and the example's verifier in another.
Each example uses port 8080. Stop the Host before starting the next one.

| Example | What to try |
| --- | --- |
| [Module Worker](module-worker/README.md) | Read `env`, register `ctx.waitUntil()` and keep a WebSocket open |
| [Trusted Bindings](binding-rpc-v2/README.md) | Call two services, pass streams and dispose of remote objects |
| [WebSockets](websocket-showcase/README.md) | Accept an upgrade, connect to a peer and verify a gzip fallback |
| [Node.js compatibility](../docs/guides/use-nodejs-compat.md) | Import `node:buffer` and bundle a TypeScript route |

For a single WebSocket handler see [inbound echo](websocket.js) or
[outbound client](websocket-outbound.js).

## Run a framework

[Hono](hono-reference/README.md) · [itty-router](itty-router-reference/README.md) ·
[H3](h3-v2-reference/README.md) · [Elysia](elysia-reference/README.md)

See the [framework matrix](../docs/reference/frameworks/README.md) for
the pinned versions and test scope.

## Embed the SDK

The [C11 channel probe](c11-embed/channel_probe.c) uses the
[public embedding API](../docs/reference/embedding-api.md).
