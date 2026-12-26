#!/usr/bin/env node
// Real Managed Host WebSocket long-running stability & memory test (v0.4.3).
// Drives workerlet (--mode managed) + workerlet-core over real loopback TCP:
//  1. Sustained 80,000-frame bidirectional echo (alternating text/binary,
//     gated open sampling at 0/25%/50%/75%/100%-open, then clean Close 1000 + recovery)
//  2. Concurrent multi-client stability (32 simultaneous WebSockets x 500 frames)
//  3. Connection churn & abortive disconnect (150 clean Close 1000 + 50 TCP RST waves)
//  4. Slow TCP reader backpressure on server push (socket.pause() stalls producer -> resume)

import crypto from 'node:crypto';
import fs from 'node:fs';
import http from 'node:http';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';
import { spawn, execFileSync } from 'node:child_process';

function parseArgs(argv) {
  const out = {
    host: '',
    worker: '',
    frames: 80000,
    concurrent: 32,
    concurrentFrames: 500,
    churnClean: 150,
    churnRst: 50,
    pushFrames: 4000,
    mode: 'all',
    output: '',
  };
  for (let i = 2; i < argv.length; i++) {
    const k = argv[i];
    if (i + 1 >= argv.length) throw new Error(`Missing value for flag: ${k}`);
    const v = argv[++i];
    if (k === '--host') out.host = v;
    else if (k === '--worker') out.worker = v;
    else if (k === '--frames') out.frames = Number(v);
    else if (k === '--concurrent') out.concurrent = Number(v);
    else if (k === '--concurrent-frames') out.concurrentFrames = Number(v);
    else if (k === '--churn-clean') out.churnClean = Number(v);
    else if (k === '--churn-rst') out.churnRst = Number(v);
    else if (k === '--push-frames') out.pushFrames = Number(v);
    else if (k === '--mode') out.mode = v;
    else if (k === '--output') out.output = v;
    else throw new Error(`Unknown flag: ${k}`);
  }
  if (!out.host || !out.worker) {
    throw new Error('--host and --worker are required');
  }
  if (!['all', 'echo', 'concurrent', 'churn', 'backpressure'].includes(out.mode)) {
    throw new Error('Expected --mode all|echo|concurrent|churn|backpressure');
  }
  return out;
}

function sha256File(p) {
  return crypto.createHash('sha256').update(fs.readFileSync(p)).digest('hex');
}

function readLinuxSmaps(pid) {
  if (process.platform !== 'linux' || !pid) return null;
  try {
    const txt = fs.readFileSync(`/proc/${pid}/smaps_rollup`, 'utf8');
    const get = (key) => {
      const m = txt.match(new RegExp(`^${key}:\\s+(\\d+)\\s+kB`, 'm'));
      return m ? Number(m[1]) : null;
    };
    return {
      pssKiB: get('Pss'),
      privateDirtyKiB: get('Private_Dirty'),
      rssKiB: get('Rss'),
    };
  } catch {
    return null;
  }
}

function countOpenFds(pid) {
  if (process.platform !== 'linux' || !pid) return null;
  try {
    return fs.readdirSync(`/proc/${pid}/fd`).length;
  } catch {
    return null;
  }
}

function findWorkerPid(hostPid) {
  if (process.platform !== 'linux' || !hostPid) return null;
  try {
    const out = execFileSync('pgrep', ['-P', String(hostPid)], {
      encoding: 'utf8',
      stdio: ['ignore', 'pipe', 'ignore'],
    }).trim();
    const pids = out
      .split(/\s+/)
      .map(Number)
      .filter((n) => Number.isFinite(n) && n > 0);
    return pids.length > 0 ? pids[0] : null;
  } catch {
    return null;
  }
}

function makeWorkerBundle() {
  return `
const INSTANCE_ID = "wsstab-" + Math.random().toString(36).slice(2) + "-" + Date.now();
let stats = {
  opened: 0,
  closed: 0,
  errors: 0,
  active: 0,
  echoedFrames: 0,
  pushedFrames: 0,
  pushActive: false,
};

export default {
  async fetch(request) {
    const url = new URL(request.url);
    if (url.pathname.endsWith("/ping")) {
      return Response.json({ ok: true, instanceId: INSTANCE_ID, stats });
    }
    if (url.pathname.endsWith("/reset-stats")) {
      stats = {
        opened: 0,
        closed: 0,
        errors: 0,
        active: stats.active,
        echoedFrames: 0,
        pushedFrames: 0,
        pushActive: false,
      };
      return Response.json({ ok: true, instanceId: INSTANCE_ID });
    }
    if (url.pathname.endsWith("/ws-echo")) {
      if (request.headers.get("upgrade")?.toLowerCase() !== "websocket") {
        return new Response("Upgrade required", { status: 426 });
      }
      const [client, server] = Object.values(new WebSocketPair());
      server.accept();
      server.binaryType = "arraybuffer";
      stats.opened++;
      stats.active++;
      server.addEventListener("message", (event) => {
        stats.echoedFrames++;
        server.send(event.data);
      });
      server.addEventListener("close", () => {
        stats.closed++;
        stats.active--;
      });
      server.addEventListener("error", () => {
        stats.errors++;
      });
      return new Response(null, { status: 101, webSocket: client });
    }
    if (url.pathname.endsWith("/ws-push")) {
      if (request.headers.get("upgrade")?.toLowerCase() !== "websocket") {
        return new Response("Upgrade required", { status: 426 });
      }
      const total = Number(url.searchParams.get("total") || "4000");
      const size = Number(url.searchParams.get("size") || "4096");
      const [client, server] = Object.values(new WebSocketPair());
      server.accept();
      server.binaryType = "arraybuffer";
      stats.opened++;
      stats.active++;
      stats.pushActive = true;
      let closed = false;
      server.addEventListener("close", () => {
        closed = true;
        stats.pushActive = false;
        stats.closed++;
        stats.active--;
      });
      server.addEventListener("error", () => {
        closed = true;
        stats.errors++;
      });
      const pad = new Uint8Array(size);
      for (let i = 0; i < size; i++) pad[i] = (i & 0x3f) + 33;
      const sendNext = (seq) => {
        if (closed) return;
        if (seq >= total) {
          stats.pushActive = false;
          try {
            server.close(1000, "push-complete");
          } catch {}
          return;
        }
        const chunk = new Uint8Array(size);
        chunk.set(pad);
        chunk[0] = (seq >>> 24) & 0xff;
        chunk[1] = (seq >>> 16) & 0xff;
        chunk[2] = (seq >>> 8) & 0xff;
        chunk[3] = seq & 0xff;
        try {
          server.send(chunk);
          stats.pushedFrames++;
          setTimeout(() => sendNext(seq + 1), 0);
        } catch {
          // Backpressure / closed
          if (!closed) setTimeout(() => sendNext(seq), 5);
        }
      };
      setTimeout(() => sendNext(0), 0);
      return new Response(null, { status: 101, webSocket: client });
    }
    return new Response("not found", { status: 404 });
  },
};
`;
}

function httpGetJson(port, reqPath) {
  return new Promise((resolve, reject) => {
    const req = http.request({ host: '127.0.0.1', port, path: reqPath, method: 'GET' }, (res) => {
      const chunks = [];
      res.on('data', (c) => chunks.push(c));
      res.on('end', () => {
        const text = Buffer.concat(chunks).toString('utf8');
        resolve({ status: res.statusCode, body: JSON.parse(text) });
      });
    });
    req.on('error', reject);
    req.end();
  });
}

async function startManagedHost(hostBin, workerBin, tmpRoot) {
  const appsRoot = path.join(tmpRoot, 'apps');
  const appDir = path.join(appsRoot, 'wsstab');
  const verDir = path.join(appDir, 'v1');
  const stateRoot = path.join(tmpRoot, 'state');
  const secretsRoot = path.join(tmpRoot, 'secrets');
  const appSecretsRoot = path.join(secretsRoot, 'wsstab');
  const runRoot = path.join(tmpRoot, 'run');
  const adminSock = path.join(runRoot, 'admin.sock');
  for (const d of [
    tmpRoot,
    appsRoot,
    appDir,
    verDir,
    stateRoot,
    secretsRoot,
    appSecretsRoot,
    runRoot,
  ]) {
    if (!fs.existsSync(d)) fs.mkdirSync(d, { mode: 0o700 });
    fs.chmodSync(d, 0o700);
  }
  fs.writeFileSync(path.join(verDir, 'bundle.mjs'), makeWorkerBundle(), 'utf8');
  fs.writeFileSync(
    path.join(verDir, 'workerlet.json'),
    JSON.stringify({
      apiVersion: 'workerlet/app-v4',
      entry: 'bundle.mjs',
      pool: { workers: 1, queueRequests: 64, queueTimeout: '10s' },
      request: { timeout: '600s', maxInflight: 64 },
    }),
    'utf8',
  );

  const port = await new Promise((resolve) => {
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
      capacity: {
        workersTotal: 2,
        channelsTotal: 512,
        maxChannelMessageSize: '1MiB',
        channelIdleTimeout: '600s',
      },
      maximums: {
        pool: { workers: 2, queueRequests: 64, queueTimeout: '10s' },
        request: { timeout: '600s', maxInflight: 64 },
      },
      listeners: [
        {
          name: 'public',
          tcp: `127.0.0.1:${port}`,
          publicOrigin: `http://127.0.0.1:${port}`,
          routing: { mode: 'path' },
          limits: { channels: 256, streamIdleTimeout: '600s', writeTimeout: '60s' },
        },
      ],
    }),
    'utf8',
  );

  const child = spawn(
    hostBin,
    ['--mode', 'managed', '--host-config', hostConfig, '--worker', workerBin],
    { stdio: ['ignore', 'pipe', 'pipe'] },
  );
  let stderr = '';
  child.stderr.on('data', (d) => {
    if (stderr.length < 16384) stderr += d.toString('utf8');
  });

  const deadline = Date.now() + 15000;
  while (Date.now() < deadline && !fs.existsSync(adminSock)) {
    if (child.exitCode !== null)
      throw new Error(`managed host exited ${child.exitCode}: ${stderr}`);
    await new Promise((r) => setTimeout(r, 50));
  }
  if (!fs.existsSync(adminSock)) throw new Error(`admin socket timeout: ${stderr}`);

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

  const dep = await adminReq('POST', '/v1/deploy', { app: 'wsstab', version: 'v1' });
  if (dep.status !== 202) throw new Error(`deploy failed: ${JSON.stringify(dep)}`);
  const opDeadline = Date.now() + 20000;
  while (Date.now() < opDeadline) {
    const st = await adminReq('GET', `/v1/operations/${dep.body.operationId}`);
    if (st.body.state === 'active') break;
    if (st.body.state === 'failed') throw new Error(`deploy failed: ${JSON.stringify(st.body)}`);
    await new Promise((r) => setTimeout(r, 50));
  }
  return { child, port, pathPrefix: '/@workerlet/wsstab' };
}

function encodeClientWsFrame(opcode, payloadBuf) {
  const maskKey = crypto.randomBytes(4);
  const len = payloadBuf.length;
  let header;
  if (len < 126) {
    header = Buffer.alloc(6);
    header[0] = 0x80 | (opcode & 0x0f);
    header[1] = 0x80 | len;
    maskKey.copy(header, 2);
  } else if (len <= 0xffff) {
    header = Buffer.alloc(8);
    header[0] = 0x80 | (opcode & 0x0f);
    header[1] = 0x80 | 126;
    header.writeUInt16BE(len, 2);
    maskKey.copy(header, 4);
  } else {
    header = Buffer.alloc(14);
    header[0] = 0x80 | (opcode & 0x0f);
    header[1] = 0x80 | 127;
    header.writeBigUInt64BE(BigInt(len), 2);
    maskKey.copy(header, 10);
  }
  const masked = Buffer.alloc(len);
  for (let i = 0; i < len; i++) masked[i] = payloadBuf[i] ^ maskKey[i & 3];
  return Buffer.concat([header, masked]);
}

function openRawWs(port, reqPath) {
  return new Promise((resolve, reject) => {
    const key = crypto.randomBytes(16).toString('base64');
    const sock = net.createConnection({ host: '127.0.0.1', port });
    let headBuf = Buffer.alloc(0);
    const onData = (chunk) => {
      headBuf = Buffer.concat([headBuf, chunk]);
      const idx = headBuf.indexOf('\r\n\r\n');
      if (idx === -1) return;
      sock.off('data', onData);
      const head = headBuf.subarray(0, idx).toString('utf8');
      const rest = headBuf.subarray(idx + 4);
      if (!head.startsWith('HTTP/1.1 101')) {
        sock.destroy();
        reject(new Error(`WS upgrade failed: ${head.split('\r\n')[0]}`));
        return;
      }
      resolve({ sock, rest });
    };
    sock.on('connect', () => {
      sock.write(
        `GET ${reqPath} HTTP/1.1\r\n` +
          `Host: 127.0.0.1:${port}\r\n` +
          `Upgrade: websocket\r\n` +
          `Connection: Upgrade\r\n` +
          `Sec-WebSocket-Key: ${key}\r\n` +
          `Sec-WebSocket-Version: 13\r\n\r\n`,
      );
    });
    sock.on('data', onData);
    sock.once('error', reject);
  });
}

function parseServerWsFrames(buf) {
  const frames = [];
  let offset = 0;
  while (offset + 2 <= buf.length) {
    const b0 = buf[offset];
    const b1 = buf[offset + 1];
    const opcode = b0 & 0x0f;
    const masked = (b1 & 0x80) !== 0;
    let len = b1 & 0x7f;
    let hdr = 2;
    if (len === 126) {
      if (offset + 4 > buf.length) break;
      len = buf.readUInt16BE(offset + 2);
      hdr = 4;
    } else if (len === 127) {
      if (offset + 10 > buf.length) break;
      len = Number(buf.readBigUInt64BE(offset + 2));
      hdr = 10;
    }
    const maskLen = masked ? 4 : 0;
    if (offset + hdr + maskLen + len > buf.length) break;
    const payload = Buffer.from(buf.subarray(offset + hdr + maskLen, offset + hdr + maskLen + len));
    if (masked) {
      const m = buf.subarray(offset + hdr, offset + hdr + 4);
      for (let i = 0; i < payload.length; i++) payload[i] ^= m[i & 3];
    }
    frames.push({ opcode, payload });
    offset += hdr + maskLen + len;
  }
  return { frames, remaining: buf.subarray(offset) };
}

function snapshotProcess(label, hostPid, initialWorkerPid) {
  const wPid = findWorkerPid(hostPid);
  return {
    label,
    workerPid: wPid,
    sameWorkerPid: wPid === initialWorkerPid,
    workerSmaps: readLinuxSmaps(wPid),
    hostSmaps: readLinuxSmaps(hostPid),
    workerFds: countOpenFds(wPid),
    hostFds: countOpenFds(hostPid),
  };
}

async function runLongFramesEcho(port, hostPid, pathPrefix, totalFrames, initialWorkerPid) {
  await httpGetJson(port, `${pathPrefix}/reset-stats`);
  const ping0 = await httpGetJson(port, `${pathPrefix}/ping`);
  const samples = [snapshotProcess('warm-idle-before', hostPid, initialWorkerPid)];

  const checkpoints = new Set([
    Math.floor(totalFrames * 0.25),
    Math.floor(totalFrames * 0.5),
    Math.floor(totalFrames * 0.75),
    totalFrames,
  ]);
  const hasher = crypto.createHash('sha256');
  const t0 = Date.now();
  const pipeline = 32;

  const ws = new WebSocket(`ws://127.0.0.1:${port}${pathPrefix}/ws-echo`);
  ws.binaryType = 'arraybuffer';
  await new Promise((resolve, reject) => {
    ws.addEventListener('open', resolve, { once: true });
    ws.addEventListener('error', (e) => reject(new Error(`ws open error: ${e.message || e}`)), {
      once: true,
    });
  });

  let sent = 0;
  let received = 0;
  let textCount = 0;
  let binaryCount = 0;

  const sendFrame = (seq) => {
    if ((seq & 1) === 0) {
      ws.send(`ws-text-${String(seq).padStart(8, '0')}-0123456789abcdef`);
    } else {
      const buf = new Uint8Array(64);
      buf[0] = (seq >>> 24) & 0xff;
      buf[1] = (seq >>> 16) & 0xff;
      buf[2] = (seq >>> 8) & 0xff;
      buf[3] = seq & 0xff;
      for (let i = 4; i < 64; i++) buf[i] = (seq + i) & 0xff;
      ws.send(buf);
    }
  };

  await new Promise((resolve, reject) => {
    const pump = () => {
      while (sent < totalFrames && sent - received < pipeline) {
        sendFrame(sent++);
      }
    };
    ws.addEventListener('message', (ev) => {
      const seq = received;
      if ((seq & 1) === 0) {
        const expected = `ws-text-${String(seq).padStart(8, '0')}-0123456789abcdef`;
        if (typeof ev.data !== 'string' || ev.data !== expected) {
          reject(new Error(`Text frame mismatch at seq=${seq}`));
          return;
        }
        hasher.update(ev.data);
        textCount++;
      } else {
        const bytes = new Uint8Array(ev.data);
        const gotSeq = ((bytes[0] << 24) | (bytes[1] << 16) | (bytes[2] << 8) | bytes[3]) >>> 0;
        if (bytes.length !== 64 || gotSeq !== seq) {
          reject(
            new Error(`Binary frame mismatch at seq=${seq}: len=${bytes.length} got=${gotSeq}`),
          );
          return;
        }
        hasher.update(bytes);
        binaryCount++;
      }
      received++;
      if (checkpoints.has(received)) {
        const label =
          received === totalFrames ? `open-${totalFrames}-pre-close` : `open-${received}`;
        samples.push(snapshotProcess(label, hostPid, initialWorkerPid));
      }
      if (received === totalFrames) {
        resolve();
        return;
      }
      pump();
    });
    ws.addEventListener('error', (e) => reject(new Error(`ws error: ${e.message || e}`)));
    ws.addEventListener('close', (e) => {
      if (received < totalFrames) {
        reject(new Error(`ws closed early at ${received}/${totalFrames}: code=${e.code}`));
      }
    });
    pump();
  });

  // Close cleanly after capturing open-N-pre-close sample
  await new Promise((resolve) => {
    ws.addEventListener('close', resolve, { once: true });
    ws.close(1000, 'stability-done');
  });
  await new Promise((r) => setTimeout(r, 300));
  const ping1 = await httpGetJson(port, `${pathPrefix}/ping`);
  samples.push(snapshotProcess('settled-post-close', hostPid, initialWorkerPid));

  const open25 = samples.find((s) => s.label === `open-${Math.floor(totalFrames * 0.25)}`);
  const openEnd = samples.find((s) => s.label === `open-${totalFrames}-pre-close`);
  const elapsedSec = Number(((Date.now() - t0) / 1000).toFixed(2));
  const ok =
    received === totalFrames &&
    ping1.body.instanceId === ping0.body.instanceId &&
    ping1.body.stats.active === 0 &&
    samples.every((s) => s.sameWorkerPid);
  if (!ok) {
    throw new Error(
      `ws_long_frames_echo failed: received=${received}/${totalFrames} stats=${JSON.stringify(ping1.body.stats)}`,
    );
  }
  return {
    scenario: 'ws_long_frames_echo',
    ok,
    totalFrames,
    textCount,
    binaryCount,
    elapsedSec,
    framesPerSec: Number((totalFrames / Math.max(elapsedSec, 0.001)).toFixed(1)),
    digestSha256: hasher.digest('hex'),
    sameInstance: ping1.body.instanceId === ping0.body.instanceId,
    workerPssOpen25KiB: open25?.workerSmaps?.pssKiB ?? null,
    workerPssOpenEndKiB: openEnd?.workerSmaps?.pssKiB ?? null,
    workerPssDeltaOpenKiB:
      open25?.workerSmaps && openEnd?.workerSmaps
        ? openEnd.workerSmaps.pssKiB - open25.workerSmaps.pssKiB
        : null,
    hostPssDeltaOpenKiB:
      open25?.hostSmaps && openEnd?.hostSmaps
        ? openEnd.hostSmaps.pssKiB - open25.hostSmaps.pssKiB
        : null,
    samples,
  };
}

async function runConcurrentFanout(
  port,
  hostPid,
  pathPrefix,
  clients,
  framesPerClient,
  initialWorkerPid,
) {
  await httpGetJson(port, `${pathPrefix}/reset-stats`);
  const ping0 = await httpGetJson(port, `${pathPrefix}/ping`);
  const before = snapshotProcess('concurrent-before', hostPid, initialWorkerPid);
  const t0 = Date.now();

  const sockets = await Promise.all(
    Array.from({ length: clients }, () => {
      const ws = new WebSocket(`ws://127.0.0.1:${port}${pathPrefix}/ws-echo`);
      return new Promise((resolve, reject) => {
        ws.addEventListener('open', () => resolve(ws), { once: true });
        ws.addEventListener('error', (e) => reject(new Error(`open failed: ${e.message || e}`)), {
          once: true,
        });
      });
    }),
  );

  await Promise.all(
    sockets.map(
      (ws, idx) =>
        new Promise((resolve, reject) => {
          let sent = 0;
          let recv = 0;
          const sendMore = () => {
            while (sent < framesPerClient && sent - recv < 8) {
              ws.send(`c${idx}-m${sent}`);
              sent++;
            }
          };
          ws.addEventListener('message', (ev) => {
            const expected = `c${idx}-m${recv}`;
            if (ev.data !== expected) {
              reject(new Error(`Concurrent mismatch client=${idx} seq=${recv}: got ${ev.data}`));
              return;
            }
            recv++;
            if (recv === framesPerClient) resolve();
            else sendMore();
          });
          ws.addEventListener('error', (e) => reject(new Error(`client ${idx} error: ${e}`)));
          sendMore();
        }),
    ),
  );

  const openAll = snapshotProcess('concurrent-all-open', hostPid, initialWorkerPid);

  await Promise.all(
    sockets.map(
      (ws) =>
        new Promise((resolve) => {
          ws.addEventListener('close', resolve, { once: true });
          ws.close(1000, 'fanout-done');
        }),
    ),
  );
  await new Promise((r) => setTimeout(r, 300));
  const ping1 = await httpGetJson(port, `${pathPrefix}/ping`);
  const after = snapshotProcess('concurrent-after', hostPid, initialWorkerPid);
  const elapsedSec = Number(((Date.now() - t0) / 1000).toFixed(2));
  const ok =
    ping1.body.instanceId === ping0.body.instanceId &&
    ping1.body.stats.active === 0 &&
    ping1.body.stats.echoedFrames === clients * framesPerClient &&
    openAll.sameWorkerPid &&
    after.sameWorkerPid;
  if (!ok) {
    throw new Error(`ws_concurrent_fanout_stability failed: ${JSON.stringify(ping1.body)}`);
  }
  return {
    scenario: 'ws_concurrent_fanout_stability',
    ok,
    clients,
    framesPerClient,
    totalFrames: clients * framesPerClient,
    elapsedSec,
    sameInstance: true,
    before,
    openAll,
    after,
  };
}

async function runChurnAndRst(port, hostPid, pathPrefix, cleanCount, rstCount, initialWorkerPid) {
  await httpGetJson(port, `${pathPrefix}/reset-stats`);
  const ping0 = await httpGetJson(port, `${pathPrefix}/ping`);
  const before = snapshotProcess('churn-before', hostPid, initialWorkerPid);
  const t0 = Date.now();

  for (let i = 0; i < cleanCount; i++) {
    const ws = new WebSocket(`ws://127.0.0.1:${port}${pathPrefix}/ws-echo`);
    await new Promise((resolve, reject) => {
      ws.addEventListener('open', () => ws.send(`clean-${i}`), { once: true });
      ws.addEventListener(
        'message',
        (ev) => {
          if (ev.data !== `clean-${i}`) reject(new Error(`churn clean mismatch ${i}`));
          else ws.close(1000, 'churn-ok');
        },
        { once: true },
      );
      ws.addEventListener('close', resolve, { once: true });
      ws.addEventListener('error', (e) => reject(new Error(`churn clean error ${i}: ${e}`)), {
        once: true,
      });
    });
  }

  for (let i = 0; i < rstCount; i++) {
    const { sock, rest } = await openRawWs(port, `${pathPrefix}/ws-echo`);
    let acc = rest;
    await new Promise((resolve, reject) => {
      sock.write(encodeClientWsFrame(0x1, Buffer.from(`rst-${i}`)));
      const onData = (d) => {
        acc = Buffer.concat([acc, d]);
        const { frames } = parseServerWsFrames(acc);
        if (frames.length > 0) {
          sock.off('data', onData);
          sock.resetAndDestroy();
          resolve();
        }
      };
      sock.on('data', onData);
      sock.once('error', reject);
    });
  }

  // Wait up to 5s for all RST disconnects to settle in worker stats
  let ping1 = null;
  for (let i = 0; i < 50; i++) {
    await new Promise((r) => setTimeout(r, 100));
    ping1 = await httpGetJson(port, `${pathPrefix}/ping`);
    if (ping1.body.stats.active === 0 && ping1.body.stats.closed >= cleanCount + rstCount) break;
  }
  const after = snapshotProcess('churn-after', hostPid, initialWorkerPid);
  const elapsedSec = Number(((Date.now() - t0) / 1000).toFixed(2));
  const ok =
    ping1 &&
    ping1.body.instanceId === ping0.body.instanceId &&
    ping1.body.stats.active === 0 &&
    ping1.body.stats.closed === cleanCount + rstCount &&
    after.sameWorkerPid;
  if (!ok) {
    throw new Error(`ws_connection_churn_and_rst failed: ${JSON.stringify(ping1?.body)}`);
  }
  return {
    scenario: 'ws_connection_churn_and_rst',
    ok,
    cleanCount,
    rstCount,
    totalLifecycles: cleanCount + rstCount,
    elapsedSec,
    sameInstance: true,
    workerFdDelta:
      before.workerFds !== null && after.workerFds !== null
        ? after.workerFds - before.workerFds
        : null,
    hostFdDelta:
      before.hostFds !== null && after.hostFds !== null ? after.hostFds - before.hostFds : null,
    before,
    after,
  };
}

async function runSlowTcpBackpressure(port, hostPid, pathPrefix, totalFrames, initialWorkerPid) {
  await httpGetJson(port, `${pathPrefix}/reset-stats`);
  const ping0 = await httpGetJson(port, `${pathPrefix}/ping`);
  const frameSize = 4096;
  const { sock, rest } = await openRawWs(
    port,
    `${pathPrefix}/ws-push?total=${totalFrames}&size=${frameSize}`,
  );
  let acc = rest;
  let received = 0;
  let sawClose = false;
  let paused = false;
  let pausedAtReceived = 0;
  let pausedA = null;
  let pausedB = null;

  await new Promise((resolve, reject) => {
    const handle = () => {
      const { frames, remaining } = parseServerWsFrames(acc);
      acc = remaining;
      for (const f of frames) {
        if (f.opcode === 0x2) {
          const seq =
            ((f.payload[0] << 24) | (f.payload[1] << 16) | (f.payload[2] << 8) | f.payload[3]) >>>
            0;
          if (f.payload.length !== frameSize || seq !== received) {
            reject(
              new Error(
                `WS push corruption at seq=${received}: got=${seq} len=${f.payload.length}`,
              ),
            );
            return;
          }
          received++;
        } else if (f.opcode === 0x8) {
          sawClose = true;
          sock.write(encodeClientWsFrame(0x8, Buffer.from([0x03, 0xe8])));
          sock.end();
        }
      }
      if (!paused && received >= 32) {
        paused = true;
        pausedAtReceived = received;
        sock.pause();
        (async () => {
          try {
            let prev = (await httpGetJson(port, `${pathPrefix}/ping`)).body.stats.pushedFrames;
            for (let i = 0; i < 20; i++) {
              await new Promise((r) => setTimeout(r, 200));
              const cur = (await httpGetJson(port, `${pathPrefix}/ping`)).body.stats.pushedFrames;
              pausedA = prev;
              pausedB = cur;
              if (cur === prev && cur < totalFrames) break;
              prev = cur;
            }
            sock.resume();
          } catch (err) {
            reject(err);
          }
        })();
      }
    };
    sock.on('data', (d) => {
      acc = Buffer.concat([acc, d]);
      handle();
    });
    sock.once('close', resolve);
    sock.once('error', reject);
    if (acc.length > 0) handle();
  });

  await new Promise((r) => setTimeout(r, 200));
  const ping1 = await httpGetJson(port, `${pathPrefix}/ping`);
  const after = snapshotProcess('backpressure-after', hostPid, initialWorkerPid);
  const producerStalled =
    pausedA !== null && pausedB !== null && pausedA < totalFrames && pausedB === pausedA;
  const ok =
    received === totalFrames &&
    sawClose &&
    producerStalled &&
    ping1.body.instanceId === ping0.body.instanceId &&
    ping1.body.stats.active === 0 &&
    after.sameWorkerPid;
  if (!ok) {
    throw new Error(
      `ws_slow_tcp_backpressure failed: received=${received}/${totalFrames} sawClose=${sawClose} pausedA=${pausedA} pausedB=${pausedB}`,
    );
  }
  return {
    scenario: 'ws_slow_tcp_backpressure',
    ok,
    totalFrames,
    frameSize,
    received,
    pausedAtReceived,
    pausedProducedA: pausedA,
    pausedProducedB: pausedB,
    producerStalled,
    sameInstance: true,
    after,
  };
}

async function main() {
  const args = parseArgs(process.argv);
  if (process.platform !== 'linux') {
    console.log(JSON.stringify({ ok: true, skipped: true, reason: 'managed mode is Linux-only' }));
    return;
  }
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'workerlet-ws-stab-'));
  try {
    const { child, port, pathPrefix } = await startManagedHost(args.host, args.worker, tmpDir);
    try {
      const pingWarm = await httpGetJson(port, `${pathPrefix}/ping`);
      const initialWorkerPid = findWorkerPid(child.pid);
      const startedAt = new Date().toISOString();
      const results = [];
      if (args.mode === 'all' || args.mode === 'echo') {
        results.push(
          await runLongFramesEcho(port, child.pid, pathPrefix, args.frames, initialWorkerPid),
        );
      }
      if (args.mode === 'all' || args.mode === 'concurrent') {
        results.push(
          await runConcurrentFanout(
            port,
            child.pid,
            pathPrefix,
            args.concurrent,
            args.concurrentFrames,
            initialWorkerPid,
          ),
        );
      }
      if (args.mode === 'all' || args.mode === 'churn') {
        results.push(
          await runChurnAndRst(
            port,
            child.pid,
            pathPrefix,
            args.churnClean,
            args.churnRst,
            initialWorkerPid,
          ),
        );
      }
      if (args.mode === 'all' || args.mode === 'backpressure') {
        results.push(
          await runSlowTcpBackpressure(
            port,
            child.pid,
            pathPrefix,
            args.pushFrames,
            initialWorkerPid,
          ),
        );
      }
      const report = {
        ok: results.every((r) => r.ok),
        hostMode: 'managed',
        startedAt,
        finishedAt: new Date().toISOString(),
        initialInstanceId: pingWarm.body.instanceId,
        initialWorkerPid,
        binaries: {
          host: { path: args.host, sha256: sha256File(args.host) },
          worker: { path: args.worker, sha256: sha256File(args.worker) },
        },
        results,
      };
      const outText = JSON.stringify(report, null, 2) + '\n';
      if (args.output) {
        fs.writeFileSync(args.output, outText, 'utf8');
      }
      console.log(outText);
      if (!report.ok) process.exitCode = 1;
    } finally {
      child.kill('SIGTERM');
      await new Promise((r) => setTimeout(r, 300));
      if (!child.killed) child.kill('SIGKILL');
    }
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
}

main().catch((err) => {
  console.error('WS STABILITY FAIL:', err?.stack || err);
  process.exit(1);
});
