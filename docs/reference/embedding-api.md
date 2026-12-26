# Embed a worker in C or C++

The v0.7.2 SDK uses ABI v8, so build your host with the matching headers,
`libworkerlet_runtime` and worker binary.
Your program owns the HTTP listener, scheduling, retries and deployment.
The runtime spawns the worker and handles IPC, flow control and shutdown.

Start with the [minimal example](#minimal-configuration-example).
Use the [public header](../../include/workerlet/runtime.h) for exact field
types. Initialize every configuration structure with its `*_init()` function.

| Choose a contract | Use it for |
| --- | --- |
| C ABI v8 | The public header, runtime and matching worker |
| Protocol Descriptor v2 | Module Workers and optional compatibility flags |
| Protocol Descriptor v3 | The same capabilities plus borrowed read-only source |
| FetchRPC v4 | Requests, streams, channel negotiation and lifecycle events |
| Capability Policy v2 | Module and resource grants |

[Check native strict mode](#cross-platform-strict-sandbox-and-automatic-ready-proof-verification) ·
[Review the launch checklist](#launch-checklist)

## Lifecycle

A typical host flow is:

1. After `workerlet_worker_config_init()`, fill in `worker_path`, resource, and security policy;
2. `workerlet_worker_spawn_ex()` creates a worker (it synchronously validates and deep-copies
   all nested config strings, rules, and policies; after it returns, the host may free
   the original config memory; changing policy requires creating a new worker);
3. `workerlet_worker_load_bundle()` or `workerlet_worker_load_bundle_named()` loads a source bundle;
4. On the current POSIX ABI, connect `workerlet_worker_fd()` into the host event loop;
5. Write request headers/body/end and replenish bidirectional credit as events arrive;
6. Keep calling `workerlet_worker_next_event()` to consume response, log, audit, and exit events;
7. After `workerlet_worker_shutdown()`, continue draining, and finally call `workerlet_worker_destroy()`.

After creation, the bundle must be sent first, then the host waits for
`WORKERLET_EVENT_READY`; no requests may be sent before READY.

### Protocol selection (`workerlet_worker_spawn_ex`)

The default spawn uses FetchRPC v4 with zero channel capabilities. To enable channels, pass an initialized options descriptor to `workerlet_worker_spawn_ex()`.

```c
workerlet_protocol_options options;
workerlet_result r = workerlet_protocol_options_init(&options, sizeof(options));
/* Check r before proceeding; config was initialized separately. */
options.wire_version = 4;
options.capabilities = WORKERLET_PROTOCOL_CAP_DUPLEX_CHANNEL |
    WORKERLET_PROTOCOL_CAP_UPGRADE |
    WORKERLET_PROTOCOL_CAP_CHANNEL_LAYOUT_A2 |
    WORKERLET_PROTOCOL_CAP_CHANNEL_CONFIRM |
    WORKERLET_PROTOCOL_CAP_CHANNEL_CLOSE_FINAL;
workerlet_worker *worker = NULL;
r = workerlet_worker_spawn_ex(&config, &options, &worker);
/* after READY: */
workerlet_protocol_info info;
workerlet_worker_get_protocol_info(worker, &info, sizeof(info));
```

The snippet is an integration fragment, not a complete pump. Check every
result, load the bundle, and wait for READY before querying/using the negotiated
capability intersection. Wire version 4 with zero capabilities is carriage
only, not permission to call channel APIs. Add optional HALF_CLOSE,
FETCH_UPGRADE or CONNECTION_LIFETIME only when the Host implements their
contracts and verifies the effective bits.

`options == NULL` selects ordinary v4 transport with zero channel capabilities. Every option field is
validated **before** any process, socketpair, or handle is created, so
a rejected spawn (unknown descriptor version, unknown capability bit,
nonzero reserved word, unsupported limit) leaves no resources behind
and sets `*out_worker` to NULL. The descriptor uses two-way size
negotiation: `workerlet_protocol_options_init` records the caller's buffer
size and writes at most that many bytes, and `spawn_ex` reads only the
fields that size covers. `workerlet_worker_get_protocol_info` returns
`WORKERLET_WOULD_BLOCK` until READY, then reports the wire version, both
sides' capability bitsets, and their conjunction.

**Module Worker negotiation (`WORKERLET_PROTOCOL_CAP_MODULE_WORKER`):** To negotiate the Native Module
Worker contract (`fetch(request, env, ctx)`, `ctx.waitUntil()`,
`kTailLifecycle = 32`, `kOwnerTailTask = 5` channels when combined with duplex
channels, and `workerlet_capability_policy.env_entries` injection without requiring
`"workerlet:env"` in `allowed_modules` while still requiring
`WORKERLET_PERMISSION_ENV` allow rules), set `options.descriptor_version` to
`WORKERLET_PROTOCOL_DESCRIPTOR_VERSION_2` (`2u`), set
`WORKERLET_PROTOCOL_CAP_MODULE_WORKER` (`1u << 9`, `512u`), and ensure
`config.max_queued_bytes >= 4096` (existing HTTP-only / `workerlet/app-v2` embedders
may keep `descriptor_version == 1` as shown in the snippet above):

- `options.module_worker` may be `NULL` (selecting wire defaults:
  `tail_timeout_ms = 30000`, `max_active_tails` derived from `max_inflight`, and
  `0` explicit Binding aliases) or point to a `workerlet_module_worker_options`
  initialized with `WORKERLET_MODULE_WORKER_OPTIONS_VERSION` (`1u`), configuring
  `tail_timeout_ms` (`0..30000`; `0` disables tail extension),
  `max_active_tails` (`<= 1024`; `0` derives from `max_inflight`), and up to `64`
  `workerlet_binding_env_entry` alias pairs (`binding_id` → `env_name`, encoded
  `kHello` Module Worker extension body `<= 8192` bytes).
- Passing `WORKERLET_PROTOCOL_CAP_MODULE_WORKER` under `descriptor_version == 1` or
  passing a non-`NULL` `options.module_worker` without
  `WORKERLET_PROTOCOL_CAP_MODULE_WORKER` returns `WORKERLET_INVALID_ARGUMENT`.

### Node.js APIs and fetch listeners

Use descriptor v2 or v3. The following flags apply to the application
runtime. Trusted Bindings receive neither flag.

| Capability | Effect |
| --- | --- |
| `WORKERLET_PROTOCOL_CAP_NODEJS_COMPAT` (bit 11) | Enables the [supported built-ins](../guides/use-nodejs-compat.md#check-your-dependencies), `Buffer`, `process`, `global` and immediate timers |
| `WORKERLET_PROTOCOL_CAP_SERVICE_WORKER` (bit 12) | Enables `FetchEvent` and global fetch listeners. Requires `WORKERLET_PROTOCOL_CAP_MODULE_WORKER` for `waitUntil()`. |

The second flag without Module Worker support returns `WORKERLET_INVALID_ARGUMENT`.
Authorized environment entries supply `process.env`. Writes last for the
current request. See [compatibility and isolation](../design/runtime/nodejs-compat.md).

### Borrowed source

Use `WORKERLET_PROTOCOL_DESCRIPTOR_VERSION_3` to share a read-only source
mapping across a pool. Initialize the options before setting the handle.

| Field | Disabled | Enabled |
| --- | --- | --- |
| `borrowed_source_handle` | `-1` | Immutable read-only mapping |
| `borrowed_source_size` | `0` | Exact length from 1 byte to 16 MiB |

On POSIX, supply a read-only regular file or sealed `memfd` with matching
size. On Windows, supply a `FILE_MAP_READ` section covering the source.
Invalid pairs, writable inputs and size mismatches fail validation.

The worker maps the input read-only and closes the inherited handle
before evaluation. Compatible bytecode can read source slices for
`Function.prototype.toString()` from the shared mapping.

### Trusted bytecode

`workerlet_worker_load_trusted_bytecode_named()` can skip source parsing and load module
bytecode generated by an identical workerlet/QuickJS build (optionally paired with `WORKERLET_PROTOCOL_DESCRIPTOR_VERSION_3` borrowed read-only source handles when the bytecode was emitted with `JS_WRITE_OBJ_SOURCE_OFFSETS`). It is an optional optimization
for host build pipelines, not an application upload format.

QuickJS bytecode is not guaranteed compatible across versions, compiler options, or
architectures, and the deserializer is not a security boundary. Corrupted, mismatched,
or attacker-controlled bytes can cause memory corruption; therefore only host-generated
artifacts with verified digests may be loaded, never tenant input. `source_name` must
also exactly match the module name embedded at compile time. Regular applications
continue to use the source bundle API.

## Threads and event loop

A `workerlet_worker` may be driven by only one host thread at a time. Creating, writing
requests, reading events, cancelling, and destroying must all be serialized; if the
gateway has multiple I/O threads, pin each worker to an owner loop and deliver commands
to it through a thread-safe queue.

On the current POSIX ABI, `workerlet_worker_fd()` returns a non-blocking Unix socket. The
host should:

1. listen for writable when there is data to send, and listen for readable at all times;
2. when writable, keep calling `workerlet_worker_flush()` until `WORKERLET_OK` or
   `WORKERLET_WOULD_BLOCK`;
3. when readable, keep calling `workerlet_worker_next_event()` until
   `WORKERLET_WOULD_BLOCK`;
4. after receiving `WORKERLET_CLOSED`, `WORKERLET_PROTOCOL_ERROR`, or `WORKERLET_EVENT_EXIT`,
   stop reusing that worker and replace it according to the application rollout policy.

Most I/O APIs may return `WORKERLET_WOULD_BLOCK`; that is a normal backpressure signal,
not a worker fault or a reason to busy-loop retry. An operation that returns
`WOULD_BLOCK` does not commit half a logical frame.

Do not block on a shared reactor waiting for a single worker. Startup, requests, and
shutdown should all have host deadlines; the worker's built-in deadline is a second
boundary and does not replace the gateway deadline.

`workerlet_worker_fd()` is the ABI v8 integration surface and should not be
interpreted as a permanent cross-platform abstraction. On POSIX it returns a
non-blocking Unix socket fd; on Windows it returns a CRT fd backed by a loopback
TCP socket. Cross-platform hosts should therefore keep the platform-specific
worker-event-source adapter isolated and must not make the business layer depend
on Unix fd semantics. Windows embedding is validated natively through the
first-party Host tests on the `windows-latest` runner, but the documented POSIX
contracts still define the reference semantics. Platform support tiers are
described in [Architecture and Product Boundary](../design/runtime/runtime-architecture.md#platform-contract).

## Requests, credit, and backpressure

A request ID must be non-zero and unique within a worker until response end, error,
timeout, or cancel completes (and, when `WORKERLET_PROTOCOL_CAP_MODULE_WORKER` is
negotiated, until any pending wire cancellation drains and any entered
`WORKERLET_EVENT_TAIL_LIFECYCLE` window reaches its terminal tail event). The request order is:

```text
begin_request
  → after REQUEST_CREDIT, write_request (may repeat)
  → end_request
  → RESPONSE_HEAD / RESPONSE_BODY / RESPONSE_END
```

1. Call `workerlet_worker_begin_request()`;
2. Call `workerlet_worker_write_request()` only within the credit granted by
   `WORKERLET_EVENT_REQUEST_CREDIT`;
3. Call `workerlet_worker_end_request()`.

Response body is also credit-controlled. After the host consumes or successfully
forwards a chunk of `WORKERLET_EVENT_RESPONSE_BODY`, it returns the corresponding bytes
with `workerlet_worker_grant_response_credit()`. Do not grant credit in advance based on
expected consumption; otherwise a slow downstream client shifts memory pressure onto
the host. Credit is isolated per request ID; a global queue budget cannot replace
per-request backpressure.

Events for each request ID arrive in the order response head → zero or more body →
response end, or error/timeout. Different request IDs may interleave, so the host must
keep independent state per ID.

Cancellation uses `workerlet_worker_cancel()`; repeated cancellation is idempotent.
Cancellation propagates to the handler, upload body, response backpressure, and egress
fetch. Legitimate frames already in flight from an old request may still need draining,
so the host should not immediately reuse the request ID; under
`WORKERLET_PROTOCOL_CAP_MODULE_WORKER`, reusing a `request_id` while it remains in
active requests, pending wire cancel drain, or an active tail lifecycle returns
`WORKERLET_INVALID_ARGUMENT`, and `WORKERLET_EVENT_TAIL_LIFECYCLE` frames are never
dropped by an HTTP `workerlet_worker_cancel()`.

## Event and memory lifetime

`workerlet_event.payload` and the views obtained from the following functions point to
runtime-owned event buffers:

- `workerlet_response_header_at()`;
- `workerlet_response_status_text()`;
- `workerlet_audit_record_decode()`.

These views are guaranteed valid only until the next `workerlet_worker_next_event()` call
on the same worker. They must be copied before crossing callbacks, threads, async
writes, or queueing; do not store raw pointers. Response headers should be decoded with
the count/iterator API to preserve the distinct values and order of multiple
`Set-Cookie` headers. Memory metrics decode and `workerlet_tail_lifecycle_decode()`
copy numeric values and do not retain the payload view.

Inputs that the host supplies to `begin_request`, bundle, and policy are also managed at
the call boundary except where the documentation explicitly says they are copied
synchronously; the safest rule is to keep them valid until the call returns.

The host must keep draining `WORKERLET_EVENT_LOG` and `WORKERLET_EVENT_AUDIT`. They are
bounded channels and cannot replace an unbounded log queue. A worker should be destroyed
and replaced after `WORKERLET_EVENT_EXIT`, a protocol error, or a synchronous CPU timeout.

## SSE, streaming, and no-buffer

workerlet does not treat SSE as a special protocol: it is a long-lived response body
stream. The host should forward headers immediately after receiving the response head
and write each body frame downstream; do not wait for response end to aggregate. For
`text/event-stream`, responses without `Content-Length`, or explicitly streaming routes:

- Disable proxy-layer automatic response buffering and whole-response compression buffering;
- Return worker credit only after the downstream write completes;
- Cancel immediately on client disconnect;
- Set host limits for total connections, per-connection idle time, and unacknowledged bytes;
- If the gateway protocol requires flushing, flush on event boundaries or a
  product-defined throttling policy; do not rely on empty frames.

workerlet does not generate proxy-specific headers such as `X-Accel-Buffering`. Whether to
set, delete, or interpret those headers is host/deployment policy.

## Errors, cancellation, and shutdown

`WORKERLET_EVENT_ERROR` is either a request-level error (request ID non-zero) or a
worker-level error (ID zero); `WORKERLET_EVENT_REQUEST_TIMEOUT` indicates a worker soft
deadline; `WORKERLET_EVENT_EXIT` indicates child process termination. The host must
distinguish all three from application HTTP 5xx responses and must not disguise
protocol/isolation failures as application responses.

Call `workerlet_worker_cancel()` on downstream cancellation, host deadline, or request body
read failure. After cancel, discard late events for that ID but keep driving the socket
until the runtime finishes internal cleanup. Do not reuse a cancelled ID.

Graceful shutdown starts by removing the worker from scheduling, waits for inflight to
reach zero, then calls `workerlet_worker_shutdown()` and continues flush/read. If the
worker has not exited by the host shutdown deadline, call `workerlet_worker_terminate()`,
and always finish with `workerlet_worker_destroy()`. destroy is abortive cleanup and must
not happen in an async callback that still holds a payload view.

## Timeouts and destruction

`request_timeout_ms` produces `WORKERLET_EVENT_REQUEST_TIMEOUT`:

- An async hang only cancels the corresponding request; the worker can continue to be used;
- After the QuickJS interrupt breaks a synchronous CPU dead loop, the worker is
  considered disposable.

The host watchdog runs when `workerlet_worker_next_event()` reads an empty IPC channel.
When the caller keeps polling across the request deadline, the existing deadline
plus 250 ms remains the hard backstop. If the first overdue empty read occurs
after that backstop, one 250 ms interval lets queued timeout terminals drain.
Later calls retain that same interval. An unresponsive process is terminated at
the next empty-read check after the interval ends. Keep flushing and reading so
request cancellation and cleanup can complete.

`workerlet_worker_destroy()` is a bounded reclamation path. POSIX teardown can
escalate through SIGTERM/SIGKILL; Windows uses its native process termination
path, not POSIX signal semantics. The Host must not rely on the bundle exiting
on its own, and a forced destroy is not proof of graceful application shutdown.

## Network and security configuration

When `config.capability_policy == NULL`, `config.egress_policy == NULL` denies all
outbound Fetch, `EventSource`, and `WebSocket` requests by default. When
`config.capability_policy != NULL`, `workerlet_capability_policy.net_policy` is
mandatory (`NULL` denies all outbound network requests even if
`config.egress_policy` is non-`NULL`), and when `config.egress_policy` is also
non-`NULL`, the two policies are intersected (`config.egress_policy == NULL`
leaves `capability_policy->net_policy` as the sole authority). The
hostname, the actual address after DNS resolution, and every redirect are re-checked.

`strict_sandbox`, `sandbox_required_features`, `resource_limits`,
`sandbox_cgroup_path`, and `sandbox_network_namespace_fd` are host interfaces and are
not exposed to JavaScript. See:

- [Host Capability Policy](security/capability-policy.md)
- [Linux Strict Sandbox](security/linux-sandbox.md)

## Zero-dependency embedding and single-binary self-spawn

External C/C++ embedders can build workerlet with **zero external dependencies** (no Boost, OpenSSL, c-ares, or Jansson):

```bash
cmake -S . -B build-embed -G Ninja \
  -DWORKERLET_BUILD_HOST=OFF \
  -DWORKERLET_BUILD_BYTECODE_COMPILER=OFF \
  -DBUILD_TESTING=OFF
cmake --build build-embed
cmake --install build-embed --prefix /path/to/prefix
```

Two integration topologies are supported:

1. **Sidecar worker (installed SDK):** link `workerlet::runtime` (a single self-contained static archive) and point `config.worker_path` at the installed `workerlet-core` binary.
2. **Single-binary self-spawn (in-tree CMake)** uses `target_link_libraries(my_host PRIVATE workerlet::runtime workerlet::worker_core)`. Include [`<workerlet/worker_embed.h>`](../../include/workerlet/worker_embed.h) and dispatch worker invocations at the start of `main()`.

```c
#include <workerlet/runtime.h>
#include <workerlet/worker_embed.h>

int main(int argc, char **argv) {
    if (workerlet_is_worker_cli(argc, argv)) {
        return workerlet_worker_cli_main(argc, argv);
    }
    /* Normal host application; pass argv[0] as config.worker_path. */
}
```

### Zero-dependency sandboxed bytecode compilation and borrowed source

`workerlet::runtime` exposes a self-contained C API (no OpenSSL/Boost required) to compile ES module source inside a pure-compute OS-sandboxed `--compile-module --strict-sandbox` child and create an immutable read-only OS source handle for `WORKERLET_PROTOCOL_DESCRIPTOR_VERSION_3`:

- `workerlet_compile_options_init(&opts, sizeof(opts))`
- `workerlet_compile_module_bytecode(&opts, src, src_len, &result)` / `workerlet_compile_result_free(&result)`
- `workerlet_immutable_source_create(src, src_len, &handle)` / `workerlet_immutable_source_close(handle)`

### Cross-platform strict sandbox and automatic READY proof verification

- Set `config.strict_sandbox = 1` to require the native worker sandbox.
  The runtime checks `WORKERLET_SANDBOX_FEATURE_PLATFORM_STRICT_BASE` at READY.
  This mask selects the required [platform features](platform-support.md#strict-sandbox)
  on Linux, macOS or Windows. Check any additional deployment requirements
  separately before dispatching the first request.
- `workerlet_worker_next_event()` checks the build identity and, when present,
  the Binding proof. A mismatch returns `WORKERLET_PROTOCOL_ERROR`.
- See the [feature masks and spawn flags](#cross-platform-strict-sandbox-and-zero-dependency-bytecode-compile-abi)
  for exact platform values.

## Sandbox and resource responsibilities

JavaScript cannot enlarge permissions. The host is responsible for constructing
capability, egress, cgroup, namespace, and file path policies, and for verifying the
actually installed sandbox features in the READY flags. Production Linux should use a
strict sandbox and controlled cgroup; benchmark data without strict mode must not be
presented as production isolation evidence.

`workerlet_worker_request_memory_metrics()` is a diagnostic interface that walks the
QuickJS heap. It is not regular telemetry, is not on the request hot path, and is
not exposed to JavaScript. If cancellation reclamation is already queued, the
reply waits for that ordinary reclaim boundary; this does not force GC or turn
heap counters into process memory. Read RSS/PSS from the owned worker/service
forest rather than measuring only the gateway or spreading one gateway's memory
across every worker.

## ABI version policy

Use matching headers, library and worker. When supplying Build Info v2 or
Capability Policy v2, initialize the full descriptor. The runtime rejects
invalid descriptors with `WORKERLET_INVALID_ARGUMENT`. Protocol options and
event views each define their own caller-size limits.

## Channel ABI (FetchRPC v4 A2)

Channel operations require `workerlet_worker_spawn_ex` at wire version 4
with the negotiated `WORKERLET_PROTOCOL_CAP_DUPLEX_CHANNEL |
WORKERLET_PROTOCOL_CAP_CHANNEL_LAYOUT_A2` bits; on connections without
them every entry point answers `WORKERLET_PROTOCOL_ERROR`.

| entry point | direction | notes |
| --- | --- | --- |
| `workerlet_worker_upgrade_begin(w, request_id, channel_id, max_message_bytes)` | host->worker | reserves the pending channel; the next bodyless request carries its Upgrade head; the first-party Host wiring is implemented |
| `workerlet_worker_dial_accept(w, dial_id, channel_id, max_message_bytes, selected_protocol)` | host->worker | assigns the id; wire-validated through the registry before queueing |
| `workerlet_worker_dial_reject(w, dial_id, reason_code, diagnostic)` | host->worker | reason codes 0..9 (contract 3.2 table) |
| `workerlet_worker_channel_send(w, channel_id, data, size, flags)` | host->worker | fragment flags `WORKERLET_CHANNEL_FLAG_{START,END,TEXT}`; bytes are copied before return |
| `workerlet_worker_channel_grant(w, channel_id, credit)` | host->worker | additive credit for the worker's send direction |
| `workerlet_worker_channel_half_close(w, channel_id)` | host->worker | requires the `WORKERLET_PROTOCOL_CAP_HALF_CLOSE` bit |
| `workerlet_worker_channel_close(w, channel_id, code, reason)` | host->worker | code/reason follow the contract close matrix (reason <= 123 bytes) |
| `workerlet_worker_channel_cancel(w, channel_id, reason)` | host->worker | terminal; reason `WORKERLET_CANCEL_REASON_*` |
| `workerlet_worker_channel_confirm(w, channel_id, dial_id, kind)` | host->worker | acknowledge dial result, cancelled pending dial or drained transport according to the CONFIRM contract |
| `workerlet_worker_channel_close_ex(w, channel_id, kind, code, reason)` | host->worker | explicit initiated/observed/transport/final kind; FINAL requires its capability |
| `workerlet_worker_channel_close_bytes(w, channel_id, kind, code, reason, reason_size)` | host->worker | counted UTF-8, including permitted embedded NUL; input copied |
| `workerlet_worker_dial_accept_http(w, dial_id, channel_id, max_message_bytes, response)` | host->worker | FETCH_UPGRADE response metadata and an ordinary HTTP fallback body, not constructor-WebSocket ACCEPT |

Upgrade reservation followed by either begin-request variant is bodyless and
already ended: do not send a request body or call `end_request` again for that
handshake. A non-101 reply releases the reservation.

With CONFIRM, ACCEPT is provisional until `ACK_DIAL_RESULT` is pumped; no DATA
may be sent before that barrier. Stop the channel producer and drain/cancel its
I/O before acknowledging CANCEL or transport close. A queue refusal consumes no
state; retry only through the normal writable/control-priority pump, not by
repeating business/deployment requests. Pending-dial confirmation uses channel
ID zero plus its nonzero dial ID; assigned channels use the reverse.

Events arrive on the ordinary pump as `WORKERLET_EVENT_CHANNEL_DIAL`,
`_DATA`, `_CREDIT`, `_HALF_CLOSE`, `_CLOSE`, `_CANCEL`, `_ACK`, and
`WORKERLET_EVENT_CONNECTION_LIFETIME` (when `WORKERLET_PROTOCOL_CAP_CONNECTION_LIFETIME`
is negotiated); the `workerlet_event` layout itself is unchanged. Decode channel events with
`workerlet_channel_event_decode(event, &out, caller_size)` (two-way size
negotiation, `WORKERLET_CHANNEL_EVENT_VERSION 1`): `message`/`url`/
`diagnostic` point INTO the event payload — borrowed, valid until the
next `workerlet_worker_next_event` on the same worker; ids, credit, and
close codes are decoded copies.

READY adaptation: the client splits and strips the v4 capability tail
itself, so `WORKERLET_EVENT_READY.payload` is the
compatibility/proof bytes; the negotiated state (wire version, both
bitsets, effective intersection) is read from
`workerlet_worker_get_protocol_info`, never by parsing the tail by hand.

Queued frames are NOT auto-flushed: call `workerlet_worker_flush` after
queueing (or in the pump loop) as the existing API contract requires.

## Module Worker tail lifecycle ABI (`WORKERLET_PROTOCOL_CAP_MODULE_WORKER`)

> Requires a matching SDK and Worker negotiating `WORKERLET_PROTOCOL_DESCRIPTOR_VERSION_2`.

When `WORKERLET_PROTOCOL_CAP_MODULE_WORKER` is negotiated, the worker emits
`WORKERLET_EVENT_TAIL_LIFECYCLE` (`20`) on the ordinary `workerlet_worker_next_event()`
pump whenever an invocation with registered `ctx.waitUntil()` promises transitions
into or out of its post-response tail phase:

- `event.request_id`: the root non-zero `request_id`;
- `event.status`: one of `WORKERLET_TAIL_EVENT_ENTERED` (`1`),
  `WORKERLET_TAIL_EVENT_COMPLETED` (`2`), `WORKERLET_TAIL_EVENT_TIMED_OUT` (`3`), or
  `WORKERLET_TAIL_EVENT_CANCELLED` (`4`);
- `event.flags`: `0`; `event.credit`: `active_tails_total` across the worker;
- decode the 16-byte payload into value copies with
  `workerlet_tail_lifecycle_decode(&event, &out, sizeof(out))`
  (`WORKERLET_TAIL_LIFECYCLE_VERSION == 1u`, two-way size negotiation, no borrowed
  pointers in `workerlet_tail_lifecycle`).

## Cross-platform strict sandbox and zero-dependency bytecode compile ABI

The current `WORKERLET_ABI_VERSION == 8` covers all three platforms.

- **Cross-platform strict sandbox feature bits (`WORKERLET_SANDBOX_FEATURE_*`):**
  `WORKERLET_EVENT_READY.flags` reports active kernel isolation features across
  all three operating systems (`WORKERLET_SANDBOX_FEATURE_ALL == 0x3FFFu`):
  - Linux (`WORKERLET_SANDBOX_FEATURE_STRICT_BASE == 0x000Fu`): `RLIMITS | NO_NEW_PRIVS | LANDLOCK | SECCOMP`.
  - macOS (`WORKERLET_SANDBOX_FEATURE_DARWIN_STRICT_BASE == 0x0403u`): `RLIMITS | NO_NEW_PRIVS | SEATBELT` (`1u << 10`; `NO_NEW_PRIVS` omitted when inspector or sanitizers are active).
  - Windows (`WORKERLET_SANDBOX_FEATURE_WINDOWS_STRICT_BASE == 0x3800u`): `JOB_OBJECT` (`1u << 11`) `| RESTRICTED_TOKEN` (`1u << 12`) `| MITIGATIONS` (`1u << 13`), plus `RLIMITS` whenever `process_memory_limit != 0`.
  - `WORKERLET_SANDBOX_FEATURE_PLATFORM_STRICT_BASE` resolves at compile time to the host platform's mandatory baseline bitmask, and `workerlet_worker_next_event()` verifies `READY` flags automatically against the worker's required feature set.
- **Non-wire spawn flags (`workerlet_protocol_options.spawn_flags`, `uint16_t`):**
  Zero-initialized by `workerlet_protocol_options_init()`. Setting
  `WORKERLET_SPAWN_FLAG_WIN32_USER_FS` (`1u << 0`) instructs the Windows strict
  launcher to retain the `CurrentUser` SID at Low Integrity (`S-1-16-4096`)
  when an explicitly granted `workerlet:fs` or Binding path requires user-owned
  read access; unknown bits fail closed with `WORKERLET_INVALID_ARGUMENT`.
- **Sandboxed bytecode compilation and immutable source handles:**
  - `workerlet_compile_options_init(&options, sizeof(options))` initializes a
    `workerlet_compile_options` (`WORKERLET_COMPILE_OPTIONS_VERSION == 1u`) with
    `worker_path`, `source_name`, `strict_sandbox`, and `timeout_ms`.
    Strict mode defaults to on. A zero timeout selects 10 seconds. One deadline
    covers pipe I/O and process exit, even if the compiler closes all its pipes
    early. On timeout the runtime terminates and reaps the child, returns
    `WORKERLET_CHILD_ERROR` and leaves the output empty.
  - `workerlet_compile_module_bytecode(&options, source, source_size, &result)`
    compiles a JS module (`1..16777216` bytes) into trusted QuickJS bytecode in
    a short-lived pure-compute sandboxed subprocess (`--compile-module`) and
    returns `WORKERLET_OK`, `WORKERLET_INVALID_ARGUMENT`, `WORKERLET_CHILD_ERROR` (with
    diagnostic detail in `workerlet_last_error()`), `WORKERLET_SYSTEM_ERROR`, or
    `WORKERLET_OUT_OF_MEMORY`. Free `result.data` with
    `workerlet_compile_result_free(&result)`.
  - `workerlet_immutable_source_create(source, source_size, &handle)` creates a
    platform-native read-only shared source descriptor (sealed `memfd` on
    Linux, unlinked `O_RDONLY` temp file on macOS, `FILE_MAP_READ` section
    handle on Windows) suitable for `options.borrowed_source_handle`; close it
    with `workerlet_immutable_source_close(handle)`.

## Launch checklist

- Pin hashes for the worker, library, bundle, capability manifest, and build metadata;
- Verify READY, sandbox flags, application health requests, and maximum body/headers;
- Verify request/response credit, slow clients, SSE, cancellation, and gateway shutdown;
- Verify worker crash, protocol errors, soft/hard timeout, and replacement policy;
- Observe the worker PID's cgroup memory/CPU/PID limits separately from gateway resources;
- Keep release evidence for ABI v8 consumer builds, full Release tests, and delegated sandbox.

## Minimal configuration example

```c
workerlet_worker_config config;
workerlet_worker_config_init(&config);
config.worker_path = "/path/to/workerlet-core";
config.request_timeout_ms = 1000;

workerlet_worker *worker = NULL;
workerlet_result result = workerlet_worker_spawn_ex(&config, NULL, &worker);
if (result != WORKERLET_OK) {
    /* Log workerlet_result_string(result); this startup failed. */
}
```

Production integration must also handle `WOULD_BLOCK`, all event types, stream credit,
cancellation, worker replacement, and host process shutdown. The full symbols and field
comments are defined by the public header.
