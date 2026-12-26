#!/usr/bin/env node
// Seeded Managed Host lifecycle sequence test (v0.4.3 §4, Linux managed mode).
// Chains deploy A -> open gated A stream -> deploy B -> serve B -> complete or
// cancel A stream -> failed deploy (incomplete bytecode triplet keeps B active)
// -> retire -> verify capacity return & exact versions/bodies across fixed seeds.

import assert from 'node:assert/strict';
import fs from 'node:fs';
import http from 'node:http';
import os from 'node:os';
import path from 'node:path';
import { spawn } from 'node:child_process';

function parseArgs(argv) {
  const out = { host: '', worker: '', seeds: 4 };
  for (let i = 2; i + 1 < argv.length; i += 2) {
    const k = argv[i];
    const v = argv[i + 1];
    if (k === '--host') out.host = v;
    else if (k === '--worker') out.worker = v;
    else if (k === '--seeds') out.seeds = Number(v);
    else throw new Error(`Unknown flag: ${k}`);
  }
  if (!out.host || !out.worker) throw new Error('--host and --worker are required');
  return out;
}

function rng(seed) {
  let a = seed >>> 0;
  return () => {
    a |= 0;
    a = (a + 0x6d2b79f5) | 0;
    let t = Math.imul(a ^ (a >>> 15), 1 | a);
    t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t;
    return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
  };
}

function adminRequest(socketPath, method, reqPath, bodyObj = null) {
  return new Promise((resolve, reject) => {
    const payload = bodyObj === null ? null : JSON.stringify(bodyObj);
    const req = http.request(
      {
        socketPath,
        path: reqPath,
        method,
        headers:
          payload === null
            ? { 'content-length': 0 }
            : { 'content-type': 'application/json', 'content-length': Buffer.byteLength(payload) },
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
}

async function waitOperation(socketPath, opId, expectState = 'active') {
  const deadline = Date.now() + 20000;
  while (Date.now() < deadline) {
    const r = await adminRequest(socketPath, 'GET', `/v1/operations/${opId}`);
    assert.equal(r.status, 200);
    if (r.body.state === 'active' || r.body.state === 'failed') {
      assert.equal(
        r.body.state,
        expectState,
        `op ${opId} unexpected state: ${JSON.stringify(r.body)}`,
      );
      return r.body;
    }
    await new Promise((res) => setTimeout(res, 50));
  }
  throw new Error(`Timed out waiting for operation ${opId}`);
}

function httpGet(port, reqPath) {
  return new Promise((resolve, reject) => {
    http
      .get({ host: '127.0.0.1', port, path: reqPath, agent: false }, (res) => {
        const chunks = [];
        res.on('data', (c) => chunks.push(c));
        res.on('end', () =>
          resolve({ status: res.statusCode, body: Buffer.concat(chunks).toString('utf8') }),
        );
      })
      .on('error', reject);
  });
}

function startGateServer() {
  const waiters = new Map();
  const server = http.createServer((req, res) => {
    const u = new URL(req.url, 'http://127.0.0.1');
    const id = u.searchParams.get('id') || 'default';
    if (u.pathname === '/wait') {
      waiters.set(id, (token) => {
        res.writeHead(200, { 'content-type': 'text/plain' });
        res.end(token);
      });
      return;
    }
    res.writeHead(404);
    res.end();
  });
  return new Promise((resolve) => {
    server.listen(0, '127.0.0.1', () => {
      resolve({
        server,
        port: server.address().port,
        release(id, token) {
          const fn = waiters.get(id);
          if (fn) {
            waiters.delete(id);
            fn(token);
            return true;
          }
          return false;
        },
        hasWaiter(id) {
          return waiters.has(id);
        },
      });
    });
  });
}

function writeAppVersion(appsRoot, appId, ver, gatePort, { brokenTriplet = false } = {}) {
  const appDir = path.join(appsRoot, appId);
  if (!fs.existsSync(appDir)) {
    fs.mkdirSync(appDir, { mode: 0o700 });
    fs.chmodSync(appDir, 0o700);
  }
  const dir = path.join(appDir, ver);
  fs.mkdirSync(dir, { mode: 0o700 });
  fs.chmodSync(dir, 0o700);
  fs.writeFileSync(
    path.join(dir, 'workerlet.json'),
    JSON.stringify({
      apiVersion: 'workerlet/app-v4',
      entry: 'bundle.mjs',
      permissions: { fetch: { allow: [`127.0.0.1:${gatePort}`] } },
      pool: { workers: 1, queueRequests: 8, queueTimeout: '2s' },
      request: { timeout: '15s', maxInflight: 8 },
    }),
    'utf8',
  );
  fs.writeFileSync(
    path.join(dir, 'bundle.mjs'),
    `
const VER = ${JSON.stringify(ver)};
const GATE = "http://127.0.0.1:${gatePort}";
const enc = new TextEncoder();
export default {
  async fetch(req) {
    const u = new URL(req.url);
    if (u.pathname.endsWith('/info')) {
      return Response.json({ version: VER });
    }
    if (u.pathname.endsWith('/gated-stream')) {
      const id = u.searchParams.get('id') || 'g';
      const body = new ReadableStream({
        async start(c) {
          c.enqueue(enc.encode(VER + ':chunk0\\n'));
          const resp = await fetch(GATE + '/wait?id=' + encodeURIComponent(id));
          const tok = await resp.text();
          c.enqueue(enc.encode(VER + ':' + tok + '\\n'));
          c.close();
        },
      });
      return new Response(body, { status: 200, headers: { 'content-type': 'text/plain' } });
    }
    return new Response('ok:' + VER);
  },
};
`,
    'utf8',
  );
  if (brokenTriplet) {
    // Incomplete bytecode triplet (missing bytecode.json and bytecode.sig) -> MUST reject fail-closed!
    fs.writeFileSync(path.join(dir, 'bundle.qjsb'), Buffer.from('not-valid-bytecode'));
  }
}

async function main() {
  if (process.platform !== 'linux') {
    console.log(JSON.stringify({ skipped: true, reason: 'managed mode is Linux-only' }));
    return;
  }
  const args = parseArgs(process.argv);
  const tmpRoot = fs.mkdtempSync(path.join(os.tmpdir(), 'workerlet-seq-'));
  const appsRoot = path.join(tmpRoot, 'apps');
  const stateRoot = path.join(tmpRoot, 'state');
  const secretsRoot = path.join(tmpRoot, 'secrets');
  const runRoot = path.join(tmpRoot, 'run');
  const adminSock = path.join(runRoot, 'admin.sock');
  for (const d of [tmpRoot, appsRoot, stateRoot, secretsRoot, runRoot]) {
    if (!fs.existsSync(d)) fs.mkdirSync(d, { mode: 0o700 });
    fs.chmodSync(d, 0o700);
  }

  const gate = await startGateServer();

  // Pre-create all application directories & versions before managed host starts
  // (managed host discovers configured Apps beneath applicationsRoot on startup).
  const seedPlans = [];
  for (let seed = 1; seed <= args.seeds; seed++) {
    const rand = rng(seed * 7919);
    const appId = `seqapp${seed}`;
    const vA = `v${seed}a`;
    const vB = `v${seed}b`;
    const vBad = `v${seed}bad`;
    const gateId = `g-${seed}`;
    const cancelStreamA = rand() < 0.5;
    writeAppVersion(appsRoot, appId, vA, gate.port);
    writeAppVersion(appsRoot, appId, vB, gate.port);
    writeAppVersion(appsRoot, appId, vBad, gate.port, { brokenTriplet: true });
    seedPlans.push({ seed, appId, vA, vB, vBad, gateId, cancelStreamA });
  }

  // Pick a free ephemeral TCP port for the managed listener
  const listenPort = await new Promise((resolve) => {
    const s = http.createServer();
    s.listen(0, '127.0.0.1', () => {
      const p = s.address().port;
      s.close(() => resolve(p));
    });
  });

  const hostConfig = path.join(tmpRoot, 'host.json');
  fs.writeFileSync(
    hostConfig,
    JSON.stringify({
      apiVersion: 'workerlet/host-v3',
      paths: {
        applications: appsRoot,
        state: stateRoot,
        secrets: path.join(secretsRoot, '{application}'),
      },
      admin: { unix: adminSock },
      isolation: { mode: 'strict', required: [] },
      permissions: { fetchTargets: [`127.0.0.1:${gate.port}`] },
      capacity: {
        workersTotal: 4,
        channelsTotal: 1024,
        maxChannelMessageSize: '1MiB',
        channelIdleTimeout: '60s',
      },
      maximums: {
        pool: { workers: 2, queueRequests: 16, queueTimeout: '10s' },
        request: { timeout: '30s', maxInflight: 16 },
      },
      listeners: [
        {
          name: 'public',
          tcp: `127.0.0.1:${listenPort}`,
          publicOrigin: `http://127.0.0.1:${listenPort}`,
          routing: { mode: 'path' },
          limits: { channels: 128 },
        },
      ],
    }),
    'utf8',
  );

  const child = spawn(
    args.host,
    ['--mode', 'managed', '--host-config', hostConfig, '--worker', args.worker],
    {
      stdio: ['ignore', 'pipe', 'pipe'],
    },
  );
  let stderr = '';
  child.stderr.on('data', (d) => (stderr += d.toString('utf8')));

  try {
    // Wait until admin socket is ready
    const deadline = Date.now() + 15000;
    while (Date.now() < deadline) {
      if (fs.existsSync(adminSock)) break;
      if (child.exitCode !== null)
        throw new Error(`managed host exited ${child.exitCode}: ${stderr}`);
      await new Promise((r) => setTimeout(r, 50));
    }
    assert.ok(fs.existsSync(adminSock), `admin socket did not appear: ${stderr}`);

    const traces = [];
    for (const { seed, appId, vA, vB, vBad, gateId, cancelStreamA } of seedPlans) {
      // 1. Deploy A
      const depA = await adminRequest(adminSock, 'POST', '/v1/deploy', { app: appId, version: vA });
      assert.equal(depA.status, 202, JSON.stringify(depA));
      await waitOperation(adminSock, depA.body.operationId, 'active');

      // 2. Open gated A stream and wait for chunk0 + gate waiter
      const streamReq = http.get({
        host: '127.0.0.1',
        port: listenPort,
        path: `/@workerlet/${appId}/gated-stream?id=${gateId}`,
        agent: false,
      });
      let streamAFirstChunk = '';
      let streamAFull = '';
      const streamARes = await new Promise((resolve, reject) => {
        streamReq.once('response', resolve);
        streamReq.once('error', reject);
      });
      assert.equal(streamARes.statusCode, 200);
      await new Promise((resolve, reject) => {
        streamARes.on('data', (c) => {
          streamAFull += c.toString('utf8');
          if (!streamAFirstChunk && streamAFull.includes(`${vA}:chunk0\n`)) {
            streamAFirstChunk = streamAFull;
            resolve();
          }
        });
        streamARes.once('error', reject);
      });
      // Wait for worker A to reach the loopback gate
      for (let i = 0; i < 40 && !gate.hasWaiter(gateId); i++) {
        await new Promise((r) => setTimeout(r, 25));
      }
      assert.equal(gate.hasWaiter(gateId), true, 'stream A did not reach loopback gate');

      // 3. Deploy B while A stream is still open!
      const depB = await adminRequest(adminSock, 'POST', '/v1/deploy', { app: appId, version: vB });
      assert.equal(depB.status, 202);
      await waitOperation(adminSock, depB.body.operationId, 'active');

      // 4. Serve new B request while A stream is still open
      const bInfo = await httpGet(listenPort, `/@workerlet/${appId}/info`);
      assert.equal(bInfo.status, 200);
      assert.equal(JSON.parse(bInfo.body).version, vB);

      // 5. Complete or cancel A stream depending on seed
      if (cancelStreamA) {
        streamReq.destroy();
        gate.release(gateId, 'cancelled-release');
      } else {
        const endPromise = new Promise((resolve, reject) => {
          streamARes.once('end', resolve);
          streamARes.once('error', reject);
        });
        assert.equal(gate.release(gateId, `done-${seed}`), true);
        await endPromise;
        assert.equal(streamAFull, `${vA}:chunk0\n${vA}:done-${seed}\n`);
      }

      // 6. Attempt failed deploy (incomplete bytecode triplet) -> MUST reject & keep B serving!
      const depBad = await adminRequest(adminSock, 'POST', '/v1/deploy', {
        app: appId,
        version: vBad,
      });
      if (depBad.status === 202) {
        await waitOperation(adminSock, depBad.body.operationId, 'failed');
      } else {
        assert.ok(depBad.status >= 400, `expected failed deploy status, got ${depBad.status}`);
      }
      const bStillActive = await httpGet(listenPort, `/@workerlet/${appId}/info`);
      assert.equal(bStillActive.status, 200);
      assert.equal(JSON.parse(bStillActive.body).version, vB);

      // 7. Retire app -> returns 404 & frees capacity for the next seed!
      const ret = await adminRequest(adminSock, 'POST', `/v1/apps/${appId}/retire`);
      assert.equal(ret.status, 202, JSON.stringify(ret));
      await waitOperation(adminSock, ret.body.operationId, 'active');
      const afterRetire = await httpGet(listenPort, `/@workerlet/${appId}/info`);
      assert.equal(afterRetire.status, 404);

      traces.push({
        seed,
        appId,
        vA,
        vB,
        cancelStreamA,
        failedDeployKeptB: true,
        retired404: true,
      });
    }
    console.log(JSON.stringify({ ok: true, seeds: args.seeds, traces }, null, 2));
  } finally {
    child.kill('SIGTERM');
    await new Promise((r) => setTimeout(r, 400));
    if (child.exitCode === null) child.kill('SIGKILL');
    await new Promise((r) => gate.server.close(r));
    fs.rmSync(tmpRoot, { recursive: true, force: true });
  }
}

main().catch((err) => {
  console.error('FAIL:', err?.stack || err);
  process.exit(1);
});
