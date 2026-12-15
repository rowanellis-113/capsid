import assert from 'node:assert/strict';
import fs from 'node:fs';
import http from 'node:http';
import os from 'node:os';
import path from 'node:path';
import { execFileSync, spawn } from 'node:child_process';
import net from 'node:net';

const args = new Map();
for (let i = 2; i < process.argv.length; i += 2) {
  args.set(process.argv[i], process.argv[i + 1]);
}
const hostBin = args.get('--host');
const workerBin = args.get('--worker');
assert.ok(hostBin && workerBin, '--host and --worker are required');

function getFreePort() {
  return new Promise((resolve, reject) => {
    const srv = net.createServer();
    srv.listen(0, '127.0.0.1', () => {
      const { port } = srv.address();
      srv.close(() => resolve(port));
    });
    srv.on('error', reject);
  });
}

async function waitForJson(url, proc, stderrRef, timeoutMs = 10000) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    if (proc.exitCode !== null) {
      throw new Error(`host exited (${proc.exitCode}): ${stderrRef.text}`);
    }
    try {
      const res = await fetch(url);
      if (res.ok) {
        return await res.json();
      }
    } catch {
      // retry until listening
    }
    await new Promise((r) => setTimeout(r, 25));
  }
  throw new Error(`timeout waiting for ${url}; stderr=${stderrRef.text}`);
}

const APP_SOURCE = `
// UTF-8 comment: 你好 capsid
function regularFn(a, b = 1) { return a + b; }
async function asyncFn(x) { return await Promise.resolve(x * 2); }
function* genFn(n) { yield n; }
class ExplicitClass {
  constructor(v) { this.v = v; }
  method(k) { return this.v + k; }
  get val() { return this.v; }
}
class DefaultCtorClass {
  ping() { return "pong"; }
}
const exprArrow = (x, y) => x * y + 3;
const blockArrow = (z) => {
  throw new Error("boom-" + z);
};

export default {
  async fetch(req, env) {
    let stack = "";
    try {
      blockArrow(42);
    } catch (e) {
      stack = String(e.stack || "");
    }
    return new Response(JSON.stringify({
      regular: regularFn.toString(),
      asyncFn: asyncFn.toString(),
      genFn: genFn.toString(),
      explicitClass: ExplicitClass.toString(),
      isExplicitClass: /^class\\s/.test(ExplicitClass.toString()),
      defaultCtorClass: DefaultCtorClass.toString(),
      isDefaultClass: /^class\\s/.test(DefaultCtorClass.toString()),
      method: ExplicitClass.prototype.method.toString(),
      exprArrow: exprArrow.toString(),
      blockArrow: blockArrow.toString(),
      stackLoc: stack.split("\\n").map((l) => l.replace(/file:\\/\\/[^\\s)]+(?=:\\d+:\\d+)/, "FILE")).slice(0, 2),
    }), { headers: { "content-type": "application/json" } });
  },
};
${'// padding line to exceed 4 KiB local bytecode cache threshold\n'.repeat(80)}
`;

async function runHostCase(modeArgs, workers, mutateDiskWhileRunning) {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'capsid-lbc-e2e-'));
  try {
    const entryPath = path.join(dir, 'index.mjs');
    fs.writeFileSync(entryPath, APP_SOURCE, 'utf8');
    fs.writeFileSync(
      path.join(dir, 'capsid.json'),
      JSON.stringify({
        apiVersion: 'capsid/app-v3',
        entry: 'index.mjs',
      }),
      'utf8',
    );
    const port = await getFreePort();
    const stderrRef = { text: '' };
    const proc = spawn(
      hostBin,
      [
        '--worker',
        workerBin,
        '--app-dir',
        dir,
        '--listen',
        `127.0.0.1:${port}`,
        '--workers',
        String(workers),
        '--strict-sandbox',
        'off',
        ...modeArgs,
      ],
      { stdio: ['ignore', 'ignore', 'pipe'] },
    );
    proc.stderr.on('data', (chunk) => {
      stderrRef.text += chunk.toString('utf8');
    });
    try {
      const first = await waitForJson(`http://127.0.0.1:${port}/`, proc, stderrRef);
      if (mutateDiskWhileRunning) {
        // Truncate and overwrite index.mjs on disk while serving: sealed memfd /
        // unlinked RO inode / Win32 anonymous section must prevent SIGBUS and
        // keep Function.prototype.toString() 100% unchanged across all workers.
        fs.writeFileSync(entryPath, 'export default { fetch() { return new Response("x"); } };\n');
        for (let i = 0; i < 6; ++i) {
          const after = await (await fetch(`http://127.0.0.1:${port}/`)).json();
          assert.deepEqual(
            after,
            first,
            `worker response mutated after disk truncation (req ${i})`,
          );
        }
      }
      return first;
    } finally {
      proc.kill('SIGTERM');
      await new Promise((resolve) => proc.once('exit', resolve));
    }
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
}

const raw = await runHostCase(['--artifact-mode', 'source'], 1, false);
const autoSingle = await runHostCase(['--artifact-mode', 'auto'], 1, true);
const multiDefault = await runHostCase([], 2, true);

assert.deepEqual(autoSingle, raw, '--artifact-mode auto must match raw source byte-for-byte');
assert.deepEqual(
  multiDefault,
  raw,
  '--workers 2 default cache must match raw source byte-for-byte',
);
assert.equal(autoSingle.isExplicitClass, true);
assert.equal(autoSingle.isDefaultClass, true);
assert.ok(
  autoSingle.stackLoc[0].includes(':16:'),
  `expected exact line :16: in stack, got ${JSON.stringify(autoSingle.stackLoc)}`,
);

if (process.platform === 'linux') {
  // Managed Host (--mode managed is Linux-only): verify bundle.cache.qjsb sidecar creation
  // (with untouched bundle.bin), clean crash-recovery reload from sidecar, and graceful
  // raw-source fallback when tampered.
  const tmpRoot = fs.mkdtempSync(path.join(os.tmpdir(), 'capsid-lbc-managed-'));
  try {
    const appsRoot = path.join(tmpRoot, 'apps');
    const appDir = path.join(appsRoot, 'cacheapp');
    const verDir = path.join(appDir, 'v1');
    const stateRoot = path.join(tmpRoot, 'state');
    const secretsRoot = path.join(tmpRoot, 'secrets');
    const runRoot = path.join(tmpRoot, 'run');
    const adminSock = path.join(runRoot, 'admin.sock');
    for (const d of [tmpRoot, appsRoot, appDir, verDir, stateRoot, secretsRoot, runRoot]) {
      if (!fs.existsSync(d)) fs.mkdirSync(d, { mode: 0o700 });
      fs.chmodSync(d, 0o700);
    }
    fs.writeFileSync(path.join(verDir, 'index.mjs'), APP_SOURCE, 'utf8');
    fs.writeFileSync(
      path.join(verDir, 'capsid.json'),
      JSON.stringify({
        apiVersion: 'capsid/app-v3',
        entry: 'index.mjs',
        pool: { workers: 1, queueRequests: 16, queueTimeout: '5s' },
        request: { timeout: '10s', maxInflight: 16 },
      }),
      'utf8',
    );
    const port = await getFreePort();
    const hostConfig = path.join(tmpRoot, 'host.json');
    fs.writeFileSync(
      hostConfig,
      JSON.stringify({
        apiVersion: 'capsid/host-v2',
        paths: {
          applications: appsRoot,
          state: stateRoot,
          secrets: path.join(secretsRoot, '{application}'),
        },
        admin: { unix: adminSock },
        isolation: { mode: 'strict', required: [] },
        capacity: {
          workersTotal: 4,
          channelsTotal: 64,
          maxChannelMessageSize: '1MiB',
          channelIdleTimeout: '30s',
        },
        maximums: {
          pool: { workers: 2, queueRequests: 16, queueTimeout: '10s' },
          request: { timeout: '10s', maxInflight: 16 },
        },
        listeners: [
          {
            name: 'public',
            tcp: `127.0.0.1:${port}`,
            publicOrigin: `http://127.0.0.1:${port}`,
            routing: { mode: 'path' },
            limits: { channels: 32, streamIdleTimeout: '30s', writeTimeout: '10s' },
          },
        ],
      }),
      'utf8',
    );

    const startManaged = async () => {
      if (fs.existsSync(adminSock)) fs.rmSync(adminSock, { force: true });
      const stderrRef = { text: '' };
      const proc = spawn(
        hostBin,
        ['--mode', 'managed', '--host-config', hostConfig, '--worker', workerBin],
        { stdio: ['ignore', 'pipe', 'pipe'] },
      );
      proc.stdout.on('data', (d) => {
        stderrRef.text += d.toString('utf8');
      });
      proc.stderr.on('data', (d) => {
        stderrRef.text += d.toString('utf8');
      });
      const deadline = Date.now() + 15000;
      while (Date.now() < deadline) {
        if (fs.existsSync(adminSock)) return { proc, stderrRef };
        if (proc.exitCode !== null) {
          throw new Error(`managed host exited (${proc.exitCode}): ${stderrRef.text}`);
        }
        await new Promise((r) => setTimeout(r, 30));
      }
      proc.kill('SIGKILL');
      throw new Error(`managed host admin socket timeout: ${stderrRef.text}`);
    };

    const adminReq = (method, reqPath, bodyObj = null) =>
      new Promise((resolve, reject) => {
        const payload = bodyObj === null ? null : JSON.stringify(bodyObj);
        const req = http.request(
          {
            socketPath: adminSock,
            path: reqPath,
            method,
            headers:
              payload === null
                ? { 'content-length': 0 }
                : {
                    'content-type': 'application/json',
                    'content-length': Buffer.byteLength(payload),
                  },
          },
          (res) => {
            const chunks = [];
            res.on('data', (c) => chunks.push(c));
            res.on('end', () => {
              const text = Buffer.concat(chunks).toString('utf8');
              resolve({ status: res.statusCode, body: text ? JSON.parse(text) : null });
            });
          },
        );
        req.on('error', reject);
        if (payload !== null) req.write(payload);
        req.end();
      });

    const workerHasRoBundleMap = (hostPid) => {
      if (process.platform !== 'linux') return null;
      const out = execFileSync('pgrep', ['-P', String(hostPid)], {
        encoding: 'utf8',
        stdio: ['ignore', 'pipe', 'ignore'],
      }).trim();
      const pids = out
        .split(/\s+/)
        .map((s) => Number(s))
        .filter((n) => Number.isFinite(n) && n > 0);
      assert.ok(pids.length >= 1, `expected >= 1 worker child of managed host ${hostPid}`);
      return pids.some((pid) => {
        const maps = fs.readFileSync(`/proc/${pid}/maps`, 'utf8');
        return maps
          .split('\n')
          .some((line) => line.includes(' r--s ') && line.includes('/bundle.bin'));
      });
    };

    // 1. Initial deploy -> bundle.cache.qjsb created, bundle.bin == APP_SOURCE
    let sidecarPath = '';
    {
      const { proc, stderrRef } = await startManaged();
      try {
        const dep = await adminReq('POST', '/v1/deploy', { app: 'cacheapp', version: 'v1' });
        assert.equal(dep.status, 202, `managed deploy failed: ${JSON.stringify(dep)}`);
        const opDeadline = Date.now() + 20000;
        let state = '';
        while (Date.now() < opDeadline) {
          const st = await adminReq('GET', `/v1/operations/${dep.body.operationId}`);
          state = st.body?.state ?? '';
          if (state === 'active') break;
          assert.notEqual(
            state,
            'failed',
            `managed deploy op failed: ${JSON.stringify(st.body)} stderr=${stderrRef.text}`,
          );
          await new Promise((r) => setTimeout(r, 40));
        }
        assert.equal(state, 'active', 'managed deploy did not become active');

        const managedResp = await waitForJson(
          `http://127.0.0.1:${port}/@capsid/cacheapp/`,
          proc,
          stderrRef,
        );
        assert.deepEqual(managedResp, raw, 'managed cached response must match raw source');

        const genRoot = path.join(stateRoot, 'apps', 'cacheapp', 'generations');
        const gens = fs.readdirSync(genRoot);
        assert.equal(gens.length, 1, `expected 1 committed generation, found ${gens}`);
        const genDir = path.join(genRoot, gens[0]);
        const bundleBin = fs.readFileSync(path.join(genDir, 'bundle.bin'), 'utf8');
        assert.equal(bundleBin, APP_SOURCE, 'bundle.bin must remain untouched source (P2-2)');
        sidecarPath = path.join(genDir, 'bundle.cache.qjsb');
        assert.ok(fs.existsSync(sidecarPath), 'bundle.cache.qjsb sidecar must exist');
        const header = fs.readFileSync(sidecarPath).subarray(0, 8).toString('ascii');
        assert.equal(header, 'CPBCAC01', 'sidecar magic must be CPBCAC01');
        if (process.platform === 'linux') {
          assert.equal(
            workerHasRoBundleMap(proc.pid),
            true,
            'managed deploy worker must map bundle.bin r--s (no silent fallback to raw source)',
          );
        }
      } finally {
        proc.kill('SIGTERM');
        await new Promise((r) => proc.once('exit', r));
      }
    }

    // 2. Restart host -> recovers committed generation using valid sidecar
    {
      const { proc, stderrRef } = await startManaged();
      try {
        const recovered = await waitForJson(
          `http://127.0.0.1:${port}/@capsid/cacheapp/`,
          proc,
          stderrRef,
        );
        assert.deepEqual(recovered, raw, 'managed restart with valid sidecar must match raw');
        if (process.platform === 'linux') {
          assert.equal(
            workerHasRoBundleMap(proc.pid),
            true,
            'managed restart worker must map bundle.bin r--s from valid sidecar',
          );
        }
      } finally {
        proc.kill('SIGTERM');
        await new Promise((r) => proc.once('exit', r));
      }
    }

    // 3. Tamper bundle.cache.qjsb -> restart host -> gracefully falls back to bundle.bin raw source
    {
      const bytes = fs.readFileSync(sidecarPath);
      bytes[bytes.length - 1] ^= 0xff;
      fs.writeFileSync(sidecarPath, bytes);
      const { proc, stderrRef } = await startManaged();
      try {
        const fallback = await waitForJson(
          `http://127.0.0.1:${port}/@capsid/cacheapp/`,
          proc,
          stderrRef,
        );
        assert.deepEqual(
          fallback,
          raw,
          'managed restart with tampered sidecar must fall back cleanly',
        );
        if (process.platform === 'linux') {
          assert.equal(
            workerHasRoBundleMap(proc.pid),
            false,
            'managed restart with tampered sidecar must fall back to raw source (no r--s bundle.bin map)',
          );
        }
      } finally {
        proc.kill('SIGTERM');
        await new Promise((r) => proc.once('exit', r));
      }
    }
  } finally {
    fs.rmSync(tmpRoot, { recursive: true, force: true });
  }
}

console.log('test_local_bytecode_cache_e2e: PASS');
