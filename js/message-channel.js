// HTML Standard MessageChannel / MessagePort implementation.
import core from 'tjs:internal/core';
import { cloneForMessagePort } from './dom-exception.js';
import { MessageEvent, registerMessagePort } from './events.js';
import { defineEventAttribute, dispatchTrustedEvent } from 'txiki-polyfills/event-target.js';

const portConstruction = Symbol('MessageChannel port');
const portState = new WeakMap();
const scheduleMacrotask = globalThis.setTimeout;
const arrayBufferDetached = Object.getOwnPropertyDescriptor(ArrayBuffer.prototype, 'detached').get;

function isMessagePort(value) {
  return value !== null && typeof value === 'object' && portState.has(value);
}

function getPortState(port) {
  const state = portState.get(port);
  if (!state) {
    throw new TypeError('Illegal invocation: receiver is not a MessagePort.');
  }
  return state;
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
  const iter = transferOrOptions[Symbol.iterator];
  if (typeof iter === 'function') {
    const items = [];
    for (const item of transferOrOptions) {
      items.push(item);
    }
    return items;
  }
  if ('transfer' in transferOrOptions && transferOrOptions.transfer !== undefined) {
    const raw = transferOrOptions.transfer;
    if (raw === null || (typeof raw !== 'object' && typeof raw !== 'function')) {
      throw new TypeError('StructuredSerializeOptions.transfer must be a sequence.');
    }
    const items = [];
    for (const item of raw) {
      items.push(item);
    }
    return items;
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
  const pending = state.queue.splice(0, state.queue.length);
  for (let i = 0; i < pending.length; ++i) {
    scheduleMessageDelivery(port, state, pending[i]);
  }
}

class MessagePort extends EventTarget {
  constructor(token) {
    super();
    if (token !== portConstruction) {
      throw new TypeError('Illegal constructor');
    }
    registerMessagePort(this);
    portState.set(this, {
      entangled: null,
      closed: false,
      started: false,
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
    const seenTransfer = new Set();
    const transferBuffers = [];
    const transferPorts = [];
    const portPlaceholders = new Map();

    for (const item of rawTransfer) {
      if (item === null || (typeof item !== 'object' && typeof item !== 'function')) {
        throw new DOMException('Transfer list entry must be an object.', 'DataCloneError');
      }
      if (seenTransfer.has(item)) {
        throw new DOMException('Duplicate value in transfer list.', 'DataCloneError');
      }
      seenTransfer.add(item);

      if (isMessagePort(item)) {
        if (item === this || (target !== null && item === target)) {
          throw new DOMException(
            'Cannot transfer the source or target MessagePort.',
            'DataCloneError',
          );
        }
        const itemState = portState.get(item);
        if (itemState.closed) {
          throw new DOMException('Cannot transfer a closed MessagePort.', 'DataCloneError');
        }
        transferPorts.push(item);
        portPlaceholders.set(item, { copy: undefined });
      } else if (core.isArrayBuffer(item)) {
        if (arrayBufferDetached.call(item)) {
          throw new DOMException('Cannot transfer a detached ArrayBuffer.', 'DataCloneError');
        }
        transferBuffers.push(item);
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
    for (const oldPort of transferPorts) {
      const oldState = portState.get(oldPort);
      const newPort = new MessagePort(portConstruction);
      const newState = portState.get(newPort);
      if (oldState.entangled !== null) {
        const partner = oldState.entangled;
        const partnerState = portState.get(partner);
        partnerState.entangled = newPort;
        newState.entangled = partner;
        oldState.entangled = null;
      }
      if (oldState.queue.length > 0) {
        newState.queue = oldState.queue;
        oldState.queue = [];
      }
      oldState.closed = true;
      portPlaceholders.get(oldPort).copy = newPort;
      deliveredPorts.push(newPort);
    }

    const clonedData = finalizeClone();

    if (target === null) {
      return;
    }
    const targetState = portState.get(target);
    if (!targetState || targetState.closed) {
      return;
    }
    const entry = { data: clonedData, ports: deliveredPorts };
    if (targetState.started) {
      // Schedule immediately in the sender's macrotask context so concurrent
      // requests posting to a shared MessagePort never coalesce under an
      // earlier sender's AsyncLocalStorage snapshot (ALS-ISO-01).
      scheduleMessageDelivery(target, targetState, entry);
    } else {
      targetState.queue.push(entry);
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
    state.queue.length = 0;
    if (state.entangled !== null) {
      const partnerState = portState.get(state.entangled);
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
