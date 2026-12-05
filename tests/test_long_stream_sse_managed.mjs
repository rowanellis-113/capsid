#!/usr/bin/env node
// Real HTTP SSE long-running stream memory & transport-lifecycle test (v0.4.3 §5).
// Drives capsid-host + capsid-worker over real loopback TCP sockets:
//  1. Demand-driven SSE (N events, gated open at 0/25%/50%/75%/100%-open, then EOF + recovery)
//  2. Slow TCP reader (socket.pause() backpressure -> socket.resume(), exact digest & sequence)
//  3. Abortive client disconnect (TCP RST mid-stream -> cleanup + same-worker recovery)
//  4. Clean client FIN on silent SSE stream -> cleanup + same-worker recovery
//  5. Paced SSE stream (timer-paced events -> exact delivery + cleanup + same-worker recovery)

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
    chunks: 4000,
    pacedChunks: 200,
    pacedIntervalMs: 5,
    mode: 'all',
    managed: false,
  };
  for (let i = 2; i < argv.length; i++) {
    const k = argv[i];
    if (k === '--managed') {
      out.managed = true;
      continue;
    }
    if (i + 1 >= argv.length) throw new Error(`Missing value for flag: ${k}`);
    const v = argv[++i];
    if (k === '--host') out.host = v;
    else if (k === '--worker') out.worker = v;
    else if (k === '--chunks') out.chunks = Number(v);
    else if (k === '--paced-chunks') out.pacedChunks = Number(v);
    else if (k === '--paced-interval-ms') out.pacedIntervalMs = Number(v);
    else if (k === '--mode') out.mode = v;
    else throw new Error(`Unknown flag: ${k}`);
  }
  if (!out.host || !out.worker) {
    throw new Error('--host and --worker are required');
  }
  if (!['all', 'gated', 'slow', 'rst', 'fin', 'paced'].includes(out.mode)) {
    throw new Error(
      'Expected --mode all|gated|slow|rst|fin|paced. Select the managed Host with --managed.',
    );
  }
  return out;
}

function readLinuxSmaps(pid) {
  if (process.platform !== 'linux' || !pid) return null;
  try {
    const txt = fs.readFileSync(`/proc/${pid}/smaps_rollup`, 'utf8');
    const get = (key) => {
      const m = txt.match(new RegExp(`^${key}:\\s+(\\d+)\\s+kB`, 'm'));
      if (!m) throw new Error(`Missing ${key} in smaps_rollup for PID ${pid}`);
      return Number(m[1]);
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

function findWorkerPid(hostPid) {
  if (process.platform !== 'linux' || !hostPid) return null;
  try {
    const out = execFileSync('pgrep', ['-P', String(hostPid)], {
      encoding: 'utf8',
      stdio: ['ignore', 'pipe', 'ignore'],
    }).trim();
    const pids = out
      .split(/\s+/)
      .map((s) => Number(s))
      .filter((n) => Number.isFinite(n) && n > 0);
    return pids.length > 0 ? pids[0] : null;
  } catch {
    return null;
  }
}

function makeWorkerBundle() {
  return `
const INSTANCE_ID = "inst-" + Math.random().toString(36).slice(2) + "-" + Date.now();
const encoder = new TextEncoder();

let activeGate = null;
let stats = {
  produced: 0,
  cancelled: 0,
  closed: 0,
  silentCancelled: 0,
  pacedProduced: 0,
  pacedClosed: 0,
  lastCancelReason: null,
};

function makeSseLine(seq, padText = '') {
  return (
    "id: " +
    seq +
    "\\ndata: event-" +
    String(seq).padStart(8, "0") +
    "-0123456789abcdef" +
    padText +
    "\\n\\n"
  );
}

function wakeGate() {
  if (activeGate && activeGate.wake) {
    const fn = activeGate.wake;
    activeGate.wake = null;
    fn();
  }
}

export default {
  async fetch(request) {
    const url = new URL(request.url);
    if (url.pathname.endsWith("/ping")) {
      return Response.json({ ok: true, instanceId: INSTANCE_ID, stats });
    }
    if (url.pathname.endsWith("/reset-stats")) {
      stats = {
        produced: 0,
        cancelled: 0,
        closed: 0,
        silentCancelled: 0,
        pacedProduced: 0,
        pacedClosed: 0,
        lastCancelReason: null,
      };
      return Response.json({ ok: true, instanceId: INSTANCE_ID });
    }
    if (url.pathname.endsWith("/gate")) {
      const allow = url.searchParams.get("allow");
      const eof = url.searchParams.get("eof");
      if (activeGate) {
        if (allow !== null) activeGate.allowed = Number(allow);
        if (eof === "1") activeGate.eof = true;
        wakeGate();
      }
      return Response.json({
        ok: true,
        instanceId: INSTANCE_ID,
        produced: stats.produced,
        allowed: activeGate ? activeGate.allowed : null,
        eof: activeGate ? activeGate.eof : null,
      });
    }
    if (url.pathname.endsWith("/sse-gated")) {
      const total = Number(url.searchParams.get("total") || "1000");
      const initialAllow = Number(url.searchParams.get("allow") || "0");
      const autoEof = url.searchParams.get("autoeof") === "1";
      const padLen = Number(url.searchParams.get("pad") || "0");
      const padText = padLen > 0 ? "-" + "p".repeat(padLen) : "";
      const gate = {
        allowed: initialAllow,
        eof: autoEof,
        cancelled: false,
        wake: null,
      };
      activeGate = gate;
      let seq = 0;

      const src = new ReadableStream(
        {
          async pull(controller) {
            while (!gate.cancelled && seq >= gate.allowed && !(gate.eof && seq >= total)) {
              await new Promise((r) => {
                gate.wake = r;
              });
            }
            if (gate.cancelled) return;
            if (seq >= total && gate.eof) {
              stats.closed++;
              controller.close();
              if (activeGate === gate) activeGate = null;
              return;
            }
            const chunk = encoder.encode(makeSseLine(seq, padText));
            seq++;
            stats.produced++;
            controller.enqueue(chunk);
          },
          cancel(reason) {
            gate.cancelled = true;
            stats.cancelled++;
            stats.lastCancelReason = String(reason ?? "");
            wakeGate();
            if (activeGate === gate) activeGate = null;
          },
        },
        { highWaterMark: 4 }
      );

      // Pass through a 1-stage TransformStream to exercise SSE transform framing too.
      const passthrough = new TransformStream(
        {
          transform(chunk, controller) {
            controller.enqueue(chunk);
          },
        },
        { highWaterMark: 4 },
        { highWaterMark: 4 }
      );
      const body = src.pipeThrough(passthrough);
      return new Response(body, {
        status: 200,
        headers: {
          "content-type": "text/event-stream",
          "cache-control": "no-cache",
          "x-instance-id": INSTANCE_ID,
        },
      });
    }
    if (url.pathname.endsWith("/sse-silent")) {
      let timer = null;
      const body = new ReadableStream({
        start(controller) {
          controller.enqueue(encoder.encode(": connected\\n\\n"));
          timer = setInterval(() => {
            try {
              controller.enqueue(encoder.encode(": keepalive\\n\\n"));
            } catch {
              clearInterval(timer);
            }
          }, 150);
        },
        cancel(reason) {
          if (timer) clearInterval(timer);
          stats.silentCancelled++;
          stats.lastCancelReason = String(reason ?? "");
        },
      });
      return new Response(body, {
        status: 200,
        headers: {
          "content-type": "text/event-stream",
          "cache-control": "no-cache",
          "x-instance-id": INSTANCE_ID,
        },
      });
    }
    if (url.pathname.endsWith("/sse-paced")) {
      const total = Number(url.searchParams.get("total") || "200");
      const intervalMs = Number(url.searchParams.get("interval") || "5");
      let seq = 0;
      let cancelled = false;
      const body = new ReadableStream({
        async pull(controller) {
          if (cancelled) return;
          if (seq >= total) {
            stats.pacedClosed++;
            controller.close();
            return;
          }
          if (intervalMs > 0) {
            await new Promise((r) => setTimeout(r, intervalMs));
          }
          if (cancelled) return;
          controller.enqueue(encoder.encode(makeSseLine(seq)));
          seq++;
          stats.pacedProduced++;
        },
        cancel(reason) {
          cancelled = true;
          stats.cancelled++;
          stats.lastCancelReason = String(reason ?? "");
        },
      });
      return new Response(body, {
        status: 200,
        headers: {
          "content-type": "text/event-stream",
          "cache-control": "no-cache",
          "x-instance-id": INSTANCE_ID,
        },
      });
    }
    return new Response("not found", { status: 404 });
  },
};
`;
}

function httpGetJson(port, reqPath) {
  return new Promise((resolve, reject) => {
    const req = http.get({ host: '127.0.0.1', port, path: reqPath, agent: false }, (res) => {
      let data = '';
      res.setEncoding('utf8');
      res.on('data', (c) => (data += c));
      res.on('end', () => {
        try {
          resolve({ status: res.statusCode, body: JSON.parse(data) });
        } catch (e) {
          reject(new Error(`Invalid JSON from ${reqPath}: ${data}`));
        }
      });
    });
    req.on('error', reject);
  });
}

function startHost(hostBin, workerBin, appDir) {
  return new Promise((resolve, reject) => {
    const child = spawn(
      hostBin,
      ['--app-dir', appDir, '--worker', workerBin, '--listen', '127.0.0.1:0', '--ready-fd', '1'],
      { stdio: ['ignore', 'pipe', 'pipe'] },
    );
    let stdoutBuf = '';
    let stderrBuf = '';
    let ready = false;
    const timer = setTimeout(() => {
      if (!ready) {
        child.kill('SIGKILL');
        reject(new Error(`capsid-host ready timeout.\nstdout=${stdoutBuf}\nstderr=${stderrBuf}`));
      }
    }, 15000);

    const onLine = (line) => {
      if (ready) return;
      try {
        const obj = JSON.parse(line);
        if (
          obj.port &&
          (obj.schema === 'capsid-host-ready-v1' ||
            obj.event === 'capsid-host-ready-v1' ||
            obj.address)
        ) {
          ready = true;
          clearTimeout(timer);
          resolve({ child, port: obj.port, getStderr: () => stderrBuf });
          return;
        }
        if (obj.event === 'startup' && typeof obj.message === 'string') {
          const m = obj.message.match(/listening on [^:]+:(\d+)/);
          if (m) {
            ready = true;
            clearTimeout(timer);
            resolve({ child, port: Number(m[1]), getStderr: () => stderrBuf });
          }
        }
      } catch {
        // ignore non-json
      }
    };
    child.stdout.on('data', (d) => {
      stdoutBuf += d.toString('utf8');
      const lines = stdoutBuf.split('\n');
      stdoutBuf = lines.pop() || '';
      for (const l of lines) onLine(l.trim());
    });
    let stderrLineBuf = '';
    child.stderr.on('data', (d) => {
      const s = d.toString('utf8');
      stderrBuf += s;
      stderrLineBuf += s;
      const lines = stderrLineBuf.split('\n');
      stderrLineBuf = lines.pop() || '';
      for (const l of lines) onLine(l.trim());
    });
    child.on('exit', (code) => {
      if (!ready) {
        clearTimeout(timer);
        reject(new Error(`capsid-host exited early (${code}).\nstderr=${stderrBuf}`));
      }
    });
  });
}

function openSseRaw(port, reqPath) {
  return new Promise((resolve, reject) => {
    const req = http.get({ host: '127.0.0.1', port, path: reqPath, agent: false }, (res) => {
      resolve({ req, res });
    });
    req.on('error', reject);
  });
}

async function startManagedHost(hostBin, workerBin, tmpRoot) {
  const appsRoot = path.join(tmpRoot, 'apps');
  const appDir = path.join(appsRoot, 'sseapp');
  const verDir = path.join(appDir, 'v1');
  const stateRoot = path.join(tmpRoot, 'state');
  const secretsRoot = path.join(tmpRoot, 'secrets');
  const runRoot = path.join(tmpRoot, 'run');
  const adminSock = path.join(runRoot, 'admin.sock');
  for (const d of [tmpRoot, appsRoot, appDir, verDir, stateRoot, secretsRoot, runRoot]) {
    if (!fs.existsSync(d)) fs.mkdirSync(d, { mode: 0o700 });
    fs.chmodSync(d, 0o700);
  }
  fs.writeFileSync(path.join(verDir, 'bundle.mjs'), makeWorkerBundle(), 'utf8');
  fs.writeFileSync(
    path.join(verDir, 'capsid.json'),
    JSON.stringify({
      apiVersion: 'capsid/app-v2',
      entry: 'bundle.mjs',
      pool: { workers: 1, queueRequests: 16, queueTimeout: '5s' },
      request: { timeout: '120s', maxInflight: 16 },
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
      apiVersion: 'capsid/host-v2',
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
        channelIdleTimeout: '120s',
      },
      maximums: {
        pool: { workers: 2, queueRequests: 16, queueTimeout: '10s' },
        request: { timeout: '120s', maxInflight: 16 },
      },
      listeners: [
        {
          name: 'public',
          tcp: `127.0.0.1:${port}`,
          publicOrigin: `http://127.0.0.1:${port}`,
          routing: { mode: 'path' },
          limits: { channels: 128, streamIdleTimeout: '120s', writeTimeout: '60s' },
        },
      ],
    }),
    'utf8',
  );

  const child = spawn(
    hostBin,
    ['--mode', 'managed', '--host-config', hostConfig, '--worker', workerBin],
    {
      stdio: ['ignore', 'pipe', 'pipe'],
    },
  );
  let stderr = '';
  child.stderr.on('data', (d) => (stderr += d.toString('utf8')));

  const deadline = Date.now() + 15000;
  while (Date.now() < deadline) {
    if (fs.existsSync(adminSock)) break;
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

  const dep = await adminReq('POST', '/v1/deploy', { app: 'sseapp', version: 'v1' });
  if (dep.status !== 202) throw new Error(`managed deploy failed: ${JSON.stringify(dep)}`);
  const opDeadline = Date.now() + 20000;
  while (Date.now() < opDeadline) {
    const st = await adminReq('GET', `/v1/operations/${dep.body.operationId}`);
    if (st.body.state === 'active') break;
    if (st.body.state === 'failed')
      throw new Error(`managed deploy op failed: ${JSON.stringify(st.body)}`);
    await new Promise((r) => setTimeout(r, 50));
  }
  return { child, port, pathPrefix: '/@capsid/sseapp' };
}

async function runGatedSse(port, hostPid, totalChunks, pathPrefix, requireProcessSamples) {
  // Warmup
  {
    const warmN = Math.min(500, totalChunks);
    const { res } = await openSseRaw(
      port,
      `${pathPrefix}/sse-gated?total=${warmN}&allow=${warmN}&autoeof=1`,
    );
    let count = 0;
    let buf = '';
    await new Promise((resolve, reject) => {
      res.setEncoding('utf8');
      res.on('data', (c) => {
        buf += c;
        const parts = buf.split('\n\n');
        buf = parts.pop() || '';
        count += parts.length;
      });
      res.on('end', resolve);
      res.on('error', reject);
    });
    if (count !== warmN) throw new Error(`Warmup SSE mismatch: ${count} != ${warmN}`);
  }

  const workerPid0 = findWorkerPid(hostPid);
  const ping0 = await httpGetJson(port, `${pathPrefix}/ping`);
  const instanceId0 = ping0.body.instanceId;
  const idleBefore = readLinuxSmaps(workerPid0);
  const hostIdleBefore = readLinuxSmaps(hostPid);

  await httpGetJson(port, `${pathPrefix}/reset-stats`);
  const cps = [
    0,
    Math.floor(totalChunks / 4),
    Math.floor(totalChunks / 2),
    Math.floor((totalChunks * 3) / 4),
    totalChunks,
  ];

  const { res } = await openSseRaw(port, `${pathPrefix}/sse-gated?total=${totalChunks}&allow=0`);
  if (res.statusCode !== 200) throw new Error(`SSE status ${res.statusCode}`);
  res.setEncoding('utf8');

  let received = 0;
  let expectedSeq = 0;
  let buf = '';
  let ended = false;
  let waitResolve = null;
  let waitTarget = 0;
  let waitEnd = false;

  const checkWait = () => {
    if (!waitResolve) return;
    if (waitEnd ? ended && received >= waitTarget : received >= waitTarget) {
      const fn = waitResolve;
      waitResolve = null;
      fn();
    }
  };

  res.on('data', (chunk) => {
    buf += chunk;
    const parts = buf.split('\n\n');
    buf = parts.pop() || '';
    for (const ev of parts) {
      const expected = `id: ${expectedSeq}\ndata: event-${String(expectedSeq).padStart(
        8,
        '0',
      )}-0123456789abcdef`;
      if (ev !== expected) {
        throw new Error(`SSE payload corruption at seq=${expectedSeq}: got ${JSON.stringify(ev)}`);
      }
      expectedSeq++;
      received++;
    }
    checkWait();
  });
  res.on('end', () => {
    ended = true;
    checkWait();
  });

  const waitFor = (target, needEnd = false, timeoutMs = 120000) =>
    new Promise((resolve, reject) => {
      waitTarget = target;
      waitEnd = needEnd;
      const t = setTimeout(
        () =>
          reject(
            new Error(`SSE wait timeout target=${target} received=${received} ended=${ended}`),
          ),
        timeoutMs,
      );
      waitResolve = () => {
        clearTimeout(t);
        resolve();
      };
      checkWait();
    });

  const samples = [
    { label: 'idle_before', smaps: idleBefore, hostSmaps: hostIdleBefore, received: 0 },
  ];
  samples.push({
    label: 'cp_0_open',
    smaps: readLinuxSmaps(workerPid0),
    hostSmaps: readLinuxSmaps(hostPid),
    received,
  });

  for (let i = 1; i < cps.length; i++) {
    const target = cps[i];
    await httpGetJson(port, `${pathPrefix}/gate?allow=${target}`);
    await waitFor(target, false);
    samples.push({
      label: `cp_${target}_open`,
      smaps: readLinuxSmaps(workerPid0),
      hostSmaps: readLinuxSmaps(hostPid),
      received,
    });
  }

  // Stream is still open after final chunk! Verify not ended yet.
  if (ended) throw new Error('SSE stream closed prematurely before EOF release');

  await httpGetJson(port, `${pathPrefix}/gate?eof=1`);
  await waitFor(totalChunks, true);

  const ping1 = await httpGetJson(port, `${pathPrefix}/ping`);
  const workerPid1 = findWorkerPid(hostPid);
  const idleAfter = readLinuxSmaps(workerPid1);
  samples.push({
    label: `cp_${totalChunks}_settled`,
    smaps: idleAfter,
    hostSmaps: readLinuxSmaps(hostPid),
    received,
  });

  if (ping1.body.instanceId !== instanceId0) {
    throw new Error(`Worker recycled during gated SSE: ${instanceId0} -> ${ping1.body.instanceId}`);
  }
  if (workerPid0 && workerPid1 && workerPid0 !== workerPid1) {
    throw new Error(`Worker PID changed: ${workerPid0} -> ${workerPid1}`);
  }
  if (
    requireProcessSamples &&
    (!workerPid0 || !workerPid1 || samples.some((s) => !s.smaps || !s.hostSmaps))
  ) {
    throw new Error(
      'Managed SSE measurement requires stable process identities and Host and Worker memory samples at every checkpoint.',
    );
  }
  return {
    scenario: 'sse_gated',
    ok: true,
    totalChunks,
    received,
    instanceId0,
    instanceId1: ping1.body.instanceId,
    hostPid,
    workerPid0,
    workerPid1,
    samples,
  };
}

async function runSlowTcpReader(port, hostPid, pathPrefix) {
  await httpGetJson(port, `${pathPrefix}/reset-stats`);
  const ping0 = await httpGetJson(port, `${pathPrefix}/ping`);
  // 3,000 events x ~8.2 KiB = ~24.6 MiB, exceeding OS loopback TCP + Host/IPC buffers
  // so pausing socket reads demonstrably stalls the Worker producer under real network backpressure.
  const total = 3000;
  const padLen = 8192;
  const padSuffix = '-' + 'p'.repeat(padLen);
  const { res } = await openSseRaw(
    port,
    `${pathPrefix}/sse-gated?total=${total}&allow=${total}&autoeof=1&pad=${padLen}`,
  );
  res.setEncoding('utf8');

  let received = 0;
  let expectedSeq = 0;
  let buf = '';
  let paused = false;
  let pausedProducedA = null;
  let pausedProducedB = null;
  let pausedAtReceived = null;

  await new Promise((resolve, reject) => {
    res.on('data', (chunk) => {
      buf += chunk;
      const parts = buf.split('\n\n');
      buf = parts.pop() || '';
      for (const ev of parts) {
        const expected = `id: ${expectedSeq}\ndata: event-${String(expectedSeq).padStart(
          8,
          '0',
        )}-0123456789abcdef${padSuffix}`;
        if (ev !== expected) {
          reject(new Error(`Slow reader corruption at ${expectedSeq}`));
          return;
        }
        expectedSeq++;
        received++;
      }
      if (!paused && received >= 10) {
        paused = true;
        pausedAtReceived = received;
        res.pause();
        if (res.socket) res.socket.pause();
        (async () => {
          try {
            // Poll in 250 ms intervals until TCP send/recv buffers saturate and two
            // consecutive samples show zero producer progress below `total` (tolerant
            // of slower ASan/CI runners while still requiring a real 250 ms stall).
            await new Promise((r) => setTimeout(r, 350));
            let prev = (await httpGetJson(port, `${pathPrefix}/ping`)).body.stats.produced;
            for (let attempt = 0; attempt < 20; attempt++) {
              await new Promise((r) => setTimeout(r, 250));
              const cur = (await httpGetJson(port, `${pathPrefix}/ping`)).body.stats.produced;
              pausedProducedA = prev;
              pausedProducedB = cur;
              if (cur === prev && cur < total) break;
              if (cur >= total) break;
              prev = cur;
            }
            if (res.socket) res.socket.resume();
            res.resume();
          } catch (e) {
            reject(e);
          }
        })();
      }
    });
    res.on('end', resolve);
    res.on('error', reject);
  });

  const ping1 = await httpGetJson(port, `${pathPrefix}/ping`);
  if (received !== total || ping1.body.instanceId !== ping0.body.instanceId) {
    throw new Error(`Slow reader failed: received=${received}/${total}`);
  }
  const producerStalled =
    pausedProducedA !== null &&
    pausedProducedB !== null &&
    pausedProducedA < total &&
    pausedProducedB < total &&
    pausedProducedB - pausedProducedA === 0;
  if (!producerStalled) {
    throw new Error(
      `Real TCP backpressure did not stall producer: total=${total} pausedAtReceived=${pausedAtReceived} pausedProducedA=${pausedProducedA} pausedProducedB=${pausedProducedB}`,
    );
  }
  return {
    scenario: 'sse_slow_tcp_reader',
    ok: true,
    total,
    padLen,
    received,
    pausedAtReceived,
    pausedProducedA,
    pausedProducedB,
    producerStalled,
    sameInstance: ping1.body.instanceId === ping0.body.instanceId,
    smapsAfter: readLinuxSmaps(findWorkerPid(hostPid)),
    hostSmapsAfter: readLinuxSmaps(hostPid),
  };
}

async function runAbortiveRst(port, hostPid, pathPrefix) {
  await httpGetJson(port, `${pathPrefix}/reset-stats`);
  const ping0 = await httpGetJson(port, `${pathPrefix}/ping`);
  const total = 50000;
  const sock = net.createConnection({ host: '127.0.0.1', port });
  await new Promise((resolve, reject) => {
    sock.once('connect', resolve);
    sock.once('error', reject);
  });
  sock.write(
    `GET ${pathPrefix}/sse-gated?total=${total}&allow=${total} HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n`,
  );

  let bytesRead = 0;
  await new Promise((resolve) => {
    sock.on('data', (d) => {
      bytesRead += d.length;
      if (bytesRead >= 8192) {
        sock.resetAndDestroy();
        resolve();
      }
    });
    sock.once('close', resolve);
  });

  // Poll up to 5s for worker cancellation callback to run
  let ping1 = null;
  for (let i = 0; i < 50; i++) {
    await new Promise((r) => setTimeout(r, 100));
    ping1 = await httpGetJson(port, `${pathPrefix}/ping`);
    if (ping1.body.stats.cancelled >= 1) break;
  }
  if (!ping1 || ping1.body.stats.cancelled < 1) {
    throw new Error(`Abortive RST did not cancel SSE stream: ${JSON.stringify(ping1?.body)}`);
  }
  if (ping1.body.instanceId !== ping0.body.instanceId) {
    throw new Error(`Worker recycled after abortive RST`);
  }
  return {
    scenario: 'sse_abortive_rst',
    ok: true,
    bytesReadBeforeRst: bytesRead,
    cancelled: ping1.body.stats.cancelled,
    producedBeforeCancel: ping1.body.stats.produced,
    sameInstance: true,
    smapsAfter: readLinuxSmaps(findWorkerPid(hostPid)),
    hostSmapsAfter: readLinuxSmaps(hostPid),
  };
}

async function runCleanFinSilent(port, hostPid, pathPrefix) {
  await httpGetJson(port, `${pathPrefix}/reset-stats`);
  const ping0 = await httpGetJson(port, `${pathPrefix}/ping`);
  const sock = net.createConnection({ host: '127.0.0.1', port });
  await new Promise((resolve, reject) => {
    sock.once('connect', resolve);
    sock.once('error', reject);
  });
  sock.write(
    `GET ${pathPrefix}/sse-silent HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n`,
  );
  await new Promise((resolve) => {
    let acc = '';
    sock.on('data', (d) => {
      acc += d.toString('utf8');
      if (acc.includes(': connected')) {
        sock.end();
        sock.destroy();
        resolve();
      }
    });
  });

  let ping1 = null;
  for (let i = 0; i < 50; i++) {
    await new Promise((r) => setTimeout(r, 100));
    ping1 = await httpGetJson(port, `${pathPrefix}/ping`);
    if (ping1.body.stats.silentCancelled >= 1) break;
  }
  if (!ping1 || ping1.body.stats.silentCancelled < 1) {
    throw new Error(
      `Clean FIN on silent SSE did not cancel stream: ${JSON.stringify(ping1?.body)}`,
    );
  }
  if (ping1.body.instanceId !== ping0.body.instanceId) {
    throw new Error(`Worker recycled after clean FIN on silent SSE`);
  }
  return {
    scenario: 'sse_clean_fin_silent',
    ok: true,
    silentCancelled: ping1.body.stats.silentCancelled,
    sameInstance: true,
    smapsAfter: readLinuxSmaps(findWorkerPid(hostPid)),
    hostSmapsAfter: readLinuxSmaps(hostPid),
  };
}

async function runPacedSse(port, hostPid, total, intervalMs, pathPrefix) {
  await httpGetJson(port, `${pathPrefix}/reset-stats`);
  const ping0 = await httpGetJson(port, `${pathPrefix}/ping`);
  const { res } = await openSseRaw(
    port,
    `${pathPrefix}/sse-paced?total=${total}&interval=${intervalMs}`,
  );
  res.setEncoding('utf8');
  let received = 0;
  let expectedSeq = 0;
  let buf = '';
  await new Promise((resolve, reject) => {
    res.on('data', (c) => {
      buf += c;
      const parts = buf.split('\n\n');
      buf = parts.pop() || '';
      for (const ev of parts) {
        const expected = `id: ${expectedSeq}\ndata: event-${String(expectedSeq).padStart(
          8,
          '0',
        )}-0123456789abcdef`;
        if (ev !== expected) {
          reject(new Error(`Paced SSE corruption at ${expectedSeq}`));
          return;
        }
        expectedSeq++;
        received++;
      }
    });
    res.on('end', resolve);
    res.on('error', reject);
  });
  const ping1 = await httpGetJson(port, `${pathPrefix}/ping`);
  if (received !== total || ping1.body.instanceId !== ping0.body.instanceId) {
    throw new Error(`Paced SSE failed: received=${received}/${total}`);
  }
  return {
    scenario: 'sse_paced',
    ok: true,
    total,
    intervalMs,
    received,
    sameInstance: true,
    smapsAfter: readLinuxSmaps(findWorkerPid(hostPid)),
    hostSmapsAfter: readLinuxSmaps(hostPid),
  };
}

async function main() {
  const args = parseArgs(process.argv);
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'capsid-sse-mem-'));
  try {
    let child;
    let port;
    let pathPrefix = '';
    if (args.managed) {
      if (process.platform !== 'linux') {
        console.log(
          JSON.stringify({ ok: true, skipped: true, reason: 'managed mode is Linux-only' }),
        );
        return;
      }
      ({ child, port, pathPrefix } = await startManagedHost(args.host, args.worker, tmpDir));
    } else {
      fs.writeFileSync(path.join(tmpDir, 'bundle.mjs'), makeWorkerBundle(), 'utf8');
      fs.writeFileSync(
        path.join(tmpDir, 'capsid.json'),
        JSON.stringify({
          apiVersion: 'capsid/app-v2',
        }),
        'utf8',
      );
      ({ child, port } = await startHost(args.host, args.worker, tmpDir));
    }
    try {
      const results = [];
      if (args.mode === 'all' || args.mode === 'gated') {
        results.push(await runGatedSse(port, child.pid, args.chunks, pathPrefix, args.managed));
      }
      if (args.mode === 'all' || args.mode === 'slow') {
        results.push(await runSlowTcpReader(port, child.pid, pathPrefix));
      }
      if (args.mode === 'all' || args.mode === 'rst') {
        results.push(await runAbortiveRst(port, child.pid, pathPrefix));
      }
      if (args.mode === 'all' || args.mode === 'fin') {
        results.push(await runCleanFinSilent(port, child.pid, pathPrefix));
      }
      if (args.mode === 'all' || args.mode === 'paced') {
        results.push(
          await runPacedSse(port, child.pid, args.pacedChunks, args.pacedIntervalMs, pathPrefix),
        );
      }
      console.log(
        JSON.stringify(
          { ok: true, hostMode: args.managed ? 'managed' : 'local', chunks: args.chunks, results },
          null,
          2,
        ),
      );
    } finally {
      child.kill('SIGTERM');
      await new Promise((r) => setTimeout(r, 200));
      if (!child.killed) child.kill('SIGKILL');
    }
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
}

main().catch((err) => {
  console.error('FAIL:', err?.stack || err);
  process.exit(1);
});
