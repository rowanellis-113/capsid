// Startup-captured realm intrinsics shared with lazy-loaded modules
// (EventSource, WebAssembly) so user mutations or deletions of globalThis
// before first access cannot corrupt or poison built-in runtime APIs.

export const runtimeIntrinsics = { __proto__: null };

export function captureRuntimeIntrinsics() {
  const ObjectCtor = Object;
  const defineProperties = ObjectCtor.defineProperties;
  const defineProperty = ObjectCtor.defineProperty;
  const getOwnPropertyDescriptor = ObjectCtor.getOwnPropertyDescriptor;
  const getPrototypeOf = ObjectCtor.getPrototypeOf;
  const setPrototypeOf = ObjectCtor.setPrototypeOf;
  const isPrototypeOf = ObjectCtor.prototype.isPrototypeOf;

  const TypedArrayPrototype = getPrototypeOf(Uint8Array.prototype);
  const ResponseCtor = globalThis.Response;
  const HeadersCtor = globalThis.Headers;
  const TextEncoderCtor = globalThis.TextEncoder;
  const TextDecoderCtor = globalThis.TextDecoder;
  const MapCtor = globalThis.Map;
  const SetCtor = globalThis.Set;
  const PromiseCtor = globalThis.Promise;

  runtimeIntrinsics.AbortController = globalThis.AbortController;
  runtimeIntrinsics.DOMException = globalThis.DOMException;
  runtimeIntrinsics.Event = globalThis.Event;
  runtimeIntrinsics.EventTarget = globalThis.EventTarget;
  runtimeIntrinsics.TextDecoder = TextDecoderCtor;
  runtimeIntrinsics.textDecoderDecode = TextDecoderCtor.prototype.decode;
  runtimeIntrinsics.TextEncoder = TextEncoderCtor;
  runtimeIntrinsics.textEncoderEncode = TextEncoderCtor.prototype.encode;
  runtimeIntrinsics.URL = globalThis.URL;
  runtimeIntrinsics.Uint8Array = globalThis.Uint8Array;
  runtimeIntrinsics.TypeError = globalThis.TypeError;

  runtimeIntrinsics.Map = MapCtor;
  runtimeIntrinsics.mapGet = MapCtor.prototype.get;
  runtimeIntrinsics.mapSet = MapCtor.prototype.set;
  runtimeIntrinsics.mapDelete = MapCtor.prototype.delete;
  runtimeIntrinsics.mapValues = MapCtor.prototype.values;

  runtimeIntrinsics.Set = SetCtor;
  runtimeIntrinsics.setAdd = SetCtor.prototype.add;
  runtimeIntrinsics.setDelete = SetCtor.prototype.delete;

  runtimeIntrinsics.objectDefineProperties = defineProperties;
  runtimeIntrinsics.objectDefineProperty = defineProperty;
  runtimeIntrinsics.objectGetOwnPropertyDescriptor = getOwnPropertyDescriptor;
  runtimeIntrinsics.objectGetPrototypeOf = getPrototypeOf;
  runtimeIntrinsics.objectSetPrototypeOf = setPrototypeOf;
  runtimeIntrinsics.objectIsPrototypeOf = isPrototypeOf;
  runtimeIntrinsics.reflectConstruct = Reflect.construct;
  runtimeIntrinsics.reflectOwnKeys = Reflect.ownKeys;

  runtimeIntrinsics.arrayBufferSlice = ArrayBuffer.prototype.slice;
  runtimeIntrinsics.arrayBufferByteLengthGet = getOwnPropertyDescriptor(
    ArrayBuffer.prototype,
    'byteLength',
  ).get;
  runtimeIntrinsics.arrayBufferIsView = ArrayBuffer.isView;

  runtimeIntrinsics.TypedArrayPrototype = TypedArrayPrototype;
  runtimeIntrinsics.typedArrayToStringTagGet = getOwnPropertyDescriptor(
    TypedArrayPrototype,
    Symbol.toStringTag,
  ).get;
  runtimeIntrinsics.typedArrayBufferGet = getOwnPropertyDescriptor(
    TypedArrayPrototype,
    'buffer',
  ).get;
  runtimeIntrinsics.typedArrayByteOffsetGet = getOwnPropertyDescriptor(
    TypedArrayPrototype,
    'byteOffset',
  ).get;
  runtimeIntrinsics.typedArrayByteLengthGet = getOwnPropertyDescriptor(
    TypedArrayPrototype,
    'byteLength',
  ).get;
  runtimeIntrinsics.uint8ArraySlice = TypedArrayPrototype.slice;
  runtimeIntrinsics.uint8ArraySubarray = TypedArrayPrototype.subarray;

  runtimeIntrinsics.dataViewBufferGet = getOwnPropertyDescriptor(DataView.prototype, 'buffer').get;
  runtimeIntrinsics.dataViewByteOffsetGet = getOwnPropertyDescriptor(
    DataView.prototype,
    'byteOffset',
  ).get;
  runtimeIntrinsics.dataViewByteLengthGet = getOwnPropertyDescriptor(
    DataView.prototype,
    'byteLength',
  ).get;

  runtimeIntrinsics.promiseResolve = PromiseCtor.resolve.bind(PromiseCtor);
  runtimeIntrinsics.promiseReject = PromiseCtor.reject.bind(PromiseCtor);
  runtimeIntrinsics.promiseThen = PromiseCtor.prototype.then;

  runtimeIntrinsics.Response = ResponseCtor;
  runtimeIntrinsics.responsePrototype = ResponseCtor?.prototype;
  runtimeIntrinsics.responseOkGet = ResponseCtor
    ? getOwnPropertyDescriptor(ResponseCtor.prototype, 'ok')?.get
    : undefined;
  runtimeIntrinsics.responseStatusGet = ResponseCtor
    ? getOwnPropertyDescriptor(ResponseCtor.prototype, 'status')?.get
    : undefined;
  runtimeIntrinsics.responseHeadersGet = ResponseCtor
    ? getOwnPropertyDescriptor(ResponseCtor.prototype, 'headers')?.get
    : undefined;
  runtimeIntrinsics.responseArrayBuffer = ResponseCtor?.prototype?.arrayBuffer;
  runtimeIntrinsics.headersGet = HeadersCtor?.prototype?.get;

  runtimeIntrinsics.stringTrim = String.prototype.trim;
  runtimeIntrinsics.stringToLowerCase = String.prototype.toLowerCase;
}
