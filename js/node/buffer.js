// Capsid node:buffer implementation (BUF-ISO-01 & PROTO-ISO-01).
//
// Security invariant BUF-ISO-01:
// - Buffer.allocUnsafe() and Buffer.allocUnsafeSlow() ALWAYS zero-fill and
//   allocate an independent backing ArrayBuffer (no shared 8 KiB slab pool),
//   preventing cross-request secret leakage via allocUnsafe or buf.buffer.
// - Buffer.prototype inherits directly from the realm's Uint8Array.prototype.

export function createBufferModule(P) {
  const {
    Object: ObjectCtor,
    Uint8Array: Uint8ArrayCtor,
    ArrayBuffer: ArrayBufferCtor,
    DataView: DataViewCtor,
    BigInt: BigIntCtor,
    TypeError: TypeErrorCtor,
    RangeError: RangeErrorCtor,
    objectDefineProperty,
    objectSetPrototypeOf,
    objectIsPrototypeOf,
    objectFreeze,
    arrayIsArray,
    arrayPush,
    arrayJoin,
    stringCharCodeAt,
    stringFromCharCode,
    stringSlice,
    stringToLowerCase,
    numberIsInteger,
    numberIsFinite,
    mathFloor,
    mathMin,
    mathMax,
    arrayBufferIsView,
    arrayBufferByteLengthGet,
    typedArrayBufferGet,
    typedArrayByteOffsetGet,
    typedArrayByteLengthGet,
    typedArraySet,
    typedArraySubarray,
    typedArrayFill,
    dataViewBufferGet,
    dataViewByteOffsetGet,
    dataViewByteLengthGet,
    textEncoder,
    textEncoderEncode,
    textDecoderUtf8,
    textDecoderDecode,
    createNodeError,
  } = P;

  const kMaxLength = 0x7fffffff;
  const kStringMaxLength = 0x1fffffe8;
  const INSPECT_MAX_BYTES = 50;

  const HEX_CHARS = '0123456789abcdef';
  const B64_CHARS = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/';
  const B64_LUT = new Uint8ArrayCtor(128);
  typedArrayFill(B64_LUT, 255);
  for (let i = 0; i < 64; i++) {
    B64_LUT[stringCharCodeAt(B64_CHARS, i)] = i;
  }
  B64_LUT[45] = 62; // '-'
  B64_LUT[95] = 63; // '_'

  function normalizeEncoding(enc) {
    if (enc === undefined || enc === null || enc === '') return 'utf8';
    if (typeof enc !== 'string') return undefined;
    switch (enc) {
      case 'utf8':
      case 'utf-8':
        return 'utf8';
      case 'latin1':
      case 'binary':
        return 'latin1';
      case 'ascii':
        return 'ascii';
      case 'hex':
        return 'hex';
      case 'base64':
        return 'base64';
      case 'base64url':
        return 'base64url';
      case 'utf16le':
      case 'utf-16le':
      case 'ucs2':
      case 'ucs-2':
        return 'utf16le';
      default: {
        const low = stringToLowerCase(enc);
        switch (low) {
          case 'utf8':
          case 'utf-8':
            return 'utf8';
          case 'latin1':
          case 'binary':
            return 'latin1';
          case 'ascii':
            return 'ascii';
          case 'hex':
            return 'hex';
          case 'base64':
            return 'base64';
          case 'base64url':
            return 'base64url';
          case 'utf16le':
          case 'utf-16le':
          case 'ucs2':
          case 'ucs-2':
            return 'utf16le';
          default:
            return undefined;
        }
      }
    }
  }

  function assertValidEncoding(enc) {
    const norm = normalizeEncoding(enc);
    if (norm === undefined) {
      throw createNodeError('ERR_UNKNOWN_ENCODING', `Unknown encoding: ${enc}`, TypeErrorCtor);
    }
    return norm;
  }

  function hexVal(cc) {
    if (cc >= 48 && cc <= 57) return cc - 48;
    if (cc >= 97 && cc <= 102) return cc - 87;
    if (cc >= 65 && cc <= 70) return cc - 55;
    return -1;
  }

  function decodeHex(str) {
    const maxLen = str.length >>> 1;
    const out = new Uint8ArrayCtor(maxLen);
    let written = 0;
    for (let i = 0; i < maxLen; i++) {
      const hi = hexVal(stringCharCodeAt(str, i * 2));
      const lo = hexVal(stringCharCodeAt(str, i * 2 + 1));
      if (hi < 0 || lo < 0) break;
      out[written++] = (hi << 4) | lo;
    }
    return written === maxLen ? out : typedArraySubarray(out, 0, written);
  }

  function encodeHex(u8, start, end) {
    let out = '';
    for (let i = start; i < end; i++) {
      const b = u8[i];
      out += HEX_CHARS[b >>> 4] + HEX_CHARS[b & 0x0f];
    }
    return out;
  }

  function decodeBase64(str) {
    const len = str.length;
    const out = new Uint8ArrayCtor(((len * 3) >>> 2) + 2);
    let outIdx = 0;
    let accum = 0;
    let bits = 0;
    for (let i = 0; i < len; i++) {
      const cc = stringCharCodeAt(str, i);
      if (cc === 61) break; // '='
      if (cc >= 128) continue;
      const v = B64_LUT[cc];
      if (v === 255) continue;
      accum = (accum << 6) | v;
      bits += 6;
      if (bits >= 8) {
        bits -= 8;
        out[outIdx++] = (accum >>> bits) & 0xff;
      }
    }
    return typedArraySubarray(out, 0, outIdx);
  }

  function encodeBase64(u8, start, end, urlSafe) {
    let out = '';
    const len = end - start;
    let i = start;
    for (; i + 2 < end; i += 3) {
      const n = (u8[i] << 16) | (u8[i + 1] << 8) | u8[i + 2];
      out +=
        B64_CHARS[(n >>> 18) & 63] +
        B64_CHARS[(n >>> 12) & 63] +
        B64_CHARS[(n >>> 6) & 63] +
        B64_CHARS[n & 63];
    }
    const rem = len % 3;
    if (rem === 1) {
      const n = u8[i];
      out += B64_CHARS[n >>> 2] + B64_CHARS[(n << 4) & 63] + (urlSafe ? '' : '==');
    } else if (rem === 2) {
      const n = (u8[i] << 8) | u8[i + 1];
      out +=
        B64_CHARS[n >>> 10] +
        B64_CHARS[(n >>> 4) & 63] +
        B64_CHARS[(n << 2) & 63] +
        (urlSafe ? '' : '=');
    }
    if (!urlSafe) return out;
    let urlOut = '';
    for (let j = 0; j < out.length; j++) {
      const c = out[j];
      urlOut += c === '+' ? '-' : c === '/' ? '_' : c;
    }
    return urlOut;
  }

  function encodeStringToBytes(str, encoding) {
    switch (encoding) {
      case 'utf8':
        return textEncoderEncode(textEncoder, str);
      case 'latin1':
      case 'ascii': {
        const out = new Uint8ArrayCtor(str.length);
        for (let i = 0; i < str.length; i++) {
          out[i] = stringCharCodeAt(str, i) & 0xff;
        }
        return out;
      }
      case 'hex':
        return decodeHex(str);
      case 'base64':
      case 'base64url':
        return decodeBase64(str);
      case 'utf16le': {
        const out = new Uint8ArrayCtor(str.length * 2);
        for (let i = 0; i < str.length; i++) {
          const cc = stringCharCodeAt(str, i);
          out[i * 2] = cc & 0xff;
          out[i * 2 + 1] = cc >>> 8;
        }
        return out;
      }
      default:
        throw createNodeError(
          'ERR_UNKNOWN_ENCODING',
          `Unknown encoding: ${encoding}`,
          TypeErrorCtor,
        );
    }
  }

  function decodeBytesToString(u8, start, end, encoding) {
    if (end <= start) return '';
    switch (encoding) {
      case 'utf8':
        return textDecoderDecode(textDecoderUtf8, typedArraySubarray(u8, start, end));
      case 'latin1': {
        let out = '';
        for (let i = start; i < end; i++) {
          out += stringFromCharCode(u8[i]);
        }
        return out;
      }
      case 'ascii': {
        let out = '';
        for (let i = start; i < end; i++) {
          out += stringFromCharCode(u8[i] & 0x7f);
        }
        return out;
      }
      case 'hex':
        return encodeHex(u8, start, end);
      case 'base64':
        return encodeBase64(u8, start, end, false);
      case 'base64url':
        return encodeBase64(u8, start, end, true);
      case 'utf16le': {
        let out = '';
        for (let i = start; i + 1 < end; i += 2) {
          out += stringFromCharCode(u8[i] | (u8[i + 1] << 8));
        }
        return out;
      }
      default:
        throw createNodeError(
          'ERR_UNKNOWN_ENCODING',
          `Unknown encoding: ${encoding}`,
          TypeErrorCtor,
        );
    }
  }

  function wrapUint8Array(u8) {
    objectSetPrototypeOf(u8, Buffer.prototype);
    return u8;
  }

  function assertSize(size) {
    if (typeof size !== 'number') {
      throw createNodeError(
        'ERR_INVALID_ARG_TYPE',
        'The "size" argument must be of type number.',
        TypeErrorCtor,
      );
    }
    if (!numberIsFinite(size) || size < 0 || size > kMaxLength) {
      throw createNodeError(
        'ERR_OUT_OF_RANGE',
        `The value of "size" is out of range. It must be >= 0 and <= ${kMaxLength}. Received ${size}`,
        RangeErrorCtor,
      );
    }
    return size >>> 0;
  }

  function Buffer(arg, encodingOrOffset, length) {
    if (typeof arg === 'number') {
      return Buffer.alloc(arg);
    }
    return Buffer.from(arg, encodingOrOffset, length);
  }

  objectSetPrototypeOf(Buffer.prototype, Uint8ArrayCtor.prototype);
  objectSetPrototypeOf(Buffer, Uint8ArrayCtor);

  Buffer.poolSize = 8192;

  Buffer.isBuffer = function isBuffer(value) {
    return value != null && objectIsPrototypeOf(Buffer.prototype, value);
  };

  Buffer.isEncoding = function isEncoding(encoding) {
    return typeof encoding === 'string' && normalizeEncoding(encoding) !== undefined;
  };

  // BUF-ISO-01: Always allocate zero-filled independent ArrayBuffer (never shared slab).
  Buffer.alloc = function alloc(size, fill, encoding) {
    const len = assertSize(size);
    const buf = wrapUint8Array(new Uint8ArrayCtor(len));
    if (fill !== undefined && len > 0) {
      buf.fill(fill, 0, len, encoding);
    }
    return buf;
  };

  Buffer.allocUnsafe = function allocUnsafe(size) {
    const len = assertSize(size);
    return wrapUint8Array(new Uint8ArrayCtor(len));
  };

  Buffer.allocUnsafeSlow = function allocUnsafeSlow(size) {
    const len = assertSize(size);
    return wrapUint8Array(new Uint8ArrayCtor(len));
  };

  Buffer.from = function from(value, encodingOrOffset, length) {
    if (typeof value === 'string') {
      const enc = assertValidEncoding(encodingOrOffset);
      const bytes = encodeStringToBytes(value, enc);
      const out = new Uint8ArrayCtor(bytes.length);
      typedArraySet(out, bytes, 0);
      return wrapUint8Array(out);
    }
    if (
      value instanceof ArrayBufferCtor ||
      (typeof SharedArrayBuffer !== 'undefined' && value instanceof SharedArrayBuffer)
    ) {
      const totalLen = arrayBufferByteLengthGet(value);
      const offset = encodingOrOffset === undefined ? 0 : encodingOrOffset >>> 0;
      if (offset > totalLen) {
        throw createNodeError(
          'ERR_BUFFER_OUT_OF_BOUNDS',
          '"offset" is outside of buffer bounds',
          RangeErrorCtor,
        );
      }
      const len = length === undefined ? totalLen - offset : length >>> 0;
      if (offset + len > totalLen) {
        throw createNodeError(
          'ERR_BUFFER_OUT_OF_BOUNDS',
          '"length" is outside of buffer bounds',
          RangeErrorCtor,
        );
      }
      return wrapUint8Array(new Uint8ArrayCtor(value, offset, len));
    }
    if (arrayBufferIsView(value)) {
      const ab =
        value instanceof DataViewCtor ? dataViewBufferGet(value) : typedArrayBufferGet(value);
      const bo =
        value instanceof DataViewCtor
          ? dataViewByteOffsetGet(value)
          : typedArrayByteOffsetGet(value);
      const bl =
        value instanceof DataViewCtor
          ? dataViewByteLengthGet(value)
          : typedArrayByteLengthGet(value);
      const src = new Uint8ArrayCtor(ab, bo, bl);
      const out = new Uint8ArrayCtor(bl);
      typedArraySet(out, src, 0);
      return wrapUint8Array(out);
    }
    if (value != null && typeof value === 'object') {
      if (value.type === 'Buffer' && arrayIsArray(value.data)) {
        const arr = value.data;
        const out = new Uint8ArrayCtor(arr.length);
        for (let i = 0; i < arr.length; i++) out[i] = arr[i] & 0xff;
        return wrapUint8Array(out);
      }
      if (typeof value.valueOf === 'function') {
        const prim = value.valueOf();
        if (prim !== value && prim !== null && prim !== undefined) {
          return Buffer.from(prim, encodingOrOffset, length);
        }
      }
      if (typeof value.length === 'number') {
        const len = mathMax(0, mathFloor(value.length));
        const out = new Uint8ArrayCtor(len);
        for (let i = 0; i < len; i++) {
          out[i] = value[i] & 0xff;
        }
        return wrapUint8Array(out);
      }
    }
    throw createNodeError(
      'ERR_INVALID_ARG_TYPE',
      'The first argument must be of type string or an instance of Buffer, ArrayBuffer, or Array or an Array-like Object.',
      TypeErrorCtor,
    );
  };

  Buffer.byteLength = function byteLength(string, encoding) {
    if (typeof string === 'string') {
      const enc = assertValidEncoding(encoding);
      if (enc === 'latin1' || enc === 'ascii') return string.length;
      if (enc === 'utf16le') return string.length * 2;
      if (enc === 'hex') return string.length >>> 1;
      return encodeStringToBytes(string, enc).length;
    }
    if (arrayBufferIsView(string)) {
      return string instanceof DataViewCtor
        ? dataViewByteLengthGet(string)
        : typedArrayByteLengthGet(string);
    }
    if (string instanceof ArrayBufferCtor) {
      return arrayBufferByteLengthGet(string);
    }
    throw createNodeError(
      'ERR_INVALID_ARG_TYPE',
      'The "string" argument must be of type string or an instance of Buffer or ArrayBuffer.',
      TypeErrorCtor,
    );
  };

  Buffer.concat = function concat(list, totalLength) {
    if (!arrayIsArray(list)) {
      throw createNodeError(
        'ERR_INVALID_ARG_TYPE',
        'The "list" argument must be an instance of Array.',
        TypeErrorCtor,
      );
    }
    if (list.length === 0) return Buffer.alloc(0);
    let len = 0;
    if (totalLength === undefined) {
      for (let i = 0; i < list.length; i++) {
        const item = list[i];
        if (!arrayBufferIsView(item)) {
          throw createNodeError(
            'ERR_INVALID_ARG_TYPE',
            'list elements must be Uint8Array or Buffer',
            TypeErrorCtor,
          );
        }
        len += typedArrayByteLengthGet(item);
      }
    } else {
      len = assertSize(totalLength);
    }
    const out = Buffer.alloc(len);
    let pos = 0;
    for (let i = 0; i < list.length && pos < len; i++) {
      const item = list[i];
      const itemLen = typedArrayByteLengthGet(item);
      const avail = len - pos;
      if (itemLen <= avail) {
        typedArraySet(out, item, pos);
        pos += itemLen;
      } else {
        typedArraySet(out, typedArraySubarray(item, 0, avail), pos);
        pos += avail;
      }
    }
    return out;
  };

  Buffer.compare = function compare(a, b) {
    if (!arrayBufferIsView(a) || !arrayBufferIsView(b)) {
      throw createNodeError(
        'ERR_INVALID_ARG_TYPE',
        'Arguments must be instances of Buffer or Uint8Array.',
        TypeErrorCtor,
      );
    }
    if (a === b) return 0;
    const lenA = a.length;
    const lenB = b.length;
    const minLen = mathMin(lenA, lenB);
    for (let i = 0; i < minLen; i++) {
      if (a[i] !== b[i]) return a[i] < b[i] ? -1 : 1;
    }
    return lenA < lenB ? -1 : lenA > lenB ? 1 : 0;
  };

  Buffer.copyBytesFrom = function copyBytesFrom(view, offset, length) {
    if (!arrayBufferIsView(view)) {
      throw createNodeError(
        'ERR_INVALID_ARG_TYPE',
        'The "view" argument must be an instance of TypedArray.',
        TypeErrorCtor,
      );
    }
    const bpe = view.BYTES_PER_ELEMENT || 1;
    const off = offset === undefined ? 0 : offset >>> 0;
    const total = view.length;
    if (off >= total) return Buffer.alloc(0);
    const count = length === undefined ? total - off : mathMin(length >>> 0, total - off);
    const ab = typedArrayBufferGet(view);
    const bo = typedArrayByteOffsetGet(view) + off * bpe;
    const out = new Uint8ArrayCtor(count * bpe);
    typedArraySet(out, new Uint8ArrayCtor(ab, bo, count * bpe), 0);
    return wrapUint8Array(out);
  };

  // Prototype methods
  Buffer.prototype.toString = function toString(encoding, start, end) {
    const len = this.length;
    if (len === 0) return '';
    const enc = assertValidEncoding(encoding);
    const s = start === undefined ? 0 : mathMax(0, start | 0);
    const e = end === undefined ? len : mathMin(len, end | 0);
    return decodeBytesToString(this, s, e, enc);
  };

  Buffer.prototype.toJSON = function toJSON() {
    const data = [];
    for (let i = 0; i < this.length; i++) arrayPush(data, this[i]);
    return { type: 'Buffer', data };
  };

  Buffer.prototype.write = function write(string, offset, length, encoding) {
    if (typeof string !== 'string') {
      throw createNodeError(
        'ERR_INVALID_ARG_TYPE',
        'The "string" argument must be of type string.',
        TypeErrorCtor,
      );
    }
    if (offset === undefined) {
      encoding = 'utf8';
      length = this.length;
      offset = 0;
    } else if (length === undefined && typeof offset === 'string') {
      encoding = offset;
      length = this.length;
      offset = 0;
    } else if (typeof length === 'string') {
      encoding = length;
      length = this.length - offset;
    }
    const off = offset >>> 0;
    if (off > this.length) {
      throw createNodeError('ERR_OUT_OF_RANGE', 'offset is out of range', RangeErrorCtor);
    }
    const maxLen = mathMin(
      length === undefined ? this.length - off : length >>> 0,
      this.length - off,
    );
    const enc = assertValidEncoding(encoding);
    const bytes = encodeStringToBytes(string, enc);
    const toWrite = mathMin(bytes.length, maxLen);
    if (toWrite > 0) {
      typedArraySet(this, typedArraySubarray(bytes, 0, toWrite), off);
    }
    return toWrite;
  };

  Buffer.prototype.fill = function fill(val, offset, end, encoding) {
    const len = this.length;
    if (typeof offset === 'string') {
      encoding = offset;
      offset = 0;
      end = len;
    } else if (typeof end === 'string') {
      encoding = end;
      end = len;
    }
    const s = offset === undefined ? 0 : mathMax(0, offset | 0);
    const e = end === undefined ? len : mathMin(len, end | 0);
    if (e <= s) return this;
    if (typeof val === 'number') {
      typedArrayFill(this, val & 0xff, s, e);
      return this;
    }
    if (typeof val === 'boolean') {
      typedArrayFill(this, val ? 1 : 0, s, e);
      return this;
    }
    let bytes;
    if (typeof val === 'string') {
      bytes = encodeStringToBytes(val, assertValidEncoding(encoding));
    } else if (arrayBufferIsView(val)) {
      bytes = new Uint8ArrayCtor(
        typedArrayBufferGet(val),
        typedArrayByteOffsetGet(val),
        typedArrayByteLengthGet(val),
      );
    } else {
      typedArrayFill(this, 0, s, e);
      return this;
    }
    if (bytes.length === 0) {
      typedArrayFill(this, 0, s, e);
      return this;
    }
    if (bytes.length === 1) {
      typedArrayFill(this, bytes[0], s, e);
      return this;
    }
    for (let i = s; i < e; i++) {
      this[i] = bytes[(i - s) % bytes.length];
    }
    return this;
  };

  Buffer.prototype.copy = function copy(target, targetStart, sourceStart, sourceEnd) {
    if (!arrayBufferIsView(target)) {
      throw createNodeError(
        'ERR_INVALID_ARG_TYPE',
        'The "target" argument must be an instance of Buffer or Uint8Array.',
        TypeErrorCtor,
      );
    }
    const ts = targetStart === undefined ? 0 : mathMax(0, targetStart | 0);
    const ss = sourceStart === undefined ? 0 : mathMax(0, sourceStart | 0);
    const se = sourceEnd === undefined ? this.length : mathMin(this.length, sourceEnd | 0);
    if (ts >= target.length || ss >= se) return 0;
    const count = mathMin(se - ss, target.length - ts);
    typedArraySet(target, typedArraySubarray(this, ss, ss + count), ts);
    return count;
  };

  Buffer.prototype.subarray = function subarray(start, end) {
    return wrapUint8Array(typedArraySubarray(this, start, end));
  };

  // Node.js Buffer.prototype.slice returns a view (unlike Uint8Array.prototype.slice).
  Buffer.prototype.slice = function slice(start, end) {
    return wrapUint8Array(typedArraySubarray(this, start, end));
  };

  Buffer.prototype.equals = function equals(other) {
    return Buffer.compare(this, other) === 0;
  };

  Buffer.prototype.compare = function compare(
    target,
    targetStart,
    targetEnd,
    sourceStart,
    sourceEnd,
  ) {
    if (!arrayBufferIsView(target)) {
      throw createNodeError(
        'ERR_INVALID_ARG_TYPE',
        'The "target" argument must be an instance of Buffer or Uint8Array.',
        TypeErrorCtor,
      );
    }
    const ts = targetStart === undefined ? 0 : mathMax(0, targetStart | 0);
    const te = targetEnd === undefined ? target.length : mathMin(target.length, targetEnd | 0);
    const ss = sourceStart === undefined ? 0 : mathMax(0, sourceStart | 0);
    const se = sourceEnd === undefined ? this.length : mathMin(this.length, sourceEnd | 0);
    return Buffer.compare(typedArraySubarray(this, ss, se), typedArraySubarray(target, ts, te));
  };

  Buffer.prototype.indexOf = function indexOf(val, byteOffset, encoding) {
    if (typeof byteOffset === 'string') {
      encoding = byteOffset;
      byteOffset = 0;
    }
    const len = this.length;
    let start = byteOffset === undefined ? 0 : byteOffset | 0;
    if (start < 0) start = mathMax(0, len + start);
    if (typeof val === 'number') {
      const needle = val & 0xff;
      for (let i = start; i < len; i++) {
        if (this[i] === needle) return i;
      }
      return -1;
    }
    const needle =
      typeof val === 'string' ? encodeStringToBytes(val, assertValidEncoding(encoding)) : val;
    if (!arrayBufferIsView(needle)) return -1;
    if (needle.length === 0) return start <= len ? start : len;
    const limit = len - needle.length;
    outer: for (let i = start; i <= limit; i++) {
      for (let j = 0; j < needle.length; j++) {
        if (this[i + j] !== needle[j]) continue outer;
      }
      return i;
    }
    return -1;
  };

  Buffer.prototype.lastIndexOf = function lastIndexOf(val, byteOffset, encoding) {
    if (typeof byteOffset === 'string') {
      encoding = byteOffset;
      byteOffset = this.length - 1;
    }
    const len = this.length;
    let start = byteOffset === undefined ? len - 1 : byteOffset | 0;
    if (start < 0) start = len + start;
    if (typeof val === 'number') {
      const needle = val & 0xff;
      for (let i = mathMin(start, len - 1); i >= 0; i--) {
        if (this[i] === needle) return i;
      }
      return -1;
    }
    const needle =
      typeof val === 'string' ? encodeStringToBytes(val, assertValidEncoding(encoding)) : val;
    if (!arrayBufferIsView(needle)) return -1;
    if (needle.length === 0) return mathMin(mathMax(0, start), len);
    const maxStart = mathMin(start, len - needle.length);
    outer: for (let i = maxStart; i >= 0; i--) {
      for (let j = 0; j < needle.length; j++) {
        if (this[i + j] !== needle[j]) continue outer;
      }
      return i;
    }
    return -1;
  };

  Buffer.prototype.includes = function includes(val, byteOffset, encoding) {
    return this.indexOf(val, byteOffset, encoding) !== -1;
  };

  Buffer.prototype.swap16 = function swap16() {
    const len = this.length;
    if (len % 2 !== 0) {
      throw createNodeError(
        'ERR_INVALID_BUFFER_SIZE',
        'Buffer size must be a multiple of 16-bits',
        RangeErrorCtor,
      );
    }
    for (let i = 0; i < len; i += 2) {
      const t = this[i];
      this[i] = this[i + 1];
      this[i + 1] = t;
    }
    return this;
  };

  Buffer.prototype.swap32 = function swap32() {
    const len = this.length;
    if (len % 4 !== 0) {
      throw createNodeError(
        'ERR_INVALID_BUFFER_SIZE',
        'Buffer size must be a multiple of 32-bits',
        RangeErrorCtor,
      );
    }
    for (let i = 0; i < len; i += 4) {
      const a = this[i],
        b = this[i + 1];
      this[i] = this[i + 3];
      this[i + 1] = this[i + 2];
      this[i + 2] = b;
      this[i + 3] = a;
    }
    return this;
  };

  Buffer.prototype.swap64 = function swap64() {
    const len = this.length;
    if (len % 8 !== 0) {
      throw createNodeError(
        'ERR_INVALID_BUFFER_SIZE',
        'Buffer size must be a multiple of 64-bits',
        RangeErrorCtor,
      );
    }
    for (let i = 0; i < len; i += 8) {
      for (let j = 0; j < 4; j++) {
        const t = this[i + j];
        this[i + j] = this[i + 7 - j];
        this[i + 7 - j] = t;
      }
    }
    return this;
  };

  function checkOffset(buf, offset, ext) {
    if (!numberIsInteger(offset) || offset < 0 || offset + ext > buf.length) {
      throw createNodeError('ERR_OUT_OF_RANGE', 'Index out of range', RangeErrorCtor);
    }
  }

  function makeView(buf) {
    return new DataViewCtor(
      typedArrayBufferGet(buf),
      typedArrayByteOffsetGet(buf),
      typedArrayByteLengthGet(buf),
    );
  }

  Buffer.prototype.readUInt8 = Buffer.prototype.readUint8 = function readUInt8(offset = 0) {
    checkOffset(this, offset, 1);
    return this[offset];
  };
  Buffer.prototype.readInt8 = function readInt8(offset = 0) {
    checkOffset(this, offset, 1);
    const v = this[offset];
    return v & 0x80 ? v - 256 : v;
  };
  Buffer.prototype.readUInt16LE = Buffer.prototype.readUint16LE = function readUInt16LE(
    offset = 0,
  ) {
    checkOffset(this, offset, 2);
    return this[offset] | (this[offset + 1] << 8);
  };
  Buffer.prototype.readUInt16BE = Buffer.prototype.readUint16BE = function readUInt16BE(
    offset = 0,
  ) {
    checkOffset(this, offset, 2);
    return (this[offset] << 8) | this[offset + 1];
  };
  Buffer.prototype.readInt16LE = function readInt16LE(offset = 0) {
    checkOffset(this, offset, 2);
    const v = this[offset] | (this[offset + 1] << 8);
    return v & 0x8000 ? v - 0x10000 : v;
  };
  Buffer.prototype.readInt16BE = function readInt16BE(offset = 0) {
    checkOffset(this, offset, 2);
    const v = (this[offset] << 8) | this[offset + 1];
    return v & 0x8000 ? v - 0x10000 : v;
  };
  Buffer.prototype.readUInt32LE = Buffer.prototype.readUint32LE = function readUInt32LE(
    offset = 0,
  ) {
    checkOffset(this, offset, 4);
    return (
      (this[offset] | (this[offset + 1] << 8) | (this[offset + 2] << 16)) +
      this[offset + 3] * 0x1000000
    );
  };
  Buffer.prototype.readUInt32BE = Buffer.prototype.readUint32BE = function readUInt32BE(
    offset = 0,
  ) {
    checkOffset(this, offset, 4);
    return (
      this[offset] * 0x1000000 +
      ((this[offset + 1] << 16) | (this[offset + 2] << 8) | this[offset + 3])
    );
  };
  Buffer.prototype.readInt32LE = function readInt32LE(offset = 0) {
    checkOffset(this, offset, 4);
    return (
      this[offset] | (this[offset + 1] << 8) | (this[offset + 2] << 16) | (this[offset + 3] << 24)
    );
  };
  Buffer.prototype.readInt32BE = function readInt32BE(offset = 0) {
    checkOffset(this, offset, 4);
    return (
      (this[offset] << 24) | (this[offset + 1] << 16) | (this[offset + 2] << 8) | this[offset + 3]
    );
  };
  Buffer.prototype.readUIntLE = Buffer.prototype.readUintLE = function readUIntLE(
    offset,
    byteLength,
  ) {
    checkOffset(this, offset, byteLength);
    let val = this[offset];
    let mul = 1;
    let i = 0;
    while (++i < byteLength && (mul *= 0x100)) val += this[offset + i] * mul;
    return val;
  };
  Buffer.prototype.readUIntBE = Buffer.prototype.readUintBE = function readUIntBE(
    offset,
    byteLength,
  ) {
    checkOffset(this, offset, byteLength);
    let val = this[offset + --byteLength];
    let mul = 1;
    while (byteLength > 0 && (mul *= 0x100)) val += this[offset + --byteLength] * mul;
    return val;
  };
  Buffer.prototype.readIntLE = function readIntLE(offset, byteLength) {
    checkOffset(this, offset, byteLength);
    let val = this[offset];
    let mul = 1;
    let i = 0;
    while (++i < byteLength && (mul *= 0x100)) val += this[offset + i] * mul;
    mul *= 0x80;
    if (val >= mul) val -= mul * 2;
    return val;
  };
  Buffer.prototype.readIntBE = function readIntBE(offset, byteLength) {
    checkOffset(this, offset, byteLength);
    let i = byteLength;
    let mul = 1;
    let val = this[offset + --i];
    while (i > 0 && (mul *= 0x100)) val += this[offset + --i] * mul;
    mul *= 0x80;
    if (val >= mul) val -= mul * 2;
    return val;
  };
  Buffer.prototype.readFloatLE = function readFloatLE(offset = 0) {
    checkOffset(this, offset, 4);
    return makeView(this).getFloat32(offset, true);
  };
  Buffer.prototype.readFloatBE = function readFloatBE(offset = 0) {
    checkOffset(this, offset, 4);
    return makeView(this).getFloat32(offset, false);
  };
  Buffer.prototype.readDoubleLE = function readDoubleLE(offset = 0) {
    checkOffset(this, offset, 8);
    return makeView(this).getFloat64(offset, true);
  };
  Buffer.prototype.readDoubleBE = function readDoubleBE(offset = 0) {
    checkOffset(this, offset, 8);
    return makeView(this).getFloat64(offset, false);
  };
  Buffer.prototype.readBigUInt64LE = Buffer.prototype.readBigUint64LE = function readBigUInt64LE(
    offset = 0,
  ) {
    checkOffset(this, offset, 8);
    return makeView(this).getBigUint64(offset, true);
  };
  Buffer.prototype.readBigUInt64BE = Buffer.prototype.readBigUint64BE = function readBigUInt64BE(
    offset = 0,
  ) {
    checkOffset(this, offset, 8);
    return makeView(this).getBigUint64(offset, false);
  };
  Buffer.prototype.readBigInt64LE = function readBigInt64LE(offset = 0) {
    checkOffset(this, offset, 8);
    return makeView(this).getBigInt64(offset, true);
  };
  Buffer.prototype.readBigInt64BE = function readBigInt64BE(offset = 0) {
    checkOffset(this, offset, 8);
    return makeView(this).getBigInt64(offset, false);
  };

  Buffer.prototype.writeUInt8 = Buffer.prototype.writeUint8 = function writeUInt8(
    value,
    offset = 0,
  ) {
    checkOffset(this, offset, 1);
    this[offset] = value & 0xff;
    return offset + 1;
  };
  Buffer.prototype.writeInt8 = function writeInt8(value, offset = 0) {
    checkOffset(this, offset, 1);
    this[offset] = value & 0xff;
    return offset + 1;
  };
  Buffer.prototype.writeUInt16LE = Buffer.prototype.writeUint16LE = function writeUInt16LE(
    value,
    offset = 0,
  ) {
    checkOffset(this, offset, 2);
    this[offset] = value & 0xff;
    this[offset + 1] = (value >>> 8) & 0xff;
    return offset + 2;
  };
  Buffer.prototype.writeUInt16BE = Buffer.prototype.writeUint16BE = function writeUInt16BE(
    value,
    offset = 0,
  ) {
    checkOffset(this, offset, 2);
    this[offset] = (value >>> 8) & 0xff;
    this[offset + 1] = value & 0xff;
    return offset + 2;
  };
  Buffer.prototype.writeInt16LE = function writeInt16LE(value, offset = 0) {
    return this.writeUInt16LE(value & 0xffff, offset);
  };
  Buffer.prototype.writeInt16BE = function writeInt16BE(value, offset = 0) {
    return this.writeUInt16BE(value & 0xffff, offset);
  };
  Buffer.prototype.writeUInt32LE = Buffer.prototype.writeUint32LE = function writeUInt32LE(
    value,
    offset = 0,
  ) {
    checkOffset(this, offset, 4);
    this[offset] = value & 0xff;
    this[offset + 1] = (value >>> 8) & 0xff;
    this[offset + 2] = (value >>> 16) & 0xff;
    this[offset + 3] = (value >>> 24) & 0xff;
    return offset + 4;
  };
  Buffer.prototype.writeUInt32BE = Buffer.prototype.writeUint32BE = function writeUInt32BE(
    value,
    offset = 0,
  ) {
    checkOffset(this, offset, 4);
    this[offset] = (value >>> 24) & 0xff;
    this[offset + 1] = (value >>> 16) & 0xff;
    this[offset + 2] = (value >>> 8) & 0xff;
    this[offset + 3] = value & 0xff;
    return offset + 4;
  };
  Buffer.prototype.writeInt32LE = function writeInt32LE(value, offset = 0) {
    return this.writeUInt32LE(value >>> 0, offset);
  };
  Buffer.prototype.writeInt32BE = function writeInt32BE(value, offset = 0) {
    return this.writeUInt32BE(value >>> 0, offset);
  };
  Buffer.prototype.writeUIntLE = Buffer.prototype.writeUintLE = function writeUIntLE(
    value,
    offset,
    byteLength,
  ) {
    checkOffset(this, offset, byteLength);
    let mul = 1;
    let i = 0;
    this[offset] = value & 0xff;
    while (++i < byteLength && (mul *= 0x100)) {
      this[offset + i] = (value / mul) & 0xff;
    }
    return offset + byteLength;
  };
  Buffer.prototype.writeUIntBE = Buffer.prototype.writeUintBE = function writeUIntBE(
    value,
    offset,
    byteLength,
  ) {
    checkOffset(this, offset, byteLength);
    let i = byteLength - 1;
    let mul = 1;
    this[offset + i] = value & 0xff;
    while (--i >= 0 && (mul *= 0x100)) {
      this[offset + i] = (value / mul) & 0xff;
    }
    return offset + byteLength;
  };
  Buffer.prototype.writeIntLE = function writeIntLE(value, offset, byteLength) {
    checkOffset(this, offset, byteLength);
    let i = 0;
    let mul = 1;
    let sub = 0;
    this[offset] = value & 0xff;
    while (++i < byteLength && (mul *= 0x100)) {
      if (value < 0 && sub === 0 && this[offset + i - 1] !== 0) sub = 1;
      this[offset + i] = (((value / mul) >> 0) - sub) & 0xff;
    }
    return offset + byteLength;
  };
  Buffer.prototype.writeIntBE = function writeIntBE(value, offset, byteLength) {
    checkOffset(this, offset, byteLength);
    let i = byteLength - 1;
    let mul = 1;
    let sub = 0;
    this[offset + i] = value & 0xff;
    while (--i >= 0 && (mul *= 0x100)) {
      if (value < 0 && sub === 0 && this[offset + i + 1] !== 0) sub = 1;
      this[offset + i] = (((value / mul) >> 0) - sub) & 0xff;
    }
    return offset + byteLength;
  };
  Buffer.prototype.writeFloatLE = function writeFloatLE(value, offset = 0) {
    checkOffset(this, offset, 4);
    makeView(this).setFloat32(offset, value, true);
    return offset + 4;
  };
  Buffer.prototype.writeFloatBE = function writeFloatBE(value, offset = 0) {
    checkOffset(this, offset, 4);
    makeView(this).setFloat32(offset, value, false);
    return offset + 4;
  };
  Buffer.prototype.writeDoubleLE = function writeDoubleLE(value, offset = 0) {
    checkOffset(this, offset, 8);
    makeView(this).setFloat64(offset, value, true);
    return offset + 8;
  };
  Buffer.prototype.writeDoubleBE = function writeDoubleBE(value, offset = 0) {
    checkOffset(this, offset, 8);
    makeView(this).setFloat64(offset, value, false);
    return offset + 8;
  };
  Buffer.prototype.writeBigUInt64LE = Buffer.prototype.writeBigUint64LE = function writeBigUInt64LE(
    value,
    offset = 0,
  ) {
    checkOffset(this, offset, 8);
    makeView(this).setBigUint64(offset, BigIntCtor(value), true);
    return offset + 8;
  };
  Buffer.prototype.writeBigUInt64BE = Buffer.prototype.writeBigUint64BE = function writeBigUInt64BE(
    value,
    offset = 0,
  ) {
    checkOffset(this, offset, 8);
    makeView(this).setBigUint64(offset, BigIntCtor(value), false);
    return offset + 8;
  };
  Buffer.prototype.writeBigInt64LE = function writeBigInt64LE(value, offset = 0) {
    checkOffset(this, offset, 8);
    makeView(this).setBigInt64(offset, BigIntCtor(value), true);
    return offset + 8;
  };
  Buffer.prototype.writeBigInt64BE = function writeBigInt64BE(value, offset = 0) {
    checkOffset(this, offset, 8);
    makeView(this).setBigInt64(offset, BigIntCtor(value), false);
    return offset + 8;
  };

  function SlowBuffer(size) {
    return Buffer.allocUnsafeSlow(size);
  }
  SlowBuffer.prototype = Buffer.prototype;

  function isUtf8(input) {
    let bytes;
    if (arrayBufferIsView(input)) {
      bytes = new Uint8ArrayCtor(
        input instanceof DataViewCtor ? dataViewBufferGet(input) : typedArrayBufferGet(input),
        input instanceof DataViewCtor
          ? dataViewByteOffsetGet(input)
          : typedArrayByteOffsetGet(input),
        input instanceof DataViewCtor
          ? dataViewByteLengthGet(input)
          : typedArrayByteLengthGet(input),
      );
    } else if (input instanceof ArrayBufferCtor) {
      bytes = new Uint8ArrayCtor(input);
    } else {
      throw createNodeError(
        'ERR_INVALID_ARG_TYPE',
        'The "input" argument must be an instance of ArrayBuffer or ArrayBufferView.',
        TypeErrorCtor,
      );
    }
    try {
      textDecoderDecode(P.textDecoderFatalUtf8, bytes);
      return true;
    } catch {
      return false;
    }
  }

  function isAscii(input) {
    let bytes;
    if (arrayBufferIsView(input)) {
      bytes = new Uint8ArrayCtor(
        input instanceof DataViewCtor ? dataViewBufferGet(input) : typedArrayBufferGet(input),
        input instanceof DataViewCtor
          ? dataViewByteOffsetGet(input)
          : typedArrayByteOffsetGet(input),
        input instanceof DataViewCtor
          ? dataViewByteLengthGet(input)
          : typedArrayByteLengthGet(input),
      );
    } else if (input instanceof ArrayBufferCtor) {
      bytes = new Uint8ArrayCtor(input);
    } else {
      throw createNodeError(
        'ERR_INVALID_ARG_TYPE',
        'The "input" argument must be an instance of ArrayBuffer or ArrayBufferView.',
        TypeErrorCtor,
      );
    }
    for (let i = 0; i < bytes.length; i++) {
      if ((bytes[i] & 0x80) !== 0) return false;
    }
    return true;
  }

  const constants = objectFreeze({
    MAX_LENGTH: kMaxLength,
    MAX_STRING_LENGTH: kStringMaxLength,
  });

  const bufferModule = {
    Buffer,
    SlowBuffer,
    kMaxLength,
    kStringMaxLength,
    INSPECT_MAX_BYTES,
    constants,
    isUtf8,
    isAscii,
    Blob: P.Blob,
    atob: P.atob,
    btoa: P.btoa,
  };
  bufferModule.default = bufferModule;
  return bufferModule;
}
