# Hono Reference App

> Reviewed against the pinned `v0.5.0` compatibility fixture. Commands below run in
> this directory; use npm.cmd on Windows. Prepare the complete test dependencies
> using the [source-build guide](../../docs/guides/build-from-source.md) before configuring CMake.

This directory pins the Hono version used by the Capsid Runtime compatibility suite:

```sh
npm ci --ignore-scripts
```

`src/app.js` serves as both the Node `app.request()` reference and the real worker bundle.
The three entry points cover the allowed export forms. CMake/esbuild generates a self-contained ESM for each entry point;
the app runtime never imports from this directory.

For the verification scope, exclusions, and test commands, see
[`../../docs/reference/frameworks/hono.md`](../../docs/reference/frameworks/hono.md).
