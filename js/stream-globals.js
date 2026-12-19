// Keep constructor identities per realm even when an application changes the globals.
export const streamGlobals = { __proto__: null, DOMException };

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
