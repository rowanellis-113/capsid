# workerd WebSocket Semantics and Compatibility Scope

Reviewed against `v0.5.0` (`0.5.0`) and the locked `workerd v1.20261010.1` reference.
This is a bounded compatibility reference, not a browser/workerd certification
or a pending-release diary. [Current status](../release-status.md) identifies the
actual released source, raw standards conflicts and independent performance scope.

## Reference and Execution Boundary

- workerd release `v1.20261010.1`, source
  `8f311ae3e3cf3064983f56a6a1c8b7ee33d6b99f`;
- compatibility date `2026-08-20`, no explicit compatibility flags;
- platform-specific binaries, compressed assets and client/tool identities in
  the [reference lock](../../../tests/fixtures/workerd-ws/reference-lock.json) and
  [native Windows lock](../../../tests/fixtures/workerd-ws/reference-lock-windows.json);
- source-bound required gate in
  [`tools/run-workerd-ws-gate.mjs`](../../../tools/run-workerd-ws-gate.mjs).

The Linux comparison uses the reference plus Capsid's unified local dev Host
(single-worker and multi-worker harness legs, historically labeled
`single-worker` / `static-pool`) and Linux managed mode. Native Windows/macOS qualification uses its actual supported
profile, not an assumption that managed mode exists there. Node ws and Python
websockets are independent clients/servers, not aliases for the same Node
implementation. TLS fixtures use the declared CA; verification is not disabled.

Required reports pin binaries, fixture/runner/client sources, exact case
inventories and natural exits. Empty/duplicate/filtered selection, missing
backends, zero assertions, malformed reports and unlisted differences fail the
gate. Portable metadata/control tests are not live reference evidence. Old
checkpoint test counts are retained in the historical snapshot, not displayed
as today's registration or acceptance count.

## Pair, Transfer and Acceptance

A pair exposes indexed endpoints and an iterator. The inbound idiom is:

```js
export default {
  fetch(request) {
    const [client, server] = Object.values(new WebSocketPair());
    server.accept();
    return new Response(null, { status: 101, webSocket: client });
  },
};
```

This is a minimal bundle, not a complete Host launch; supply an actual Upgrade
request using the [quick-start tools/configuration](../../guides/run-application.md),
the practical [WebSocket guide](../../guides/use-websockets.md), or the runnable
8-route [WebSocket showcase](../../../examples/websocket-showcase/README.md) (which
exercises text/binary frames, subprotocols, `allowHalfOpen`, delayed `accept()`,
`blob` vs `arraybuffer`, outbound `ws://` egress gating, and gzip Upgrade
fallback). Acceptance
and response coupling apply to different endpoints. Repeated ordinary accept
returns; accepting a coupled endpoint is an error. The option is
`allowHalfOpen`, not a hibernation-only extension.

A pair/Response transferred by an earlier HTTP request cannot be reused by a
later request. Fresh per-request pairs remain successful controls. A previously
accepted endpoint can reach a valid 101 and then abort the transport on both
engines; that is a commit failure, not successful endpoint coupling.

Response construction separates endpoint branding from transfer. Non-101 with
an endpoint throws RangeError. Fixed zero-length bodies become null; even an
already-empty ReadableStream is rejected for 101. Actual bytes determine body
emptiness, not a shadowed length/conversion property. Empty body adds no implicit
Content-Type; an explicit header is preserved. Upgraded Response cloning is
rejected.

101 can be visible before delayed local accept. Early DATA/ordinary Close stays
buffered until accept, and clean Close preserves preceding DATA. Transport
failure interrupts without delivering into an unaccepted endpoint. Capsid's
provisional coupling is bounded by the earlier of the request deadline and ten
seconds. Never-accept expiry and ACK/quota cleanup are explicit resource policy,
not an inferred reference parity claim.

## Events, Binary Values and Conversion

Capsid's default WebSocket behavior follows RFC 6455 and the WHATWG WebSockets
Standard (see [Web API corrections](../../design/runtime/web-api-standards.md)).
Where the locked `workerd` v1.20261010.1 reference diverges from the standard,
the recorded reference behavior and migration impact are noted alongside the
standard behavior below.

The event map is `open`/`message`/`close`/`error` (with standard IDL
`onopen`/`onmessage`/`onerror`/`onclose` event-handler attributes), not
`messageerror`. The worker profile defaults `binaryType` to `blob` under this
date; a Node client's default is a separate property. Invalid assignment retains
the current value. Echo fixtures select `arraybuffer` explicitly for byte
comparisons.

`send()` copies accepted `ArrayBuffer`/view bytes before queueing and sends
`Blob` arguments as binary frames (opcode 2) in strict FIFO order relative to
adjacent messages (including nested and empty `Blob`s), matching the WHATWG
WebSockets Standard; the locked `workerd` v1.20261010.1 default instead
stringified `Blob` to `[object Blob]`. Calling `send()` while `readyState ===
CONNECTING` throws `DOMException("InvalidStateError")`; calling `send()` while
`CLOSING` or `CLOSED` silently increments `bufferedAmount` by the UTF-8 or
binary byte length without throwing. `bufferedAmount` is a live unsigned byte
counter that decreases as frames drain across the transport. Typed-array slice
offsets, source mutation, conversion count/order, Symbols and argument getter
failures have independent observations.

Both outgoing text frames and close reasons use Web IDL `USVString` conversion:
unmatched UTF-16 surrogates (for example `\uD800` or `\uDC00`) are replaced with
`U+FFFD` (`ef bf bd` on the wire) rather than emitting invalid WTF-8 (`ed a0 80`,
which locked `workerd` emitted and which causes strict RFC 6455 clients to
disconnect). Valid multi-byte UTF-8 characters split across fragmented frames
(including interleaved Ping/Pong control frames) are accepted incrementally;
incoming text frames containing invalid UTF-8 fail the connection with Close
code `1007` without delivering malformed text to application `message` handlers.
Close-reason UTF-8 has an independent `1007` gate.

Public `EventTarget`/listener/handler attributes follow the DOM/HTML standards
(see [web conformance](../web-conformance.md)). Ownership and illegal-invocation
errors use Capsid-specific English diagnostics rather than third-party platform
URLs or API names.

## Close and Lifetime

Script-initiated client `close(code, reason)` enforces the WHATWG WebSockets
Standard code set: `code` must be `1000` or in `3000..4999` (after Web IDL
`unsigned short` conversion), otherwise it throws
`DOMException("InvalidAccessError")`. Protocol-level reciprocal Close handling
continues to echo valid peer codes such as `1001` ("going away"). The locked
`workerd` v1.20261010.1 default previously accepted legacy codes `1000–4999`
except `1004`/`1005`/`1006`/`1015`. Close reason is bounded to 123 UTF-8 bytes.
Empty Close and transport failure are distinct; `close()` while `CONNECTING`
cancels the pending operation.

Remote EOF without Close reports code 1006, wasClean=false and
`WebSocket disconnected without sending Close frame.`. The callback observes
OPEN; the next microtask/timer observes CLOSING. Operations on disposed
transports still perform required argument and origin checks. Clean Close,
establishment failure, protocol error and resource denial remain distinct.

Ordinary local Close ends the sending direction without discarding legal
opposite-direction assembly/delivery. A final allowed message from an
allowHalfOpen callback precedes reciprocal Close. CANCEL/transport terminal
barriers instead stop producers and suppress invalid late delivery. The Host
must drain actual accepted writes and stop the socket before ACK; an internal
phase notification is not an ACK/queue-publication proof.

An unfinished outbound constructor follows its HTTP owner through the response
body's end. Held success/rejection/stall controls retain the JS objects, prove
actual peer closure and require no later callbacks; GC is not a cancellation
substitute. Returning a Response object alone does not end a streamed body's
owner. Once its open event begins, an established socket can continue after the
HTTP body. Under `capsid/app-v3` (`CAP_MODULE_WORKER`), outbound WebSocket dials
opened inside a published `ctx.waitUntil()` tail (`kOwnerTailTask = 5`) follow
the root invocation's `request.tailTimeout` deadline, and inbound `101` upgrades
split the WebSocket connection token from the root HTTP/`waitUntil` tail token so
closing one does not prematurely abort the other. A different request cannot reuse
that native I/O origin, even when the object remains reachable or closed.

Retained local incoming owners after transport EOF use the optional v4 lifetime
extension. Physical network reservations and local async liveness are separate,
bounded counts; managed generation drain deadlines still apply. Read the
[wire/ACK contract](fetchrpc-v4.md), [embedding guide](../embedding-api.md) and
[native stream lifetime](../runtime-behavior.md#stream-observation).

## Outbound ws/wss

The global constructor uses Host-mediated DNS, address/egress checking,
TCP/TLS/SNI, Upgrade handshake and result barriers. Local fixture grants and
trusted CAs are explicit. Tests include invalid URL/protocols, pending cancel,
out-of-order results, coalesced handshake/data, large/fragmented messages,
invalid Accept, HTTP non-101/redirect, unknown CA and wrong hostname.

Before connection the URL retains its input and protocol/extensions are empty;
when none is selected the locked success observation uses null. Establishment
failure reports the case-specific Error/TypeError then terminal 1006 while
closed. Error objects and diagnostics are checked rather than being silently
replaced with a common string.

The reference accepts a server-selected protocol absent from the offered list;
Capsid rejects that under RFC 6455 section 4.1. This is an explicit product
security difference, not a missing comparison. Pending/result and channel/queue
budgets are finite. A constructor that cannot synchronously admit OPEN throws
rather than retaining an unannounced actor.

For `fetch()` WebSocket upgrades (`Upgrade: websocket`), Capsid ignores any
caller-supplied `Host` header (always sending the egress-authorized target
authority) and retains IP-literal TLS SNI to match the locked `workerd`
boundary and transition comparison contracts, while plain `new WebSocket()`
omits TLS SNI for IP literals per RFC 6066 section 3.

## Transport Scope and Limits

- Host-owned framing, masking, fragmentation and Ping/Pong are independent of
  JavaScript event semantics. Pings never become FetchRPC frames.
- Pong coalescing is legal. Ordered actual Ping payloads and interleaved data
  remain checked; a bounded observation ending its socket does not prove a
  watchdog killed a process.
- Capsid rejects invalid received Close codes with 1002 instead of reproducing
  the reference's selected invalid-code echo. Malformed Close-reason UTF-8 is
  checked separately.
- Default message and pending-send budgets are finite: Config v2 defaults to a
  1 MiB max message size with a 4 MiB worker-wide `send_budget_bytes` and
  2 MiB `per_channel_queue_bytes` (raw C ABI `ChannelLimits` defaults are
  1 MiB max message, 16 MiB worker-wide, and 4 MiB per-channel). A synchronous 8 MiB
  burst is resource-policy denial, not an unbounded retry queue. The reference
  default message limit is different.
- Compression, hibernation, raw listeners and cross-worker broadcast are not
  promised. Two-worker fanout probes prove room/instance isolation and native
  request ownership; they do not create a broadcast service.
- A precisely captured reference-only `Network connection lost.` ErrorEvent
  before a matching clean Close has its own exact allowance/count. Additional
  or altered errors, native errors or arbitrary ordering do not inherit it.

All stated differences remain visible with their source/date/flag scope. The
same code can be compatible with the selected reference and non-conformant to
a separate Web standard requirement.

## Standards, Qualification and Remaining Scope

In `v0.4.2`, Capsid's default runtime aligns WebSocket text/binary framing,
`Blob` send, strict UTF-8 validation (`1007` close), outbound client close codes
and `bufferedAmount`, `Headers`, `Request`/`Response` Web IDL conversion,
`MessagePort`, `EventTarget`, and `PromiseRejectionEvent` with the applicable
standards; all five standard WPT files that failed under the historical
`v0.3.x`–`v0.4.1` workerd-default profile now pass (see [conformance](../web-conformance.md)
and [Web API standards](../../design/runtime/web-api-standards.md)). The frozen
[v2 workerd/WPT profile](../../../tests/wpt/workerd-default-profile-v2.json)
remains untouched as historical `v0.4.1` differential evidence; the older v1
classification is not the current release policy.

The declared CI, native, sanitizer, fuzz, soak, and package gates verify these
contracts on their respective platforms; see
[current status](../release-status.md), the [v0.3.2 verification record](../../history/v0.3.2/README.md),
and the earlier [v0.3.0 qualification](../../history/v0.3.0/release-qualification.md). This does not certify every
possible lifecycle/proxy graph, resolve missing historical schedules, grant
native macOS/Windows production isolation or turn a reference observation into
a universal specification. No new runtime/reference execution is claimed merely
because this document was refreshed. Current commands are in the
[testing guide](../../guides/run-tests.md).

## Historical source

Read the dated checkpoints and their recorded measurements in the
[English journal](../../history/archives/2026-11-17/workerd-websocket-semantics.md.txt). They are not current release instructions.

