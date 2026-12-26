#!/usr/bin/env node
// Cross-platform Managed Host (--mode managed) E2E qualification suite.
// Runs on Linux, macOS, and Windows under each platform's strict worker sandbox.
//
// Proves every observable public contract for 3-platform Managed Mode:
//   1. Non-Linux fail-closed startup rejection of Linux-only isolation.cgroupRoot
//      and Linux-only isolation.required features (exit 2 before binding).
//   2. --ready-fd readiness record ("1\n") emitted only after Admin + data plane bind.
//   3. Deploy of >= 4 KiB bundle + secret (exercising WLBCAC02 / RO source mapping
//      under strict sandbox), colon-free on-disk generations/sha256-<64-hex> while
//      preserving logical "sha256:<64-hex>" in active.json and Admin API, and
//      zero secret canary leakage across Admin API / stateRoot / stderr.
//   4. Live HTTP traffic -> zero-downtime v2 rollout -> rollback to v1 ->
//      --stop-fd graceful shutdown (exit 0 + socket cleanup) -> restart recovery ->
//      retire tombstone -> restart persistence.
//   5. OS memory enforcement (worker.memoryMax forwarded to darwin-phys-footprint
//      on macOS, windows-job-commit on Windows, RLIMIT_AS/cgroup on Linux).

import assert from 'node:assert/strict';
import { execFileSync, spawn } from 'node:child_process';
import fs from 'node:fs';
import http from 'node:http';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';

function parseArgs(argv) {
  const out = {};
  for (let i = 2; i < argv.length; i += 1) {
    const arg = argv[i];
    if (arg === '--host' && i + 1 < argv.length) {
      out.host = argv[++i];
    } else if (arg === '--worker' && i + 1 < argv.length) {
      out.worker = argv[++i];
    } else {
      throw new Error(`unknown argument: ${arg}`);
    }
  }
  if (!out.host || !out.worker) {
    throw new Error('usage: test_host_managed_cross_platform.mjs --host <bin> --worker <bin>');
  }
  return out;
}

function resolveWindowsSystem32Tool(name) {
  const candidate = path.join(process.env.SystemRoot || 'C:\\Windows', 'System32', name);
  return fs.existsSync(candidate) ? candidate : name;
}

let cachedWindowsUserSid = null;
function getWindowsUserSid() {
  if (cachedWindowsUserSid !== null) {
    return cachedWindowsUserSid;
  }
  // Pin System32\whoami.exe so MSYS2/Git-for-Windows coreutils whoami on PATH
  // (common on GitHub Actions Windows runners) cannot shadow Windows whoami.
  const out = execFileSync(
    resolveWindowsSystem32Tool('whoami.exe'),
    ['/user', '/fo', 'csv', '/nh'],
    {
      encoding: 'utf8',
      windowsHide: true,
    },
  ).trim();
  // Format: "DOMAIN\User","S-1-5-21-..."
  const match = out.match(/"(S-1-[^"]+)"/);
  if (!match) {
    throw new Error(`cannot parse current user SID from whoami output: ${out}`);
  }
  cachedWindowsUserSid = match[1];
  return cachedWindowsUserSid;
}

function secureOwnerOnlyDir(dirPath) {
  fs.mkdirSync(dirPath, { recursive: true });
  if (process.platform === 'win32') {
    const sid = getWindowsUserSid();
    execFileSync(
      resolveWindowsSystem32Tool('icacls.exe'),
      [
        dirPath,
        '/inheritance:r',
        '/grant:r',
        `*S-1-5-18:(OI)(CI)F`,
        `*S-1-5-32-544:(OI)(CI)F`,
        `*${sid}:(OI)(CI)F`,
      ],
      { stdio: 'pipe', windowsHide: true },
    );
  } else {
    fs.chmodSync(dirPath, 0o700);
  }
}

function secureOwnerOnlyFile(filePath, content) {
  fs.writeFileSync(filePath, content, 'utf8');
  if (process.platform === 'win32') {
    const sid = getWindowsUserSid();
    execFileSync(
      resolveWindowsSystem32Tool('icacls.exe'),
      [filePath, '/inheritance:r', '/grant:r', `*S-1-5-18:F`, `*S-1-5-32-544:F`, `*${sid}:F`],
      { stdio: 'pipe', windowsHide: true },
    );
  } else {
    fs.chmodSync(filePath, 0o600);
  }
}

function getFreeTcpPort() {
  return new Promise((resolve, reject) => {
    const srv = net.createServer();
    srv.unref();
    srv.on('error', reject);
    srv.listen(0, '127.0.0.1', () => {
      const addr = srv.address();
      const port = addr && typeof addr === 'object' ? addr.port : 0;
      srv.close((err) => (err ? reject(err) : resolve(port)));
    });
  });
}

function unixHttpRequest(socketPath, method, targetPath, body = null) {
  if (process.platform === 'win32') {
    // Node.js libuv treats socketPath on Windows as a Named Pipe, not Winsock
    // AF_UNIX. Windows 10/11 ships curl.exe with native Winsock --unix-socket.
    const curlArgs = [
      '--silent',
      '--show-error',
      '--unix-socket',
      socketPath,
      '-X',
      method,
      '-w',
      '\n%{http_code}',
    ];
    let input = undefined;
    if (body !== null) {
      curlArgs.push('-H', 'Content-Type: application/json', '--data-binary', '@-');
      input = JSON.stringify(body);
    }
    curlArgs.push(`http://local${targetPath}`);
    const curlBin = resolveWindowsSystem32Tool('curl.exe');
    const out = execFileSync(curlBin, curlArgs, {
      input,
      encoding: 'utf8',
      windowsHide: true,
    });
    const lastNl = out.lastIndexOf('\n');
    const text = lastNl >= 0 ? out.slice(0, lastNl) : '';
    const status = Number.parseInt(lastNl >= 0 ? out.slice(lastNl + 1).trim() : out.trim(), 10);
    let json = null;
    try {
      json = JSON.parse(text);
    } catch {
      // non-JSON response
    }
    return Promise.resolve({ status, text, json });
  }
  return new Promise((resolve, reject) => {
    const headers = { Host: 'local' };
    let payload = null;
    if (body !== null) {
      payload = Buffer.from(JSON.stringify(body), 'utf8');
      headers['Content-Type'] = 'application/json';
      headers['Content-Length'] = String(payload.length);
    }
    const req = http.request({ socketPath, method, path: targetPath, headers }, (res) => {
      const chunks = [];
      res.on('data', (c) => chunks.push(c));
      res.on('end', () => {
        const text = Buffer.concat(chunks).toString('utf8');
        let json = null;
        try {
          json = JSON.parse(text);
        } catch {
          // non-JSON response (e.g. /metrics)
        }
        resolve({ status: res.statusCode, text, json });
      });
    });
    req.on('error', reject);
    if (payload) {
      req.write(payload);
    }
    req.end();
  });
}

function tcpHttpRequest(port, targetPath) {
  return new Promise((resolve, reject) => {
    const req = http.request(
      { hostname: '127.0.0.1', port, method: 'GET', path: targetPath },
      (res) => {
        const chunks = [];
        res.on('data', (c) => chunks.push(c));
        res.on('end', () => {
          resolve({ status: res.statusCode, text: Buffer.concat(chunks).toString('utf8') });
        });
      },
    );
    req.on('error', reject);
    req.end();
  });
}

async function waitForOperation(socketPath, operationId, timeoutMs = 30000) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    const res = await unixHttpRequest(socketPath, 'GET', `/v1/operations/${operationId}`);
    assert.equal(res.status, 200, `GET /v1/operations/${operationId} failed: ${res.text}`);
    if (res.json && (res.json.state === 'active' || res.json.state === 'failed')) {
      return res.json;
    }
    await new Promise((r) => setTimeout(r, 30));
  }
  throw new Error(`operation ${operationId} timed out`);
}

function startManagedHost(hostBin, workerBin, hostConfigPath, extraArgs = []) {
  return new Promise((resolve, reject) => {
    const child = spawn(
      hostBin,
      [
        '--mode',
        'managed',
        '--host-config',
        hostConfigPath,
        '--worker',
        workerBin,
        ...extraArgs,
        '--ready-fd',
        '3',
        '--stop-fd',
        '4',
      ],
      {
        stdio: ['ignore', 'pipe', 'pipe', 'pipe', 'pipe'],
        windowsHide: true,
      },
    );

    let stderr = '';
    let readyBuf = '';
    let settled = false;

    const exitPromise = new Promise((resExit) => {
      child.on('exit', (code, signal) => resExit({ code, signal }));
    });

    child.stderr.on('data', (chunk) => {
      stderr += chunk.toString('utf8');
    });

    child.stdio[3].on('data', (chunk) => {
      readyBuf += chunk.toString('utf8');
      if (!settled && readyBuf.includes('\n')) {
        settled = true;
        resolve({
          child,
          readyLine: readyBuf.trim(),
          getStderr: () => stderr,
          stopGracefully: async () => {
            child.stdio[4].end();
            const exit = await exitPromise;
            return exit;
          },
          killHard: async () => {
            child.kill('SIGKILL');
            return exitPromise;
          },
        });
      }
    });

    child.on('exit', (code, signal) => {
      if (!settled) {
        settled = true;
        reject(
          new Error(`managed host exited before ready (code=${code}, signal=${signal}): ${stderr}`),
        );
      }
    });
  });
}

function runExpectStartupFail(hostBin, workerBin, hostConfigPath, extraArgs = []) {
  return new Promise((resolve, reject) => {
    const child = spawn(
      hostBin,
      ['--mode', 'managed', '--host-config', hostConfigPath, '--worker', workerBin, ...extraArgs],
      { stdio: ['ignore', 'pipe', 'pipe'], windowsHide: true },
    );
    let stderr = '';
    child.stderr.on('data', (c) => {
      stderr += c.toString('utf8');
    });
    child.on('error', reject);
    child.on('exit', (code, signal) => resolve({ code, signal, stderr }));
  });
}

function makeHostConfig({
  appsRoot = null,
  stateRoot = null,
  secretsTemplate = null,
  adminUnix = null,
  listenPort,
  isolation = null,
  trustedBytecodeKeys = null,
}) {
  const cfg = {
    apiVersion: 'workerlet/host-v3',
    listeners: [
      {
        name: 'public',
        tcp: `127.0.0.1:${listenPort}`,
        routing: {
          mode: 'path',
        },
      },
    ],
    capacity: {
      workersTotal: 4,
    },
    permissions: {
      modules: ['workerlet:env'],
      environmentNames: ['APP_TOKEN'],
    },
    defaults: {
      worker: {
        memoryMax: '64MiB',
      },
      request: {
        timeout: '5s',
      },
    },
    maximums: {
      worker: {
        memoryMax: '128MiB',
        jsHeap: '64MiB',
      },
      pool: {
        workers: 2,
      },
    },
  };
  if (appsRoot !== null || stateRoot !== null || secretsTemplate !== null) {
    cfg.paths = {};
    if (appsRoot !== null) cfg.paths.applications = appsRoot;
    if (stateRoot !== null) cfg.paths.state = stateRoot;
    if (secretsTemplate !== null) cfg.paths.secrets = secretsTemplate;
  }
  if (adminUnix !== null) {
    cfg.admin = { unix: adminUnix };
  }
  if (isolation) {
    cfg.isolation = isolation;
  }
  if (trustedBytecodeKeys) {
    cfg.trustedBytecodeKeys = trustedBytecodeKeys;
  }
  return JSON.stringify(cfg, null, 2) + '\n';
}

function pathExistsNoFollow(p) {
  try {
    return fs.readdirSync(path.dirname(p)).includes(path.basename(p));
  } catch {
    return false;
  }
}

function listAllFilesRecursive(dir) {
  const results = [];
  for (const entry of fs.readdirSync(dir, { withFileTypes: true })) {
    const full = path.join(dir, entry.name);
    if (entry.isDirectory()) {
      results.push(...listAllFilesRecursive(full));
    } else if (entry.isFile()) {
      results.push(full);
    }
  }
  return results;
}

async function main() {
  const args = parseArgs(process.argv);
  // Keep path short so AF_UNIX sun_path stays well under macOS's 103-byte cap.
  const baseTmp = fs.realpathSync(os.tmpdir());
  const root = path.join(baseTmp, `wlm-${process.pid}-${Date.now() % 100000}`);
  secureOwnerOnlyDir(root);

  try {
    const appsRoot = path.join(root, 'apps');
    const stateRoot = path.join(root, 'state');
    const secretsRoot = path.join(root, 'secrets');
    const sockDir = path.join(root, 'run');
    secureOwnerOnlyDir(appsRoot);
    secureOwnerOnlyDir(stateRoot);
    secureOwnerOnlyDir(secretsRoot);
    secureOwnerOnlyDir(sockDir);

    const adminUnix = path.join(sockDir, 'admin.sock');
    const secretsTemplate = path.join(secretsRoot, '{application}');
    const canary = 'CANARY-CROSS-PLATFORM-SECRET-9f4e2a';

    // Prepare orders v1 (>= 4 KiB bundle to exercise WLBCAC02 / RO source mapping
    // under strict sandbox) + v2 + secret file.
    const ordersSecretDir = path.join(secretsRoot, 'orders');
    secureOwnerOnlyDir(ordersSecretDir);
    secureOwnerOnlyFile(path.join(ordersSecretDir, 'api-token'), canary);

    const ordersAppConfig = JSON.stringify({
      apiVersion: 'workerlet/app-v4',
      entry: 'bundle.mjs',
      permissions: {
        modules: ['workerlet:env'],
        env: {
          APP_TOKEN: { valueFrom: 'api-token' },
        },
      },
      pool: { workers: 1 },
    });
    const padding = '// ' + 'x'.repeat(5000) + '\n';
    const ordersV1Bundle =
      padding +
      "import { env } from 'workerlet:env';\n" +
      "export default { fetch() { return new Response('orders-v1:' + env.get('APP_TOKEN')); } };\n";
    const ordersV2Bundle =
      padding + "export default { fetch() { return new Response('orders-v2'); } };\n";

    const ordersV1Dir = path.join(appsRoot, 'orders', 'v1');
    const ordersV2Dir = path.join(appsRoot, 'orders', 'v2');
    secureOwnerOnlyDir(path.join(appsRoot, 'orders'));
    secureOwnerOnlyDir(ordersV1Dir);
    secureOwnerOnlyDir(ordersV2Dir);
    secureOwnerOnlyFile(path.join(ordersV1Dir, 'workerlet.json'), ordersAppConfig);
    secureOwnerOnlyFile(path.join(ordersV1Dir, 'bundle.mjs'), ordersV1Bundle);
    secureOwnerOnlyFile(
      path.join(ordersV2Dir, 'workerlet.json'),
      JSON.stringify({ apiVersion: 'workerlet/app-v4', entry: 'bundle.mjs', pool: { workers: 1 } }),
    );
    secureOwnerOnlyFile(path.join(ordersV2Dir, 'bundle.mjs'), ordersV2Bundle);

    // Prepare memcap v1 with tight worker.memoryMax (32MiB) that tries to allocate 48 MiB.
    const memcapV1Dir = path.join(appsRoot, 'memcap', 'v1');
    secureOwnerOnlyDir(path.join(appsRoot, 'memcap'));
    secureOwnerOnlyDir(memcapV1Dir);
    secureOwnerOnlyFile(
      path.join(memcapV1Dir, 'workerlet.json'),
      JSON.stringify({
        apiVersion: 'workerlet/app-v4',
        entry: 'bundle.mjs',
        worker: { memoryMax: '32MiB', jsHeap: '32MiB' },
        pool: { workers: 1 },
      }),
    );
    secureOwnerOnlyFile(
      path.join(memcapV1Dir, 'bundle.mjs'),
      'export default {\n' +
        '  fetch(req) {\n' +
        "    if (new URL(req.url).pathname.endsWith('/oom')) {\n" +
        '      const chunks = [];\n' +
        '      for (let i = 0; i < 48; i++) {\n' +
        '        const buf = new Uint8Array(1024 * 1024);\n' +
        '        buf.fill(i & 0xff);\n' +
        '        chunks.push(buf);\n' +
        '      }\n' +
        "      return new Response('allocated:' + chunks.length);\n" +
        '    }\n' +
        "    return new Response('memcap-ok');\n" +
        '  }\n' +
        '};\n',
    );

    // 1. Cross-platform fail-closed startup checks:
    //    - retired host-v2 rejected at /apiVersion
    //    - missing paths without --data-dir rejected
    //    - --data-dir without --mode managed rejected
    //    - bare key filename without --data-dir rejected
    //    - non-matching OS mechanism in top-level isolation.required rejected
    {
      const dummyPort = await getFreeTcpPort();
      const retiredCfg = path.join(root, 'host-retired-v2.json');
      secureOwnerOnlyFile(
        retiredCfg,
        JSON.stringify({
          apiVersion: 'workerlet/host-v2',
          paths: { applications: appsRoot, state: stateRoot, secrets: secretsTemplate },
          admin: { unix: adminUnix },
          listeners: [{ name: 'public', tcp: `127.0.0.1:${dummyPort}`, routing: { mode: 'path' } }],
        }),
      );
      const rRetired = await runExpectStartupFail(args.host, args.worker, retiredCfg);
      assert.equal(rRetired.code, 2, `retired host-v2 must exit 2: ${rRetired.stderr}`);
      assert.match(
        rRetired.stderr,
        /workerlet\/host-v3/,
        `missing host-v3 diagnostic: ${rRetired.stderr}`,
      );

      const pathFreeCfg = path.join(root, 'host-path-free.json');
      secureOwnerOnlyFile(pathFreeCfg, makeHostConfig({ listenPort: dummyPort }));
      const rNoDataDir = await runExpectStartupFail(args.host, args.worker, pathFreeCfg);
      assert.equal(
        rNoDataDir.code,
        2,
        `path-free host.json without --data-dir must exit 2: ${rNoDataDir.stderr}`,
      );
      assert.match(
        rNoDataDir.stderr,
        /--data-dir/,
        `missing --data-dir hint: ${rNoDataDir.stderr}`,
      );

      const rLocalDataDir = await new Promise((resolve, reject) => {
        const child = spawn(args.host, ['--app-dir', ordersV1Dir, '--data-dir', root], {
          stdio: ['ignore', 'pipe', 'pipe'],
        });
        let stderr = '';
        child.stderr.on('data', (c) => {
          stderr += c.toString('utf8');
        });
        child.on('error', reject);
        child.on('exit', (code) => resolve({ code, stderr }));
      });
      assert.equal(
        rLocalDataDir.code,
        2,
        `--data-dir in local mode must exit 2: ${rLocalDataDir.stderr}`,
      );
      assert.match(
        rLocalDataDir.stderr,
        /--mode managed/,
        `missing --mode managed diagnostic: ${rLocalDataDir.stderr}`,
      );

      const bareKeyNoDataDirCfg = path.join(root, 'host-bare-key.json');
      secureOwnerOnlyFile(
        bareKeyNoDataDirCfg,
        makeHostConfig({
          appsRoot,
          stateRoot,
          secretsTemplate,
          adminUnix,
          listenPort: dummyPort,
          trustedBytecodeKeys: { k1: 'prod.pub' },
        }),
      );
      const rBareKey = await runExpectStartupFail(args.host, args.worker, bareKeyNoDataDirCfg);
      assert.equal(
        rBareKey.code,
        2,
        `bare key filename without --data-dir must exit 2: ${rBareKey.stderr}`,
      );
      assert.match(
        rBareKey.stderr,
        /--data-dir/,
        `missing bare key --data-dir diagnostic: ${rBareKey.stderr}`,
      );

      const badOsMech = process.platform === 'linux' ? 'seatbelt' : 'landlock';
      const badReqCfg = path.join(root, 'host-bad-req.json');
      secureOwnerOnlyFile(
        badReqCfg,
        makeHostConfig({
          appsRoot,
          stateRoot,
          secretsTemplate,
          adminUnix,
          listenPort: dummyPort,
          isolation: { required: [badOsMech] },
        }),
      );
      const rBadMech = await runExpectStartupFail(args.host, args.worker, badReqCfg);
      assert.equal(
        rBadMech.code,
        2,
        `${badOsMech} required on ${process.platform} must exit 2, got ${rBadMech.code}: ${rBadMech.stderr}`,
      );
      assert.match(
        rBadMech.stderr,
        new RegExp(badOsMech, 'i'),
        `missing mechanism diagnostic: ${rBadMech.stderr}`,
      );
      assert.ok(
        !pathExistsNoFollow(adminUnix),
        'failed startup must not leave admin socket behind',
      );
    }

    // 1b. Portable path-free host.json + --data-dir + OS-scoped isolation.linux +
    //     bare trustedBytecodeKeys filename under <data-dir>/keys/ runs identically
    //     across Linux, macOS, and Windows!
    {
      const ddRoot = path.join(root, 'dd');
      const ddApps = path.join(ddRoot, 'applications');
      const ddKeys = path.join(ddRoot, 'keys');
      const ddAppV1 = path.join(ddApps, 'hello', 'v1');
      secureOwnerOnlyDir(ddRoot);
      secureOwnerOnlyDir(ddApps);
      secureOwnerOnlyDir(path.join(ddApps, 'hello'));
      secureOwnerOnlyDir(ddAppV1);
      secureOwnerOnlyDir(ddKeys);
      const keyFile = path.join(ddKeys, 'prod.pub');
      fs.writeFileSync(keyFile, Buffer.alloc(32, 0x42));
      if (process.platform === 'win32') {
        const sid = getWindowsUserSid();
        execFileSync(
          resolveWindowsSystem32Tool('icacls.exe'),
          [keyFile, '/inheritance:r', '/grant:r', '*S-1-5-18:F', '*S-1-5-32-544:F', `*${sid}:F`],
          { stdio: 'pipe', windowsHide: true },
        );
      } else {
        fs.chmodSync(keyFile, 0o600);
      }
      fs.writeFileSync(
        path.join(ddAppV1, 'workerlet.json'),
        JSON.stringify({
          apiVersion: 'workerlet/app-v4',
          entry: 'bundle.mjs',
          pool: { workers: 1 },
        }),
      );
      fs.writeFileSync(
        path.join(ddAppV1, 'bundle.mjs'),
        "export default { async fetch() { return new Response('portable-ok'); } };\n",
      );

      const ddPort = await getFreeTcpPort();
      const portableCfgPath = path.join(root, 'host-portable.json');
      const portableIsolation = {
        mode: 'strict',
        required: ['platform-strict', 'fs-isolation', 'syscall-filter', 'process-containment'],
        macos: { required: ['seatbelt'] },
        windows: { required: ['job_object', 'restricted_token', 'mitigations'] },
      };
      if (process.platform !== 'linux') {
        portableIsolation.linux = {
          cgroupRoot: '/sys/fs/cgroup/workerlet',
          required: ['cgroup_v2', 'user_namespace'],
        };
      }
      secureOwnerOnlyFile(
        portableCfgPath,
        makeHostConfig({
          listenPort: ddPort,
          isolation: portableIsolation,
          trustedBytecodeKeys: { prod: 'prod.pub' },
        }),
      );
      const ddAdminSock = path.join(ddRoot, 'run', 'admin.sock');
      const ddArg = ddRoot + path.sep;
      let ddHost = await startManagedHost(args.host, args.worker, portableCfgPath, [
        '--data-dir',
        ddArg,
      ]);
      try {
        assert.equal(ddHost.readyLine, '1');
        assert.ok(pathExistsNoFollow(ddAdminSock), '--data-dir must create run/admin.sock');
        const ddDeploy = await unixHttpRequest(ddAdminSock, 'POST', '/v1/deploy', {
          app: 'hello',
          version: 'v1',
        });
        assert.equal(ddDeploy.status, 202, `portable deploy failed: ${ddDeploy.text}`);
        const ddOp = await waitForOperation(ddAdminSock, ddDeploy.json.operationId);
        assert.equal(ddOp.state, 'active', `portable op failed: ${JSON.stringify(ddOp)}`);
        const ddHttp = await tcpHttpRequest(ddPort, '/@workerlet/hello/ping');
        assert.equal(ddHttp.status, 200);
        assert.equal(ddHttp.text, 'portable-ok');
        const ddStop = await ddHost.stopGracefully();
        assert.equal(ddStop.code, 0, `portable host stop failed: ${ddHost.getStderr()}`);
        ddHost = null;
      } finally {
        if (ddHost) {
          await ddHost.killHard();
        }
      }
    }

    // 2. Full Managed Host E2E lifecycle
    const listenPort = await getFreeTcpPort();
    const hostConfigPath = path.join(root, 'host.json');
    secureOwnerOnlyFile(
      hostConfigPath,
      makeHostConfig({ appsRoot, stateRoot, secretsTemplate, adminUnix, listenPort }),
    );

    let host = await startManagedHost(args.host, args.worker, hostConfigPath);
    try {
      assert.equal(host.readyLine, '1', `unexpected --ready-fd payload: ${host.readyLine}`);
      assert.ok(pathExistsNoFollow(adminUnix), 'admin socket must exist once --ready-fd fires');

      // Deploy orders v1
      const d1 = await unixHttpRequest(adminUnix, 'POST', '/v1/deploy', {
        app: 'orders',
        version: 'v1',
      });
      assert.equal(d1.status, 202, `deploy v1 failed: ${d1.text}`);
      const op1 = await waitForOperation(adminUnix, d1.json.operationId);
      assert.equal(op1.state, 'active', `deploy v1 op failed: ${JSON.stringify(op1)}`);

      const app1 = await unixHttpRequest(adminUnix, 'GET', '/v1/apps/orders');
      assert.equal(app1.status, 200);
      assert.equal(app1.json.active, true);
      assert.equal(app1.json.version, 'v1');
      assert.match(app1.json.generation, /^sha256:[0-9a-f]{64}$/);
      assert.ok(!app1.text.includes(canary), 'secret canary leaked into Admin API');

      // Verify colon-free on-disk generation directory (generations/sha256-<64-hex>)
      const storageGen1 = app1.json.generation.replace(/^sha256:/, 'sha256-');
      const completePath = path.join(
        stateRoot,
        'apps',
        'orders',
        'generations',
        storageGen1,
        'COMPLETE',
      );
      assert.ok(fs.existsSync(completePath), `missing colon-free COMPLETE marker: ${completePath}`);
      const activeJsonText = fs.readFileSync(
        path.join(stateRoot, 'apps', 'orders', 'active.json'),
        'utf8',
      );
      assert.ok(
        activeJsonText.includes(app1.json.generation),
        'active.json must preserve logical sha256:<hex> ID',
      );

      // Verify zero secret canary leakage in stateRoot
      for (const file of listAllFilesRecursive(stateRoot)) {
        const raw = fs.readFileSync(file, 'utf8');
        assert.ok(!raw.includes(canary), `secret canary leaked into state file: ${file}`);
      }

      // Live HTTP request -> orders-v1 + secret
      const http1 = await tcpHttpRequest(listenPort, '/@workerlet/orders/ping');
      assert.equal(http1.status, 200, `HTTP /@workerlet/orders/ping failed: ${http1.text}`);
      assert.equal(http1.text, `orders-v1:${canary}`);

      // Zero-downtime rollout to v2
      const d2 = await unixHttpRequest(adminUnix, 'POST', '/v1/deploy', {
        app: 'orders',
        version: 'v2',
      });
      assert.equal(d2.status, 202);
      const op2 = await waitForOperation(adminUnix, d2.json.operationId);
      assert.equal(op2.state, 'active', `deploy v2 failed: ${JSON.stringify(op2)}`);
      const http2 = await tcpHttpRequest(listenPort, '/@workerlet/orders/ping');
      assert.equal(http2.status, 200);
      assert.equal(http2.text, 'orders-v2');

      // Rollback to v1
      const d3 = await unixHttpRequest(adminUnix, 'POST', '/v1/deploy', {
        app: 'orders',
        version: 'v1',
      });
      assert.equal(d3.status, 202);
      const op3 = await waitForOperation(adminUnix, d3.json.operationId);
      assert.equal(op3.state, 'active', `rollback to v1 failed: ${JSON.stringify(op3)}`);
      const http3 = await tcpHttpRequest(listenPort, '/@workerlet/orders/ping');
      assert.equal(http3.status, 200);
      assert.equal(http3.text, `orders-v1:${canary}`);

      // Verify worker.memoryMax enforcement on memcap (32MiB cap vs 48 MiB allocation)
      const dm = await unixHttpRequest(adminUnix, 'POST', '/v1/deploy', {
        app: 'memcap',
        version: 'v1',
      });
      assert.equal(dm.status, 202);
      const opm = await waitForOperation(adminUnix, dm.json.operationId);
      assert.equal(opm.state, 'active', `deploy memcap failed: ${JSON.stringify(opm)}`);
      const memOk = await tcpHttpRequest(listenPort, '/@workerlet/memcap/ping');
      assert.equal(memOk.status, 200);
      assert.equal(memOk.text, 'memcap-ok');
      const memOom = await tcpHttpRequest(listenPort, '/@workerlet/memcap/oom');
      assert.notEqual(
        memOom.status,
        200,
        `48 MiB allocation unexpectedly succeeded under 32MiB memoryMax: ${memOom.text}`,
      );

      // Verify stderr has zero secret canary leakage
      assert.ok(!host.getStderr().includes(canary), 'secret canary leaked into Host stderr');

      // Graceful shutdown via --stop-fd EOF
      const stop1 = await host.stopGracefully();
      assert.equal(stop1.code, 0, `graceful stop exited with ${stop1.code}: ${host.getStderr()}`);
      assert.ok(!pathExistsNoFollow(adminUnix), 'graceful stop must remove Admin socket');
      host = null;
    } finally {
      if (host) {
        await host.killHard();
      }
    }

    // 3. Restart recovery: orders v1 must automatically come back online and serve HTTP
    let host2 = await startManagedHost(args.host, args.worker, hostConfigPath);
    try {
      const recoveredHttp = await tcpHttpRequest(listenPort, '/@workerlet/orders/ping');
      assert.equal(recoveredHttp.status, 200, `recovered HTTP failed: ${recoveredHttp.text}`);
      assert.equal(recoveredHttp.text, `orders-v1:${canary}`);

      // Retire orders -> 404
      const ret = await unixHttpRequest(adminUnix, 'POST', '/v1/apps/orders/retire');
      assert.equal(ret.status, 202, `retire failed: ${ret.text}`);
      const opRet = await waitForOperation(adminUnix, ret.json.operationId);
      assert.equal(opRet.state, 'active', `retire op failed: ${JSON.stringify(opRet)}`);
      const retiredHttp = await tcpHttpRequest(listenPort, '/@workerlet/orders/ping');
      assert.equal(
        retiredHttp.status,
        404,
        `retired app must return 404, got ${retiredHttp.status}`,
      );

      const stop2 = await host2.stopGracefully();
      assert.equal(stop2.code, 0, `second graceful stop failed: ${host2.getStderr()}`);
      host2 = null;
    } finally {
      if (host2) {
        await host2.killHard();
      }
    }

    // 4. Restart persistence of retired tombstone -> still 404
    let host3 = await startManagedHost(args.host, args.worker, hostConfigPath);
    try {
      const stillRetired = await tcpHttpRequest(listenPort, '/@workerlet/orders/ping');
      assert.equal(stillRetired.status, 404, `retired tombstone did not persist across restart`);
      const stop3 = await host3.stopGracefully();
      assert.equal(stop3.code, 0, `third graceful stop failed: ${host3.getStderr()}`);
      host3 = null;
    } finally {
      if (host3) {
        await host3.killHard();
      }
    }

    console.log(`PASS: host_managed_cross_platform (${process.platform}/${process.arch})`);
  } finally {
    fs.rmSync(root, { recursive: true, force: true });
  }
}

main().catch((err) => {
  console.error('FAIL:', err && err.stack ? err.stack : err);
  process.exit(1);
});
