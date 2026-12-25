import core from 'tjs:internal/core';

const prevURL = globalThis.URL;
const fallbackStates = new WeakMap();
let hasFallbackStates = false;

function parseInvalidAsciiIdna(input) {
  const match = /^(https?|file):\/\/([^/?#]*)([^?#]*)(\?[^#]*)?(#.*)?$/i.exec(input);
  if (!match || match[2].includes('@') || match[2].includes(':')) {
    return undefined;
  }
  const hostname = match[2].toLowerCase();
  const hasInvalidAsciiIdna = hostname
    .split('.')
    .some((label) => label === 'xn--' || label === 'xn--pokxncvks');
  if (!hasInvalidAsciiIdna) {
    return undefined;
  }

  const protocol = `${match[1].toLowerCase()}:`;
  const pathname = match[3] || '/';
  const search = match[4] || '';
  const hash = match[5] || '';
  const origin = protocol === 'file:' ? 'null' : `${protocol}//${hostname}`;
  return {
    hash,
    host: hostname,
    hostname,
    href: `${protocol}//${hostname}${pathname}${search}${hash}`,
    origin,
    password: '',
    pathname,
    port: '',
    protocol,
    search,
    searchParams: new URLSearchParams(search),
    username: '',
  };
}

const URL = core.workerletInstallUrlRuntime(tryInvalidAsciiIdnaFallback, Symbol.toStringTag);
const nativeToJSON = URL.prototype.toJSON;

function installFallbackAccessors() {
  if (hasFallbackStates) {
    return;
  }
  hasFallbackStates = true;
  const descriptors = Object.getOwnPropertyDescriptors(URL.prototype);
  const propNames = [
    'href',
    'origin',
    'protocol',
    'username',
    'password',
    'host',
    'hostname',
    'port',
    'pathname',
    'search',
    'searchParams',
    'hash',
  ];
  for (let i = 0; i < propNames.length; i++) {
    const name = propNames[i];
    const current = descriptors[name];
    const nativeGetter = current.get;
    const nativeSetter = current.set;
    Object.defineProperty(URL.prototype, name, {
      configurable: true,
      enumerable: current.enumerable,
      get() {
        const state = fallbackStates.get(this);
        return state === undefined ? nativeGetter.call(this) : state[name];
      },
      set:
        nativeSetter === undefined
          ? undefined
          : function (value) {
              if (name !== 'href' && fallbackStates.has(this)) {
                throw new TypeError('Cannot mutate a URL with a pass-through IDNA label');
              }
              nativeSetter.call(this, value);
            },
    });
  }
  const nativeToString = descriptors.toString.value;
  Object.defineProperty(URL.prototype, 'toString', {
    configurable: true,
    writable: true,
    value: function toString() {
      const state = fallbackStates.get(this);
      return state === undefined ? nativeToString.call(this) : state.href;
    },
  });
  if (descriptors.toJSON?.configurable && descriptors.toJSON.value === nativeToJSON) {
    Object.defineProperty(URL.prototype, 'toJSON', {
      ...descriptors.toJSON,
      value: function toJSON() {
        const state = fallbackStates.get(this);
        return state === undefined ? nativeToJSON.call(this) : state.href;
      },
    });
  }
}

function tryInvalidAsciiIdnaFallback(input, newTarget) {
  const state = parseInvalidAsciiIdna(input);
  if (state === undefined) {
    return undefined;
  }
  const targetProto =
    newTarget !== undefined && newTarget !== null && typeof newTarget.prototype === 'object'
      ? newTarget.prototype
      : URL.prototype;
  const object = Object.create(targetProto);
  installFallbackAccessors();
  fallbackStates.set(object, state);
  return object;
}

Object.defineProperties(URL, {
  createObjectURL: {
    configurable: true,
    writable: true,
    value: prevURL.createObjectURL,
  },
  revokeObjectURL: {
    configurable: true,
    writable: true,
    value: prevURL.revokeObjectURL,
  },
});

Object.defineProperty(globalThis, 'URL', {
  configurable: true,
  enumerable: false,
  writable: true,
  value: URL,
});
