import core from 'tjs:internal/core';
import { isStreamInstance, streamGlobals } from './stream-globals.js';
import { toDOMString, toUSVString } from './internal-webidl.js';
import {
  setResponseWebSocket,
  getResponseWebSocket,
  isWebSocketEndpoint,
  captureNativeException,
  openFetchUpgrade,
  configureFetchChannelStreams,
  inheritFetchChannelStream,
  isFetchChannelStream,
  createOrdinaryFetchBody,
  isOrdinaryFetchBody,
  teeOrdinaryFetchBody,
} from './websocket.js';
import { configureAbortExceptions } from 'txiki-polyfills/abort-controller.js';
import { takeBodyStream } from 'txiki-polyfills/fetch/body.js';
import { configureResponseBodyFactory } from 'txiki-polyfills/fetch/fetch.js';
import { configureOwnedHeadersCloner } from 'txiki-polyfills/fetch/headers.js';
import { Response as VendorResponse } from 'txiki-polyfills/fetch/response.js';
import { getFormDataBlob } from 'txiki-polyfills/form-data.js';

configureAbortExceptions(captureNativeException);

const nativeInstallHeadersRuntime = core.workerletInstallHeadersRuntime;
const nativeInstallFetchRuntime = core.workerletInstallFetchRuntime;
const nativeConfigureFastStreams = core.workerletConfigureFastStreams;
const installStreamBridge = core.workerletInstallStreamBridge;
const nativeCreateIncomingRequest = core.workerletCreateIncomingRequest;
const nativeRequestPopulate = core.workerletRequestPopulate;
const nativeResponseCreate = core.workerletResponseCreate;
const nativeResponseCreateWithHeaders = core.workerletResponseCreateWithHeaders;
const nativeResponseSetMeta = core.workerletResponseSetMeta;
const nativeResponseMarkHeadersImmutable = core.workerletResponseMarkHeadersImmutable;
const nativeResponseGetHeadersBag = core.workerletResponseGetHeadersBag;
const nativeHttpSetBodyFields = core.workerletHttpSetBodyFields;
const nativeHttpMaterializeBody = core.workerletHttpMaterializeBody;
const nativeHttpConsumeGuard = core.workerletHttpConsumeGuard;
const nativeHttpMarkBodyUsed = core.workerletHttpMarkBodyUsed;
const nativeHttpHasBody = core.workerletHttpHasBody;
const nativeHttpIsBodyLocked = core.workerletHttpIsBodyLocked;
const nativeHttpGetCloneBodyInfo = core.workerletHttpGetCloneBodyInfo;
const nativeHttpSetTeeStream = core.workerletHttpSetTeeStream;
const nativeConsumeFastResponseBody = core.workerletConsumeFastResponseBody;
const nativeGetFastStreamResponseBody = core.workerletGetFastStreamResponseBody;
const nativeIsNullFastResponseBody = core.workerletIsNullFastResponseBody;
const nativeEnableBindingHttpTracking = core.workerletEnableBindingHttpTracking;
const nativeGetBindingHttpTrackingStats = core.workerletGetBindingHttpTrackingStats;
const nativeIsGenuineRequest = core.workerletIsGenuineRequest;
const nativeIsGenuineResponse = core.workerletIsGenuineResponse;
const nativeGetPrivateBodyStream = core.workerletGetPrivateBodyStream;
const nativeHttpPreparePendingCommit = core.workerletHttpPreparePendingCommit;
const nativeHttpApplyPendingCommit = core.workerletHttpApplyPendingCommit;
const nativeSnapshotRequestMeta = core.workerletSnapshotRequestMeta;
const nativeSnapshotResponseMeta = core.workerletSnapshotResponseMeta;
const nativeBagCreate = core.workerletBagCreate;
const nativeBagClone = core.workerletBagClone;
const nativeBagCopyInto = core.workerletBagCopyInto;
const nativeBagWrapHeaders = core.workerletBagWrapHeaders;
const nativeBagIsOwned = core.workerletBagIsOwned;
const nativeBagCanFastCopy = core.workerletBagCanFastCopy;
const nativeBagInitPlainRecord = core.workerletBagInitPlainRecord;
const nativeBagGet = core.workerletBagGet;
const nativeBagHas = core.workerletBagHas;
const nativeBagSetRaw = core.workerletBagSetRaw;
const nativeBagAppendRaw = core.workerletBagAppendRaw;
const nativeBagMarkImmutable = core.workerletBagMarkImmutable;
const nativeBagSetGuard = core.workerletBagSetGuard;
const nativeBagIsImmutable = core.workerletBagIsImmutable;

const HEADER_GUARD_NONE = 0;
const HEADER_GUARD_IMMUTABLE = 1;
const HEADER_GUARD_REQUEST = 2;
const HEADER_GUARD_REQUEST_NO_CORS = 3;
const nativeBagHasContentLength = core.workerletBagHasContentLength;
const nativeBagSortedEntries = core.workerletBagSortedEntries;
const nativeBagBridgePairs = core.workerletBagBridgePairs;
const nativeHeadersFromPairs = core.workerletHeadersFromPairs;
const nativeNormalizeHeaderName = core.workerletNormalizeHeaderName;
const nativeNormalizeHeaderValue = core.workerletNormalizeHeaderValue;

const NativeHeaders = globalThis.Headers;
const NativeRequest = globalThis.Request;
const nativeFetch = globalThis.fetch;
const IntrinsicAbortController = globalThis.AbortController;
const IntrinsicAbortSignal = globalThis.AbortSignal;
const abortSignalAny = IntrinsicAbortSignal.any;
const IntrinsicDOMException = globalThis.DOMException;
const abortControllerAbort = IntrinsicAbortController.prototype.abort;
const abortControllerSignalDesc = Object.getOwnPropertyDescriptor(
  IntrinsicAbortController.prototype,
  'signal',
);
const abortControllerSignalGetter = abortControllerSignalDesc
  ? abortControllerSignalDesc.get
  : null;

const bodyTypeError = globalThis.TypeError;
const bodyRangeError = globalThis.RangeError;
const bodyProperty = Object.getOwnPropertyDescriptor;
const defineBodyProperty = Object.defineProperty;
const objectCreate = Object.create;
const objectPrototype = Object.prototype;
const hasOwn = objectPrototype.hasOwnProperty;
const objectHasOwn = Object.hasOwn;
const getPrototypeOf = Object.getPrototypeOf;
const objectKeys = Object.keys;
const reflectOwnKeys = Reflect.ownKeys;
const reflectGetOwnPropertyDescriptor = Reflect.getOwnPropertyDescriptor;
const applyIntrinsic = Reflect.apply;
const numberIsInteger = Number.isInteger;
const headerBuiltinString = String;
const headerByteArray = Uint8Array;
const headerBigInt = BigInt;
const headerChar = String.fromCharCode;
const headerPrimitiveSymbol = Symbol.toPrimitive;
const stringPrototype = String.prototype;
const strToLowerCase = stringPrototype.toLowerCase;
const strToUpperCase = stringPrototype.toUpperCase;
const strCharCodeAt = stringPrototype.charCodeAt;
const strSlice = stringPrototype.slice;
const u8Subarray = Uint8Array.prototype.subarray;
const u8Slice = Uint8Array.prototype.slice;
const bodyByteArray = Uint8Array;
const bodyArrayBuffer = ArrayBuffer;
const bodyByteSet = bodyByteArray.prototype.set;
const bodyBytesBuffer = bodyProperty(getPrototypeOf(bodyByteArray.prototype), 'buffer').get;
const typedArrayToStringTagGet = bodyProperty(
  getPrototypeOf(bodyByteArray.prototype),
  Symbol.toStringTag,
).get;
const arraySlice = Array.prototype.slice;
const arrayPush = Array.prototype.push;
const weakMapPrototype = WeakMap.prototype;
const weakMapGet = weakMapPrototype.get;
const weakMapSet = weakMapPrototype.set;
const weakSetHas = WeakSet.prototype.has;
const weakSetAdd = WeakSet.prototype.add;
const IntrinsicMap = Map;
const mapGet = IntrinsicMap.prototype.get;
const mapSet = IntrinsicMap.prototype.set;
const mapHas = IntrinsicMap.prototype.has;
const mapDelete = IntrinsicMap.prototype.delete;
const mapForEach = IntrinsicMap.prototype.forEach;

const sharedTextEncoder = new TextEncoder();
const sharedTextDecoder = new TextDecoder();
const headerTextDecoder = new TextDecoder('utf-8', { ignoreBOM: true });
const textDecoderDecode = TextDecoder.prototype.decode;
const textEncoderEncode = TextEncoder.prototype.encode;

const emptyBodyIntrinsics = {
  bufferLength: Object.getOwnPropertyDescriptor(ArrayBuffer.prototype, 'byteLength').get,
  typedLength: Object.getOwnPropertyDescriptor(
    Object.getPrototypeOf(Uint8Array.prototype),
    'byteLength',
  ).get,
  viewLength: Object.getOwnPropertyDescriptor(DataView.prototype, 'byteLength').get,
  viewBuffer: Object.getOwnPropertyDescriptor(DataView.prototype, 'buffer').get,
  blobSize: Object.getOwnPropertyDescriptor(Blob.prototype, 'size').get,
  paramsString: URLSearchParams.prototype.toString,
  isView: ArrayBuffer.isView,
};

let maxFetchRequestBodyBytes = 0;
let maxFetchResponseBodyBytes = 0;
let intrinsicReadableStreamCtor = null;
let intrinsicReadableStreamProto = null;
let intrinsicReadableStreamGetReader = null;
let intrinsicReadableStreamPipeThrough = null;
let intrinsicTransformStreamCtor = null;
let intrinsicTransformReadableGetter = null;
let intrinsicTransformWritableGetter = null;
let intrinsicDefaultReaderCtor = null;
let intrinsicDefaultReaderRead = null;
let intrinsicDefaultControllerProto = null;
let intrinsicDefaultControllerClose = null;
let intrinsicSimpleQueueCtor = null;
let intrinsicResolvedVoidPromise = null;
const intrinsicDefaultSizeAlgorithm = () => 1;
const consumedReaderSentinel = { _ownerReadableStream: null };
const emptyReadOnlyQueueSentinel = Object.freeze({ length: 0 });
const intrinsicPromiseCtor = Promise;
const intrinsicPromiseResolve = intrinsicPromiseCtor.resolve;
const intrinsicPromiseThen = intrinsicPromiseCtor.prototype.then;
const intrinsicReflectConstruct = Reflect.construct;
let intrinsicDefaultControllerError = null;

function noopFastStreamAlgo() {
  return intrinsicResolvedVoidPromise;
}

function finishFastStartPromise(controller, startResult) {
  const promise = applyIntrinsic(intrinsicPromiseResolve, intrinsicPromiseCtor, [startResult]);
  applyIntrinsic(intrinsicPromiseThen, promise, [
    () => {
      controller._started = true;
    },
    (reason) => {
      applyIntrinsic(intrinsicDefaultControllerError, controller, [reason]);
    },
  ]);
}

function synthesizedFastPull() {
  if (!this._workerletFastPulled) {
    this._workerletFastPulled = true;
    const data = this._workerletFastData;
    const bytes =
      this._workerletFastKind === 1 ? textEncoderEncode.call(sharedTextEncoder, data) : data;
    this._workerletFastKind = 0;
    this._workerletFastData = null;
    if (this._queue === emptyReadOnlyQueueSentinel) {
      this._queue = new intrinsicSimpleQueueCtor();
    }
    if (bytes.byteLength > 0) {
      this.enqueue(bytes);
    }
    this.close();
  }
  return intrinsicResolvedVoidPromise;
}

function synthesizedFastCancel() {
  this._workerletFastPulled = true;
  this._workerletFastKind = 0;
  this._workerletFastData = null;
  return intrinsicResolvedVoidPromise;
}

export function configureFetchLimits(requestBytes, responseBytes) {
  const requestLimit = Number(requestBytes);
  const responseLimit = Number(responseBytes);

  if (
    !Number.isSafeInteger(requestLimit) ||
    requestLimit < 0 ||
    !Number.isSafeInteger(responseLimit) ||
    responseLimit < 0
  ) {
    throw new TypeError('invalid native Fetch body limits');
  }
  maxFetchRequestBodyBytes = requestLimit;
  maxFetchResponseBodyBytes = responseLimit;
  configureResponseBodyFactory((client) => {
    loadStreamGlobal('ReadableStream');
    return createOrdinaryFetchBody(client, maxFetchResponseBodyBytes);
  });
}

let streamsReady = false;
let installingStreams = false;
let streamInstallHook;

function installBindingStreams(hook) {
  hook((name, ctor) => {
    // A cold lookup can be resolving this very property. Publish into the
    // realm table and let QuickJS finish the original lookup in that case.
    if (streamsReady) {
      const desc = bodyProperty(globalThis, name);
      if (desc?.configurable && desc.value === streamGlobals[name]) {
        defineBodyProperty(globalThis, name, { ...desc, value: ctor });
      }
    }
    streamGlobals[name] = ctor;
  });
  intrinsicReadableStreamPipeThrough = intrinsicReadableStreamProto.pipeThrough;
}

export function setStreamInstallHook(hook) {
  if (streamsReady) installBindingStreams(hook);
  else streamInstallHook = hook;
}

export function loadStreamGlobal(name) {
  if (!streamsReady) {
    if (installingStreams) throw new TypeError('recursive stream initialization');
    installingStreams = true;
    try {
      installStreams();
      if (streamInstallHook) {
        installBindingStreams(streamInstallHook);
        streamInstallHook = undefined;
      }
      streamsReady = true;
    } finally {
      installingStreams = false;
    }
  }
  return streamGlobals[name];
}

function installStreams() {
  const compatibility = require('workerlet-streams');
  const readableLocked = bodyProperty(streamGlobals.ReadableStream.prototype, 'locked').get;
  const streamTee = streamGlobals.ReadableStream.prototype.tee;
  defineBodyProperty(streamGlobals.ReadableStream.prototype, 'tee', {
    ...bodyProperty(streamGlobals.ReadableStream.prototype, 'tee'),
    value: function tee() {
      if (
        (weakSetHas.call(ordinaryFetchStreams, this) || isOrdinaryFetchBody(this)) &&
        applyIntrinsic(readableLocked, this, [])
      ) {
        throw new bodyTypeError('This ReadableStream is currently locked to a reader,');
      }
      const nativeBranches = teeOrdinaryFetchBody(this);
      const branches = nativeBranches ?? applyIntrinsic(streamTee, this, []);
      if (!nativeBranches) for (const branch of branches) inheritFetchChannelStream(this, branch);
      if (weakSetHas.call(ordinaryFetchStreams, this)) this._disturbed = true;
      return branches;
    },
  });
  intrinsicReadableStreamCtor = streamGlobals.ReadableStream;
  const { nativeGetReader, nativeRead } = configureFetchChannelStreams(compatibility);
  intrinsicReadableStreamProto = intrinsicReadableStreamCtor.prototype;
  intrinsicReadableStreamGetReader = intrinsicReadableStreamProto.getReader;
  intrinsicReadableStreamPipeThrough = intrinsicReadableStreamProto.pipeThrough;
  intrinsicTransformStreamCtor = streamGlobals.TransformStream;
  intrinsicTransformReadableGetter = bodyProperty(
    intrinsicTransformStreamCtor.prototype,
    'readable',
  ).get;
  intrinsicTransformWritableGetter = bodyProperty(
    intrinsicTransformStreamCtor.prototype,
    'writable',
  ).get;
  intrinsicDefaultReaderCtor = streamGlobals.ReadableStreamDefaultReader;
  intrinsicDefaultReaderRead = intrinsicDefaultReaderCtor.prototype.read;
  intrinsicDefaultControllerProto = streamGlobals.ReadableStreamDefaultController.prototype;
  intrinsicDefaultControllerClose = intrinsicDefaultControllerProto.close;
  intrinsicDefaultControllerError = intrinsicDefaultControllerProto.error;
  const sampleStream = new intrinsicReadableStreamCtor();
  intrinsicSimpleQueueCtor = sampleStream._readableStreamController._queue.constructor;
  intrinsicResolvedVoidPromise = applyIntrinsic(intrinsicPromiseResolve, intrinsicPromiseCtor, []);
  const fastReadableStreamCtor = nativeConfigureFastStreams(
    intrinsicReadableStreamCtor,
    intrinsicReadableStreamProto,
    intrinsicReadableStreamGetReader,
    intrinsicDefaultReaderCtor.prototype,
    intrinsicDefaultReaderRead,
    intrinsicDefaultControllerProto,
    intrinsicDefaultControllerClose,
    intrinsicDefaultSizeAlgorithm,
    synthesizedFastPull,
    synthesizedFastCancel,
    emptyReadOnlyQueueSentinel,
    consumedReaderSentinel,
    intrinsicSimpleQueueCtor,
    noopFastStreamAlgo,
    finishFastStartPromise,
    intrinsicReflectConstruct,
  );
  if (typeof fastReadableStreamCtor === 'function') {
    streamGlobals.ReadableStream = fastReadableStreamCtor;
  }
  const readerProto = intrinsicDefaultReaderCtor.prototype;
  installStreamBridge(
    nativeGetReader,
    nativeRead,
    intrinsicReadableStreamProto,
    intrinsicReadableStreamGetReader,
    readerProto,
    intrinsicDefaultReaderRead,
  );
}

// 128-byte ASCII classification tables for RFC/workerd header name and value rules.
// HEADER_NAME_TABLE: 0 = invalid, 1 = valid lowercase/token char, 2 = valid ASCII A-Z.
const HEADER_NAME_TABLE = new Uint8Array(128);
{
  const separators = '()<>@,;:\\"/[]?={}';
  for (let code = 33; code < 127; code++) {
    if (separators.indexOf(headerChar(code)) === -1) {
      HEADER_NAME_TABLE[code] = code >= 65 && code <= 90 ? 2 : 1;
    }
  }
}

// HEADER_VALUE_TABLE bitmask: bit 1 = trimmable whitespace (\t, \n, \r, space),
// bit 2 = invalid interior character (\0, \n, \r).
const HEADER_VALUE_TABLE = new Uint8Array(128);
HEADER_VALUE_TABLE[0] = 2;
HEADER_VALUE_TABLE[9] = 1;
HEADER_VALUE_TABLE[10] = 3;
HEADER_VALUE_TABLE[13] = 3;
HEADER_VALUE_TABLE[32] = 1;

const ordinaryFetchStreams = new WeakSet();

export function enableBindingHttpTracking() {
  nativeEnableBindingHttpTracking();
}

export function getBindingHttpTrackingStats() {
  const stats = nativeGetBindingHttpTrackingStats();
  return {
    enabled: stats[0] === 1,
    requestsRegistered: stats[1],
    responsesRegistered: stats[2],
  };
}

function readAbortControllerSignal(controller) {
  const desc = bodyProperty(controller, 'signal');
  if (desc !== undefined && desc.get === undefined && desc.set === undefined) {
    return desc.value;
  }
  return abortControllerSignalGetter !== null
    ? applyIntrinsic(abortControllerSignalGetter, controller, [])
    : null;
}

let requestSignalResolver = null;

export function configureRequestSignalResolver(resolver) {
  requestSignalResolver = resolver;
}

function createSignalFromState(stateOrId) {
  if (typeof stateOrId === 'boolean') {
    const controller = new IntrinsicAbortController();
    if (stateOrId) {
      abortControllerAbort.call(
        controller,
        new IntrinsicDOMException('Request canceled', 'AbortError'),
      );
    }
    return readAbortControllerSignal(controller);
  }
  const state =
    typeof stateOrId === 'bigint' && requestSignalResolver !== null
      ? requestSignalResolver(stateOrId)
      : stateOrId;
  if (state.abortController === null) {
    state.abortController = new IntrinsicAbortController();
    if (state.cancelled) {
      abortControllerAbort.call(state.abortController, state.cancelReason);
    }
  }
  return readAbortControllerSignal(state.abortController);
}
const headerInvocationMessage =
  'Illegal invocation: Headers method called with an incompatible receiver.';
const isObjectValue = (value) =>
  value !== null && (typeof value === 'object' || typeof value === 'function');
const arrayIteratorPrototype = Object.getPrototypeOf(Object.getPrototypeOf([][Symbol.iterator]()));

function toByteString(str) {
  const len = str.length;
  const direct = stringPrototype.charCodeAt === strCharCodeAt;
  for (let i = 0; i < len; i++) {
    const c = direct ? str.charCodeAt(i) : strCharCodeAt.call(str, i);
    if (c > 0xff) {
      throw new bodyTypeError(
        `Cannot convert string to ByteString because character at index ${i} has value ${c} which is greater than 255.`,
      );
    }
  }
  return str;
}

function displayHeaderKey(raw) {
  return raw;
}

function headerMutationString(value) {
  if (typeof value === 'string') return value;
  if (isObjectValue(value)) {
    const exotic = value[headerPrimitiveSymbol];
    if (exotic !== undefined && exotic !== null) {
      if (typeof exotic !== 'function') {
        const label = isObjectValue(exotic) ? '#<Object>' : headerBuiltinString(exotic);
        throw new bodyTypeError(
          `'${label}' returned for property 'Symbol(Symbol.toPrimitive)' of object '#<Object>' is not a function`,
        );
      }
      value = applyIntrinsic(exotic, value, ['string']);
      if (isObjectValue(value)) throw new bodyTypeError('Cannot convert object to primitive value');
    } else {
      let primitive = false;
      for (const name of ['toString', 'valueOf']) {
        const method = value[name];
        if (typeof method !== 'function') continue;
        const result = applyIntrinsic(method, value, []);
        if (!isObjectValue(result)) {
          value = result;
          primitive = true;
          break;
        }
      }
      if (!primitive) throw new bodyTypeError('Cannot convert object to primitive value');
    }
  }
  if (typeof value === 'symbol') {
    throw new bodyTypeError('Cannot convert a Symbol value to a string');
  }
  return headerBuiltinString(value);
}

function getHeaderState(obj) {
  return nativeBagIsOwned(obj) ? obj : undefined;
}

function lowerHeaderKeyNonAsciiChecked(name) {
  // Fetch/RFC 9110 header names are strictly non-empty ASCII HTTP tokens (tchar).
  // Any empty name or non-ASCII code unit (>= 0x80) is invalid.
  throw new bodyTypeError('Invalid header name.');
}

function normalizeNameString(name) {
  const fast = nativeNormalizeHeaderName(name);
  if (typeof fast === 'string') return fast;
  throw new bodyTypeError('Invalid header name.');
}

function normalizeValueNonAscii(string) {
  const len = string.length;
  const direct = stringPrototype.charCodeAt === strCharCodeAt;
  let start = 0;
  while (start < len) {
    const c = direct ? string.charCodeAt(start) : strCharCodeAt.call(string, start);
    if (c > 32 || (HEADER_VALUE_TABLE[c] & 1) === 0) break;
    start++;
  }
  let end = len;
  while (end > start) {
    const c = direct ? string.charCodeAt(end - 1) : strCharCodeAt.call(string, end - 1);
    if (c > 32 || (HEADER_VALUE_TABLE[c] & 1) === 0) break;
    end--;
  }
  for (let i = start; i < end; i++) {
    const c = direct ? string.charCodeAt(i) : strCharCodeAt.call(string, i);
    if (c > 0xff || c === 0 || c === 10 || c === 13) {
      throw new bodyTypeError('Invalid header value.');
    }
  }
  return start === 0 && end === len ? string : strSlice.call(string, start, end);
}

function normalizeValueString(string) {
  const fast = nativeNormalizeHeaderValue(string);
  if (typeof fast === 'string') return fast;
  if (fast === false) throw new bodyTypeError('Invalid header value.');
  return normalizeValueNonAscii(string);
}

function normalizeValue(value) {
  return normalizeValueString(typeof value === 'string' ? value : headerMutationString(value));
}

function createHeaderState() {
  return nativeBagCreate();
}

function createHeaderStateWithOne(k0, v0) {
  return nativeBagCreate(k0, v0);
}

function cloneHeaderState(src) {
  return nativeBagClone(src);
}

function headerStateGet(state, name) {
  return nativeBagGet(state, name);
}

function headerStateHas(state, name) {
  return nativeBagHas(state, name);
}

function headerStateAppendNormalized(state, name, value) {
  nativeBagAppendRaw(state, name, value);
}

function headerStateSetNormalized(state, name, value) {
  nativeBagSetRaw(state, name, value);
}

function requireHeaderState(value) {
  if (!nativeBagIsOwned(value)) throw new bodyTypeError(headerInvocationMessage);
  return value;
}

function sortedEntriesFromState(state) {
  return nativeBagSortedEntries(state);
}

function sortedEntries(headers) {
  return sortedEntriesFromState(requireHeaderState(headers));
}

// Cache the supplied iterator method and let for-of cache next and perform
// IteratorClose if converting an element throws. Conversion happens while
// consuming the sequence, before Headers validates pair lengths/names/values.
function convertHeaderSequence(value, method, convert) {
  const converted = [];
  const iterable = {
    [Symbol.iterator]() {
      return applyIntrinsic(method, value, []);
    },
  };
  for (const item of iterable) converted.push(convert(item));
  return converted;
}

function convertHeadersInit(init) {
  if (!isObjectValue(init)) {
    throw new bodyTypeError(
      "Failed to construct 'Headers': constructor parameter 1 is not of type 'Headers or Sequence or object'.",
    );
  }
  if (nativeBagCanFastCopy(init)) {
    return { kind: 'snapshot', bag: cloneHeaderState(init) };
  }
  if (
    init instanceof NativeHeaders &&
    !objectHasOwn(init, Symbol.iterator) &&
    typeof init.getSetCookie === 'function'
  ) {
    const keys = [];
    const values = [];
    for (const [name, value] of init) {
      if (name !== 'set-cookie') {
        keys.push(toByteString(headerMutationString(name)));
        values.push(toByteString(headerMutationString(value)));
      }
    }
    for (const value of init.getSetCookie()) {
      keys.push('set-cookie');
      values.push(toByteString(headerMutationString(value)));
    }
    return { kind: 'record', keys, values };
  }

  const method = init[Symbol.iterator];
  if (typeof method === 'function') {
    const entries = convertHeaderSequence(init, method, (pair) => {
      const inner = isObjectValue(pair) ? pair[Symbol.iterator] : undefined;
      if (typeof inner !== 'function') {
        throw new bodyTypeError("Incorrect type: the provided value is not of type 'Sequence'.");
      }
      return convertHeaderSequence(pair, inner, (v) => toByteString(headerMutationString(v)));
    });
    return { kind: 'sequence', entries };
  }

  // Per Web IDL record<ByteString, ByteString>:
  // 1. Snapshot own keys (strings and symbols) via [[OwnPropertyKeys]].
  // 2. For each key, re-check [[GetOwnProperty]]; skip missing or non-enumerable
  //    properties so deleted/non-enumerable keys never fall through to prototype.
  // 3. Convert key to ByteString (throws TypeError on enumerable Symbol or >0xFF),
  //    then read property value and convert to ByteString.
  // HTTP header field-name/value validation happens later during Fetch fill.
  const keys = reflectOwnKeys(init);
  const count = keys.length;
  const convertedKeys = [];
  const convertedValues = [];
  for (let i = 0; i < count; i++) {
    const key = keys[i];
    const desc = reflectGetOwnPropertyDescriptor(init, key);
    if (!desc || !desc.enumerable) continue;
    const keyStr = toByteString(headerMutationString(key));
    const raw = init[key];
    const valStr = toByteString(typeof raw === 'string' ? raw : headerMutationString(raw));
    convertedKeys.push(keyStr);
    convertedValues.push(valStr);
  }
  return { kind: 'record', keys: convertedKeys, values: convertedValues };
}

function fillHeaderStateFromConverted(state, converted) {
  if (converted.kind === 'snapshot') {
    nativeBagCopyInto(state, converted.bag);
    return;
  }
  if (converted.kind === 'sequence') {
    const entries = converted.entries;
    for (let i = 0; i < entries.length; i++) {
      const pair = entries[i];
      if (pair.length !== 2) {
        throw new bodyTypeError(
          'To initialize a Headers object from a sequence, each inner sequence must have exactly two elements.',
        );
      }
      const normVal = normalizeValueString(pair[1]);
      const normName = normalizeNameString(pair[0]);
      headerStateAppendNormalized(state, normName, normVal);
    }
    return;
  }
  const keys = converted.keys;
  const values = converted.values;
  for (let i = 0; i < keys.length; i++) {
    const normVal = normalizeValueString(values[i]);
    const normName = normalizeNameString(keys[i]);
    headerStateAppendNormalized(state, normName, normVal);
  }
}

function materializeHeadersFromConverted(converted) {
  if (converted.kind === 'snapshot') {
    return nativeBagWrapHeaders(converted.bag);
  }
  const state = createHeaderState();
  fillHeaderStateFromConverted(state, converted);
  return nativeBagWrapHeaders(state);
}

function initHeadersSlow(state, init) {
  fillHeaderStateFromConverted(state, convertHeadersInit(init));
}

function initHeadersIntoState(state, init) {
  if (init === undefined) return;
  if (!isObjectValue(init)) {
    throw new bodyTypeError(
      "Failed to construct 'Headers': constructor parameter 1 is not of type 'Headers or Sequence or object'.",
    );
  }
  if (nativeBagCanFastCopy(init)) {
    nativeBagCopyInto(state, init);
    return;
  }
  if (nativeBagInitPlainRecord(state, init)) return;
  initHeadersSlow(state, init);
}

class HeadersProtoHolder {
  get [Symbol.toStringTag]() {
    return 'Headers';
  }
}

const headersPrototype = HeadersProtoHolder.prototype;
const Headers = nativeInstallHeadersRuntime(headersPrototype, [
  initHeadersSlow,
  headerMutationString,
  lowerHeaderKeyNonAsciiChecked,
  normalizeValueNonAscii,
  displayHeaderKey,
  objectPrototype,
  Symbol.iterator,
  arrayIteratorPrototype,
  Symbol.toStringTag,
]);

function createEmptyHeaders() {
  return nativeBagWrapHeaders(nativeBagCreate());
}

export function createHeadersFromIncomingPairs(rawPairs, canonical = false) {
  return nativeHeadersFromPairs(rawPairs, canonical);
}

function cloneHeadersFromOwnedState(srcState) {
  return nativeBagWrapHeaders(nativeBagClone(srcState));
}

function wrapNormalizedNativeHeaders(nativeHeaders) {
  const owned = getHeaderState(nativeHeaders);
  if (owned !== undefined) {
    return cloneHeadersFromOwnedState(owned);
  }
  const state = createHeaderState();
  for (const [name, value] of nativeHeaders) {
    if (name !== 'set-cookie') {
      headerStateSetNormalized(state, name, value);
    }
  }
  for (const value of nativeHeaders.getSetCookie()) {
    headerStateAppendNormalized(state, 'set-cookie', value);
  }
  return nativeBagWrapHeaders(state);
}

export function markResponseHeadersImmutable(response) {
  nativeResponseMarkHeadersImmutable(response);
}

export function finalizeProxyResponse(response, url, redirected) {
  nativeResponseSetMeta(response, url || '', Boolean(redirected));
  nativeResponseMarkHeadersImmutable(response);
}

export function isGenuineRequest(value) {
  return nativeIsGenuineRequest(value);
}

export function isGenuineResponse(value) {
  return nativeIsGenuineResponse(value);
}

export function getPrivateBodyStreamForBinding(value) {
  return nativeGetPrivateBodyStream(value);
}

function createFallbackConsumedFastBodyStream() {
  const StreamCtor = intrinsicReadableStreamCtor || loadStreamGlobal('ReadableStream');
  const stream = new StreamCtor({
    start(controller) {
      controller.close();
    },
  });
  stream._disturbed = true;
  stream._reader = consumedReaderSentinel;
  return stream;
}

function createFallbackFastBodyStream(kind, data) {
  const StreamCtor = intrinsicReadableStreamCtor || loadStreamGlobal('ReadableStream');
  let fallbackController = null;
  return new StreamCtor(
    {
      start(controller) {
        fallbackController = controller;
        controller._workerletFastKind = kind;
        controller._workerletFastData = data;
        controller._workerletFastPulled = false;
      },
      pull(controller) {
        if (controller._workerletFastPulled) return;
        controller._workerletFastPulled = true;
        const raw = controller._workerletFastData;
        const bytes =
          controller._workerletFastKind === 1
            ? textEncoderEncode.call(sharedTextEncoder, raw)
            : raw;
        controller._workerletFastKind = 0;
        controller._workerletFastData = null;
        if (bytes.byteLength > 0) {
          controller.enqueue(bytes);
        }
        controller.close();
      },
      cancel() {
        if (fallbackController !== null) {
          fallbackController._workerletFastPulled = true;
          fallbackController._workerletFastKind = 0;
          fallbackController._workerletFastData = null;
        }
      },
    },
    { highWaterMark: 0 },
  );
}

// U2 (single-store atomic commit epoch):
// Phase 1 — allocate the shared commit token (`tx.committed = false`) and link
// every native HTTP slot in C++. Because `tx.committed` stays `false` until C++
// flips it in a single uninterruptible property store, ANY failure or QuickJS
// interrupt during Phase 1 leaves ZERO observable state changes.
export function prepareHttpBodyConsumePlanForBinding(targets) {
  const tx = objectCreate(null);
  tx.committed = false;
  nativeHttpPreparePendingCommit(targets, tx);
  const plan = objectCreate(null);
  plan.tx = tx;
  plan.targets = targets;
  return plan;
}

export function applyHttpBodyConsumePlanForBinding(plan) {
  nativeHttpApplyPendingCommit(plan.targets);
}

export function tryBridgeOwnedHeaderPairs(headers) {
  const state = getHeaderState(headers);
  if (state === undefined) {
    return null;
  }
  return bridgePairsFromState(state);
}

function snapshotBodyForBinding(
  target,
  bodyFastKind,
  bodyFastData,
  existingStream,
  kindLabel,
  checkReadableTransferable,
  extractBytes,
) {
  let bodyKind = 0; // 0 = none, 1 = inline bytes, 2 = stream
  let inlineBytes = null;
  let bodyStream = null;
  let needsCommitConsume = false;
  if (bodyFastKind === 1 && typeof bodyFastData === 'string') {
    const encoded = textEncoderEncode.call(sharedTextEncoder, bodyFastData);
    if (applyIntrinsic(emptyBodyIntrinsics.typedLength, encoded, []) <= 65536) {
      bodyKind = 1;
      inlineBytes = encoded;
      needsCommitConsume = true;
    } else {
      bodyKind = 2;
      bodyStream = nativeHttpMaterializeBody(target, true);
    }
  } else if (bodyFastKind === 2 && bodyFastData !== null) {
    const view = extractBytes(bodyFastData);
    if (view !== null && applyIntrinsic(emptyBodyIntrinsics.typedLength, view, []) <= 65536) {
      bodyKind = 1;
      inlineBytes = view;
      needsCommitConsume = true;
    } else {
      bodyKind = 2;
      bodyStream = nativeHttpMaterializeBody(target, true);
    }
  } else if (existingStream !== null && existingStream !== undefined) {
    const check = checkReadableTransferable(existingStream);
    if (check === 1) return { error: `${kindLabel} body stream is locked` };
    if (check === 2) return { error: `${kindLabel} body stream is disturbed` };
    if (check === 3) {
      return {
        error: 'InvalidStateError: Cannot transfer Binding stream proxy outside its owning request',
      };
    }
    if (check !== 0) return { error: `${kindLabel} body stream is not transferable` };
    bodyKind = 2;
    bodyStream = existingStream;
  }
  return { bodyKind, inlineBytes, bodyStream, needsCommitConsume };
}

// R4: Side-effect-free one-shot Request snapshot generated strictly from
// Fetch's native private RequestData slots (never reads mutable properties or
// user getters on `req`).
export function snapshotRequestForBinding(req, checkReadableTransferable, extractBytes) {
  const meta = nativeSnapshotRequestMeta(req);
  if (meta === null || !Array.isArray(meta)) {
    return meta;
  }
  const body = snapshotBodyForBinding(
    req,
    meta[7],
    meta[8],
    meta[9],
    'Request',
    checkReadableTransferable,
    extractBytes,
  );
  if (body.error !== undefined) {
    return body;
  }
  return {
    url: meta[0],
    method: meta[1],
    credentials: meta[2],
    redirect: meta[3],
    mode: meta[4],
    headers: meta[5],
    signal: meta[6],
    referrer: meta[10],
    bodyKind: body.bodyKind,
    inlineBytes: body.inlineBytes,
    bodyStream: body.bodyStream,
    needsCommitConsume: body.needsCommitConsume,
  };
}

// R4: Side-effect-free one-shot Response snapshot generated strictly from
// Fetch's native private ResponseData slots.
export function snapshotResponseForBinding(res, checkReadableTransferable, extractBytes) {
  const meta = nativeSnapshotResponseMeta(res);
  if (meta === null || !Array.isArray(meta)) {
    return meta;
  }
  const body = snapshotBodyForBinding(
    res,
    meta[6],
    meta[7],
    meta[8],
    'Response',
    checkReadableTransferable,
    extractBytes,
  );
  if (body.error !== undefined) {
    return body;
  }
  return {
    status: meta[0],
    statusText: meta[1],
    url: meta[2],
    redirected: meta[3],
    type: meta[4],
    headers: meta[5],
    bodyKind: body.bodyKind,
    inlineBytes: body.inlineBytes,
    bodyStream: body.bodyStream,
    needsCommitConsume: body.needsCommitConsume,
  };
}

function finishFetchedResponse(response, url, redirected) {
  nativeResponseSetMeta(response, url, Boolean(redirected));
  nativeResponseMarkHeadersImmutable(response);
  if (response.body !== null) weakSetAdd.call(ordinaryFetchStreams, response.body);
  return response;
}

function normalizeRequestInfo(input) {
  // Preserve Request and NativeRequest brands. Other RequestInfo values use
  // one Web IDL string conversion, before RequestInit getters are observed.
  return input instanceof Request || input instanceof NativeRequest ? input : `${input}`;
}

function normalizeBody(body) {
  if (
    body === undefined ||
    body === null ||
    typeof body === 'string' ||
    isStreamInstance(body) ||
    body instanceof Blob ||
    body instanceof FormData ||
    body instanceof URLSearchParams ||
    body instanceof ArrayBuffer ||
    ArrayBuffer.isView(body)
  ) {
    return body;
  }

  return toUSVString(body);
}

function isEmptyFixedResponseBody(body) {
  if (typeof body === 'string') return body.length === 0;
  if (body instanceof ArrayBuffer) return emptyBodyIntrinsics.bufferLength.call(body) === 0;
  if (emptyBodyIntrinsics.isView(body)) {
    try {
      return emptyBodyIntrinsics.typedLength.call(body) === 0;
    } catch (error) {
      if (!(error instanceof bodyTypeError)) throw error;
      // A DataView's JS byteLength getter throws after detachment, while
      // the reference's native BufferSource conversion sees zero bytes.
      emptyBodyIntrinsics.viewBuffer.call(body); // native brand check
      try {
        return emptyBodyIntrinsics.viewLength.call(body) === 0;
      } catch (viewError) {
        if (viewError instanceof bodyTypeError) return true;
        throw viewError;
      }
    }
  }
  if (body instanceof Blob) return emptyBodyIntrinsics.blobSize.call(body) === 0;
  if (body instanceof URLSearchParams) return emptyBodyIntrinsics.paramsString.call(body) === '';
  return false;
}

// Bridge-only header extraction: one pass over the internal representation, no
// sort, no iterator objects, no forEach callback, no getSetCookie slice.
// Order is insertion order with set-cookie emitted last — the same observable
// sequence frozen by test_host_single_worker.mjs.
let bridgeLastHasContentLength = false;

function bridgePairsFromState(state) {
  if (nativeBagHasContentLength(state)) {
    bridgeLastHasContentLength = true;
  }
  return nativeBagBridgePairs(state);
}

export function bridgeHeaderPairs(headers) {
  bridgeLastHasContentLength = false;
  const state = getHeaderState(headers);
  if (state !== undefined) {
    return bridgePairsFromState(state);
  }
  const pairs = [];
  headers.forEach((value, name) => {
    if (name === 'content-length') {
      bridgeLastHasContentLength = true;
    }
    if (name !== 'set-cookie') {
      pairs.push([name, value]);
    }
  });
  for (const value of headers.getSetCookie()) {
    pairs.push(['set-cookie', value]);
  }
  return pairs;
}

function bridgeForeignResponseHeadersFlat(headers) {
  const flat = [];
  headers.forEach((value, name) => {
    if (name === 'content-length') {
      bridgeLastHasContentLength = true;
    }
    if (name !== 'set-cookie') {
      flat.push(name, value);
    }
  });
  for (const value of headers.getSetCookie()) {
    flat.push('set-cookie', value);
  }
  return flat;
}

export function bridgeResponseHeadersFlat(response) {
  bridgeLastHasContentLength = false;
  if (!objectHasOwn(response, 'headers')) {
    const bag = nativeResponseGetHeadersBag(response);
    if (bag !== null) {
      if (nativeBagHasContentLength(bag)) {
        bridgeLastHasContentLength = true;
      }
      return bag;
    }
  }
  const headers = response.headers;
  if (nativeBagIsOwned(headers)) {
    if (nativeBagHasContentLength(headers)) {
      bridgeLastHasContentLength = true;
    }
    return headers;
  }
  return bridgeForeignResponseHeadersFlat(headers);
}

export function bridgeResponseHeaders(response) {
  bridgeLastHasContentLength = false;
  if (!objectHasOwn(response, 'headers')) {
    const bag = nativeResponseGetHeadersBag(response);
    if (bag !== null) {
      return bridgePairsFromState(bag);
    }
  }
  return bridgeHeaderPairs(response.headers);
}

export function bridgeResponseHadContentLength() {
  return bridgeLastHasContentLength;
}

export function hasHeader(headers, normalizedName) {
  const state = getHeaderState(headers);
  if (state === undefined) {
    return headers.has(normalizedName);
  }
  return headerStateHas(state, normalizedName);
}

export function consumeFastResponseBody(response) {
  return nativeConsumeFastResponseBody(response);
}

export function getFastStreamResponseBody(response) {
  return nativeGetFastStreamResponseBody(response);
}

export function isNullFastResponseBody(response) {
  return nativeIsNullFastResponseBody(response);
}

function materializeFastBody(target, exposed) {
  return nativeHttpMaterializeBody(target, exposed);
}

function cloneBufferSource(body) {
  // The captured typed-array constructor copies bytes without consulting species.
  if (body instanceof bodyByteArray) return new bodyByteArray(body);
  const view =
    body instanceof bodyArrayBuffer
      ? new bodyByteArray(body)
      : new bodyByteArray(body.buffer, body.byteOffset, body.byteLength);
  return new bodyByteArray(view);
}

function initBodyFields(target, body, hState) {
  if (body === null || body === undefined) {
    nativeHttpSetBodyFields(target, body, true, 0, null, 0, null);
    return;
  }
  if (typeof body === 'string') {
    nativeHttpSetBodyFields(target, body, false, body.length === 0 ? 0 : -1, null, 1, body);
    if (hState !== null && !headerStateHas(hState, 'content-type')) {
      headerStateSetNormalized(hState, 'content-type', 'text/plain;charset=UTF-8');
    }
    return;
  }
  if (isStreamInstance(body)) {
    nativeHttpSetBodyFields(target, body, false, -1, body, 0, null);
    return;
  }
  if (
    body instanceof bodyByteArray ||
    body instanceof bodyArrayBuffer ||
    ArrayBuffer.isView(body)
  ) {
    const bytes = cloneBufferSource(body);
    // Only the new snapshot belongs to this body; do not retain the source,
    // which can be another Request or Response's still-owned buffer.
    nativeHttpSetBodyFields(target, null, false, bytes.byteLength, null, 2, bytes);
    return;
  }
  if (body instanceof Blob) {
    const stream = body.stream();
    nativeHttpSetBodyFields(target, body, false, body.size, stream, 0, null);
    if (body.type && hState !== null && !headerStateHas(hState, 'content-type')) {
      headerStateSetNormalized(hState, 'content-type', normalizeValueString(String(body.type)));
    }
    return;
  }
  if (body instanceof FormData) {
    const blob = getFormDataBlob(body);
    const stream = blob.stream();
    nativeHttpSetBodyFields(target, body, false, blob.size, stream, 0, null);
    if (hState !== null && !headerStateHas(hState, 'content-type')) {
      headerStateSetNormalized(hState, 'content-type', normalizeValueString(String(blob.type)));
    }
    return;
  }
  if (body instanceof URLSearchParams) {
    const encoded = textEncoderEncode.call(sharedTextEncoder, body.toString());
    nativeHttpSetBodyFields(target, body, false, encoded.byteLength, null, 2, encoded);
    if (hState !== null && !headerStateHas(hState, 'content-type')) {
      headerStateSetNormalized(
        hState,
        'content-type',
        'application/x-www-form-urlencoded;charset=UTF-8',
      );
    }
    return;
  }
  const str = String(body);
  nativeHttpSetBodyFields(target, body, false, -1, null, 1, str);
}

function initComplexBody(target, rawBody, hState) {
  initBodyFields(target, normalizeBody(rawBody), hState);
}

function isEmptyFixedResponseBodyNormalized(rawBody) {
  return isEmptyFixedResponseBody(normalizeBody(rawBody));
}

function consumeBodyGuard(target) {
  const status = nativeHttpConsumeGuard(target);
  if (status === 1) {
    return Promise.reject(new TypeError('Already read'));
  }
  if (status === 3) {
    return Promise.reject(new TypeError('Body is unusable: ReadableStream is locked'));
  }
  return null;
}

async function readAllChunksBytes(stream) {
  const reader = stream.getReader();
  const chunks = [];
  let totalLength = 0;

  while (true) {
    const { done, value } = await reader.read();
    if (done) break;
    if (
      typeof value !== 'object' ||
      value === null ||
      applyIntrinsic(typedArrayToStringTagGet, value, []) !== 'Uint8Array'
    ) {
      throw new bodyTypeError('ReadableStream chunk must be a Uint8Array');
    }
    const chunkLength = applyIntrinsic(emptyBodyIntrinsics.typedLength, value, []);
    chunks.push(value);
    totalLength += chunkLength;
  }

  // Full-span chunks can still be owned by the producer. A public body
  // consumer gets its own buffer even when the read yielded just one chunk.
  const result = new bodyByteArray(totalLength);
  let offset = 0;
  for (let i = 0; i < chunks.length; i++) {
    const chunk = chunks[i];
    applyIntrinsic(bodyByteSet, result, [chunk, offset]);
    offset += applyIntrinsic(emptyBodyIntrinsics.typedLength, chunk, []);
  }
  return result;
}

const urlEncodedUtf8Decoder = new TextDecoder('utf-8', { ignoreBOM: true });

function hexDigitValue(byte) {
  if (byte >= 0x30 && byte <= 0x39) return byte - 0x30;
  if (byte >= 0x41 && byte <= 0x46) return byte - 0x41 + 10;
  if (byte >= 0x61 && byte <= 0x66) return byte - 0x61 + 10;
  return -1;
}

function decodeUrlEncodedComponentBytes(bytes, start, end) {
  const len = end - start;
  if (len === 0) return '';
  const out = new bodyByteArray(len);
  let write = 0;
  for (let i = start; i < end; i++) {
    const b = bytes[i];
    if (b === 0x2b) {
      out[write++] = 0x20;
    } else if (b === 0x25 && i + 2 < end) {
      const hi = hexDigitValue(bytes[i + 1]);
      const lo = hexDigitValue(bytes[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out[write++] = (hi << 4) | lo;
        i += 2;
      } else {
        out[write++] = 0x25;
      }
    } else {
      out[write++] = b;
    }
  }
  const view = write === len ? out : u8Subarray.call(out, 0, write);
  return textDecoderDecode.call(urlEncodedUtf8Decoder, view);
}

// WHATWG URL §5.1 application/x-www-form-urlencoded byte parser.
function decodeUrlEncodedFormData(bytes) {
  const form = new FormData();
  const total = applyIntrinsic(emptyBodyIntrinsics.typedLength, bytes, []);
  if (total === 0) return form;
  let segStart = 0;
  for (let i = 0; i <= total; i++) {
    if (i === total || bytes[i] === 0x26) {
      if (i > segStart) {
        let eq = -1;
        for (let j = segStart; j < i; j++) {
          if (bytes[j] === 0x3d) {
            eq = j;
            break;
          }
        }
        const name =
          eq < 0
            ? decodeUrlEncodedComponentBytes(bytes, segStart, i)
            : decodeUrlEncodedComponentBytes(bytes, segStart, eq);
        const value = eq < 0 ? '' : decodeUrlEncodedComponentBytes(bytes, eq + 1, i);
        form.append(name, value);
      }
      segStart = i + 1;
    }
  }
  return form;
}

function consumeBytes(target) {
  const stream = materializeFastBody(target, true);
  const rejected = consumeBodyGuard(target);
  if (rejected !== null) return rejected;
  if (!stream) return Promise.resolve(new bodyByteArray(0));
  return readAllChunksBytes(stream);
}

function consumeArrayBuffer(target) {
  const stream = materializeFastBody(target, true);
  const rejected = consumeBodyGuard(target);
  if (rejected !== null) return rejected;
  if (!stream) return Promise.resolve(new bodyArrayBuffer(0));
  return readAllChunksBytes(stream).then((bytes) => applyIntrinsic(bodyBytesBuffer, bytes, []));
}

function consumeBlob(target) {
  const stream = materializeFastBody(target, true);
  const rejected = consumeBodyGuard(target);
  if (rejected !== null) return rejected;
  const contentType = target.headers.get('content-type') ?? '';
  if (!stream) return Promise.resolve(new Blob([], { type: contentType }));
  return readAllChunksBytes(stream).then((bytes) => new Blob([bytes], { type: contentType }));
}

function consumeText(target) {
  const stream = materializeFastBody(target, true);
  const rejected = consumeBodyGuard(target);
  if (rejected !== null) return rejected;
  if (!stream) return Promise.resolve('');
  return readAllChunksBytes(stream).then((bytes) =>
    textDecoderDecode.call(sharedTextDecoder, bytes),
  );
}

function consumeJson(target) {
  return consumeText(target).then(JSON.parse);
}

function consumeFormData(target) {
  materializeFastBody(target, true);
  const contentType = target.headers.get('content-type') || '';
  if (/^multipart\/form-data/i.test(contentType.trim())) {
    return parseMultipartFormData(target);
  }
  if (!/^application\/x-www-form-urlencoded(?:\s*;|$)/i.test(contentType)) {
    return consumeText(target).then(() => {
      throw new TypeError(
        'Content-Type was not multipart/form-data or application/x-www-form-urlencoded',
      );
    });
  }
  return consumeBytes(target).then(decodeUrlEncodedFormData);
}

function toNativeHeaderEntries(init) {
  const headers = init instanceof Headers ? init : new Headers(init);
  const entries = sortedEntries(headers).filter(([name]) => name !== 'set-cookie');

  for (const value of headers.getSetCookie()) {
    entries.push(['set-cookie', value]);
  }
  return entries;
}

const redirectValueError =
  'Invalid redirect value, must be one of "follow" or "manual" ("error" won\'t be implemented since it does not make sense at the edge; use "manual" and check the response status code).';
function normalizeRedirect(value) {
  if (value === undefined) return undefined;
  if (typeof value === 'symbol') {
    throw new bodyTypeError('Cannot convert a Symbol value to a string');
  }
  const redirect = `${value}`;
  if (redirect !== 'follow' && redirect !== 'manual') throw new bodyTypeError(redirectValueError);
  return redirect;
}

function normalizeRequestCache(value) {
  const s = toDOMString(value);
  if (
    s !== 'default' &&
    s !== 'no-store' &&
    s !== 'reload' &&
    s !== 'no-cache' &&
    s !== 'force-cache' &&
    s !== 'only-if-cached'
  ) {
    throw new bodyTypeError(`Invalid Request cache value: ${s}`);
  }
  return s;
}

function normalizeRequestCredentials(value) {
  const s = toDOMString(value);
  if (s !== 'omit' && s !== 'same-origin' && s !== 'include') {
    throw new bodyTypeError(`Invalid Request credentials value: ${s}`);
  }
  return s;
}

function normalizeRequestDuplex(value) {
  const s = toDOMString(value);
  if (s !== 'half') {
    throw new bodyTypeError(`Invalid Request duplex value: ${s}`);
  }
  return s;
}

function normalizeRequestMode(value) {
  const s = toDOMString(value);
  if (s !== 'navigate' && s !== 'same-origin' && s !== 'no-cors' && s !== 'cors') {
    throw new bodyTypeError(`Invalid Request mode value: ${s}`);
  }
  return s;
}

function normalizeRequestPriority(value) {
  const s = toDOMString(value);
  if (s !== 'high' && s !== 'low' && s !== 'auto') {
    throw new bodyTypeError(`Invalid Request priority value: ${s}`);
  }
  return s;
}

function normalizeReferrerPolicy(value) {
  const s = toDOMString(value);
  if (
    s !== '' &&
    s !== 'no-referrer' &&
    s !== 'no-referrer-when-downgrade' &&
    s !== 'same-origin' &&
    s !== 'origin' &&
    s !== 'strict-origin' &&
    s !== 'origin-when-cross-origin' &&
    s !== 'strict-origin-when-cross-origin' &&
    s !== 'unsafe-url'
  ) {
    throw new bodyTypeError(`Invalid Request referrerPolicy value: ${s}`);
  }
  return s;
}

function normalizeRequestSignal(value) {
  if (value === null) return null;
  if (!(value instanceof IntrinsicAbortSignal)) {
    throw new bodyTypeError(
      "Failed to construct 'Request': member signal is not of type AbortSignal.",
    );
  }
  return value;
}

const requestInitDictionaryMembers = [
  'body',
  'cache',
  'credentials',
  'duplex',
  'headers',
  'integrity',
  'keepalive',
  'method',
  'mode',
  'priority',
  'redirect',
  'referrer',
  'referrerPolicy',
  'signal',
  'window',
];

function normalizeRequestInit(init) {
  if (init === undefined || init === null) {
    return {};
  }
  if (!isObjectValue(init)) {
    throw new bodyTypeError(
      "Failed to construct 'Request': The provided value is not of type 'RequestInit'.",
    );
  }
  // Web IDL dictionary conversion reads and converts every member in
  // lexicographical order before advancing to the next member, regardless of
  // enumerability or prototype inheritance, invoking any getter at most once.
  const normalized = {};
  for (let i = 0; i < requestInitDictionaryMembers.length; i++) {
    const key = requestInitDictionaryMembers[i];
    const value = init[key];
    if (value === undefined) {
      continue;
    }
    if (key === 'body') {
      normalized.body = normalizeBody(value);
    } else if (key === 'cache') {
      normalized.cache = normalizeRequestCache(value);
    } else if (key === 'credentials') {
      normalized.credentials = normalizeRequestCredentials(value);
    } else if (key === 'duplex') {
      normalized.duplex = normalizeRequestDuplex(value);
    } else if (key === 'headers') {
      normalized.headers = convertHeadersInit(value);
    } else if (key === 'integrity') {
      normalized.integrity = toDOMString(value);
    } else if (key === 'keepalive') {
      normalized.keepalive = Boolean(value);
    } else if (key === 'method') {
      normalized.method = toByteString(toDOMString(value));
    } else if (key === 'mode') {
      normalized.mode = normalizeRequestMode(value);
    } else if (key === 'priority') {
      normalized.priority = normalizeRequestPriority(value);
    } else if (key === 'redirect') {
      normalized.redirect = normalizeRedirect(value);
    } else if (key === 'referrer') {
      normalized.referrer = toUSVString(value);
    } else if (key === 'referrerPolicy') {
      normalized.referrerPolicy = normalizeReferrerPolicy(value);
    } else if (key === 'signal') {
      normalized.signal = normalizeRequestSignal(value);
    } else {
      normalized[key] = value;
    }
  }
  return normalized;
}

function isValidHttpToken(str) {
  if (typeof str !== 'string' || str.length === 0) return false;
  for (let i = 0; i < str.length; i++) {
    const code = strCharCodeAt.call(str, i);
    if (code >= 128 || HEADER_NAME_TABLE[code] === 0) {
      return false;
    }
  }
  return true;
}

function normalizeMethod(method, rejectForbidden = true) {
  if (!isValidHttpToken(method)) {
    throw new bodyTypeError(`Invalid HTTP method: ${method}`);
  }
  if (
    method === 'GET' ||
    method === 'POST' ||
    method === 'HEAD' ||
    method === 'PUT' ||
    method === 'DELETE' ||
    method === 'OPTIONS'
  ) {
    return method;
  }
  const upcased = strToUpperCase.call(method);
  if (rejectForbidden && (upcased === 'CONNECT' || upcased === 'TRACE' || upcased === 'TRACK')) {
    throw new bodyTypeError(`Forbidden HTTP method: ${method}`);
  }
  if (
    upcased === 'GET' ||
    upcased === 'POST' ||
    upcased === 'HEAD' ||
    upcased === 'PUT' ||
    upcased === 'DELETE' ||
    upcased === 'OPTIONS'
  ) {
    return upcased;
  }
  return method;
}

function createDependentSignal(sourceSignal) {
  if (sourceSignal === null || sourceSignal === undefined) {
    return null;
  }
  return applyIntrinsic(abortSignalAny, IntrinsicAbortSignal, [[sourceSignal]]);
}

function isNullBodyStatus(status) {
  return status === 101 || status === 204 || status === 205 || status === 304;
}

function bodyLimitError(kind, limit) {
  return new TypeError(`fetch ${kind} body exceeded configured limit of ${limit} bytes`);
}

function bodyChunkSize(chunk) {
  if (typeof chunk === 'string') {
    return textEncoderEncode.call(sharedTextEncoder, chunk).byteLength;
  }
  if (chunk instanceof ArrayBuffer) {
    return chunk.byteLength;
  }
  if (ArrayBuffer.isView(chunk)) {
    return chunk.byteLength;
  }
  throw new TypeError('Fetch body stream chunk must be bytes');
}

function knownBodySize(body) {
  if (body === undefined || body === null) {
    return 0;
  }
  if (typeof body === 'string') {
    return textEncoderEncode.call(sharedTextEncoder, body).byteLength;
  }
  if (body instanceof Blob) {
    return body.size;
  }
  if (body instanceof URLSearchParams) {
    return textEncoderEncode.call(sharedTextEncoder, String(body)).byteLength;
  }
  if (body instanceof ArrayBuffer) {
    return body.byteLength;
  }
  if (ArrayBuffer.isView(body)) {
    return body.byteLength;
  }
  return null;
}

function rejectedBodyStream(stream, error) {
  const channel = isFetchChannelStream(stream);
  const source = channel
    ? {
        type: 'bytes',
        start(controller) {
          Promise.resolve(stream.cancel(error)).catch(() => {});
          controller.error(error);
        },
      }
    : {
        start(controller) {
          Promise.resolve(stream.cancel(error)).catch(() => {});
          controller.error(error);
        },
      };
  const StreamCtor = intrinsicReadableStreamCtor || loadStreamGlobal('ReadableStream');
  const rejected = new StreamCtor(source);
  // A configured limit errors the native body without changing its reader
  // interface or losing the request context carried by the original stream.
  return channel ? inheritFetchChannelStream(stream, rejected) : rejected;
}

function limitedBodyStream(stream, limit, kind, state = undefined) {
  const reader = stream.getReader();
  let total = 0;
  let finished = false;
  const source = {
    async pull(controller) {
      const result = await reader.read();
      if (result.done) {
        finished = true;
        reader.releaseLock();
        controller.close();
        controller.byobRequest?.respond(0);
        return;
      }

      total += bodyChunkSize(result.value);
      if (total > limit) {
        const error = bodyLimitError(kind, limit);
        if (state !== undefined) {
          state.error = error;
        }
        finished = true;
        try {
          await reader.cancel(error);
        } catch {
          // The configured limit remains the observable failure.
        }
        reader.releaseLock();
        controller.error(error);
        return;
      }
      controller.enqueue(result.value);
    },
    async cancel(reason) {
      if (finished) {
        return;
      }
      finished = true;
      try {
        await reader.cancel(reason);
      } finally {
        reader.releaseLock();
      }
    },
  };
  if (kind === 'response' && isFetchChannelStream(stream)) {
    source.type = 'bytes';
  }
  const StreamCtor = intrinsicReadableStreamCtor || loadStreamGlobal('ReadableStream');
  const limited = new StreamCtor(source);
  return kind === 'response' ? inheritFetchChannelStream(stream, limited) : limited;
}

function limitedNativeRequest(input, init, limit) {
  if (init !== undefined && init !== null && hasOwn.call(init, 'body')) {
    const size = knownBodySize(init.body);
    if (size !== null && size > limit) {
      throw bodyLimitError('request', limit);
    }
    if (size !== null) {
      return { input, init, state: null };
    }
  }

  const request = new NativeRequest(input, init);
  if (request.body === null) {
    return { input, init, state: null };
  }
  const state = { error: null };
  return {
    input: new NativeRequest(request, {
      body: limitedBodyStream(request.body, limit, 'request', state),
      duplex: 'half',
    }),
    init: undefined,
    state,
  };
}

function limitedResponseBody(response, limit, sourceBody = response.body) {
  if (sourceBody === null) {
    return null;
  }
  const contentLength = response.headers.get('content-length');
  const ordinary = isOrdinaryFetchBody(sourceBody);
  const encodedGzip =
    (ordinary || isFetchChannelStream(sourceBody)) &&
    strToLowerCase.call(response.headers.get('content-encoding') ?? '') === 'gzip';
  if (
    !encodedGzip &&
    contentLength !== null &&
    /^[0-9]+$/.test(contentLength) &&
    Number(contentLength) > limit
  ) {
    return rejectedBodyStream(sourceBody, bodyLimitError('response', limit));
  }
  // Ordinary native bodies count decoded producer bytes directly, retaining
  // their native reader and demand geometry under an enabled limit.
  if (ordinary) return sourceBody;
  return limitedBodyStream(sourceBody, limit, 'response');
}

function normalizeRequestReferrer(raw) {
  const str = String(raw);
  if (str === '') {
    return '';
  }
  if (str === 'about:client') {
    return 'about:client';
  }
  let parsed;
  try {
    parsed = new URL(str);
  } catch {
    throw new bodyTypeError(`Invalid Request referrer: ${str}`);
  }
  if (parsed.protocol === 'about:' && parsed.href === 'about:client') {
    return 'about:client';
  }
  if (parsed.protocol !== 'http:' && parsed.protocol !== 'https:') {
    throw new bodyTypeError(`Unsupported Request referrer protocol: ${parsed.protocol}`);
  }
  return parsed.href;
}

const nullSourceBodyRequests = new WeakSet();
const cloneInitMetadata = new WeakMap();

function createProxyReadableStream(originalStream) {
  // Streams standard "create a proxy" (REQ-14..REQ-18): pipe the source stream
  // through a fresh identity TransformStream using the captured intrinsic
  // pipeThrough algorithm. This acquires the reader internally (without calling
  // subclass getReader()), synchronously sets _disturbed = true on originalStream,
  // locks originalStream immediately, and releases its reader when EOF, error,
  // or cancellation finalizes.
  const empty = objectCreate(null);
  const transform = new intrinsicTransformStreamCtor(empty, empty, empty);
  const pair = objectCreate(null);
  pair.readable = applyIntrinsic(intrinsicTransformReadableGetter, transform, []);
  pair.writable = applyIntrinsic(intrinsicTransformWritableGetter, transform, []);
  return applyIntrinsic(intrinsicReadableStreamPipeThrough, originalStream, [pair, empty]);
}

function requestCtorSlow(req, input, init) {
  const normalizedInput = normalizeRequestInfo(input);
  const options = normalizeRequestInit(init);

  const isRuntimeReq = normalizedInput instanceof Request;
  const isNativeReq = !isRuntimeReq && normalizedInput instanceof NativeRequest;
  const isRequestInput = isRuntimeReq || isNativeReq;

  let url;
  let credentials;
  let redirect;
  let method;
  let mode;
  let signal = null;
  let hasExplicitSignal = false;
  let referrer = 'about:client';
  let cache = 'default';
  let keepalive = false;
  let referrerPolicy = '';
  let integrity = '';
  let body = options.body;
  const bodyFromOptions = body !== undefined && body !== null;

  if (isRequestInput) {
    url = normalizedInput.url;
    credentials = normalizedInput.credentials;
    redirect = normalizedInput.redirect;
    method = normalizedInput.method;
    mode = normalizedInput.mode;
    if (typeof normalizedInput.referrer === 'string') {
      referrer = normalizedInput.referrer;
    }
    if (typeof normalizedInput.cache === 'string') {
      cache = normalizedInput.cache;
    }
    if (typeof normalizedInput.keepalive === 'boolean') {
      keepalive = normalizedInput.keepalive;
    }
    if (typeof normalizedInput.referrerPolicy === 'string') {
      referrerPolicy = normalizedInput.referrerPolicy;
    }
    if (typeof normalizedInput.integrity === 'string') {
      integrity = normalizedInput.integrity;
    }
  } else {
    url = String(normalizedInput);
  }

  credentials = options.credentials || credentials || 'same-origin';
  redirect = options.redirect || redirect || 'follow';
  const rawMethod = options.method !== undefined ? options.method : method || 'GET';
  method = normalizeMethod(rawMethod, true);
  mode = options.mode || mode || 'cors';
  if (options.cache !== undefined) {
    cache = options.cache;
  }
  if (options.keepalive !== undefined) {
    keepalive = options.keepalive;
  }
  if (options.referrerPolicy !== undefined) {
    referrerPolicy = options.referrerPolicy;
  }
  if (options.integrity !== undefined) {
    integrity = options.integrity;
  }
  if (options.referrer !== undefined) {
    referrer = normalizeRequestReferrer(options.referrer);
  }

  // Fetch §5.4: cache "only-if-cached" requires mode "same-origin".
  if (cache === 'only-if-cached' && mode !== 'same-origin') {
    throw new bodyTypeError("'only-if-cached' can be set only with 'same-origin' mode");
  }

  // Fetch §5.4: mode "no-cors" restricts methods to GET, HEAD, POST.
  if (mode === 'no-cors' && method !== 'GET' && method !== 'HEAD' && method !== 'POST') {
    throw new bodyTypeError(`Unsupported method '${method}' for 'no-cors' Request`);
  }

  // Determine source body presence WITHOUT consuming or materializing it.
  const sourceHasBody =
    !bodyFromOptions &&
    (isRuntimeReq
      ? nativeHttpHasBody(normalizedInput)
      : isNativeReq && normalizedInput.body !== null);

  // Validate GET/HEAD body restriction BEFORE consuming any source Request.
  if ((method === 'GET' || method === 'HEAD') && (bodyFromOptions || sourceHasBody)) {
    throw new TypeError('Body not allowed for GET or HEAD requests');
  }
  // Fetch §5.4: track whether a body's source is null (explicit ReadableStream or inherited
  // from a Request whose body source is null). Materializing a fixed body (string, Blob,
  // typed array, FormData, URLSearchParams) via `.body` does NOT turn its source into null.
  // Internal clone metadata is scoped to the exact private cloneInit object via WeakMap so
  // reentrant Request construction from subclass getters (REQ-13) cannot observe it.
  const isInternalClone = init !== null && typeof init === 'object' && cloneInitMetadata.has(init);
  const internalCloneNullSource = isInternalClone ? cloneInitMetadata.get(init) : false;
  if (isInternalClone) {
    cloneInitMetadata.delete(init);
  }
  const bodyFromOptionsIsStream = !isInternalClone && bodyFromOptions && isStreamInstance(body);
  const sourceBodyHasNullSource = isInternalClone
    ? internalCloneNullSource
    : !bodyFromOptions &&
      sourceHasBody &&
      (isRuntimeReq
        ? nullSourceBodyRequests.has(normalizedInput)
        : isNativeReq && isStreamInstance(normalizedInput.body));
  const resultingBodyHasNullSource = bodyFromOptionsIsStream || sourceBodyHasNullSource;

  // Fetch §5.4 step 44 (REQ-09 / REQ-11): keepalive rejects an explicit ReadableStream init body,
  // while inheriting an existing unread Request body transfers through the proxy/copy path.
  if (bodyFromOptionsIsStream && keepalive) {
    throw new bodyTypeError(
      'Cannot construct a Request with a ReadableStream body and keepalive: true',
    );
  }
  // Fetch §5.4 step 46.1: an explicit ReadableStream init body requires duplex: "half".
  if (bodyFromOptionsIsStream && options.duplex !== 'half') {
    throw new TypeError('ReadableStream body requires duplex: "half" option');
  }
  // Fetch §5.4 step 46.2 (REQ-10 / REQ-12): a body whose source is null requires cors or same-origin.
  if (resultingBodyHasNullSource && mode !== 'cors' && mode !== 'same-origin') {
    throw new bodyTypeError(
      `Cannot construct a Request with a ReadableStream body in '${mode}' mode`,
    );
  }
  if (!bodyFromOptions && isRequestInput) {
    if (normalizedInput.bodyUsed) {
      throw new TypeError('Already read');
    }
    if (isRuntimeReq && nativeHttpIsBodyLocked(normalizedInput)) {
      throw new TypeError('Body is unusable: ReadableStream is locked');
    }
  }

  // Build headers with appropriate Fetch guard (request-no-cors when mode === 'no-cors').
  let headers;
  const isNoCors = mode === 'no-cors';
  if (isNoCors) {
    const state = createHeaderState();
    nativeBagSetGuard(state, HEADER_GUARD_REQUEST_NO_CORS);
    if (options.headers !== undefined) {
      fillHeaderStateFromConverted(state, options.headers);
    } else if (isRequestInput) {
      const srcState = getHeaderState(normalizedInput.headers);
      if (srcState !== undefined) {
        nativeBagCopyInto(state, srcState);
      } else {
        initHeadersIntoState(state, normalizedInput.headers);
      }
    }
    headers = nativeBagWrapHeaders(state);
  } else if (options.headers !== undefined) {
    headers = materializeHeadersFromConverted(options.headers);
  } else if (isRequestInput) {
    headers = new Headers(normalizedInput.headers);
  } else {
    headers = createEmptyHeaders();
  }

  // Resolve signal and wrap in a distinct dependent AbortSignal.
  if (hasOwn.call(options, 'signal')) {
    hasExplicitSignal = true;
    signal = options.signal; // may be null (explicitly disconnects) or AbortSignal
  } else if (isRequestInput) {
    signal = normalizedInput.signal;
    hasExplicitSignal = signal !== null && signal !== undefined;
  }
  const dependentSignal = hasExplicitSignal ? createDependentSignal(signal) : null;

  // All validations succeeded: NOW transfer the unread body from source Request if needed.
  if (!bodyFromOptions && sourceHasBody) {
    // Fetch §5.4 + Streams create-a-proxy (REQ-14..REQ-18): materialize any lazy
    // inline body onto the source Request first, then proxy its stream through an
    // identity TransformStream so the source body is synchronously locked and
    // disturbed, unlocks once transfer settles, and can never be read twice.
    const originalStream = isRuntimeReq
      ? materializeFastBody(normalizedInput, true)
      : normalizedInput.body;
    body =
      originalStream instanceof intrinsicReadableStreamCtor
        ? createProxyReadableStream(originalStream)
        : originalStream;
    if (isRuntimeReq) {
      nativeHttpMarkBodyUsed(normalizedInput);
    } else {
      normalizedInput.bodyUsed = true;
    }
  }

  nativeRequestPopulate(
    req,
    url,
    method,
    credentials,
    redirect,
    mode,
    headers,
    dependentSignal,
    referrer,
    cache,
    keepalive,
    referrerPolicy,
    integrity,
  );
  const hState = getHeaderState(headers) ?? null;
  initBodyFields(req, body === undefined ? null : body, hState);
  if (resultingBodyHasNullSource) {
    nullSourceBodyRequests.add(req);
  }
}

class RequestProtoHolder {
  arrayBuffer() {
    return consumeArrayBuffer(this);
  }

  blob() {
    return consumeBlob(this);
  }

  bytes() {
    return consumeBytes(this);
  }

  formData() {
    return consumeFormData(this);
  }

  json() {
    return consumeJson(this);
  }

  text() {
    return consumeText(this);
  }

  clone() {
    if (this.bodyUsed) {
      throw new TypeError('Already read');
    }
    const info = nativeHttpGetCloneBodyInfo(this);
    const fastKind = info[0];
    const fastData = info[1];
    const bodyStream = info[2];
    let body2 = null;
    if (fastKind !== 0) {
      // Request construction snapshots fixed bytes exactly once.
      body2 = fastData;
    } else if (bodyStream !== null) {
      if (bodyStream.locked) {
        throw new bodyTypeError('This ReadableStream is currently locked to a reader');
      }
      if (isStreamInstance(bodyStream)) {
        const [body1, teeBody] = bodyStream.tee();
        nativeHttpSetTeeStream(this, body1);
        body2 = teeBody;
      } else {
        body2 = bodyStream;
      }
    }
    const clonedUrl = this.url;
    const cloneInit = {
      body: body2,
      cache: this.cache,
      credentials: this.credentials,
      duplex: isStreamInstance(body2) ? 'half' : undefined,
      headers: new Headers(this.headers),
      integrity: this.integrity,
      keepalive: this.keepalive,
      method: this.method,
      mode: this.mode ?? undefined,
      redirect: this.redirect,
      referrer: this.referrer,
      referrerPolicy: this.referrerPolicy,
      signal: this.signal,
    };
    cloneInitMetadata.set(cloneInit, nullSourceBodyRequests.has(this));
    return new Request(clonedUrl, cloneInit);
  }
}

function validateIncomingHeaderPairs(rawPairs) {
  if (rawPairs === undefined || rawPairs === null) return;
  for (let i = 0; i < rawPairs.length; i += 2) {
    const rawName = rawPairs[i];
    const name = typeof rawName === 'string' ? rawName : headerMutationString(rawName);
    normalizeNameString(name);
    const rawValue = rawPairs[i + 1];
    const value = typeof rawValue === 'string' ? rawValue : headerMutationString(rawValue);
    normalizeValueString(value);
  }
}

export function createIncomingRequest(
  url,
  method,
  headerEntries,
  body,
  hasBody,
  abortState,
  canonicalHeaders = false,
) {
  if (!canonicalHeaders) {
    validateIncomingHeaderPairs(headerEntries);
  }
  return nativeCreateIncomingRequest(
    url,
    method,
    headerEntries,
    hasBody ? body : null,
    hasBody,
    abortState,
    canonicalHeaders,
  );
}

/*
 * Shared byte-level multipart/form-data parser used by both Request and
 * Response. Must consume the body via arrayBuffer() (which sets bodyUsed)
 * rather than reading the body stream directly.
 */
const crlfBytes = new Uint8Array([0x0d, 0x0a]);
const doubleCrlfBytes = new Uint8Array([0x0d, 0x0a, 0x0d, 0x0a]);

function extractBoundary(contentType) {
  const match = /boundary\s*=\s*(?:"([^"]+)"|'([^']+)'|([^;]+))/i.exec(contentType);
  if (!match) {
    throw new TypeError('multipart/form-data missing boundary');
  }
  return match[1] || match[2] || match[3];
}

function buildDelimiter(boundary) {
  return textEncoderEncode.call(sharedTextEncoder, `--${boundary}`);
}

function isCrlfBefore(bytes, index) {
  return (
    index >= crlfBytes.byteLength &&
    bytes[index - 2] === crlfBytes[0] &&
    bytes[index - 1] === crlfBytes[1]
  );
}

async function parseMultipartFormData(request) {
  const contentType = request.headers.get('content-type');
  const boundary = extractBoundary(contentType);
  const delimiter = buildDelimiter(boundary);

  const bytes = await consumeBytes(request);

  const form = new FormData();
  let offset = 0;
  let sawClosingDelimiter = false;

  while (offset < bytes.byteLength) {
    const delimiterIndex = indexOfBytes(bytes, delimiter, offset);
    if (delimiterIndex < 0) {
      break;
    }
    if (delimiterIndex !== 0 && !isCrlfBefore(bytes, delimiterIndex)) {
      offset = delimiterIndex + delimiter.byteLength;
      continue;
    }
    offset = delimiterIndex + delimiter.byteLength;

    if (offset + 1 < bytes.byteLength && bytes[offset] === 0x2d && bytes[offset + 1] === 0x2d) {
      sawClosingDelimiter = true;
      break;
    }

    if (
      offset + crlfBytes.byteLength <= bytes.byteLength &&
      bytes[offset] === crlfBytes[0] &&
      bytes[offset + 1] === crlfBytes[1]
    ) {
      offset += crlfBytes.byteLength;
    }

    const headerEndIndex = indexOfBytes(bytes, doubleCrlfBytes, offset);
    if (headerEndIndex < 0) {
      break;
    }

    const headerBytes = u8Subarray.call(bytes, offset, headerEndIndex);
    const headerText = textDecoderDecode.call(sharedTextDecoder, headerBytes);
    const partHeaders = parsePartHeaders(headerText);

    offset = headerEndIndex + doubleCrlfBytes.byteLength;

    let nextDelimiterIndex = -1;
    let bodyEnd = bytes.byteLength;
    let searchOffset = offset;
    while (searchOffset < bytes.byteLength) {
      const candidateIndex = indexOfBytes(bytes, delimiter, searchOffset);
      if (candidateIndex < 0) {
        break;
      }
      if (candidateIndex === 0 || isCrlfBefore(bytes, candidateIndex)) {
        nextDelimiterIndex = candidateIndex;
        break;
      }
      searchOffset = candidateIndex + delimiter.byteLength;
    }

    if (nextDelimiterIndex >= 0) {
      bodyEnd = nextDelimiterIndex;
      if (isCrlfBefore(bytes, bodyEnd)) {
        bodyEnd -= crlfBytes.byteLength;
      }
    }

    const partBody = u8Subarray.call(bytes, offset, bodyEnd);

    const disposition = partHeaders['content-disposition'] || '';
    const nameMatch = /name="([^"]*)"/.exec(disposition);
    const filenameMatch = /filename="([^"]*)"/.exec(disposition);
    const fieldName = nameMatch ? nameMatch[1] : '';

    if (filenameMatch) {
      const filename = filenameMatch[1];
      const partContentType = partHeaders['content-type'] || 'application/octet-stream';
      const file = new File([u8Slice.call(partBody)], filename, {
        type: partContentType,
      });
      form.append(fieldName, file);
    } else {
      const value = textDecoderDecode.call(sharedTextDecoder, partBody);
      form.append(fieldName, value);
    }

    offset = nextDelimiterIndex >= 0 ? nextDelimiterIndex : bytes.byteLength;
  }

  if (!sawClosingDelimiter) {
    throw new TypeError('Failed to parse multipart/form-data body');
  }

  return form;
}

function indexOfBytes(haystack, needle, start) {
  const limit = haystack.byteLength - needle.byteLength;
  for (let i = start; i <= limit; i++) {
    let match = true;
    for (let j = 0; j < needle.byteLength; j++) {
      if (haystack[i + j] !== needle[j]) {
        match = false;
        break;
      }
    }
    if (match) {
      return i;
    }
  }
  return -1;
}

function parsePartHeaders(text) {
  const headers = {};
  const lines = text.split('\r\n');
  let currentName = '';
  for (const line of lines) {
    if (line.startsWith(' ') || line.startsWith('\t')) {
      if (currentName) {
        headers[currentName] += ` ${line.trim()}`;
      }
    } else {
      const colonIndex = line.indexOf(':');
      if (colonIndex > 0) {
        currentName = line.substring(0, colonIndex).trim().toLowerCase();
        headers[currentName] = line.substring(colonIndex + 1).trim();
      }
    }
  }
  return headers;
}

class ResponseProtoHolder {
  arrayBuffer() {
    return consumeArrayBuffer(this);
  }

  blob() {
    return consumeBlob(this);
  }

  bytes() {
    return consumeBytes(this);
  }

  formData() {
    return consumeFormData(this);
  }

  json() {
    return consumeJson(this);
  }

  text() {
    return consumeText(this);
  }

  clone() {
    if (getResponseWebSocket(this)) {
      throw new TypeError('Cannot clone a response to a WebSocket handshake.');
    }
    if (this.type === 'error') {
      const privState = !objectHasOwn(this, 'headers') ? nativeResponseGetHeadersBag(this) : null;
      const srcState = privState !== null ? privState : getHeaderState(this.headers);
      let clonedState;
      if (srcState !== undefined && srcState !== null) {
        clonedState = cloneHeaderState(srcState);
      } else {
        clonedState = createHeaderState();
        initHeadersIntoState(clonedState, this.headers);
      }
      nativeBagMarkImmutable(clonedState);
      return nativeResponseCreate(
        1,
        this.status,
        this.ok,
        this.statusText,
        clonedState,
        this.url,
        this.redirected,
        true,
        null,
        0,
        null,
        0,
        null,
      );
    }
    if (this.bodyUsed) {
      throw new bodyTypeError('Already read');
    }
    const info = nativeHttpGetCloneBodyInfo(this);
    const fastKind = info[0];
    const fastData = info[1];
    const bodyStream = info[2];
    let body2 = null;
    if (fastKind !== 0) {
      // Response construction snapshots fixed bytes exactly once.
      body2 = fastData;
    } else if (bodyStream !== null) {
      if (bodyStream.locked) {
        throw new bodyTypeError('This ReadableStream is currently locked to a reader,');
      }
      if (isStreamInstance(bodyStream)) {
        const [body1, teeBody] = bodyStream.tee();
        nativeHttpSetTeeStream(this, body1);
        body2 = teeBody;
      } else {
        body2 = bodyStream;
      }
    }
    const cloned = new Response(body2, {
      status: this.status,
      statusText: this.statusText,
      headers: this.headers,
    });
    nativeResponseSetMeta(cloned, this.url, this.redirected, this.type, this.ok);
    const privState = nativeResponseGetHeadersBag(this);
    const hState = privState !== null ? privState : getHeaderState(this.headers);
    if (hState !== undefined && hState !== null && nativeBagIsImmutable(hState)) {
      finishFetchedResponse(cloned, this.url, this.redirected);
      const afterInfo = nativeHttpGetCloneBodyInfo(this);
      if (afterInfo[2] !== null) weakSetAdd.call(ordinaryFetchStreams, afterInfo[2]);
    }
    return cloned;
  }
}

const [Request, Response] = nativeInstallFetchRuntime(
  RequestProtoHolder.prototype,
  ResponseProtoHolder.prototype,
  [
    requestCtorSlow,
    initComplexBody,
    isWebSocketEndpoint,
    setResponseWebSocket,
    isEmptyFixedResponseBodyNormalized,
    createSignalFromState,
    createFallbackFastBodyStream,
    createFallbackConsumedFastBodyStream,
    convertHeadersInit,
    fillHeaderStateFromConverted,
  ],
);

Object.defineProperties(Response, {
  error: {
    configurable: true,
    writable: true,
    value: function error() {
      const hState = createHeaderState();
      nativeBagMarkImmutable(hState);
      return nativeResponseCreate(1, 0, false, '', hState, '', false, true, null, 0, null, 0, null);
    },
  },
  json: {
    configurable: true,
    writable: true,
    value: function json(data, init = undefined) {
      // 1. Web IDL argument conversion for ResponseInit runs BEFORE the method
      //    body serializes `data` via JSON.stringify().
      let convertedHeaders = undefined;
      let initStatus = undefined;
      let initStatusText = undefined;
      let initWebSocket = undefined;
      const hasInit = init !== undefined && init !== null;
      if (hasInit) {
        if (!isObjectValue(init)) {
          throw new bodyTypeError(
            "Failed to execute 'json' on 'Response': parameter 2 is not of type 'ResponseInit'.",
          );
        }
        const rawHeaders = init.headers;
        if (rawHeaders !== undefined) {
          convertedHeaders = convertHeadersInit(rawHeaders);
        }
        const rawStatus = init.status;
        if (rawStatus !== undefined) {
          if (typeof rawStatus === 'symbol') {
            throw new bodyTypeError('Cannot convert a Symbol value to a number');
          }
          initStatus = (+rawStatus >>> 0) & 0xffff;
        }
        const rawStatusText = init.statusText;
        if (rawStatusText !== undefined) {
          initStatusText = toByteString(toDOMString(rawStatusText));
        }
        initWebSocket = init.webSocket;
      }

      // 2. Serialize `data` after argument conversion and before response
      //    initialization.
      const body = JSON.stringify(data);
      if (body === undefined) {
        throw new bodyTypeError('The data is not JSON serializable');
      }

      if (!hasInit) {
        return nativeResponseCreate(
          0,
          200,
          true,
          '',
          createHeaderStateWithOne('content-type', 'application/json'),
          '',
          false,
          false,
          body,
          -1,
          null,
          1,
          body,
        );
      }

      // 3. Response initialization uses the same native pipeline as `new Response()`:
      //    status range check -> fill headers -> null-body check -> default
      //    `content-type: application/json`.
      return nativeResponseCreateWithHeaders(
        body,
        null,
        initStatus,
        initStatusText,
        initWebSocket,
        convertedHeaders,
        true,
      );
    },
  },
  redirect: {
    configurable: true,
    writable: true,
    value: function redirect(url, status = 302) {
      const urlStr = toUSVString(url);
      let parsed;
      try {
        parsed = new URL(urlStr);
      } catch {
        throw new bodyTypeError(`Invalid redirect URL: ${urlStr}`);
      }
      const normalizedStatus = Number(status);
      if (
        normalizedStatus !== 301 &&
        normalizedStatus !== 302 &&
        normalizedStatus !== 303 &&
        normalizedStatus !== 307 &&
        normalizedStatus !== 308
      ) {
        throw new bodyRangeError('Invalid status code');
      }
      const hState = createHeaderStateWithOne('location', normalizeValue(parsed.href));
      nativeBagMarkImmutable(hState);
      return nativeResponseCreateWithHeaders(null, hState, normalizedStatus, '', undefined);
    },
  },
});

async function fetchUpgradeRequest(request) {
  let redirected = false;
  const visited = [];
  for (let count = 0; ; count++) {
    const target = new URL(request.url);
    target.hash = '';
    visited.push(target.href);
    const result = await openFetchUpgrade(
      target.href,
      toNativeHeaderEntries(request.headers),
      request.redirect === 'manual' ? 1 : request.redirect === 'error' ? 2 : 0,
      request.signal,
    );
    const metadata = result.metadata;
    const responseHeaders = new Headers(metadata.headers);
    const location = responseHeaders.get('location');
    if (
      [301, 302, 303, 307, 308].includes(metadata.status) &&
      location !== null &&
      request.redirect !== 'manual'
    ) {
      if (count >= 20) {
        await result.body?.cancel();
        throw new bodyTypeError(`Too many redirects.${visited.join(', ')}`);
      }
      if (result.body) {
        const reader = result.body.getReader();
        try {
          while (!(await reader.read()).done) {}
        } finally {
          reader.releaseLock();
        }
      }
      const next = new URL(location, target);
      const headers = new Headers(request.headers);
      if (next.origin !== target.origin) headers.delete('authorization');
      request = new NativeRequest(next.href, {
        method: 'GET',
        headers: toNativeHeaderEntries(headers),
        redirect: request.redirect,
        signal: request.signal,
      });
      redirected = true;
      continue;
    }
    const body =
      result.body && maxFetchResponseBodyBytes !== 0
        ? limitedResponseBody(
            { body: result.body, headers: responseHeaders },
            maxFetchResponseBodyBytes,
          )
        : result.body;
    const responseInit = {
      status: metadata.status,
      statusText: metadata.statusText,
      headers: metadata.headers,
    };
    if (result.webSocket) {
      responseInit.webSocket = result.webSocket;
    }
    const response = new Response(body, responseInit);
    nativeResponseSetMeta(response, metadata.url, Boolean(redirected || metadata.redirected));
    return response;
  }
}

export function fetch(input, init = undefined) {
  let request;
  try {
    request = new Request(input, init);
  } catch (error) {
    return Promise.reject(error);
  }

  if (request.signal && request.signal.aborted) {
    return Promise.reject(request.signal.reason);
  }

  // Build clean transport options from the validated Request without forwarding
  // `cache` (so txiki's NativeRequest never rewrites the URL for no-cache/no-store).
  let nativeInput = request.url;
  let nativeInit = {
    method: request.method,
    headers: new Headers(request.headers),
    credentials: request.credentials,
    redirect: request.redirect,
    mode: request.mode ?? undefined,
    signal: request.signal,
  };
  const bodyInfo = nativeHttpGetCloneBodyInfo(request);
  if (bodyInfo !== null && bodyInfo[0] !== 0) {
    nativeInit.body = bodyInfo[1];
  } else if (bodyInfo !== null && bodyInfo[2] !== null) {
    nativeInit.body = bodyInfo[2];
    nativeInit.duplex = 'half';
  }
  let requestLimitState = null;

  // Prepared Headers retain their raw owned keys for copy operations.
  // Read the private state, without application getters or public iteration,
  // when selecting the existing Upgrade transport.
  const fields = nativeInit?.headers;
  const ownedState = fields !== undefined && fields !== null ? getHeaderState(fields) : undefined;
  const upgradeValue = ownedState === undefined ? null : headerStateGet(ownedState, 'upgrade');
  let upgrade = upgradeValue !== null && strToLowerCase.call(upgradeValue) === 'websocket';
  if (Array.isArray(fields)) {
    for (let index = 0; index < fields.length; index++) {
      if (fields[index][0] === 'upgrade' && strToLowerCase.call(fields[index][1]) === 'websocket') {
        upgrade = true;
      }
    }
  }
  if (upgrade) {
    try {
      return fetchUpgradeRequest(new NativeRequest(nativeInput, nativeInit));
    } catch (error) {
      return Promise.reject(error);
    }
  }

  if (maxFetchRequestBodyBytes !== 0) {
    try {
      const limited = limitedNativeRequest(nativeInput, nativeInit, maxFetchRequestBodyBytes);
      nativeInput = limited.input;
      nativeInit = limited.init;
      requestLimitState = limited.state;
    } catch (error) {
      return Promise.reject(error);
    }
  }

  return nativeFetch(nativeInput, nativeInit)
    .catch((error) => {
      if (requestLimitState?.error) {
        throw requestLimitState.error;
      }
      throw error;
    })
    .then((response) => wrapFetchedResponse(response));
}

function wrapFetchedResponse(response) {
  if (response instanceof Response) {
    return finishFetchedResponse(response, response.url, response.redirected);
  }
  const nullBody = isNullBodyStatus(response.status);
  const sourceBody = response instanceof VendorResponse ? takeBodyStream(response) : response.body;
  if (nullBody && sourceBody !== null) {
    sourceBody.cancel().catch(() => {});
  }
  const body = nullBody
    ? null
    : maxFetchResponseBodyBytes === 0
      ? sourceBody
      : limitedResponseBody(response, maxFetchResponseBodyBytes, sourceBody);
  const wrapped = new Response(nullBody ? null : body, {
    status: response.status,
    statusText: response.statusText,
    headers: wrapNormalizedNativeHeaders(response.headers),
  });
  return finishFetchedResponse(wrapped, response.url, response.redirected);
}

// Internal EventSource transport: preserves strict Web IDL ByteString validation
// on public Headers/Request/fetch while allowing WHATWG HTML's UTF-8 encoded
// Last-Event-ID header on SSE reconnects.
export function fetchEventSource(url, { withCredentials, signal, lastEventId }) {
  if (signal && signal.aborted) {
    return Promise.reject(signal.reason);
  }
  const headers = {
    Accept: 'text/event-stream',
    'Cache-Control': 'no-cache',
  };
  if (lastEventId !== '') {
    headers['Last-Event-ID'] = lastEventId;
  }
  return nativeFetch(url, {
    method: 'GET',
    headers,
    credentials: withCredentials ? 'include' : 'same-origin',
    redirect: 'follow',
    signal,
  }).then((response) => wrapFetchedResponse(response));
}

// Preserve owned raw keys through vendor Request/Response copies without
// invoking an application replacement of Headers[Symbol.iterator].
configureOwnedHeadersCloner((init) => {
  return nativeBagIsOwned(init) ? cloneHeadersFromOwnedState(init) : undefined;
});

Object.defineProperties(globalThis, {
  Headers: { configurable: true, writable: true, value: Headers },
  Request: { configurable: true, writable: true, value: Request },
  Response: { configurable: true, writable: true, value: Response },
  fetch: { configurable: true, writable: true, value: fetch },
});
