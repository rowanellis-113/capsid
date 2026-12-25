// Native workerlet v0.5.0 Module Worker showcase (workerlet/app-v3).
// Demonstrates fetch(request, env, ctx), recursively frozen generation-stable
// env (plain vars, secret valueFrom, explicit Binding envName, raw hyphenated
// Binding ID), per-request ExecutionContext / ctx.waitUntil() tails, and
// dual-branch 101 WebSocket + waitUntil owner isolation.

let previousEnv = null;
let previousCtx = null;
let envCheckCount = 0;

async function handleEnv(request, env, receiverIsDefault) {
  // Capture per-request ID synchronously before the first await so concurrent
  // POST /env requests never share a KV key.
  const checkId = ++envCheckCount;
  const sameEnvAsPrevious = previousEnv === null ? true : env === previousEnv;
  previousEnv = env;

  const kv = env['kv-store'];
  const audit = env.AUDIT;

  const bodyText = request.method === 'POST' ? await request.text() : '';
  const payload = bodyText || 'bodyless-fast-path';
  const kvKey = `probe-${request.method.toLowerCase()}-${checkId}`;
  await kv.put({ key: kvKey, value: payload });
  const kvStored = await kv.get(kvKey);
  const digestProbe = await audit.digestCheck(`${request.method}:${payload}`);

  let envMutationBlocked = false;
  try {
    env.MUTATED = 'nope';
  } catch (err) {
    envMutationBlocked = err instanceof TypeError;
  }

  const checks = {
    receiverIsDefault,
    sameEnvAsPrevious,
    envFrozen: Object.isFrozen(env),
    auditBindingFrozen: Object.isFrozen(audit) && Object.isFrozen(audit.record),
    hyphenBindingFrozen: Object.isFrozen(kv) && Object.isFrozen(kv.put),
    envMutationBlocked,
    plainValueInjected: env.PUBLIC_ORIGIN === 'https://api.workerlet.example',
    secretValueInjected:
      typeof env.API_TOKEN === 'string' && env.API_TOKEN.trim() === 'workerlet-demo-api-token-v050',
    bindingSecretNotLeakedToEnv: !('auditSecret' in env) && !('audit-secret' in env),
    kvRoundTripOk: kvStored === payload,
    auditDigestIsolated:
      digestProbe.service === 'module-worker-showcase' &&
      digestProbe.secretConfigured === true &&
      typeof digestProbe.digest === 'string' &&
      digestProbe.digest.length === 64,
  };

  return Response.json({
    ok: Object.values(checks).every(Boolean),
    method: request.method,
    checkId,
    kvKey,
    payload,
    auditDigest: digestProbe.digest,
    userAgent: navigator.userAgent,
    checks,
  });
}

function handleCtx(ctx) {
  const freshCtx = previousCtx === null ? true : ctx !== previousCtx;
  let staleCtxRejected = true;
  if (previousCtx !== null) {
    staleCtxRejected = false;
    try {
      previousCtx.waitUntil(Promise.resolve('stale'));
    } catch (err) {
      staleCtxRejected = err instanceof TypeError;
    }
  }

  const constructorHidden = typeof globalThis.ExecutionContext === 'undefined';
  let ctorThrows = false;
  try {
    new ctx.constructor();
  } catch (err) {
    ctorThrows = err instanceof TypeError;
  }

  let missingArgThrows = false;
  try {
    ctx.waitUntil();
  } catch (err) {
    missingArgThrows = err instanceof TypeError;
  }

  let badBrandThrows = false;
  try {
    ctx.waitUntil.call({}, Promise.resolve('bad-brand'));
  } catch (err) {
    badBrandThrows = err instanceof TypeError;
  }

  const proto = Object.getPrototypeOf(ctx);
  ctx.requestTag = 'extensible-instance-ok';

  const hadPreviousCtx = previousCtx !== null;
  previousCtx = ctx;

  const checks = {
    freshCtx,
    constructorHidden,
    ctorName: ctx.constructor?.name === 'ExecutionContext',
    ctorThrows,
    protoFrozen: Object.isFrozen(proto),
    instanceExtensible: Object.isExtensible(ctx) && ctx.requestTag === 'extensible-instance-ok',
    missingArgThrows,
    badBrandThrows,
    staleCtxRejected,
  };

  return Response.json({
    ok: Object.values(checks).every(Boolean),
    hadPreviousCtx,
    checks,
  });
}

async function handleWaitUntil(request, env, ctx) {
  if (request.method !== 'POST') {
    return Response.json({ ok: false, error: 'use POST /wait-until' }, { status: 405 });
  }
  const payload = await request.json();
  const eventId = String(payload?.id || `evt-${Date.now()}`);
  const webhookUrl = typeof payload?.webhook === 'string' ? payload.webhook : '';
  const delayMs = Number.isFinite(payload?.delayMs)
    ? Math.max(20, Math.min(2000, payload.delayMs))
    : 120;

  // Task 1: delayed background Binding RPC + optional outbound webhook delivery.
  ctx.waitUntil(
    (async () => {
      await new Promise((resolve) => setTimeout(resolve, delayMs));
      let webhookStatus = 0;
      if (webhookUrl) {
        const res = await fetch(webhookUrl, {
          method: 'POST',
          headers: { 'content-type': 'application/json' },
          body: JSON.stringify({
            eventId,
            origin: env.PUBLIC_ORIGIN,
            kind: 'waitUntil-tail',
          }),
        });
        webhookStatus = res.status;
        await res.text();
      }
      await env.AUDIT.record({
        id: eventId,
        kind: 'http-tail',
        webhookStatus,
      });
    })(),
  );

  // Task 2: rejected tail promise must settle cleanly without breaking the
  // already-sent 202 response or poisoning the worker.
  ctx.waitUntil(Promise.reject(new Error(`non-fatal-tail-error:${eventId}`)));

  return Response.json(
    {
      ok: true,
      accepted: true,
      eventId,
      delayMs,
    },
    { status: 202 },
  );
}

async function handleWaitUntilStatus(request, env) {
  const id = new URL(request.url).searchParams.get('id');
  if (!id) {
    return Response.json({ ok: false, error: 'provide ?id=<eventId>' }, { status: 400 });
  }
  const entry = await env.AUDIT.get(id);
  return Response.json({
    ok: true,
    found: entry !== null,
    entry,
  });
}

function handleWsWithTail(request, env, ctx) {
  if (request.headers.get('upgrade')?.toLowerCase() !== 'websocket') {
    return new Response('Expected Upgrade: websocket request', { status: 426 });
  }
  const eventId = new URL(request.url).searchParams.get('id') || `ws-${Date.now()}`;

  // Dual-branch 101 + waitUntil owner split: this tail runs under the HTTP
  // invocation owner while the WebSocket runs under its own connection owner.
  ctx.waitUntil(
    (async () => {
      await new Promise((resolve) => setTimeout(resolve, 60));
      await env.AUDIT.record({
        id: eventId,
        kind: 'ws-upgrade-tail',
        webhookStatus: 0,
      });
    })(),
  );

  const [client, server] = Object.values(new WebSocketPair());
  server.accept();
  server.addEventListener('message', (event) => {
    server.send(`ws-tail:${eventId}:${event.data}`);
  });
  return new Response(null, { status: 101, webSocket: client });
}

const handler = {
  async fetch(request, env, ctx) {
    const { pathname } = new URL(request.url);
    const receiverIsDefault = this === handler;

    switch (pathname) {
      case '/':
        return Response.json({
          name: 'workerlet Module Worker Showcase (workerlet/app-v3)',
          userAgent: navigator.userAgent,
          routes: ['/env', '/ctx', '/wait-until', '/wait-until/status', '/ws-tail'],
        });
      case '/env':
        return handleEnv(request, env, receiverIsDefault);
      case '/ctx':
        return handleCtx(ctx);
      case '/wait-until':
        return handleWaitUntil(request, env, ctx);
      case '/wait-until/status':
        return handleWaitUntilStatus(request, env);
      case '/ws-tail':
        return handleWsWithTail(request, env, ctx);
      default:
        return Response.json({ error: 'not found', pathname }, { status: 404 });
    }
  },
};

export default handler;
