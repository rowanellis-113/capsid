# Hono compatibility

The [Hono 5.0.5 example](../../../examples/hono-reference/README.md) builds
three standalone entry points. For TypeScript and optional Node.js imports,
use the [bundling guide](../../guides/use-nodejs-compat.md#bundle-a-typescript-app).

The Hono 5 fixture registers `mount` from `hono/mount` on `/routing/mount/*`.
The mounted handler must see `/nested` for `/routing/mount/nested?q=1`. The
`routing.mount` vector checks that response independently in Node.js and workerlet.

## Build and verification

```sh
cmake --build build-dev --target \
  workerlet-core test-hono-worker-driver test-module-denial
ctest --test-dir build-dev --no-tests=error -L hono --output-on-failure
```

Prepare [all locked dependencies](../../guides/build-from-source.md) first.
The suite compares 72 requests against Node.js and the real worker.
Fourteen cases also have independent assertions.

## Verified behavior

- Entry points include `app.fetch()`, a default `{ fetch }` and a named `fetch`.
- Routing covers methods, paths, parameters, query strings, base paths,
  404 and 405 responses.
- Middleware tests check order, context, headers, cookies and exceptions.
- Body tests cover FormData, JSON, text, HTML, binary data and streams.
- Lifecycle tests cover concurrent requests, AbortSignal, cancellation,
  CPU and async timeouts, and worker reuse.
- Outbound `fetch()` follows the egress policy. The default worker keeps
  Node.js, Deno, Bun, txiki.js and provider globals out of the app.

The tests compare status, normalized headers and exact body bytes. They
ignore volatile header values such as `Date` and compare the complete
stream body across transport chunk boundaries.

## Performance

The [serving benchmark](../benchmarks.md#serving-and-memory) sends traffic
through routing, middleware, path parameters and JSON serialization.
Use the [fixed-bundle results](../benchmarks.md#what-changed-between-builds)
to compare workerlet builds on the same Hono version. The
[independent app benchmark](../../../bench/app-density.md) bundles this
example’s default entry point separately from the Hono API throughput workload.

## Support boundaries

The `hono-excluded` tests cover platform server adapters, filesystem
serving, provider services, context storage and external module loading.
The core suite runs without Node.js flags. Check packages that require
[AsyncLocalStorage](../../design/runtime/nodejs-compat.md#request-isolation)
separately.

## Upgrade process

Rebuild all audited Hono bundles and rerun the middleware and streaming vectors. Follow the [shared upgrade procedure](README.md#upgrade-process).
