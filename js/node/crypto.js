// Capsid node:crypto lazy .rodata slice (PROTO-ISO-01 & V070-DELTA-P2-1).
//
// Stream-free fast path (V070-DELTA-P2-1): Hash, Hmac, Sign, Verify, Cipheriv,
// and Decipheriv execute directly against lightweight native OpenSSL EVP handles
// without eagerly loading node:stream. Stream methods (.write/.end/.pipe/.read/
// .on/.once) materialize a lazy stream bridge only when touched.

export function initNodeCryptoModule(P, native, globalsState) {
  const {
    Object: ObjectCtor,
    Uint8Array: Uint8ArrayCtor,
    ArrayBuffer: ArrayBufferCtor,
    DataView: DataViewCtor,
    TypeError: TypeErrorCtor,
    RangeError: RangeErrorCtor,
    objectFreeze,
    objectAssign,
    arrayBufferIsView,
    typedArrayBufferGet,
    typedArrayByteOffsetGet,
    typedArrayByteLengthGet,
    dataViewBufferGet,
    dataViewByteOffsetGet,
    dataViewByteLengthGet,
    createNodeError,
    crypto: webcrypto,
  } = P;
  const { Buffer } = globalsState.bufferModule;

  function toBytes(data, encoding) {
    if (typeof data === 'string') return Buffer.from(data, encoding || 'utf8');
    if (Buffer.isBuffer(data)) return data;
    if (arrayBufferIsView(data)) {
      const ab = data instanceof DataViewCtor ? dataViewBufferGet(data) : typedArrayBufferGet(data);
      const bo =
        data instanceof DataViewCtor ? dataViewByteOffsetGet(data) : typedArrayByteOffsetGet(data);
      const bl =
        data instanceof DataViewCtor ? dataViewByteLengthGet(data) : typedArrayByteLengthGet(data);
      return new Uint8ArrayCtor(ab, bo, bl);
    }
    if (data instanceof ArrayBufferCtor) return new Uint8ArrayCtor(data);
    throw createNodeError(
      'ERR_INVALID_ARG_TYPE',
      'The "data" argument must be of type string or an instance of Buffer, TypedArray, or DataView.',
      TypeErrorCtor,
    );
  }

  function wrapBuffer(u8) {
    return Buffer.from(u8.buffer, u8.byteOffset, u8.byteLength);
  }

  function formatOutput(u8, encoding) {
    const buf = wrapBuffer(u8);
    if (encoding === undefined || encoding === 'buffer') return buf;
    return buf.toString(encoding);
  }

  // ---- Lazy stream mixin attached only if caller touches stream methods ----
  function ensureStreamMixin(obj, flushFn, writeFn) {
    if (obj._streamMixin) return obj._streamMixin;
    const { EventEmitter } = native.getBuiltinModule('node:events');
    const em = new EventEmitter();
    obj._streamMixin = {
      em,
      ended: false,
      chunks: [],
      encoding: null,
      writeFn,
      flushFn,
    };
    return obj._streamMixin;
  }

  function installLazyStreamMethods(proto, writeFn, flushFn) {
    proto.on = function on(ev, fn) {
      ensureStreamMixin(this, flushFn, writeFn).em.on(ev, fn);
      return this;
    };
    proto.once = function once(ev, fn) {
      ensureStreamMixin(this, flushFn, writeFn).em.once(ev, fn);
      return this;
    };
    proto.off = proto.removeListener = function removeListener(ev, fn) {
      if (this._streamMixin) this._streamMixin.em.removeListener(ev, fn);
      return this;
    };
    proto.emit = function emit(ev, ...args) {
      return ensureStreamMixin(this, flushFn, writeFn).em.emit(ev, ...args);
    };
    proto.setEncoding = function setEncoding(enc) {
      ensureStreamMixin(this, flushFn, writeFn).encoding = enc;
      return this;
    };
    proto.write = function write(chunk, encoding, cb) {
      if (typeof encoding === 'function') {
        cb = encoding;
        encoding = undefined;
      }
      const st = ensureStreamMixin(this, flushFn, writeFn);
      const out = writeFn(this, chunk, encoding);
      if (out && out.length > 0) {
        const payload = st.encoding ? out.toString(st.encoding) : out;
        P.arrayPush(st.chunks, payload);
        st.em.emit('data', payload);
      }
      if (typeof cb === 'function') cb(null);
      return true;
    };
    proto.end = function end(chunk, encoding, cb) {
      if (typeof chunk === 'function') {
        cb = chunk;
        chunk = undefined;
        encoding = undefined;
      } else if (typeof encoding === 'function') {
        cb = encoding;
        encoding = undefined;
      }
      const st = ensureStreamMixin(this, flushFn, writeFn);
      if (chunk !== undefined) this.write(chunk, encoding);
      if (!st.ended) {
        st.ended = true;
        const finalOut = flushFn(this);
        if (finalOut && finalOut.length > 0) {
          const payload = st.encoding ? finalOut.toString(st.encoding) : finalOut;
          P.arrayPush(st.chunks, payload);
          st.em.emit('data', payload);
        }
        st.em.emit('readable');
        st.em.emit('end');
        st.em.emit('finish');
      }
      if (typeof cb === 'function') cb();
      return this;
    };
    proto.read = function read() {
      const st = ensureStreamMixin(this, flushFn, writeFn);
      if (st.chunks.length === 0) return null;
      if (st.chunks.length === 1) return P.arrayShift(st.chunks);
      const all = st.chunks;
      st.chunks = [];
      return typeof all[0] === 'string' ? P.arrayJoin(all, '') : Buffer.concat(all);
    };
    proto.pipe = function pipe(dest) {
      this.on('data', (chunk) => dest.write(chunk));
      this.on('end', () => dest.end());
      return dest;
    };
  }

  // ---- KeyObject ----
  class KeyObject {
    constructor(handle) {
      this._handle = handle;
    }
    get type() {
      return native.cryptoKeyType(this._handle);
    }
    get asymmetricKeyType() {
      return native.cryptoKeyAsymmetricType(this._handle);
    }
    get symmetricKeySize() {
      return native.cryptoKeySymmetricSize(this._handle);
    }
    export(options) {
      const out = native.cryptoKeyExport(this._handle, options || {});
      return out instanceof Uint8ArrayCtor ? wrapBuffer(out) : out;
    }
  }

  function normalizeKeyInput(key) {
    if (key instanceof KeyObject) return { handle: key._handle };
    if (typeof key === 'string') return { key: toBytes(key, 'utf8'), format: 'pem' };
    if (arrayBufferIsView(key) || key instanceof ArrayBufferCtor) {
      return { key: toBytes(key), format: 'pem' };
    }
    if (key && typeof key === 'object') {
      if (key.key instanceof KeyObject) {
        return {
          handle: key.key._handle,
          padding: key.padding,
          saltLength: key.saltLength,
          dsaEncoding: key.dsaEncoding,
        };
      }
      if (key.format === 'jwk' && key.key && typeof key.key === 'object') {
        return {
          jwk: P.jsonStringify(key.key),
          format: 'jwk',
          type: key.type,
          padding: key.padding,
          saltLength: key.saltLength,
          dsaEncoding: key.dsaEncoding,
        };
      }
      return {
        key: toBytes(key.key, key.encoding),
        format: key.format || 'pem',
        type: key.type || '',
        passphrase: key.passphrase !== undefined ? toBytes(key.passphrase) : undefined,
        padding: key.padding,
        saltLength: key.saltLength,
        dsaEncoding: key.dsaEncoding,
      };
    }
    throw createNodeError('ERR_INVALID_ARG_TYPE', 'Invalid key argument', TypeErrorCtor);
  }

  function createSecretKey(key, encoding) {
    const bytes = toBytes(key, encoding);
    return new KeyObject(native.cryptoCreateSecretKey(bytes));
  }

  function createPublicKey(key) {
    if (key instanceof KeyObject) {
      return new KeyObject(native.cryptoCreatePublicKey({ handle: key._handle }));
    }
    return new KeyObject(native.cryptoCreatePublicKey(normalizeKeyInput(key)));
  }

  function createPrivateKey(key) {
    if (key instanceof KeyObject) return key;
    return new KeyObject(native.cryptoCreatePrivateKey(normalizeKeyInput(key)));
  }

  // ---- Hash (stream-free fast path) ----
  class Hash {
    constructor(algorithm, options) {
      if (typeof algorithm !== 'string') {
        throw createNodeError(
          'ERR_INVALID_ARG_TYPE',
          'The "algorithm" argument must be of type string.',
          TypeErrorCtor,
        );
      }
      this._handle = native.cryptoHashCreate(
        algorithm,
        options && options.outputLength ? options.outputLength >>> 0 : 0,
      );
    }
    update(data, inputEncoding) {
      native.cryptoHashUpdate(this._handle, toBytes(data, inputEncoding));
      return this;
    }
    digest(encoding) {
      return formatOutput(native.cryptoHashDigest(this._handle), encoding);
    }
    copy(options) {
      const clone = P.objectCreate(Hash.prototype);
      clone._handle = native.cryptoHashCopy(
        this._handle,
        options && options.outputLength ? options.outputLength >>> 0 : 0,
      );
      return clone;
    }
  }
  installLazyStreamMethods(
    Hash.prototype,
    (self, chunk, enc) => {
      self.update(chunk, enc);
      return null;
    },
    (self) => self.digest(),
  );

  function createHash(algorithm, options) {
    return new Hash(algorithm, options);
  }

  function hash(algorithm, data, outputEncoding = 'hex') {
    const h = new Hash(algorithm);
    h.update(data);
    return h.digest(outputEncoding);
  }

  // ---- Hmac (stream-free fast path) ----
  class Hmac {
    constructor(algorithm, key) {
      if (typeof algorithm !== 'string') {
        throw createNodeError(
          'ERR_INVALID_ARG_TYPE',
          'The "algorithm" argument must be of type string.',
          TypeErrorCtor,
        );
      }
      const keyBytes = key instanceof KeyObject ? key.export() : toBytes(key);
      this._handle = native.cryptoHmacCreate(algorithm, keyBytes);
    }
    update(data, inputEncoding) {
      native.cryptoHmacUpdate(this._handle, toBytes(data, inputEncoding));
      return this;
    }
    digest(encoding) {
      return formatOutput(native.cryptoHmacDigest(this._handle), encoding);
    }
  }
  installLazyStreamMethods(
    Hmac.prototype,
    (self, chunk, enc) => {
      self.update(chunk, enc);
      return null;
    },
    (self) => self.digest(),
  );

  function createHmac(algorithm, key) {
    return new Hmac(algorithm, key);
  }

  // ---- Cipheriv / Decipheriv ----
  class Cipheriv {
    constructor(algorithm, key, iv, options) {
      const keyBytes = key instanceof KeyObject ? key.export() : toBytes(key);
      const ivBytes = iv === null || iv === undefined ? new Uint8ArrayCtor(0) : toBytes(iv);
      const authTagLength =
        options && typeof options.authTagLength === 'number' ? options.authTagLength >>> 0 : 0;
      this._handle = native.cryptoCipherCreate(algorithm, keyBytes, ivBytes, true, authTagLength);
    }
    setAAD(buffer, options) {
      const plaintextLen =
        options && typeof options.plaintextLength === 'number' ? options.plaintextLength : -1;
      native.cryptoCipherSetAAD(this._handle, toBytes(buffer), plaintextLen);
      return this;
    }
    setAutoPadding(autoPadding = true) {
      native.cryptoCipherSetAutoPadding(this._handle, !!autoPadding);
      return this;
    }
    update(data, inputEncoding, outputEncoding) {
      const out = native.cryptoCipherUpdate(this._handle, toBytes(data, inputEncoding));
      return formatOutput(out, outputEncoding);
    }
    final(outputEncoding) {
      const out = native.cryptoCipherFinal(this._handle);
      return formatOutput(out, outputEncoding);
    }
    getAuthTag() {
      return wrapBuffer(native.cryptoCipherGetAuthTag(this._handle));
    }
  }
  installLazyStreamMethods(
    Cipheriv.prototype,
    (self, chunk, enc) => self.update(chunk, enc),
    (self) => self.final(),
  );

  class Decipheriv {
    constructor(algorithm, key, iv, options) {
      const keyBytes = key instanceof KeyObject ? key.export() : toBytes(key);
      const ivBytes = iv === null || iv === undefined ? new Uint8ArrayCtor(0) : toBytes(iv);
      const authTagLength =
        options && typeof options.authTagLength === 'number' ? options.authTagLength >>> 0 : 0;
      this._handle = native.cryptoCipherCreate(algorithm, keyBytes, ivBytes, false, authTagLength);
    }
    setAAD(buffer, options) {
      const plaintextLen =
        options && typeof options.plaintextLength === 'number' ? options.plaintextLength : -1;
      native.cryptoCipherSetAAD(this._handle, toBytes(buffer), plaintextLen);
      return this;
    }
    setAuthTag(buffer, encoding) {
      native.cryptoCipherSetAuthTag(this._handle, toBytes(buffer, encoding));
      return this;
    }
    setAutoPadding(autoPadding = true) {
      native.cryptoCipherSetAutoPadding(this._handle, !!autoPadding);
      return this;
    }
    update(data, inputEncoding, outputEncoding) {
      const out = native.cryptoCipherUpdate(this._handle, toBytes(data, inputEncoding));
      return formatOutput(out, outputEncoding);
    }
    final(outputEncoding) {
      const out = native.cryptoCipherFinal(this._handle);
      return formatOutput(out, outputEncoding);
    }
  }
  installLazyStreamMethods(
    Decipheriv.prototype,
    (self, chunk, enc) => self.update(chunk, enc),
    (self) => self.final(),
  );

  function createCipheriv(algorithm, key, iv, options) {
    return new Cipheriv(algorithm, key, iv, options);
  }

  function createDecipheriv(algorithm, key, iv, options) {
    return new Decipheriv(algorithm, key, iv, options);
  }

  // ---- Sign / Verify (stream-free fast path + one-shot) ----
  class Sign {
    constructor(algorithm) {
      this._algorithm = algorithm;
      this._chunks = [];
    }
    update(data, inputEncoding) {
      P.arrayPush(this._chunks, toBytes(data, inputEncoding));
      return this;
    }
    sign(privateKey, outputEncoding) {
      const data = this._chunks.length === 1 ? this._chunks[0] : Buffer.concat(this._chunks);
      const sig = native.cryptoSign(this._algorithm, data, normalizeKeyInput(privateKey));
      return formatOutput(sig, outputEncoding);
    }
  }
  installLazyStreamMethods(
    Sign.prototype,
    (self, chunk, enc) => {
      self.update(chunk, enc);
      return null;
    },
    () => null,
  );

  class Verify {
    constructor(algorithm) {
      this._algorithm = algorithm;
      this._chunks = [];
    }
    update(data, inputEncoding) {
      P.arrayPush(this._chunks, toBytes(data, inputEncoding));
      return this;
    }
    verify(publicKey, signature, signatureEncoding) {
      const data = this._chunks.length === 1 ? this._chunks[0] : Buffer.concat(this._chunks);
      const sigBytes = toBytes(signature, signatureEncoding);
      return native.cryptoVerify(this._algorithm, data, normalizeKeyInput(publicKey), sigBytes);
    }
  }
  installLazyStreamMethods(
    Verify.prototype,
    (self, chunk, enc) => {
      self.update(chunk, enc);
      return null;
    },
    () => null,
  );

  function createSign(algorithm) {
    return new Sign(algorithm);
  }

  function createVerify(algorithm) {
    return new Verify(algorithm);
  }

  function sign(algorithm, data, key, callback) {
    const out = wrapBuffer(
      native.cryptoSign(algorithm || '', toBytes(data), normalizeKeyInput(key)),
    );
    if (typeof callback === 'function') {
      native.enqueueNextTick(() => callback(null, out));
      return;
    }
    return out;
  }

  function verify(algorithm, data, key, signature, callback) {
    const ok = native.cryptoVerify(
      algorithm || '',
      toBytes(data),
      normalizeKeyInput(key),
      toBytes(signature),
    );
    if (typeof callback === 'function') {
      native.enqueueNextTick(() => callback(null, ok));
      return;
    }
    return ok;
  }

  // ---- Random & timingSafeEqual ----
  function randomBytes(size, callback) {
    if (typeof size !== 'number' || !P.numberIsInteger(size) || size < 0 || size > 0x7fffffff) {
      throw createNodeError(
        'ERR_OUT_OF_RANGE',
        'The value of "size" is out of range.',
        RangeErrorCtor,
      );
    }
    const buf = wrapBuffer(native.cryptoRandomBytes(size));
    if (typeof callback === 'function') {
      native.enqueueNextTick(() => callback(null, buf));
      return;
    }
    return buf;
  }

  function randomFillSync(buffer, offset = 0, size) {
    if (!arrayBufferIsView(buffer)) {
      throw createNodeError(
        'ERR_INVALID_ARG_TYPE',
        'The "buffer" argument must be an instance of Buffer or TypedArray.',
        TypeErrorCtor,
      );
    }
    const total = buffer.byteLength;
    const bpe = buffer.BYTES_PER_ELEMENT || 1;
    const byteOff = offset * bpe;
    const byteLen = size === undefined ? total - byteOff : size * bpe;
    if (byteOff < 0 || byteLen < 0 || byteOff + byteLen > total) {
      throw createNodeError('ERR_OUT_OF_RANGE', 'offset/size out of range', RangeErrorCtor);
    }
    const bytes = native.cryptoRandomBytes(byteLen);
    const dst = new Uint8ArrayCtor(
      buffer instanceof DataViewCtor ? dataViewBufferGet(buffer) : typedArrayBufferGet(buffer),
      (buffer instanceof DataViewCtor
        ? dataViewByteOffsetGet(buffer)
        : typedArrayByteOffsetGet(buffer)) + byteOff,
      byteLen,
    );
    P.typedArraySet(dst, bytes, 0);
    return buffer;
  }

  function randomFill(buffer, offset, size, callback) {
    if (typeof offset === 'function') {
      callback = offset;
      offset = 0;
      size = undefined;
    } else if (typeof size === 'function') {
      callback = size;
      size = undefined;
    }
    try {
      const res = randomFillSync(buffer, offset, size);
      native.enqueueNextTick(() => callback(null, res));
    } catch (err) {
      native.enqueueNextTick(() => callback(err));
    }
  }

  function randomInt(min, max, callback) {
    if (typeof max === 'function') {
      callback = max;
      max = min;
      min = 0;
    } else if (max === undefined) {
      max = min;
      min = 0;
    }
    if (
      !P.numberIsSafeInteger(min) ||
      !P.numberIsSafeInteger(max) ||
      max <= min ||
      max - min > 281474976710655
    ) {
      throw createNodeError('ERR_OUT_OF_RANGE', 'Invalid randomInt range', RangeErrorCtor);
    }
    const val = native.cryptoRandomInt(min, max);
    if (typeof callback === 'function') {
      native.enqueueNextTick(() => callback(null, val));
      return;
    }
    return val;
  }

  function randomUUID() {
    return webcrypto.randomUUID();
  }

  function getRandomValues(typedArray) {
    return webcrypto.getRandomValues(typedArray);
  }

  function timingSafeEqual(a, b) {
    if (!arrayBufferIsView(a) || !arrayBufferIsView(b)) {
      throw createNodeError(
        'ERR_INVALID_ARG_TYPE',
        'Arguments must be Buffer, TypedArray, or DataView.',
        TypeErrorCtor,
      );
    }
    const ba = toBytes(a);
    const bb = toBytes(b);
    if (ba.byteLength !== bb.byteLength) {
      throw createNodeError(
        'ERR_CRYPTO_TIMING_SAFE_EQUAL_LENGTH',
        'Input buffers must have the same byte length',
        RangeErrorCtor,
      );
    }
    return native.cryptoTimingSafeEqual(ba, bb);
  }

  // ---- KDFs (CRYPTO-QUOTA-01 enforced authoritatively in C++) ----
  function pbkdf2Sync(password, salt, iterations, keylen, digest) {
    return wrapBuffer(
      native.cryptoPbkdf2Sync(
        toBytes(password),
        toBytes(salt),
        iterations >>> 0,
        keylen >>> 0,
        P.String(digest),
      ),
    );
  }

  function pbkdf2(password, salt, iterations, keylen, digest, callback) {
    if (typeof callback !== 'function') {
      throw createNodeError(
        'ERR_INVALID_ARG_TYPE',
        'The "callback" argument must be of type function.',
        TypeErrorCtor,
      );
    }
    native.cryptoPbkdf2Async(
      toBytes(password),
      toBytes(salt),
      iterations >>> 0,
      keylen >>> 0,
      P.String(digest),
      (err, out) => {
        if (err) return callback(err);
        callback(null, wrapBuffer(out));
      },
    );
  }

  function parseScryptOpts(options) {
    const N =
      options && options.N !== undefined
        ? options.N
        : options && options.cost !== undefined
          ? options.cost
          : 16384;
    const r =
      options && options.r !== undefined
        ? options.r
        : options && options.blockSize !== undefined
          ? options.blockSize
          : 8;
    const p =
      options && options.p !== undefined
        ? options.p
        : options && options.parallelization !== undefined
          ? options.parallelization
          : 1;
    const maxmem = options && options.maxmem !== undefined ? options.maxmem : 32 * 1024 * 1024;
    return { N, r, p, maxmem };
  }

  function scryptSync(password, salt, keylen, options) {
    const opts = parseScryptOpts(options);
    return wrapBuffer(
      native.cryptoScryptSync(
        toBytes(password),
        toBytes(salt),
        keylen >>> 0,
        opts.N,
        opts.r,
        opts.p,
        opts.maxmem,
      ),
    );
  }

  function scrypt(password, salt, keylen, options, callback) {
    if (typeof options === 'function') {
      callback = options;
      options = {};
    }
    if (typeof callback !== 'function') {
      throw createNodeError(
        'ERR_INVALID_ARG_TYPE',
        'The "callback" argument must be of type function.',
        TypeErrorCtor,
      );
    }
    const opts = parseScryptOpts(options);
    native.cryptoScryptAsync(
      toBytes(password),
      toBytes(salt),
      keylen >>> 0,
      opts.N,
      opts.r,
      opts.p,
      opts.maxmem,
      (err, out) => {
        if (err) return callback(err);
        callback(null, wrapBuffer(out));
      },
    );
  }

  function hkdfSync(digest, ikm, salt, info, keylen) {
    const ikmBytes = ikm instanceof KeyObject ? ikm.export() : toBytes(ikm);
    const out = native.cryptoHkdfSync(
      P.String(digest),
      ikmBytes,
      toBytes(salt),
      toBytes(info),
      keylen >>> 0,
    );
    return out.buffer.slice(out.byteOffset, out.byteOffset + out.byteLength);
  }

  function hkdf(digest, ikm, salt, info, keylen, callback) {
    if (typeof callback !== 'function') {
      throw createNodeError(
        'ERR_INVALID_ARG_TYPE',
        'The "callback" argument must be of type function.',
        TypeErrorCtor,
      );
    }
    const ikmBytes = ikm instanceof KeyObject ? ikm.export() : toBytes(ikm);
    native.cryptoHkdfAsync(
      P.String(digest),
      ikmBytes,
      toBytes(salt),
      toBytes(info),
      keylen >>> 0,
      (err, out) => {
        if (err) return callback(err);
        callback(null, out.buffer.slice(out.byteOffset, out.byteOffset + out.byteLength));
      },
    );
  }

  // ---- Explicitly pruned operations (fail-closed) ----
  function unsupportedCrypto(name) {
    return function unsupportedCryptoFn() {
      throw createNodeError(
        'ERR_UNSUPPORTED_OPERATION',
        `crypto.${name} is not supported in Capsid v0.7.0`,
      );
    };
  }

  const constants = objectFreeze({
    RSA_PKCS1_PADDING: 1,
    RSA_NO_PADDING: 3,
    RSA_PKCS1_OAEP_PADDING: 4,
    RSA_PKCS1_PSS_PADDING: 6,
    RSA_PSS_SALTLEN_DIGEST: -1,
    RSA_PSS_SALTLEN_MAX_SIGN: -2,
    RSA_PSS_SALTLEN_AUTO: -2,
    POINT_CONVERSION_COMPRESSED: 2,
    POINT_CONVERSION_UNCOMPRESSED: 4,
  });

  const cryptoModule = {
    constants,
    webcrypto,
    subtle: webcrypto ? webcrypto.subtle : undefined,
    Hash,
    Hmac,
    Cipheriv,
    Decipheriv,
    Sign,
    Verify,
    KeyObject,
    createHash,
    hash,
    createHmac,
    createCipheriv,
    createDecipheriv,
    createSecretKey,
    createPublicKey,
    createPrivateKey,
    createSign,
    createVerify,
    sign,
    verify,
    randomBytes,
    randomFillSync,
    randomFill,
    randomInt,
    randomUUID,
    getRandomValues,
    timingSafeEqual,
    pbkdf2Sync,
    pbkdf2,
    scryptSync,
    scrypt,
    hkdfSync,
    hkdf,
    getHashes: () => native.cryptoGetHashes(),
    getCiphers: () => native.cryptoGetCiphers(),
    // Pruned high-surface operations -> explicit ERR_UNSUPPORTED_OPERATION
    generateKeyPair: unsupportedCrypto('generateKeyPair'),
    generateKeyPairSync: unsupportedCrypto('generateKeyPairSync'),
    createDiffieHellman: unsupportedCrypto('createDiffieHellman'),
    createDiffieHellmanGroup: unsupportedCrypto('createDiffieHellmanGroup'),
    getDiffieHellman: unsupportedCrypto('getDiffieHellman'),
    createECDH: unsupportedCrypto('createECDH'),
    publicEncrypt: unsupportedCrypto('publicEncrypt'),
    privateDecrypt: unsupportedCrypto('privateDecrypt'),
    privateEncrypt: unsupportedCrypto('privateEncrypt'),
    publicDecrypt: unsupportedCrypto('publicDecrypt'),
    Certificate: unsupportedCrypto('Certificate'),
    getFips: unsupportedCrypto('getFips'),
    setFips: unsupportedCrypto('setFips'),
  };
  cryptoModule.default = cryptoModule;
  return cryptoModule;
}
