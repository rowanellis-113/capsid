# Hono compatibility

The [Hono 5.0.5 example](../../../examples/hono-reference/README.md) builds
three standalone entry points. For TypeScript and optional Node.js imports,
use the [bundling guide](../../guides/use-nodejs-compat.md#bundle-a-typescript-app).

The Hono 5 fixture registers `mount` from `hono/mount` on `/routing/mount/*`.
The mounted handler must see `/nested` for `/routing/mount/nested?q=1`. The
`routing.mount` vector checks that response independently in Node.js and Capsid.

## Build and verification

```sh
cmake --build build-dev --target \
  capsid-worker test-hono-worker-driver test-module-denial
ctest --test-dir build-dev --no-tests=error -L hono --output-on-failure
```

Prepare [all locked dependencies](../../guides/build-from-source.md) first.
The suite compares 72 requests against Node.js and the real worker.
Fourteen cases also have independent assertions.

## Verified

- `app.fetch()`, default `{ fetch }`, and named `fetch` entries;
- method/path routing, params/query, 404/405, base path;
- middleware order, context, header/cookie, exception handling;
- JSON/text/HTML/binary/streaming responses;
- request body, FormData, AbortSignal;
- concurrency isolation, handler/body/response-stream cancellation;
- async timeout, sync CPU timeout, and worker reuse;
- txiki.js direct `fetch()` controlled by the normal egress policy;
- Node/Deno/Bun/txiki/platform globals remain absent.

Responses compare status, normalized headers, and exact body bytes; only well-defined non-semantic fields such as dynamic `Date` are normalized. Stream transport chunk boundaries are not part of Web Streams semantics, so the total length and content are compared rather than the underlying chunk counts.

## Support boundaries

The `hono-excluded` tests cover platform server adapters, filesystem
serving, provider services, context storage and external module loading.
The core suite runs without Node.js flags. Check packages that require
[AsyncLocalStorage](../../design/runtime/nodejs-compat.md#request-isolation)
separately.

## Upgrade process

Rebuild all audited Hono bundles and rerun the middleware and streaming vectors. Follow the [shared upgrade procedure](README.md#upgrade-process).
