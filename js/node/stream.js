// workerlet node:stream, node:stream/promises, node:stream/web, and
// node:stream/consumers lazy .rodata slice (PROTO-ISO-01).

export function initNodeStreamModules(P, native, globalsState) {
  const {
    Promise: PromiseCtor,
    TypeError: TypeErrorCtor,
    arrayIsArray,
    arrayPush,
    arrayPop,
    arrayShift,
    arrayUnshift,
    arraySlice,
    arrayJoin,
    stringSlice,
    createNodeError,
    getOpt,
    safeViewCopyToArrayBuffer,
    symAsyncIterator,
    symIterator,
  } = P;
  const { Buffer } = globalsState.bufferModule;
  const { EventEmitter } = native.getBuiltinModule('node:events');

  let cachedStringDecoderCtor = null;
  function getStringDecoderCtor() {
    if (!cachedStringDecoderCtor) {
      const mod = native.getBuiltinModule('node:string_decoder');
      cachedStringDecoderCtor = mod && mod.StringDecoder ? mod.StringDecoder : null;
    }
    return cachedStringDecoderCtor;
  }

  function createAbortError(signal) {
    const err = createNodeError('ABORT_ERR', 'The operation was aborted');
    err.name = 'AbortError';
    if (signal && signal.reason !== undefined) {
      err.cause = signal.reason;
    }
    return err;
  }

  // ---- Stream base ----
  class Stream extends EventEmitter {
    constructor() {
      super();
    }
    pipe(dest, options) {
      const source = this;
      const shouldEnd = getOpt(options, 'end') !== false;
      function ondata(chunk) {
        if (dest.writable !== false && dest.write(chunk) === false && source.pause) {
          source.pause();
        }
      }
      function ondrain() {
        if (source.readable && source.resume) source.resume();
      }
      let didEnd = false;
      function onend() {
        if (didEnd) return;
        didEnd = true;
        if (shouldEnd) {
          if (typeof dest.end === 'function') dest.end();
        }
      }
      function cleanup() {
        source.removeListener('data', ondata);
        dest.removeListener('drain', ondrain);
        source.removeListener('end', onend);
        source.removeListener('close', cleanup);
        dest.removeListener('close', cleanup);
      }
      source.on('data', ondata);
      dest.on('drain', ondrain);
      source.on('end', onend);
      source.on('close', cleanup);
      dest.on('close', cleanup);
      dest.emit('pipe', source);
      return dest;
    }
  }

  // ---- Readable ----
  class Readable extends Stream {
    constructor(options) {
      super();
      const isDuplex = this instanceof Duplex;
      const rObjOpt = getOpt(options, 'readableObjectMode');
      const objOpt = getOpt(options, 'objectMode');
      const objectMode = isDuplex && rObjOpt !== undefined ? !!rObjOpt : !!objOpt;

      const rHwmOpt = getOpt(options, 'readableHighWaterMark');
      const hwmOpt = getOpt(options, 'highWaterMark');
      const rawHwm = isDuplex && rHwmOpt !== undefined ? rHwmOpt : hwmOpt;
      const highWaterMark = rawHwm !== undefined ? rawHwm : objectMode ? 16 : 16384;

      const encOpt = getOpt(options, 'encoding');
      const readOpt = getOpt(options, 'read');
      const destroyOpt = getOpt(options, 'destroy');
      const signalOpt = getOpt(options, 'signal');

      this.readable = true;
      this.readableEnded = false;
      this.readableObjectMode = objectMode;
      this.readableHighWaterMark = highWaterMark;
      this.destroyed = false;
      this._readableState = {
        buffer: [],
        ended: false,
        endEmitted: false,
        reading: false,
        flowing: null,
        encoding: null,
        decoder: null,
        objectMode,
        highWaterMark,
        errored: null,
        destroyed: false,
      };
      if (encOpt !== undefined && encOpt !== null) {
        this.setEncoding(encOpt);
      }
      if (typeof readOpt === 'function') this._read = readOpt;
      if (typeof destroyOpt === 'function') this._destroy = destroyOpt;
      // Duplex attaches options.signal AFTER _writableState is initialized.
      if (!isDuplex && signalOpt !== undefined) {
        addAbortSignal(signalOpt, this);
      }
    }

    get readableLength() {
      const buf = this._readableState.buffer;
      if (this._readableState.objectMode) return buf.length;
      let total = 0;
      for (let i = 0; i < buf.length; i++) total += buf[i].length;
      return total;
    }

    get readableFlowing() {
      return this._readableState.flowing;
    }

    _read(_size) {}

    _destroy(err, cb) {
      if (typeof cb === 'function') cb(err);
    }

    setEncoding(encoding) {
      const st = this._readableState;
      st.encoding = encoding;
      const SDCtor = getStringDecoderCtor();
      st.decoder = SDCtor ? new SDCtor(encoding) : null;
      return this;
    }

    _resumeTransformIfNeeded() {
      const ts = this._transformState;
      const rSt = this._readableState;
      if (
        ts &&
        ts.writecb &&
        !this.destroyed &&
        (this.readableLength === 0 || this.readableLength < rSt.highWaterMark)
      ) {
        const cb = ts.writecb;
        ts.writecb = null;
        cb();
      }
    }

    push(chunk, encoding) {
      const st = this._readableState;
      if (chunk === null) {
        if (st.decoder) {
          const tail = st.decoder.end();
          if (tail && tail.length > 0) {
            if (st.flowing && st.buffer.length === 0) {
              this.emit('data', tail);
            } else {
              arrayPush(st.buffer, tail);
            }
          }
        }
        st.ended = true;
        this.readableEnded = true;
        if (st.flowing && st.buffer.length === 0 && !st.endEmitted) {
          this._emitEnd();
        } else if (this.listenerCount('readable') > 0) {
          this.emit('readable');
        }
        return false;
      }
      let item = chunk;
      if (!st.objectMode) {
        if (typeof chunk === 'string') {
          if (st.decoder) {
            const b = Buffer.from(chunk, encoding || 'utf8');
            item = st.decoder.write(b);
            if (item.length === 0) return this.readableLength < st.highWaterMark;
          } else {
            item = st.encoding ? chunk : Buffer.from(chunk, encoding || 'utf8');
          }
        } else if (Buffer.isBuffer(chunk) || P.arrayBufferIsView(chunk)) {
          const b = Buffer.isBuffer(chunk) ? chunk : Buffer.from(chunk);
          if (st.decoder) {
            item = st.decoder.write(b);
            if (item.length === 0) return this.readableLength < st.highWaterMark;
          } else {
            item = st.encoding ? b.toString(st.encoding) : b;
          }
        }
      }
      if (st.flowing && st.buffer.length === 0) {
        this.emit('data', item);
        if (st.flowing && !st.reading && !this.destroyed && !st.ended) {
          native.enqueueNextTick(() => this._flow());
        }
        return true;
      }
      arrayPush(st.buffer, item);
      if (this.listenerCount('readable') > 0) this.emit('readable');
      return this.readableLength < st.highWaterMark;
    }

    unshift(chunk, encoding) {
      if (chunk === null) return;
      const st = this._readableState;
      let item = chunk;
      if (!st.objectMode) {
        if (typeof chunk === 'string') {
          item = st.encoding ? chunk : Buffer.from(chunk, encoding || 'utf8');
        } else if (Buffer.isBuffer(chunk) || P.arrayBufferIsView(chunk)) {
          const b = Buffer.isBuffer(chunk) ? chunk : Buffer.from(chunk);
          item = st.encoding ? b.toString(st.encoding) : b;
        }
      }
      arrayUnshift(st.buffer, item);
    }

    _emitEnd() {
      const st = this._readableState;
      if (st.endEmitted) return;
      st.endEmitted = true;
      this.readableEnded = true;
      this.readable = false;
      this.emit('end');
      if (!this.destroyed) {
        if (!this._writableState) {
          this.destroy();
        } else if (this._writableState.finished) {
          this.destroy();
        } else if (this.allowHalfOpen === false && !this._writableState.ending) {
          this.end();
        }
      }
    }

    _maybeRead() {
      const st = this._readableState;
      if (st.reading || st.ended || this.destroyed) return;
      st.reading = true;
      try {
        this._read(st.highWaterMark);
      } finally {
        st.reading = false;
      }
    }

    read(n) {
      const st = this._readableState;
      if (n === 0) {
        if (st.buffer.length === 0 && !st.ended) {
          this._maybeRead();
        }
        return null;
      }
      if (
        (st.buffer.length === 0 ||
          (n !== undefined && !st.objectMode && this.readableLength < n)) &&
        !st.ended
      ) {
        this._maybeRead();
      }
      if (st.buffer.length === 0) {
        if (st.ended && !st.endEmitted) {
          native.enqueueNextTick(() => this._emitEnd());
        }
        return null;
      }
      let out;
      if (st.objectMode || n === undefined) {
        if (st.objectMode) {
          out = arrayShift(st.buffer);
        } else if (st.buffer.length === 1) {
          out = arrayShift(st.buffer);
        } else {
          const all = st.buffer;
          st.buffer = [];
          out = typeof all[0] === 'string' ? arrayJoin(all, '') : Buffer.concat(all);
        }
      } else {
        if (n < 0 || !P.numberIsFinite(n)) {
          return null;
        }
        const avail = this.readableLength;
        if (avail < n && !st.ended) {
          return null;
        }
        const want = avail < n ? avail : n;
        const first = st.buffer[0];
        if (typeof first === 'string') {
          if (first.length === want) {
            out = arrayShift(st.buffer);
          } else if (first.length > want) {
            out = stringSlice(first, 0, want);
            st.buffer[0] = stringSlice(first, want);
          } else {
            const parts = [];
            let rem = want;
            while (rem > 0 && st.buffer.length > 0) {
              const cur = st.buffer[0];
              if (cur.length <= rem) {
                arrayPush(parts, arrayShift(st.buffer));
                rem -= cur.length;
              } else {
                arrayPush(parts, stringSlice(cur, 0, rem));
                st.buffer[0] = stringSlice(cur, rem);
                rem = 0;
              }
            }
            out = arrayJoin(parts, '');
          }
        } else {
          const sliceBuf = (buf, a, b) => {
            const sub = P.safeUint8Subarray(buf, a, b);
            if (Buffer.isBuffer(buf)) P.objectSetPrototypeOf(sub, Buffer.prototype);
            return sub;
          };
          if (first.length === want) {
            out = arrayShift(st.buffer);
          } else if (first.length > want) {
            out = sliceBuf(first, 0, want);
            st.buffer[0] = sliceBuf(first, want);
          } else {
            const parts = [];
            let rem = want;
            while (rem > 0 && st.buffer.length > 0) {
              const cur = st.buffer[0];
              if (cur.length <= rem) {
                arrayPush(parts, arrayShift(st.buffer));
                rem -= cur.length;
              } else {
                arrayPush(parts, sliceBuf(cur, 0, rem));
                st.buffer[0] = sliceBuf(cur, rem);
                rem = 0;
              }
            }
            out = Buffer.concat(parts, want);
          }
        }
      }
      this._resumeTransformIfNeeded();
      if (st.buffer.length === 0 && st.ended && !st.endEmitted) {
        native.enqueueNextTick(() => this._emitEnd());
      }
      return out;
    }

    pause() {
      this._readableState.flowing = false;
      this.emit('pause');
      return this;
    }

    resume() {
      const st = this._readableState;
      st.flowing = true;
      this.emit('resume');
      native.enqueueNextTick(() => this._flow());
      return this;
    }

    _flow() {
      const st = this._readableState;
      while (st.flowing && !this.destroyed) {
        if (st.buffer.length === 0 && !st.ended) {
          const prevLen = st.buffer.length;
          const prevEnded = st.ended;
          this._maybeRead();
          if (st.buffer.length === prevLen && st.ended === prevEnded) break;
        }
        if (st.buffer.length > 0) {
          const chunk = arrayShift(st.buffer);
          this.emit('data', chunk);
          this._resumeTransformIfNeeded();
        } else if (st.ended) {
          this._emitEnd();
          break;
        } else {
          break;
        }
      }
    }

    on(ev, fn) {
      super.on(ev, fn);
      if (ev === 'data' && this._readableState.flowing !== false) {
        this.resume();
      }
      return this;
    }

    destroy(err) {
      if (this.destroyed) return this;
      this.destroyed = true;
      this._readableState.destroyed = true;
      this.readable = false;
      if (err) this._readableState.errored = err;
      native.enqueueNextTick(() => {
        this._destroy(err || null, (dErr) => {
          const finalErr = dErr || err;
          if (finalErr) this.emit('error', finalErr);
          this.emit('close');
        });
      });
      return this;
    }

    async *[symAsyncIterator]() {
      const queue = [];
      const waiters = [];
      let ended = this._readableState.endEmitted || this.destroyed;
      let err = this._readableState.errored;

      const onData = (chunk) => {
        if (waiters.length > 0) arrayShift(waiters).resolve({ value: chunk, done: false });
        else arrayPush(queue, chunk);
      };
      const onEnd = () => {
        ended = true;
        while (waiters.length > 0) arrayShift(waiters).resolve({ value: undefined, done: true });
      };
      const onClose = () => {
        ended = true;
        if (!err && this._readableState.errored) err = this._readableState.errored;
        while (waiters.length > 0) {
          const w = arrayShift(waiters);
          if (err) w.reject(err);
          else w.resolve({ value: undefined, done: true });
        }
      };
      const onError = (e) => {
        err = e;
        ended = true;
        while (waiters.length > 0) arrayShift(waiters).reject(e);
      };
      this.on('data', onData);
      this.once('end', onEnd);
      this.once('close', onClose);
      this.once('error', onError);
      try {
        while (true) {
          if (queue.length > 0) {
            yield arrayShift(queue);
            continue;
          }
          if (err) throw err;
          if (ended) return;
          const next = await new PromiseCtor((resolve, reject) =>
            arrayPush(waiters, { resolve, reject }),
          );
          if (next.done) return;
          yield next.value;
        }
      } finally {
        this.removeListener('data', onData);
        this.removeListener('end', onEnd);
        this.removeListener('close', onClose);
        this.removeListener('error', onError);
        if (!this.destroyed && !this._readableState.endEmitted) {
          this.destroy();
        }
      }
    }

    static from(iterable, options) {
      const objOpt = getOpt(options, 'objectMode');
      const objectMode = objOpt !== undefined ? !!objOpt : true;
      const merged = { __proto__: null };
      if (options && typeof options === 'object') {
        const keys = P.objectKeys(options);
        for (let i = 0; i < keys.length; i++) merged[keys[i]] = options[keys[i]];
      }
      merged.objectMode = objectMode;
      const r = new Readable(merged);
      const asyncIter =
        iterable && typeof iterable[symAsyncIterator] === 'function'
          ? iterable[symAsyncIterator]()
          : null;
      const syncIter =
        !asyncIter && iterable && typeof iterable[symIterator] === 'function'
          ? iterable[symIterator]()
          : null;
      if (!asyncIter && !syncIter) {
        throw createNodeError(
          'ERR_INVALID_ARG_TYPE',
          'The "iterable" argument must be iterable.',
          TypeErrorCtor,
        );
      }
      let busy = false;
      r._read = function readFromIter() {
        if (busy) return;
        busy = true;
        (async () => {
          try {
            while (!r.destroyed && !r._readableState.ended) {
              const step = asyncIter ? await asyncIter.next() : syncIter.next();
              if (step.done) {
                r.push(null);
                break;
              }
              if (!r.push(step.value)) break;
            }
          } catch (err) {
            r.destroy(err);
          } finally {
            busy = false;
          }
        })();
      };
      return r;
    }

    static toWeb(nodeReadable) {
      const ReadableStreamCtor = P.ReadableStream;
      return new ReadableStreamCtor({
        start(controller) {
          nodeReadable.on('data', (chunk) => {
            controller.enqueue(typeof chunk === 'string' ? Buffer.from(chunk) : chunk);
          });
          nodeReadable.once('end', () => controller.close());
          nodeReadable.once('error', (err) => controller.error(err));
        },
        cancel(reason) {
          if (nodeReadable.listenerCount('error') === 0) {
            nodeReadable.on('error', () => {});
          }
          nodeReadable.destroy(reason);
        },
      });
    }

    static fromWeb(webReadable, options) {
      const reader = webReadable.getReader();
      const r = new Readable(options);
      let pulling = false;
      r._read = function readWeb() {
        if (pulling) return;
        pulling = true;
        P.promiseThen(
          reader.read(),
          ({ value, done }) => {
            pulling = false;
            if (done) r.push(null);
            else r.push(r.readableObjectMode ? value : Buffer.from(value));
          },
          (err) => {
            pulling = false;
            r.destroy(err);
          },
        );
      };
      r._destroy = function destroyWeb(err, cb) {
        P.promiseThen(
          reader.cancel(err),
          () => cb(err),
          () => cb(err),
        );
      };
      return r;
    }
  }

  function createWritableState(stream, options, isDuplex) {
    const wObjOpt = getOpt(options, 'writableObjectMode');
    const objOpt = getOpt(options, 'objectMode');
    const objectMode = !!(isDuplex && wObjOpt !== undefined ? wObjOpt : objOpt);

    const wHwmOpt = getOpt(options, 'writableHighWaterMark');
    const hwmOpt = getOpt(options, 'highWaterMark');
    const rawHwm = isDuplex && wHwmOpt !== undefined ? wHwmOpt : hwmOpt;
    const highWaterMark = rawHwm !== undefined ? rawHwm : objectMode ? 16 : 16384;

    stream.writable = true;
    stream.writableEnded = false;
    stream.writableFinished = false;
    stream.writableObjectMode = objectMode;
    stream.writableHighWaterMark = highWaterMark;
    return {
      buffer: [],
      length: 0,
      writing: false,
      corked: 0,
      needDrain: false,
      ending: false,
      ended: false,
      finalCalled: false,
      finished: false,
      pendingcb: 0,
      endCallbacks: [],
      pendingDestroyEndCbs: null,
      destroyEmitted: false,
      objectMode,
      highWaterMark,
      errored: null,
      destroyed: false,
    };
  }

  function writableChunkLength(st, chunk) {
    if (st.objectMode) return 1;
    if (chunk == null) return 0;
    if (typeof chunk.length === 'number') return chunk.length;
    if (typeof chunk.byteLength === 'number') return chunk.byteLength;
    return 1;
  }

  // ---- Writable ----
  class Writable extends Stream {
    constructor(options) {
      super();
      this.destroyed = false;
      this._writableState = createWritableState(this, options, false);
      const writeOpt = getOpt(options, 'write');
      const finalOpt = getOpt(options, 'final');
      const destroyOpt = getOpt(options, 'destroy');
      const signalOpt = getOpt(options, 'signal');
      if (typeof writeOpt === 'function') this._write = writeOpt;
      if (typeof finalOpt === 'function') this._final = finalOpt;
      if (typeof destroyOpt === 'function') this._destroy = destroyOpt;
      if (signalOpt !== undefined) addAbortSignal(signalOpt, this);
    }

    get writableLength() {
      return this._writableState.length;
    }

    get writableNeedDrain() {
      return this._writableState.needDrain;
    }

    get writableCorked() {
      return this._writableState.corked;
    }

    cork() {
      this._writableState.corked++;
    }

    uncork() {
      const st = this._writableState;
      if (st.corked > 0) {
        st.corked--;
        if (
          st.corked === 0 &&
          !st.writing &&
          st.buffer.length > 0 &&
          !st.destroyed &&
          !st.errored
        ) {
          this._drainWrites(true);
        }
      }
    }

    _write(_chunk, _encoding, cb) {
      cb();
    }
    _final(cb) {
      cb();
    }
    _destroy(err, cb) {
      if (typeof cb === 'function') cb(err);
    }

    _destroyWritable(err, currentCb, defer) {
      if (this.destroyed) return this;
      this.destroyed = true;
      const st = this._writableState;
      st.destroyed = true;
      st.writing = false;
      st.needDrain = false;
      this.writable = false;
      if (err && !st.errored) st.errored = err;
      if (this._readableState) {
        this._readableState.destroyed = true;
        this.readable = false;
        if (err && !this._readableState.errored) this._readableState.errored = err;
      }
      if (this._transformState && this._transformState.writecb) {
        this._transformState.writecb = null;
      }
      const queued = st.buffer;
      st.buffer = [];
      st.length = 0;
      const endCbs = st.endCallbacks;
      st.endCallbacks = [];
      st.pendingDestroyEndCbs = endCbs;
      const finishDestroy = () => {
        st.destroyEmitted = true;
        const cbsToRun = st.pendingDestroyEndCbs || endCbs;
        st.pendingDestroyEndCbs = null;
        if (err) {
          if (typeof currentCb === 'function') currentCb(err);
          for (let i = 0; i < queued.length; i++) {
            if (typeof queued[i].cb === 'function') queued[i].cb(err);
          }
          for (let i = 0; i < cbsToRun.length; i++) {
            cbsToRun[i](err);
          }
        }
        this._destroy(err || null, (dErr) => {
          const finalErr = dErr || err;
          if (finalErr) this.emit('error', finalErr);
          this.emit('close');
        });
      };
      if (defer) {
        native.enqueueNextTick(finishDestroy);
      } else {
        finishDestroy();
      }
      return this;
    }

    _failWrite(currentCb, err, defer) {
      const st = this._writableState;
      if (st.errored) return;
      st.errored = err;
      this._destroyWritable(err, currentCb, defer || st.pendingcb > 0);
    }

    _drainWrites(allowSyncDrain) {
      const st = this._writableState;
      const deferredCbs = [];
      while (
        !st.writing &&
        st.corked === 0 &&
        st.buffer.length > 0 &&
        !st.destroyed &&
        !st.errored
      ) {
        const entry = arrayShift(st.buffer);
        st.writing = true;
        let sync = true;
        let done = false;
        let syncCompleted = false;
        const onDone = (err) => {
          if (done) return;
          done = true;
          st.writing = false;
          st.length -= entry.size;
          if (st.length < 0) st.length = 0;
          if (err) {
            if (deferredCbs.length > 0) {
              const snap = arraySlice(deferredCbs);
              deferredCbs.length = 0;
              st.pendingcb += snap.length;
              native.enqueueNextTick(() => {
                st.pendingcb -= snap.length;
                for (let i = 0; i < snap.length; i++) snap[i]();
              });
            }
            this._failWrite(entry.cb, err, sync);
            return;
          }
          if (sync) {
            syncCompleted = true;
            if (typeof entry.cb === 'function') {
              arrayPush(deferredCbs, entry.cb);
            }
            return;
          }
          // Async completion: match Node.js order (drain before write callback when empty).
          if (
            st.buffer.length === 0 &&
            !st.ending &&
            !st.destroyed &&
            !st.errored &&
            st.needDrain &&
            st.length === 0
          ) {
            st.needDrain = false;
            this.emit('drain');
          }
          if (typeof entry.cb === 'function') entry.cb();
          this._afterWrite();
        };
        try {
          this._write(entry.chunk, entry.encoding, onDone);
        } catch (err) {
          onDone(err);
          return;
        }
        sync = false;
        if (!syncCompleted) {
          if (deferredCbs.length > 0) {
            st.pendingcb += deferredCbs.length;
            const snap = deferredCbs;
            native.enqueueNextTick(() => {
              st.pendingcb -= snap.length;
              for (let i = 0; i < snap.length; i++) snap[i]();
              if (!st.destroyed && !st.errored) {
                this._maybeFinish(false);
              }
            });
          }
          return;
        }
      }
      if (st.destroyed || st.errored) {
        if (deferredCbs.length > 0) {
          st.pendingcb += deferredCbs.length;
          const snap = deferredCbs;
          native.enqueueNextTick(() => {
            st.pendingcb -= snap.length;
            for (let i = 0; i < snap.length; i++) snap[i]();
          });
        }
        return;
      }
      // RA-P0-2: When draining an already-needDrain stream (from uncork() or async
      // _afterWrite()), schedule 'drain' before deferred sync write callbacks so
      // cork/uncork and async-then-sync queues never deadlock upstream pipe()/pipeline().
      const shouldEmitDrain =
        !!allowSyncDrain &&
        !st.writing &&
        st.buffer.length === 0 &&
        st.corked === 0 &&
        !st.ending &&
        st.needDrain &&
        st.length === 0;
      if (deferredCbs.length > 0) {
        st.pendingcb += deferredCbs.length;
        native.enqueueNextTick(() => {
          st.pendingcb -= deferredCbs.length;
          if (
            shouldEmitDrain &&
            !st.destroyed &&
            !st.errored &&
            !st.ending &&
            st.needDrain &&
            st.length === 0
          ) {
            st.needDrain = false;
            this.emit('drain');
          }
          // Completed writes ALWAYS deliver their public callback, even if a later
          // write or explicit destroy() failed the stream in the same turn.
          for (let i = 0; i < deferredCbs.length; i++) deferredCbs[i]();
          if (!st.destroyed && !st.errored) {
            if (st.buffer.length > 0 && !st.writing && st.corked === 0) {
              this._drainWrites(true);
            } else {
              this._maybeFinish(false);
            }
          }
        });
      } else if (shouldEmitDrain) {
        native.enqueueNextTick(() => {
          if (
            !st.destroyed &&
            !st.errored &&
            !st.ending &&
            st.needDrain &&
            st.length === 0 &&
            st.corked === 0
          ) {
            st.needDrain = false;
            this.emit('drain');
          }
        });
      } else if (!st.writing && st.buffer.length === 0 && st.ending) {
        this._maybeFinish(false);
      }
    }

    _afterWrite() {
      const st = this._writableState;
      if (st.destroyed || st.errored) return;
      if (st.buffer.length > 0 && st.corked === 0) {
        this._drainWrites(true);
        return;
      }
      if (st.ending) {
        this._maybeFinish(false);
        return;
      }
      if (st.needDrain && st.length === 0) {
        st.needDrain = false;
        this.emit('drain');
      }
    }

    _maybeFinish(deferSyncFinish) {
      const st = this._writableState;
      if (
        !st.ending ||
        st.writing ||
        st.buffer.length > 0 ||
        st.pendingcb > 0 ||
        st.finalCalled ||
        st.destroyed ||
        st.errored
      ) {
        return;
      }
      st.finalCalled = true;
      let syncFinal = !!deferSyncFinish;
      let finalDone = false;
      const completeFinish = () => {
        if (st.destroyed || st.errored) return;
        const cbs = st.endCallbacks;
        st.endCallbacks = [];
        this.writableFinished = true;
        st.finished = true;
        this.writable = false;
        for (let i = 0; i < cbs.length; i++) cbs[i]();
        this.emit('finish');
        if (!this.destroyed && (!this._readableState || this._readableState.endEmitted)) {
          this.destroy();
        }
      };
      const finishCb = (err) => {
        if (finalDone) return;
        finalDone = true;
        if (err) {
          this._failWrite(null, err, syncFinal);
          return;
        }
        if (syncFinal) {
          native.enqueueNextTick(completeFinish);
        } else {
          completeFinish();
        }
      };
      try {
        this._final(finishCb);
      } catch (err) {
        finishCb(err);
      }
      syncFinal = false;
    }

    write(chunk, encoding, cb) {
      if (typeof encoding === 'function') {
        cb = encoding;
        encoding = 'utf8';
      }
      const st = this._writableState;
      if (this.writableEnded || st.ending || st.ended) {
        const err = createNodeError('ERR_STREAM_WRITE_AFTER_END', 'write after end');
        if (typeof cb === 'function') cb(err);
        this.emit('error', err);
        return false;
      }
      if (this.destroyed || st.destroyed) {
        const err = createNodeError(
          'ERR_STREAM_DESTROYED',
          'Cannot call write after a stream was destroyed',
        );
        if (typeof cb === 'function') cb(err);
        return false;
      }
      const enc = encoding || 'utf8';
      const payload =
        !this.writableObjectMode && typeof chunk === 'string' ? Buffer.from(chunk, enc) : chunk;
      const size = writableChunkLength(st, payload);
      st.length += size;
      arrayPush(st.buffer, { chunk: payload, encoding: enc, size, cb });
      if (!st.writing && st.corked === 0) {
        this._drainWrites(false);
      }
      // Compute backpressure AFTER synchronous _drainWrites() so sync writes
      // below highWaterMark return true and never emit spurious/duplicate 'drain'.
      const ret = !st.destroyed && !st.errored && st.length < st.highWaterMark;
      if (!ret && !st.destroyed && !st.errored && !st.ending) {
        st.needDrain = true;
        if (!st.writing && st.buffer.length === 0 && st.length === 0) {
          // highWaterMark === 0 edge case: emit drain on nextTick once.
          native.enqueueNextTick(() => {
            if (!st.destroyed && !st.errored && !st.ending && st.needDrain && st.length === 0) {
              st.needDrain = false;
              this.emit('drain');
            }
          });
        }
      }
      return ret;
    }

    end(chunk, encoding, cb) {
      if (typeof chunk === 'function') {
        cb = chunk;
        chunk = undefined;
        encoding = undefined;
      } else if (typeof encoding === 'function') {
        cb = encoding;
        encoding = undefined;
      }
      const st = this._writableState;
      if (typeof cb === 'function') {
        if (st.errored) {
          if (st.pendingDestroyEndCbs && !st.destroyEmitted) {
            // Same-turn pending destroy: deliver cb before 'error'/'close'.
            arrayPush(st.pendingDestroyEndCbs, cb);
          } else {
            const err = st.errored;
            native.enqueueNextTick(() => cb(err));
          }
        } else if (st.finished) {
          native.enqueueNextTick(cb);
        } else {
          arrayPush(st.endCallbacks, cb);
        }
      }
      if (chunk !== undefined && chunk !== null) {
        this.write(chunk, encoding);
      }
      if (st.corked > 0) {
        st.corked = 0;
        if (!st.writing && st.buffer.length > 0 && !st.destroyed && !st.errored) {
          this._drainWrites();
        }
      }
      if (!st.ending) {
        this.writableEnded = true;
        st.ending = true;
        st.ended = true;
        this._maybeFinish(true);
      }
      return this;
    }

    destroy(err) {
      return this._destroyWritable(err, null, true);
    }

    static toWeb(nodeWritable) {
      const WritableStreamCtor = P.WritableStream;
      return new WritableStreamCtor({
        write(chunk) {
          return new PromiseCtor((resolve, reject) => {
            nodeWritable.write(chunk, (err) => (err ? reject(err) : resolve()));
          });
        },
        close() {
          return new PromiseCtor((resolve, reject) => {
            nodeWritable.end((err) => (err ? reject(err) : resolve()));
          });
        },
        abort(reason) {
          return new PromiseCtor((resolve) => {
            if (nodeWritable.listenerCount('error') === 0) {
              nodeWritable.on('error', () => {});
            }
            if (nodeWritable.destroyed) {
              resolve();
              return;
            }
            nodeWritable.once('close', () => resolve());
            nodeWritable.destroy(reason);
          });
        },
      });
    }

    static fromWeb(webWritable, options) {
      const writer = webWritable.getWriter();
      const merged = { __proto__: null };
      if (options && typeof options === 'object') {
        const keys = P.objectKeys(options);
        for (let i = 0; i < keys.length; i++) merged[keys[i]] = options[keys[i]];
      }
      merged.write = function writeWeb(chunk, _enc, cb) {
        P.promiseThen(
          writer.write(chunk),
          () => cb(),
          (err) => cb(err),
        );
      };
      merged.final = function finalWeb(cb) {
        P.promiseThen(
          writer.close(),
          () => cb(),
          (err) => cb(err),
        );
      };
      merged.destroy = function destroyWeb(err, cb) {
        P.promiseThen(
          writer.abort(err),
          () => cb(err),
          () => cb(err),
        );
      };
      return new Writable(merged);
    }
  }

  // ---- Duplex ----
  class Duplex extends Readable {
    constructor(options) {
      super(options);
      const allowHalfOpt = getOpt(options, 'allowHalfOpen');
      this.allowHalfOpen = allowHalfOpt !== undefined ? !!allowHalfOpt : true;
      this._writableState = createWritableState(this, options, true);
      const writeOpt = getOpt(options, 'write');
      const finalOpt = getOpt(options, 'final');
      const signalOpt = getOpt(options, 'signal');
      if (typeof writeOpt === 'function') this._write = writeOpt;
      if (typeof finalOpt === 'function') this._final = finalOpt;
      if (signalOpt !== undefined) addAbortSignal(signalOpt, this);
    }
    get writableLength() {
      return this._writableState.length;
    }
    get writableNeedDrain() {
      return this._writableState.needDrain;
    }
    get writableCorked() {
      return this._writableState.corked;
    }
  }
  Duplex.prototype.cork = Writable.prototype.cork;
  Duplex.prototype.uncork = Writable.prototype.uncork;
  Duplex.prototype._write = Writable.prototype._write;
  Duplex.prototype._final = Writable.prototype._final;
  Duplex.prototype._destroyWritable = Writable.prototype._destroyWritable;
  Duplex.prototype._failWrite = Writable.prototype._failWrite;
  Duplex.prototype._drainWrites = Writable.prototype._drainWrites;
  Duplex.prototype._afterWrite = Writable.prototype._afterWrite;
  Duplex.prototype._maybeFinish = Writable.prototype._maybeFinish;
  Duplex.prototype.write = Writable.prototype.write;
  Duplex.prototype.end = Writable.prototype.end;
  Duplex.prototype.destroy = Writable.prototype.destroy;
  Duplex.toWeb = function duplexToWeb(d) {
    return { readable: Readable.toWeb(d), writable: Writable.toWeb(d) };
  };
  Duplex.fromWeb = function duplexFromWeb(pair, options) {
    const r = Readable.fromWeb(pair.readable, options);
    const w = Writable.fromWeb(pair.writable, options);
    const merged = { __proto__: null };
    if (options && typeof options === 'object') {
      const keys = P.objectKeys(options);
      for (let i = 0; i < keys.length; i++) merged[keys[i]] = options[keys[i]];
    }
    merged.read = function readPair(n) {
      const chunk = r.read(n);
      if (chunk !== null) this.push(chunk);
    };
    merged.write = function writePair(chunk, enc, cb) {
      w.write(chunk, enc, cb);
    };
    merged.final = function finalPair(cb) {
      w.end(cb);
    };
    const d = new Duplex(merged);
    r.on('data', (c) => d.push(c));
    r.once('end', () => d.push(null));
    r.once('error', (e) => d.destroy(e));
    return d;
  };

  // ---- Transform & PassThrough ----
  class Transform extends Duplex {
    constructor(options) {
      super(options);
      this._transformState = {
        writecb: null,
      };
      const transformOpt = getOpt(options, 'transform');
      const flushOpt = getOpt(options, 'flush');
      if (typeof transformOpt === 'function') this._transform = transformOpt;
      if (typeof flushOpt === 'function') this._flush = flushOpt;
    }
    _read(_size) {
      this._resumeTransformIfNeeded();
    }
    _transform(chunk, _encoding, cb) {
      cb(null, chunk);
    }
    _flush(cb) {
      cb();
    }
    _write(chunk, encoding, cb) {
      this._transform(chunk, encoding, (err, data) => {
        if (err) return cb(err);
        if (data !== undefined && data !== null) {
          this.push(data);
        }
        const rSt = this._readableState;
        // RA-P1-4: Gate backpressure on actual readableLength (including transforms
        // calling this.push(chunk); cb(); directly) and avoid parking when readableLength === 0.
        if (
          !this.destroyed &&
          !rSt.ended &&
          this.readableLength > 0 &&
          this.readableLength >= rSt.highWaterMark
        ) {
          // Hold writable callback until downstream reads drain readable buffer.
          this._transformState.writecb = cb;
        } else {
          cb();
        }
      });
    }
    _final(cb) {
      this._flush((err, data) => {
        if (err) return cb(err);
        if (data !== undefined && data !== null) this.push(data);
        this.push(null);
        cb();
      });
    }
  }

  class PassThrough extends Transform {
    constructor(options) {
      super(options);
    }
  }

  // ---- finished / pipeline / addAbortSignal ----
  function finished(stream, opts, callback) {
    if (typeof opts === 'function') {
      callback = opts;
      opts = undefined;
    }
    const rSt = stream._readableState;
    const wSt = stream._writableState;
    const optReadable = getOpt(opts, 'readable');
    const optWritable = getOpt(opts, 'writable');
    const signal = getOpt(opts, 'signal');
    const checkReadable = optReadable !== undefined ? !!optReadable : !!(rSt || stream.readable);
    const checkWritable = optWritable !== undefined ? !!optWritable : !!(wSt || stream.writable);

    let readableEnded = !checkReadable || !!(rSt ? rSt.endEmitted : stream.readableEnded);
    let writableFinished = !checkWritable || !!(wSt ? wSt.finished : stream.writableFinished);

    let done = false;
    const onDone = (err) => {
      if (done) return;
      done = true;
      cleanup();
      if (typeof callback === 'function') callback(err || undefined);
    };
    const onEnd = () => {
      readableEnded = true;
      if (writableFinished) onDone();
    };
    const onFinish = () => {
      writableFinished = true;
      if (readableEnded) onDone();
    };
    const onClose = () => {
      if ((checkReadable && !readableEnded) || (checkWritable && !writableFinished)) {
        const prevErr = (wSt && wSt.errored) || (rSt && rSt.errored);
        onDone(prevErr || createNodeError('ERR_STREAM_PREMATURE_CLOSE', 'Premature close'));
        return;
      }
      onDone();
    };
    const onError = (err) => onDone(err);
    const onAbort = () => onDone(createAbortError(signal));

    function cleanup() {
      stream.removeListener('end', onEnd);
      stream.removeListener('finish', onFinish);
      stream.removeListener('close', onClose);
      stream.removeListener('error', onError);
      if (signal && typeof signal.removeEventListener === 'function') {
        signal.removeEventListener('abort', onAbort);
      }
    }

    if (signal !== undefined) {
      if (!signal || typeof signal !== 'object' || !('aborted' in signal)) {
        throw createNodeError(
          'ERR_INVALID_ARG_TYPE',
          'The "signal" argument must be an instance of AbortSignal.',
          TypeErrorCtor,
        );
      }
      if (signal.aborted) {
        native.enqueueNextTick(() => onDone(createAbortError(signal)));
        return cleanup;
      }
      signal.addEventListener('abort', onAbort, { once: true });
    }

    stream.once('end', onEnd);
    stream.once('finish', onFinish);
    stream.once('close', onClose);
    stream.once('error', onError);

    const alreadyErrored = (wSt && wSt.errored) || (rSt && rSt.errored);
    if (alreadyErrored) {
      native.enqueueNextTick(() => onDone(alreadyErrored));
    } else if (readableEnded && writableFinished) {
      native.enqueueNextTick(() => onDone());
    } else if (stream.destroyed) {
      native.enqueueNextTick(() =>
        onDone(createNodeError('ERR_STREAM_PREMATURE_CLOSE', 'Premature close')),
      );
    }
    return cleanup;
  }

  function isPipelineOptionsObject(val) {
    if (val === null || typeof val !== 'object') return false;
    if (arrayIsArray(val)) return false;
    if (
      typeof val.pipe === 'function' ||
      typeof val.on === 'function' ||
      typeof val.write === 'function' ||
      typeof val[symAsyncIterator] === 'function'
    ) {
      return false;
    }
    return true;
  }

  function pipeline(...args) {
    let cb;
    if (args.length > 0 && typeof args[args.length - 1] === 'function') {
      cb = arrayPop(args);
    }
    let opts;
    if (args.length > 1 && isPipelineOptionsObject(args[args.length - 1])) {
      opts = arrayPop(args);
    }
    let streams = args;
    if (streams.length === 1 && arrayIsArray(streams[0])) {
      streams = arraySlice(streams[0]);
    }
    if (streams.length < 2) {
      throw createNodeError(
        'ERR_MISSING_ARGS',
        'The "streams" argument must be specified.',
        TypeErrorCtor,
      );
    }
    const signal = getOpt(opts, 'signal');
    const pipeEnd = getOpt(opts, 'end');
    const cleanups = [];
    let settled = false;

    const finishAll = (err) => {
      if (settled) return;
      settled = true;
      for (let i = 0; i < cleanups.length; i++) cleanups[i]();
      if (signal && typeof signal.removeEventListener === 'function') {
        signal.removeEventListener('abort', onAbort);
      }
      if (err) {
        for (let i = 0; i < streams.length; i++) {
          const s = streams[i];
          if (
            s &&
            typeof s.on === 'function' &&
            (typeof s.listenerCount !== 'function' || s.listenerCount('error') === 0)
          ) {
            s.on('error', () => {});
          }
          if (s && typeof s.destroy === 'function' && !s.destroyed) {
            s.destroy();
          }
        }
      }
      if (typeof cb === 'function') cb(err || undefined);
    };

    const onAbort = () => finishAll(createAbortError(signal));
    if (signal !== undefined) {
      if (!signal || typeof signal !== 'object' || !('aborted' in signal)) {
        throw createNodeError(
          'ERR_INVALID_ARG_TYPE',
          'The "signal" argument must be an instance of AbortSignal.',
          TypeErrorCtor,
        );
      }
      if (signal.aborted) {
        native.enqueueNextTick(() => finishAll(createAbortError(signal)));
        return streams[streams.length - 1];
      }
      signal.addEventListener('abort', onAbort, { once: true });
    }

    const lastIdx = streams.length - 1;
    let remaining = streams.length;
    for (let i = 0; i < streams.length; i++) {
      const s = streams[i];
      const isFirst = i === 0;
      const isLast = i === lastIdx;
      const checkReadable = !isLast;
      const checkWritable = !isFirst;
      arrayPush(
        cleanups,
        finished(
          s,
          { __proto__: null, readable: checkReadable, writable: checkWritable },
          (err) => {
            if (err) {
              finishAll(err);
              return;
            }
            remaining--;
            if (remaining === 0) {
              finishAll();
            }
          },
        ),
      );
      if (i < lastIdx) {
        const pipeOpts =
          i === lastIdx - 1 && pipeEnd !== undefined
            ? { __proto__: null, end: pipeEnd }
            : undefined;
        s.pipe(streams[i + 1], pipeOpts);
      }
    }
    return streams[lastIdx];
  }

  function addAbortSignal(signal, stream) {
    if (!signal || typeof signal !== 'object' || !('aborted' in signal)) {
      throw createNodeError(
        'ERR_INVALID_ARG_TYPE',
        'The "signal" argument must be an instance of AbortSignal.',
        TypeErrorCtor,
      );
    }
    const onAbort = () => {
      const err = createAbortError(signal);
      if (typeof stream.destroy === 'function') stream.destroy(err);
    };
    if (signal.aborted) {
      onAbort();
    } else {
      signal.addEventListener('abort', onAbort, { once: true });
      stream.once('close', () => signal.removeEventListener('abort', onAbort));
    }
    return stream;
  }

  const isErrored = (s) =>
    !!(
      s &&
      ((s._readableState && s._readableState.errored) ||
        (s._writableState && s._writableState.errored))
    );
  const isReadable = (s) => !!(s && s.readable && !s.destroyed);
  const isWritable = (s) => !!(s && s.writable && !s.destroyed);
  const isDisturbed = (s) =>
    !!(s && s._readableState && (s._readableState.flowing !== null || s._readableState.ended));

  Stream.Stream = Stream;
  Stream.Readable = Readable;
  Stream.Writable = Writable;
  Stream.Duplex = Duplex;
  Stream.Transform = Transform;
  Stream.PassThrough = PassThrough;
  Stream.pipeline = pipeline;
  Stream.finished = finished;
  Stream.addAbortSignal = addAbortSignal;
  Stream.isErrored = isErrored;
  Stream.isReadable = isReadable;
  Stream.isWritable = isWritable;
  Stream.isDisturbed = isDisturbed;

  // ---- node:stream/promises ----
  function pipelinePromise(...args) {
    return new PromiseCtor((resolve, reject) => {
      try {
        pipeline(...args, (err) => (err ? reject(err) : resolve()));
      } catch (err) {
        reject(err);
      }
    });
  }
  function finishedPromise(stream, opts) {
    return new PromiseCtor((resolve, reject) => {
      try {
        finished(stream, opts, (err) => (err ? reject(err) : resolve()));
      } catch (err) {
        reject(err);
      }
    });
  }
  const streamPromisesModule = {
    pipeline: pipelinePromise,
    finished: finishedPromise,
  };
  streamPromisesModule.default = streamPromisesModule;
  Stream.promises = streamPromisesModule;

  // ---- node:stream/web (startup-captured Web Streams intrinsics, PROTO-ISO-01) ----
  const streamWebModule = {
    ReadableStream: P.ReadableStream,
    WritableStream: P.WritableStream,
    TransformStream: P.TransformStream,
    ByteLengthQueuingStrategy: P.ByteLengthQueuingStrategy,
    CountQueuingStrategy: P.CountQueuingStrategy,
    TextEncoderStream: P.TextEncoderStream,
    TextDecoderStream: P.TextDecoderStream,
    CompressionStream: P.CompressionStream,
    DecompressionStream: P.DecompressionStream,
  };
  streamWebModule.default = streamWebModule;

  // ---- node:stream/consumers ----
  async function consumeBuffer(stream) {
    const chunks = [];
    for await (const chunk of stream) {
      arrayPush(chunks, typeof chunk === 'string' ? Buffer.from(chunk) : Buffer.from(chunk));
    }
    return Buffer.concat(chunks);
  }
  async function consumeArrayBuffer(stream) {
    const buf = await consumeBuffer(stream);
    return safeViewCopyToArrayBuffer(buf);
  }
  async function consumeText(stream) {
    return (await consumeBuffer(stream)).toString('utf8');
  }
  async function consumeJson(stream) {
    return P.jsonParse(await consumeText(stream));
  }
  async function consumeBlob(stream) {
    return new P.Blob([await consumeBuffer(stream)]);
  }
  const streamConsumersModule = {
    buffer: consumeBuffer,
    arrayBuffer: consumeArrayBuffer,
    text: consumeText,
    json: consumeJson,
    blob: consumeBlob,
  };
  streamConsumersModule.default = streamConsumersModule;

  const streamModule = {
    default: Stream,
    Stream,
    Readable,
    Writable,
    Duplex,
    Transform,
    PassThrough,
    pipeline,
    finished,
    addAbortSignal,
    isErrored,
    isReadable,
    isWritable,
    isDisturbed,
    promises: streamPromisesModule,
  };

  return {
    __proto__: null,
    'node:stream': streamModule,
    'node:stream/promises': streamPromisesModule,
    'node:stream/web': streamWebModule,
    'node:stream/consumers': streamConsumersModule,
  };
}
