#!/usr/bin/env node
// Permanent regression suite for v0.5.0 Stage 4 (HTTP/2 dual-key pool &
// wire-state SID-1 / RST_STREAM(CANCEL) accounting) against a controlled
// raw TLS + HTTP/2 frame-inspecting peer:
//   1. Switching authorized IP (127.0.0.1 <-> ::1) with identical hostname,
//      TLS cert, and policy opens a new connection while unchanged IP reuses,
//      including queued handoff during handshake.
//   2. Pre-HEADERS cancel of the pre-bound first stream emits 0 RST_STREAM
//      and 0 GOAWAY frames, and the next sibling sends HEADERS on SID 1.
//   3. Post-HEADERS cancel emits 1 RST_STREAM(CANCEL=0x8) idempotently and
//      leaves the H2 connection healthy for subsequent streams.

import assert from 'node:assert/strict';
import fs from 'node:fs';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';
import tls from 'node:tls';
import { execFileSync, spawn } from 'node:child_process';

const H2_PREFACE = Buffer.from('PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n', 'ascii');
const FRAME_DATA = 0x0;
const FRAME_HEADERS = 0x1;
const FRAME_RST_STREAM = 0x3;
const FRAME_SETTINGS = 0x4;
const FRAME_PING = 0x6;
const FRAME_GOAWAY = 0x7;
const FLAG_END_STREAM = 0x1;
const FLAG_ACK = 0x1;
const FLAG_END_HEADERS = 0x4;
const H2_ERR_CANCEL = 0x8;

function parseArgs(argv) {
  const out = { driver: '', cert: '', key: '', ca: '' };
  for (let i = 2; i + 1 < argv.length; i += 2) {
    const k = argv[i];
    const v = argv[i + 1];
    if (k === '--driver') out.driver = v;
    else if (k === '--cert') out.cert = v;
    else if (k === '--key') out.key = v;
    else if (k === '--ca') out.ca = v;
    else throw new Error(`Unknown flag: ${k}`);
  }
  if (!out.driver || !out.cert || !out.key || !out.ca) {
    throw new Error('--driver, --cert, --key, and --ca are required');
  }
  return out;
}

function buildH2Frame(type, flags, sid, payload = Buffer.alloc(0)) {
  const header = Buffer.alloc(9);
  const len = payload.length;
  header[0] = (len >>> 16) & 0xff;
  header[1] = (len >>> 8) & 0xff;
  header[2] = len & 0xff;
  header[3] = type;
  header[4] = flags;
  header.writeUInt32BE(sid & 0x7fffffff, 5);
  return payload.length ? Buffer.concat([header, payload]) : header;
}

function createH2InspectorServer({ host, port = 0, cert, key, family, delayTlsMs = 0, onHeaders }) {
  const state = {
    accepts: 0,
    frames: [],
    connections: [],
  };
  const openSockets = new Set();

  const handleTlsSocket = (sock) => {
    openSockets.add(sock);
    sock.on('close', () => openSockets.delete(sock));
    sock.on('error', () => {});

    const connId = ++state.accepts;
    const connRecord = { connId, family, alpn: sock.alpnProtocol, frames: [] };
    state.connections.push(connRecord);

    // Send server initial SETTINGS frame immediately upon TLS completion.
    sock.write(buildH2Frame(FRAME_SETTINGS, 0, 0));

    let buf = Buffer.alloc(0);
    let prefaceSeen = false;

    sock.on('data', (chunk) => {
      buf = Buffer.concat([buf, chunk]);
      if (!prefaceSeen) {
        if (buf.length < H2_PREFACE.length) return;
        assert.equal(
          buf.subarray(0, H2_PREFACE.length).equals(H2_PREFACE),
          true,
          'client must send valid HTTP/2 preface',
        );
        buf = buf.subarray(H2_PREFACE.length);
        prefaceSeen = true;
      }

      while (buf.length >= 9) {
        const len = (buf[0] << 16) | (buf[1] << 8) | buf[2];
        const type = buf[3];
        const flags = buf[4];
        const sid = buf.readUInt32BE(5) & 0x7fffffff;
        if (buf.length < 9 + len) break;
        const payload = Buffer.from(buf.subarray(9, 9 + len));
        buf = buf.subarray(9 + len);

        const rec = { connId, family, type, flags, sid, len };
        if (type === FRAME_RST_STREAM && payload.length === 4) {
          rec.errorCode = payload.readUInt32BE(0);
        }
        state.frames.push(rec);
        connRecord.frames.push(rec);

        if (type === FRAME_SETTINGS && (flags & FLAG_ACK) === 0) {
          sock.write(buildH2Frame(FRAME_SETTINGS, FLAG_ACK, 0));
        } else if (type === FRAME_PING && (flags & FLAG_ACK) === 0) {
          sock.write(buildH2Frame(FRAME_PING, FLAG_ACK, 0, payload));
        } else if (type === FRAME_HEADERS) {
          onHeaders(sock, { connId, family, sid, flags, payload });
        }
      }
    });
  };

  let server;
  if (delayTlsMs > 0) {
    const secureContext = tls.createSecureContext({ cert, key });
    server = net.createServer((rawSock) => {
      openSockets.add(rawSock);
      rawSock.on('close', () => openSockets.delete(rawSock));
      rawSock.on('error', () => {});
      rawSock.pause();
      setTimeout(() => {
        if (rawSock.destroyed) return;
        const tlsSock = new tls.TLSSocket(rawSock, {
          isServer: true,
          secureContext,
          ALPNProtocols: ['h2'],
        });
        tlsSock.on('error', () => {});
        tlsSock.once('secure', () => handleTlsSocket(tlsSock));
        rawSock.resume();
      }, delayTlsMs);
    });
  } else {
    server = tls.createServer({ cert, key, ALPNProtocols: ['h2'] }, handleTlsSocket);
  }

  return new Promise((resolve, reject) => {
    server.once('error', reject);
    server.listen({ host, port, ipv6Only: host === '::1' }, () => {
      resolve({
        server,
        port: server.address().port,
        state,
        close() {
          for (const s of openSockets) {
            try {
              s.destroy();
            } catch {}
          }
          server.close();
        },
      });
    });
  });
}

function sendImmediate200(sock, info) {
  const body = Buffer.from(
    JSON.stringify({ connId: info.connId, family: info.family, sid: info.sid }),
  );
  // HPACK static index 8 = :status: 200
  sock.write(buildH2Frame(FRAME_HEADERS, FLAG_END_HEADERS, info.sid, Buffer.from([0x88])));
  sock.write(buildH2Frame(FRAME_DATA, FLAG_END_STREAM, info.sid, body));
}

function runDriver(driverBin, caPath, scriptPath) {
  return new Promise((resolve, reject) => {
    const child = spawn(driverBin, [caPath, scriptPath], { stdio: ['ignore', 'pipe', 'pipe'] });
    let stdout = '';
    let stderr = '';
    const timer = setTimeout(() => {
      child.kill('SIGKILL');
      reject(new Error(`driver timed out\nstdout: ${stdout}\nstderr: ${stderr}`));
    }, 30000);
    child.stdout.on('data', (d) => (stdout += d.toString('utf8')));
    child.stderr.on('data', (d) => (stderr += d.toString('utf8')));
    child.on('exit', (code) => {
      clearTimeout(timer);
      if (code !== 0) {
        reject(new Error(`driver exited ${code}\nstdout: ${stdout}\nstderr: ${stderr}`));
      } else {
        resolve({ stdout, stderr });
      }
    });
  });
}

async function bindDualStackSamePort(optsV4, optsV6) {
  for (let attempt = 0; attempt < 16; attempt++) {
    const s4 = await createH2InspectorServer({ ...optsV4, host: '127.0.0.1', port: 0 });
    try {
      const s6 = await createH2InspectorServer({ ...optsV6, host: '::1', port: s4.port });
      return { s4, s6, port: s4.port };
    } catch {
      s4.close();
    }
  }
  throw new Error('Could not bind identical port on 127.0.0.1 and ::1');
}

async function main() {
  const { driver, cert: certPath, key: keyPath, ca: caPath } = parseArgs(process.argv);
  const cert = fs.readFileSync(certPath);
  const key = fs.readFileSync(keyPath);

  const probe = execFileSync(driver, [caPath, '--probe-localhost'], { encoding: 'utf8' }).trim();
  const hasDualStack = probe === 'BOTH';
  assert.equal(hasDualStack, true, 'Stage 4 test requires dual-stack loopback (127.0.0.1 + ::1)');

  const serversToClose = [];
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'workerlet-v050-s4-'));

  try {
    // Phase 1: Dual-key authorized IP isolation + reuse (sequential + queued handoff)
    let p1Port = 0;
    let p1V4 = null;
    let p1V6 = null;
    let p1HandoffPort = 0;
    let p1HandoffV4 = null;
    let p1HandoffV6 = null;

    if (hasDualStack) {
      const pair = await bindDualStackSamePort(
        { cert, key, family: 4, onHeaders: sendImmediate200 },
        { cert, key, family: 6, onHeaders: sendImmediate200 },
      );
      p1V4 = pair.s4;
      p1V6 = pair.s6;
      p1Port = pair.port;
      serversToClose.push(p1V4, p1V6);

      const handoff = await bindDualStackSamePort(
        { cert, key, family: 4, delayTlsMs: 80, onHeaders: sendImmediate200 },
        { cert, key, family: 6, delayTlsMs: 0, onHeaders: sendImmediate200 },
      );
      p1HandoffV4 = handoff.s4;
      p1HandoffV6 = handoff.s6;
      p1HandoffPort = handoff.port;
      serversToClose.push(p1HandoffV4, p1HandoffV6);
    } else {
      p1V4 = await createH2InspectorServer({
        host: '127.0.0.1',
        cert,
        key,
        family: 4,
        onHeaders: sendImmediate200,
      });
      p1Port = p1V4.port;
      serversToClose.push(p1V4);
    }

    // Phase 2: Pre-HEADERS cancel of pre-bound first stream (delayed TLS handshake)
    const p2Server = await createH2InspectorServer({
      host: '127.0.0.1',
      cert,
      key,
      family: 4,
      delayTlsMs: 120,
      onHeaders: sendImmediate200,
    });
    serversToClose.push(p2Server);

    // Phase 3: Post-HEADERS cancel emits exactly 1 RST_STREAM(CANCEL) idempotently
    let p3FirstHeld = false;
    const p3Server = await createH2InspectorServer({
      host: '127.0.0.1',
      cert,
      key,
      family: 4,
      onHeaders(sock, info) {
        if (!p3FirstHeld && info.sid === 1) {
          p3FirstHeld = true;
          sock.write(buildH2Frame(FRAME_HEADERS, FLAG_END_HEADERS, info.sid, Buffer.from([0x88])));
          sock.write(buildH2Frame(FRAME_DATA, 0, info.sid, Buffer.from('partial-')));
          return;
        }
        sendImmediate200(sock, info);
      },
    });
    serversToClose.push(p3Server);

    const scriptPath = path.join(tmpDir, 'driver.mjs');
    fs.writeFileSync(
      scriptPath,
      `
const core = globalThis.__core;

const HAS_DUAL = ${JSON.stringify(hasDualStack)};
const P1 = ${p1Port};
const P1_HANDOFF = ${p1HandoffPort};
const P2 = ${p2Server.port};
const P3 = ${p3Server.port};

const sleep = (ms) => new Promise((r) => core.setTimeout(r, ms));

const activeClients = new Set();

function bytesToAscii(chunks) {
  let s = '';
  for (const buf of chunks) {
    const u8 = buf instanceof Uint8Array ? buf : new Uint8Array(buf);
    for (let i = 0; i < u8.length; i++) s += String.fromCharCode(u8[i]);
  }
  return s;
}

function h2Get(url, { onFirstChunk = null } = {}) {
  const client = new core.HttpClient();
  activeClients.add(client);
  const chunks = [];
  let status = 0;
  let settled = false;
  let resolveFn;
  let rejectFn;
  const promise = new Promise((resolve, reject) => {
    resolveFn = resolve;
    rejectFn = reject;
  });
  client.onstatus = (s) => {
    status = s;
  };
  client.ondata = (buf) => {
    if (buf && buf.byteLength > 0) {
      chunks.push(buf);
      if (onFirstChunk && chunks.length === 1) {
        onFirstChunk(bytesToAscii(chunks), client);
      }
    }
  };
  client.oncomplete = (error, reason) => {
    activeClients.delete(client);
    if (!settled) {
      settled = true;
      if (error) {
        rejectFn(new Error(String(reason || error)));
      } else {
        resolveFn({ status, text: bytesToAscii(chunks) });
      }
    }
  };
  client.open('GET', url);
  return { promise, client };
}

async function h2GetJson(url) {
  const res = await h2Get(url).promise;
  if (res.status !== 200) throw new Error('unexpected status ' + res.status);
  return JSON.parse(res.text);
}

async function run() {
  const out = {};

  // Phase 1a: sequential reuse on identical authorized IP (127.0.0.1)
  __setAllowedFamily(4);
  const r1 = await h2GetJson('https://localhost:' + P1 + '/a');
  const r2 = await h2GetJson('https://localhost:' + P1 + '/b');
  out.p1 = { r1, r2 };

  if (HAS_DUAL) {
    // Phase 1b: switching authorized IP to ::1 with identical host/cert/policy
    __setAllowedFamily(6);
    const r3 = await h2GetJson('https://localhost:' + P1 + '/c');
    // Phase 1c: queued handoff during TLS connect
    __setAllowedFamily(4);
    const p4 = h2GetJson('https://localhost:' + P1_HANDOFF + '/h4');
    await sleep(15);
    __setAllowedFamily(6);
    const p5 = h2GetJson('https://localhost:' + P1_HANDOFF + '/h6');
    await sleep(15);
    __setAllowedFamily(4);
    const p6 = h2GetJson('https://localhost:' + P1_HANDOFF + '/h4b');
    const [r4, r5, r6] = await Promise.all([p4, p5, p6]);
    out.p1Dual = { r3, r4, r5, r6 };
  }

  // Phase 2: pre-HEADERS cancel of pre-bound first stream + sibling takes SID 1
  __setAllowedFamily(4);
  const reqA = h2Get('https://localhost:' + P2 + '/cancel-early');
  await sleep(10);
  const reqB = h2Get('https://localhost:' + P2 + '/sibling');
  await sleep(20);
  reqA.client.abort();
  let aAborted = false;
  try {
    await reqA.promise;
  } catch {
    aAborted = true;
  }
  const rB = JSON.parse((await reqB.promise).text);
  out.p2 = { aAborted, rB };

  // Phase 3: post-HEADERS cancel emits 1 RST_STREAM(CANCEL) idempotently, next stream reuses conn
  __setAllowedFamily(4);
  let firstText = '';
  const reqC = h2Get('https://localhost:' + P3 + '/hold', {
    onFirstChunk(text, client) {
      firstText = text;
      client.abort();
      client.abort();
    },
  });
  let cCancelled = false;
  try {
    await reqC.promise;
  } catch {
    cCancelled = true;
  }
  await sleep(40);
  const rD = await h2GetJson('https://localhost:' + P3 + '/after-cancel');
  out.p3 = { firstText, cCancelled, rD };

  __emitResult(JSON.stringify(out));
}

run().catch((e) => {
  __emitResult(JSON.stringify({ fatal: String(e?.stack ?? e) }));
});
`,
      'utf8',
    );

    const { stdout } = await runDriver(driver, caPath, scriptPath);
    const result = JSON.parse(stdout.trim().split('\n').pop());
    assert.equal(result.fatal, undefined, `driver fatal error: ${result.fatal}`);

    // Assert Phase 1: reuse on unchanged IP + isolation on switched IP
    assert.equal(result.p1.r1.family, 4);
    assert.equal(result.p1.r1.connId, 1);
    assert.equal(result.p1.r1.sid, 1);
    assert.equal(result.p1.r2.family, 4);
    assert.equal(result.p1.r2.connId, 1, 'unchanged authorized IP must reuse H2 connection');
    assert.equal(result.p1.r2.sid, 3, 'second stream on reused H2 connection must use SID 3');
    assert.equal(p1V4.state.accepts, 1, 'unchanged IP must open only 1 TCP/TLS connection');

    if (hasDualStack) {
      assert.equal(result.p1Dual.r3.family, 6, 'switched authorized IP must connect to ::1');
      assert.equal(result.p1Dual.r3.connId, 1);
      assert.equal(result.p1Dual.r3.sid, 1);
      assert.equal(p1V6.state.accepts, 1);

      // Queued handoff assertions:
      // r4 & r6 share 127.0.0.1 conn 1; r5 does NOT handoff onto 127.0.0.1!
      assert.equal(result.p1Dual.r4.family, 4);
      assert.equal(result.p1Dual.r6.family, 4);
      assert.equal(
        result.p1Dual.r4.connId,
        result.p1Dual.r6.connId,
        'same-IP sibling must coalesce',
      );
      assert.equal(
        p1HandoffV4.state.accepts,
        1,
        'same-IP queued sibling must reuse connecting H2 conn',
      );
      assert.equal(
        result.p1Dual.r5.family,
        6,
        'different-IP queued request must NOT handoff onto 127.0.0.1',
      );
      assert.equal(result.p1Dual.r5.sid, 1);
      assert.equal(p1HandoffV6.state.accepts, 1);
    }

    // Assert Phase 2: Pre-HEADERS cancel emits 0 RST_STREAM/GOAWAY and sibling sends HEADERS on SID 1
    assert.equal(result.p2.aAborted, true, 'pre-HEADERS cancelled request must reject');
    assert.equal(
      result.p2.rB.sid,
      1,
      'sibling after pre-HEADERS cancel must send HEADERS on SID 1',
    );
    const p2Rst = p2Server.state.frames.filter((f) => f.type === FRAME_RST_STREAM);
    const p2Goaway = p2Server.state.frames.filter((f) => f.type === FRAME_GOAWAY);
    const p2Headers = p2Server.state.frames.filter((f) => f.type === FRAME_HEADERS);
    assert.equal(p2Rst.length, 0, `expected 0 RST_STREAM frames, got ${JSON.stringify(p2Rst)}`);
    assert.equal(p2Goaway.length, 0, `expected 0 GOAWAY frames, got ${JSON.stringify(p2Goaway)}`);
    assert.equal(p2Headers.length, 1, `expected 1 HEADERS frame, got ${JSON.stringify(p2Headers)}`);
    assert.equal(p2Headers[0].sid, 1, 'first wire HEADERS frame must be SID 1');

    // Assert Phase 3: Post-HEADERS cancel emits 1 RST_STREAM(CANCEL) idempotently, next stream reuses conn
    assert.equal(result.p3.firstText, 'partial-');
    assert.equal(result.p3.cCancelled, true);
    assert.equal(
      result.p3.rD.connId,
      1,
      'connection must remain reusable after RST_STREAM(CANCEL)',
    );
    assert.equal(result.p3.rD.sid, 3, 'subsequent stream after SID 1 cancel must use SID 3');
    const p3Rst = p3Server.state.frames.filter((f) => f.type === FRAME_RST_STREAM);
    const p3Goaway = p3Server.state.frames.filter((f) => f.type === FRAME_GOAWAY);
    assert.equal(
      p3Rst.length,
      1,
      `expected exactly 1 RST_STREAM frame, got ${JSON.stringify(p3Rst)}`,
    );
    assert.equal(p3Rst[0].sid, 1, 'RST_STREAM must target SID 1');
    assert.equal(p3Rst[0].errorCode, H2_ERR_CANCEL, 'RST_STREAM error code must be CANCEL (0x8)');
    assert.equal(p3Goaway.length, 0, `expected 0 GOAWAY frames, got ${JSON.stringify(p3Goaway)}`);

    // Phase 4: Tier-1 vhost pool 32-slot cap + reuse + LRU eviction/overflow with 0 leaks.
    const capRes = await runDriver(driver, caPath, '--test-vhost-pool-cap');
    const capJson = JSON.parse(capRes.stdout.trim().split('\n').pop());
    assert.equal(capJson.vhostPoolCapOk, true, 'Tier-1 vhost pool cap/eviction test must pass');

    // Phase 5: Two distinct TJSRuntime scopes on a shared uv_loop_t hitting identical
    //          host/IP/TLS cert MUST NOT share an H2 connection (2 distinct TCP/TLS accepts).
    const p5Server = await createH2InspectorServer({
      host: '127.0.0.1',
      cert,
      key,
      family: 4,
      onHeaders(sock, info) {
        sendImmediate200(sock, info);
      },
    });
    serversToClose.push(p5Server);
    const isoRes = await new Promise((resolve, reject) => {
      const child = spawn(
        driver,
        [caPath, '--test-scope-isolation', `https://localhost:${p5Server.port}/iso`],
        { stdio: ['ignore', 'pipe', 'pipe'] },
      );
      let out = '';
      let err = '';
      const timer = setTimeout(() => {
        child.kill('SIGKILL');
        reject(new Error(`scope isolation timeout\nstdout: ${out}\nstderr: ${err}`));
      }, 30000);
      child.stdout.on('data', (d) => {
        out += d.toString('utf8');
      });
      child.stderr.on('data', (d) => {
        err += d.toString('utf8');
      });
      child.on('exit', (code) => {
        clearTimeout(timer);
        if (code !== 0)
          reject(new Error(`scope isolation exited ${code}\nstdout: ${out}\nstderr: ${err}`));
        else resolve({ stdout: out, stderr: err });
      });
    });
    const isoStdout = isoRes.stdout;
    const isoLines = isoStdout
      .trim()
      .split('\n')
      .map((l) => JSON.parse(l));
    assert.equal(isoLines.length, 2, `expected 2 scope-isolated responses, got ${isoStdout}`);
    assert.notEqual(
      isoLines[0].connId,
      isoLines[1].connId,
      'two distinct runtime policy scopes must NOT share a pooled H2 connection',
    );
    assert.equal(isoLines[0].sid, 1);
    assert.equal(isoLines[1].sid, 1);
    assert.equal(
      p5Server.state.accepts,
      2,
      'two distinct runtime scopes must open 2 separate TCP/TLS H2 connections',
    );

    console.log(
      `PASS: v0.5.0 Stage 4 H2 pool, Tier-1 cap, scope isolation & SID-1/RST_STREAM contracts verified (dualStack=${hasDualStack})`,
    );
  } finally {
    for (const s of serversToClose) {
      s.close();
    }
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
}

main().catch((err) => {
  console.error('FAIL:', err);
  process.exit(1);
});
