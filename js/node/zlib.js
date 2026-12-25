// workerlet node:zlib lazy .rodata slice (ZLIB-QUOTA-01 & PROTO-ISO-01).
//
// Backed by hardened vendored miniz in src/worker/node_zlib.cc:
// - mz_stream.zalloc/zfree and intermediate output buffers route to js_malloc_rt/js_free_rt
// - C-loop real-time maxOutputLength cutoff (default 32 MiB) defeating zip bombs
// - Native returns ArrayBuffer directly (immune to globalThis.Uint8Array mutation)
// - Native mz_crc32, multi-member RFC 1952 gzip + FHCRC verification, and Unzip sniffing
// - Brotli / Zstd / preset dictionary fail closed with ERR_ZLIB_UNSUPPORTED

export function initNodeZlibModule(P, native, globalsState) {
  const {
    Uint8Array: Uint8ArrayCtor,
    ArrayBuffer: ArrayBufferCtor,
    DataView: DataViewCtor,
    TypeError: TypeErrorCtor,
    RangeError: RangeErrorCtor,
    objectFreeze,
    objectSetPrototypeOf,
    objectHasOwn,
    numberIsInteger,
    arrayBufferIsView,
    typedArrayBufferGet,
    typedArrayByteOffsetGet,
    typedArrayByteLengthGet,
    dataViewBufferGet,
    dataViewByteOffsetGet,
    dataViewByteLengthGet,
    createNodeError,
  } = P;
  const { Buffer } = globalsState.bufferModule;

  // Mode constants matching src/worker/node_zlib.cc
  const MODE_DEFLATE = 0;
  const MODE_INFLATE = 1;
  const MODE_GZIP = 2;
  const MODE_GUNZIP = 3;
  const MODE_DEFLATE_RAW = 4;
  const MODE_INFLATE_RAW = 5;
  const MODE_UNZIP = 6;

  function toBytes(input) {
    if (typeof input === 'string') return Buffer.from(input, 'utf8');
    if (Buffer.isBuffer(input)) return input;
    if (arrayBufferIsView(input)) {
      const ab =
        input instanceof DataViewCtor ? dataViewBufferGet(input) : typedArrayBufferGet(input);
      const bo =
        input instanceof DataViewCtor
          ? dataViewByteOffsetGet(input)
          : typedArrayByteOffsetGet(input);
      const bl =
        input instanceof DataViewCtor
          ? dataViewByteLengthGet(input)
          : typedArrayByteLengthGet(input);
      return new Uint8ArrayCtor(ab, bo, bl);
    }
    if (input instanceof ArrayBufferCtor) return new Uint8ArrayCtor(input);
    throw createNodeError(
      'ERR_INVALID_ARG_TYPE',
      'The "buffer" argument must be of type string or an instance of Buffer, TypedArray, or DataView.',
      TypeErrorCtor,
    );
  }

  function wrapArrayBuffer(ab) {
    return Buffer.from(ab);
  }

  function validateOptions(options, mode) {
    let level = -1;
    let maxOutputLength = 32 * 1024 * 1024;
    if (options === undefined || options === null) {
      return { level, maxOutputLength };
    }
    if (typeof options !== 'object') {
      throw createNodeError(
        'ERR_INVALID_ARG_TYPE',
        'The "options" argument must be of type object.',
        TypeErrorCtor,
      );
    }
    if (objectHasOwn(options, 'dictionary') && options.dictionary !== undefined) {
      throw createNodeError(
        'ERR_ZLIB_UNSUPPORTED',
        'zlib preset dictionaries are not supported in workerlet',
      );
    }
    if (objectHasOwn(options, 'windowBits') && options.windowBits !== undefined) {
      const wb = options.windowBits;
      if (typeof wb !== 'number' || !numberIsInteger(wb)) {
        throw createNodeError(
          'ERR_OUT_OF_RANGE',
          'The value of "options.windowBits" must be an integer.',
          RangeErrorCtor,
        );
      }
      // RA-P2-3: Validate per-mode Node.js windowBits ranges; miniz supports only
      // 15-bit base windows (15 / -15 / 31 / 47 / 0 for inflate/unzip).
      let inRange = false;
      let supported = false;
      if (mode === MODE_DEFLATE_RAW || mode === MODE_INFLATE_RAW) {
        inRange = (wb >= -15 && wb <= -8) || (wb >= 8 && wb <= 15);
        supported = wb === -15 || wb === 15;
      } else if (mode === MODE_GZIP || mode === MODE_GUNZIP) {
        inRange = (wb >= 8 && wb <= 15) || (wb >= 24 && wb <= 31);
        supported = wb === 15 || wb === 31;
      } else if (mode === MODE_UNZIP) {
        inRange =
          wb === 0 || (wb >= 8 && wb <= 15) || (wb >= 24 && wb <= 31) || (wb >= 40 && wb <= 47);
        supported = wb === 0 || wb === 15 || wb === 31 || wb === 47;
      } else if (mode === MODE_INFLATE) {
        inRange = wb === 0 || (wb >= 8 && wb <= 15);
        supported = wb === 0 || wb === 15;
      } else {
        // MODE_DEFLATE
        inRange = wb >= 8 && wb <= 15;
        supported = wb === 15;
      }
      if (!inRange) {
        throw createNodeError(
          'ERR_OUT_OF_RANGE',
          `The value of "options.windowBits" is out of range. Received ${wb}`,
          RangeErrorCtor,
        );
      }
      if (!supported) {
        throw createNodeError(
          'ERR_ZLIB_UNSUPPORTED',
          `Custom zlib windowBits (${wb}) is not supported in workerlet (only 15-bit windows are supported).`,
        );
      }
    }
    if (objectHasOwn(options, 'level') && options.level !== undefined) {
      const lv = options.level;
      if (typeof lv !== 'number' || !numberIsInteger(lv) || lv < -1 || lv > 9) {
        throw createNodeError(
          'ERR_OUT_OF_RANGE',
          'The value of "options.level" is out of range (expected integer -1..9).',
          RangeErrorCtor,
        );
      }
      level = lv;
    }
    if (objectHasOwn(options, 'maxOutputLength') && options.maxOutputLength !== undefined) {
      const mol = options.maxOutputLength;
      if (typeof mol !== 'number' || !numberIsInteger(mol) || mol < 0) {
        throw createNodeError(
          'ERR_OUT_OF_RANGE',
          'The value of "options.maxOutputLength" must be a non-negative integer.',
          RangeErrorCtor,
        );
      }
      maxOutputLength = mol;
    }
    return { level, maxOutputLength };
  }

  function runZlibSync(mode, input, options) {
    const { level, maxOutputLength } = validateOptions(options, mode);
    return wrapArrayBuffer(native.zlibProcess(mode, toBytes(input), level, maxOutputLength));
  }

  function runZlibAsync(mode, input, options, callback) {
    if (typeof options === 'function') {
      callback = options;
      options = undefined;
    }
    if (typeof callback !== 'function') {
      throw createNodeError(
        'ERR_INVALID_ARG_TYPE',
        'The "callback" argument must be of type function.',
        TypeErrorCtor,
      );
    }
    try {
      const out = runZlibSync(mode, input, options);
      native.enqueueNextTick(() => callback(null, out));
    } catch (err) {
      native.enqueueNextTick(() => callback(err));
    }
  }

  function makeStreamClass(mode, name) {
    let linked = false;
    function ZlibTransform(options) {
      const { Transform } = native.getBuiltinModule('node:stream');
      if (!linked) {
        objectSetPrototypeOf(ZlibTransform.prototype, Transform.prototype);
        linked = true;
      }
      const opts = options !== undefined && options !== null ? options : undefined;
      validateOptions(opts, mode);
      const chunks = [];
      const t = new Transform({
        transform(chunk, _enc, cb) {
          P.arrayPush(chunks, toBytes(chunk));
          cb();
        },
        flush(cb) {
          try {
            const input =
              chunks.length === 0
                ? Buffer.alloc(0)
                : chunks.length === 1
                  ? chunks[0]
                  : Buffer.concat(chunks);
            const out = runZlibSync(mode, input, opts);
            if (out.length > 0) this.push(out);
            cb();
          } catch (err) {
            cb(err);
          }
        },
      });
      objectSetPrototypeOf(t, ZlibTransform.prototype);
      return t;
    }
    P.objectDefineProperty(ZlibTransform, 'name', { value: name, configurable: true });
    return ZlibTransform;
  }

  const Gzip = makeStreamClass(MODE_GZIP, 'Gzip');
  const Gunzip = makeStreamClass(MODE_GUNZIP, 'Gunzip');
  const Deflate = makeStreamClass(MODE_DEFLATE, 'Deflate');
  const Inflate = makeStreamClass(MODE_INFLATE, 'Inflate');
  const DeflateRaw = makeStreamClass(MODE_DEFLATE_RAW, 'DeflateRaw');
  const InflateRaw = makeStreamClass(MODE_INFLATE_RAW, 'InflateRaw');
  const Unzip = makeStreamClass(MODE_UNZIP, 'Unzip');

  function unsupportedCodec(name) {
    return function unsupportedZlibCodec() {
      throw createNodeError(
        'ERR_ZLIB_UNSUPPORTED',
        `zlib.${name} is not supported in workerlet (only gzip/deflate/deflateRaw/unzip are supported)`,
      );
    };
  }

  function crc32(data, value = 0) {
    return native.zlibCrc32(toBytes(data), value >>> 0);
  }

  const constants = objectFreeze({
    Z_NO_FLUSH: 0,
    Z_PARTIAL_FLUSH: 1,
    Z_SYNC_FLUSH: 2,
    Z_FULL_FLUSH: 3,
    Z_FINISH: 4,
    Z_OK: 0,
    Z_STREAM_END: 1,
    Z_NO_COMPRESSION: 0,
    Z_BEST_SPEED: 1,
    Z_BEST_COMPRESSION: 9,
    Z_DEFAULT_COMPRESSION: -1,
    Z_DEFAULT_STRATEGY: 0,
    Z_DEFAULT_WINDOWBITS: 15,
    Z_DEFAULT_CHUNK: 16 * 1024,
  });

  const zlibModule = {
    constants,
    crc32,
    deflateSync: (buf, opts) => runZlibSync(MODE_DEFLATE, buf, opts),
    inflateSync: (buf, opts) => runZlibSync(MODE_INFLATE, buf, opts),
    gzipSync: (buf, opts) => runZlibSync(MODE_GZIP, buf, opts),
    gunzipSync: (buf, opts) => runZlibSync(MODE_GUNZIP, buf, opts),
    deflateRawSync: (buf, opts) => runZlibSync(MODE_DEFLATE_RAW, buf, opts),
    inflateRawSync: (buf, opts) => runZlibSync(MODE_INFLATE_RAW, buf, opts),
    unzipSync: (buf, opts) => runZlibSync(MODE_UNZIP, buf, opts),
    deflate: (buf, opts, cb) => runZlibAsync(MODE_DEFLATE, buf, opts, cb),
    inflate: (buf, opts, cb) => runZlibAsync(MODE_INFLATE, buf, opts, cb),
    gzip: (buf, opts, cb) => runZlibAsync(MODE_GZIP, buf, opts, cb),
    gunzip: (buf, opts, cb) => runZlibAsync(MODE_GUNZIP, buf, opts, cb),
    deflateRaw: (buf, opts, cb) => runZlibAsync(MODE_DEFLATE_RAW, buf, opts, cb),
    inflateRaw: (buf, opts, cb) => runZlibAsync(MODE_INFLATE_RAW, buf, opts, cb),
    unzip: (buf, opts, cb) => runZlibAsync(MODE_UNZIP, buf, opts, cb),
    Gzip,
    Gunzip,
    Deflate,
    Inflate,
    DeflateRaw,
    InflateRaw,
    Unzip,
    createGzip: (opts) => new Gzip(opts),
    createGunzip: (opts) => new Gunzip(opts),
    createDeflate: (opts) => new Deflate(opts),
    createInflate: (opts) => new Inflate(opts),
    createDeflateRaw: (opts) => new DeflateRaw(opts),
    createInflateRaw: (opts) => new InflateRaw(opts),
    createUnzip: (opts) => new Unzip(opts),
    // Brotli / Zstd fail closed
    brotliCompress: unsupportedCodec('brotliCompress'),
    brotliCompressSync: unsupportedCodec('brotliCompressSync'),
    brotliDecompress: unsupportedCodec('brotliDecompress'),
    brotliDecompressSync: unsupportedCodec('brotliDecompressSync'),
    createBrotliCompress: unsupportedCodec('createBrotliCompress'),
    createBrotliDecompress: unsupportedCodec('createBrotliDecompress'),
    zstdCompress: unsupportedCodec('zstdCompress'),
    zstdCompressSync: unsupportedCodec('zstdCompressSync'),
    zstdDecompress: unsupportedCodec('zstdDecompress'),
    zstdDecompressSync: unsupportedCodec('zstdDecompressSync'),
    createZstdCompress: unsupportedCodec('createZstdCompress'),
    createZstdDecompress: unsupportedCodec('createZstdDecompress'),
  };
  zlibModule.default = zlibModule;
  return zlibModule;
}
