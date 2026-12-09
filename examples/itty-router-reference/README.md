# itty-router reference app

> Reviewed against the pinned `v0.5.0` compatibility fixture. Commands below run in
> this directory; use npm.cmd on Windows. Prepare the complete test dependencies
> using the [source-build guide](../../docs/guides/build-from-source.md) before configuring CMake.

This directory pins the itty-router version used by the Capsid Runtime compatibility suite:

```sh
npm ci --ignore-scripts
npm run build
```

`src/shared-handlers.js` is used by both the Node reference controller and the real worker bundle. The three entries cover:

- default `AutoRouter`;
- `Router`'s default `{ fetch: router.fetch }`;
- the named `fetch` for the hand-written `IttyRouter` promise pipeline.

CMake uses the same `build.mjs` and audits each self-contained ESM before worker tests load it. See the verification scope, exclusions, and differential rules in
[`../../docs/reference/frameworks/itty-router.md`](../../docs/reference/frameworks/itty-router.md).
