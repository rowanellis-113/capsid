// Hardened miniz C bindings for node:zlib (ZLIB-QUOTA-01).
//
// Security invariants:
// 1. mz_stream.zalloc / zfree AND the intermediate output buffer route directly
//    through QuickJS js_malloc_rt / js_realloc_rt / js_free_rt so all working
//    memory is billed to js_heap_limit.
// 2. Decompression checks max_output_length on EVERY mz_inflate() iteration
//    BEFORE growing the output buffer, defeating zip bombs before OOM.
// 3. Returns a raw ArrayBuffer directly (never looking up mutable globalThis.Uint8Array).
// 4. zipCreate / zipExtract are NEVER exposed.

#include "worker/node_zlib.h"

#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#include <miniz.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>

namespace workerlet {
namespace worker {
namespace {

constexpr int kModeDeflate = 0;
constexpr int kModeInflate = 1;
constexpr int kModeGzip = 2;
constexpr int kModeGunzip = 3;
constexpr int kModeDeflateRaw = 4;
constexpr int kModeInflateRaw = 5;
constexpr int kModeUnzip = 6;

constexpr uint32_t kDefaultMaxOutputBytes = 32u * 1024u * 1024u;
constexpr uint32_t kHardMaxOutputBytes = 64u * 1024u * 1024u;
constexpr size_t kChunkBytes = 16u * 1024u;

void* qjs_miniz_alloc(void* opaque, size_t items, size_t size) {
    JSRuntime* rt = static_cast<JSRuntime*>(opaque);
    if (!rt || items == 0 || size == 0) {
        return nullptr;
    }
    if (items > std::numeric_limits<size_t>::max() / size) {
        return nullptr;
    }
    return js_malloc_rt(rt, items * size);
}

void qjs_miniz_free(void* opaque, void* address) {
    JSRuntime* rt = static_cast<JSRuntime*>(opaque);
    if (rt && address) {
        js_free_rt(rt, address);
    }
}

// QuickJS-heap-billed byte buffer (avoids unbilled std::vector growth).
class QjsByteBuffer {
  public:
    explicit QjsByteBuffer(JSRuntime* rt) : rt_(rt) {}
    ~QjsByteBuffer() {
        if (data_) {
            js_free_rt(rt_, data_);
        }
    }
    QjsByteBuffer(const QjsByteBuffer&) = delete;
    QjsByteBuffer& operator=(const QjsByteBuffer&) = delete;

    bool append(const uint8_t* src, size_t n) {
        if (n == 0) {
            return true;
        }
        if (n > std::numeric_limits<size_t>::max() - size_) {
            return false;
        }
        const size_t needed = size_ + n;
        if (needed > cap_) {
            size_t new_cap = cap_ == 0 ? std::max<size_t>(256u, needed) : cap_;
            while (new_cap < needed) {
                if (new_cap > std::numeric_limits<size_t>::max() / 2) {
                    new_cap = needed;
                    break;
                }
                new_cap *= 2;
            }
            uint8_t* next = static_cast<uint8_t*>(js_realloc_rt(rt_, data_, new_cap));
            if (!next) {
                return false;
            }
            data_ = next;
            cap_ = new_cap;
        }
        std::memcpy(data_ + size_, src, n);
        size_ += n;
        return true;
    }

    const uint8_t* data() const { return data_; }
    size_t size() const { return size_; }

  private:
    JSRuntime* rt_ = nullptr;
    uint8_t* data_ = nullptr;
    size_t size_ = 0;
    size_t cap_ = 0;
};

JSValue throw_coded_error(JSContext* ctx, const char* code, const char* msg,
                          bool range_err = false) {
    if (range_err) {
        (void)JS_ThrowRangeError(ctx, "%s", msg);
        JSValue exc = JS_GetException(ctx);
        if (JS_IsObject(exc)) {
            JS_DefinePropertyValueStr(ctx, exc, "code", JS_NewString(ctx, code),
                                      JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
        }
        return JS_Throw(ctx, exc);
    }
    // Use catchable Error (never JS_ThrowInternalError, which QuickJS treats as uncatchable).
    JSValue err = JS_NewError(ctx);
    if (JS_IsObject(err)) {
        JS_DefinePropertyValueStr(ctx, err, "message", JS_NewString(ctx, msg),
                                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
        JS_DefinePropertyValueStr(ctx, err, "code", JS_NewString(ctx, code),
                                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
    }
    return JS_Throw(ctx, err);
}

bool get_bytes_view(JSContext* ctx, JSValueConst val, const uint8_t** data, size_t* size) {
    size_t byte_offset = 0;
    size_t byte_length = 0;
    size_t bytes_per_element = 0;
    JSValue ab = JS_GetTypedArrayBuffer(ctx, val, &byte_offset, &byte_length, &bytes_per_element);
    if (!JS_IsException(ab)) {
        size_t ab_size = 0;
        uint8_t* ptr = JS_GetArrayBuffer(ctx, &ab_size, ab);
        JS_FreeValue(ctx, ab);
        // RA-P1-1: Detached ArrayBuffer sets ab_size = 0 and a pending TypeError.
        if (ptr == nullptr) {
            if (JS_HasException(ctx)) {
                JS_FreeValue(ctx, JS_GetException(ctx));
                return false;
            }
            if (byte_length > 0) {
                return false;
            }
        }
        *data = ptr ? ptr + byte_offset : nullptr;
        *size = byte_length;
        return true;
    }
    JS_FreeValue(ctx, JS_GetException(ctx));
    size_t ab_size = 0;
    uint8_t* ptr = JS_GetArrayBuffer(ctx, &ab_size, val);
    if (ptr == nullptr) {
        if (JS_HasException(ctx)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
            return false;
        }
        *data = nullptr;
        *size = 0;
        return true;
    }
    *data = ptr;
    *size = ab_size;
    return true;
}

JSValue make_arraybuffer(JSContext* ctx, const uint8_t* data, size_t size) {
    static const uint8_t kEmpty = 0;
    return JS_NewArrayBufferCopy(ctx, size > 0 && data ? data : &kEmpty, size);
}

bool parse_gzip_header(const uint8_t* data, size_t size, size_t* header_len) {
    // Minimum RFC 1952 gzip member: 10-byte header + 8-byte trailer.
    if (size < 18 || data[0] != 0x1f || data[1] != 0x8b || data[2] != 8) {
        return false;
    }
    const uint8_t flg = data[3];
    if ((flg & 0xe0u) != 0) {
        return false;
    }
    const size_t limit = size - 8;
    size_t pos = 10;
    if (flg & 0x04u) { // FEXTRA
        if (pos + 2 > limit)
            return false;
        const uint16_t xlen = static_cast<uint16_t>(data[pos] | (data[pos + 1] << 8));
        pos += 2;
        if (pos + xlen > limit)
            return false;
        pos += xlen;
    }
    if (flg & 0x08u) { // FNAME
        while (pos < limit && data[pos] != 0)
            ++pos;
        if (pos >= limit)
            return false;
        ++pos;
    }
    if (flg & 0x10u) { // FCOMMENT
        while (pos < limit && data[pos] != 0)
            ++pos;
        if (pos >= limit)
            return false;
        ++pos;
    }
    if (flg & 0x02u) { // FHCRC (RFC 1952 §2.3.1.2: CRC16 = low 16 bits of CRC32 of header)
        if (pos + 2 > limit)
            return false;
        const uint16_t expected_hcrc = static_cast<uint16_t>(data[pos] | (data[pos + 1] << 8));
        const uint16_t actual_hcrc =
            static_cast<uint16_t>(mz_crc32(MZ_CRC32_INIT, data, pos) & 0xffffu);
        if (actual_hcrc != expected_hcrc)
            return false;
        pos += 2;
    }
    *header_len = pos;
    return true;
}

JSValue js_zlib_process(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 2) {
        return JS_ThrowTypeError(ctx, "zlibProcess requires mode and input");
    }
    int32_t mode = 0;
    if (JS_ToInt32(ctx, &mode, argv[0]) < 0) {
        return JS_EXCEPTION;
    }
    if (mode != kModeDeflate && mode != kModeInflate && mode != kModeGzip && mode != kModeGunzip &&
        mode != kModeDeflateRaw && mode != kModeInflateRaw && mode != kModeUnzip) {
        return throw_coded_error(ctx, "ERR_INVALID_ARG_VALUE", "invalid zlib mode", true);
    }

    const uint8_t* input = nullptr;
    size_t input_len = 0;
    if (!get_bytes_view(ctx, argv[1], &input, &input_len)) {
        return JS_ThrowTypeError(ctx, "zlib input must be a TypedArray or ArrayBuffer");
    }
    int32_t level = MZ_DEFAULT_COMPRESSION;
    if (argc >= 3 && !JS_IsUndefined(argv[2])) {
        if (JS_ToInt32(ctx, &level, argv[2]) < 0) {
            return JS_EXCEPTION;
        }
        if (level < -1 || level > 9) {
            return throw_coded_error(ctx, "ERR_OUT_OF_RANGE", "invalid compression level", true);
        }
    }
    uint32_t max_output = kDefaultMaxOutputBytes;
    if (argc >= 4 && !JS_IsUndefined(argv[3])) {
        int64_t raw_max = 0;
        if (JS_ToInt64(ctx, &raw_max, argv[3]) < 0) {
            return JS_EXCEPTION;
        }
        if (raw_max < 0) {
            return throw_coded_error(ctx, "ERR_OUT_OF_RANGE",
                                     "maxOutputLength must be a non-negative integer", true);
        }
        max_output = raw_max > static_cast<int64_t>(kHardMaxOutputBytes)
                         ? kHardMaxOutputBytes
                         : static_cast<uint32_t>(raw_max);
    }

    const bool is_compress = (mode == kModeDeflate || mode == kModeGzip || mode == kModeDeflateRaw);
    if (!is_compress && input_len == 0) {
        // Node.js returns an empty Buffer for 0-byte decompression inputs.
        return make_arraybuffer(ctx, nullptr, 0);
    }

    if (mode == kModeUnzip) {
        if (input_len >= 2 && input[0] == 0x1f && input[1] == 0x8b) {
            mode = kModeGunzip;
        } else {
            mode = kModeInflate;
        }
    }

    const bool is_gzip = (mode == kModeGzip || mode == kModeGunzip);
    const int window_bits = (mode == kModeDeflate || mode == kModeInflate)
                                ? MZ_DEFAULT_WINDOW_BITS
                                : -MZ_DEFAULT_WINDOW_BITS;
    JSRuntime* rt = JS_GetRuntime(ctx);

    mz_stream strm;
    std::memset(&strm, 0, sizeof(strm));
    strm.zalloc = qjs_miniz_alloc;
    strm.zfree = qjs_miniz_free;
    strm.opaque = rt;

    if (is_compress) {
        if (mz_deflateInit2(&strm, level, MZ_DEFLATED, window_bits, 9, MZ_DEFAULT_STRATEGY) !=
            MZ_OK) {
            return throw_coded_error(ctx, "ERR_ZLIB_INITIALIZATION_FAILED",
                                     "failed to initialize deflate stream");
        }
        QjsByteBuffer output(rt);
        if (is_gzip) {
            static constexpr uint8_t kGzipHeader[10] = {0x1f, 0x8b, 8, 0, 0, 0, 0, 0, 0, 3};
            if (10u + 8u > max_output) {
                mz_deflateEnd(&strm);
                return throw_coded_error(
                    ctx, "ERR_BUFFER_OUT_OF_BOUNDS",
                    "Cannot create final Buffer. It would be larger than maxOutputLength", true);
            }
            if (!output.append(kGzipHeader, sizeof(kGzipHeader))) {
                mz_deflateEnd(&strm);
                return JS_ThrowOutOfMemory(ctx);
            }
        }
        size_t remaining_in = input_len;
        uint8_t chunk[kChunkBytes];
        int status = MZ_OK;
        do {
            const unsigned int chunk_in = static_cast<unsigned int>(
                std::min<size_t>(remaining_in, std::numeric_limits<unsigned int>::max()));
            strm.next_in = input ? (input + (input_len - remaining_in)) : nullptr;
            strm.avail_in = chunk_in;
            strm.next_out = chunk;
            strm.avail_out = static_cast<unsigned int>(sizeof(chunk));
            const unsigned int before_in = strm.avail_in;
            const int flush = (remaining_in == chunk_in) ? MZ_FINISH : MZ_NO_FLUSH;
            status = mz_deflate(&strm, flush);
            remaining_in -= static_cast<size_t>(before_in - strm.avail_in);
            if (status != MZ_OK && status != MZ_STREAM_END && status != MZ_BUF_ERROR) {
                mz_deflateEnd(&strm);
                return throw_coded_error(ctx, "Z_DATA_ERROR", "deflate failed");
            }
            const size_t produced = sizeof(chunk) - strm.avail_out;
            const size_t trailer_reserve = is_gzip ? 8u : 0u;
            if (produced > max_output || trailer_reserve > max_output - produced ||
                output.size() > max_output - produced - trailer_reserve) {
                mz_deflateEnd(&strm);
                return throw_coded_error(
                    ctx, "ERR_BUFFER_OUT_OF_BOUNDS",
                    "Cannot create final Buffer. It would be larger than maxOutputLength", true);
            }
            if (!output.append(chunk, produced)) {
                mz_deflateEnd(&strm);
                return JS_ThrowOutOfMemory(ctx);
            }
        } while (status != MZ_STREAM_END);
        mz_deflateEnd(&strm);

        if (is_gzip) {
            static const uint8_t kEmpty = 0;
            const uint32_t crc = static_cast<uint32_t>(
                mz_crc32(MZ_CRC32_INIT, input_len > 0 && input ? input : &kEmpty, input_len));
            const uint32_t isize = static_cast<uint32_t>(input_len & 0xffffffffu);
            const uint8_t trailer[8] = {
                static_cast<uint8_t>(crc & 0xffu),
                static_cast<uint8_t>((crc >> 8) & 0xffu),
                static_cast<uint8_t>((crc >> 16) & 0xffu),
                static_cast<uint8_t>((crc >> 24) & 0xffu),
                static_cast<uint8_t>(isize & 0xffu),
                static_cast<uint8_t>((isize >> 8) & 0xffu),
                static_cast<uint8_t>((isize >> 16) & 0xffu),
                static_cast<uint8_t>((isize >> 24) & 0xffu),
            };
            if (!output.append(trailer, sizeof(trailer))) {
                return JS_ThrowOutOfMemory(ctx);
            }
        }
        return make_arraybuffer(ctx, output.data(), output.size());
    }

    // ---- Decompression path with ZLIB-QUOTA-01 real-time C-loop cutoff ----
    QjsByteBuffer output(rt);
    uint8_t chunk[kChunkBytes];
    if (is_gzip) {
        if (input_len < 18) {
            return throw_coded_error(ctx, "Z_DATA_ERROR", "incorrect header check");
        }
        static const uint8_t kEmpty = 0;
        size_t offset = 0;
        // RFC 1952 §2.2: a gzip stream may contain one or more concatenated members.
        while (offset < input_len) {
            size_t hdr_len = 0;
            if (!parse_gzip_header(input + offset, input_len - offset, &hdr_len)) {
                return throw_coded_error(ctx, "Z_DATA_ERROR", "incorrect header check");
            }
            offset += hdr_len;
            const size_t payload_avail = input_len - offset;
            if (payload_avail < 8) {
                return throw_coded_error(ctx, "Z_DATA_ERROR", "unexpected end of file");
            }

            std::memset(&strm, 0, sizeof(strm));
            strm.zalloc = qjs_miniz_alloc;
            strm.zfree = qjs_miniz_free;
            strm.opaque = rt;
            if (mz_inflateInit2(&strm, -MZ_DEFAULT_WINDOW_BITS) != MZ_OK) {
                return throw_coded_error(ctx, "ERR_ZLIB_INITIALIZATION_FAILED",
                                         "failed to initialize inflate stream");
            }

            const size_t member_out_start = output.size();
            const uint8_t* member_payload = input + offset;
            size_t remaining_in = payload_avail;
            int status = MZ_OK;
            do {
                const unsigned int chunk_in = static_cast<unsigned int>(
                    std::min<size_t>(remaining_in, std::numeric_limits<unsigned int>::max()));
                strm.next_in = member_payload + (payload_avail - remaining_in);
                strm.avail_in = chunk_in;
                strm.next_out = chunk;
                strm.avail_out = static_cast<unsigned int>(sizeof(chunk));
                const unsigned int before_in = strm.avail_in;
                status = mz_inflate(&strm, MZ_NO_FLUSH);
                const size_t consumed_step = static_cast<size_t>(before_in - strm.avail_in);
                remaining_in -= consumed_step;
                if (status != MZ_OK && status != MZ_STREAM_END) {
                    mz_inflateEnd(&strm);
                    return throw_coded_error(ctx, "Z_DATA_ERROR",
                                             "inflate failed: invalid compressed data");
                }
                const size_t produced = sizeof(chunk) - strm.avail_out;
                if (produced > max_output || output.size() > max_output - produced) {
                    mz_inflateEnd(&strm);
                    return throw_coded_error(
                        ctx, "ERR_BUFFER_OUT_OF_BOUNDS",
                        "Cannot create final Buffer. It would be larger than maxOutputLength",
                        true);
                }
                if (!output.append(chunk, produced)) {
                    mz_inflateEnd(&strm);
                    return JS_ThrowOutOfMemory(ctx);
                }
                if (status == MZ_OK && consumed_step == 0 && produced == 0) {
                    mz_inflateEnd(&strm);
                    return throw_coded_error(ctx, "Z_DATA_ERROR", "unexpected end of file");
                }
            } while (status != MZ_STREAM_END);
            const size_t member_consumed = payload_avail - remaining_in;
            mz_inflateEnd(&strm);

            if (offset + member_consumed + 8 > input_len) {
                return throw_coded_error(ctx, "Z_DATA_ERROR", "unexpected end of file");
            }
            const uint8_t* trailer = input + offset + member_consumed;
            const uint32_t expected_crc = static_cast<uint32_t>(trailer[0]) |
                                          (static_cast<uint32_t>(trailer[1]) << 8) |
                                          (static_cast<uint32_t>(trailer[2]) << 16) |
                                          (static_cast<uint32_t>(trailer[3]) << 24);
            const uint32_t expected_isize = static_cast<uint32_t>(trailer[4]) |
                                            (static_cast<uint32_t>(trailer[5]) << 8) |
                                            (static_cast<uint32_t>(trailer[6]) << 16) |
                                            (static_cast<uint32_t>(trailer[7]) << 24);
            const size_t member_out_len = output.size() - member_out_start;
            const uint8_t* member_out_ptr =
                member_out_len > 0 ? output.data() + member_out_start : &kEmpty;
            const uint32_t actual_crc =
                static_cast<uint32_t>(mz_crc32(MZ_CRC32_INIT, member_out_ptr, member_out_len));
            const uint32_t actual_isize = static_cast<uint32_t>(member_out_len & 0xffffffffu);
            if (actual_crc != expected_crc || actual_isize != expected_isize) {
                return throw_coded_error(ctx, "Z_DATA_ERROR", "incorrect data check");
            }
            offset += member_consumed + 8;
        }
        return make_arraybuffer(ctx, output.data(), output.size());
    }

    if (mz_inflateInit2(&strm, window_bits) != MZ_OK) {
        return throw_coded_error(ctx, "ERR_ZLIB_INITIALIZATION_FAILED",
                                 "failed to initialize inflate stream");
    }
    size_t remaining_in = input_len;
    int status = MZ_OK;
    do {
        const unsigned int chunk_in = static_cast<unsigned int>(
            std::min<size_t>(remaining_in, std::numeric_limits<unsigned int>::max()));
        strm.next_in = input + (input_len - remaining_in);
        strm.avail_in = chunk_in;
        strm.next_out = chunk;
        strm.avail_out = static_cast<unsigned int>(sizeof(chunk));
        const unsigned int before_in = strm.avail_in;
        status = mz_inflate(&strm, MZ_NO_FLUSH);
        const size_t consumed_step = static_cast<size_t>(before_in - strm.avail_in);
        remaining_in -= consumed_step;
        if (status != MZ_OK && status != MZ_STREAM_END) {
            mz_inflateEnd(&strm);
            return throw_coded_error(ctx, "Z_DATA_ERROR",
                                     "inflate failed: invalid compressed data");
        }
        const size_t produced = sizeof(chunk) - strm.avail_out;
        if (produced > max_output || output.size() > max_output - produced) {
            mz_inflateEnd(&strm);
            return throw_coded_error(
                ctx, "ERR_BUFFER_OUT_OF_BOUNDS",
                "Cannot create final Buffer. It would be larger than maxOutputLength", true);
        }
        if (!output.append(chunk, produced)) {
            mz_inflateEnd(&strm);
            return JS_ThrowOutOfMemory(ctx);
        }
        if (status == MZ_OK && consumed_step == 0 && produced == 0) {
            mz_inflateEnd(&strm);
            return throw_coded_error(ctx, "Z_DATA_ERROR", "unexpected end of file");
        }
    } while (status != MZ_STREAM_END);
    mz_inflateEnd(&strm);
    return make_arraybuffer(ctx, output.data(), output.size());
}

JSValue js_zlib_crc32(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1) {
        return JS_ThrowTypeError(ctx, "crc32 requires data");
    }
    const uint8_t* data = nullptr;
    size_t len = 0;
    if (!get_bytes_view(ctx, argv[0], &data, &len)) {
        return JS_ThrowTypeError(ctx, "crc32 data must be a TypedArray or ArrayBuffer");
    }
    uint32_t init = 0;
    if (argc >= 2 && !JS_IsUndefined(argv[1])) {
        if (JS_ToUint32(ctx, &init, argv[1]) < 0) {
            return JS_EXCEPTION;
        }
    }
    static const uint8_t kEmpty = 0;
    const uint32_t crc =
        static_cast<uint32_t>(mz_crc32(init, len > 0 && data ? data : &kEmpty, len));
    return JS_NewUint32(ctx, crc);
}

} // namespace

bool install_node_zlib_natives(JSContext* ctx, JSValue native_obj) {
    if (JS_DefinePropertyValueStr(ctx, native_obj, "zlibProcess",
                                  JS_NewCFunction(ctx, js_zlib_process, "zlibProcess", 4), 0) < 0) {
        return false;
    }
    if (JS_DefinePropertyValueStr(ctx, native_obj, "zlibCrc32",
                                  JS_NewCFunction(ctx, js_zlib_crc32, "zlibCrc32", 2), 0) < 0) {
        return false;
    }
    return true;
}

} // namespace worker
} // namespace workerlet
