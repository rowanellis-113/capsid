# itty-router compatibility

The [itty-router 5.0.24 example](../../../examples/itty-router-reference/README.md)
builds AutoRouter, Router and a hand-written IttyRouter pipeline.
Each variant runs the same 96 requests against Node.js and the real worker.

## Build and verification

```sh
# Prepare all locked dependencies and configure build-dev using the source-build guide.
cmake --build build-dev --target \
  workerlet-core test-itty-router-worker-driver test-module-denial
ctest --test-dir build-dev --no-tests=error -L itty-router --output-on-failure
```

Prepare [all locked dependencies](../../guides/build-from-source.md) before
configuring CMake.

The [independent app benchmark](../../../bench/app-density.md) uses the
Router entry point alongside Hono, orders and pricing apps. Its memory
figures cover all four families together.

## Verified

- default router, `{ fetch }`, named `fetch`, and hand-written pipeline;
- GET/POST/PUT/PATCH/DELETE/HEAD/OPTIONS/all/PURGE;
- fixed/named/optional/file/wildcard/greedy routes, base, and priority;
- single-valued, empty, encoded, and duplicate query, plus cross-request isolation;
- linear handlers and before/route/catch/finally ordering;
- JSON/text/urlencoded/multipart/File, body clone, and cross-credit upload;
- JSON/text/HTML/image/binary/Blob/stream, 204/304, status/header;
- CORS, nested routes, request context;
- direct fetch, concurrency, three cancellation types, async/CPU timeout, and reuse;
- process, Buffer, Deno, Bun, and `globalThis.tjs` remain absent.

The differential compares status, sorted lowercase headers, exact body, params/query, middleware trace, error classification, and CORS. `Date` may be normalized; stream transport chunk counts are not compared, but total bytes and checksum must match.

## Support and exclusions

Provider Bindings, global `ExecutionContext`, server adapters, filesystem
serving, remote imports and process creation are outside this suite.
The `itty-router-excluded` tests enforce those limits. Native Module
Workers receive [`ctx.waitUntil()`](../../design/runtime/module-worker-runtime.md)
as part of the third argument to `fetch`.

## Upgrade process

Rebuild all three router variants and include the P0 matrix. Follow the [shared upgrade procedure](README.md#upgrade-process).
