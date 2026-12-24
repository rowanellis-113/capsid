import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { once } from 'node:events';
import { access, mkdtemp, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join, resolve } from 'node:path';
import { createInterface } from 'node:readline';
import { pathToFileURL } from 'node:url';
import { parseArgs } from 'node:util';
import { build } from 'esbuild';

const { values } = parseArgs({
  options: { 'build-dir': { type: 'string', default: 'build-release' } },
});
const suffix = process.platform === 'win32' ? '.exe' : '';
const host = resolve(values['build-dir'], 'capsid-host' + suffix);
const worker = resolve(values['build-dir'], 'capsid-worker' + suffix);
await Promise.all([access(host), access(worker)]);

const cases = [
  {
    csv: 'π,2\r\n"apples, red",3\r\n',
    rows: [
      { item: 'π', count: 2 },
      { item: 'apples, red', count: 3 },
    ],
  },
  { csv: '🍋,5\n', rows: [{ item: '🍋', count: 5 }] },
];

async function readRows(response) {
  const body = await response.text();
  assert.equal(response.status, 200, body);
  const { id, rows } = JSON.parse(body);
  assert.match(id, /^[A-Za-z0-9_-]{16}$/, 'nanoid must return a 16-character URL-safe ID');
  return rows;
}

async function testWorker(dir, app) {
  const child = spawn(
    host,
    ['--app-dir', dir, '--worker', worker, '--listen', '127.0.0.1:0', '--ready-fd', '1'],
    { stdio: ['ignore', 'pipe', 'inherit'] },
  );
  const lines = createInterface({ input: child.stdout });
  const closed = once(child, 'close');
  const timeout = setTimeout(() => child.kill('SIGKILL'), 30000);
  try {
    const [line] = await Promise.race([
      once(lines, 'line'),
      closed.then(([code, signal]) => {
        throw new Error(`Host exited before readiness (${code ?? signal})`);
      }),
    ]);
    const ready = JSON.parse(line);
    assert.equal(ready.schema, 'capsid-host-ready-v1');
    const url = `http://127.0.0.1:${ready.port}/`;
    for (const { csv, rows } of cases) {
      const request = new Request(url, {
        method: 'POST',
        body: csv,
        signal: AbortSignal.timeout(10000),
      });
      const reference = await readRows(await app.fetch(request.clone()));
      assert.deepEqual(reference, rows, 'Node.js reference');
      assert.deepEqual(await readRows(await fetch(request)), reference, 'Capsid nodejs_compat');
    }
  } finally {
    lines.close();
    child.kill();
    await closed.finally(() => clearTimeout(timeout));
  }
  // Windows terminates the process directly instead of delivering SIGTERM.
  if (process.platform !== 'win32') assert.equal(child.exitCode, 0, 'Host shutdown');
}

const dir = await mkdtemp(join(tmpdir(), 'capsid-node-compat-'));
try {
  const bundle = join(dir, 'bundle.mjs');
  await build({
    entryPoints: ['tests/fixtures/nodejs_compat_packages.mjs'],
    bundle: true,
    format: 'esm',
    platform: 'node',
    target: 'es2022',
    outfile: bundle,
  });
  await writeFile(
    join(dir, 'capsid.json'),
    JSON.stringify({
      apiVersion: 'capsid/app-v3',
      compatibility: { flags: ['nodejs_compat'] },
    }),
  );
  const { default: app } = await import(pathToFileURL(bundle));
  await testWorker(dir, app);
  console.log('nodejs_compat passed: csv-parse, get-stream and nanoid on Node.js and Capsid');
} finally {
  await rm(dir, { recursive: true, force: true });
}
