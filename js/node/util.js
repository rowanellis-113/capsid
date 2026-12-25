// workerlet node:util and node:util/types implementation (PROTO-ISO-01).
// Concise ~180-line circular-safe inspect + native JS_GetClassID util/types.

export function createUtilModules(P, native, bufferModule, processObj) {
  const {
    Object: ObjectCtor,
    Error: ErrorCtor,
    TypeError: TypeErrorCtor,
    Promise: PromiseCtor,
    Set: SetCtor,
    Map: MapCtor,
    RegExp: RegExpCtor,
    Date: DateCtor,
    objectCreate,
    objectDefineProperty,
    objectKeys,
    objectGetOwnPropertySymbols,
    objectGetPrototypeOf,
    objectSetPrototypeOf,
    objectIs,
    objectHasOwn,
    objectToString,
    arrayIsArray,
    arrayPush,
    arrayJoin,
    stringCharCodeAt,
    stringSlice,
    stringReplace,
    stringToUpperCase,
    jsonStringify,
    setAdd,
    setHas,
    setDelete,
    mapSizeGet,
    mapEntries,
    setSizeGet,
    setValues,
    reflectApply,
    createNodeError,
    symCustomInspect,
    symPromisifyCustom,
  } = P;

  const { Buffer } = bufferModule;

  // ---- util/types backed by native C JS_GetClassID ----
  const types = {
    isAnyArrayBuffer: (v) => native.utilTypeCheck(v, 0),
    isArrayBuffer: (v) => native.utilTypeCheck(v, 1),
    isSharedArrayBuffer: (v) => native.utilTypeCheck(v, 2),
    isArrayBufferView: (v) => P.arrayBufferIsView(v),
    isTypedArray: (v) => native.utilTypeCheck(v, 3),
    isDataView: (v) => native.utilTypeCheck(v, 4),
    isUint8Array: (v) => native.utilTypeCheck(v, 5),
    isUint8ClampedArray: (v) => native.utilTypeCheck(v, 6),
    isInt8Array: (v) => native.utilTypeCheck(v, 7),
    isUint16Array: (v) => native.utilTypeCheck(v, 8),
    isInt16Array: (v) => native.utilTypeCheck(v, 9),
    isUint32Array: (v) => native.utilTypeCheck(v, 10),
    isInt32Array: (v) => native.utilTypeCheck(v, 11),
    isFloat32Array: (v) => native.utilTypeCheck(v, 12),
    isFloat64Array: (v) => native.utilTypeCheck(v, 13),
    isBigInt64Array: (v) => native.utilTypeCheck(v, 14),
    isBigUint64Array: (v) => native.utilTypeCheck(v, 15),
    isDate: (v) => native.utilTypeCheck(v, 16),
    isRegExp: (v) => native.utilTypeCheck(v, 17),
    isPromise: (v) => native.utilTypeCheck(v, 18),
    isMap: (v) => native.utilTypeCheck(v, 19),
    isSet: (v) => native.utilTypeCheck(v, 20),
    isWeakMap: (v) => native.utilTypeCheck(v, 21),
    isWeakSet: (v) => native.utilTypeCheck(v, 22),
    isProxy: (v) => native.utilTypeCheck(v, 23),
    isNativeError: (v) => native.utilTypeCheck(v, 24),
    isBoxedPrimitive: (v) => native.utilTypeCheck(v, 25),
    isNumberObject: (v) => native.utilTypeCheck(v, 26),
    isStringObject: (v) => native.utilTypeCheck(v, 27),
    isBooleanObject: (v) => native.utilTypeCheck(v, 28),
    isSymbolObject: (v) => native.utilTypeCheck(v, 29),
    isBigIntObject: (v) => native.utilTypeCheck(v, 30),
    isAsyncFunction: (v) =>
      typeof v === 'function' && objectToString(v) === '[object AsyncFunction]',
    isGeneratorFunction: (v) =>
      typeof v === 'function' && objectToString(v) === '[object GeneratorFunction]',
    isGeneratorObject: (v) =>
      v != null && typeof v === 'object' && objectToString(v) === '[object Generator]',
    isMapIterator: (v) =>
      v != null && typeof v === 'object' && objectToString(v) === '[object Map Iterator]',
    isSetIterator: (v) =>
      v != null && typeof v === 'object' && objectToString(v) === '[object Set Iterator]',
    isArgumentsObject: (v) =>
      v != null && typeof v === 'object' && objectToString(v) === '[object Arguments]',
    isExternal: () => false,
    isModuleNamespaceObject: (v) =>
      v != null && typeof v === 'object' && objectToString(v) === '[object Module]',
  };

  // ---- Compact circular-safe util.inspect (no ANSI bloat) ----
  function inspectValue(val, depth, maxDepth, seen) {
    if (val === null) return 'null';
    if (val === undefined) return 'undefined';
    const t = typeof val;
    if (t === 'boolean') return val ? 'true' : 'false';
    if (t === 'number') return objectIs(val, -0) ? '-0' : P.String(val);
    if (t === 'bigint') return `${val}n`;
    if (t === 'symbol') return P.String(val);
    if (t === 'string') return jsonStringify(val);
    if (t === 'function') {
      const name = val.name ? `: ${val.name}` : '';
      return `[Function${name}]`;
    }
    if (setHas(seen, val)) return '[Circular]';
    if (typeof val[symCustomInspect] === 'function') {
      try {
        return P.String(reflectApply(val[symCustomInspect], val, [maxDepth - depth, {}, inspect]));
      } catch {
        // fallback to default formatting
      }
    }
    if (types.isDate(val)) {
      const t = P.dateGetTime(val);
      return P.numberIsNaN(t) ? 'Invalid Date' : P.dateToISOString(val);
    }
    if (types.isRegExp(val)) return P.regexpToString(val);
    if (val instanceof ErrorCtor || types.isNativeError(val)) {
      return val.stack || `${val.name || 'Error'}: ${val.message || ''}`;
    }
    if (Buffer.isBuffer(val)) {
      const limit = val.length > 50 ? 50 : val.length;
      const parts = [];
      for (let i = 0; i < limit; i++) {
        const b = val[i];
        arrayPush(parts, (b < 16 ? '0' : '') + P.numberToString(b, 16));
      }
      const suffix = val.length > 50 ? ` ... ${val.length - 50} more bytes` : '';
      return `<Buffer ${arrayJoin(parts, ' ')}${suffix}>`;
    }
    if (depth > maxDepth) {
      return arrayIsArray(val) ? '[Array]' : '[Object]';
    }
    setAdd(seen, val);
    try {
      if (arrayIsArray(val)) {
        if (val.length === 0) return '[]';
        const items = [];
        const limit = val.length > 100 ? 100 : val.length;
        for (let i = 0; i < limit; i++) {
          arrayPush(items, inspectValue(val[i], depth + 1, maxDepth, seen));
        }
        if (val.length > limit) arrayPush(items, `... ${val.length - limit} more items`);
        return `[ ${arrayJoin(items, ', ')} ]`;
      }
      if (types.isMap(val)) {
        const sz = mapSizeGet(val);
        if (sz === 0) return 'Map(0) {}';
        const items = [];
        P.mapForEach(val, (v, k) => {
          if (items.length < 100) {
            arrayPush(
              items,
              `${inspectValue(k, depth + 1, maxDepth, seen)} => ${inspectValue(v, depth + 1, maxDepth, seen)}`,
            );
          }
        });
        return `Map(${sz}) { ${arrayJoin(items, ', ')} }`;
      }
      if (types.isSet(val)) {
        const sz = setSizeGet(val);
        if (sz === 0) return 'Set(0) {}';
        const items = [];
        P.setForEach(val, (v) => {
          if (items.length < 100) {
            arrayPush(items, inspectValue(v, depth + 1, maxDepth, seen));
          }
        });
        return `Set(${sz}) { ${arrayJoin(items, ', ')} }`;
      }
      const keys = objectKeys(val);
      const syms = objectGetOwnPropertySymbols(val);
      if (keys.length === 0 && syms.length === 0) return '{}';
      const parts = [];
      for (let i = 0; i < keys.length && i < 100; i++) {
        const k = keys[i];
        arrayPush(parts, `${k}: ${inspectValue(val[k], depth + 1, maxDepth, seen)}`);
      }
      for (let i = 0; i < syms.length && parts.length < 100; i++) {
        const s = syms[i];
        arrayPush(parts, `[${P.String(s)}]: ${inspectValue(val[s], depth + 1, maxDepth, seen)}`);
      }
      return `{ ${arrayJoin(parts, ', ')} }`;
    } finally {
      setDelete(seen, val);
    }
  }

  function inspect(value, options) {
    const maxDepth = options && typeof options.depth === 'number' ? options.depth : 2;
    return inspectValue(value, 0, maxDepth, new SetCtor());
  }
  inspect.custom = symCustomInspect;
  inspect.defaultOptions = { depth: 2, colors: false };

  function formatWithOptions(inspectOptions, first, ...rest) {
    if (typeof first !== 'string') {
      const parts = [inspect(first, inspectOptions)];
      for (let i = 0; i < rest.length; i++) arrayPush(parts, inspect(rest[i], inspectOptions));
      return arrayJoin(parts, ' ');
    }
    let out = '';
    let argIdx = 0;
    for (let i = 0; i < first.length; i++) {
      if (stringCharCodeAt(first, i) === 37 && i + 1 < first.length) {
        const next = stringCharCodeAt(first, i + 1);
        if (next === 37) {
          out += '%';
          i++;
          continue;
        }
        if (argIdx < rest.length) {
          const v = rest[argIdx];
          if (next === 115) {
            out += typeof v === 'string' ? v : P.String(v);
            argIdx++;
            i++;
            continue;
          }
          if (next === 100 || next === 105) {
            out += typeof v === 'bigint' ? `${v}n` : P.String(P.Number(v));
            argIdx++;
            i++;
            continue;
          }
          if (next === 102) {
            out += P.String(P.Number(v));
            argIdx++;
            i++;
            continue;
          }
          if (next === 106) {
            try {
              out += jsonStringify(v);
            } catch {
              out += '[Circular]';
            }
            argIdx++;
            i++;
            continue;
          }
          if (next === 111 || next === 79) {
            out += inspect(v, inspectOptions);
            argIdx++;
            i++;
            continue;
          }
        }
      }
      out += first[i];
    }
    while (argIdx < rest.length) {
      const v = rest[argIdx++];
      out += ' ' + (typeof v === 'string' ? v : inspect(v, inspectOptions));
    }
    return out;
  }

  function format(...args) {
    return args.length === 0 ? '' : formatWithOptions({}, ...args);
  }

  function inherits(ctor, superCtor) {
    if (typeof ctor !== 'function') {
      throw createNodeError(
        'ERR_INVALID_ARG_TYPE',
        'The "ctor" argument must be of type function.',
        TypeErrorCtor,
      );
    }
    if (typeof superCtor !== 'function' || superCtor.prototype === undefined) {
      throw createNodeError(
        'ERR_INVALID_ARG_TYPE',
        'The "superCtor" argument must be of type function.',
        TypeErrorCtor,
      );
    }
    objectDefineProperty(ctor, 'super_', {
      value: superCtor,
      writable: true,
      configurable: true,
    });
    objectSetPrototypeOf(ctor.prototype, superCtor.prototype);
  }

  function promisify(original) {
    if (typeof original !== 'function') {
      throw createNodeError(
        'ERR_INVALID_ARG_TYPE',
        'The "original" argument must be of type function.',
        TypeErrorCtor,
      );
    }
    if (original[symPromisifyCustom]) {
      const fn = original[symPromisifyCustom];
      if (typeof fn !== 'function') {
        throw createNodeError(
          'ERR_INVALID_ARG_TYPE',
          'The [util.promisify.custom] property must be of type function.',
          TypeErrorCtor,
        );
      }
      return fn;
    }
    function fn(...args) {
      return new PromiseCtor((resolve, reject) => {
        arrayPush(args, (err, value) => {
          if (err) return reject(err);
          resolve(value);
        });
        try {
          reflectApply(original, this, args);
        } catch (err) {
          reject(err);
        }
      });
    }
    objectSetPrototypeOf(fn, objectGetPrototypeOf(original));
    return fn;
  }
  promisify.custom = symPromisifyCustom;

  function callbackify(original) {
    if (typeof original !== 'function') {
      throw createNodeError(
        'ERR_INVALID_ARG_TYPE',
        'The "original" argument must be of type function.',
        TypeErrorCtor,
      );
    }
    return function callbackified(...args) {
      const cb = P.arrayPop(args);
      if (typeof cb !== 'function') {
        throw createNodeError(
          'ERR_INVALID_ARG_TYPE',
          'The last argument must be of type function.',
          TypeErrorCtor,
        );
      }
      P.promiseThen(
        P.promiseResolve(reflectApply(original, this, args)),
        (val) => cb(null, val),
        (err) => cb(err || new ErrorCtor('Promise was rejected with a falsy value')),
      );
    };
  }

  function deprecate(fn, msg, code) {
    let warned = false;
    return function deprecated(...args) {
      if (!warned) {
        warned = true;
        if (processObj && typeof processObj.emitWarning === 'function') {
          processObj.emitWarning(msg, 'DeprecationWarning', code);
        }
      }
      return reflectApply(fn, this, args);
    };
  }

  function debuglog(section) {
    const key = stringToUpperCase(P.String(section));
    const fn = function debug(...args) {
      const envVal = processObj && processObj.env ? processObj.env.NODE_DEBUG : '';
      if (envVal && P.stringIncludes(stringToUpperCase(envVal), key)) {
        if (P.console && typeof P.console.error === 'function') {
          P.console.error(`${key}: ${format(...args)}`);
        }
      }
    };
    fn.enabled = false;
    return fn;
  }

  function viewBytes(v) {
    if (types.isDataView(v)) {
      return new P.Uint8Array(
        P.dataViewBufferGet(v),
        P.dataViewByteOffsetGet(v),
        P.dataViewByteLengthGet(v),
      );
    }
    return new P.Uint8Array(
      P.typedArrayBufferGet(v),
      P.typedArrayByteOffsetGet(v),
      P.typedArrayByteLengthGet(v),
    );
  }

  function unboxPrimitive(v) {
    if (types.isNumberObject(v)) return P.numberValueOf(v);
    if (types.isStringObject(v)) return P.stringValueOf(v);
    if (types.isBooleanObject(v)) return P.booleanValueOf(v);
    if (types.isSymbolObject(v)) return P.symbolValueOf(v);
    if (types.isBigIntObject(v)) return P.bigIntValueOf(v);
    return undefined;
  }

  function deepEqualImpl(a, b, strict, seen) {
    if (strict ? objectIs(a, b) : a == b) return true;
    if (a === null || b === null || typeof a !== 'object' || typeof b !== 'object') return false;
    if (strict && objectGetPrototypeOf(a) !== objectGetPrototypeOf(b)) return false;

    const aDate = types.isDate(a);
    const bDate = types.isDate(b);
    if (aDate || bDate) {
      if (!aDate || !bDate) return false;
      return objectIs(P.dateGetTime(a), P.dateGetTime(b));
    }

    const aRe = types.isRegExp(a);
    const bRe = types.isRegExp(b);
    if (aRe || bRe) {
      if (!aRe || !bRe) return false;
      return a.source === b.source && a.flags === b.flags;
    }

    const aBoxed = types.isBoxedPrimitive(a);
    const bBoxed = types.isBoxedPrimitive(b);
    if (aBoxed || bBoxed) {
      if (!aBoxed || !bBoxed) return false;
      const ua = unboxPrimitive(a);
      const ub = unboxPrimitive(b);
      if (strict ? !objectIs(ua, ub) : ua != ub) return false;
    }

    const aAb = types.isAnyArrayBuffer(a);
    const bAb = types.isAnyArrayBuffer(b);
    if (aAb || bAb) {
      if (
        !aAb ||
        !bAb ||
        types.isArrayBuffer(a) !== types.isArrayBuffer(b) ||
        types.isSharedArrayBuffer(a) !== types.isSharedArrayBuffer(b)
      ) {
        return false;
      }
      const ua = new P.Uint8Array(a);
      const ub = new P.Uint8Array(b);
      if (ua.length !== ub.length) return false;
      for (let i = 0; i < ua.length; i++) if (ua[i] !== ub[i]) return false;
      return true;
    }

    const aView = P.arrayBufferIsView(a);
    const bView = P.arrayBufferIsView(b);
    if (aView || bView) {
      if (!aView || !bView) return false;
      const ua = viewBytes(a);
      const ub = viewBytes(b);
      if (ua.length !== ub.length) return false;
      for (let i = 0; i < ua.length; i++) if (ua[i] !== ub[i]) return false;
      return true;
    }

    const aErr = types.isNativeError(a) || a instanceof ErrorCtor;
    const bErr = types.isNativeError(b) || b instanceof ErrorCtor;
    if (aErr || bErr) {
      if (!aErr || !bErr) return false;
      if (a.name !== b.name || a.message !== b.message) return false;
      if (objectHasOwn(a, 'cause') !== objectHasOwn(b, 'cause')) return false;
      if (objectHasOwn(a, 'cause') && !deepEqualImpl(a.cause, b.cause, strict, seen)) return false;
    }

    const prev = P.mapGet(seen, a);
    if (prev === b) return true;
    P.mapSet(seen, a, b);

    if (arrayIsArray(a) || arrayIsArray(b)) {
      if (!arrayIsArray(a) || !arrayIsArray(b) || a.length !== b.length) return false;
      for (let i = 0; i < a.length; i++) {
        if (!deepEqualImpl(a[i], b[i], strict, seen)) return false;
      }
      return true;
    }

    const aSet = types.isSet(a);
    const bSet = types.isSet(b);
    if (aSet || bSet) {
      if (!aSet || !bSet || setSizeGet(a) !== setSizeGet(b)) return false;
      let match = true;
      P.setForEach(a, (v) => {
        if (match && !setHas(b, v)) match = false;
      });
      return match;
    }

    const aMap = types.isMap(a);
    const bMap = types.isMap(b);
    if (aMap || bMap) {
      if (!aMap || !bMap || mapSizeGet(a) !== mapSizeGet(b)) return false;
      let match = true;
      P.mapForEach(a, (v, k) => {
        if (match && (!P.mapHas(b, k) || !deepEqualImpl(v, P.mapGet(b, k), strict, seen))) {
          match = false;
        }
      });
      return match;
    }

    const ka = objectKeys(a);
    const kb = objectKeys(b);
    if (ka.length !== kb.length) return false;
    for (let i = 0; i < ka.length; i++) {
      const k = ka[i];
      if (!objectHasOwn(b, k) || !deepEqualImpl(a[k], b[k], strict, seen)) return false;
    }
    return true;
  }

  function isDeepStrictEqual(a, b) {
    return deepEqualImpl(a, b, true, new MapCtor());
  }

  function stripVTControlCharacters(str) {
    if (typeof str !== 'string') {
      throw createNodeError(
        'ERR_INVALID_ARG_TYPE',
        'The "str" argument must be of type string.',
        TypeErrorCtor,
      );
    }
    return stringReplace(str, /\x1b\[[0-9;]*[a-zA-Z]/g, '');
  }

  const utilTypesModule = { ...types, default: types };
  const utilModule = {
    format,
    formatWithOptions,
    inspect,
    inherits,
    promisify,
    callbackify,
    deprecate,
    debuglog,
    debug: debuglog,
    isDeepStrictEqual,
    stripVTControlCharacters,
    types,
    TextEncoder: P.TextEncoder,
    TextDecoder: P.TextDecoder,
    // Legacy predicates still touched by older npm packages
    isArray: arrayIsArray,
    isBuffer: Buffer.isBuffer,
    isDate: types.isDate,
    isRegExp: types.isRegExp,
    isError: (v) => v instanceof ErrorCtor || types.isNativeError(v),
    isObject: (v) => v !== null && typeof v === 'object',
    isString: (v) => typeof v === 'string',
    isNumber: (v) => typeof v === 'number',
    isBoolean: (v) => typeof v === 'boolean',
    isFunction: (v) => typeof v === 'function',
    isNull: (v) => v === null,
    isUndefined: (v) => v === undefined,
    isNullOrUndefined: (v) => v == null,
    _deepEqual: (a, b, strict) => deepEqualImpl(a, b, strict, new MapCtor()),
  };
  utilModule.default = utilModule;

  return { utilModule, utilTypesModule };
}
