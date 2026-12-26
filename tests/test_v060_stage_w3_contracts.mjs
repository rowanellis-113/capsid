#!/usr/bin/env node
// Permanent regression suite for v0.6.0 Stage W3:
// 1. Request.prototype.bytes(), Response.prototype.bytes(), Blob.prototype.bytes(),
//    and File.prototype.bytes(), including strict Uint8Array chunk validation,
//    full 14-subtest WPT response-error-from-stream.any.js propagation parity,
//    and Binding RPC v2 Request/Response .bytes() cross-runtime round-trips.
// 2. Single-module-source Blob & File repairs: stream-override immunity across
//    bytes()/arrayBuffer()/text(), EndingType enum validation, and Web IDL
//    [Clamp] long long slice() rounding (ties to even).
// 3. Single-module-source FormData repairs: private #entries brand checks,
//    TypeError on new FormData(arg) when arg !== undefined, 3-arg Blob overload
//    validation, File identity & lastModified preservation, USVString lone
//    surrogate normalization, live in-place iteration, 128-bit CSPRNG multipart
//    boundaries, and raw LF preservation without textarea CRLF mutation.
// 4. Console Standard %s, %d, %i, %f, %o, %O, %% format specifiers, Symbol
//    handling, cycle-safe object serialization, and Web IDL namespace descriptor.
// 5. Outbound fetch() redirect security & WHATWG Fetch §4.5 compliance:
//    cross-origin 302 sensitive-header stripping, 302 POST->GET body-header
//    stripping (incl. Content-Length), 302 without Location delivered as-is,
//    duplicate/non-HTTP(S) Location rejection, and 302-to-unauthorized-loopback
//    fail-closed egress denial (zero upstream connections opened).

import assert from 'node:assert/strict';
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
  if (!out.host || !out.worker) throw new Error('--host and --worker are required');
  return out;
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
        ...extraArgs,
      ],
      { stdio: ['ignore', 'pipe', 'pipe'] },
    );
    let stderr = '';
    const timer = setTimeout(() => {
      child.kill('SIGKILL');
      reject(new Error(`host timeout: ${stderr}`));
    }, 15000);
    let out = '';
    child.stdout.on('data', (d) => {
      out += d.toString('utf8');
      for (const line of out.split('\n')) {
        try {
          const obj = JSON.parse(line.trim());
          if (obj.port) {
            clearTimeout(timer);
            resolve({ child, port: obj.port, getStderr: () => stderr });
          }
        } catch {}
      }
    });
    child.stderr.on('data', (d) => {
      stderr += d.toString('utf8');
    });
    child.on('exit', (code) => {
      clearTimeout(timer);
      reject(new Error(`host exited early (${code}): ${stderr}`));
    });
  });
}

async function stopHost(child) {
  if (child.exitCode !== null) return;
  await new Promise((resolve) => {
    const killTimer = setTimeout(() => {
      try {
        child.kill('SIGKILL');
      } catch {}
    }, 5000);
    child.once('exit', () => {
      clearTimeout(killTimer);
      resolve();
    });
    child.kill('SIGTERM');
  });
}

function listenServer(handler) {
  return new Promise((resolve, reject) => {
    const server = http.createServer(handler);
    server.listen(0, '127.0.0.1', () => {
      resolve({ server, port: server.address().port });
    });
    server.on('error', reject);
  });
}

async function main() {
  const { host: hostBin, worker: workerBin } = parseArgs(process.argv);
  const tmpRoot = fs.mkdtempSync(path.join(os.tmpdir(), 'workerlet-v060-w3-'));

  let unauthorizedHits = 0;
  const unauthorizedUpstream = await listenServer((_req, res) => {
    unauthorizedHits += 1;
    res.writeHead(200, { 'content-type': 'text/plain' });
    res.end('SECRET-LEAK');
  });

  const targetUpstream = await listenServer((req, res) => {
    const bodyChunks = [];
    req.on('data', (c) => bodyChunks.push(c));
    req.on('end', () => {
      res.writeHead(200, { 'content-type': 'application/json' });
      res.end(
        JSON.stringify({
          method: req.method,
          path: req.url,
          headers: req.headers,
          bodyLen: Buffer.concat(bodyChunks).length,
        }),
      );
    });
  });

  const originUpstream = await listenServer((req, res) => {
    if (req.url === '/to-cross-origin') {
      res.writeHead(302, {
        location: `http://127.0.0.1:${targetUpstream.port}/landed`,
      });
      res.end('redirecting');
      return;
    }
    if (req.url === '/to-unauthorized') {
      res.writeHead(302, {
        location: `http://127.0.0.1:${unauthorizedUpstream.port}/secret`,
      });
      res.end();
      return;
    }
    if (req.url === '/no-location') {
      res.writeHead(302, { 'content-type': 'text/plain' });
      res.end('stay-put');
      return;
    }
    if (req.url === '/dup-location') {
      res.writeHead(302, [
        ['Location', `http://127.0.0.1:${targetUpstream.port}/one`],
        ['Location', `http://127.0.0.1:${targetUpstream.port}/two`],
      ]);
      res.end();
      return;
    }
    if (req.url === '/ftp-location') {
      res.writeHead(302, { location: 'ftp://example.test/file' });
      res.end();
      return;
    }
    res.writeHead(404);
    res.end();
  });

  try {
    const appDir = path.join(tmpRoot, 'app');
    const bindingsDir = path.join(tmpRoot, 'bindings');
    const codecBindingDir = path.join(bindingsDir, 'byte-codec');
    fs.mkdirSync(appDir, { recursive: true });
    fs.mkdirSync(codecBindingDir, { recursive: true });

    fs.writeFileSync(
      path.join(codecBindingDir, 'manifest.json'),
      JSON.stringify({
        apiVersion: 'workerlet/binding-v2',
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
      path.join(codecBindingDir, 'index.js'),
      `
export default () => ({
  async invertRequestBytes(req) {
    const input = await req.bytes();
    const out = new Uint8Array(input.length);
    for (let i = 0; i < input.length; i++) {
      out[i] = input[i] ^ 0xff;
    }
    return new Response(out, {
      status: 201,
      headers: { 'x-binding-used': String(req.bodyUsed) },
    });
  },
});
`,
    );

    fs.writeFileSync(
      path.join(appDir, 'workerlet.json'),
      JSON.stringify({
        apiVersion: 'workerlet/app-v4',
        entry: 'app.js',
        permissions: {
          fetch: {
            allow: [`127.0.0.1:${originUpstream.port}`, `127.0.0.1:${targetUpstream.port}`],
          },
        },
        bindings: {
          'byte-codec': {
            envName: 'CODEC',
            config: {},
          },
        },
      }),
    );

    fs.writeFileSync(
      path.join(appDir, 'app.js'),
      `
function caughtName(fn) {
  try {
    fn();
    return 'none';
  } catch (err) {
    return err?.name ?? String(err);
  }
}

async function caughtAsyncName(fn) {
  try {
    await fn();
    return 'none';
  } catch (err) {
    return err?.name ?? String(err);
  }
}

export default {
  async fetch(request, env) {
    const url = new URL(request.url);

    if (url.pathname === '/body-and-binding') {
      // 1. Request/Response .bytes(), null-body repeatability, disturbance, and chunk brand checks
      const nullRes = new Response(null);
      const nullRead1 = await nullRes.bytes();
      const nullRead2 = await nullRes.bytes();

      const streamRes = new Response(
        new ReadableStream({
          start(c) {
            c.enqueue(new Uint8Array([10, 20]));
            c.enqueue(new Uint8Array([30]));
            c.close();
          },
        }),
      );
      const streamBytes = Array.from(await streamRes.bytes());
      const secondBytesErr = await caughtAsyncName(() => streamRes.bytes());

      const badChunks = ['str', new Int8Array([1]), new Uint8ClampedArray([2]), { byteLength: 4 }];
      const badChunkOutcomes = [];
      for (const bad of badChunks) {
        const s = new ReadableStream({
          start(c) {
            c.enqueue(bad);
            c.close();
          },
        });
        badChunkOutcomes.push(await caughtAsyncName(() => new Response(s).bytes()));
      }

      // WPT response-error-from-stream.any.js all 12 reader promises (start + pull x 6 methods)
      const methods = ['arrayBuffer', 'blob', 'bytes', 'formData', 'json', 'text'];
      let streamErrorsExact = true;
      for (const m of methods) {
        const startErr = new Error('start-' + m);
        const s1 = new ReadableStream({ start(c) { c.error(startErr); } });
        try {
          await new Response(s1)[m]();
          streamErrorsExact = false;
        } catch (e) {
          if (e !== startErr) streamErrorsExact = false;
        }
        const pullErr = new Error('pull-' + m);
        const s2 = new ReadableStream({ pull(c) { c.error(pullErr); } });
        try {
          await new Response(s2)[m]();
          streamErrorsExact = false;
        } catch (e) {
          if (e !== pullErr) streamErrorsExact = false;
        }
      }

      // Binding RPC v2 Request.bytes() -> Response.bytes() round-trip
      const rpcReq = new Request('https://workerlet.example/bin', {
        method: 'POST',
        body: new Uint8Array([0x00, 0x55, 0xaa, 0xff]),
      });
      const rpcRes = await env.CODEC.invertRequestBytes(rpcReq);
      const rpcOut = Array.from(await rpcRes.bytes());

      return Response.json({
        nullBytes: [nullRead1 instanceof Uint8Array, nullRead1.length, nullRead2.length, nullRes.bodyUsed],
        streamBytes,
        streamBodyUsed: streamRes.bodyUsed,
        secondBytesErr,
        badChunkOutcomes,
        streamErrorsExact,
        rpcStatus: rpcRes.status,
        rpcBindingUsed: rpcRes.headers.get('x-binding-used'),
        rpcCallerReqUsed: rpcReq.bodyUsed,
        rpcCallerResUsed: rpcRes.bodyUsed,
        rpcOut,
      });
    }

    if (url.pathname === '/blob-and-formdata') {
      // 2. Blob & File .bytes(), endings validation, [Clamp] slice, and stream-override immunity
      const file = new File([new Uint8Array([1, 2]), new Blob([new Uint8Array([3, 4])])], 'f.bin');
      const [b1, b2] = await Promise.all([file.bytes(), file.slice(1, 3).bytes()]);

      const origStream = Blob.prototype.stream;
      let tamperOutcomes;
      try {
        Blob.prototype.stream = () => {
          throw new Error('tampered');
        };
        const target = new Blob(['abcd']);
        tamperOutcomes = [
          Array.from(await target.bytes()),
          new Uint8Array(await target.arrayBuffer()).length,
          await target.text(),
        ];
      } finally {
        Blob.prototype.stream = origStream;
      }

      const halfSlices = await Promise.all(
        [0.5, 1.5, 2.5, 3.5].map((s) => new Blob(['abcd']).slice(s).text()),
      );
      const invalidEndings = [null, '', 'bogus', 'NATIVE', 0, {}].map((v) =>
        caughtName(() => new Blob([], { endings: v })),
      );
      const validEndings = ['transparent', 'native'].map((v) => new Blob(['x'], { endings: v }).size);

      // 3. FormData contracts
      const fdEmpty = new FormData();
      const ownKeysCount = Object.keys(fdEmpty).length;
      const ctorRejects = [null, 'str', { elements: [] }].map((arg) =>
        caughtName(() => new FormData(arg)),
      );
      const bad3Arg = [
        caughtName(() => fdEmpty.append('k', 'str', 'a.txt')),
        caughtName(() => fdEmpty.set('k', 123, 'a.txt')),
        caughtName(() => FormData.prototype.get.call({}, 'k')),
      ];

      const fd = new FormData();
      fd.append('sur\\uD800', 'val\\uDC00');
      const [[surK, surV]] = Array.from(fd.entries());

      const rawFile = new File(['abc'], 'orig.txt', { type: 'text/plain', lastModified: 4567 });
      fd.set('fSame', rawFile);
      const sameFileRef = fd.get('fSame') === rawFile;
      fd.set('fRenamed', rawFile, 'new.txt');
      const renamedFile = fd.get('fRenamed');
      const renamedMeta = [
        renamedFile !== rawFile,
        renamedFile instanceof File,
        renamedFile.name,
        renamedFile.lastModified,
      ];

      // Live mutation during iteration + Iterator Helpers
      const iterFd = new FormData();
      iterFd.append('a', '1');
      iterFd.append('b', '2');
      iterFd.append('c', '3');
      const visited = [];
      for (const [k, v] of iterFd) {
        visited.push(k + ':' + v);
        if (k === 'a') iterFd.delete('b');
        if (k === 'c') iterFd.append('d', '4');
      }
      const helperMapped = iterFd.entries().map(([k, v]) => k + '=' + v).toArray();

      // CSPRNG boundary & LF preservation
      const lfFd = new FormData();
      lfFd.append('note', 'line1\\nline2');
      const req1 = new Request('https://workerlet.example/u1', { method: 'POST', body: lfFd });
      const req2 = new Request('https://workerlet.example/u2', { method: 'POST', body: lfFd });
      const ct1 = req1.headers.get('content-type') || '';
      const ct2 = req2.headers.get('content-type') || '';
      const csprngPattern = /^multipart\\/form-data; boundary=----workerletformboundary[0-9a-f]{32}$/;
      const parsedLf = (await req1.formData()).get('note');

      return Response.json({
        fileBytes: [Array.from(b1), Array.from(b2)],
        tamperOutcomes,
        halfSlices,
        invalidEndings,
        validEndings,
        ownKeysCount,
        ctorRejects,
        bad3Arg,
        surCodes: [surK.codePointAt(3), surV.codePointAt(3)],
        sameFileRef,
        renamedMeta,
        visited,
        helperMapped,
        csprngValid: csprngPattern.test(ct1) && csprngPattern.test(ct2) && ct1 !== ct2,
        parsedLf,
      });
    }

    if (url.pathname === '/console-and-redirects') {
      // 4. Console format specifiers, circular references, and namespace descriptor
      const cyc = { name: 'root' };
      cyc.self = cyc;
      console.log('FMT %s %d %i %f %%', 'ok', 42.9, '19px', '3.5', 'extra');
      console.log('SYM %s %d %i %f', Symbol('tag'), Symbol('n1'), Symbol('n2'), Symbol('n3'));
      console.log('CYC %o', cyc);
      console.assert(false, 'code %d', 503);

      const tagDesc = Object.getOwnPropertyDescriptor(console, Symbol.toStringTag);
      const logDesc = Object.getOwnPropertyDescriptor(console, 'log');

      // 5. Outbound redirects
      const crossRes = await fetch('http://127.0.0.1:${originUpstream.port}/to-cross-origin', {
        method: 'POST',
        headers: {
          authorization: 'Bearer secret-token',
          cookie: 'sid=secret-cookie',
          'proxy-authorization': 'Basic secret-proxy',
          'content-type': 'text/plain',
          'x-trace': 'keep-me',
        },
        body: 'post-payload',
      });
      const crossBody = await crossRes.json();

      const noLocRes = await fetch('http://127.0.0.1:${originUpstream.port}/no-location');
      const noLocText = await noLocRes.text();

      const dupLocErr = await caughtAsyncName(() =>
        fetch('http://127.0.0.1:${originUpstream.port}/dup-location'),
      );
      const ftpLocErr = await caughtAsyncName(() =>
        fetch('http://127.0.0.1:${originUpstream.port}/ftp-location'),
      );
      const unauthErr = await caughtAsyncName(() =>
        fetch('http://127.0.0.1:${originUpstream.port}/to-unauthorized'),
      );

      return Response.json({
        consoleDesc: {
          tagValue: tagDesc?.value,
          tagWritable: tagDesc?.writable,
          tagEnumerable: tagDesc?.enumerable,
          tagConfigurable: tagDesc?.configurable,
          classString: Object.prototype.toString.call(console),
          logWritable: logDesc?.writable,
          logConfigurable: logDesc?.configurable,
        },
        redirect: {
          crossRedirected: crossRes.redirected,
          crossUrl: crossRes.url,
          landedMethod: crossBody.method,
          landedBodyLen: crossBody.bodyLen,
          hasAuth: 'authorization' in crossBody.headers,
          hasCookie: 'cookie' in crossBody.headers,
          hasProxyAuth: 'proxy-authorization' in crossBody.headers,
          hasContentType: 'content-type' in crossBody.headers,
          traceHeader: crossBody.headers['x-trace'],
          noLocStatus: noLocRes.status,
          noLocRedirected: noLocRes.redirected,
          noLocText,
          dupLocErr,
          ftpLocErr,
          unauthErr,
        },
      });
    }

    return new Response('not found', { status: 404 });
  },
};
`,
    );

    const { child, port, getStderr } = await startHost(hostBin, workerBin, appDir, [
      '--bindings-dir',
      bindingsDir,
      '--workers',
      '1',
    ]);
    try {
      const r1 = await httpGet(port, '/body-and-binding');
      assert.equal(r1.status, 200, `${r1.body}\n${getStderr()}`);
      assert.deepEqual(JSON.parse(r1.body), {
        nullBytes: [true, 0, 0, false],
        streamBytes: [10, 20, 30],
        streamBodyUsed: true,
        secondBytesErr: 'TypeError',
        badChunkOutcomes: ['TypeError', 'TypeError', 'TypeError', 'TypeError'],
        streamErrorsExact: true,
        rpcStatus: 201,
        rpcBindingUsed: 'true',
        rpcCallerReqUsed: true,
        rpcCallerResUsed: true,
        rpcOut: [0xff, 0xaa, 0x55, 0x00],
      });

      const r2 = await httpGet(port, '/blob-and-formdata');
      assert.equal(r2.status, 200, `${r2.body}\n${getStderr()}`);
      assert.deepEqual(JSON.parse(r2.body), {
        fileBytes: [
          [1, 2, 3, 4],
          [2, 3],
        ],
        tamperOutcomes: [[97, 98, 99, 100], 4, 'abcd'],
        halfSlices: ['abcd', 'cd', 'cd', ''],
        invalidEndings: [
          'TypeError',
          'TypeError',
          'TypeError',
          'TypeError',
          'TypeError',
          'TypeError',
        ],
        validEndings: [1, 1],
        ownKeysCount: 0,
        ctorRejects: ['TypeError', 'TypeError', 'TypeError'],
        bad3Arg: ['TypeError', 'TypeError', 'TypeError'],
        surCodes: [65533, 65533],
        sameFileRef: true,
        renamedMeta: [true, true, 'new.txt', 4567],
        visited: ['a:1', 'c:3', 'd:4'],
        helperMapped: ['a=1', 'c=3', 'd=4'],
        csprngValid: true,
        parsedLf: 'line1\nline2',
      });

      const r3 = await httpGet(port, '/console-and-redirects');
      assert.equal(r3.status, 200, `${r3.body}\n${getStderr()}`);
      assert.deepEqual(JSON.parse(r3.body), {
        consoleDesc: {
          tagValue: 'console',
          tagWritable: false,
          tagEnumerable: false,
          tagConfigurable: true,
          classString: '[object console]',
          logWritable: true,
          logConfigurable: true,
        },
        redirect: {
          crossRedirected: true,
          crossUrl: `http://127.0.0.1:${targetUpstream.port}/landed`,
          landedMethod: 'GET',
          landedBodyLen: 0,
          hasAuth: false,
          hasCookie: false,
          hasProxyAuth: false,
          hasContentType: false,
          traceHeader: 'keep-me',
          noLocStatus: 302,
          noLocRedirected: false,
          noLocText: 'stay-put',
          dupLocErr: 'TypeError',
          ftpLocErr: 'TypeError',
          unauthErr: 'TypeError',
        },
      });
      assert.equal(
        unauthorizedHits,
        0,
        'Unauthorized redirect target must never receive a socket connection',
      );
    } finally {
      await stopHost(child);
    }

    const stderr = getStderr();
    assert(stderr.includes('FMT ok 42 19 3.5 % extra'), `Missing FMT console line in: ${stderr}`);
    assert(
      stderr.includes('SYM Symbol(tag) NaN NaN NaN'),
      `Missing SYM console line in: ${stderr}`,
    );
    assert(stderr.includes('[Circular]'), `Missing [Circular] console output in: ${stderr}`);
    assert(
      stderr.includes('Assertion failed: code 503'),
      `Missing formatted console.assert line in: ${stderr}`,
    );
    assert(!stderr.includes('TOKEN LEAK'), `Unexpected TOKEN LEAK: ${stderr}`);
    assert(!stderr.includes('POISON'), `Unexpected POISON: ${stderr}`);
    console.log('v060_stage_w3_contracts: ALL PASSED');
  } finally {
    originUpstream.server.close();
    targetUpstream.server.close();
    unauthorizedUpstream.server.close();
    fs.rmSync(tmpRoot, { recursive: true, force: true });
  }
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
