#!/usr/bin/env node
// End-to-end regression suite for workerlet v0.5.0 Single-Worker Developer CDP Debugger
// (docs/design/debugger/single-worker-cdp.md §7.1–7.5, Stage 5A + Stage 5B).

import assert from 'node:assert/strict';
import crypto from 'node:crypto';
import fs from 'node:fs';
import http from 'node:http';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';
import { spawn, spawnSync } from 'node:child_process';

function parseArgs(argv) {
  const out = { host: '', worker: '', compiler: '' };
  for (let i = 2; i + 1 < argv.length; i += 2) {
    const k = argv[i];
    const v = argv[i + 1];
    if (k === '--host') out.host = v;
    else if (k === '--worker') out.worker = v;
    else if (k === '--compiler') out.compiler = v;
    else throw new Error(`Unknown flag: ${k}`);
  }
  if (!out.host || !out.worker) {
    throw new Error('--host and --worker are required');
  }
  return out;
}

function rawHttpRequest(port, method, reqPath, headers = {}) {
  return new Promise((resolve, reject) => {
    const sock = net.createConnection({ host: '127.0.0.1', port }, () => {
      const lines = [`${method} ${reqPath} HTTP/1.1`];
      if (!Object.keys(headers).some((k) => k.toLowerCase() === 'host')) {
        lines.push(`Host: 127.0.0.1:${port}`);
      }
      lines.push('Connection: close');
      for (const [k, v] of Object.entries(headers)) {
        lines.push(`${k}: ${v}`);
      }
      lines.push('', '');
      sock.write(lines.join('\r\n'));
    });
    const chunks = [];
    sock.on('data', (c) => chunks.push(c));
    sock.on('error', reject);
    sock.on('end', () => {
      const raw = Buffer.concat(chunks).toString('utf8');
      const idx = raw.indexOf('\r\n\r\n');
      const head = idx >= 0 ? raw.slice(0, idx) : raw;
      const body = idx >= 0 ? raw.slice(idx + 4) : '';
      const headLines = head.split('\r\n');
      const statusMatch = /^HTTP\/1\.[01]\s+(\d+)/.exec(headLines[0] || '');
      const status = statusMatch ? Number(statusMatch[1]) : 0;
      const respHeaders = {};
      for (let i = 1; i < headLines.length; ++i) {
        const sep = headLines[i].indexOf(':');
        if (sep > 0) {
          respHeaders[headLines[i].slice(0, sep).trim().toLowerCase()] = headLines[i]
            .slice(sep + 1)
            .trim();
        }
      }
      resolve({ status, headers: respHeaders, body });
    });
  });
}

function httpGet(port, reqPath) {
  return new Promise((resolve, reject) => {
    http
      .get({ host: '127.0.0.1', port, path: reqPath, agent: false }, (res) => {
        const chunks = [];
        res.on('data', (c) => chunks.push(c));
        res.on('end', () => {
          resolve({
            status: res.statusCode,
            headers: res.headers,
            body: Buffer.concat(chunks).toString('utf8'),
          });
        });
      })
      .on('error', reject);
  });
}

// Minimal RFC 6455 client with full control over Host and Origin headers.
class CdpClient {
  constructor(sock, initialRemainder) {
    this.sock = sock;
    this.buf = initialRemainder;
    this.nextId = 1;
    this.pending = new Map();
    this.events = [];
    this.eventWaiters = [];
    this.closed = false;
    this.closeCode = null;
    this.fragOpcode = 0;
    this.fragChunks = [];
    this.fragmentedFrameCount = 0;
    this.maxSingleFrameBytes = 0;

    sock.on('data', (chunk) => {
      this.buf = Buffer.concat([this.buf, chunk]);
      this.#parseFrames();
    });
    sock.on('error', () => {});
    sock.on('close', () => {
      this.closed = true;
      for (const [, p] of this.pending) {
        p.reject(new Error('WebSocket closed before reply'));
      }
      this.pending.clear();
    });
  }

  static connect(port, wsPath, extraHeaders = {}) {
    return new Promise((resolve, reject) => {
      const key = crypto.randomBytes(16).toString('base64');
      const sock = net.createConnection({ host: '127.0.0.1', port }, () => {
        const lines = [
          `GET ${wsPath} HTTP/1.1`,
          `Host: 127.0.0.1:${port}`,
          'Upgrade: websocket',
          'Connection: Upgrade',
          `Sec-WebSocket-Key: ${key}`,
          'Sec-WebSocket-Version: 13',
        ];
        for (const [k, v] of Object.entries(extraHeaders)) {
          lines.push(`${k}: ${v}`);
        }
        lines.push('', '');
        sock.write(lines.join('\r\n'));
      });
      let acc = Buffer.alloc(0);
      const onData = (chunk) => {
        acc = Buffer.concat([acc, chunk]);
        const idx = acc.indexOf('\r\n\r\n');
        if (idx < 0) return;
        sock.off('data', onData);
        sock.off('error', onErr);
        const head = acc.subarray(0, idx).toString('utf8');
        const rem = acc.subarray(idx + 4);
        const statusMatch = /^HTTP\/1\.[01]\s+(\d+)/.exec(head.split('\r\n')[0] || '');
        const status = statusMatch ? Number(statusMatch[1]) : 0;
        if (status !== 101) {
          sock.destroy();
          resolve({ status, client: null, head });
          return;
        }
        resolve({ status: 101, client: new CdpClient(sock, rem), head });
      };
      const onErr = (err) => reject(err);
      sock.on('data', onData);
      sock.on('error', onErr);
    });
  }

  #sendFrame(opcode, payloadBuf) {
    const mask = crypto.randomBytes(4);
    const len = payloadBuf.length;
    let header;
    if (len < 126) {
      header = Buffer.alloc(6);
      header[0] = 0x80 | opcode;
      header[1] = 0x80 | len;
      mask.copy(header, 2);
    } else if (len < 65536) {
      header = Buffer.alloc(8);
      header[0] = 0x80 | opcode;
      header[1] = 0x80 | 126;
      header.writeUInt16BE(len, 2);
      mask.copy(header, 4);
    } else {
      header = Buffer.alloc(14);
      header[0] = 0x80 | opcode;
      header[1] = 0x80 | 127;
      header.writeBigUInt64BE(BigInt(len), 2);
      mask.copy(header, 10);
    }
    const masked = Buffer.alloc(len);
    for (let i = 0; i < len; ++i) {
      masked[i] = payloadBuf[i] ^ mask[i & 3];
    }
    this.sock.write(Buffer.concat([header, masked]));
  }

  #parseFrames() {
    while (this.buf.length >= 2) {
      const b0 = this.buf[0];
      const b1 = this.buf[1];
      const fin = (b0 & 0x80) !== 0;
      const opcode = b0 & 0x0f;
      const masked = (b1 & 0x80) !== 0;
      let len = b1 & 0x7f;
      let offset = 2;
      if (len === 126) {
        if (this.buf.length < 4) return;
        len = this.buf.readUInt16BE(2);
        offset = 4;
      } else if (len === 127) {
        if (this.buf.length < 10) return;
        len = Number(this.buf.readBigUInt64BE(2));
        offset = 10;
      }
      const maskLen = masked ? 4 : 0;
      if (this.buf.length < offset + maskLen + len) return;
      let payload = this.buf.subarray(offset + maskLen, offset + maskLen + len);
      if (masked) {
        const m = this.buf.subarray(offset, offset + 4);
        const copy = Buffer.from(payload);
        for (let i = 0; i < copy.length; ++i) copy[i] ^= m[i & 3];
        payload = copy;
      }
      this.buf = this.buf.subarray(offset + maskLen + len);

      if (opcode === 0x8) {
        if (payload.length >= 2) this.closeCode = payload.readUInt16BE(0);
        this.sock.end();
        return;
      }
      if (opcode === 0x9) {
        this.#sendFrame(0xa, payload);
        continue;
      }
      if (opcode === 0xa) continue;

      if (!fin || opcode === 0) {
        this.fragmentedFrameCount += 1;
      } else if (opcode === 0x1 && payload.length > this.maxSingleFrameBytes) {
        this.maxSingleFrameBytes = payload.length;
      }
      if (opcode !== 0) {
        this.fragOpcode = opcode;
        this.fragChunks = [payload];
      } else {
        this.fragChunks.push(payload);
      }
      if (fin) {
        const msg = Buffer.concat(this.fragChunks).toString('utf8');
        this.fragChunks = [];
        if (this.fragOpcode === 0x1) {
          this.#onText(msg);
        }
      }
    }
  }

  #onText(text) {
    const obj = JSON.parse(text);
    if (obj.id !== undefined) {
      const p = this.pending.get(obj.id);
      if (p) {
        this.pending.delete(obj.id);
        if (obj.error) p.reject(new Error(`CDP error ${obj.error.code}: ${obj.error.message}`));
        else p.resolve(obj.result);
      }
      return;
    }
    for (let i = 0; i < this.eventWaiters.length; ++i) {
      const w = this.eventWaiters[i];
      if (w.predicate(obj)) {
        this.eventWaiters.splice(i, 1);
        clearTimeout(w.timer);
        w.resolve(obj);
        return;
      }
    }
    this.events.push(obj);
  }

  send(method, params = {}, timeoutMs = 8000) {
    const id = this.nextId++;
    const payload = Buffer.from(JSON.stringify({ id, method, params }), 'utf8');
    return new Promise((resolve, reject) => {
      const timer = setTimeout(() => {
        this.pending.delete(id);
        reject(new Error(`CDP timeout waiting for reply to ${method} (id=${id})`));
      }, timeoutMs);
      this.pending.set(id, {
        resolve: (v) => {
          clearTimeout(timer);
          resolve(v);
        },
        reject: (e) => {
          clearTimeout(timer);
          reject(e);
        },
      });
      this.#sendFrame(0x1, payload);
    });
  }

  waitForEvent(method, predicate = () => true, timeoutMs = 8000) {
    const idx = this.events.findIndex((e) => e.method === method && predicate(e));
    if (idx >= 0) {
      const [found] = this.events.splice(idx, 1);
      return Promise.resolve(found);
    }
    return new Promise((resolve, reject) => {
      const waiter = {
        predicate: (e) => e.method === method && predicate(e),
        resolve,
        timer: null,
      };
      waiter.timer = setTimeout(() => {
        const wIdx = this.eventWaiters.indexOf(waiter);
        if (wIdx >= 0) this.eventWaiters.splice(wIdx, 1);
        reject(new Error(`CDP timeout waiting for event ${method}`));
      }, timeoutMs);
      this.eventWaiters.push(waiter);
    });
  }

  close() {
    if (!this.closed) {
      try {
        this.#sendFrame(0x8, Buffer.alloc(0));
      } catch {}
      this.sock.end();
    }
  }
}

function startHost(hostBin, workerBin, appDir, extraArgs = [], { waitForReady = true } = {}) {
  return new Promise((resolve, reject) => {
    const args = [
      '--app-dir',
      appDir,
      '--worker',
      workerBin,
      '--listen',
      '127.0.0.1:0',
      '--ready-fd',
      '1',
      ...extraArgs,
    ];
    const child = spawn(hostBin, args, { stdio: ['ignore', 'pipe', 'pipe'] });
    let httpPort = 0;
    let inspectorPort = 0;
    let inspectorUuid = '';
    let stdout = '';
    let stderr = '';
    let resolved = false;
    let readyResolve;
    const readyPromise = new Promise((res) => {
      readyResolve = res;
    });

    const maybeResolve = () => {
      if (resolved) return;
      if (waitForReady && httpPort > 0 && inspectorPort > 0) {
        resolved = true;
        clearTimeout(t);
        resolve({
          child,
          httpPort,
          inspectorPort,
          inspectorUuid,
          readyPromise,
          getStderr: () => stderr,
          getStdout: () => stdout,
        });
      } else if (!waitForReady && inspectorPort > 0) {
        resolved = true;
        clearTimeout(t);
        resolve({
          child,
          getHttpPort: () => httpPort,
          inspectorPort,
          inspectorUuid,
          readyPromise,
          getStderr: () => stderr,
          getStdout: () => stdout,
        });
      }
    };

    const t = setTimeout(() => {
      child.kill('SIGKILL');
      reject(new Error(`host startup timeout. stdout=${stdout}\nstderr=${stderr}`));
    }, 15000);

    child.stdout.on('data', (d) => {
      stdout += d.toString('utf8');
      for (const line of stdout.split('\n')) {
        try {
          const obj = JSON.parse(line.trim());
          if (obj.port) {
            httpPort = obj.port;
            readyResolve(httpPort);
            maybeResolve();
          }
        } catch {}
      }
    });

    child.stderr.on('data', (d) => {
      stderr += d.toString('utf8');
      const m = /Debugger listening on ws:\/\/127\.0\.0\.1:(\d+)\/([0-9a-f-]{36})/.exec(stderr);
      if (m) {
        inspectorPort = Number(m[1]);
        inspectorUuid = m[2];
        maybeResolve();
      }
    });

    child.on('exit', (code) => {
      if (!resolved) {
        clearTimeout(t);
        reject(new Error(`host exited early with ${code}. stdout=${stdout}\nstderr=${stderr}`));
      }
    });
  });
}

async function stopHost(child) {
  if (!child || child.exitCode !== null) return;
  child.kill('SIGTERM');
  await new Promise((resolve) => {
    const t = setTimeout(() => {
      if (child.exitCode === null) child.kill('SIGKILL');
      resolve();
    }, 4000);
    child.once('exit', () => {
      clearTimeout(t);
      resolve();
    });
  });
}

async function profileAndAssertHotFunction(client, httpPort, reqPath, fnName, label) {
  await client.send('Profiler.enable');
  await client.send('Profiler.setSamplingInterval', { interval: 1000 });
  await client.send('Profiler.start');
  const resp = await httpGet(httpPort, reqPath);
  assert.equal(resp.status, 200);
  const profRes = await client.send('Profiler.stop');
  const prof = profRes.profile;
  assert.ok(prof && Array.isArray(prof.nodes), `Valid ${label} CPU profile`);
  assert.ok(Array.isArray(prof.samples) && Array.isArray(prof.timeDeltas));
  assert.equal(
    prof.samples.length,
    prof.timeDeltas.length,
    `${label} CPU profile samples and timeDeltas must have equal length`,
  );
  assert.ok(
    prof.samples.length >= 5,
    `Sustained ${label} JS execution must record >= 5 CPU samples, got ${prof.samples.length}`,
  );
  const nodeById = new Map(prof.nodes.map((n) => [n.id, n]));
  let hotHits = 0;
  for (const sid of prof.samples) {
    const node = nodeById.get(sid);
    if (node && node.callFrame && node.callFrame.functionName === fnName) {
      hotHits++;
    }
  }
  assert.ok(
    hotHits >= 3,
    `${label} CPU profile must attribute >= 3 samples to ${fnName}, got ${hotHits} (total=${prof.samples.length})`,
  );
}

async function takeAndAssertValidHeapSnapshot(client, label) {
  const startIdx = client.events.length;
  await client.send('HeapProfiler.enable');
  await client.send('HeapProfiler.takeHeapSnapshot', { reportProgress: false });
  const snapChunks = [];
  for (let i = startIdx; i < client.events.length; ++i) {
    if (client.events[i].method === 'HeapProfiler.addHeapSnapshotChunk') {
      snapChunks.push(client.events[i].params.chunk);
    }
  }
  assert.ok(snapChunks.length >= 1, `${label} must emit heap snapshot chunks`);
  const snap = JSON.parse(snapChunks.join(''));
  assert.ok(snap.snapshot && snap.snapshot.meta && Array.isArray(snap.nodes));
  assert.deepEqual(
    snap.snapshot.meta.trace_function_info_fields,
    ['function_id', 'name', 'script_name', 'script_id', 'line', 'column'],
    `${label} snapshot meta must include V8 trace_function_info_fields for Chrome DevTools`,
  );
  assert.deepEqual(
    snap.snapshot.meta.trace_node_fields,
    ['id', 'function_info_index', 'count', 'size', 'children'],
    `${label} snapshot meta must include V8 trace_node_fields for Chrome DevTools`,
  );
  assert.deepEqual(
    snap.snapshot.meta.sample_fields,
    ['timestamp_us', 'last_assigned_id'],
    `${label} snapshot meta must include V8 sample_fields for Chrome DevTools`,
  );
  assert.deepEqual(
    snap.snapshot.meta.location_fields,
    ['object_index', 'script_id', 'line', 'column'],
    `${label} snapshot meta must include V8 location_fields for Chrome DevTools`,
  );
  assert.equal(snap.snapshot.extra_native_bytes, 0);
  assert.deepEqual(snap.locations, [], `${label} snapshot locations must be []`);
  assert.equal(
    client.fragmentedFrameCount,
    0,
    `${label} Inspector WebSocket must emit unfragmented FIN=1 frames for chrome://inspect compatibility`,
  );
  assert.ok(
    client.maxSingleFrameBytes > 4096,
    `Expected >4 KiB unfragmented ${label} HeapSnapshot chunk frame, got max ${client.maxSingleFrameBytes}`,
  );
}

function testCliFailClosed(hostBin, workerBin, appDir, tmpRoot) {
  const multiWorkerDir = path.join(tmpRoot, 'app-multi-worker-config');
  fs.mkdirSync(multiWorkerDir, { recursive: true });
  fs.writeFileSync(
    path.join(multiWorkerDir, 'workerlet.json'),
    JSON.stringify({
      apiVersion: 'workerlet/app-v2',
      permissions: { modules: [] },
      pool: { workers: 2 },
    }),
  );
  fs.writeFileSync(
    path.join(multiWorkerDir, 'bundle.mjs'),
    'export default { fetch() { return new Response("ok"); } };\n',
  );
  const cases = [
    ['--mode', 'managed', '--inspect', 'on'],
    ['--app-dir', appDir, '--worker', workerBin, '--inspect', 'on', '--workers', '2'],
    ['--app-dir', multiWorkerDir, '--worker', workerBin, '--inspect', '127.0.0.1:0'],
    ['--app-dir', appDir, '--worker', workerBin, '--inspect', '0.0.0.0:9229'],
    [
      '--app-dir',
      appDir,
      '--worker',
      workerBin,
      '--inspect',
      '127.0.0.1:0',
      '--ready-fd',
      '1',
      '--inspector-ready-fd',
      '1',
    ],
    ['--app-dir', appDir, '--worker', workerBin, '--artifact-mode', 'bogus'],
    ['--app-dir', appDir, '--worker', workerBin, '--bytecode-version', 'bad/version'],
  ];
  for (const args of cases) {
    const res = spawnSync(hostBin, args, { encoding: 'utf8', timeout: 10000 });
    assert.notEqual(
      res.status,
      0,
      `Expected fail-closed non-zero exit for args ${JSON.stringify(args)}`,
    );
  }
}

async function testNormalInspectSecurityCdpAndPooledReset(hostBin, workerBin, tmpRoot) {
  const appDir = path.join(tmpRoot, 'app-normal');
  fs.mkdirSync(appDir, { recursive: true });
  fs.writeFileSync(
    path.join(appDir, 'workerlet.json'),
    JSON.stringify({ apiVersion: 'workerlet/app-v2', permissions: { modules: [] } }),
  );
  fs.writeFileSync(
    path.join(appDir, 'bundle.mjs'),
    `
let counter = 0;
let siblingPending = false;
export default {
  async fetch(request) {
    const url = new URL(request.url);
    if (url.pathname === '/ok') {
      const n = await Promise.resolve(++counter);
      return new Response(JSON.stringify({ ok: true, n }), {
        headers: { 'content-type': 'application/json' },
      });
    }
    if (url.pathname === '/ordinary-error') {
      throw 'execution terminated';
    }
    if (url.pathname === '/sibling-waiting') {
      return new Response(String(siblingPending));
    }
    if (url.pathname === '/sibling-throw-terminated') {
      siblingPending = true;
      await new Promise((r) => setTimeout(r, 400));
      siblingPending = false;
      throw 'execution terminated';
    }
    if (url.pathname === '/bp') {
      const secretVal = 'bp-local-42';
      debugger;
      return new Response(secretVal);
    }
    if (url.pathname === '/spin') {
      while (true) {}
    }
    if (url.pathname === '/spin-after-await') {
      await new Promise((r) => setTimeout(r, 20));
      while (true) {}
    }
    if (url.pathname === '/work') {
      function hotAppBurn(ms) {
        const end = Date.now() + ms;
        let s = 0;
        while (Date.now() < end) {
          for (let i = 0; i < 10000; ++i) s = (s + ((i * 3) ^ (i >> 1))) | 0;
        }
        return s;
      }
      return new Response(String(hotAppBurn(260)));
    }
    return new Response('not found', { status: 404 });
  },
};
`,
  );

  const host = await startHost(hostBin, workerBin, appDir, ['--inspect', '127.0.0.1:0']);
  try {
    // 1. Discovery endpoints + no CORS header
    for (const ep of ['/json', '/json/list', '/json/version', '/json/protocol']) {
      const resp = await rawHttpRequest(host.inspectorPort, 'GET', ep);
      assert.equal(resp.status, 200, `${ep} failed: ${resp.body}`);
      assert.equal(
        resp.headers['access-control-allow-origin'],
        undefined,
        `CORS must be disabled on ${ep}`,
      );
      JSON.parse(resp.body);
    }

    const listResp = await rawHttpRequest(host.inspectorPort, 'GET', '/json/list');
    const targets = JSON.parse(listResp.body);
    assert.equal(targets.length, 1);
    assert.equal(targets[0].id, host.inspectorUuid);
    assert.ok(targets[0].webSocketDebuggerUrl.includes(`/${host.inspectorUuid}`));

    // 2. Anti-DNS-rebinding Host check -> 403
    const rebind = await rawHttpRequest(host.inspectorPort, 'GET', '/json/list', {
      Host: 'evil.example:9229',
    });
    assert.equal(rebind.status, 403, 'DNS rebinding Host must return 403');

    // 3. Unknown UUID WS path -> 404
    const badUuid = await CdpClient.connect(
      host.inspectorPort,
      '/00000000-0000-4000-8000-000000000000',
    );
    assert.equal(badUuid.status, 404, 'Unknown target UUID must return 404');

    // 4. Anti-CSWSH WS Origin check -> 403 and 0 kClientConnected
    const cswshHttp = await CdpClient.connect(host.inspectorPort, `/${host.inspectorUuid}`, {
      Origin: 'http://evil.example',
    });
    assert.equal(cswshHttp.status, 403, 'http:// Origin must return 403');
    const cswshNull = await CdpClient.connect(host.inspectorPort, `/${host.inspectorUuid}`, {
      Origin: 'null',
    });
    assert.equal(cswshNull.status, 403, 'null Origin must return 403');

    // 5. Connect valid client with devtools:// Origin (proves prior CSWSH rejections sent 0
    // kClientConnected so target is still free!)
    const { status, client } = await CdpClient.connect(
      host.inspectorPort,
      `/${host.inspectorUuid}`,
      { Origin: 'devtools://devtools' },
    );
    assert.equal(status, 101, 'Valid devtools:// client must attach cleanly');

    // 6. Single-client exclusivity -> second client gets 409
    const second = await CdpClient.connect(host.inspectorPort, `/${host.inspectorUuid}`);
    assert.equal(second.status, 409, 'Second concurrent client must receive 409');

    try {
      // 7. Runtime.enable + Runtime.evaluate
      await client.send('Runtime.enable');
      const evalRes = await client.send('Runtime.evaluate', {
        expression: '40 + 2',
        returnByValue: true,
      });
      assert.equal(evalRes.result.value, 42);

      // 8. Debugger.enable + breakpoint hit via `debugger;` + evaluateOnCallFrame + resume
      await client.send('Debugger.enable');
      const pausedPromise = client.waitForEvent('Debugger.paused');
      const bpHttpPromise = httpGet(host.httpPort, '/bp').catch((e) => ({ err: e }));
      const pausedEvt = await pausedPromise;
      assert.ok(pausedEvt.params.callFrames.length >= 1, 'Debugger.paused must have callFrames');
      const topFrameId = pausedEvt.params.callFrames[0].callFrameId;
      const frameEval = await client.send('Debugger.evaluateOnCallFrame', {
        callFrameId: topFrameId,
        expression: 'secretVal',
        returnByValue: true,
      });
      assert.equal(frameEval.result.value, 'bp-local-42');
      await client.send('Debugger.resume');
      const bpResp = await bpHttpPromise;
      if (bpResp.err) throw bpResp.err;
      assert.equal(bpResp.status, 200);
      assert.equal(bpResp.body, 'bp-local-42');

      // 9. Runtime.terminateExecution (initial turn + post-await turn) + [G-P2-2-PooledTokenReset]
      //    Explicit termination must map strictly to 503 (never 504 request timeout).
      let expectedOkCount = 0;
      for (const [spinPath, delayMs] of [
        ['/spin', 80],
        ['/spin-after-await', 80],
      ]) {
        const spinStart = Date.now();
        const spinPromise = httpGet(host.httpPort, spinPath).catch((e) => ({ err: e }));
        await new Promise((r) => setTimeout(r, delayMs));
        await client.send('Runtime.terminateExecution');
        const spinResp = await spinPromise;
        const spinMs = Date.now() - spinStart;
        if (spinResp.err) throw spinResp.err;
        assert.equal(
          spinResp.status,
          503,
          `Terminated ${spinPath} must fail with exact 503 (not 504 timeout), got ${spinResp.status}: ${spinResp.body}`,
        );
        assert.ok(
          spinMs < 5000,
          `Runtime.terminateExecution must abort ${spinPath} promptly (<5s), took ${spinMs}ms`,
        );
        // Immediately send 4 consecutive /ok requests so pooled RequestToken* is reused cleanly!
        for (let i = 1; i <= 4; ++i) {
          expectedOkCount += 1;
          const okResp = await httpGet(host.httpPort, '/ok');
          assert.equal(
            okResp.status,
            200,
            `Post-terminate (${spinPath}) /ok #${i} failed: ${okResp.body}`,
          );
          const parsed = JSON.parse(okResp.body);
          assert.equal(parsed.ok, true);
          assert.equal(parsed.n, expectedOkCount);
        }
      }

      // 9b. Overlapping dual-request attribution: an application throwing
      //     'execution terminated' (isolated or overlapping with a DevTools-
      //     terminated sibling) must stay 500, while only the request actually
      //     terminated by Runtime.terminateExecution maps to 503.
      {
        const isolated = await httpGet(host.httpPort, '/ordinary-error');
        assert.equal(
          isolated.status,
          500,
          `Isolated throw 'execution terminated' must return 500, got ${isolated.status}: ${isolated.body}`,
        );
        for (let round = 1; round <= 2; ++round) {
          const siblingPromise = httpGet(host.httpPort, '/sibling-throw-terminated').catch((e) => ({
            err: e,
          }));
          let ready = false;
          for (let attempt = 0; attempt < 40 && !ready; ++attempt) {
            const probe = await httpGet(host.httpPort, '/sibling-waiting');
            ready = probe.status === 200 && probe.body === 'true';
            if (!ready) await new Promise((r) => setTimeout(r, 10));
          }
          assert.ok(ready, `Round ${round}: sibling request did not reach timer wait`);

          const activePromise = httpGet(host.httpPort, '/spin').catch((e) => ({ err: e }));
          await new Promise((r) => setTimeout(r, 80));
          await client.send('Runtime.terminateExecution');
          const activeResp = await activePromise;
          const siblingResp = await siblingPromise;
          if (activeResp.err) throw activeResp.err;
          if (siblingResp.err) throw siblingResp.err;
          assert.equal(
            activeResp.status,
            503,
            `Round ${round}: DevTools-terminated /spin must return 503, got ${activeResp.status}: ${activeResp.body}`,
          );
          assert.equal(
            siblingResp.status,
            500,
            `Round ${round}: overlapping sibling throwing 'execution terminated' must stay 500, got ${siblingResp.status}: ${siblingResp.body}`,
          );

          expectedOkCount += 1;
          const okResp = await httpGet(host.httpPort, '/ok');
          assert.equal(
            okResp.status,
            200,
            `Round ${round}: post-overlap /ok failed: ${okResp.body}`,
          );
          const parsed = JSON.parse(okResp.body);
          assert.equal(parsed.ok, true);
          assert.equal(parsed.n, expectedOkCount);
        }
      }

      // 10. CPU Profiler: sustained JS execution must produce repeated samples attributed to
      //     hotAppBurn with samples.length === timeDeltas.length.
      await profileAndAssertHotFunction(client, host.httpPort, '/work', 'hotAppBurn', 'App');

      // 11. HeapProfiler.takeHeapSnapshot (streaming chunks + V8 meta + unfragmented WS frames)
      await takeAndAssertValidHeapSnapshot(client, 'App');
    } catch (err) {
      console.error('[e2e] host stderr:\n' + host.getStderr());
      throw err;
    } finally {
      client.close();
    }
  } finally {
    await stopHost(host.child);
  }
}

async function testInspectBrkStartupBarrier(hostBin, workerBin, tmpRoot) {
  const appDir = path.join(tmpRoot, 'app-brk');
  fs.mkdirSync(appDir, { recursive: true });
  fs.writeFileSync(
    path.join(appDir, 'workerlet.json'),
    JSON.stringify({ apiVersion: 'workerlet/app-v2', permissions: { modules: [] } }),
  );
  fs.writeFileSync(
    path.join(appDir, 'bundle.mjs'),
    `
const bootTag = 'brk-boot-ok';
export default {
  fetch() {
    return new Response(bootTag);
  },
};
`,
  );

  // Start with --inspect-brk; wait only for inspector banner (app is NOT ready yet!).
  const host = await startHost(hostBin, workerBin, appDir, ['--inspect-brk', '127.0.0.1:0'], {
    waitForReady: false,
  });
  try {
    assert.equal(host.getHttpPort(), 0, 'App must not be ready before --inspect-brk resumes');
    const { status, client } = await CdpClient.connect(
      host.inspectorPort,
      `/${host.inspectorUuid}`,
    );
    assert.equal(status, 101);
    try {
      // Send Runtime.runIfWaitingForDebugger BEFORE Debugger.enable (verifies order independence!)
      await client.send('Runtime.runIfWaitingForDebugger');
      const pausedPromise = client.waitForEvent('Debugger.paused');
      await client.send('Debugger.enable');
      await pausedPromise;
      await client.send('Debugger.resume');

      const httpPort = await host.readyPromise;
      assert.ok(httpPort > 0, 'Worker must become ready after --inspect-brk resume');
      const resp = await httpGet(httpPort, '/');
      assert.equal(resp.status, 200);
      assert.equal(resp.body, 'brk-boot-ok');
    } finally {
      client.close();
    }
  } finally {
    await stopHost(host.child);
  }
}

async function testInspectWaitAttachTimeout(hostBin, workerBin, tmpRoot) {
  const appDir = path.join(tmpRoot, 'app-wait-timeout');
  fs.mkdirSync(appDir, { recursive: true });
  fs.writeFileSync(
    path.join(appDir, 'workerlet.json'),
    JSON.stringify({ apiVersion: 'workerlet/app-v2', permissions: { modules: [] } }),
  );
  fs.writeFileSync(
    path.join(appDir, 'bundle.mjs'),
    `export default { fetch() { return new Response('ok'); } };\n`,
  );

  const res = spawnSync(
    hostBin,
    [
      '--app-dir',
      appDir,
      '--worker',
      workerBin,
      '--listen',
      '127.0.0.1:0',
      '--inspect-wait',
      '127.0.0.1:0',
      '--inspect-attach-timeout-ms',
      '400',
    ],
    { encoding: 'utf8', timeout: 10000 },
  );
  assert.notEqual(res.status, 0, 'Unattached --inspect-wait with timeout must exit non-zero');
}

async function testInspectWaitStartupBarrierClockRefresh(hostBin, workerBin, tmpRoot) {
  const appDir = path.join(tmpRoot, 'app-wait-clock');
  fs.mkdirSync(appDir, { recursive: true });
  fs.writeFileSync(
    path.join(appDir, 'workerlet.json'),
    JSON.stringify({ apiVersion: 'workerlet/app-v2', permissions: { modules: [] } }),
  );
  fs.writeFileSync(
    path.join(appDir, 'bundle.mjs'),
    `
let topLevelTimerDenied = false;
try {
  setTimeout(() => {}, 400);
} catch (err) {
  topLevelTimerDenied = String(err?.message ?? '').includes('WORKERLET_TOP_LEVEL_IO_DENIED');
}
export default {
  async fetch() {
    const t0 = Date.now();
    const waitedMs = await new Promise((resolve) => {
      setTimeout(() => resolve(Date.now() - t0), 400);
    });
    return Response.json({ topLevelTimerDenied, waitedMs });
  },
};
`,
  );

  const host = await startHost(hostBin, workerBin, appDir, ['--inspect-wait', '127.0.0.1:0'], {
    waitForReady: false,
  });
  try {
    assert.equal(host.getHttpPort(), 0, 'App must stay blocked before --inspect-wait attach');
    // Hold at the startup barrier for 600ms before attaching, then verify both top-level
    // timer denial and post-barrier timer scheduling on the first HTTP request.
    await new Promise((r) => setTimeout(r, 600));
    const attachTime = Date.now();
    const { status, client } = await CdpClient.connect(
      host.inspectorPort,
      `/${host.inspectorUuid}`,
    );
    assert.equal(status, 101);
    try {
      // --inspect-wait releases immediately on client attach without Debugger.resume.
      const httpPort = await host.readyPromise;
      assert.ok(httpPort > 0, 'Worker must become ready after --inspect-wait attach');
      const resp = await httpGet(httpPort, '/');
      const elapsedSinceAttachMs = Date.now() - attachTime;
      assert.equal(resp.status, 200, `Expected 200 after --inspect-wait, got ${resp.status}`);
      const body = JSON.parse(resp.body);
      assert.equal(
        body.topLevelTimerDenied,
        true,
        'Top-level setTimeout must throw WORKERLET_TOP_LEVEL_IO_DENIED',
      );
      assert.ok(
        body.waitedMs >= 350 && elapsedSinceAttachMs >= 350,
        `Post-barrier setTimeout(400) must wait ~400ms after attach, got waitedMs=${body.waitedMs}, elapsedSinceAttachMs=${elapsedSinceAttachMs}`,
      );
    } finally {
      client.close();
    }
  } finally {
    await stopHost(host.child);
  }
}

async function testMultiTargetBindings(hostBin, workerBin, tmpRoot) {
  const modeDir = path.join(tmpRoot, 'app-bindings');
  const appDir = path.join(modeDir, 'app');
  const bindingsDir = path.join(modeDir, 'bindings');
  const echoDir = path.join(bindingsDir, 'echo');
  fs.mkdirSync(appDir, { recursive: true });
  fs.mkdirSync(echoDir, { recursive: true });

  fs.writeFileSync(
    path.join(echoDir, 'manifest.json'),
    JSON.stringify({
      apiVersion: 'workerlet/binding-v1',
      sandbox: { requires: ['sqlite'] },
      permissions: {
        modules: ['workerlet:internal/core', 'workerlet:sqlite'],
        net: { allow: [] },
        fs: { read: [], write: [] },
        env: [],
        stdio: [],
      },
    }),
  );
  const largePadding = '// ' + 'p'.repeat(96) + '\n';
  const paddingBlock = largePadding.repeat(52);
  const bindingSource = `${paddingBlock}
import { Database } from 'workerlet:sqlite';
globalThis.__bindingReady = 'binding-idle-99';
function hotBindingBurn(ms) {
  const end = Date.now() + ms;
  let acc = 0;
  while (Date.now() < end) {
    for (let i = 0; i < 10000; ++i) acc = (acc + ((i * 5) ^ (i >> 2))) | 0;
  }
  return acc;
}
export default () => ({
  openDatabase() {
    globalThis.db = new Database();
    return 'ready';
  },
  greet(name) {
    const greeting = 'hi:' + name;
    debugger;
    return greeting;
  },
  burn(ms) {
    return hotBindingBurn(ms);
  },
  add(input) {
    const doubled = input.v * 2;
    return doubled + 1;
  },
});
`;
  fs.writeFileSync(path.join(echoDir, 'index.js'), bindingSource);
  fs.writeFileSync(
    path.join(appDir, 'workerlet.json'),
    JSON.stringify({
      apiVersion: 'workerlet/app-v2',
      permissions: { modules: [] },
      bindings: { echo: { config: {} } },
    }),
  );
  const appSource = `${paddingBlock}
import echo from 'workerlet:binding/echo';
export default {
  async fetch(request) {
    const url = new URL(request.url);
    if (url.pathname === '/sqlite') return new Response(await echo.openDatabase());
    if (url.pathname === '/burn') {
      const out = await echo.burn(260);
      return new Response(String(out));
    }
    if (url.pathname === '/step-into') {
      const seed = await Promise.resolve(20);
      console.log('pre-binding-step', seed);
      const val = await echo.add({ v: seed });
      console.log('post-binding-step', val);
      return new Response(String(val));
    }
    const out = await echo.greet('cdp');
    return new Response(out);
  },
};
`;
  fs.writeFileSync(path.join(appDir, 'bundle.mjs'), appSource);

  const host = await startHost(hostBin, workerBin, appDir, [
    '--bindings-dir',
    bindingsDir,
    '--inspect',
    '127.0.0.1:0',
    '--inspect-bindings',
    'on',
  ]);
  try {
    const listResp = await rawHttpRequest(host.inspectorPort, 'GET', '/json/list');
    assert.equal(listResp.status, 200);
    const targets = JSON.parse(listResp.body);
    assert.equal(targets.length, 2, `Expected app + echo targets, got ${listResp.body}`);
    const bindingTarget = targets.find((t) => t.title && t.title.includes('echo'));
    assert.ok(bindingTarget, `Missing echo binding target in ${listResp.body}`);
    assert.notEqual(bindingTarget.id, host.inspectorUuid);
    for (const target of targets) {
      assert.equal(
        target.type,
        'node',
        `Expected JS-only target type "node" for ${target.title}, got ${target.type}`,
      );
      assert.ok(
        typeof target.devtoolsFrontendUrl === 'string' &&
          target.devtoolsFrontendUrl.startsWith(
            'devtools://devtools/bundled/js_app.html?experiments=true&v8only=true&ws=',
          ),
        `Expected js_app.html devtoolsFrontendUrl for ${target.title}, got ${target.devtoolsFrontendUrl}`,
      );
    }

    const { status, client } = await CdpClient.connect(host.inspectorPort, `/${bindingTarget.id}`);
    assert.equal(status, 101);
    try {
      // Idle Binding Runtime.evaluate (uses high-bit synthetic call_id [G-P3-DisjointCallIdSpaces])
      await client.send('Runtime.enable');
      const idleEval = await client.send('Runtime.evaluate', {
        expression: 'globalThis.__bindingReady',
        returnByValue: true,
      });
      assert.equal(idleEval.result.value, 'binding-idle-99');
      await client.send('Runtime.evaluate', {
        expression: 'setTimeout(() => { globalThis.__consoleTimer = 42; }, 5); true',
      });
      let timerValue;
      for (let attempt = 0; attempt < 50 && timerValue !== 42; ++attempt) {
        await new Promise((resolve) => setTimeout(resolve, 10));
        const probe = await client.send('Runtime.evaluate', {
          expression: 'globalThis.__consoleTimer',
          returnByValue: true,
        });
        timerValue = probe.result.value;
      }
      assert.equal(timerValue, 42, 'Binding console timer survived its scheduling command');
      assert.equal((await httpGet(host.httpPort, '/sqlite')).body, 'ready');
      // Idle console evaluations have no pending RPC. Cross the progress threshold.
      const sqlEval = await client.send('Runtime.evaluate', {
        expression:
          "globalThis.db.prepare('WITH RECURSIVE q(x) AS (VALUES(1) UNION ALL SELECT x+1 FROM q WHERE x<5000) SELECT sum(x) AS n FROM q').all()[0].n",
        returnByValue: true,
      });
      assert.equal(sqlEval.result.value, 12502500);

      // Pause inside Binding RPC call, inspect local variable, resume, verify HTTP 200
      await client.send('Debugger.enable');
      const pausedPromise = client.waitForEvent('Debugger.paused');
      const httpPromise = httpGet(host.httpPort, '/').catch((e) => ({ err: e }));
      const pausedEvt = await pausedPromise;
      const topFrameId = pausedEvt.params.callFrames[0].callFrameId;
      const localEval = await client.send('Debugger.evaluateOnCallFrame', {
        callFrameId: topFrameId,
        expression: 'greeting',
        returnByValue: true,
      });
      assert.equal(localEval.result.value, 'hi:cdp');
      await client.send('Debugger.resume');
      const resp = await httpPromise;
      if (resp.err) throw resp.err;
      assert.equal(resp.status, 200);
      assert.equal(resp.body, 'hi:cdp');

      // Binding CPU Profiler & HeapSnapshot: verify sampling attribution,
      // V8 snapshot metadata, and unfragmented (>4 KiB) WebSocket frames.
      await profileAndAssertHotFunction(
        client,
        host.httpPort,
        '/burn',
        'hotBindingBurn',
        'Binding',
      );
      await takeAndAssertValidHeapSnapshot(client, 'Binding');

      // Cross-runtime Step Into after a prior App await: stepping into
      // `await echo.add({ v: seed })` must pause at entry of echo.add(),
      // read input.v === 20, and on Binding resume pause back inside the
      // registered App caller where val === 41.
      const appTarget = targets.find((t) => t.id === host.inspectorUuid);
      assert.ok(appTarget, `Missing app target in ${listResp.body}`);
      const { status: appStatus, client: appClient } = await CdpClient.connect(
        host.inspectorPort,
        `/${appTarget.id}`,
      );
      assert.equal(appStatus, 101);
      try {
        await appClient.send('Runtime.enable');
        const appDbgEnable = await appClient.send('Debugger.enable');
        const bndIso = await client.send('Runtime.getIsolateId');
        const appIso = await appClient.send('Runtime.getIsolateId');
        assert.ok(appDbgEnable.debuggerId && appDbgEnable.debuggerId.startsWith('qjs-dbg-'));
        assert.ok(appIso.id && bndIso.id && appIso.id !== bndIso.id);
        // Enable Chrome DevTools' default async stack depth (32) as well as pause on all
        // exceptions to ensure post-await Debugger.paused and console events always emit
        // valid JSON even when the awaited native Binding promise has async_id == 0.
        await appClient.send('Debugger.setAsyncCallStackDepth', { maxDepth: 32 });
        await appClient.send('Debugger.setPauseOnExceptions', { state: 'all' });
        // Compute exact 0-based line of `const val = await echo.add({ v: seed });`
        const stepLine = fs
          .readFileSync(path.join(appDir, 'bundle.mjs'), 'utf8')
          .split('\n')
          .findIndex((line) => line.includes('await echo.add({ v: seed })'));
        assert.ok(stepLine >= 0, 'Locate await echo.add({ v: seed }) line in bundle.mjs');
        const stepBp = await appClient.send('Debugger.setBreakpointByUrl', {
          lineNumber: stepLine,
          url: appTarget.url,
        });
        assert.ok(
          stepBp.locations && stepBp.locations.length >= 1,
          `Expected App breakpoint on echo.add line, got ${JSON.stringify(stepBp)}`,
        );

        const appPaused1 = appClient.waitForEvent('Debugger.paused');
        const bndPaused = client.waitForEvent('Debugger.paused');
        const stepHttpPromise = httpGet(host.httpPort, '/step-into').catch((e) => ({ err: e }));
        await appPaused1;

        // Step Into may first advance across the property lookup on the same line
        // before invoking the native Binding RPC bridge; step until Binding pauses.
        // Keep a single in-flight App pause waiter so a losing Promise.race waiter
        // never steals the post-await App pause event after Binding resumes.
        let bindingPauseEvt = null;
        let nextAppPause = appClient
          .waitForEvent('Debugger.paused', () => true, 3000)
          .catch(() => null);
        for (let attempt = 0; attempt < 4 && !bindingPauseEvt; ++attempt) {
          await appClient.send('Debugger.stepInto');
          const winner = await Promise.race([
            bndPaused.then((evt) => ({ kind: 'binding', evt })),
            nextAppPause.then((evt) => ({ kind: 'app', evt })),
          ]);
          if (winner.kind === 'binding') {
            bindingPauseEvt = winner.evt;
            break;
          }
          if (!winner.evt) {
            bindingPauseEvt = await bndPaused;
            break;
          }
          const appTopScript = winner.evt.params.callFrames[0].location.scriptId;
          assert.notEqual(
            appTopScript,
            '0',
            `App Debugger.stepInto must never pause inside unregistered bootstrap scriptId "0": ${JSON.stringify(winner.evt.params.callFrames[0])}`,
          );
          nextAppPause = appClient
            .waitForEvent('Debugger.paused', () => true, 3000)
            .catch(() => null);
        }
        assert.ok(bindingPauseEvt, 'App Debugger.stepInto must pause inside echo.add()');
        const bndFrameId = bindingPauseEvt.params.callFrames[0].callFrameId;
        const argEval = await client.send('Debugger.evaluateOnCallFrame', {
          callFrameId: bndFrameId,
          expression: 'input.v',
          returnByValue: true,
        });
        assert.equal(argEval.result.value, 20);
        await client.send('Debugger.resume');
        const postPause = await nextAppPause;
        assert.ok(
          postPause,
          'App must pause back in registered caller after Binding Debugger.resume',
        );
        assert.notEqual(
          postPause.params.callFrames[0].location.scriptId,
          '0',
          `Post-await return pause must land in registered App script, got ${JSON.stringify(postPause.params.callFrames[0])}`,
        );
        const valEval = await appClient.send('Debugger.evaluateOnCallFrame', {
          callFrameId: postPause.params.callFrames[0].callFrameId,
          expression: 'val',
          returnByValue: true,
        });
        assert.equal(valEval.result.value, 41);
        await appClient.send('Debugger.resume');
        await appClient.send('Debugger.setPauseOnExceptions', { state: 'none' });
        const stepResp = await stepHttpPromise;
        if (stepResp.err) throw stepResp.err;
        assert.equal(stepResp.status, 200);
        assert.equal(stepResp.body, '41');

        // Negative control: with Binding detached, App Debugger.stepInto across
        // echo.add(20) must never stall the detached Binding runtime.
        client.close();
        await new Promise((r) => setTimeout(r, 150));
        const appPaused2 = appClient.waitForEvent('Debugger.paused');
        const detachedHttpPromise = httpGet(host.httpPort, '/step-into').catch((e) => ({ err: e }));
        await appPaused2;
        let detachedResp = null;
        let nextDetachedPause = appClient
          .waitForEvent('Debugger.paused', () => true, 3000)
          .catch(() => null);
        for (let step = 0; step < 6 && !detachedResp; ++step) {
          await appClient.send(step < 3 ? 'Debugger.stepInto' : 'Debugger.resume');
          const outcome = await Promise.race([
            detachedHttpPromise.then((resp) => ({ kind: 'http', resp })),
            nextDetachedPause.then((evt) => ({ kind: 'pause', evt })),
          ]);
          if (outcome.kind === 'http') {
            detachedResp = outcome.resp;
            break;
          }
          if (!outcome.evt) {
            break;
          }
          nextDetachedPause = appClient
            .waitForEvent('Debugger.paused', () => true, 3000)
            .catch(() => null);
        }
        if (!detachedResp) {
          detachedResp = await Promise.race([
            detachedHttpPromise,
            new Promise((_, reject) =>
              setTimeout(
                () => reject(new Error('Detached Binding stepInto HTTP request stalled')),
                5000,
              ),
            ),
          ]);
        }
        if (detachedResp.err) throw detachedResp.err;
        assert.equal(detachedResp.status, 200);
        assert.equal(detachedResp.body, '41');
      } finally {
        appClient.close();
      }
    } finally {
      client.close();
    }

    // Reconnect regression: closing DevTools and reconnecting to both App and
    // Binding targets must re-emit Debugger.scriptParsed and return the full
    // >4 KiB script source via Debugger.getScriptSource in unfragmented frames.
    await new Promise((r) => setTimeout(r, 150));
    const appTarget = targets.find((t) => t.id === host.inspectorUuid);
    for (const check of [
      { target: appTarget, expectedSource: appSource, label: 'App' },
      { target: bindingTarget, expectedSource: bindingSource, label: 'Binding' },
    ]) {
      const { status: reStatus, client: reClient } = await CdpClient.connect(
        host.inspectorPort,
        `/${check.target.id}`,
      );
      assert.equal(reStatus, 101, `${check.label} reconnect must succeed with 101`);
      try {
        const parsedPromise = reClient.waitForEvent(
          'Debugger.scriptParsed',
          (evt) =>
            evt.params &&
            evt.params.scriptId &&
            evt.params.scriptId !== '0' &&
            typeof evt.params.url === 'string' &&
            evt.params.url.length > 0,
        );
        await reClient.send('Debugger.enable');
        const parsedEvt = await parsedPromise;
        const srcRes = await reClient.send('Debugger.getScriptSource', {
          scriptId: parsedEvt.params.scriptId,
        });
        assert.strictEqual(
          srcRes.scriptSource,
          check.expectedSource,
          `${check.label} reconnect getScriptSource must match the full fixture source byte-for-byte`,
        );
        assert.ok(
          srcRes.scriptSource.length > 4096,
          `${check.label} fixture source must exceed 4 KiB`,
        );
        assert.equal(
          reClient.fragmentedFrameCount,
          0,
          `${check.label} reconnect getScriptSource must emit unfragmented WS frames`,
        );
        assert.ok(
          reClient.maxSingleFrameBytes > 4096,
          `Expected >4 KiB unfragmented ${check.label} getScriptSource frame, got ${reClient.maxSingleFrameBytes}`,
        );
      } finally {
        reClient.close();
      }
    }
  } finally {
    await stopHost(host.child);
  }
}

async function testBindingFilterAndBrkBinding(hostBin, workerBin, tmpRoot) {
  const modeDir = path.join(tmpRoot, 'app-binding-filter-brk');
  const appDir = path.join(modeDir, 'app');
  const bindingsDir = path.join(modeDir, 'bindings');
  const alphaDir = path.join(bindingsDir, 'alpha');
  const hiddenDir = path.join(bindingsDir, 'hidden');
  fs.mkdirSync(appDir, { recursive: true });
  fs.mkdirSync(alphaDir, { recursive: true });
  fs.mkdirSync(hiddenDir, { recursive: true });

  const manifest = JSON.stringify({
    apiVersion: 'workerlet/binding-v1',
    permissions: {
      modules: [],
      net: { allow: [] },
      fs: { read: [], write: [] },
      env: [],
      stdio: [],
    },
  });
  fs.writeFileSync(path.join(alphaDir, 'manifest.json'), manifest);
  fs.writeFileSync(path.join(hiddenDir, 'manifest.json'), manifest);
  fs.writeFileSync(
    path.join(alphaDir, 'index.js'),
    `
const alphaBootTag = 'alpha-brk-ok';
export default () => ({
  tag() {
    return alphaBootTag;
  },
});
`,
  );
  fs.writeFileSync(
    path.join(hiddenDir, 'index.js'),
    `
export default () => ({
  secret() {
    return 'hidden-runtime-ok';
  },
});
`,
  );
  fs.writeFileSync(
    path.join(appDir, 'workerlet.json'),
    JSON.stringify({
      apiVersion: 'workerlet/app-v2',
      permissions: { modules: [] },
      bindings: { alpha: { config: {} }, hidden: { config: {} } },
    }),
  );
  fs.writeFileSync(
    path.join(appDir, 'bundle.mjs'),
    `
import alpha from 'workerlet:binding/alpha';
import hidden from 'workerlet:binding/hidden';
export default {
  async fetch() {
    const a = await alpha.tag();
    const h = await hidden.secret();
    return new Response(a + '+' + h);
  },
};
`,
  );

  // --inspect-bindings alpha exposes only alpha (hiding hidden);
  // --inspect-brk-binding alpha pauses startup before alpha module evaluation.
  const host = await startHost(
    hostBin,
    workerBin,
    appDir,
    [
      '--bindings-dir',
      bindingsDir,
      '--inspect',
      '127.0.0.1:0',
      '--inspect-bindings',
      'alpha',
      '--inspect-brk-binding',
      'alpha',
    ],
    { waitForReady: false },
  );
  try {
    assert.equal(
      host.getHttpPort(),
      0,
      'App must not become ready before --inspect-brk-binding alpha resumes',
    );
    const listResp = await rawHttpRequest(host.inspectorPort, 'GET', '/json/list');
    assert.equal(listResp.status, 200);
    const targets = JSON.parse(listResp.body);
    assert.equal(
      targets.length,
      2,
      `Expected only App + alpha targets under --inspect-bindings alpha, got ${listResp.body}`,
    );
    const alphaTarget = targets.find((t) => t.title && t.title.includes('alpha'));
    assert.ok(alphaTarget, `Missing alpha binding target in ${listResp.body}`);
    assert.equal(
      targets.some(
        (t) => (t.title && t.title.includes('hidden')) || (t.url && t.url.includes('hidden')),
      ),
      false,
      `Unlisted binding "hidden" must not be exposed by --inspect-bindings alpha: ${listResp.body}`,
    );

    const { status, client } = await CdpClient.connect(host.inspectorPort, `/${alphaTarget.id}`);
    assert.equal(status, 101);
    try {
      const pausedPromise = client.waitForEvent('Debugger.paused');
      await client.send('Debugger.enable');
      await client.send('Runtime.runIfWaitingForDebugger');
      const pausedEvt = await pausedPromise;
      assert.ok(
        pausedEvt.params &&
          Array.isArray(pausedEvt.params.callFrames) &&
          pausedEvt.params.callFrames.length >= 1,
        '--inspect-brk-binding alpha must pause on first Binding statement',
      );
      await client.send('Debugger.resume');

      const httpPort = await host.readyPromise;
      assert.ok(httpPort > 0, 'Worker must become ready after --inspect-brk-binding resume');
      const resp = await httpGet(httpPort, '/');
      assert.equal(resp.status, 200);
      assert.equal(resp.body, 'alpha-brk-ok+hidden-runtime-ok');
    } finally {
      client.close();
    }
  } finally {
    await stopHost(host.child);
  }

  // Per-target --inspect-attach-timeout-ms 600 regression on --inspect-brk-binding alpha:
  //   1. Unattached -> exits non-zero with attach timeout.
  //   2. Wrong target (App only) -> must NOT disarm alpha's attach timeout; exits non-zero.
  //   3. Correct target (alpha) disconnects before startup handshake completes -> re-evaluates
  //      bounded attach timeout and exits non-zero.
  //   4. Correct target (alpha) attaches + completes handshake + resumes -> HTTP 200.
  const brkTimeoutArgs = [
    '--bindings-dir',
    bindingsDir,
    '--inspect',
    '127.0.0.1:0',
    '--inspect-bindings',
    'alpha',
    '--inspect-brk-binding',
    'alpha',
    '--inspect-attach-timeout-ms',
    '600',
  ];

  async function waitForChildExit(child, timeoutMs) {
    return await new Promise((resolve, reject) => {
      if (child.exitCode !== null) {
        resolve(child.exitCode);
        return;
      }
      const timer = setTimeout(() => {
        reject(new Error(`host did not exit within ${timeoutMs}ms`));
      }, timeoutMs);
      child.once('exit', (code) => {
        clearTimeout(timer);
        resolve(code);
      });
    });
  }

  // Path 1: unattached
  const unattachedRes = spawnSync(
    hostBin,
    ['--app-dir', appDir, '--worker', workerBin, '--listen', '127.0.0.1:0', ...brkTimeoutArgs],
    { encoding: 'utf8', timeout: 10000 },
  );
  assert.notEqual(
    unattachedRes.status,
    0,
    'Unattached --inspect-brk-binding alpha with attach timeout must exit non-zero',
  );
  assert.match(unattachedRes.stderr, /inspector attach timeout expired/i);

  // Path 2: wrong target (connect only to App, never to alpha)
  const wrongTargetHost = await startHost(hostBin, workerBin, appDir, brkTimeoutArgs, {
    waitForReady: false,
  });
  wrongTargetHost.readyPromise.catch(() => {});
  try {
    const { status: appStatus, client: appClient } = await CdpClient.connect(
      wrongTargetHost.inspectorPort,
      `/${wrongTargetHost.inspectorUuid}`,
    );
    assert.equal(appStatus, 101);
    try {
      const code = await waitForChildExit(wrongTargetHost.child, 5000);
      assert.notEqual(
        code,
        0,
        'Attaching only to App must not disarm --inspect-brk-binding alpha attach timeout',
      );
      assert.match(wrongTargetHost.getStderr(), /inspector attach timeout expired/i);
    } finally {
      appClient.close();
    }
  } finally {
    await stopHost(wrongTargetHost.child);
  }

  // Path 3: correct target (alpha) connects, then disconnects before handshake completes
  const dropHost = await startHost(hostBin, workerBin, appDir, brkTimeoutArgs, {
    waitForReady: false,
  });
  dropHost.readyPromise.catch(() => {});
  try {
    const dropList = await rawHttpRequest(dropHost.inspectorPort, 'GET', '/json/list');
    assert.equal(dropList.status, 200);
    const dropAlpha = JSON.parse(dropList.body).find((t) => t.title && t.title.includes('alpha'));
    assert.ok(dropAlpha, `Missing alpha target in ${dropList.body}`);
    const { status: alphaStatus, client: alphaClient } = await CdpClient.connect(
      dropHost.inspectorPort,
      `/${dropAlpha.id}`,
    );
    assert.equal(alphaStatus, 101);
    await new Promise((r) => setTimeout(r, 150));
    alphaClient.close();
    const code = await waitForChildExit(dropHost.child, 5000);
    assert.notEqual(
      code,
      0,
      'Disconnecting from alpha before startup handshake completes must re-arm attach timeout',
    );
    assert.match(dropHost.getStderr(), /inspector attach timeout expired/i);
  } finally {
    await stopHost(dropHost.child);
  }

  // Path 4: normal attach + handshake + resume under active attach timeout -> HTTP 200
  const okHost = await startHost(
    hostBin,
    workerBin,
    appDir,
    [
      '--bindings-dir',
      bindingsDir,
      '--inspect',
      '127.0.0.1:0',
      '--inspect-bindings',
      'alpha',
      '--inspect-brk-binding',
      'alpha',
      '--inspect-attach-timeout-ms',
      '2000',
    ],
    { waitForReady: false },
  );
  try {
    const okList = await rawHttpRequest(okHost.inspectorPort, 'GET', '/json/list');
    assert.equal(okList.status, 200);
    const okAlpha = JSON.parse(okList.body).find((t) => t.title && t.title.includes('alpha'));
    assert.ok(okAlpha, `Missing alpha target in ${okList.body}`);
    const { status: okStatus, client: okClient } = await CdpClient.connect(
      okHost.inspectorPort,
      `/${okAlpha.id}`,
    );
    assert.equal(okStatus, 101);
    try {
      const pausedPromise = okClient.waitForEvent('Debugger.paused');
      await okClient.send('Debugger.enable');
      await okClient.send('Runtime.runIfWaitingForDebugger');
      await pausedPromise;
      await okClient.send('Debugger.resume');
      const httpPort = await okHost.readyPromise;
      assert.ok(httpPort > 0);
      const resp = await httpGet(httpPort, '/');
      assert.equal(resp.status, 200);
      assert.equal(resp.body, 'alpha-brk-ok+hidden-runtime-ok');
    } finally {
      okClient.close();
    }
  } finally {
    await stopHost(okHost.child);
  }
}

async function testPauseClockShiftingPreservesRequestDeadline(hostBin, workerBin, tmpRoot) {
  const modeDir = path.join(tmpRoot, 'app-clock-shift');
  const appDir = path.join(modeDir, 'app');
  const bindingsDir = path.join(modeDir, 'bindings');
  const echoDir = path.join(bindingsDir, 'echo');
  fs.mkdirSync(appDir, { recursive: true });
  fs.mkdirSync(echoDir, { recursive: true });
  fs.writeFileSync(
    path.join(echoDir, 'manifest.json'),
    JSON.stringify({
      apiVersion: 'workerlet/binding-v1',
      permissions: {
        modules: [],
        net: { allow: [] },
        fs: { read: [], write: [] },
        env: [],
        stdio: [],
      },
    }),
  );
  fs.writeFileSync(
    path.join(echoDir, 'index.js'),
    `
export default () => ({
  async greetShift(name) {
    const greeting = 'hi:' + name;
    debugger;
    const t0 = Date.now();
    await new Promise((r) => setTimeout(r, 400));
    return { greeting, waitedMs: Date.now() - t0 };
  },
});
`,
  );
  fs.writeFileSync(
    path.join(appDir, 'workerlet.json'),
    JSON.stringify({
      apiVersion: 'workerlet/app-v2',
      permissions: { modules: [] },
      bindings: { echo: { config: {} } },
      request: { timeout: '600ms' },
    }),
  );
  fs.writeFileSync(
    path.join(appDir, 'bundle.mjs'),
    `
import echo from 'workerlet:binding/echo';
export default {
  async fetch(request) {
    const url = new URL(request.url);
    if (url.pathname === '/no-pause-timeout') {
      await new Promise((r) => setTimeout(r, 1500));
      return new Response('should-have-timed-out');
    }
    if (url.pathname === '/bp-shift-400') {
      const tag = 'clock-shifted-ok';
      debugger;
      const t0 = Date.now();
      await new Promise((r) => setTimeout(r, 400));
      return new Response(JSON.stringify({ tag, waitedMs: Date.now() - t0 }));
    }
    if (url.pathname === '/bp-shift-1400') {
      debugger;
      await new Promise((r) => setTimeout(r, 1400));
      return new Response('should-have-timed-out');
    }
    if (url.pathname === '/bp-binding-shift') {
      const out = await echo.greetShift('cdp');
      return new Response(JSON.stringify(out));
    }
    return new Response('ok');
  },
};
`,
  );

  const host = await startHost(hostBin, workerBin, appDir, [
    '--bindings-dir',
    bindingsDir,
    '--inspect',
    '127.0.0.1:0',
    '--inspect-bindings',
    'on',
  ]);
  try {
    const listResp = await rawHttpRequest(host.inspectorPort, 'GET', '/json/list');
    assert.equal(listResp.status, 200);
    const targets = JSON.parse(listResp.body);
    const bindingTarget = targets.find((t) => t.title && t.title.includes('echo'));
    assert.ok(bindingTarget, `Missing echo binding target in ${listResp.body}`);

    // 1. App pause > 600ms deadline, evaluate Watch, resume, then create setTimeout(400):
    //    both deadline shifting and libuv loop-clock refresh must hold so the timer
    //    waits ~400ms (never fires at 0ms) and still completes within the shifted 600ms budget.
    const { status, client } = await CdpClient.connect(
      host.inspectorPort,
      `/${host.inspectorUuid}`,
    );
    assert.equal(status, 101);
    try {
      await client.send('Debugger.enable');
      const pausedPromise = client.waitForEvent('Debugger.paused');
      const httpPromise = httpGet(host.httpPort, '/bp-shift-400').catch((e) => ({ err: e }));
      const pausedEvt = await pausedPromise;
      await new Promise((r) => setTimeout(r, 900));
      const frameEval = await client.send('Debugger.evaluateOnCallFrame', {
        callFrameId: pausedEvt.params.callFrames[0].callFrameId,
        expression:
          '(() => { let n = 0; for (let i = 0; i < 20000; ++i) n += 1; return tag + ":" + n; })()',
        returnByValue: true,
      });
      assert.equal(frameEval.result.value, 'clock-shifted-ok:20000');
      const resumeAt = Date.now();
      await client.send('Debugger.resume');
      const resp = await httpPromise;
      const postResumeElapsedMs = Date.now() - resumeAt;
      if (resp.err) throw resp.err;
      assert.equal(
        resp.status,
        200,
        `Paused request must survive >600ms breakpoint pause via clock shifting, got ${resp.status}: ${resp.body}\nstderr:\n${host.getStderr()}`,
      );
      const body = JSON.parse(resp.body);
      assert.equal(body.tag, 'clock-shifted-ok');
      assert.ok(
        body.waitedMs >= 350 && postResumeElapsedMs >= 350,
        `Post-resume setTimeout(400) must wait ~400ms, got waitedMs=${body.waitedMs}, postResumeElapsedMs=${postResumeElapsedMs}`,
      );
    } finally {
      client.close();
    }

    // 2. Binding pause > 600ms deadline: binding_interrupt_handler must freeze the deadline
    //    during pause so Watch evaluation returns "hi:cdp:20000" instead of throwing
    //    InternalError: interrupted, and post-resume setTimeout(400) waits ~400ms -> HTTP 200.
    const { status: bndStatus, client: bndClient } = await CdpClient.connect(
      host.inspectorPort,
      `/${bindingTarget.id}`,
    );
    assert.equal(bndStatus, 101);
    try {
      await bndClient.send('Debugger.enable');
      const bndPausedPromise = bndClient.waitForEvent('Debugger.paused');
      const bndHttpPromise = httpGet(host.httpPort, '/bp-binding-shift').catch((e) => ({
        err: e,
      }));
      const bndPausedEvt = await bndPausedPromise;
      await new Promise((r) => setTimeout(r, 900));
      const bndEval = await bndClient.send('Debugger.evaluateOnCallFrame', {
        callFrameId: bndPausedEvt.params.callFrames[0].callFrameId,
        expression:
          '(() => { let n = 0; for (let i = 0; i < 20000; ++i) n += 1; return greeting + ":" + n; })()',
        returnByValue: true,
      });
      assert.equal(
        bndEval.result.value,
        'hi:cdp:20000',
        `Binding Watch evaluation after 900ms pause (>600ms timeout) must not throw interrupted, got ${JSON.stringify(bndEval)}`,
      );
      const bndResumeAt = Date.now();
      await bndClient.send('Debugger.resume');
      const bndResp = await bndHttpPromise;
      const bndPostResumeMs = Date.now() - bndResumeAt;
      if (bndResp.err) throw bndResp.err;
      assert.equal(
        bndResp.status,
        200,
        `Paused Binding RPC must survive >600ms breakpoint pause, got ${bndResp.status}: ${bndResp.body}\nstderr:\n${host.getStderr()}`,
      );
      const bndBody = JSON.parse(bndResp.body);
      assert.equal(bndBody.greeting, 'hi:cdp');
      assert.ok(
        bndBody.waitedMs >= 350 && bndPostResumeMs >= 350,
        `Post-resume Binding setTimeout(400) must wait ~400ms, got waitedMs=${bndBody.waitedMs}, postResumeMs=${bndPostResumeMs}`,
      );
    } finally {
      bndClient.close();
    }

    // 3. App pause > 600ms deadline, resume, then create setTimeout(1400):
    //    libuv loop-clock refresh must prevent the 1400ms timer from firing early (~500ms);
    //    the shifted 600ms request deadline must expire first with HTTP 504.
    //    Run last on this worker because a 504 with a live timer poisons the worker.
    await new Promise((r) => setTimeout(r, 100));
    const { status: status2, client: client2 } = await CdpClient.connect(
      host.inspectorPort,
      `/${host.inspectorUuid}`,
    );
    assert.equal(status2, 101);
    try {
      await client2.send('Debugger.enable');
      const pausedPromise = client2.waitForEvent('Debugger.paused');
      const httpPromise = httpGet(host.httpPort, '/bp-shift-1400').catch((e) => ({ err: e }));
      await pausedPromise;
      await new Promise((r) => setTimeout(r, 900));
      await client2.send('Debugger.resume');
      const resp = await httpPromise;
      if (resp.err) throw resp.err;
      assert.equal(
        resp.status,
        504,
        `Post-resume setTimeout(1400) must hit 600ms request.timeout (504) instead of firing early, got ${resp.status}: ${resp.body}`,
      );
    } finally {
      client2.close();
    }
  } finally {
    await stopHost(host.child);
  }

  // 4. Positive control on a fresh worker: without pausing, a 1500ms handler exceeds
  //    the 600ms request.timeout and must fail with 504.
  const controlHost = await startHost(hostBin, workerBin, appDir, [
    '--bindings-dir',
    bindingsDir,
    '--inspect',
    '127.0.0.1:0',
  ]);
  try {
    const timeoutResp = await httpGet(controlHost.httpPort, '/no-pause-timeout');
    assert.equal(
      timeoutResp.status,
      504,
      `Positive control must hit 600ms request.timeout (504), got ${timeoutResp.status}: ${timeoutResp.body}`,
    );
  } finally {
    await stopHost(controlHost.child);
  }
}

async function testTrustedBytecodeArtifactModes(hostBin, workerBin, compilerBin, tmpRoot) {
  if (!compilerBin || !fs.existsSync(compilerBin)) {
    return;
  }
  const bcDir = path.join(tmpRoot, 'app-bytecode');
  const appDir = path.join(bcDir, 'app');
  const stateDir = path.join(bcDir, 'state');
  fs.mkdirSync(appDir, { recursive: true });
  fs.mkdirSync(stateDir, { recursive: true });

  fs.writeFileSync(
    path.join(appDir, 'workerlet.json'),
    JSON.stringify({ apiVersion: 'workerlet/app-v2', permissions: { modules: [] } }),
  );
  const bundlePath = path.join(appDir, 'bundle.mjs');
  fs.writeFileSync(
    bundlePath,
    `export default { fetch() { return new Response('from-artifact-ok'); } };\n`,
  );

  // Generate Ed25519 keypair and write raw 32-byte public key with strict 0600 permissions.
  const { publicKey, privateKey } = crypto.generateKeyPairSync('ed25519');
  const spkiDer = publicKey.export({ type: 'spki', format: 'der' });
  const rawPubKey = spkiDer.subarray(spkiDer.length - 32);
  assert.equal(rawPubKey.length, 32);
  const pubKeyPath = path.join(bcDir, 'dev-key.pub');
  fs.writeFileSync(pubKeyPath, rawPubKey);
  if (process.platform !== 'win32') {
    fs.chmodSync(pubKeyPath, 0o600);
  }

  const hostConfigPath = path.join(bcDir, 'host.json');
  fs.writeFileSync(
    hostConfigPath,
    JSON.stringify({
      apiVersion: 'workerlet/host-v2',
      paths: {
        applications: bcDir,
        state: stateDir,
        secrets: path.join(bcDir, 'secrets-{application}'),
      },
      admin: { unix: path.join(stateDir, 'admin.sock') },
      capacity: {
        workersTotal: 1,
        channelsTotal: 128,
        maxChannelMessageSize: '1MiB',
        channelIdleTimeout: '60s',
      },
      listeners: [
        {
          name: 'public',
          tcp: '127.0.0.1:0',
          publicOrigin: 'http://127.0.0.1',
          routing: { mode: 'path' },
          limits: { channels: 128 },
        },
      ],
      trustedBytecodeKeys: { 'dev-key': pubKeyPath },
    }),
  );

  const qjsbPath = path.join(appDir, 'bundle.qjsb');
  const attPath = path.join(appDir, 'bundle.qjsb.attestation.json');
  const msgPath = path.join(bcDir, 'signing-message.bin');
  const sigPath = path.join(appDir, 'bundle.qjsb.sig');

  const comp = spawnSync(
    compilerBin,
    [
      '--source',
      bundlePath,
      '--source-name',
      'file://local/v1/bundle.qjsb',
      '--application',
      'local',
      '--version',
      'v1',
      '--key-id',
      'dev-key',
      '--bytecode-out',
      qjsbPath,
      '--attestation-out',
      attPath,
      '--signing-message-out',
      msgPath,
    ],
    { encoding: 'utf8', timeout: 30000 },
  );
  assert.equal(comp.status, 0, `compiler failed: ${comp.stderr}`);
  const sig = crypto.sign(null, fs.readFileSync(msgPath), privateKey);
  assert.equal(sig.length, 64);
  fs.writeFileSync(sigPath, sig);

  // 1. --artifact-mode bytecode + --inspect works and supports Runtime.evaluate + HeapSnapshot
  const host = await startHost(hostBin, workerBin, appDir, [
    '--host-config',
    hostConfigPath,
    '--artifact-mode',
    'bytecode',
    '--bytecode-version',
    'v1',
    '--inspect',
    '127.0.0.1:0',
  ]);
  try {
    const resp = await httpGet(host.httpPort, '/@workerlet/local/');
    assert.equal(resp.status, 200);
    assert.equal(resp.body, 'from-artifact-ok');

    const { status, client } = await CdpClient.connect(
      host.inspectorPort,
      `/${host.inspectorUuid}`,
    );
    assert.equal(status, 101);
    try {
      await client.send('Runtime.enable');
      const r = await client.send('Runtime.evaluate', {
        expression: '6 * 7',
        returnByValue: true,
      });
      assert.equal(r.result.value, 42);
    } finally {
      client.close();
    }
  } finally {
    await stopHost(host.child);
  }

  // 2. --artifact-mode bytecode + --inspect-brk fails at startup (stripped .qjsb unsupported)
  const brkRes = spawnSync(
    hostBin,
    [
      '--app-dir',
      appDir,
      '--worker',
      workerBin,
      '--listen',
      '127.0.0.1:0',
      '--host-config',
      hostConfigPath,
      '--artifact-mode',
      'bytecode',
      '--bytecode-version',
      'v1',
      '--inspect-brk',
      '127.0.0.1:0',
    ],
    { encoding: 'utf8', timeout: 10000 },
  );
  assert.notEqual(brkRes.status, 0, 'Stripped .qjsb with --inspect-brk must fail');

  // 3. Tampered signature fails closed under --artifact-mode auto
  const badSig = Buffer.from(sig);
  badSig[0] ^= 0xff;
  fs.writeFileSync(sigPath, badSig);
  const tamperRes = spawnSync(
    hostBin,
    [
      '--app-dir',
      appDir,
      '--worker',
      workerBin,
      '--listen',
      '127.0.0.1:0',
      '--host-config',
      hostConfigPath,
      '--artifact-mode',
      'auto',
      '--bytecode-version',
      'v1',
    ],
    { encoding: 'utf8', timeout: 10000 },
  );
  assert.notEqual(tamperRes.status, 0, 'Tampered .qjsb.sig must fail closed under auto');

  // 4. Signed attestation with mismatched compatibilityId:
  //    --artifact-mode bytecode fails closed; --artifact-mode auto falls back to source!
  const attObj = JSON.parse(fs.readFileSync(attPath, 'utf8'));
  attObj.compatibilityId = 'sha256:' + '0'.repeat(64);
  const compatAttBytes = Buffer.from(JSON.stringify(attObj) + '\n', 'utf8');
  fs.writeFileSync(attPath, compatAttBytes);
  const msgParts = [Buffer.from('workerlet-bytecode-attestation-v1\0', 'utf8')];
  for (const field of [
    attObj.schema,
    attObj.application,
    attObj.version,
    attObj.sourceName,
    attObj.sourceSha256,
    attObj.bytecodeSha256,
    attObj.compatibilityId,
    attObj.keyId,
  ]) {
    const b = Buffer.from(field, 'utf8');
    const lenBuf = Buffer.alloc(4);
    lenBuf.writeUInt32BE(b.length, 0);
    msgParts.push(lenBuf, b);
  }
  const compatSig = crypto.sign(null, Buffer.concat(msgParts), privateKey);
  fs.writeFileSync(sigPath, compatSig);

  const compatBytecodeRes = spawnSync(
    hostBin,
    [
      '--app-dir',
      appDir,
      '--worker',
      workerBin,
      '--listen',
      '127.0.0.1:0',
      '--host-config',
      hostConfigPath,
      '--artifact-mode',
      'bytecode',
      '--bytecode-version',
      'v1',
    ],
    { encoding: 'utf8', timeout: 10000 },
  );
  assert.notEqual(
    compatBytecodeRes.status,
    0,
    'Compatibility-mismatched signed .qjsb must fail closed under --artifact-mode bytecode',
  );

  const fallbackHost = await startHost(hostBin, workerBin, appDir, [
    '--host-config',
    hostConfigPath,
    '--artifact-mode',
    'auto',
    '--bytecode-version',
    'v1',
    '--inspect',
    '127.0.0.1:0',
  ]);
  try {
    const resp = await httpGet(fallbackHost.httpPort, '/@workerlet/local/');
    assert.equal(resp.status, 200);
    assert.equal(resp.body, 'from-artifact-ok');
  } finally {
    await stopHost(fallbackHost.child);
  }
}

async function testHeapSnapshotAbortMidTraversal(hostBin, workerBin, tmpRoot) {
  const appDir = path.join(tmpRoot, 'app-heap-abort');
  fs.mkdirSync(appDir, { recursive: true });
  fs.writeFileSync(
    path.join(appDir, 'workerlet.json'),
    JSON.stringify({ apiVersion: 'workerlet/app-v2', permissions: { modules: [] } }),
  );
  // Allocate a retained graph large enough that HeapProfiler.takeHeapSnapshot spans
  // multiple traversal/streaming checks so mid-snapshot disconnect and shutdown abort it.
  fs.writeFileSync(
    path.join(appDir, 'bundle.mjs'),
    `
const retained = [];
for (let i = 0; i < 120000; ++i) {
  retained.push({ id: i, tag: 'node-' + i, pair: [i, i + 1] });
}
globalThis.__retainedGraph = retained;
export default {
  fetch() {
    return new Response(String(globalThis.__retainedGraph.length));
  },
};
`,
  );

  const host = await startHost(hostBin, workerBin, appDir, ['--inspect', '127.0.0.1:0']);
  let stopped = false;
  try {
    const okResp = await httpGet(host.httpPort, '/');
    assert.equal(okResp.status, 200);
    assert.equal(okResp.body, '120000');

    // 1. Wait deterministically for the worker to emit a snapshot progress/chunk checkpoint
    //    before disconnecting WS -> old snapshot aborts before completion, new client's first
    //    command (Runtime.enable, id=1) receives exact 1 reply, and subsequent HTTP succeeds.
    const first = await CdpClient.connect(host.inspectorPort, `/${host.inspectorUuid}`);
    assert.equal(first.status, 101);
    await first.client.send('HeapProfiler.enable');
    let firstCompleted = false;
    const checkpointPromise = new Promise((resolve, reject) => {
      const deadline = setTimeout(
        () => reject(new Error('Timed out waiting for snapshot checkpoint')),
        10000,
      );
      const check = () => {
        for (const e of first.client.events) {
          if (
            e.method === 'HeapProfiler.addHeapSnapshotChunk' ||
            (e.method === 'HeapProfiler.reportHeapSnapshotProgress' && !e.params?.finished)
          ) {
            clearTimeout(deadline);
            resolve(e.method);
            return;
          }
        }
        setTimeout(check, 2);
      };
      check();
    });
    const snap1 = first.client
      .send('HeapProfiler.takeHeapSnapshot', { reportProgress: true }, 30000)
      .then(() => {
        firstCompleted = true;
      })
      .catch(() => {});
    await checkpointPromise;
    assert.equal(firstCompleted, false, 'Snapshot must still be in progress at checkpoint');
    first.client.sock.destroy();
    await snap1;
    assert.equal(firstCompleted, false, 'Disconnected snapshot must not complete normally');

    let second = null;
    const reconnectDeadline = Date.now() + 5000;
    while (Date.now() < reconnectDeadline) {
      const attempt = await CdpClient.connect(host.inspectorPort, `/${host.inspectorUuid}`);
      if (attempt.status === 101) {
        second = attempt.client;
        break;
      }
      await new Promise((r) => setTimeout(r, 10));
    }
    assert.ok(second, 'Subsequent CDP client must attach cleanly after mid-snapshot disconnect');
    try {
      // Immediately send the new client's first command (Runtime.enable, id=1) and follow-up.
      await second.send('Runtime.enable');
      const evalRes = await second.send('Runtime.evaluate', {
        expression: '1 + 1',
        returnByValue: true,
      });
      assert.equal(evalRes.result.value, 2, 'Runtime.evaluate must succeed after snapshot abort');
      const postAbortHttp = await httpGet(host.httpPort, '/');
      assert.equal(postAbortHttp.status, 200);
      assert.equal(postAbortHttp.body, '120000');

      // 2. Host SIGTERM (POSIX) mid-snapshot at deterministic checkpoint -> aborts promptly and
      //    exits cleanly with code 0.
      if (process.platform !== 'win32') {
        await second.send('HeapProfiler.enable');
        const startEvtLen = second.events.length;
        let secondCompleted = false;
        const checkpoint2 = new Promise((resolve, reject) => {
          const deadline = setTimeout(
            () => reject(new Error('Timed out waiting for second snapshot checkpoint')),
            10000,
          );
          const check = () => {
            for (let i = startEvtLen; i < second.events.length; ++i) {
              const e = second.events[i];
              if (
                e.method === 'HeapProfiler.addHeapSnapshotChunk' ||
                (e.method === 'HeapProfiler.reportHeapSnapshotProgress' && !e.params?.finished)
              ) {
                clearTimeout(deadline);
                resolve(e.method);
                return;
              }
            }
            setTimeout(check, 2);
          };
          check();
        });
        const snap2 = second
          .send('HeapProfiler.takeHeapSnapshot', { reportProgress: true }, 30000)
          .then(() => {
            secondCompleted = true;
          })
          .catch(() => {});
        await checkpoint2;
        const exitStart = Date.now();
        const exitCode = await new Promise((resolve) => {
          host.child.once('exit', (code) => resolve(code));
          host.child.kill('SIGTERM');
        });
        const exitMs = Date.now() - exitStart;
        stopped = true;
        await snap2;
        assert.equal(secondCompleted, false, 'SIGTERM mid-snapshot must abort before completion');
        assert.equal(exitCode, 0, `SIGTERM mid-snapshot must exit cleanly with 0, got ${exitCode}`);
        assert.ok(exitMs < 5000, `SIGTERM mid-snapshot must exit promptly (<5s), took ${exitMs}ms`);
      }
    } finally {
      second.close();
    }
  } finally {
    if (!stopped) {
      await stopHost(host.child);
    }
  }
}

async function testInspectorShutdownRetiresPendingDiscoveryHttp(hostBin, workerBin, tmpRoot) {
  if (process.platform === 'win32') {
    return;
  }
  const appDir = path.join(tmpRoot, 'app-pending-discovery-shutdown');
  fs.mkdirSync(appDir, { recursive: true });
  fs.writeFileSync(
    path.join(appDir, 'workerlet.json'),
    JSON.stringify({ apiVersion: 'workerlet/app-v2', permissions: { modules: [] } }),
  );
  fs.writeFileSync(
    path.join(appDir, 'bundle.mjs'),
    `export default { fetch() { return new Response('ok'); } };\n`,
  );

  const host = await startHost(hostBin, workerBin, appDir, ['--inspect', '127.0.0.1:0']);
  const stalledDiscovery = net.createConnection({ host: '127.0.0.1', port: host.inspectorPort });
  stalledDiscovery.on('error', () => {});
  let wsClient = null;
  let stopped = false;
  try {
    await new Promise((resolve, reject) => {
      stalledDiscovery.once('connect', resolve);
      stalledDiscovery.once('error', reject);
    });
    // Send partial HTTP headers without terminating CRLFCRLF and keep socket open.
    stalledDiscovery.write('GET /json/list HTTP/1.1\r\nHost: 127.0.0.1\r\n');

    // Also attach a cooperating upgraded WebSocket debugger client as positive control.
    const up = await CdpClient.connect(host.inspectorPort, `/${host.inspectorUuid}`);
    assert.equal(up.status, 101);
    wsClient = up.client;
    await wsClient.send('Runtime.enable');

    // Terminate host while stalledDiscovery stays open: host must exit 0 promptly without
    // waiting for peer closure.
    const exitStart = Date.now();
    const exitCode = await new Promise((resolve) => {
      host.child.once('exit', (code) => resolve(code));
      host.child.kill('SIGTERM');
    });
    const exitMs = Date.now() - exitStart;
    stopped = true;
    assert.equal(exitCode, 0, `Shutdown with pending discovery HTTP must exit 0, got ${exitCode}`);
    assert.ok(
      exitMs < 3000,
      `Shutdown must retire pending discovery HTTP promptly (<3s), took ${exitMs}ms`,
    );
  } finally {
    stalledDiscovery.destroy();
    if (wsClient) wsClient.close();
    if (!stopped) {
      await stopHost(host.child);
    }
  }
}

async function testOrdinaryInspectStartupWatchdogTimeout(hostBin, workerBin, tmpRoot) {
  const appDir = path.join(tmpRoot, 'app-ordinary-inspect-hang');
  fs.mkdirSync(appDir, { recursive: true });
  fs.writeFileSync(
    path.join(appDir, 'workerlet.json'),
    JSON.stringify({ apiVersion: 'workerlet/app-v2', permissions: { modules: [] } }),
  );
  // Blocking top-level init under ordinary --inspect (NOT --inspect-wait/--inspect-brk) must
  // still trip the 10-second startup readiness watchdog.
  fs.writeFileSync(
    path.join(appDir, 'bundle.mjs'),
    `
while (true) {}
export default { fetch() { return new Response('never'); } };
`,
  );

  const started = Date.now();
  const res = spawnSync(
    hostBin,
    [
      '--app-dir',
      appDir,
      '--worker',
      workerBin,
      '--listen',
      '127.0.0.1:0',
      '--ready-fd',
      '1',
      '--inspect',
      '127.0.0.1:0',
    ],
    { encoding: 'utf8', timeout: 20000 },
  );
  const elapsedMs = Date.now() - started;
  assert.notEqual(
    res.status,
    0,
    `Hung ordinary --inspect startup must exit non-zero (stderr=${res.stderr})`,
  );
  assert.equal(
    res.stdout.trim(),
    '',
    `Hung ordinary --inspect startup must never report ready on stdout (stdout=${res.stdout})`,
  );
  assert.match(
    res.stderr,
    /did not become READY in time/i,
    `Expected READY timeout diagnostic on stderr, got: ${res.stderr}`,
  );
  assert.ok(
    elapsedMs >= 8000 && elapsedMs < 18000,
    `Ordinary --inspect readiness timeout should trip around 10s, took ${elapsedMs}ms`,
  );
}

async function testInspectorRollbackOnStartupHealthCheckFailure(hostBin, workerBin, tmpRoot) {
  const appDir = path.join(tmpRoot, 'app-health-fail');
  fs.mkdirSync(appDir, { recursive: true });
  fs.writeFileSync(
    path.join(appDir, 'workerlet.json'),
    JSON.stringify({
      apiVersion: 'workerlet/app-v2',
      permissions: { modules: [] },
      healthCheck: { path: '/healthz', timeout: '2s' },
    }),
  );
  fs.writeFileSync(
    path.join(appDir, 'bundle.mjs'),
    `export default { fetch() { return new Response('unhealthy', { status: 503 }); } };`,
  );

  // Reserve a free ephemeral port, release it, then bind --inspect to it so we can
  // verify the inspector socket is cleanly stopped and released after startup rollback.
  const probeSrv = net.createServer();
  await new Promise((resolve) => probeSrv.listen(0, '127.0.0.1', resolve));
  const inspPort = probeSrv.address().port;
  await new Promise((resolve) => probeSrv.close(resolve));

  const res = spawnSync(
    hostBin,
    [
      '--app-dir',
      appDir,
      '--worker',
      workerBin,
      '--listen',
      '127.0.0.1:0',
      '--inspect',
      `127.0.0.1:${inspPort}`,
    ],
    { encoding: 'utf8', timeout: 15000 },
  );
  assert.notEqual(res.status, 0, 'Failing startup health check must exit non-zero');
  assert.match(res.stderr, /startup health check failed/i);

  const rebindSrv = net.createServer();
  await new Promise((resolve, reject) => {
    rebindSrv.once('error', reject);
    rebindSrv.listen(inspPort, '127.0.0.1', resolve);
  });
  await new Promise((resolve) => rebindSrv.close(resolve));
}

async function main() {
  const args = parseArgs(process.argv);
  const tmpRoot = fs.mkdtempSync(path.join(os.tmpdir(), 'workerlet-inspector-e2e-'));
  try {
    const dummyApp = path.join(tmpRoot, 'dummy');
    fs.mkdirSync(dummyApp, { recursive: true });
    testCliFailClosed(args.host, args.worker, dummyApp, tmpRoot);
    await testNormalInspectSecurityCdpAndPooledReset(args.host, args.worker, tmpRoot);
    await testInspectBrkStartupBarrier(args.host, args.worker, tmpRoot);
    await testInspectWaitAttachTimeout(args.host, args.worker, tmpRoot);
    await testInspectWaitStartupBarrierClockRefresh(args.host, args.worker, tmpRoot);
    await testMultiTargetBindings(args.host, args.worker, tmpRoot);
    await testBindingFilterAndBrkBinding(args.host, args.worker, tmpRoot);
    await testPauseClockShiftingPreservesRequestDeadline(args.host, args.worker, tmpRoot);
    await testHeapSnapshotAbortMidTraversal(args.host, args.worker, tmpRoot);
    await testInspectorShutdownRetiresPendingDiscoveryHttp(args.host, args.worker, tmpRoot);
    await testOrdinaryInspectStartupWatchdogTimeout(args.host, args.worker, tmpRoot);
    await testInspectorRollbackOnStartupHealthCheckFailure(args.host, args.worker, tmpRoot);
    await testTrustedBytecodeArtifactModes(args.host, args.worker, args.compiler, tmpRoot);
    console.log('PASS: inspector_cdp_e2e');
  } finally {
    fs.rmSync(tmpRoot, { recursive: true, force: true });
  }
}

main().catch((err) => {
  console.error('FAIL:', err?.stack || err);
  process.exit(1);
});
