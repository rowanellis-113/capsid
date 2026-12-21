// Keep constructor identities per realm even when an application changes the globals.
export const streamGlobals = { __proto__: null, DOMException };
const objectIsPrototypeOf = Object.prototype.isPrototypeOf;
let streamGlobalLoader;

export function setStreamGlobalLoader(loader) {
  streamGlobalLoader = loader;
}

export function getStreamGlobal(name) {
  if (streamGlobals[name] === undefined) {
    if (typeof streamGlobalLoader !== 'function') {
      throw new TypeError(`stream global loader is not initialized: ${name}`);
    }
    streamGlobalLoader(name);
  }
  return streamGlobals[name];
}

// Check realm stream membership without waking lazy Streams when none have been
// constructed yet, and without reading user-mutable globalThis or Symbol.hasInstance.
export function isStreamInstance(value, name = 'ReadableStream') {
  const ctor = streamGlobals[name];
  return (
    ctor !== undefined &&
    value !== null &&
    typeof value === 'object' &&
    objectIsPrototypeOf.call(ctor.prototype, value)
  );
}

// The generated polyfill runs after application code. Bind the operations
// it uses to install its prototypes before application code can replace them.
export const streamObject = {
  __proto__: null,
  create: Object.create,
  defineProperties: Object.defineProperties,
  defineProperty: Object.defineProperty,
  prototype: Object.prototype,
};
export const streamPromise = Promise;
