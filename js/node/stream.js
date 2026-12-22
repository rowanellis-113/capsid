// Capsid node:stream, node:stream/promises, node:stream/web, and
// node:stream/consumers lazy .rodata slice (PROTO-ISO-01).

export function initNodeStreamModules(P, native, globalsState) {
  const {
    Promise: PromiseCtor,
    TypeError: TypeErrorCtor,
    objectSetPrototypeOf,
    arrayIsArray,
    arrayPush,
    arrayShift,
    arraySlice,
    reflectApply,
    createNodeError,
    symAsyncIterator,
    symIterator,
  } = P;
  const { Buffer } = globalsState.bufferModule;
  const { EventEmitter } = native.getBuiltinModule('node:events');

  // ---- Stream base ----
  class Stream extends EventEmitter {
    constructor() {
      super();
    }
    pipe(dest, options) {
      const source = this;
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
        if (!options || options.end !== false) {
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
    constructor(options = {}) {
      super();
      this.readable = true;
      this.readableEnded = false;
      this.readableObjectMode = !!options.objectMode;
      this.readableHighWaterMark = options.highWaterMark || (this.readableObjectMode ? 16 : 16384);
      this.destroyed = false;
      this._readableState = {
        buffer: [],
        ended: false,
        endEmitted: false,
        reading: false,
        flowing: null,
        encoding: options.encoding || null,
        objectMode: this.readableObjectMode,
        highWaterMark: this.readableHighWaterMark,
        errored: null,
        destroyed: false,
      };
      if (typeof options.read === 'function') this._read = options.read;
      if (typeof options.destroy === 'function') this._destroy = options.destroy;
      if (options.signal) addAbortSignal(options.signal, this);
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
      this._readableState.encoding = encoding;
      return this;
    }

    push(chunk, encoding) {
      const st = this._readableState;
      if (chunk === null) {
        st.ended = true;
        this.readableEnded = true;
        if (st.flowing && st.buffer.length === 0 && !st.endEmitted) {
          this._emitEnd();
        }
        return false;
      }
      let item = chunk;
      if (!st.objectMode) {
        if (typeof chunk === 'string') {
          item = st.encoding ? chunk : Buffer.from(chunk, encoding || 'utf8');
        } else if (Buffer.isBuffer(chunk) || P.arrayBufferIsView(chunk)) {
          const b = Buffer.isBuffer(chunk) ? chunk : Buffer.from(chunk);
          item = st.encoding ? b.toString(st.encoding) : b;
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
      const item =
        !st.objectMode && typeof chunk === 'string' && !st.encoding
          ? Buffer.from(chunk, encoding || 'utf8')
          : chunk;
      P.arrayUnshift(st.buffer, item);
    }

    _emitEnd() {
      const st = this._readableState;
      if (st.endEmitted) return;
      st.endEmitted = true;
      this.readableEnded = true;
      this.readable = false;
      this.emit('end');
      if (!this.destroyed) this.destroy();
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
      if (st.buffer.length === 0 && !st.ended) {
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
          out = typeof all[0] === 'string' ? P.arrayJoin(all, '') : Buffer.concat(all);
        }
      } else {
        const first = st.buffer[0];
        if (first.length <= n) {
          out = arrayShift(st.buffer);
        } else if (typeof first === 'string') {
          out = P.stringSlice(first, 0, n);
          st.buffer[0] = P.stringSlice(first, n);
        } else {
          out = first.subarray(0, n);
          st.buffer[0] = first.subarray(n);
        }
      }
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
      this._destroy(err || null, (dErr) => {
        const finalErr = dErr || err;
        if (finalErr) this.emit('error', finalErr);
        this.emit('close');
      });
      return this;
    }

    async *[symAsyncIterator]() {
      const queue = [];
      const waiters = [];
      let ended = this._readableState.endEmitted;
      let err = this._readableState.errored;

      const onData = (chunk) => {
        if (waiters.length > 0) arrayShift(waiters).resolve({ value: chunk, done: false });
        else arrayPush(queue, chunk);
      };
      const onEnd = () => {
        ended = true;
        while (waiters.length > 0) arrayShift(waiters).resolve({ value: undefined, done: true });
      };
      const onError = (e) => {
        err = e;
        ended = true;
        while (waiters.length > 0) arrayShift(waiters).reject(e);
      };
      this.on('data', onData);
      this.once('end', onEnd);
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
        this.removeListener('error', onError);
      }
    }

    static from(iterable, options = {}) {
      const objectMode = options.objectMode !== undefined ? !!options.objectMode : true;
      const r = new Readable({ ...options, objectMode });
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
      const ReadableStreamCtor = globalThis.ReadableStream;
      return new ReadableStreamCtor({
        start(controller) {
          nodeReadable.on('data', (chunk) => {
            controller.enqueue(typeof chunk === 'string' ? Buffer.from(chunk) : chunk);
          });
          nodeReadable.once('end', () => controller.close());
          nodeReadable.once('error', (err) => controller.error(err));
        },
        cancel(reason) {
          nodeReadable.destroy(reason);
        },
      });
    }

    static fromWeb(webReadable, options = {}) {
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
    const objectMode = !!(isDuplex
      ? options.writableObjectMode || options.objectMode
      : options.objectMode);
    const hwmOpt = isDuplex
      ? options.writableHighWaterMark !== undefined
        ? options.writableHighWaterMark
        : options.highWaterMark
      : options.highWaterMark;
    const highWaterMark = hwmOpt !== undefined ? hwmOpt : objectMode ? 16 : 16384;
    stream.writable = true;
    stream.writableEnded = false;
    stream.writableFinished = false;
    stream.writableObjectMode = objectMode;
    stream.writableHighWaterMark = highWaterMark;
    return {
      buffer: [],
      length: 0,
      writing: false,
      needDrain: false,
      ending: false,
      ended: false,
      finalCalled: false,
      finished: false,
      pendingcb: 0,
      endCallbacks: [],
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
    constructor(options = {}) {
      super();
      this.destroyed = false;
      this._writableState = createWritableState(this, options, false);
      if (typeof options.write === 'function') this._write = options.write;
      if (typeof options.final === 'function') this._final = options.final;
      if (typeof options.destroy === 'function') this._destroy = options.destroy;
      if (options.signal) addAbortSignal(options.signal, this);
    }

    get writableLength() {
      return this._writableState.length;
    }

    get writableNeedDrain() {
      return this._writableState.needDrain;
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
      const queued = st.buffer;
      st.buffer = [];
      st.length = 0;
      const endCbs = st.endCallbacks;
      st.endCallbacks = [];
      const finishDestroy = () => {
        if (err) {
          if (typeof currentCb === 'function') currentCb(err);
          for (let i = 0; i < queued.length; i++) {
            if (typeof queued[i].cb === 'function') queued[i].cb(err);
          }
          for (let i = 0; i < endCbs.length; i++) {
            endCbs[i](err);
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

    _drainWrites() {
      const st = this._writableState;
      const deferredCbs = [];
      while (!st.writing && st.buffer.length > 0 && !st.destroyed && !st.errored) {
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
      const shouldDrain =
        !st.writing && st.buffer.length === 0 && !st.ending && st.needDrain && st.length === 0;
      if (shouldDrain) {
        st.needDrain = false;
      }
      if (deferredCbs.length > 0 || shouldDrain) {
        st.pendingcb += deferredCbs.length;
        native.enqueueNextTick(() => {
          st.pendingcb -= deferredCbs.length;
          if (shouldDrain && !st.destroyed && !st.errored && !st.ending) {
            this.emit('drain');
          }
          // Completed writes ALWAYS deliver their public callback, even if a later
          // write or explicit destroy() failed the stream in the same turn.
          for (let i = 0; i < deferredCbs.length; i++) deferredCbs[i]();
          if (!st.destroyed && !st.errored) {
            if (st.buffer.length > 0 && !st.writing) {
              this._drainWrites();
            } else {
              this._maybeFinish(false);
            }
          }
        });
      } else if (!st.writing && st.buffer.length === 0 && st.ending) {
        this._maybeFinish(false);
      }
    }

    _afterWrite() {
      const st = this._writableState;
      if (st.destroyed || st.errored) return;
      if (st.buffer.length > 0) {
        this._drainWrites();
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
      const ret = st.length < st.highWaterMark;
      if (!ret) {
        st.needDrain = true;
      }
      arrayPush(st.buffer, { chunk: payload, encoding: enc, size, cb });
      if (!st.writing) {
        this._drainWrites();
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
      if (chunk !== undefined && chunk !== null) {
        this.write(chunk, encoding);
      }
      const st = this._writableState;
      if (typeof cb === 'function') {
        if (st.errored) {
          const err = st.errored;
          native.enqueueNextTick(() => cb(err));
        } else if (st.finished) {
          native.enqueueNextTick(cb);
        } else {
          arrayPush(st.endCallbacks, cb);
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
      const WritableStreamCtor = globalThis.WritableStream;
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
          nodeWritable.destroy(reason);
        },
      });
    }

    static fromWeb(webWritable, options = {}) {
      const writer = webWritable.getWriter();
      return new Writable({
        ...options,
        write(chunk, _enc, cb) {
          P.promiseThen(
            writer.write(chunk),
            () => cb(),
            (err) => cb(err),
          );
        },
        final(cb) {
          P.promiseThen(
            writer.close(),
            () => cb(),
            (err) => cb(err),
          );
        },
        destroy(err, cb) {
          P.promiseThen(
            writer.abort(err),
            () => cb(err),
            () => cb(err),
          );
        },
      });
    }
  }

  // ---- Duplex ----
  class Duplex extends Readable {
    constructor(options = {}) {
      super(options);
      this._writableState = createWritableState(this, options, true);
      if (typeof options.write === 'function') this._write = options.write;
      if (typeof options.final === 'function') this._final = options.final;
    }
    get writableLength() {
      return this._writableState.length;
    }
    get writableNeedDrain() {
      return this._writableState.needDrain;
    }
  }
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
  Duplex.fromWeb = function duplexFromWeb(pair, options = {}) {
    const r = Readable.fromWeb(pair.readable, options);
    const w = Writable.fromWeb(pair.writable, options);
    const d = new Duplex({
      ...options,
      read(n) {
        const chunk = r.read(n);
        if (chunk !== null) this.push(chunk);
      },
      write(chunk, enc, cb) {
        w.write(chunk, enc, cb);
      },
      final(cb) {
        w.end(cb);
      },
    });
    r.on('data', (c) => d.push(c));
    r.once('end', () => d.push(null));
    r.once('error', (e) => d.destroy(e));
    return d;
  };

  // ---- Transform & PassThrough ----
  class Transform extends Duplex {
    constructor(options = {}) {
      super(options);
      if (typeof options.transform === 'function') this._transform = options.transform;
      if (typeof options.flush === 'function') this._flush = options.flush;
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
        if (data !== undefined && data !== null) this.push(data);
        cb();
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
      opts = {};
    }
    let done = false;
    const onDone = (err) => {
      if (done) return;
      done = true;
      cleanup();
      if (typeof callback === 'function') callback(err || undefined);
    };
    const onEnd = () => onDone();
    const onFinish = () => onDone();
    const onClose = () => onDone();
    const onError = (err) => onDone(err);
    function cleanup() {
      stream.removeListener('end', onEnd);
      stream.removeListener('finish', onFinish);
      stream.removeListener('close', onClose);
      stream.removeListener('error', onError);
    }
    stream.once('end', onEnd);
    stream.once('finish', onFinish);
    stream.once('close', onClose);
    stream.once('error', onError);
    const wSt = stream._writableState;
    const rSt = stream._readableState;
    const alreadyErrored = (wSt && wSt.errored) || (rSt && rSt.errored);
    const alreadyFinished =
      (wSt && wSt.finished && (!rSt || rSt.endEmitted)) || (!wSt && rSt && rSt.endEmitted);
    if (alreadyErrored) {
      native.enqueueNextTick(() => onDone(alreadyErrored));
    } else if (alreadyFinished) {
      native.enqueueNextTick(() => onDone());
    }
    return cleanup;
  }

  function pipeline(...streams) {
    let cb;
    if (typeof streams[streams.length - 1] === 'function') {
      cb = P.arrayPop(streams);
    }
    if (streams.length === 1 && arrayIsArray(streams[0])) {
      streams = streams[0];
    }
    if (streams.length < 2) {
      throw createNodeError(
        'ERR_MISSING_ARGS',
        'The "streams" argument must be specified.',
        TypeErrorCtor,
      );
    }
    let settled = false;
    const finishAll = (err) => {
      if (settled) return;
      settled = true;
      if (err) {
        for (let i = 0; i < streams.length; i++) {
          if (typeof streams[i].destroy === 'function') streams[i].destroy(err);
        }
      }
      if (typeof cb === 'function') cb(err || undefined);
    };
    for (let i = 0; i < streams.length; i++) {
      streams[i].once('error', finishAll);
      if (i < streams.length - 1) {
        streams[i].pipe(streams[i + 1]);
      }
    }
    const last = streams[streams.length - 1];
    finished(last, finishAll);
    return last;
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
      const err =
        signal.reason !== undefined
          ? signal.reason
          : createNodeError('ABORT_ERR', 'The operation was aborted');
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
  function pipelinePromise(...streams) {
    return new PromiseCtor((resolve, reject) => {
      pipeline(...streams, (err) => (err ? reject(err) : resolve()));
    });
  }
  function finishedPromise(stream, opts) {
    return new PromiseCtor((resolve, reject) => {
      finished(stream, opts || {}, (err) => (err ? reject(err) : resolve()));
    });
  }
  const streamPromisesModule = {
    pipeline: pipelinePromise,
    finished: finishedPromise,
  };
  streamPromisesModule.default = streamPromisesModule;
  Stream.promises = streamPromisesModule;

  // ---- node:stream/web ----
  const streamWebModule = {
    get ReadableStream() {
      return globalThis.ReadableStream;
    },
    get WritableStream() {
      return globalThis.WritableStream;
    },
    get TransformStream() {
      return globalThis.TransformStream;
    },
    get ByteLengthQueuingStrategy() {
      return globalThis.ByteLengthQueuingStrategy;
    },
    get CountQueuingStrategy() {
      return globalThis.CountQueuingStrategy;
    },
    get TextEncoderStream() {
      return globalThis.TextEncoderStream;
    },
    get TextDecoderStream() {
      return globalThis.TextDecoderStream;
    },
    get CompressionStream() {
      return globalThis.CompressionStream;
    },
    get DecompressionStream() {
      return globalThis.DecompressionStream;
    },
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
    return buf.buffer.slice(buf.byteOffset, buf.byteOffset + buf.byteLength);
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
