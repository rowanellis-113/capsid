// HTML Standard MessageChannel / MessagePort implementation.
import core from 'tjs:internal/core';
import { cloneForMessagePort } from './dom-exception.js';
import { MessageEvent, registerMessagePort } from './events.js';
import { defineEventAttribute, dispatchTrustedEvent } from 'txiki-polyfills/event-target.js';

const portConstruction = Symbol('MessageChannel port');
const NativePromise = globalThis.Promise;
const NativeSet = globalThis.Set;
const NativeMap = globalThis.Map;
const NativeWeakMap = globalThis.WeakMap;
const symIterator = Symbol.iterator;
const fnCall = Function.prototype.call;
const nativePromiseThen = NativePromise.prototype.then;
const resolvedPromise = new NativePromise((resolve) => {
  resolve(undefined);
});
const promiseThen = (p, onFulfilled, onRejected) =>
  fnCall.call(nativePromiseThen, p, onFulfilled, onRejected);
const arrayPush = (a, v) => fnCall.call(Array.prototype.push, a, v);
const arraySplice = (a, start, count) => fnCall.call(Array.prototype.splice, a, start, count);
const setHas = (s, v) => fnCall.call(NativeSet.prototype.has, s, v);
const setAdd = (s, v) => fnCall.call(NativeSet.prototype.add, s, v);
const mapGet = (m, k) => fnCall.call(NativeMap.prototype.get, m, k);
const mapSet = (m, k, v) => fnCall.call(NativeMap.prototype.set, m, k, v);
const weakMapHas = (wm, k) => fnCall.call(NativeWeakMap.prototype.has, wm, k);
const weakMapGet = (wm, k) => fnCall.call(NativeWeakMap.prototype.get, wm, k);
const weakMapSet = (wm, k, v) => fnCall.call(NativeWeakMap.prototype.set, wm, k, v);
const portState = new NativeWeakMap();
const scheduleMacrotask = globalThis.setTimeout;
const arrayBufferDetached = Object.getOwnPropertyDescriptor(ArrayBuffer.prototype, 'detached').get;

function isMessagePort(value) {
  return value !== null && typeof value === 'object' && weakMapHas(portState, value);
}

function getPortState(port) {
  const state = weakMapGet(portState, port);
  if (!state) {
    throw new TypeError('Illegal invocation: receiver is not a MessagePort.');
  }
  return state;
}

function collectIterable(iterable) {
  const items = [];
  const iterator = fnCall.call(iterable[symIterator], iterable);
  const nextFn = iterator.next;
  while (true) {
    const step = fnCall.call(nextFn, iterator);
    if (step.done) break;
    arrayPush(items, step.value);
  }
  return items;
}

function parseTransferList(transferOrOptions) {
  if (transferOrOptions === undefined) {
    return [];
  }
  if (
    transferOrOptions === null ||
    (typeof transferOrOptions !== 'object' && typeof transferOrOptions !== 'function')
  ) {
    throw new TypeError('postMessage transfer argument must be a sequence or options dictionary.');
  }
  const iter = transferOrOptions[symIterator];
  if (typeof iter === 'function') {
    return collectIterable(transferOrOptions);
  }
  if ('transfer' in transferOrOptions && transferOrOptions.transfer !== undefined) {
    const raw = transferOrOptions.transfer;
    if (raw === null || (typeof raw !== 'object' && typeof raw !== 'function')) {
      throw new TypeError('StructuredSerializeOptions.transfer must be a sequence.');
    }
    return collectIterable(raw);
  }
  return [];
}

function scheduleMessageDelivery(port, state, entry) {
  scheduleMacrotask(() => {
    if (!state.started || state.closed) {
      return;
    }
    dispatchTrustedEvent(
      port,
      new MessageEvent('message', {
        data: entry.data,
        source: null,
        ports: entry.ports,
      }),
    );
  }, 0);
}

function flushQueuedMessages(port, state) {
  if (!state.started || state.closed || state.queue.length === 0) {
    return;
  }
  const pending = arraySplice(state.queue, 0, state.queue.length);
  for (let i = 0; i < pending.length; ++i) {
    const entry = pending[i];
    if (typeof entry.release === 'function') {
      const release = entry.release;
      entry.release = null;
      state.flushingCount += 1;
      release({ port, state });
    } else {
      scheduleMessageDelivery(port, state, entry);
    }
  }
}

class MessagePort extends EventTarget {
  constructor(token) {
    super();
    if (token !== portConstruction) {
      throw new TypeError('Illegal constructor');
    }
    registerMessagePort(this);
    weakMapSet(portState, this, {
      entangled: null,
      closed: false,
      started: false,
      flushingCount: 0,
      queue: [],
    });
  }

  get [Symbol.toStringTag]() {
    return 'MessagePort';
  }

  postMessage(data, transferOrOptions) {
    const state = getPortState(this);
    const target = state.entangled;
    const rawTransfer = parseTransferList(transferOrOptions);

    // Validate the entire transfer list before cloning or detaching anything.
    const seenTransfer = new NativeSet();
    const transferBuffers = [];
    const transferPorts = [];
    const portPlaceholders = new NativeMap();

    for (let i = 0; i < rawTransfer.length; ++i) {
      const item = rawTransfer[i];
      if (item === null || (typeof item !== 'object' && typeof item !== 'function')) {
        throw new DOMException('Transfer list entry must be an object.', 'DataCloneError');
      }
      if (setHas(seenTransfer, item)) {
        throw new DOMException('Duplicate value in transfer list.', 'DataCloneError');
      }
      setAdd(seenTransfer, item);

      if (isMessagePort(item)) {
        if (item === this || (target !== null && item === target)) {
          throw new DOMException(
            'Cannot transfer the source or target MessagePort.',
            'DataCloneError',
          );
        }
        const itemState = weakMapGet(portState, item);
        if (itemState.closed) {
          throw new DOMException('Cannot transfer a closed MessagePort.', 'DataCloneError');
        }
        arrayPush(transferPorts, item);
        mapSet(portPlaceholders, item, { copy: undefined });
      } else if (core.isArrayBuffer(item)) {
        if (fnCall.call(arrayBufferDetached, item)) {
          throw new DOMException('Cannot transfer a detached ArrayBuffer.', 'DataCloneError');
        }
        arrayPush(transferBuffers, item);
      } else {
        throw new DOMException('Value in transfer list is not transferable.', 'DataCloneError');
      }
    }

    // Serialize payload and atomically validate/transfer ArrayBuffers before
    // neutering any MessagePorts.
    const finalizeClone = cloneForMessagePort(
      data,
      transferBuffers,
      portPlaceholders,
      isMessagePort,
    );

    const deliveredPorts = [];
    for (let i = 0; i < transferPorts.length; ++i) {
      const oldPort = transferPorts[i];
      const oldState = weakMapGet(portState, oldPort);
      const newPort = new MessagePort(portConstruction);
      const newState = weakMapGet(portState, newPort);
      if (oldState.entangled !== null) {
        const partner = oldState.entangled;
        const partnerState = weakMapGet(portState, partner);
        partnerState.entangled = newPort;
        newState.entangled = partner;
        oldState.entangled = null;
      }
      if (oldState.queue.length > 0) {
        newState.queue = oldState.queue;
        oldState.queue = [];
      }
      oldState.closed = true;
      mapGet(portPlaceholders, oldPort).copy = newPort;
      arrayPush(deliveredPorts, newPort);
    }

    const clonedData = finalizeClone();

    if (target === null) {
      return;
    }
    const targetState = weakMapGet(portState, target);
    if (!targetState || targetState.closed) {
      return;
    }
    if (targetState.started) {
      const entry = { data: clonedData, ports: deliveredPorts, release: null };
      if (targetState.flushingCount > 0) {
        // Keep strict FIFO ordering with pre-start messages flushing via
        // microtasks while still capturing this sender's AsyncLocalStorage
        // snapshot and RequestToken.
        targetState.flushingCount += 1;
        promiseThen(resolvedPromise, () => {
          targetState.flushingCount -= 1;
          if (targetState.closed) return;
          scheduleMessageDelivery(target, targetState, entry);
        });
      } else {
        // Schedule immediately in the sender's macrotask context so concurrent
        // requests posting to a shared MessagePort never coalesce under an
        // earlier sender's AsyncLocalStorage snapshot (ALS-ISO-01).
        scheduleMessageDelivery(target, targetState, entry);
      }
    } else {
      // RA-P1-5: Capture the sender's AsyncLocalStorage snapshot and RequestToken
      // via a per-message Promise reaction registered at postMessage() time so
      // delivery when port.start() runs later stays attributed to the sender.
      let releaseFn;
      const gate = new NativePromise((resolve) => {
        releaseFn = resolve;
      });
      const entry = { data: clonedData, ports: deliveredPorts, release: releaseFn };
      promiseThen(gate, (dest) => {
        if (!dest) return;
        dest.state.flushingCount -= 1;
        if (dest.state.closed) return;
        scheduleMessageDelivery(dest.port, dest.state, entry);
      });
      arrayPush(targetState.queue, entry);
    }
  }

  start() {
    const state = getPortState(this);
    if (!state.started) {
      state.started = true;
      flushQueuedMessages(this, state);
    }
  }

  close() {
    const state = getPortState(this);
    if (state.closed) return;
    state.closed = true;
    const dropped = arraySplice(state.queue, 0, state.queue.length);
    for (let i = 0; i < dropped.length; ++i) {
      if (typeof dropped[i].release === 'function') {
        const release = dropped[i].release;
        dropped[i].release = null;
        release(null);
      }
    }
    if (state.entangled !== null) {
      const partnerState = weakMapGet(portState, state.entangled);
      if (partnerState) {
        partnerState.entangled = null;
      }
      state.entangled = null;
    }
  }
}

defineEventAttribute(MessagePort.prototype, 'message');
const origOnMessageDesc = Object.getOwnPropertyDescriptor(MessagePort.prototype, 'onmessage');
Object.defineProperty(MessagePort.prototype, 'onmessage', {
  configurable: true,
  enumerable: true,
  get: origOnMessageDesc.get,
  set(value) {
    origOnMessageDesc.set.call(this, value);
    this.start();
  },
});

defineEventAttribute(MessagePort.prototype, 'messageerror');

class MessageChannel {
  get [Symbol.toStringTag]() {
    return 'MessageChannel';
  }

  constructor() {
    const port1 = new MessagePort(portConstruction);
    const port2 = new MessagePort(portConstruction);
    portState.get(port1).entangled = port2;
    portState.get(port2).entangled = port1;
    this.port1 = port1;
    this.port2 = port2;
  }
}

Object.defineProperties(globalThis, {
  MessageChannel: {
    enumerable: true,
    configurable: true,
    writable: true,
    value: MessageChannel,
  },
  MessagePort: {
    enumerable: true,
    configurable: true,
    writable: true,
    value: MessagePort,
  },
});
