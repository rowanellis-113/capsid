# Release status

## Release and Development Channels

| What you need | Version | Where to find it |
| --- | --- | --- |
| Current source | **v0.7.1** | [Build instructions](../guides/build-from-source.md) · [Release notes](../../release-notes/v0.7.1.md) |
| Published SDK and container images | [v0.6.1](https://github.com/rowanellis-113/capsid/releases/tag/v0.6.1) | [Installation guide](../guides/install-packages.md) · [Asset checksums](../data/release-status.json) |
| Latest accepted Linux benchmarks | Local v0.7.0 build at `2a1a5f8f` | [Results and methodology](benchmarks.md) |

Build from the v0.7 tree to use the new features while release qualification
is pending. The package and benchmark rows identify the builds actually tested.

## What the v0.7 source supports

- [Native strict sandboxing](platform-support.md#strict-sandbox) on Linux,
  macOS and Windows. Managed Host deployments require Linux.
- [Node.js APIs and legacy fetch listeners](../guides/use-nodejs-compat.md)
  through separate compatibility flags in `workerlet/app-v3`.
- [QuickJS-Turbo v0.18.0-turbo.4](../design/runtime/runtime-architecture.md),
  QBC v2 lazy loading and startup garbage collection.
- [C ABI v8](embedding-api.md), Protocol Descriptor v3,
  [FetchRPC v4](protocol/fetchrpc-v4.md) and [Binding RPC v2](../design/bindings/rpc-v2.md).

Use the [capability manifest](../data/capability-manifest.json) to check
module permissions. The [source manifest](../data/runtime-source-manifest.json)
tracks changes since the last qualified package.

## Verify the published build

GitHub published the SDK on 2026-12-15 from
`372b29874dfadecafc5f6639ab58add64cd3cd00`. The
[publication record](../evidence/v0.6.1/2026-12-15-v061-publication/v061-publication-final-r1.json)
covers 23 assets and two multi-architecture images.

| Check | Evidence |
| --- | --- |
| Hosted tests | [Testing validity](https://github.com/rowanellis-113/capsid/actions/runs/49556296413) |
| Formatting and protected inputs | [Formatting](https://github.com/rowanellis-113/capsid/actions/runs/49581807219) |
| Native packages and container images | [Release workflow](https://github.com/rowanellis-113/capsid/actions/runs/49581889981) |
| Web API and ECMAScript coverage | [Selected tests and known differences](web-conformance.md) |

The [machine-readable status](../data/current-status.json) keeps the source,
release and performance records separate. Find older reviews in the
[history index](../history/README.md).
