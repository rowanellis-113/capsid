# Web API Standards Alignment (`v0.4.2`)

> **Status**: Delivered in `v0.4.2` (signed off across Linux, Windows, and macOS x86_64; C ABI v8, FetchRPC v4, `capsid/app-v2` / `capsid/host-v2`).

For the default Capsid runtime, applicable wire protocol and Web API standards
govern observable behavior. The pinned `workerd` (`v1.20261010.1`) captures are
retained untouched as differential migration evidence. This document records the
Web API standards alignment delivered in `v0.4.2` over the `v0.4.1` baseline.

## WebSocket text, binary data, and close

- **Outgoing text (`src/worker_runtime.cc`).** `capsidChannelEncodeText` converts
  JS strings to `USVString` before UTF-8 encoding so isolated UTF-16 surrogates
  encode on the wire as `EF BF BD` while valid surrogate pairs encode their
  original scalar value once. Verified across local pairs and both network roles
  against strict Node (`ws`) and Python (`websockets`) peers.
  [WebSocket send](https://websockets.spec.whatwg.org/#dom-websocket-send) ·
  [RFC 6455 section 5.6](https://datatracker.ietf.org/doc/html/rfc6455#section-5.6)
- **Incoming text (`src/host/ws_stream.cc`).** Complete text messages are
  UTF-8 validated across fragmented frames and partial socket reads (including
  interleaved Ping frames and multi-byte code points split across fragments).
  Malformed or truncated text fails the connection with Close `1007` (when a
  Close can be sent) and delivers zero application messages in both server and
  client roles.
  [RFC 6455 section 8.1](https://datatracker.ietf.org/doc/html/rfc6455#section-8.1)
- **Blob and close semantics (`js/websocket.js`).** `send(blob)` extracts the
  `Blob` bytes and transmits them as a single binary frame (preserving order
  across text, `Blob`, empty `Blob`, and Close). On outbound `new WebSocket(url)`
  clients, `close(code, reason)` converts `code` via `[Clamp] unsigned short`,
  accepts only `1000` or `3000`–`4999` (throwing `DOMException(..., "InvalidAccessError")`
  on e.g. `close(1001)` while still accepting peer Close `1001`), and rejects
  reasons exceeding `123` UTF-8 bytes with `SyntaxError`. `send()` throws
  `InvalidStateError` while `CONNECTING`, returns silently in `CLOSING`/`CLOSED`,
  and maintains standard `bufferedAmount` accounting. Server `WebSocketPair`
  endpoints retain their existing close-code contract independently.
  [WebSocket API](https://websockets.spec.whatwg.org/#the-websocket-interface)

## Headers, Fetch dictionaries, URL records, and Request metadata

- **Headers (`src/fetch_helpers.cc`, `js/fetch.js`).** `entries()`, `keys()`,
  `values()`, `[Symbol.iterator]()`, and `forEach()` observe live mutations at
  the iterator's numeric index in sorted/combined order while preserving distinct
  `Set-Cookie` entries. Public entry points enforce Web IDL `ByteString`
  conversion (`U+00FF` allowed, `>= U+0100` throws `TypeError`) and RFC 9110
  non-empty ASCII token header names. Custom `[Symbol.iterator]` properties on
  existing `Headers` instances are honored consistently across `new Headers()`,
  `new Request()`, `new Response()`, `Response.json()`, and `fetch()`. Both
  unmodified WPT `headers-basic` and `headers-errors` files pass, and the 99-case
  User/Binding comparison (`tools/headers-contract.mjs`) tracks all 32
  standard-vs-locked-workerd differences while preserving raw `workerd` archives.
  [Fetch Headers](https://fetch.spec.whatwg.org/#headers-class) ·
  [Web IDL ByteString](https://webidl.spec.whatwg.org/#es-ByteString)
- **Fetch dictionary conversion, snapshot isolation, and initialization order
  (`js/fetch.js`, `src/fetch_http_objects.cc`).**
  - `RequestInit` converts all 15 standard Fetch dictionary members (`body`,
    `cache`, `credentials`, `duplex`, `headers`, `integrity`, `keepalive`,
    `method`, `mode`, `priority`, `redirect`, `referrer`, `referrerPolicy`,
    `signal`, `window`) in canonical lexicographical Web IDL order regardless of
    enumerability or prototype inheritance, validating enum values (`duplex: "half"`,
    `priority: "high" | "low" | "auto"`, etc.) during member conversion on both
    `new Request()` and `fetch()`.
  - `ResponseInit` converts `headers` → `status` (`unsigned short` via `ToUint16`,
    so `200.75` and `65736` both convert to `200` before Fetch's `[200, 599]` /
    WebSocket `101` range check) → `statusText` (`ByteString`, rejecting `>= U+0100`
    before reading `webSocket`) → `webSocket`.
  - `HeadersInit` conversion is split into two phases: dictionary conversion
    runs Web IDL sequence/record `ByteString` conversion and immediately snapshots
    mutable `Headers` instances (`cloneHeaderState`) so later getters or
    `data.toJSON()` cannot mutate the converted headers, while HTTP header
    field-name/value and pair-length validation are deferred to Fetch's header-fill
    stage after dictionary conversion and status range validation.
  - `Response.json(data, init)` converts `ResponseInit` first, serializes `data`
    via `JSON.stringify()` second, and shares `construct_response_with_bag` with
    `new Response()` so status range validation (`RangeError`) precedes header
    fill (`TypeError`) and default `content-type: application/json` assignment.
  [Fetch RequestInit](https://fetch.spec.whatwg.org/#requestinit) ·
  [Fetch Response.json](https://fetch.spec.whatwg.org/#dom-response-json) ·
  [Web IDL dictionaries](https://webidl.spec.whatwg.org/#es-dictionary)
- **Record conversion (`js/url-search-params.js`, `js/fetch.js`).** `record<>`
  conversion snapshots own keys via `Reflect.ownKeys` and re-checks
  `Reflect.getOwnPropertyDescriptor` immediately before converting each enumerable
  key and reading its value, skipping deleted or non-enumerable keys without
  falling through to prototypes and rejecting enumerable `Symbol` keys with
  `TypeError`.
  [Web IDL records](https://webidl.spec.whatwg.org/#es-record) ·
  [URLSearchParams](https://url.spec.whatwg.org/#interface-urlsearchparams)
- **Request referrer (`js/fetch.js`, `src/fetch_http_objects.cc`, `src/binding_rpc.cc`, `js/binding-rpc-bridge.js`).**
  `Request.referrer` defaults to `"about:client"`, preserves explicit empty string
  (enumerable or non-enumerable) and permitted HTTP/HTTPS URLs across construction,
  `clone()`, and both Binding RPC directions, while retaining outgoing referrer
  policy and egress checks.
  [Binding RPC contract](../bindings/rpc-v2.md) ·
  [Fetch Request referrer](https://fetch.spec.whatwg.org/#dom-request-referrer)

## Events and channel messaging

- **Port delivery and cloning (`js/message-channel.js`).** Each `MessagePort`
  starts with a disabled FIFO macrotask queue enabled by `start()` or assigning
  `onmessage`; an `addEventListener('message', ...)` registration alone leaves
  delivery queued. Channel `MessageEvent.source` defaults to `null`, payloads are
  structured-cloned on `postMessage` so post-send mutations are invisible to the
  receiver, microtasks run before macrotask delivery, and `ArrayBuffer` /
  `MessagePort` transfers validate atomically (throwing `DataCloneError` before
  any detachment on duplicate or invalid transfers).
  [HTML MessagePort](https://html.spec.whatwg.org/multipage/web-messaging.html#message-ports)
- **Event dispatch and promise rejection reporting (shipped as `0081-standards-events-and-rejection.patch` in `v0.4.2`, consolidated into `patches/txiki/0006-standards-event-target-and-fetch.patch` in `v0.5.0`).**
  `EventTarget` accepts `capture` and `passive` options, resolves object
  `handleEvent` at dispatch time, reports listener exceptions via `reportError`
  without aborting sibling listeners, resets `currentTarget` to `null` and clears
  stop flags after dispatch, exposes high-resolution `timeStamp`, defines
  `isTrusted` as an own non-configurable `[LegacyUnforgeable]` getter, defaults
  `CustomEvent.detail` to `null`, removes arbitrary `self['on' + type]` reflection,
  allows public `new PromiseRejectionEvent(type, init)`, sets `cancelable: true`
  on `unhandledrejection`, and delivers the original `reason` on `rejectionhandled`.
  All 36/36 tests in the selected `promise-rejection-events.js` support source
  (including the four previously timing-out nested-task cases) and the
  `PromiseRejectionEvent` constructor WPT pass with zero timeouts.
  [DOM events](https://dom.spec.whatwg.org/#dispatching-events) ·
  [HTML rejection reporting](https://html.spec.whatwg.org/multipage/webappapis.html#unhandled-promise-rejections)

## Ownership diagnostics

Cross-request ownership errors and illegal-receiver errors across `js/fetch.js`,
`js/websocket.js`, `js/message-channel.js`, `src/fetch_helpers.cc`, and
`src/worker_runtime.cc` emit concise Capsid English diagnostics naming the
operation, resource, and ownership boundary without vendor support URLs or
unavailable `state.acceptWebSocket()` recommendations. Differential contract
gates (`tools/headers-contract.mjs`, `tools/native-fetch-arguments-contract.mjs`,
`tools/binding-fetch-arguments-contract.mjs`) preserve the frozen `workerd`
archives verbatim while explicitly asserting Capsid's expected diagnostic text,
`TypeError` class, and receiver behavior.

## Verification summary

Delivered and independently signed off across Linux (`RelWithDebInfo`, 116/116
CTest incl. WPT, Native/Binding Fetch arguments, and Headers suites), Windows
(`MSVC 19.50 MinSizeRel`), and macOS (`darwin-x86_64 RelWithDebInfo`, 11/11
registered CTests). Locked WPT sources, raw `workerd` fixtures, and historical
reports remain untouched. [Conformance register](../../reference/web-conformance.md) ·
[WebSocket observations](../../reference/protocol/websocket-semantics.md) ·
[Historical `v0.4.1` WPT profile](../../../tests/wpt/workerd-default-profile-v2.json)
