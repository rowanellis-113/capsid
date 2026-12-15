# Releases and Installation

Install the official release tag explicitly in automation so scripts remain
deterministic across future releases.

## Release Channels

| Channel | Version | Meaning |
| --- | --- | --- |
| Official release (`Latest`) | [v0.6.1](https://github.com/rowanellis-113/capsid/releases/tag/v0.6.1) | Current release (`runtimeVersion: 0.6.1`, profile `CAPSID-MIN-2025-subset-v1`). Delivers Tier 1 multi-tenant density hardening (`tjsc -m -s -s`, high-water IPC buffer shrinking, dynamic `BoundedIdSet`, capability-aware startup policy), Phase 1 large-bundle (`1M`) local bytecode caching & zero-copy read-only borrowed source mapping (`quickjs-turbo` patch `0010`, sandboxed `--compile-module`, `CPBCAC01` sidecars, C ABI Protocol Descriptor v3), authoritative `ListenerCors` `Access-Control-Allow-Credentials` stripping & RFC 9110 multi-line preflight header inspection, WAMR C-layer & prototype-chain `permissions.engine.deny: ["wasm"]` enforcement (including `WebAssembly.validate()`), Binding Runtime User Timing scope isolation & immediate reclamation, and `Console` / `scheduler.wait()` / `FormData` prototype-pollution hardening alongside `v0.6.0` Web Platform Core and Runtime Utilities (`Request`/`Response`/`Blob`/`File` `.bytes()`, `scheduler.wait()`, request-local W3C User Timing Level 3, WHATWG `Console` formatting, single-source `AbortSignal`/`Blob`/`FormData`/`SubtleCrypto` hardening, Unix Epoch `performance.timeOrigin`, User Runtime top-level timer denial, `CAPSID_PERMISSION_ENGINE` `eval`/`wasm` gates, 175-file WPT suite, and 80-file ES2022–ES2025 Test262 `workerd` differential gate) on top of `v0.5.2` Binding secret/RPC/input-grammar hardening, `v0.5.1` CDP loopback debugger hardening, `v0.5.0` Native Module Worker (`capsid/app-v3`), `txiki.js v26.11.0` + `quickjs-turbo` `1188f5e7`, `EventSource`, HTTP/1.1 + HTTP/2 client pooling, the 7-platform `manylinux_2_28` + `musl` matrix, multi-arch GHCR images, Binding RPC v2, Config v2, Elastic OS Process Pools, full-duplex WebSockets (`FetchRPC v4-only`), and public C ABI v8. |
| Previous releases (archived) | [v0.6.0](https://github.com/rowanellis-113/capsid/releases/tag/v0.6.0) · [v0.5.2](https://github.com/rowanellis-113/capsid/releases/tag/v0.5.2) · [v0.5.1](https://github.com/rowanellis-113/capsid/releases/tag/v0.5.1) · [v0.5.0](https://github.com/rowanellis-113/capsid/releases/tag/v0.5.0) · [v0.4.3](https://github.com/rowanellis-113/capsid/releases/tag/v0.4.3) · [v0.4.2](https://github.com/rowanellis-113/capsid/releases/tag/v0.4.2) · [v0.4.1](https://github.com/rowanellis-113/capsid/releases/tag/v0.4.1) · [v0.4.0](https://github.com/rowanellis-113/capsid/releases/tag/v0.4.0) · [v0.3.2-beta.1](https://github.com/rowanellis-113/capsid/releases/tag/v0.3.2-beta.1) · [v0.2.2](https://github.com/rowanellis-113/capsid/releases/tag/v0.2.2) | Historical tags retained for pinned deployments; select by explicit tag if needed. |

See [current status](../reference/release-status.md#release-and-development-channels)
for captured GitHub Release metadata: `v0.6.1` is published from qualified product commit
`372b29874dfadecafc5f6639ab58add64cd3cd00`.
See the [v0.6.1 release notes](../../release-notes/v0.6.1.md),
[v0.6.1 final verification](../evidence/v0.6.1/2026-12-15-v061-publication/v061-publication-final-r1.json),
[v0.6.0 release notes](../../release-notes/v0.6.0.md),
[v0.6.0 final verification](../evidence/v0.6.0/2026-12-13-v060-publication/v060-publication-final-r1.json),
[v0.5.2 release notes](../../release-notes/v0.5.2.md),
[v0.5.2 final verification](../evidence/v0.5.2/2026-12-13-v052-publication/v052-publication-final-r1.json),
[v0.5.1 release notes](../../release-notes/v0.5.1.md),
[v0.5.1 final verification](../evidence/v0.5.1/2026-12-12-v051-publication/v051-publication-final-r1.json),
[v0.5.0 release notes](../../release-notes/v0.5.0.md),
[v0.5.0 final verification](../evidence/v0.5.0/2026-12-11-v050-publication/v050-publication-final-r1.json),
[v0.4.3 release notes](../../release-notes/v0.4.3.md),
[v0.4.3 verification](../evidence/v0.4.3/2026-12-05-v043-publication/v043-publication-final-r1.json) and the preserved
[v0.4.2 verification](../evidence/v0.4.2/2026-12-05-v042-publication/v042-publication-final-r1.json) /
[v0.4.1 verification](../evidence/v0.4.1/2026-12-04-v041-publication/v041-publication-final-r1.json) /
[v0.4.0 verification](../evidence/v0.4.0/2026-11-29-v040-publication/v040-publication-final-r1.json) /
[v0.3.2-beta.1 verification](../evidence/v0.3.2/2026-11-28-beta1-publication/beta1-publication-final-r1.json) /
[v0.3.1-beta.1 verification](../evidence/v0.3.1/2026-11-22-beta1-publication/beta1-publication-final-r1.json) /
[v0.3.0 qualification record](../history/v0.3.0/release-qualification.md) for the exact gates, verified assets and earlier
records. A later documentation edit does not qualify a new binary.

## Published Packages

`v0.6.1` carries seven native SDK/runtime archives (each with its `.sha256`
sidecar), four Linux `capsid-bench-tools` archives (each with `.sha256`), plus
`install.sh` (23 release assets total):

| Platform | Archive | Scope |
| --- | --- | --- |
| Linux x86_64 (`manylinux_2_28`) | `capsid-0.6.1-linux-gnu-x86_64.tar.gz` | Native glibc (`<= GLIBC_2.28`, static `libstdc++`/`libgcc`/OpenSSL/c-ares/Boost) built in `quay.io/pypa/manylinux_2_28_x86_64` for Ubuntu 20.04+ / Debian 10+ / RHEL 8+ |
| Linux arm64 (`manylinux_2_28`) | `capsid-0.6.1-linux-gnu-arm64.tar.gz` | Native ARM64 glibc (`<= GLIBC_2.28`, static `libstdc++`/`libgcc`/OpenSSL/c-ares/Boost) built in `quay.io/pypa/manylinux_2_28_aarch64` |
| Linux x86_64 (`musl`) | `capsid-0.6.1-linux-musl-x86_64.tar.gz` | Fully static musl package (Alpine / scratch / any glibc-independent Linux); Linux isolation still requires the documented kernel/delegation prerequisites |
| Linux arm64 (`musl`) | `capsid-0.6.1-linux-musl-arm64.tar.gz` | Fully static musl package on native ARM64; Linux isolation still requires the documented kernel/delegation prerequisites |
| macOS arm64 | `capsid-0.6.1-darwin-arm64.tar.gz` | Native Apple Silicon development/integration, not Linux strict sandboxing |
| macOS x86_64 | `capsid-0.6.1-darwin-x86_64.tar.gz` | Native Intel development/integration, not Linux strict sandboxing |
| Windows x86_64 | `capsid-0.6.1-windows-x86_64.zip` | Native MSVC/static-CRT development/integration |

<a id="development-package-matrix"></a>
## Package Architecture and Matrix

For each architecture listed above, the release workflow builds the package on a matching native runner.

In `v0.6.1` (seven native release archives), Linux builds both:
- **`linux-gnu-x86_64` / `linux-gnu-arm64`** inside architecture-matched `quay.io/pypa/manylinux_2_28_{x86_64,aarch64}` containers (linking only base `glibc <= 2.28`, with `libstdc++`, `libgcc`, OpenSSL 3.5.10, c-ares 1.34.9, and Boost 1.87 linked statically for full glibc allocator performance on Ubuntu 20.04+ / Debian 10+ / RHEL 8+); and
- **`linux-musl-x86_64` / `linux-musl-arm64`** inside architecture-matched Alpine containers (fully static musl ELFs with zero dynamic loader or shared-library dependencies for Alpine, scratch containers, or minimal kernels).

macOS uses `macos-15` (Apple Silicon) and `macos-15-intel` (Intel),
with the target architecture selected explicitly; these are separate thin
binaries, not universal archives. The package gate checks the native runner CPU,
all three ELF/Mach-O executable architectures, Linux musl static-ELF absence of
dynamic dependencies, Linux `manylinux_2_28` `DT_NEEDED` allowlist + `<= GLIBC_2.28`
symbol ceiling, package metadata and native package/SDK smoke
tests on both Linux and macOS CPUs. Windows remains a native x86_64 job. Archive
and SBOM names use the same canonical architecture.

A manual **Release** workflow run is a validation/package preflight only: it
preserves verified Actions artifacts and cannot publish or edit a Release.
Stable publication remains restricted to stable tag pushes; prerelease
publication requires operator review of every package.

The installer requires the matching OS and an explicit CPU suffix. A release with only an unqualified archive is rejected before download and the active installation is preserved.

Packages include:

- `capsid-host`, `capsid-worker` and `capsid-bytecode-compile` under `bin`;
- Runtime library, public C/C++ headers and the CMake package;
- Build/compatibility metadata, a package file manifest, licenses and SPDX SBOM
  metadata under the package's shared-data directories.

Starting with `v0.5.0`, Linux releases also attach separate benchmark helper
archives (`capsid-bench-tools-<version>-linux-gnu-<arch>.tar.gz` and
`capsid-bench-tools-<version>-linux-musl-<arch>.tar.gz`, each with `.sha256`,
containing `bin/loadgen` and `bin/cold-start`) consumed automatically by
`python3 bench/bench.py` without changing the main SDK package layout.

SBOM verification follows the repository's metadata contract. It is not a claim
of exhaustive transitive license inventory or general SPDX certification.

## Official Container Images (GHCR, Ubuntu 22.04 `amd64` / `arm64`)

Capsid publishes two multi-architecture (`linux/amd64`, `linux/arm64`) container
images on GitHub Container Registry based on `ubuntu:22.04`:

| Image | Purpose | Highlights |
| --- | --- | --- |
| `ghcr.io/rowanellis-113/capsid` | Developer runtime &amp; CDP debugger | Built with **`-DCAPSID_ENABLE_DEBUGGER=ON`**; supports `--inspect`, `--inspect-brk`, and `--inspect-wait` over `-p 127.0.0.1:9229:9229` on Linux, macOS, and Windows Docker Desktop |
| `ghcr.io/rowanellis-113/capsid-bench` | Reproducible 7-stack benchmark runner | Bundles verified Capsid binaries (`manylinux_2_28` `linux-gnu` on `v0.5.0+`, static `linux-musl` fallback on `v0.4.x`), `loadgen`, `cold-start`, and pinned `workerd`, `deno`, `node`, and `bun` with `bench/bench.py` as `ENTRYPOINT` |

Run an application with Chrome DevTools enabled:
- On **Linux with `--network=host`**, omit `CAPSID_CONTAINER_INSPECT_BRIDGE` (default `0`, loopback-only; `capsid-host` binds `127.0.0.1:9229` directly with no relay).
- On **macOS / Windows Docker Desktop** or an **isolated single-container Linux bridge** (do not share the bridge network with untrusted containers), opt in explicitly with `-e CAPSID_CONTAINER_INSPECT_BRIDGE=1` (pass `-u "$(id -u):$(id -g)"` on Linux and macOS to match mounted directory ownership; omit `-u` on Windows PowerShell/CMD):

```sh
docker network create capsid-dev 2>/dev/null || true
docker run --rm -it --network capsid-dev -u "$(id -u):$(id -g)" \
  -e CAPSID_CONTAINER_INSPECT_BRIDGE=1 \
  -p 127.0.0.1:8080:8080 -p 127.0.0.1:9229:9229 \
  -v "$PWD:/app:ro" \
  ghcr.io/rowanellis-113/capsid:latest \
  --app-dir /app --listen 0.0.0.0:8080 --strict-sandbox off --inspect-brk on
```

Run the 7-stack benchmark suite in one command:

```sh
docker run --rm --privileged --cgroupns=private \
  ghcr.io/rowanellis-113/capsid-bench:latest
```

Always publish port `9229` on host loopback only (`-p 127.0.0.1:9229:9229`).
`CAPSID_CONTAINER_INSPECT_BRIDGE=1` recognizes both space-separated (`--inspect-brk on`)
and `=`-joined (`--inspect-brk=on`) `--inspect*` flags and requires a single isolated
`veth` interface (refusing `--network=host`, host VLANs, and multi-interface namespaces
fail-closed).
Official releases publish `:v<version>` (verified against the exact tag commit) and update `:latest`.

## Install on Linux or macOS

The installer selects the matching published OS/architecture/libc asset
(auto-detecting `linux-gnu` `manylinux_2_28` vs `linux-musl` on Linux, falling
back to `linux-musl` for historical `v0.4.x` tags; override with `--libc gnu` / `--libc musl`
or `CAPSID_LIBC`), verifies its SHA-256 sidecar and installs under `$HOME/.local`
by default. The examples specify both the current repository and a release tag
so they do not rely on an older installer's repository default or GitHub's
`latest` selection.

Current official release (`v0.6.1`):

```sh
curl -fsSL https://github.com/rowanellis-113/capsid/releases/download/v0.6.1/install.sh \
  | CAPSID_REPO=rowanellis-113/capsid bash -s -- v0.6.1
```

Custom prefix:

```sh
curl -fsSL https://github.com/rowanellis-113/capsid/releases/download/v0.6.1/install.sh \
  | CAPSID_REPO=rowanellis-113/capsid bash -s -- --prefix "$HOME/opt/capsid" v0.6.1
```

You can download and inspect `install.sh` before running it instead of piping it
to Bash, or download a platform `.tar.gz` and its `.sha256` sidecar directly
without `curl | bash` (for example with `wget` or a browser):

```sh
# Example: Linux manylinux_2_28 (glibc <= 2.28) x86_64 manual download and verification
wget -q https://github.com/rowanellis-113/capsid/releases/download/v0.6.1/capsid-0.6.1-linux-gnu-x86_64.tar.gz{,.sha256}
sha256sum -c capsid-0.6.1-linux-gnu-x86_64.tar.gz.sha256
tar -xzf capsid-0.6.1-linux-gnu-x86_64.tar.gz

# Or fully static Linux musl x86_64:
wget -q https://github.com/rowanellis-113/capsid/releases/download/v0.6.1/capsid-0.6.1-linux-musl-x86_64.tar.gz{,.sha256}
sha256sum -c capsid-0.6.1-linux-musl-x86_64.tar.gz.sha256
tar -xzf capsid-0.6.1-linux-musl-x86_64.tar.gz
```

The checksum sidecar detects archive mismatch; it is not a separate
publisher signature. Do not bypass TLS or checksum verification.

Use the installed prefix's `bin` directory in the [quick start](run-application.md),
or add it to PATH yourself. Keep different release prefixes separate if you
need multiple versions side by side.

## Install on Windows

Download the ZIP and its `.sha256` sidecar from the chosen Release, verify the
SHA-256 digest in PowerShell and extract into a new destination:

```powershell
$base = 'https://github.com/rowanellis-113/capsid/releases/download/v0.6.1'
$archive = '.\capsid-0.6.1-windows-x86_64.zip'
$sidecar = "$archive.sha256"
Invoke-WebRequest "$base/capsid-0.6.1-windows-x86_64.zip" -OutFile $archive
Invoke-WebRequest "$base/capsid-0.6.1-windows-x86_64.zip.sha256" -OutFile $sidecar
$expected = ((Get-Content -LiteralPath $sidecar -Encoding UTF8 -Raw).Trim() -split '\s+')[0]
$actual = (Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash
if ($actual -ine $expected) { throw 'SHA-256 mismatch' }
Expand-Archive -LiteralPath $archive -DestinationPath "$HOME\capsid-0.6.1" -Force
```

Choose a new destination instead of overwriting another installation. Use the
extracted package's actual `bin` path; the archive has a versioned top-level
directory. Follow the [quick start](run-application.md) to run an application with `capsid-host.exe --app-dir .`.
For source builds or CMake SDK consumption, see [Windows](build-on-windows.md).

## Keep Artifact Identities Together

Do not mix a Host, worker, runtime library or compiler from different builds.
Trusted bytecode must be compiled for the matching compatibility identity and
validated by the Host. The compiler provides:

```sh
capsid-bytecode-compile --print-compatibility-id
```

This is a compiler command, not a universal `--build-info` interface for every
program. The public runtime build-info API and package metadata describe the
build provenance; see [Host integration](../reference/embedding-api.md).

## What Release Acceptance Means

A published Capsid release passes its declared source-specific CI and
seven-platform native package review (`linux-gnu-{x86_64,arm64}`,
`linux-musl-{x86_64,arm64}`, `darwin-{arm64,x86_64}`, and `windows-x86_64`),
with all archives, checksum sidecars, and `install.sh` independently verified
against their remote digests (for example, the preserved `v0.4.3` publication
receipt verifies its 11 five-platform assets at `12d5a3139334c518881ae8befeef8ad6105f8d85`).

That does **not** claim complete Web Platform Tests conformance, removal of all
genuine prerequisite skips, closure of every historical v0.3.0 goal or a new
performance measurement. Known raw WPT differences remain under the pinned
compatibility policy. See [testing](run-tests.md),
[conformance](../reference/web-conformance.md) and [performance methodology](../reference/benchmarks.md)
for those separate boundaries.
