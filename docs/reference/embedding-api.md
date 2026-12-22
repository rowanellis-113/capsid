# Host Embedding and Integration Specification

> The v0.6.1 SDK uses ABI v8, FetchRPC v4, Build Info v2, Capability Policy v2, and Protocol Descriptor v3 (`CAPSID_PROTOCOL_DESCRIPTOR_VERSION_3` adding optional read-only `borrowed_source_handle`/`borrowed_source_size` atop `CAPSID_PROTOCOL_DESCRIPTOR_VERSION_2`, `CAPSID_PROTOCOL_CAP_MODULE_WORKER`, `CAPSID_EVENT_TAIL_LIFECYCLE`, `capsid_tail_lifecycle_decode`). [Release status](release-status.md)

> The `v0.6.2` development tree adds the [sandboxed compilation API](#zero-dependency-sandboxed-bytecode-compilation-and-borrowed-source) and single-binary embedding. These additions require matching headers, runtime and worker from that tree. The published `v0.6.1` SDK lacks these symbols.

This document is for gateways, servers, worker pools, and other embedders that link
`libcapsid_runtime.a` directly. It combines the embedding interface (C ABI) with the
integration specification (threading/event loop/backpressure/ABI upgrades).

- The public interface is authoritative in [`include/capsid/runtime.h`](../../include/capsid/runtime.h);
  the full symbols and field comments are defined by the public header.
- The current `CAPSID_ABI_VERSION == 8`; every config structure must be initialized
  with the corresponding `*_init()` first. Do not zero-fill by hand or guess the
  structure size.
- Capsid Runtime only provides isolated workers and the C ABI; it does not implement
  HTTP listening, scheduling, retries, or application rollout for the host.

## Lifecycle

A typical host flow is:

1. After `capsid_worker_config_init()`, fill in `worker_path`, resource, and security policy;
2. `capsid_worker_spawn_ex()` creates a worker (it synchronously validates and deep-copies
   all nested config strings, rules, and policies; after it returns, the host may free
   the original config memory; changing policy requires creating a new worker);
3. `capsid_worker_load_bundle()` or `capsid_worker_load_bundle_named()` loads a source bundle;
4. On the current POSIX ABI, connect `capsid_worker_fd()` into the host event loop;
5. Write request headers/body/end and replenish bidirectional credit as events arrive;
6. Keep calling `capsid_worker_next_event()` to consume response, log, audit, and exit events;
7. After `capsid_worker_shutdown()`, continue draining, and finally call `capsid_worker_destroy()`.

After creation, the bundle must be sent first, then the host waits for
`CAPSID_EVENT_READY`; no requests may be sent before READY.

### Protocol selection (`capsid_worker_spawn_ex`)

The default spawn uses FetchRPC v4 with zero channel capabilities. To enable channels, pass an initialized options descriptor to `capsid_worker_spawn_ex()`.

```c
capsid_protocol_options options;
capsid_result r = capsid_protocol_options_init(&options, sizeof(options));
/* Check r before proceeding; config was initialized separately. */
options.wire_version = 4;
options.capabilities = CAPSID_PROTOCOL_CAP_DUPLEX_CHANNEL |
    CAPSID_PROTOCOL_CAP_UPGRADE |
    CAPSID_PROTOCOL_CAP_CHANNEL_LAYOUT_A2 |
    CAPSID_PROTOCOL_CAP_CHANNEL_CONFIRM |
    CAPSID_PROTOCOL_CAP_CHANNEL_CLOSE_FINAL;
capsid_worker *worker = NULL;
r = capsid_worker_spawn_ex(&config, &options, &worker);
/* after READY: */
capsid_protocol_info info;
capsid_worker_get_protocol_info(worker, &info, sizeof(info));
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
negotiation: `capsid_protocol_options_init` records the caller's buffer
size and writes at most that many bytes, and `spawn_ex` reads only the
fields that size covers. `capsid_worker_get_protocol_info` returns
`CAPSID_WOULD_BLOCK` until READY, then reports the wire version, both
sides' capability bitsets, and their conjunction.

**Module Worker negotiation (`CAPSID_PROTOCOL_CAP_MODULE_WORKER`):** To negotiate the Native Module
Worker contract (`fetch(request, env, ctx)`, `ctx.waitUntil()`,
`kTailLifecycle = 32`, `kOwnerTailTask = 5` channels when combined with duplex
channels, and `capsid_capability_policy.env_entries` injection without requiring
`"capsid:env"` in `allowed_modules` while still requiring
`CAPSID_PERMISSION_ENV` allow rules), set `options.descriptor_version` to
`CAPSID_PROTOCOL_DESCRIPTOR_VERSION_2` (`2u`), set
`CAPSID_PROTOCOL_CAP_MODULE_WORKER` (`1u << 9`, `512u`), and ensure
`config.max_queued_bytes >= 4096` (existing HTTP-only / `capsid/app-v2` embedders
may keep `descriptor_version == 1` as shown in the snippet above):

- `options.module_worker` may be `NULL` (selecting wire defaults:
  `tail_timeout_ms = 30000`, `max_active_tails` derived from `max_inflight`, and
  `0` explicit Binding aliases) or point to a `capsid_module_worker_options`
  initialized with `CAPSID_MODULE_WORKER_OPTIONS_VERSION` (`1u`), configuring
  `tail_timeout_ms` (`0..30000`; `0` disables tail extension),
  `max_active_tails` (`<= 1024`; `0` derives from `max_inflight`), and up to `64`
  `capsid_binding_env_entry` alias pairs (`binding_id` → `env_name`, encoded
  `kHello` Module Worker extension body `<= 8192` bytes).
- Passing `CAPSID_PROTOCOL_CAP_MODULE_WORKER` under `descriptor_version == 1` or
  passing a non-`NULL` `options.module_worker` without
  `CAPSID_PROTOCOL_CAP_MODULE_WORKER` returns `CAPSID_INVALID_ARGUMENT`.

**Node.js compatibility and Service Worker syntax (`CAPSID_PROTOCOL_CAP_NODEJS_COMPAT`, `CAPSID_PROTOCOL_CAP_SERVICE_WORKER`):** Both opt-in flags require `options.descriptor_version >= CAPSID_PROTOCOL_DESCRIPTOR_VERSION_2` (`2u` or `3u`) and apply strictly to the User Runtime (never to Trusted Binding Runtimes):

- `CAPSID_PROTOCOL_CAP_NODEJS_COMPAT` (`1u << 11`, `2048u`): installs `Buffer` (`BUF-ISO-01` zero-filled), `process` (`ENV-ISO-01` request-local COW `process.env` backed by authorized `env_entries`, `NEXTTICK-01` budgeted `process.nextTick`, and `process.getBuiltinModule()`), `global`, `setImmediate`/`clearImmediate`, and lazy `.rodata` resolution for 30 supported `node:*` / bare built-in modules. Allows `env_entries` injection without requiring `"capsid:env"` in `allowed_modules`.
- `CAPSID_PROTOCOL_CAP_SERVICE_WORKER` (`1u << 12`, `4096u`): installs the `FetchEvent` class, `addEventListener("fetch", ...)` dispatch via trusted DOM events (`isTrusted === true`), and non-enumerable read-only global Binding facades (failing closed on collision with existing globals). Requires `CAPSID_PROTOCOL_CAP_MODULE_WORKER` (`1u << 9`); passing `CAPSID_PROTOCOL_CAP_SERVICE_WORKER` without `CAPSID_PROTOCOL_CAP_MODULE_WORKER` returns `CAPSID_INVALID_ARGUMENT`.

**Borrowed read-only source mapping (`CAPSID_PROTOCOL_DESCRIPTOR_VERSION_3`):** When loading trusted bytecode compiled with `JS_WRITE_OBJ_SOURCE_OFFSETS`, an embedder can share a single immutable read-only OS source mapping across an entire worker pool instead of duplicating source strings inside each worker's `.qjsb` payload or heap:

- Set `options.descriptor_version` to `CAPSID_PROTOCOL_DESCRIPTOR_VERSION_3` (`3u`; `capsid_protocol_options_init(&options, sizeof(options))` initializes `borrowed_source_handle = -1` and `borrowed_source_size = 0`, leaving borrowed source disabled by default). When combining Module Worker options with borrowed source, keep `descriptor_version == CAPSID_PROTOCOL_DESCRIPTOR_VERSION_3` (`>= 2u`).
- Supply an immutable read-only OS descriptor in `options.borrowed_source_handle` and its exact byte length (`1..16777216`, `<= 16 MiB`) in `options.borrowed_source_size`:
  - **POSIX (Linux / macOS):** an `O_RDONLY` regular-file or sealed `memfd` file descriptor whose `fstat()` byte size equals `borrowed_source_size` (writable descriptors are rejected).
  - **Windows:** a `FILE_MAP_READ` file-mapping section `HANDLE` (`int64_t`) duplicated without write access covering at least `borrowed_source_size` bytes.
- Validation fails closed with `CAPSID_INVALID_ARGUMENT` (or startup handshake rejection) on any invalid combination (`borrowed_source_handle < -1`, `borrowed_source_handle == -1` with `borrowed_source_size != 0`, `borrowed_source_handle >= 0` with `borrowed_source_size == 0` or `> 16 MiB`, writable FD, or `fstat` size mismatch). During startup, `capsid-worker` maps the source strictly read-only (`PROT_READ` / `FILE_MAP_READ`), closes the inherited descriptor immediately before user module evaluation, and resolves `Function.prototype.toString()` slices directly against the shared read-only mapping.

### Trusted bytecode

`capsid_worker_load_trusted_bytecode_named()` can skip source parsing and load module
bytecode generated by an identical Capsid/QuickJS build (optionally paired with `CAPSID_PROTOCOL_DESCRIPTOR_VERSION_3` borrowed read-only source handles when the bytecode was emitted with `JS_WRITE_OBJ_SOURCE_OFFSETS`). It is an optional optimization
for host build pipelines, not an application upload format.

QuickJS bytecode is not guaranteed compatible across versions, compiler options, or
architectures, and the deserializer is not a security boundary. Corrupted, mismatched,
or attacker-controlled bytes can cause memory corruption; therefore only host-generated
artifacts with verified digests may be loaded, never tenant input. `source_name` must
also exactly match the module name embedded at compile time. Regular applications
continue to use the source bundle API.

## Threads and event loop

A `capsid_worker` may be driven by only one host thread at a time. Creating, writing
requests, reading events, cancelling, and destroying must all be serialized; if the
gateway has multiple I/O threads, pin each worker to an owner loop and deliver commands
to it through a thread-safe queue.

On the current POSIX ABI, `capsid_worker_fd()` returns a non-blocking Unix socket. The
host should:

1. listen for writable when there is data to send, and listen for readable at all times;
2. when writable, keep calling `capsid_worker_flush()` until `CAPSID_OK` or
   `CAPSID_WOULD_BLOCK`;
3. when readable, keep calling `capsid_worker_next_event()` until
   `CAPSID_WOULD_BLOCK`;
4. after receiving `CAPSID_CLOSED`, `CAPSID_PROTOCOL_ERROR`, or `CAPSID_EVENT_EXIT`,
   stop reusing that worker and replace it according to the application rollout policy.

Most I/O APIs may return `CAPSID_WOULD_BLOCK`; that is a normal backpressure signal,
not a worker fault or a reason to busy-loop retry. An operation that returns
`WOULD_BLOCK` does not commit half a logical frame.

Do not block on a shared reactor waiting for a single worker. Startup, requests, and
shutdown should all have host deadlines; the worker's built-in deadline is a second
boundary and does not replace the gateway deadline.

`capsid_worker_fd()` is the ABI v8 integration surface and should not be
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
timeout, or cancel completes (and, when `CAPSID_PROTOCOL_CAP_MODULE_WORKER` is
negotiated, until any pending wire cancellation drains and any entered
`CAPSID_EVENT_TAIL_LIFECYCLE` window reaches its terminal tail event). The request order is:

```text
begin_request
  → after REQUEST_CREDIT, write_request (may repeat)
  → end_request
  → RESPONSE_HEAD / RESPONSE_BODY / RESPONSE_END
```

1. Call `capsid_worker_begin_request()`;
2. Call `capsid_worker_write_request()` only within the credit granted by
   `CAPSID_EVENT_REQUEST_CREDIT`;
3. Call `capsid_worker_end_request()`.

Response body is also credit-controlled. After the host consumes or successfully
forwards a chunk of `CAPSID_EVENT_RESPONSE_BODY`, it returns the corresponding bytes
with `capsid_worker_grant_response_credit()`. Do not grant credit in advance based on
expected consumption; otherwise a slow downstream client shifts memory pressure onto
the host. Credit is isolated per request ID; a global queue budget cannot replace
per-request backpressure.

Events for each request ID arrive in the order response head → zero or more body →
response end, or error/timeout. Different request IDs may interleave, so the host must
keep independent state per ID.

Cancellation uses `capsid_worker_cancel()`; repeated cancellation is idempotent.
Cancellation propagates to the handler, upload body, response backpressure, and egress
fetch. Legitimate frames already in flight from an old request may still need draining,
so the host should not immediately reuse the request ID; under
`CAPSID_PROTOCOL_CAP_MODULE_WORKER`, reusing a `request_id` while it remains in
active requests, pending wire cancel drain, or an active tail lifecycle returns
`CAPSID_INVALID_ARGUMENT`, and `CAPSID_EVENT_TAIL_LIFECYCLE` frames are never
dropped by an HTTP `capsid_worker_cancel()`.

## Event and memory lifetime

`capsid_event.payload` and the views obtained from the following functions point to
runtime-owned event buffers:

- `capsid_response_header_at()`;
- `capsid_response_status_text()`;
- `capsid_audit_record_decode()`.

These views are guaranteed valid only until the next `capsid_worker_next_event()` call
on the same worker. They must be copied before crossing callbacks, threads, async
writes, or queueing; do not store raw pointers. Response headers should be decoded with
the count/iterator API to preserve the distinct values and order of multiple
`Set-Cookie` headers. Memory metrics decode and `capsid_tail_lifecycle_decode()`
copy numeric values and do not retain the payload view.

Inputs that the host supplies to `begin_request`, bundle, and policy are also managed at
the call boundary except where the documentation explicitly says they are copied
synchronously; the safest rule is to keep them valid until the call returns.

The host must keep draining `CAPSID_EVENT_LOG` and `CAPSID_EVENT_AUDIT`. They are
bounded channels and cannot replace an unbounded log queue. A worker should be destroyed
and replaced after `CAPSID_EVENT_EXIT`, a protocol error, or a synchronous CPU timeout.

## SSE, streaming, and no-buffer

Capsid does not treat SSE as a special protocol: it is a long-lived response body
stream. The host should forward headers immediately after receiving the response head
and write each body frame downstream; do not wait for response end to aggregate. For
`text/event-stream`, responses without `Content-Length`, or explicitly streaming routes:

- Disable proxy-layer automatic response buffering and whole-response compression buffering;
- Return worker credit only after the downstream write completes;
- Cancel immediately on client disconnect;
- Set host limits for total connections, per-connection idle time, and unacknowledged bytes;
- If the gateway protocol requires flushing, flush on event boundaries or a
  product-defined throttling policy; do not rely on empty frames.

Capsid does not generate proxy-specific headers such as `X-Accel-Buffering`. Whether to
set, delete, or interpret those headers is host/deployment policy.

## Errors, cancellation, and shutdown

`CAPSID_EVENT_ERROR` is either a request-level error (request ID non-zero) or a
worker-level error (ID zero); `CAPSID_EVENT_REQUEST_TIMEOUT` indicates a worker soft
deadline; `CAPSID_EVENT_EXIT` indicates child process termination. The host must
distinguish all three from application HTTP 5xx responses and must not disguise
protocol/isolation failures as application responses.

Call `capsid_worker_cancel()` on downstream cancellation, host deadline, or request body
read failure. After cancel, discard late events for that ID but keep driving the socket
until the runtime finishes internal cleanup. Do not reuse a cancelled ID.

Graceful shutdown starts by removing the worker from scheduling, waits for inflight to
reach zero, then calls `capsid_worker_shutdown()` and continues flush/read. If the
worker has not exited by the host shutdown deadline, call `capsid_worker_terminate()`,
and always finish with `capsid_worker_destroy()`. destroy is abortive cleanup and must
not happen in an async callback that still holds a payload view.

## Timeouts and destruction

`request_timeout_ms` produces `CAPSID_EVENT_REQUEST_TIMEOUT`:

- An async hang only cancels the corresponding request; the worker can continue to be used;
- After the QuickJS interrupt breaks a synchronous CPU dead loop, the worker is
  considered disposable.

The host watchdog runs when `capsid_worker_next_event()` reads an empty IPC channel.
When the caller keeps polling across the request deadline, the existing deadline
plus 250 ms remains the hard backstop. If the first overdue empty read occurs
after that backstop, one 250 ms interval lets queued timeout terminals drain.
Later calls retain that same interval. An unresponsive process is terminated at
the next empty-read check after the interval ends. Keep flushing and reading so
request cancellation and cleanup can complete.

`capsid_worker_destroy()` is a bounded reclamation path. POSIX teardown can
escalate through SIGTERM/SIGKILL; Windows uses its native process termination
path, not POSIX signal semantics. The Host must not rely on the bundle exiting
on its own, and a forced destroy is not proof of graceful application shutdown.

## Network and security configuration

When `config.capability_policy == NULL`, `config.egress_policy == NULL` denies all
outbound Fetch, `EventSource`, and `WebSocket` requests by default. When
`config.capability_policy != NULL`, `capsid_capability_policy.net_policy` is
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

## Zero-dependency embedding and single-binary self-spawn (`v0.6.2+`)

External C/C++ embedders can build Capsid with **zero external dependencies** (no Boost, OpenSSL, c-ares, or Jansson):

```bash
cmake -S . -B build-embed -G Ninja \
  -DCAPSID_BUILD_HOST=OFF \
  -DCAPSID_BUILD_BYTECODE_COMPILER=OFF \
  -DBUILD_TESTING=OFF
cmake --build build-embed
cmake --install build-embed --prefix /path/to/prefix
```

Two integration topologies are supported:

1. **Sidecar worker (installed SDK):** link `Capsid::capsid_runtime` (a single self-contained static archive) and point `config.worker_path` at the installed `capsid-worker` binary.
2. **Single-binary self-spawn (in-tree CMake)** uses `target_link_libraries(my_host PRIVATE capsid::runtime Capsid::capsid_worker_core)`. Include [`<capsid/worker_embed.h>`](../../include/capsid/worker_embed.h) and dispatch worker invocations at the start of `main()`.

```c
#include <capsid/runtime.h>
#include <capsid/worker_embed.h>

int main(int argc, char **argv) {
    if (capsid_is_worker_cli(argc, argv)) {
        return capsid_worker_cli_main(argc, argv);
    }
    /* Normal host application; pass argv[0] as config.worker_path. */
}
```

### Zero-dependency sandboxed bytecode compilation and borrowed source

`Capsid::capsid_runtime` exposes a self-contained C API (no OpenSSL/Boost required) to compile ES module source inside a pure-compute OS-sandboxed `--compile-module --strict-sandbox` child and create an immutable read-only OS source handle for `CAPSID_PROTOCOL_DESCRIPTOR_VERSION_3`:

- `capsid_compile_options_init(&opts, sizeof(opts))`
- `capsid_compile_module_bytecode(&opts, src, src_len, &result)` / `capsid_compile_result_free(&result)`
- `capsid_immutable_source_create(src, src_len, &handle)` / `capsid_immutable_source_close(handle)`

### Cross-platform strict sandbox and automatic READY proof verification

- Setting `config.strict_sandbox = 1` installs the worker-sunk strict sandbox on Linux (`CAPSID_SANDBOX_FEATURE_STRICT_BASE`), macOS (`CAPSID_SANDBOX_FEATURE_DARWIN_STRICT_BASE`), and Windows (`CAPSID_SANDBOX_FEATURE_WINDOWS_STRICT_BASE`), exposed portably via `CAPSID_SANDBOX_FEATURE_PLATFORM_STRICT_BASE`.
- `capsid_protocol_options.spawn_flags` carries non-wire spawner hints (`CAPSID_SPAWN_FLAG_WIN32_USER_FS` opts a Windows strict worker into `CurrentUser` read access when an app explicitly grants `%USERPROFILE%` `capsid:fs` paths). Unknown bits return `CAPSID_INVALID_ARGUMENT`.
- `capsid_worker_next_event()` automatically verifies `CAPSID_EVENT_READY.flags`, the 71-byte `CAPSID_BUILD_COMPATIBILITY_ID`, and (when Bindings are present) the full `WorkerReadyProof`, returning `CAPSID_PROTOCOL_ERROR` on mismatch. See [Worker-sunk cross-platform strict sandbox](../design/runtime/worker-sunk-cross-platform-sandbox.md).

## Sandbox and resource responsibilities

JavaScript cannot enlarge permissions. The host is responsible for constructing
capability, egress, cgroup, namespace, and file path policies, and for verifying the
actually installed sandbox features in the READY flags. Production Linux should use a
strict sandbox and controlled cgroup; benchmark data without strict mode must not be
presented as production isolation evidence.

`capsid_worker_request_memory_metrics()` is a diagnostic interface that walks the
QuickJS heap. It is not regular telemetry, is not on the request hot path, and is
not exposed to JavaScript. If cancellation reclamation is already queued, the
reply waits for that ordinary reclaim boundary; this does not force GC or turn
heap counters into process memory. Read RSS/PSS from the owned worker/service
forest rather than measuring only the gateway or spreading one gateway's memory
across every worker.

## ABI version policy

Build embedders with the ABI v8 header and library and deploy a matching worker. The runtime requires a full, initialized Build Info v2 descriptor and Capability Policy v2 descriptor when supplied. A rejected descriptor returns `CAPSID_INVALID_ARGUMENT`. The protocol-options and event-view APIs document their caller-size bounds separately.

## Channel ABI (FetchRPC v4 A2, frozen 2026-10-12)

Channel operations require `capsid_worker_spawn_ex` at wire version 4
with the negotiated `CAPSID_PROTOCOL_CAP_DUPLEX_CHANNEL |
CAPSID_PROTOCOL_CAP_CHANNEL_LAYOUT_A2` bits; on connections without
them every entry point answers `CAPSID_PROTOCOL_ERROR`.

| entry point | direction | notes |
| --- | --- | --- |
| `capsid_worker_upgrade_begin(w, request_id, channel_id, max_message_bytes)` | host->worker | reserves the pending channel; the next bodyless request carries its Upgrade head; the first-party Host wiring is implemented |
| `capsid_worker_dial_accept(w, dial_id, channel_id, max_message_bytes, selected_protocol)` | host->worker | assigns the id; wire-validated through the registry before queueing |
| `capsid_worker_dial_reject(w, dial_id, reason_code, diagnostic)` | host->worker | reason codes 0..9 (contract 3.2 table) |
| `capsid_worker_channel_send(w, channel_id, data, size, flags)` | host->worker | fragment flags `CAPSID_CHANNEL_FLAG_{START,END,TEXT}`; bytes are copied before return |
| `capsid_worker_channel_grant(w, channel_id, credit)` | host->worker | additive credit for the worker's send direction |
| `capsid_worker_channel_half_close(w, channel_id)` | host->worker | requires the `CAPSID_PROTOCOL_CAP_HALF_CLOSE` bit |
| `capsid_worker_channel_close(w, channel_id, code, reason)` | host->worker | code/reason follow the contract close matrix (reason <= 123 bytes) |
| `capsid_worker_channel_cancel(w, channel_id, reason)` | host->worker | terminal; reason `CAPSID_CANCEL_REASON_*` |
| `capsid_worker_channel_confirm(w, channel_id, dial_id, kind)` | host->worker | acknowledge dial result, cancelled pending dial or drained transport according to the CONFIRM contract |
| `capsid_worker_channel_close_ex(w, channel_id, kind, code, reason)` | host->worker | explicit initiated/observed/transport/final kind; FINAL requires its capability |
| `capsid_worker_channel_close_bytes(w, channel_id, kind, code, reason, reason_size)` | host->worker | counted UTF-8, including permitted embedded NUL; input copied |
| `capsid_worker_dial_accept_http(w, dial_id, channel_id, max_message_bytes, response)` | host->worker | FETCH_UPGRADE response metadata and an ordinary HTTP fallback body, not constructor-WebSocket ACCEPT |

Upgrade reservation followed by either begin-request variant is bodyless and
already ended: do not send a request body or call `end_request` again for that
handshake. A non-101 reply releases the reservation.

With CONFIRM, ACCEPT is provisional until `ACK_DIAL_RESULT` is pumped; no DATA
may be sent before that barrier. Stop the channel producer and drain/cancel its
I/O before acknowledging CANCEL or transport close. A queue refusal consumes no
state; retry only through the normal writable/control-priority pump, not by
repeating business/deployment requests. Pending-dial confirmation uses channel
ID zero plus its nonzero dial ID; assigned channels use the reverse.

Events arrive on the ordinary pump as `CAPSID_EVENT_CHANNEL_DIAL`,
`_DATA`, `_CREDIT`, `_HALF_CLOSE`, `_CLOSE`, `_CANCEL`, `_ACK`, and
`CAPSID_EVENT_CONNECTION_LIFETIME` (when `CAPSID_PROTOCOL_CAP_CONNECTION_LIFETIME`
is negotiated); the `capsid_event` layout itself is unchanged. Decode channel events with
`capsid_channel_event_decode(event, &out, caller_size)` (two-way size
negotiation, `CAPSID_CHANNEL_EVENT_VERSION 1`): `message`/`url`/
`diagnostic` point INTO the event payload — borrowed, valid until the
next `capsid_worker_next_event` on the same worker; ids, credit, and
close codes are decoded copies.

READY adaptation: the client splits and strips the v4 capability tail
itself, so `CAPSID_EVENT_READY.payload` is the
compatibility/proof bytes; the negotiated state (wire version, both
bitsets, effective intersection) is read from
`capsid_worker_get_protocol_info`, never by parsing the tail by hand.

Queued frames are NOT auto-flushed: call `capsid_worker_flush` after
queueing (or in the pump loop) as the existing API contract requires.

## Module Worker tail lifecycle ABI (`CAPSID_PROTOCOL_CAP_MODULE_WORKER`)

> Requires a matching `v0.6.1` (`v0.5.0+`) SDK and Worker negotiating `CAPSID_PROTOCOL_DESCRIPTOR_VERSION_2`.

When `CAPSID_PROTOCOL_CAP_MODULE_WORKER` is negotiated, the worker emits
`CAPSID_EVENT_TAIL_LIFECYCLE` (`20`) on the ordinary `capsid_worker_next_event()`
pump whenever an invocation with registered `ctx.waitUntil()` promises transitions
into or out of its post-response tail phase:

- `event.request_id`: the root non-zero `request_id`;
- `event.status`: one of `CAPSID_TAIL_EVENT_ENTERED` (`1`),
  `CAPSID_TAIL_EVENT_COMPLETED` (`2`), `CAPSID_TAIL_EVENT_TIMED_OUT` (`3`), or
  `CAPSID_TAIL_EVENT_CANCELLED` (`4`);
- `event.flags`: `0`; `event.credit`: `active_tails_total` across the worker;
- decode the 16-byte payload into value copies with
  `capsid_tail_lifecycle_decode(&event, &out, sizeof(out))`
  (`CAPSID_TAIL_LIFECYCLE_VERSION == 1u`, two-way size negotiation, no borrowed
  pointers in `capsid_tail_lifecycle`).

## Cross-platform strict sandbox and zero-dependency bytecode compile ABI

The following APIs first appear in the `v0.6.2` tree and preserve `CAPSID_ABI_VERSION == 8` binary compatibility.

- **Cross-platform strict sandbox feature bits (`CAPSID_SANDBOX_FEATURE_*`):**
  `CAPSID_EVENT_READY.flags` reports active kernel isolation features across
  all three operating systems (`CAPSID_SANDBOX_FEATURE_ALL == 0x3FFFu`):
  - Linux (`CAPSID_SANDBOX_FEATURE_STRICT_BASE == 0x000Fu`): `RLIMITS | NO_NEW_PRIVS | LANDLOCK | SECCOMP`.
  - macOS (`CAPSID_SANDBOX_FEATURE_DARWIN_STRICT_BASE == 0x0403u`): `RLIMITS | NO_NEW_PRIVS | SEATBELT` (`1u << 10`; `NO_NEW_PRIVS` omitted when inspector or sanitizers are active).
  - Windows (`CAPSID_SANDBOX_FEATURE_WINDOWS_STRICT_BASE == 0x3800u`): `JOB_OBJECT` (`1u << 11`) `| RESTRICTED_TOKEN` (`1u << 12`) `| MITIGATIONS` (`1u << 13`), plus `RLIMITS` whenever `process_memory_limit != 0`.
  - `CAPSID_SANDBOX_FEATURE_PLATFORM_STRICT_BASE` resolves at compile time to the host platform's mandatory baseline bitmask, and `capsid_worker_next_event()` verifies `READY` flags automatically against the worker's required feature set.
- **Non-wire spawn flags (`capsid_protocol_options.spawn_flags`, `uint16_t`):**
  Zero-initialized by `capsid_protocol_options_init()`. Setting
  `CAPSID_SPAWN_FLAG_WIN32_USER_FS` (`1u << 0`) instructs the Windows strict
  launcher to retain the `CurrentUser` SID at Low Integrity (`S-1-16-4096`)
  when an explicitly granted `capsid:fs` or Binding path requires user-owned
  read access; unknown bits fail closed with `CAPSID_INVALID_ARGUMENT`.
- **Sandboxed bytecode compilation and immutable source handles:**
  - `capsid_compile_options_init(&options, sizeof(options))` initializes a
    `capsid_compile_options` (`CAPSID_COMPILE_OPTIONS_VERSION == 1u`) with
    `worker_path`, `source_name`, `strict_sandbox`, and `timeout_ms`.
    Strict mode defaults to on. A zero timeout selects 10 seconds. One deadline
    covers pipe I/O and process exit, even if the compiler closes all its pipes
    early. On timeout the runtime terminates and reaps the child, returns
    `CAPSID_CHILD_ERROR` and leaves the output empty.
  - `capsid_compile_module_bytecode(&options, source, source_size, &result)`
    compiles a JS module (`1..16777216` bytes) into trusted QuickJS bytecode in
    a short-lived pure-compute sandboxed subprocess (`--compile-module`) and
    returns `CAPSID_OK`, `CAPSID_INVALID_ARGUMENT`, `CAPSID_CHILD_ERROR` (with
    diagnostic detail in `capsid_last_error()`), `CAPSID_SYSTEM_ERROR`, or
    `CAPSID_OUT_OF_MEMORY`. Free `result.data` with
    `capsid_compile_result_free(&result)`.
  - `capsid_immutable_source_create(source, source_size, &handle)` creates a
    platform-native read-only shared source descriptor (sealed `memfd` on
    Linux, unlinked `O_RDONLY` temp file on macOS, `FILE_MAP_READ` section
    handle on Windows) suitable for `options.borrowed_source_handle`; close it
    with `capsid_immutable_source_close(handle)`.

## Launch checklist

- Pin hashes for the worker, library, bundle, capability manifest, and build metadata;
- Verify READY, sandbox flags, application health requests, and maximum body/headers;
- Verify request/response credit, slow clients, SSE, cancellation, and gateway shutdown;
- Verify worker crash, protocol errors, soft/hard timeout, and replacement policy;
- Observe the worker PID's cgroup memory/CPU/PID limits separately from gateway resources;
- Keep release evidence for ABI v8 consumer builds, full Release tests, and delegated sandbox.

## Minimal configuration example

```c
capsid_worker_config config;
capsid_worker_config_init(&config);
config.worker_path = "/path/to/capsid-worker";
config.request_timeout_ms = 1000;

capsid_worker *worker = NULL;
capsid_result result = capsid_worker_spawn_ex(&config, NULL, &worker);
if (result != CAPSID_OK) {
    /* Log capsid_result_string(result); this startup failed. */
}
```

Production integration must also handle `WOULD_BLOCK`, all event types, stream credit,
cancellation, worker replacement, and host process shutdown. The full symbols and field
comments are defined by the public header.
