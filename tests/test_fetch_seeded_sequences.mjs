#!/usr/bin/env node
// Seeded Request & Headers sequence generator with shrinking and v0.4.2
// counterexample replay (v0.4.3 §4).
//
// Runs N fixed deterministic PRNG seeds (default 32) inside a real workerlet-core
// via workerlet. Each sequence generates construct, set, append, delete, copy,
// clone, and cache-mode-change steps and checks URL, public Request metadata,
// and ordered Headers entries after EVERY step against an independent model.
// On divergence, delta-shrinks the step list to the smallest failing replay.

import assert from 'node:assert/strict';
import fs from 'node:fs';
import http from 'node:http';
import os from 'node:os';
import path from 'node:path';
import { spawn } from 'node:child_process';

function parseArgs(argv) {
  const out = { host: '', worker: '', seeds: 32, steps: 24 };
  for (let i = 2; i + 1 < argv.length; i += 2) {
    const k = argv[i];
    const v = argv[i + 1];
    if (k === '--host') out.host = v;
    else if (k === '--worker') out.worker = v;
    else if (k === '--seeds') out.seeds = Number(v);
    else if (k === '--steps') out.steps = Number(v);
    else throw new Error(`Unknown flag: ${k}`);
  }
  if (!out.host || !out.worker) throw new Error('--host and --worker are required');
  return out;
}

function buildWorkerBundle() {
  return `
// Mulberry32 deterministic PRNG
function rng(seed) {
  let a = seed >>> 0;
  return function next() {
    a |= 0;
    a = (a + 0x6D2B79F5) | 0;
    let t = Math.imul(a ^ (a >>> 15), 1 | a);
    t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t;
    return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
  };
}

function pick(rand, arr) {
  return arr[Math.floor(rand() * arr.length)];
}

const URLS = [
  'https://example.test/items?sku=7',
  'https://example.test/items?_=client-value',
  'https://example.test/items?sku=7&_=keep-me&b=2',
  'https://example.test/plain',
];
const METHODS = ['GET', 'HEAD', 'POST', 'PUT', 'DELETE', 'post'];
const MODES = ['cors', 'same-origin', 'no-cors'];
const CACHES = ['default', 'no-store', 'reload', 'no-cache', 'force-cache', 'only-if-cached'];
const CREDS = ['omit', 'same-origin', 'include'];
const REDIRECTS = ['follow', 'manual'];
const REF_POLICIES = ['', 'no-referrer', 'origin', 'strict-origin', 'unsafe-url'];
const INTEGRITIES = ['', 'sha256-aaa', 'sha384-bbb'];
const HEADER_NAMES = ['accept', 'accept-language', 'content-language', 'content-type', 'x-note', 'x-trace'];
const HEADER_VALUES = {
  'accept': ['*/*', 'application/json'],
  'accept-language': ['en-US', 'fr-FR'],
  'content-language': ['en', 'de'],
  'content-type': ['text/plain', 'application/json', 'multipart/form-data'],
  'x-note': ['v1', 'v2'],
  'x-trace': ['t1', 't2'],
};

function isNoCorsSafeHeader(name, value) {
  const n = name.toLowerCase();
  if (value.length > 128) return false;
  if (n === 'accept') return !/[\\x00-\\x08\\x0a-\\x1f\\x7f"():<>?@[\\\\\\]{}]/.test(value);
  if (n === 'accept-language' || n === 'content-language') return /^[0-9A-Za-z *,\\-.;=]*$/.test(value);
  if (n === 'content-type') {
    if (/[\\x00-\\x08\\x0a-\\x1f\\x7f"():<>?@[\\\\\\]{}]/.test(value)) return false;
    const essence = value.split(';')[0].trim().toLowerCase();
    return essence === 'text/plain' || essence === 'multipart/form-data' || essence === 'application/x-www-form-urlencoded';
  }
  return false;
}

function isNoCorsDeletable(name) {
  const n = name.toLowerCase();
  return n === 'accept' || n === 'accept-language' || n === 'content-language' || n === 'content-type' || n === 'range';
}

function normMethod(m) {
  const u = m.toUpperCase();
  if (['DELETE', 'GET', 'HEAD', 'OPTIONS', 'POST', 'PUT'].includes(u)) return u;
  return m;
}

function modelCloneHeaders(entries) {
  return entries.map(([k, v]) => [k, v]);
}

function modelApplyHeader(entries, guard, op, name, value) {
  const k = name.toLowerCase();
  if (op === 'delete') {
    if (guard === 'request-no-cors' && !isNoCorsDeletable(k)) return entries;
    return entries.filter(([ek]) => ek !== k);
  }
  const existing = entries.find(([ek]) => ek === k);
  const candidateVal = op === 'append' && existing ? (existing[1] + ', ' + value) : value;
  if (guard === 'request-no-cors' && !isNoCorsSafeHeader(k, candidateVal)) {
    return entries;
  }
  const next = entries.filter(([ek]) => ek !== k);
  next.push([k, candidateVal]);
  next.sort((a, b) => (a[0] < b[0] ? -1 : a[0] > b[0] ? 1 : 0));
  return next;
}

function snapshotActual(req) {
  return {
    url: req.url,
    method: req.method,
    mode: req.mode,
    credentials: req.credentials,
    redirect: req.redirect,
    cache: req.cache,
    keepalive: req.keepalive,
    referrerPolicy: req.referrerPolicy,
    integrity: req.integrity,
    duplex: req.duplex,
    headers: Array.from(req.headers.entries()),
  };
}

function generateSteps(seed, count) {
  const rand = rng(seed);
  const steps = [];
  for (let i = 0; i < count; i++) {
    if (i === 0) {
      const mode = pick(rand, MODES);
      const method = mode === 'no-cors' ? pick(rand, ['GET', 'HEAD', 'POST', 'post']) : pick(rand, METHODS);
      let cache = pick(rand, CACHES);
      if (cache === 'only-if-cached' && mode !== 'same-origin') cache = 'no-cache';
      steps.push({
        op: 'construct',
        url: pick(rand, URLS),
        init: {
          method,
          mode,
          cache,
          credentials: pick(rand, CREDS),
          redirect: pick(rand, REDIRECTS),
          keepalive: rand() < 0.5,
          referrerPolicy: pick(rand, REF_POLICIES),
          integrity: pick(rand, INTEGRITIES),
          headers: [[pick(rand, HEADER_NAMES), 'init-v']],
        },
      });
      continue;
    }
    const r = rand();
    if (r < 0.25) {
      const name = pick(rand, HEADER_NAMES);
      steps.push({ op: 'set', name, value: pick(rand, HEADER_VALUES[name]) });
    } else if (r < 0.45) {
      const name = pick(rand, HEADER_NAMES);
      steps.push({ op: 'append', name, value: pick(rand, HEADER_VALUES[name]) });
    } else if (r < 0.60) {
      steps.push({ op: 'delete', name: pick(rand, HEADER_NAMES) });
    } else if (r < 0.78) {
      steps.push({ op: 'clone_and_mutate_source', mutateName: 'accept-language', mutateValue: 'ja-JP' });
    } else if (r < 0.90) {
      steps.push({ op: 'copy', cache: pick(rand, ['default', 'no-store', 'no-cache', 'reload', 'force-cache']) });
    } else {
      steps.push({ op: 'invalid_combo', kind: rand() < 0.5 ? 'only-if-cached-cors' : 'put-no-cors' });
    }
  }
  return steps;
}

function executeSteps(steps) {
  let req = null;
  let model = null;

  for (let i = 0; i < steps.length; i++) {
    const s = steps[i];
    if (s.op === 'construct') {
      req = new Request(s.url, s.init);
      const guard = s.init.mode === 'no-cors' ? 'request-no-cors' : 'request';
      let hdrs = [];
      for (const [k, v] of s.init.headers) {
        hdrs = modelApplyHeader(hdrs, guard, 'append', k, v);
      }
      model = {
        url: s.url,
        method: normMethod(s.init.method),
        mode: s.init.mode,
        credentials: s.init.credentials,
        redirect: s.init.redirect,
        cache: s.init.cache,
        keepalive: Boolean(s.init.keepalive),
        referrerPolicy: s.init.referrerPolicy,
        integrity: s.init.integrity,
        duplex: 'half',
        guard,
        headers: hdrs,
      };
    } else if (s.op === 'set' || s.op === 'append') {
      if (s.op === 'set') req.headers.set(s.name, s.value);
      else req.headers.append(s.name, s.value);
      model.headers = modelApplyHeader(model.headers, model.guard, s.op, s.name, s.value);
    } else if (s.op === 'delete') {
      req.headers.delete(s.name);
      model.headers = modelApplyHeader(model.headers, model.guard, 'delete', s.name, '');
    } else if (s.op === 'clone_and_mutate_source') {
      const cloned = req.clone();
      const clonedModelHeaders = modelCloneHeaders(model.headers);
      // Mutate source AFTER cloning: clone must remain completely isolated!
      req.headers.set(s.mutateName, s.mutateValue);
      const actualClone = snapshotActual(cloned);
      const expectedClone = { ...model, headers: clonedModelHeaders };
      delete expectedClone.guard;
      if (JSON.stringify(actualClone) !== JSON.stringify(expectedClone)) {
        return { ok: false, failedStep: i, op: s.op, actual: actualClone, expected: expectedClone };
      }
      // Continue with the cloned request as active
      req = cloned;
      model.headers = clonedModelHeaders;
    } else if (s.op === 'copy') {
      const copied = new Request(req, { cache: s.cache });
      const copiedHeaders = modelCloneHeaders(model.headers);
      // Mutate source after copying: copy must stay intact!
      req.headers.set('accept-language', 'zh-CN');
      req = copied;
      model = { ...model, cache: s.cache, headers: copiedHeaders };
    } else if (s.op === 'invalid_combo') {
      let threw = false;
      try {
        if (s.kind === 'only-if-cached-cors') {
          new Request(req.url, { cache: 'only-if-cached', mode: 'cors' });
        } else {
          new Request(req.url, { method: 'PUT', mode: 'no-cors' });
        }
      } catch (e) {
        threw = e instanceof TypeError;
      }
      if (!threw) {
        return { ok: false, failedStep: i, op: s.op, actual: 'no-throw', expected: 'TypeError' };
      }
    }

    const actual = snapshotActual(req);
    const expected = { ...model };
    delete expected.guard;
    if (JSON.stringify(actual) !== JSON.stringify(expected)) {
      return { ok: false, failedStep: i, op: s.op, actual, expected };
    }
  }
  return { ok: true, stepsExecuted: steps.length };
}

function shrink(steps) {
  let best = steps.slice();
  let changed = true;
  while (changed && best.length > 1) {
    changed = false;
    for (let i = 1; i < best.length; i++) {
      const candidate = best.slice(0, i).concat(best.slice(i + 1));
      if (!executeSteps(candidate).ok) {
        best = candidate;
        changed = true;
        break;
      }
    }
  }
  return best;
}

export default {
  async fetch(request) {
    const url = new URL(request.url);
    if (url.pathname === '/run') {
      const seeds = Number(url.searchParams.get('seeds') || '32');
      const stepsCount = Number(url.searchParams.get('steps') || '24');

      // Explicit v0.4.2 counterexample replay: single no-cache construction on ?sku=7 and ?_=client-value
      const counterexamples = [
        [{ op: 'construct', url: 'https://example.test/items?sku=7', init: { method: 'GET', mode: 'cors', cache: 'no-cache', credentials: 'same-origin', redirect: 'follow', keepalive: false, referrerPolicy: '', integrity: '', headers: [] } }],
        [{ op: 'construct', url: 'https://example.test/items?_=client-value', init: { method: 'GET', mode: 'cors', cache: 'no-store', credentials: 'same-origin', redirect: 'follow', keepalive: false, referrerPolicy: '', integrity: '', headers: [] } }],
      ];
      for (let c = 0; c < counterexamples.length; c++) {
        const res = executeSteps(counterexamples[c]);
        if (!res.ok) {
          return Response.json({ ok: false, kind: 'counterexample', index: c, res, trace: counterexamples[c] }, { status: 500 });
        }
      }

      // Run N fixed seeds (1..N)
      const failures = [];
      let totalSteps = 0;
      for (let seed = 1; seed <= seeds; seed++) {
        const seq = generateSteps(seed, stepsCount);
        const res = executeSteps(seq);
        if (!res.ok) {
          const reduced = shrink(seq);
          const replay = executeSteps(reduced);
          failures.push({ seed, originalLen: seq.length, reducedLen: reduced.length, reduced, replay });
        } else {
          totalSteps += res.stepsExecuted;
        }
      }
      return Response.json({
        ok: failures.length === 0,
        seeds,
        stepsPerSeed: stepsCount,
        totalSteps,
        counterexamplesPassed: counterexamples.length,
        failures,
      }, { status: failures.length === 0 ? 200 : 500 });
    }
    return new Response('not found', { status: 404 });
  },
};
`;
}

async function main() {
  const args = parseArgs(process.argv);
  const tmpDir = fs.mkdtempSync(path.join(os.tmpdir(), 'workerlet-seeded-fetch-'));
  try {
    fs.writeFileSync(path.join(tmpDir, 'bundle.mjs'), buildWorkerBundle(), 'utf8');
    fs.writeFileSync(
      path.join(tmpDir, 'workerlet.json'),
      JSON.stringify({ apiVersion: 'workerlet/app-v2' }),
      'utf8',
    );
    const child = spawn(
      args.host,
      ['--app-dir', tmpDir, '--worker', args.worker, '--listen', '127.0.0.1:0', '--ready-fd', '1'],
      { stdio: ['ignore', 'pipe', 'pipe'] },
    );
    let port = 0;
    let stderr = '';
    await new Promise((resolve, reject) => {
      const t = setTimeout(() => reject(new Error(`host timeout: ${stderr}`)), 15000);
      let out = '';
      child.stdout.on('data', (d) => {
        out += d.toString('utf8');
        for (const l of out.split('\n')) {
          try {
            const obj = JSON.parse(l.trim());
            if (obj.port) {
              port = obj.port;
              clearTimeout(t);
              resolve();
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

    try {
      const res = await new Promise((resolve, reject) => {
        http
          .get(
            {
              host: '127.0.0.1',
              port,
              path: `/run?seeds=${args.seeds}&steps=${args.steps}`,
              agent: false,
            },
            (r) => {
              let body = '';
              r.setEncoding('utf8');
              r.on('data', (c) => (body += c));
              r.on('end', () => resolve({ status: r.statusCode, body: JSON.parse(body) }));
            },
          )
          .on('error', reject);
      });
      console.log(JSON.stringify(res.body, null, 2));
      assert.equal(res.status, 200, 'seeded sequence suite failed');
      assert.equal(res.body.ok, true, 'seeded sequence suite reported failures');
      assert.equal(res.body.seeds, args.seeds);
      assert.equal(res.body.counterexamplesPassed, 2);
    } finally {
      child.kill('SIGTERM');
      await new Promise((r) => setTimeout(r, 200));
      if (child.exitCode === null) child.kill('SIGKILL');
    }
  } finally {
    fs.rmSync(tmpDir, { recursive: true, force: true });
  }
}

main().catch((err) => {
  console.error('FAIL:', err?.stack || err);
  process.exit(1);
});
