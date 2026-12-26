# Module Worker runtime

A `workerlet/app-v3` Worker receives the request, the application environment
and a request-scoped execution context. Use `ctx.waitUntil()` to finish
bounded work after sending a response.

```js
export default {
  fetch(request, env, ctx) {
    const url = new URL(request.url);
    ctx.waitUntil(env.AUDIT.record(url.pathname));
    return new Response('accepted', { status: 202 });
  },
};
```

This example assumes an `AUDIT` Binding with a `record` method.
[Run a complete example](../../../examples/module-worker/README.md) ·
[Configure a Binding](../../guides/configure-application.md#trusted-bindings-bindingsid) ·
[Port a fetch listener](../../guides/use-nodejs-compat.md#port-a-fetch-listener)

## Entry point and environment

The worker evaluates the module before READY. It resolves `default.fetch`
once and calls it with the default object as `this`. When that property is
absent, a named `fetch` export runs with `this === undefined`. A module
without a callable entry or an enabled fetch listener fails at startup.

| Input | Lifetime | Rule |
| --- | --- | --- |
| `request` | One invocation | Each call receives its own Request. |
| `env` | Worker generation | Environment values and Binding facades are frozen. Keys must be unique. |
| `ctx` | One invocation | Only the owning request may register work. The constructor is private. |

The Host validates aliases against `permissions.env` and loaded Binding
IDs. A Binding defaults to its ID unless `envName` overrides it.
Application globals can survive across requests. Keep request data local.

The frozen `workerlet/app-v2` entry receives a single request. The v3
[compatibility flags](nodejs-compat.md) are independent of the default
Module Worker entry. Legacy fetch events require the same tail lifecycle.

## Request and background work

| State | Deadline | Transition |
| --- | --- | --- |
| `kHttpActive` | Request | Run the handler and register pending work. |
| `kHttpDraining` | Request | Wait for room to commit the HTTP terminal frame. |
| `kTailActive` | Tail | The response is committed. Pending tasks may continue. |
| `kFinalized` | None | Cancel remaining resources and retire the token. |

`request.tailTimeout` defaults to 30 seconds and cannot exceed the Host
maximum. Zero disables post-response work. A nested `waitUntil()` shares
the existing deadline. It cannot restart the clock.

### Register a task

1. Check the receiver, current token, owner generation and argument count.
2. Reserve one of 64 registrations before converting the value to a Promise.
   A reentrant thenable sees the reservation. Exceeding the limit throws
   `RangeError` before conversion.
3. Attach the captured settlement callbacks. A throwing `then` getter yields
   a rejected Promise. A synchronous conversion or attachment failure
   rolls back the reservation.
4. Track settled and rejected counts across the whole invocation, even if
   all pending promises settle before a new task is added.

### Publish a tail

The worker keeps pending candidates separate from published tails. Only
published tails consume the active budget. The cap is twice `maxInflight`,
clamped to 16–1024. A full budget cancels the candidate without emitting
a tail event.

Queue `kTailEntered` before the HTTP terminal or Upgrade acceptance. The
Host can release the HTTP slot without mistaking the worker for idle.
If the frames cannot fit together, preserve their order across writes.
Pending tail terminals must leave the FIFO before another entry can change
the count. Each event carries the active count after that event.

### Cancellation and cleanup

- An unsent request can be withdrawn locally. After any bytes reach the
  wire, retain its identity until the peer retires it. Do not reuse an
  active request or channel ID.
- A WebSocket accepted with status 101 and a request tail have separate
  owners. Closing one must leave the other running. Match both request ID
  and token generation when disposing timers, Fetch, streams, handles and
  Binding calls. Generation zero is valid.
- Health probes can finish their HTTP check while background work continues.
  Keep the worker busy until that work ends. A probe does not reset the
  pool's idle timer.

## FetchRPC v4 and C ABI v8

Negotiate `kCapModuleWorker` (bit 9) in HELLO and READY. The Module Worker
extension follows any A2 limits and precedes the optional memory extension
and the final capability words. Only explicit aliases appear, sorted by
Binding ID. Validate the extension, the 65,536-byte payload limit and the
configured output queue before launch.

```text
[ startup payload (variable) ]
[ optional A2 limits extension (52 bytes, iff kCapChannelLayoutA2 set) ]
[ optional Module Worker extension (iff kCapModuleWorker set): ]
  u32   ext_size                       // Extension body size in bytes (<= 8192; checked at deploy & decode)
  u16   ext_version                    // Must be 1
  u16   reserved16                     // Must be 0
  u32   tail_timeout_ms                // 0 ..= 30000 (0 disables tail extension)
  u32   max_active_tails               // 1 ..= 1024
  u16   binding_env_count              // 0 ..= 64 (sparse explicit alias list: only Bindings with explicit envName, sorted by binding_id ascending)
  repeat binding_env_count:
    u16 binding_id_len                 // 1 ..= 63 (must match a loaded Binding ID; no duplicates or unknown IDs)
    u8[] binding_id_bytes
    u16 env_name_len                   // 1 ..= 256 (environment-name syntax; forbids "__proto__" and duplicate aliases)
    u8[] env_name_bytes
[ optional worker memory extension ]
[ mandatory 8-byte v4 capability tail: u32 capabilities, u32 reserved(0) ]
```

### Tail events

Frame 32 travels from worker to Host with zero flags and a nonzero root
request ID. Its payload is 16 bytes in little-endian order.

| Offset | Size | Field | Semantics and constraints |
| :--- | :--- | :--- | :--- |
| `0` | `1` | `u8 event_kind` | `1 = kTailEntered`, `2 = kTailCompleted`, `3 = kTailTimedOut`, `4 = kTailCancelled` |
| `1` | `3` | `u8 reserved[3]` | Must be all `0` |
| `4` | `4` | `u32 active_tails_total` | Post-update `published_tail_groups_.size()` when constructing this frame (`>= 1` for `kTailEntered`) |
| `8` | `4` | `u32 settled_count` | Cumulative settled `waitUntil` count for this root request (`0` for `kTailEntered`) |
| `12` | `4` | `u32 rejected_count` | Cumulative rejected `waitUntil` count for this root request (`0` for `kTailEntered`; always `<= settled_count`) |

Use `workerlet_tail_lifecycle_decode()` to read the borrowed event before
the next call to `workerlet_worker_next_event()`. Validate ownership and the
post-update count before scheduling another request.

| `workerlet_event` field | Exact assignment |
| :--- | :--- |
| `event->type` | `WORKERLET_EVENT_TAIL_LIFECYCLE` (`20`) |
| `event->request_id` | `frame.request_id` (`root_request_id > 0`) |
| `event->status` | `event_kind` (`1=ENTERED, 2=COMPLETED, 3=TIMED_OUT, 4=CANCELLED`) |
| `event->flags` | `0u` |
| `event->credit` | `active_tails_total` (`uint32_t`, mirroring `WORKERLET_EVENT_CONNECTION_LIFETIME`'s `event->credit` convention) |
| `event->payload` | Borrowed 16-byte raw little-endian payload (valid until the next `workerlet_worker_next_event`) |

### Fixed wire vectors

- **Vector M1 (Worker → Host, `kTailLifecycle = 32`, `kTailEntered = 1`, `request_id = 42 (0x2a)`, `active_tails_total = 1`, `settled = 0`, `rejected = 0`, `payload_len = 16 = 0x10`, total `40` bytes)**:
  - 24B Header: `57 52 54 43  04 00  20 00  00 00 00 00  2a 00 00 00 00 00 00 00  10 00 00 00`
  - 16B Payload: `01 00 00 00  01 00 00 00  00 00 00 00  00 00 00 00`
- **Vector M2 (Worker → Host, `kTailLifecycle = 32`, `kTailCompleted = 2`, `request_id = 42 (0x2a)`, `active_tails_total = 0`, `settled = 3`, `rejected = 1`, `payload_len = 16 = 0x10`, total `40` bytes)**:
  - 24B Header: `57 52 54 43  04 00  20 00  00 00 00 00  2a 00 00 00 00 00 00 00  10 00 00 00`
  - 16B Payload: `02 00 00 00  00 00 00 00  03 00 00 00  01 00 00 00`
- **Vector M3 (Host → Worker, native `kHello` Module Worker Extension block, `ext_version = 1`; config mounts unaliased `foo-bar` plus explicit alias `sqlite → DB`, so sparse wire encoding carries only `binding_env_entries = [("sqlite", "DB")]` and final assembled `env` keys are `{"foo-bar", "DB"}`: `tail_timeout_ms = 30000 (0x7530)`, `max_active_tails = 128 (0x80)`, `ext_size = 26 = 0x1a`, total extension block `30` bytes)**:
  - 4B `ext_size`: `1a 00 00 00`
  - 26B Body: `01 00 00 00 30 75 00 00 80 00 00 00 01 00 06 00 73 71 6c 69 74 65 02 00 44 42`

## Regression tests

- [Entry and context](../../../tests/test_module_worker_entry_ctx.cc)
- [Task admission, settlement and cancellation](../../../tests/test_module_worker_tail_lifecycle.cc)
- [Host scheduling and idle detection](../../../tests/test_module_worker_host_lifecycle.cc)
- [Wire format and ABI](../../../tests/test_module_worker_wire_abi.cc)

The [original design](https://github.com/rowanellis-113/workerlet/blob/1c5137df7edb10b3c1fefe83d2ea3325a6e090e4/docs/design/runtime/module-worker-runtime.md) includes the canonical digest fixtures,
detailed transition tables and implementation review.
