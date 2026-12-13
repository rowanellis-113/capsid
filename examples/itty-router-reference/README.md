# itty-router reference app

> Reviewed against the pinned `v0.6.0` compatibility fixture. Commands below run in
> this directory; use `npm.cmd` on Windows. Prepare the complete test dependencies
> using the [source-build guide](../../docs/guides/build-from-source.md) before configuring CMake.

This directory is a pinned CMake compatibility fixture for itty-router used by the Capsid Runtime test suite (it does not ship a pre-built `capsid.json` app directory). Install dependencies and generate the self-contained ESM bundles:

```sh
npm ci --ignore-scripts
npm run build
```

`src/shared-handlers.js` is used by both the Node reference controller and the real worker bundle. The three entries cover:

- default `AutoRouter`;
- `Router`'s default `{ fetch: router.fetch }`;
- the named `fetch` for the hand-written `IttyRouter` promise pipeline.

## Running standalone with `capsid-host`

After `npm run build`, pair any generated bundle in `dist/` (for example `dist/autorouter.mjs`) with a minimal `capsid.json`:

```sh
mkdir -p /tmp/itty-app
cp dist/autorouter.mjs /tmp/itty-app/bundle.mjs
printf '{"apiVersion":"capsid/app-v3","entry":"bundle.mjs"}\n' > /tmp/itty-app/capsid.json
capsid-host --app-dir /tmp/itty-app --listen 127.0.0.1:8080
```

For a ready-to-run standalone example with `capsid.json` included, see [`../module-worker/`](../module-worker/README.md).

CMake uses the same `build.mjs` and audits each self-contained ESM before worker tests load it. See the verification scope, exclusions, and differential rules in
[`../../docs/reference/frameworks/itty-router.md`](../../docs/reference/frameworks/itty-router.md).
