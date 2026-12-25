# Native runtime behavior

A response can finish while JavaScript still holds a stream reader.
The runtime tracks the lifetime of the network connection separately
from the state visible to that reader.

## Stream observation

When the owning response ends, the worker retires the upstream connection.
A reader can still hold a lock and a pending read. Observing the read
does not keep the request running or grant new I/O rights.

- Preserve the subscriber's context across native reads, BYOB, pipes,
  iterators and Promise forwarding. A failed capture retains the job lease.
- Ordinary promises and timers still count as active work. For bounded
  work after a response, use [`ctx.waitUntil()`](../design/runtime/module-worker-runtime.md).
- On finalization cancel the owner's timers, Fetch calls, Binding calls and
  channels. Keep unrelated requests runnable.

The `native_retired_ownership_*` tests hold a raw or gzip stream, read a
three-byte prefix and end the first response. A second request checks the
reader, metadata, locks and backing buffers. A third checks that the worker
can still serve traffic. The tests track frame credits and natural exit.

## Upgrade fallback gzip

A fetch request with `Upgrade: websocket` can receive an ordinary HTTP response.
Its body uses the existing credit-controlled native channel and its single
transport owner. A gzip response is decoded before its bytes reach the Fetch
body reader. The encoded HTTP headers remain available on the response.

The decoder uses the same native gzip parser and allocator as ordinary fetch.
It is CPU-only and creates no second HTTP client or connection. It writes only
into the current reader's buffer, in steps of at most 4,096 decoded bytes, and
returns channel credit for encoded input actually consumed. Pending data stays
inside the channel window. Cancellation, parser failure and EOF dispose the
decoder and follow the existing channel cancellation and retirement paths.
The existing 101 WebSocket path and raw response body retain their behavior.

An enabled response body limit counts decoded bytes. An encoded Content-Length
does not reject an otherwise valid decoded body. The C ABI limit fixture sends
real stored DEFLATE blocks with a gzip header, CRC32 and ISIZE. An independent
zlib decoder verifies the complete source vectors and rejects altered CRC and
missing trailers. Full-body fragmented cases wait for the previous fragment's
actual native credit before producing the next fragment. Consumer cancellation
keeps the trailer and EOF withheld. Raw source cases and their budgets remain.

The DefaultReader gates use header readiness followed by 69 consumer read
acknowledgments for 274,449 bytes. The source holds EOF until the final read.
Raw and gzip streaming and cancellation are compared with the same locked
primary program, including full backing hashes and reader closed/release state.
A real whole-body wait cannot acknowledge the first held part and must trigger
the two second source gate. Each positive run also checks source socket closure,
a healthy subsequent request and a natural native process exit. Ordinary fetch
and Upgrade fallback have separate required registrations. Their independent
report contract rejects omitted cases, weaker deadlines, changed programs,
changed public state, early source EOF, leaked sockets and forced cleanup.

These checks establish functional behavior. They do not replace final combined
acceptance, sanitizer findings, resource soak or formal performance qualification.

## Iterator storage

The native VM keeps an array or string iterator's cursor and retained input in
the allocation that owns the iterator object. The JavaScript object layout and
the layouts of other classes stay the same. The object's allocation includes
enough aligned space for the cursor; its existing finalizer releases the input,
and the ordinary object free releases the complete allocation.

An empty iterator initially has no own-property allocation. Adding its first
own property allocates the existing shape's capacity before the shape or value
is changed. Later property growth, deletion, compaction, accessors, symbols and
prototype changes follow the existing object paths. The iterator remains
extensible, and freezing the JavaScript object does not freeze its internal
cursor. Array mutation, typed-array detachment and string code points retain
their normal iterator behavior.

Memory accounting includes the inline cursor in object bytes and counts only
allocations that exist. Garbage collection retains the same input edge and can
collect cycles involving an iterator, its input and application properties.
No iterator object, user getter, return hook, EOF or cancellation transition is
replaced by a shortcut.

`quickjs_iterator_storage` checks observable iterator behavior, 2,048 cyclic
ownership graphs, exact allocator and memory counters, fast `for..of` array loop
inline state, cold-runtime single-allocation bounds, and every discovered allocation
failure point across iterator creation and own-property growth. Its CTest
budget is 20 seconds. The original job-context properties, original Hono guest
and 500 millisecond application deadline, native fetch matrices, and retired
branch contracts remain separate gates. Private timing observations are not a
formal performance or density qualification.

## HTTP connection reuse and EventSource

Fetch and EventSource share a pool partitioned by policy scope and TLS
configuration. Reuse requires matching authority and an authorized live
peer. The pool allows 32 reusable and 8 single-use partitions.
[HTTP/2 cancellation](../design/runtime/engine-foundation-upgrade.md#http2-stream-cancellation)
depends on whether HEADERS reached the wire.

Open EventSource in request scope. Each event has a 1 MiB limit, and
reconnect timers cannot keep the worker alive after its owner finishes.
