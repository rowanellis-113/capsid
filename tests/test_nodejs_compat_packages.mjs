import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { once } from 'node:events';
import { access, mkdtemp, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join, resolve } from 'node:path';
import { createInterface } from 'node:readline';
import { pathToFileURL } from 'node:url';
import { parseArgs } from 'node:util';
import { Worker } from 'node:worker_threads';
import { build } from 'esbuild';
import { readLock, verifyBinary } from '../tools/workerd-reference.mjs';
import { waitForWorkerdListen } from './helpers/workerd_listener_control.mjs';

const { values } = parseArgs({
  options: {
    'build-dir': { type: 'string', default: 'build-release' },
    workerd: { type: 'string' },
  },
});
const suffix = process.platform === 'win32' ? '.exe' : '';
const host = resolve(values['build-dir'], 'workerlet' + suffix);
const worker = resolve(values['build-dir'], 'workerlet-core' + suffix);
await Promise.all([access(host), access(worker)]);
const lock = values.workerd === undefined ? undefined : readLock();
if (lock) verifyBinary(values.workerd, lock);

const cases = [
  {
    csv: 'π,2\r\n"apples, red",3\r\n',
    rows: [
      { item: 'π', count: 2 },
      { item: 'apples, red', count: 3 },
    ],
    markup: '<p>&lt;items&gt; &amp; 5</p>',
  },
  {
    csv: '🍋,7\n',
    rows: [{ item: '🍋', count: 7 }],
    markup: '<p>&lt;items&gt; &amp; 7</p>',
  },
];

async function bundlePackages(outfile, conditions) {
  const entry = 'tests/fixtures/nodejs_compat_packages.mjs';
  const { metafile } = await build({
    entryPoints: [entry],
    bundle: true,
    format: 'esm',
    platform: 'neutral',
    conditions,
    external: ['node:*'],
    define: { 'process.env.NODE_ENV': '"production"' },
    target: 'es2022',
    metafile: true,
    outfile,
  });

  // Check the fixture's direct imports. A transitive import can select a different entry.
  const cloudflare = conditions.includes('workerd');
  const adapter = cloudflare ? 'cloudflare' : 'generic';
  const entries = Object.fromEntries(
    metafile.inputs[entry].imports
      .filter((item) => !item.external)
      .map((item) => [item.original, item.path]),
  );
  assert.deepEqual(
    entries,
    {
      'csv-parse/sync': 'node_modules/csv-parse/lib/sync.js',
      'get-stream': 'node_modules/get-stream/source/index.js',
      h3: `node_modules/h3/dist/_entries/${adapter}.mjs`,
      nanoid: 'node_modules/nanoid/index.js',
      'node-fetch-native': 'node_modules/node-fetch-native/dist/native.mjs',
      ofetch: 'node_modules/ofetch/dist/index.mjs',
      react: 'node_modules/react/index.js',
      'react-dom/server': cloudflare
        ? 'node_modules/react-dom/server.edge.js'
        : 'node_modules/react-dom/server.browser.js',
      'solid-js': 'node_modules/solid-js/dist/server.js',
      srvx: `node_modules/srvx/dist/adapters/${adapter}.mjs`,
    },
    `npm exports for ${conditions}`,
  );
  console.log(`conditions=${conditions}:`, entries);
}

function checkResponse({ status, body }, { rows, markup }, label) {
  assert.equal(status, 200, `${label}: ${body}`);
  const { id, ...actual } = JSON.parse(body);
  assert.match(id, /^[A-Za-z0-9_-]{16}$/, `${label}: nanoid`);
  assert.deepEqual(actual, { rows, markup }, label);
  return actual;
}

async function nodeReference(bundle) {
  // React's browser entry keeps a MessageChannel open for its scheduler.
  const thread = new Worker(new URL('./helpers/nodejs_compat_reference.mjs', import.meta.url), {
    workerData: { bundle: pathToFileURL(bundle).href, inputs: cases.map(({ csv }) => csv) },
  });
  try {
    const [results] = await once(thread, 'message', { signal: AbortSignal.timeout(15000) });
    assert.equal(results.length, cases.length);
    return results.map((result, i) => checkResponse(result, cases[i], 'Node.js'));
  } finally {
    await thread.terminate();
  }
}

async function hostPort(child) {
  const lines = createInterface({ input: child.stdout });
  try {
    const [line] = await once(lines, 'line');
    const ready = JSON.parse(line);
    assert.equal(ready.schema, 'workerlet-ready-v1');
    return ready.port;
  } finally {
    lines.close();
  }
}

async function checkServer(child, label, expected, getPort) {
  const closed = once(child, 'close');
  const timeout = setTimeout(() => child.kill('SIGKILL'), 30000);
  try {
    const port = await Promise.race([
      getPort(child),
      closed.then(([code, signal]) => {
        throw new Error(`${label} exited before readiness (${code ?? signal})`);
      }),
    ]);
    for (const [i, test] of cases.entries()) {
      const response = await fetch(`http://127.0.0.1:${port}/`, {
        method: 'POST',
        body: test.csv,
        signal: AbortSignal.timeout(10000),
      });
      const result = { status: response.status, body: await response.text() };
      assert.deepEqual(checkResponse(result, test, label), expected[i], label);
    }
  } finally {
    child.kill();
    await closed.finally(() => clearTimeout(timeout));
  }
  // Windows terminates the process directly instead of delivering SIGTERM.
  if (process.platform !== 'win32') assert.equal(child.exitCode, 0, label + ' shutdown');
  console.log(`${label}: ${cases.length} requests passed`);
}

async function run(conditions) {
  const dir = await mkdtemp(join(tmpdir(), 'workerlet-node-compat-'));
  try {
    const bundle = join(dir, 'bundle.mjs');
    await bundlePackages(bundle, conditions);
    const expected = await nodeReference(bundle);
    await writeFile(
      join(dir, 'workerlet.json'),
      JSON.stringify({
        apiVersion: 'workerlet/app-v3',
        compatibility: { flags: ['nodejs_compat'] },
      }),
    );
    const child = spawn(
      host,
      ['--app-dir', dir, '--worker', worker, '--listen', '127.0.0.1:0', '--ready-fd', '1'],
      { stdio: ['ignore', 'pipe', 'inherit'] },
    );
    await checkServer(child, 'workerlet nodejs_compat', expected, hostPort);

    if (lock) {
      const config = join(dir, 'config.capnp');
      await writeFile(
        config,
        `using Workerd = import "/workerd/workerd.capnp";
const config :Workerd.Config = (
  services = [(name = "main", worker = (
    compatibilityDate = ${JSON.stringify(lock.compatibility_date)},
    compatibilityFlags = ${JSON.stringify(lock.compatibility_flags)},
    modules = [(name = "main", esModule = embed "bundle.mjs")]
  ))],
  sockets = [(name = "http", address = "127.0.0.1:0", http = (), service = "main")]
);`,
      );
      const reference = spawn(values.workerd, ['serve', config, '--control-fd=3'], {
        stdio: ['ignore', 'ignore', 'inherit', 'pipe'],
      });
      await checkServer(reference, lock.binary_version_string, expected, async (server) => {
        const { port } = await waitForWorkerdListen(server, 10000);
        return port;
      });
    }
  } finally {
    await rm(dir, { recursive: true, force: true });
  }
}

await run(['workerd', 'worker']);
await run(['worker']);
