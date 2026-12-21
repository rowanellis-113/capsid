// Capsid node:zlib lazy .rodata slice (ZLIB-QUOTA-01 & PROTO-ISO-01).
//
// Backed by hardened vendored miniz in src/worker/node_zlib.cc:
// - mz_stream.zalloc/zfree routed to js_malloc_rt/js_free_rt (js_heap_limit tracked)
// - C-loop real-time maxOutputLength cutoff (default 32 MiB) defeating zip bombs
// - Native mz_crc32 and Unzip header sniffing
// - Brotli / Zstd fail closed with ERR_ZLIB_UNSUPPORTED

export function initNodeZlibModule(P, native, globalsState) {
  const {
    Uint8Array: Uint8ArrayCtor,
    ArrayBuffer: ArrayBufferCtor,
    DataView: DataViewCtor,
    TypeError: TypeErrorCtor,
    objectFreeze,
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

  function wrapBuffer(u8) {
    return Buffer.from(u8.buffer, u8.byteOffset, u8.byteLength);
  }

  function runZlibSync(mode, input, options) {
    const level = options && typeof options.level === 'number' ? options.level | 0 : -1;
    const maxOutputLength =
      options && typeof options.maxOutputLength === 'number'
        ? options.maxOutputLength >>> 0
        : 32 * 1024 * 1024;
    return wrapBuffer(native.zlibProcess(mode, toBytes(input), level, maxOutputLength));
  }

  function runZlibAsync(mode, input, options, callback) {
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
    try {
      const out = runZlibSync(mode, input, options);
      native.enqueueNextTick(() => callback(null, out));
    } catch (err) {
      native.enqueueNextTick(() => callback(err));
    }
  }

  function makeStreamClass(mode) {
    return function ZlibTransform(options) {
      const { Transform } = native.getBuiltinModule('node:stream');
      const chunks = [];
      const opts = options || {};
      const t = new Transform({
        transform(chunk, _enc, cb) {
          P.arrayPush(chunks, toBytes(chunk));
          cb();
        },
        flush(cb) {
          try {
            const input = chunks.length === 1 ? chunks[0] : Buffer.concat(chunks);
            const out = runZlibSync(mode, input, opts);
            if (out.length > 0) this.push(out);
            cb();
          } catch (err) {
            cb(err);
          }
        },
      });
      return t;
    };
  }

  const Gzip = makeStreamClass(MODE_GZIP);
  const Gunzip = makeStreamClass(MODE_GUNZIP);
  const Deflate = makeStreamClass(MODE_DEFLATE);
  const Inflate = makeStreamClass(MODE_INFLATE);
  const DeflateRaw = makeStreamClass(MODE_DEFLATE_RAW);
  const InflateRaw = makeStreamClass(MODE_INFLATE_RAW);
  const Unzip = makeStreamClass(MODE_UNZIP);

  function unsupportedCodec(name) {
    return function unsupportedZlibCodec() {
      throw createNodeError(
        'ERR_ZLIB_UNSUPPORTED',
        `zlib.${name} is not supported in Capsid (only gzip/deflate/deflateRaw/unzip are supported)`,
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
