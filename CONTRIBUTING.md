# Contributing

workerlet v0.7 uses C ABI v8 and FetchRPC v4. Read the
[build guide](docs/guides/build-from-source.md) before making a change.

## Before Changing Code

- Discuss a bug, compatibility question or design change in a focused Issue.
- Report vulnerabilities privately using the [security policy](SECURITY.md).
- Discuss public ABI changes, architectural changes and new privileged
  capabilities before implementation.
- Inspect the applicable source, tests and existing worktree changes. Do not
  reset or overwrite unrelated work.
- Keep source revision, build profile and claimed evidence aligned. A passing
  older build is not acceptance of a new input.

## Repository layout

| When changing | Start here |
| --- | --- |
| Public embedding API, worker or Host | `include/workerlet/` for public headers, `src/` for native code, `src/host/` for the Host and `js/` for worker JavaScript |
| Builds, packaging and dependencies | `cmake/` for build rules, `tools/` for repository utilities, `vendor/` for pinned upstream sources, `patches/` for local changes and `licenses/` for third-party notices |
| Tests and benchmarks | `tests/` for suites and fixtures, `tests/sandbox/` for delegated Linux checks, `tests/soak/` for long-running load tests and `bench/` for performance measurements |
| Examples, documentation or publication | `examples/` for runnable integrations, `docs/` for guides and contracts, `release-notes/` for tagged release text and `perf-site/` for the published benchmark site |

## Prepare a Development Environment

Follow [building from source](docs/guides/build-from-source.md) for toolchains and platform
commands. Initialize all recorded submodules and install the locked JavaScript
dependencies: the repository root (`.`), `examples/hono-reference`,
`examples/itty-router-reference`, `examples/h3-v2-reference` and
`examples/elysia-reference`. Missing framework or reference dependencies must
not be hidden by removing their tests.

Use a separate Debug build for ordinary development (add `-DWORKERLET_ENABLE_DEBUGGER=ON` when working on or using the loopback CDP inspector):

```sh
cmake -S . -B build-dev -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug -DWORKERLET_ENABLE_LTO=OFF \
  -DWORKERLET_BUILD_HOST=ON -DWORKERLET_STATIC_PROVIDERS=OFF -DBUILD_TESTING=ON
cmake --build build-dev --parallel 2
```

Run relevant CTests with `--no-tests=error`, then the appropriate broader
profiles from the [testing guide](docs/guides/run-tests.md). Native Windows/macOS,
Linux strict isolation, sanitizer dependency instrumentation and performance
acceptance are different obligations; one cannot stand in for another.

Release builds require clean Git provenance. Use a separate prepared checkout;
do not reset your current tree, forge an identity or bypass a clean-source
check to obtain a package.

## Source Formatting

Follow [source formatting](docs/guides/format-source.md) for the pinned development-only
clang-format, Prettier and Ruff setup. Run `npm run format` to apply maintained
source style and `npm run format:check` before committing (npm.cmd on Windows).
Use `npm run format:list` to inspect scope. Do not format vendor, generated
streams/tables, locked fixtures, historical evidence or performance archives.
The separate Formatting workflow enforces this policy without weakening the
existing runtime gates. Formatting does not transfer release qualification.

## Code and Contract Rules

- Keep the public C11 ABI and C++11 wrapper usable. Host-internal targets may
  require their declared newer language standard.
- Fix a demonstrated mechanism. Preserve original failures and add a focused
  regression or negative control where appropriate.
- Retain behavioral assertions, security checks and meaningful timing budgets.
  Do not replace a causal fix with retries, longer waits or a broader exclusion.
- Reject invalid grants, egress policies, sandbox settings and artifact identities.
- Do not modify the generated vendor worktree. Vendor changes enter through
  reviewed patches and the locked identity/overlay flow.
- Keep unrelated formatting, dependency upgrades and refactors out of the PR.

## Documentation Rules

Follow the [filing guide](docs/README.md#filing-a-document). Write in English.
Keep test inputs, author names, captured output and archived bytes intact.

1. Check public headers, manifests and tests. Verify commands against the CLI
   and say which examples you ran.
2. Link new pages from the relevant index. Link to the source record for
   measurements and release evidence.
3. Update the [inventory](docs/data/documentation-coverage.json) with the
   reviewed file hashes. Use canonical LF for prose and exact bytes for evidence.
4. Run the [documentation checks](docs/guides/run-tests.md#documentation-checks).
   For site changes, also [replay the original archives](perf-site/README.md).

A shallow clone needs the original archive revision for the hash check.

```sh
git fetch --depth=1 --no-tags origin ed1acd2f01dde20d8faddd5b851e695474125789
```

If the workflow audit or workflows change, also run:

```sh
node tests/audit-testing-validity-workflow.mjs .
node --test tests/test_testing_validity_workflow.mjs
```

## Pull Request Checklist

- [ ] Describe the problem, cause and scope. Keep unrelated changes out.
- [ ] List the checks you ran, failures, skips and untested profiles.
- [ ] For public behavior, identify the contract, standard and permanent
      assertion. Show the previous release and candidate results, explain
      coverage changes and list deviations or missing evidence.
      [Public API review](docs/reference/web-conformance.md#qualifying-public-api-changes)
- [ ] Update affected ABI, configuration, policy and platform docs.
- [ ] Support performance claims with the protocol, raw samples, correctness
      checks, environment and complete run.
- [ ] Exclude credentials, build outputs and unauthorized publication changes.

Review ownership, permissions and lifecycle even when CI passes. For a retry,
record the original result and the job and attempt that ran again.
