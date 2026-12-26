// WHATWG EventSource + workerd-aligned EventSource.from(readableStream),
// bounded by response production finality and a 1 MiB per-event hard cap.
// https://html.spec.whatwg.org/multipage/server-sent-events.html

import core from 'tjs:internal/core';
import { defineEventAttribute } from 'txiki-polyfills/event-target.js';
import { MessageEvent } from './events.js';
import { fetchEventSource } from './fetch.js';
import { runtimeIntrinsics } from './runtime-intrinsics.js';
import { isStreamInstance } from './stream-globals.js';

const DEFAULT_RECONNECT_TIME = 3000;
const MAX_SINGLE_EVENT_BYTES = 1024 * 1024; // 1 MiB independent single-event hard cap

const IntrinsicAbortController = runtimeIntrinsics.AbortController;
const IntrinsicDOMException = runtimeIntrinsics.DOMException;
const IntrinsicEvent = runtimeIntrinsics.Event;
const IntrinsicEventTarget = runtimeIntrinsics.EventTarget;
const IntrinsicTextDecoder = runtimeIntrinsics.TextDecoder;
const IntrinsicTextEncoder = runtimeIntrinsics.TextEncoder;
const sharedTextEncoder = new IntrinsicTextEncoder();
const textEncoderEncode = runtimeIntrinsics.textEncoderEncode;
const sharedUtf8Decoder = new IntrinsicTextDecoder('utf-8', { ignoreBOM: true });
const textDecoderDecode = runtimeIntrinsics.textDecoderDecode;
const IntrinsicURL = runtimeIntrinsics.URL;
const IntrinsicUint8Array = runtimeIntrinsics.Uint8Array;
const IntrinsicTypeError = runtimeIntrinsics.TypeError;
const objectDefineProperties = runtimeIntrinsics.objectDefineProperties;
const IntrinsicMap = runtimeIntrinsics.Map;
const IntrinsicSet = runtimeIntrinsics.Set;
const mapGet = runtimeIntrinsics.mapGet;
const mapSet = runtimeIntrinsics.mapSet;
const mapDelete = runtimeIntrinsics.mapDelete;
const mapValues = runtimeIntrinsics.mapValues;
const setAdd = runtimeIntrinsics.setAdd;
const setDelete = runtimeIntrinsics.setDelete;

const nativeSetTimeout = core.setTimeout;
const nativeSetTimeoutUnref = core.setTimeoutUnref;
const nativeClearTimeout = core.clearTimeout;
const nativeCurrentRequestId = core.workerletCurrentRequestId;

// Track live EventSource instances by request_id (0 = stream-only created outside a request).
const activeByRequest = new IntrinsicMap();
const kFromStream = Symbol('workerlet.eventsource.fromStream');

function sanitizeUtf8HeaderValue(str) {
  return str.length === 0
    ? ''
    : textDecoderDecode.call(sharedUtf8Decoder, textEncoderEncode.call(sharedTextEncoder, str));
}

function utf8ByteLength(str) {
  return str.length === 0 ? 0 : textEncoderEncode.call(sharedTextEncoder, str).byteLength;
}

function registerInstance(requestId, instance) {
  let group = mapGet.call(activeByRequest, requestId);
  if (group === undefined) {
    group = new IntrinsicSet();
    mapSet.call(activeByRequest, requestId, group);
  }
  setAdd.call(group, instance);
}

function unregisterInstance(requestId, instance) {
  const group = mapGet.call(activeByRequest, requestId);
  if (group !== undefined) {
    setDelete.call(group, instance);
    if (group.size === 0) {
      mapDelete.call(activeByRequest, requestId);
    }
  }
}

export function closeEventSourcesForRequest(requestId) {
  if (requestId === 0) {
    const snapshot = [];
    for (const group of mapValues.call(activeByRequest)) {
      for (const instance of group) {
        snapshot.push(instance);
      }
    }
    for (const instance of snapshot) {
      try {
        instance.close();
      } catch {
        // Teardown must not throw back into native finality hooks.
      }
    }
    return;
  }
  const group = mapGet.call(activeByRequest, requestId);
  if (group === undefined) {
    return;
  }
  const snapshot = Array.from(group);
  for (const instance of snapshot) {
    try {
      instance.close();
    } catch {
      // Teardown must not throw back into native finality hooks.
    }
  }
}

export class EventSource extends IntrinsicEventTarget {
  static CONNECTING = 0;
  static OPEN = 1;
  static CLOSED = 2;

  #url = '';
  #withCredentials = false;
  #readyState = EventSource.CONNECTING;
  #requestId = 0;
  #streamOnly = false;
  #abortController = null;
  #activeReader = null;
  #reconnectTimer = null;
  #dispatchTimer = null;
  #dispatchResolve = null;
  #reconnectTime = DEFAULT_RECONNECT_TIME;
  #origin = '';
  #closed = false;

  // Incremental UTF-8 & SSE parser state.
  #decoder = null;
  #sawFirstChunk = false;
  #lineBuffer = '';
  #lineBufferBytes = 0;
  #dataBuffer = '';
  #dataBufferBytes = 0;
  #eventTypeBuffer = '';
  #eventTypeBytes = 0;
  #lastEventId = '';
  #lastEventIdBuffer = '';
  #lastEventIdBytes = 0;
  #trailingCR = false;

  constructor(url, eventSourceInitDict = {}) {
    super();

    if (url === kFromStream) {
      const stream = eventSourceInitDict;
      const reqId =
        typeof nativeCurrentRequestId === 'function' ? Number(nativeCurrentRequestId()) : 0;
      this.#requestId = reqId;
      this.#streamOnly = true;
      this.#url = '';
      this.#withCredentials = false;
      this.#origin = '';
      this.#readyState = EventSource.OPEN;
      registerInstance(this.#requestId, this);
      queueMicrotask(() => {
        this.#consumeStream(stream, false).catch(() => {});
      });
      return;
    }

    if (arguments.length === 0) {
      throw new IntrinsicTypeError(
        "Failed to construct 'EventSource': 1 argument required, but only 0 present.",
      );
    }

    const reqId =
      typeof nativeCurrentRequestId === 'function' ? Number(nativeCurrentRequestId()) : 0;
    if (reqId === 0) {
      throw new IntrinsicTypeError(
        'WORKERLET_TOP_LEVEL_IO_DENIED: EventSource is not allowed during top-level module evaluation',
      );
    }

    let urlRecord;
    try {
      urlRecord = new IntrinsicURL(String(url));
    } catch {
      throw new IntrinsicDOMException(`Cannot open an EventSource to '${url}'.`, 'SyntaxError');
    }

    if (urlRecord.protocol !== 'http:' && urlRecord.protocol !== 'https:') {
      throw new IntrinsicTypeError(`Unsupported EventSource protocol: ${urlRecord.protocol}`);
    }

    this.#requestId = reqId;
    this.#url = urlRecord.href;
    this.#withCredentials = Boolean(eventSourceInitDict?.withCredentials);
    this.#readyState = EventSource.CONNECTING;
    registerInstance(this.#requestId, this);

    queueMicrotask(() => {
      this.#connect().catch(() => {});
    });
  }

  static from(readableStream) {
    if (!isStreamInstance(readableStream)) {
      throw new IntrinsicTypeError(
        "Failed to execute 'from' on 'EventSource': parameter 1 is not of type 'ReadableStream'.",
      );
    }
    return new EventSource(kFromStream, readableStream);
  }

  get url() {
    return this.#url;
  }

  get withCredentials() {
    return this.#withCredentials;
  }

  get readyState() {
    return this.#readyState;
  }

  close() {
    if (this.#closed) {
      return;
    }
    this.#closed = true;
    this.#readyState = EventSource.CLOSED;
    unregisterInstance(this.#requestId, this);

    if (this.#reconnectTimer !== null) {
      nativeClearTimeout(this.#reconnectTimer);
      this.#reconnectTimer = null;
    }

    if (this.#dispatchTimer !== null) {
      nativeClearTimeout(this.#dispatchTimer);
      this.#dispatchTimer = null;
    }

    if (this.#dispatchResolve !== null) {
      const resolve = this.#dispatchResolve;
      this.#dispatchResolve = null;
      resolve();
    }

    if (this.#abortController !== null) {
      const controller = this.#abortController;
      this.#abortController = null;
      try {
        controller.abort();
      } catch {
        // Already aborted.
      }
    }

    if (this.#activeReader !== null) {
      const reader = this.#activeReader;
      this.#activeReader = null;
      try {
        const p = reader.cancel();
        if (p && typeof p.catch === 'function') {
          p.catch(() => {});
        }
      } catch {
        // Already closed/errored.
      }
    }
  }

  #resetParserForConnection() {
    // Keep ignoreBOM: true so TextDecoder never strips BOMs independently;
    // #feedText owns stripping at most one leading U+FEFF across all input
    // representations and chunk boundaries (WHATWG HTML parsing-an-event-stream).
    this.#decoder = new IntrinsicTextDecoder('utf-8', { ignoreBOM: true });
    this.#sawFirstChunk = false;
    this.#lineBuffer = '';
    this.#lineBufferBytes = 0;
    this.#dataBuffer = '';
    this.#dataBufferBytes = 0;
    this.#eventTypeBuffer = '';
    this.#eventTypeBytes = 0;
    this.#lastEventIdBuffer = this.#lastEventId;
    this.#lastEventIdBytes = 0;
    this.#trailingCR = false;
  }

  #currentEventBytes() {
    return (
      this.#lineBufferBytes + this.#dataBufferBytes + this.#eventTypeBytes + this.#lastEventIdBytes
    );
  }

  #enforceEventLimit() {
    if (this.#currentEventBytes() > MAX_SINGLE_EVENT_BYTES) {
      this.#failConnection();
      return false;
    }
    return true;
  }

  async #connect() {
    if (this.#closed || this.#readyState === EventSource.CLOSED) {
      return;
    }

    this.#resetParserForConnection();

    const controller = new IntrinsicAbortController();
    this.#abortController = controller;

    let response;
    try {
      response = await fetchEventSource(this.#url, {
        withCredentials: this.#withCredentials,
        signal: controller.signal,
        lastEventId: sanitizeUtf8HeaderValue(this.#lastEventId),
      });
    } catch {
      this.#reconnect();
      return;
    }

    if (this.#closed || this.#readyState === EventSource.CLOSED) {
      await this.#cancelBody(response);
      return;
    }

    const mime = (response.headers.get('content-type') ?? '').split(';', 1)[0].trim().toLowerCase();
    if (response.status !== 200 || mime !== 'text/event-stream' || response.body === null) {
      await this.#cancelBody(response);
      this.#failConnection();
      return;
    }

    this.#readyState = EventSource.OPEN;
    try {
      this.#origin = new IntrinsicURL(response.url || this.#url).origin;
    } catch {
      this.#origin = new IntrinsicURL(this.#url).origin;
    }

    this.dispatchEvent(new IntrinsicEvent('open'));
    if (this.#closed || this.#readyState === EventSource.CLOSED) {
      await this.#cancelBody(response);
      return;
    }

    await this.#consumeStream(response.body, true);
  }

  async #consumeStream(stream, allowReconnect) {
    if (this.#closed || this.#readyState === EventSource.CLOSED) {
      try {
        await stream.cancel();
      } catch {
        // Ignore already locked/closed.
      }
      return;
    }

    if (this.#decoder === null) {
      this.#resetParserForConnection();
    }

    let reader;
    try {
      reader = stream.getReader();
    } catch {
      this.#failConnection();
      return;
    }
    this.#activeReader = reader;

    let errored = false;
    try {
      while (!this.#closed && this.#readyState !== EventSource.CLOSED) {
        const { done, value } = await reader.read();
        if (done) {
          break;
        }
        if (this.#closed || this.#readyState === EventSource.CLOSED) {
          break;
        }
        let text;
        if (typeof value === 'string') {
          text = value;
        } else if (value instanceof IntrinsicUint8Array) {
          text = this.#decoder.decode(value, { stream: true });
        } else if (ArrayBuffer.isView(value)) {
          text = this.#decoder.decode(
            new IntrinsicUint8Array(value.buffer, value.byteOffset, value.byteLength),
            { stream: true },
          );
        } else {
          this.#failConnection();
          return;
        }
        if (!(await this.#feedText(text))) {
          return;
        }
      }

      if (!this.#closed && this.#readyState !== EventSource.CLOSED) {
        const tail = this.#decoder.decode();
        if (tail.length > 0 && !(await this.#feedText(tail))) {
          return;
        }
        // Any trailing CR already terminated its line when scanned; at EOF,
        // pending data without a subsequent blank line must be discarded.
        this.#trailingCR = false;
      }
    } catch {
      errored = true;
    } finally {
      if (this.#activeReader === reader) {
        this.#activeReader = null;
      }
      if (this.#closed || this.#readyState === EventSource.CLOSED) {
        try {
          await reader.cancel();
        } catch {
          // Already canceled/closed.
        }
      } else {
        try {
          reader.releaseLock();
        } catch {
          // Ignore.
        }
      }
    }

    if (this.#closed || this.#readyState === EventSource.CLOSED) {
      return;
    }

    // Drain any listener-queued microtasks (such as Promise.resolve().then(() => es.close()))
    // before transitioning into reconnect or clean EOF close.
    await this.#yieldEventTask();
    if (this.#closed || this.#readyState === EventSource.CLOSED) {
      return;
    }

    if (allowReconnect) {
      this.#reconnect();
    } else if (errored) {
      this.#failConnection();
    } else {
      // Stream-only EventSource.from() ends cleanly when its input stream closes.
      this.close();
    }
  }

  async #cancelBody(response) {
    try {
      await response.body?.cancel();
    } catch {
      // Already errored/closed.
    }
  }

  #reconnect() {
    if (this.#closed || this.#readyState === EventSource.CLOSED || this.#streamOnly) {
      return;
    }

    this.#readyState = EventSource.CONNECTING;
    this.dispatchEvent(new IntrinsicEvent('error'));

    if (this.#closed || this.#readyState === EventSource.CLOSED) {
      return;
    }

    this.#reconnectTimer = nativeSetTimeoutUnref(() => {
      this.#reconnectTimer = null;
      if (this.#closed || this.#readyState === EventSource.CLOSED) {
        return;
      }
      this.#connect().catch(() => {});
    }, this.#reconnectTime);
  }

  #failConnection() {
    if (this.#closed || this.#readyState === EventSource.CLOSED) {
      return;
    }
    this.close();
    this.dispatchEvent(new IntrinsicEvent('error'));
  }

  async #feedText(chunk) {
    if (chunk.length === 0) {
      return true;
    }
    if (!this.#sawFirstChunk) {
      this.#sawFirstChunk = true;
      if (chunk.charCodeAt(0) === 0xfeff) {
        chunk = chunk.slice(1);
        if (chunk.length === 0) {
          return true;
        }
      }
    }

    let pos = 0;
    if (this.#trailingCR) {
      this.#trailingCR = false;
      if (chunk.charCodeAt(0) === 0x0a) {
        pos = 1;
      }
    }

    let segStart = pos;
    const len = chunk.length;
    while (segStart < len) {
      const nl = chunk.indexOf('\n', segStart);
      const cr = chunk.indexOf('\r', segStart);
      let eol = -1;
      if (nl !== -1 && (cr === -1 || nl < cr)) {
        eol = nl;
      } else if (cr !== -1) {
        eol = cr;
      }
      if (eol === -1) {
        const tail = chunk.slice(segStart);
        this.#lineBuffer += tail;
        this.#lineBufferBytes += utf8ByteLength(tail);
        if (!this.#enforceEventLimit()) {
          return false;
        }
        break;
      }
      if (eol > segStart) {
        const piece = chunk.slice(segStart, eol);
        this.#lineBuffer += piece;
        this.#lineBufferBytes += utf8ByteLength(piece);
        if (!this.#enforceEventLimit()) {
          return false;
        }
      }
      const line = this.#lineBuffer;
      this.#lineBuffer = '';
      this.#lineBufferBytes = 0;
      if (!(await this.#processLine(line))) {
        return false;
      }
      if (this.#closed || this.#readyState === EventSource.CLOSED) {
        return false;
      }
      if (eol === cr) {
        if (eol + 1 < len) {
          segStart = chunk.charCodeAt(eol + 1) === 0x0a ? eol + 2 : eol + 1;
        } else {
          this.#trailingCR = true;
          segStart = len;
        }
      } else {
        segStart = eol + 1;
      }
    }

    return true;
  }

  async #processLine(line) {
    if (line === '') {
      await this.#dispatchMessage();
      return true;
    }

    if (line.charCodeAt(0) === 0x3a) {
      return true;
    }

    const colon = line.indexOf(':');
    let field;
    let value;
    if (colon === -1) {
      field = line;
      value = '';
    } else {
      field = line.slice(0, colon);
      value = line.slice(colon + 1);
      if (value.charCodeAt(0) === 0x20) {
        value = value.slice(1);
      }
    }

    return this.#processField(field, value);
  }

  #processField(field, value) {
    switch (field) {
      case 'event':
        this.#eventTypeBuffer = value;
        this.#eventTypeBytes = utf8ByteLength(value);
        return this.#enforceEventLimit();
      case 'data':
        this.#dataBuffer += value + '\n';
        this.#dataBufferBytes += utf8ByteLength(value) + 1;
        return this.#enforceEventLimit();
      case 'id':
        if (!value.includes('\u0000')) {
          this.#lastEventIdBuffer = value;
          this.#lastEventIdBytes = utf8ByteLength(value);
          return this.#enforceEventLimit();
        }
        return true;
      case 'retry':
        if (/^[0-9]+$/.test(value)) {
          this.#reconnectTime = parseInt(value, 10);
        }
        return true;
      default:
        return true;
    }
  }

  #yieldEventTask() {
    if (this.#closed || this.#readyState === EventSource.CLOSED) {
      return Promise.resolve();
    }
    return new Promise((resolve) => {
      this.#dispatchResolve = resolve;
      this.#dispatchTimer = nativeSetTimeout(() => {
        this.#dispatchTimer = null;
        this.#dispatchResolve = null;
        resolve();
      }, 0);
    });
  }

  async #dispatchMessage() {
    this.#lastEventId = this.#lastEventIdBuffer;
    this.#lastEventIdBytes = 0;

    if (this.#dataBuffer === '') {
      this.#eventTypeBuffer = '';
      this.#eventTypeBytes = 0;
      return;
    }

    let data = this.#dataBuffer;
    if (data.charCodeAt(data.length - 1) === 0x0a) {
      data = data.slice(0, -1);
    }

    const type = this.#eventTypeBuffer || 'message';
    const lastEventId = this.#lastEventId;
    this.#dataBuffer = '';
    this.#dataBufferBytes = 0;
    this.#eventTypeBuffer = '';
    this.#eventTypeBytes = 0;

    // HTML Living Standard §9.2.6 ("Dispatch the event"): queue a task so each
    // event runs in its own task turn and microtasks scheduled by an earlier
    // listener (including close()) drain before any subsequent event in the
    // same chunk is delivered.
    await this.#yieldEventTask();

    if (this.#closed || this.#readyState === EventSource.CLOSED) {
      return;
    }

    this.dispatchEvent(
      new MessageEvent(type, {
        data,
        origin: this.#origin,
        lastEventId,
      }),
    );
  }
}

objectDefineProperties(EventSource.prototype, {
  CONNECTING: { value: 0, enumerable: true },
  OPEN: { value: 1, enumerable: true },
  CLOSED: { value: 2, enumerable: true },
  [Symbol.toStringTag]: { value: 'EventSource', configurable: true },
});

defineEventAttribute(EventSource.prototype, 'open');
defineEventAttribute(EventSource.prototype, 'message');
defineEventAttribute(EventSource.prototype, 'error');
