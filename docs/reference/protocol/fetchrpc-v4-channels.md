# FetchRPC v4 Duplex Channels (A2)

A duplex channel carries data after a successful upgrade or outbound dial.
Use the [FetchRPC v4 contract](fetchrpc-v4.md) for HELLO and framing.
For JavaScript behavior, see [WebSocket semantics](websocket-semantics.md).

## 3. Duplex channels (requires `CAP_DUPLEX_CHANNEL`)

### 3.1 Identity and lifecycle

- `channel_id` is a **u32 assigned by the host** (the worker never
  mints ids) from a monotonic counter starting at 1 within one IPC
  connection, in announcement order; 0 is never a channel, ids are not reused, and the
  `request_id` namespace is independent. When the u32 space
  exhausts, new channels are refused and the supervisor replaces the
  worker in an orderly shutdown.
- The worker requests outbound channels with `kChannelOpen`
  (`channel_id = 0`, nonzero `dial_id`, target URL, and candidate
  subprotocols). Dial ids are an independent, monotonic u64 sequence;
  they cannot be reused within the IPC connection, including after rejection
  or cancellation. The host assigns the id when announcing the result and answers `kChannelAccept`
  (with the selected subprotocol) or `kChannelReject` (with a reason
  code and a bounded diagnostic). Inbound upgrades never send OPEN:
  the RequestHead upgrade tail (§2) is the open.
- Ownership (exactly one per channel, fixed at open): `handshake`
  (pending upgrade, pre-101), `duplex-connection` (post-101 inbound),
  `request`, `response-stream`, `standalone` (outbound dial), `tail`
  (outbound dial owned by a `ctx.waitUntil()` tail; requires
  `CAP_MODULE_WORKER`, refused with reason `0` otherwise). The owner kind is
  carried in OPEN and drives cleanup (§3.4).

### 3.2 Frame table (types are stable; payloads below are A2, v4.1)

| type | name | direction | payload (A2) |
| --- | --- | --- | --- |
| 19 | `kChannelOpen` | worker→host only | `u32 channel_id(=0), u64 dial_id(!=0), u8 owner_kind, u8 channel_kind, u16 reserved(=0), u64 owner_request_id, u64 max_message_bytes, u32 url_size, url bytes, u16 protocol_count, [u16 size + bytes]*` |
| 20 | `kChannelAccept` | host→worker only | `u64 dial_id, u32 channel_id(!=0), u64 accepted_max_message_bytes, u16 selected_size, bytes` |
| 21 | `kChannelReject` | host→worker only | `u64 dial_id, u32 channel_id, u32 reason_code, u16 diagnostic_size, bytes` |
| 22 | `kChannelData` | both | `u32 channel_id`, then message fragment bytes (≤ 65532 per frame; flags = start/end/text) |
| 23 | `kChannelCredit` | both | `u32 channel_id, u64 credit` |
| 24 | `kChannelHalfClose` | both (requires `CAP_HALF_CLOSE`) | `u32 channel_id` |
| 25 | `kChannelClose` | both | `u32 channel_id, u8 close_kind, u8 flags, u16 code, u16 reason_size, reason bytes (≤ 123)` |
| 26 | `kChannelCancel` | both | `u32 channel_id(!=0), u32 terminal_reason` |
| 27 | `kChannelAck` | both (requires CONFIRM) | result/terminal acknowledgement (§3.5.1) |
| 28 | `kConnectionLifetime` | worker→host only (requires CONNECTION_LIFETIME) | `u32 channel_id(!=0), u32 retained(0 or 1)` (§3.2b) |

String prefixes: URL `u32`, subprotocol and diagnostic `u16`. Every
channel frame carries `request_id = 0` in the header; ids come from
the payload only. Grammar-level bounds (violation
`invalid channel payload`): truncation, trailing bytes, inconsistent
lengths, `reserved != 0`, `owner_kind`/`channel_kind` outside the
frozen enums, `protocol_count > 64`, any subprotocol or the
selected/diagnostic string `> 256` bytes, `max_message_bytes` outside
`[1024, 64 MiB]`, Data payload `< 4` bytes, and CANCEL
`terminal_reason > 5`.

Frozen enums:

```text
owner_kind: 0 handshake, 1 duplex-connection, 2 request,
            3 response-stream, 4 standalone, 5 tail (requires CAP_MODULE_WORKER; refused otherwise), 6..255 invalid
channel_kind: 0 websocket; 1 fetch-upgrade only with CAP_FETCH_UPGRADE;
              without that capability 1..255 invalid; 2..255 always invalid in OPEN
dial reason (REJECT): 0 unspecified, 1 egress-denied, 2 dns-failure,
            3 connect-refused, 4 tls-failure, 5 handshake-rejected,
            6 protocol-violation, 7 dial-timeout, 8 resource-limits,
            9 cancelled
cancel terminal_reason: 0 local, 1 disconnect, 2 timeout,
            3 shutdown, 4 resource-limits, 5 protocol-violation
```

OPEN direction rules (violation `channel open direction`): OPEN
arriving at the host must have `channel_id = 0` and `dial_id != 0`;
OPEN arriving at the worker, ACCEPT/REJECT arriving at the host, OPEN
with nonzero `channel_id` or zero `dial_id` are all rejected. A REJECT
for a dial that has not been assigned an id keeps `channel_id = 0`.

Types 15–18 stay allocated to `kAudit`, `kMemoryMetricsRequest`,
`kMemoryMetricsResponse`, and `kLoadBinding`. The Upgrade flags ride the existing head frames:
`kFlagRequestUpgrade` = bit 5 (value 32) on `kRequestHead`,
`kFlagResponseUpgrade` = bit 5 (value 32) on `kResponseHead`. Flag
namespaces are per frame type. Data flags: `kFlagStart` (1),
`kFlagEnd` (2), `kFlagChanText` (4) on `kChannelData` only.

### 3.2a Optional FETCH_UPGRADE metadata (2026-10-20)

This extension is implemented across the codec, registry, additive C ABI, and
first-party JS/Worker/Host bridge. First-party peers negotiate bit 6 (`CAP_FETCH_UPGRADE`)
and verify ordinary `101` WebSocket upgrades, non-`101` HTTP fallback responses
(including streaming gzip decoding), redirects, cancellation, and shared-I/O-origin
lifetime isolation (including deferred incoming local outgoing close after transport
loss). Arbitrary cross-worker or direct response-proxy pass-through remains outside
this wire contract's scope.

With negotiated `CAP_FETCH_UPGRADE`, OPEN kind 1 appends to the unchanged
A2 prefix and empty subprotocol list:

```text
u16 metadata_version (=1), u8 redirect (0 follow / 1 manual / 2 error),
u8 reserved (=0), http_headers
```

The matching ACCEPT keeps an empty selected_protocol, then appends:

```text
u16 metadata_version (=1), u16 status (101 or 200..599),
u8 redirected (0/1), u8 reserved (=0),
u16 status_text_size, status_text bytes (<=1024),
u16 final_url_size, final_url bytes (nonempty, <=2048), http_headers

http_headers = u16 count (<=128),
               [u16 name_size, name bytes, u16 value_size, value bytes]*
```

The entire header encoding, including its count and length prefixes, is
bounded to 48 KiB. Names are nonempty ASCII HTTP tokens; values are counted
ByteString octets (no NUL/CR/LF or other field controls except HTAB).
Order and duplicates are retained, including separate Set-Cookie fields.
The complete payload still fits the 64 KiB frame bound. Truncation,
trailing bytes, bad versions, reserved fields or bounds are
`invalid channel payload`.

Metadata is required exactly for the matching kind-1 OPEN and forbidden
on ordinary constructor dials. Old codec callers default to no new
capability and preserve exact old bytes. Status 101 resolves to ordinary
WebSocket transport while retaining its fetch authority. Other statuses
resolve to registry-only kind 2 (HTTP body); kind 2 is never legal in OPEN.
Body DATA is binary Host-to-Worker only; credit is Worker-to-Host only.
204/205/304 admit no DATA. Successful body EOF is Host CLOSE_FINAL without
WebSocket code/reason and cannot truncate an open DATA message; its
transport ACK and cancellation barriers remain mandatory.

`workerlet_worker_dial_accept_http()` takes a separately sized/versioned
descriptor, synchronously copies counted inputs, and transactionally
preserves pending state on queue refusal. The old typed DIAL view
rejects a new kind rather than silently discarding HTTP fields. The first-party
Host performs capability-aware typed propagation through the versioned
HTTP descriptor across public `fetch()`/`101`/non-`101`/stream/abort/redirect
paths and shared-I/O-origin lifetime gates. Incoming transport
EOF retains its locally open outgoing owner; local close drains queued
jobs before cancelling the final origin's native resources, with finite
admission and explicit shutdown controls.

### 3.2b Optional CONNECTION_LIFETIME (2026-10-20)

With negotiated bit 7, type 28 has exactly eight little-endian payload bytes,
zero flags and zero header request id. State 1 retains an already committed
incoming duplex owner after Host DISCONNECT and before its terminal ACK.
Pending upgrades, outbound dials, other terminal reasons, duplicate retains,
unknown ids and malformed states are rejected without changing the set.
The retained set is separate from physical channels and bounded by
`2 * max_channels`. Network ACK still releases physical capacity.

State 0 releases an existing retained id, including after its wire channel
was erased. Unknown or duplicate releases are rejected. Worker emits retain
before cancellation ACK when the incoming local outgoing direction remains
open; local close and the queued-job checkpoint finish the owner and emit
release. Worker teardown clears the set. This feature adds no network data,
credit or WebSocket close frame and does not change their existing formats.

ABI v8 exposes `WORKERLET_EVENT_CONNECTION_LIFETIME = 19` without changing any
existing structure layout. Its payload is the validated eight-byte control,
and `credit` is the range-checked total retained-owner count. The Host consumes
it as generation liveness and publishes physical plus retained ownership as
one atomic value; existing physical-channel metrics keep their meanings.
The original generation drain deadline still overrides retention.

Old embedders omitting bit 7 receive no type-28 frame or event 19. Legacy
Hello masks 0/31/63 preserve READY masks 0/27/59; new masks
123/155/251/255 produce 123/155/251/251. Matching first-party builds request
251 (`workerlet/app-v2`) or 763 (`workerlet/app-v3`, adding `CAP_MODULE_WORKER`). Older workers can reject this new capability; no automatic downgrade
or compatibility with an old worker advertising unknown bits is implied.

### 3.3 Credits and buffering

- Each direction maintains an independent u64 byte credit over
  **message bytes** (Data payload minus the 4-byte id prefix). Data may
  be sent only when credit ≥ fragment bytes; sending without credit is
  a protocol violation (`channel credit underflow`).
- Initial credit (both directions): 64 KiB (65536). Credit is
  replenished by `kChannelCredit` (additive; a replenish that would
  overflow u64 is `channel credit overflow`). Replenish arrives when
  the receiver has accepted a fragment into reserved reassembly space
  or completed the network write — not merely on receipt.
- With initial 65536 plus an additional 65536 grant, sending 65537
  message bytes is legal when no more than 65535 of that total credit was
  already consumed: credit arithmetic is over the running
  balance, not the initial window.
- Per-channel receive buffering is capped at 4 MiB (`kMaxBufferedBytes`); a sender pushing a peer over the cap is
  throttled by credit exhaustion, never by silent drop.
- Effective message cap per channel: `min(OPEN.max_message_bytes,
  ACCEPT.accepted_max_message_bytes)` (dial) or `min(request tail,
  response tail)` (upgrade), further bounded by the Hello A2
  `max_message_bytes`. A complete message larger than the cap is a
  protocol violation (`message size exceeded`). Frames carry at most
  65532 message bytes; larger messages MUST be fragmented.

### 3.4 Ownership cleanup matrix

| event | request-bound | response-stream-bound | tail-bound | standalone |
| --- | --- | --- | --- | --- |
| client disconnect | host sends `kChannelClose(1006-substitute code 1001)` then frees | same | survives until tail ends | host sends Close, frees |
| request timeout | host sends `kChannelClose(1001)`, frees | same | per tail deadline | unaffected |
| worker shutdown (clean) | worker sends Close for every open channel before `kShutdown` | same | same | same |
| worker replacement | host closes channels with code 1001, does not deliver to the old worker | same | same | same |
| peer Close received | deliver Close event, channel freed after both directions quiesce | same | same | same |

Half-close (`kChannelHalfClose`) ends one direction; the channel frees
when both directions are closed or half-closed in baseline A2. With CONFIRM,
HalfClose stops DATA only: CREDIT may still follow it, and the entry remains
until both full Close markers or a terminal ACK. For WebSockets,
half-close maps to "stop sending" (the public JS WebSocket API does not expose
it; it exists on the wire for transport correctness).

### 3.5 Sequencing rules

- `kChannelData`/`Credit`/`HalfClose`/`Close`/`Cancel` referencing an
  unknown or already-freed id: protocol violation
  (`unknown channel`). Internal tombstones may absorb provable late
  completions of already-finished async work; they never excuse a wire
  frame that references a dead id.
- State machine per channel (worker-side dials mirrored):
  `dialing → (open | rejected)` for outbound dials;
  `pending → open` on the 101 ResponseHead for upgrades (a non-101
  response releases the pending reservation);
  `open → closing → closed` on Close/CANCEL. In `open`, each direction
  is independently `open` or `half-closed`.
- Frame order per channel is strict: (reservation/accept) → Data* →
  (HalfClose) → Close. Violations (`channel sequence`): Data on a
  pending (uncommitted) upgrade id or provisional v4.2 ACCEPT; a second Open for a live dial;
  Data after the **sender's** Close or HalfClose; a second
  same-direction HalfClose; a second same-direction Close.
- Fragmentation: a first Data fragment without `kFlagStart`, a
  `kFlagStart` while a message is open (nested start), a non-final
  fragment after `kFlagEnd`, a message whose fragments disagree on
  `kFlagChanText` (message type), or an end-flagless final fragment
  sequence that never closes: violation (`fragmentation`).
  `start → continuation → end` is the legal multi-fragment shape; a
  single frame with start|end set is a legal single-fragment message.
- Simultaneous close is legal: each side sends its own Close; the
  first Close received moves the channel to closing, and the peer's
  Close completes it. Duplicate Close from the **same** side is
  `channel sequence`.
- CREDIT is additive by definition (duplicates are simply two grants);
  no other frame is idempotent on the wire.

### 3.5.1 Confirmation amendment (v4.2, 2026-10-13)

`CAP_CHANNEL_CONFIRM` (bit 4) requires DUPLEX + A2 and is effective only if
both endpoints advertise it. Without it, ACK and pending-dial CANCEL fail
`channel frame without capability`. Production WebSocket adapters must require
this bit; baseline A2 alone lacks safe cancellation of an unassigned dial.
When the host offers CONFIRM, the production worker advertises DUPLEX, UPGRADE, A2 and CONFIRM (27), adding CLOSE_FINAL, FETCH_UPGRADE and CONNECTION_LIFETIME only when offered by the host and valid under their dependency closures (first-party channel mask 251, or 763 with `CAP_MODULE_WORKER`). Without CONFIRM it advertises zero channel feature bits (non-channel capabilities such as `CAP_MODULE_WORKER` are negotiated independently). HALF_CLOSE is not advertised.

`kChannelAck = 27`, zero flags and zero header request id, has exactly:

```text
u32 channel_id
u64 dial_id
u32 kind: 0 dial-result, 1 cancel, 2 transport-close
```

| kind | identity | direction and meaning |
| --- | --- | --- |
| 0 | nonzero dial id; assigned channel id for ACCEPT, zero for REJECT | worker→host: result consumed; ACCEPT becomes Open |
| 1 | assigned channel id / dial id zero, OR channel id zero / pending dial id | opposite side to the CANCEL sender; its producer has stopped |
| 2 | assigned channel id / dial id zero | opposite side to a transport Close; its producer has stopped |

Unknown kinds, ambiguous/empty identities, trailing bytes and malformed lengths
are `invalid channel payload`. Wrong result/pending-cancel ACK direction is
`channel open direction`. An unsolicited, duplicate or mismatched ACK is
`channel sequence` while the correlation exists, `unknown channel` after it is
reclaimed. Confirmations are never silently idempotent.

**Result barrier.** OPEN keeps a bounded dial record. ACCEPT assigns a fresh
host id but stays `AwaitingAck`; neither direction emits DATA/CREDIT/HalfClose
or assigned CANCEL until worker ACK kind 0 is queued. Host must receive that
ACK before producing DATA. REJECT retains only a result correlation until the
same ACK (channel id zero). Host cannot start an assigned terminal operation on
a provisional ACCEPT; it retains a transport failure and terminates after the
result barrier, or aborts IPC when the confirmation deadline expires.

**Pending cancellation.** Only the worker may cancel a locally unresolved
OPEN. Its CANCEL is the versioned 16-byte form:

```text
u32 channel_id = 0
u32 terminal_reason                 // unchanged enum 0..5
u64 dial_id != 0
```

The worker stops its dial producer and retains the correlation. Host receiving
it cancels resolver/connect/TLS/handshake IO and queues ACK kind 1 with channel
id zero and that dial id. After observing CANCEL, host must emit no further
ACCEPT/REJECT. A result already queued on the host stream may cross CANCEL;
the cancelled worker validates it, suppresses JS delivery and does **not**
send result ACK. An accepted result creates only provisional drain state,
never a revived JS connection. No DATA can precede result ACK, so provisional
connections have no unbounded network-to-worker queue. Host cancellation ACK
is ordered after every previously queued result. Both sides erase provisional
channel/result state at that marker. A processed result must use its ordinary
result ACK and, if accepted, subsequent assigned-channel cancellation instead.

**Assigned cancellation / transport failure.** The existing assigned CANCEL
remains exactly 8 bytes. CANCEL or transport Close ends its sender's producer,
releases owned queues and enters Cancelling. The opposite stream may contain
legal DATA/CREDIT/Close already queued before it learned about the terminal
marker. Validate that stream's fragmentation, credit and cap; drain its bytes
without payload allocation or JS callbacks. The receiver stops its producer
and queues the corresponding ACK after its earlier writes. The initiator
retires state when it consumes that ACK. Simultaneous terminal operations need
both ACKs; sending an ACK alone cannot erase one's own outstanding terminal
request. No new DATA/CREDIT/HalfClose/Close may be produced after observing a
CANCEL; the ACK defines the end of the peer's stream.

**Ordinary Close / HalfClose.** Close ends the sender's DATA and CREDIT stream,
not the opposite stream. A first Close must preserve opposite-direction
fragment validation state until that sender ends or confirms its stream.
Queued DATA crossing Close is valid and remains deliverable until the peer's
Close ends that receive direction; DATA
following the same sender's Close is invalid. After sending full Close, the
only further channel frame permitted is an ACK for a crossed peer terminal
operation. In CONFIRM mode both half-closed directions still keep the control
stream; mixed Close/HalfClose is not terminal until the second full Close or
confirmed CANCEL/transport failure.

**Atomic final Close (2026-10-18).** `CAP_CHANNEL_CLOSE_FINAL` (bit 5)
requires CONFIRM and is used only when both peers negotiate it. Close kind
`3` carries the same sendable code/reason (or absent code) as ordinary Close,
but also enters Cancelling and requires a transport-close ACK (kind 2).
The network adapter writes previously accepted messages and this Close in
order, stops the actual socket without waiting for a peer Close reply, then
acknowledges termination. Write failure and existing write/close deadlines
also tear down the socket before that ACK. Synthetic codes 1006/1015 remain
invalid for kind 3 and must never be written to the WebSocket wire.

This is one first Close marker, not a second Close following an ordinary
Close. Duplicate Close and DATA after the sender's Close remain invalid.
An ordinary peer Close crossing this final marker cannot reclaim the channel
until its terminal barrier is confirmed. Baseline A2 and CONFIRM peers that
did not negotiate bit 5 reject kind 3 with `channel frame without capability`.
The payload layout and existing kinds 0/1/2 retain their previous meaning.

2026-10-13 lifecycle correction (v4.2.1, no byte-layout change): local ordinary
Close must preserve owned opposite-direction assembly and message delivery.
The pinned workerd `lifecycle.mjs` probe verifies reception after local Close
and the final message from an `allowHalfOpen` close callback (7 assertions).
Suppression applies to CANCEL/transport terminal barriers, not ordinary Close.

**Bounds and deadlines.** The pending/result map is bounded by max-channels, separately from the
admitted-channel bound of the same size; rejected results reserve no live connection.
No per-completed-id tombstone is retained. OPEN uses the dial timeout; a result,
CANCEL, transport Close or incomplete full Close uses the close timeout. The
endpoint advances a monotonic clock. Missing confirmations expire the entire
IPC stream, release queues/correlations and forbid subsequent application:
`channel confirmation timeout`. This explicit failure prevents dropping a
record and later treating a legitimate queued ACK as an unrelated frame.
Adapters must drive the clock and prioritize bounded terminal writes. A
WOULD_BLOCK response spends neither credit nor confirmation state.

`tests/test_channel_races.cc` has separate host/worker registries and two FIFO
queues, independently scheduled reads: CANCEL before result, ACCEPT/REJECT
crossing CANCEL, result-before-DATA, queued fragmented DATA crossing Close,
assigned CANCEL and transport Close, simultaneous CANCEL, Close/CANCEL,
HalfClose/CREDIT, duplicate/unknown/mismatched identities and deadline cleanup.
The raw-peer C ABI test repeats pending/crossed cancellation over real IPC,
checks retry after a full writer and verifies a later dial on the same stream.

### 3.6 Close kinds and codes (v4.1)

`kChannelClose` payload freezes:

```text
u8 close_kind: 0 initiated (this side started the Close handshake)
               1 observed  (a peer Close frame was received)
               2 transport (the transport died without a Close)
               3 final     (write Close then end transport; requires bit 5)
u8 flags:     bit 0 (1) code-present; bits 1..7 must be zero
u16 code:     meaningful only when code-present, else must be 0
u16 reason_size + bytes (≤ 123, UTF-8 per the dossier)
```

Code matrix (violation `invalid close code`):

| close_kind | code when present |
| --- | --- |
| 0 initiated | 1000–4999 except 1004, 1005, 1006, 1015 (the sendable set) |
| 1 observed  | 1000–4999 except 1004, 1005, 1006, 1015 (what a lawful peer may put on the wire) |
| 2 transport | 1006 or 1015 only (synthesized observations) |
| 3 final | the sendable set, as for initiated Close; requires negotiated bit 5 |

Codes 1005/1006/1015 are receive-side observations and must never be
sent as network Close frames; on the IPC plane 1006 appears only with
`close_kind = 2`. A code-present flag with `code = 0`, or any
code outside the matrix, is `invalid close code`.

The network adapters use sendable Close payloads for WebSocket Close frames;
kind 2 is an IPC transport observation and emits no network Close frame.
Kind 3 also ends the actual transport after accepted frames drain and
requires the terminal ACK described above. Code and reason limits follow
[WebSocket semantics](websocket-semantics.md).

### 3.7 Error strings

| string | scope | trigger |
| --- | --- | --- |
| `unsupported protocol version` | connection | version mismatch (§1.3) |
| `invalid hello capabilities` | connection | unknown/reserved bits, closure violation (Hello or READY tail) |
| `invalid hello extension` | connection | A2 limits extension malformed or out of bounds (§1.2.1) |
| `invalid module worker hello extension` / `... size` / `... header` | connection | Module Worker Hello extension missing, truncated, or header out of bounds (§1.2.2) |
| `invalid module worker binding env entry` / `duplicate or unsorted module worker binding id` / `duplicate module worker binding env name` / `trailing bytes in module worker hello extension` / `trailing HELLO payload` / `module worker binding env alias references unknown binding` | connection | Module Worker Binding `envName` alias grammar, ordering, uniqueness, or declared-Binding mismatch (§1.2.2) |
| `invalid inspector config frame sequence` | connection | `kInspectorConfig` (`29`) sent out of startup order or duplicated (§4a) |
| `invalid tail lifecycle payload size` / `... header` / `... counts` / `invalid tail entered payload` | frame | `kTailLifecycle` (`32`) payload length, reserved bytes, or count invariants violated (§4b) |
| `invalid channel payload` | frame | payload grammar: truncation, trailing bytes, lengths, enums, reserved, bounds |
| `channel open direction` | frame | OPEN/ACCEPT/REJECT direction or id misuse |
| `channel credit underflow` | channel | Data without sufficient credit |
| `channel credit overflow` | channel | replenish exceeding u64 |
| `message size exceeded` | channel | complete message over the negotiated cap |
| `unknown channel` | channel | id not live (never existed, freed, rejected, cancelled) |
| `channel sequence` | channel | order violations (§3.5) |
| `fragmentation` | channel | message assembly violations (§3.5) |
| `invalid close code` | frame | close kind/code matrix violation |
| `invalid upgrade response` | request | upgrade answer shape violations (§2) |
| `channel frame without capability` | frame | frame type legal but feature not negotiated |
| `channel confirmation timeout` | connection | a bounded dial/result/terminal confirmation did not arrive |

Channel-scoped errors tear down the offending channel; frame-scoped
grammar errors and connection-scoped negotiation errors tear down the
connection. Errors surface to embedders through REJECT, CANCEL, or the
existing kError channel with explicit scope — never silently.
