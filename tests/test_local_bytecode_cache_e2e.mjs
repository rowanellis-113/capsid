import assert from 'node:assert/strict';
import crypto from 'node:crypto';
import fs from 'node:fs';
import http from 'node:http';
import os from 'node:os';
import path from 'node:path';
import { execFileSync, spawn } from 'node:child_process';
import net from 'node:net';

const args = new Map();
for (let i = 2; i < process.argv.length; i += 2) {
  args.set(process.argv[i], process.argv[i + 1]);
}
const hostBin = args.get('--host');
const workerBin = args.get('--worker');
assert.ok(hostBin && workerBin, '--host and --worker are required');

function getFreePort() {
  return new Promise((resolve, reject) => {
    const srv = net.createServer();
    srv.listen(0, '127.0.0.1', () => {
      const { port } = srv.address();
      srv.close(() => resolve(port));
    });
    srv.on('error', reject);
  });
}

async function waitForJson(url, proc, stderrRef, timeoutMs = 10000) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    if (proc.exitCode !== null) {
      throw new Error(`host exited (${proc.exitCode}): ${stderrRef.text}`);
    }
    try {
      const res = await fetch(url);
      if (res.ok) {
        return await res.json();
      }
    } catch {
      // retry until listening
    }
    await new Promise((r) => setTimeout(r, 25));
  }
  throw new Error(`timeout waiting for ${url}; stderr=${stderrRef.text}`);
}

const APP_SOURCE = `
// UTF-8 comment: 你好 workerlet
function regularFn(a, b = 1) { return a + b; }
async function asyncFn(x) { return await Promise.resolve(x * 2); }
function* genFn(n) { yield n; }
class ExplicitClass {
  constructor(v) { this.v = v; }
  method(k) { return this.v + k; }
  get val() { return this.v; }
}
class DefaultCtorClass {
  ping() { return "pong"; }
}
const exprArrow = (x, y) => x * y + 3;
const blockArrow = (z) => {
  throw new Error("boom-" + z);
};

export default {
  async fetch(req, env) {
    let stack = "";
    try {
      blockArrow(42);
    } catch (e) {
      stack = String(e.stack || "");
    }
    return new Response(JSON.stringify({
      regular: regularFn.toString(),
      asyncFn: asyncFn.toString(),
      genFn: genFn.toString(),
      explicitClass: ExplicitClass.toString(),
      isExplicitClass: /^class\\s/.test(ExplicitClass.toString()),
      defaultCtorClass: DefaultCtorClass.toString(),
      isDefaultClass: /^class\\s/.test(DefaultCtorClass.toString()),
      method: ExplicitClass.prototype.method.toString(),
      exprArrow: exprArrow.toString(),
      blockArrow: blockArrow.toString(),
      stackLoc: stack.split("\\n").map((l) => l.replace(/file:\\/\\/[^\\s)]+(?=:\\d+:\\d+)/, "FILE")).slice(0, 2),
    }), { headers: { "content-type": "application/json" } });
  },
};
${'// padding line to exceed 4 KiB local bytecode cache threshold\n'.repeat(80)}
`;

async function runHostCase(modeArgs, workers, mutateDiskWhileRunning, probe = null) {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'workerlet-lbc-e2e-'));
  try {
    const entryPath = path.join(dir, 'index.mjs');
    fs.writeFileSync(entryPath, APP_SOURCE, 'utf8');
    fs.writeFileSync(
      path.join(dir, 'workerlet.json'),
      JSON.stringify({
        apiVersion: 'workerlet/app-v3',
        entry: 'index.mjs',
      }),
      'utf8',
    );
    const port = await getFreePort();
    const stderrRef = { text: '' };
    const worker = probe ? path.join(dir, 'compiler-probe') : workerBin;
    if (probe) {
      fs.symlinkSync(path.resolve(workerBin), worker + '.worker');
      fs.writeFileSync(
        worker,
        `#!/bin/sh
if [ "$1" = "--compile-module" ]; then
  printf '%s\\n' "$@" > "$0.args"
  echo 'private-compiler-stderr' >&2
  exit 1
fi
exec "$0.worker" "$@"
`,
        { mode: 0o700 },
      );
    }
    const proc = spawn(
      hostBin,
      [
        '--worker',
        worker,
        '--app-dir',
        dir,
        '--listen',
        `127.0.0.1:${port}`,
        '--workers',
        String(workers),
        ...(probe?.sandbox === null ? [] : ['--strict-sandbox', probe?.sandbox ?? 'off']),
        ...modeArgs,
      ],
      { stdio: ['ignore', 'ignore', 'pipe'] },
    );
    proc.stderr.on('data', (chunk) => {
      stderrRef.text += chunk.toString('utf8');
    });
    try {
      const first = await waitForJson(`http://127.0.0.1:${port}/`, proc, stderrRef);
      if (mutateDiskWhileRunning) {
        // Truncate and overwrite index.mjs on disk while serving: sealed memfd /
        // unlinked RO inode / Win32 anonymous section must prevent SIGBUS and
        // keep Function.prototype.toString() 100% unchanged across all workers.
        fs.writeFileSync(entryPath, 'export default { fetch() { return new Response("x"); } };\n');
        for (let i = 0; i < 6; ++i) {
          const after = await (await fetch(`http://127.0.0.1:${port}/`)).json();
          assert.deepEqual(
            after,
            first,
            `worker response mutated after disk truncation (req ${i})`,
          );
        }
      }
      return first;
    } finally {
      if (proc.exitCode === null && proc.signalCode === null) {
        proc.kill('SIGTERM');
        await new Promise((resolve) => proc.once('exit', resolve));
      }
      if (probe) {
        const args = fs
          .readFileSync(worker + '.args', 'utf8')
          .trim()
          .split('\n');
        assert.equal(args.includes('--strict-sandbox'), probe.sandbox !== 'off');
        const warnings = stderrRef.text
          .split('\n')
          .filter((line) => line.includes('"stage":"bytecode_compile"'))
          .map((line) => JSON.parse(line));
        assert.equal(warnings.length, 1, stderrRef.text);
        assert.equal(warnings[0].level, 'warn');
        assert.equal(warnings[0].result, 'fallback');
        assert.ok(!stderrRef.text.includes('private-compiler-stderr'));
      }
    }
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
}

const raw = await runHostCase(['--artifact-mode', 'source'], 1, false);
const autoSingle = await runHostCase(['--artifact-mode', 'auto'], 1, true);
const multiDefault = await runHostCase([], 2, true);

assert.deepEqual(autoSingle, raw, '--artifact-mode auto must match raw source byte-for-byte');
assert.deepEqual(
  multiDefault,
  raw,
  '--workers 2 default cache must match raw source byte-for-byte',
);
assert.equal(autoSingle.isExplicitClass, true);
assert.equal(autoSingle.isDefaultClass, true);
assert.ok(
  autoSingle.stackLoc[0].includes(':16:'),
  `expected exact line :16: in stack, got ${JSON.stringify(autoSingle.stackLoc)}`,
);

if (process.platform === 'linux') {
  for (const sandbox of [null, 'on', 'off']) {
    const response = await runHostCase([], 2, false, { sandbox });
    assert.deepEqual(response, raw, 'compiler failure must preserve the source response');
  }

  // Managed Host (--mode managed is Linux-only): verify bundle.cache.qjsb sidecar creation
  // (with untouched bundle.bin), clean crash-recovery reload from sidecar, and graceful
  // raw-source fallback when tampered.
  const tmpRoot = fs.mkdtempSync(path.join(os.tmpdir(), 'workerlet-lbc-managed-'));
  try {
    const appsRoot = path.join(tmpRoot, 'apps');
    const appDir = path.join(appsRoot, 'cacheapp');
    const verDir = path.join(appDir, 'v1');
    const stateRoot = path.join(tmpRoot, 'state');
    const secretsRoot = path.join(tmpRoot, 'secrets');
    const runRoot = path.join(tmpRoot, 'run');
    const adminSock = path.join(runRoot, 'admin.sock');
    for (const d of [tmpRoot, appsRoot, appDir, verDir, stateRoot, secretsRoot, runRoot]) {
      if (!fs.existsSync(d)) fs.mkdirSync(d, { mode: 0o700 });
      fs.chmodSync(d, 0o700);
    }
    fs.writeFileSync(path.join(verDir, 'index.mjs'), APP_SOURCE, 'utf8');
    fs.writeFileSync(
      path.join(verDir, 'workerlet.json'),
      JSON.stringify({
        apiVersion: 'workerlet/app-v3',
        entry: 'index.mjs',
        pool: {
          minReady: 1,
          maxWorkers: 2,
          idleTimeout: '60s',
          queueRequests: 16,
          queueTimeout: '5s',
        },
        request: { timeout: '10s', maxInflight: 16 },
      }),
      'utf8',
    );
    const port = await getFreePort();
    const hostConfig = path.join(tmpRoot, 'host.json');
    fs.writeFileSync(
      hostConfig,
      JSON.stringify({
        apiVersion: 'workerlet/host-v2',
        paths: {
          applications: appsRoot,
          state: stateRoot,
          secrets: path.join(secretsRoot, '{application}'),
        },
        admin: { unix: adminSock },
        isolation: { mode: 'strict', required: [] },
        capacity: {
          workersTotal: 4,
          channelsTotal: 64,
          maxChannelMessageSize: '1MiB',
          channelIdleTimeout: '30s',
        },
        maximums: {
          pool: {
            minReady: 2,
            maxWorkers: 2,
            idleTimeout: '10m',
            queueRequests: 16,
            queueTimeout: '10s',
          },
          request: { timeout: '10s', maxInflight: 16 },
        },
        listeners: [
          {
            name: 'public',
            tcp: `127.0.0.1:${port}`,
            publicOrigin: `http://127.0.0.1:${port}`,
            routing: { mode: 'path' },
            limits: { channels: 32, streamIdleTimeout: '30s', writeTimeout: '10s' },
          },
        ],
      }),
      'utf8',
    );

    const startManaged = async () => {
      if (fs.existsSync(adminSock)) fs.rmSync(adminSock, { force: true });
      const stderrRef = { text: '' };
      const proc = spawn(
        hostBin,
        ['--mode', 'managed', '--host-config', hostConfig, '--worker', workerBin],
        { stdio: ['ignore', 'pipe', 'pipe'] },
      );
      proc.stdout.on('data', (d) => {
        stderrRef.text += d.toString('utf8');
      });
      proc.stderr.on('data', (d) => {
        stderrRef.text += d.toString('utf8');
      });
      const deadline = Date.now() + 15000;
      while (Date.now() < deadline) {
        if (fs.existsSync(adminSock)) return { proc, stderrRef };
        if (proc.exitCode !== null) {
          throw new Error(`managed host exited (${proc.exitCode}): ${stderrRef.text}`);
        }
        await new Promise((r) => setTimeout(r, 30));
      }
      proc.kill('SIGKILL');
      throw new Error(`managed host admin socket timeout: ${stderrRef.text}`);
    };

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

    const listWorkerPids = (hostPid) => {
      if (process.platform !== 'linux') return [];
      try {
        const out = execFileSync('pgrep', ['-P', String(hostPid)], {
          encoding: 'utf8',
          stdio: ['ignore', 'pipe', 'ignore'],
        }).trim();
        return out
          .split(/\s+/)
          .map((s) => Number(s))
          .filter((n) => Number.isFinite(n) && n > 0);
      } catch {
        return [];
      }
    };

    const readProcMaps = (pid) => {
      try {
        return fs.readFileSync(`/proc/${pid}/maps`, 'utf8');
      } catch (err) {
        if (err && (err.code === 'ENOENT' || err.code === 'ESRCH')) {
          return null;
        }
        throw err;
      }
    };

    const workerHasSealedMemfdMap = (hostPid) => {
      if (process.platform !== 'linux') return null;
      const pids = listWorkerPids(hostPid);
      assert.ok(pids.length >= 1, `expected >= 1 worker child of managed host ${hostPid}`);
      return pids.some((pid) => {
        const maps = readProcMaps(pid);
        return (
          maps !== null &&
          maps
            .split('\n')
            .some((line) => line.includes(' r--s ') && line.includes('memfd:workerlet-source'))
        );
      });
    };

    const workerHasRawBundleBinMap = (hostPid) => {
      if (process.platform !== 'linux') return null;
      const pids = listWorkerPids(hostPid);
      return pids.some((pid) => {
        const maps = readProcMaps(pid);
        return (
          maps !== null &&
          maps.split('\n').some((line) => line.includes(' r--s ') && line.includes('/bundle.bin'))
        );
      });
    };

    const hostSealedMemfdCount = (hostPid) => {
      if (process.platform !== 'linux') return null;
      const fdDir = `/proc/${hostPid}/fd`;
      let count = 0;
      for (const entry of fs.readdirSync(fdDir)) {
        try {
          const target = fs.readlinkSync(path.join(fdDir, entry));
          if (target.includes('memfd:workerlet-source')) {
            count += 1;
          }
        } catch {
          // FD may close concurrently.
        }
      }
      return count;
    };

    // 1. Initial deploy -> WLBCAC02 bundle.cache.qjsb created, bundle.bin == APP_SOURCE,
    //    worker maps sealed memfd (NOT /bundle.bin), and survives on-disk bundle.bin truncation.
    let genDir = '';
    let sidecarPath = '';
    let hmacHost1 = Buffer.alloc(0);
    {
      const { proc, stderrRef } = await startManaged();
      try {
        const dep = await adminReq('POST', '/v1/deploy', { app: 'cacheapp', version: 'v1' });
        assert.equal(dep.status, 202, `managed deploy failed: ${JSON.stringify(dep)}`);
        const opDeadline = Date.now() + 20000;
        let state = '';
        while (Date.now() < opDeadline) {
          const st = await adminReq('GET', `/v1/operations/${dep.body.operationId}`);
          state = st.body?.state ?? '';
          if (state === 'active') break;
          assert.notEqual(
            state,
            'failed',
            `managed deploy op failed: ${JSON.stringify(st.body)} stderr=${stderrRef.text}`,
          );
          await new Promise((r) => setTimeout(r, 40));
        }
        assert.equal(state, 'active', 'managed deploy did not become active');

        const managedResp = await waitForJson(
          `http://127.0.0.1:${port}/@workerlet/cacheapp/`,
          proc,
          stderrRef,
        );
        assert.deepEqual(managedResp, raw, 'managed cached response must match raw source');

        const genRoot = path.join(stateRoot, 'apps', 'cacheapp', 'generations');
        const gens = fs.readdirSync(genRoot);
        assert.equal(gens.length, 1, `expected 1 committed generation, found ${gens}`);
        genDir = path.join(genRoot, gens[0]);
        const bundleBinPath = path.join(genDir, 'bundle.bin');
        const bundleBin = fs.readFileSync(bundleBinPath, 'utf8');
        assert.equal(bundleBin, APP_SOURCE, 'bundle.bin must remain untouched source (P2-2)');
        sidecarPath = path.join(genDir, 'bundle.cache.qjsb');
        assert.ok(fs.existsSync(sidecarPath), 'bundle.cache.qjsb sidecar must exist');
        const sidecarBuf = fs.readFileSync(sidecarPath);
        assert.equal(
          sidecarBuf.subarray(0, 8).toString('ascii'),
          'WLBCAC02',
          'sidecar magic must be WLBCAC02',
        );
        hmacHost1 = Buffer.from(sidecarBuf.subarray(152, 184));
        if (process.platform === 'linux') {
          assert.equal(
            workerHasSealedMemfdMap(proc.pid),
            true,
            'managed deploy worker must map sealed memfd:workerlet-source r--s',
          );
          assert.equal(
            workerHasRawBundleBinMap(proc.pid),
            false,
            'managed deploy worker must NOT map raw on-disk /bundle.bin (D8-BUG-1)',
          );
        }

        // D8-BUG-1: truncating or overwriting on-disk bundle.bin must NOT cause
        // SIGBUS or mutate Function.prototype.toString() in running workers.
        const savedBundle = fs.readFileSync(bundleBinPath);
        try {
          fs.truncateSync(bundleBinPath, 0);
          const afterTruncate = await waitForJson(
            `http://127.0.0.1:${port}/@workerlet/cacheapp/`,
            proc,
            stderrRef,
          );
          assert.deepEqual(
            afterTruncate,
            raw,
            'running worker must survive bundle.bin truncation without SIGBUS',
          );
          fs.writeFileSync(bundleBinPath, '/* mutated on disk */'.repeat(256));
          const afterOverwrite = await waitForJson(
            `http://127.0.0.1:${port}/@workerlet/cacheapp/`,
            proc,
            stderrRef,
          );
          assert.deepEqual(
            afterOverwrite,
            raw,
            'running worker must stay immune to in-place bundle.bin overwrite',
          );
        } finally {
          fs.writeFileSync(bundleBinPath, savedBundle);
        }
      } finally {
        proc.kill('SIGTERM');
        await new Promise((r) => proc.once('exit', r));
      }
    }

    // 2. Restart host -> fresh process-ephemeral RAM HMAC key invalidates prior
    //    sidecar; recovery automatically rebuilds WLBCAC02 with a new HMAC tag
    //    and serves from sealed memfd (D8-SEC-1 + D8-DOC-1).
    {
      const { proc, stderrRef } = await startManaged();
      try {
        const recovered = await waitForJson(
          `http://127.0.0.1:${port}/@workerlet/cacheapp/`,
          proc,
          stderrRef,
        );
        assert.deepEqual(recovered, raw, 'managed restart after recovery rebuild must match raw');
        const rebuiltBuf = fs.readFileSync(sidecarPath);
        assert.equal(
          rebuiltBuf.subarray(0, 8).toString('ascii'),
          'WLBCAC02',
          'rebuilt sidecar magic must be WLBCAC02',
        );
        const hmacHost2 = rebuiltBuf.subarray(152, 184);
        assert.equal(
          hmacHost2.equals(hmacHost1),
          false,
          'restarted Host must authenticate rebuilt sidecar with a fresh ephemeral RAM HMAC key',
        );
        if (process.platform === 'linux') {
          assert.equal(
            workerHasSealedMemfdMap(proc.pid),
            true,
            'managed restart worker must map sealed memfd:workerlet-source after recovery rebuild',
          );
        }
      } finally {
        proc.kill('SIGTERM');
        await new Promise((r) => proc.once('exit', r));
      }
    }

    // 3a. Offline tamper bundle.cache.qjsb (including recomputed SHA-256) ->
    //     restart host -> recovery rejects forged sidecar and rebuilds clean WLBCAC02.
    const forgeSidecar = () => {
      const bytes = Buffer.from(fs.readFileSync(sidecarPath));
      const nameLen = bytes.readUInt32LE(144);
      const payloadOff = 184 + nameLen;
      bytes[payloadOff] ^= 0xff;
      const forgedSha = crypto.createHash('sha256').update(bytes.subarray(payloadOff)).digest();
      forgedSha.copy(bytes, 112);
      fs.writeFileSync(sidecarPath, bytes);
    };
    {
      forgeSidecar();
      const { proc, stderrRef } = await startManaged();
      try {
        const recovered = await waitForJson(
          `http://127.0.0.1:${port}/@workerlet/cacheapp/`,
          proc,
          stderrRef,
        );
        assert.deepEqual(
          recovered,
          raw,
          'managed restart after offline sidecar forgery must rebuild cleanly',
        );
        if (process.platform === 'linux') {
          assert.equal(
            workerHasSealedMemfdMap(proc.pid),
            true,
            'managed restart after forgery must serve rebuilt sidecar via sealed memfd',
          );
        }
      } finally {
        proc.kill('SIGTERM');
        await new Promise((r) => proc.once('exit', r));
      }
    }

    // 3b. Read-only generation dir with forged bundle.cache.qjsb -> rebuild
    //     cannot overwrite, Host rejects forged WLBCAC02 HMAC and falls back
    //     cleanly to verified bundle.bin raw source (no sealed memfd map).
    if (
      process.platform === 'linux' &&
      typeof process.getuid === 'function' &&
      process.getuid() !== 0
    ) {
      forgeSidecar();
      fs.chmodSync(genDir, 0o500);
      try {
        const { proc, stderrRef } = await startManaged();
        try {
          const fallback = await waitForJson(
            `http://127.0.0.1:${port}/@workerlet/cacheapp/`,
            proc,
            stderrRef,
          );
          assert.deepEqual(
            fallback,
            raw,
            'read-only forged sidecar must fall back cleanly to raw source',
          );
          assert.equal(
            workerHasSealedMemfdMap(proc.pid),
            false,
            'forged unrebuildable sidecar must fall back to raw source (no sealed memfd map)',
          );
        } finally {
          proc.kill('SIGTERM');
          await new Promise((r) => proc.once('exit', r));
        }
      } finally {
        fs.chmodSync(genDir, 0o700);
      }
    }

    // 4. Scale-to-zero (minReady: 0) releases the generation's sealed memfd FD
    //    when idle and recreates it cleanly on next cold scale-up (D8-BUG-1).
    if (process.platform === 'linux') {
      const szVersionDir = path.join(appsRoot, 'cacheapp', 'v2');
      fs.mkdirSync(szVersionDir, { recursive: true });
      fs.writeFileSync(
        path.join(szVersionDir, 'workerlet.json'),
        JSON.stringify({
          apiVersion: 'workerlet/app-v3',
          entry: 'index.mjs',
          pool: {
            minReady: 0,
            maxWorkers: 2,
            idleTimeout: '1s',
            queueRequests: 16,
            queueTimeout: '5s',
          },
          request: { timeout: '10s', maxInflight: 16 },
        }),
      );
      fs.writeFileSync(path.join(szVersionDir, 'index.mjs'), APP_SOURCE);

      const { proc, stderrRef } = await startManaged();
      try {
        const dep = await adminReq('POST', '/v1/deploy', { app: 'cacheapp', version: 'v2' });
        assert.equal(dep.status, 202, `scale-to-zero deploy failed: ${JSON.stringify(dep)}`);
        const opDeadline = Date.now() + 20000;
        let state = '';
        while (Date.now() < opDeadline) {
          const st = await adminReq('GET', `/v1/operations/${dep.body.operationId}`);
          state = st.body?.state ?? '';
          if (state === 'active') break;
          assert.notEqual(
            state,
            'failed',
            `scale-to-zero deploy failed: ${JSON.stringify(st.body)} stderr=${stderrRef.text}`,
          );
          await new Promise((r) => setTimeout(r, 40));
        }
        assert.equal(state, 'active', 'scale-to-zero deploy did not become active');

        const firstResp = await waitForJson(
          `http://127.0.0.1:${port}/@workerlet/cacheapp/`,
          proc,
          stderrRef,
        );
        assert.deepEqual(firstResp, raw, 'scale-to-zero active response must match raw');
        assert.equal(
          workerHasSealedMemfdMap(proc.pid),
          true,
          'scale-to-zero active worker must map sealed memfd:workerlet-source',
        );

        // Wait for idle eviction back to 0 workers and verify Host holds 0 sealed memfds.
        const idleDeadline = Date.now() + 10000;
        while (Date.now() < idleDeadline) {
          if (listWorkerPids(proc.pid).length === 0 && hostSealedMemfdCount(proc.pid) === 0) {
            break;
          }
          await new Promise((r) => setTimeout(r, 100));
        }
        assert.equal(
          listWorkerPids(proc.pid).length,
          0,
          'minReady=0 app should idle-evict back to 0 workers',
        );
        assert.equal(
          hostSealedMemfdCount(proc.pid),
          0,
          'idle minReady=0 generation must release sealed memfd (0 persistent Host FDs)',
        );

        // Scale back up from 0 -> recreates sealed memfd cleanly.
        const secondResp = await waitForJson(
          `http://127.0.0.1:${port}/@workerlet/cacheapp/`,
          proc,
          stderrRef,
        );
        assert.deepEqual(secondResp, raw, 'scale-up from zero response must match raw');
        assert.equal(
          workerHasSealedMemfdMap(proc.pid),
          true,
          'scaled-up worker must map fresh sealed memfd:workerlet-source',
        );

        // Live tamper of bundle.cache.qjsb (with recomputed SHA-256) while Host
        // is running -> after idle eviction, next scale-up rejects the forged
        // sidecar via WLBCAC02 HMAC + CommittedBundleMeta and falls back to
        // verified bundle.bin raw source (works identically under root or non-root).
        const idleDeadline2 = Date.now() + 10000;
        while (Date.now() < idleDeadline2) {
          if (listWorkerPids(proc.pid).length === 0 && hostSealedMemfdCount(proc.pid) === 0) {
            break;
          }
          await new Promise((r) => setTimeout(r, 100));
        }
        assert.equal(listWorkerPids(proc.pid).length, 0, 'second idle eviction to 0 workers');
        const genRoot2 = path.join(stateRoot, 'apps', 'cacheapp', 'generations');
        for (const g of fs.readdirSync(genRoot2)) {
          const sc = path.join(genRoot2, g, 'bundle.cache.qjsb');
          if (fs.existsSync(sc)) {
            const b = Buffer.from(fs.readFileSync(sc));
            const nl = b.readUInt32LE(144);
            const po = 184 + nl;
            b[po] ^= 0xff;
            crypto.createHash('sha256').update(b.subarray(po)).digest().copy(b, 112);
            fs.writeFileSync(sc, b);
          }
        }
        const liveTamperResp = await waitForJson(
          `http://127.0.0.1:${port}/@workerlet/cacheapp/`,
          proc,
          stderrRef,
        );
        assert.deepEqual(
          liveTamperResp,
          raw,
          'live-forged sidecar on scale-up must fall back cleanly to verified bundle.bin',
        );
        assert.equal(
          workerHasSealedMemfdMap(proc.pid),
          false,
          'live-forged sidecar must NOT load via sealed memfd bytecode path',
        );
      } finally {
        proc.kill('SIGTERM');
        await new Promise((r) => proc.once('exit', r));
      }
    }

    // 5. NEW-P1-1: shared-generation v3 (identical >= 4 KiB content to v1) must
    //    adopt the committed generation's canonical sourceName from artifact.json
    //    and preserve bundle.cache.qjsb inode across shared deploy + idempotent redeploy.
    if (process.platform === 'linux') {
      const v3Dir = path.join(appsRoot, 'cacheapp', 'v3');
      fs.mkdirSync(v3Dir, { recursive: true });
      fs.writeFileSync(path.join(v3Dir, 'index.mjs'), APP_SOURCE, 'utf8');
      fs.writeFileSync(
        path.join(v3Dir, 'workerlet.json'),
        fs.readFileSync(path.join(verDir, 'workerlet.json'), 'utf8'),
        'utf8',
      );

      const { proc, stderrRef } = await startManaged();
      try {
        const waitDeployActive = async (version) => {
          const dep = await adminReq('POST', '/v1/deploy', { app: 'cacheapp', version });
          assert.equal(dep.status, 202, `deploy ${version} failed: ${JSON.stringify(dep)}`);
          const opDeadline = Date.now() + 20000;
          let state = '';
          while (Date.now() < opDeadline) {
            const st = await adminReq('GET', `/v1/operations/${dep.body.operationId}`);
            state = st.body?.state ?? '';
            if (state === 'active') break;
            assert.notEqual(
              state,
              'failed',
              `deploy ${version} failed: ${JSON.stringify(st.body)} stderr=${stderrRef.text}`,
            );
            await new Promise((r) => setTimeout(r, 40));
          }
          assert.equal(state, 'active', `deploy ${version} did not become active`);
        };

        // Activate v1 first so bundle.cache.qjsb is fresh under this Host process's HMAC key.
        await waitDeployActive('v1');
        const statBefore = fs.statSync(sidecarPath);
        const sidecarBefore = fs.readFileSync(sidecarPath);
        const nameLenBefore = sidecarBefore.readUInt32LE(144);
        const storedNameBefore = sidecarBefore.subarray(184, 184 + nameLenBefore).toString('utf8');
        assert.equal(
          storedNameBefore,
          'file://cacheapp/v1/index.mjs',
          'committed generation canonical sourceName must be v1',
        );

        // Deploy v3 with identical content -> shares v1's generation without thrashing sidecar.
        await waitDeployActive('v3');
        const statAfterShared = fs.statSync(sidecarPath);
        assert.equal(
          statAfterShared.ino,
          statBefore.ino,
          'shared-generation v3 deploy must preserve bundle.cache.qjsb inode (NEW-P1-1)',
        );
        const sharedResp = await waitForJson(
          `http://127.0.0.1:${port}/@workerlet/cacheapp/`,
          proc,
          stderrRef,
        );
        assert.deepEqual(sharedResp, raw, 'shared-generation v3 response must match raw');
        assert.equal(
          workerHasSealedMemfdMap(proc.pid),
          true,
          'shared-generation v3 worker must map sealed memfd:workerlet-source',
        );

        // Idempotent redeploy of v3 must also preserve bundle.cache.qjsb inode & canonical name.
        await waitDeployActive('v3');
        const statAfterIdempotent = fs.statSync(sidecarPath);
        assert.equal(
          statAfterIdempotent.ino,
          statBefore.ino,
          'idempotent v3 redeploy must preserve bundle.cache.qjsb inode (NEW-P1-1)',
        );
        const sidecarAfter = fs.readFileSync(sidecarPath);
        const nameLenAfter = sidecarAfter.readUInt32LE(144);
        const storedNameAfter = sidecarAfter.subarray(184, 184 + nameLenAfter).toString('utf8');
        assert.equal(
          storedNameAfter,
          'file://cacheapp/v1/index.mjs',
          'sidecar stored sourceName must remain canonical v1 across shared + idempotent deploys',
        );
      } finally {
        proc.kill('SIGTERM');
        await new Promise((r) => proc.once('exit', r));
      }
    }
  } finally {
    fs.rmSync(tmpRoot, { recursive: true, force: true });
  }
}

console.log('test_local_bytecode_cache_e2e: PASS');
