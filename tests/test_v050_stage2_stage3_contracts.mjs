#!/usr/bin/env node
// Permanent regression suite for v0.5.0 Stage 2 (restricted-core hardening) and
// Stage 3 (EventSource, EventSource.from, response-production finality, 1 MiB
// single-event cap vs unbounded cumulative stream, split UTF-8, and Brand-2 to
// Brand-1 takeBodyStream conversion).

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
    let port = 0;
    let stderr = '';
    const t = setTimeout(() => {
      child.kill('SIGKILL');
      reject(new Error(`host timeout: ${stderr}`));
    }, 15000);
    let out = '';
    child.stdout.on('data', (d) => {
      out += d.toString('utf8');
      for (const l of out.split('\n')) {
        try {
          const obj = JSON.parse(l.trim());
          if (obj.port) {
            port = obj.port;
            clearTimeout(t);
            resolve({ child, port, getStderr: () => stderr });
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
}

async function stopHost(child) {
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

function startSseOrigin() {
  const stats = {
    reconnectHits: 0,
    reconnectLastIds: [],
    noReconnectHits: 0,
    badMimeHits: 0,
    status404Hits: 0,
    redirectDeniedHits: 0,
    finalityHits: 0,
    finalityClosed: 0,
    cancelHits: 0,
    cancelClosed: 0,
    earlyCancelHits: 0,
    earlyCancelClosed: 0,
    brandHits: 0,
    idReconnect: {
      unicode: { hits: 0, rawHex: [] },
      latin1: { hits: 0, rawHex: [] },
      ascii: { hits: 0, rawHex: [] },
      reset: { hits: 0, rawHex: [] },
    },
  };
  function rawLastEventIdHex(req) {
    const raw = req.rawHeaders || [];
    for (let i = 0; i + 1 < raw.length; i += 2) {
      if (raw[i].toLowerCase() === 'last-event-id') {
        return Buffer.from(raw[i + 1], 'latin1')
          .toString('hex')
          .toUpperCase();
      }
    }
    return null;
  }
  const openRes = new Set();
  const server = http.createServer((req, res) => {
    const url = new URL(req.url, 'http://127.0.0.1');
    if (url.pathname === '/sse-reconnect') {
      stats.reconnectHits += 1;
      const lastId = req.headers['last-event-id'] ?? null;
      stats.reconnectLastIds.push(lastId);
      res.writeHead(200, {
        'content-type': 'text/event-stream; charset=utf-8',
        'cache-control': 'no-cache',
      });
      if (stats.reconnectHits === 1) {
        res.write('retry: 30\nid: ev-1\nevent: greeting\ndata: hello-one\n\n');
        setTimeout(() => {
          if (!res.writableEnded) res.end();
        }, 15);
      } else {
        res.write('id: ev-2\ndata: hello-two\n\n');
        openRes.add(res);
        res.on('close', () => openRes.delete(res));
      }
      return;
    }
    if (url.pathname === '/sse-no-reconnect') {
      stats.noReconnectHits += 1;
      res.writeHead(200, { 'content-type': 'text/event-stream' });
      res.write('retry: 25\ndata: single\n\n');
      setTimeout(() => {
        if (!res.writableEnded) res.end();
      }, 15);
      return;
    }
    if (url.pathname === '/sse-chunking') {
      const mode = url.searchParams.get('mode') || 'coalesced';
      res.writeHead(200, { 'content-type': 'text/event-stream', 'cache-control': 'no-cache' });
      if (mode === 'split') {
        res.write('data: first\n\n');
        setTimeout(() => {
          if (!res.writableEnded) {
            res.write('data: second\n\n');
            setTimeout(() => {
              if (!res.writableEnded) res.end();
            }, 20);
          }
        }, 15);
      } else {
        res.write('data: first\n\ndata: second\n\n');
        setTimeout(() => {
          if (!res.writableEnded) res.end();
        }, 20);
      }
      openRes.add(res);
      res.on('close', () => openRes.delete(res));
      return;
    }
    if (url.pathname === '/sse-finality') {
      stats.finalityHits += 1;
      res.writeHead(200, { 'content-type': 'text/event-stream' });
      res.write('retry: 30\ndata: ready\n\n');
      openRes.add(res);
      res.on('close', () => {
        openRes.delete(res);
        stats.finalityClosed += 1;
      });
      return;
    }
    if (url.pathname === '/sse-cancel') {
      stats.cancelHits += 1;
      res.writeHead(200, { 'content-type': 'text/event-stream' });
      res.write('retry: 30\ndata: first-frame\n\n');
      openRes.add(res);
      const timer = setInterval(() => {
        if (!res.writableEnded) {
          res.write('data: tick\n\n');
        }
      }, 25);
      res.on('close', () => {
        clearInterval(timer);
        openRes.delete(res);
        stats.cancelClosed += 1;
      });
      return;
    }
    if (url.pathname === '/sse-bad-mime') {
      stats.badMimeHits += 1;
      res.writeHead(200, { 'content-type': 'text/plain; charset=utf-8' });
      res.end('data: not-sse\n\n');
      return;
    }
    if (url.pathname === '/sse-404') {
      stats.status404Hits += 1;
      res.writeHead(404, { 'content-type': 'text/event-stream' });
      res.end('data: missing\n\n');
      return;
    }
    if (url.pathname === '/redirect-to-denied') {
      stats.redirectDeniedHits += 1;
      res.writeHead(302, { location: 'http://127.0.0.2:1/forbidden-hop' });
      res.end();
      return;
    }
    if (url.pathname === '/sse-early-cancel') {
      stats.earlyCancelHits += 1;
      res.writeHead(200, { 'content-type': 'text/event-stream' });
      res.flushHeaders();
      openRes.add(res);
      res.on('close', () => {
        openRes.delete(res);
        stats.earlyCancelClosed += 1;
      });
      return;
    }
    if (url.pathname === '/sse-reconnect-id') {
      const which = url.searchParams.get('case') || '';
      const bucket = stats.idReconnect[which];
      if (!bucket) {
        res.writeHead(400);
        res.end('unknown case');
        return;
      }
      bucket.hits += 1;
      bucket.rawHex.push(rawLastEventIdHex(req));
      res.writeHead(200, {
        'content-type': 'text/event-stream; charset=utf-8',
        'cache-control': 'no-cache',
      });
      if (bucket.hits === 1) {
        if (which === 'unicode') {
          res.write(Buffer.from('retry: 25\nid: 雪\ndata: first-unicode\n\n', 'utf8'));
        } else if (which === 'latin1') {
          res.write(Buffer.from('retry: 25\nid: é\ndata: first-latin1\n\n', 'utf8'));
        } else if (which === 'ascii') {
          res.write('retry: 25\nid: abc\ndata: first-ascii\n\n');
        } else if (which === 'reset') {
          res.write('retry: 25\nid: init\ndata: before-reset\n\nid:\ndata: after-clear\n\n');
        }
        setTimeout(() => {
          if (!res.writableEnded) res.end();
        }, 15);
      } else {
        res.write(`data: second-${which}\n\n`);
        openRes.add(res);
        res.on('close', () => openRes.delete(res));
      }
      return;
    }
    if (url.pathname === '/sse-eof') {
      const mode = url.searchParams.get('mode') || '';
      res.writeHead(200, {
        'content-type': 'text/event-stream; charset=utf-8',
        'cache-control': 'no-cache',
      });
      const payloads = {
        'single-cr': 'data: x\r',
        'single-lf': 'data: x\n',
        'single-crlf': 'data: x\r\n',
        'double-cr': 'data: x\r\r',
        'double-lf': 'data: x\n\n',
        'double-crlf': 'data: x\r\n\r\n',
      };
      res.end(payloads[mode] ?? '');
      return;
    }
    if (url.pathname === '/sse-bom') {
      const count = Number(url.searchParams.get('count') || '0');
      const split = url.searchParams.get('split') === '1';
      const bom = Buffer.from([0xef, 0xbb, 0xbf]);
      const body = Buffer.from('data: x\n\n', 'utf8');
      res.writeHead(200, {
        'content-type': 'text/event-stream; charset=utf-8',
        'cache-control': 'no-cache',
      });
      if (count === 2 && split) {
        res.write(bom);
        setTimeout(() => {
          if (!res.writableEnded) res.end(Buffer.concat([bom, body]));
        }, 10);
      } else {
        const parts = [];
        for (let i = 0; i < count; i++) parts.push(bom);
        parts.push(body);
        res.end(Buffer.concat(parts));
      }
      return;
    }
    if (url.pathname === '/brand-stream') {
      stats.brandHits += 1;
      res.writeHead(200, { 'content-type': 'text/plain' });
      res.write('chunk-alpha-');
      setTimeout(() => {
        if (!res.writableEnded) res.end('chunk-beta');
      }, 15);
      return;
    }
    res.writeHead(404);
    res.end('not found');
  });

  return new Promise((resolve) => {
    server.listen(0, '127.0.0.1', () => {
      resolve({
        server,
        port: server.address().port,
        stats,
        closeAll() {
          for (const r of openRes) {
            try {
              r.destroy();
            } catch {}
          }
          server.close();
        },
      });
    });
  });
}

function buildMainBundle(originBase) {
  return `
const ORIGIN = ${JSON.stringify(originBase)};

async function expectRejects(fn) {
  try {
    await fn();
    return { rejected: false };
  } catch (e) {
    return { rejected: true, name: e?.name ?? '', message: String(e?.message ?? e) };
  }
}

async function testStage2() {
  const broadcastChannelUndefined = typeof globalThis.BroadcastChannel === 'undefined';
  const fileImport = await expectRejects(() => import('file:///etc/passwd'));
  const channelImport = await expectRejects(() => import('tjs:channel'));
  const homeImport = await expectRejects(() => import('tjs:internal/home'));
  const fileFetch = await expectRejects(() => fetch('file:///etc/passwd'));
  const redirectDenied = await expectRejects(() => fetch(ORIGIN + '/redirect-to-denied'));
  return {
    broadcastChannelUndefined,
    fileImportRejected: fileImport.rejected,
    channelImportRejected: channelImport.rejected,
    homeImportRejected: homeImport.rejected,
    fileFetchRejected: fileFetch.rejected,
    redirectDeniedRejected: redirectDenied.rejected,
  };
}

async function testEventSourceFromStream() {
  // 1. Split multi-byte UTF-8 (4-byte emoji + 3-byte CJK) byte-by-byte across chunks
  //    plus CRLF, CR, and LF line endings, custom event, and id tracking.
  const payload =
    'id: u-1\\r\\nevent: utf8\\r\\ndata: A\\u4e2d\\uD83D\\uDE00B\\r\\n\\r\\n' +
    'data: line1\\rdata: line2\\r\\r' +
    ': comment ignored\\ndata: final\\n\\n';
  const encoded = new TextEncoder().encode(payload);
  let idx = 0;
  const byteStream = new ReadableStream({
    pull(controller) {
      if (idx >= encoded.byteLength) {
        controller.close();
        return;
      }
      controller.enqueue(encoded.subarray(idx, idx + 1));
      idx += 1;
    },
  });

  const utf8Events = [];
  await new Promise((resolve) => {
    const es = EventSource.from(byteStream);
    es.addEventListener('utf8', (ev) => {
      utf8Events.push({ type: ev.type, data: ev.data, id: ev.lastEventId });
    });
    es.addEventListener('message', (ev) => {
      utf8Events.push({ type: ev.type, data: ev.data, id: ev.lastEventId });
      if (ev.data === 'final') {
        es.close();
        resolve();
      }
    });
  });

  // 2. Cumulative stream > 1 MiB (20 * 64 KiB = 1.28 MiB) succeeds when maxFetchResponseBodyBytes=0.
  const block64k = 'x'.repeat(65536);
  const blockBytes = new TextEncoder().encode('data: ' + block64k + '\\n\\n');
  let sentBlocks = 0;
  const cumulativeStream = new ReadableStream({
    pull(controller) {
      if (sentBlocks >= 20) {
        controller.close();
        return;
      }
      sentBlocks += 1;
      controller.enqueue(blockBytes);
    },
  });
  let cumulativeBytes = 0;
  let cumulativeCount = 0;
  await new Promise((resolve) => {
    const es = EventSource.from(cumulativeStream);
    es.addEventListener('message', (ev) => {
      cumulativeCount += 1;
      cumulativeBytes += ev.data.length;
      if (cumulativeCount === 20) {
        es.close();
        resolve();
      }
    });
  });

  // 3a. Exact 1 MiB single-event line boundary (6 bytes "data: " + 1048570 bytes = 1048576) PASSES,
  //     while 1 MiB + 1 byte (1048571 data bytes = 1048577 line bytes) REJECTS immediately.
  const exactMaxData = 'm'.repeat(1048576 - 6);
  const exactMaxBytes = new TextEncoder().encode('data: ' + exactMaxData + '\\n\\n');
  let exactSent = false;
  const exactMaxStream = new ReadableStream({
    pull(controller) {
      if (exactSent) {
        controller.close();
        return;
      }
      exactSent = true;
      controller.enqueue(exactMaxBytes);
    },
  });
  let exactMaxLen = -1;
  let exactMaxErrored = false;
  await new Promise((resolve) => {
    const es = EventSource.from(exactMaxStream);
    es.addEventListener('message', (ev) => {
      exactMaxLen = ev.data.length;
      es.close();
      resolve();
    });
    es.addEventListener('error', () => {
      exactMaxErrored = true;
      resolve();
    });
  });

  const plusOneBytes = new TextEncoder().encode('data: ' + 'n'.repeat(1048576 - 5) + '\\n\\n');
  let plusOneSent = false;
  const plusOneStream = new ReadableStream({
    pull(controller) {
      if (plusOneSent) {
        controller.close();
        return;
      }
      plusOneSent = true;
      controller.enqueue(plusOneBytes);
    },
  });
  let plusOneDelivered = false;
  let plusOneErrored = false;
  let plusOneClosed = false;
  await new Promise((resolve) => {
    const es = EventSource.from(plusOneStream);
    es.addEventListener('message', () => {
      plusOneDelivered = true;
    });
    es.addEventListener('error', () => {
      plusOneErrored = true;
      plusOneClosed = es.readyState === EventSource.CLOSED;
      resolve();
    });
  });

  // 3b. Multi-line single event > 1 MiB MUST fail closed (error + CLOSED, never delivered).
  const chunk32k = new TextEncoder().encode('data: ' + 'y'.repeat(32768) + '\\n');
  let oversizeChunks = 0;
  const oversizeStream = new ReadableStream({
    pull(controller) {
      if (oversizeChunks >= 40) {
        controller.enqueue(new TextEncoder().encode('\\n'));
        controller.close();
        return;
      }
      oversizeChunks += 1;
      controller.enqueue(chunk32k);
    },
  });
  let oversizeDelivered = false;
  let oversizeErrored = false;
  let oversizeClosed = false;
  await new Promise((resolve) => {
    const es = EventSource.from(oversizeStream);
    es.addEventListener('message', () => {
      oversizeDelivered = true;
    });
    es.addEventListener('error', () => {
      oversizeErrored = true;
      oversizeClosed = es.readyState === EventSource.CLOSED;
      resolve();
    });
  });

  // 4. EOF line-ending semantics (single CR/LF/CRLF -> 0 events; double -> 1 event; split CRLF).
  async function collectStreamEvents(chunks) {
    let i = 0;
    const stream = new ReadableStream({
      pull(controller) {
        if (i >= chunks.length) {
          controller.close();
          return;
        }
        controller.enqueue(chunks[i++]);
      },
    });
    const out = [];
    await new Promise((resolve) => {
      const es = EventSource.from(stream);
      es.addEventListener('message', (ev) => out.push(ev.data));
      es.addEventListener('error', () => resolve());
      const timer = setInterval(() => {
        if (es.readyState === EventSource.CLOSED) {
          clearInterval(timer);
          resolve();
        }
      }, 5);
    });
    return out;
  }

  const enc = new TextEncoder();
  const eofSingleCr = await collectStreamEvents([enc.encode('data: x\\r')]);
  const eofSingleLf = await collectStreamEvents([enc.encode('data: x\\n')]);
  const eofSingleCrlf = await collectStreamEvents([enc.encode('data: x\\r\\n')]);
  const eofSingleSplitCrlf = await collectStreamEvents([enc.encode('data: x\\r'), enc.encode('\\n')]);
  const eofDoubleCr = await collectStreamEvents([enc.encode('data: x\\r\\r')]);
  const eofDoubleLf = await collectStreamEvents([enc.encode('data: x\\n\\n')]);
  const eofDoubleCrlf = await collectStreamEvents([enc.encode('data: x\\r\\n\\r\\n')]);
  const eofDoubleSplitCrlf = await collectStreamEvents([
    enc.encode('data: x\\r'),
    enc.encode('\\n\\r'),
    enc.encode('\\n'),
  ]);
  const eofCrlfThenCr = await collectStreamEvents([enc.encode('data: x\\r\\n'), enc.encode('\\r')]);
  const eofStreamOk =
    eofSingleCr.length === 0 &&
    eofSingleLf.length === 0 &&
    eofSingleCrlf.length === 0 &&
    eofSingleSplitCrlf.length === 0 &&
    eofDoubleCr.length === 1 &&
    eofDoubleCr[0] === 'x' &&
    eofDoubleLf.length === 1 &&
    eofDoubleLf[0] === 'x' &&
    eofDoubleCrlf.length === 1 &&
    eofDoubleCrlf[0] === 'x' &&
    eofDoubleSplitCrlf.length === 1 &&
    eofDoubleSplitCrlf[0] === 'x' &&
    eofCrlfThenCr.length === 1 &&
    eofCrlfThenCr[0] === 'x';

  // 5. BOM chunk-boundary invariance (0, 1, and 2 UTF-8 BOMs across all prefix splits + empty chunks
  //    + string chunks): HTML SSE strips at most ONE leading BOM.
  const bom = new Uint8Array([0xef, 0xbb, 0xbf]);
  const dataX = enc.encode('data: x\\n\\n');
  function concatBytes(...parts) {
    let total = 0;
    for (const p of parts) total += p.byteLength;
    const out = new Uint8Array(total);
    let off = 0;
    for (const p of parts) {
      out.set(p, off);
      off += p.byteLength;
    }
    return out;
  }
  const zeroBomBytes = dataX;
  const oneBomBytes = concatBytes(bom, dataX);
  const twoBomBytes = concatBytes(bom, bom, dataX);

  let bomStreamOk = true;
  for (const [bytes, expected] of [
    [zeroBomBytes, ['x']],
    [oneBomBytes, ['x']],
    [twoBomBytes, []],
  ]) {
    const whole = await collectStreamEvents([bytes]);
    if (whole.length !== expected.length || whole[0] !== expected[0]) bomStreamOk = false;

    const byteByByte = [];
    for (let b = 0; b < bytes.byteLength; b++) {
      byteByByte.push(new Uint8Array(0));
      byteByByte.push(bytes.subarray(b, b + 1));
    }
    const splitAll = await collectStreamEvents(byteByByte);
    if (splitAll.length !== expected.length || splitAll[0] !== expected[0]) bomStreamOk = false;

    for (let cut = 0; cut <= Math.min(8, bytes.byteLength); cut++) {
      const twoParts = await collectStreamEvents([
        new Uint8Array(0),
        bytes.subarray(0, cut),
        new Uint8Array(0),
        bytes.subarray(cut),
      ]);
      if (twoParts.length !== expected.length || twoParts[0] !== expected[0]) bomStreamOk = false;
    }
  }
  const strOneBom = await collectStreamEvents(['', '\\uFEFF', 'data: x\\n\\n']);
  const strTwoBomWhole = await collectStreamEvents(['\\uFEFF\\uFEFFdata: x\\n\\n']);
  const strTwoBomSplit = await collectStreamEvents(['', '\\uFEFF', '\\uFEFFdata: x\\n\\n']);
  if (
    strOneBom.length !== 1 ||
    strOneBom[0] !== 'x' ||
    strTwoBomWhole.length !== 0 ||
    strTwoBomSplit.length !== 0
  ) {
    bomStreamOk = false;
  }

  return {
    utf8Ok:
      utf8Events.length === 3 &&
      utf8Events[0].type === 'utf8' &&
      utf8Events[0].data === 'A\\u4e2d\\uD83D\\uDE00B' &&
      utf8Events[0].id === 'u-1' &&
      utf8Events[1].data === 'line1\\nline2' &&
      utf8Events[1].id === 'u-1' &&
      utf8Events[2].data === 'final',
    cumulativeOk: cumulativeCount === 20 && cumulativeBytes === 20 * 65536,
    exactOneMiBOk: !exactMaxErrored && exactMaxLen === 1048576 - 6,
    oneMiBPlusOneRejectedOk: !plusOneDelivered && plusOneErrored && plusOneClosed,
    oversizeRejectedOk: !oversizeDelivered && oversizeErrored && oversizeClosed,
    eofStreamOk,
    bomStreamOk,
  };
}

async function testLiveEventSource() {
  // 1. Reconnect with Last-Event-ID + custom event + open event
  let opened = 0;
  const seen = [];
  await new Promise((resolve, reject) => {
    const es = new EventSource(ORIGIN + '/sse-reconnect');
    const timeout = setTimeout(() => {
      es.close();
      reject(new Error('sse-reconnect timeout'));
    }, 5000);
    es.addEventListener('open', () => {
      opened += 1;
    });
    es.addEventListener('greeting', (ev) => {
      seen.push({ type: ev.type, data: ev.data, id: ev.lastEventId });
    });
    es.addEventListener('message', (ev) => {
      seen.push({ type: ev.type, data: ev.data, id: ev.lastEventId });
      if (ev.lastEventId === 'ev-2') {
        clearTimeout(timeout);
        es.close();
        resolve();
      }
    });
  });

  // 2. Zero reconnect after close()
  let closedStateOk = false;
  await new Promise((resolve, reject) => {
    const es = new EventSource(ORIGIN + '/sse-no-reconnect');
    const timeout = setTimeout(() => {
      es.close();
      reject(new Error('sse-no-reconnect timeout'));
    }, 5000);
    es.addEventListener('message', (ev) => {
      if (ev.data === 'single') {
        clearTimeout(timeout);
        es.close();
        closedStateOk = es.readyState === EventSource.CLOSED;
        resolve();
      }
    });
  });
  await new Promise((r) => setTimeout(r, 150));

  // 3. Non-event-stream MIME type (200 text/plain) and 404 fail closed with CLOSED & 0 reconnects.
  let badMimeClosed = false;
  await new Promise((resolve, reject) => {
    const es = new EventSource(ORIGIN + '/sse-bad-mime');
    const timeout = setTimeout(() => {
      es.close();
      reject(new Error('sse-bad-mime timeout'));
    }, 5000);
    es.addEventListener('error', () => {
      clearTimeout(timeout);
      badMimeClosed = es.readyState === EventSource.CLOSED;
      resolve();
    });
  });
  let status404Closed = false;
  await new Promise((resolve, reject) => {
    const es = new EventSource(ORIGIN + '/sse-404');
    const timeout = setTimeout(() => {
      es.close();
      reject(new Error('sse-404 timeout'));
    }, 5000);
    es.addEventListener('error', () => {
      clearTimeout(timeout);
      status404Closed = es.readyState === EventSource.CLOSED;
      resolve();
    });
  });
  await new Promise((r) => setTimeout(r, 120));

  // 4. Unicode / Latin-1 / ASCII / empty-reset Last-Event-ID reconnection over HTTP,
  //    while public Headers and fetch() still reject >0xFF ByteString values.
  async function runReconnectCase(which, targetData) {
    const events = [];
    await new Promise((resolve, reject) => {
      const es = new EventSource(ORIGIN + '/sse-reconnect-id?case=' + which);
      const timeout = setTimeout(() => {
        es.close();
        reject(new Error('sse-reconnect-id timeout: ' + which));
      }, 5000);
      es.addEventListener('message', (ev) => {
        events.push({ data: ev.data, id: ev.lastEventId });
        if (ev.data === targetData) {
          clearTimeout(timeout);
          es.close();
          resolve();
        }
      });
    });
    return events;
  }

  const unicodeEvents = await runReconnectCase('unicode', 'second-unicode');
  const latin1Events = await runReconnectCase('latin1', 'second-latin1');
  const asciiEvents = await runReconnectCase('ascii', 'second-ascii');
  const resetEvents = await runReconnectCase('reset', 'second-reset');

  let publicHeadersStillRejectsUnicode = false;
  try {
    new Headers({ 'Last-Event-ID': '\\u96ea' });
  } catch (e) {
    publicHeadersStillRejectsUnicode = e instanceof TypeError;
  }
  const publicFetchUnicodeRejected = (
    await expectRejects(() =>
      fetch(ORIGIN + '/sse-no-reconnect', { headers: { 'Last-Event-ID': '\\u96ea' } }),
    )
  ).rejected;

  // 5. Live HTTP EOF & BOM handling (close on first reconnect error event to observe 1st response).
  async function collectSingleHttpSse(pathAndQuery) {
    const events = [];
    await new Promise((resolve, reject) => {
      const es = new EventSource(ORIGIN + pathAndQuery);
      const timeout = setTimeout(() => {
        es.close();
        reject(new Error('single HTTP SSE timeout: ' + pathAndQuery));
      }, 5000);
      es.addEventListener('message', (ev) => events.push(ev.data));
      es.addEventListener('error', () => {
        clearTimeout(timeout);
        es.close();
        resolve();
      });
    });
    return events;
  }

  const httpSingleCr = await collectSingleHttpSse('/sse-eof?mode=single-cr');
  const httpSingleLf = await collectSingleHttpSse('/sse-eof?mode=single-lf');
  const httpSingleCrlf = await collectSingleHttpSse('/sse-eof?mode=single-crlf');
  const httpDoubleCr = await collectSingleHttpSse('/sse-eof?mode=double-cr');
  const httpDoubleLf = await collectSingleHttpSse('/sse-eof?mode=double-lf');
  const httpDoubleCrlf = await collectSingleHttpSse('/sse-eof?mode=double-crlf');
  const httpEofOk =
    httpSingleCr.length === 0 &&
    httpSingleLf.length === 0 &&
    httpSingleCrlf.length === 0 &&
    httpDoubleCr.length === 1 &&
    httpDoubleCr[0] === 'x' &&
    httpDoubleLf.length === 1 &&
    httpDoubleLf[0] === 'x' &&
    httpDoubleCrlf.length === 1 &&
    httpDoubleCrlf[0] === 'x';

  const httpBom1 = await collectSingleHttpSse('/sse-bom?count=1');
  const httpBom2Whole = await collectSingleHttpSse('/sse-bom?count=2');
  const httpBom2Split = await collectSingleHttpSse('/sse-bom?count=2&split=1');
  const httpBomOk =
    httpBom1.length === 1 &&
    httpBom1[0] === 'x' &&
    httpBom2Whole.length === 0 &&
    httpBom2Split.length === 0;

  // 5. HTML per-event task queuing: chunking boundaries must not change event/microtask
  //    order, and calling close() inside a microtask scheduled by event 1 must prevent
  //    event 2 from ever firing (whether sent coalesced in one write or split across two).
  async function runChunkingMicrotaskClose(mode) {
    const received = [];
    await new Promise((resolve, reject) => {
      const es = new EventSource(ORIGIN + '/sse-chunking?mode=' + mode);
      const timeout = setTimeout(() => {
        es.close();
        reject(new Error('sse-chunking microtask close timeout: ' + mode));
      }, 5000);
      es.addEventListener('message', (ev) => {
        received.push(ev.data);
        if (received.length === 1) {
          Promise.resolve().then(() => {
            es.close();
            setTimeout(() => {
              clearTimeout(timeout);
              resolve();
            }, 60);
          });
        }
      });
    });
    return received;
  }

  async function runChunkingMicrotaskOrder(mode) {
    const order = [];
    await new Promise((resolve, reject) => {
      const es = new EventSource(ORIGIN + '/sse-chunking?mode=' + mode);
      const timeout = setTimeout(() => {
        es.close();
        reject(new Error('sse-chunking microtask order timeout: ' + mode));
      }, 5000);
      es.addEventListener('message', (ev) => {
        order.push('msg:' + ev.data);
        Promise.resolve().then(() => {
          order.push('micro:' + ev.data);
          if (ev.data === 'second') {
            clearTimeout(timeout);
            es.close();
            resolve();
          }
        });
      });
    });
    return order;
  }

  const closeCoalesced = await runChunkingMicrotaskClose('coalesced');
  const closeSplit = await runChunkingMicrotaskClose('split');
  const orderCoalesced = await runChunkingMicrotaskOrder('coalesced');
  const orderSplit = await runChunkingMicrotaskOrder('split');
  const streamCloseReceived = [];
  await new Promise((resolve, reject) => {
    const stream = new ReadableStream({
      start(controller) {
        controller.enqueue(new TextEncoder().encode('data: first\\n\\ndata: second\\n\\n'));
        controller.close();
      },
    });
    const es = EventSource.from(stream);
    const timeout = setTimeout(() => {
      es.close();
      reject(new Error('EventSource.from coalesced microtask close timeout'));
    }, 5000);
    es.addEventListener('message', (ev) => {
      streamCloseReceived.push(ev.data);
      if (streamCloseReceived.length === 1) {
        Promise.resolve().then(() => {
          es.close();
          setTimeout(() => {
            clearTimeout(timeout);
            resolve();
          }, 40);
        });
      }
    });
  });
  const chunkingTaskQueueOk =
    closeCoalesced.length === 1 &&
    closeCoalesced[0] === 'first' &&
    closeSplit.length === 1 &&
    closeSplit[0] === 'first' &&
    streamCloseReceived.length === 1 &&
    streamCloseReceived[0] === 'first' &&
    JSON.stringify(orderCoalesced) ===
      JSON.stringify(['msg:first', 'micro:first', 'msg:second', 'micro:second']) &&
    JSON.stringify(orderSplit) ===
      JSON.stringify(['msg:first', 'micro:first', 'msg:second', 'micro:second']);

  return {
    reconnectOk:
      opened >= 2 &&
      seen.length === 2 &&
      seen[0].type === 'greeting' &&
      seen[0].data === 'hello-one' &&
      seen[0].id === 'ev-1' &&
      seen[1].data === 'hello-two' &&
      seen[1].id === 'ev-2',
    closedStateOk,
    badMimeClosed,
    status404Closed,
    unicodeReconnectOk:
      unicodeEvents.length === 2 &&
      unicodeEvents[0].data === 'first-unicode' &&
      unicodeEvents[0].id === '\\u96ea' &&
      unicodeEvents[1].data === 'second-unicode' &&
      unicodeEvents[1].id === '\\u96ea',
    latin1ReconnectOk:
      latin1Events.length === 2 &&
      latin1Events[0].id === '\\u00e9' &&
      latin1Events[1].data === 'second-latin1',
    asciiReconnectOk:
      asciiEvents.length === 2 &&
      asciiEvents[0].id === 'abc' &&
      asciiEvents[1].data === 'second-ascii',
    resetReconnectOk:
      resetEvents.length === 3 &&
      resetEvents[0].id === 'init' &&
      resetEvents[1].id === '' &&
      resetEvents[2].data === 'second-reset' &&
      resetEvents[2].id === '',
    publicHeadersStillRejectsUnicode,
    publicFetchUnicodeRejected,
    httpEofOk,
    httpBomOk,
    chunkingTaskQueueOk,
  };
}

async function testBrandTakeBodyStream() {
  const res = await fetch(ORIGIN + '/brand-stream');
  const cloned = res.clone();
  const [t1, t2] = await Promise.all([res.text(), cloned.text()]);
  return {
    brandOk:
      res instanceof Response &&
      res.status === 200 &&
      t1 === 'chunk-alpha-chunk-beta' &&
      t2 === 'chunk-alpha-chunk-beta',
  };
}

export default {
  async fetch(request) {
    const url = new URL(request.url);
    if (url.pathname === '/run-core') {
      const stage2 = await testStage2();
      const fromStream = await testEventSourceFromStream();
      const liveEs = await testLiveEventSource();
      const brand = await testBrandTakeBodyStream();
      return Response.json({ stage2, fromStream, liveEs, brand });
    }
    if (url.pathname === '/finality-unclosed') {
      // Intentionally do NOT call es.close() before returning the Response:
      // response-production finality must close the EventSource automatically.
      const first = await new Promise((resolve, reject) => {
        const es = new EventSource(ORIGIN + '/sse-finality');
        const timeout = setTimeout(() => reject(new Error('finality timeout')), 5000);
        es.addEventListener('message', (ev) => {
          clearTimeout(timeout);
          resolve(ev.data);
        });
      });
      return Response.json({ first });
    }
    if (url.pathname === '/finality-cancel') {
      const stream = new ReadableStream({
        start(controller) {
          const enc = new TextEncoder();
          const es = new EventSource(ORIGIN + '/sse-cancel');
          es.addEventListener('message', (ev) => {
            try {
              controller.enqueue(enc.encode(ev.data + '\\n'));
            } catch {}
          });
        },
      });
      return new Response(stream, {
        status: 200,
        headers: { 'content-type': 'text/plain' },
      });
    }
    if (url.pathname === '/finality-early-cancel') {
      const stream = new ReadableStream({
        start(controller) {
          const enc = new TextEncoder();
          const es = new EventSource(ORIGIN + '/sse-early-cancel');
          es.addEventListener('open', () => {
            try {
              controller.enqueue(enc.encode('opened\\n'));
            } catch {}
          });
          // Periodic keepalive write so HTTP/1.1 host observes downstream TCP RST/FIN
          // even while the upstream SSE origin has emitted zero events.
          const tick = setInterval(() => {
            if (es.readyState === EventSource.CLOSED) {
              clearInterval(tick);
              return;
            }
            try {
              controller.enqueue(enc.encode('.'));
            } catch {
              clearInterval(tick);
            }
          }, 25);
        },
      });
      return new Response(stream, {
        status: 200,
        headers: { 'content-type': 'text/plain' },
      });
    }
    return new Response('not found', { status: 404 });
  },
};
`;
}

async function testTopLevelEventSourceDenied(hostBin, workerBin, tmpRoot, origin) {
  // 1. Caught at top level: must synchronously throw WORKERLET_TOP_LEVEL_IO_DENIED with 0 origin hits.
  const caughtDir = path.join(tmpRoot, 'top-level-es-caught');
  fs.mkdirSync(caughtDir, { recursive: true });
  fs.writeFileSync(
    path.join(caughtDir, 'bundle.mjs'),
    `
let topErr = null;
try {
  new EventSource('http://127.0.0.1:${origin.port}/sse-no-reconnect');
} catch (e) {
  topErr = { name: e?.name ?? '', message: String(e?.message ?? e) };
}
export default {
  fetch() {
    return Response.json({ topErr });
  },
};
`,
    'utf8',
  );
  fs.writeFileSync(
    path.join(caughtDir, 'workerlet.json'),
    JSON.stringify({
      apiVersion: 'workerlet/app-v4',
      permissions: { fetch: { allow: [`127.0.0.1:${origin.port}`] } },
    }),
    'utf8',
  );
  const caughtHost = await startHost(hostBin, workerBin, caughtDir);
  try {
    const r = await httpGet(caughtHost.port, '/');
    assert.equal(r.status, 200);
    const body = JSON.parse(r.body);
    assert.equal(body.topErr?.name, 'TypeError');
    assert.match(body.topErr?.message ?? '', /WORKERLET_TOP_LEVEL_IO_DENIED/);
  } finally {
    await stopHost(caughtHost.child);
  }
  assert.equal(
    origin.stats.noReconnectHits,
    0,
    'denied top-level EventSource must make 0 origin hits',
  );

  // 2. Uncaught at top level: worker must fail startup before READY with 0 origin hits.
  const uncaughtDir = path.join(tmpRoot, 'top-level-es-uncaught');
  fs.mkdirSync(uncaughtDir, { recursive: true });
  fs.writeFileSync(
    path.join(uncaughtDir, 'bundle.mjs'),
    `new EventSource('http://127.0.0.1:${origin.port}/sse-no-reconnect');\nexport default { fetch() { return new Response('bad'); } };\n`,
    'utf8',
  );
  fs.writeFileSync(
    path.join(uncaughtDir, 'workerlet.json'),
    JSON.stringify({
      apiVersion: 'workerlet/app-v4',
      permissions: { fetch: { allow: [`127.0.0.1:${origin.port}`] } },
    }),
    'utf8',
  );
  let failed = false;
  try {
    const h = await startHost(hostBin, workerBin, uncaughtDir);
    await stopHost(h.child);
  } catch {
    failed = true;
  }
  assert.equal(failed, true, 'uncaught top-level EventSource must fail startup');
  assert.equal(
    origin.stats.noReconnectHits,
    0,
    'uncaught top-level EventSource must make 0 origin hits',
  );
}

async function waitUntil(pred, timeoutMs, label) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    if (pred()) return;
    await new Promise((r) => setTimeout(r, 20));
  }
  throw new Error(`Timed out waiting for: ${label}`);
}

async function main() {
  const { host: hostBin, worker: workerBin } = parseArgs(process.argv);
  const tmpRoot = fs.mkdtempSync(path.join(os.tmpdir(), 'workerlet-v050-s2s3-'));
  const origin = await startSseOrigin();
  try {
    await testTopLevelEventSourceDenied(hostBin, workerBin, tmpRoot, origin);

    const appDir = path.join(tmpRoot, 'main-app');
    fs.mkdirSync(appDir, { recursive: true });
    fs.writeFileSync(
      path.join(appDir, 'bundle.mjs'),
      buildMainBundle(`http://127.0.0.1:${origin.port}`),
      'utf8',
    );
    fs.writeFileSync(
      path.join(appDir, 'workerlet.json'),
      JSON.stringify({
        apiVersion: 'workerlet/app-v4',
        permissions: { fetch: { allow: [`127.0.0.1:${origin.port}`] } },
      }),
      'utf8',
    );

    const host = await startHost(hostBin, workerBin, appDir);
    try {
      const coreRes = await httpGet(host.port, '/run-core');
      assert.equal(coreRes.status, 200, `run-core failed: ${coreRes.body}`);
      const core = JSON.parse(coreRes.body);
      for (const [group, obj] of Object.entries(core)) {
        for (const [k, v] of Object.entries(obj)) {
          assert.equal(v, true, `${group}.${k} failed: ${JSON.stringify(obj)}`);
        }
      }
      assert.equal(origin.stats.reconnectHits, 2, 'EventSource must reconnect once');
      assert.deepEqual(
        origin.stats.reconnectLastIds,
        [null, 'ev-1'],
        'Last-Event-ID must propagate',
      );
      assert.equal(
        origin.stats.idReconnect.unicode.hits,
        2,
        'Unicode Last-Event-ID must reconnect once',
      );
      assert.deepEqual(
        origin.stats.idReconnect.unicode.rawHex,
        [null, 'E99BAA'],
        'Unicode Last-Event-ID must send UTF-8 bytes E9 9B AA on the wire',
      );
      assert.equal(
        origin.stats.idReconnect.latin1.hits,
        2,
        'Latin-1 Last-Event-ID must reconnect once',
      );
      assert.deepEqual(
        origin.stats.idReconnect.latin1.rawHex,
        [null, 'C3A9'],
        'Latin-1 Last-Event-ID must send UTF-8 bytes C3 A9 on the wire',
      );
      assert.equal(
        origin.stats.idReconnect.ascii.hits,
        2,
        'ASCII Last-Event-ID must reconnect once',
      );
      assert.deepEqual(
        origin.stats.idReconnect.ascii.rawHex,
        [null, '616263'],
        'ASCII Last-Event-ID must send bytes 61 62 63 on the wire',
      );
      assert.equal(origin.stats.idReconnect.reset.hits, 2, 'Empty id: reset must reconnect once');
      assert.deepEqual(
        origin.stats.idReconnect.reset.rawHex,
        [null, null],
        'Empty id: reset must omit Last-Event-ID header on reconnect',
      );
      assert.equal(origin.stats.noReconnectHits, 1, 'closed EventSource must never reconnect');
      assert.equal(
        origin.stats.badMimeHits,
        1,
        'non-SSE MIME response must fail closed with 0 reconnects',
      );
      assert.equal(
        origin.stats.status404Hits,
        1,
        '404 SSE response must fail closed with 0 reconnects',
      );
      assert.equal(
        origin.stats.redirectDeniedHits,
        1,
        '302 redirect to denied IP must hit origin once then reject',
      );
      assert.equal(origin.stats.brandHits, 1, 'brand stream hit origin once');

      // Response-production finality: unclosed EventSource must close once response ends
      const finRes = await httpGet(host.port, '/finality-unclosed');
      assert.equal(finRes.status, 200, `finality-unclosed failed: ${finRes.body}`);
      assert.equal(JSON.parse(finRes.body).first, 'ready');
      await waitUntil(
        () => origin.stats.finalityClosed >= 1,
        3000,
        'unclosed EventSource upstream socket close on response finality',
      );
      await new Promise((r) => setTimeout(r, 150));
      assert.equal(
        origin.stats.finalityHits,
        1,
        'finality-closed EventSource must not reconnect after response end',
      );

      // Downstream cancel finality: aborting streaming HTTP response closes EventSource
      await new Promise((resolve, reject) => {
        const req = http.get(
          { host: '127.0.0.1', port: host.port, path: '/finality-cancel', agent: false },
          (res) => {
            res.once('data', () => {
              req.destroy();
              resolve();
            });
          },
        );
        req.on('error', () => resolve());
        setTimeout(() => reject(new Error('cancel stream timeout')), 5000);
      });
      await waitUntil(
        () => origin.stats.cancelClosed >= 1,
        3000,
        'downstream-cancelled EventSource upstream socket close',
      );
      await new Promise((r) => setTimeout(r, 150));
      assert.equal(
        origin.stats.cancelHits,
        1,
        'cancelled EventSource must not reconnect after downstream cancel',
      );

      // Downstream cancel BEFORE first SSE event arrives: closes upstream cleanly with 0 reconnects.
      await new Promise((resolve, reject) => {
        const req = http.get(
          { host: '127.0.0.1', port: host.port, path: '/finality-early-cancel', agent: false },
          (res) => {
            res.once('data', () => {
              req.destroy();
              resolve();
            });
          },
        );
        req.on('error', () => resolve());
        setTimeout(() => reject(new Error('early cancel stream timeout')), 5000);
      });
      await waitUntil(
        () => origin.stats.earlyCancelClosed >= 1,
        3000,
        'pre-first-event cancelled EventSource upstream socket close',
      );
      await new Promise((r) => setTimeout(r, 150));
      assert.equal(
        origin.stats.earlyCancelHits,
        1,
        'pre-first-event cancelled EventSource must not reconnect',
      );
    } finally {
      await stopHost(host.child);
    }

    console.log('PASS: v0.5.0 Stage 2 & Stage 3 contracts verified');
  } finally {
    origin.closeAll();
    fs.rmSync(tmpRoot, { recursive: true, force: true });
  }
}

main().catch((err) => {
  console.error('FAIL:', err);
  process.exit(1);
});
