// Startup-captured, prototype-pollution-immune primordial table for workerlet
// nodejs_compat (PROTO-ISO-01). Instantiated once before any user code runs.

export function captureNodePrimordials() {
  const ObjectCtor = Object;
  const FunctionCtor = Function;
  const ArrayCtor = Array;
  const StringCtor = String;
  const NumberCtor = Number;
  const BooleanCtor = Boolean;
  const SymbolCtor = Symbol;
  const BigIntCtor = BigInt;
  const MathObj = Math;
  const JSONObj = JSON;
  const RegExpCtor = RegExp;
  const DateCtor = Date;
  const ErrorCtor = Error;
  const TypeErrorCtor = TypeError;
  const RangeErrorCtor = RangeError;
  const SyntaxErrorCtor = SyntaxError;
  const ReferenceErrorCtor = ReferenceError;
  const MapCtor = Map;
  const SetCtor = Set;
  const WeakMapCtor = WeakMap;
  const WeakSetCtor = WeakSet;
  const PromiseCtor = Promise;
  const ProxyCtor = Proxy;
  const ReflectObj = Reflect;
  const ArrayBufferCtor = ArrayBuffer;
  const DataViewCtor = DataView;
  const Uint8ArrayCtor = Uint8Array;
  const Int8ArrayCtor = Int8Array;
  const Uint16ArrayCtor = Uint16Array;
  const Int16ArrayCtor = Int16Array;
  const Uint32ArrayCtor = Uint32Array;
  const Int32ArrayCtor = Int32Array;
  const Float32ArrayCtor = Float32Array;
  const Float64ArrayCtor = Float64Array;
  const BigInt64ArrayCtor = BigInt64Array;
  const BigUint64ArrayCtor = BigUint64Array;

  const fnCall = FunctionCtor.prototype.call;
  const fnApply = FunctionCtor.prototype.apply;
  const fnBind = FunctionCtor.prototype.bind;
  const uncurry = (fn) => fnBind.call(fnCall, fn);

  const TypedArrayProto = ObjectCtor.getPrototypeOf(Uint8ArrayCtor.prototype);
  const getOwnDesc = ObjectCtor.getOwnPropertyDescriptor;

  const P = {
    __proto__: null,
    // Constructors & namespaces
    Object: ObjectCtor,
    Function: FunctionCtor,
    Array: ArrayCtor,
    String: StringCtor,
    Number: NumberCtor,
    Boolean: BooleanCtor,
    Symbol: SymbolCtor,
    BigInt: BigIntCtor,
    Math: MathObj,
    JSON: JSONObj,
    RegExp: RegExpCtor,
    Date: DateCtor,
    Error: ErrorCtor,
    TypeError: TypeErrorCtor,
    RangeError: RangeErrorCtor,
    SyntaxError: SyntaxErrorCtor,
    ReferenceError: ReferenceErrorCtor,
    Map: MapCtor,
    Set: SetCtor,
    WeakMap: WeakMapCtor,
    WeakSet: WeakSetCtor,
    Promise: PromiseCtor,
    Proxy: ProxyCtor,
    Reflect: ReflectObj,
    ArrayBuffer: ArrayBufferCtor,
    DataView: DataViewCtor,
    Uint8Array: Uint8ArrayCtor,
    Int8Array: Int8ArrayCtor,
    Uint16Array: Uint16ArrayCtor,
    Int16Array: Int16ArrayCtor,
    Uint32Array: Uint32ArrayCtor,
    Int32Array: Int32ArrayCtor,
    Float32Array: Float32ArrayCtor,
    Float64Array: Float64ArrayCtor,
    BigInt64Array: BigInt64ArrayCtor,
    BigUint64Array: BigUint64ArrayCtor,
    TypedArrayProto,

    // Web platform globals captured before user code executes
    URL: globalThis.URL,
    URLSearchParams: globalThis.URLSearchParams,
    TextEncoder: globalThis.TextEncoder,
    TextDecoder: globalThis.TextDecoder,
    AbortController: globalThis.AbortController,
    AbortSignal: globalThis.AbortSignal,
    DOMException: globalThis.DOMException,
    Event: globalThis.Event,
    EventTarget: globalThis.EventTarget,
    Blob: globalThis.Blob,
    ReadableStream: globalThis.ReadableStream,
    WritableStream: globalThis.WritableStream,
    TransformStream: globalThis.TransformStream,
    ByteLengthQueuingStrategy: globalThis.ByteLengthQueuingStrategy,
    CountQueuingStrategy: globalThis.CountQueuingStrategy,
    TextEncoderStream: globalThis.TextEncoderStream,
    TextDecoderStream: globalThis.TextDecoderStream,
    CompressionStream: globalThis.CompressionStream,
    DecompressionStream: globalThis.DecompressionStream,
    atob: globalThis.atob,
    btoa: globalThis.btoa,
    encodeURIComponent: globalThis.encodeURIComponent,
    decodeURIComponent: globalThis.decodeURIComponent,
    encodeURI: globalThis.encodeURI,
    decodeURI: globalThis.decodeURI,
    crypto: globalThis.crypto,
    performance: globalThis.performance,
    console: globalThis.console,
    setTimeout: globalThis.setTimeout,
    clearTimeout: globalThis.clearTimeout,
    setInterval: globalThis.setInterval,
    clearInterval: globalThis.clearInterval,
    queueMicrotask: globalThis.queueMicrotask,

    // Function helpers
    fnCall,
    fnApply,
    fnBind,
    uncurry,

    // Object helpers
    objectCreate: ObjectCtor.create,
    objectAssign: ObjectCtor.assign,
    objectDefineProperty: ObjectCtor.defineProperty,
    objectDefineProperties: ObjectCtor.defineProperties,
    objectGetOwnPropertyDescriptor: getOwnDesc,
    objectGetOwnPropertyNames: ObjectCtor.getOwnPropertyNames,
    objectGetOwnPropertySymbols: ObjectCtor.getOwnPropertySymbols,
    objectGetPrototypeOf: ObjectCtor.getPrototypeOf,
    objectSetPrototypeOf: ObjectCtor.setPrototypeOf,
    objectKeys: ObjectCtor.keys,
    objectValues: ObjectCtor.values,
    objectEntries: ObjectCtor.entries,
    objectFreeze: ObjectCtor.freeze,
    objectIs: ObjectCtor.is,
    objectHasOwn: ObjectCtor.hasOwn || uncurry(ObjectCtor.prototype.hasOwnProperty),
    objectIsPrototypeOf: uncurry(ObjectCtor.prototype.isPrototypeOf),
    objectToString: uncurry(ObjectCtor.prototype.toString),

    // Reflect helpers
    reflectOwnKeys: ReflectObj.ownKeys,
    reflectGet: ReflectObj.get,
    reflectSet: ReflectObj.set,
    reflectApply: ReflectObj.apply,
    reflectConstruct: ReflectObj.construct,

    // Array helpers
    arrayIsArray: ArrayCtor.isArray,
    arrayFrom: ArrayCtor.from,
    arrayPush: uncurry(ArrayCtor.prototype.push),
    arrayPop: uncurry(ArrayCtor.prototype.pop),
    arrayShift: uncurry(ArrayCtor.prototype.shift),
    arrayUnshift: uncurry(ArrayCtor.prototype.unshift),
    arraySlice: uncurry(ArrayCtor.prototype.slice),
    arraySplice: uncurry(ArrayCtor.prototype.splice),
    arrayJoin: uncurry(ArrayCtor.prototype.join),
    arrayIndexOf: uncurry(ArrayCtor.prototype.indexOf),
    arrayIncludes: uncurry(ArrayCtor.prototype.includes),
    arrayMap: uncurry(ArrayCtor.prototype.map),
    arrayFilter: uncurry(ArrayCtor.prototype.filter),
    arraySort: uncurry(ArrayCtor.prototype.sort),
    arrayConcat: uncurry(ArrayCtor.prototype.concat),
    arrayReverse: uncurry(ArrayCtor.prototype.reverse),

    // String helpers
    stringFromCharCode: StringCtor.fromCharCode,
    stringFromCodePoint: StringCtor.fromCodePoint,
    stringCharCodeAt: uncurry(StringCtor.prototype.charCodeAt),
    stringCodePointAt: uncurry(StringCtor.prototype.codePointAt),
    stringSlice: uncurry(StringCtor.prototype.slice),
    stringSplit: uncurry(StringCtor.prototype.split),
    stringIndexOf: uncurry(StringCtor.prototype.indexOf),
    stringLastIndexOf: uncurry(StringCtor.prototype.lastIndexOf),
    stringStartsWith: uncurry(StringCtor.prototype.startsWith),
    stringEndsWith: uncurry(StringCtor.prototype.endsWith),
    stringIncludes: uncurry(StringCtor.prototype.includes),
    stringTrim: uncurry(StringCtor.prototype.trim),
    stringToLowerCase: uncurry(StringCtor.prototype.toLowerCase),
    stringToUpperCase: uncurry(StringCtor.prototype.toUpperCase),
    stringReplace: uncurry(StringCtor.prototype.replace),
    stringPadStart: uncurry(StringCtor.prototype.padStart),
    stringRepeat: uncurry(StringCtor.prototype.repeat),

    // Number / Math / JSON / RegExp helpers
    numberIsInteger: NumberCtor.isInteger,
    numberIsFinite: NumberCtor.isFinite,
    numberIsNaN: NumberCtor.isNaN,
    numberIsSafeInteger: NumberCtor.isSafeInteger,
    numberToString: uncurry(NumberCtor.prototype.toString),
    mathFloor: MathObj.floor,
    mathCeil: MathObj.ceil,
    mathMin: MathObj.min,
    mathMax: MathObj.max,
    mathAbs: MathObj.abs,
    mathTrunc: MathObj.trunc,
    jsonParse: JSONObj.parse,
    jsonStringify: JSONObj.stringify,
    regexpTest: uncurry(RegExpCtor.prototype.test),
    regexpExec: uncurry(RegExpCtor.prototype.exec),

    // Map / Set / WeakMap / Promise / Date / Boxed primitives helpers
    mapGet: uncurry(MapCtor.prototype.get),
    mapSet: uncurry(MapCtor.prototype.set),
    mapHas: uncurry(MapCtor.prototype.has),
    mapDelete: uncurry(MapCtor.prototype.delete),
    mapClear: uncurry(MapCtor.prototype.clear),
    mapKeys: uncurry(MapCtor.prototype.keys),
    mapValues: uncurry(MapCtor.prototype.values),
    mapEntries: uncurry(MapCtor.prototype.entries),
    mapForEach: uncurry(MapCtor.prototype.forEach),
    mapSizeGet: uncurry(getOwnDesc(MapCtor.prototype, 'size').get),
    setAdd: uncurry(SetCtor.prototype.add),
    setHas: uncurry(SetCtor.prototype.has),
    setDelete: uncurry(SetCtor.prototype.delete),
    setClear: uncurry(SetCtor.prototype.clear),
    setValues: uncurry(SetCtor.prototype.values),
    setForEach: uncurry(SetCtor.prototype.forEach),
    setSizeGet: uncurry(getOwnDesc(SetCtor.prototype, 'size').get),
    weakMapGet: uncurry(WeakMapCtor.prototype.get),
    weakMapSet: uncurry(WeakMapCtor.prototype.set),
    weakMapHas: uncurry(WeakMapCtor.prototype.has),
    weakMapDelete: uncurry(WeakMapCtor.prototype.delete),
    promiseResolve: fnBind.call(PromiseCtor.resolve, PromiseCtor),
    promiseReject: fnBind.call(PromiseCtor.reject, PromiseCtor),
    promiseAll: fnBind.call(PromiseCtor.all, PromiseCtor),
    promiseThen: uncurry(PromiseCtor.prototype.then),
    dateGetTime: uncurry(DateCtor.prototype.getTime),
    dateToISOString: uncurry(DateCtor.prototype.toISOString),
    regexpToString: uncurry(RegExpCtor.prototype.toString),
    numberValueOf: uncurry(NumberCtor.prototype.valueOf),
    stringValueOf: uncurry(StringCtor.prototype.valueOf),
    booleanValueOf: uncurry(BooleanCtor.prototype.valueOf),
    symbolValueOf: uncurry(SymbolCtor.prototype.valueOf),
    bigIntValueOf: uncurry(BigIntCtor.prototype.valueOf),

    // Binary / TypedArray helpers
    arrayBufferIsView: ArrayBufferCtor.isView,
    arrayBufferByteLengthGet: uncurry(getOwnDesc(ArrayBufferCtor.prototype, 'byteLength').get),
    arrayBufferSlice: uncurry(ArrayBufferCtor.prototype.slice),
    typedArrayBufferGet: uncurry(getOwnDesc(TypedArrayProto, 'buffer').get),
    typedArrayByteOffsetGet: uncurry(getOwnDesc(TypedArrayProto, 'byteOffset').get),
    typedArrayByteLengthGet: uncurry(getOwnDesc(TypedArrayProto, 'byteLength').get),
    typedArrayLengthGet: uncurry(getOwnDesc(TypedArrayProto, 'length').get),
    typedArraySet: uncurry(TypedArrayProto.set),
    typedArraySubarray: uncurry(TypedArrayProto.subarray),
    typedArraySlice: uncurry(TypedArrayProto.slice),
    typedArrayFill: uncurry(TypedArrayProto.fill),
    dataViewBufferGet: uncurry(getOwnDesc(DataViewCtor.prototype, 'buffer').get),
    dataViewByteOffsetGet: uncurry(getOwnDesc(DataViewCtor.prototype, 'byteOffset').get),
    dataViewByteLengthGet: uncurry(getOwnDesc(DataViewCtor.prototype, 'byteLength').get),

    // TextEncoder / TextDecoder singletons + methods
    textEncoder: new globalThis.TextEncoder(),
    textEncoderEncode: uncurry(globalThis.TextEncoder.prototype.encode),
    textDecoderUtf8: new globalThis.TextDecoder('utf-8'),
    textDecoderFatalUtf8: new globalThis.TextDecoder('utf-8', { fatal: true }),
    textDecoderDecode: uncurry(globalThis.TextDecoder.prototype.decode),

    // Well-known symbols
    symToStringTag: SymbolCtor.toStringTag,
    symIterator: SymbolCtor.iterator,
    symAsyncIterator: SymbolCtor.asyncIterator,
    symSpecies: SymbolCtor.species,
    symCustomInspect: SymbolCtor.for('nodejs.util.inspect.custom'),
    symPromisifyCustom: SymbolCtor.for('nodejs.util.promisify.custom'),
  };

  // Helper for Node-style coded errors without ambient prototype lookups.
  P.createNodeError = function createNodeError(code, message, BaseCtor = ErrorCtor) {
    const err = new BaseCtor(message);
    P.objectDefineProperty(err, 'code', {
      value: code,
      writable: true,
      enumerable: false,
      configurable: true,
    });
    return err;
  };

  // Safe own-property option lookup immune to Object.prototype pollution.
  P.getOpt = function getOpt(opts, key) {
    return opts !== null && opts !== undefined && P.objectHasOwn(opts, key) ? opts[key] : undefined;
  };

  // Species-free Uint8Array subarray helper (avoids .constructor / [Symbol.species],
  // with ECMA-262 ToIntegerOrInfinity coercion for RA-P1-6).
  function toIntegerOrInfinity(v) {
    const n = NumberCtor(v);
    if (n !== n || n === 0) return 0;
    if (n === Infinity || n === -Infinity) return n;
    return MathObj.trunc(n);
  }
  P.safeUint8Subarray = function safeUint8Subarray(u8, start, end) {
    const ab = P.typedArrayBufferGet(u8);
    const bo = P.typedArrayByteOffsetGet(u8);
    const bl = P.typedArrayByteLengthGet(u8);
    let s = start === undefined ? 0 : toIntegerOrInfinity(start);
    let e = end === undefined ? bl : toIntegerOrInfinity(end);
    s = s < 0 ? P.mathMax(bl + s, 0) : P.mathMin(s, bl);
    e = e < 0 ? P.mathMax(bl + e, 0) : P.mathMin(e, bl);
    if (e < s) e = s;
    return new Uint8ArrayCtor(ab, bo + s, e - s);
  };

  // Species-free ArrayBuffer copy slice for Buffer / Uint8Array.
  P.safeViewCopyToArrayBuffer = function safeViewCopyToArrayBuffer(view) {
    const ab =
      view instanceof DataViewCtor ? P.dataViewBufferGet(view) : P.typedArrayBufferGet(view);
    const bo =
      view instanceof DataViewCtor
        ? P.dataViewByteOffsetGet(view)
        : P.typedArrayByteOffsetGet(view);
    const bl =
      view instanceof DataViewCtor
        ? P.dataViewByteLengthGet(view)
        : P.typedArrayByteLengthGet(view);
    const out = new Uint8ArrayCtor(bl);
    if (bl > 0) {
      P.typedArraySet(out, new Uint8ArrayCtor(ab, bo, bl), 0);
    }
    return P.typedArrayBufferGet(out);
  };

  return ObjectCtor.freeze(P);
}
