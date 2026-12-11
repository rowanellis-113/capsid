# H3 v2 reference app

> Reviewed against the pinned `v0.5.0` compatibility fixture. Commands below run in
> this directory; use `npm.cmd` on Windows. Prepare the complete test dependencies
> using the [source-build guide](../../docs/guides/build-from-source.md) before configuring CMake.

This directory is a pinned CMake compatibility fixture for H3 v2 used by the Capsid Runtime test suite (it does not ship a pre-built `capsid.json` app directory). Install dependencies and generate the self-contained ESM bundles:

```sh
npm ci --ignore-scripts
npm run build
```

The reference controller and the real worker bundle share the same application logic. Build artifacts in `dist/` are for testing; CMake also audits external/dynamic imports, Node/server adapters, platform globals, and size boundaries.

## Running standalone with `capsid-host`

After `npm run build`, pair any generated bundle in `dist/` (for example `dist/default-app.mjs`) with a minimal `capsid.json`:

```sh
mkdir -p /tmp/h3-app
cp dist/default-app.mjs /tmp/h3-app/bundle.mjs
printf '{"apiVersion":"capsid/app-v3","entry":"bundle.mjs"}\n' > /tmp/h3-app/capsid.json
capsid-host --app-dir /tmp/h3-app --listen 127.0.0.1:8080
```

For a ready-to-run standalone example with `capsid.json` included, see [`../module-worker/`](../module-worker/README.md).

See the verification scope, exclusions, and test commands in
[`../../docs/reference/frameworks/h3-v2.md`](../../docs/reference/frameworks/h3-v2.md).
