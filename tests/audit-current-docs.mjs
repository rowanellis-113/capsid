import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import { access, readFile, readdir } from 'node:fs/promises';
import path from 'node:path';
import { archivedQualification } from './documentation_archive.mjs';

const root = path.resolve(process.argv[2] ?? '.');

async function markdownFiles(relativeRoot) {
  const absoluteRoot = path.join(root, relativeRoot);
  const entries = await readdir(absoluteRoot, { withFileTypes: true });
  const result = [];
  for (const entry of entries) {
    if (entry.name === 'node_modules') {
      continue;
    }
    const relativePath = path.join(relativeRoot, entry.name);
    if (entry.isDirectory()) {
      result.push(...(await markdownFiles(relativePath)));
    } else if (entry.isFile() && entry.name.endsWith('.md')) {
      result.push(relativePath);
    }
  }
  return result;
}

const documentPaths = [
  'README.md',
  'ROADMAP.md',
  'CONTRIBUTING.md',
  'SECURITY.md',
  'bench/README.md',
  'bench/SPEC.md',
  'bench/app-density.md',
  'bench/perf-evidence.md',
  'perf-site/README.md',
  ...(await markdownFiles('docs')),
  ...(await markdownFiles('examples')),
]
  .map((value) => value.split(path.sep).join('/'))
  .sort();

const coverage = JSON.parse(
  await readFile(path.join(root, 'docs/data/documentation-coverage.json'), 'utf8'),
);
assert.equal(coverage.schema, 1);

// The readable English editions occupy their original paths. A published release
// retains the exact captures, including the line endings used by the evidence logs.
const capturedBytes = new Map();
const captureRevision = 'ed1acd2f01dde20d8faddd5b851e695474125789'; // v0.3.1-beta.1
for (const entry of coverage.documents.filter((doc) => doc.kind === 'historical-translation')) {
  assert.match(entry.path, /^docs\/(?:evidence\/v0\.3\.0|history\/archives)\//);
  const original = execFileSync(
    'git',
    ['-C', root, 'cat-file', 'blob', `${captureRevision}:${entry.path}`],
    { maxBuffer: 4 * 1024 * 1024 },
  );
  assert.equal(createHash('sha256').update(original).digest('hex'), entry.sourceSha256, entry.path);
  capturedBytes.set(entry.path, original);
}

const documents = new Map();
let archivedSnapshots = 0;
for (const relativePath of documentPaths) {
  const bytes = await readFile(path.join(root, relativePath));
  if (await archivedQualification(root, relativePath, capturedBytes.get(relativePath) ?? bytes)) {
    archivedSnapshots += 1;
    continue;
  }
  documents.set(
    relativePath,
    // Normalize CRLF checkouts (git autocrlf on Windows) so the frozen
    // fragment matching below is line-ending agnostic.
    bytes.toString('utf8').replace(/\r\n/g, '\n'),
  );
}

// Mixed current-reference/journal pages were migrated without rewriting the
// captured source. Keep the original frozen contract checks against exact bytes,
// while current pages describe the delivered release rather than old M1 status.
const archivedPages = coverage.documents.filter((entry) => entry.archivedSource);
const pageForArchive = new Map(archivedPages.map((entry) => [entry.archivedSource, entry.path]));
assert.equal(pageForArchive.size, archivedPages.length, 'each archived source has one entry page');
const sourceSnapshots = new Map();
const migration = JSON.parse(
  await readFile(path.join(root, 'docs/history/archives/2026-11-17/index.json'), 'utf8'),
);
assert.equal(migration.schema, 1, 'known historical-document migration schema');
for (const snapshot of migration.snapshots) {
  assert.equal(
    snapshot.originalPath,
    `docs/${path.posix.basename(snapshot.path, '.txt')}`,
    'an archived journal retains its original source identity',
  );
  const page = pageForArchive.get(snapshot.path);
  const target = path.resolve(root, snapshot.path);
  assert.ok(
    target.startsWith(path.join(root, 'docs/history/archives/2026-11-17') + path.sep),
    'historical source stays in its inventoried archive',
  );
  assert.ok(
    documents.has(page) && !sourceSnapshots.has(page),
    'one historical source per maintained entry page',
  );
  const bytes = capturedBytes.get(snapshot.path) ?? (await readFile(target));
  assert.equal(bytes.length, snapshot.bytes, 'historical source length is exact');
  assert.equal(
    createHash('sha256').update(bytes).digest('hex'),
    snapshot.sha256,
    'historical source bytes were not rewritten',
  );
  sourceSnapshots.set(page, bytes.toString('utf8').replace(/\r\n/g, '\n'));
}
assert.equal(sourceSnapshots.size, 6, 'all six mixed journals retain captured source');
assert.equal(sourceSnapshots.size, pageForArchive.size, 'all inventoried archives were verified');

function localLinks(relativePath, content) {
  const links = [];
  const rawTargets = [
    ...[...content.matchAll(/\[[^\]]+\]\(([^)]+)\)/g)].map((m) => m[1]),
    ...[...content.matchAll(/<(?:img|source)\b[^>]*?\b(?:src|srcset)="([^"]+)"/g)].map((m) => m[1]),
  ];
  for (const raw of rawTargets) {
    let target = raw.trim();
    if (
      target.startsWith('http://') ||
      target.startsWith('https://') ||
      target.startsWith('mailto:') ||
      target.startsWith('#')
    ) {
      continue;
    }
    if (target.startsWith('<') && target.endsWith('>')) {
      target = target.slice(1, -1);
    }
    target = decodeURIComponent(target.split('#', 1)[0]);
    if (!target) {
      continue;
    }
    links.push({
      original: raw,
      resolved: path.resolve(root, path.dirname(relativePath), target),
    });
  }
  return links;
}

// Frozen historical records under docs/history/ preserve pre-v0.7.1 source paths verbatim
// (AGENTS.md #9); resolve those specific historical links to their renamed v0.7.1 successors.
const historicalRenameTargets = new Map([
  [
    path.resolve(root, 'tests/test_host_local_capsid_policy.cc'),
    path.resolve(root, 'tests/test_host_local_workerlet_policy.cc'),
  ],
  [
    path.resolve(root, 'include/capsid/runtime.h'),
    path.resolve(root, 'include/workerlet/runtime.h'),
  ],
]);

for (const [relativePath, content] of documents) {
  for (const link of localLinks(relativePath, content)) {
    const resolved =
      relativePath.startsWith('docs/history/') && historicalRenameTargets.has(link.resolved)
        ? historicalRenameTargets.get(link.resolved)
        : link.resolved;
    await assert.doesNotReject(
      access(resolved),
      `${relativePath} has a broken local link: ${link.original}`,
    );
  }
}

// Every maintained docs/*.md file must be reachable from the docs index. This
// permits a small hierarchy (for example the framework index) without allowing
// an unindexed orphan document to accumulate.
const docsPaths = [...documents.keys()].filter((value) => value.startsWith('docs/'));
const docsEntries = await readdir(path.join(root, 'docs'), { withFileTypes: true });
assert.deepEqual(
  docsEntries
    .filter((entry) => !entry.name.startsWith('.'))
    .map((entry) => entry.name)
    .sort(),
  ['README.md', 'data', 'design', 'evidence', 'guides', 'history', 'reference'],
  'file documentation under its subject directory and keep only the index at the top level',
);
for (const name of docsPaths.filter((p) => /^docs\/(guides|reference|design)\//.test(p))) {
  assert.match(
    name,
    /^docs\/(?:[a-z0-9]+(?:-[a-z0-9]+)*\/)+(?:README|[a-z0-9]+(?:-[a-z0-9]+)*)\.md$/,
    'use lowercase hyphenated subject names, or README.md for an index',
  );
}
const reachable = new Set(['docs/README.md']);
const pending = ['docs/README.md'];
while (pending.length > 0) {
  const source = pending.pop();
  for (const link of localLinks(source, documents.get(source))) {
    const relativeTarget = path.relative(root, link.resolved).split(path.sep).join('/');
    if (
      relativeTarget.startsWith('docs/') &&
      relativeTarget.endsWith('.md') &&
      documents.has(relativeTarget) &&
      !reachable.has(relativeTarget)
    ) {
      reachable.add(relativeTarget);
      pending.push(relativeTarget);
    }
  }
}
assert.deepEqual(
  docsPaths.filter((value) => !reachable.has(value)),
  [],
  'docs/README.md does not reach every maintained Markdown document',
);

const capabilityManifest = JSON.parse(
  await readFile(path.join(root, 'docs/data/capability-manifest.json'), 'utf8'),
);
const readme = documents.get('README.md');
const appGuide = documents.get('docs/guides/configure-application.md');
const hostGuide = documents.get('docs/reference/host-configuration.md');
for (const [guide, file] of [
  [appGuide, 'app/workerlet.json'],
  [appGuide, 'app/bundle.mjs'],
  [appGuide, 'host.json'],
  [hostGuide, 'host-managed.json'],
]) {
  const source = await readFile(path.join(root, 'examples/configuration', file), 'utf8');
  assert.ok(
    guide.replaceAll('\r\n', '\n').includes(source.trim().replaceAll('\r\n', '\n')),
    `Configuration guide does not match examples/configuration/${file}`,
  );
}
const perfIndex = await readFile(path.join(root, 'perf-site/index.html'), 'utf8');
for (const id of ['step-code-esbuild', 'step-code-esbuild-win']) {
  const snippet = perfIndex.split(`id="${id}">`)[1]?.split('</pre>')[0];
  assert.ok(snippet?.includes('--conditions=workerd,worker'), `${id} omits Worker exports`);
}
const sandboxPages = [
  ['README.md', readme],
  ['docs/reference/platform-support.md', documents.get('docs/reference/platform-support.md')],
  ['perf-site/index.html', perfIndex],
];
for (const [name, page] of sandboxPages) {
  for (const control of ['Landlock', 'Seatbelt', 'Job Object', '--strict-sandbox on']) {
    assert.ok(page.includes(control), `${name} omits native sandbox control ${control}`);
  }
}
const nodeGuide = documents.get('docs/guides/use-nodejs-compat.md');
const builtins = await readFile(path.join(root, 'src/common/node_builtin_modules.h'), 'utf8');
const supported = builtins.match(/kSupportedNodeBuiltinModules\[\] = \{([^}]+)\}/)[1];
const moduleRows = nodeGuide
  .split('## Check your dependencies')[1]
  .split('### Common migration issues')[0];
const documentedModules = moduleRows
  .split('\n')
  .filter((line) => line.startsWith('| '))
  .slice(2);
assert.deepEqual(
  documentedModules.flatMap((line) => [...line.matchAll(/`([\w/]+)`/g)].map((m) => m[1])).sort(),
  [...supported.matchAll(/"node:([^"]+)"/g)].map((m) => m[1]).sort(),
  'The Node.js migration guide must list every supported built-in exactly once',
);
const contributing = documents.get('CONTRIBUTING.md');
const securityPolicy = documents.get('SECURITY.md');
const architecture = documents.get('docs/design/runtime/runtime-architecture.md');
const hostDesign = documents.get('docs/design/host/host-architecture.md');
const performanceGuide = documents.get('docs/reference/benchmarks.md');
const testingGuide = documents.get('docs/guides/run-tests.md');
const capabilityPolicy = documents.get('docs/reference/security/capability-policy.md');
const modulePermissions = documents.get('docs/reference/security/module-permissions.md');
for (const moduleName of capabilityManifest.modules.built_and_available) {
  assert.ok(
    readme.includes(`\`${moduleName}\``),
    `README.md does not list current module ${moduleName}`,
  );
  assert.ok(
    capabilityPolicy.includes(`\`${moduleName}\``),
    `capability-policy.md does not explain current module ${moduleName}`,
  );
  assert.ok(
    modulePermissions.includes(`\`${moduleName}\``),
    `module-permissions.md does not explain current module ${moduleName}`,
  );
}
for (const permissionName of Object.keys(capabilityManifest.permissions)) {
  assert.ok(
    modulePermissions.includes(`\`${permissionName}\``),
    `module-permissions.md does not explain permission ${permissionName}`,
  );
}

for (const requiredFragment of [
  'cmake --install build-release',
  '<workerlet/runtime.hpp>',
  'When `egress_policy == NULL` and `capability_policy->net_policy == NULL`, all egress Fetch requests are denied.',
  '`strict_sandbox` is off by default',
  '`tjs:*` modules cannot be enabled through configuration',
  '`WORKERLET_EVENT_READY.flags` contains the sandbox features required by the deployment',
]) {
  assert.ok(
    readme.includes(requiredFragment),
    `README.md is missing user-facing configuration guidance: ${requiredFragment}`,
  );
}

assert.ok(
  !readme.includes('v0.2.0-rc.04'),
  'README.md still points users at a release that did not carry install.sh',
);
for (const [documentName, content] of [
  ['CONTRIBUTING.md', contributing],
  ['SECURITY.md', securityPolicy],
]) {
  assert.ok(
    content.includes('workerlet v0.7'),
    `${documentName} must identify the current 0.7 series`,
  );
}
assert.ok(
  contributing.includes('examples/elysia-reference'),
  'CONTRIBUTING.md omits the Elysia example dependency install',
);
const frameworks = await readFile(path.join(root, 'docs/reference/frameworks/README.md'), 'utf8');
for (const [directory, dependency, name] of [
  ['hono', 'hono', 'Hono'],
  ['itty-router', 'itty-router', 'itty-router'],
  ['h3-v2', 'h3', 'H3'],
  ['elysia', 'elysia', 'Elysia'],
]) {
  const manifest = path.join(root, 'examples', directory + '-reference', 'package.json');
  const version = JSON.parse(await readFile(manifest, 'utf8')).dependencies[dependency];
  assert.ok(
    architecture.includes(name + ' ' + version),
    'Architecture version mismatch for ' + name,
  );
  assert.ok(
    frameworks.includes('](' + directory + '.md) | ' + version + ' |'),
    'Framework matrix version mismatch for ' + name,
  );
}
for (const staleClaim of [
  'The current tree has no benchmark runner',
  'The current tree has no `bench/`',
]) {
  assert.ok(
    !hostDesign.includes(staleClaim),
    `docs/design/host/host-architecture.md contains stale current-state claim: ${staleClaim}`,
  );
}

for (const [documentName, content, requiredFragments] of [
  [
    'docs/design/runtime/runtime-architecture.md',
    architecture,
    [
      'Platform support splits into two independent commitments: native development and production isolation.',
      'The Windows native development toolchain has been delivered since v0.1.2.',
      'The host decides which capabilities it needs and verifies the actual features at READY.',
      'The runtime implements process creation, IPC, termination/reclamation, and OS sandboxing.',
    ],
  ],
  [
    'docs/design/host/host-architecture.md',
    hostDesign,
    [
      'not part of the M1 release gate; M1A',
      'M1A + M1B are delivered as one implementation batch',
      'M1A: the benchmark-minimal single-worker data plane',
      'Run the first 15.7 baseline immediately after green',
      'TSan may come after that first baseline',
      'must precede M1C acceptance and the M2 multi-worker implementation',
      'M1C/M1D',
      'call `capsid_worker_fd()` directly',
      'not implemented on Windows machines/hosted runners',
      'seccomp/Landlock bits express different guarantees',
    ],
  ],
  [
    'docs/guides/run-tests.md',
    documents.get('docs/guides/run-tests.md'),
    [
      'TSan (M1C gate)',
      'must pass before M1C acceptance',
      'Do not mix with ASan, UBSan, LTO, fuzz, or benchmark runs',
      'Any report from first-party code fails',
      'personality(ADDR_NO_RANDOMIZE)',
      'seccomp=unconfined',
    ],
  ],
  [
    'docs/reference/benchmarks.md',
    performanceGuide,
    [
      'the first round does not wait for request body, streaming, cancel, or timeout to be implemented',
      'Once those contracts land, they must be benchmarked on the same runner',
    ],
  ],
  [
    'docs/guides/run-tests.md',
    testingGuide,
    [
      'Windows native-dev uses the `windows-latest` hosted runner',
      'Windows cross-compilation, Wine, WSL2, or a Linux container cannot substitute for hosted native Windows execution evidence',
      'All five job classes produce hosted evidence',
    ],
  ],
]) {
  const contractContent = sourceSnapshots.get(documentName) ?? content;
  for (const fragment of requiredFragments) {
    assert.ok(
      contractContent.includes(fragment),
      `${documentName} is missing the frozen platform contract: ${fragment}`,
    );
  }
}

const removedDocuments = [
  'docs/host-architecture-plan.md',
  'docs/project-status.md',
  'docs/txiki-upgrade-report.md',
  'docs/txiki-upgrade-report.json',
];
for (const relativePath of removedDocuments) {
  await assert.rejects(
    access(path.join(root, relativePath)),
    `${relativePath} is a removed snapshot or superseded document`,
  );
}

const currentDocs = [...documents.values()].join('\n');
for (const staleFragment of [
  'host-architecture-plan.md',
  'project-status.md',
  'txiki-upgrade-report.md',
  'bench/README.md',
  '](../bench/results/',
  'vue-ssr-sweep-r1-20260730',
  'app-v2.ts',
  'app-v3.ts',
  'add_argument("--rounds"',
  '--rounds 3',
  'other ordinary extensions remain unavailable',
]) {
  assert.ok(
    !currentDocs.includes(staleFragment),
    `current documentation contains stale fragment: ${staleFragment}`,
  );
}

const currentStatus = JSON.parse(
  await readFile(path.join(root, 'docs/data/current-status.json'), 'utf8'),
);
const profileV2 = JSON.parse(
  await readFile(path.join(root, 'tests/wpt/workerd-default-profile-v2.json'), 'utf8'),
);
assert.equal(currentStatus.developmentBranch, 'main');
assert.equal(currentStatus.stable.channel, 'stable');
assert.equal(currentStatus.stable.tag, 'v0.6.1');
assert.equal(currentStatus.stable.draft, false);
assert.equal(currentStatus.stable.prerelease, false);
assert.equal(currentStatus.stable.githubLatest, true);
assert.equal(currentStatus.prerelease, null);
assert.equal(currentStatus.githubLatest.tag, 'v0.6.1');
const { repository } = JSON.parse(
  await readFile(path.join(root, 'docs/data/release-status.json'), 'utf8'),
);
const targetVersion = currentStatus.stable.runtimeVersion;
const targetTag = currentStatus.stable.tag;
assert.equal(targetTag, `v${targetVersion}`);
const targetReleaseUrl = `https://github.com/${repository}/releases/tag/${targetTag}`;
const releaseDownloadBase = `https://github.com/${repository}/releases/download/${targetTag}`;
const installerUrl = `${releaseDownloadBase}/install.sh`;
const sdkTag = `v${currentStatus.runtime.version}`;
assert.ok(readme.includes('](docs/guides/install-packages.md)'));
assert.ok(readme.includes('](docs/guides/build-from-source.md)'));
const sdkHeader = await readFile(path.join(root, 'include/workerlet/runtime.h'), 'utf8');
const abiVersion = sdkHeader.match(/^#define WORKERLET_ABI_VERSION (\d+)u$/m)[1];
assert.ok(readme.includes(`The ${sdkTag} SDK uses C ABI v${abiVersion}.`));
const embeddingApi = documents.get('docs/reference/embedding-api.md');
assert.ok(
  embeddingApi.includes(`The ${sdkTag} SDK uses ABI v${abiVersion},`),
  `docs/reference/embedding-api.md banner must match WORKERLET_ABI_VERSION=${abiVersion}`,
);
assert.ok(
  embeddingApi.includes(`The current \`WORKERLET_ABI_VERSION == ${abiVersion}\``),
  `docs/reference/embedding-api.md must state WORKERLET_ABI_VERSION == ${abiVersion}`,
);
assert.ok(
  readme.includes('workerlet --version') && readme.includes('workerlet --app-dir .'),
  'Quick Start must check the local Host and launch the application',
);
const installGuide = documents.get('docs/guides/install-packages.md');
assert.ok(
  installGuide.includes(`| Official release (\`Latest\`) | [${targetTag}](${targetReleaseUrl}) |`),
  `docs/guides/install-packages.md must identify ${targetTag} as Official release (Latest)`,
);
assert.ok(
  installGuide.includes(`\`${currentStatus.stable.sourceCommit}\``),
  `docs/guides/install-packages.md must record the qualified commit for ${currentStatus.stable.tag}`,
);
assert.ok(
  installGuide.includes(`Current official release (\`${targetTag}\`):`),
  `docs/guides/install-packages.md install section must advertise ${targetTag}`,
);
// Transition gate (v0.7.1 rename): pre-v0.7.1 releases published under the
// legacy archive prefix and repository env var; v0.7.1+ releases use workerlet.
const targetParts = targetVersion.split('.').map(Number);
const isPreRenameRelease =
  targetParts[0] === 0 && (targetParts[1] < 7 || (targetParts[1] === 7 && targetParts[2] < 1));
const archivePrefix = isPreRenameRelease ? 'cap' + 'sid' : 'workerlet';
const repoEnvVar = isPreRenameRelease ? 'CAP' + 'SID_REPO' : 'WORKERLET_REPO';
assert.ok(
  installGuide.includes(`curl -fsSL ${installerUrl}`) &&
    installGuide.includes(`| ${repoEnvVar}=${repository} bash -s -- ${targetTag}`) &&
    installGuide.includes(
      `| ${repoEnvVar}=${repository} bash -s -- --prefix "$HOME/opt/${archivePrefix}" ${targetTag}`,
    ),
  `docs/guides/install-packages.md must keep Linux/macOS install.sh URL and ${targetTag} arguments synchronized`,
);
const linuxGnuX64 = `${archivePrefix}-${targetVersion}-linux-gnu-x86_64.tar.gz`;
const linuxMuslX64 = `${archivePrefix}-${targetVersion}-linux-musl-x86_64.tar.gz`;
const winX64 = `${archivePrefix}-${targetVersion}-windows-x86_64.zip`;
assert.ok(
  installGuide.includes(`wget -q ${releaseDownloadBase}/${linuxGnuX64}{,.sha256}`) &&
    installGuide.includes(`sha256sum -c ${linuxGnuX64}.sha256`) &&
    installGuide.includes(`tar -xzf ${linuxGnuX64}`) &&
    installGuide.includes(`wget -q ${releaseDownloadBase}/${linuxMuslX64}{,.sha256}`) &&
    installGuide.includes(`sha256sum -c ${linuxMuslX64}.sha256`) &&
    installGuide.includes(`tar -xzf ${linuxMuslX64}`),
  `docs/guides/install-packages.md manual Linux download examples must match ${targetTag}`,
);
assert.ok(
  installGuide.includes(`$base = '${releaseDownloadBase}'`) &&
    installGuide.includes(`$archive = '.\\${winX64}'`) &&
    installGuide.includes(`Invoke-WebRequest "$base/${winX64}" -OutFile $archive`) &&
    installGuide.includes(`Invoke-WebRequest "$base/${winX64}.sha256" -OutFile $sidecar`) &&
    installGuide.includes(`DestinationPath "$HOME\\${archivePrefix}-${targetVersion}"`),
  `docs/guides/install-packages.md Windows PowerShell commands must match ${targetTag}`,
);
for (const archiveName of [
  `${archivePrefix}-${targetVersion}-linux-gnu-x86_64.tar.gz`,
  `${archivePrefix}-${targetVersion}-linux-gnu-arm64.tar.gz`,
  `${archivePrefix}-${targetVersion}-linux-musl-x86_64.tar.gz`,
  `${archivePrefix}-${targetVersion}-linux-musl-arm64.tar.gz`,
  `${archivePrefix}-${targetVersion}-darwin-arm64.tar.gz`,
  `${archivePrefix}-${targetVersion}-darwin-x86_64.tar.gz`,
  `${archivePrefix}-${targetVersion}-windows-x86_64.zip`,
]) {
  assert.ok(
    installGuide.includes(`\`${archiveName}\``),
    `docs/guides/install-packages.md must list release archive ${archiveName}`,
  );
}
assert.ok(
  !installGuide.includes('releases/download/v0.4.2') &&
    !installGuide.includes('releases/download/v0.4.3') &&
    !installGuide.includes('releases/download/v0.5.0') &&
    !installGuide.includes('releases/download/v0.5.1') &&
    !installGuide.includes('releases/download/v0.5.2') &&
    !installGuide.includes('releases/download/v0.6.0') &&
    !installGuide.includes('Official release (`Latest`) | [v0.4.2]') &&
    !installGuide.includes('Official release (`Latest`) | [v0.4.3]') &&
    !installGuide.includes('Official release (`Latest`) | [v0.5.0]') &&
    !installGuide.includes('Official release (`Latest`) | [v0.5.1]') &&
    !installGuide.includes('Official release (`Latest`) | [v0.5.2]') &&
    !installGuide.includes('Official release (`Latest`) | [v0.6.0]'),
  'docs/guides/install-packages.md must not direct current installs to superseded v0.4.2, v0.4.3, v0.5.0, v0.5.1, v0.5.2, or v0.6.0',
);
const buildFromSourceGuide = documents.get('docs/guides/build-from-source.md');
assert.ok(
  buildFromSourceGuide.includes('git clone --recurse-submodules') &&
    buildFromSourceGuide.includes('--branch <tag>'),
  'The source guide must explain how to clone submodules and select a release tag',
);
assert.equal(currentStatus.runtime.sourceCommit, currentStatus.stable.sourceCommit);
assert.equal(currentStatus.runtime.sourceTree, currentStatus.stable.sourceTree);
assert.equal(currentStatus.runtime.version, '0.7.2');
const notesPath = `release-notes/v${currentStatus.runtime.version}.md`;
assert.ok(readme.includes(`(${notesPath})`), 'README must link the checkout release notes');
const notes = await readFile(path.join(root, notesPath), 'utf8');
for (const [, target] of notes.matchAll(/\[[^\]]*\]\(([^)\s]+)\)/g)) {
  assert.match(target, /^(?:https:\/\/|#)/, `Relative link in GitHub release body ${target}`);
}
assert.equal(notes.split(/\r?\n/, 1)[0], `# workerlet v${currentStatus.runtime.version}`);
assert.equal(currentStatus.runtime.publicAbi, 8);
assert.equal(currentStatus.runtime.defaultWireVersion, 4);
assert.equal(currentStatus.checkout.kind, 'runtime-feature-successor');
assert.equal(currentStatus.checkout.branch, 'main');
assert.equal(currentStatus.checkout.baseCommit, currentStatus.stable.sourceCommit);
const buildChangeKeys = Object.keys(currentStatus.checkout.buildInputChanges).sort();
for (const requiredBuildKey of [
  'CMakeLists.txt',
  'cmake/workerlet-config.cmake.in',
  'cmake/workerlet-package.cmake',
  'cmake/workerlet-package-platform.cmake',
  'cmake/test-workerlet-product-names.cmake',
  'cmake/GeneratePackageArtifacts.cmake',
  'cmake/PrepareTxiki.cmake',
  'cmake/TestTxikiOverlayAudit.cmake',
  'cmake/ValidatePackageMetadata.cmake',
  'cmake/build_host.cmake',
  'cmake/build_tests.cmake',
  'cmake/build_worker.cmake',
]) {
  assert.ok(
    buildChangeKeys.includes(requiredBuildKey),
    `v0.7.1 buildInputChanges missing ${requiredBuildKey}`,
  );
}
const runtimeChangeKeys = Object.keys(currentStatus.checkout.runtimeInputChanges).sort();
assert.ok(runtimeChangeKeys.length > 0, 'v0.7.1 checkout declares runtime input changes');
for (const requiredRuntimeKey of [
  'include/workerlet/runtime.h',
  'include/workerlet/runtime.hpp',
  'include/workerlet/worker_embed.h',
  'src/common/ipc_validation.cc',
  'src/common/sandbox_win32_token.cc',
  'src/runtime/client.cc',
  'src/runtime/sandboxed_compile.cc',
  'src/worker/sandbox.cc',
  'src/worker/sandbox_darwin.cc',
  'src/worker/sandbox_win32.cc',
  'src/worker/worker_entry.cc',
  'src/worker/worker_main.cc',
  'src/worker/worker_binding_rpc.cc',
  'src/worker/worker_channels.cc',
  'src/worker/worker_lifecycle_reclaim.cc',
  'src/worker/worker_runtime.cc',
  'src/worker/worker_runtime_internal.h',
  'src/worker/worker_stream_pump.cc',
  'src/worker/sqlite_policy.c',
  'src/worker/sqlite_bigram.c',
  'js/binding-rpc-bridge.js',
]) {
  assert.ok(
    runtimeChangeKeys.includes(requiredRuntimeKey),
    `v0.7.1 runtimeInputChanges missing ${requiredRuntimeKey}`,
  );
}
const vendorPatchKeys = Object.keys(currentStatus.checkout.vendorPatchChanges).sort();
for (const requiredPatchKey of [
  'patches/txiki/0001-quickjs-workerlet-embedder-and-hard-unwind.patch',
  'patches/txiki/0002-quickjs-turbo-integration.patch',
  'patches/txiki/0003-build-restricted-core-and-lws-flags.patch',
  'patches/txiki/0004-restricted-runtime-core-and-microtasks.patch',
  'patches/txiki/0005-restricted-modules-and-capability-gates.patch',
  'patches/txiki/0006-standards-event-target-and-fetch.patch',
  'patches/txiki/0007-webassembly-resource-imports-and-wasi-gates.patch',
  'patches/txiki/0008-lws-dual-key-pool-and-h2-sid1-accounting.patch',
  'patches/txiki/0009-httpclient-pre-resolve-and-policy-pool.patch',
  'patches/txiki/0010-async-local-storage-slots.patch',
  'patches/web-streams/0001-workerd-byte-profile.patch',
  'vendor/quickjs-turbo',
  'vendor/jansson/CMakeLists.txt',
  'vendor/sqlite-vec/VENDOR.txt',
]) {
  assert.ok(
    vendorPatchKeys.includes(requiredPatchKey),
    `v0.7.1 vendorPatchChanges missing ${requiredPatchKey}`,
  );
}
assert.equal(
  currentStatus.checkout.releaseQualificationInherited,
  false,
  'post-publication runtime-feature-successor commits do not inherit binary qualification beyond the tagged release',
);
assert.match(
  currentStatus.runtime.sourceScope,
  /qualified stable interface baseline \(v0\.6\.1\); current checkout has declared engine, build, and runtime changes/,
);
assert.equal(currentStatus.conformance.referenceProfile, profileV2.id);
assert.deepEqual(
  currentStatus.conformance.rawFailingFiles.map((value) => value.path),
  profileV2.conflicts.map((value) => value.path),
);
assert.equal(currentStatus.qualification.ordinarySuitePassed, true);
assert.equal(currentStatus.qualification.standardsConformanceClaimed, false);
assert.equal(currentStatus.performance.measurementBuild, 'local-rebuild');
assert.equal(currentStatus.performance.matchesPublishedReleaseSource, false);
assert.equal(currentStatus.performance.sourceCommit, '2a1a5f8f4d64a0780a78b993ec8a6d4befb52f73');
assert.equal(currentStatus.performance.evidenceFiles, 2097);
assert.equal(currentStatus.performance.servingResponsesChecked, 145443544);
assert.equal(currentStatus.performance.matchedComparison.publicationEligible, false);
assert.equal(
  currentStatus.performance.matchedComparison.runs[1].commit,
  currentStatus.performance.sourceCommit,
);
assert.equal(currentStatus.performance.density['warm@1m'].count, 1007);
assert.equal(currentStatus.performance.sourceTag, '');
assert.equal(currentStatus.performance.representsPublishedRelease, false);
assert.equal(
  currentStatus.performance.publishedReleasePerformanceMeasured,
  false,
  'the main local-rebuild measurement is not relabeled as a published release asset benchmark',
);
assert.ok(
  documents.get('docs/reference/web-conformance.md').includes('workerd-default-profile-v2.json'),
);
assert.ok(
  documents.get('docs/reference/embedding-api.md').includes('workerlet_worker_channel_confirm'),
);
const configV2SchemaDoc = documents.get('docs/design/host/config-v2-schema.md');
for (const fragment of ['"engine": {', '"deny": [', 'engine.deny', 'WORKERLET_PERMISSION_ENGINE']) {
  assert.ok(
    configV2SchemaDoc.includes(fragment),
    `docs/design/host/config-v2-schema.md is missing permissions.engine schema coverage: ${fragment}`,
  );
}

const coveredDocs = coverage.documents.filter(
  (value) => value.path.startsWith('docs/') && value.path.endsWith('.md'),
);
assert.deepEqual(
  coveredDocs.map((value) => value.path).sort(),
  documentPaths.filter((value) => value.startsWith('docs/')).sort(),
  'every docs page has a review disposition',
);
for (const document of coverage.documents) {
  assert.ok(
    [
      'current-reference',
      'historical-plan-or-journal',
      'historical-translation',
      'immutable-evidence',
      'release-history',
    ].includes(document.kind),
  );
  assert.equal(document.reviewed, true, `${document.path}: review is incomplete`);
  assert.ok(
    ['exact-bytes', 'canonical-lf-text'].includes(document.hashMode),
    `${document.path}: known coverage digest semantics`,
  );
  const bytes = await readFile(path.join(root, document.path));
  if (document.lineCount !== undefined) {
    const lines = bytes
      .toString('utf8')
      .replace(/\r?\n$/, '')
      .split('\n').length;
    assert.equal(document.lineCount, lines, `${document.path}: review line count is stale`);
  }
  const input =
    document.hashMode === 'exact-bytes'
      ? bytes
      : Buffer.from(bytes.toString('utf8').replace(/\r\n/g, '\n'), 'utf8');
  assert.equal(
    createHash('sha256').update(input).digest('hex'),
    document.sha256,
    `${document.path}: coverage data is stale`,
  );
}
const actualKindCounts = {};
for (const document of coverage.documents) {
  actualKindCounts[document.kind] = (actualKindCounts[document.kind] ?? 0) + 1;
}
assert.deepEqual(
  coverage.counts,
  actualKindCounts,
  'documentation-coverage.json counts must match per-kind document totals',
);

console.log(
  `current docs: ${documents.size} documents, ${archivedSnapshots} archived snapshots hash-checked, ` +
    `${capabilityManifest.modules.built_and_available.length} modules verified`,
);
