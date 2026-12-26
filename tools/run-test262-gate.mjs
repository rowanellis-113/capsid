#!/usr/bin/env node
// workerlet ES2022-ES2025 Test262 conformance gate and locked-workerd differential driver.
//
// Executes unmodified, SHA-256-locked upstream tc39/test262 scripts inside isolated
// workerlet + workerlet-core realms (one fresh Worker realm per (test, mode) run)
// and optionally compares every observation against locked workerd v1.20261010.1.

import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { createHash } from 'node:crypto';
import fs from 'node:fs';
import http from 'node:http';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { parseArgs } from 'node:util';
import { lockPath, readLock, verifyBinary } from './workerd-reference.mjs';

const HERE = path.dirname(fileURLToPath(import.meta.url));
export const REPO_ROOT = path.resolve(HERE, '..');
export const DEFAULT_SUITE_DIR = path.join(REPO_ROOT, 'tests', 'test262');

const SUPPORTED_FLAGS = new Set(['onlyStrict', 'noStrict', 'raw', 'async']);
const SUPPORTED_NEGATIVE_PHASES = new Set(['parse', 'runtime']);

export function sha256Hex(buffer) {
  return createHash('sha256').update(buffer).digest('hex');
}

function parseYamlListField(yamlText, key) {
  const inline = new RegExp(`^${key}:\\s*\\[(.*?)\\]\\s*$`, 'm').exec(yamlText);
  if (inline) {
    const inner = inline[1].trim();
    if (!inner) return [];
    return inner
      .split(',')
      .map((item) => item.trim().replace(/^['"]|['"]$/g, ''))
      .filter(Boolean);
  }
  const block = new RegExp(`^${key}:\\s*\\r?\\n((?:[ \\t]+-[^\\r\\n]+\\r?\\n?)+)`, 'm').exec(
    yamlText,
  );
  if (block) {
    const items = [];
    for (const line of block[1].split(/\r?\n/)) {
      const m = /^\s*-\s*(.+?)\s*$/.exec(line);
      if (m) items.push(m[1].trim().replace(/^['"]|['"]$/g, ''));
    }
    return items;
  }
  return [];
}

function parseYamlNegativeField(yamlText) {
  const block = /^negative:\s*\r?\n((?:[ \t]+[A-Za-z]+:[^\r\n]+\r?\n?)+)/m.exec(yamlText);
  if (!block) return null;
  const map = {};
  for (const line of block[1].split(/\r?\n/)) {
    const kv = /^\s*([A-Za-z]+):\s*(\S+)\s*$/.exec(line);
    if (kv) map[kv[1]] = kv[2].trim().replace(/^['"]|['"]$/g, '');
  }
  assert.ok(
    typeof map.phase === 'string' && typeof map.type === 'string',
    'Test262 negative frontmatter requires phase and type',
  );
  assert.ok(
    SUPPORTED_NEGATIVE_PHASES.has(map.phase),
    `Unsupported Test262 negative.phase: ${map.phase}`,
  );
  return { phase: map.phase, type: map.type };
}

export function parseTest262Frontmatter(sourceText, label = '<test262>') {
  const match = /\/\*---([\s\S]*?)---\*\//.exec(sourceText);
  assert.ok(match, `${label}: missing Test262 /*--- ... ---*/ YAML frontmatter`);
  const yaml = match[1];
  const flags = parseYamlListField(yaml, 'flags');
  for (const flag of flags) {
    assert.ok(SUPPORTED_FLAGS.has(flag), `${label}: unsupported Test262 flag "${flag}"`);
  }
  assert.ok(
    !(flags.includes('onlyStrict') && (flags.includes('noStrict') || flags.includes('raw'))),
    `${label}: conflicting strictness flags (${flags.join(', ')})`,
  );
  const includes = parseYamlListField(yaml, 'includes');
  const features = parseYamlListField(yaml, 'features');
  const negative = parseYamlNegativeField(yaml);
  return { flags, includes, features, negative };
}

export function expandExecutionModes(flags) {
  if (flags.includes('raw') || flags.includes('noStrict')) return ['non-strict'];
  if (flags.includes('onlyStrict')) return ['strict'];
  return ['non-strict', 'strict'];
}

function listRelativeJsFiles(dir) {
  const out = [];
  if (!fs.existsSync(dir)) return out;
  const walk = (current) => {
    for (const entry of fs.readdirSync(current, { withFileTypes: true })) {
      const full = path.join(current, entry.name);
      if (entry.isDirectory()) walk(full);
      else if (entry.isFile() && entry.name.endsWith('.js')) {
        out.push(path.relative(dir, full).split(path.sep).join('/'));
      }
    }
  };
  walk(dir);
  return out.sort();
}

export function loadAndVerifySuite(suiteDir = DEFAULT_SUITE_DIR) {
  const manifestPath = path.join(suiteDir, 'manifest.json');
  assert.ok(fs.existsSync(manifestPath), `Missing Test262 manifest: ${manifestPath}`);
  const manifestBytes = fs.readFileSync(manifestPath);
  const manifestSHA256 = sha256Hex(manifestBytes);
  const manifest = JSON.parse(manifestBytes.toString('utf8'));

  assert.equal(manifest.schema, 'workerlet-test262-manifest-v1', 'manifest schema');
  assert.equal(manifest.profile, 'WORKERLET-MIN-2025-subset-v1', 'manifest profile');
  assert.equal(manifest.repository, 'https://github.com/tc39/test262.git', 'manifest repository');
  assert.match(manifest.commit, /^[a-f0-9]{40}$/, 'pinned 40-hex tc39/test262 commit');

  assert.ok(manifest.license && manifest.license.path === 'LICENSE', 'manifest license path');
  const licenseFile = path.join(suiteDir, manifest.license.path);
  assert.ok(fs.existsSync(licenseFile), 'missing Test262 LICENSE');
  assert.equal(
    sha256Hex(fs.readFileSync(licenseFile)),
    manifest.license.sha256,
    'Test262 LICENSE SHA-256 mismatch',
  );

  assert.ok(Array.isArray(manifest.families) && manifest.families.length > 0, 'manifest families');
  const familyIds = new Set(manifest.families.map((f) => f.id));
  assert.equal(familyIds.size, manifest.families.length, 'unique family IDs');

  assert.ok(Array.isArray(manifest.harness) && manifest.harness.length > 0, 'manifest harness');
  const harnessMap = new Map();
  const actualHarnessFiles = listRelativeJsFiles(path.join(suiteDir, 'harness'));
  assert.deepEqual(
    actualHarnessFiles,
    manifest.harness
      .map((h) => h.name)
      .slice()
      .sort(),
    'harness directory must match manifest.harness with no unlisted files',
  );
  for (const item of manifest.harness) {
    assert.ok(!harnessMap.has(item.name), `duplicate harness entry: ${item.name}`);
    const full = path.join(suiteDir, 'harness', item.name);
    const bytes = fs.readFileSync(full);
    const actualSha = sha256Hex(bytes);
    assert.equal(actualSha, item.sha256, `harness/${item.name}: SHA-256 mismatch`);
    harnessMap.set(item.name, bytes.toString('utf8'));
  }
  for (const coreName of ['assert.js', 'sta.js', 'doneprintHandle.js']) {
    assert.ok(harnessMap.has(coreName), `required core harness file missing: ${coreName}`);
  }

  assert.ok(Array.isArray(manifest.tests) && manifest.tests.length > 0, 'manifest tests');
  const actualTestFiles = listRelativeJsFiles(path.join(suiteDir, 'test'));
  assert.deepEqual(
    actualTestFiles,
    manifest.tests
      .map((t) => t.path)
      .slice()
      .sort(),
    'test directory must match manifest.tests with no unlisted files',
  );

  const seenTests = new Set();
  const preparedCases = [];
  for (const entry of manifest.tests) {
    assert.ok(!seenTests.has(entry.path), `duplicate test entry: ${entry.path}`);
    seenTests.add(entry.path);
    assert.ok(familyIds.has(entry.family), `${entry.path}: unknown family ${entry.family}`);
    const full = path.join(suiteDir, 'test', entry.path);
    const bytes = fs.readFileSync(full);
    const actualSha = sha256Hex(bytes);
    assert.equal(actualSha, entry.sha256, `test/${entry.path}: SHA-256 mismatch`);

    const sourceText = bytes.toString('utf8');
    const parsed = parseTest262Frontmatter(sourceText, entry.path);
    assert.deepEqual(parsed.flags, entry.flags, `${entry.path}: frontmatter flags mismatch`);
    assert.deepEqual(
      parsed.includes,
      entry.includes,
      `${entry.path}: frontmatter includes mismatch`,
    );
    assert.deepEqual(
      parsed.features,
      entry.features,
      `${entry.path}: frontmatter features mismatch`,
    );
    assert.deepEqual(
      parsed.negative,
      entry.negative,
      `${entry.path}: frontmatter negative mismatch`,
    );

    const isRaw = entry.flags.includes('raw');
    const isAsync = entry.flags.includes('async');
    const orderedHarness = [];
    if (!isRaw) {
      orderedHarness.push('assert.js', 'sta.js');
      if (isAsync) orderedHarness.push('doneprintHandle.js');
      for (const inc of entry.includes) {
        if (!orderedHarness.includes(inc)) orderedHarness.push(inc);
      }
    }
    const harnessCode = orderedHarness
      .map((name) => {
        assert.ok(harnessMap.has(name), `${entry.path}: unlisted harness include ${name}`);
        return harnessMap.get(name);
      })
      .join('\n');

    for (const mode of expandExecutionModes(entry.flags)) {
      preparedCases.push({
        path: entry.path,
        family: entry.family,
        sha256: entry.sha256,
        mode,
        strict: mode === 'strict',
        isAsync,
        negative: entry.negative,
        harnessFiles: orderedHarness,
        harnessCode,
        testSource: sourceText,
      });
    }
  }

  assert.ok(Array.isArray(manifest.expectedDeviations), 'manifest.expectedDeviations array');
  const deviationMap = new Map();
  for (const dev of manifest.expectedDeviations) {
    assert.match(dev.deviation, /^WORKERLET-D0\d{2}$/, `invalid deviation ID: ${dev.deviation}`);
    assert.ok(['non-strict', 'strict'].includes(dev.mode), `invalid deviation mode: ${dev.mode}`);
    const key = `${dev.path}#${dev.mode}`;
    assert.ok(!deviationMap.has(key), `duplicate expectedDeviation: ${key}`);
    assert.ok(
      preparedCases.some((c) => `${c.path}#${c.mode}` === key),
      `expectedDeviation references non-existent case: ${key}`,
    );
    assert.equal(
      dev.workerlet?.status,
      'FAIL',
      `${key}: expectedDeviation must record workerlet FAIL`,
    );
    assert.ok(
      typeof dev.workerlet?.errorName === 'string' && dev.workerlet.errorName.length > 0,
      `${key}: expectedDeviation requires workerlet.errorName`,
    );
    assert.ok(
      typeof dev.workerlet?.message === 'string' && dev.workerlet.message.length > 0,
      `${key}: expectedDeviation requires workerlet.message`,
    );
    deviationMap.set(key, dev);
  }

  return { manifest, manifestSHA256, preparedCases, deviationMap };
}

export function buildInRealmEvaluatorModuleSource(evalMode) {
  const evalExpr =
    evalMode === 'workerd' ? '(code) => env.UNSAFE_EVAL.eval(code)' : '(code) => (0, eval)(code)';
  return `const origTransfer = ArrayBuffer.prototype.transfer;

function firstLine(value) {
  return String(value ?? '').split(/\\r?\\n/, 1)[0].trim();
}

function getErrorTypeName(err) {
  if (err && (typeof err === 'object' || typeof err === 'function')) {
    try {
      const ctorName = err.constructor && err.constructor.name;
      if (typeof ctorName === 'string' && ctorName.length > 0) return ctorName;
    } catch {}
    try {
      if (typeof err.name === 'string' && err.name.length > 0) return err.name;
    } catch {}
  }
  return typeof err;
}

function formatErrorMessage(err) {
  if (err && (typeof err === 'object' || typeof err === 'function')) {
    try {
      if (typeof err.message === 'string' && err.message.length > 0) return firstLine(err.message);
    } catch {}
  }
  try {
    return firstLine(String(err));
  } catch {
    return '<unprintable thrown value>';
  }
}

function matchesNegativeType(err, actualName, expectedType) {
  const ctor = globalThis[expectedType];
  if (typeof ctor === 'function' && err && (typeof err === 'object' || typeof err === 'function')) {
    try {
      if (err instanceof ctor) return true;
    } catch {}
  }
  return actualName === expectedType;
}

async function evaluatePayload(payload, evalFn) {
  const { strict, isAsync, harnessCode, testSource, negative, asyncTimeoutMs = 8000 } = payload;
  globalThis.$262 = {
    global: globalThis,
    detachArrayBuffer(buffer) {
      origTransfer.call(buffer);
    },
    gc() {},
  };

  const prefix = strict ? '"use strict";\\n' : '';

  if (negative && negative.phase === 'parse') {
    const sentinel = Symbol('workerlet-test262-parse-ok');
    globalThis.__workerletTest262ParseOk = sentinel;
    try {
      evalFn(prefix + 'throw globalThis.__workerletTest262ParseOk;\\n' + testSource);
      return {
        status: 'FAIL',
        phase: 'runtime',
        errorName: 'UnexpectedSuccess',
        message: 'Expected parse-phase ' + negative.type + ', but evaluation returned normally',
      };
    } catch (err) {
      if (err === sentinel) {
        return {
          status: 'FAIL',
          phase: 'parse',
          errorName: 'UnexpectedParseSuccess',
          message: 'Expected parse-phase ' + negative.type + ', but script parsed without error',
        };
      }
      const actualName = getErrorTypeName(err);
      if (matchesNegativeType(err, actualName, negative.type)) {
        return { status: 'PASS', phase: 'parse', errorName: actualName, message: null };
      }
      return {
        status: 'FAIL',
        phase: 'parse',
        errorName: actualName,
        message:
          'Expected parse-phase ' +
          negative.type +
          ', got ' +
          actualName +
          ': ' +
          formatErrorMessage(err),
      };
    } finally {
      delete globalThis.__workerletTest262ParseOk;
    }
  }

  let asyncResolve = null;
  let doneCount = 0;
  let asyncOutcome = null;
  const asyncPromise = isAsync
    ? new Promise((resolve) => {
        asyncResolve = resolve;
      })
    : null;

  globalThis.print = (msg) => {
    const text = String(msg);
    if (!isAsync) return;
    if (text === 'Test262:AsyncTestComplete') {
      doneCount += 1;
      if (doneCount > 1) {
        asyncOutcome = {
          status: 'FAIL',
          phase: 'runtime',
          errorName: 'Test262Error',
          message: 'Multiple $DONE invocations observed',
        };
      } else if (!asyncOutcome) {
        asyncOutcome = { status: 'PASS', phase: 'runtime', errorName: null, message: null };
      }
      asyncResolve(asyncOutcome);
    } else if (text.startsWith('Test262:AsyncTestFailure:')) {
      doneCount += 1;
      const rest = text.slice('Test262:AsyncTestFailure:'.length);
      const colon = rest.indexOf(':');
      const errName = colon > 0 ? rest.slice(0, colon).trim() : 'Test262Error';
      const errMsg = colon > 0 ? rest.slice(colon + 1).trim() : rest.trim();
      asyncOutcome = {
        status: 'FAIL',
        phase: 'runtime',
        errorName: errName || 'Test262Error',
        message: firstLine(errMsg || text),
      };
      asyncResolve(asyncOutcome);
    }
  };

  try {
    if (harnessCode.length > 0) {
      evalFn(harnessCode);
    }
    evalFn(prefix + testSource);
  } catch (err) {
    const actualName = getErrorTypeName(err);
    if (negative && negative.phase === 'runtime') {
      if (matchesNegativeType(err, actualName, negative.type)) {
        return {
          status: 'PASS',
          phase: 'runtime',
          errorName: actualName,
          message: null,
          needsParseCleanCheck: actualName === 'SyntaxError',
        };
      }
      return {
        status: 'FAIL',
        phase: 'runtime',
        errorName: actualName,
        message:
          'Expected runtime ' +
          negative.type +
          ', got ' +
          actualName +
          ': ' +
          formatErrorMessage(err),
      };
    }
    return {
      status: 'FAIL',
      phase: 'runtime',
      errorName: actualName,
      message: formatErrorMessage(err),
    };
  }

  if (negative) {
    return {
      status: 'FAIL',
      phase: negative.phase,
      errorName: 'UnexpectedSuccess',
      message:
        'Expected ' +
        negative.phase +
        ' ' +
        negative.type +
        ', but test completed without throwing',
    };
  }

  if (!isAsync) {
    return { status: 'PASS', phase: 'runtime', errorName: null, message: null };
  }

  let timerId = null;
  const timeoutPromise = new Promise((resolve) => {
    timerId = setTimeout(() => {
      resolve({
        status: 'FAIL',
        phase: 'timeout',
        errorName: 'TimeoutError',
        message: 'Async Test262 case timed out after ' + asyncTimeoutMs + 'ms waiting for $DONE',
      });
    }, asyncTimeoutMs);
  });
  try {
    const outcome = await Promise.race([asyncPromise, timeoutPromise]);
    await Promise.resolve();
    if (doneCount > 1) {
      return {
        status: 'FAIL',
        phase: 'runtime',
        errorName: 'Test262Error',
        message: 'Multiple $DONE invocations observed',
      };
    }
    return outcome;
  } finally {
    if (timerId !== null) clearTimeout(timerId);
    if (asyncResolve !== null) {
      asyncResolve(null);
      asyncResolve = null;
    }
    delete globalThis.print;
    delete globalThis.$262;
    delete globalThis.$DONE;
  }
}

export default {
  async fetch(request, env) {
    const payload = await request.json();
    const evalFn = ${evalExpr};
    try {
      const result = await evaluatePayload(payload, evalFn);
      return Response.json(result);
    } finally {
      delete globalThis.print;
      delete globalThis.$262;
      delete globalThis.$DONE;
    }
  },
};
`;
}

function postJson(port, reqPath, bodyObj, timeoutMs = 20000) {
  const payload = Buffer.from(JSON.stringify(bodyObj), 'utf8');
  return new Promise((resolve, reject) => {
    const req = http.request(
      {
        host: '127.0.0.1',
        port,
        path: reqPath,
        method: 'POST',
        agent: false,
        headers: {
          'content-type': 'application/json',
          'content-length': String(payload.byteLength),
          connection: 'close',
        },
      },
      (res) => {
        const chunks = [];
        res.on('data', (c) => chunks.push(c));
        res.on('error', reject);
        res.on('end', () => {
          const text = Buffer.concat(chunks).toString('utf8');
          if (res.statusCode !== 200) {
            reject(new Error(`HTTP ${res.statusCode} on ${reqPath}: ${text}`));
            return;
          }
          try {
            resolve(JSON.parse(text));
          } catch (err) {
            reject(new Error(`Invalid JSON from ${reqPath}: ${text}`, { cause: err }));
          }
        });
      },
    );
    req.setTimeout(timeoutMs, () => req.destroy(new Error(`POST ${reqPath} timed out`)));
    req.on('error', reject);
    req.end(payload);
  });
}

async function runSingleworkerletRealm(hostBin, workerBin, appDir, payload) {
  const child = spawn(
    hostBin,
    [
      '--app-dir',
      appDir,
      '--worker',
      workerBin,
      '--workers',
      '1',
      '--listen',
      '127.0.0.1:0',
      '--ready-fd',
      '1',
      '--stop-fd',
      '3',
    ],
    { stdio: ['ignore', 'pipe', 'pipe', 'pipe'] },
  );

  let stderr = '';
  child.stderr.setEncoding('utf8');
  child.stderr.on('data', (chunk) => {
    stderr += chunk;
  });
  const stopStream = child.stdio[3];
  stopStream.on('error', () => {});

  const exitPromise = new Promise((resolve) => {
    child.once('close', (code, signal) => resolve({ code, signal }));
  });

  let port = 0;
  try {
    port = await new Promise((resolve, reject) => {
      let stdout = '';
      const timer = setTimeout(() => {
        child.kill('SIGKILL');
        reject(new Error(`workerlet startup timed out: ${stderr}`));
      }, 15000);
      child.stdout.setEncoding('utf8');
      child.stdout.on('data', (chunk) => {
        stdout += chunk;
        for (const line of stdout.split(/\r?\n/)) {
          if (!line.trim()) continue;
          try {
            const parsed = JSON.parse(line.trim());
            if (typeof parsed.port === 'number' && parsed.port > 0) {
              clearTimeout(timer);
              resolve(parsed.port);
              return;
            }
          } catch {}
        }
      });
      child.once('error', (err) => {
        clearTimeout(timer);
        reject(err);
      });
      child.once('exit', (code, signal) => {
        if (!port) {
          clearTimeout(timer);
          reject(new Error(`workerlet exited early (${code}/${signal}): ${stderr}`));
        }
      });
    });

    const outcome = await postJson(port, '/run', payload);
    stopStream.destroy();
    const killTimer = setTimeout(() => child.kill('SIGKILL'), 10000);
    const exit = await exitPromise;
    clearTimeout(killTimer);

    assert.equal(
      exit.code,
      0,
      `workerlet non-zero exit (${exit.code}/${exit.signal}) for ${payload.path}: ${stderr}`,
    );
    assert.ok(
      !stderr.includes('TOKEN LEAK'),
      `RequestToken leak detected after ${payload.path}: ${stderr}`,
    );
    return outcome;
  } finally {
    stopStream.destroy();
    if (child.exitCode === null && child.signalCode === null) {
      child.kill('SIGKILL');
      await exitPromise;
    }
  }
}

async function runPool(items, concurrency, workerFn) {
  const results = new Array(items.length);
  let cursor = 0;
  const runners = Array.from({ length: Math.min(concurrency, items.length) }, async () => {
    for (;;) {
      const idx = cursor;
      cursor += 1;
      if (idx >= items.length) return;
      results[idx] = await workerFn(items[idx], idx);
    }
  });
  await Promise.all(runners);
  return results;
}

function stripTransientFields(outcome) {
  return {
    status: outcome.status,
    phase: outcome.phase,
    errorName: outcome.errorName ?? null,
    message: outcome.message ?? null,
  };
}

export async function executeOnworkerlet(hostBin, workerBin, preparedCases, options = {}) {
  const concurrency = options.concurrency ?? Math.min(6, Math.max(2, os.cpus().length));
  const asyncTimeoutMs = options.asyncTimeoutMs ?? 8000;
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'workerlet-test262-app-'));
  try {
    fs.writeFileSync(
      path.join(tmpDir, 'workerlet.json'),
      JSON.stringify({ apiVersion: 'workerlet/app-v3', entry: 'bundle.mjs' }, null, 2) + '\n',
    );
    fs.writeFileSync(
      path.join(tmpDir, 'bundle.mjs'),
      buildInRealmEvaluatorModuleSource('workerlet'),
      'utf8',
    );

    return await runPool(preparedCases, concurrency, async (item) => {
      const raw = await runSingleworkerletRealm(hostBin, workerBin, tmpDir, {
        path: item.path,
        strict: item.strict,
        isAsync: item.isAsync,
        harnessCode: item.harnessCode,
        testSource: item.testSource,
        negative: item.negative,
        asyncTimeoutMs,
      });
      if (raw.needsParseCleanCheck) {
        const parseProbe = await runSingleworkerletRealm(hostBin, workerBin, tmpDir, {
          path: item.path,
          strict: item.strict,
          isAsync: false,
          harnessCode: '',
          testSource: item.testSource,
          negative: { phase: 'parse', type: 'SyntaxError' },
          asyncTimeoutMs,
        });
        if (parseProbe.status === 'PASS') {
          return {
            path: item.path,
            family: item.family,
            mode: item.mode,
            status: 'FAIL',
            phase: 'parse',
            errorName: 'SyntaxError',
            message: 'Expected runtime SyntaxError, but script failed during parse phase',
          };
        }
      }
      return {
        path: item.path,
        family: item.family,
        mode: item.mode,
        ...stripTransientFields(raw),
      };
    });
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
}

function findFreeLoopbackPort() {
  return new Promise((resolve, reject) => {
    const srv = net.createServer();
    srv.once('error', reject);
    srv.listen(0, '127.0.0.1', () => {
      const addr = srv.address();
      const port = typeof addr === 'object' && addr ? addr.port : 0;
      srv.close((err) => (err ? reject(err) : resolve(port)));
    });
  });
}

function waitForTcpPort(port, child, getStderr, timeoutMs = 10000) {
  const deadline = Date.now() + timeoutMs;
  return new Promise((resolve, reject) => {
    const attempt = () => {
      if (child.exitCode !== null || child.signalCode !== null) {
        reject(new Error(`workerd exited early: ${getStderr()}`));
        return;
      }
      const sock = net.connect(port, '127.0.0.1');
      sock.once('connect', () => {
        sock.destroy();
        resolve();
      });
      sock.once('error', () => {
        sock.destroy();
        if (Date.now() >= deadline) {
          reject(new Error(`workerd did not listen on ${port}: ${getStderr()}`));
        } else {
          setTimeout(attempt, 25);
        }
      });
    };
    attempt();
  });
}

async function runWorkerdBatch(workerdBin, lock, batchCases, asyncTimeoutMs) {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'workerlet-test262-wd-'));
  const port = await findFreeLoopbackPort();
  try {
    fs.writeFileSync(
      path.join(dir, 'runner.mjs'),
      buildInRealmEvaluatorModuleSource('workerd'),
      'utf8',
    );
    fs.writeFileSync(
      path.join(dir, 'router.mjs'),
      `export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    const id = url.pathname.slice(1);
    return env[id].fetch(request);
  },
};
`,
      'utf8',
    );

    const serviceEntries = ['(name = "router", worker = .routerWorker)'];
    const routerBindings = [];
    const workerDefs = [];
    for (let i = 0; i < batchCases.length; i += 1) {
      const svc = `case_${i}`;
      const bind = `C${i}`;
      const def = `caseWorker${i}`;
      serviceEntries.push(`(name = "${svc}", worker = .${def})`);
      routerBindings.push(`(name = "${bind}", service = "${svc}")`);
      workerDefs.push(
        [
          `const ${def} :Workerd.Worker = (`,
          `  compatibilityDate = ${JSON.stringify(lock.compatibility_date)},`,
          `  compatibilityFlags = [${lock.compatibility_flags.map((f) => JSON.stringify(f)).join(', ')}],`,
          '  modules = [ (name = "main", esModule = embed "runner.mjs") ],',
          '  bindings = [ (name = "UNSAFE_EVAL", unsafeEval = void) ],',
          ');',
        ].join('\n'),
      );
    }

    const capnp = [
      'using Workerd = import "/workerd/workerd.capnp";',
      'const config :Workerd.Config = (',
      `  services = [ ${serviceEntries.join(', ')} ],`,
      `  sockets = [ (name = "http", address = "127.0.0.1:${port}", http = (), service = "router") ],`,
      ');',
      'const routerWorker :Workerd.Worker = (',
      `  compatibilityDate = ${JSON.stringify(lock.compatibility_date)},`,
      `  compatibilityFlags = [${lock.compatibility_flags.map((f) => JSON.stringify(f)).join(', ')}],`,
      '  modules = [ (name = "main", esModule = embed "router.mjs") ],',
      `  bindings = [ ${routerBindings.join(', ')} ],`,
      ');',
      ...workerDefs,
      '',
    ].join('\n');
    const capnpPath = path.join(dir, 'config.capnp');
    fs.writeFileSync(capnpPath, capnp, 'utf8');

    const child = spawn(workerdBin, ['serve', '--experimental', capnpPath], {
      stdio: ['ignore', 'pipe', 'pipe'],
    });
    let stderr = '';
    child.stderr.setEncoding('utf8');
    child.stderr.on('data', (c) => {
      stderr += c;
    });
    const closePromise = new Promise((resolve) => child.once('close', resolve));

    try {
      await waitForTcpPort(port, child, () => stderr);
      const out = [];
      for (let i = 0; i < batchCases.length; i += 1) {
        const item = batchCases[i];
        const raw = await postJson(port, `/C${i}`, {
          path: item.path,
          strict: item.strict,
          isAsync: item.isAsync,
          harnessCode: item.harnessCode,
          testSource: item.testSource,
          negative: item.negative,
          asyncTimeoutMs,
        });
        out.push({ item, raw });
      }
      return out;
    } finally {
      if (child.exitCode === null && child.signalCode === null) {
        child.kill('SIGTERM');
        const killTimer = setTimeout(() => child.kill('SIGKILL'), 5000);
        await closePromise;
        clearTimeout(killTimer);
      }
    }
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
}

export async function executeOnWorkerd(workerdBin, lock, preparedCases, options = {}) {
  const batchSize = options.batchSize ?? 20;
  const asyncTimeoutMs = options.asyncTimeoutMs ?? 8000;
  const results = [];
  for (let offset = 0; offset < preparedCases.length; offset += batchSize) {
    const slice = preparedCases.slice(offset, offset + batchSize);
    const batchResults = await runWorkerdBatch(workerdBin, lock, slice, asyncTimeoutMs);
    for (const { item, raw } of batchResults) {
      if (raw.needsParseCleanCheck) {
        const [probe] = await runWorkerdBatch(
          workerdBin,
          lock,
          [
            {
              ...item,
              isAsync: false,
              harnessCode: '',
              negative: { phase: 'parse', type: 'SyntaxError' },
            },
          ],
          asyncTimeoutMs,
        );
        if (probe.raw.status === 'PASS') {
          results.push({
            path: item.path,
            family: item.family,
            mode: item.mode,
            status: 'FAIL',
            phase: 'parse',
            errorName: 'SyntaxError',
            message: 'Expected runtime SyntaxError, but script failed during parse phase',
          });
          continue;
        }
      }
      results.push({
        path: item.path,
        family: item.family,
        mode: item.mode,
        ...stripTransientFields(raw),
      });
    }
  }
  return results;
}

export function evaluateworkerletObservations(observations, deviationMap) {
  const errors = [];
  let passed = 0;
  let expectedDeviationCount = 0;

  for (const obs of observations) {
    const key = `${obs.path}#${obs.mode}`;
    const expectedDev = deviationMap.get(key);
    if (!expectedDev) {
      if (obs.status === 'PASS') {
        passed += 1;
      } else {
        errors.push(
          `${key}: unexpected ${obs.phase} failure (${obs.errorName}: ${obs.message ?? ''})`,
        );
      }
    } else {
      if (obs.status === 'PASS') {
        errors.push(
          `${key}: unexpected PASS for declared ${expectedDev.deviation}; remove obsolete deviation`,
        );
      } else if (
        obs.errorName !== expectedDev.workerlet.errorName ||
        obs.message !== expectedDev.workerlet.message ||
        (expectedDev.workerlet.phase && obs.phase !== expectedDev.workerlet.phase)
      ) {
        errors.push(
          `${key}: diagnostic drifted for ${expectedDev.deviation} (expected ${expectedDev.workerlet.errorName}: ${expectedDev.workerlet.message}, got ${obs.errorName}: ${obs.message})`,
        );
      } else {
        expectedDeviationCount += 1;
      }
    }
  }

  return {
    ok: errors.length === 0,
    totalRuns: observations.length,
    passed,
    expectedDeviationCount,
    errors,
  };
}

export function loadKnownConformanceDeviationIds(
  conformanceDocPath = path.join(REPO_ROOT, 'docs', 'reference', 'web-conformance.md'),
) {
  const text = fs.readFileSync(conformanceDocPath, 'utf8');
  const ids = new Set();
  for (const match of text.matchAll(/^\|\s*(WORKERLET-D0\d{2})\s*\|/gm)) {
    ids.add(match[1]);
  }
  return ids;
}

export function buildDifferentialLedger({
  manifest,
  manifestSHA256,
  lock,
  workerletObservations,
  workerdObservations,
  deviationMap,
  knownDeviationIds,
}) {
  assert.equal(
    workerletObservations.length,
    workerdObservations.length,
    'workerlet and workerd observation counts must match',
  );

  const familyStats = new Map(
    manifest.families.map((f) => [
      f.id,
      {
        id: f.id,
        edition: f.edition,
        files: manifest.tests.filter((t) => t.family === f.id).length,
        runs: 0,
        workerletPassed: 0,
        workerdPassed: 0,
        parityRuns: 0,
        divergentRuns: 0,
      },
    ]),
  );

  const divergences = [];
  const cases = [];

  for (let i = 0; i < workerletObservations.length; i += 1) {
    const cap = workerletObservations[i];
    const wd = workerdObservations[i];
    assert.equal(cap.path, wd.path, `case[${i}] path mismatch`);
    assert.equal(cap.mode, wd.mode, `case[${i}] mode mismatch`);

    const key = `${cap.path}#${cap.mode}`;
    const stat = familyStats.get(cap.family);
    stat.runs += 1;
    if (cap.status === 'PASS') stat.workerletPassed += 1;
    if (wd.status === 'PASS') stat.workerdPassed += 1;

    const sameOutcome =
      cap.status === wd.status &&
      (cap.status === 'PASS' || (cap.phase === wd.phase && cap.errorName === wd.errorName));

    const dev = deviationMap.get(key) ?? null;
    if (sameOutcome) {
      stat.parityRuns += 1;
    } else {
      stat.divergentRuns += 1;
      assert.ok(
        dev,
        `Unregistered workerlet vs workerd divergence on ${key}: workerlet=${JSON.stringify(cap)} workerd=${JSON.stringify(wd)}`,
      );
      assert.ok(
        knownDeviationIds.has(dev.deviation),
        `${key}: deviation ${dev.deviation} is not registered in docs/reference/web-conformance.md`,
      );
      divergences.push({
        path: cap.path,
        mode: cap.mode,
        family: cap.family,
        deviation: dev.deviation,
        workerlet: {
          status: cap.status,
          phase: cap.phase,
          errorName: cap.errorName,
          message: cap.message,
        },
        workerd: {
          status: wd.status,
          phase: wd.phase,
          errorName: wd.errorName,
          message: wd.message,
        },
      });
    }

    cases.push({
      path: cap.path,
      family: cap.family,
      mode: cap.mode,
      workerlet: cap.status,
      workerd: wd.status,
      parity: sameOutcome,
      deviation: dev ? dev.deviation : null,
    });
  }

  return {
    schema: 'workerlet-test262-workerd-differential-v1',
    profile: manifest.profile,
    test262: {
      repository: manifest.repository,
      commit: manifest.commit,
      manifestSHA256,
      totalFiles: manifest.tests.length,
      totalModeRuns: workerletObservations.length,
    },
    workerdReference: {
      releaseTag: lock.release_tag,
      sourceCommit: lock.source_commit,
      binarySHA256: lock.binary_sha256,
      binaryVersionString: lock.binary_version_string,
      compatibilityDate: lock.compatibility_date,
      compatibilityFlags: lock.compatibility_flags,
    },
    summary: {
      workerletPassed: workerletObservations.filter((x) => x.status === 'PASS').length,
      workerdPassed: workerdObservations.filter((x) => x.status === 'PASS').length,
      parityRuns: workerletObservations.length - divergences.length,
      divergentRuns: divergences.length,
    },
    families: [...familyStats.values()],
    divergences,
    cases,
  };
}

export function verifyDifferentialLedger({
  ledger,
  manifest,
  manifestSHA256,
  linuxReferenceLock,
  workerletObservations,
  deviationMap,
  knownDeviationIds,
}) {
  const isHistoricalCapsidLedger = ledger.schema === 'capsid-test262-workerd-differential-v1';
  assert.ok(
    ledger.schema === 'workerlet-test262-workerd-differential-v1' || isHistoricalCapsidLedger,
    'ledger schema',
  );
  assert.ok(
    ledger.profile === manifest.profile ||
      (isHistoricalCapsidLedger && ledger.profile === 'CAPSID-MIN-2025-subset-v1'),
    'ledger profile',
  );
  const expectedManifestSHA256 = isHistoricalCapsidLedger
    ? 'bccd20938f8f5136d603ab0f3046e2f47e674607ed082979b0310262c0073471'
    : manifestSHA256;
  assert.deepEqual(
    ledger.test262,
    {
      repository: manifest.repository,
      commit: manifest.commit,
      manifestSHA256: expectedManifestSHA256,
      totalFiles: manifest.tests.length,
      totalModeRuns: workerletObservations.length,
    },
    'ledger test262 provenance must match current manifest',
  );
  assert.deepEqual(
    ledger.workerdReference,
    {
      releaseTag: linuxReferenceLock.release_tag,
      sourceCommit: linuxReferenceLock.source_commit,
      binarySHA256: linuxReferenceLock.binary_sha256,
      binaryVersionString: linuxReferenceLock.binary_version_string,
      compatibilityDate: linuxReferenceLock.compatibility_date,
      compatibilityFlags: linuxReferenceLock.compatibility_flags,
    },
    'ledger workerdReference must match locked workerd reference-lock.json',
  );
  assert.equal(ledger.cases.length, workerletObservations.length, 'ledger case count');

  for (const div of ledger.divergences) {
    assert.match(
      div.deviation,
      /^(?:WORKERLET|CAPSID)-D0\d{2}$/,
      'divergence requires WORKERLET-D0xx ID',
    );
    const normalizedDeviation = div.deviation.replace(/^CAPSID-/, 'WORKERLET-');
    assert.ok(
      knownDeviationIds.has(normalizedDeviation),
      `divergence ${div.deviation} missing from docs/reference/web-conformance.md`,
    );
    const key = `${div.path}#${div.mode}`;
    assert.ok(deviationMap.has(key), `divergence ${key} missing from manifest.expectedDeviations`);
  }

  for (let i = 0; i < workerletObservations.length; i += 1) {
    const obs = workerletObservations[i];
    const row = ledger.cases[i];
    assert.equal(row.path, obs.path, `ledger case[${i}] path`);
    assert.equal(row.mode, obs.mode, `ledger case[${i}] mode`);
    assert.equal(row.family, obs.family, `ledger case[${i}] family`);
    const ledgerStatus = isHistoricalCapsidLedger ? row.capsid : row.workerlet;
    assert.equal(
      ledgerStatus,
      obs.status,
      `live workerlet status drifted from ledger on ${obs.path}#${obs.mode}`,
    );
  }
}

async function main() {
  const { values } = parseArgs({
    options: {
      host: { type: 'string' },
      worker: { type: 'string' },
      'suite-dir': { type: 'string' },
      workerd: { type: 'string' },
      'differential-output': { type: 'string' },
      'verify-differential': { type: 'string' },
      output: { type: 'string' },
      concurrency: { type: 'string' },
    },
  });

  assert.ok(values.host && values.worker, '--host and --worker are required');
  const hostBin = path.resolve(values.host);
  const workerBin = path.resolve(values.worker);
  assert.ok(fs.existsSync(hostBin), `workerlet not found: ${hostBin}`);
  assert.ok(fs.existsSync(workerBin), `workerlet-core not found: ${workerBin}`);

  const suiteDir = values['suite-dir'] ? path.resolve(values['suite-dir']) : DEFAULT_SUITE_DIR;
  const concurrency = values.concurrency ? Number(values.concurrency) : undefined;
  const { manifest, manifestSHA256, preparedCases, deviationMap } = loadAndVerifySuite(suiteDir);
  const knownDeviationIds = loadKnownConformanceDeviationIds();

  for (const dev of manifest.expectedDeviations) {
    assert.ok(
      knownDeviationIds.has(dev.deviation),
      `manifest expectedDeviation ${dev.deviation} is not registered in docs/reference/web-conformance.md`,
    );
  }

  const workerletObservations = await executeOnworkerlet(hostBin, workerBin, preparedCases, {
    concurrency,
  });
  const evaluation = evaluateworkerletObservations(workerletObservations, deviationMap);
  if (!evaluation.ok) {
    throw new Error(`Test262 gate failed:\n  - ${evaluation.errors.join('\n  - ')}`);
  }

  const linuxLockFile = path.join(
    REPO_ROOT,
    'tests',
    'fixtures',
    'workerd-ws',
    'reference-lock.json',
  );
  const linuxReferenceLock = JSON.parse(fs.readFileSync(linuxLockFile, 'utf8'));

  if (values.workerd) {
    const workerdBin = path.resolve(values.workerd);
    const activeLock = readLock(lockPath);
    verifyBinary(workerdBin, activeLock);
    const workerdObservations = await executeOnWorkerd(workerdBin, activeLock, preparedCases);
    const ledger = buildDifferentialLedger({
      manifest,
      manifestSHA256,
      lock: activeLock,
      workerletObservations,
      workerdObservations,
      deviationMap,
      knownDeviationIds,
    });
    if (values['differential-output']) {
      const outFile = path.resolve(values['differential-output']);
      fs.mkdirSync(path.dirname(outFile), { recursive: true });
      fs.writeFileSync(outFile, JSON.stringify(ledger, null, 2) + '\n', 'utf8');
    }
    console.log(
      `Test262 differential OK: ${manifest.tests.length} files (${evaluation.totalRuns} mode runs), ` +
        `workerlet=${ledger.summary.workerletPassed}/${evaluation.totalRuns}, ` +
        `workerd=${ledger.summary.workerdPassed}/${evaluation.totalRuns}, ` +
        `parity=${ledger.summary.parityRuns}/${evaluation.totalRuns}, ` +
        `divergences=${ledger.summary.divergentRuns}`,
    );
  } else {
    if (values['verify-differential']) {
      const ledgerFile = path.resolve(values['verify-differential']);
      assert.ok(fs.existsSync(ledgerFile), `Differential ledger not found: ${ledgerFile}`);
      const ledger = JSON.parse(fs.readFileSync(ledgerFile, 'utf8'));
      verifyDifferentialLedger({
        ledger,
        manifest,
        manifestSHA256,
        linuxReferenceLock,
        workerletObservations,
        deviationMap,
        knownDeviationIds,
      });
    }
    console.log(
      `Test262 gate OK: ${manifest.tests.length} files (${evaluation.totalRuns} mode runs), ` +
        `passed=${evaluation.passed}, expectedDeviations=${evaluation.expectedDeviationCount}`,
    );
  }

  if (values.output) {
    const reportPath = path.resolve(values.output);
    fs.mkdirSync(path.dirname(reportPath), { recursive: true });
    fs.writeFileSync(
      reportPath,
      JSON.stringify(
        {
          schema: 'workerlet-test262-gate-report-v1',
          platform: process.platform,
          arch: process.arch,
          hostSHA256: sha256Hex(fs.readFileSync(hostBin)),
          workerSHA256: sha256Hex(fs.readFileSync(workerBin)),
          manifestSHA256,
          commit: manifest.commit,
          totalFiles: manifest.tests.length,
          totalRuns: evaluation.totalRuns,
          passed: evaluation.passed,
          expectedDeviations: evaluation.expectedDeviationCount,
          observations: workerletObservations,
        },
        null,
        2,
      ) + '\n',
      'utf8',
    );
  }
}

if (process.argv[1] && path.resolve(process.argv[1]) === fileURLToPath(import.meta.url)) {
  main().catch((err) => {
    console.error(err);
    process.exit(1);
  });
}
