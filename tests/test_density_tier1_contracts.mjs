#!/usr/bin/env node
// Permanent regression suite for Tier 1 multi-tenant density memory hygiene:
// 1. P1-3 (tjsc -m -s -s JS_WRITE_OBJ_STRIP_DEBUG in non-debugger builds):
//    built-in bootstrap functions preserve .name, and uncaught microtask
//    exceptions thrown inside stripped bootstrap helpers attribute
//    ErrorEvent.filename / lineno / colno directly to the calling user JS frame.
// 2. P0-2 (Binding-aware pre-sandbox NSS warm-up & UV_THREADPOOL_SIZE=1/2):
//    - Pure compute worker (no User egress, no Bindings) still executes async
//      SubtleCrypto on its 1-thread zero-NSS pre-warmed libuv threadpool under
//      strict sandboxing.
//    - Worker with User egress completely denied + Trusted Binding carrying
//      "network-client" / net.allow: ["localhost:<port>"] still primes glibc
//      NSS before Landlock and resolves "localhost" successfully.

import assert from 'node:assert/strict';
import { createHash } from 'node:crypto';
import fs from 'node:fs';
import http from 'node:http';
import os from 'node:os';
import path from 'node:path';
import { spawn } from 'node:child_process';

function parseArgs(argv) {
  const out = { host: '', worker: '' };
  for (let i = 2; i + 1 < argv.length; i += 2) {
    const k = argv[i];
    const v = argv[i + 1];
    if (k === '--host') out.host = v;
    else if (k === '--worker') out.worker = v;
    else throw new Error(`Unknown flag: ${k}`);
  }
  if (!out.host || !out.worker) {
    throw new Error('Usage: test_density_tier1_contracts.mjs --host <bin> --worker <bin>');
  }
  return out;
}

function httpGet(port, reqPath) {
  return new Promise((resolve, reject) => {
    http
      .get({ host: '127.0.0.1', port, path: reqPath, agent: false }, (res) => {
        const chunks = [];
        res.on('data', (c) => chunks.push(c));
        res.on('end', () =>
          resolve({
            status: res.statusCode,
            headers: res.headers,
            body: Buffer.concat(chunks).toString('utf8'),
          }),
        );
      })
      .on('error', reject);
  });
}

function startHost(hostBin, workerBin, appDir, extraArgs = []) {
  return new Promise((resolve, reject) => {
    const child = spawn(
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
        '--workers',
        '1',
        ...extraArgs,
      ],
      { stdio: ['ignore', 'pipe', 'pipe'] },
    );
    let stderr = '';
    let stdout = '';
    let readyPort = 0;
    const timer = setTimeout(() => {
      child.kill('SIGKILL');
      reject(new Error(`Timed out waiting for workerlet ready: ${stderr}`));
    }, 15000);
    child.stdout.on('data', (d) => {
      stdout += d.toString('utf8');
      for (const line of stdout.split('\n')) {
        if (!line.trim()) continue;
        try {
          const parsed = JSON.parse(line);
          if (parsed.port) {
            readyPort = parsed.port;
            clearTimeout(timer);
            resolve({ child, port: readyPort, getStderr: () => stderr });
          }
        } catch {}
      }
    });
    child.stderr.on('data', (d) => {
      stderr += d.toString('utf8');
    });
    child.on('exit', (code) => {
      if (!readyPort) {
        clearTimeout(timer);
        reject(new Error(`host exited ${code}: ${stderr}`));
      }
    });
  });
}

function stopHost(child) {
  return new Promise((resolve) => {
    if (!child || child.exitCode !== null || child.signalCode !== null) {
      resolve();
      return;
    }
    const killTimer = setTimeout(() => child.kill('SIGKILL'), 3000);
    child.once('exit', () => {
      clearTimeout(killTimer);
      resolve();
    });
    child.kill('SIGTERM');
  });
}

async function testNoNetComputeCryptoAndErrorSourceLocation(hostBin, workerBin, tmpRoot) {
  const appDir = path.join(tmpRoot, 'compute-strip-debug-app');
  fs.mkdirSync(appDir, { recursive: true });
  fs.writeFileSync(
    path.join(appDir, 'workerlet.json'),
    JSON.stringify({
      apiVersion: 'workerlet/app-v3',
      entry: 'worker.mjs',
      permissions: {},
    }),
  );

  // Line numbers are intentionally pinned so the assertion verifies exact user
  // source line attribution when an error is thrown inside a stripped built-in.
  const workerSource = [
    'const events = [];', // line 1
    "addEventListener('error', (ev) => {", // line 2
    '  ev.preventDefault();', // line 3
    '  events.push({', // line 4
    '    filename: ev.filename,', // line 5
    '    lineno: ev.lineno,', // line 6
    '    colno: ev.colno,', // line 7
    '    name: ev.error?.name ?? "",', // line 8
    '  });', // line 9
    '});', // line 10
    'function triggerStrippedBuiltinError() {', // line 11
    "  new Headers({ 'bad header': '1' });", // line 12
    '}', // line 13
    'export default {', // line 14
    '  async fetch(req) {', // line 15
    '    const url = new URL(req.url);', // line 16
    "    if (url.pathname === '/check') {", // line 17
    '      events.length = 0;', // line 18
    '      queueMicrotask(() => {', // line 19
    '        triggerStrippedBuiltinError();', // line 20
    '      });', // line 21
    '      await scheduler.wait(5);', // line 22
    "      const digestBuf = await crypto.subtle.digest('SHA-256', new TextEncoder().encode('tier1'));", // line 23
    '      const digestHex = Array.from(new Uint8Array(digestBuf), (b) => b.toString(16).padStart(2, "0")).join("");', // line 24
    '      return Response.json({', // line 25
    '        fetchName: fetch.name,', // line 26
    '        responseTextName: Response.prototype.text.name,', // line 27
    '        headersGetName: Headers.prototype.get.name,', // line 28
    '        digestHex,', // line 29
    '        events,', // line 30
    '      });', // line 31
    '    }', // line 32
    "    return new Response('ok');", // line 33
    '  },', // line 34
    '};', // line 35
  ].join('\n');
  fs.writeFileSync(path.join(appDir, 'worker.mjs'), workerSource);

  const { child, port, getStderr } = await startHost(hostBin, workerBin, appDir);
  try {
    const res = await httpGet(port, '/check');
    assert.equal(res.status, 200, `${res.body}\n${getStderr()}`);
    const data = JSON.parse(res.body);
    assert.equal(data.fetchName, 'fetch');
    assert.equal(data.responseTextName, 'text');
    assert.equal(data.headersGetName, 'get');
    assert.equal(data.digestHex, createHash('sha256').update('tier1').digest('hex'));
    assert.equal(data.events.length, 1, `Expected 1 ErrorEvent: ${JSON.stringify(data.events)}`);
    assert.equal(data.events[0].name, 'TypeError');
    assert.ok(
      typeof data.events[0].filename === 'string' && data.events[0].filename.length > 0,
      `ErrorEvent.filename must report user module, got ${JSON.stringify(data.events[0])}`,
    );
    assert.equal(
      data.events[0].lineno,
      12,
      `ErrorEvent.lineno must point to user call site line 12, got ${JSON.stringify(data.events[0])}`,
    );
    assert.ok(
      data.events[0].colno >= 0,
      `ErrorEvent.colno must be non-negative, got ${JSON.stringify(data.events[0])}`,
    );
  } finally {
    await stopHost(child);
  }
}

async function testTrustedBindingDnsWhenUserEgressDenied(hostBin, workerBin, tmpRoot) {
  const upstream = http.createServer((_req, res) => {
    res.writeHead(200, { 'content-type': 'text/plain' });
    res.end('binding-dns-ok');
  });
  await new Promise((resolve) => upstream.listen(0, '127.0.0.1', resolve));
  const upstreamPort = upstream.address().port;

  try {
    const appDir = path.join(tmpRoot, 'binding-dns-app');
    const bindingsDir = path.join(tmpRoot, 'bindings');
    const netBindingDir = path.join(bindingsDir, 'dns-probe');
    fs.mkdirSync(appDir, { recursive: true });
    fs.mkdirSync(netBindingDir, { recursive: true });

    fs.writeFileSync(
      path.join(netBindingDir, 'manifest.json'),
      JSON.stringify({
        apiVersion: 'workerlet/binding-v1',
        sandbox: { requires: ['network-client'] },
        permissions: {
          modules: [],
          net: { allow: [`localhost:${upstreamPort}`, `127.0.0.1:${upstreamPort}`] },
          fs: { read: [], write: [] },
          env: [],
          stdio: [],
        },
      }),
    );

    fs.writeFileSync(
      path.join(netBindingDir, 'index.js'),
      `
export default (ctx) => ({
  async fetchLocalhost() {
    const res = await fetch('http://localhost:' + ctx.config.port + '/ping');
    return { status: res.status, text: await res.text() };
  },
});
`,
    );

    // User App deliberately denies ALL outbound fetch (empty permissions.fetch),
    // while mounting the Trusted Binding with "network-client" profile.
    fs.writeFileSync(
      path.join(appDir, 'workerlet.json'),
      JSON.stringify({
        apiVersion: 'workerlet/app-v3',
        entry: 'worker.mjs',
        permissions: {},
        bindings: {
          'dns-probe': {
            envName: 'PROBE',
            config: { port: upstreamPort },
            permissions: {
              net: { allow: [`localhost:${upstreamPort}`, `127.0.0.1:${upstreamPort}`] },
            },
          },
        },
      }),
    );

    fs.writeFileSync(
      path.join(appDir, 'worker.mjs'),
      `
export default {
  async fetch(_req, env) {
    let userDenied = false;
    try {
      await fetch('http://localhost:${upstreamPort}/ping');
    } catch {
      userDenied = true;
    }
    const bindingRes = await env.PROBE.fetchLocalhost();
    return Response.json({ userDenied, bindingRes });
  },
};
`,
    );

    const { child, port, getStderr } = await startHost(hostBin, workerBin, appDir, [
      '--bindings-dir',
      bindingsDir,
    ]);
    try {
      const res = await httpGet(port, '/');
      assert.equal(res.status, 200, `${res.body}\n${getStderr()}`);
      assert.deepEqual(JSON.parse(res.body), {
        userDenied: true,
        bindingRes: { status: 200, text: 'binding-dns-ok' },
      });
    } finally {
      await stopHost(child);
    }
  } finally {
    await new Promise((resolve) => upstream.close(resolve));
  }
}

async function main() {
  const { host: hostBin, worker: workerBin } = parseArgs(process.argv);
  const tmpRoot = fs.mkdtempSync(path.join(os.tmpdir(), 'workerlet-density-tier1-'));
  try {
    await testNoNetComputeCryptoAndErrorSourceLocation(hostBin, workerBin, tmpRoot);
    await testTrustedBindingDnsWhenUserEgressDenied(hostBin, workerBin, tmpRoot);
    console.log('PASS: density_tier1_contracts');
  } finally {
    fs.rmSync(tmpRoot, { recursive: true, force: true });
  }
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
