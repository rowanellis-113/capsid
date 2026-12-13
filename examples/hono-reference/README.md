# Hono Reference App

> Reviewed against the pinned `v0.6.0` compatibility fixture. Commands below run in
> this directory; use `npm.cmd` on Windows. Prepare the complete test dependencies
> using the [source-build guide](../../docs/guides/build-from-source.md) before configuring CMake.

This directory is a pinned CMake compatibility fixture for Hono used by the Capsid Runtime test suite (it does not ship a pre-built `capsid.json` app directory):

```sh
npm ci --ignore-scripts
```

`src/app.js` serves as both the Node `app.request()` reference and the real worker bundle.
The three entry points cover the allowed export forms. CMake/esbuild generates a self-contained ESM for each entry point;
the app runtime never imports from this directory.

## Running standalone with `capsid-host`

To run the Hono fixture directly under `capsid-host`, bundle an entry point into a temporary app directory alongside a minimal `capsid.json`:

```sh
mkdir -p /tmp/hono-app
../../node_modules/.bin/esbuild src/entry-default.js \
  --bundle --format=esm --platform=neutral --target=esnext \
  --outfile=/tmp/hono-app/bundle.mjs
printf '{"apiVersion":"capsid/app-v3","entry":"bundle.mjs"}\n' > /tmp/hono-app/capsid.json
capsid-host --app-dir /tmp/hono-app --listen 127.0.0.1:8080
```

For a ready-to-run standalone example with `capsid.json` included, see [`../module-worker/`](../module-worker/README.md).

For the verification scope, exclusions, and test commands, see
[`../../docs/reference/frameworks/hono.md`](../../docs/reference/frameworks/hono.md).
