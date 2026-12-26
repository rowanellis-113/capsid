import assert from 'node:assert/strict';

// Shared with negative controls: inspect the actual gate without spawning
// extra full auditors inside the existing 30-second workflow-control budget.
export function auditReleasePackages(releaseWorkflow) {
  releaseWorkflow = releaseWorkflow.replace(/\r\n/g, '\n');
  const packageMatrix = releaseWorkflow.match(
    /      matrix:\r?\n        include:\r?\n([\s\S]*?)    runs-on:/,
  )?.[1];
  assert.ok(packageMatrix, 'release has an explicit reviewed package matrix');
  const packageRows = [
    ...packageMatrix.matchAll(/^ {10}- os: ([^\r\n]+)\r?\n((?: {12}[^\r\n]+\r?\n)*)/gm),
  ].map((match) => {
    const row = { os: match[1] };
    for (const field of [
      'package_platform',
      'native_machine',
      'docker_platform',
      'manylinux_image',
      'macos_arch',
    ]) {
      const value = match[2].match(new RegExp(`^ {12}${field}: ([^\\r\\n]+)`, 'm'));
      if (value) row[field] = value[1];
    }
    return row;
  });
  assert.deepEqual(
    packageRows,
    [
      {
        os: 'ubuntu-24.04',
        package_platform: 'linux-musl-x86_64',
        native_machine: 'x86_64',
        docker_platform: 'linux/amd64',
      },
      {
        os: 'ubuntu-24.04-arm',
        package_platform: 'linux-musl-arm64',
        native_machine: 'aarch64',
        docker_platform: 'linux/arm64',
      },
      {
        os: 'ubuntu-24.04',
        package_platform: 'linux-gnu-x86_64',
        native_machine: 'x86_64',
        docker_platform: 'linux/amd64',
        manylinux_image: 'quay.io/pypa/manylinux_2_28_x86_64',
      },
      {
        os: 'ubuntu-24.04-arm',
        package_platform: 'linux-gnu-arm64',
        native_machine: 'aarch64',
        docker_platform: 'linux/arm64',
        manylinux_image: 'quay.io/pypa/manylinux_2_28_aarch64',
      },
      {
        os: 'macos-15',
        package_platform: 'darwin-arm64',
        native_machine: 'arm64',
        macos_arch: 'arm64',
      },
      {
        os: 'macos-15-intel',
        package_platform: 'darwin-x86_64',
        native_machine: 'x86_64',
        macos_arch: 'x86_64',
      },
      { os: 'windows-latest', package_platform: 'windows-x86_64' },
    ],
    'release binds each distinct archive platform to its native runner and container',
  );
  function releaseStep(name) {
    const blocks = releaseWorkflow.split(`      - name: ${name}`);
    assert.equal(blocks.length, 2, `one required release step: ${name}`);
    return blocks[1].split(/\r?\n      - name:|\r?\n  [a-z][a-z_-]+:\r?\n/)[0];
  }
  const linuxPackage = releaseStep('Build and package in native Alpine (musl, fully static)');
  assert.match(
    linuxPackage,
    /if: startsWith\(matrix\.package_platform, 'linux-musl-'\)/,
    'both Linux musl runners build static musl packages',
  );
  const manylinuxPackage = releaseStep(
    'Build and package in native manylinux_2_28 (glibc <= 2.28, static C++/providers)',
  );
  assert.match(
    manylinuxPackage,
    /if: startsWith\(matrix\.package_platform, 'linux-gnu-'\)/,
    'both Linux manylinux_2_28 runners build glibc packages',
  );
  const linuxBenchTools = releaseStep(
    'Build static Linux benchmark helper tools (loadgen and cold-start)',
  );
  assert.match(
    linuxBenchTools,
    /if: runner\.os == 'Linux'/,
    'all four Linux package entries build workerlet-bench-tools',
  );
  assert.equal(
    manylinuxPackage.split('test "$(uname -m)" = "${EXPECTED_MACHINE}"').length - 1,
    2,
    'native CPU is checked on host and in manylinux container',
  );
  for (const fragment of [
    'MANYLINUX_IMAGE: ${{ matrix.manylinux_image }}',
    'DOCKER_PLATFORM: ${{ matrix.docker_platform }}',
    '--platform "${DOCKER_PLATFORM}"',
    '-DCMAKE_EXE_LINKER_FLAGS="-static-libstdc++ -static-libgcc"',
    'python3 /src/tools/apply-native-provider-patches.py \\\n                --provider openssl --source "$PWD"',
    'python3 /src/tools/record-native-provider-install.py \\\n                --provider openssl',
    'python3 /src/tools/apply-native-provider-patches.py \\\n                --provider cares --source "/tmp/c-ares-${CARES_COMMIT}"',
    'python3 /src/tools/record-native-provider-install.py \\\n                --provider cares',
    '-DWORKERLET_OPENSSL_PROVIDER_REPORT=/opt/openssl35/share/workerlet-provider-openssl.json',
    '-DWORKERLET_CARES_PROVIDER_REPORT=/opt/openssl35/share/workerlet-provider-cares.json',
    'cp /opt/openssl35/share/workerlet-provider-openssl.json build-manylinux/workerlet-provider-openssl.json',
    'cp /opt/openssl35/share/workerlet-provider-cares.json build-manylinux/workerlet-provider-cares.json',
    'package_platform_naming|release_package_architecture_controls|release_package_provider_controls|worker_package_contents|worker_package_metadata_controls|worker_package_smoke',
  ])
    assert.ok(manylinuxPackage.includes(fragment), `manylinux package gate retains ${fragment}`);
  assert.equal(
    linuxPackage.split('test "$(uname -m)" = "${EXPECTED_MACHINE}"').length - 1,
    2,
    'native CPU is checked on host and in container',
  );
  for (const fragment of [
    'EXPECTED_MACHINE: ${{ matrix.native_machine }}',
    'DOCKER_PLATFORM: ${{ matrix.docker_platform }}',
    '--platform "${DOCKER_PLATFORM}"',
    'python3 /src/tools/apply-native-provider-patches.py \\\n                --provider openssl --source "$PWD"',
    'python3 /src/tools/record-native-provider-install.py \\\n                --provider openssl',
    'python3 /src/tools/apply-native-provider-patches.py \\\n                --provider cares --source /tmp/c-ares-bc91829cce983a35ec01f5dbc05465858a3df469',
    'python3 /src/tools/record-native-provider-install.py \\\n                --provider cares',
    '-DWORKERLET_OPENSSL_PROVIDER_REPORT=/opt/openssl35/share/workerlet-provider-openssl.json',
    '-DWORKERLET_CARES_PROVIDER_REPORT=/opt/openssl35/share/workerlet-provider-cares.json',
    'cp /opt/openssl35/share/workerlet-provider-openssl.json build-musl/workerlet-provider-openssl.json',
    'cp /opt/openssl35/share/workerlet-provider-cares.json build-musl/workerlet-provider-cares.json',
    'package_platform_naming|release_package_architecture_controls|release_package_provider_controls|worker_package_contents|worker_package_metadata_controls|worker_package_smoke',
  ])
    assert.ok(linuxPackage.includes(fragment), `Linux package gate retains ${fragment}`);
  assert.doesNotMatch(
    linuxPackage,
    /\bc-ares-dev\b/,
    'Alpine package builds locked patched c-ares instead of unpinned apk c-ares-dev',
  );
  const macOpenSSL = releaseStep('Build OpenSSL 3.5.10 for macOS Release');
  const macCAres = releaseStep('Build c-ares 1.34.9 for macOS Release');
  const macPackage = releaseStep('Configure and build macOS Release/LTO');
  for (const block of [macOpenSSL, macCAres, macPackage]) {
    assert.match(
      block,
      /if: runner\.os == 'macOS'/,
      'both native macOS CPU jobs execute the complete build',
    );
  }
  assert.ok(
    macOpenSSL.includes('--provider openssl --source "$PWD"') &&
      macOpenSSL.includes('record-native-provider-install.py') &&
      macOpenSSL.includes('--provider openssl'),
    'macOS OpenSSL applies corrections and records installed library digests',
  );
  assert.ok(
    macCAres.includes('--provider cares --source "${cares_src}"') &&
      macCAres.includes('record-native-provider-install.py') &&
      macCAres.includes('-DCMAKE_OSX_ARCHITECTURES="${MACOS_ARCH}"'),
    'macOS c-ares applies corrections and records installed library digests for the target CPU',
  );
  assert.doesNotMatch(
    packageMatrix,
    /brew install[^\r\n]*\bc-ares\b/,
    'macOS package builds locked patched c-ares instead of unpinned Homebrew c-ares',
  );
  for (const fragment of [
    'EXPECTED_MACHINE: ${{ matrix.native_machine }}',
    'MACOS_ARCH: ${{ matrix.macos_arch }}',
    'test "$(uname -m)" = "${EXPECTED_MACHINE}"',
    '-DCMAKE_OSX_ARCHITECTURES="${MACOS_ARCH}"',
    '-DWORKERLET_OPENSSL_PROVIDER_REPORT=/opt/openssl35/share/workerlet-provider-openssl.json',
    '-DWORKERLET_CARES_PROVIDER_REPORT=/opt/openssl35/share/workerlet-provider-cares.json',
    'ctest --test-dir build --no-tests=error --output-on-failure',
    'package_platform_naming|release_package_architecture_controls|release_package_provider_controls|worker_package_contents|worker_package_metadata_controls|worker_package_smoke',
  ])
    assert.ok(macPackage.includes(fragment), `macOS package gate retains ${fragment}`);
  const winProviders = releaseStep(
    'Build locked OpenSSL 3.5.10 and c-ares 1.34.9 for Windows Release',
  );
  const winPackage = releaseStep('Configure and build Windows Release');
  for (const block of [winProviders, winPackage]) {
    assert.match(
      block,
      /if: matrix\.os == 'windows-latest'/,
      'Windows package steps stay bound to windows-latest',
    );
  }
  for (const fragment of [
    '--provider openssl --source $opensslSrc',
    '--provider cares --source $caresSrc',
    'record-native-provider-install.py',
    '--provider cares --preparation-report $caresPrep --prefix $prefix --output $caresReport',
    '--provider openssl --preparation-report $opensslPrep --prefix $prefix --output $opensslReport',
    'Configure VC-WIN64A',
    '-DCMAKE_POLICY_DEFAULT_CMP0091=NEW',
    '-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded',
    '-DCMAKE_INSTALL_PREFIX="$prefix"',
  ])
    assert.ok(winProviders.includes(fragment), `Windows providers retain ${fragment}`);
  assert.ok(
    !winProviders.includes('-DCMAKE_INSTALL_PREFIX=$prefix'),
    'Windows c-ares install prefix must quote $prefix in pwsh',
  );
  for (const fragment of [
    '-DCMAKE_PREFIX_PATH="$prefix;$vcpkgInstalled"',
    '-DOPENSSL_ROOT_DIR="$prefix"',
    '-Dc-ares_DIR="$prefix/lib/cmake/c-ares"',
    '-DWORKERLET_OPENSSL_PROVIDER_REPORT="$prefix/share/workerlet-provider-openssl.json"',
    '-DWORKERLET_CARES_PROVIDER_REPORT="$prefix/share/workerlet-provider-cares.json"',
    'package_platform_naming|release_package_architecture_controls|release_package_provider_controls|worker_package_contents|worker_package_metadata_controls|worker_package_smoke',
  ])
    assert.ok(winPackage.includes(fragment), `Windows package gate retains ${fragment}`);
  const vcpkgInstall = winPackage.match(
    /vcpkg\.exe" install[\s\S]*?--triplet x64-windows-static/,
  )?.[0];
  assert.ok(vcpkgInstall, 'Windows package installs Boost headers via vcpkg');
  assert.doesNotMatch(
    vcpkgInstall,
    /\b(?:openssl|c-ares)\b/,
    'Windows package does not install unpinned OpenSSL or c-ares from vcpkg',
  );
  const packageVerify = releaseStep('Verify native package before upload');
  assert.doesNotMatch(
    packageVerify,
    /^\s+(?:if:|continue-on-error:)/m,
    'every package is verified without bypass',
  );
  assert.ok(
    packageVerify.includes('WORKERLET_PACKAGE_PLATFORM: ${{ matrix.package_platform }}'),
    'package verifier binds the expected architecture',
  );
  for (const fragment of [
    'export WORKERLET_OPENSSL_PROVIDER_REPORT="build-musl/workerlet-provider-openssl.json"',
    'export WORKERLET_CARES_PROVIDER_REPORT="build-musl/workerlet-provider-cares.json"',
    'export WORKERLET_OPENSSL_PROVIDER_REPORT="build-manylinux/workerlet-provider-openssl.json"',
    'export WORKERLET_CARES_PROVIDER_REPORT="build-manylinux/workerlet-provider-cares.json"',
    'export WORKERLET_OPENSSL_PROVIDER_REPORT="/opt/openssl35/share/workerlet-provider-openssl.json"',
    'export WORKERLET_CARES_PROVIDER_REPORT="/opt/openssl35/share/workerlet-provider-cares.json"',
    'export WORKERLET_OPENSSL_PROVIDER_REPORT="${RUNNER_TEMP}/workerlet-win-providers/prefix/share/workerlet-provider-openssl.json"',
    'export WORKERLET_CARES_PROVIDER_REPORT="${RUNNER_TEMP}/workerlet-win-providers/prefix/share/workerlet-provider-cares.json"',
    'python tests/test_release_package_provider_cli.py',
    'python tools/verify-release-package.py',
  ])
    assert.ok(
      packageVerify.includes(fragment),
      `package verifier binds built provider digests: ${fragment}`,
    );
  assert.match(
    releaseWorkflow,
    /^  workflow_dispatch:\s*$/m,
    'manual package preflight is available',
  );
  const publishPackage = releaseStep('Publish package to GitHub Release');
  assert.ok(
    publishPackage.includes(
      "github.event_name == 'push' && startsWith(github.ref, 'refs/tags/v') && !contains(github.ref_name, '-')",
    ),
    'manual preflight cannot publish or edit a Release',
  );
  const benchImageJob = releaseWorkflow
    .split(/\r?\n  bench_image:\r?\n/)[1]
    ?.split(/\r?\n  [a-z][a-z_-]+:\r?\n/)[0];
  assert.ok(benchImageJob, 'release workflow invokes bench_image after package matrix');
  assert.ok(
    benchImageJob.includes('needs: package') &&
      benchImageJob.includes(
        "github.event_name == 'push' && startsWith(github.ref, 'refs/tags/v') && !contains(github.ref_name, '-')",
      ) &&
      benchImageJob.includes('uses: ./.github/workflows/bench-image.yml'),
    'bench_image publishes only on stable tag pushes after all package jobs succeed',
  );
}
