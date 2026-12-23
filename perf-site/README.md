# Performance History Site

The [performance site](https://rowanellis-113.github.io/capsid/) opens on the
latest verified measurement. Choose a record to inspect its inputs or replay
the archived data.

## Read a chart

- **Check the record.** The benchmark version and commit identify the measured
  build. The [current inputs](../docs/reference/benchmarks.md#current-benchmark-inputs)
  may differ from the binaries used for that record.
- **Choose the same workload.** Compare throughput at the same response size
  and concurrency. Serving memory includes the Host and workers.
- **Check the platform.** The charts measure Linux. The [strict sandbox](../docs/reference/platform-support.md#strict-sandbox)
  also runs on macOS and Windows.
- **Distinguish the runtimes.** Node.js runs separately in the charts.
  The [Node.js compatibility example](../docs/guides/use-nodejs-compat.md)
  runs inside Capsid.

## What the default record measures

| Input | Recorded value |
| --- | --- |
| Source | Capsid 0.6.1 candidate, `9649f8e`, 2026-12-15 |
| Build | Local WSL2 Release/LTO with `CAPSID_ENABLE_DEBUGGER=OFF` |
| Engine | txiki.js v26.11.0, QuickJS-Turbo v0.17.0 at `1188f5e7` |
| Worker configuration | Tier 1 memory changes, `CPBCAC01` local bytecode cache and borrowed read-only source mapping |
| Comparison runtimes | workerd v1.20261202.1, Node.js v26.13.1, Bun 1.4.5 and Deno 2.9.8 |

The measurement covers the local rebuild. Release packages have separate
[qualification records](../docs/reference/release-status.md). The selector
also includes earlier verified records and the unverified v0.2.2 observation.
See [benchmark methods and data](../docs/reference/benchmarks.md).

## Files and Data Authority

| Path | Role |
| --- | --- |
| `index.html` | Product landing page and verifiable benchmark hub (`v0.6.1`): Dark/Light themes, Docker-first GHCR (`ghcr.io/rowanellis-113/capsid` &amp; `capsid-bench`) startup and Quick Start timeline, Web Platform Core (`CAPSID-MIN-2025-subset-v1`), Native Module Worker (`capsid/app-v3`), Elastic OS Process Pools, Dual-Runtime Trusted Bindings (Binding RPC v2), WebSocket &amp; 30-minute SSE stability timelines, self-contained SVG charts, three-tier reference UX, scenario guide and explicit source/verification labels |
| `logo.png` | Repository brand artwork staged for OpenGraph / social sharing previews |
| `data.js` | Collector-generated points: 9 verified measurement records (`v0.3.0-beta.5` through `0.6.1`) and 1 unverified historical observation (`v0.2.2`) |
| `stability.js` | Generated WebSocket, 30-minute SSE soak, and 80k long-stream stability record from `docs/data/stability-v061.json` |
| `status.js` | Generated release/source/measurement context from `tools/refresh-documentation-data.py` |
| `archive-index.json` / generated `archive-index.js` | Hashed GitHub Release archive index (`capsid-perf-packed-archives-v2`) and its UI projection for complete sealed evidence (no binary tarballs stored in Git) |

`v0.6.0` (`c6ca855`) and `v0.3.0-beta.5` (`c7a80b9`) match their Git source tags, while `6d4cc61` carries
`sourceTag: "v0.3.1-beta.1"` from its pre-publication measurement snapshot
(not matching published `v0.3.1-beta.1` at `845ae5d`); untagged `main`/development snapshots
`9649f8e` (`0.6.1`), `e753aa3` (`0.5.0`), `62ed82b` (`0.4.3`), `892c1c2` (`0.4.2`), `e099b36` (`0.4.0-r2`), and `15156cd` (`0.4.0`) carry empty `sourceTag`.
None represents a measurement of the distributed `v0.6.1`, `v0.6.0`, `v0.5.2`, `v0.5.1`, `v0.5.0`, or `v0.4.3` (or earlier) release
binaries (`publishedReleasePerformanceMeasured: false`). Do not draw a paired trend
from separate sessions with different reference versions, contracts or unverified
historical records.

## Prepare the Site

From the repository root with Python 3.12+:

```sh
python3 tests/test_perf_archive.py
python3 bench/prepare-perf-site.py --repo . --output /path/to/new-site-output
```

To also validate the generated release/status data, run
`python3 tools/refresh-documentation-data.py --check` in a clean checkout
(verifying that staged runtime/build inputs match `docs/data/runtime-source-manifest.json`
and its declared changes relative to the pinned published release baseline).

The output must be new and outside `perf-site`. Sealed `.tar.gz` lane archives
are hosted as GitHub Release assets on their corresponding releases (`v0.3.0-beta.5`
through `v0.4.3` plus `perf-archives` for `0.5.0`, `v0.6.0`, and `0.6.1`, 27 bundles totaling ~560.9 MiB compressed) rather than committed
to the Git repository. Pass `--cache-dir /path/to/cache` (or `--archive-dir` for
offline replay) to reuse downloaded archives across runs; every file is still
SHA-256 verified before extraction. Allow at least 14 GiB of scratch for full replay.
Compression does not reduce the number of samples.
The stager restores the original portable namespace and invokes the ordinary
complete lane/point validators for every verified point. It checks
source/binary/session identity, posture, raw rounds, responses,
PSS/ownership/cleanup, checksums, metric replay and exact downloadable
transport bytes before publishing anything.

Extraction accepts only bounded regular portable members. Links, traversal,
absolute/drive/ADS paths, duplicate/case-aliased names, missing bundles, conflicting
digests, extra/omitted files and oversized streams fail. Scratch is newly owned
and retained for inspection; the tool does not delete or repair original
archives. Successful transport extraction alone is not performance acceptance.

Staged output includes `evidence-index.json` (with original file digests),
`archive-index.json`, `archive-index.js`, and the site HTML/JS/logo assets (archive
`.tar.gz` bundles stay on GitHub Releases rather than inflating the Pages artifact).
It never invents individual raw-file URLs that were not staged.

## Restore and Independently Check an Existing Point

This is **replay**, not a new measurement:

```sh
python3 bench/perf_archive.py --repo . --output /path/to/new-archive-root
ARCHIVES=/path/to/new-archive-root
SESSION=local-wsl-v061-v4-20261215T103209Z-9649f8e
GENERATED_AT="$(date -u +%Y-%m-%dT%H:%M:%SZ)"
python3 bench/collect-perf-point.py --repo "$ARCHIVES" \
  --cold-start "$ARCHIVES/bench/results/${SESSION}-cold" \
  --qps "$ARCHIVES/bench/results/${SESSION}-qps" \
  --density "$ARCHIVES/bench/results/${SESSION}-density" \
  --version 0.6.1 --release v0.6.1 --generated-at "$GENERATED_AT" --check
```

For `v0.6.0` (`c6ca855`), use `SESSION=local-wsl-v060-v4-20261213T181521Z-c6ca855`,
`--version 0.6.0` and `--release v0.6.0`.

For `0.5.0` (`e753aa3`), use `SESSION=local-wsl-v050-v4-20261210T040137Z-e753aa3`,
`--version 0.5.0` and `--release v0.5.0`.

For `0.4.3` (`62ed82b`), use `SESSION=local-wsl-v043-v4-20261205T112203Z-62ed82b`,
`--version 0.4.3` and `--release v0.4.3`.

For `0.4.2` (`892c1c2`), use `SESSION=local-wsl-v042-v4-20261204T165041Z-892c1c2`,
`--version 0.4.2` and `--release v0.4.2`.

For `0.4.0-r2` (`e099b36`), use `SESSION=local-wsl-v040-v4-20261203T085026Z-e099b36`,
`--version 0.4.0-r2` and `--release v0.4.0`.

For `0.4.0` (`15156cd`), use `SESSION=local-wsl-v040-v4-20261129T132102Z-15156cd`,
`--version 0.4.0` and `--release v0.4.0`.
For `v0.3.1-beta.1`, use `SESSION=local-wsl-v031-beta1-v3-20261122T064911Z-6d4cc61`,
`--version 0.3.1-beta.1` and `--release v0.3.1-beta.1`.
For `v0.3.0-beta.5`, use `SESSION=local-wsl-beta5-v3-20261121T064717Z-c7a80b9`,
`--version 0.3.0-beta.5` and `--release v0.3.0-beta.5`.
On Windows use the full Python runtime and PowerShell paths/variables;
the CLI itself is portable. The `runtime-nonportable.tar` inside an original
density record remains an opaque verified member: its Linux generation names are
streamed/checked by the ordinary validator, never extracted as Windows filenames.

## Producing a New Measurement

The cold, QPS and density controllers are implemented. Their
[protocol](../bench/SPEC.md) and [evidence contract](../bench/perf-evidence.md)
remain mandatory: complete same-source/same-session lanes, actual clean build
and binary provenance, exact responses, original budgets, quiet windows,
strict Linux posture and owned cleanup. A short observation, synthetic archive,
metadata file or selected CTest success is not a publishable point.

A later build needs its own complete session; it cannot inherit these results
through a version string, source-tree equality or release CI. For quick local
observation runs (explicitly marked `publicationEligible: false`), run
`docker run --rm --privileged --cgroupns=private ghcr.io/rowanellis-113/capsid-bench:latest`
or `python3 bench/bench.py --bootstrap-all --lanes all`.

## Publishing

`.github/workflows/perf-pages.yml` publishes an Actions artifact, not a
`gh-pages` branch. Branch pushes validate generated status, restore and revalidate
all sealed archives, and run headless Chromium layout checks; uploading and
deploying the GitHub Pages artifact is restricted strictly to **`main`** pushes
and manual `workflow_dispatch`. GitHub Pages must use **GitHub Actions** as its
source.

A successful local build is not proof of deployment. Verify the actual Pages
run and live data/source labels after push. `tests/test_perf_site_layout.mjs`
verifies offline rendering and horizontal viewport bounds at `390px` and `1280px`,
while `tests/test_benchmark_tool_boundaries.mjs` verifies record selection,
provenance labels, and archive download links across all points.

## Preservation Rules

1. Preserve earlier point values and original sealed archive bytes.
2. Use the collector/validators, not hand-edited chart numbers.
3. Keep measured source, release source, platform, binary and protocol separate.
4. State genuine failures, skips, limits and unmeasured releases explicitly.
5. Never silently retry a failed measurement or use compression to repair it.
