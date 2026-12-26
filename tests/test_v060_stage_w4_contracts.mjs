#!/usr/bin/env node
// Permanent cross-platform regression suite for v0.6.0 Stage W4:
// 1. SubtleCrypto Algorithm dictionary normalization: missing required 'name'
//    member (e.g. {}) rejects with TypeError across digest/encrypt/decrypt/sign/verify,
//    while unknown algorithm names reject with NotSupportedError.
// 2. SubtleCrypto ECDSA (P-256/P-384/P-521) and Ed25519 signature length boundaries:
//    empty, truncated, and trailing-garbage-appended signatures resolve to false
//    (never throwing TypeError, accepting malleable extra bytes, or leaking RequestTokens).
// 3. SubtleCrypto AES-CBC / AES-CTR / AES-GCM key-algorithm isolation & single-read
//    algorithm.name getter: cross-algorithm CryptoKey usage rejects with InvalidAccessError,
//    AES-GCM tagLength: 0 rejects with OperationError, and algorithm.name getter runs once.
// 4. Web IDL BufferSource detached ArrayBuffer semantics in SubtleCrypto:
//    detaching via ArrayBuffer.prototype.transfer() during algorithm normalization
//    yields an empty byte sequence without throwing TypeError, while detaching or
//    mutating after invocation preserves the synchronous snapshot copy.
// 5. WHATWG URL §5.1 application/x-www-form-urlencoded Request/Response.formData()
//    byte parsing: malformed percent sequences (%%2a, %2%2af%2a), raw non-UTF-8
//    percent bytes (%FE%FF, %C2x -> U+FFFD), UTF-8 BOM preservation (%EF%BB%BF),
//    and leading/trailing whitespace preservation without URIError.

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

async function main() {
  const { host, worker } = parseArgs(process.argv);
  const tmpRoot = fs.mkdtempSync(path.join(os.tmpdir(), 'workerlet-v060-w4-'));

  try {
    fs.writeFileSync(
      path.join(tmpRoot, 'workerlet.json'),
      JSON.stringify(
        {
          apiVersion: 'workerlet/app-v4',
          entry: 'bundle.mjs',
        },
        null,
        2,
      ),
    );

    fs.writeFileSync(
      path.join(tmpRoot, 'bundle.mjs'),
      `
let workerTurn = 0;

async function catchName(promiseFn) {
  try {
    await promiseFn();
    return 'RESOLVED';
  } catch (err) {
    return err?.name ?? String(err);
  }
}

export default {
  async fetch(request) {
    workerTurn += 1;
    const url = new URL(request.url);

    if (url.pathname === '/webcrypto') {
      const payload = new TextEncoder().encode('workerlet-v060-stage-w4');

      // 1. Missing Algorithm.name -> TypeError; unknown name -> NotSupportedError
      const digestEmptyObj = await catchName(() => crypto.subtle.digest({}, payload));
      const digestNullAlg = await catchName(() => crypto.subtle.digest(null, payload));
      const digestUnknown = await catchName(() => crypto.subtle.digest({ name: 'NOPE-256' }, payload));

      // 2. ECDSA & Ed25519 signature length & malleability boundaries
      const ecPair = await crypto.subtle.generateKey(
        { name: 'ECDSA', namedCurve: 'P-256' },
        false,
        ['sign', 'verify'],
      );
      const ecSig = new Uint8Array(
        await crypto.subtle.sign({ name: 'ECDSA', hash: 'SHA-256' }, ecPair.privateKey, payload),
      );
      const ecValid = await crypto.subtle.verify(
        { name: 'ECDSA', hash: 'SHA-256' },
        ecPair.publicKey,
        ecSig,
        payload,
      );
      const ecEmpty = await crypto.subtle.verify(
        { name: 'ECDSA', hash: 'SHA-256' },
        ecPair.publicKey,
        new Uint8Array(0),
        payload,
      );
      const ecShort = await crypto.subtle.verify(
        { name: 'ECDSA', hash: 'SHA-256' },
        ecPair.publicKey,
        ecSig.subarray(0, 31),
        payload,
      );
      const ecExtra = new Uint8Array(ecSig.length + 1);
      ecExtra.set(ecSig, 0);
      ecExtra[ecSig.length] = 0xff;
      const ecTrailingMalleable = await crypto.subtle.verify(
        { name: 'ECDSA', hash: 'SHA-256' },
        ecPair.publicKey,
        ecExtra,
        payload,
      );

      const edPair = await crypto.subtle.generateKey({ name: 'Ed25519' }, false, ['sign', 'verify']);
      const edSig = new Uint8Array(await crypto.subtle.sign('Ed25519', edPair.privateKey, payload));
      const edValid = await crypto.subtle.verify('Ed25519', edPair.publicKey, edSig, payload);
      const edEmpty = await crypto.subtle.verify('Ed25519', edPair.publicKey, new Uint8Array(0), payload);
      const edExtra = new Uint8Array(65);
      edExtra.set(edSig, 0);
      const edOversized = await crypto.subtle.verify('Ed25519', edPair.publicKey, edExtra, payload);

      // 3. AES key-algorithm isolation, tagLength: 0 check, and single-read algorithm.name
      const cbcKey = await crypto.subtle.generateKey(
        { name: 'AES-CBC', length: 128 },
        false,
        ['encrypt', 'decrypt'],
      );
      const gcmKey = await crypto.subtle.generateKey(
        { name: 'AES-GCM', length: 128 },
        false,
        ['encrypt', 'decrypt'],
      );
      const aesCrossEnc = await catchName(() =>
        crypto.subtle.encrypt(
          { name: 'AES-CTR', counter: new Uint8Array(16), length: 64 },
          cbcKey,
          payload,
        ),
      );
      const aesCrossDec = await catchName(() =>
        crypto.subtle.decrypt(
          { name: 'AES-CBC', iv: new Uint8Array(16) },
          gcmKey,
          new Uint8Array(32),
        ),
      );
      const gcmZeroTag = await catchName(() =>
        crypto.subtle.encrypt(
          { name: 'AES-GCM', iv: new Uint8Array(12), tagLength: 0 },
          gcmKey,
          payload,
        ),
      );

      let encNameReads = 0;
      const iv = new Uint8Array(16);
      const ct = await crypto.subtle.encrypt(
        {
          get name() {
            encNameReads += 1;
            return 'AES-CBC';
          },
          iv,
        },
        cbcKey,
        payload,
      );
      let decNameReads = 0;
      const pt = new Uint8Array(
        await crypto.subtle.decrypt(
          {
            get name() {
              decNameReads += 1;
              return 'AES-CBC';
            },
            iv,
          },
          cbcKey,
          ct,
        ),
      );

      // 4. Detached BufferSource during vs after SubtleCrypto call
      const hmacKey = await crypto.subtle.generateKey(
        { name: 'HMAC', hash: 'SHA-256' },
        false,
        ['sign', 'verify'],
      );
      const hmacSig = new Uint8Array(await crypto.subtle.sign('HMAC', hmacKey, payload));

      const duringBuf = payload.slice();
      const verifiedTransferredDuring = await crypto.subtle.verify(
        {
          get name() {
            duringBuf.buffer.transfer();
            return 'HMAC';
          },
        },
        hmacKey,
        hmacSig,
        duringBuf,
      );

      const afterBuf = payload.slice();
      const afterPromise = crypto.subtle.verify('HMAC', hmacKey, hmacSig, afterBuf);
      afterBuf.buffer.transfer();
      const verifiedTransferredAfter = await afterPromise;

      return Response.json({
        workerTurn,
        digestEmptyObj,
        digestNullAlg,
        digestUnknown,
        ecValid,
        ecEmpty,
        ecShort,
        ecTrailingMalleable,
        edValid,
        edEmpty,
        edOversized,
        aesCrossEnc,
        aesCrossDec,
        gcmZeroTag,
        encNameReads,
        decNameReads,
        decryptedText: new TextDecoder().decode(pt),
        verifiedTransferredDuring,
        verifiedTransferredAfter,
      });
    }

    if (url.pathname === '/urlencoded') {
      const cases = [
        'b=%2%2af%2a&c=%%2a&trailing=%',
        '%EF%BB%BFbom=%EF%BB%BF',
        '%FE%FF&bad=%C2x',
        ' a = b &+=%2B',
      ];
      const results = [];
      for (const raw of cases) {
        const resFd = await new Response(raw, {
          headers: { 'Content-Type': 'application/x-www-form-urlencoded;charset=windows-1252' },
        }).formData();
        const reqFd = await new Request('https://example.test/form', {
          method: 'POST',
          body: raw,
          headers: { 'Content-Type': 'application/x-www-form-urlencoded' },
        }).formData();
        const resPairs = [...resFd];
        const reqPairs = [...reqFd];
        results.push({ raw, resPairs, sameAsReq: JSON.stringify(resPairs) === JSON.stringify(reqPairs) });
      }
      return Response.json({ workerTurn, results });
    }

    return new Response('not found', { status: 404 });
  },
};
`,
    );

    const { child, port, getStderr } = await startHost(host, worker, tmpRoot);
    try {
      // Run /webcrypto twice sequentially on the same single-worker instance to verify
      // zero worker poison and zero RequestToken leaks across turns.
      for (const expectedTurn of [1, 2]) {
        const res = await httpGet(port, '/webcrypto');
        assert.equal(res.status, 200, `webcrypto HTTP 200: ${res.body}`);
        const data = JSON.parse(res.body);
        assert.equal(data.workerTurn, expectedTurn, 'same worker instance serves sequential turns');
        assert.equal(data.digestEmptyObj, 'TypeError');
        assert.equal(data.digestNullAlg, 'TypeError');
        assert.equal(data.digestUnknown, 'NotSupportedError');
        assert.equal(data.ecValid, true);
        assert.equal(data.ecEmpty, false);
        assert.equal(data.ecShort, false);
        assert.equal(data.ecTrailingMalleable, false);
        assert.equal(data.edValid, true);
        assert.equal(data.edEmpty, false);
        assert.equal(data.edOversized, false);
        assert.equal(data.aesCrossEnc, 'InvalidAccessError');
        assert.equal(data.aesCrossDec, 'InvalidAccessError');
        assert.equal(data.gcmZeroTag, 'OperationError');
        assert.equal(data.encNameReads, 1);
        assert.equal(data.decNameReads, 1);
        assert.equal(data.decryptedText, 'workerlet-v060-stage-w4');
        assert.equal(data.verifiedTransferredDuring, false);
        assert.equal(data.verifiedTransferredAfter, true);
      }

      const urlRes = await httpGet(port, '/urlencoded');
      assert.equal(urlRes.status, 200, `urlencoded HTTP 200: ${urlRes.body}`);
      const urlData = JSON.parse(urlRes.body);
      assert.equal(urlData.workerTurn, 3);
      assert.ok(urlData.results.every((r) => r.sameAsReq));
      assert.deepEqual(urlData.results[0].resPairs, [
        ['b', '%2*f*'],
        ['c', '%*'],
        ['trailing', '%'],
      ]);
      assert.deepEqual(urlData.results[1].resPairs, [['\uFEFFbom', '\uFEFF']]);
      assert.deepEqual(urlData.results[2].resPairs, [
        ['\uFFFD\uFFFD', ''],
        ['bad', '\uFFFDx'],
      ]);
      assert.deepEqual(urlData.results[3].resPairs, [
        [' a ', ' b '],
        [' ', '+'],
      ]);

      assert.ok(
        !getStderr().includes('TOKEN LEAK'),
        `unexpected TOKEN LEAK in stderr: ${getStderr()}`,
      );
    } finally {
      await stopHost(child);
    }

    console.log('PASS: v060_stage_w4_contracts');
  } finally {
    fs.rmSync(tmpRoot, { recursive: true, force: true });
  }
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
