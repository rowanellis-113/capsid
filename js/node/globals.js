// workerlet nodejs_compat startup globals slice (compiled into separate .rodata
// bytecode and evaluated ONLY when WORKERLET_PROTOCOL_CAP_NODEJS_COMPAT is active).
//
// Installs:
//   - global (alias for globalThis)
//   - Buffer (BUF-ISO-01 zero-filled, no shared slab)
//   - process (ENV-ISO-01 request-local COW env, NEXTTICK-01 budgeted nextTick,
//     Node 22.3+ getBuiltinModule returning undefined for unsupported modules)
//   - setImmediate / clearImmediate
//
// Returns { primordials, bufferModule, processModule } to C++ WorkerRuntime so
// every lazy node:* slice shares the startup-frozen primordials table without
// exposing it on globalThis (PROTO-ISO-01).

import { captureNodePrimordials } from './primordials.js';
import { createBufferModule } from './buffer.js';

export function initNodeCompatGlobals(native) {
  const P = captureNodePrimordials();
  const bufferModule = createBufferModule(P);
  const { Buffer } = bufferModule;

  const {
    Object: ObjectCtor,
    Proxy: ProxyCtor,
    BigInt: BigIntCtor,
    Error: ErrorCtor,
    TypeError: TypeErrorCtor,
    objectDefineProperty,
    objectFreeze,
    arraySlice,
    mathFloor,
    performance,
    console: globalConsole,
    setTimeout: intrinsicSetTimeout,
    clearTimeout: intrinsicClearTimeout,
    createNodeError,
    reflectApply,
  } = P;

  // ---- ENV-ISO-01: Request-local COW process.env Proxy backed by C++ ----
  const envTarget = { __proto__: null };
  const processEnv = new ProxyCtor(envTarget, {
    get(_target, prop) {
      if (typeof prop !== 'string') return undefined;
      return native.envGet(prop);
    },
    set(_target, prop, value) {
      if (typeof prop !== 'string') return true;
      native.envSet(prop, P.String(value));
      return true;
    },
    has(_target, prop) {
      if (typeof prop !== 'string') return false;
      return native.envHas(prop);
    },
    deleteProperty(_target, prop) {
      if (typeof prop !== 'string') return true;
      return native.envDelete(prop);
    },
    ownKeys() {
      return native.envKeys();
    },
    getOwnPropertyDescriptor(_target, prop) {
      if (typeof prop !== 'string') return undefined;
      const val = native.envGet(prop);
      if (val === undefined) return undefined;
      return {
        value: val,
        writable: true,
        enumerable: true,
        configurable: true,
      };
    },
    defineProperty(_target, prop, descriptor) {
      if (typeof prop !== 'string') return false;
      if (descriptor && P.objectHasOwn(descriptor, 'value')) {
        native.envSet(prop, P.String(descriptor.value));
        return true;
      }
      return false;
    },
  });

  // ---- NEXTTICK-01: Budgeted process.nextTick via QuickJS JS_EnqueueJob ----
  function nextTick(callback, ...args) {
    if (typeof callback !== 'function') {
      throw createNodeError(
        'ERR_INVALID_ARG_TYPE',
        'The "callback" argument must be of type function.',
        TypeErrorCtor,
      );
    }
    if (args.length === 0) {
      native.enqueueNextTick(callback);
    } else {
      native.enqueueNextTick(() => reflectApply(callback, undefined, args));
    }
  }

  // ---- setImmediate / clearImmediate ----
  function setImmediate(callback, ...args) {
    if (typeof callback !== 'function') {
      throw createNodeError(
        'ERR_INVALID_ARG_TYPE',
        'The "callback" argument must be of type function.',
        TypeErrorCtor,
      );
    }
    const id = intrinsicSetTimeout(() => reflectApply(callback, undefined, args), 0);
    return {
      _id: id,
      _destroyed: false,
      hasRef() {
        return !this._destroyed;
      },
      ref() {
        return this;
      },
      unref() {
        return this;
      },
    };
  }

  function clearImmediate(immediate) {
    if (immediate == null) return;
    if (typeof immediate === 'object' && typeof immediate._id === 'number') {
      immediate._destroyed = true;
      intrinsicClearTimeout(immediate._id);
    } else if (typeof immediate === 'number') {
      intrinsicClearTimeout(immediate);
    }
  }

  // Attach [util.promisify.custom] onto setTimeout & setImmediate so
  // util.promisify(setTimeout) / util.promisify(setImmediate) match Node.js.
  function promisifiedSetTimeout(delay, value, options) {
    const signal = P.getOpt(options, 'signal');
    return new P.Promise((resolve, reject) => {
      if (signal && signal.aborted) {
        return reject(
          signal.reason !== undefined
            ? signal.reason
            : createNodeError('ABORT_ERR', 'The operation was aborted'),
        );
      }
      const onAbort = () => {
        intrinsicClearTimeout(id);
        reject(
          signal.reason !== undefined
            ? signal.reason
            : createNodeError('ABORT_ERR', 'The operation was aborted'),
        );
      };
      const id = intrinsicSetTimeout(() => {
        if (signal) signal.removeEventListener('abort', onAbort);
        resolve(value);
      }, delay);
      if (signal) signal.addEventListener('abort', onAbort, { once: true });
    });
  }
  function promisifiedSetImmediate(value, options) {
    const signal = P.getOpt(options, 'signal');
    return new P.Promise((resolve, reject) => {
      if (signal && signal.aborted) {
        return reject(
          signal.reason !== undefined
            ? signal.reason
            : createNodeError('ABORT_ERR', 'The operation was aborted'),
        );
      }
      const onAbort = () => {
        clearImmediate(imm);
        reject(
          signal.reason !== undefined
            ? signal.reason
            : createNodeError('ABORT_ERR', 'The operation was aborted'),
        );
      };
      const imm = setImmediate(() => {
        if (signal) signal.removeEventListener('abort', onAbort);
        resolve(value);
      });
      if (signal) signal.addEventListener('abort', onAbort, { once: true });
    });
  }
  objectDefineProperty(intrinsicSetTimeout, P.symPromisifyCustom, {
    value: promisifiedSetTimeout,
    writable: true,
    enumerable: false,
    configurable: true,
  });
  objectDefineProperty(setImmediate, P.symPromisifyCustom, {
    value: promisifiedSetImmediate,
    writable: true,
    enumerable: false,
    configurable: true,
  });

  // ---- process.hrtime & process.hrtime.bigint ----
  function hrtimeBigInt() {
    const ms = performance.now();
    return BigIntCtor(mathFloor(ms * 1e6));
  }

  function hrtime(prev) {
    const nowNs = hrtimeBigInt();
    let diff = nowNs;
    if (prev !== undefined) {
      if (!P.arrayIsArray(prev) || prev.length !== 2) {
        throw createNodeError(
          'ERR_INVALID_ARG_TYPE',
          'The "time" argument must be an instance of Array of length 2.',
          TypeErrorCtor,
        );
      }
      const prevNs = BigIntCtor(prev[0]) * 1000000000n + BigIntCtor(prev[1]);
      diff = nowNs - prevNs;
    }
    const secs = P.Number(diff / 1000000000n);
    const nanos = P.Number(diff % 1000000000n);
    return [secs, nanos];
  }
  hrtime.bigint = hrtimeBigInt;

  // ---- Minimal stdio stream shims (no ambient OS access) ----
  const stdoutShim = {
    isTTY: false,
    write(chunk) {
      if (globalConsole && typeof globalConsole.log === 'function') {
        const text =
          typeof chunk === 'string'
            ? chunk
            : Buffer.isBuffer(chunk)
              ? chunk.toString('utf8')
              : P.String(chunk);
        globalConsole.log(text);
      }
      return true;
    },
  };
  const stderrShim = {
    isTTY: false,
    write(chunk) {
      if (globalConsole && typeof globalConsole.error === 'function') {
        const text =
          typeof chunk === 'string'
            ? chunk
            : Buffer.isBuffer(chunk)
              ? chunk.toString('utf8')
              : P.String(chunk);
        globalConsole.error(text);
      }
      return true;
    },
  };

  function selectPublicBuiltinExport(id, mod) {
    if (mod === undefined) return undefined;
    const bare = P.stringStartsWith(id, 'node:') ? P.stringSlice(id, 5) : id;
    if (
      bare === 'assert' ||
      bare === 'assert/strict' ||
      bare === 'events' ||
      bare === 'module' ||
      bare === 'process' ||
      bare === 'stream'
    ) {
      return mod.default;
    }
    return mod;
  }

  // ---- process object ----
  const versions = objectFreeze({
    node: '22.14.0',
    workerlet: native.workerletVersion || '0.7.1',
  });

  const processListeners = { __proto__: null };

  const processObj = {
    env: processEnv,
    argv: [],
    argv0: 'workerlet',
    execArgv: [],
    execPath: '/workerlet',
    pid: 1,
    ppid: 0,
    title: 'workerlet',
    platform: 'linux',
    arch: native.arch || 'x64',
    version: 'v22.14.0',
    versions,
    release: objectFreeze({ name: 'node' }),
    features: objectFreeze({}),
    stdout: stdoutShim,
    stderr: stderrShim,
    nextTick,
    hrtime,
    cwd() {
      // PATH-ISO-01: deterministic virtual root across all OS platforms.
      return '/';
    },
    chdir() {
      throw createNodeError(
        'ERR_UNSUPPORTED_OPERATION',
        'process.chdir() is not supported in workerlet',
      );
    },
    exit() {
      throw createNodeError(
        'ERR_UNSUPPORTED_OPERATION',
        'process.exit() is not supported in workerlet',
      );
    },
    abort() {
      throw createNodeError(
        'ERR_UNSUPPORTED_OPERATION',
        'process.abort() is not supported in workerlet',
      );
    },
    uptime() {
      return performance.now() / 1000;
    },
    emitWarning(warning, type, code) {
      const msg =
        warning instanceof ErrorCtor
          ? warning.message
          : typeof warning === 'string'
            ? warning
            : P.String(warning);
      const label = typeof type === 'string' ? type : 'Warning';
      const prefix = typeof code === 'string' ? `[${code}] ` : '';
      if (globalConsole && typeof globalConsole.warn === 'function') {
        globalConsole.warn(`${prefix}${label}: ${msg}`);
      }
    },
    // Node 22.3+ contract: MUST return undefined (NEVER throw) for unsupported
    // or unknown built-in names so third-party feature detection stays clean.
    // Returns the public CommonJS/builtin export shape matching Node.js.
    getBuiltinModule(id) {
      if (typeof id !== 'string') return undefined;
      return selectPublicBuiltinExport(id, native.getBuiltinModule(id));
    },
    on(event, fn) {
      if (typeof fn !== 'function') return this;
      const list = processListeners[event] || (processListeners[event] = []);
      P.arrayPush(list, fn);
      return this;
    },
    addListener(event, fn) {
      return this.on(event, fn);
    },
    once(event, fn) {
      if (typeof fn !== 'function') return this;
      const wrapped = (...args) => {
        this.off(event, wrapped);
        return reflectApply(fn, this, args);
      };
      wrapped.listener = fn;
      return this.on(event, wrapped);
    },
    off(event, fn) {
      const list = processListeners[event];
      if (!list) return this;
      for (let i = list.length - 1; i >= 0; i--) {
        if (list[i] === fn || list[i].listener === fn) {
          P.arraySplice(list, i, 1);
          if (list.length === 0) delete processListeners[event];
          break;
        }
      }
      return this;
    },
    removeListener(event, fn) {
      return this.off(event, fn);
    },
    removeAllListeners(event) {
      if (event === undefined) {
        const keys = P.objectKeys(processListeners);
        for (let i = 0; i < keys.length; i++) delete processListeners[keys[i]];
      } else {
        delete processListeners[event];
      }
      return this;
    },
    listeners(event) {
      return processListeners[event] ? arraySlice(processListeners[event]) : [];
    },
    listenerCount(event) {
      return processListeners[event] ? processListeners[event].length : 0;
    },
    emit(event, ...args) {
      const list = processListeners[event];
      if (!list || list.length === 0) return false;
      const snap = arraySlice(list);
      for (let i = 0; i < snap.length; i++) {
        reflectApply(snap[i], this, args);
      }
      return true;
    },
  };

  const processModule = {
    default: processObj,
    env: processEnv,
    argv: processObj.argv,
    argv0: processObj.argv0,
    execArgv: processObj.execArgv,
    execPath: processObj.execPath,
    pid: processObj.pid,
    ppid: processObj.ppid,
    title: processObj.title,
    platform: processObj.platform,
    arch: processObj.arch,
    version: processObj.version,
    versions: processObj.versions,
    release: processObj.release,
    features: processObj.features,
    stdout: processObj.stdout,
    stderr: processObj.stderr,
    nextTick,
    hrtime,
    cwd: processObj.cwd,
    chdir: processObj.chdir,
    exit: processObj.exit,
    abort: processObj.abort,
    uptime: processObj.uptime,
    emitWarning: processObj.emitWarning,
    getBuiltinModule: processObj.getBuiltinModule,
    on: processObj.on.bind(processObj),
    addListener: processObj.addListener.bind(processObj),
    once: processObj.once.bind(processObj),
    off: processObj.off.bind(processObj),
    removeListener: processObj.removeListener.bind(processObj),
    removeAllListeners: processObj.removeAllListeners.bind(processObj),
    listeners: processObj.listeners.bind(processObj),
    listenerCount: processObj.listenerCount.bind(processObj),
    emit: processObj.emit.bind(processObj),
  };

  // Install globals cleanly (configurable/writable like Node.js).
  const globalDesc = (value) => ({
    value,
    writable: true,
    enumerable: false,
    configurable: true,
  });
  objectDefineProperty(globalThis, 'global', globalDesc(globalThis));
  objectDefineProperty(globalThis, 'Buffer', globalDesc(Buffer));
  objectDefineProperty(globalThis, 'process', {
    value: processObj,
    writable: true,
    enumerable: true,
    configurable: true,
  });
  objectDefineProperty(globalThis, 'setImmediate', globalDesc(setImmediate));
  objectDefineProperty(globalThis, 'clearImmediate', globalDesc(clearImmediate));

  return {
    primordials: P,
    bufferModule,
    processModule,
    selectPublicBuiltinExport,
    setImmediate,
    clearImmediate,
  };
}
