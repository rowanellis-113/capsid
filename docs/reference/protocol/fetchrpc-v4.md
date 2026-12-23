# FetchRPC v4 contract

> The Capsid Host and Worker (`v0.6.1`, compatible with `v0.5.x` and `v0.4.x`) use FetchRPC v4 for all requests. Channel, Module Worker, and developer inspector operations require matching capability bits in HELLO and READY. For duplex channel framing and A2 semantics (§3), see [FetchRPC v4 Duplex Channels (A2)](fetchrpc-v4-channels.md).

Source authority: [protocol definitions](../../../src/common/protocol.h),
[channel registry](../../../src/common/channel_registry.h), [public ABI](../../../include/capsid/runtime.h)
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
| 10 | `CAP_WORKER_MEMORY` | Internal finite Worker memory budget in HELLO (§1.2.3), confirmed by READY |
| 11 | `CAP_NODEJS_COMPAT` | Opt-in Node.js compatibility layer (`capsid/app-v3`, `compatibility.flags: ["nodejs_compat"]`; User Runtime only; enables `Buffer`, `process`, `global`, `setImmediate`, `clearImmediate`, and 30 `node:*`/bare built-in modules, plus `env_entries` without `capsid:env`) |
| 12 | `CAP_SERVICE_WORKER` | Opt-in legacy Service Worker syntax (`capsid/app-v3`, `compatibility.flags: ["service_worker_syntax"]`; User Runtime only; requires `CAP_MODULE_WORKER` bit 9) |
| 13..31 | reserved | **must be zero**; a nonzero reserved bit or an unknown capability bit is a fatal protocol error |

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
FETCH_UPGRADE or CLOSE_FINAL. `CAP_INSPECTOR` (bit 8), `CAP_MODULE_WORKER` (bit 9),
`CAP_WORKER_MEMORY` (bit 10), and `CAP_NODEJS_COMPAT` (bit 11) are independent of channel capabilities.
`CAP_SERVICE_WORKER` (bit 12) **requires** `CAP_MODULE_WORKER` (bit 9) because `FetchEvent.waitUntil()` depends on the Module Worker tail lifecycle; announcing bit 12 without bit 9 is rejected as `invalid hello capabilities` on both HELLO and READY.
The public C ABI known mask is `6911` (`0x1AFF`, bits `0..7`, `9`, `11`, `12`) and the wire-internal known mask is `8191` (`0x1FFF`, adding internal bits `8` and `10`). The first-party base mask is `251`
for `capsid/app-v2` and `763` (`251 | 512`) for `capsid/app-v3` (plus `+2048` when `nodejs_compat` is active, `+4096` when `service_worker_syntax` is active, `+256`
internally when `--inspect*` is active, and `+1024` for a finite memory extension), because the Worker never advertises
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
Module Worker extension precedes the optional memory extension and the 8-byte capability tail
(sitting after the 52-byte A2 extension when both A2 and `CAP_MODULE_WORKER`
are set):

```text
u32     extension_size           14 ..= 8192 (body bytes following extension_size; 18 ..= 8196 total wire bytes)
u16     extension_version = 1
u16     reserved = 0
u32     tail_timeout_ms          0 (= disabled) ..= 30000
u32     max_active_tails         1 ..= 1024
u16     binding_env_count        0 ..= 64
[       u16 id_len, binding_id, u16 env_len, env_name ] * binding_env_count
u32     capabilities             (8-byte tail follows immediately)
u32     reserved = 0
```

`extension_size` measures the body bytes **excluding** its own 4-byte `u32`
prefix (matching §1.2.1 where `extension_size = 48` yields 52 wire bytes).
Sparse explicit Binding alias pairs are sorted strictly ascending by
`binding_id` (`[a-z][a-z0-9-]{0,62}`) with unique `env_name` entries
(`[A-Za-z_][A-Za-z0-9_]{0,255}`, forbidding `"__proto__"`). Any size,
bound, sort, duplicate, or presence mismatch fails closed before worker
execution begins (`invalid module worker hello extension`,
`invalid module worker hello extension size`,
`invalid module worker hello extension header`,
`invalid module worker binding env entry`,
`duplicate or unsorted module worker binding id`,
`duplicate module worker binding env name`,
`trailing bytes in module worker hello extension`,
`trailing HELLO payload`, or
`module worker binding env alias references unknown binding`).

#### 1.2.3 Internal Worker memory budget

With bit 10 set, a little-endian `u64` byte count follows all other extensions,
immediately before the eight-byte capability tail. The Host supplies the smaller
of the Binding worker's configured memory budget and an explicit finite
cgroup memory maximum. Managed and local hosts, including inspector sessions,
apply the same Binding budget. Zero is a real cgroup limit. Omit this field and bit
when no such limit applies. Receivers reject a truncated field, an unlimited
sentinel, unexpected trailing bytes, or a missing or unsolicited READY confirmation.
The budget is independent of the address-space guard in the fixed prefix.
It does not modify the public C ABI capability mask or grant any operation.

#### 1.2.4 Startup artifact limits

The wire queue bounds encoded frames awaiting transmission. A bundle can
contain up to 16 MiB of source or bytecode, excluding the optional name.
A Binding can contain up to 16 MiB of source and a 1 MiB descriptor plus
its length prefix. The client copies startup artifacts that exceed the
available queue space and frames them in order as the transport drains.
It limits pending staged artifacts to 64 MiB including framing and requires
space for at least one full frame to stage a load. A rejected load returns
`CAPSID_WOULD_BLOCK` without enqueueing part of that artifact.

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


<a id="32b-optional-connection-lifetime-2026-10-20"></a>
<a id="351-confirmation-amendment-v42-2026-10-13"></a>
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
  after `kHello` and before `kLoadBinding`/`kLoadBundle`; out-of-order or
  duplicate emission fails with `invalid inspector config frame sequence`): `u8 app_mode (1=Run,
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
  Surfaced on C ABI v8 as `CAPSID_EVENT_TAIL_LIFECYCLE = 20` (malformed frames
  fail with `invalid tail lifecycle payload size`,
  `invalid tail lifecycle header`, `invalid tail lifecycle counts`, or
  `invalid tail entered payload`; see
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
| --- | --- | --- |
| D1 | WebSocket framing ownership | Lives in the **host** (minimal RFC 6455 codec, property-tested). The worker never frames; txiki's `ws.c` stays unexposed (it would bypass egress mediation). |
| D2 | `channel_id` authority | **Host-assigned**, `u32`, monotonic from 1; the worker only requests ids (`0`). |
| D3 | Half-close transport | Dedicated frame (`kChannelHalfClose`) on the wire; the public JS WebSocket API does not expose half-close. |
| D4 | Ping/pong handling | **Transport-internal** on both planes; no FetchRPC frame and no JS surface. |
| D5 | Public C ABI surface | ABI v8 exposes channel operations, Module Worker negotiation, and decoded lifecycle events. |
| D6 | JavaScript WebSocket surface | `WebSocketPair`/`WebSocket` ship in **`CAPSID-MIN`** with the `WebSocketPair`/101 method surface and RFC 6455 / WHATWG WebSockets Standard framing and client semantics (`v0.4.2`+); `v0.5.0` (`capsid/app-v3`) adds `env`/`ctx` around it without changing the WebSocket API. |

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
  Historical `v0.3.0` qualification records and open historical scopes are
  preserved in the [v0.3.0 qualification record](../../history/v0.3.0/release-qualification.md).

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

## Historical source

Read the dated checkpoints and their recorded measurements in the
[English journal](../../history/archives/2026-11-17/fetchrpc-v4.md.txt). They are not current release instructions.

