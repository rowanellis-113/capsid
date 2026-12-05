// Each observation runs inside the built Worker. The driver compares its serialized
// value with the independently declared contract outside the Worker.
const fetchSpec =
  'https://fetch.spec.whatwg.org/commit-snapshots/d6b1dec85d149401525a3b0f16fe1022a8733218/';
const request = fetchSpec + '#dom-request';
const headers = fetchSpec + '#concept-headers-guard';
const redirect = fetchSpec + '#dom-response-redirect';
const body = fetchSpec + '#body-mixin';
const url = 'https://example.test/items';

function v042Regression(observed) {
  return { baseline: 'v0.4.2', due: 'v0.4.3', observed, open: false };
}

function caught(action) {
  try {
    action();
    return 'accepted';
  } catch (error) {
    return error.name;
  }
}

async function readText(value) {
  try {
    return await value.text();
  } catch (error) {
    return { error: error.name };
  }
}

// The source defines the oracle. A Capsid-only rule supplies a design reference
// instead. An intentional standards deviation also supplies standardExpected.
export const rules = [
  {
    id: 'REQ-01',
    family: 'Request',
    name: 'Invalid method token',
    standard: request,
    expected: 'TypeError',
    repair: v042Regression('accepted'),
    observe: ({ make }) => caught(() => make({ method: 'two words' })),
  },
  {
    id: 'REQ-02',
    family: 'Request',
    name: 'PUT in no-cors mode',
    standard: request,
    expected: 'TypeError',
    repair: v042Regression('accepted'),
    observe: ({ make }) => caught(() => make({ method: 'PUT', mode: 'no-cors' })),
  },
  {
    id: 'REQ-03',
    family: 'Request',
    name: 'Present empty GET body',
    standard: request,
    expected: 'TypeError',
    repair: v042Regression('accepted'),
    observe: ({ make }) => caught(() => make({ method: 'GET', body: '' })),
  },
  {
    id: 'REQ-04',
    family: 'Request',
    name: 'Dependent signal identity and abort reason',
    standard: request,
    expected: [true, true, true, true, 'stopped', 'stopped'],
    repair: v042Regression([false, false, true, true, 'stopped', 'stopped']),
    observe({ make }) {
      const controller = new AbortController();
      const source = make({ signal: controller.signal });
      const copy = source.clone();
      controller.abort('stopped');
      return [
        source.signal !== controller.signal,
        copy.signal !== source.signal,
        source.signal.aborted,
        copy.signal.aborted,
        source.signal.reason,
        copy.signal.reason,
      ];
    },
  },
  {
    id: 'REQ-05',
    family: 'Request',
    name: 'Failed GET override preserves the source',
    standard: request,
    expected: ['TypeError', false, 'alpha'],
    repair: v042Regression(['TypeError', true, { error: 'TypeError' }]),
    async observe({ make }) {
      const source = make({ method: 'POST', body: 'alpha' });
      const outcome = caught(() => new Request(source, { method: 'GET' }));
      return [outcome, source.bodyUsed, await readText(source)];
    },
  },
  {
    id: 'REQ-06',
    family: 'Request',
    name: 'No-cors POST is accepted and normalized',
    standard: request,
    expected: 'POST',
    observe: ({ make }) => make({ method: 'post', mode: 'no-cors' }).method,
  },
  {
    id: 'HDR-01',
    family: 'Headers',
    name: 'No-cors request header guard',
    standard: headers,
    expected: false,
    repair: v042Regression(true),
    observe() {
      const req = new Request(url, { mode: 'no-cors' });
      req.headers.set('x-note', 'value');
      return req.headers.has('x-note');
    },
  },
  {
    id: 'RES-01',
    family: 'Response',
    name: 'Serialized redirect Location',
    standard: redirect,
    expected: 'https://example.test/b',
    repair: v042Regression('https://EXAMPLE.test:443/a/../b'),
    observe: () => Response.redirect('https://EXAMPLE.test:443/a/../b').headers.get('location'),
  },
  {
    id: 'RES-02',
    family: 'Response',
    name: 'Invalid redirect URL',
    standard: redirect,
    expected: 'TypeError',
    repair: v042Regression('accepted'),
    observe: () => caught(() => Response.redirect('https://[')),
  },
  {
    id: 'RES-03',
    family: 'Response',
    name: 'Immutable redirect headers',
    standard: redirect,
    expected: ['TypeError', 'https://example.test/'],
    repair: v042Regression(['accepted', 'elsewhere']),
    observe() {
      const h = Response.redirect('https://example.test/').headers;
      return [caught(() => h.set('location', 'elsewhere')), h.get('location')];
    },
  },
  {
    id: 'RES-04',
    family: 'Response',
    name: 'Immutable error headers',
    standard: fetchSpec + '#dom-response-error',
    expected: ['TypeError', null],
    repair: v042Regression(['accepted', 'value']),
    observe() {
      const h = Response.error().headers;
      return [caught(() => h.set('x-note', 'value')), h.get('x-note')];
    },
  },
  {
    id: 'RES-05',
    family: 'Response',
    name: 'Read-only status',
    standard: fetchSpec + '#response-class',
    expected: [false, 200, true],
    repair: v042Regression([true, 404, true]),
    observe() {
      const r = new Response(null, { status: 200 });
      return [Reflect.set(r, 'status', 404), r.status, r.ok];
    },
  },
  {
    id: 'BODY-01',
    family: 'Body',
    name: 'One read of a present empty body',
    standard: body,
    expected: ['', true, { error: 'TypeError' }],
    repair: v042Regression(['', false, '']),
    async observe() {
      const r = new Response('');
      return [await readText(r), r.bodyUsed, await readText(r)];
    },
  },
  {
    id: 'BODY-02',
    family: 'Body',
    name: 'Rejected locked read leaves the source readable',
    standard: body,
    expected: [{ error: 'TypeError' }, false, 'alpha'],
    repair: v042Regression([{ error: 'TypeError' }, true, { error: 'TypeError' }]),
    async observe() {
      const r = new Response('alpha');
      const reader = r.body.getReader();
      const failed = await readText(r);
      const used = r.bodyUsed;
      reader.releaseLock();
      return [failed, used, await readText(r)];
    },
  },
  {
    id: 'BODY-03',
    family: 'Body',
    name: 'Disturbed clone after unlock',
    standard: fetchSpec + '#dom-response-clone',
    expected: 'TypeError',
    repair: v042Regression('accepted'),
    async observe() {
      const r = new Response('alpha');
      const reader = r.body.getReader();
      await reader.read();
      reader.releaseLock();
      return caught(() => r.clone());
    },
  },
  {
    id: 'BODY-04',
    family: 'Body',
    name: 'Repeatable reads of an absent body',
    standard: body,
    expected: ['', '', false],
    async observe() {
      const r = new Response(null);
      return [await r.text(), await r.text(), r.bodyUsed];
    },
  },
  {
    id: 'REQ-07',
    family: 'Request',
    name: 'Cache directives preserve the input URL',
    standard: request,
    expected: [true, true, true],
    repair: v042Regression([false, false, false]),
    observe({ make }) {
      const explicit = url + '?sku=7&_=client';
      return [
        make({ cache: 'no-store' }).url === url,
        make({ cache: 'no-cache' }).url === url,
        new Request(explicit, { cache: 'no-store' }).url === explicit,
      ];
    },
  },
  {
    id: 'REQ-08',
    family: 'Request',
    name: 'Only-if-cached requires same-origin mode',
    standard: request,
    expected: ['TypeError', 'only-if-cached'],
    repair: v042Regression(['accepted', null]),
    observe({ make }) {
      return [
        caught(() => make({ cache: 'only-if-cached' })),
        make({ cache: 'only-if-cached', mode: 'same-origin' }).cache ?? null,
      ];
    },
  },
  {
    id: 'REQ-09',
    family: 'Request',
    name: 'Keepalive rejects a stream body and accepts a fixed body',
    standard: fetchSpec + '#concept-bodyinit-extract',
    expected: ['TypeError', 'accepted'],
    repair: v042Regression(['accepted', 'accepted']),
    observe({ make }) {
      const init = { method: 'POST', duplex: 'half', keepalive: true };
      return [
        caught(() => make({ ...init, body: new ReadableStream() })),
        caught(() => make({ ...init, body: 'payload' })),
      ];
    },
  },
  {
    id: 'REQ-10',
    family: 'Request',
    name: 'Stream uploads require cors or same-origin mode',
    standard: request,
    expected: ['TypeError', 'accepted', 'accepted'],
    repair: v042Regression(['accepted', 'accepted', 'accepted']),
    observe({ make }) {
      return ['no-cors', 'cors', 'same-origin'].map((mode) =>
        caught(() => make({ method: 'POST', mode, duplex: 'half', body: new ReadableStream() })),
      );
    },
  },
  {
    id: 'REQ-11',
    family: 'Request',
    name: 'A copy may set keepalive when inheriting an existing stream body',
    standard: request,
    expected: [true, 'one'],
    async observe({ make }) {
      const source = make({
        method: 'POST',
        duplex: 'half',
        body: new ReadableStream({
          start(controller) {
            controller.enqueue(new Uint8Array([111, 110, 101]));
            controller.close();
          },
        }),
      });
      const copy = new Request(source, { keepalive: true });
      return [source.bodyUsed, await copy.text()];
    },
  },
  {
    id: 'REQ-12',
    family: 'Request',
    name: 'Fixed bodies retain their source when exposed as streams or copied from Blob',
    standard: request,
    expected: ['plain', 'plain', 'blob', 'blob'],
    async observe({ make }) {
      const results = [];
      for (const body of ['plain', new Blob(['blob'])]) {
        for (const exposeBody of [false, true]) {
          const source = make({ method: 'POST', body });
          if (exposeBody) void source.body;
          try {
            results.push(await new Request(source, { mode: 'no-cors' }).text());
          } catch (error) {
            results.push(error.name);
          }
        }
      }
      return results;
    },
  },
  {
    id: 'REQ-13',
    family: 'Request',
    name: 'Cloning a streaming Request preserves the source of an unrelated Blob Request',
    standard: request,
    expected: ['outer', 'outer', 'invoice'],
    async observe({ make }) {
      const makeFixed = () => make({ method: 'POST', body: new Blob(['invoice']) });
      let fixed;
      class AppRequest extends Request {
        get url() {
          fixed = makeFixed();
          return super.url;
        }
      }
      const source = new AppRequest(url, {
        method: 'POST',
        duplex: 'half',
        body: new ReadableStream({
          start(controller) {
            controller.enqueue(new TextEncoder().encode('outer'));
            controller.close();
          },
        }),
      });
      const branch = source.clone();
      // A clone that reads internal slots can skip the application's getter.
      fixed ??= makeFixed();
      const outer = [await source.text(), await branch.text()];
      try {
        return [...outer, await new Request(fixed, { mode: 'no-cors' }).text()];
      } catch (error) {
        return [...outer, error.name];
      }
    },
  },
  {
    id: 'REQ-14',
    family: 'Request',
    name: 'Copying a Request locks its exposed body and delivers the bytes on a distinct stream',
    standard: request,
    expected: ['stream', 'text', 'blob'].map((text) => [true, true, true, 'TypeError', text]),
    repair: v042Regression(
      ['stream', 'text', 'blob'].map((text) => [true, false, false, 'accepted', text]),
    ),
    async observe({ make }) {
      const stream = new ReadableStream({
        start(controller) {
          controller.enqueue(new TextEncoder().encode('stream'));
          controller.close();
        },
      });
      const outcomes = [];
      for (const body of [stream, 'text', new Blob(['blob'])]) {
        const source = make({ method: 'POST', duplex: 'half', body });
        const original = source.body;
        const copy = new Request(source);
        const locked = original.locked;
        const distinct = original !== copy.body;
        const reader = caught(() => original.getReader().releaseLock());
        outcomes.push([source.bodyUsed, locked, distinct, reader, await copy.text()]);
      }
      return outcomes;
    },
  },
  {
    id: 'REQ-15',
    family: 'Request',
    name: 'The original body stream unlocks after copied data, errors and cancellation settle',
    standard: 'https://streams.spec.whatwg.org/#readable-stream-pipe-to',
    expected: [
      [65, true, false],
      [true, false],
      [1, true, false],
    ],
    async observe({ make }) {
      const outcomes = [];
      for (const end of ['eof', 'error', 'cancel']) {
        const reason = new Error(end);
        let controller, cancelledWith;
        let cancelCalls = 0;
        const original = new ReadableStream({
          start(c) {
            controller = c;
          },
          cancel(value) {
            ++cancelCalls;
            cancelledWith = value;
          },
        });
        const source = make({ method: 'POST', duplex: 'half', body: original });
        const reader = new Request(source).body.getReader();
        controller.enqueue(new Uint8Array([65]));
        const first = await reader.read();
        let result;
        if (end === 'eof') {
          controller.close();
          result = [first.value[0], (await reader.read()).done];
        } else if (end === 'error') {
          controller.error(reason);
          try {
            await reader.read();
            result = [false];
          } catch (error) {
            result = [error === reason];
          }
        } else {
          await reader.cancel(reason);
        }
        reader.releaseLock();
        // Piping finishes its shutdown steps in promise jobs after the sink settles.
        await new Promise((resolve) => setTimeout(resolve, 0));
        if (end === 'cancel') result = [cancelCalls, cancelledWith === reason];
        outcomes.push([...result, original.locked]);
      }
      return outcomes;
    },
  },
  {
    id: 'REQ-16',
    family: 'Request',
    name: 'Every wrapper of the original stream observes disturbance as soon as the copy returns',
    standard: 'https://streams.spec.whatwg.org/#readablestream-create-a-proxy',
    expected: [true, true, true, 'A'],
    repair: v042Regression([true, true, false, 'A']),
    async observe({ make }) {
      const original = new ReadableStream({
        start(controller) {
          controller.enqueue(new Uint8Array([65]));
          controller.close();
        },
      });
      const source = make({ method: 'POST', duplex: 'half', body: original });
      const witness = new Response(original);
      const copy = new Request(source);
      return [source.body === witness.body, source.bodyUsed, witness.bodyUsed, await copy.text()];
    },
  },
  {
    id: 'REQ-17',
    family: 'Request',
    name: 'Copying inline text transfers ownership before the source body is first accessed',
    standard: request,
    expected: [true, true, 'TypeError', 'AB'],
    repair: v042Regression([true, false, [65, 66], { error: 'TypeError' }]),
    async observe({ make }) {
      const source = make({ method: 'POST', body: 'AB' });
      const copy = new Request(source);
      const original = source.body;
      const locked = original.locked;
      let sourceRead;
      try {
        const reader = original.getReader();
        try {
          const first = await reader.read();
          sourceRead = first.done ? 'EOF' : Array.from(first.value);
        } finally {
          reader.releaseLock();
        }
      } catch (error) {
        sourceRead = error.name;
      }
      return [source.bodyUsed, locked, sourceRead, await readText(copy)];
    },
  },
  {
    id: 'REQ-18',
    family: 'Request',
    name: 'Transferring a stream uses its internal reader acquisition',
    standard: 'https://streams.spec.whatwg.org/#readablestream-create-a-proxy',
    expected: [0, 'AB'],
    async observe({ make }) {
      let calls = 0;
      class LoggedStream extends ReadableStream {
        getReader(...args) {
          ++calls;
          return super.getReader(...args);
        }
      }
      const stream = new LoggedStream({
        start(controller) {
          controller.enqueue(new Uint8Array([65, 66]));
          controller.close();
        },
      });
      const source = make({ method: 'POST', duplex: 'half', body: stream });
      const before = calls;
      const copy = new Request(source);
      return [calls - before, await copy.text()];
    },
  },
  {
    id: 'REQ-19',
    family: 'Request',
    name: 'A copied body holds its source lock until asynchronous cancellation finishes',
    standard: 'https://streams.spec.whatwg.org/#readable-stream-pipe-to',
    expected: [
      [65, 1, true, true, false],
      [65, 1, true, true, false],
    ],
    repair: v042Regression([
      [65, 1, true, false, false],
      [65, 1, true, false, false],
    ]),
    async observe({ make }) {
      const outcomes = [];
      for (const rejectCleanup of [false, true]) {
        const entered = Promise.withResolvers();
        const cleanup = Promise.withResolvers();
        const reason = new Error('consumer cancelled');
        let calls = 0;
        const original = new ReadableStream({
          start(controller) {
            controller.enqueue(new Uint8Array([65]));
          },
          cancel(value) {
            ++calls;
            entered.resolve(value);
            return cleanup.promise;
          },
        });
        const source = make({ method: 'POST', duplex: 'half', body: original });
        const copy = new Request(source);
        const reader = copy.body.getReader();
        const first = await reader.read();
        reader.releaseLock();
        // Observe the source independently of the promise returned by the destination.
        const cancelled = copy.body.cancel(reason).catch(() => {});
        const received = await entered.promise;
        const lockedDuringCleanup = original.locked;
        if (rejectCleanup) cleanup.reject(new Error('cleanup failed'));
        else cleanup.resolve();
        await cancelled;
        await new Promise((resolve) => setTimeout(resolve, 0));
        outcomes.push([
          first.value[0],
          calls,
          received === reason,
          lockedDuringCleanup,
          original.locked,
        ]);
      }
      return outcomes;
    },
  },
  {
    id: 'HDR-02',
    family: 'Headers',
    name: 'Cloning an error response preserves the immutable header guard',
    standard: fetchSpec + '#dom-response-clone',
    expected: ['TypeError', null],
    repair: v042Regression(['accepted', 'one']),
    observe() {
      const copy = Response.error().clone();
      return [caught(() => copy.headers.append('x-note', 'one')), copy.headers.get('x-note')];
    },
  },
  {
    id: 'BODY-05',
    family: 'Body',
    name: 'An absent body cannot form a multipart message',
    standard: fetchSpec + '#dom-body-formdata',
    expected: [
      ['TypeError', false],
      ['empty', false],
    ],
    repair: v042Regression([
      ['empty', false],
      ['empty', false],
    ]),
    async observe() {
      const outcomes = [];
      for (const type of [
        'multipart/form-data; boundary=example',
        'application/x-www-form-urlencoded',
      ]) {
        const r = new Response(null, { headers: { 'content-type': type } });
        try {
          const form = await r.formData();
          outcomes.push([
            form instanceof FormData && Array.from(form).length === 0 ? 'empty' : 'other',
            r.bodyUsed,
          ]);
        } catch (error) {
          outcomes.push([error.name, r.bodyUsed]);
        }
      }
      return outcomes;
    },
  },
  {
    id: 'STR-01',
    family: 'Streams',
    name: 'pipeTo delivers ordered chunks, closes the sink and releases both locks',
    standard: 'https://streams.spec.whatwg.org/#rs-pipe-to',
    expected: [[1, 2, 'close'], false, false],
    async observe() {
      const delivered = [];
      const source = new ReadableStream({
        start(controller) {
          controller.enqueue(1);
          controller.enqueue(2);
          controller.close();
        },
      });
      const sink = new WritableStream({
        write(chunk) {
          delivered.push(chunk);
        },
        close() {
          delivered.push('close');
        },
      });
      await source.pipeTo(sink);
      return [delivered, source.locked, sink.locked];
    },
  },
  {
    id: 'CTX-01',
    family: 'Handler',
    name: 'app-v2 handler arguments',
    design: 'docs/reference/web-conformance.md#wintertc-alignment',
    expected: [1, 'undefined', 'undefined'],
    observe: ({ handlerArgs }) => [
      handlerArgs.length,
      typeof handlerArgs[1],
      typeof handlerArgs[2],
    ],
  },
];

export function pathsFor(rule) {
  return rule.family === 'Request' ? ['plain-init', 'dictionary-getter'] : ['default'];
}

// Bind historical results to the code that produced the observations. Adding an
// independent rule preserves the witnesses for the other rules.
export function observationSource(rule) {
  return [url, pathsFor, caught, readText, handler.fetch, rule.observe]
    .map((value) => String(value).replaceAll('\r\n', '\n'))
    .join('\n');
}

const handler = {
  async fetch(...handlerArgs) {
    const rows = [];
    const baseline = new URL(handlerArgs[0].url).searchParams.get('baseline');
    for (const rule of rules) {
      if (baseline && rule.repair?.baseline !== baseline) continue;
      for (const path of pathsFor(rule)) {
        function make(init) {
          if (path === 'dictionary-getter') {
            Object.defineProperty(init, 'priority', { get: () => undefined, enumerable: true });
          }
          return new Request(url, init);
        }
        let actual;
        try {
          actual = await rule.observe({ make, handlerArgs });
        } catch (error) {
          actual = { unexpectedException: String(error?.name ?? error) };
        }
        rows.push({ id: rule.id, path, actual });
      }
    }
    return Response.json({ method: handlerArgs[0].method, rows });
  },
};

export default handler;
