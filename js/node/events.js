// workerlet node:events implementation (PROTO-ISO-01).

export function createEventsModule(P) {
  const {
    Symbol: SymbolCtor,
    Promise: PromiseCtor,
    TypeError: TypeErrorCtor,
    RangeError: RangeErrorCtor,
    Error: ErrorCtor,
    objectCreate,
    objectKeys,
    objectGetOwnPropertySymbols,
    arrayPush,
    arrayUnshift,
    arraySlice,
    arraySplice,
    arrayConcat,
    reflectApply,
    createNodeError,
  } = P;

  const errorMonitor = SymbolCtor.for('events.errorMonitor');
  const captureRejectionSymbol = SymbolCtor.for('nodejs.rejection');

  function checkListener(listener) {
    if (typeof listener !== 'function') {
      throw createNodeError(
        'ERR_INVALID_ARG_TYPE',
        'The "listener" argument must be of type function.',
        TypeErrorCtor,
      );
    }
  }

  function EventEmitter(opts) {
    EventEmitter.init.call(this, opts);
  }

  EventEmitter.EventEmitter = EventEmitter;
  EventEmitter.defaultMaxListeners = 10;
  EventEmitter.errorMonitor = errorMonitor;
  EventEmitter.captureRejectionSymbol = captureRejectionSymbol;
  EventEmitter.captureRejections = false;

  EventEmitter.init = function init(opts) {
    if (this._events === undefined || this._events === P.objectGetPrototypeOf(this)._events) {
      this._events = objectCreate(null);
      this._eventsCount = 0;
    }
    this._maxListeners = this._maxListeners || undefined;
    if (opts && opts.captureRejections !== undefined) {
      this._captureRejections = !!opts.captureRejections;
    }
  };

  EventEmitter.prototype._events = undefined;
  EventEmitter.prototype._eventsCount = 0;
  EventEmitter.prototype._maxListeners = undefined;

  EventEmitter.prototype.setMaxListeners = function setMaxListeners(n) {
    if (typeof n !== 'number' || n < 0 || P.numberIsNaN(n)) {
      throw createNodeError(
        'ERR_OUT_OF_RANGE',
        'The value of "n" is out of range.',
        RangeErrorCtor,
      );
    }
    this._maxListeners = n;
    return this;
  };

  EventEmitter.prototype.getMaxListeners = function getMaxListeners() {
    if (this._maxListeners === undefined) return EventEmitter.defaultMaxListeners;
    return this._maxListeners;
  };

  EventEmitter.prototype.emit = function emit(type, ...args) {
    let doError = type === 'error';
    const events = this._events;
    if (events !== undefined) {
      if (doError && events[errorMonitor] !== undefined) {
        this.emit(errorMonitor, ...args);
      }
      doError = doError && events.error === undefined;
    } else if (!doError) {
      return false;
    }
    if (doError) {
      const er = args.length > 0 ? args[0] : undefined;
      if (er instanceof ErrorCtor) throw er;
      const err = new ErrorCtor(`Unhandled error.${er ? ` (${er})` : ''}`);
      err.context = er;
      throw err;
    }
    const handler = events[type];
    if (handler === undefined) return false;
    if (typeof handler === 'function') {
      reflectApply(handler, this, args);
    } else {
      const listeners = arraySlice(handler);
      for (let i = 0; i < listeners.length; ++i) {
        reflectApply(listeners[i], this, args);
      }
    }
    return true;
  };

  function addListenerImpl(target, type, listener, prepend) {
    checkListener(listener);
    let events = target._events;
    if (events === undefined) {
      events = target._events = objectCreate(null);
      target._eventsCount = 0;
    } else {
      if (events.newListener !== undefined) {
        target.emit('newListener', type, listener.listener ? listener.listener : listener);
        events = target._events;
      }
    }
    const existing = events[type];
    if (existing === undefined) {
      events[type] = listener;
      ++target._eventsCount;
    } else {
      if (typeof existing === 'function') {
        events[type] = prepend ? [listener, existing] : [existing, listener];
      } else if (prepend) {
        arrayUnshift(existing, listener);
      } else {
        arrayPush(existing, listener);
      }
    }
    return target;
  }

  EventEmitter.prototype.addListener = function addListener(type, listener) {
    return addListenerImpl(this, type, listener, false);
  };
  EventEmitter.prototype.on = EventEmitter.prototype.addListener;

  EventEmitter.prototype.prependListener = function prependListener(type, listener) {
    return addListenerImpl(this, type, listener, true);
  };

  function onceWrap(target, type, listener) {
    let fired = false;
    function wrapper(...args) {
      if (!fired) {
        target.removeListener(type, wrapper);
        fired = true;
        return reflectApply(listener, target, args);
      }
    }
    wrapper.listener = listener;
    return wrapper;
  }

  EventEmitter.prototype.once = function once(type, listener) {
    checkListener(listener);
    this.on(type, onceWrap(this, type, listener));
    return this;
  };

  EventEmitter.prototype.prependOnceListener = function prependOnceListener(type, listener) {
    checkListener(listener);
    this.prependListener(type, onceWrap(this, type, listener));
    return this;
  };

  EventEmitter.prototype.removeListener = function removeListener(type, listener) {
    checkListener(listener);
    const events = this._events;
    if (events === undefined) return this;
    const list = events[type];
    if (list === undefined) return this;
    if (list === listener || list.listener === listener) {
      if (--this._eventsCount === 0) {
        this._events = objectCreate(null);
      } else {
        delete events[type];
        if (events.removeListener) {
          this.emit('removeListener', type, list.listener || listener);
        }
      }
    } else if (typeof list !== 'function') {
      let position = -1;
      for (let i = list.length - 1; i >= 0; i--) {
        if (list[i] === listener || list[i].listener === listener) {
          position = i;
          break;
        }
      }
      if (position < 0) return this;
      const originalListener = list[position].listener || listener;
      if (list.length === 1) {
        delete events[type];
        --this._eventsCount;
      } else {
        arraySplice(list, position, 1);
        if (list.length === 1) events[type] = list[0];
      }
      if (events.removeListener !== undefined) {
        this.emit('removeListener', type, originalListener);
      }
    }
    return this;
  };
  EventEmitter.prototype.off = EventEmitter.prototype.removeListener;

  EventEmitter.prototype.removeAllListeners = function removeAllListeners(type) {
    const events = this._events;
    if (events === undefined) return this;
    if (arguments.length === 0) {
      this._events = objectCreate(null);
      this._eventsCount = 0;
      return this;
    }
    if (events[type] !== undefined) {
      delete events[type];
      if (--this._eventsCount === 0) this._events = objectCreate(null);
    }
    return this;
  };

  EventEmitter.prototype.listeners = function listeners(type) {
    const events = this._events;
    if (events === undefined) return [];
    const evlistener = events[type];
    if (evlistener === undefined) return [];
    if (typeof evlistener === 'function') return [evlistener.listener || evlistener];
    const out = [];
    for (let i = 0; i < evlistener.length; i++) {
      arrayPush(out, evlistener[i].listener || evlistener[i]);
    }
    return out;
  };

  EventEmitter.prototype.rawListeners = function rawListeners(type) {
    const events = this._events;
    if (events === undefined) return [];
    const evlistener = events[type];
    if (evlistener === undefined) return [];
    if (typeof evlistener === 'function') return [evlistener];
    return arraySlice(evlistener);
  };

  EventEmitter.prototype.listenerCount = function listenerCount(type) {
    const events = this._events;
    if (events !== undefined) {
      const evlistener = events[type];
      if (typeof evlistener === 'function') return 1;
      if (evlistener !== undefined) return evlistener.length;
    }
    return 0;
  };

  EventEmitter.prototype.eventNames = function eventNames() {
    if (this._eventsCount <= 0 || this._events === undefined) return [];
    return arrayConcat(objectKeys(this._events), objectGetOwnPropertySymbols(this._events));
  };

  EventEmitter.listenerCount = function listenerCount(emitter, type) {
    return typeof emitter.listenerCount === 'function'
      ? emitter.listenerCount(type)
      : EventEmitter.prototype.listenerCount.call(emitter, type);
  };

  EventEmitter.getEventListeners = function getEventListeners(emitter, name) {
    if (typeof emitter.listeners === 'function') return emitter.listeners(name);
    return [];
  };

  EventEmitter.setMaxListeners = function setMaxListeners(
    n = EventEmitter.defaultMaxListeners,
    ...targets
  ) {
    for (let i = 0; i < targets.length; i++) {
      if (targets[i] && typeof targets[i].setMaxListeners === 'function') {
        targets[i].setMaxListeners(n);
      }
    }
  };

  EventEmitter.once = function once(emitter, name, options) {
    const signal = P.getOpt(options, 'signal');
    return new PromiseCtor((resolve, reject) => {
      if (signal && signal.aborted) {
        reject(
          signal.reason !== undefined
            ? signal.reason
            : createNodeError('ABORT_ERR', 'The operation was aborted'),
        );
        return;
      }
      const onEvent = (...args) => {
        cleanup();
        resolve(args);
      };
      const onError = (err) => {
        cleanup();
        reject(err);
      };
      const onAbort = () => {
        cleanup();
        reject(
          signal.reason !== undefined
            ? signal.reason
            : createNodeError('ABORT_ERR', 'The operation was aborted'),
        );
      };
      function cleanup() {
        if (typeof emitter.removeListener === 'function') {
          emitter.removeListener(name, onEvent);
          if (name !== 'error') emitter.removeListener('error', onError);
        } else if (typeof emitter.removeEventListener === 'function') {
          emitter.removeEventListener(name, onEvent);
        }
        if (signal) signal.removeEventListener('abort', onAbort);
      }
      if (typeof emitter.once === 'function') {
        emitter.once(name, onEvent);
        if (name !== 'error') emitter.once('error', onError);
      } else if (typeof emitter.addEventListener === 'function') {
        emitter.addEventListener(name, onEvent, { once: true });
      }
      if (signal) signal.addEventListener('abort', onAbort, { once: true });
    });
  };

  EventEmitter.on = function on(emitter, event, options) {
    const signal = P.getOpt(options, 'signal');
    const queue = [];
    const waiters = [];
    let done = false;
    let error = null;
    let hasError = false;
    const isEventTarget =
      typeof emitter.on !== 'function' && typeof emitter.addEventListener === 'function';

    const handler = (...args) => {
      if (done) return;
      if (waiters.length > 0) {
        const w = P.arrayShift(waiters);
        w.resolve({ value: args, done: false });
      } else {
        arrayPush(queue, args);
      }
    };
    const errorHandler = (err) => {
      if (done) return;
      hasError = true;
      error = err;
      done = true;
      cleanup();
      while (waiters.length > 0) {
        const w = P.arrayShift(waiters);
        hasError = false;
        w.reject(err);
      }
    };
    const abortHandler = () => {
      errorHandler(
        signal.reason !== undefined
          ? signal.reason
          : createNodeError('ABORT_ERR', 'The operation was aborted'),
      );
    };
    function cleanup() {
      if (typeof emitter.removeListener === 'function') {
        emitter.removeListener(event, handler);
        if (event !== 'error') emitter.removeListener('error', errorHandler);
      } else if (isEventTarget && typeof emitter.removeEventListener === 'function') {
        emitter.removeEventListener(event, handler);
      }
      if (signal) signal.removeEventListener('abort', abortHandler);
    }

    if (signal && signal.aborted) {
      errorHandler(
        signal.reason !== undefined
          ? signal.reason
          : createNodeError('ABORT_ERR', 'The operation was aborted'),
      );
    } else {
      if (typeof emitter.on === 'function') {
        emitter.on(event, handler);
        if (event !== 'error') emitter.on('error', errorHandler);
      } else if (isEventTarget) {
        emitter.addEventListener(event, handler);
      }
      if (signal) signal.addEventListener('abort', abortHandler, { once: true });
    }

    return {
      next() {
        if (queue.length > 0) {
          return P.promiseResolve({ value: P.arrayShift(queue), done: false });
        }
        if (hasError) {
          hasError = false;
          const e = error;
          error = null;
          return P.promiseReject(e);
        }
        if (done) return P.promiseResolve({ value: undefined, done: true });
        return new PromiseCtor((resolve, reject) => arrayPush(waiters, { resolve, reject }));
      },
      return() {
        done = true;
        hasError = false;
        error = null;
        queue.length = 0;
        cleanup();
        while (waiters.length > 0) {
          P.arrayShift(waiters).resolve({ value: undefined, done: true });
        }
        return P.promiseResolve({ value: undefined, done: true });
      },
      throw(err) {
        done = true;
        hasError = false;
        error = null;
        queue.length = 0;
        cleanup();
        while (waiters.length > 0) {
          P.arrayShift(waiters).resolve({ value: undefined, done: true });
        }
        return P.promiseReject(err);
      },
      [P.symAsyncIterator]() {
        return this;
      },
    };
  };

  return {
    default: EventEmitter,
    EventEmitter,
    once: EventEmitter.once,
    on: EventEmitter.on,
    errorMonitor,
    captureRejectionSymbol,
    listenerCount: EventEmitter.listenerCount,
    getEventListeners: EventEmitter.getEventListeners,
    setMaxListeners: EventEmitter.setMaxListeners,
    get defaultMaxListeners() {
      return EventEmitter.defaultMaxListeners;
    },
    set defaultMaxListeners(v) {
      EventEmitter.defaultMaxListeners = v;
    },
  };
}
