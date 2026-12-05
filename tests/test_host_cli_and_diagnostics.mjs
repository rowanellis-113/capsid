#!/usr/bin/env node
// Release CLI contract & resource-limit operator diagnostics test (v0.4.3 §3).
// Verifies:
//   1. capsid-host, capsid-worker, capsid-bytecode-compile --help/-h & --version/-V
//      exit 0 on stdout in an empty directory without starting listeners or workers.
//   2. Help lists local + managed invocations and platform availability; version
//      agrees with the expected package version; malformed option exits non-zero.
//   3. Resource-limit operator diagnostics (fields.resourceLimits) report configured
//      memoryMax, resolved jsHeap, active OS mechanism, applied OS limit (null when
//      unavailable, never 0), and fd enforcement status for both all-omitted and
//      explicit 512MiB/384MiB configurations.

import assert from 'node:assert/strict';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { spawn, spawnSync } from 'node:child_process';

function parseArgs(argv) {
  const out = { host: '', worker: '', compiler: '', expectedVersion: '' };
  for (let i = 2; i + 1 < argv.length; i += 2) {
    const k = argv[i];
    const v = argv[i + 1];
    if (k === '--host') out.host = v;
    else if (k === '--worker') out.worker = v;
    else if (k === '--compiler') out.compiler = v;
    else if (k === '--expected-version') out.expectedVersion = v;
    else throw new Error(`Unknown flag: ${k}`);
  }
  if (!out.host || !out.worker) {
    throw new Error('--host and --worker are required');
  }
  return out;
}

function runSync(bin, args, cwd) {
  const r = spawnSync(bin, args, { cwd, encoding: 'utf8', timeout: 10000 });
  assert.equal(r.error, undefined, `${bin} ${args.join(' ')} error: ${r.error}`);
  assert.equal(r.signal, null, `${bin} ${args.join(' ')} signal: ${r.signal}`);
  return { status: r.status, stdout: r.stdout || '', stderr: r.stderr || '' };
}

function startLocalHost(hostBin, workerBin, appDir, extraArgs = []) {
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
    let stdout = '';
    let stderr = '';
    let settled = false;
    const timer = setTimeout(() => {
      if (!settled) {
        settled = true;
        child.kill('SIGKILL');
        reject(new Error(`host startup timed out\nstdout=${stdout}\nstderr=${stderr}`));
      }
    }, 15000);

    const checkReady = () => {
      for (const line of stderr.split('\n')) {
        const trimmed = line.trim();
        if (!trimmed) continue;
        try {
          const obj = JSON.parse(trimmed);
          if (obj.event === 'startup' && obj.result === 'ok') {
            if (!settled) {
              settled = true;
              clearTimeout(timer);
              resolve({ ok: true, child, startupLog: obj, stdout, stderr });
            }
          }
        } catch {
          // ignore non-json
        }
      }
    };

    child.stdout.on('data', (d) => {
      stdout += d.toString('utf8');
    });
    child.stderr.on('data', (d) => {
      stderr += d.toString('utf8');
      checkReady();
    });
    child.on('exit', (code) => {
      if (!settled) {
        settled = true;
        clearTimeout(timer);
        resolve({ ok: false, code, stdout, stderr });
      }
    });
  });
}

async function stopChild(child) {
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

async function main() {
  const args = parseArgs(process.argv);
  const tmpRoot = fs.mkdtempSync(path.join(os.tmpdir(), 'capsid-cli-diag-'));
  const emptyDir = path.join(tmpRoot, 'empty');
  fs.mkdirSync(emptyDir);

  const report = {
    platform: process.platform,
    arch: process.arch,
    cli: {},
    diagnostics: {},
  };

  try {
    // 1. CLI --help and --version in an empty directory (exit 0 on stdout, empty stderr)
    for (const flag of ['--help', '-h']) {
      const r = runSync(args.host, [flag], emptyDir);
      assert.equal(r.status, 0, `capsid-host ${flag} must exit 0: stderr=${r.stderr}`);
      assert.equal(r.stderr, '', `capsid-host ${flag} stderr must be empty`);
      assert.match(r.stdout, /--app-dir/, 'help must show local --app-dir');
      assert.match(r.stdout, /--mode managed/, 'help must show managed invocation');
      assert.match(r.stdout, /Linux only/i, 'help must show managed platform availability');
      if (flag === '--help') report.cli.hostHelp = r;
    }

    for (const flag of ['--version', '-V']) {
      const r = runSync(args.host, [flag], emptyDir);
      assert.equal(r.status, 0, `capsid-host ${flag} must exit 0: stderr=${r.stderr}`);
      assert.equal(r.stderr, '', `capsid-host ${flag} stderr must be empty`);
      assert.match(r.stdout, /^capsid-host \d+\.\d+\.\d+/, `unexpected host version: ${r.stdout}`);
      if (args.expectedVersion) {
        assert.ok(
          r.stdout.includes(args.expectedVersion),
          `host version '${r.stdout.trim()}' does not contain '${args.expectedVersion}'`,
        );
      }
      if (flag === '--version') report.cli.hostVersion = r;
    }

    // Malformed startup option still fails with actionable JSON error on stderr
    const badHost = runSync(args.host, ['--unknown-option', '1'], emptyDir);
    assert.notEqual(badHost.status, 0, 'malformed option must exit non-zero');
    assert.match(badHost.stderr, /unknown argument: --unknown-option/);
    report.cli.hostMalformed = badHost;

    // Worker --help and --version
    const wHelp = runSync(args.worker, ['--help'], emptyDir);
    assert.equal(wHelp.status, 0, `capsid-worker --help failed: ${wHelp.stderr}`);
    assert.match(wHelp.stdout, /--ipc-fd/);
    const wVer = runSync(args.worker, ['--version'], emptyDir);
    assert.equal(wVer.status, 0, `capsid-worker --version failed: ${wVer.stderr}`);
    assert.match(wVer.stdout, /^capsid-worker \d+\.\d+\.\d+/);
    if (args.expectedVersion) assert.ok(wVer.stdout.includes(args.expectedVersion));
    report.cli.workerHelp = wHelp;
    report.cli.workerVersion = wVer;

    // Bytecode compiler --help and standalone --version
    if (args.compiler) {
      const cHelp = runSync(args.compiler, ['--help'], emptyDir);
      assert.equal(cHelp.status, 0, `capsid-bytecode-compile --help failed: ${cHelp.stderr}`);
      assert.match(cHelp.stdout, /--source-name/);
      const cVer = runSync(args.compiler, ['--version'], emptyDir);
      assert.equal(cVer.status, 0, `capsid-bytecode-compile --version failed: ${cVer.stderr}`);
      assert.match(cVer.stdout, /^capsid-bytecode-compile \d+\.\d+\.\d+/);
      if (args.expectedVersion) assert.ok(cVer.stdout.includes(args.expectedVersion));
      report.cli.compilerHelp = cHelp;
      report.cli.compilerVersion = cVer;
    }

    // Verify empty directory remained untouched (no listeners, no state files)
    assert.deepEqual(fs.readdirSync(emptyDir), [], 'CLI help/version must not create files');

    // 2. Resource-limit operator diagnostics: all-omitted defaults case
    const appDefault = path.join(tmpRoot, 'app-default');
    fs.mkdirSync(appDefault);
    fs.writeFileSync(
      path.join(appDefault, 'bundle.mjs'),
      'export default { fetch() { return new Response("ok"); } };\n',
    );
    fs.writeFileSync(
      path.join(appDefault, 'capsid.json'),
      JSON.stringify({ apiVersion: 'capsid/app-v2' }),
    );
    const resDefault = await startLocalHost(args.host, args.worker, appDefault);
    try {
      assert.equal(resDefault.ok, true, `default host startup failed: ${resDefault.stderr}`);
      const rl = resDefault.startupLog?.fields?.resourceLimits;
      assert.ok(
        rl && typeof rl === 'object',
        `missing fields.resourceLimits: ${resDefault.stderr}`,
      );
      assert.equal(rl.configuredMemoryMaxBytes, null, 'omitted memoryMax must report null, not 0');
      assert.equal(rl.resolvedJsHeapBytes, 64 * 1024 * 1024, 'default jsHeap must be 64 MiB');
      assert.equal(rl.fileDescriptorLimit, 64, 'default fd limit must be 64');

      if (process.platform === 'linux') {
        if (rl.osMemoryMechanism === 'rlimit-as') {
          assert.equal(rl.appliedOsMemoryLimitBytes, 256 * 1024 * 1024);
        } else {
          assert.equal(rl.osMemoryMechanism, 'unavailable');
          assert.equal(rl.appliedOsMemoryLimitBytes, null);
        }
        assert.equal(rl.fileDescriptorMechanism, 'rlimit-nofile');
        assert.equal(rl.fileDescriptorEnforced, true);
      } else if (process.platform === 'win32') {
        assert.equal(rl.osMemoryMechanism, 'windows-job-commit');
        assert.equal(rl.appliedOsMemoryLimitBytes, 256 * 1024 * 1024);
        assert.equal(rl.fileDescriptorMechanism, 'unavailable');
        assert.equal(rl.fileDescriptorEnforced, false);
      } else if (process.platform === 'darwin') {
        assert.equal(rl.osMemoryMechanism, 'unavailable');
        assert.equal(rl.appliedOsMemoryLimitBytes, null);
        assert.equal(rl.fileDescriptorMechanism, 'rlimit-nofile');
        assert.equal(rl.fileDescriptorEnforced, true);
      }
      report.diagnostics.allOmitted = rl;
    } finally {
      await stopChild(resDefault.child);
    }

    // 3. Resource-limit operator diagnostics: 512 MiB memoryMax / 384 MiB jsHeap case
    const app512 = path.join(tmpRoot, 'app-512-384');
    fs.mkdirSync(app512);
    fs.writeFileSync(
      path.join(app512, 'bundle.mjs'),
      'export default { fetch() { return new Response("ok-512"); } };\n',
    );
    fs.writeFileSync(
      path.join(app512, 'capsid.json'),
      JSON.stringify({
        apiVersion: 'capsid/app-v2',
        worker: { memoryMax: '512MiB', jsHeap: '384MiB' },
      }),
    );
    const res512 = await startLocalHost(args.host, args.worker, app512);
    try {
      if (process.platform === 'linux') {
        // Non-delegated local Linux: 384 MiB jsHeap exceeds 256 MiB RLIMIT_AS guard (unless sanitizer build).
        if (!res512.ok) {
          assert.match(res512.stderr, /402653184/, 'rejection must name resolved 384 MiB jsHeap');
          assert.match(res512.stderr, /268435456/, 'rejection must name active 256 MiB RLIMIT_AS');
          assert.match(
            res512.stderr,
            /536870912/,
            'rejection must name configured 512 MiB memoryMax',
          );
          assert.match(res512.stderr, /rlimit-as/, 'rejection must name active OS mechanism');
          report.diagnostics.case512_384 = { rejectedPreSpawn: true, stderr: res512.stderr.trim() };
        } else {
          // Sanitizer build where RLIMIT_AS is disabled
          const rl = res512.startupLog?.fields?.resourceLimits;
          assert.equal(rl.osMemoryMechanism, 'unavailable');
          assert.equal(rl.appliedOsMemoryLimitBytes, null);
          report.diagnostics.case512_384 = { startedSanitizer: true, resourceLimits: rl };
        }
      } else if (process.platform === 'win32') {
        assert.equal(res512.ok, true, `Windows 512/384 startup failed: ${res512.stderr}`);
        const rl = res512.startupLog?.fields?.resourceLimits;
        assert.equal(rl.configuredMemoryMaxBytes, 512 * 1024 * 1024);
        assert.equal(rl.resolvedJsHeapBytes, 384 * 1024 * 1024);
        assert.equal(rl.osMemoryMechanism, 'windows-job-commit');
        assert.equal(rl.appliedOsMemoryLimitBytes, 512 * 1024 * 1024);
        assert.equal(rl.fileDescriptorEnforced, false);
        report.diagnostics.case512_384 = { started: true, resourceLimits: rl };
      } else if (process.platform === 'darwin') {
        assert.equal(res512.ok, true, `macOS 512/384 startup failed: ${res512.stderr}`);
        const rl = res512.startupLog?.fields?.resourceLimits;
        assert.equal(rl.configuredMemoryMaxBytes, 512 * 1024 * 1024);
        assert.equal(rl.resolvedJsHeapBytes, 384 * 1024 * 1024);
        assert.equal(rl.osMemoryMechanism, 'unavailable');
        assert.equal(rl.appliedOsMemoryLimitBytes, null);
        assert.equal(rl.fileDescriptorEnforced, true);
        report.diagnostics.case512_384 = { started: true, resourceLimits: rl };
      }
    } finally {
      await stopChild(res512.child);
    }

    console.log(JSON.stringify({ ok: true, report }, null, 2));
  } finally {
    fs.rmSync(tmpRoot, { recursive: true, force: true });
  }
}

main().catch((err) => {
  console.error('FAIL:', err?.stack || err);
  process.exit(1);
});
