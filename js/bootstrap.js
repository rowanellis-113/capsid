// Import order follows the dependencies between Web Platform APIs.
import 'txiki-polyfills/self.js';
import 'txiki-polyfills/timers.js';
import 'txiki-polyfills/event-target-polyfill.js';
import { QuotaExceededError, installStructuredCloneDomExceptionSupport } from './dom-exception.js';
import { ErrorEvent } from './events.js';
import { dispatchTrustedEvent } from 'txiki-polyfills/event-target.js';
import 'txiki-polyfills/structured-clone.js';
installStructuredCloneDomExceptionSupport();
import './message-channel.js';
import 'txiki-polyfills/text-encoding.js';
import './text-decoder.js';
import 'txiki-polyfills/url.js';
import './url-search-params.js';
import './url.js';
import 'txiki-polyfills/blob.js';
import 'txiki-polyfills/file.js';
import './file.js';
import 'txiki-polyfills/form-data.js';
import 'txiki-polyfills/abort-controller.js';
import './scheduler.js';
import 'txiki-polyfills/fetch/polyfill.js';
import {
  configureFetchLimits,
  loadStreamGlobal,
  setStreamInstallHook,
  configureRequestSignalResolver,
  createIncomingRequest,
  bridgeResponseHeaders,
  bridgeResponseHeadersFlat,
  bridgeResponseHadContentLength,
  consumeFastResponseBody,
  getFastStreamResponseBody,
  isNullFastResponseBody,
  getBindingHttpTrackingStats,
  applyHttpBodyConsumePlanForBinding,
  createHeadersFromIncomingPairs,
  enableBindingHttpTracking,
  finalizeProxyResponse,
  getPrivateBodyStreamForBinding,
  isGenuineRequest,
  isGenuineResponse,
  markResponseHeadersImmutable,
  prepareHttpBodyConsumePlanForBinding,
  snapshotRequestForBinding,
  snapshotResponseForBinding,
} from './fetch.js';
import { getStreamGlobal, isStreamInstance, setStreamGlobalLoader } from './stream-globals.js';
import { captureRuntimeIntrinsics } from './runtime-intrinsics.js';
import 'txiki-polyfills/crypto/crypto.js';
import { CryptoKey } from 'txiki-polyfills/crypto/crypto-key.js';
import { SubtleCrypto } from 'txiki-polyfills/crypto/subtle.js';
import 'txiki-polyfills/compression-streams.js';

import core from 'tjs:internal/core';
import { transferWebSocket, isFetchChannelStream, fetchChannelStreamState } from './websocket.js';
import { profileGlobalNames } from './profile-manifest.js';

configureFetchLimits(core.workerletFetchRequestBodyLimit(), core.workerletFetchResponseBodyLimit());
setStreamGlobalLoader(loadStreamGlobal);
captureRuntimeIntrinsics();
// esbuild keeps these synchronous module initializers inside the bootstrap
// QBC image. Looking up a value or descriptor initializes it in this realm.
const defineLazyGlobal = core.workerletDefineLazyGlobal;
delete core.workerletDefineLazyGlobal;
delete core.workerletInstallStreamBridge;
let eventSourceModule;
defineLazyGlobal(
  'EventSource',
  () => {
    eventSourceModule = require('./eventsource.js');
    return eventSourceModule.EventSource;
  },
  false,
);
defineLazyGlobal('URLPattern', () => require('urlpattern-polyfill').URLPattern, true);
defineLazyGlobal('WebAssembly', () => require('./wasm.js').WebAssembly, true);
for (const name of [
  'ReadableStream',
  'ReadableStreamDefaultController',
  'ReadableByteStreamController',
  'ReadableStreamBYOBRequest',
  'ReadableStreamDefaultReader',
  'ReadableStreamBYOBReader',
  'WritableStream',
  'WritableStreamDefaultController',
  'WritableStreamDefaultWriter',
  'ByteLengthQueuingStrategy',
  'CountQueuingStrategy',
  'TransformStream',
  'TransformStreamDefaultController',
]) {
  defineLazyGlobal(name, loadStreamGlobal, false);
}
const fixedResponseBodyLimit = Number(core.workerletFixedResponseBodyLimit());

const nativeCrypto = globalThis.crypto;
const TypedArrayPrototype = Object.getPrototypeOf(Uint8Array.prototype);
const typedArrayToStringTag = Object.getOwnPropertyDescriptor(
  TypedArrayPrototype,
  Symbol.toStringTag,
).get;
const typedArrayBuffer = Object.getOwnPropertyDescriptor(TypedArrayPrototype, 'buffer').get;
const dataViewBuffer = Object.getOwnPropertyDescriptor(DataView.prototype, 'buffer').get;
const typedArrayByteOffset = Object.getOwnPropertyDescriptor(TypedArrayPrototype, 'byteOffset').get;
const typedArrayByteLength = Object.getOwnPropertyDescriptor(TypedArrayPrototype, 'byteLength').get;
const arrayBufferIsView = ArrayBuffer.isView;
const integerTypedArrayTags = new Set([
  'Int8Array',
  'Uint8Array',
  'Uint8ClampedArray',
  'Int16Array',
  'Uint16Array',
  'Int32Array',
  'Uint32Array',
  'BigInt64Array',
  'BigUint64Array',
]);
let cryptoObject;
class Crypto {
  constructor() {
    throw new TypeError('Illegal constructor');
  }

  get subtle() {
    if (this !== cryptoObject) {
      throw new TypeError('Illegal invocation');
    }
    return nativeCrypto.subtle;
  }

  getRandomValues(value) {
    if (this !== cryptoObject) {
      throw new TypeError('Illegal invocation');
    }
    if (!arrayBufferIsView(value)) {
      throw new TypeError(
        "Failed to execute 'getRandomValues' on 'Crypto': parameter 1 is not of type 'ArrayBufferView'.",
      );
    }
    const tag = typedArrayToStringTag.call(value);
    const buffer = tag === undefined ? dataViewBuffer.call(value) : typedArrayBuffer.call(value);
    if (!core.isArrayBuffer(buffer)) {
      throw new TypeError('getRandomValues requires a non-shared buffer');
    }
    if (!integerTypedArrayTags.has(tag)) {
      throw new DOMException(
        'The provided ArrayBufferView is not an integer typed array',
        'TypeMismatchError',
      );
    }
    const byteLength = typedArrayByteLength.call(value);
    if (byteLength > 65536) {
      throw new QuotaExceededError('The requested length exceeds 65536 bytes');
    }
    if (byteLength !== 0) {
      core.random(buffer, typedArrayByteOffset.call(value), byteLength);
    }
    return value;
  }

  randomUUID() {
    if (this !== cryptoObject) {
      throw new TypeError('Illegal invocation');
    }
    return nativeCrypto.randomUUID();
  }
}
cryptoObject = Object.freeze(Object.create(Crypto.prototype));
Object.defineProperties(globalThis, {
  Crypto: {
    configurable: true,
    writable: true,
    value: Crypto,
  },
  CryptoKey: {
    configurable: true,
    writable: true,
    value: CryptoKey,
  },
  SubtleCrypto: {
    configurable: true,
    writable: true,
    value: SubtleCrypto,
  },
  crypto: {
    configurable: true,
    enumerable: true,
    writable: true,
    value: cryptoObject,
  },
});

const nativePerformance = globalThis.performance;
const intrinsicStructuredClone = globalThis.structuredClone;
const intrinsicCurrentTimingScope = core.workerletCurrentTimingScope;
const timingScopes = new Map();
const timingMapGet = Map.prototype.get;
const timingMapSet = Map.prototype.set;
const timingMapDelete = Map.prototype.delete;
const timingMapKeys = Map.prototype.keys;
const timingMapSizeGet = Object.getOwnPropertyDescriptor(Map.prototype, 'size').get;
const MAX_USER_TIMING_ENTRIES = 256;
const MAX_USER_TIMING_SCOPES = 4096;

const kInternalPerformanceEntry = Symbol('kInternalPerformanceEntry');
const kInternalPerformanceMeasure = Symbol('kInternalPerformanceMeasure');

let readEntryFields;

class PerformanceEntry {
  #name;
  #entryType;
  #startTime;
  #duration;

  constructor(token, name, entryType, startTime, duration) {
    if (token !== kInternalPerformanceEntry) {
      throw new TypeError('Illegal constructor');
    }
    this.#name = name;
    this.#entryType = entryType;
    this.#startTime = startTime;
    this.#duration = duration;
  }

  get name() {
    return this.#name;
  }

  get entryType() {
    return this.#entryType;
  }

  get startTime() {
    return this.#startTime;
  }

  get duration() {
    return this.#duration;
  }

  toJSON() {
    return {
      name: this.#name,
      entryType: this.#entryType,
      startTime: this.#startTime,
      duration: this.#duration,
    };
  }

  static {
    readEntryFields = (entry) => ({
      name: entry.#name,
      entryType: entry.#entryType,
      startTime: entry.#startTime,
    });
  }
}

Object.defineProperty(PerformanceEntry.prototype, Symbol.toStringTag, {
  configurable: true,
  enumerable: false,
  writable: false,
  value: 'PerformanceEntry',
});

class PerformanceMark extends PerformanceEntry {
  #detail;

  constructor(markName, markOptions = undefined) {
    if (arguments.length === 0) {
      throw new TypeError(
        "Failed to construct 'PerformanceMark': 1 argument required, but only 0 present.",
      );
    }
    const name = String(markName);
    if (
      markOptions !== undefined &&
      markOptions !== null &&
      typeof markOptions !== 'object' &&
      typeof markOptions !== 'function'
    ) {
      throw new TypeError(
        "Failed to construct 'PerformanceMark': parameter 2 ('markOptions') is not an object.",
      );
    }
    let startTime;
    let rawDetail;
    if (markOptions !== undefined && markOptions !== null) {
      const rawStartTime = markOptions.startTime;
      rawDetail = markOptions.detail;
      if (rawStartTime !== undefined) {
        const num = Number(rawStartTime);
        if (!Number.isFinite(num) || num < 0) {
          throw new TypeError(
            "Failed to construct 'PerformanceMark': Cannot have a negative or non-finite start time.",
          );
        }
        startTime = num;
      } else {
        startTime = nativePerformance.now();
      }
    } else {
      startTime = nativePerformance.now();
    }
    const clonedDetail = rawDetail === undefined ? null : intrinsicStructuredClone(rawDetail);
    super(kInternalPerformanceEntry, name, 'mark', startTime, 0);
    this.#detail = clonedDetail;
  }

  get detail() {
    return this.#detail;
  }
}

Object.defineProperty(PerformanceMark.prototype, Symbol.toStringTag, {
  configurable: true,
  enumerable: false,
  writable: false,
  value: 'PerformanceMark',
});

class PerformanceMeasure extends PerformanceEntry {
  #detail;

  constructor(token, name, startTime, duration, detail) {
    if (token !== kInternalPerformanceMeasure) {
      throw new TypeError('Illegal constructor');
    }
    super(kInternalPerformanceEntry, name, 'measure', startTime, duration);
    this.#detail = detail;
  }

  get detail() {
    return this.#detail;
  }
}

Object.defineProperty(PerformanceMeasure.prototype, Symbol.toStringTag, {
  configurable: true,
  enumerable: false,
  writable: false,
  value: 'PerformanceMeasure',
});

const getActiveTimingEntries = (createIfMissing) => {
  const scopeId =
    typeof intrinsicCurrentTimingScope === 'function'
      ? intrinsicCurrentTimingScope(createIfMissing)
      : 0;
  let entries = timingMapGet.call(timingScopes, scopeId);
  if (entries === undefined && createIfMissing) {
    if (timingMapSizeGet.call(timingScopes) >= MAX_USER_TIMING_SCOPES) {
      const oldestKey = timingMapKeys.call(timingScopes).next().value;
      if (oldestKey !== undefined) {
        timingMapDelete.call(timingScopes, oldestKey);
      }
    }
    entries = [];
    timingMapSet.call(timingScopes, scopeId, entries);
  }
  return entries;
};

const clearUserTimingScope = (scopeId) => {
  timingMapDelete.call(timingScopes, scopeId);
};

const recordTimingEntry = (entry) => {
  const entries = getActiveTimingEntries(true);
  if (entries.length >= MAX_USER_TIMING_ENTRIES) {
    entries.shift();
  }
  entries.push(entry);
};

const resolveMarkTimestamp = (markName) => {
  const entries = getActiveTimingEntries(false);
  if (entries !== undefined) {
    for (let i = entries.length - 1; i >= 0; i -= 1) {
      const fields = readEntryFields(entries[i]);
      if (fields.entryType === 'mark' && fields.name === markName) {
        return fields.startTime;
      }
    }
  }
  throw new DOMException(
    `Failed to execute 'measure' on 'Performance': The mark '${markName}' does not exist.`,
    'SyntaxError',
  );
};

const convertMarkOrTimestamp = (value, fieldLabel) => {
  if (typeof value === 'number') {
    if (!Number.isFinite(value) || value < 0) {
      throw new TypeError(
        `Failed to execute 'measure' on 'Performance': Cannot have a negative or non-finite ${fieldLabel} time stamp.`,
      );
    }
    return value;
  }
  return resolveMarkTimestamp(String(value));
};

let performanceObject;
class Performance {
  constructor() {
    throw new TypeError('Illegal constructor');
  }

  get timeOrigin() {
    if (this !== performanceObject) {
      throw new TypeError('Illegal invocation');
    }
    return nativePerformance.timeOrigin;
  }

  now() {
    if (this !== performanceObject) {
      throw new TypeError('Illegal invocation');
    }
    return nativePerformance.now();
  }

  mark(markName, markOptions = undefined) {
    if (this !== performanceObject) {
      throw new TypeError('Illegal invocation');
    }
    if (arguments.length === 0) {
      throw new TypeError(
        "Failed to execute 'mark' on 'Performance': 1 argument required, but only 0 present.",
      );
    }
    const entry = new PerformanceMark(markName, markOptions);
    recordTimingEntry(entry);
    return entry;
  }

  measure(measureName, startOrMeasureOptions = undefined, endMark = undefined) {
    if (this !== performanceObject) {
      throw new TypeError('Illegal invocation');
    }
    if (arguments.length === 0) {
      throw new TypeError(
        "Failed to execute 'measure' on 'Performance': 1 argument required, but only 0 present.",
      );
    }
    const name = String(measureName);
    const isOptionsObject =
      startOrMeasureOptions !== null &&
      (typeof startOrMeasureOptions === 'object' || typeof startOrMeasureOptions === 'function');

    let hasMeasureOptions = false;
    let optDetail;
    let optStart;
    let optDuration;
    let optEnd;
    if (isOptionsObject) {
      optDetail = startOrMeasureOptions.detail;
      optStart = startOrMeasureOptions.start;
      optDuration = startOrMeasureOptions.duration;
      optEnd = startOrMeasureOptions.end;
      hasMeasureOptions =
        optDetail !== undefined ||
        optStart !== undefined ||
        optDuration !== undefined ||
        optEnd !== undefined;
    }

    let startTime;
    let endTime;
    let clonedDetail = null;

    if (hasMeasureOptions) {
      if (endMark !== undefined) {
        throw new TypeError(
          "Failed to execute 'measure' on 'Performance': Cannot pass both a PerformanceMeasureOptions object and an endMark.",
        );
      }
      if (optStart === undefined && optEnd === undefined) {
        throw new TypeError(
          "Failed to execute 'measure' on 'Performance': If a non-empty PerformanceMeasureOptions object is passed, at least one of 'start' or 'end' must be specified.",
        );
      }
      if (optStart !== undefined && optDuration !== undefined && optEnd !== undefined) {
        throw new TypeError(
          "Failed to execute 'measure' on 'Performance': Cannot specify all three of 'start', 'duration', and 'end'.",
        );
      }
      let numericDuration;
      if (optDuration !== undefined) {
        numericDuration = Number(optDuration);
        if (!Number.isFinite(numericDuration)) {
          throw new TypeError(
            "Failed to execute 'measure' on 'Performance': 'duration' must be a finite number.",
          );
        }
      }
      if (optDetail !== undefined) {
        clonedDetail = intrinsicStructuredClone(optDetail);
      }
      const resolvedStart =
        optStart !== undefined ? convertMarkOrTimestamp(optStart, 'start') : undefined;
      if (optEnd !== undefined) {
        endTime = convertMarkOrTimestamp(optEnd, 'end');
      } else if (resolvedStart !== undefined && numericDuration !== undefined) {
        endTime = resolvedStart + numericDuration;
      } else {
        endTime = nativePerformance.now();
      }
      if (resolvedStart !== undefined) {
        startTime = resolvedStart;
      } else if (numericDuration !== undefined && optEnd !== undefined) {
        startTime = endTime - numericDuration;
      } else {
        startTime = 0;
      }
    } else {
      if (endMark !== undefined) {
        endTime = resolveMarkTimestamp(String(endMark));
      } else {
        endTime = nativePerformance.now();
      }
      if (
        startOrMeasureOptions !== undefined &&
        startOrMeasureOptions !== null &&
        !isOptionsObject
      ) {
        startTime = resolveMarkTimestamp(String(startOrMeasureOptions));
      } else {
        startTime = 0;
      }
    }

    const entry = new PerformanceMeasure(
      kInternalPerformanceMeasure,
      name,
      startTime,
      endTime - startTime,
      clonedDetail,
    );
    recordTimingEntry(entry);
    return entry;
  }

  clearMarks(markName = undefined) {
    if (this !== performanceObject) {
      throw new TypeError('Illegal invocation');
    }
    const entries = getActiveTimingEntries(false);
    if (entries === undefined || entries.length === 0) {
      return;
    }
    const targetName = markName === undefined ? undefined : String(markName);
    let writeIdx = 0;
    for (let i = 0; i < entries.length; i += 1) {
      const entry = entries[i];
      const fields = readEntryFields(entry);
      const remove =
        fields.entryType === 'mark' && (targetName === undefined || fields.name === targetName);
      if (!remove) {
        entries[writeIdx] = entry;
        writeIdx += 1;
      }
    }
    entries.length = writeIdx;
  }

  clearMeasures(measureName = undefined) {
    if (this !== performanceObject) {
      throw new TypeError('Illegal invocation');
    }
    const entries = getActiveTimingEntries(false);
    if (entries === undefined || entries.length === 0) {
      return;
    }
    const targetName = measureName === undefined ? undefined : String(measureName);
    let writeIdx = 0;
    for (let i = 0; i < entries.length; i += 1) {
      const entry = entries[i];
      const fields = readEntryFields(entry);
      const remove =
        fields.entryType === 'measure' && (targetName === undefined || fields.name === targetName);
      if (!remove) {
        entries[writeIdx] = entry;
        writeIdx += 1;
      }
    }
    entries.length = writeIdx;
  }

  getEntries() {
    if (this !== performanceObject) {
      throw new TypeError('Illegal invocation');
    }
    const entries = getActiveTimingEntries(false);
    if (entries === undefined || entries.length === 0) {
      return [];
    }
    return [...entries].sort((a, b) => readEntryFields(a).startTime - readEntryFields(b).startTime);
  }

  getEntriesByType(type) {
    if (this !== performanceObject) {
      throw new TypeError('Illegal invocation');
    }
    if (arguments.length === 0) {
      throw new TypeError(
        "Failed to execute 'getEntriesByType' on 'Performance': 1 argument required, but only 0 present.",
      );
    }
    const targetType = String(type);
    const entries = getActiveTimingEntries(false);
    if (entries === undefined || entries.length === 0) {
      return [];
    }
    const filtered = [];
    for (let i = 0; i < entries.length; i += 1) {
      if (readEntryFields(entries[i]).entryType === targetType) {
        filtered.push(entries[i]);
      }
    }
    return filtered.sort((a, b) => readEntryFields(a).startTime - readEntryFields(b).startTime);
  }

  getEntriesByName(name, type = undefined) {
    if (this !== performanceObject) {
      throw new TypeError('Illegal invocation');
    }
    if (arguments.length === 0) {
      throw new TypeError(
        "Failed to execute 'getEntriesByName' on 'Performance': 1 argument required, but only 0 present.",
      );
    }
    const targetName = String(name);
    const targetType = type === undefined ? undefined : String(type);
    const entries = getActiveTimingEntries(false);
    if (entries === undefined || entries.length === 0) {
      return [];
    }
    const filtered = [];
    for (let i = 0; i < entries.length; i += 1) {
      const fields = readEntryFields(entries[i]);
      if (
        fields.name === targetName &&
        (targetType === undefined || fields.entryType === targetType)
      ) {
        filtered.push(entries[i]);
      }
    }
    return filtered.sort((a, b) => readEntryFields(a).startTime - readEntryFields(b).startTime);
  }

  toJSON() {
    return {
      timeOrigin: this.timeOrigin,
    };
  }
}
Object.defineProperty(Performance.prototype, Symbol.toStringTag, {
  configurable: true,
  enumerable: false,
  writable: false,
  value: 'Performance',
});
Object.setPrototypeOf(Performance.prototype, EventTarget.prototype);
performanceObject = Object.freeze(Object.create(Performance.prototype));
EventTarget.prototype.__init.call(performanceObject);
Object.defineProperties(globalThis, {
  Performance: {
    configurable: true,
    writable: true,
    value: Performance,
  },
  PerformanceEntry: {
    configurable: true,
    writable: true,
    value: PerformanceEntry,
  },
  PerformanceMark: {
    configurable: true,
    writable: true,
    value: PerformanceMark,
  },
  PerformanceMeasure: {
    configurable: true,
    writable: true,
    value: PerformanceMeasure,
  },
  performance: {
    configurable: true,
    enumerable: true,
    writable: true,
    value: performanceObject,
  },
});

const consoleSymbolToString = Symbol.prototype.toString;
const consoleDateValueOf = Date.prototype.valueOf;
const consoleDateToISOString = Date.prototype.toISOString;
const consoleRegExpToString = RegExp.prototype.toString;
const consoleArrayBufferByteLengthGet = Object.getOwnPropertyDescriptor(
  ArrayBuffer.prototype,
  'byteLength',
).get;
const consoleMapEntries = Map.prototype.entries;
const consoleMapSizeGet = Object.getOwnPropertyDescriptor(Map.prototype, 'size').get;
const consoleSetValues = Set.prototype.values;
const consoleSetSizeGet = Object.getOwnPropertyDescriptor(Set.prototype, 'size').get;
const consoleObjectKeys = Object.keys;
const consoleParseInt = Number.parseInt;
const consoleParseFloat = Number.parseFloat;
const consoleObjectIs = Object.is;
const consoleArrayIsArray = Array.isArray;
const consoleIsNativeArrayBuffer = core.isArrayBuffer;
const consoleMaxDepth = 4;
const consoleMaxItems = 64;

const safeConsoleToString = (val) => {
  if (typeof val === 'symbol') {
    return consoleSymbolToString.call(val);
  }
  try {
    return String(val);
  } catch {
    return '[Unprintable]';
  }
};

const safeConsoleErrorLabel = (err) => {
  try {
    const name = err?.name;
    return name ? safeConsoleToString(name) : 'Error';
  } catch {
    return 'Error';
  }
};

const consoleErrorField = (error, key, fallback) => {
  try {
    const field = error[key];
    return field === undefined ? fallback : safeConsoleToString(field);
  } catch (err) {
    return `[Thrown: ${safeConsoleErrorLabel(err)}]`;
  }
};

// A throwing getter should only replace its own field in the log.
const formatConsoleProperty = (value, key, seen, depth) => {
  try {
    if (typeof key === 'number' && !(key in value)) return '<empty>';
    return formatConsoleObject(value[key], seen, depth + 1);
  } catch (err) {
    return `[Thrown: ${safeConsoleErrorLabel(err)}]`;
  }
};

const formatConsoleObject = (value, seen, depth) => {
  if (typeof value === 'string') {
    return depth === 0 ? value : JSON.stringify(value);
  }
  if (typeof value === 'symbol') {
    return consoleSymbolToString.call(value);
  }
  if (typeof value === 'bigint') {
    return `${value}n`;
  }
  if (typeof value === 'undefined') {
    return 'undefined';
  }
  if (typeof value === 'function') {
    let fnName = '';
    try {
      const rawName = value.name;
      fnName = rawName ? safeConsoleToString(rawName) : '';
    } catch {
      fnName = '';
    }
    return `[Function: ${fnName || '(anonymous)'}]`;
  }
  if (typeof value === 'number') {
    return consoleObjectIs(value, -0) ? '-0' : String(value);
  }
  if (value === null || typeof value !== 'object') {
    return safeConsoleToString(value);
  }
  if (seen.has(value)) {
    return '[Circular]';
  }
  try {
    if (value instanceof Error) {
      let stack = '';
      try {
        stack = value.stack;
      } catch {
        stack = '';
      }
      if (stack) {
        return safeConsoleToString(stack);
      }
      const errName = consoleErrorField(value, 'name', 'Error');
      const errMsg = consoleErrorField(value, 'message', '');
      return errMsg ? `${errName}: ${errMsg}` : errName;
    }
  } catch {
    // Fall through to generic object formatting if instanceof trap throws.
  }
  try {
    if (value instanceof Date) {
      const t = consoleDateValueOf.call(value);
      return Number.isNaN(t) ? 'Invalid Date' : consoleDateToISOString.call(value);
    }
  } catch {
    // Object.create(Date.prototype) lacks [[DateValue]]; format as ordinary object.
  }
  try {
    if (value instanceof RegExp) {
      return consoleRegExpToString.call(value);
    }
  } catch {
    // Throwing RegExp subclass/prototype getters fall back to ordinary object formatting.
  }
  if (arrayBufferIsView(value)) {
    try {
      const rawTag = value[Symbol.toStringTag] || value.constructor?.name;
      const tag = rawTag ? safeConsoleToString(rawTag) : 'ArrayBufferView';
      if (typeof value.length === 'number') {
        const cap = Math.min(value.length, 32);
        const items = [];
        for (let i = 0; i < cap; i += 1) {
          items.push(safeConsoleToString(value[i]));
        }
        if (value.length > cap) {
          items.push(`... ${value.length - cap} more`);
        }
        return `${tag}(${value.length}) [${items.join(', ')}]`;
      }
      return `${tag}(${value.byteLength})`;
    } catch (err) {
      return `[ArrayBufferView: Thrown ${safeConsoleErrorLabel(err)}]`;
    }
  }
  if (consoleIsNativeArrayBuffer(value)) {
    try {
      return `ArrayBuffer(${consoleArrayBufferByteLengthGet.call(value)})`;
    } catch (err) {
      return `[ArrayBuffer: Thrown ${safeConsoleErrorLabel(err)}]`;
    }
  }
  let isArr = false;
  try {
    isArr = consoleArrayIsArray(value);
  } catch (err) {
    return `[Proxy: Thrown ${safeConsoleErrorLabel(err)}]`;
  }
  if (depth >= consoleMaxDepth) {
    return isArr ? '[Array]' : '[Object]';
  }

  seen.add(value);
  try {
    if (isArr) {
      const len = Number(value.length) || 0;
      const cap = Math.min(len, consoleMaxItems);
      const parts = [];
      for (let i = 0; i < cap; i += 1) {
        parts.push(formatConsoleProperty(value, i, seen, depth));
      }
      if (len > cap) {
        parts.push(`... ${len - cap} more`);
      }
      return `[${parts.join(', ')}]`;
    }
    try {
      if (value instanceof Map) {
        const iter = consoleMapEntries.call(value);
        const size = consoleMapSizeGet.call(value);
        const parts = [];
        let count = 0;
        for (const [k, v] of iter) {
          if (count >= consoleMaxItems) {
            parts.push(`... ${size - count} more`);
            break;
          }
          parts.push(
            `${formatConsoleObject(k, seen, depth + 1)} => ${formatConsoleObject(v, seen, depth + 1)}`,
          );
          count += 1;
        }
        return `Map(${size}) {${parts.length ? ` ${parts.join(', ')} ` : ''}}`;
      }
    } catch {
      // Object.create(Map.prototype) lacks [[MapData]]; fall through to ordinary object.
    }
    try {
      if (value instanceof Set) {
        const iter = consoleSetValues.call(value);
        const size = consoleSetSizeGet.call(value);
        const parts = [];
        let count = 0;
        for (const v of iter) {
          if (count >= consoleMaxItems) {
            parts.push(`... ${size - count} more`);
            break;
          }
          parts.push(formatConsoleObject(v, seen, depth + 1));
          count += 1;
        }
        return `Set(${size}) {${parts.length ? ` ${parts.join(', ')} ` : ''}}`;
      }
    } catch {
      // Object.create(Set.prototype) lacks [[SetData]]; fall through to ordinary object.
    }

    let keys;
    try {
      keys = consoleObjectKeys(value);
    } catch (err) {
      return `{ [Thrown: ${safeConsoleErrorLabel(err)}] }`;
    }
    const cap = Math.min(keys.length, consoleMaxItems);
    const parts = [];
    for (let i = 0; i < cap; i += 1) {
      const key = keys[i];
      const rendered = formatConsoleProperty(value, key, seen, depth);
      parts.push(`${JSON.stringify(key)}: ${rendered}`);
    }
    if (keys.length > cap) {
      parts.push(`... ${keys.length - cap} more`);
    }
    let ctorName = '';
    try {
      const rawCtorName = value.constructor?.name;
      if (typeof rawCtorName === 'string') {
        ctorName = rawCtorName;
      } else if (rawCtorName) {
        ctorName = safeConsoleToString(rawCtorName);
      }
    } catch {
      ctorName = '';
    }
    const tagPrefix = ctorName && ctorName !== 'Object' ? `${ctorName} ` : '';
    return `${tagPrefix}{${parts.join(', ')}}`;
  } finally {
    seen.delete(value);
  }
};

const formatLogValue = (value) => {
  try {
    return formatConsoleObject(value, new WeakSet(), 0);
  } catch (err) {
    return `[Thrown: ${safeConsoleErrorLabel(err)}]`;
  }
};

// WHATWG Console §2.2 Formatter(args) supporting %s, %d, %i, %f, %o, %O, and %%.
const formatConsoleArgs = (args) => {
  if (args.length === 0) {
    return '';
  }
  if (args.length === 1 || typeof args[0] !== 'string') {
    return args.map(formatLogValue).join(' ');
  }
  const template = args[0];
  let argIndex = 1;
  let formatted = '';
  for (let i = 0; i < template.length; i += 1) {
    const ch = template[i];
    if (ch !== '%' || i + 1 >= template.length) {
      formatted += ch;
      continue;
    }
    const spec = template[i + 1];
    if (spec === '%') {
      formatted += '%';
      i += 1;
      continue;
    }
    if (argIndex >= args.length) {
      formatted += ch;
      continue;
    }
    if (spec === 's') {
      const current = args[argIndex++];
      formatted += safeConsoleToString(current);
      i += 1;
    } else if (spec === 'd' || spec === 'i') {
      const current = args[argIndex++];
      if (typeof current === 'symbol') {
        formatted += 'NaN';
      } else if (typeof current === 'bigint') {
        formatted += `${current}`;
      } else {
        formatted += String(consoleParseInt(safeConsoleToString(current), 10));
      }
      i += 1;
    } else if (spec === 'f') {
      const current = args[argIndex++];
      formatted +=
        typeof current === 'symbol'
          ? 'NaN'
          : String(consoleParseFloat(safeConsoleToString(current)));
      i += 1;
    } else if (spec === 'o' || spec === 'O') {
      const current = args[argIndex++];
      formatted += formatLogValue(current);
      i += 1;
    } else {
      formatted += ch;
    }
  }
  if (argIndex < args.length) {
    const rest = [];
    for (let j = argIndex; j < args.length; j += 1) {
      rest.push(formatLogValue(args[j]));
    }
    return formatted.length > 0 ? `${formatted} ${rest.join(' ')}` : rest.join(' ');
  }
  return formatted;
};

const consolePrototype = Object.create(Object.prototype);
const consoleObject = Object.create(consolePrototype);
const consoleCounts = new Map();
const consoleTimers = new Map();
let consoleGroupDepth = 0;

const emitConsole = (level, values) => {
  const prefix = '  '.repeat(consoleGroupDepth);
  core.workerletLog(level, prefix + formatConsoleArgs(values));
};

const defineConsoleMethod = (name, implementation) => {
  Object.defineProperty(consoleObject, name, {
    enumerable: true,
    configurable: true,
    writable: true,
    value: implementation,
  });
};

for (const level of ['debug', 'error', 'info', 'log', 'warn']) {
  defineConsoleMethod(level, (...values) => {
    emitConsole(level, values);
  });
}

defineConsoleMethod('assert', (condition = false, ...values) => {
  if (!condition) {
    if (values.length === 0) {
      emitConsole('error', ['Assertion failed']);
    } else if (typeof values[0] === 'string') {
      values[0] = `Assertion failed: ${values[0]}`;
      emitConsole('error', values);
    } else {
      emitConsole('error', ['Assertion failed', ...values]);
    }
  }
});
defineConsoleMethod('clear', () => {
  consoleGroupDepth = 0;
  emitConsole('clear', []);
});
defineConsoleMethod('count', (label = 'default') => {
  label = String(label);
  const count = (consoleCounts.get(label) ?? 0) + 1;
  consoleCounts.set(label, count);
  emitConsole('log', [`${label}: ${count}`]);
});
defineConsoleMethod('countReset', (label = 'default') => {
  label = String(label);
  if (!consoleCounts.delete(label)) {
    emitConsole('warn', [`countReset: No counter named ${label}`]);
  }
});
defineConsoleMethod('dir', (item, _options) => {
  const prefix = '  '.repeat(consoleGroupDepth);
  core.workerletLog('log', prefix + formatLogValue(item));
});
defineConsoleMethod('dirxml', (...values) => {
  emitConsole('log', values);
});
defineConsoleMethod('group', (...values) => {
  if (values.length > 0) {
    emitConsole('log', values);
  }
  consoleGroupDepth += 1;
});
defineConsoleMethod('groupCollapsed', (...values) => {
  consoleObject.group(...values);
});
defineConsoleMethod('groupEnd', () => {
  consoleGroupDepth = Math.max(0, consoleGroupDepth - 1);
});
defineConsoleMethod('table', (data, properties) => {
  if (properties !== undefined && !Array.isArray(properties)) {
    throw new TypeError('console.table properties must be an array');
  }
  const prefix = '  '.repeat(consoleGroupDepth);
  core.workerletLog('log', prefix + formatLogValue(data));
});
defineConsoleMethod('time', (label = 'default') => {
  label = String(label);
  if (consoleTimers.has(label)) {
    emitConsole('warn', [`Timer ${label} already exists`]);
    return;
  }
  consoleTimers.set(label, performance.now());
});
defineConsoleMethod('timeLog', (label = 'default', ...values) => {
  label = String(label);
  const start = consoleTimers.get(label);
  if (start === undefined) {
    emitConsole('warn', [`timeLog: No such timer: ${label}`]);
    return;
  }
  const prefix = '  '.repeat(consoleGroupDepth);
  const suffix = values.length > 0 ? ` ${values.map(formatLogValue).join(' ')}` : '';
  core.workerletLog('log', `${prefix}${label}: ${performance.now() - start}ms${suffix}`);
});
defineConsoleMethod('timeEnd', (label = 'default') => {
  label = String(label);
  const start = consoleTimers.get(label);
  if (start === undefined) {
    emitConsole('warn', [`timeEnd: No such timer: ${label}`]);
    return;
  }
  consoleTimers.delete(label);
  emitConsole('log', [`${label}: ${performance.now() - start}ms`]);
});
defineConsoleMethod('trace', (...values) => {
  const stack = new Error().stack;
  const formatted = formatConsoleArgs(values);
  const prefix = '  '.repeat(consoleGroupDepth);
  const header = formatted.length > 0 ? `Trace: ${formatted}` : 'Trace';
  core.workerletLog('error', `${prefix}${header}\n${stack}`);
});

Object.defineProperty(consoleObject, Symbol.toStringTag, {
  configurable: true,
  enumerable: false,
  writable: false,
  value: 'console',
});

Object.defineProperty(globalThis, 'console', {
  enumerable: false,
  configurable: true,
  writable: true,
  value: consoleObject,
});

Object.defineProperty(globalThis, 'navigator', {
  enumerable: true,
  configurable: false,
  writable: false,
  value: Object.freeze({ userAgent: 'workerlet-runtime' }),
});

// Runtime microtask and reportError helpers use captured intrinsics so user
// code cannot tamper with Error/Object/String during error reporting.
const microtaskErrorCtor = Error;
const microtaskString = String;
const microtaskOwnDescriptor = Object.getOwnPropertyDescriptor;
const microtaskPrototype = Object.getPrototypeOf;

function formatUncaughtMessage(error) {
  if (error instanceof microtaskErrorCtor) {
    const ownMessage = microtaskOwnDescriptor(error, 'message')?.value;
    const constructor = microtaskOwnDescriptor(microtaskPrototype(error), 'constructor')?.value;
    const errorName = microtaskOwnDescriptor(constructor ?? {}, 'name')?.value || 'Error';
    return (
      `Uncaught ${errorName}` +
      (typeof ownMessage === 'string' && ownMessage ? `: ${ownMessage}` : '')
    );
  }
  return `Uncaught ${microtaskString(error)}`;
}

Object.defineProperty(globalThis, 'reportError', {
  enumerable: true,
  configurable: true,
  writable: true,
  value(error) {
    if (arguments.length === 0) {
      throw new TypeError('reportError requires an argument');
    }
    const stack = new Error().stack ?? '';
    let filename = '';
    let lineno = 0;
    let colno = 0;
    for (const line of stack.split('\n')) {
      if (line.includes('tjs:internal/workerlet-bootstrap')) {
        continue;
      }
      const match = /\((.+):(\d+):(\d+)\)$/.exec(line) ?? /^\s*at (.+):(\d+):(\d+)$/.exec(line);
      // Stripped bootstrap frames have no source location.
      if (match && Number(match[2]) > 0) {
        filename = match[1];
        lineno = Number(match[2]);
        colno = Number(match[3]);
        break;
      }
    }

    const message = formatUncaughtMessage(error);
    const event = new ErrorEvent('error', {
      cancelable: true,
      error,
      message,
      filename,
      lineno,
      colno,
    });
    if (dispatchTrustedEvent(globalThis, event)) {
      consoleObject.error(message);
    }
  },
});

core.defineEventAttribute(Object.getPrototypeOf(globalThis), 'error');

core.workerletInstallMicrotaskReporter((error, location) => {
  try {
    const message = formatUncaughtMessage(error);
    const event = new ErrorEvent('error', {
      error,
      message,
      filename: location[0] === undefined ? 'undefined' : location[0],
      lineno: location[1],
      colno: location[2],
    });
    if (dispatchTrustedEvent(globalThis, event)) consoleObject.error(message);
  } catch (secondary) {
    consoleObject.error(secondary);
  }
});

for (const name of ['ProgressEvent']) {
  delete globalThis[name];
}

const requests = new Map();
const mapGet = Map.prototype.get;
const mapSet = Map.prototype.set;
const mapDelete = Map.prototype.delete;
const mapSizeGet = Object.getOwnPropertyDescriptor(Map.prototype, 'size').get;
const IntrinsicDOMException = globalThis.DOMException;

function ensureRequestState(id) {
  let state = mapGet.call(requests, id);
  if (state === undefined) {
    // 0 = active, 1 = cancelled/timed out, 2 = already settled/unknown
    const status = core.workerletAttachJsRequestState(id);
    const active = status === 0;
    const cancelled = status === 1;
    state = {
      id,
      active,
      abortController: null,
      chunks: null,
      controller: null,
      ended: true,
      waiting: false,
      cancelled,
      cancelReason: cancelled ? new IntrinsicDOMException('Request canceled', 'AbortError') : null,
      responseReader: null,
    };
    if (active) {
      mapSet.call(requests, id, state);
    }
  }
  return state;
}

configureRequestSignalResolver(ensureRequestState);

const formatRuntimeError = (error) => {
  let summary = '';
  let stack = '';
  try {
    summary = String(error);
  } catch {
    summary = 'Error';
  }
  try {
    stack = typeof error?.stack === 'string' ? error.stack : '';
  } catch {
    // A hostile stack getter must not hide the original failure.
  }
  if (!stack) {
    return summary;
  }
  return summary && !stack.includes(summary) ? `${summary}\n${stack}` : stack;
};

function pullRequestBody(state) {
  if (state.chunks.length > 0) {
    const chunk = state.chunks.shift();
    const byteLength = chunk.byteLength;
    state.waiting = false;
    state.controller.enqueue(chunk);
    core.workerletRequestCredit(state.id, byteLength);
  } else if (state.ended) {
    state.waiting = false;
    state.controller.close();
  } else {
    state.waiting = true;
  }
}

const IntrinsicPromise = Promise;
const intrinsicPromisePrototype = IntrinsicPromise.prototype;
const intrinsicPromiseThen = intrinsicPromisePrototype.then;
const intrinsicPromiseResolve = Promise.resolve;
const enqueueMicrotask = globalThis.queueMicrotask;
const intrinsicApply = Reflect.apply;
const funcProto = Function.prototype;
const funcCall = funcProto.call;
const responsePrototype = Response.prototype;
const getObjectPrototype = Object.getPrototypeOf;

function promiseThen(promise, onFulfilled, onRejected) {
  if (funcProto.call === funcCall) {
    return intrinsicPromiseThen.call(promise, onFulfilled, onRejected);
  }
  return intrinsicApply(intrinsicPromiseThen, promise, [onFulfilled, onRejected]);
}

function markRequestSettledJS(state) {
  if (state.active) {
    state.active = false;
    requests.delete(state.id);
  }
}

function settleRequest(state) {
  if (state.active) {
    state.active = false;
    requests.delete(state.id);
    // WP-02 §6.4: settled signal — the last lifecycle bridge.
    // Native marks the token terminal; the post-drain reclaim
    // drops it (or poisons the worker on surviving refs).
    core.workerletRequestSettled(state.id);
  }
}

function failRequest(state, error) {
  if (state.active && !state.cancelled) {
    core.workerletResponseError(state.id, formatRuntimeError(error));
  }
  settleRequest(state);
}

function sendFixedOrFinalResponse(id, response, headers, bytes, hasContentLength, fastSettle) {
  if (
    !hasContentLength &&
    (typeof bytes === 'string' ? bytes.length : bytes.byteLength) <= fixedResponseBodyLimit
  ) {
    if (fastSettle) {
      core.workerletResponseFixed(id, response.status, response.statusText, headers, bytes, true);
    } else {
      core.workerletResponseFixed(id, response.status, response.statusText, headers, bytes);
    }
  } else if (fastSettle) {
    core.workerletResponseFinal(id, response.status, response.statusText, headers, bytes, true);
  } else {
    core.workerletResponseFinal(id, response.status, response.statusText, headers, bytes);
  }
}

async function finishResponseAsync(state, response) {
  const id = state.id;
  if (state.cancelled) {
    if (response instanceof Response && response.body) {
      try {
        await response.body.cancel(state.cancelReason);
      } catch {
        // Cancellation cleanup must not revive the request.
      }
    }
    return;
  }
  if (!(response instanceof Response)) {
    throw new TypeError('application fetch handler must return a Response');
  }

  if (response.status === 101) {
    const upgradeHeaders = bridgeResponseHeaders(response);
    try {
      await transferWebSocket(id, response, upgradeHeaders);
    } catch (error) {
      // Origin/negotiation failures precede 101. The transfer
      // path owns post-commit coupling errors and aborts their
      // transport; it must never append another HTTP response.
      core.workerletResponseFinal(
        id,
        500,
        'WebSocket transfer failed',
        [],
        String(error?.message ?? error),
      );
    }
    return;
  }

  const headers = bridgeResponseHeadersFlat(response);
  const hasContentLength = bridgeResponseHadContentLength();
  const body = response.body;
  if (body && !isStreamInstance(body)) {
    let bytes = null;
    if (body instanceof Uint8Array) {
      bytes = body;
    } else if (typeof body === 'string') {
      bytes = body;
    } else if (body instanceof ArrayBuffer) {
      bytes = new Uint8Array(body);
    } else if (body instanceof Blob) {
      bytes = new Uint8Array(await body.arrayBuffer());
    } else {
      bytes = null;
    }
    if (bytes !== null) {
      sendFixedOrFinalResponse(id, response, headers, bytes, hasContentLength, false);
      return;
    }
  }

  core.workerletResponseHead(id, response.status, response.statusText, headers);

  if (body) {
    const reader = body.getReader();
    state.responseReader = reader;
    try {
      while (true) {
        const result = await reader.read();
        if (result.done || state.cancelled) {
          break;
        }
        // E13a: unblocked writes complete synchronously and
        // return undefined; only credit-blocked writes
        // return a promise to await.
        const pending = core.workerletResponseWrite(id, result.value);
        if (pending !== undefined) {
          await pending;
        }
      }
    } finally {
      if (state.responseReader === reader) {
        state.responseReader = null;
      }
    }
  }
  if (!state.cancelled) {
    core.workerletResponseEnd(id);
  }
}

function pumpStreamResponse(state, response, body) {
  const id = state.id;
  const headers = bridgeResponseHeadersFlat(response);
  core.workerletResponseHead(id, response.status, response.statusText, headers);
  core.workerletPumpStreamResponse(id, state, body);
}

function completeResponseFast(state, response) {
  if (
    response === null ||
    typeof response !== 'object' ||
    (getObjectPrototype(response) !== responsePrototype && !(response instanceof Response))
  ) {
    failRequest(state, new TypeError('application fetch handler must return a Response'));
    return true;
  }
  const fastResult = core.workerletCompleteResponseFast(state.id, response, state);
  if (fastResult !== 0) {
    if (fastResult === 1) {
      markRequestSettledJS(state);
    }
    return true;
  }
  if (response.status !== 101) {
    const fastBody = consumeFastResponseBody(response);
    if (fastBody !== null) {
      const headers = bridgeResponseHeadersFlat(response);
      sendFixedOrFinalResponse(
        state.id,
        response,
        headers,
        fastBody,
        bridgeResponseHadContentLength(),
        true,
      );
      markRequestSettledJS(state);
      return true;
    }
    const streamBody = getFastStreamResponseBody(response);
    if (streamBody !== null) {
      pumpStreamResponse(state, response, streamBody);
      return true;
    }
    if (isNullFastResponseBody(response)) {
      const headers = bridgeResponseHeadersFlat(response);
      core.workerletResponseHead(state.id, response.status, response.statusText, headers);
      core.workerletResponseEnd(state.id, true);
      markRequestSettledJS(state);
      return true;
    }
  }
  return false;
}

function completeResponse(state, response) {
  if (!state.active && !state.cancelled) {
    return;
  }
  if (!state.cancelled) {
    try {
      if (completeResponseFast(state, response)) {
        return;
      }
    } catch (error) {
      failRequest(state, error);
      return;
    }
  }

  const pending = finishResponseAsync(state, response);
  promiseThen(
    pending,
    () => settleRequest(state),
    (error) => failRequest(state, error),
  );
}

function resolveThenableResult(state, result) {
  promiseThen(
    intrinsicApply(intrinsicPromiseResolve, IntrinsicPromise, [result]),
    (response) => completeResponse(state, response),
    (error) => failRequest(state, error),
  );
}

function handleRequestInvocationResult(state, result) {
  if (result !== null && (typeof result === 'object' || typeof result === 'function')) {
    if (result instanceof IntrinsicPromise) {
      promiseThen(
        result,
        (response) => completeResponse(state, response),
        (error) => failRequest(state, error),
      );
      return;
    }
    const thenMethod = result.then;
    if (typeof thenMethod === 'function') {
      resolveThenableResult(state, result);
      return;
    }
  }
  completeResponse(state, result);
}

const beginRequest = (
  handler,
  handlerThis,
  id,
  method,
  url,
  headerEntries,
  flags = 0,
  env,
  executionCtx,
) => {
  if (requests.size !== 0 && requests.has(id)) {
    throw new TypeError(`duplicate request id ${id}`);
  }

  const hasBody = method !== 'GET' && method !== 'HEAD';
  const bodyless = (flags & 1) !== 0;
  const canonicalHeaders = (flags & 2) !== 0;
  const state = {
    id,
    active: true,
    abortController: null,
    chunks: hasBody ? [] : null,
    controller: null,
    ended: !hasBody || bodyless,
    waiting: false,
    cancelled: false,
    cancelReason: null,
    responseReader: null,
  };
  requests.set(id, state);

  let body = null;
  if (hasBody) {
    const StreamCtor = getStreamGlobal('ReadableStream');
    body = new StreamCtor({
      type: 'bytes',
      start(controller) {
        state.controller = controller;
      },
      pull() {
        pullRequestBody(state);
      },
      cancel() {
        state.ended = true;
        state.chunks.length = 0;
      },
    });
  }

  const request = createIncomingRequest(
    url,
    method,
    headerEntries,
    body,
    hasBody,
    state,
    canonicalHeaders,
  );

  // WP-02 §6.2: request identity rides the job-context token captured at
  // enqueue; no JS-side enter/leave is needed (or trusted) anymore.
  enqueueMicrotask(() => {
    try {
      const result =
        executionCtx !== undefined
          ? handler.call(handlerThis, request, env, executionCtx)
          : handler.call(handlerThis, request);
      handleRequestInvocationResult(state, result);
    } catch (error) {
      failRequest(state, error);
    }
  });
};

const requestChunk = (id, chunk) => {
  const state = requests.get(id);
  if (!state || state.ended || !state.controller) {
    throw new TypeError(`request ${id} does not accept body data`);
  }
  if (state.waiting) {
    const byteLength = chunk.byteLength;
    state.waiting = false;
    state.controller.enqueue(chunk);
    core.workerletRequestCredit(id, byteLength);
  } else {
    state.chunks.push(chunk);
  }
};

const requestEnd = (id) => {
  const state = requests.get(id);
  if (!state || state.ended) {
    return;
  }
  state.ended = true;
  if (state.waiting && state.chunks.length === 0) {
    state.waiting = false;
    state.controller.close();
  }
};

const cancelRequest = (id) => {
  const state = requests.get(id);
  if (!state) {
    return;
  }
  state.active = false;
  requests.delete(id);
  state.cancelled = true;
  state.ended = true;
  if (state.chunks !== null) {
    state.chunks.length = 0;
  }
  const reason = new IntrinsicDOMException('Request canceled', 'AbortError');
  state.cancelReason = reason;
  if (state.abortController !== null) {
    state.abortController.abort(reason);
  }
  if (state.responseReader) {
    const reader = state.responseReader;
    state.responseReader = null;
    intrinsicApply(
      intrinsicPromiseThen,
      intrinsicApply(intrinsicPromiseResolve, IntrinsicPromise, [reader.cancel(reason)]),
      [undefined, () => {}],
    );
  }
  if (state.controller) {
    try {
      state.controller.error(reason);
    } catch {
      // The stream may already be closed by the application.
    }
  }
};

// mode: 0 = full invocation result, 1 = resolved/non-thenable value, 2 = already-verified thenable
const handleSlowResult = (id, value, mode) => {
  const state = ensureRequestState(id);
  try {
    if (mode === 1) {
      completeResponse(state, value);
    } else if (mode === 2) {
      resolveThenableResult(state, value);
    } else {
      handleRequestInvocationResult(state, value);
    }
  } catch (error) {
    failRequest(state, error);
  }
};

const failFastRequest = (id, error) => {
  failRequest(ensureRequestState(id), error);
};

const settleJsRequest = (id) => {
  const state = mapGet.call(requests, id);
  if (state !== undefined) {
    state.active = false;
    mapDelete.call(requests, id);
  }
};

const attachStreamReader = (id, reader) => {
  const state = ensureRequestState(id);
  state.responseReader = reader;
  return state;
};

core.workerletInstallBridge(
  beginRequest,
  requestChunk,
  requestEnd,
  cancelRequest,
  handleSlowResult,
  failFastRequest,
  settleJsRequest,
  intrinsicPromiseThen,
  {
    attachStreamReader,
    isFetchChannelStream,
    fetchChannelStreamState,
    closeEventSources(id) {
      eventSourceModule?.closeEventSourcesForRequest(id);
    },
    clearUserTimingScope,
  },
);
let bridgeInstallCount = 0;
if (typeof core.workerletInstallBindingBridge === 'function') {
  core.workerletBindingHttp = {
    applyHttpBodyConsumePlanForBinding,
    createHeadersFromIncomingPairs,
    enableBindingHttpTracking,
    finalizeProxyResponse,
    getPrivateBodyStreamForBinding,
    isGenuineRequest,
    isGenuineResponse,
    markResponseHeadersImmutable,
    prepareHttpBodyConsumePlanForBinding,
    snapshotRequestForBinding,
    snapshotResponseForBinding,
    getStreamGlobal,
    setStreamInstallHook,
    installed() {
      bridgeInstallCount++;
    },
  };
}
if (typeof core.workerletRegisterBindingInitStats === 'function') {
  core.workerletRegisterBindingInitStats(() => {
    const http = getBindingHttpTrackingStats();
    return [
      bridgeInstallCount,
      http.enabled ? 1 : 0,
      http.requestsRegistered,
      http.responsesRegistered,
      mapSizeGet.call(requests),
    ];
  });
}

const allowedGlobals = new Set(profileGlobalNames);
for (const name of Object.getOwnPropertyNames(globalThis)) {
  if (allowedGlobals.has(name)) {
    continue;
  }
  const descriptor = Object.getOwnPropertyDescriptor(globalThis, name);
  if (!descriptor?.configurable || !delete globalThis[name]) {
    throw new TypeError(`unexpected non-removable global: ${name}`);
  }
}
for (const name of profileGlobalNames) {
  if (!Object.prototype.hasOwnProperty.call(globalThis, name)) {
    throw new TypeError(`required profile global is missing: ${name}`);
  }
}
