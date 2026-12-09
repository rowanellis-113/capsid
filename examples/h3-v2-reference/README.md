# H3 v2 reference app

> Reviewed against the pinned `v0.5.0` compatibility fixture. Commands below run in
> this directory; use npm.cmd on Windows. Prepare the complete test dependencies
> using the [source-build guide](../../docs/guides/build-from-source.md) before configuring CMake.

This directory pins the H3 version used by the Capsid Runtime compatibility suite. Install dependencies and generate the self-contained ESM:

```sh
npm ci --ignore-scripts
npm run build
```

The reference controller and the real worker bundle share the same application logic. Build artifacts are for testing only; CMake also audits external/dynamic imports, Node/server adapters, platform globals, and size boundaries.

See the verification scope, exclusions, and test commands in
[`../../docs/reference/frameworks/h3-v2.md`](../../docs/reference/frameworks/h3-v2.md).
