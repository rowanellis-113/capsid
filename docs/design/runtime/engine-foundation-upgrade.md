# JavaScript engine integration

workerlet v0.7 uses txiki.js v26.11.0 and QuickJS-Turbo v0.18.0-turbo.4.
[Runtime architecture](runtime-architecture.md#bytecode-and-first-use)
covers QBC v2, startup GC and the cost of first use.
[Build instructions](../../guides/build-from-source.md) cover the toolchain.

<a id="0-sign-off-baseline-and-design-principles"></a>

## How the build prepares the engine

1. Initialize the pinned submodules and install the locked JavaScript
   dependencies. Leave the vendor checkouts unchanged.
2. [PrepareTxiki.cmake](../../../cmake/PrepareTxiki.cmake) creates a private
   build tree, applies upstream dependency patches once and then applies
   the ordered [workerlet patches](../../../patches/txiki/).
3. Check the resulting inputs against the
   [upgrade baseline](../../data/txiki-upgrade-baseline.json).
   A changed patch, vendor revision or generated script needs a matching
   review of the prepared files and final binary.

A restricted build exposes only approved modules. Audit the linked
symbols with and without LTO. Keep the application, Binding and debugger
surfaces separate. A dependency compiled for a trusted Binding does not
automatically become an application import.

<a id="43-qjs-cdp-core-split-runtime-owned-hard-unwind-persistent-terminal-stop-integer-atom-diagnostics-and-jsjobentry-subscriber-guard"></a>

## Debugger and interruption

The Host owns the inspector endpoint. A debugger build links
`qjs-cdp-core` into the worker and sends CDP data over
[inspector frames](../debugger/single-worker-cdp.md#73-fetchrpc-wire-v4-normative-inspector-frame-specification-and-fixed-test-vectors).
A failed attach releases its session state. Detaching clears retained
heap IDs. Standard releases build with `WORKERLET_ENABLE_DEBUGGER=OFF`.

### Runtime-owned termination

- Initialize the runtime's error slots before publishing the first context.
  On allocation failure, unwind partial initialization without executing
  user JavaScript.
- Distinguish a Host interrupt from a JavaScript exception. Only the hard
  unwind path retires the owning operation. Other requests continue.
- Retire queued promise subscribers with their owner. A recycled token
  starts with a new generation and a cleared termination flag.
- During shutdown, stop business microtasks across later loop turns while
  native cleanup runs. A temporary job budget pause resumes on the next turn.

### Diagnostics

Record frame availability separately from line information. A stripped
frame can exist without a source position. Convert integer atoms to their
decimal names. Truncate a UTF-8 display prefix at a code point boundary
while computing length and digest across the complete source name.

## HTTP and streaming

The worker handles HTTP Fetch. The Host dials outbound WebSockets and
Upgrade channels. Both paths check the caller's effective egress policy.

### Connection reuse

Partition connection pools by caller policy and TLS configuration. Match
the destination authority and protocol before sharing a connection.
Recheck the policy at handoff. Different Bindings cannot reuse a connection
across policy boundaries.

### HTTP/2 stream cancellation

The first client stream to send HEADERS uses stream ID 1. A locally queued
stream does not consume that ID until it reaches the wire.

| State | Cancellation |
| --- | --- |
| HEADERS unsent | Detach locally. Leave stream ID 1 available to the first sender. |
| HEADERS sent | Queue one `RST_STREAM(CANCEL)` for that stream. Keep siblings active. |
| Already closed or reset queued | Complete local cleanup without a duplicate reset. |

### EventSource and body ownership

`new EventSource(url, init)` opens a connection in request scope.
`EventSource.from(stream)` consumes an existing stream. Finishing the
response, canceling the request or shutting down closes the source. The
decoder limits each event to 1 MiB even when total stream length is unlimited.

Public Request and Response objects use the native HTTP object slots.
The Fetch bridge extracts a vendor response's body stream once before
constructing the public object. Binding transfers follow the
[RPC ownership rules](../bindings/rpc-v2.md).

## Upgrade checks

| What changed | Permanent checks |
| --- | --- |
| Engine or bytecode layout | [Turbo integration](../../../tests/test_quickjs_turbo_integration.cc) and [bytecode values](../../../tests/test_quickjs_bytecode_values.cc) |
| Interrupt handling | [Hard unwind](../../../tests/test_quickjs_hard_unwind.cc) and [job context](../../../tests/test_quickjs_job_context.cc) |
| Debugger | [Session and snapshot checks](../debugger/single-worker-cdp.md#staged-implementation-roadmap-and-permanent-exit-criteria) |
| Web APIs | [Public API qualification](../../reference/web-conformance.md#qualifying-public-api-changes) |

The [original integration review](https://github.com/rowanellis-113/workerlet/blob/1c5137df7edb10b3c1fefe83d2ea3325a6e090e4/docs/design/runtime/engine-foundation-upgrade.md) preserves the earlier patch
inventory, hook declarations and upgrade decisions.
