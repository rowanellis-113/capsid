# Elysia Reference App

> Reviewed against the pinned `v0.5.0` compatibility fixture. Commands below run in
> this directory; use `npm.cmd` on Windows. Prepare the complete test dependencies
> using the [source-build guide](../../docs/guides/build-from-source.md) before configuring CMake.

This directory pins the Elysia (`1.4.32`) and official `@elysiajs/*` plugin versions used by the Capsid Runtime compatibility suite:

```sh
npm ci --ignore-scripts
```

`src/app.js` serves as both the unmodified Elysia reference application and the worker bundle source (`src/entry-default.js` and `src/entry-named.js`). CMake/esbuild bundles each entry point into a self-contained ESM (`--external:file-type`, audited by `tests/elysia/audit-bundle.mjs`); the runtime never imports from this directory at execution time.

For the verification scope, plugin coverage, exclusions, and test commands, see
[`../../docs/reference/frameworks/elysia.md`](../../docs/reference/frameworks/elysia.md).
