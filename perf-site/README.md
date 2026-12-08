# Performance History Site

The [performance site](https://rowanellis-113.github.io/capsid/) defaults to the
latest verified point: a local WSL2 Release/LTO rebuild of the untagged
`main` snapshot `0.4.3` (`62ed82b`, 2026-12-05, `quickjs-turbo v0.15.1-turbo.8`,
against `workerd v1.20261202.1`, `Node.js v26.13.1`, `Bun 1.4.5`, and
`Deno 2.9.8`). Its results do **not** measure any distributed release package
(including `v0.4.2`). Earlier published release records (`0.4.2`, `0.4.0-r2` / `v0.4.1`,
`0.4.0`, `v0.3.1-beta.1`, `v0.3.0-beta.5`) and the unverified `v0.2.2` observation
remain selectable.
See [current status](../docs/reference/release-status.md) and
[performance methodology/data](../docs/reference/benchmarks.md).

## Files and Data Authority

| Path | Role |
| --- | --- |
| `index.html` | Product landing page and verifiable benchmark hub: Dark/Light themes, Elastic OS Process Pools &amp; Dual-Runtime Trusted Bindings (`v0.4.2` / Binding RPC v2) architecture showcases, Config v2 Quick Start timeline, self-contained SVG charts, three-tier reference UX, scenario guide and explicit source/verification labels |
| `logo.png` | Repository brand artwork staged for OpenGraph / social sharing previews |
| `data.js` | Collector-generated points: published release records (`v0.3.0-beta.5` through `v0.4.3`) and one unverified historical observation |
| `stability.js` | Generated WebSocket, 30-minute SSE soak, and 80k long-stream stability record from `docs/data/stability-v043.json` |
| `status.js` | Generated release/source/measurement context from `tools/refresh-documentation-data.py` |
| `archive-index.json` / generated `archive-index.js` | Hashed GitHub Release archive index (`capsid-perf-packed-archives-v2`) and its UI projection for complete sealed evidence (no binary tarballs stored in Git) |

`v0.3.0-beta.5` (`c7a80b9`) matches its Git source tag, while `6d4cc61` carries
`sourceTag: "v0.3.1-beta.1"` from its pre-publication measurement snapshot
(not matching published `v0.3.1-beta.1` at `845ae5d`); development snapshots
`62ed82b` (`0.4.3`), `892c1c2` (`0.4.2`), `e099b36` (`0.4.0-r2`), `15156cd` (`0.4.0`), `24671d9` (`0.3.2-dev`) and `82eaab9` (`0.3.0-beta.4`) carry empty `sourceTag`.
None represents a measurement of the distributed `v0.4.2` (or earlier) release
binaries (`matchesPublishedReleaseSource: false`). Do not draw a paired trend
from separate sessions with different reference versions, contracts or unverified
historical records.

## Prepare the Site

From the repository root with Python 3.12+:

```sh
python3 tests/test_perf_archive.py
python3 bench/prepare-perf-site.py --repo . --output /path/to/new-site-output
```

To also validate the generated release/status data on `main`, run
`python3 tools/refresh-documentation-data.py --check` in a clean checkout
(verifying that staged runtime/build inputs match `docs/data/runtime-source-manifest.json`
and its declared changes relative to the pinned `v0.4.2` published release record).

The output must be new and outside `perf-site`. Sealed `.tar.gz` lane archives
are hosted as GitHub Release assets on their corresponding releases (`v0.3.0-beta.5`
through `v0.4.3`, 18 bundles totaling ~518 MiB compressed) rather than committed
to the Git repository. Pass `--cache-dir /path/to/cache` (or `--archive-dir` for
offline replay) to reuse downloaded archives across runs; every file is still
SHA-256 verified before extraction. Allow at least 12 GiB of scratch for full replay.
Compression does not reduce the number of samples.
The stager restores the original portable namespace and invokes the ordinary
complete lane/point validators for every verified point. It checks
source/binary/session identity, posture, raw rounds, responses,
PSS/ownership/cleanup, checksums, metric replay and exact downloadable
transport bytes before publishing anything.

Extraction accepts only bounded regular portable members. Links, traversal,
absolute/drive/ADS paths, duplicate/case-aliased names, missing parts, conflicting
digests, extra/omitted files and oversized streams fail. Scratch is newly owned
and retained for inspection; the tool does not delete or repair original
archives. Successful transport extraction alone is not performance acceptance.

Output includes all compressed parts, `evidence-index.json` with original file
digests, and the charts/data. It does not inflate the published site to the raw
archive size or invent individual raw-file URLs that were not staged.

## Restore and Independently Check an Existing Point

This is **replay**, not a new measurement:

```sh
python3 bench/perf_archive.py --repo . --output /path/to/new-archive-root
ARCHIVES=/path/to/new-archive-root
SESSION=local-wsl-v043-v4-20261205T112203Z-62ed82b
GENERATED_AT="$(date -u +%Y-%m-%dT%H:%M:%SZ)"
python3 bench/collect-perf-point.py --repo "$ARCHIVES" \
  --cold-start "$ARCHIVES/bench/results/${SESSION}-cold" \
  --qps "$ARCHIVES/bench/results/${SESSION}-qps" \
  --density "$ARCHIVES/bench/results/${SESSION}-density" \
  --version 0.4.3 --release v0.4.3 --generated-at "$GENERATED_AT" --check
```

For `0.4.2` (`892c1c2`), use `SESSION=local-wsl-v042-v4-20261204T165041Z-892c1c2`,
`--version 0.4.2` and `--release v0.4.2`.

For `0.4.0-r2` (`e099b36`), use `SESSION=local-wsl-v040-v4-20261203T085026Z-e099b36`,
`--version 0.4.0-r2` and `--release v0.4.0`.

For `0.4.0` (`15156cd`), use `SESSION=local-wsl-v040-v4-20261129T132102Z-15156cd`,
`--version 0.4.0` and `--release v0.4.0`.
For `0.3.2-dev`, use `SESSION=local-wsl-v032-dev-v3-20261127T055316Z-24671d9`,
`--version 0.3.2-dev` and `--release v0.3.2-dev`.
For `v0.3.1-beta.1`, use `SESSION=local-wsl-v031-beta1-v3-20261122T064911Z-6d4cc61`,
`--version 0.3.1-beta.1` and `--release v0.3.1-beta.1`.
For `v0.3.0-beta.5`, use `SESSION=local-wsl-beta5-v3-20261121T064717Z-c7a80b9`,
`--version 0.3.0-beta.5` and `--release v0.3.0-beta.5`.
For the earlier `v3` point, use `SESSION=local-wsl-v030-beta4-v3-20261120T052109Z-82eaab99`,
`--version 0.3.0-beta.4` and `--release v0.3.0-beta.4`.
To replay the archived `v1` cross-language point, pass
`SESSION=local-wsl-v030-headers-ready-20261115T235007Z-7368b4ec`,
`--version 0.3.0`, and `--release v0.3.0` (matching its original frozen archive
label). On Windows use the full Python runtime and PowerShell paths/variables;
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
through a version string, source-tree equality or release CI.

## Publishing

`.github/workflows/perf-pages.yml` publishes an Actions artifact, not a
`gh-pages` branch. Its push filter follows **`main`**, **`dev/v0.3.1`**, **`dev/v0.3.2`**, and **`dev/v0.4.0`** and includes the
site, data, archive/staging and status-generation inputs. It checks generated
status, restores/revalidates evidence, uploads the staged site and deploys it.
GitHub Pages must use **GitHub Actions** as its source; environment protection
must allow the intended development branch.

A successful local build is not proof of deployment. Verify the actual Pages
run and live data/source labels after push. Browser checks cover four viewport
widths, evidence links, no console errors, and historical/current selection.

## Preservation Rules

1. Preserve earlier point values and original sealed archive bytes.
2. Use the collector/validators, not hand-edited chart numbers.
3. Keep measured source, release source, platform, binary and protocol separate.
4. State genuine failures, skips, limits and unmeasured releases explicitly.
5. Never silently retry a failed measurement or use compression to repair it.
