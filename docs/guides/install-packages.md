# Install workerlet

For the v0.7 features, [build from source](build-from-source.md).
To install a published build, choose your platform.

[Linux or macOS](#install-on-linux-or-macos) · [Windows](#install-on-windows) · [Docker](#official-container-images-ghcr-ubuntu-2204-amd64--arm64)

## Release Channels

| Channel | Version | Source commit |
| --- | --- | --- |
| Official release (`Latest`) | [v0.6.1](https://github.com/rowanellis-113/capsid/releases/tag/v0.6.1) | `372b29874dfadecafc5f6639ab58add64cd3cd00` |

Pin the tag in automation. See [release status](../reference/release-status.md#release-and-development-channels)
for package verification and the tested source.

## Install on Linux or macOS

The installer selects the OS, CPU and libc, checks the SHA-256 sidecar
and installs under `$HOME/.local`. On Linux, use `--libc gnu`, `--libc musl`
or `WORKERLET_LIBC` to select a libc explicitly.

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

### Manual download

To verify and extract a Linux archive yourself, choose one of these examples.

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

A checksum detects a mismatched archive. Keep TLS verification enabled.
Add the installation's `bin` directory to your `PATH` and
[run your first app](run-application.md).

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
Expand-Archive -LiteralPath $archive -DestinationPath "$HOME\capsid-0.6.1"
```

Use a new destination for each installation. The ZIP includes a versioned
directory. Add its `bin` subdirectory to `PATH` and
[run the Host](run-application.md#run-the-local-host).
See [Windows builds](build-on-windows.md) to link the SDK.

## Official Container Images (GHCR, Ubuntu 22.04 `amd64` / `arm64`)

Both images support `linux/amd64` and `linux/arm64`. Use `:latest` for a
local trial or pin a release tag for repeatable runs.

| Image (`v0.6.1` published) | `v0.7.1+` image name | Use |
| --- | --- | --- |
| `ghcr.io/rowanellis-113/capsid` | `ghcr.io/rowanellis-113/workerlet` | [Run an app and attach Chrome DevTools](run-application.md#debug-with-chrome-devtools-ghcriorowanellis-113workerlet) |
| `ghcr.io/rowanellis-113/capsid-bench` | `ghcr.io/rowanellis-113/workerlet-bench` | [Run the benchmark suite](../reference/benchmarks.md#reproducing-benchmarks-locally) |

<a id="development-package-matrix"></a>

## Published Packages

The installer requires a matching OS and CPU. Choose GNU for glibc 2.28 or
later, or the static musl build for Alpine and minimal Linux images.
Select the native CPU on macOS.

| Platform | SDK archive |
| --- | --- |
| Linux x86_64 (`manylinux_2_28`) | `capsid-0.6.1-linux-gnu-x86_64.tar.gz` |
| Linux arm64 (`manylinux_2_28`) | `capsid-0.6.1-linux-gnu-arm64.tar.gz` |
| Linux x86_64 (`musl`) | `capsid-0.6.1-linux-musl-x86_64.tar.gz` |
| Linux arm64 (`musl`) | `capsid-0.6.1-linux-musl-arm64.tar.gz` |
| macOS arm64 | `capsid-0.6.1-darwin-arm64.tar.gz` |
| macOS x86_64 | `capsid-0.6.1-darwin-x86_64.tar.gz` |
| Windows x86_64 | `capsid-0.6.1-windows-x86_64.zip` |

Each SDK contains the Host, worker, bytecode compiler, runtime library,
headers, CMake package, build metadata, file manifest, licenses and SPDX
SBOM. Separate Linux `capsid-bench-tools` archives (`workerlet-bench-tools`
starting in `v0.7.1`) provide `loadgen` and `cold-start`. Each archive has a
`.sha256` sidecar.

## Keep Artifact Identities Together

Use the Host, worker, runtime library and compiler from one build. For
trusted bytecode, compare the compiler's compatibility ID with the
[runtime build information](../reference/embedding-api.md).

```sh
workerlet-compile --print-compatibility-id
```

## v0.7.1+ package naming transition

Pre-`v0.7.1` official releases (`v0.6.1` and earlier) published archives under `capsid-<version>-<platform>.{tar.gz,zip}`, `capsid-bench-tools-<version>-<platform>.tar.gz`, `CAPSID_REPO`, and container images `ghcr.io/rowanellis-113/capsid` and `ghcr.io/rowanellis-113/capsid-bench`. Starting with `v0.7.1`, official releases publish under `workerlet-<version>-<platform>.{tar.gz,zip}`, `workerlet-bench-tools-<version>-<platform>.tar.gz`, `WORKERLET_REPO=rowanellis-113/workerlet`, and container images `ghcr.io/rowanellis-113/workerlet` and `ghcr.io/rowanellis-113/workerlet-bench`, shipping `bin/workerlet`, `bin/workerlet-core`, and `bin/workerlet-compile`.
