#!/usr/bin/env node
// Permanent regression suite for v0.6.0 Stage W2:
// 1. Scheduler illegal constructor, frozen/replaceable globalThis.scheduler,
//    top-level scheduler.wait() WORKERLET_TOP_LEVEL_IO_DENIED rejection, delay
//    clamping, pre-aborted zero-timer rejection, and in-flight AbortSignal cancellation.
// 2. Single-module-source AbortController/AbortSignal: illegal constructor,
//    branded prototype getters/methods (including onabort rejecting EventTarget),
//    AbortSignal.timeout [EnforceRange] + unreffed settlement without TOKEN LEAK
//    in both workerlet/app-v2 and workerlet/app-v3, AbortSignal.any single-pass
//    validation + WHATWG dependent-signal ordering ("01234" & pre-event aborted flag),
//    and cross-module AbortSignal brand compatibility across fetch, pipeTo,
//    EventTarget.addEventListener({ signal }), and scheduler.wait({ signal }).
// 3. Request-local W3C User Timing Level 3 (PerformanceEntry, PerformanceMark,
//    PerformanceMeasure): concurrent-request timeline isolation on a single
//    pooled worker, post-settlement reclamation, 256-entry per-request cap,
//    structured-cloned detail, and L3 measure dictionary semantics.
// 4. Global profile upgrade to WORKERLET-MIN-2025-subset-v1.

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

function startSlowUpstream() {
  return new Promise((resolve, reject) => {
    const server = http.createServer((req, res) => {
      const timer = setTimeout(() => {
        res.writeHead(200, { 'content-type': 'text/plain' });
        res.end('late');
      }, 2000);
      req.on('close', () => clearTimeout(timer));
    });
    server.listen(0, '127.0.0.1', () => {
      resolve({
        server,
        port: server.address().port,
      });
    });
    server.on('error', reject);
  });
}

async function testStageW2AppV3(hostBin, workerBin, tmpRoot, upstreamPort) {
  const dir = path.join(tmpRoot, 'w2-app-v3');
  fs.mkdirSync(dir, { recursive: true });
  fs.writeFileSync(
    path.join(dir, 'workerlet.json'),
    JSON.stringify({
      apiVersion: 'workerlet/app-v3',
      entry: 'app.js',
      permissions: {
        fetch: {
          allow: [`127.0.0.1:${upstreamPort}`],
        },
      },
    }),
  );
  fs.writeFileSync(
    path.join(dir, 'app.js'),
    `
// Top-level scheduler.wait() must return a rejected Promise with WORKERLET_TOP_LEVEL_IO_DENIED
// (not throw synchronously and not schedule a timer).
const topLevelWaitOutcomePromise = scheduler.wait(1).then(
  () => 'resolved',
  (err) => err instanceof TypeError && String(err.message).includes('WORKERLET_TOP_LEVEL_IO_DENIED')
    ? 'denied-typeerror'
    : 'wrong:' + String(err),
);

// Top-level performance.mark must work during init and be cleared before request traffic.
performance.mark('boot-only-mark');
const bootMarkSeenAtInit = performance.getEntriesByName('boot-only-mark').length;

function caughtName(fn) {
  try {
    fn();
    return 'none';
  } catch (err) {
    return err?.name ?? String(err);
  }
}

export default {
  async fetch(request, env, ctx) {
    const url = new URL(request.url);

    if (url.pathname === '/contracts') {
      const topLevelWaitOutcome = await topLevelWaitOutcomePromise;
      const bootMarkLeakedIntoRequest = performance.getEntriesByName('boot-only-mark').length;

      // 1. Profile & Scheduler contracts
      const v1GlobalsPresent = [
        'PerformanceEntry',
        'PerformanceMark',
        'PerformanceMeasure',
        'Scheduler',
        'scheduler',
      ].every((k) => Object.hasOwn(globalThis, k));
      const ctorThrows = caughtName(() => new Scheduler());
      const schedulerFrozen = Object.isFrozen(scheduler);
      const schedulerTag = Object.prototype.toString.call(scheduler);
      let badThisOutcome = 'none';
      try {
        await Scheduler.prototype.wait.call({}, 0);
      } catch (err) {
        badThisOutcome = err.name;
      }
      let badOptsOutcome = 'none';
      try {
        await scheduler.wait(0, 'not-an-object');
      } catch (err) {
        badOptsOutcome = err.name;
      }
      let badSignalOutcome = 'none';
      try {
        await scheduler.wait(0, { signal: new EventTarget() });
      } catch (err) {
        badSignalOutcome = err.name;
      }
      await scheduler.wait(-25);
      await scheduler.wait(Number.NaN);
      const waitValue = await scheduler.wait(2);

      const preReasonObj = { code: 'PRE' };
      let preCaught = null;
      try {
        await scheduler.wait(5000, { signal: AbortSignal.abort(preReasonObj) });
      } catch (reason) {
        preCaught = reason;
      }

      const midCtrl = new AbortController();
      const midReasonObj = { code: 'MID' };
      setTimeout(() => midCtrl.abort(midReasonObj), 5);
      let midCaught = null;
      try {
        await scheduler.wait(5000, { signal: midCtrl.signal });
      } catch (reason) {
        midCaught = reason;
      }

      // 2. AbortController & AbortSignal contracts
      const abortCtorThrows = caughtName(() => new AbortSignal());
      const signalDesc = Object.getOwnPropertyDescriptor(AbortController.prototype, 'signal');
      const ctrl = new AbortController();
      const ownSignal = Object.hasOwn(ctrl, 'signal');
      const badSignalGet = caughtName(() => signalDesc.get.call({}));
      const badAbortCall = caughtName(() => AbortController.prototype.abort.call({}));
      const onabortDesc = Object.getOwnPropertyDescriptor(AbortSignal.prototype, 'onabort');
      const badOnabortTarget = caughtName(() => onabortDesc.get.call(new EventTarget()));
      const badThrowIfAborted = caughtName(() => AbortSignal.prototype.throwIfAborted.call({}));

      const timeoutRangeErrors = [
        caughtName(() => AbortSignal.timeout()),
        caughtName(() => AbortSignal.timeout(-1)),
        caughtName(() => AbortSignal.timeout(Number.NaN)),
        caughtName(() => AbortSignal.timeout(Number.POSITIVE_INFINITY)),
        caughtName(() => AbortSignal.timeout(Number.MAX_SAFE_INTEGER + 2)),
      ];

      // Unfired long AbortSignal.timeout must not leak or block invocation settlement.
      const unusedLongTimeout = AbortSignal.timeout(30000);
      assertUnused(unusedLongTimeout);

      const firedTimeout = AbortSignal.timeout(5);
      let timeoutTrusted = false;
      let timeoutName = '';
      await new Promise((resolve) => {
        firedTimeout.onabort = (ev) => {
          timeoutTrusted = ev.isTrusted === true && ev.target === firedTimeout;
          timeoutName = firedTimeout.reason?.name ?? '';
          resolve();
        };
      });

      // AbortSignal.any single-pass, validation before short-circuit, ordering, and pre-event state
      let genIterations = 0;
      const genCtrl = new AbortController();
      function* singlePass() {
        genIterations += 1;
        yield genCtrl.signal;
      }
      const fromGen = AbortSignal.any(singlePass());
      genCtrl.abort('from-gen');
      const trailingInvalid = caughtName(() => AbortSignal.any([AbortSignal.abort('early'), {}]));

      const orderCtrl = new AbortController();
      const orderSignals = [
        orderCtrl.signal,
        AbortSignal.any([orderCtrl.signal]),
        AbortSignal.any([orderCtrl.signal]),
      ];
      orderSignals.push(AbortSignal.any([orderSignals[0]]));
      orderSignals.push(AbortSignal.any([orderSignals[1]]));
      let orderTrace = '';
      let dependentAbortedDuringRootEvent = false;
      orderSignals[0].addEventListener('abort', () => {
        const nested = AbortSignal.any([orderSignals[4]]);
        dependentAbortedDuringRootEvent =
          orderSignals[1].aborted && orderSignals[4].aborted && nested.aborted;
      });
      for (let i = 0; i < orderSignals.length; i += 1) {
        orderSignals[i].addEventListener('abort', () => {
          orderTrace += String(i);
        });
      }
      orderCtrl.abort();

      // Cross-module private-brand compatibility: fetch, pipeTo, EventTarget, scheduler.wait
      const fetchCtrl = new AbortController();
      const compositeFetchSig = AbortSignal.any([fetchCtrl.signal]);
      setTimeout(() => fetchCtrl.abort(new DOMException('stop-fetch', 'AbortError')), 10);
      let fetchAbortName = 'resolved';
      try {
        await fetch('http://127.0.0.1:${upstreamPort}/slow', { signal: compositeFetchSig });
      } catch (err) {
        fetchAbortName = err?.name ?? String(err);
      }

      const pipeCtrl = new AbortController();
      const compositePipeSig = AbortSignal.any([pipeCtrl.signal]);
      const infiniteStream = new ReadableStream({
        pull(controller) {
          return scheduler.wait(50).then(() => controller.enqueue(new Uint8Array([1])));
        },
      });
      const sinkStream = new WritableStream({ write() {} });
      setTimeout(() => pipeCtrl.abort('stop-pipe'), 5);
      let pipeAbortReason = 'resolved';
      try {
        await infiniteStream.pipeTo(sinkStream, { signal: compositePipeSig });
      } catch (reason) {
        pipeAbortReason = reason;
      }

      const et = new EventTarget();
      const etCtrl = new AbortController();
      let etHits = 0;
      et.addEventListener('ping', () => { etHits += 1; }, { signal: AbortSignal.any([etCtrl.signal]) });
      const anonAbortCtrl = new AbortController();
      let anonAbortFired = false;
      AbortSignal.any([anonAbortCtrl.signal]).addEventListener('abort', () => {
        anonAbortFired = true;
      });
      et.dispatchEvent(new Event('ping'));
      etCtrl.abort();
      anonAbortCtrl.abort();
      et.dispatchEvent(new Event('ping'));

      // 3. User Timing Level 3 contracts
      const perfEntryDirect = caughtName(() => new PerformanceEntry());
      const perfMeasureDirect = caughtName(() => new PerformanceMeasure());
      const detailSrc = { nested: { v: 7 } };
      const standaloneMark = new PerformanceMark('standalone', { startTime: 12.5, detail: detailSrc });
      detailSrc.nested.v = 99;
      const standaloneNotInTimeline = performance.getEntriesByName('standalone').length === 0;
      const uncloneableMark = caughtName(() => new PerformanceMark('bad', { detail: { fn: () => {} } }));

      performance.mark('m1', { startTime: 10, detail: { step: 1 } });
      performance.mark('m2', { startTime: 35 });
      const meas1 = performance.measure('span-1', 'm1', 'm2');
      const meas2 = performance.measure('span-2', { start: 'm1', duration: 15, detail: { ok: true } });
      const meas3 = performance.measure('span-3', { duration: 5, end: 'm2' });
      const measEmptyDict = performance.measure('span-empty', {}, 'm1');
      const missingMarkErr = caughtName(() => performance.measure('bad-mark', 'no-such-mark'));
      const badComboErr = caughtName(() => performance.measure('bad-combo', { start: 1 }, 'm2'));
      const allThreeErr = caughtName(() => performance.measure('bad-three', { start: 1, duration: 2, end: 3 }));
      const chronological = performance.getEntries().map((e) => e.startTime);
      const isSorted = chronological.every((v, idx) => idx === 0 || v >= chronological[idx - 1]);

      return Response.json({
        v1GlobalsPresent,
        topLevelWaitOutcome,
        bootMarkSeenAtInit,
        bootMarkLeakedIntoRequest,
        scheduler: {
          ctorThrows,
          schedulerFrozen,
          schedulerTag,
          badThisOutcome,
          badOptsOutcome,
          badSignalOutcome,
          waitValueType: typeof waitValue,
          preExact: preCaught === preReasonObj,
          midExact: midCaught === midReasonObj,
        },
        abort: {
          abortCtorThrows,
          ownSignal,
          badSignalGet,
          badAbortCall,
          badOnabortTarget,
          badThrowIfAborted,
          timeoutRangeErrors,
          timeoutTrusted,
          timeoutName,
          genIterations,
          fromGenAborted: fromGen.aborted && fromGen.reason === 'from-gen',
          trailingInvalid,
          orderTrace,
          dependentAbortedDuringRootEvent,
          sameDefaultReasonRef: orderSignals[0].reason === orderSignals[4].reason,
          fetchAbortName,
          pipeAbortReason,
          etHits,
          anonAbortFired,
        },
        timing: {
          perfEntryDirect,
          perfMeasureDirect,
          standaloneDetailCloned: standaloneMark.detail.nested.v === 7 && standaloneMark.detail === standaloneMark.detail,
          standaloneNotInTimeline,
          uncloneableMark,
          meas1: [meas1.startTime, meas1.duration, meas1.detail],
          meas2: [meas2.startTime, meas2.duration, meas2.detail.ok],
          meas3: [meas3.startTime, meas3.duration],
          measEmptyDict: [measEmptyDict.startTime, measEmptyDict.duration],
          missingMarkErr,
          badComboErr,
          allThreeErr,
          isSorted,
        },
      });
    }

    if (url.pathname === '/concurrent-timing') {
      const tag = url.searchParams.get('tag') || 'x';
      const waitMs = Number(url.searchParams.get('wait') || '0');
      const initialCount = performance.getEntries().length;
      performance.mark(tag + '-start', { startTime: 10 });
      if (waitMs > 0) {
        await scheduler.wait(waitMs);
      }
      performance.mark(tag + '-end', { startTime: 30 });
      const span = performance.measure(tag + '-span', tag + '-start', tag + '-end');
      const names = performance.getEntries().map((e) => e.name);
      if (url.searchParams.get('tail') === '1') {
        ctx.waitUntil(
          scheduler.wait(5).then(() => {
            performance.mark(tag + '-tail');
          }),
        );
      }
      return Response.json({ initialCount, names, duration: span.duration });
    }

    if (url.pathname === '/cap-and-cancel-loop') {
      const initialCount = performance.getEntries().length;
      for (let i = 0; i < 300; i += 1) {
        performance.mark('m-' + i, { startTime: i });
      }
      const entries = performance.getEntries();
      // Latest mark m-299 must still be present for measure() after FIFO eviction at 256.
      const span = performance.measure('latest-span', 'm-290', 'm-299');
      // Exercise rapid AbortSignal.any + AbortSignal.timeout + scheduler.wait cancellations.
      for (let i = 0; i < 20; i += 1) {
        const c = new AbortController();
        const t = AbortSignal.timeout(10000);
        const anySig = AbortSignal.any([c.signal, t]);
        const p = scheduler.wait(10000, { signal: anySig });
        c.abort('cancel-' + i);
        try {
          await p;
        } catch {}
      }
      return Response.json({
        initialCount,
        cappedCountAfter300Marks: entries.length,
        oldestRetained: entries[0].name,
        newestRetained: entries[entries.length - 1].name,
        latestSpanDuration: span.duration,
      });
    }

    return new Response('not found', { status: 404 });
  },
};

function assertUnused(sig) {
  if (sig.aborted) throw new Error('unexpected early abort');
}
`,
  );

  const { child, port, getStderr } = await startHost(hostBin, workerBin, dir, ['--workers', '1']);
  try {
    const res = await httpGet(port, '/contracts');
    assert.equal(res.status, 200, `Expected 200 for /contracts: ${res.body}\n${getStderr()}`);
    const data = JSON.parse(res.body);
    assert.equal(data.v1GlobalsPresent, true);
    assert.equal(data.topLevelWaitOutcome, 'denied-typeerror');
    assert.equal(data.bootMarkSeenAtInit, 1);
    assert.equal(data.bootMarkLeakedIntoRequest, 0);

    assert.deepEqual(data.scheduler, {
      ctorThrows: 'TypeError',
      schedulerFrozen: true,
      schedulerTag: '[object Scheduler]',
      badThisOutcome: 'TypeError',
      badOptsOutcome: 'TypeError',
      badSignalOutcome: 'TypeError',
      waitValueType: 'undefined',
      preExact: true,
      midExact: true,
    });

    assert.deepEqual(data.abort, {
      abortCtorThrows: 'TypeError',
      ownSignal: false,
      badSignalGet: 'TypeError',
      badAbortCall: 'TypeError',
      badOnabortTarget: 'TypeError',
      badThrowIfAborted: 'TypeError',
      timeoutRangeErrors: ['TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError'],
      timeoutTrusted: true,
      timeoutName: 'TimeoutError',
      genIterations: 1,
      fromGenAborted: true,
      trailingInvalid: 'TypeError',
      orderTrace: '01234',
      dependentAbortedDuringRootEvent: true,
      sameDefaultReasonRef: true,
      fetchAbortName: 'AbortError',
      pipeAbortReason: 'stop-pipe',
      etHits: 1,
      anonAbortFired: true,
    });

    assert.deepEqual(data.timing, {
      perfEntryDirect: 'TypeError',
      perfMeasureDirect: 'TypeError',
      standaloneDetailCloned: true,
      standaloneNotInTimeline: true,
      uncloneableMark: 'DataCloneError',
      meas1: [10, 25, null],
      meas2: [10, 15, true],
      meas3: [30, 5],
      measEmptyDict: [0, 10],
      missingMarkErr: 'SyntaxError',
      badComboErr: 'TypeError',
      allThreeErr: 'TypeError',
      isSorted: true,
    });

    // Concurrent-request timeline isolation on a single worker (--workers 1)
    const [resA, resB] = await Promise.all([
      httpGet(port, '/concurrent-timing?tag=reqA&wait=35&tail=1'),
      httpGet(port, '/concurrent-timing?tag=reqB&wait=5'),
    ]);
    assert.equal(resA.status, 200);
    assert.equal(resB.status, 200);
    const bodyA = JSON.parse(resA.body);
    const bodyB = JSON.parse(resB.body);
    assert.equal(bodyA.initialCount, 0);
    assert.equal(bodyB.initialCount, 0);
    assert.deepEqual(bodyA.names, ['reqA-start', 'reqA-span', 'reqA-end']);
    assert.deepEqual(bodyB.names, ['reqB-start', 'reqB-span', 'reqB-end']);
    assert.equal(bodyA.duration, 20);
    assert.equal(bodyB.duration, 20);

    // Wait briefly for reqA's waitUntil tail to finish, then verify clean empty timeline & 256-entry cap
    await new Promise((r) => setTimeout(r, 25));
    const capRes = await httpGet(port, '/cap-and-cancel-loop');
    assert.equal(capRes.status, 200, capRes.body);
    const capBody = JSON.parse(capRes.body);
    assert.equal(capBody.initialCount, 0);
    assert.equal(capBody.cappedCountAfter300Marks, 256);
    assert.equal(capBody.oldestRetained, 'm-44');
    assert.equal(capBody.newestRetained, 'm-299');
    assert.equal(capBody.latestSpanDuration, 9);

    // Subsequent pooled request sees 0 entries
    const afterCap = await httpGet(port, '/concurrent-timing?tag=reqC&wait=0');
    assert.equal(afterCap.status, 200);
    assert.equal(JSON.parse(afterCap.body).initialCount, 0);
  } finally {
    await stopHost(child);
  }
  const stderr = getStderr();
  assert(!stderr.includes('TOKEN LEAK'), `Unexpected TOKEN LEAK in stderr: ${stderr}`);
  assert(!stderr.includes('POISON'), `Unexpected POISON in stderr: ${stderr}`);
}

async function testStageW2AppV2UnreffedTimeoutNoLeak(hostBin, workerBin, tmpRoot) {
  const dir = path.join(tmpRoot, 'w2-app-v2');
  fs.mkdirSync(dir, { recursive: true });
  fs.writeFileSync(
    path.join(dir, 'workerlet.json'),
    JSON.stringify({
      apiVersion: 'workerlet/app-v2',
      entry: 'app.js',
    }),
  );
  fs.writeFileSync(
    path.join(dir, 'app.js'),
    `
export default {
  async fetch() {
    const sig = AbortSignal.timeout(30000);
    performance.mark('v2-mark');
    await scheduler.wait(1);
    return Response.json({
      aborted: sig.aborted,
      marks: performance.getEntriesByType('mark').length,
    });
  },
};
`,
  );

  const { child, port, getStderr } = await startHost(hostBin, workerBin, dir, ['--workers', '1']);
  try {
    for (let i = 0; i < 5; i += 1) {
      const res = await httpGet(port, '/');
      assert.equal(res.status, 200);
      assert.deepEqual(JSON.parse(res.body), { aborted: false, marks: 1 });
    }
  } finally {
    await stopHost(child);
  }
  const stderr = getStderr();
  assert(!stderr.includes('TOKEN LEAK'), `Unexpected app-v2 TOKEN LEAK: ${stderr}`);
  assert(!stderr.includes('POISON'), `Unexpected app-v2 POISON: ${stderr}`);
}

async function main() {
  const { host, worker } = parseArgs(process.argv);
  const tmpRoot = fs.mkdtempSync(path.join(os.tmpdir(), 'workerlet-v060-w2-'));
  const upstream = await startSlowUpstream();
  try {
    await testStageW2AppV3(host, worker, tmpRoot, upstream.port);
    await testStageW2AppV2UnreffedTimeoutNoLeak(host, worker, tmpRoot);
    console.log('v060_stage_w2_contracts: ALL PASSED');
  } finally {
    upstream.server.close();
    fs.rmSync(tmpRoot, { recursive: true, force: true });
  }
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
