# Web platform utilities

This page covers APIs whose behavior depends on the worker lifecycle.
See [Web API behavior](web-api-standards.md) for Fetch, WebSockets and
events, or [Node.js compatibility](nodejs-compat.md) for opt-in built-ins.

<a id="32-scheduler-abortsignal-bodybytes-blobformdata-user-timing-and-console"></a>

## Timers and request lifetime

Register timers inside a request handler. The User runtime rejects timer
setup during top-level module evaluation with `WORKERLET_TOP_LEVEL_IO_DENIED`.

| Call at module scope | Result |
| --- | --- |
| `setTimeout()`, `setInterval()`, `AbortSignal.timeout()` | Throws `TypeError` |
| `scheduler.wait()` | Returns a Promise rejected with `TypeError` |

During a request, `scheduler.wait(delay, { signal })` returns a Promise.
An already aborted signal rejects it with the signal's reason without
allocating a timer. The Scheduler constructor is private.

The application restriction leaves internal cleanup timers and trusted
Binding initialization separate. The WPT harness starts test bodies in
request scope so it exercises the same timer rules as an application.

## Clocks and User Timing

`performance.timeOrigin` uses milliseconds since the Unix epoch.
`performance.now()` measures elapsed time using a monotonic clock.

Marks and measures belong to the current request. The runtime keeps up to
256 entries per request and releases them at settlement. Use `getEntries()`,
`getEntriesByType()` or `getEntriesByName()` before the request finishes.
`clearMarks()` and `clearMeasures()` affect only that request.

## Bytes, forms and cancellation

| API | Contract |
| --- | --- |
| `Request.bytes()` and `Response.bytes()` | Consume the body and return a `Uint8Array`. Validate stream chunks on the way in. |
| `Blob.bytes()`, `text()` and `arrayBuffer()` | Read the internal parts. Each byte result has independent storage. |
| `FormData` | Keep entries private and check the receiver. DOM form construction is unavailable. |
| `AbortController.signal` | Check the receiver and return the controller's own signal. |
| `AbortSignal.any()` | Iterate the input once and propagate the first applicable abort reason. |

The restricted overlay supplies one implementation of each platform class
within a realm. The Fetch and Binding bridges use the same class definitions.

## Console formatting

Console methods handle `%s`, `%d`, `%i`, `%f`, `%o` and `%O` substitutions.
Browser CSS styling is unavailable. A failed property inspection must leave
the surrounding request able to continue.

## Dynamic code policy

The Host and application combine `permissions.engine.deny` entries. The
native default allows dynamic code. The Host can restrict it through
`WORKERLET_PERMISSION_ENGINE` without changing the public C ABI.

- `eval` blocks string evaluation and dynamic function constructors.
  Passing a non-string to `eval` still returns the value unchanged.
- `wasm` restricts WebAssembly compilation. Apply the policy at both the
  JavaScript API and runtime boundaries.
- `gc`, `snapshot` and `profiler` are unavailable as application grants.

[Configure the restrictions](../../guides/configure-application.md#dynamic-javascript-and-webassembly-restrictions-permissionsengine) ·
[Check WPT and Test262 coverage](../../reference/web-conformance.md) ·
[Original implementation review](https://github.com/rowanellis-113/workerlet/blob/1c5137df7edb10b3c1fefe83d2ea3325a6e090e4/docs/design/runtime/web-platform-core.md)
