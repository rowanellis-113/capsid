const encoder = new TextEncoder();

const triggers = {
  defaultInstalled: false,
  defaultCalls: 0,
  defaultDetached: false,
  byteInstalled: false,
  byteCalls: 0,
  byteDetached: false,
  statusTextCalls: 0,
  statusTextDetached: false,
  thenAccessorReads: 0,
};
let lastThenAccessorReads = 0;

const origReaderReadDesc = Object.getOwnPropertyDescriptor(
  ReadableStreamDefaultReader.prototype,
  'read',
);
const origGetReaderDesc = Object.getOwnPropertyDescriptor(ReadableStream.prototype, 'getReader');
const origPromiseThenDesc = Object.getOwnPropertyDescriptor(Promise.prototype, 'then');
let readerReadHits = 0;
let callableThenHits = 0;

export default {
  fetch(request) {
    const pathname = new URL(request.url).pathname;
    if (pathname === '/case-default-getter-detach') {
      const buf0 = encoder.encode('alpha-').buffer;
      const chunk0 = new Uint8Array(buf0);
      const chunk1 = encoder.encode('bravo-');
      const chunk2 = encoder.encode('charlie');
      const stream = new ReadableStream({
        start(controller) {
          controller.enqueue(chunk0);
          controller.enqueue(chunk1);
          controller.enqueue(chunk2);
          controller.close();
        },
      });
      const elements = stream._readableStreamController?._queue?._front?._elements;
      if (!Array.isArray(elements) || !elements[1] || typeof elements[1] !== 'object') {
        return new Response('missing default stream queue entry', { status: 500 });
      }
      triggers.defaultInstalled = true;
      Object.defineProperty(elements[1], 'value', {
        configurable: true,
        get() {
          triggers.defaultCalls += 1;
          const wasAttached = buf0.byteLength > 0;
          if (wasAttached) {
            structuredClone(buf0, { transfer: [buf0] });
          }
          triggers.defaultDetached = wasAttached && buf0.byteLength === 0;
          return chunk1;
        },
      });
      return new Response(stream);
    }

    if (pathname === '/case-byte-getter-detach') {
      const backing0 = new Uint8Array([0xff, ...encoder.encode('delta-'), 0xfe]);
      const backing1 = new Uint8Array([0xfd, ...encoder.encode('echo'), 0xfc]);
      const slice0 = new Uint8Array(backing0.buffer, 1, 6);
      const slice1 = new Uint8Array(backing1.buffer, 1, 4);
      const stream = new ReadableStream({
        type: 'bytes',
        start(controller) {
          controller.enqueue(slice0);
          controller.enqueue(slice1);
          controller.close();
        },
      });
      const elements = stream._readableStreamController?._queue?._front?._elements;
      if (
        !Array.isArray(elements) ||
        !elements[0] ||
        !elements[1] ||
        typeof elements[1] !== 'object' ||
        !(elements[0].buffer instanceof ArrayBuffer) ||
        !(elements[1].buffer instanceof ArrayBuffer)
      ) {
        return new Response('missing byte stream queue entry', { status: 500 });
      }
      const liveBuf0 = elements[0].buffer;
      const liveBuf1 = elements[1].buffer;
      triggers.byteInstalled = true;
      Object.defineProperty(elements[1], 'buffer', {
        configurable: true,
        get() {
          triggers.byteCalls += 1;
          const wasAttached = liveBuf0.byteLength > 0;
          if (wasAttached) {
            structuredClone(liveBuf0, { transfer: [liveBuf0] });
          }
          triggers.byteDetached = wasAttached && liveBuf0.byteLength === 0;
          return liveBuf1;
        },
      });
      return new Response(stream);
    }

    if (pathname === '/case-status-text-detach') {
      const chunk0 = encoder.encode('status-text-detached-chunk');
      const buf0 = chunk0.buffer;
      const stream = new ReadableStream({
        start(controller) {
          controller.enqueue(chunk0);
          controller.close();
        },
      });
      const response = new Response(stream, { status: 200 });
      Object.defineProperty(response, 'statusText', {
        configurable: true,
        get() {
          triggers.statusTextCalls += 1;
          const wasAttached = buf0.byteLength > 0;
          if (wasAttached) {
            structuredClone(buf0, { transfer: [buf0] });
          }
          triggers.statusTextDetached = wasAttached && buf0.byteLength === 0;
          return 'OK';
        },
      });
      return response;
    }

    if (pathname === '/case-verify-triggers') {
      return Response.json(triggers);
    }

    if (pathname === '/case-then-data-timing' || pathname === '/case-then-accessor-timing') {
      const observe = pathname === '/case-then-accessor-timing';
      lastThenAccessorReads = 0;
      const stream = new ReadableStream({});
      stream.getReader = () => {
        let reads = 0;
        let phase = 'before';
        const desc = Object.getOwnPropertyDescriptor(Promise.prototype, 'then');
        return {
          read() {
            if (++reads === 1) {
              if (observe) {
                Object.defineProperty(Promise.prototype, 'then', {
                  configurable: true,
                  get() {
                    triggers.thenAccessorReads += 1;
                    lastThenAccessorReads += 1;
                    return desc.value;
                  },
                });
              }
              queueMicrotask(() => {
                phase = 'after';
              });
              return Promise.resolve({ done: false, value: encoder.encode('first-') });
            }
            if (reads === 2) {
              if (observe) {
                Object.defineProperty(Promise.prototype, 'then', desc);
              }
              return Promise.resolve({ done: false, value: encoder.encode(phase) });
            }
            return Promise.resolve({ done: true });
          },
        };
      };
      return new Response(stream);
    }

    if (pathname === '/case-last-then-reads') {
      return new Response(String(lastThenAccessorReads));
    }

    if (
      pathname === '/case-reader-read-plain' ||
      pathname === '/case-reader-read-transparent' ||
      pathname === '/case-reader-read-decorated'
    ) {
      const stream = new ReadableStream({
        start(controller) {
          controller.enqueue(encoder.encode('A'));
          controller.enqueue(encoder.encode('B'));
          controller.close();
        },
      });
      const response = new Response(stream);
      readerReadHits = 0;
      if (pathname !== '/case-reader-read-plain') {
        const transparent = pathname === '/case-reader-read-transparent';
        Object.defineProperty(ReadableStreamDefaultReader.prototype, 'read', {
          configurable: true,
          get() {
            readerReadHits += 1;
            if (transparent || readerReadHits === 1) {
              return origReaderReadDesc.value;
            }
            return function (...args) {
              return Reflect.apply(origReaderReadDesc.value, this, args).then((result) =>
                result.done ? result : { done: false, value: encoder.encode('X') },
              );
            };
          },
        });
      }
      return response;
    }

    if (pathname === '/case-reader-read-observed') {
      Object.defineProperty(ReadableStreamDefaultReader.prototype, 'read', origReaderReadDesc);
      Object.defineProperty(ReadableStream.prototype, 'getReader', origGetReaderDesc);
      return new Response(String(readerReadHits));
    }

    if (pathname === '/case-reader-read-throws') {
      const stream = new ReadableStream({
        start(controller) {
          controller.enqueue(encoder.encode('A'));
          controller.close();
        },
      });
      const response = new Response(stream);
      Object.defineProperty(ReadableStreamDefaultReader.prototype, 'read', {
        configurable: true,
        get() {
          Object.defineProperty(ReadableStreamDefaultReader.prototype, 'read', origReaderReadDesc);
          throw new RangeError('boom-reader-read-getter');
        },
      });
      return response;
    }

    if (pathname === '/case-null-reader') {
      const stream = new ReadableStream();
      const response = new Response(stream);
      // An own statusText getter selects the JS response bridge.
      Object.defineProperty(response, 'statusText', { get: () => 'OK' });
      stream.getReader = () => null;
      return response;
    }

    if (pathname === '/case-get-reader-throws') {
      const stream = new ReadableStream({
        start(controller) {
          controller.enqueue(encoder.encode('A'));
          controller.close();
        },
      });
      const response = new Response(stream);
      readerReadHits = 0;
      Object.defineProperty(ReadableStreamDefaultReader.prototype, 'read', {
        configurable: true,
        get() {
          readerReadHits += 1;
          return origReaderReadDesc.value;
        },
      });
      Object.defineProperty(ReadableStream.prototype, 'getReader', {
        configurable: true,
        get() {
          Object.defineProperty(ReadableStream.prototype, 'getReader', origGetReaderDesc);
          throw new RangeError('boom-get-reader-getter');
        },
      });
      return response;
    }

    if (
      pathname === '/case-callable-read-plain' ||
      pathname === '/case-callable-read-then-accessor'
    ) {
      const installAccessor = pathname === '/case-callable-read-then-accessor';
      callableThenHits = 0;
      const stream = new ReadableStream({});
      stream.getReader = () => ({
        read() {
          if (installAccessor) {
            Object.defineProperty(Promise.prototype, 'then', {
              configurable: true,
              get() {
                callableThenHits += 1;
                Object.defineProperty(Promise.prototype, 'then', origPromiseThenDesc);
                throw new RangeError('observer-called');
              },
            });
          }
          return () => {};
        },
      });
      return new Response(stream);
    }

    if (pathname === '/case-callable-then-observed') {
      Object.defineProperty(Promise.prototype, 'then', origPromiseThenDesc);
      return new Response(String(callableThenHits));
    }

    if (pathname === '/case-then-accessor-throws') {
      const desc = Object.getOwnPropertyDescriptor(Promise.prototype, 'then');
      const stream = new ReadableStream({});
      stream.getReader = () => ({
        read() {
          Object.defineProperty(Promise.prototype, 'then', {
            configurable: true,
            get() {
              Object.defineProperty(Promise.prototype, 'then', desc);
              throw new RangeError('boom-stream-then-getter');
            },
          });
          return Promise.resolve({ done: false, value: encoder.encode('never') });
        },
      });
      return new Response(stream);
    }

    if (pathname === '/case-empty-closed') {
      const defaultStream = new ReadableStream({
        start(controller) {
          controller.close();
        },
      });
      const byteStream = new ReadableStream({
        type: 'bytes',
        start(controller) {
          controller.close();
        },
      });
      if (defaultStream.locked || byteStream.locked) {
        return new Response('unexpected initial lock state', { status: 500 });
      }
      return new Response(defaultStream);
    }

    if (pathname === '/case-empty-byte-closed') {
      return new Response(
        new ReadableStream({
          type: 'bytes',
          start(controller) {
            controller.close();
          },
        }),
      );
    }

    if (pathname === '/case-multi-chunk-credit') {
      const stream = new ReadableStream({
        start(controller) {
          for (let chunkIdx = 0; chunkIdx < 4; ++chunkIdx) {
            const chunk = new Uint8Array(6000);
            for (let i = 0; i < chunk.length; ++i) {
              chunk[i] = (chunkIdx * 37 + i) & 0xff;
            }
            controller.enqueue(chunk);
          }
          controller.close();
        },
      });
      return new Response(stream);
    }

    if (pathname === '/case-fast-stream-contracts') {
      return (async () => {
        // 1. Constructor metadata, subclassing, and invocation without `new`.
        if (ReadableStream.name !== 'ReadableStream' || ReadableStream.length !== 0) {
          return new Response('bad ctor metadata', { status: 500 });
        }
        if (ReadableStream.prototype.constructor !== ReadableStream) {
          return new Response('bad prototype.constructor', { status: 500 });
        }
        let noNewThrew = false;
        try {
          ReadableStream();
        } catch (err) {
          noNewThrew = err instanceof TypeError;
        }
        if (!noNewThrew) {
          return new Response('missing no-new TypeError', { status: 500 });
        }
        class SubStream extends ReadableStream {}
        const sub = new SubStream({
          start(c) {
            c.enqueue(encoder.encode('sub'));
            c.close();
          },
        });
        if (!(sub instanceof SubStream) || !(sub instanceof ReadableStream)) {
          return new Response('subclass instanceof mismatch', { status: 500 });
        }
        if ((await new Response(sub).text()) !== 'sub') {
          return new Response('subclass body mismatch', { status: 500 });
        }

        // 2. Saved controller used after start() + locked pending read + tee() + text().
        let savedCtrl = null;
        const deferred = new ReadableStream({
          start(c) {
            savedCtrl = c;
          },
        });
        const defReader = deferred.getReader();
        const pendingRead = defReader.read();
        savedCtrl.enqueue(encoder.encode('late'));
        savedCtrl.close();
        const lateFirst = await pendingRead;
        const lateDone = await defReader.read();
        if (new TextDecoder().decode(lateFirst.value) !== 'late' || !lateDone.done) {
          return new Response('deferred saved controller mismatch', { status: 500 });
        }

        const teeSource = new ReadableStream({
          start(c) {
            c.enqueue(encoder.encode('foo'));
            c.enqueue(encoder.encode('bar'));
            c.close();
          },
        });
        const [b1, b2] = teeSource.tee();
        const [t1, t2] = await Promise.all([new Response(b1).text(), new Response(b2).text()]);
        if (t1 !== 'foobar' || t2 !== 'foobar') {
          return new Response(`tee mismatch: ${t1}/${t2}`, { status: 500 });
        }

        // 3. Async start() returning a fulfilled/rejected Promise.
        const asyncOk = new ReadableStream({
          async start(c) {
            await Promise.resolve();
            c.enqueue(encoder.encode('async-ok'));
            c.close();
          },
        });
        if ((await new Response(asyncOk).text()) !== 'async-ok') {
          return new Response('async start mismatch', { status: 500 });
        }
        let asyncErrCaught = false;
        const asyncFail = new ReadableStream({
          async start() {
            await Promise.resolve();
            throw new RangeError('async-start-boom');
          },
        });
        try {
          await asyncFail.getReader().read();
        } catch (err) {
          asyncErrCaught = err instanceof RangeError && err.message === 'async-start-boom';
        }
        if (!asyncErrCaught) {
          return new Response('async start rejection not propagated', { status: 500 });
        }

        // 4. Prototype enqueue override must still run on fast streams.
        let protoEnqueueHits = 0;
        const origEnqueue = ReadableStreamDefaultController.prototype.enqueue;
        ReadableStreamDefaultController.prototype.enqueue = function (chunk) {
          protoEnqueueHits += 1;
          return origEnqueue.call(this, chunk);
        };
        let protoText = '';
        try {
          const s = new ReadableStream({
            start(c) {
              c.enqueue(encoder.encode('p1'));
              c.enqueue(encoder.encode('p2'));
              c.close();
            },
          });
          protoText = await new Response(s).text();
        } finally {
          ReadableStreamDefaultController.prototype.enqueue = origEnqueue;
        }
        if (protoEnqueueHits !== 2 || protoText !== 'p1p2') {
          return new Response(`proto enqueue override mismatch: ${protoEnqueueHits}/${protoText}`, {
            status: 500,
          });
        }

        // 5. Object.prototype.type pollution falls back to standard conversion.
        let pollutedSeen = false;
        Object.defineProperty(Object.prototype, 'type', {
          configurable: true,
          get() {
            pollutedSeen = true;
            return undefined;
          },
        });
        try {
          new ReadableStream({ start() {} });
        } finally {
          delete Object.prototype.type;
        }
        if (!pollutedSeen) {
          return new Response('Object.prototype.type getter skipped', { status: 500 });
        }

        return new Response('fast-stream-contracts-ok');
      })();
    }

    if (pathname === '/case-fast-stream-then-accessor') {
      let fastThenHits = 0;
      const stream = new ReadableStream({
        start(controller) {
          controller.enqueue(encoder.encode('fast-'));
          controller.enqueue(encoder.encode('then'));
          controller.close();
        },
      });
      Object.defineProperty(Promise.prototype, 'then', {
        configurable: true,
        get() {
          fastThenHits += 1;
          if (fastThenHits >= 3) {
            Object.defineProperty(Promise.prototype, 'then', origPromiseThenDesc);
          }
          return origPromiseThenDesc.value;
        },
      });
      const response = new Response(stream);
      queueMicrotask(() => {
        Object.defineProperty(Promise.prototype, 'then', origPromiseThenDesc);
        triggers.fastStreamThenHits = fastThenHits;
      });
      return response;
    }

    if (pathname === '/case-fast-stream-then-observed') {
      Object.defineProperty(Promise.prototype, 'then', origPromiseThenDesc);
      return new Response(String(triggers.fastStreamThenHits ?? 0));
    }

    if (pathname === '/case-fast-stream-bad-chunk') {
      const stream = new ReadableStream({
        start(controller) {
          controller.enqueue(encoder.encode('ok-prefix'));
          controller.enqueue('not-a-uint8array');
          controller.close();
        },
      });
      return new Response(stream);
    }

    if (
      pathname === '/case-fast-stream-seal-stream' ||
      pathname === '/case-fast-stream-seal-controller' ||
      pathname === '/case-fast-stream-prevent-ext-controller'
    ) {
      return (async () => {
        const dec = new TextDecoder();
        const stream = new ReadableStream({
          start(controller) {
            if (pathname === '/case-fast-stream-seal-controller') {
              Object.seal(controller);
            } else if (pathname === '/case-fast-stream-prevent-ext-controller') {
              Object.preventExtensions(controller);
            }
            controller.enqueue(encoder.encode('A'));
            controller.enqueue(encoder.encode('B'));
            controller.close();
          },
        });
        if (pathname === '/case-fast-stream-seal-stream') {
          Object.seal(stream);
        }
        const reader = stream.getReader();
        const r1 = await reader.read();
        const r2 = await reader.read();
        const r3 = await reader.read();
        const body =
          (r1.done ? '' : dec.decode(r1.value)) + (r2.done ? '' : dec.decode(r2.value));
        return Response.json({ body, eof: r3.done === true });
      })();
    }

    if (
      pathname === '/case-fast-stream-seal-response' ||
      pathname === '/case-fast-stream-closed-ab'
    ) {
      const stream = new ReadableStream({
        start(controller) {
          if (pathname === '/case-fast-stream-seal-response') {
            Object.seal(controller);
          }
          controller.enqueue(encoder.encode('A'));
          controller.enqueue(encoder.encode('B'));
          controller.close();
        },
      });
      if (pathname === '/case-fast-stream-seal-response') {
        Object.seal(stream);
      }
      return new Response(stream);
    }

    if (pathname === '/case-fast-stream-fixed-ab') {
      return new Response('AB');
    }

    if (pathname === '/case-fast-stream-proto-hwm') {
      let plainOmit = null;
      let plainUndef = null;
      let nullOmit = null;
      let nullUndef = null;
      Object.defineProperty(Object.prototype, 'highWaterMark', {
        configurable: true,
        writable: true,
        value: 7,
      });
      try {
        new ReadableStream({
          start(c) {
            plainOmit = c.desiredSize;
          },
        });
        new ReadableStream(
          {
            start(c) {
              plainUndef = c.desiredSize;
            },
          },
          undefined,
        );
        const nullSrc1 = Object.create(null);
        nullSrc1.start = (c) => {
          nullOmit = c.desiredSize;
        };
        new ReadableStream(nullSrc1);
        const nullSrc2 = Object.create(null);
        nullSrc2.start = (c) => {
          nullUndef = c.desiredSize;
        };
        new ReadableStream(nullSrc2, undefined);
      } finally {
        delete Object.prototype.highWaterMark;
      }

      let sizePlainDesired = null;
      let sizeNullDesired = null;
      Object.defineProperty(Object.prototype, 'size', {
        configurable: true,
        writable: true,
        value() {
          return 3;
        },
      });
      try {
        new ReadableStream({
          start(c) {
            c.enqueue(encoder.encode('x'));
            sizePlainDesired = c.desiredSize;
          },
        });
        const nullSrc3 = Object.create(null);
        nullSrc3.start = (c) => {
          c.enqueue(encoder.encode('x'));
          sizeNullDesired = c.desiredSize;
        };
        new ReadableStream(nullSrc3);
      } finally {
        delete Object.prototype.size;
      }

      return Response.json({
        plainOmit,
        plainUndef,
        nullOmit,
        nullUndef,
        sizePlainDesired,
        sizeNullDesired,
      });
    }

    if (pathname === '/case-fast-stream-proto-start') {
      let starts = 0;
      let omitStarts = 0;
      let undefStarts = 0;
      let nullStarts = 0;
      Object.defineProperty(Object.prototype, 'start', {
        configurable: true,
        writable: true,
        value() {
          starts += 1;
        },
      });
      try {
        starts = 0;
        new ReadableStream();
        omitStarts = starts;

        starts = 0;
        new ReadableStream(undefined);
        undefStarts = starts;

        starts = 0;
        new ReadableStream(Object.create(null));
        nullStarts = starts;
      } finally {
        delete Object.prototype.start;
      }
      return Response.json({ omitStarts, undefStarts, nullStarts });
    }

    if (
      pathname === '/case-fast-stream-frozen-ctrl-queued' ||
      pathname === '/case-fast-stream-frozen-ctrl-empty' ||
      pathname === '/case-fast-stream-frozen-ctrl-open' ||
      pathname === '/case-fast-stream-frozen-ctrl-errored'
    ) {
      return (async () => {
        let ctrl;
        const firstError = new Error('frozen-err');
        const stream = new ReadableStream({
          start(c) {
            ctrl = c;
            if (pathname === '/case-fast-stream-frozen-ctrl-queued') {
              c.enqueue(encoder.encode('A'));
              c.enqueue(encoder.encode('B'));
              c.close();
            } else if (pathname === '/case-fast-stream-frozen-ctrl-empty') {
              c.close();
            } else if (pathname === '/case-fast-stream-frozen-ctrl-errored') {
              c.error(firstError);
            }
          },
        });
        await Promise.resolve();
        Object.freeze(ctrl);
        const d1 = ctrl.desiredSize;
        const d2 = ctrl.desiredSize;
        if (
          pathname === '/case-fast-stream-frozen-ctrl-empty' ||
          pathname === '/case-fast-stream-frozen-ctrl-errored'
        ) {
          const result = ctrl.error(new Error('late-error'));
          const reader = stream.getReader();
          const terminal = await reader.read().then(
            ({ done }) => (done ? 'eof' : 'data'),
            (reason) => (reason === firstError ? 'original-error' : 'wrong-error'),
          );
          reader.releaseLock();
          return Response.json([d1, d2, stream.locked, result === undefined, terminal]);
        }
        return Response.json([d1, d2, stream.locked]);
      })();
    }

    if (pathname === '/case-round7-null-headers-and-iterators') {
      const parsed = new URL(request.url);
      const queryEntries = [];
      for (const [k, v] of parsed.searchParams) {
        queryEntries.push(`${k}=${v}`);
      }
      const requestMarkers = [];
      for (const [name, value] of request.headers) {
        if (name === 'x-round7-request') requestMarkers.push([name, value]);
      }
      const outHeaders = Object.create(null);
      outHeaders['Content-Type'] = 'application/json';
      outHeaders['X-Round7'] = 'ok';
      return new Response(
        JSON.stringify({
          method: request.method,
          query: queryEntries,
          requestMarkers,
          spSize: parsed.searchParams.size,
        }),
        { headers: outHeaders },
      );
    }

    if (pathname === '/case-round7-urlsp-copy-and-live-iter') {
      let getterCalls = 0;
      const p1 = new URLSearchParams('orig=1');
      Object.defineProperty(p1, Symbol.iterator, {
        configurable: true,
        get() {
          getterCalls++;
          const n = getterCalls;
          return function* () {
            yield ['call', String(n)];
          };
        },
      });
      const c1 = new URLSearchParams(p1);

      let changingCalls = 0;
      const p2 = new URLSearchParams('x=1');
      Object.defineProperty(p2, Symbol.iterator, {
        configurable: true,
        get() {
          changingCalls++;
          if (changingCalls > 1) throw new Error('second-read');
          return URLSearchParams.prototype.entries;
        },
      });
      const c2 = new URLSearchParams(p2);

      const p3 = new URLSearchParams('orig=1');
      const iterProto = Object.getPrototypeOf(p3.entries());
      const origNext = iterProto.next;
      let nextCalls = 0;
      let c3Str = '';
      try {
        iterProto.next = function () {
          nextCalls++;
          if (nextCalls === 1) return { value: ['custom', '1'], done: false };
          return { value: undefined, done: true };
        };
        c3Str = new URLSearchParams(p3).toString();
      } finally {
        iterProto.next = origNext;
      }

      const p4 = new URLSearchParams('a=1');
      const it = p4.entries();
      const step1 = it.next();
      const step2 = it.next();
      p4.append('b', '2');
      const step3 = it.next();

      const callLog = [];
      let stepDone = false;
      function shadowedNext() {
        callLog.push('next');
        if (!stepDone) {
          stepDone = true;
          return { value: ['x', '1'], done: false };
        }
        return { value: undefined, done: true };
      }
      function shadowedIter() {
        callLog.push('iter');
        return { next: shadowedNext };
      }
      Object.defineProperty(shadowedIter, 'call', {
        get() {
          callLog.push('get-call');
          throw new Error('shadowed-call');
        },
      });
      Object.defineProperty(shadowedNext, 'call', {
        get() {
          callLog.push('get-call');
          throw new Error('shadowed-call');
        },
      });
      const shadowedStr = new URLSearchParams({ [Symbol.iterator]: shadowedIter }).toString();

      const innerOrderLog = [];
      let innerState = 'before';
      let innerIdx = 0;
      const innerOrderedStr = new URLSearchParams([
        {
          [Symbol.iterator]() {
            return {
              next() {
                innerIdx++;
                if (innerIdx === 1) {
                  innerOrderLog.push('key');
                  return {
                    done: false,
                    value: {
                      toString() {
                        innerOrderLog.push('stringify-key');
                        innerState = 'after';
                        return 'k';
                      },
                    },
                  };
                }
                if (innerIdx === 2) {
                  innerOrderLog.push('value');
                  return { done: false, value: innerState };
                }
                innerOrderLog.push('end');
                return { done: true, value: undefined };
              },
            };
          },
        },
      ]).toString();

      const wrongArityLog = [];
      let wrongArityStep = 0;
      let wrongArityErr = '';
      try {
        new URLSearchParams({
          [Symbol.iterator]() {
            return {
              next() {
                wrongArityStep++;
                wrongArityLog.push('next' + wrongArityStep);
                if (wrongArityStep === 1) return { value: ['only-one'], done: false };
                return { value: undefined, done: true };
              },
              return() {
                wrongArityLog.push('return');
                return { done: true };
              },
            };
          },
        });
      } catch (e) {
        wrongArityErr = e.name;
      }

      const arityThenThrowLog = [];
      let arityThenThrowStep = 0;
      let arityThenThrowErr = '';
      try {
        new URLSearchParams({
          [Symbol.iterator]() {
            return {
              next() {
                arityThenThrowStep++;
                arityThenThrowLog.push('next' + arityThenThrowStep);
                if (arityThenThrowStep === 1) return { value: ['only-one'], done: false };
                throw new RangeError('next-failed');
              },
              return() {
                arityThenThrowLog.push('return');
                return { done: true };
              },
            };
          },
        });
      } catch (e) {
        arityThenThrowErr = `${e.name}:${e.message}`;
      }

      const elemConvLog = [];
      let elemConvStep = 0;
      function shadowedRet() {
        elemConvLog.push('return');
        return { done: true };
      }
      Object.defineProperty(shadowedRet, 'call', {
        get() {
          elemConvLog.push('get-call');
          throw new Error('shadowed-call');
        },
      });
      let elemConvErr = '';
      try {
        new URLSearchParams({
          [Symbol.iterator]() {
            return {
              next() {
                elemConvStep++;
                elemConvLog.push('next' + elemConvStep);
                if (elemConvStep === 1) {
                  return {
                    value: [
                      {
                        toString() {
                          throw new Error('pair-fail');
                        },
                      },
                      'v',
                    ],
                    done: false,
                  };
                }
                return { value: undefined, done: true };
              },
              return: shadowedRet,
            };
          },
        });
      } catch (e) {
        elemConvErr = e.message;
      }

      let arrayLikeErr = '';
      try {
        new URLSearchParams([{ length: 2, 0: 'x', 1: '1' }]);
      } catch (e) {
        arrayLikeErr = e.name;
      }

      let valueCloseCount = 0;
      let valueErr = '';
      try {
        new URLSearchParams({
          [Symbol.iterator]() {
            return {
              next() {
                return {
                  done: false,
                  get value() {
                    throw new Error('val-boom');
                  },
                };
              },
              return() {
                valueCloseCount++;
                return { done: true };
              },
            };
          },
        });
      } catch (e) {
        valueErr = e.message;
      }

      const runPushProbe = (shouldThrow) => {
        const origPush = Array.prototype.push;
        let pushCalls = 0;
        let innerIdx = 0;
        let outerIdx = 0;
        const inner = {
          [Symbol.iterator]() {
            return {
              next() {
                innerIdx++;
                if (innerIdx === 1) {
                  Array.prototype.push = function (...args) {
                    pushCalls++;
                    if (shouldThrow) throw new Error('unexpected push');
                    return origPush.apply(this, args);
                  };
                  return { done: false, value: 'x' };
                }
                if (innerIdx === 2) return { done: false, value: '1' };
                return { done: true, value: undefined };
              },
            };
          },
        };
        const outer = {
          [Symbol.iterator]() {
            return {
              next() {
                outerIdx++;
                if (outerIdx === 1) return { done: false, value: inner };
                return { done: true, value: undefined };
              },
            };
          },
        };
        try {
          return [new URLSearchParams(outer).toString(), pushCalls];
        } catch (e) {
          return [`ERR:${e.message}`, pushCalls];
        } finally {
          Array.prototype.push = origPush;
        }
      };

      const pushForward = runPushProbe(false);
      const pushThrow = runPushProbe(true);

      return Response.json({
        method: request.method,
        copyGetter: [c1.toString(), getterCalls],
        copyChanging: [c2.toString(), changingCalls],
        customNext: [c3Str, nextCalls],
        afterDone: [step1, step2, step3],
        shadowedCall: [shadowedStr, callLog],
        innerOrder: [innerOrderedStr, innerOrderLog],
        wrongArity: [wrongArityErr, wrongArityLog],
        arityThenThrow: [arityThenThrowErr, arityThenThrowLog],
        elemConv: [elemConvErr, elemConvLog],
        arrayLike: arrayLikeErr,
        valueThrow: [valueErr, valueCloseCount],
        pushForward,
        pushThrow,
      });
    }

    return new Response(`unknown case: ${pathname}`, { status: 404 });
  },
};
