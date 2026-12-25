# Use WebSockets

Use [`WebSocketPair`](../../examples/websocket.js) to accept a connection
or [`new WebSocket(url)`](../../examples/websocket-outbound.js) to connect
to a remote service. The [runnable example](../../examples/websocket-showcase/README.md)
includes a verifier for all eight routes.

## 1. Inbound WebSockets (`WebSocketPair`)

Create a connected `[client, server]` pair, call `server.accept()` on the
worker-held endpoint, and return the paired `client` endpoint in a `101`
`Response`:

```js
export default {
  fetch(request, env, ctx) {
    if (request.headers.get('upgrade')?.toLowerCase() !== 'websocket') {
      return new Response('Upgrade required', { status: 426 });
    }
    const [client, server] = Object.values(new WebSocketPair());
    server.accept();
    server.binaryType = 'arraybuffer';

    server.addEventListener('message', (event) => {
      server.send(event.data);
    });

    // On workerlet/app-v3 Module Workers, ctx.waitUntil() tail work runs
    // independently of the retained 101 WebSocket lifetime.
    ctx?.waitUntil?.(Promise.resolve());

    return new Response(null, { status: 101, webSocket: client });
  },
};
```

### Important inbound behaviors

- **Default `binaryType`:** under the pinned workerd `2026-08-20` profile,
  `binaryType` defaults to `"blob"`. Set `server.binaryType = 'arraybuffer'`
  when you want incoming binary frames as `ArrayBuffer` without allocating a
  `Blob`. Invalid assignments are ignored and preserve the current mode.
- **Subprotocol negotiation:** inspect `request.headers.get('sec-websocket-protocol')`
  and include the chosen protocol in the `101` `Response` `headers`.
- **Graceful half-open drain (`allowHalfOpen`):** call
  `server.accept({ allowHalfOpen: true })` to send a final message from the
  `close` handler after observing the peer's clean Close frame before calling
  reciprocal `server.close(1000, 'done')`.
- **Delayed `accept()`:** returning `101` before `server.accept()` buffers early
  incoming frames in order until `accept()` runs (provisional coupling is
  bounded by the earlier of the request deadline and 10 seconds).
- **Retained connection lifetime &amp; `ctx.waitUntil()` dual-branch (`workerlet/app-v3`):** once upgraded, an inbound WebSocket can live
  beyond the initial HTTP response as a bounded Host-owned duplex connection,
  and active WebSocket sessions are exempt from elastic idle eviction. On
  `workerlet/app-v3` Module Workers, `ctx.waitUntil()` tail work settles on its own
  `request.tailTimeout` branch without closing the upgraded WebSocket.
- **Fail-closed `Response` checks:** coupling a `webSocket` to a non-`101`
  status throws `RangeError`, a non-empty body on `101` is rejected, and
  cloning an upgraded `101` `Response` is rejected.

## 2. Outbound WebSockets (`ws://` / `wss://`)

Outbound WebSockets use Host-mediated DNS, egress checks, TCP/TLS/SNI, and
RFC 6455 handshakes governed by **`permissions.fetch.allow`** in `workerlet.json`
(and `permissions.fetchTargets` in managed `host.json`). Outbound access is
denied by default:

```json
{
  "apiVersion": "workerlet/app-v3",
  "entry": "bundle.mjs",
  "permissions": {
    "fetch": {
      "allow": [
        "echo.example.com:443"
      ]
    }
  }
}
```

*(Legacy `workerlet/app-v2` single-argument manifests use `"apiVersion": "workerlet/app-v2"` with the same `permissions.fetch.allow` field.)*

```js
export default {
  async fetch(request, env, ctx) {
    const reply = await new Promise((resolve, reject) => {
      const ws = new WebSocket('wss://echo.example.com/ws', ['demo.v1']);
      ws.binaryType = 'arraybuffer';
      ws.onopen = () => ws.send('hello');
      ws.onmessage = (event) => {
        ws.close(1000, 'done');
        resolve(event.data);
      };
      ws.onerror = () => reject(new Error('WebSocket failed'));
    });
    return new Response(reply);
  },
};
```

- workerlet enforces RFC 6455 §4.1 strictly: if a server returns a subprotocol not
  in the offered list, the connection is rejected.
- An unfinished outbound constructor follows its owning HTTP request's lifetime;
  once `open` fires, an established connection can outlive the response body
  within Host channel budgets, but another HTTP request can never reuse its
  native I/O origin.

## 3. HTTP Upgrade fallback (`fetch` with `Upgrade: websocket`)

Calling `fetch(url, { headers: { Upgrade: 'websocket' } })` against an endpoint
that replies with an ordinary HTTP status (for example `200 OK`, including
`Content-Encoding: gzip`) falls back cleanly to a credit-controlled Fetch
response body with transparent streaming gzip decoding. See
[Native runtime behavior](../reference/runtime-behavior.md#upgrade-fallback-gzip).

## 4. Framing, close codes, and transport budgets

The Host handles masking, fragmentation and Ping/Pong. Incoming text must be
valid UTF-8 across all fragments. Invalid text closes the connection with
1007. Outgoing text replaces isolated surrogates with U+FFFD. Sending a
`Blob` produces a binary frame.

| Operation | Behavior |
| --- | --- |
| Client `close(code, reason)` | Code 1000 or 3000–4999. Other codes throw `InvalidAccessError`. A UTF-8 reason over 123 bytes throws `SyntaxError`. |
| Server `WebSocketPair` close | Codes 1000–4999 except 1004, 1005, 1006 and 1015 |
| Invalid peer close code | Protocol error 1002. A peer may send 1001. |
| Client `send()` | Throws `InvalidStateError` while connecting. Returns silently while closing or closed. |

| Default budget | Host config | C ABI |
| --- | --- | --- |
| Message size | 1 MiB | 1 MiB |
| Sends per worker | 4 MiB | 16 MiB |
| Queue per channel | 2 MiB | 4 MiB |

Compression, hibernation and cross-worker broadcast are unavailable.

## Next steps

- Run and verify every scenario locally with
  [examples/websocket-showcase](../../examples/websocket-showcase/README.md).
- [Check memory and file descriptors](../reference/benchmarks.md#websocket-and-sse-stability)
  during echo, concurrent connections, resets and slow reads.
- Read the complete compatibility scope in
  [WebSocket Semantics](../reference/protocol/websocket-semantics.md).
- Configure egress targets and pool settings in
  [Configure an application](configure-application.md) and
  [Host configuration](../reference/host-configuration.md).
