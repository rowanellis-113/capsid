// workerlet node:async_hooks, node:diagnostics_channel, node:timers (+ /promises),
// and node:perf_hooks implementations (ALS-ISO-01 & PROTO-ISO-01).

export function createObservableModules(P, native, globalTimers) {
  const {
    Map: MapCtor,
    Promise: PromiseCtor,
    TypeError: TypeErrorCtor,
    objectCreate,
    objectFreeze,
    arrayPush,
    arraySlice,
    arraySplice,
    arrayIndexOf,
    mapGet,
    mapSet,
    mapHas,
    mapDelete,
    mapEntries,
    reflectApply,
    createNodeError,
    setTimeout: intrinsicSetTimeout,
    clearTimeout: intrinsicClearTimeout,
    setInterval: intrinsicSetInterval,
    clearInterval: intrinsicClearInterval,
    performance,
  } = P;

  // ---- node:async_hooks (ALS-ISO-01) ----
  // Snapshot is an immutable Map (copied on write in run/exit/enterWith) stored
  // directly in QuickJS JSContext::current_als_snapshot via native C++ hooks.
  let nextAlsId = 1;
  let nextAsyncId = 1;

  function cloneSnapshotWith(prev, key, value, hasValue) {
    const next = new MapCtor();
    if (prev !== undefined && prev !== null) {
      // PROTO-ISO-01: use captured Map.prototype.forEach (immune to Array/Map iterator mutation).
      P.mapForEach(prev, (v, k) => {
        mapSet(next, k, v);
      });
    }
    if (hasValue) {
      mapSet(next, key, value);
    } else {
      mapDelete(next, key);
    }
    return next;
  }

  class AsyncLocalStorage {
    constructor() {
      this._id = nextAlsId++;
    }

    static bind(fn) {
      if (typeof fn !== 'function') {
        throw createNodeError(
          'ERR_INVALID_ARG_TYPE',
          'The "fn" argument must be of type function.',
          TypeErrorCtor,
        );
      }
      const snapshot = native.alsGetSnapshot();
      return function boundAls(...args) {
        const prev = native.alsSwapSnapshot(snapshot);
        try {
          return reflectApply(fn, this, args);
        } finally {
          native.alsSwapSnapshot(prev);
        }
      };
    }

    static snapshot() {
      const snapshot = native.alsGetSnapshot();
      return function runInSnapshot(fn, ...args) {
        if (typeof fn !== 'function') {
          throw createNodeError(
            'ERR_INVALID_ARG_TYPE',
            'The "fn" argument must be of type function.',
            TypeErrorCtor,
          );
        }
        const prev = native.alsSwapSnapshot(snapshot);
        try {
          return reflectApply(fn, undefined, args);
        } finally {
          native.alsSwapSnapshot(prev);
        }
      };
    }

    disable() {
      // Clear only the current async context's entry so disable() in one request
      // never disrupts concurrent requests sharing this AsyncLocalStorage instance.
      const snap = native.alsGetSnapshot();
      if (snap !== undefined && snap !== null && mapHas(snap, this._id)) {
        native.alsSwapSnapshot(cloneSnapshotWith(snap, this._id, undefined, false));
      }
    }

    getStore() {
      const snap = native.alsGetSnapshot();
      if (snap === undefined || snap === null) return undefined;
      return mapGet(snap, this._id);
    }

    enterWith(store) {
      // ALS-ISO-01: forbid polluting the worker's global root context at top-level.
      if (native.alsIsTopLevel()) {
        throw new TypeErrorCtor(
          'AsyncLocalStorage.prototype.enterWith() is not allowed during top-level module evaluation',
        );
      }
      const next = cloneSnapshotWith(native.alsGetSnapshot(), this._id, store, true);
      native.alsSwapSnapshot(next);
    }

    run(store, callback, ...args) {
      if (typeof callback !== 'function') {
        throw createNodeError(
          'ERR_INVALID_ARG_TYPE',
          'The "callback" argument must be of type function.',
          TypeErrorCtor,
        );
      }
      const next = cloneSnapshotWith(native.alsGetSnapshot(), this._id, store, true);
      const prev = native.alsSwapSnapshot(next);
      try {
        return reflectApply(callback, undefined, args);
      } finally {
        native.alsSwapSnapshot(prev);
      }
    }

    exit(callback, ...args) {
      if (typeof callback !== 'function') {
        throw createNodeError(
          'ERR_INVALID_ARG_TYPE',
          'The "callback" argument must be of type function.',
          TypeErrorCtor,
        );
      }
      const next = cloneSnapshotWith(native.alsGetSnapshot(), this._id, undefined, false);
      const prev = native.alsSwapSnapshot(next);
      try {
        return reflectApply(callback, undefined, args);
      } finally {
        native.alsSwapSnapshot(prev);
      }
    }
  }

  class AsyncResource {
    constructor(type, _options) {
      if (typeof type !== 'string' || type.length === 0) {
        throw createNodeError(
          'ERR_INVALID_ARG_TYPE',
          'The "type" argument must be a non-empty string.',
          TypeErrorCtor,
        );
      }
      this.type = type;
      this._asyncId = nextAsyncId++;
      this._triggerAsyncId = 0;
      this._snapshot = native.alsGetSnapshot();
    }

    static bind(fn, type = 'bound-anonymous-fn', thisArg) {
      if (typeof fn !== 'function') {
        throw createNodeError(
          'ERR_INVALID_ARG_TYPE',
          'The "fn" argument must be of type function.',
          TypeErrorCtor,
        );
      }
      const resource = new AsyncResource(type);
      return resource.bind(fn, thisArg);
    }

    asyncId() {
      return this._asyncId;
    }

    triggerAsyncId() {
      return this._triggerAsyncId;
    }

    emitDestroy() {
      return this;
    }

    runInAsyncScope(fn, thisArg, ...args) {
      if (typeof fn !== 'function') {
        throw createNodeError(
          'ERR_INVALID_ARG_TYPE',
          'The "fn" argument must be of type function.',
          TypeErrorCtor,
        );
      }
      const prev = native.alsSwapSnapshot(this._snapshot);
      try {
        return reflectApply(fn, thisArg, args);
      } finally {
        native.alsSwapSnapshot(prev);
      }
    }

    bind(fn, thisArg) {
      if (typeof fn !== 'function') {
        throw createNodeError(
          'ERR_INVALID_ARG_TYPE',
          'The "fn" argument must be of type function.',
          TypeErrorCtor,
        );
      }
      const resource = this;
      const bound = function boundAsyncResource(...args) {
        return resource.runInAsyncScope(fn, thisArg === undefined ? this : thisArg, ...args);
      };
      bound.asyncResource = resource;
      return bound;
    }
  }

  const asyncHooksModule = {
    AsyncLocalStorage,
    AsyncResource,
    executionAsyncId: () => 1,
    triggerAsyncId: () => 0,
    executionAsyncResource: () => ({}),
    createHook() {
      throw createNodeError(
        'ERR_UNSUPPORTED_OPERATION',
        'async_hooks.createHook() is not supported in workerlet; use AsyncLocalStorage instead',
      );
    },
  };
  asyncHooksModule.default = asyncHooksModule;

  // ---- node:diagnostics_channel ----
  const kMaxDiagnosticsChannels = 4096;
  const channelsRegistry = new MapCtor();

  function evictInactiveChannelsIfFull() {
    if (P.mapSizeGet(channelsRegistry) < kMaxDiagnosticsChannels) return;
    P.mapForEach(channelsRegistry, (ch, key) => {
      if (!ch.hasSubscribers) mapDelete(channelsRegistry, key);
    });
  }

  class Channel {
    constructor(name) {
      this.name = name;
      this._subscribers = [];
      this._stores = [];
    }

    get hasSubscribers() {
      return this._subscribers.length > 0 || this._stores.length > 0;
    }

    subscribe(subscription) {
      if (typeof subscription !== 'function') {
        throw createNodeError(
          'ERR_INVALID_ARG_TYPE',
          'The "subscription" argument must be of type function.',
          TypeErrorCtor,
        );
      }
      if (!mapHas(channelsRegistry, this.name)) {
        evictInactiveChannelsIfFull();
        if (P.mapSizeGet(channelsRegistry) >= kMaxDiagnosticsChannels) {
          throw createNodeError(
            'ERR_OUT_OF_RANGE',
            'diagnostics_channel registry capacity exceeded',
            P.RangeError,
          );
        }
        mapSet(channelsRegistry, this.name, this);
      }
      arrayPush(this._subscribers, subscription);
    }

    unsubscribe(subscription) {
      const idx = arrayIndexOf(this._subscribers, subscription);
      if (idx === -1) return false;
      arraySplice(this._subscribers, idx, 1);
      if (!this.hasSubscribers && mapGet(channelsRegistry, this.name) === this) {
        mapDelete(channelsRegistry, this.name);
      }
      return true;
    }

    publish(message) {
      const subs = arraySlice(this._subscribers);
      for (let i = 0; i < subs.length; i++) {
        subs[i](message, this.name);
      }
    }

    bindStore(store, transform) {
      if (!mapHas(channelsRegistry, this.name)) {
        evictInactiveChannelsIfFull();
        if (P.mapSizeGet(channelsRegistry) >= kMaxDiagnosticsChannels) {
          throw createNodeError(
            'ERR_OUT_OF_RANGE',
            'diagnostics_channel registry capacity exceeded',
            P.RangeError,
          );
        }
        mapSet(channelsRegistry, this.name, this);
      }
      arrayPush(this._stores, { store, transform });
    }

    unbindStore(store) {
      for (let i = 0; i < this._stores.length; i++) {
        if (this._stores[i].store === store) {
          arraySplice(this._stores, i, 1);
          if (!this.hasSubscribers && mapGet(channelsRegistry, this.name) === this) {
            mapDelete(channelsRegistry, this.name);
          }
          return true;
        }
      }
      return false;
    }

    runStores(context, fn, thisArg, ...args) {
      const stores = arraySlice(this._stores);
      let idx = 0;
      const next = () => {
        if (idx >= stores.length) {
          this.publish(context);
          return reflectApply(fn, thisArg, args);
        }
        const entry = stores[idx++];
        const val = typeof entry.transform === 'function' ? entry.transform(context) : context;
        return entry.store.run(val, next);
      };
      return next();
    }
  }

  function channel(name) {
    if (typeof name !== 'string' && typeof name !== 'symbol') {
      throw createNodeError(
        'ERR_INVALID_ARG_TYPE',
        'The "name" argument must be of type string or symbol.',
        TypeErrorCtor,
      );
    }
    let ch = mapGet(channelsRegistry, name);
    if (!ch) {
      evictInactiveChannelsIfFull();
      if (P.mapSizeGet(channelsRegistry) >= kMaxDiagnosticsChannels) {
        throw createNodeError(
          'ERR_OUT_OF_RANGE',
          'diagnostics_channel registry capacity exceeded',
          P.RangeError,
        );
      }
      ch = new Channel(name);
      mapSet(channelsRegistry, name, ch);
    }
    return ch;
  }

  function hasSubscribers(name) {
    const ch = mapGet(channelsRegistry, name);
    return ch ? ch.hasSubscribers : false;
  }

  function subscribe(name, onMessage) {
    channel(name).subscribe(onMessage);
  }

  function unsubscribe(name, onMessage) {
    const ch = mapGet(channelsRegistry, name);
    return ch ? ch.unsubscribe(onMessage) : false;
  }

  const TRACING_EVENTS = ['start', 'end', 'asyncStart', 'asyncEnd', 'error'];

  class TracingChannel {
    constructor(nameOrChannels) {
      if (typeof nameOrChannels === 'string') {
        this.start = channel(`tracing:${nameOrChannels}:start`);
        this.end = channel(`tracing:${nameOrChannels}:end`);
        this.asyncStart = channel(`tracing:${nameOrChannels}:asyncStart`);
        this.asyncEnd = channel(`tracing:${nameOrChannels}:asyncEnd`);
        this.error = channel(`tracing:${nameOrChannels}:error`);
      } else if (nameOrChannels && typeof nameOrChannels === 'object') {
        for (let i = 0; i < TRACING_EVENTS.length; i++) {
          const ev = TRACING_EVENTS[i];
          this[ev] = nameOrChannels[ev] instanceof Channel ? nameOrChannels[ev] : channel(ev);
        }
      } else {
        throw createNodeError(
          'ERR_INVALID_ARG_TYPE',
          'nameOrChannels must be a string or object',
          TypeErrorCtor,
        );
      }
    }

    get hasSubscribers() {
      return (
        this.start.hasSubscribers ||
        this.end.hasSubscribers ||
        this.asyncStart.hasSubscribers ||
        this.asyncEnd.hasSubscribers ||
        this.error.hasSubscribers
      );
    }

    subscribe(subscribers) {
      if (!subscribers || typeof subscribers !== 'object') return;
      for (let i = 0; i < TRACING_EVENTS.length; i++) {
        const ev = TRACING_EVENTS[i];
        if (typeof subscribers[ev] === 'function') {
          this[ev].subscribe(subscribers[ev]);
        }
      }
    }

    unsubscribe(subscribers) {
      if (!subscribers || typeof subscribers !== 'object') return false;
      let ok = true;
      for (let i = 0; i < TRACING_EVENTS.length; i++) {
        const ev = TRACING_EVENTS[i];
        if (typeof subscribers[ev] === 'function') {
          if (!this[ev].unsubscribe(subscribers[ev])) ok = false;
        }
      }
      return ok;
    }

    traceSync(fn, context = {}, thisArg, ...args) {
      if (!this.hasSubscribers) return reflectApply(fn, thisArg, args);
      return this.start.runStores(context, () => {
        try {
          const result = reflectApply(fn, thisArg, args);
          context.result = result;
          return result;
        } catch (err) {
          context.error = err;
          this.error.publish(context);
          throw err;
        } finally {
          this.end.publish(context);
        }
      });
    }

    tracePromise(fn, context = {}, thisArg, ...args) {
      if (!this.hasSubscribers) return reflectApply(fn, thisArg, args);
      return this.start.runStores(context, () => {
        let promise;
        try {
          promise = reflectApply(fn, thisArg, args);
        } catch (err) {
          context.error = err;
          this.error.publish(context);
          this.end.publish(context);
          throw err;
        }
        this.end.publish(context);
        return P.promiseThen(
          P.promiseResolve(promise),
          (result) => {
            context.result = result;
            this.asyncStart.publish(context);
            this.asyncEnd.publish(context);
            return result;
          },
          (err) => {
            context.error = err;
            this.error.publish(context);
            this.asyncStart.publish(context);
            this.asyncEnd.publish(context);
            throw err;
          },
        );
      });
    }

    traceCallback(fn, position = -1, context = {}, thisArg, ...args) {
      if (!this.hasSubscribers) return reflectApply(fn, thisArg, args);
      const cbIdx = position < 0 ? args.length + position : position;
      const origCb = args[cbIdx];
      if (typeof origCb === 'function') {
        const self = this;
        args[cbIdx] = function tracedCallback(...cbArgs) {
          if (cbArgs[0]) {
            context.error = cbArgs[0];
            self.error.publish(context);
          } else {
            context.result = cbArgs[1];
          }
          self.asyncStart.publish(context);
          try {
            return reflectApply(origCb, this, cbArgs);
          } finally {
            self.asyncEnd.publish(context);
          }
        };
      }
      return this.traceSync(fn, context, thisArg, ...args);
    }
  }

  function tracingChannel(nameOrChannels) {
    return new TracingChannel(nameOrChannels);
  }

  const diagnosticsChannelModule = {
    Channel,
    TracingChannel,
    channel,
    hasSubscribers,
    subscribe,
    unsubscribe,
    tracingChannel,
  };
  diagnosticsChannelModule.default = diagnosticsChannelModule;

  // ---- node:timers & node:timers/promises ----
  const timersModule = {
    setTimeout: intrinsicSetTimeout,
    clearTimeout: intrinsicClearTimeout,
    setInterval: intrinsicSetInterval,
    clearInterval: intrinsicClearInterval,
    setImmediate: globalTimers.setImmediate,
    clearImmediate: globalTimers.clearImmediate,
  };
  timersModule.default = timersModule;

  function makeAbortError(signal) {
    if (signal && signal.reason !== undefined) return signal.reason;
    return createNodeError('ABORT_ERR', 'The operation was aborted');
  }

  function setTimeoutPromise(delay = 1, value, options) {
    const signal = P.getOpt(options, 'signal');
    return new PromiseCtor((resolve, reject) => {
      if (signal && signal.aborted) return reject(makeAbortError(signal));
      const onAbort = () => {
        intrinsicClearTimeout(id);
        reject(makeAbortError(signal));
      };
      const id = intrinsicSetTimeout(() => {
        if (signal) signal.removeEventListener('abort', onAbort);
        resolve(value);
      }, delay);
      if (signal) signal.addEventListener('abort', onAbort, { once: true });
    });
  }

  function setImmediatePromise(value, options) {
    const signal = P.getOpt(options, 'signal');
    return new PromiseCtor((resolve, reject) => {
      if (signal && signal.aborted) return reject(makeAbortError(signal));
      const onAbort = () => {
        globalTimers.clearImmediate(imm);
        reject(makeAbortError(signal));
      };
      const imm = globalTimers.setImmediate(() => {
        if (signal) signal.removeEventListener('abort', onAbort);
        resolve(value);
      });
      if (signal) signal.addEventListener('abort', onAbort, { once: true });
    });
  }

  async function* setIntervalPromise(delay = 1, value, options) {
    const signal = P.getOpt(options, 'signal');
    while (true) {
      if (signal && signal.aborted) throw makeAbortError(signal);
      await setTimeoutPromise(delay, value, options);
      yield value;
    }
  }

  const timersScheduler = {
    wait(delay = 0, options) {
      return setTimeoutPromise(delay, undefined, options);
    },
    yield() {
      return setImmediatePromise(undefined);
    },
  };

  const timersPromisesModule = {
    setTimeout: setTimeoutPromise,
    setImmediate: setImmediatePromise,
    setInterval: setIntervalPromise,
    scheduler: timersScheduler,
  };
  timersPromisesModule.default = timersPromisesModule;

  // ---- node:perf_hooks ----
  class PerformanceObserver {
    constructor(callback) {
      this._callback = callback;
    }
    observe() {}
    disconnect() {}
    takeRecords() {
      return [];
    }
  }

  const perfHooksModule = {
    performance,
    PerformanceObserver,
    constants: objectFreeze({}),
  };
  perfHooksModule.default = perfHooksModule;

  return {
    asyncHooksModule,
    diagnosticsChannelModule,
    timersModule,
    timersPromisesModule,
    perfHooksModule,
  };
}
