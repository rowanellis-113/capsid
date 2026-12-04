import core from 'tjs:internal/core';

const reflectApply = Reflect.apply;
const reflectOwnKeys = Reflect.ownKeys;
const reflectGetOwnPropertyDescriptor = Reflect.getOwnPropertyDescriptor;
const defineProperty = Object.defineProperty;
const MapCtor = Map;
const mapSet = Map.prototype.set;
const mapForEach = Map.prototype.forEach;
const TypeErrorCtor = TypeError;
const strToWellFormed = String.prototype.toWellFormed;
const symbolIterator = Symbol.iterator;
const arrayIteratorPrototype = Object.getPrototypeOf(Object.getPrototypeOf([][symbolIterator]()));

function appendOwnItem(arr, index, value) {
  defineProperty(arr, index, {
    __proto__: null,
    configurable: true,
    enumerable: true,
    writable: true,
    value,
  });
}

function toUSVString(value) {
  return reflectApply(strToWellFormed, typeof value === 'string' ? value : `${value}`, []);
}

function readUSVStringSequence(entry) {
  if (entry === null || (typeof entry !== 'object' && typeof entry !== 'function')) {
    throw new TypeErrorCtor('URLSearchParams sequence entry is not iterable');
  }
  const innerMethod = entry[symbolIterator];
  if (typeof innerMethod !== 'function') {
    throw new TypeErrorCtor('URLSearchParams sequence entry is not iterable');
  }
  const innerIterator = reflectApply(innerMethod, entry, []);
  if (
    innerIterator === null ||
    (typeof innerIterator !== 'object' && typeof innerIterator !== 'function')
  ) {
    throw new TypeErrorCtor('Iterator result is not an object');
  }
  const innerNext = innerIterator.next;
  if (typeof innerNext !== 'function') {
    throw new TypeErrorCtor('Iterator next is not a function');
  }

  const items = [];
  let itemCount = 0;
  while (true) {
    const step = reflectApply(innerNext, innerIterator, []);
    if (step === null || (typeof step !== 'object' && typeof step !== 'function')) {
      throw new TypeErrorCtor('Iterator result is not an object');
    }
    if (step.done) break;
    // Per Web IDL CreateSequenceFromIterable, convert each inner item to
    // USVString before advancing the inner iterator again, propagate conversion
    // failures without IteratorClose, and define own data properties directly
    // so user-replaced Array.prototype.push or indexed setters are never invoked.
    appendOwnItem(items, itemCount++, toUSVString(step.value));
  }
  return items;
}

function normalizeSequence(init, iterMethod) {
  if (typeof iterMethod !== 'function') {
    throw new TypeErrorCtor('URLSearchParams init is not iterable');
  }
  const iterator = reflectApply(iterMethod, init, []);
  if (iterator === null || (typeof iterator !== 'object' && typeof iterator !== 'function')) {
    throw new TypeErrorCtor('Iterator result is not an object');
  }
  const nextMethod = iterator.next;
  if (typeof nextMethod !== 'function') {
    throw new TypeErrorCtor('Iterator next is not a function');
  }

  // Per Web IDL sequence<sequence<USVString>>, convert the entire outer
  // sequence (including each inner sequence<USVString>) before running the
  // URLSearchParams constructor's 2-item pair length check.
  const pairs = [];
  let pairCount = 0;
  while (true) {
    const step = reflectApply(nextMethod, iterator, []);
    if (step === null || (typeof step !== 'object' && typeof step !== 'function')) {
      throw new TypeErrorCtor('Iterator result is not an object');
    }
    if (step.done) break;
    appendOwnItem(pairs, pairCount++, readUSVStringSequence(step.value));
  }

  for (let i = 0; i < pairCount; i++) {
    if (pairs[i].length !== 2) {
      throw new TypeErrorCtor('URLSearchParams sequence entries must contain exactly two items');
    }
  }

  return pairs;
}

function normalizeRecord(init) {
  // Per Web IDL record<USVString, USVString>:
  // 1. Snapshot own keys (string and symbol) via [[OwnPropertyKeys]].
  // 2. For each key, re-check [[GetOwnProperty]] and skip missing or
  //    non-enumerable properties (handles deletions and descriptor changes
  //    performed by earlier getters without consulting the prototype chain).
  // 3. Convert key to USVString (throwing TypeError for enumerable Symbols),
  //    then read and convert the property value to USVString.
  // 4. A later key wins when two JS keys normalize to the same USVString.
  const normalized = new MapCtor();
  const keys = reflectOwnKeys(init);

  for (let i = 0; i < keys.length; i++) {
    const key = keys[i];
    const desc = reflectGetOwnPropertyDescriptor(init, key);
    if (!desc || !desc.enumerable) continue;
    const typedKey = toUSVString(key);
    const typedValue = toUSVString(init[key]);
    reflectApply(mapSet, normalized, [typedKey, typedValue]);
  }

  const pairs = [];
  let pairCount = 0;
  reflectApply(mapForEach, normalized, [
    (value, key) => {
      const pair = [];
      appendOwnItem(pair, 0, key);
      appendOwnItem(pair, 1, value);
      appendOwnItem(pairs, pairCount++, pair);
    },
  ]);

  return pairs;
}

function normalizeObjectInit(init, iterMethod) {
  return iterMethod === undefined || iterMethod === null
    ? normalizeRecord(init)
    : normalizeSequence(init, iterMethod);
}

const URLSearchParams = core.capsidInstallUrlSearchParamsRuntime(
  normalizeObjectInit,
  arrayIteratorPrototype,
  Symbol.iterator,
  Symbol.toStringTag,
);

Object.defineProperty(globalThis, 'URLSearchParams', {
  configurable: true,
  enumerable: false,
  writable: true,
  value: URLSearchParams,
});
