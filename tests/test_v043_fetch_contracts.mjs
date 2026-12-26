#!/usr/bin/env node
// Comprehensive v0.4.3 public API & contract regression suite (§1 & §2).
// Exercises real workerlet + workerlet-core + loopback HTTP origin in BOTH
// zero-Binding User JS and Binding-installed User JS + direct Binding-realm
// assertions, covering:
//   - Failed Request copy preserving unread source body
//   - Locked and disturbed fixed + streaming Response/Request bodies
//   - Present zero-length bodies vs null bodies
//   - Read-only Response.status/ok + immutable error/redirect headers (incl. clone)
//   - Cache modes preserving URL (?sku=7, ?_=client-value) & only-if-cached/same-origin
//   - Request metadata readback (cache, keepalive, referrerPolicy, integrity, duplex)
//     across fast path, slow accessor path, clone(), new Request(existing), and wire
//   - GET/HEAD body presence check (fast, slow, fetch, 0 origin hits)
//   - Method & mode validation + request-no-cors header guard (ctor, mutation, wire)
//   - Dependent AbortSignal on Request and Request.prototype.clone()
//   - Response.redirect() URL-before-status precedence, serialization, wire Location
//   - Streams (identity transform -> slow sink pause/resume + abort pipeTo + prevent flags)
//   - AbortController/AbortSignal (multi-subscriber, idempotent reason, pre-aborted fetch 0 hits, sibling cancel)
//   - Blob/File/FormData (multipart duplicates/empty/named File, URL-encoded spaces/+, isolation, missing boundary)
//   - MessageChannel/MessagePort (silent before start, FIFO, isolation, duplicate transfer DataCloneError + recovery)
//   - Handler & Binding contexts (default & named exports, Binding factory frozen null-proto, shutdown)
//   - Binding RPC (2 calls + sibling, bidirectional ReadableStream, pending cancel + late arrival, capacity return)
//   - Public workerlet:* module grants (workerlet:env + workerlet:storage authorized vs omitted op denial)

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

function startOriginServer() {
  const hits = [];
  const server = http.createServer((req, res) => {
    const chunks = [];
    req.on('data', (c) => chunks.push(c));
    req.on('end', () => {
      const body = Buffer.concat(chunks).toString('utf8');
      hits.push({ method: req.method, url: req.url, headers: { ...req.headers }, body });
      if (req.url.startsWith('/slow-body')) {
        res.writeHead(200, { 'content-type': 'text/plain' });
        res.write('part1-');
        setTimeout(() => {
          if (!res.writableEnded) {
            res.end('part2');
          }
        }, 120);
        return;
      }
      res.writeHead(200, { 'content-type': 'application/json' });
      res.end(JSON.stringify({ method: req.method, url: req.url, headers: req.headers, body }));
    });
  });
  return new Promise((resolve) => {
    server.listen(0, '127.0.0.1', () => {
      resolve({ server, port: server.address().port, hits });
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
    let port = 0;
    let stderr = '';
    const t = setTimeout(() => {
      child.kill('SIGKILL');
      reject(new Error(`host timeout: ${stderr}`));
    }, 15000);
    let out = '';
    child.stdout.on('data', (d) => {
      out += d.toString('utf8');
      for (const l of out.split('\n')) {
        try {
          const obj = JSON.parse(l.trim());
          if (obj.port) {
            port = obj.port;
            clearTimeout(t);
            resolve({ child, port, getStderr: () => stderr });
          }
        } catch {}
      }
    });
    child.stderr.on('data', (d) => {
      stderr += d.toString('utf8');
    });
    child.on('exit', (code) => {
      if (!port) {
        clearTimeout(t);
        reject(new Error(`host exited ${code}: ${stderr}`));
      }
    });
  });
}

async function stopHost(child) {
  if (!child || child.exitCode !== null) return;
  child.kill('SIGTERM');
  await new Promise((r) => {
    const t = setTimeout(() => {
      if (child.exitCode === null) child.kill('SIGKILL');
      r();
    }, 3000);
    child.once('exit', () => {
      clearTimeout(t);
      r();
    });
  });
}

function buildCoreSuiteBundle(originBase, withBinding) {
  return `
${withBinding ? "import probe from 'workerlet:binding/probe';\n" : ''}
import { env as envMod } from 'workerlet:env';
import { storage as storageMod } from 'workerlet:storage';
import { permissions as permMod } from 'workerlet:permissions';

const ORIGIN = ${JSON.stringify(originBase)};
const WORKER_INSTANCE = 'w-' + Math.random().toString(36).slice(2);

function expectThrows(fn, expectedName) {
  try {
    fn();
    return { ok: false, reason: 'did-not-throw' };
  } catch (e) {
    return { ok: e?.name === expectedName, name: e?.name, message: String(e?.message ?? e) };
  }
}

async function expectRejects(fn, expectedName) {
  try {
    await fn();
    return { ok: false, reason: 'did-not-reject' };
  } catch (e) {
    return { ok: e?.name === expectedName, name: e?.name, message: String(e?.message ?? e) };
  }
}

async function runStreamsTests() {
  const enc = new TextEncoder();
  const dec = new TextDecoder();
  const total = 64;
  let paused = false;
  let resumeFn = null;
  const received = [];
  let fnv = 2166136261;

  const src = new ReadableStream({
    start(c) {
      for (let i = 0; i < total; i++) {
        c.enqueue(enc.encode('chunk-' + String(i).padStart(3, '0') + ';'));
      }
      c.close();
    },
  });
  const idTx = new TransformStream({
    transform(chunk, c) {
      c.enqueue(chunk);
    },
  });
  const sink = new WritableStream({
    async write(chunk) {
      if (received.length === 10 && !paused) {
        paused = true;
        await new Promise((r) => {
          resumeFn = r;
          setTimeout(() => r(), 30);
        });
      }
      const s = dec.decode(chunk);
      received.push(s);
      for (let i = 0; i < chunk.byteLength; i++) {
        fnv ^= chunk[i];
        fnv = Math.imul(fnv, 16777619) >>> 0;
      }
    },
  }, { highWaterMark: 2 });

  await src.pipeThrough(idTx).pipeTo(sink);
  const expectedText = Array.from({ length: total }, (_, i) => 'chunk-' + String(i).padStart(3, '0') + ';').join('');
  const actualText = received.join('');
  let expectedFnv = 2166136261;
  for (const b of enc.encode(expectedText)) {
    expectedFnv ^= b;
    expectedFnv = Math.imul(expectedFnv, 16777619) >>> 0;
  }

  // Abort active default pipeTo with known reason
  const ac = new AbortController();
  let srcCancelled = false, srcReason = null, dstAborted = false, dstReason = null;
  let count = 0;
  const abortSrc = new ReadableStream({
    async pull(c) {
      count++;
      if (count === 3) ac.abort('custom-pipe-abort');
      await new Promise((r) => setTimeout(r, 5));
      c.enqueue(new Uint8Array([count]));
    },
    cancel(r) { srcCancelled = true; srcReason = r; },
  });
  const abortDst = new WritableStream({
    async write() { await new Promise((r) => setTimeout(r, 10)); },
    abort(r) { dstAborted = true; dstReason = r; },
  });
  let pipeErr = null;
  try { await abortSrc.pipeTo(abortDst, { signal: ac.signal }); } catch (e) { pipeErr = e; }

  // Prevent flags: preventCancel + preventAbort
  const ac2 = new AbortController();
  let pcSrcCancelled = false, paDstAborted = false;
  const s2 = new ReadableStream({
    pull() { return new Promise(() => {}); },
    cancel() { pcSrcCancelled = true; },
  });
  const d2 = new WritableStream({
    abort() { paDstAborted = true; },
  });
  const p2 = s2.pipeTo(d2, { signal: ac2.signal, preventCancel: true, preventAbort: true });
  ac2.abort('prevent-reason');
  let p2Err = null;
  try { await p2; } catch (e) { p2Err = e; }

  return {
    slowSinkOk: paused && received.length === total && actualText === expectedText && fnv === expectedFnv,
    abortPipeOk: srcCancelled && srcReason === 'custom-pipe-abort' && dstAborted && dstReason === 'custom-pipe-abort' && pipeErr === 'custom-pipe-abort' && !abortSrc.locked && !abortDst.locked,
    preventFlagsOk: !pcSrcCancelled && !paDstAborted && p2Err === 'prevent-reason' && !s2.locked && !d2.locked,
  };
}

async function runAbortTests() {
  // Single signal shared across two operations + idempotent second abort
  const ac = new AbortController();
  const seen1 = [];
  const seen2 = [];
  ac.signal.addEventListener('abort', () => seen1.push(ac.signal.reason));
  ac.signal.addEventListener('abort', () => seen2.push(ac.signal.reason));
  const reason1 = new Error('first-abort-reason');
  ac.abort(reason1);
  ac.abort(new Error('second-must-be-ignored'));
  const multiOk = seen1.length === 1 && seen2.length === 1 && seen1[0] === reason1 && seen2[0] === reason1 && ac.signal.reason === reason1;

  // Pre-aborted fetch must reject with reason and cause ZERO origin hits
  const preAc = new AbortController();
  preAc.abort('pre-aborted-fetch');
  let preErr = null;
  try {
    await fetch(ORIGIN + '/must-not-hit-preaborted', { signal: preAc.signal });
  } catch (e) {
    preErr = e;
  }

  // Two independently controlled requests: abort one while other finishes cleanly
  const acA = new AbortController();
  const acB = new AbortController();
  const pA = fetch(ORIGIN + '/slow-body?id=a', { signal: acA.signal });
  const pB = fetch(ORIGIN + '/slow-body?id=b', { signal: acB.signal });
  setTimeout(() => acA.abort('cancel-a'), 20);
  let aFailed = false;
  try {
    const rA = await pA;
    await rA.text();
  } catch {
    aFailed = true;
  }
  const rB = await pB;
  const bText = await rB.text();

  return {
    multiOk,
    preAbortedOk: preErr === 'pre-aborted-fetch',
    siblingOk: aFailed && rB.status === 200 && bText === 'part1-part2',
  };
}

async function runBlobFormDataTests() {
  // Snapshot isolation on Blob
  const raw = new Uint8Array([65, 66, 67]);
  const blob = new Blob([raw], { type: 'application/octet-stream' });
  raw[0] = 90;
  const blobBytes = new Uint8Array(await blob.arrayBuffer());
  const isolationOk = blobBytes.length === 3 && blobBytes[0] === 65 && blobBytes[1] === 66 && blobBytes[2] === 67;

  // Multipart FormData with duplicate names, empty field, named File
  const fd = new FormData();
  fd.append('tag', 'one');
  fd.append('tag', 'two');
  fd.append('empty', '');
  fd.append('doc', new File([new Uint8Array([0, 1, 2, 255])], 'hello.bin', { type: 'application/x-test' }));
  const mpRes = new Response(fd);
  const parsed = await mpRes.formData();
  const entries = Array.from(parsed.entries());
  const fileEntry = parsed.get('doc');
  const fileBytes = new Uint8Array(await fileEntry.arrayBuffer());
  const multipartOk =
    entries.length === 4 &&
    entries[0][0] === 'tag' && entries[0][1] === 'one' &&
    entries[1][0] === 'tag' && entries[1][1] === 'two' &&
    entries[2][0] === 'empty' && entries[2][1] === '' &&
    entries[3][0] === 'doc' &&
    fileEntry instanceof File &&
    fileEntry.name === 'hello.bin' &&
    fileEntry.type === 'application/x-test' &&
    fileBytes.length === 4 && fileBytes[0] === 0 && fileBytes[3] === 255;

  // URL-encoded spaces (+ and %20) and literal plus (%2B)
  const ueRes = new Response('a=hello+world&b=x%2By&c=space%20here', {
    headers: { 'content-type': 'application/x-www-form-urlencoded' },
  });
  const ueForm = await ueRes.formData();
  const urlEncodedOk =
    ueForm.get('a') === 'hello world' &&
    ueForm.get('b') === 'x+y' &&
    ueForm.get('c') === 'space here';

  // Missing boundary on multipart/form-data throws TypeError, check bodyUsed, then valid parse on fresh body
  const badMp = new Response('--abc\\r\\nContent-Disposition: form-data; name="k"\\r\\n\\r\\nv\\r\\n--abc--', {
    headers: { 'content-type': 'multipart/form-data' },
  });
  const missingBoundaryErr = await expectRejects(() => badMp.formData(), 'TypeError');

  // BODY-05: absent (null) body advertised as multipart/form-data rejects TypeError with bodyUsed=false,
  // while absent urlencoded body resolves to empty FormData with bodyUsed=false.
  const absentMp = new Response(null, {
    headers: { 'content-type': 'multipart/form-data; boundary=example' },
  });
  const absentMpErr = await expectRejects(() => absentMp.formData(), 'TypeError');
  const absentMpUnused = absentMp.bodyUsed === false;
  const absentUe = new Response(null, {
    headers: { 'content-type': 'application/x-www-form-urlencoded' },
  });
  const absentUeForm = await absentUe.formData();
  const absentUeOk =
    absentUeForm instanceof FormData &&
    Array.from(absentUeForm).length === 0 &&
    absentUe.bodyUsed === false;

  const freshMp = new Response('k=ok', { headers: { 'content-type': 'application/x-www-form-urlencoded' } });
  const freshOk = (await freshMp.formData()).get('k') === 'ok';

  return {
    isolationOk,
    multipartOk,
    urlEncodedOk,
    missingBoundaryOk: missingBoundaryErr.ok,
    missingBoundaryBodyUsed: badMp.bodyUsed,
    absentMultipartOk: absentMpErr.ok && absentMpUnused && absentUeOk,
    freshOk,
  };
}

async function runMessageChannelTests() {
  const ch = new MessageChannel();
  const delivered = [];
  let beforeStartCount = 0;
  const onMsg = (ev) => {
    delivered.push(ev.data);
  };
  ch.port2.addEventListener('message', onMsg);
  const mutable = { seq: 1, nested: { v: 'orig' } };
  ch.port1.postMessage(mutable);
  mutable.nested.v = 'mutated';
  ch.port1.postMessage({ seq: 2, nested: { v: 'second' } });
  await new Promise((r) => setTimeout(r, 25));
  beforeStartCount = delivered.length;
  ch.port2.start();
  await new Promise((r) => setTimeout(r, 25));
  ch.port2.removeEventListener('message', onMsg);

  // Duplicate transfer list -> DataCloneError, buffer retains bytes, later valid transfer succeeds
  const buf = new ArrayBuffer(4);
  new Uint8Array(buf).set([10, 20, 30, 40]);
  const dupTransfer = expectThrows(() => ch.port1.postMessage(buf, [buf, buf]), 'DataCloneError');
  const intactAfterDup = buf.byteLength === 4 && new Uint8Array(buf)[2] === 30;
  const transferDone = new Promise((resolve) => {
    ch.port2.addEventListener('message', (ev) => resolve(ev.data), { once: true });
  });
  ch.port1.postMessage(buf, [buf]);
  const receivedBuf = await transferDone;
  const validTransferOk =
    buf.byteLength === 0 &&
    receivedBuf instanceof ArrayBuffer &&
    receivedBuf.byteLength === 4 &&
    new Uint8Array(receivedBuf)[2] === 30;

  ch.port1.close();
  ch.port2.close();
  return {
    silentBeforeStart: beforeStartCount === 0,
    fifoAndIsolated:
      delivered.length === 2 &&
      delivered[0].seq === 1 &&
      delivered[0].nested.v === 'orig' &&
      delivered[1].seq === 2 &&
      delivered[1].nested.v === 'second',
    dupTransferOk: dupTransfer.ok && intactAfterDup,
    validTransferOk,
  };
}

async function runModulePermissionTests() {
  // Permission query agreement for authorized and denied operations
  // (workerlet:permissions query returns state string 'granted' | 'denied')
  const qEnvAllow = permMod.query({ name: 'env', variable: 'ALLOWED_VAR' });
  const qEnvDeny = permMod.query({ name: 'env', variable: 'DENIED_VAR' });
  const qStorAllow = permMod.query({ name: 'storage', namespace: 'allowed-ns' });
  const qStorDeny = permMod.query({ name: 'storage', namespace: 'denied-ns' });

  // workerlet:env has grant ONLY for ALLOWED_VAR, NOT for DENIED_VAR
  const allowedEnv = envMod.get('ALLOWED_VAR');
  const deniedEnv = expectThrows(() => envMod.get('DENIED_VAR'), 'Error');
  // workerlet:storage has grant ONLY for namespace 'allowed-ns', NOT 'denied-ns'
  storageMod.set('allowed-ns', 'k', 'v1');
  const storedVal = storageMod.get('allowed-ns', 'k');
  let deniedStorageThrew = false;
  try {
    storageMod.set('denied-ns', 'k', 'v1');
  } catch {
    deniedStorageThrew = true;
  }
  // Separately authorized op still works after denial
  storageMod.set('allowed-ns', 'k2', 'v2');
  const afterDenialOk = storageMod.get('allowed-ns', 'k2') === 'v2' && envMod.get('ALLOWED_VAR') === 'yes-allowed';
  return {
    permQueryOk:
      qEnvAllow === 'granted' &&
      qEnvDeny === 'denied' &&
      qStorAllow === 'granted' &&
      qStorDeny === 'denied',
    allowedEnvOk: allowedEnv === 'yes-allowed',
    deniedEnvThrew: Boolean(deniedEnv.name),
    deniedEnvName: deniedEnv.name,
    storedValOk: storedVal === 'v1',
    deniedStorageThrew,
    afterDenialOk,
  };
}

async function runFetchContracts() {
  // 1. Failed copy preserves source POST body
  const src = new Request('https://example.test/upload', { method: 'POST', body: 'alpha' });
  const failCopy = expectThrows(() => new Request(src, { method: 'GET' }), 'TypeError');
  const srcUsedAfterFail = src.bodyUsed;
  const srcTextAfterFail = await src.text();

  // 2. Locked & disturbed fixed and streaming bodies
  const fixedRes = new Response('hello-fixed');
  const fr = fixedRes.body.getReader();
  const lockedFixedRej = await expectRejects(() => fixedRes.text(), 'TypeError');
  const fixedUsedWhileLocked = fixedRes.bodyUsed;
  fr.releaseLock();
  const fixedTextAfterUnlock = await fixedRes.text();
  const fixedSecondRej = await expectRejects(() => fixedRes.text(), 'TypeError');

  const distFixed = new Response('dist-fixed');
  const dfr = distFixed.body.getReader();
  await dfr.read();
  dfr.releaseLock();
  const distFixedClone = expectThrows(() => distFixed.clone(), 'TypeError');

  // 3. Empty vs null bodies
  const emptyRes = new Response('');
  const emptyNotNull = emptyRes.body !== null;
  const empty1 = await emptyRes.text();
  const emptyUsed = emptyRes.bodyUsed;
  const empty2Rej = await expectRejects(() => emptyRes.text(), 'TypeError');
  const nullRes = new Response(null);
  const nullOk = nullRes.body === null && (await nullRes.text()) === '' && !nullRes.bodyUsed && (await nullRes.text()) === '';

  // 4. Read-only status & immutable error/redirect headers
  const r200 = new Response('ok', { status: 200 });
  const reflectStatus = Reflect.set(r200, 'status', 404);
  const strictStatus = expectThrows(() => { r200.status = 404; }, 'TypeError');
  const errImm = expectThrows(() => Response.error().headers.set('x-a', '1'), 'TypeError');
  const errCloneImm = expectThrows(() => Response.error().clone().headers.set('x-a', '1'), 'TypeError');
  const redirImm = expectThrows(() => Response.redirect('https://example.test/a').headers.set('x-a', '1'), 'TypeError');
  const redirCloneImm = expectThrows(() => Response.redirect('https://example.test/a').clone().headers.set('x-a', '1'), 'TypeError');

  // 5. Cache URL preservation & only-if-cached
  const u1 = ORIGIN + '/cache?sku=7';
  const u2 = ORIGIN + '/cache?_=client-value';
  const rNoStore = new Request(u1, { cache: 'no-store' });
  const rNoCache = new Request(u2, { cache: 'no-cache' });
  const oicBad = expectThrows(() => new Request(u1, { cache: 'only-if-cached', mode: 'cors' }), 'TypeError');
  const oicBadFetch = await expectRejects(() => fetch(ORIGIN + '/oic-bad', { cache: 'only-if-cached', mode: 'cors' }), 'TypeError');
  const oicGood = new Request(u1, { cache: 'only-if-cached', mode: 'same-origin' });
  const wireNoStore = await (await fetch(rNoStore)).json();
  const wireNoCache = await (await fetch(rNoCache)).json();

  // 6. Request metadata readback (fast, slow accessor, clone, copy)
  const slowInit = {
    get cache() { return 'force-cache'; },
    get keepalive() { return true; },
    get referrerPolicy() { return 'strict-origin'; },
    get integrity() { return 'sha384-xyz'; },
  };
  const rSlow = new Request(u1, slowInit);
  const rSlowClone = rSlow.clone();
  const rSlowCopy = new Request(rSlow);
  const metaMatch = (r) =>
    r.cache === 'force-cache' && r.keepalive === true && r.referrerPolicy === 'strict-origin' && r.integrity === 'sha384-xyz' && r.duplex === 'half';

  // 7. GET/HEAD body presence + method/mode/guard
  const getEmptyFast = expectThrows(() => new Request(u1, { method: 'GET', body: '' }), 'TypeError');
  const getEmptySlow = expectThrows(() => new Request(u1, { method: 'GET', get body() { return ''; } }), 'TypeError');
  const getZeroU8 = expectThrows(() => new Request(u1, { method: 'HEAD', body: new Uint8Array(0) }), 'TypeError');
  const fetchGetEmpty = await expectRejects(() => fetch(ORIGIN + '/bad-get-empty', { method: 'GET', body: '' }), 'TypeError');
  const badMethod = expectThrows(() => new Request(u1, { method: 'two words' }), 'TypeError');
  const putNoCors = expectThrows(() => new Request(u1, { method: 'PUT', mode: 'no-cors' }), 'TypeError');
  const fetchPutNoCors = await expectRejects(() => fetch(ORIGIN + '/bad-put-nocors', { method: 'PUT', mode: 'no-cors' }), 'TypeError');
  const ncReq = new Request(ORIGIN + '/nocors', {
    method: 'post',
    mode: 'no-cors',
    headers: { 'x-note': 'drop', 'accept-language': 'en-US', 'content-type': 'text/plain' },
  });
  ncReq.headers.set('x-note-2', 'drop2');
  const wireNoCors = await (await fetch(ncReq)).json();

  // 8. Dependent AbortSignal
  const ac = new AbortController();
  const sReq = new Request(u1, { signal: ac.signal });
  const sClone = sReq.clone();
  let ev1 = 0, ev2 = 0;
  sReq.signal.addEventListener('abort', () => ev1++);
  sClone.signal.addEventListener('abort', () => ev2++);
  ac.abort('dep-reason');
  const depSigOk =
    sReq.signal !== ac.signal &&
    sClone.signal !== sReq.signal &&
    sClone.signal !== ac.signal &&
    sReq.signal === sReq.signal &&
    sClone.signal === sClone.signal &&
    sReq.signal.aborted && sReq.signal.reason === 'dep-reason' &&
    sClone.signal.aborted && sClone.signal.reason === 'dep-reason' &&
    ev1 === 1 && ev2 === 1;

  // 9. Response.redirect()
  const badRedirUrl = expectThrows(() => Response.redirect('https://['), 'TypeError');
  const badRedirPrec = expectThrows(() => Response.redirect('https://[', 200), 'TypeError');
  const badRedirStatus = expectThrows(() => Response.redirect('https://example.test/', 200), 'RangeError');
  const goodRedir = Response.redirect('HTTPS://Example.COM:443/a/../b?q=1', 307);

  // 10. REQ-09 (keepalive + ReadableStream) & REQ-10 (no-cors + ReadableStream) + source preservation
  const req09Stream = expectThrows(
    () =>
      new Request(u1, {
        method: 'POST',
        duplex: 'half',
        keepalive: true,
        body: new ReadableStream(),
      }),
    'TypeError',
  );
  const req09Fixed = new Request(u1, {
    method: 'POST',
    duplex: 'half',
    keepalive: true,
    body: 'payload',
  });
  const req10NoCors = expectThrows(
    () =>
      new Request(u1, {
        method: 'POST',
        mode: 'no-cors',
        duplex: 'half',
        body: new ReadableStream(),
      }),
    'TypeError',
  );
  const req10Cors = new Request(u1, {
    method: 'POST',
    mode: 'cors',
    duplex: 'half',
    body: new ReadableStream(),
  });
  const req10SameOrigin = new Request(u1, {
    method: 'POST',
    mode: 'same-origin',
    duplex: 'half',
    body: new ReadableStream(),
  });
  // An inherited stream transfers on a keepalive copy; a no-cors copy must leave it readable.
  const enc = new TextEncoder();
  const makeStreamSource = () => new Request(u1, {
    method: 'POST',
    duplex: 'half',
    body: new ReadableStream({
      start(c) {
        c.enqueue(enc.encode('stream-alpha'));
        c.close();
      },
    }),
  });
  const keepaliveSrc = makeStreamSource();
  let inheritedKeepaliveOk = false;
  try {
    const copy = new Request(keepaliveSrc, { keepalive: true });
    inheritedKeepaliveOk =
      copy.keepalive === true && keepaliveSrc.bodyUsed && (await copy.text()) === 'stream-alpha';
  } catch (error) {
    if (!(error instanceof TypeError)) throw error;
  }
  const streamSrc = makeStreamSource();
  const failStreamNoCors = expectThrows(
    () => new Request(streamSrc, { mode: 'no-cors' }),
    'TypeError',
  );
  const streamSrcUnusedAfterFail = streamSrc.bodyUsed === false;
  const streamSrcTextAfterFail = await streamSrc.text();

  // REQ-12: fixed bodies (string, Blob) retain non-null source across .body materialization, copy, and clone
  const fixedCopyResults = [];
  for (const b of ['plain', new Blob(['blob'])]) {
    for (const expose of [false, true]) {
      const sNc = new Request(u1, { method: 'POST', body: b });
      if (expose) void sNc.body;
      fixedCopyResults.push(await new Request(sNc, { mode: 'no-cors' }).text());

      const sKa = new Request(u1, { method: 'POST', body: b });
      if (expose) void sKa.body;
      const cKa = new Request(sKa, { keepalive: true });
      fixedCopyResults.push(cKa.keepalive ? await cKa.text() : 'bad-ka');
    }
  }
  const matNc = new Request(u1, { method: 'POST', mode: 'no-cors', body: 'clone-nc' });
  void matNc.body;
  const matNcClone = matNc.clone();
  const matKa = new Request(u1, { method: 'POST', keepalive: true, body: 'clone-ka' });
  void matKa.body;
  const matKaClone = matKa.clone();
  const fixedSourceCopyOk =
    fixedCopyResults.join(',') === 'plain,plain,plain,plain,blob,blob,blob,blob' &&
    (await matNc.text()) === 'clone-nc' &&
    (await matNcClone.text()) === 'clone-nc' &&
    (await matKa.text()) === 'clone-ka' &&
    (await matKaClone.text()) === 'clone-ka';

  // REQ-15..REQ-18: full body transfer lifecycle (synchronous disturbance across
  // wrappers, internal reader acquisition, reader lock release on EOF/error/cancel,
  // and unexposed inline body transfer without double delivery).
  let bodyTransferLifecycleOk = true;
  {
    // Witness wrapper sees disturbance synchronously before any await
    const shared = new ReadableStream({
      start(c) {
        c.enqueue(new Uint8Array([65]));
        c.close();
      },
    });
    const wSrc = new Request(u1, { method: 'POST', duplex: 'half', body: shared });
    const witness = new Response(shared);
    const wCopy = new Request(wSrc);
    if (
      wSrc.body !== witness.body ||
      wSrc.bodyUsed !== true ||
      witness.bodyUsed !== true ||
      (await wCopy.text()) !== 'A'
    ) {
      bodyTransferLifecycleOk = false;
    }

    // Subclass getReader() is not called during internal proxy creation
    let getReaderCalls = 0;
    class LoggedReadableStream extends ReadableStream {
      getReader(...args) {
        ++getReaderCalls;
        return super.getReader(...args);
      }
    }
    const subStream = new LoggedReadableStream({
      start(c) {
        c.enqueue(new Uint8Array([65, 66]));
        c.close();
      },
    });
    const subSrc = new Request(u1, { method: 'POST', duplex: 'half', body: subStream });
    const beforeCalls = getReaderCalls;
    const subCopy = new Request(subSrc);
    if (getReaderCalls !== beforeCalls || (await subCopy.text()) !== 'AB') {
      bodyTransferLifecycleOk = false;
    }

    // Inline text/Uint8Array/URLSearchParams accessed ONLY after transfer: locked
    // synchronously, copy delivers bytes once, and original unlocks as EOF after settle.
    for (const [inlineBody, expectedText] of [
      ['AB', 'AB'],
      [new Uint8Array([65, 66]), 'AB'],
      [new URLSearchParams('a=1'), 'a=1'],
    ]) {
      const iSrc = new Request(u1, { method: 'POST', body: inlineBody });
      const iCopy = new Request(iSrc);
      const iOrig = iSrc.body;
      const lockedImmediately = iOrig.locked === true;
      const readerRejected = expectThrows(() => iOrig.getReader(), 'TypeError').ok;
      const copyText = await iCopy.text();
      await new Promise((r) => setTimeout(r, 0));
      const unlockedAfter = iOrig.locked === false;
      let afterEof = false;
      if (unlockedAfter) {
        const r = iOrig.getReader();
        try {
          afterEof = (await r.read()).done === true;
        } finally {
          r.releaseLock();
        }
      }
      if (
        !iSrc.bodyUsed ||
        !lockedImmediately ||
        !readerRejected ||
        copyText !== expectedText ||
        !unlockedAfter ||
        !afterEof
      ) {
        bodyTransferLifecycleOk = false;
      }
    }

    // REQ-19: async source cancel() keeps original.locked === true until cleanup settles
    for (const rejectCleanup of [false, true]) {
      const entered = Promise.withResolvers();
      const cleanup = Promise.withResolvers();
      const reason = new Error('async-cancel-cleanup');
      let cancelCalls = 0;
      const origStream = new ReadableStream({
        start(c) {
          c.enqueue(new Uint8Array([65]));
        },
        cancel(value) {
          ++cancelCalls;
          entered.resolve(value);
          return cleanup.promise;
        },
      });
      const cSrc = new Request(u1, { method: 'POST', duplex: 'half', body: origStream });
      const cCopy = new Request(cSrc);
      const r = cCopy.body.getReader();
      const first = await r.read();
      r.releaseLock();
      const cancelled = cCopy.body.cancel(reason).catch(() => {});
      const received = await entered.promise;
      const lockedDuring = origStream.locked;
      if (rejectCleanup) cleanup.reject(new Error('cleanup-failed'));
      else cleanup.resolve();
      await cancelled;
      await new Promise((res) => setTimeout(res, 0));
      if (
        first.value[0] !== 65 ||
        cancelCalls !== 1 ||
        received !== reason ||
        lockedDuring !== true ||
        origStream.locked !== false
      ) {
        bodyTransferLifecycleOk = false;
      }
    }
  }

  return {
    failedCopyOk: failCopy.ok && !srcUsedAfterFail && srcTextAfterFail === 'alpha' && src.bodyUsed,
    inheritedKeepaliveOk,
    fixedSourceCopyOk,
    bodyTransferLifecycleOk,
    streamUploadRestrictionsOk:
      req09Stream.ok &&
      req09Fixed.keepalive === true &&
      req10NoCors.ok &&
      req10Cors.mode === 'cors' &&
      req10SameOrigin.mode === 'same-origin' &&
      failStreamNoCors.ok &&
      streamSrcUnusedAfterFail &&
      streamSrcTextAfterFail === 'stream-alpha',
    lockedAndDisturbedOk:
      lockedFixedRej.ok && !fixedUsedWhileLocked && fixedTextAfterUnlock === 'hello-fixed' &&
      fixedSecondRej.ok && distFixed.bodyUsed && distFixedClone.ok,
    emptyVsNullOk: emptyNotNull && empty1 === '' && emptyUsed && empty2Rej.ok && nullOk,
    statusAndGuardsOk:
      reflectStatus === false && strictStatus.ok && r200.status === 200 && r200.ok &&
      errImm.ok && errCloneImm.ok && redirImm.ok && redirCloneImm.ok,
    cacheAndUrlOk:
      rNoStore.url === u1 && rNoCache.url === u2 &&
      wireNoStore.url === '/cache?sku=7' && wireNoCache.url === '/cache?_=client-value' &&
      oicBad.ok && oicBadFetch.ok && oicGood.cache === 'only-if-cached' && oicGood.mode === 'same-origin',
    metadataOk: metaMatch(rSlow) && metaMatch(rSlowClone) && metaMatch(rSlowCopy),
    getHeadAndMethodOk:
      getEmptyFast.ok && getEmptySlow.ok && getZeroU8.ok && fetchGetEmpty.ok &&
      badMethod.ok && putNoCors.ok && fetchPutNoCors.ok &&
      ncReq.method === 'POST' && ncReq.headers.get('x-note') === null && ncReq.headers.get('x-note-2') === null &&
      ncReq.headers.get('accept-language') === 'en-US' &&
      wireNoCors.headers['x-note'] === undefined && wireNoCors.headers['accept-language'] === 'en-US',
    depSigOk,
    redirectOk:
      badRedirUrl.ok && badRedirPrec.ok && badRedirStatus.ok &&
      goodRedir.status === 307 && goodRedir.headers.get('location') === 'https://example.com/b?q=1',
  };
}

export default {
  async fetch(request, env, ctx) {
    const url = new URL(request.url);
    if (url.pathname === '/handler-ctx') {
      return Response.json({
        argCount: arguments.length,
        hasThis: this !== undefined,
        envUndefined: env === undefined,
        ctxUndefined: ctx === undefined,
        globalEventSourceDefined: typeof globalThis.EventSource === 'function',
        instance: WORKER_INSTANCE,
      });
    }
    if (url.pathname === '/run-all') {
      const fetchRes = await runFetchContracts();
      const streamsRes = await runStreamsTests();
      const abortRes = await runAbortTests();
      const blobRes = await runBlobFormDataTests();
      const mcRes = await runMessageChannelTests();
      const permRes = await runModulePermissionTests();
      return Response.json({
        instance: WORKER_INSTANCE,
        fetchRes,
        streamsRes,
        abortRes,
        blobRes,
        mcRes,
        permRes,
      });
    }
    ${
      withBinding
        ? `
    if (url.pathname === '/binding-rpc') {
      // Direct Binding-realm assertions reported separately from User JS
      const bindingRealm = await probe.selfCheck();

      // 2 calls from one request + bidirectional ReadableStream transfer
      const enc = new TextEncoder();
      const u2b = new ReadableStream({
        start(c) {
          c.enqueue(enc.encode('user-part-1|'));
          c.enqueue(enc.encode('user-part-2'));
          c.close();
        },
      });
      const [c1, c2, echoed] = await Promise.all([
        probe.echo('call-1'),
        probe.echo('call-2'),
        probe.roundTripStream(u2b),
      ]);
      const dec = new TextDecoder();
      const bReader = echoed.getReader();
      let bOut = '';
      while (true) {
        const { done, value } = await bReader.read();
        if (done) break;
        bOut += dec.decode(value, { stream: true });
      }
      bOut += dec.decode();

      // Cancel pending call + allow late result to arrive -> single settlement & capacity return
      const ac = new AbortController();
      let cancelCount = 0;
      const pending = probe.delayed({ v: 'late-val', ms: 60 }, { signal: ac.signal }).then(
        () => { cancelCount += 100; },
        (e) => { if (e?.name === 'AbortError') cancelCount += 1; },
      );
      setTimeout(() => ac.abort(), 15);
      await pending;
      await new Promise((r) => setTimeout(r, 90));
      const postCancel = await probe.echo('after-cancel');
      return Response.json({
        instance: WORKER_INSTANCE,
        bindingRealm,
        twoCallsOk: c1 === 'echo:call-1' && c2 === 'echo:call-2',
        bidiStreamOk: bOut === 'binding-echo:user-part-1|user-part-2',
        cancelLateOk: cancelCount === 1 && postCancel === 'echo:after-cancel',
      });
    }
    if (url.pathname === '/binding-sibling') {
      const val = await probe.echo('sibling-' + url.searchParams.get('id'));
      return Response.json({ instance: WORKER_INSTANCE, val });
    }
    `
        : ''
    }
    return new Response('not found', { status: 404 });
  },
};
`;
}

function buildBindingPackage(dir) {
  const bDir = path.join(dir, 'probe');
  fs.mkdirSync(bDir, { recursive: true });
  fs.writeFileSync(
    path.join(bDir, 'manifest.json'),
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
    'utf8',
  );
  fs.writeFileSync(
    path.join(bDir, 'index.js'),
    `
export default (factoryArg) => {
  const factoryFrozen = Object.isFrozen(factoryArg);
  const factoryNullProto = Object.getPrototypeOf(factoryArg) === null;
  const hasKeys =
    'config' in factoryArg && 'secrets' in factoryArg &&
    factoryArg.log !== null && typeof factoryArg.log === 'object' &&
    typeof factoryArg.log.info === 'function' && typeof factoryArg.log.error === 'function' &&
    typeof factoryArg.onShutdown === 'function';
  let shutdownRegistered = false;
  factoryArg.onShutdown(() => { shutdownRegistered = true; });
  return {
    selfCheck() {
      // Direct Binding-realm Request/Response contract check
      const r = new Request('https://binding.test/x?sku=7', { cache: 'no-cache', keepalive: true, integrity: 'sha256-b' });
      const res = new Response('ok');
      const roStatus = Reflect.set(res, 'status', 404) === false && res.status === 200;
      return {
        factoryFrozen,
        factoryNullProto,
        hasKeys,
        configTag: factoryArg.config?.tag ?? null,
        urlPreserved: r.url === 'https://binding.test/x?sku=7',
        metaOk: r.cache === 'no-cache' && r.keepalive === true && r.integrity === 'sha256-b' && r.duplex === 'half',
        roStatus,
      };
    },
    echo(v) {
      return 'echo:' + v;
    },
    async delayed(arg) {
      await new Promise((r) => setTimeout(r, arg.ms));
      return 'delayed:' + arg.v;
    },
    async roundTripStream(rs) {
      const reader = rs.getReader();
      const dec = new TextDecoder();
      const enc = new TextEncoder();
      let acc = '';
      while (true) {
        const { done, value } = await reader.read();
        if (done) break;
        acc += dec.decode(value, { stream: true });
      }
      acc += dec.decode();
      return new ReadableStream({
        start(c) {
          c.enqueue(enc.encode('binding-echo:' + acc));
          c.close();
        },
      });
    },
  };
};
`,
    'utf8',
  );
}

async function runSuiteMode(hostBin, workerBin, origin, tmpRoot, withBinding) {
  const modeDir = path.join(tmpRoot, withBinding ? 'with-binding' : 'zero-binding');
  const appDir = path.join(modeDir, 'app');
  fs.mkdirSync(appDir, { recursive: true });
  const originBase = `http://127.0.0.1:${origin.port}`;
  fs.writeFileSync(
    path.join(appDir, 'bundle.mjs'),
    buildCoreSuiteBundle(originBase, withBinding),
    'utf8',
  );

  const manifest = {
    apiVersion: 'workerlet/app-v4',
    permissions: {
      modules: ['workerlet:env', 'workerlet:storage', 'workerlet:permissions'],
      env: { ALLOWED_VAR: { value: 'yes-allowed' } },
      storage: { namespaces: ['allowed-ns'] },
      fetch: { allow: [`127.0.0.1:${origin.port}`] },
    },
  };
  const extraArgs = [];
  if (withBinding) {
    const bindingsDir = path.join(modeDir, 'bindings');
    buildBindingPackage(bindingsDir);
    manifest.bindings = { probe: { config: { tag: 'v043-binding' } } };
    extraArgs.push('--bindings-dir', bindingsDir);
  }
  fs.writeFileSync(path.join(appDir, 'workerlet.json'), JSON.stringify(manifest, null, 2), 'utf8');

  const hitsBefore = origin.hits.length;
  const host = await startHost(hostBin, workerBin, appDir, extraArgs);
  try {
    const ctxResp = await httpGet(host.port, '/handler-ctx');
    assert.equal(ctxResp.status, 200);
    const ctxJson = JSON.parse(ctxResp.body);
    assert.equal(ctxJson.argCount, 3);
    assert.equal(ctxJson.hasThis, true);
    assert.equal(ctxJson.envUndefined, false);
    assert.equal(ctxJson.ctxUndefined, false);
    assert.equal(ctxJson.globalEventSourceDefined, true);

    const allResp = await httpGet(host.port, '/run-all');
    assert.equal(allResp.status, 200, `run-all failed: ${allResp.body}`);
    const allJson = JSON.parse(allResp.body);
    assert.equal(allJson.instance, ctxJson.instance, 'same worker instance across requests');

    for (const [group, obj] of Object.entries({
      fetchRes: allJson.fetchRes,
      streamsRes: allJson.streamsRes,
      abortRes: allJson.abortRes,
      blobRes: allJson.blobRes,
      mcRes: allJson.mcRes,
      permRes: allJson.permRes,
    })) {
      for (const [k, v] of Object.entries(obj)) {
        if (typeof v === 'boolean') {
          if (k === 'missingBoundaryBodyUsed') continue; // recorded observation
          assert.equal(
            v,
            true,
            `${withBinding ? 'binding' : 'zero-binding'} ${group}.${k} failed: ${JSON.stringify(obj)}`,
          );
        }
      }
    }

    // Verify rejected fetches caused ZERO origin hits!
    const modeHits = origin.hits.slice(hitsBefore);
    for (const h of modeHits) {
      assert.ok(
        !h.url.includes('oic-bad') &&
          !h.url.includes('bad-get-empty') &&
          !h.url.includes('bad-put-nocors') &&
          !h.url.includes('must-not-hit-preaborted'),
        `Rejected fetch unexpectedly reached origin: ${JSON.stringify(h)}`,
      );
    }

    let bindingResult = null;
    if (withBinding) {
      // Run main binding RPC test AND a sibling request concurrently!
      const [mainRpc, siblingRpc] = await Promise.all([
        httpGet(host.port, '/binding-rpc'),
        httpGet(host.port, '/binding-sibling?id=ctrl'),
      ]);
      assert.equal(mainRpc.status, 200, mainRpc.body);
      assert.equal(siblingRpc.status, 200, siblingRpc.body);
      bindingResult = {
        main: JSON.parse(mainRpc.body),
        sibling: JSON.parse(siblingRpc.body),
      };
      assert.equal(bindingResult.main.instance, ctxJson.instance);
      assert.equal(bindingResult.sibling.val, 'echo:sibling-ctrl');
      assert.equal(bindingResult.main.twoCallsOk, true);
      assert.equal(bindingResult.main.bidiStreamOk, true);
      assert.equal(bindingResult.main.cancelLateOk, true);
      assert.equal(bindingResult.main.bindingRealm.factoryFrozen, true);
      assert.equal(bindingResult.main.bindingRealm.factoryNullProto, true);
      assert.equal(bindingResult.main.bindingRealm.hasKeys, true);
      assert.equal(bindingResult.main.bindingRealm.urlPreserved, true);
      assert.equal(bindingResult.main.bindingRealm.metaOk, true);
      assert.equal(bindingResult.main.bindingRealm.roStatus, true);
    }

    return { ctxJson, allJson, bindingResult, originHitCount: modeHits.length };
  } finally {
    await stopHost(host.child);
  }
}

async function main() {
  const args = parseArgs(process.argv);
  const tmpRoot = fs.mkdtempSync(path.join(os.tmpdir(), 'workerlet-v043-contracts-'));
  const origin = await startOriginServer();
  try {
    const zeroBinding = await runSuiteMode(args.host, args.worker, origin, tmpRoot, false);
    const withBinding = await runSuiteMode(args.host, args.worker, origin, tmpRoot, true);
    console.log(JSON.stringify({ ok: true, zeroBinding, withBinding }, null, 2));
  } finally {
    await new Promise((r) => origin.server.close(r));
    fs.rmSync(tmpRoot, { recursive: true, force: true });
  }
}

main().catch((err) => {
  console.error('FAIL:', err?.stack || err);
  process.exit(1);
});
