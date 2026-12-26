# Use Binding RPC v2

A Binding runs trusted code in its own JavaScript runtime inside a worker.
In this example the app asks `env.VAULT` to authenticate a message. Only
the Binding reads the secret. It returns a Base64-encoded HMAC-SHA-256 tag.

[Run the full example](../../examples/binding-rpc-v2/README.md) ·
[Check permissions](../reference/security/binding-permissions.md) ·
[Read the RPC contract](../design/bindings/rpc-v2.md)

## 1. Create the files

Start in an empty directory with `workerlet` and `workerlet-core` on your
path. In a POSIX shell with OpenSSL, create the directories and a disposable
test key. Leave `secrets/` out of version control.

```sh
umask 077
mkdir -p app bindings/vault secrets
openssl rand -hex 32 | tr -d '\n' > secrets/signing-key
```

The Host owns `bindings/` and `secrets/`. The app owns only `app/`.
Each Binding directory contains exactly one manifest and one self-contained
ES module. Its directory name is the Binding ID, here `vault`.

### Binding manifest

Save `bindings/vault/manifest.json`. Web Crypto requires no `workerlet:*`
imports. If you add imports later, include direct and transitive modules
in `permissions.modules`. Declare native resources under `sandbox.requires`
only when the package uses them.

```json
{
  "apiVersion": "workerlet/binding-v2",
  "permissions": {
    "modules": []
  }
}
```

### Binding implementation

Save `bindings/vault/index.js`. The factory returns synchronously.
Its methods can perform asynchronous work.

```js
export default function createVault({ secrets }) {
  const encode = new TextEncoder();

  return {
    async sign(text) {
      const key = await crypto.subtle.importKey(
        'raw',
        encode.encode(secrets.signingKey),
        { name: 'HMAC', hash: 'SHA-256' },
        false,
        ['sign'],
      );

      const message = encode.encode(text);
      const mac = await crypto.subtle.sign('HMAC', key, message);
      return btoa(String.fromCharCode(...new Uint8Array(mac)));
    },
  };
}
```

### App manifest

Save `app/workerlet.json`. The app names the secret file with `valueFrom`.
The Host rejects inline secrets. `envName` sets the property on the app's
`env` object. If omitted, the property name is the Binding ID.

```json
{
  "apiVersion": "workerlet/app-v4",
  "bindings": {
    "vault": {
      "envName": "VAULT",
      "secrets": {
        "signingKey": {
          "valueFrom": "signing-key"
        }
      }
    }
  }
}
```

### App handler

Save `app/bundle.mjs`. The proxy sends a string to the Binding and returns
a Promise for the tag.

```js
export default {
  async fetch(request, env) {
    const text = await request.text();
    const sig = await env.VAULT.sign(text);
    return Response.json({ sig });
  },
};
```

## 2. Run the signer

```sh
workerlet \
  --app-dir ./app \
  --bindings-dir ./bindings \
  --secrets-dir ./secrets \
  --listen 127.0.0.1:8080 \
  --ready-fd 1
```

In a second terminal, send a test message. The `sig` value depends on
the key you generated. Repeating the same request should return the same tag.

```sh
curl -fsS --data 'hello' http://127.0.0.1:8080/
```

### Deploy on a managed Host

Install the package in the Host registry and the key in the app's secret
directory. For an app named `orders`, use the following paths in the
[managed Host configuration](../reference/host-configuration.md#hostjson).

| Setting | Example | Files |
| --- | --- | --- |
| `paths.bindings` | `/srv/workerlet/bindings` | `vault/manifest.json` and `vault/index.js` |
| `paths.secrets` | `/srv/workerlet/secrets/{application}` | `orders/signing-key` |

Submit only `app/` through the Admin API. The app can narrow the package's
network, filesystem, environment and standard stream permissions.
A `workerlet/app-v4` app omits `envName` and imports `workerlet:binding/vault`.

### Factory and shutdown

- The factory receives frozen `{ config, secrets, log, onShutdown }` and
  returns 1–128 public methods. Each method receives `(input, call)`.
  The frozen `call` exposes `requestId`, `deadline` and `signal`.
- `onShutdown(fn)` accepts up to 64 callbacks. On graceful shutdown,
  callbacks run in reverse order under the Binding policy after pending
  calls and channels settle. The worker allows 1,000 ms for callbacks.
- The Host's 2,000 ms grace period starts at `request_shutdown()`, even
  under command backpressure. At expiry the Host terminates and reaps
  the worker.

## 3. Scheduling, call options, errors, and quotas

The event loop rotates between the app and its Bindings. Each turn limits
calls, control messages and JavaScript jobs so one busy queue cannot
monopolize the loop.

### Call options (`{ signal, timeoutMs }`)

Pass an optional second argument to a Binding method or an `RpcTarget` proxy.
Inside the handler above, you can limit signing to 500 ms.

```js
const sig = await env.VAULT.sign(text, {
  signal: request.signal,
  timeoutMs: 500,
});
```

- `timeoutMs` can only **tighten** the current HTTP request deadline; it cannot
  extend past it. `timeoutMs: 0` rejects immediately with
  `DOMException(..., "TimeoutError")` without entering the Binding.
- A pre-aborted `signal` rejects immediately without entering the Binding.
  Aborting in-flight propagates a cloned structured reason to Binding
  `call.signal`.
- Unknown keys, negative `timeoutMs`, non-`AbortSignal` values, or getter
  properties on `options` fail closed with `TypeError`.
- **Late-result disposal:** if a call times out or aborts before the Binding
  Promise settles, any `ReadableStream`, `WritableStream`, `Request`,
  `Response`, or `RpcTarget` inside the late resolution graph is canceled or
  disposed automatically inside the Binding Runtime (cycle-safe and
  deduplicated).

### Structured remote errors

Genuine `Error`, `TypeError`, `RangeError`, `SyntaxError`, `URIError`,
`DOMException` (preserving `.name`), and `QuotaExceededError` (preserving
`.quota` and `.requested`) round-trip cleanly into authentic error instances in
the caller's runtime. Hostile getters and `Proxy` throws fail closed to a generic
`Error("binding call failed")` without executing untrusted accessors.

### Three-tier quota ledger

Quotas are reserved atomically before cloning payloads or creating handles and
released deterministically when calls, streams, or handles finish:

| Resource | Per-Request | Per-Binding | Per-Worker |
| --- | ---: | ---: | ---: |
| Inflight RPC calls | 64 | 1,024 | 1,024 |
| Active stream proxies | 16 | 64 | 256 |
| Active remote handles (`RpcTarget`) | 32 | 128 | 512 |
| Queued RPC/stream frames | 512 | 2,048 | 4,096 |
| Queued stream/RPC bytes | 4 MiB | 8 MiB | 16 MiB |

## 4. Bidirectional credit-based Stream proxies

Sections 4–6 use the same `env.VAULT` binding as the signer. Each example
assumes the Binding factory returns the method shown.

Both `ReadableStream` and `WritableStream` transfer in either direction
(`User → Binding` and `Binding → User`) as call inputs, return values, or
`Request`/`Response` bodies:

- **Credit backpressure:** each stream starts with a `64 KiB` credit window and
  chunks frames to at most `64 KiB` (automatically slicing larger writes such as
  a `200 KiB` `Uint8Array`). Per-stream staging is capped at `2 MiB` and `256`
  frames. Credit refills only when the downstream consumer drains data.
- **Cancel, abort, and error propagation:** `reader.cancel(reason)` and
  `writer.abort(reason)` propagate structured reasons across the boundary; source
  or sink errors preserve typed error subclasses.
- **Fail-closed guards:** locked or disturbed streams are rejected before
  transfer. If a composite argument fails validation, earlier valid streams or
  HTTP bodies in the same batch roll back intact.
- **Cross-request ownership fencing:** User-side stream proxies carry their
  owning `request_id`. Any read, write, `getReader()`, `getWriter()`, `tee()`,
  `pipeTo()`, `cancel()`, `abort()`, or re-transfer from a different request
  rejects with `DOMException("InvalidStateError")` without mutating the owner's
  stream.

```js
// Direct Binding -> User -> HTTP client streaming passthrough
export default {
  async fetch(request, env) {
    const stream = await env.VAULT.openEventStream(100);
    return new Response(stream, {
      headers: { 'content-type': 'application/x-ndjson' },
    });
  },
};
```

## 5. Controlled `Request` and `Response` proxies

Web `Request` and `Response` objects (including genuine subclasses) cross
`User ↔ Binding` safely:

- **Inline vs streaming bodies:** unconsumed fixed bodies `<= 64 KiB` use an
  inline fast path without consuming a stream slot; streaming bodies (or bodies
  `> 64 KiB`) automatically attach a credit-backed `ReadableStream` proxy.
- **Immutable headers, `Set-Cookie`, and `Request.referrer`**
  multi-value `Set-Cookie` headers round-trip intact (`headers.getSetCookie()`),
  and `Headers` live sorted/combined iteration and Web IDL `ByteString`
  validation match across User and Binding runtimes. Returned proxy `Response`
  headers and `Response.error()` headers (in both directions) are immutable.
  `Request.referrer` defaults to `"about:client"` and propagates explicit `""`
  and permitted HTTP/HTTPS URLs cleanly in both directions.
- **`Request.signal` propagation:** pre-aborted, queued-aborted, and live
  aborts on `request.signal` propagate to the receiving runtime's `Request`.
- **Fail-closed rejections:** already-consumed (`bodyUsed`), locked-body,
  prototype-spoofed, and WebSocket-attached `101` `Response` objects are
  rejected. Rejected composite calls roll back without marking valid bodies as
  used.

```js
// Return a Binding-constructed streaming Response directly from fetch()
export default {
  fetch(request, env) {
    return env.VAULT.handleProxyRequest(request);
  },
};
```

## 6. Remote object handles (`RpcTarget`)

Binding code can export stateful remote objects by subclassing the native-branded
`RpcTarget` intrinsic (exposed **only** in Binding Runtimes, never in the User
Runtime):

```js
// Inside Binding Runtime (bindings/vault/index.js)
class DocumentSession extends RpcTarget {
  constructor(label, leaseMs) {
    super(leaseMs !== undefined ? { leaseMs } : undefined);
    this.label = label;
    this.items = [];
  }
  append(item) {
    this.items.push(String(item));
    return this.items.length;
  }
  [Symbol.dispose]() {
    // Bounded, fault-isolated cleanup hook
    this.items.length = 0;
  }
}
```

On the User side, workerlet returns a **frozen, null-prototype method stub**:

```js
export default {
  async fetch(request, env) {
    const session = await env.VAULT.openSession('draft', { timeoutMs: 1000 });
    try {
      await session.append('line-1');
      const count = await session.append('line-2');
      return Response.json({ count });
    } finally {
      session.dispose();
    }
  },
};
```

Key invariants:

- **Explicit opt-in only:** ordinary non-`RpcTarget` class instances, `Proxy`
  wrappers, and targets with getter/setter properties are rejected fail-closed.
  Exported methods are snapshotted at export time so later mutation cannot
  hijack calls.
- **Composable:** handle methods support `{ signal, timeoutMs }`, streams,
  `Request`/`Response` proxies, structured errors, and returning nested/chained
  `RpcTarget` handles.
- **Leases and disposal:** every handle is bounded by
  `min(leaseMs, request deadline)` and automatically disposed on explicit
  `.dispose()` / `[Symbol.dispose]()` / `[Symbol.asyncDispose]()`, lease expiry,
  request completion, or asynchronous QuickJS GC-finalizer fallback.
  Binding-side `[Symbol.dispose]()` hooks are fault-isolated and CPU-bounded.
- **Ownership fencing:** handles belong strictly to their creating request and
  cannot be invoked, disposed, or passed back to a Binding from another request
  (`DOMException("InvalidStateError")`).

## Next steps

- Run the full 14-route showcase and verifier in
  [examples/binding-rpc-v2](../../examples/binding-rpc-v2/README.md).
- Review security boundaries in
  [Binding Modules and Permissions](../reference/security/binding-permissions.md) and
  [Linux Sandbox](../reference/security/linux-sandbox.md).
- Read the wire/internal design in
  [Binding RPC v2 Technical Design](../design/bindings/rpc-v2.md).
