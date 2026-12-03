import core from 'tjs:internal/core';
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
import { configureResponseBodyFactory } from 'txiki-polyfills/fetch/fetch.js';
import { configureOwnedHeadersCloner } from 'txiki-polyfills/fetch/headers.js';

configureAbortExceptions(captureNativeException);

const nativeInstallHeadersRuntime = core.capsidInstallHeadersRuntime;
const nativeInstallFetchRuntime = core.capsidInstallFetchRuntime;
const nativeConfigureFastStreams = core.capsidConfigureFastStreams;
const nativeCreateIncomingRequest = core.capsidCreateIncomingRequest;
const nativeRequestPopulate = core.capsidRequestPopulate;
const nativeResponseCreate = core.capsidResponseCreate;
const nativeResponseCreateWithHeaders = core.capsidResponseCreateWithHeaders;
const nativeResponseSetMeta = core.capsidResponseSetMeta;
const nativeResponseMarkHeadersImmutable = core.capsidResponseMarkHeadersImmutable;
const nativeResponseGetHeadersBag = core.capsidResponseGetHeadersBag;
const nativeHttpSetBodyFields = core.capsidHttpSetBodyFields;
const nativeHttpMaterializeBody = core.capsidHttpMaterializeBody;
const nativeHttpConsumeGuard = core.capsidHttpConsumeGuard;
const nativeHttpGetCloneBodyInfo = core.capsidHttpGetCloneBodyInfo;
const nativeHttpSetTeeStream = core.capsidHttpSetTeeStream;
const nativeConsumeFastResponseBody = core.capsidConsumeFastResponseBody;
const nativeGetFastStreamResponseBody = core.capsidGetFastStreamResponseBody;
const nativeIsNullFastResponseBody = core.capsidIsNullFastResponseBody;
const nativeEnableBindingHttpTracking = core.capsidEnableBindingHttpTracking;
const nativeGetBindingHttpTrackingStats = core.capsidGetBindingHttpTrackingStats;
const nativeIsGenuineRequest = core.capsidIsGenuineRequest;
const nativeIsGenuineResponse = core.capsidIsGenuineResponse;
const nativeGetPrivateBodyStream = core.capsidGetPrivateBodyStream;
const nativeHttpPreparePendingCommit = core.capsidHttpPreparePendingCommit;
const nativeHttpApplyPendingCommit = core.capsidHttpApplyPendingCommit;
const nativeSnapshotRequestMeta = core.capsidSnapshotRequestMeta;
const nativeSnapshotResponseMeta = core.capsidSnapshotResponseMeta;
const nativeBagCreate = core.capsidBagCreate;
const nativeBagClone = core.capsidBagClone;
const nativeBagCopyInto = core.capsidBagCopyInto;
const nativeBagWrapHeaders = core.capsidBagWrapHeaders;
const nativeBagIsOwned = core.capsidBagIsOwned;
const nativeBagInitPlainRecord = core.capsidBagInitPlainRecord;
const nativeBagGet = core.capsidBagGet;
const nativeBagHas = core.capsidBagHas;
const nativeBagSetRaw = core.capsidBagSetRaw;
const nativeBagAppendRaw = core.capsidBagAppendRaw;
const nativeBagMarkImmutable = core.capsidBagMarkImmutable;
const nativeBagIsImmutable = core.capsidBagIsImmutable;
const nativeBagHasContentLength = core.capsidBagHasContentLength;
const nativeBagSortedEntries = core.capsidBagSortedEntries;
const nativeBagBridgePairs = core.capsidBagBridgePairs;
const nativeHeadersFromPairs = core.capsidHeadersFromPairs;
const nativeNormalizeHeaderName = core.capsidNormalizeHeaderName;
const nativeNormalizeHeaderValue = core.capsidNormalizeHeaderValue;

const NativeHeaders = globalThis.Headers;
const NativeRequest = globalThis.Request;
const nativeFetch = globalThis.fetch;
const IntrinsicAbortController = globalThis.AbortController;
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
const objectCreate = Object.create;
const objectPrototype = Object.prototype;
const hasOwn = objectPrototype.hasOwnProperty;
const objectHasOwn = Object.hasOwn;
const getPrototypeOf = Object.getPrototypeOf;
const objectKeys = Object.keys;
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
const bodyByteArray = Uint8Array;
const bodyArrayBuffer = ArrayBuffer;
const bodyByteSet = bodyByteArray.prototype.set;
const bodyBytesBuffer = bodyProperty(getPrototypeOf(bodyByteArray.prototype), 'buffer').get;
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
  if (!this._capsidFastPulled) {
    this._capsidFastPulled = true;
    const data = this._capsidFastData;
    const bytes =
      this._capsidFastKind === 1 ? textEncoderEncode.call(sharedTextEncoder, data) : data;
    this._capsidFastKind = 0;
    this._capsidFastData = null;
    if (this._queue === emptyReadOnlyQueueSentinel) {
      this._queue = new intrinsicSimpleQueueCtor();
    }
    this.enqueue(bytes);
    this.close();
  }
  return intrinsicResolvedVoidPromise;
}

function synthesizedFastCancel() {
  this._capsidFastPulled = true;
  this._capsidFastKind = 0;
  this._capsidFastData = null;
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
  intrinsicReadableStreamCtor = globalThis.ReadableStream;
  configureFetchChannelStreams(intrinsicReadableStreamCtor);
  intrinsicReadableStreamProto = intrinsicReadableStreamCtor.prototype;
  intrinsicReadableStreamGetReader = intrinsicReadableStreamProto.getReader;
  intrinsicDefaultReaderCtor = globalThis.ReadableStreamDefaultReader;
  intrinsicDefaultReaderRead = intrinsicDefaultReaderCtor.prototype.read;
  intrinsicDefaultControllerProto = globalThis.ReadableStreamDefaultController.prototype;
  intrinsicDefaultControllerClose = intrinsicDefaultControllerProto.close;
  intrinsicDefaultControllerError = intrinsicDefaultControllerProto.error;
  const sampleStream = new intrinsicReadableStreamCtor();
  intrinsicSimpleQueueCtor = sampleStream._readableStreamController._queue.constructor;
  intrinsicResolvedVoidPromise = Promise.resolve(undefined);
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
    Object.defineProperty(globalThis, 'ReadableStream', {
      configurable: true,
      enumerable: false,
      writable: true,
      value: fastReadableStreamCtor,
    });
  }
  configureResponseBodyFactory((client) =>
    createOrdinaryFetchBody(client, maxFetchResponseBodyBytes),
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
const readableLocked = Object.getOwnPropertyDescriptor(ReadableStream.prototype, 'locked').get;
const headerInvocationMessage =
  'Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.';
const isObjectValue = (value) =>
  value !== null && (typeof value === 'object' || typeof value === 'function');
const arrayIteratorPrototype = Object.getPrototypeOf(Object.getPrototypeOf([][Symbol.iterator]()));

// kj::String conversion preserves unpaired UTF-16 code units as WTF-8.
// The reference decodes their invalid byte sequence at the JS return boundary.
function headerEncode(value) {
  const len = value.length;
  const bytes = new headerByteArray(len * 3);
  let at = 0;
  for (let index = 0; index < len; ++index) {
    let code = strCharCodeAt.call(value, index);
    if (code >= 0xd800 && code <= 0xdbff && index + 1 < len) {
      const low = strCharCodeAt.call(value, index + 1);
      if (low >= 0xdc00 && low <= 0xdfff) {
        code = 0x10000 + ((code - 0xd800) << 10) + low - 0xdc00;
        ++index;
      }
    }
    if (code < 0x80) bytes[at++] = code;
    else if (code < 0x800) {
      bytes[at++] = 0xc0 | (code >> 6);
      bytes[at++] = 0x80 | (code & 63);
    } else if (code < 0x10000) {
      bytes[at++] = 0xe0 | (code >> 12);
      bytes[at++] = 0x80 | ((code >> 6) & 63);
      bytes[at++] = 0x80 | (code & 63);
    } else {
      bytes[at++] = 0xf0 | (code >> 18);
      bytes[at++] = 0x80 | ((code >> 12) & 63);
      bytes[at++] = 0x80 | ((code >> 6) & 63);
      bytes[at++] = 0x80 | (code & 63);
    }
  }
  return u8Subarray.call(bytes, 0, at);
}

// Keep uncommon names as canonical bytes. The pinned 64-bit SWAR conversion
// also has observable non-ASCII results; decoding only at display preserves
// distinct raw keys that happen to render to the same replacement string.
function lowerHeaderKeyNonAscii(name) {
  const bytes = headerEncode(name);
  for (let offset = 0; offset < bytes.length; offset += 8) {
    const count = Math.min(8, bytes.length - offset);
    let word = 0n;
    for (let index = 0; index < count; ++index) {
      word |= headerBigInt(bytes[offset + index]) << headerBigInt(index * 8);
    }
    word ^=
      (((word + 0x3f3f3f3f3f3f3f3fn) ^ (word + 0x2525252525252525n)) & 0x8080808080808080n) >> 2n;
    for (let index = 0; index < count; ++index) {
      bytes[offset + index] = Number((word >> headerBigInt(index * 8)) & 255n);
    }
  }
  let raw = '';
  for (let i = 0; i < bytes.length; i++) raw += headerChar(bytes[i]);
  return raw;
}

function displayHeaderKey(raw) {
  const len = raw.length;
  for (let i = 0; i < len; i++) {
    if (strCharCodeAt.call(raw, i) >= 128) {
      const bytes = new headerByteArray(len);
      for (let index = 0; index < len; ++index) {
        bytes[index] = strCharCodeAt.call(raw, index);
      }
      return textDecoderDecode.call(headerTextDecoder, bytes);
    }
  }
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
  const len = name.length;
  const direct = stringPrototype.charCodeAt === strCharCodeAt;
  for (let i = 0; i < len; i++) {
    const c = direct ? name.charCodeAt(i) : strCharCodeAt.call(name, i);
    if (c < 128 && HEADER_NAME_TABLE[c] === 0) {
      throw new bodyTypeError('Invalid header name.');
    }
  }
  return lowerHeaderKeyNonAscii(name);
}

function normalizeNameString(name) {
  const fast = nativeNormalizeHeaderName(name);
  if (typeof fast === 'string') return fast;
  if (fast === false) throw new bodyTypeError('Invalid header name.');
  return lowerHeaderKeyNonAsciiChecked(name);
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
    if (c === 0 || c === 10 || c === 13) {
      throw new bodyTypeError('Invalid header value.');
    }
  }
  const trimmed = start === 0 && end === len ? string : strSlice.call(string, start, end);
  return textDecoderDecode.call(headerTextDecoder, headerEncode(trimmed));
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

function initHeadersFromNative(state, init) {
  for (const [name, value] of init) {
    if (name !== 'set-cookie') {
      const nStr = headerMutationString(name);
      const vStr = headerMutationString(value);
      const normVal = normalizeValueString(vStr);
      const normName = normalizeNameString(nStr);
      headerStateAppendNormalized(state, normName, normVal);
    }
  }
  for (const value of init.getSetCookie()) {
    const vStr = headerMutationString(value);
    const normVal = normalizeValueString(vStr);
    headerStateAppendNormalized(state, 'set-cookie', normVal);
  }
}

function initHeadersSlow(state, init) {
  if (
    (init instanceof NativeHeaders || init instanceof Headers) &&
    !objectHasOwn(init, Symbol.iterator) &&
    typeof init.getSetCookie === 'function'
  ) {
    initHeadersFromNative(state, init);
    return;
  }

  const method = init[Symbol.iterator];
  if (typeof method === 'function') {
    const entries = convertHeaderSequence(init, method, (pair) => {
      const inner = isObjectValue(pair) ? pair[Symbol.iterator] : undefined;
      if (typeof inner !== 'function') {
        throw new bodyTypeError("Incorrect type: the provided value is not of type 'Sequence'.");
      }
      return convertHeaderSequence(pair, inner, headerMutationString);
    });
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

  // Record path: read and coerce all values before validation to preserve
  // Web IDL getter/proxy/error ordering, while avoiding intermediate pair arrays.
  const keys = objectKeys(init);
  const count = keys.length;
  if (count === 0) return;
  if (count === 1) {
    const k0 = keys[0];
    const raw0 = init[k0];
    const v0 = typeof raw0 === 'string' ? raw0 : headerMutationString(raw0);
    const normVal = normalizeValueString(v0);
    const normName = normalizeNameString(k0);
    headerStateAppendNormalized(state, normName, normVal);
    return;
  }
  const values = new Array(count);
  for (let i = 0; i < count; i++) {
    const raw = init[keys[i]];
    values[i] = typeof raw === 'string' ? raw : headerMutationString(raw);
  }
  for (let i = 0; i < count; i++) {
    const normVal = normalizeValueString(values[i]);
    const normName = normalizeNameString(keys[i]);
    headerStateAppendNormalized(state, normName, normVal);
  }
}

function initHeadersIntoState(state, init) {
  if (init === undefined) return;
  if (!isObjectValue(init)) {
    throw new bodyTypeError(
      "Failed to construct 'Headers': constructor parameter 1 is not of type 'Headers or Sequence or object'.",
    );
  }
  if (nativeBagIsOwned(init)) {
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
  const StreamCtor = intrinsicReadableStreamCtor || globalThis.ReadableStream;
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
  const StreamCtor = intrinsicReadableStreamCtor || globalThis.ReadableStream;
  let fallbackController = null;
  return new StreamCtor(
    {
      start(controller) {
        fallbackController = controller;
        controller._capsidFastKind = kind;
        controller._capsidFastData = data;
        controller._capsidFastPulled = false;
      },
      pull(controller) {
        if (controller._capsidFastPulled) return;
        controller._capsidFastPulled = true;
        const raw = controller._capsidFastData;
        const bytes =
          controller._capsidFastKind === 1 ? textEncoderEncode.call(sharedTextEncoder, raw) : raw;
        controller._capsidFastKind = 0;
        controller._capsidFastData = null;
        controller.enqueue(bytes);
        controller.close();
      },
      cancel() {
        if (fallbackController !== null) {
          fallbackController._capsidFastPulled = true;
          fallbackController._capsidFastKind = 0;
          fallbackController._capsidFastData = null;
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

const streamTee = ReadableStream.prototype.tee;
Object.defineProperty(ReadableStream.prototype, 'tee', {
  ...Object.getOwnPropertyDescriptor(ReadableStream.prototype, 'tee'),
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
    body instanceof ReadableStream ||
    body instanceof Blob ||
    body instanceof FormData ||
    body instanceof URLSearchParams ||
    body instanceof ArrayBuffer ||
    ArrayBuffer.isView(body)
  ) {
    return body;
  }

  return String(body);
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
  if (body === null || body === undefined || body === '') {
    nativeHttpSetBodyFields(target, body, true, 0, null, 0, null);
    if (typeof body === 'string' && hState !== null && !headerStateHas(hState, 'content-type')) {
      headerStateSetNormalized(hState, 'content-type', 'text/plain;charset=UTF-8');
    }
    return;
  }
  if (typeof body === 'string') {
    nativeHttpSetBodyFields(target, body, false, -1, null, 1, body);
    if (hState !== null && !headerStateHas(hState, 'content-type')) {
      headerStateSetNormalized(hState, 'content-type', 'text/plain;charset=UTF-8');
    }
    return;
  }
  if (body instanceof ReadableStream) {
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
    const blob = body._blob();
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
  return null;
}

async function readAllChunks(stream) {
  const reader = stream.getReader();
  const chunks = [];
  let totalLength = 0;

  while (true) {
    const { done, value } = await reader.read();
    if (done) break;
    chunks.push(value);
    totalLength += value.byteLength;
  }

  // Full-span chunks can still be owned by the producer. A public body
  // consumer gets its own buffer even when the read yielded just one chunk.
  const result = new bodyByteArray(totalLength);
  let offset = 0;
  for (let i = 0; i < chunks.length; i++) {
    applyIntrinsic(bodyByteSet, result, [chunks[i], offset]);
    offset += chunks[i].byteLength;
  }
  return applyIntrinsic(bodyBytesBuffer, result, []);
}

function decodeUrlEncodedFormData(body) {
  const form = new FormData();
  const trimmed = body.trim();
  if (!trimmed) return form;
  const parts = trimmed.split('&');
  for (let i = 0; i < parts.length; i++) {
    const entry = parts[i];
    if (!entry) continue;
    const eq = entry.indexOf('=');
    const rawName = eq < 0 ? entry : entry.slice(0, eq);
    const rawValue = eq < 0 ? '' : entry.slice(eq + 1);
    form.append(
      decodeURIComponent(rawName.replace(/\+/g, ' ')),
      decodeURIComponent(rawValue.replace(/\+/g, ' ')),
    );
  }
  return form;
}

function consumeArrayBuffer(target) {
  const stream = materializeFastBody(target, true);
  const rejected = consumeBodyGuard(target);
  if (rejected !== null) return rejected;
  if (!stream) return Promise.resolve(new ArrayBuffer(0));
  return readAllChunks(stream);
}

function consumeBlob(target) {
  const stream = materializeFastBody(target, true);
  const rejected = consumeBodyGuard(target);
  if (rejected !== null) return rejected;
  const contentType = target.headers.get('content-type') ?? '';
  if (!stream) return Promise.resolve(new Blob([], { type: contentType }));
  return readAllChunks(stream).then((buffer) => new Blob([buffer], { type: contentType }));
}

function consumeText(target) {
  const stream = materializeFastBody(target, true);
  const rejected = consumeBodyGuard(target);
  if (rejected !== null) return rejected;
  if (!stream) return Promise.resolve('');
  return readAllChunks(stream).then((buffer) => textDecoderDecode.call(sharedTextDecoder, buffer));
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
  return consumeText(target).then(decodeUrlEncodedFormData);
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

function normalizeRequestInit(init) {
  if (init === undefined || init === null) {
    return {};
  }
  const normalized = {};
  const keys = objectKeys(init);
  for (let i = 0; i < keys.length; i++) {
    const key = keys[i];
    normalized[key] = init[key];
  }
  if (normalized.headers !== undefined) {
    normalized.headers = new Headers(normalized.headers);
  }
  if (hasOwn.call(normalized, 'body')) {
    normalized.body = normalizeBody(normalized.body);
  }
  if (normalized.redirect !== undefined) {
    normalized.redirect = normalizeRedirect(normalized.redirect);
  }
  return normalized;
}

function normalizeMethod(method) {
  if (
    method === 'GET' ||
    method === 'POST' ||
    method === 'HEAD' ||
    method === 'PUT' ||
    method === 'DELETE' ||
    method === 'OPTIONS' ||
    method === 'PATCH' ||
    method === 'CONNECT' ||
    method === 'TRACE'
  ) {
    return method;
  }
  const upcased = strToUpperCase.call(method);
  if (
    upcased === 'GET' ||
    upcased === 'POST' ||
    upcased === 'HEAD' ||
    upcased === 'PUT' ||
    upcased === 'DELETE' ||
    upcased === 'OPTIONS' ||
    upcased === 'PATCH' ||
    upcased === 'CONNECT' ||
    upcased === 'TRACE'
  ) {
    return upcased;
  }
  return method;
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
  const rejected = new ReadableStream(source);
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
  const limited = new ReadableStream(source);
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

function limitedResponseBody(response, limit) {
  if (response.body === null) {
    return null;
  }
  const contentLength = response.headers.get('content-length');
  const ordinary = isOrdinaryFetchBody(response.body);
  const encodedGzip =
    (ordinary || isFetchChannelStream(response.body)) &&
    strToLowerCase.call(response.headers.get('content-encoding') ?? '') === 'gzip';
  if (
    !encodedGzip &&
    contentLength !== null &&
    /^[0-9]+$/.test(contentLength) &&
    Number(contentLength) > limit
  ) {
    return rejectedBodyStream(response.body, bodyLimitError('response', limit));
  }
  // Ordinary native bodies count decoded producer bytes directly, retaining
  // their native reader and demand geometry under an enabled limit.
  if (ordinary) return response.body;
  return limitedBodyStream(response.body, limit, 'response');
}

function requestCtorSlow(req, input, init) {
  const normalizedInput = normalizeRequestInfo(input);
  const options = normalizeRequestInit(init);

  let url;
  let credentials;
  let redirect;
  let headers = null;
  let method;
  let mode;
  let signal;
  let body = options.body;
  const bodyFromOptions = body !== undefined && body !== null;

  if (normalizedInput instanceof Request || normalizedInput instanceof NativeRequest) {
    if (!bodyFromOptions && normalizedInput.bodyUsed) {
      throw new TypeError('Already read');
    }
    url = normalizedInput.url;
    credentials = normalizedInput.credentials;
    redirect = normalizedInput.redirect;
    if (!options.headers) {
      headers = new Headers(normalizedInput.headers);
    }
    method = normalizedInput.method;
    mode = normalizedInput.mode;
    signal = normalizedInput.signal;
    if (!bodyFromOptions && normalizedInput.body !== null) {
      body = normalizedInput.body;
      normalizedInput.bodyUsed = true;
    }
  } else {
    url = String(normalizedInput);
  }

  credentials = options.credentials || credentials || 'same-origin';
  redirect = options.redirect || redirect || 'follow';
  if (options.headers) {
    headers = options.headers instanceof Headers ? options.headers : new Headers(options.headers);
  } else if (headers === null) {
    headers = createEmptyHeaders();
  }
  method = normalizeMethod(options.method || method || 'GET');
  mode = options.mode || mode || null;
  signal = options.signal || signal || null;

  if ((method === 'GET' || method === 'HEAD') && body) {
    throw new TypeError('Body not allowed for GET or HEAD requests');
  }
  if (bodyFromOptions && body instanceof ReadableStream) {
    if (options.duplex !== 'half') {
      throw new TypeError('ReadableStream body requires duplex: "half" option');
    }
  }

  if (
    (method === 'GET' || method === 'HEAD') &&
    (options.cache === 'no-store' || options.cache === 'no-cache')
  ) {
    const reParamSearch = /([?&])_=[^&]*/;
    if (reParamSearch.test(url)) {
      url = url.replace(reParamSearch, `$1_=${Date.now()}`);
    } else {
      url += (url.indexOf('?') >= 0 ? '&' : '?') + `_=${Date.now()}`;
    }
  }

  nativeRequestPopulate(req, url, method, credentials, redirect, mode, headers, signal);
  const hState = getHeaderState(headers) ?? null;
  initBodyFields(req, body === undefined ? null : body, hState);
}

class RequestProtoHolder {
  arrayBuffer() {
    return consumeArrayBuffer(this);
  }

  blob() {
    return consumeBlob(this);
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
    } else if (bodyStream instanceof ReadableStream) {
      const [body1, teeBody] = bodyStream.tee();
      nativeHttpSetTeeStream(this, body1);
      body2 = teeBody;
    } else {
      body2 = bodyStream;
    }
    const cloned = new Request(this.url, {
      body: body2,
      credentials: this.credentials,
      duplex: body2 instanceof ReadableStream ? 'half' : undefined,
      headers: new Headers(this.headers),
      method: this.method,
      mode: this.mode,
      redirect: this.redirect,
      signal: this.signal,
    });
    if (this.cache !== undefined) cloned.cache = this.cache;
    if (this.destination !== undefined) cloned.destination = this.destination;
    if (this.integrity !== undefined) cloned.integrity = this.integrity;
    if (this.isHistoryNavigation !== undefined) {
      cloned.isHistoryNavigation = this.isHistoryNavigation;
    }
    if (this.isReloadNavigation !== undefined) cloned.isReloadNavigation = this.isReloadNavigation;
    if (this.keepalive !== undefined) cloned.keepalive = this.keepalive;
    if (this.referrerPolicy !== undefined) cloned.referrerPolicy = this.referrerPolicy;
    return cloned;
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

  const bodyBuffer = await request.arrayBuffer();
  const bytes = new Uint8Array(bodyBuffer);

  const form = new FormData();
  let offset = 0;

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

    const headerBytes = bytes.subarray(offset, headerEndIndex);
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

    const partBody = bytes.subarray(offset, bodyEnd);

    const disposition = partHeaders['content-disposition'] || '';
    const nameMatch = /name="([^"]+)"/.exec(disposition);
    const filenameMatch = /filename="([^"]+)"/.exec(disposition);
    const fieldName = nameMatch ? nameMatch[1] : '';

    if (filenameMatch) {
      const filename = filenameMatch[1];
      const partContentType = partHeaders['content-type'] || 'application/octet-stream';
      const file = new File([partBody.slice()], filename, {
        type: partContentType,
      });
      form.append(fieldName, file);
    } else {
      const value = textDecoderDecode.call(sharedTextDecoder, partBody);
      form.append(fieldName, value);
    }

    offset = nextDelimiterIndex >= 0 ? nextDelimiterIndex : bytes.byteLength;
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
      if (bodyStream instanceof ReadableStream) {
        const [body1, teeBody] = bodyStream.tee();
        nativeHttpSetTeeStream(this, body1);
        body2 = teeBody;
      } else {
        body2 = bodyStream;
      }
    } else if (this.bodyUsed) {
      throw new bodyTypeError('Already read');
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
  ],
);

Object.defineProperties(Response, {
  error: {
    configurable: true,
    writable: true,
    value: function error() {
      return nativeResponseCreate(
        1,
        0,
        false,
        '',
        createHeaderState(),
        '',
        false,
        true,
        null,
        0,
        null,
        0,
        null,
      );
    },
  },
  json: {
    configurable: true,
    writable: true,
    value: function json(data, init = undefined) {
      const body = JSON.stringify(data);
      if (body === undefined) {
        throw new bodyTypeError('The data is not JSON serializable');
      }
      if (init === undefined || init === null) {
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
      const initHeaders = init.headers;
      const initStatus = init.status;
      const initStatusText = init.statusText;
      const initWebSocket = init.webSocket;
      const hState = createHeaderState();
      if (initHeaders !== undefined) {
        initHeadersIntoState(hState, initHeaders);
      }
      if (!headerStateHas(hState, 'content-type')) {
        headerStateSetNormalized(hState, 'content-type', 'application/json');
      }
      return nativeResponseCreateWithHeaders(
        body,
        hState,
        initStatus,
        initStatusText,
        initWebSocket,
      );
    },
  },
  redirect: {
    configurable: true,
    writable: true,
    value: function redirect(url, status = 302) {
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
      const hState = createHeaderStateWithOne('location', normalizeValue(String(url)));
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

function fetch(input, init = undefined) {
  let nativeInput;
  try {
    nativeInput = normalizeRequestInfo(input);
  } catch (error) {
    return Promise.reject(error);
  }
  let nativeInit = init;
  let requestLimitState = null;

  try {
    if (input instanceof Request) {
      nativeInput = input.url;
      nativeInit = {
        method: input.method,
        headers: new Headers(input.headers),
        credentials: input.credentials,
        redirect: input.redirect,
        mode: input.mode,
        signal: input.signal,
      };
      if (input.body !== null) {
        nativeInit.body = input.body;
        nativeInit.duplex = 'half';
      }
      if (init !== undefined && init !== null) {
        Object.assign(nativeInit, normalizeRequestInit(init));
      }
    } else if (init !== undefined) {
      nativeInit = normalizeRequestInit(init);
    }
  } catch (error) {
    return Promise.reject(error);
  }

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
    .then((response) => {
      if (response instanceof Response) {
        return finishFetchedResponse(response, response.url, response.redirected);
      }
      const nullBody = isNullBodyStatus(response.status);
      if (nullBody && response.body !== null) {
        response.body.cancel().catch(() => {});
      }
      const body = nullBody
        ? null
        : maxFetchResponseBodyBytes === 0
          ? response.body
          : limitedResponseBody(response, maxFetchResponseBodyBytes);
      const wrapped = new Response(nullBody ? null : body, {
        status: response.status,
        statusText: response.statusText,
        headers: wrapNormalizedNativeHeaders(response.headers),
      });
      return finishFetchedResponse(wrapped, response.url, response.redirected);
    });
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
