import assert from 'node:assert/strict';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { startWorkerlet, stopWorkerlet } from './helpers/ws_host_backend.mjs';

const args = new Map();
for (let i = 2; i < process.argv.length; i += 2) {
  args.set(process.argv[i], process.argv[i + 1]);
}
const hostBin = args.get('--host');
const workerBin = args.get('--worker');
assert.ok(hostBin && workerBin, '--host and --worker are required');

const appSource = `
let countExplicit = 0;
let countImplicit = 0;

function makeBodyWithGetter(mode) {
  const buf = new Uint8Array([0x41, 0x42]);
  if (mode === 'count-explicit') {
    Object.defineProperty(buf, 'byteLength', {
      configurable: true,
      get() {
        countExplicit += 1;
        return 2;
      },
    });
  } else if (mode === 'throw-explicit') {
    Object.defineProperty(buf, 'byteLength', {
      configurable: true,
      get() {
        throw new Error('byteLength must not be read when Content-Length is explicit');
      },
    });
  } else if (mode === 'count-implicit') {
    Object.defineProperty(buf, 'byteLength', {
      configurable: true,
      get() {
        countImplicit += 1;
        return 2;
      },
    });
  }
  return buf;
}

export default {
  async fetch(request) {
    const url = new URL(request.url);
    const route = url.pathname.slice(url.pathname.lastIndexOf('/'));
    await Promise.resolve();
    if (route === '/explicit-count') {
      const resp = new Response(null, { status: 200, headers: { 'Content-Length': '2' } });
      Object.defineProperty(resp, 'body', { configurable: true, value: makeBodyWithGetter('count-explicit') });
      return resp;
    }
    if (route === '/explicit-throw') {
      const resp = new Response(null, { status: 200, headers: { 'Content-Length': '2' } });
      Object.defineProperty(resp, 'body', { configurable: true, value: makeBodyWithGetter('throw-explicit') });
      return resp;
    }
    if (route === '/implicit-count') {
      const resp = new Response(null, { status: 200 });
      Object.defineProperty(resp, 'body', { configurable: true, value: makeBodyWithGetter('count-implicit') });
      return resp;
    }
    if (route === '/stats') {
      return new Response(JSON.stringify({ countExplicit, countImplicit }), {
        status: 200,
        headers: { 'content-type': 'application/json' },
      });
    }
    return new Response('not found', { status: 404 });
  },
};
`;

const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'workerlet-cl-shortcircuit-'));
let backend = null;
try {
  const bundlePath = path.join(tmpDir, 'bundle.mjs');
  fs.writeFileSync(bundlePath, appSource, 'utf8');
  backend = await startWorkerlet(hostBin, workerBin, bundlePath, tmpDir, 'single-worker');
  const base = `http://127.0.0.1:${backend.port}/@workerlet/orders`;

  // 1. Explicit Content-Length with counting getter: HTTP 200 "AB", 0 byteLength reads.
  const r1 = await fetch(`${base}/explicit-count`);
  assert.equal(r1.status, 200, 'explicit-count status must be 200');
  assert.equal(await r1.text(), 'AB', 'explicit-count body must be AB');

  // 2. Explicit Content-Length with throwing getter: HTTP 200 "AB" (never 503).
  const r2 = await fetch(`${base}/explicit-throw`);
  assert.equal(r2.status, 200, 'explicit-throw status must be 200');
  assert.equal(await r2.text(), 'AB', 'explicit-throw body must be AB');

  // 3. No explicit Content-Length with counting getter: HTTP 200 "AB", byteLength read >= 1.
  const r3 = await fetch(`${base}/implicit-count`);
  assert.equal(r3.status, 200, 'implicit-count status must be 200');
  assert.equal(await r3.text(), 'AB', 'implicit-count body must be AB');

  // 4. Verify exact getter call counts.
  const statsResp = await fetch(`${base}/stats`);
  assert.equal(statsResp.status, 200);
  const stats = await statsResp.json();
  assert.equal(
    stats.countExplicit,
    0,
    `explicit Content-Length must short-circuit byteLength read (got ${stats.countExplicit})`,
  );
  assert.ok(
    stats.countImplicit >= 1,
    `implicit Content-Length must check byteLength (got ${stats.countImplicit})`,
  );

  console.log('v050_response_content_length_shortcircuit: PASSED', JSON.stringify(stats));
} finally {
  if (backend) {
    await stopWorkerlet(backend.child);
  }
  fs.rmSync(tmpDir, { recursive: true, force: true });
}
