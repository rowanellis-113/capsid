# Use Node.js APIs in a Worker

Use `nodejs_compat` when your code imports Node built-ins such as `node:buffer`
or `node:events`. workerlet runs the bundle in QuickJS-Turbo. You can keep the
standard `fetch(request, env, ctx)` entry point.

Use a matching Host and worker from the 0.7 series.
[Build the Host](build-from-source.md) with `WORKERLET_BUILD_HOST=ON` and
put the binaries on your path. Check the version with `workerlet --version`.

The [Linux benchmarks](../reference/benchmarks.md#serving-and-memory) run
workerlet with `nodejs_compat` off. To measure its cost, run your application
with the imports and flags you plan to deploy. The Node.js rows measure
a separate process running Node.js.

## Run a Worker

Create two files in an empty directory. Save the application manifest as
`workerlet.json`.

```json
{
  "apiVersion": "workerlet/app-v4",
  "compatibility": {
    "flags": ["nodejs_compat"]
  }
}
```

Save the handler as `bundle.mjs`.

```js
import { Buffer } from 'node:buffer';

export default {
  fetch() {
    const bytes = Buffer.from('workerlet');
    const text = bytes.toString('base64');
    return new Response(text);
  },
};
```

Run the Host from that directory.

```sh
workerlet --app-dir . --listen 127.0.0.1:8080 --ready-fd 1
```

In a second terminal, run `curl -fsS http://127.0.0.1:8080/`. The response
should be `d29ya2VybGV0`, the Base64 encoding of `workerlet`.

To try the flag without editing a v3 manifest, use the local CLI.

```sh
workerlet --app-dir . --listen 127.0.0.1:8080 --compat-flag nodejs_compat
```

## Choose the flags

| Your application | Flags |
| --- | --- |
| Exports a Web `fetch` handler and uses only Web APIs | `[]` |
| Imports Node built-ins or expects `Buffer` or `process` | `["nodejs_compat"]` |
| Registers a global `fetch` listener | `["service_worker_syntax"]` |
| Uses both Node built-ins and a global listener | `["nodejs_compat", "service_worker_syntax"]` |

For local development, repeat `--compat-flag` for each option. Both flags
require `workerlet/app-v4`. An app using `workerlet/app-v4` must migrate its entry
point and manifest before enabling them.

When a Host configuration is present, omitting `compatibility.flags` inherits
`defaults.compatibility.flags` from `host.json`. Set `"flags": []` to opt out.
The Host rejects flags outside `maximums.compatibility.allowedFlags`.
The optional `compatibility.date` accepts dates from `2020-01-01` through
`2030-12-31`. The date alone cannot enable a flag.

## Bundle a TypeScript app

If your app uses npm packages, bundle them before starting the Host. This
example uses Hono and `node:buffer`. Keep the same `workerlet.json` as above
and save the following file as `src/index.ts` in a new project.

```ts
import { Hono } from 'hono';
import { Buffer } from 'node:buffer';

const app = new Hono();

app.get('/encode/:text', (c) => {
  const text = c.req.param('text');
  return c.text(Buffer.from(text).toString('base64'));
});

export default app;
```

Run these commands from the project root. The build puts Hono in
`bundle.mjs` and leaves imports beginning with `node:` for workerlet.

```sh
npm install hono@5.0.5
npm install --save-dev esbuild@0.28.1
npx esbuild src/index.ts \
  --bundle --format=esm --platform=neutral \
  --conditions=workerd,worker \
  --target=es2022 '--external:node:*' \
  --outfile=bundle.mjs

workerlet --app-dir . --listen 127.0.0.1:8080
```

In a second terminal, check the response.

```sh
curl -fsS http://127.0.0.1:8080/encode/workerlet
# d29ya2VybGV0
```

Rebuild and restart the Host after changing `src/index.ts`. Deploy only
`bundle.mjs` and `workerlet.json` for this example. The worker needs neither
`node_modules` nor a Node.js installation.

### Run the npm package tests

The [test app](../../tests/fixtures/nodejs_compat_packages.mjs) imports ten
packages. Six declare a `workerd` or `worker` export. The test checks the
entry points esbuild actually selected for two sets of conditions.

| Package | `workerd,worker` | `worker` |
| --- | --- | --- |
| `h3`, `srvx` | Cloudflare | Generic |
| `react-dom/server` | Edge | Browser |
| `solid-js` | Server | Server |
| `node-fetch-native`, `ofetch` | Native fetch and web client | Native fetch and web client |

The app reads a split UTF-8 stream with `get-stream`, parses CSV with
`csv-parse`, then routes a request through H3 and renders the result with
`react` and `react-dom`. Each response includes a 16-character ID from
`nanoid`. The test checks the ID format, parsed rows and escaped HTML.

From the repository root, [build the Host and worker](build-from-source.md)
in `build-release`. Run `npm test` to check both bundles on Node.js and workerlet.
For another build directory, use `npm test -- --build-dir build-dev`.

CI also runs both bundles on the pinned workerd build. To repeat that comparison
with the [locked Node.js version](build-from-source.md), run

```sh
node tools/workerd-reference.mjs install build-release/workerd
npm test -- --workerd build-release/workerd
```

## Check your dependencies

workerlet recognizes bare built-in names such as `buffer`. Use `node:buffer`
with the build command above so esbuild leaves the import intact.

workerlet recognizes 30 built-in names. Each exposes a subset of Node APIs.

| Task | Module names after `node:` |
| --- | --- |
| Bytes, text and compression | `buffer`, `string_decoder`, `zlib` |
| Streams and conversion | `stream`, `stream/consumers`, `stream/promises`, `stream/web` |
| Events and async context | `events`, `async_hooks`, `diagnostics_channel` |
| Timing and scheduling | `perf_hooks`, `timers`, `timers/promises` |
| Paths, URLs and IP validation | `path`, `path/posix`, `path/win32`, `url`, `querystring`, `net` |
| Assertions and utilities | `assert`, `assert/strict`, `util`, `util/types` |
| Runtime information and logging | `console`, `constants`, `module`, `os`, `process`, `tty` |
| Hashes, signatures and other cryptographic operations | `crypto` |

### Common migration issues

| Symptom | What to change |
| --- | --- |
| A supported import fails at startup | Check the Host version, the effective flags and the application schema. Keep Node imports in the application bundle. Trusted Bindings do not inherit these flags. |
| `ERR_UNSUPPORTED_NODE_MODULE` for `node:fs` or `node:http` | Use [read-only files](configure-application.md#read-only-filesystem-permissionsfs) or the Web `fetch` API with the required permissions. The flag grants no file or network access. |
| `net.connect()` fails | `node:net` supports IP validation. Use `fetch` for HTTP requests. Raw TCP sockets are unavailable. |
| A package reads a missing environment variable | Declare it in [permissions.env](configure-application.md#environment-variables-permissionsenv). The Host supplies the environment. Top-level code can read it. Writes inside a handler expire with the request. |
| A package calls `createRequire()` to load files | Bundle those dependencies ahead of time. Runtime lookup covers built-ins only. |

For optional built-ins, check `process.getBuiltinModule(name)`. It returns
`undefined` for unavailable modules. `module.isBuiltin(name)` also recognizes
reserved names, so it cannot tell you whether an API is available.

## Port a fetch listener

For a script that already uses `addEventListener`, select
`"flags": ["service_worker_syntax"]` and replace `bundle.mjs` with this example.

```js
addEventListener('fetch', (event) => {
  event.respondWith(new Response(new URL(event.request.url).pathname));
});
```

Restart the Host and run `curl -fsS http://127.0.0.1:8080/orders`.
The response is `/orders`.
Call `respondWith()` during dispatch. If the response takes time, pass a
promise to `respondWith()` before awaiting anything. The first successful
call stops later fetch listeners. Use `event.waitUntil(promise)` to finish
background work within the [tail timeout](configure-application.md#resource-limits-timeouts-and-queues).

See the [runtime contracts and workerd differences](../design/runtime/nodejs-compat.md)
for async context, unsupported methods and request isolation.
