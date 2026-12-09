# FetchRPC v4 contract

> The Capsid Host and Worker (`0.5.0` on `dev/v0.5.0` and published `v0.4.x` through `v0.4.3`) use FetchRPC v4 for all requests. Channel, Module Worker, and developer inspector operations require matching capability bits in HELLO and READY. For duplex channel framing and A2 semantics (§3), see [FetchRPC v4 Duplex Channels (A2)](fetchrpc-v4-channels.md).

Source authority: [protocol definitions](../../../src/protocol.h),
[channel registry](../../../src/channel_registry.h), [public ABI](../../../include/capsid/runtime.h)
and [embedding guide](../embedding-api.md). Release and measured-source identities
are in [current status](../release-status.md). Golden payload bounds and original
assertions are not changed by this documentation refresh.

## 1. Framing and negotiation

### 1.1 Frame layout

```text
offset  size  field
0       4     magic bytes 57 52 54 43         (0x43545257, LE)
4       2     version (u16)                  v4 frames: 4
6       2     type   (u16)
8       4     flags  (u32)
12      8     request_id (u64)
20      4     payload_size (u32)             <= 64 KiB
24      …     payload
```

### 1.2 Hello v4 (amended after the payload audit)

The Host sends its startup configuration and a mandatory eight-byte capability tail in `kHello`. A HELLO with no variable data is 116 bytes before the frame header.

```text
[ startup config, variable length, >= 108-byte fixed prefix ]
-8      4     capabilities (u32 LE bitset, tail)
-4      4     reserved (u32, must be 0)
```

The worker answers its capabilities on `kReady`: in v4 the READY
payload appends `u32 worker_capabilities, u32 reserved(0)` after the
existing compatibility-id + sandbox-proof bytes. **Effective
capabilities are the conjunction** of both sides' bitsets; a side that
did not announce a feature must not emit its frames. Validation reads
the tail (last 8 bytes).

Capability bits (bit index → meaning):

| bit | name | effect |
| --- | --- | --- |
| 0 | `CAP_DUPLEX_CHANNEL` | channel frames (§3) are legal |
| 1 | `CAP_UPGRADE` | Upgrade accept/reject ops (§2) are legal |
| 2 | `CAP_HALF_CLOSE` | `kChannelHalfClose` is legal |
| 3 | `CAP_CHANNEL_LAYOUT_A2` | the A2 payloads (§3.6) are in force |
| 4 | `CAP_CHANNEL_CONFIRM` | v4.2 result/terminal ACK and pending-dial CANCEL (§3.5.1) |
| 5 | `CAP_CHANNEL_CLOSE_FINAL` | atomic final Close and transport barrier; requires CONFIRM (§3.5.1) |
| 6 | `CAP_FETCH_UPGRADE` | optional HTTP upgrade metadata/body channel (§3.2a); implemented in the qualified first-party path; broader proxy/context graphs separately scoped |
| 7 | `CAP_CONNECTION_LIFETIME` | optional incoming local-owner retention after transport DISCONNECT (§3.2b); requires UPGRADE and CONFIRM |
| 8 | `CAP_INSPECTOR` | internal single-worker loopback CDP inspector frames (`29..31`, §4a; `LocalDevHost` `--inspect*` when `CAPSID_ENABLE_DEBUGGER=ON`; never exposed via public C ABI `capsid_protocol_options`) |
| 9 | `CAP_MODULE_WORKER` | Native Module Worker runtime (`capsid/app-v3`; enables Hello Module Worker extension §1.2.2, `kTailLifecycle = 32` §4b, `kOwnerTailTask = 5` channels, and `env_entries` without `capsid:env`) |
| 10..31 | reserved | **must be zero**; a nonzero reserved bit or an unknown capability bit is a fatal protocol error |

**Dependency closure (v4.1):** `CAP_DUPLEX_CHANNEL`, `CAP_UPGRADE`,
and `CAP_HALF_CLOSE` each require `CAP_CHANNEL_LAYOUT_A2`.
`CAP_UPGRADE`, `CAP_HALF_CLOSE` and `CAP_CHANNEL_CONFIRM` additionally require
`CAP_DUPLEX_CHANNEL` and A2. Announcing `CAP_CHANNEL_LAYOUT_A2` without
`CAP_DUPLEX_CHANNEL` is a capability error. A bitset that violates the
closure is rejected as `invalid hello capabilities` — on both the
Hello and the READY tail.
`CAP_CHANNEL_CLOSE_FINAL` additionally requires `CAP_CHANNEL_CONFIRM`,
and therefore DUPLEX and A2; this closure is checked on both tails.
`CAP_FETCH_UPGRADE` additionally requires UPGRADE, CONFIRM and CLOSE_FINAL,
and therefore DUPLEX and A2 (complete minimal mask 123).
`CAP_CONNECTION_LIFETIME` additionally requires UPGRADE and CONFIRM,
and therefore DUPLEX and A2 (complete minimal mask 155). It does not require
FETCH_UPGRADE or CLOSE_FINAL. Neither `CAP_INSPECTOR` (bit 8) nor
`CAP_MODULE_WORKER` (bit 9) requires channel capabilities. The public C ABI known
mask is `767` (`0x2FF`, bits `0..7` and `9`) and the wire-internal known mask is
`1023` (`0x3FF`, adding internal bit `8`); the first-party effective mask is `251`
for `capsid/app-v2` and `763` (`251 | 512`) for `capsid/app-v3` (plus `+256`
internally when `--inspect*` is active), because the Worker never advertises
HALF_CLOSE in READY (and default Host launches without explicit channel options omit it).

Allocation rule: a feature is usable only when both sides announce it.
Both announcements must satisfy the dependency closure, so their intersection
also satisfies it. A frame for a non-negotiated feature fails with
`channel frame without capability` even when its type is legal.

#### 1.2.1 Hello A2 limits extension (v4.1)

When (and only when) the Hello's capability tail carries
`CAP_CHANNEL_LAYOUT_A2`, a length-delimited extension sits **between**
the startup payload and the capability tail:

```text
[ startup payload, variable ]
u32     extension_size = 48
u16     extension_version = 1
u16     reserved = 0
u32     max_channels             1 ..= 1024
u64     max_message_bytes        1024 ..= 64 MiB (67108864)
u64     reassembly_budget_bytes  1 MiB ..= 256 MiB
u64     send_budget_bytes        1 MiB ..= 256 MiB
u32     close_timeout_ms         100 ..= 600000
u32     dial_timeout_ms          100 ..= 600000
u32     idle_timeout_ms          0 (= disabled) ..= 86400000
u32     per_channel_queue_bytes  64 KiB ..= 4 MiB
u32     capabilities             (tail follows immediately)
u32     reserved = 0
```

All fields LE. Validation, in order: `extension_size` must be exactly
48 and leave only the optional Module Worker extension (§1.2.2, when
`CAP_MODULE_WORKER` is set) plus the 8-byte capability tail after it;
`extension_version` must be 1; `reserved` must be 0; every bound above
must hold; no unexpected trailing bytes may remain. Any failure is
`invalid hello extension`. A Hello that announces A2 without the
extension, or carries the extension without A2, is likewise
`invalid hello extension`. A valid Hello under A2 must also pass the
real startup decoder on its prefix — an all-zeros placeholder is
not a valid startup payload.

#### 1.2.2 Hello Module Worker extension (`v0.5.0`, `CAP_MODULE_WORKER`)

When (and only when) the Hello capability tail carries `CAP_MODULE_WORKER`
(bit 9, requiring `max_queued_bytes >= 4096`), a variable-length
Module Worker extension immediately precedes the 8-byte capability tail
(sitting after the 52-byte A2 extension when both A2 and `CAP_MODULE_WORKER`
are set):

```text
u32     extension_size           14 ..= 8192
u16     extension_version = 1
u16     reserved = 0
u32     tail_timeout_ms          0 (= disabled) ..= 30000
u32     max_active_tails         1 ..= 1024
u16     binding_env_count        0 ..= 64
[       u16 id_len, binding_id, u16 env_len, env_name ] * binding_env_count
u32     capabilities             (8-byte tail follows immediately)
u32     reserved = 0
```

Sparse explicit Binding alias pairs are sorted strictly ascending by
`binding_id` (`[a-z][a-z0-9-]{0,62}`) with unique `env_name` entries
(`[A-Za-z_][A-Za-z0-9_]{0,255}`, forbidding `"__proto__"`). Any size,
bound, sort, duplicate, or presence mismatch fails closed before worker
execution begins.

### 1.3 Version negotiation matrix (deterministic rejection)

Frames must carry wire version 4. Any other version fails with `unsupported protocol version`. A nonzero reserved word or unknown capability bit in HELLO fails with `invalid hello capabilities`.

## 2. Upgrade (requires `CAP_UPGRADE`)

An inbound HTTP request carrying `Upgrade: websocket` (after host
validation, including `Sec-WebSocket-Key`/`-Version` per RFC 6455) is
forwarded to the worker as a normal ordinary `RequestHead` **plus**
the frame flag `kFlagRequestUpgrade` and an A2 upgrade tail appended
to its payload — `u32 channel_id` (pre-assigned by the host at
admission; id authority stays with the host; no worker-minted ids, no
open round trip) and `u64 max_message_bytes`. The worker answers
exactly one of:

- `kResponseHead` with status 101 **and** `kFlagResponseUpgrade`,
  whose payload appends the A2 response tail — `u32 channel_id` (the
  same id) and `u64 accepted_max_message_bytes`; the effective channel
  message cap is `min(request tail, response tail)`. The HTTP response
  headers the host writes are the RFC 6455 accept handshake
  (`Sec-WebSocket-Accept`), produced by the host; the selected
  subprotocol is extracted from the worker's response headers by the
  host, which confirms it is a member of the offered list and exactly
  one.
- a normal non-101 response — reject; the host answers the upgrade
  with that response, the pending id reservation is released, and no
  channel exists. `kResponseEnd` follows as for any normal response.

The tail follows the **complete** legacy head. RequestHead has
`u16 method_size, method, u32 url_size, url, u16 header_count, headers`.
An upgrade ResponseHead has `u16 status, u16 status_text_size, status_text,
u16 header_count, headers`, then the 12-byte tail. Each header is
`u16 name_size, name, u32 value_size, value`. Status is not a u32;
status-text and header-count prefixes must not be omitted. Both heads use
the same nonzero HTTP request id. The response tail must commit the pending
channel belonging to that request. After 101, no ordinary ResponseEnd is sent;
HTTP accounting ends and channel traffic uses header request_id = 0.

The C ABI `upgrade_begin` reserves off-wire. The next `begin_request` or
`begin_bodyless_request` for that HTTP id sends the actual head and tail.
Queue refusal preserves the reservation and all credit for retry. Cancelling
an unannounced reservation performs local cleanup without emitting a frame
for an id the worker has never seen.

The successful 101 ResponseHead is the commit point from pending to
open. A non-101 response to an upgrade-flagged request releases the
reservation; no channel frame for that id may follow (violation
`unknown channel`). `kFlagResponseUpgrade` is mutually exclusive with
`kFlagResponseFixedBody` on the same frame. Any other response to an
upgrade-flagged request (status 101 without `kFlagResponseUpgrade`,
the upgrade flag on a non-ResponseHead, upgrade tails on responses to
non-upgrade requests) is a protocol violation
(`invalid upgrade response`).


## 3. Duplex channels (requires `CAP_DUPLEX_CHANNEL`)

The full duplex channel specification (identity and lifecycle, A2 v4.1 frame table, optional `FETCH_UPGRADE` metadata, optional `CONNECTION_LIFETIME`, credits and buffering, ownership cleanup matrix, sequencing rules, v4.2 confirmation amendment, close kinds/codes, and error table) lives in [FetchRPC v4 Duplex Channels (A2)](fetchrpc-v4-channels.md).

## 4. Ping/pong

Owned entirely by the host transport; no FetchRPC frame exists. The
worker never sees pings (dossier §5).

## 4a. Single-worker loopback CDP inspector frames (`29..31`, requires `CAP_INSPECTOR`)

Negotiated only internally between `LocalDevHost` (`--inspect*`, `workers == 1`)
and `capsid-worker` when compiled with `CAPSID_ENABLE_DEBUGGER=ON` (full wire
table and vectors in [Single-worker CDP debugger](../../design/debugger/single-worker-cdp.md#73-fetchrpc-wire-v4-normative-inspector-frame-specification-and-fixed-test-vectors)):

- **`29` `kInspectorConfig`** (Host→Worker once, `flags = 0`, `request_id = 0`,
  after `kHello` and before `kLoadBinding`/`kLoadBundle`): `u8 app_mode (1=Run,
  2=Brk, 3=Wait), u8 all_bindings (0|1), u16 filter_count (<=64), u16 brk_len
  (<=128), brk_binding_id, [u16 id_len (1..128) + utf8]*`.
- **`30` `kInspectorControl`** (both directions, `flags = 0`, `request_id =
  target_id` or `0`): `u8 op` — Host→Worker `1` (`ClientConnected`), `2`
  (`ClientDisconnected`), `3` (`PauseInterrupt`), `4` (`TerminateInterrupt`),
  `5` (`ShutdownPrepare`); Worker→Host `10` (`TargetRegistered`), `11`
  (`PauseStateChanged`), `12` (`InspectorReady`), `13` (`RequestTargetDisconnect`),
  `14` (`RuntimeConsumptionAck`), `15` (`RequestTerminated`, `u64 request_id != 0`).
- **`31` `kInspectorMessage`** (both directions, `flags` in `kFlagStart | kFlagEnd`,
  `request_id = target_id`): `u32 conn_seq (!=0)` + UTF-8 CDP payload slice
  (`1..65532` bytes).

## 4b. Module Worker tail lifecycle frame (`32`, requires `CAP_MODULE_WORKER`)

- **`32` `kTailLifecycle`** (Worker→Host only, `flags = 0`, `request_id =
  root_request_id (!=0)`, valid after `kReady`): 16-byte little-endian payload
  `u8 event_kind (1=Entered, 2=Completed, 3=TimedOut, 4=Cancelled), u8[3]
  reserved(=0), u32 active_tails_total, u32 settled_count, u32 rejected_count`.
  Surfaced on C ABI v8 as `CAPSID_EVENT_TAIL_LIFECYCLE = 20` (see
  [Module Worker runtime](../../design/runtime/module-worker-runtime.md)).

## 5. Test vectors

Golden encodings and sequences live in
`tests/fixtures/fetchrpc-v4/vectors.json` (`schema_version: 2`,
schema documented in the file). The harness
`tests/test_fetchrpc_v4.cc` parses it with a real JSON parser
(vendored jansson), rejects missing files, wrong schemas, and
unexecuted sequences, checks rejection of frames carrying the retired version, round-trips
every vector through the v4 parser, and executes every sequence
against an independent reference state model (test-local; the
production registry repeats the same sequences in T06 and does not
substitute for it). Sequences cover: negotiation accept/reject matrix
(including the closure rules and A2 extension negatives), upgrade
accept and reject (with reservation release), fragmented messages,
credit exhaustion/replenish/overflow and the 65536+65536 window,
half-close, simultaneous close, unknown channel, duplicate close,
out-of-order dial completion, multi-channel interleave, message-cap
violations, cancel, and capability gating.

## 6. Settled design decisions (plan D1–D6)

| # | decision | outcome |
| - | --- | --- |
| D1 | WebSocket framing lives in the **host** (minimal RFC 6455 codec, property-tested). The worker never frames; txiki's `ws.c` stays unexposed (it would bypass egress mediation). |
| D2 | `channel_id` is **host-assigned**, u32, monotonic from 1; the worker only requests ids (0). |
| D3 | Half-close is a **dedicated frame** (`kChannelHalfClose`); the `v0.3.x` JS API does not expose it. |
| D4 | Ping/pong is **transport-internal** on both planes; no FetchRPC frame, no JS surface. |
| D5 | ABI v8 exposes channel operations and events. |
| D6 | `WebSocketPair`/`WebSocket` ship in **`CAPSID-MIN`** with the `WebSocketPair`/101 method surface and RFC 6455 / WHATWG WebSockets Standard framing and client semantics (`v0.4.2`); `v0.5.0` (`capsid/app-v3`) adds `env`/`ctx` around it, not a different WebSocket. |

## 7. ABI surface (informational)

The ABI v8 entries include `capsid_worker_spawn_ex` (with descriptor v1 and
v2 `CAPSID_PROTOCOL_DESCRIPTOR_VERSION_2` / `CAPSID_PROTOCOL_CAP_MODULE_WORKER` /
`capsid_module_worker_options`), `capsid_worker_upgrade_begin`, dial accept/reject
and HTTP response descriptors, channel send/grant/close/cancel/confirm,
explicit/counted Close, `CAPSID_EVENT_TAIL_LIFECYCLE` /
`capsid_tail_lifecycle_decode`, and protocol-info queries. See the
[embedding reference](../embedding-api.md) and [public header](../../../include/capsid/runtime.h).

## Executable-contract notes

- Corrected the magic annotation and encoded complete legacy head prefixes in
  the vectors, preserving frame types and v3 bytes.
- Clarified monotonic id announcement, independent u64 dial ids, request/response
  ownership matching, and terminal reservation cleanup.
- Enforced zero channel-frame header request ids, zero A2 OPEN flags, bounded
  REJECT reason codes, and no reason on an empty initiated/observed Close.
- Repaired JSON lifetime and reset each sequence target before replay. All
  steps, including steps after a rejected frame, compare actual outcomes.
  The JSON schema remains v2 because its object shape is unchanged; the schema
  description records the corrected fixture revision.
- The v4.2 confirmation amendment adds a negotiated result barrier and terminal
  barrier, with two-peer Close/cancel transcripts and bounded deadline cleanup.
  The worker IO core now validates startup/READY/steady-state and releases owned
  queues on shutdown; the first-party native JS connection roots and network adapters are implemented.
  Completed beta acceptance and genuinely open historical scopes are separated in
  the [qualification record](../../history/v0.3.0/release-qualification.md).

Inbound upgrade cancellation uses the assigned-channel CANCEL barrier after
the RequestHead announcement. A queued opposite-direction 101 for that
handshake is validated and suppressed, then the terminal ACK removes the
correlation. An HTTP error/non-101 answer releases an unresolved handshake;
a committed duplex channel survives ordinary HTTP token cleanup.

<!-- capsid-review-phase-64 -->
<a id="capsid-review-phase-64"></a>
### 2026-10-18 transport drain and peer compatibility

The Host drains complete accepted socket writes before acknowledging a worker transport Close, without adding a network Close frame. Existing write/close deadlines still bound failure cleanup. The final-Close kind retains the Close frame and does not wait for a peer reply.

This optional capability does not change old unknown-bit rejection policy. First-party Host/Worker are delivered as matching builds; old clients omitting bit 5 negotiate their previous feature set and receive no kind 3. An old worker may reject a new Host's HELLO, and no automatic wire downgrade is claimed.

## Historical source and preserved anchors

Read the dated checkpoints and their recorded measurements in the
[English journal](../../history/archives/2026-11-17/fetchrpc-v4.md.txt). They are not current release instructions.

<details>
<summary>Legacy section links</summary>

<a id="fetchrpc-v4-contract"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L1) — fetchrpc-v4-contract

<a id="capsid-review-phase-107"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L8) — capsid-review-phase-107

<a id="archived-section-710"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L10) — Round 107 (2026-11-07): SDK70 and branch fixes merged, continued acceptance of mainline and clean builds

<a id="capsid-review-phase-106"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L31) — capsid-review-phase-106

<a id="archived-section-716"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L33) — Round 106 (2026-11-07): Progress in verifying private contexts and unread gzip branches

<a id="capsid-review-phase-105"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L47) — capsid-review-phase-105

<a id="archived-section-722"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L49) — Update #105 (2026-11-07)

<a id="capsid-review-phase-104-in-progress"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L59) — capsid-review-phase-104-in-progress

<a id="archived-section-728"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L61) — Round 104 (2026-10-24): 480 targeted combinations in working tree, 4 C API helper response-credit fixes, and runtime timeout isolation

<a id="archived-section-731"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L67) — Working tree merged: 4 C API test helpers return response credit

<a id="archived-section-734"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L87) — New discovery: The snapshot text becomes corrupted after some transmissions due to timeouts or cancellations, leading to runtime errors.

<a id="archived-section-737"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L97) — The private JS v7 is still retained within its original scope.

<a id="archived-section-740"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L103) — Current differences and continuation order

<a id="capsid-review-phase-103"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L112) — capsid-review-phase-103

<a id="archived-section-746"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L114) — Round 103 (2026-10-21): BYOB parameter order, standard capacity rejection, and ABI self-check synchronization

<a id="capsid-review-phase-102"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L143) — capsid-review-phase-102

<a id="archived-section-752"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L145) — Round 102 (2026-10-21): Large volume reading, DefaultReader allocation, and EOF offset

<a id="capsid-review-phase-101"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L176) — capsid-review-phase-101

<a id="archived-section-758"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L178) — Round 101 (2026-10-21): Reader prototype borrowing, Float16Array, and ABI test fixes

<a id="capsid-review-phase-100"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L207) — capsid-review-phase-100

<a id="archived-section-764"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L209) — Round 100 (2026-10-21): Upgrade and rollback of the native BYOB base matrix for HTTP response bodies

<a id="capsid-review-phase-99"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L238) — capsid-review-phase-99

<a id="archived-section-770"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L240) — Round 99 (2026-10-20): Direct DefaultReader construction path for native body

<a id="capsid-review-phase-98"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L267) — capsid-review-phase-98

<a id="archived-section-776"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L269) — Round 98 (2026-10-20): Optimizing real-time allocation probes and complete spawn exception traversal in the build process

<a id="capsid-review-phase-97"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L292) — capsid-review-phase-97

<a id="archived-section-782"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L294) — Round 97 (2026-10-20): Custom configurations, v4 initialization, and actual resource recycling

<a id="capsid-review-phase-96"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L325) — capsid-review-phase-96

<a id="archived-section-788"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L327) — Round 96 (2026-10-20): Default ABI allocation failure, resource cleanup, and test coverage fixes

<a id="capsid-review-phase-95"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L339) — capsid-review-phase-95

<a id="capsid-review-phase-94"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L353) — capsid-review-phase-94

<a id="archived-section-797"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L355) — Round 94 (2026-10-20): Default coding stack fixes, complete three configuration baseline, and new differences added

<a id="capsid-review-phase-93"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L374) — capsid-review-phase-93

<a id="archived-section-803"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L376) — Round 93 (2026-10-20): Five-stack QPS controller and archive connected

<a id="capsid-review-phase-92"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L387) — capsid-review-phase-92

<a id="archived-section-809"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L389) — Round 92 Status (2026-10-20): QPS load correctness and original-evidence fixes; full producer continues

<a id="capsid-review-phase-91"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L398) — capsid-review-phase-91

<a id="archived-section-815"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L399) — Round 91 Status (2026-10-20): Bytecode compiler mount-compatibility fixes; full lane targets continue

<a id="capsid-review-phase-90"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L408) — capsid-review-phase-90

<a id="archived-section-821"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L409) — Round 90 Status (2026-10-20): Cold-start controller and archiving enabled; full targets continue

<a id="capsid-review-phase-89"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L422) — capsid-review-phase-89

<a id="archived-section-827"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L423) — Round 89 Status (2026-10-20): Cold probe fixed; full lane with strict targets not yet completed

<a id="capsid-review-phase-88"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L434) — capsid-review-phase-88

<a id="archived-section-833"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L435) — Round 88 Status (2026-10-20): Density control and archive producer are connected

<a id="capsid-review-phase-87"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L446) — capsid-review-phase-87

<a id="archived-section-839"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L447) — Round 87 Status (2026-10-20): Corrected performance collection and web evidence boundaries

<a id="capsid-review-phase-86"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L458) — capsid-review-phase-86

<a id="archived-section-845"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L459) — Round 86 Status (2026-10-20): Completed controlled build comparison for Windows stack pressure

<a id="capsid-review-phase-85"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L470) — capsid-review-phase-85

<a id="archived-section-851"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L471) — Round 85 Status (2026-10-20): 30 new transform and lifecycle scenarios completed and verified

<a id="capsid-review-phase-84"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L484) — capsid-review-phase-84

<a id="archived-section-857"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L485) — Round 84 Status (2026-10-20): Outbound fetch boundary additions completed and verified

<a id="capsid-review-phase-83"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L496) — capsid-review-phase-83

<a id="archived-section-863"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L497) — Round 83: Native proxy reuses existing channels, quotas, and source protocols (2026-10-20)

<a id="capsid-review-phase-82"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L504) — capsid-review-phase-82

<a id="archived-section-869"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L505) — Round 82 Status (2026-10-20): Managed update retained local connection sources, fixed Windows incremental caching

<a id="capsid-review-phase-81"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L516) — capsid-review-phase-81

<a id="archived-section-875"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L517) — Round 81 Status (2026-10-20): Local close-delay gap resolved

<a id="capsid-review-phase-80"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L526) — capsid-review-phase-80

<a id="archived-section-881"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L527) — Round 80 Status (2026-10-20): Abnormal parent-connection pending events and local Close

<a id="capsid-review-phase-79"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L534) — capsid-review-phase-79

<a id="archived-section-887"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L535) — Round 79 Status (2026-10-20): Shared I/O lifecycle and complete mandatory gate

<a id="capsid-review-phase-78"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L544) — capsid-review-phase-78

<a id="archived-section-893"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L545) — Round 78 Status (2026-10-20): 13 public Upgrade-fetch baseline scenarios passed

<a id="capsid-review-phase-77"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L552) — capsid-review-phase-77

<a id="archived-section-899"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L553) — Round 77 (2026-10-20): Upgrade-fetch foundation verified; public path pending wiring

<a id="capsid-review-phase-76"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L562) — capsid-review-phase-76

<a id="archived-section-905"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L563) — Current progress of the 76th round (2026-10-19): Collection of built-in methods, fetch request headers, and current full regression tests

<a id="capsid-review-phase-75"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L576) — capsid-review-phase-75

<a id="archived-section-911"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L577) — Round 75 (2026-10-19): WebCrypto digest/HMAC and full regression verification

<a id="fetchrpc-v4-contract-1"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L588) — fetchrpc-v4-contract-1

<a id="capsid-review-phase-74"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L591) — capsid-review-phase-74

<a id="archived-section-920"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L592) — Current progress of round 74 (2026-10-19): Timeout abort bridge resumes request context

<a id="capsid-review-phase-73"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L601) — capsid-review-phase-73

<a id="archived-section-926"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L602) — Current progress of round 73 (2026-10-19): fetch caller context restoration

<a id="capsid-review-phase-72"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L611) — capsid-review-phase-72

<a id="archived-section-932"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L612) — Current progress of the 72nd round (2026-10-19): fetch resource recycling and cancellation semantics

<a id="capsid-review-phase-71"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L621) — capsid-review-phase-71

<a id="archived-section-938"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L622) — Current progress of the 71st round (2026-10-19): Cross-context Promise

<a id="capsid-review-phase-70"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L631) — capsid-review-phase-70

<a id="archived-section-944"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L632) — Current progress of the 70th round (2026-10-19): Asynchronous callbacks and execution budget

<a id="capsid-review-phase-69"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L641) — capsid-review-phase-69

<a id="archived-section-950"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L642) — Current progress of the 69th round (2026-10-19): Connecting timers with Promise lifecycle

<a id="capsid-review-phase-68"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L675) — capsid-review-phase-68

<a id="archived-section-956"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L676) — Current progress of round 68 (2026-10-19): Native exception reconstruction and built-in string conversion

<a id="capsid-review-phase-67"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L709) — capsid-review-phase-67

<a id="archived-section-962"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L710) — Round 67 (2026-10-19): Cloning of plain Error objects and engine type checks

<a id="capsid-review-phase-66"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L743) — capsid-review-phase-66

<a id="archived-section-968"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L744) — Current progress of the 66th round (2026-10-19): I/O for exception getters and error listeners

<a id="capsid-review-phase-65"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L776) — capsid-review-phase-65

<a id="current-checkpoint-handler15b-synchronous-exception-snapshots"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L777) — current-checkpoint-handler15b-synchronous-exception-snapshots

<a id="1-framing-and-negotiation"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L819) — 1-framing-and-negotiation

<a id="11-frame-layout-unchanged-from-v3"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L821) — 11-frame-layout-unchanged-from-v3

<a id="12-hello-v4-amended-after-the-payload-audit"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L834) — 12-hello-v4-amended-after-the-payload-audit

<a id="121-hello-a2-limits-extension-v41"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L889) — 121-hello-a2-limits-extension-v41

<a id="13-version-negotiation-matrix-deterministic-rejection"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L922) — 13-version-negotiation-matrix-deterministic-rejection

<a id="2-upgrade-requires-cap_upgrade"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L938) — 2-upgrade-requires-cap_upgrade

<a id="3-duplex-channels-requires-cap_duplex_channel"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L988) — 3-duplex-channels-requires-cap_duplex_channel

<a id="31-identity-and-lifecycle"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L990) — 31-identity-and-lifecycle

<a id="32-frame-table-types-are-stable-payloads-below-are-a2-v41"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L1012) — 32-frame-table-types-are-stable-payloads-below-are-a2-v41

<a id="32a-optional-fetch_upgrade-metadata-2026-10-20"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L1066) — 32a-optional-fetch_upgrade-metadata-2026-10-20

<a id="32b-optional-connection_lifetime-2026-10-20"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L1131) — 32b-optional-connection_lifetime-2026-10-20

<a id="33-credits-and-buffering"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L1161) — 33-credits-and-buffering

<a id="34-ownership-cleanup-matrix"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L1186) — 34-ownership-cleanup-matrix

<a id="35-sequencing-rules"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L1203) — 35-sequencing-rules

<a id="351-confirmation-amendment-v42-2026-10-13"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L1235) — 351-confirmation-amendment-v42-2026-10-13

<a id="36-close-kinds-and-codes-v41"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L1357) — 36-close-kinds-and-codes-v41

<a id="37-error-table-v41-exact-strings"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L1391) — 37-error-table-v41-exact-strings

<a id="4-pingpong"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L1416) — 4-pingpong

<a id="5-test-vectors"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L1421) — 5-test-vectors

<a id="6-settled-design-decisions-plan-d1d6"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L1441) — 6-settled-design-decisions-plan-d1d6

<a id="7-abi-surface-informational"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L1452) — 7-abi-surface-informational

<a id="executable-contract-corrections-2026-10-13"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L1459) — executable-contract-corrections-2026-10-13

<a id="capsid-review-phase-64-trailing"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L1483) — capsid-review-phase-64 (trailing)

<a id="2026-10-18-transport-drain-and-peer-compatibility"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L1484) — 2026-10-18-transport-drain-and-peer-compatibility

<a id="32b-optional-connection-lifetime-2026-10-20"></a>
[Historical section](../../history/archives/2026-11-17/fetchrpc-v4.md.txt#L1) — 32b-optional-connection-lifetime-2026-10-20

</details>
