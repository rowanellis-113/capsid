# Elysia compatibility

The [Elysia 1.4.34 example](../../../examples/elysia-reference/README.md)
uses the default AOT compiler. It needs dynamic JavaScript evaluation.
Check `permissions.engine.deny` if startup fails while composing routes.

## Build and verification

```sh
# Prepare every locked framework dependency and configure build-dev using the source build guide.
cmake --build build-dev --target workerlet-core test-elysia-worker-driver
ctest --test-dir build-dev --no-tests=error -L elysia --output-on-failure
```

Prepare [all locked dependencies](../../guides/build-from-source.md) before
configuring CMake. The bundle audit allows only Elysia's conditional
`file-type` import to remain external. The covered routes never load it.

## Plugin coverage

| Surface | Coverage |
| --- | --- |
| @elysiajs/cors 1.4.3 | allowed-origin echo, preflight 204, rejected origin |
| @elysiajs/bearer 1.4.4 | header, query (`access_token`), missing |
| @elysiajs/jwt 1.4.2 | HS256 sign/verify (jose webapi entry), bad token |
| @elysiajs/stream 1.1.0 | `Stream` class SSE frames, generator SSE |
| schema validation | typebox body (valid/invalid/optional), params |
| guard / derive / resolve | scoped beforeHandle, sync/async context augmentation |

The bundle includes the Web entry for jose and the browser entry for
nanoid. The [audit](../../../tests/elysia/audit-bundle.mjs) checks the graph.

## Verified

- `app.fetch()` via default export (`entry-default.js`: `export default app`) and named `fetch` export (`entry-named.js`: `export const fetch = app.fetch`);
- method/path routing, params/wildcard/query, 404 handling;
- onRequest/onBeforeHandle/onError hooks, header/cookie manipulation;
- JSON auto-serialization, binary/streaming responses, redirect boundary;
- request body, multipart FormData, AbortSignal, worker reuse;
- async timeout, sync CPU timeout, concurrency isolation, cancellation;
- txiki.js direct `fetch()` controlled by the normal egress policy;
- no platform globals in the default Web profile,
- @elysiajs cors/bearer/jwt/stream plugins, typebox schema validation,
  guard/derive/resolve scoping (see the plugin table above).

## Three settings to check before bundling

| Symptom | Cause | Change |
| --- | --- | --- |
| A request stays active after completion | Route inference schedules a long-lived cache timer under the request's context. | Set `sucrose: { gcTime: null }`. Cache misses still refresh the cache. |
| A multipart handler reports `Already read` | Minification can make inference select automatic body parsing before `formData()`. | Move parsing into a module-level helper so the handler reads the body once. |
| A bearer route fails only after minification | The plugin reads `context.query` through a getter. Inference can miss an aliased query parameter. | Wrap affected routes in `app.guard({ query: t.Object({}) }, ...)` after `use(bearer())`. |

See the [reference application](../../../examples/elysia-reference/src/app.js)
for all three settings.

## Coverage limits

The tests exclude server adapters, filesystem static serving, provider
Bindings, context storage and runtime code loading.

## Upgrade process

Recheck the cache timer, multipart parser and bearer routes on both source
and minified builds. Follow the [shared checks](README.md#upgrade-process).
