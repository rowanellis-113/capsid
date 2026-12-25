#include "worker/fetch_helpers.h"
#include "worker/fetch_helpers_internal.h"

#include <algorithm>
#include <cstring>
#include <mutex>

namespace workerlet {

namespace {

static const size_t kNpos = static_cast<size_t>(-1);
static const size_t kIndexPromoteThreshold = 16;

static const char kHeaderInvocationMessage[] =
    "Illegal invocation: Headers method called with an incompatible receiver.";

// 128-byte ASCII classification table matching RFC/workerd header name rules:
// 0 = invalid, 1 = valid lowercase/token char, 2 = valid ASCII A-Z.
static const uint8_t kHeaderNameTable[128] = {
    // 0..31: control chars (invalid)
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    // 32=' ' 33='!' 34='"' 35='#' 36='$' 37='%' 38='&' 39='\''
    0,
    1,
    0,
    1,
    1,
    1,
    1,
    1,
    // 40='(' 41=')' 42='*' 43='+' 44=',' 45='-' 46='.' 47='/'
    0,
    0,
    1,
    1,
    0,
    1,
    1,
    0,
    // 48..57: '0'..'9'
    1,
    1,
    1,
    1,
    1,
    1,
    1,
    1,
    1,
    1,
    // 58=':' 59=';' 60='<' 61='=' 62='>' 63='?' 64='@'
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    // 65..90: 'A'..'Z'
    2,
    2,
    2,
    2,
    2,
    2,
    2,
    2,
    2,
    2,
    2,
    2,
    2,
    2,
    2,
    2,
    2,
    2,
    2,
    2,
    2,
    2,
    2,
    2,
    2,
    2,
    // 91='[' 92='\\' 93=']' 94='^' 95='_' 96='`'
    0,
    0,
    0,
    1,
    1,
    1,
    // 97..122: 'a'..'z'
    1,
    1,
    1,
    1,
    1,
    1,
    1,
    1,
    1,
    1,
    1,
    1,
    1,
    1,
    1,
    1,
    1,
    1,
    1,
    1,
    1,
    1,
    1,
    1,
    1,
    1,
    // 123='{' 124='|' 125='}' 126='~' 127=DEL
    0,
    1,
    0,
    1,
    0,
};

inline bool is_trimmable_ws(uint8_t c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

enum class AsciiScanStatus {
    kOkUnchanged,
    kOkModified,
    kInvalid,
    kNonAscii,
};

// Scans a UTF-8 byte sequence from JS_ToCStringLen as an HTTP header name.
// Fetch/RFC 9110 header names are non-empty ASCII HTTP tokens (1*tchar).
// If kOkModified, writes the lowercased ASCII bytes into `out`.
AsciiScanStatus scan_ascii_header_name(const char* ptr, size_t len, std::string* out) {
    if (len == 0) {
        return AsciiScanStatus::kInvalid;
    }
    bool has_upper = false;
    for (size_t i = 0; i < len; ++i) {
        const uint8_t c = static_cast<uint8_t>(ptr[i]);
        if (c >= 128u) {
            return AsciiScanStatus::kInvalid;
        }
        const uint8_t cls = kHeaderNameTable[c];
        if (cls == 0u) {
            return AsciiScanStatus::kInvalid;
        }
        if (cls == 2u) {
            has_upper = true;
        }
    }
    if (!has_upper) {
        return AsciiScanStatus::kOkUnchanged;
    }
    if (out != nullptr) {
        out->resize(len);
        for (size_t i = 0; i < len; ++i) {
            const uint8_t c = static_cast<uint8_t>(ptr[i]);
            (*out)[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32u) : ptr[i];
        }
    }
    return AsciiScanStatus::kOkModified;
}

// Scans a UTF-8 byte sequence from JS_ToCStringLen as a Fetch ByteString header value.
// Writes the trimmed slice offsets into `start_out` and `end_out`.
AsciiScanStatus scan_ascii_header_value(const char* ptr, size_t len, size_t* start_out,
                                        size_t* end_out) {
    size_t start = 0;
    while (start < len && is_trimmable_ws(static_cast<uint8_t>(ptr[start]))) {
        ++start;
    }
    size_t end = len;
    while (end > start && is_trimmable_ws(static_cast<uint8_t>(ptr[end - 1]))) {
        --end;
    }
    for (size_t i = start; i < end; ++i) {
        const uint8_t c = static_cast<uint8_t>(ptr[i]);
        if (c >= 128u) {
            // Web IDL ByteString permits Latin-1 U+0080..U+00FF (2-byte UTF-8 0xC2/0xC3 + 0x80..0xBF).
            // Any other non-ASCII sequence encodes a UTF-16 code unit > 0xFF and must throw TypeError.
            if ((c == 0xC2u || c == 0xC3u) && i + 1 < end &&
                (static_cast<uint8_t>(ptr[i + 1]) & 0xC0u) == 0x80u) {
                ++i;
                continue;
            }
            return AsciiScanStatus::kInvalid;
        }
        if (c == 0u || c == 10u || c == 13u) {
            return AsciiScanStatus::kInvalid;
        }
    }
    *start_out = start;
    *end_out = end;
    return (start == 0 && end == len) ? AsciiScanStatus::kOkUnchanged
                                      : AsciiScanStatus::kOkModified;
}

using fetch_detail::FetchContextState;
using fetch_detail::RuntimeClassIds;

struct RuntimeEntry {
    RuntimeClassIds ids;
    uint32_t context_count = 0;
};

std::mutex g_runtime_ids_mutex;
std::unordered_map<JSRuntime*, RuntimeEntry> g_runtime_ids;

struct HeaderBagPool {
    static constexpr size_t kMaxPooled = 64;
    HeaderBagData* items[kMaxPooled];
    size_t count = 0;

    ~HeaderBagPool() {
        for (size_t i = 0; i < count; ++i) {
            delete items[i];
        }
        count = 0;
    }
};

thread_local HeaderBagPool g_header_bag_pool;

struct HeadersIteratorData {
    static constexpr size_t kInlineItems = 16;
    static constexpr uint64_t kUncachedVersion = static_cast<uint64_t>(-1);
    HeaderBagData* bag = nullptr;
    uint8_t kind = 0; // 0 = entry, 1 = key, 2 = value
    uint32_t index = 0;
    uint32_t count = 0;
    uint64_t cached_version = kUncachedVersion;
    // >= 0: index into bag->entries[]; < 0: cookie index (~item) into bag->cookies[].
    int32_t inline_items[kInlineItems];
    std::vector<int32_t> overflow_items;

    const int32_t* items_data() const {
        return count <= kInlineItems ? inline_items : overflow_items.data();
    }

    ~HeadersIteratorData() {
        if (bag != nullptr) {
            bag->release();
            bag = nullptr;
        }
    }

    static HeadersIteratorData* create();
    static void recycle(HeadersIteratorData* it);
};

struct HeadersIteratorPool {
    static constexpr size_t kMaxPooled = 32;
    HeadersIteratorData* items[kMaxPooled];
    size_t count = 0;

    ~HeadersIteratorPool() {
        for (size_t i = 0; i < count; ++i) {
            delete items[i];
        }
        count = 0;
    }
};

thread_local HeadersIteratorPool g_headers_iter_pool;

HeadersIteratorData* HeadersIteratorData::create() {
    if (g_headers_iter_pool.count > 0) {
        return g_headers_iter_pool.items[--g_headers_iter_pool.count];
    }
    return new HeadersIteratorData();
}

void HeadersIteratorData::recycle(HeadersIteratorData* it) {
    if (it == nullptr) {
        return;
    }
    if (it->bag != nullptr) {
        it->bag->release();
        it->bag = nullptr;
    }
    if (g_headers_iter_pool.count < HeadersIteratorPool::kMaxPooled) {
        it->kind = 0;
        it->index = 0;
        it->count = 0;
        it->cached_version = kUncachedVersion;
        it->overflow_items.clear();
        if (it->overflow_items.capacity() > 32) {
            std::vector<int32_t>().swap(it->overflow_items);
        }
        g_headers_iter_pool.items[g_headers_iter_pool.count++] = it;
        return;
    }
    delete it;
}

struct ThreadRuntimeCache {
    JSRuntime* rt = nullptr;
    RuntimeClassIds ids;
};
thread_local ThreadRuntimeCache g_tls_runtime_cache;

void header_bag_finalizer(JSRuntime*, JSValue val) {
    const JSClassID id = JS_GetClassID(val);
    HeaderBagData* bag = static_cast<HeaderBagData*>(JS_GetOpaque(val, id));
    if (bag != nullptr) {
        bag->release();
    }
}

void headers_finalizer(JSRuntime*, JSValue val) {
    const JSClassID id = JS_GetClassID(val);
    HeaderBagData* bag = static_cast<HeaderBagData*>(JS_GetOpaque(val, id));
    if (bag != nullptr) {
        bag->release();
    }
}

void headers_iter_finalizer(JSRuntime*, JSValue val) {
    const JSClassID id = JS_GetClassID(val);
    HeadersIteratorData* it = static_cast<HeadersIteratorData*>(JS_GetOpaque(val, id));
    if (it != nullptr) {
        HeadersIteratorData::recycle(it);
    }
}

void mark_fetch_state(JSRuntime* rt, FetchContextState* st, JS_MarkFunc* mark_func) {
    JS_MarkValue(rt, st->str_empty, mark_func);
    JS_MarkValue(rt, st->str_set_cookie, mark_func);
    JS_MarkValue(rt, st->str_default, mark_func);
    JS_MarkValue(rt, st->str_error, mark_func);
    JS_MarkValue(rt, st->str_switching_protocols, mark_func);
    JS_MarkValue(rt, st->str_same_origin, mark_func);
    JS_MarkValue(rt, st->str_follow, mark_func);
    JS_MarkValue(rt, st->str_cors, mark_func);
    JS_MarkValue(rt, st->str_about_client, mark_func);
    JS_MarkValue(rt, st->str_half, mark_func);
    JS_MarkValue(rt, st->str_readable, mark_func);
    JS_MarkValue(rt, st->str_closed, mark_func);
    JS_MarkValue(rt, st->str_errored, mark_func);
    JS_MarkValue(rt, st->str_GET, mark_func);
    JS_MarkValue(rt, st->str_POST, mark_func);
    JS_MarkValue(rt, st->str_HEAD, mark_func);
    JS_MarkValue(rt, st->str_PUT, mark_func);
    JS_MarkValue(rt, st->str_DELETE, mark_func);
    JS_MarkValue(rt, st->str_OPTIONS, mark_func);
    JS_MarkValue(rt, st->str_PATCH, mark_func);
    JS_MarkValue(rt, st->headers_ctor, mark_func);
    JS_MarkValue(rt, st->headers_proto, mark_func);
    JS_MarkValue(rt, st->headers_entries_fn, mark_func);
    JS_MarkValue(rt, st->headers_iter_next_fn, mark_func);
    JS_MarkValue(rt, st->headers_iter_proto[0], mark_func);
    JS_MarkValue(rt, st->headers_iter_proto[1], mark_func);
    JS_MarkValue(rt, st->headers_iter_proto[2], mark_func);
    JS_MarkValue(rt, st->helper_init_slow, mark_func);
    JS_MarkValue(rt, st->helper_to_string, mark_func);
    JS_MarkValue(rt, st->helper_lower_non_ascii, mark_func);
    JS_MarkValue(rt, st->helper_norm_val_non_ascii, mark_func);
    JS_MarkValue(rt, st->helper_display_key, mark_func);
    JS_MarkValue(rt, st->helper_object_proto, mark_func);
    JS_MarkValue(rt, st->helper_symbol_iterator, mark_func);
    JS_MarkValue(rt, st->request_ctor, mark_func);
    JS_MarkValue(rt, st->request_proto, mark_func);
    JS_MarkValue(rt, st->response_ctor, mark_func);
    JS_MarkValue(rt, st->response_proto, mark_func);
    JS_MarkValue(rt, st->response_headers_getter, mark_func);
    JS_MarkValue(rt, st->response_ws_getter, mark_func);
    JS_MarkValue(rt, st->response_status_getter, mark_func);
    JS_MarkValue(rt, st->response_status_text_getter, mark_func);
    JS_MarkValue(rt, st->response_body_getter, mark_func);
    JS_MarkValue(rt, st->helper_request_ctor_slow, mark_func);
    JS_MarkValue(rt, st->helper_init_complex_body, mark_func);
    JS_MarkValue(rt, st->helper_is_ws_endpoint, mark_func);
    JS_MarkValue(rt, st->helper_set_response_ws, mark_func);
    JS_MarkValue(rt, st->helper_is_empty_fixed_body, mark_func);
    JS_MarkValue(rt, st->helper_create_signal_from_state, mark_func);
    JS_MarkValue(rt, st->helper_create_fallback_fast_stream, mark_func);
    JS_MarkValue(rt, st->helper_create_fallback_consumed_stream, mark_func);
    JS_MarkValue(rt, st->helper_convert_headers_init, mark_func);
    JS_MarkValue(rt, st->helper_fill_headers_converted, mark_func);
    JS_MarkValue(rt, st->rs_ctor, mark_func);
    JS_MarkValue(rt, st->rs_orig_ctor, mark_func);
    JS_MarkValue(rt, st->rs_proto, mark_func);
    JS_MarkValue(rt, st->rs_get_reader, mark_func);
    JS_MarkValue(rt, st->rs_default_reader_proto, mark_func);
    JS_MarkValue(rt, st->rs_default_reader_read, mark_func);
    JS_MarkValue(rt, st->rs_default_ctrl_proto, mark_func);
    JS_MarkValue(rt, st->rs_default_ctrl_close, mark_func);
    JS_MarkValue(rt, st->rs_orig_ctrl_enqueue, mark_func);
    JS_MarkValue(rt, st->rs_orig_ctrl_close, mark_func);
    JS_MarkValue(rt, st->rs_orig_ctrl_error, mark_func);
    JS_MarkValue(rt, st->rs_orig_ctrl_desired_size_get, mark_func);
    JS_MarkValue(rt, st->rs_simple_queue_ctor, mark_func);
    JS_MarkValue(rt, st->rs_simple_queue_push, mark_func);
    JS_MarkValue(rt, st->rs_size_algo, mark_func);
    JS_MarkValue(rt, st->rs_fast_pull, mark_func);
    JS_MarkValue(rt, st->rs_fast_cancel, mark_func);
    JS_MarkValue(rt, st->rs_noop_pull, mark_func);
    JS_MarkValue(rt, st->rs_noop_cancel, mark_func);
    JS_MarkValue(rt, st->rs_finish_start_promise, mark_func);
    JS_MarkValue(rt, st->rs_fast_ctrl_getter, mark_func);
    JS_MarkValue(rt, st->rs_fast_ctrl_setter, mark_func);
    JS_MarkValue(rt, st->helper_reflect_construct, mark_func);
    JS_MarkValue(rt, st->rs_empty_queue, mark_func);
    JS_MarkValue(rt, st->rs_consumed_reader, mark_func);
    JS_MarkValue(rt, st->url_ctor, mark_func);
    JS_MarkValue(rt, st->url_proto, mark_func);
    JS_MarkValue(rt, st->url_fallback_fn, mark_func);
    JS_MarkValue(rt, st->urlsp_ctor, mark_func);
    JS_MarkValue(rt, st->urlsp_proto, mark_func);
    JS_MarkValue(rt, st->urlsp_iter_proto, mark_func);
    JS_MarkValue(rt, st->urlsp_iter_next_fn, mark_func);
    JS_MarkValue(rt, st->urlsp_entries_fn, mark_func);
    JS_MarkValue(rt, st->urlsp_init_slow, mark_func);
}

void fetch_state_gc_mark(JSRuntime* rt, JSValue val, JS_MarkFunc* mark_func) {
    const JSClassID id = JS_GetClassID(val);
    FetchContextState* st = static_cast<FetchContextState*>(JS_GetOpaque(val, id));
    if (st != nullptr) {
        mark_fetch_state(rt, st, mark_func);
    }
}

void fetch_state_finalizer(JSRuntime* rt, JSValue val) {
    const JSClassID id = JS_GetClassID(val);
    FetchContextState* st = static_cast<FetchContextState*>(JS_GetOpaque(val, id));
    if (st == nullptr) {
        return;
    }
    auto free_atom = [rt](JSAtom& a) {
        if (a != JS_ATOM_NULL) {
            JS_FreeAtomRT(rt, a);
            a = JS_ATOM_NULL;
        }
    };
    free_atom(st->atom_headers);
    free_atom(st->atom_status);
    free_atom(st->atom_statusText);
    free_atom(st->atom_webSocket);
    free_atom(st->atom_body);
    free_atom(st->atom_bodyUsed);
    free_atom(st->atom_url);
    free_atom(st->atom_method);
    free_atom(st->atom_credentials);
    free_atom(st->atom_redirect);
    free_atom(st->atom_mode);
    free_atom(st->atom_referrer);
    free_atom(st->atom_cache);
    free_atom(st->atom_keepalive);
    free_atom(st->atom_referrerPolicy);
    free_atom(st->atom_integrity);
    free_atom(st->atom_duplex);
    free_atom(st->atom_signal);
    free_atom(st->atom_ok);
    free_atom(st->atom_type);
    free_atom(st->atom_redirected);
    free_atom(st->atom_length);
    free_atom(st->atom_prototype);
    free_atom(st->atom_Symbol_iterator);
    free_atom(st->atom_committed);
    free_atom(st->atom__state);
    free_atom(st->atom__reader);
    free_atom(st->atom__storedError);
    free_atom(st->atom__disturbed);
    free_atom(st->atom__readableStreamController);
    free_atom(st->atom__controlledReadableStream);
    free_atom(st->atom__queue);
    free_atom(st->atom__queueTotalSize);
    free_atom(st->atom__started);
    free_atom(st->atom__closeRequested);
    free_atom(st->atom__pullAgain);
    free_atom(st->atom__pulling);
    free_atom(st->atom__strategySizeAlgorithm);
    free_atom(st->atom__strategyHWM);
    free_atom(st->atom__workerletFastKind);
    free_atom(st->atom__workerletFastData);
    free_atom(st->atom__workerletFastPulled);
    free_atom(st->atom__pullAlgorithm);
    free_atom(st->atom__cancelAlgorithm);
    free_atom(st->atom_getReader);
    free_atom(st->atom_locked);
    free_atom(st->atom_read);
    free_atom(st->atom_close);
    free_atom(st->atom_byteLength);
    free_atom(st->atom_start);
    free_atom(st->atom_pull);
    free_atom(st->atom_cancel);
    free_atom(st->atom_autoAllocateChunkSize);
    free_atom(st->atom_enqueue);
    free_atom(st->atom_error);
    free_atom(st->atom_desiredSize);
    free_atom(st->atom_done);
    free_atom(st->atom_value);
    free_atom(st->atom_size);
    free_atom(st->atom_highWaterMark);
    free_atom(st->atom_from);
    free_atom(st->atom_next);

    JS_FreeValueRT(rt, st->str_empty);
    JS_FreeValueRT(rt, st->str_set_cookie);
    JS_FreeValueRT(rt, st->str_default);
    JS_FreeValueRT(rt, st->str_error);
    JS_FreeValueRT(rt, st->str_switching_protocols);
    JS_FreeValueRT(rt, st->str_same_origin);
    JS_FreeValueRT(rt, st->str_follow);
    JS_FreeValueRT(rt, st->str_cors);
    JS_FreeValueRT(rt, st->str_about_client);
    JS_FreeValueRT(rt, st->str_half);
    JS_FreeValueRT(rt, st->str_readable);
    JS_FreeValueRT(rt, st->str_closed);
    JS_FreeValueRT(rt, st->str_errored);
    JS_FreeValueRT(rt, st->str_GET);
    JS_FreeValueRT(rt, st->str_POST);
    JS_FreeValueRT(rt, st->str_HEAD);
    JS_FreeValueRT(rt, st->str_PUT);
    JS_FreeValueRT(rt, st->str_DELETE);
    JS_FreeValueRT(rt, st->str_OPTIONS);
    JS_FreeValueRT(rt, st->str_PATCH);
    JS_FreeValueRT(rt, st->headers_ctor);
    JS_FreeValueRT(rt, st->headers_proto);
    JS_FreeValueRT(rt, st->headers_entries_fn);
    JS_FreeValueRT(rt, st->headers_iter_next_fn);
    JS_FreeValueRT(rt, st->headers_iter_proto[0]);
    JS_FreeValueRT(rt, st->headers_iter_proto[1]);
    JS_FreeValueRT(rt, st->headers_iter_proto[2]);
    JS_FreeValueRT(rt, st->helper_init_slow);
    JS_FreeValueRT(rt, st->helper_to_string);
    JS_FreeValueRT(rt, st->helper_lower_non_ascii);
    JS_FreeValueRT(rt, st->helper_norm_val_non_ascii);
    JS_FreeValueRT(rt, st->helper_display_key);
    JS_FreeValueRT(rt, st->helper_object_proto);
    JS_FreeValueRT(rt, st->helper_symbol_iterator);
    JS_FreeValueRT(rt, st->request_ctor);
    JS_FreeValueRT(rt, st->request_proto);
    JS_FreeValueRT(rt, st->response_ctor);
    JS_FreeValueRT(rt, st->response_proto);
    JS_FreeValueRT(rt, st->response_headers_getter);
    JS_FreeValueRT(rt, st->response_ws_getter);
    JS_FreeValueRT(rt, st->response_status_getter);
    JS_FreeValueRT(rt, st->response_status_text_getter);
    JS_FreeValueRT(rt, st->response_body_getter);
    JS_FreeValueRT(rt, st->helper_request_ctor_slow);
    JS_FreeValueRT(rt, st->helper_init_complex_body);
    JS_FreeValueRT(rt, st->helper_is_ws_endpoint);
    JS_FreeValueRT(rt, st->helper_set_response_ws);
    JS_FreeValueRT(rt, st->helper_is_empty_fixed_body);
    JS_FreeValueRT(rt, st->helper_create_signal_from_state);
    JS_FreeValueRT(rt, st->helper_create_fallback_fast_stream);
    JS_FreeValueRT(rt, st->helper_create_fallback_consumed_stream);
    JS_FreeValueRT(rt, st->helper_convert_headers_init);
    JS_FreeValueRT(rt, st->helper_fill_headers_converted);
    JS_FreeValueRT(rt, st->rs_ctor);
    JS_FreeValueRT(rt, st->rs_orig_ctor);
    JS_FreeValueRT(rt, st->rs_proto);
    JS_FreeValueRT(rt, st->rs_get_reader);
    JS_FreeValueRT(rt, st->rs_default_reader_proto);
    JS_FreeValueRT(rt, st->rs_default_reader_read);
    JS_FreeValueRT(rt, st->rs_default_ctrl_proto);
    JS_FreeValueRT(rt, st->rs_default_ctrl_close);
    JS_FreeValueRT(rt, st->rs_orig_ctrl_enqueue);
    JS_FreeValueRT(rt, st->rs_orig_ctrl_close);
    JS_FreeValueRT(rt, st->rs_orig_ctrl_error);
    JS_FreeValueRT(rt, st->rs_orig_ctrl_desired_size_get);
    JS_FreeValueRT(rt, st->rs_simple_queue_ctor);
    JS_FreeValueRT(rt, st->rs_simple_queue_push);
    JS_FreeValueRT(rt, st->rs_size_algo);
    JS_FreeValueRT(rt, st->rs_fast_pull);
    JS_FreeValueRT(rt, st->rs_fast_cancel);
    JS_FreeValueRT(rt, st->rs_noop_pull);
    JS_FreeValueRT(rt, st->rs_noop_cancel);
    JS_FreeValueRT(rt, st->rs_finish_start_promise);
    JS_FreeValueRT(rt, st->rs_fast_ctrl_getter);
    JS_FreeValueRT(rt, st->rs_fast_ctrl_setter);
    JS_FreeValueRT(rt, st->helper_reflect_construct);
    JS_FreeValueRT(rt, st->rs_empty_queue);
    JS_FreeValueRT(rt, st->rs_consumed_reader);
    JS_FreeValueRT(rt, st->url_ctor);
    JS_FreeValueRT(rt, st->url_proto);
    JS_FreeValueRT(rt, st->url_fallback_fn);
    JS_FreeValueRT(rt, st->urlsp_ctor);
    JS_FreeValueRT(rt, st->urlsp_proto);
    JS_FreeValueRT(rt, st->urlsp_iter_proto);
    JS_FreeValueRT(rt, st->urlsp_iter_next_fn);
    JS_FreeValueRT(rt, st->urlsp_entries_fn);
    JS_FreeValueRT(rt, st->urlsp_init_slow);

    delete st;
    JS_SetOpaque(val, nullptr);

    bool erase_tls = false;
    {
        std::lock_guard<std::mutex> lock(g_runtime_ids_mutex);
        std::unordered_map<JSRuntime*, RuntimeEntry>::iterator it = g_runtime_ids.find(rt);
        if (it != g_runtime_ids.end()) {
            if (it->second.context_count > 1) {
                --it->second.context_count;
            } else {
                g_runtime_ids.erase(it);
                erase_tls = true;
            }
        }
    }
    if (erase_tls && g_tls_runtime_cache.rt == rt) {
        g_tls_runtime_cache.rt = nullptr;
        g_tls_runtime_cache.ids = RuntimeClassIds();
    }
}

const JSClassDef kHeaderBagClassDef = {
    "RuntimeHeaderBag", header_bag_finalizer, nullptr, nullptr, nullptr,
};

const JSClassDef kHeadersClassDef = {
    "Headers", headers_finalizer, nullptr, nullptr, nullptr,
};

const JSClassDef kHeadersIterClassDef = {
    "HeadersIterator", headers_iter_finalizer, nullptr, nullptr, nullptr,
};

const JSClassDef kHeadersHelpersClassDef = {
    "RuntimeFetchContext", fetch_state_finalizer, fetch_state_gc_mark, nullptr, nullptr,
};

void init_fetch_state_atoms_and_strings(JSContext* ctx, FetchContextState* st) {
    st->rt = JS_GetRuntime(ctx);
    st->atom_headers = JS_NewAtomLen(ctx, "headers", 7);
    st->atom_status = JS_NewAtomLen(ctx, "status", 6);
    st->atom_statusText = JS_NewAtomLen(ctx, "statusText", 10);
    st->atom_webSocket = JS_NewAtomLen(ctx, "webSocket", 9);
    st->atom_body = JS_NewAtomLen(ctx, "body", 4);
    st->atom_bodyUsed = JS_NewAtomLen(ctx, "bodyUsed", 8);
    st->atom_url = JS_NewAtomLen(ctx, "url", 3);
    st->atom_method = JS_NewAtomLen(ctx, "method", 6);
    st->atom_credentials = JS_NewAtomLen(ctx, "credentials", 11);
    st->atom_redirect = JS_NewAtomLen(ctx, "redirect", 8);
    st->atom_mode = JS_NewAtomLen(ctx, "mode", 4);
    st->atom_referrer = JS_NewAtomLen(ctx, "referrer", 8);
    st->atom_cache = JS_NewAtomLen(ctx, "cache", 5);
    st->atom_keepalive = JS_NewAtomLen(ctx, "keepalive", 9);
    st->atom_referrerPolicy = JS_NewAtomLen(ctx, "referrerPolicy", 14);
    st->atom_integrity = JS_NewAtomLen(ctx, "integrity", 9);
    st->atom_duplex = JS_NewAtomLen(ctx, "duplex", 6);
    st->atom_signal = JS_NewAtomLen(ctx, "signal", 6);
    st->atom_ok = JS_NewAtomLen(ctx, "ok", 2);
    st->atom_type = JS_NewAtomLen(ctx, "type", 4);
    st->atom_redirected = JS_NewAtomLen(ctx, "redirected", 10);
    st->atom_length = JS_NewAtomLen(ctx, "length", 6);
    st->atom_prototype = JS_NewAtomLen(ctx, "prototype", 9);
    st->atom_committed = JS_NewAtomLen(ctx, "committed", 9);
    st->atom__state = JS_NewAtomLen(ctx, "_state", 6);
    st->atom__reader = JS_NewAtomLen(ctx, "_reader", 7);
    st->atom__storedError = JS_NewAtomLen(ctx, "_storedError", 12);
    st->atom__disturbed = JS_NewAtomLen(ctx, "_disturbed", 10);
    st->atom__readableStreamController = JS_NewAtomLen(ctx, "_readableStreamController", 25);
    st->atom__controlledReadableStream = JS_NewAtomLen(ctx, "_controlledReadableStream", 25);
    st->atom__queue = JS_NewAtomLen(ctx, "_queue", 6);
    st->atom__queueTotalSize = JS_NewAtomLen(ctx, "_queueTotalSize", 15);
    st->atom__started = JS_NewAtomLen(ctx, "_started", 8);
    st->atom__closeRequested = JS_NewAtomLen(ctx, "_closeRequested", 15);
    st->atom__pullAgain = JS_NewAtomLen(ctx, "_pullAgain", 10);
    st->atom__pulling = JS_NewAtomLen(ctx, "_pulling", 8);
    st->atom__strategySizeAlgorithm = JS_NewAtomLen(ctx, "_strategySizeAlgorithm", 22);
    st->atom__strategyHWM = JS_NewAtomLen(ctx, "_strategyHWM", 12);
    st->atom__workerletFastKind = JS_NewAtomLen(ctx, "_workerletFastKind", 18);
    st->atom__workerletFastData = JS_NewAtomLen(ctx, "_workerletFastData", 18);
    st->atom__workerletFastPulled = JS_NewAtomLen(ctx, "_workerletFastPulled", 20);
    st->atom__pullAlgorithm = JS_NewAtomLen(ctx, "_pullAlgorithm", 14);
    st->atom__cancelAlgorithm = JS_NewAtomLen(ctx, "_cancelAlgorithm", 16);
    st->atom_getReader = JS_NewAtomLen(ctx, "getReader", 9);
    st->atom_locked = JS_NewAtomLen(ctx, "locked", 6);
    st->atom_read = JS_NewAtomLen(ctx, "read", 4);
    st->atom_close = JS_NewAtomLen(ctx, "close", 5);
    st->atom_byteLength = JS_NewAtomLen(ctx, "byteLength", 10);
    st->atom_start = JS_NewAtomLen(ctx, "start", 5);
    st->atom_pull = JS_NewAtomLen(ctx, "pull", 4);
    st->atom_cancel = JS_NewAtomLen(ctx, "cancel", 6);
    st->atom_autoAllocateChunkSize = JS_NewAtomLen(ctx, "autoAllocateChunkSize", 21);
    st->atom_enqueue = JS_NewAtomLen(ctx, "enqueue", 7);
    st->atom_error = JS_NewAtomLen(ctx, "error", 5);
    st->atom_desiredSize = JS_NewAtomLen(ctx, "desiredSize", 11);
    st->atom_done = JS_NewAtomLen(ctx, "done", 4);
    st->atom_value = JS_NewAtomLen(ctx, "value", 5);
    st->atom_size = JS_NewAtomLen(ctx, "size", 4);
    st->atom_highWaterMark = JS_NewAtomLen(ctx, "highWaterMark", 13);
    st->atom_from = JS_NewAtomLen(ctx, "from", 4);
    st->atom_next = JS_NewAtomLen(ctx, "next", 4);

    st->str_empty = JS_NewStringLen(ctx, "", 0);
    st->str_set_cookie = JS_NewStringLen(ctx, "set-cookie", 10);
    st->str_default = JS_NewStringLen(ctx, "default", 7);
    st->str_error = JS_NewStringLen(ctx, "error", 5);
    st->str_switching_protocols = JS_NewStringLen(ctx, "Switching Protocols", 19);
    st->str_same_origin = JS_NewStringLen(ctx, "same-origin", 11);
    st->str_follow = JS_NewStringLen(ctx, "follow", 6);
    st->str_cors = JS_NewStringLen(ctx, "cors", 4);
    st->str_about_client = JS_NewStringLen(ctx, "about:client", 12);
    st->str_half = JS_NewStringLen(ctx, "half", 4);
    st->str_readable = JS_NewStringLen(ctx, "readable", 8);
    st->str_closed = JS_NewStringLen(ctx, "closed", 6);
    st->str_errored = JS_NewStringLen(ctx, "errored", 7);
    st->str_GET = JS_NewStringLen(ctx, "GET", 3);
    st->str_POST = JS_NewStringLen(ctx, "POST", 4);
    st->str_HEAD = JS_NewStringLen(ctx, "HEAD", 4);
    st->str_PUT = JS_NewStringLen(ctx, "PUT", 3);
    st->str_DELETE = JS_NewStringLen(ctx, "DELETE", 6);
    st->str_OPTIONS = JS_NewStringLen(ctx, "OPTIONS", 7);
    st->str_PATCH = JS_NewStringLen(ctx, "PATCH", 5);
}

inline void replace_js_value(JSContext* ctx, JSValue* slot, JSValueConst next) {
    JS_FreeValue(ctx, *slot);
    *slot = JS_DupValue(ctx, next);
}

// Coerces a non-string JS argument via JS `headerMutationString`.
// Caller owns returned JSValue (must free).
bool coerce_header_string(JSContext* ctx, JSValueConst arg, JSValue* owned_str_out) {
    if (JS_IsString(arg)) {
        *owned_str_out = JS_DupValue(ctx, arg);
        return true;
    }
    FetchContextState* st = fetch_detail::get_fetch_state(ctx);
    if (st == nullptr || !JS_IsFunction(ctx, st->helper_to_string)) {
        JS_ThrowInternalError(ctx, "header string coercion helper missing");
        return false;
    }
    JSValue arg_copy = arg;
    JSValue res = JS_Call(ctx, st->helper_to_string, JS_UNDEFINED, 1, &arg_copy);
    if (JS_IsException(res)) {
        return false;
    }
    *owned_str_out = res;
    return true;
}

// Normalizes a JS string as a header name into `key_out` (with `non_ascii_out`).
// Throws TypeError on invalid name.
bool normalize_header_name_to_std(JSContext* ctx, JSValueConst str_val, std::string* key_out,
                                  bool* non_ascii_out) {
    size_t len = 0;
    const char* ptr = JS_ToCStringLen(ctx, &len, str_val);
    if (ptr == nullptr) {
        return false;
    }
    const AsciiScanStatus st_scan = scan_ascii_header_name(ptr, len, key_out);
    if (st_scan == AsciiScanStatus::kOkUnchanged) {
        key_out->assign(ptr, len);
        *non_ascii_out = false;
        JS_FreeCString(ctx, ptr);
        return true;
    }
    JS_FreeCString(ctx, ptr);
    if (st_scan == AsciiScanStatus::kOkModified) {
        *non_ascii_out = false;
        return true;
    }
    if (st_scan == AsciiScanStatus::kInvalid) {
        JS_ThrowTypeError(ctx, "Invalid header name.");
        return false;
    }
    // Non-ASCII fallback: validate ASCII bytes & run exact JS SWAR lowercasing.
    FetchContextState* st = fetch_detail::get_fetch_state(ctx);
    if (st == nullptr || !JS_IsFunction(ctx, st->helper_lower_non_ascii)) {
        JS_ThrowInternalError(ctx, "header non-ASCII name helper missing");
        return false;
    }
    JSValue arg_copy = str_val;
    JSValue raw = JS_Call(ctx, st->helper_lower_non_ascii, JS_UNDEFINED, 1, &arg_copy);
    if (JS_IsException(raw)) {
        return false;
    }
    size_t raw_len = 0;
    const char* raw_ptr = JS_ToCStringLen(ctx, &raw_len, raw);
    JS_FreeValue(ctx, raw);
    if (raw_ptr == nullptr) {
        return false;
    }
    key_out->assign(raw_ptr, raw_len);
    JS_FreeCString(ctx, raw_ptr);
    *non_ascii_out = true;
    return true;
}

// Normalizes a JS string as a header value into `val_out`.
// Throws TypeError on invalid value.
bool normalize_header_value_to_std(JSContext* ctx, JSValueConst str_val, std::string* val_out) {
    size_t len = 0;
    const char* ptr = JS_ToCStringLen(ctx, &len, str_val);
    if (ptr == nullptr) {
        return false;
    }
    size_t start = 0;
    size_t end = 0;
    const AsciiScanStatus st_scan = scan_ascii_header_value(ptr, len, &start, &end);
    if (st_scan == AsciiScanStatus::kOkUnchanged || st_scan == AsciiScanStatus::kOkModified) {
        val_out->assign(ptr + start, end - start);
        JS_FreeCString(ctx, ptr);
        return true;
    }
    JS_FreeCString(ctx, ptr);
    if (st_scan == AsciiScanStatus::kInvalid) {
        JS_ThrowTypeError(ctx, "Invalid header value.");
        return false;
    }
    // Non-ASCII fallback: run exact JS UTF-8/WTF-8 trim + decode path.
    FetchContextState* st = fetch_detail::get_fetch_state(ctx);
    if (st == nullptr || !JS_IsFunction(ctx, st->helper_norm_val_non_ascii)) {
        JS_ThrowInternalError(ctx, "header non-ASCII value helper missing");
        return false;
    }
    JSValue arg_copy = str_val;
    JSValue norm = JS_Call(ctx, st->helper_norm_val_non_ascii, JS_UNDEFINED, 1, &arg_copy);
    if (JS_IsException(norm)) {
        return false;
    }
    size_t norm_len = 0;
    const char* norm_ptr = JS_ToCStringLen(ctx, &norm_len, norm);
    JS_FreeValue(ctx, norm);
    if (norm_ptr == nullptr) {
        return false;
    }
    val_out->assign(norm_ptr, norm_len);
    JS_FreeCString(ctx, norm_ptr);
    return true;
}

JSValue wrap_bag_as_object(JSContext* ctx, HeaderBagData* bag) {
    return fetch_detail::wrap_bag_as_object(ctx, bag);
}

JSValue wrap_bag_as_headers(JSContext* ctx, HeaderBagData* bag, JSValueConst proto) {
    return fetch_detail::wrap_bag_as_headers(ctx, bag, proto);
}

inline HeaderBagData* get_headers_mutable(JSContext* ctx, JSValueConst val) {
    return fetch_detail::get_headers_mutable(ctx, val);
}

inline HeaderBagData* get_any_bag_mutable(JSContext* ctx, JSValueConst val) {
    return fetch_detail::get_any_bag_mutable(ctx, val);
}

using fetch_detail::can_fast_copy_headers;

// --- Native Headers constructor & prototype methods ---

JSValue js_headers_ctor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
    FetchContextState* st = fetch_detail::ensure_fetch_state(ctx);
    JSValue proto = JS_UNDEFINED;
    bool free_proto = false;
    if (st != nullptr && JS_IsObject(st->headers_ctor) &&
        JS_VALUE_GET_PTR(new_target) == JS_VALUE_GET_PTR(st->headers_ctor)) {
        proto = st->headers_proto;
    } else {
        proto = JS_GetProperty(ctx, new_target, st != nullptr ? st->atom_prototype : JS_ATOM_NULL);
        if (JS_IsException(proto)) {
            return JS_EXCEPTION;
        }
        if (!JS_IsObject(proto)) {
            JS_FreeValue(ctx, proto);
            const RuntimeClassIds ids = fetch_detail::ensure_runtime_classes(ctx);
            proto = JS_GetClassProto(ctx, ids.headers_id);
        }
        free_proto = true;
    }
    auto cleanup_proto = [ctx, &proto, free_proto]() {
        if (free_proto) {
            JS_FreeValue(ctx, proto);
        }
    };

    if (argc == 0 || JS_IsUndefined(argv[0])) {
        HeaderBagData* bag = HeaderBagData::create();
        JSValue obj = wrap_bag_as_headers(ctx, bag, proto);
        cleanup_proto();
        return obj;
    }

    JSValueConst init = argv[0];
    if (!JS_IsObject(init)) {
        cleanup_proto();
        return JS_ThrowTypeError(
            ctx, "Failed to construct 'Headers': constructor parameter 1 is not of type "
                 "'Headers or Sequence or object'.");
    }

    // Fast path 1: unmodified genuine Headers copy. Any custom Symbol.iterator,
    // subclass prototype, or overridden iterator.next falls through to the
    // Fetch/Web IDL sequence conversion path.
    if (const HeaderBagData* src = get_headers_mutable(ctx, init)) {
        if (can_fast_copy_headers(ctx, st, init)) {
            HeaderBagData* cloned = src->clone();
            JSValue obj = wrap_bag_as_headers(ctx, cloned, proto);
            cleanup_proto();
            return obj;
        }
    }

    HeaderBagData* bag = HeaderBagData::create();
    JSValue obj = wrap_bag_as_headers(ctx, bag, proto);
    cleanup_proto();
    if (JS_IsException(obj)) {
        return obj;
    }

    // Fast path 2: plain ASCII record object `{ 'content-type': 'application/json' }`.
    const int plain = fetch_detail::try_init_from_plain_record(ctx, st, bag, init);
    if (plain == 1) {
        return obj;
    }
    if (plain < 0) {
        JS_FreeValue(ctx, obj);
        return JS_EXCEPTION;
    }

    // Slow path: Sequence / Proxy / getter / NativeHeaders / non-ASCII record.
    if (st == nullptr || !JS_IsFunction(ctx, st->helper_init_slow)) {
        JS_FreeValue(ctx, obj);
        return JS_ThrowInternalError(ctx, "Headers initSlow helper missing");
    }
    JSValue call_args[2] = {obj, init};
    JSValue res = JS_Call(ctx, st->helper_init_slow, JS_UNDEFINED, 2, call_args);
    if (JS_IsException(res)) {
        JS_FreeValue(ctx, obj);
        return JS_EXCEPTION;
    }
    JS_FreeValue(ctx, res);
    return obj;
}

JSValue js_headers_get(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    HeaderBagData* bag = get_headers_mutable(ctx, this_val);
    if (bag == nullptr) {
        return JS_ThrowTypeError(ctx, "%s", kHeaderInvocationMessage);
    }
    if (argc < 1) {
        return JS_ThrowTypeError(
            ctx, "Failed to execute 'get' on 'Headers': parameter 1 is not of type 'string'.");
    }
    // Ultra-fast path: ASCII string argument, stack buffer, zero heap allocs.
    if (JS_IsString(argv[0])) {
        size_t len = 0;
        const char* ptr = JS_ToCStringLen(ctx, &len, argv[0]);
        if (ptr == nullptr) {
            return JS_EXCEPTION;
        }
        char stack_buf[256];
        bool has_upper = false;
        bool invalid = (len == 0);
        for (size_t i = 0; !invalid && i < len; ++i) {
            const uint8_t c = static_cast<uint8_t>(ptr[i]);
            if (c >= 128u) {
                invalid = true;
                break;
            }
            const uint8_t cls = kHeaderNameTable[c];
            if (cls == 0u) {
                invalid = true;
                break;
            }
            if (cls == 2u) {
                has_upper = true;
            }
        }
        if (invalid) {
            JS_FreeCString(ctx, ptr);
            return JS_ThrowTypeError(ctx, "Invalid header name.");
        }
        {
            const char* lookup_ptr = ptr;
            std::string heap_buf;
            if (has_upper) {
                if (len <= sizeof(stack_buf)) {
                    for (size_t i = 0; i < len; ++i) {
                        const uint8_t c = static_cast<uint8_t>(ptr[i]);
                        stack_buf[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32u) : ptr[i];
                    }
                    lookup_ptr = stack_buf;
                } else {
                    heap_buf.resize(len);
                    for (size_t i = 0; i < len; ++i) {
                        const uint8_t c = static_cast<uint8_t>(ptr[i]);
                        heap_buf[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32u) : ptr[i];
                    }
                    lookup_ptr = heap_buf.data();
                }
            }
            if (bag->index.empty()) {
                for (size_t i = 0; i < bag->entries.size(); ++i) {
                    const HeaderBagData::Entry& e = bag->entries[i];
                    if (e.key_len == len &&
                        std::memcmp(bag->arena.data() + e.key_off, lookup_ptr, len) == 0) {
                        const HeaderSlice v = bag->val_view(e);
                        JS_FreeCString(ctx, ptr);
                        return JS_NewStringLen(ctx, v.data(), v.size());
                    }
                }
                JS_FreeCString(ctx, ptr);
                return JS_NULL;
            }
            HeaderSlice found;
            const bool hit = bag->get(lookup_ptr, len, &found);
            JS_FreeCString(ctx, ptr);
            return hit ? JS_NewStringLen(ctx, found.data(), found.size()) : JS_NULL;
        }
    }

    JSValue name_str = JS_UNDEFINED;
    if (!coerce_header_string(ctx, argv[0], &name_str)) {
        return JS_EXCEPTION;
    }
    std::string norm_name;
    bool non_ascii = false;
    const bool ok = normalize_header_name_to_std(ctx, name_str, &norm_name, &non_ascii);
    JS_FreeValue(ctx, name_str);
    if (!ok) {
        return JS_EXCEPTION;
    }
    HeaderSlice found;
    return bag->get(norm_name, &found) ? JS_NewStringLen(ctx, found.data(), found.size()) : JS_NULL;
}

JSValue js_headers_has(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    HeaderBagData* bag = get_headers_mutable(ctx, this_val);
    if (bag == nullptr) {
        return JS_ThrowTypeError(ctx, "%s", kHeaderInvocationMessage);
    }
    if (argc < 1) {
        return JS_ThrowTypeError(
            ctx, "Failed to execute 'has' on 'Headers': parameter 1 is not of type 'string'.");
    }
    if (JS_IsString(argv[0])) {
        size_t len = 0;
        const char* ptr = JS_ToCStringLen(ctx, &len, argv[0]);
        if (ptr == nullptr) {
            return JS_EXCEPTION;
        }
        char stack_buf[256];
        bool has_upper = false;
        bool invalid = (len == 0);
        for (size_t i = 0; !invalid && i < len; ++i) {
            const uint8_t c = static_cast<uint8_t>(ptr[i]);
            if (c >= 128u) {
                invalid = true;
                break;
            }
            const uint8_t cls = kHeaderNameTable[c];
            if (cls == 0u) {
                invalid = true;
                break;
            }
            if (cls == 2u) {
                has_upper = true;
            }
        }
        if (invalid) {
            JS_FreeCString(ctx, ptr);
            return JS_ThrowTypeError(ctx, "Invalid header name.");
        }
        {
            const char* lookup_ptr = ptr;
            std::string heap_buf;
            if (has_upper) {
                if (len <= sizeof(stack_buf)) {
                    for (size_t i = 0; i < len; ++i) {
                        const uint8_t c = static_cast<uint8_t>(ptr[i]);
                        stack_buf[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32u) : ptr[i];
                    }
                    lookup_ptr = stack_buf;
                } else {
                    heap_buf.resize(len);
                    for (size_t i = 0; i < len; ++i) {
                        const uint8_t c = static_cast<uint8_t>(ptr[i]);
                        heap_buf[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32u) : ptr[i];
                    }
                    lookup_ptr = heap_buf.data();
                }
            }
            const bool present = bag->has(lookup_ptr, len);
            JS_FreeCString(ctx, ptr);
            return JS_NewBool(ctx, present);
        }
    }
    JSValue name_str = JS_UNDEFINED;
    if (!coerce_header_string(ctx, argv[0], &name_str)) {
        return JS_EXCEPTION;
    }
    std::string norm_name;
    bool non_ascii = false;
    const bool ok = normalize_header_name_to_std(ctx, name_str, &norm_name, &non_ascii);
    JS_FreeValue(ctx, name_str);
    if (!ok) {
        return JS_EXCEPTION;
    }
    return JS_NewBool(ctx, bag->has(norm_name));
}

bool is_cors_unsafe_request_header_byte(uint8_t c) {
    if ((c < 0x20u && c != 0x09u) || c == 0x7Fu) {
        return true;
    }
    switch (c) {
    case '"':
    case '(':
    case ')':
    case ':':
    case '<':
    case '>':
    case '?':
    case '@':
    case '[':
    case '\\':
    case ']':
    case '{':
    case '}':
        return true;
    default:
        return false;
    }
}

bool is_no_cors_safelisted_request_header(HeaderSlice name, HeaderSlice value) {
    // WHATWG Fetch §2.2.3 no-cors-safelisted request-header check.
    if (value.size() > 128u) {
        return false;
    }
    if (name.equals("accept", 6)) {
        for (size_t i = 0; i < value.size(); ++i) {
            if (is_cors_unsafe_request_header_byte(static_cast<uint8_t>(value.data()[i]))) {
                return false;
            }
        }
        return true;
    }
    if (name.equals("accept-language", 15) || name.equals("content-language", 16)) {
        for (size_t i = 0; i < value.size(); ++i) {
            const uint8_t c = static_cast<uint8_t>(value.data()[i]);
            const bool ok = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
                            (c >= 'a' && c <= 'z') || c == 0x20u || c == '*' || c == ',' ||
                            c == '-' || c == '.' || c == ';' || c == '=';
            if (!ok) {
                return false;
            }
        }
        return true;
    }
    if (name.equals("content-type", 12)) {
        for (size_t i = 0; i < value.size(); ++i) {
            if (is_cors_unsafe_request_header_byte(static_cast<uint8_t>(value.data()[i]))) {
                return false;
            }
        }
        // Extract MIME essence before the first ';', trimmed of HTTP whitespace, lowercased.
        size_t semi = 0;
        while (semi < value.size() && value.data()[semi] != ';') {
            ++semi;
        }
        size_t s = 0;
        size_t e = semi;
        while (s < e && (value.data()[s] == ' ' || value.data()[s] == '\t')) {
            ++s;
        }
        while (e > s && (value.data()[e - 1] == ' ' || value.data()[e - 1] == '\t')) {
            --e;
        }
        const size_t elen = e - s;
        if (elen == 0 || elen > 40u) {
            return false;
        }
        char essence[48];
        for (size_t i = 0; i < elen; ++i) {
            const uint8_t c = static_cast<uint8_t>(value.data()[s + i]);
            essence[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32u) : static_cast<char>(c);
        }
        const bool allowed_essence =
            (elen == 10 && std::memcmp(essence, "text/plain", 10) == 0) ||
            (elen == 19 && std::memcmp(essence, "multipart/form-data", 19) == 0) ||
            (elen == 33 && std::memcmp(essence, "application/x-www-form-urlencoded", 33) == 0);
        return allowed_essence;
    }
    return false;
}

bool is_no_cors_deletable_header_name(HeaderSlice name) {
    return name.equals("accept", 6) || name.equals("accept-language", 15) ||
           name.equals("content-language", 16) || name.equals("content-type", 12) ||
           name.equals("range", 5);
}

bool allow_guarded_mutation(const HeaderBagData* bag, HeaderSlice name, HeaderSlice value,
                            bool is_append) {
    if (bag->guard != HeaderGuard::kRequestNoCors) {
        return true;
    }
    if (!is_append) {
        return is_no_cors_safelisted_request_header(name, value);
    }
    HeaderSlice existing;
    if (!bag->get(name, &existing)) {
        return is_no_cors_safelisted_request_header(name, value);
    }
    std::string combined;
    combined.reserve(existing.size() + 2 + value.size());
    combined.append(existing.data(), existing.size());
    combined.append(", ", 2);
    combined.append(value.data(), value.size());
    return is_no_cors_safelisted_request_header(name, combined);
}

JSValue js_headers_mutate(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv,
                          bool is_append) {
    const char* method_name = is_append ? "append" : "set";
    HeaderBagData* bag = get_headers_mutable(ctx, this_val);
    if (bag == nullptr) {
        return JS_ThrowTypeError(ctx, "%s", kHeaderInvocationMessage);
    }
    if (argc < 1) {
        return JS_ThrowTypeError(
            ctx, "Failed to execute '%s' on 'Headers': parameter 1 is not of type 'string'.",
            method_name);
    }
    // Fast path: ASCII string name and value, zero heap std::string allocs.
    if (argc >= 2 && JS_IsString(argv[0]) && JS_IsString(argv[1])) {
        if (bag->is_immutable()) {
            return JS_ThrowTypeError(ctx, "Can't modify immutable headers.");
        }
        size_t vlen = 0;
        const char* vptr = JS_ToCStringLen(ctx, &vlen, argv[1]);
        if (vptr == nullptr) {
            return JS_EXCEPTION;
        }
        size_t vstart = 0;
        size_t vend = 0;
        const AsciiScanStatus vst = scan_ascii_header_value(vptr, vlen, &vstart, &vend);
        if (vst == AsciiScanStatus::kInvalid) {
            JS_FreeCString(ctx, vptr);
            return JS_ThrowTypeError(ctx, "Invalid header value.");
        }
        if (vst != AsciiScanStatus::kNonAscii) {
            size_t klen = 0;
            const char* kptr = JS_ToCStringLen(ctx, &klen, argv[0]);
            if (kptr == nullptr) {
                JS_FreeCString(ctx, vptr);
                return JS_EXCEPTION;
            }
            char stack_key[128];
            bool has_upper = false;
            bool invalid = (klen == 0);
            for (size_t i = 0; !invalid && i < klen; ++i) {
                const uint8_t c = static_cast<uint8_t>(kptr[i]);
                if (c >= 128u) {
                    invalid = true;
                    break;
                }
                const uint8_t cls = kHeaderNameTable[c];
                if (cls == 0u) {
                    invalid = true;
                    break;
                }
                if (cls == 2u) {
                    has_upper = true;
                }
            }
            if (invalid) {
                JS_FreeCString(ctx, kptr);
                JS_FreeCString(ctx, vptr);
                return JS_ThrowTypeError(ctx, "Invalid header name.");
            }
            if (!has_upper || klen <= sizeof(stack_key)) {
                const char* key_data = kptr;
                if (has_upper) {
                    for (size_t i = 0; i < klen; ++i) {
                        const uint8_t c = static_cast<uint8_t>(kptr[i]);
                        stack_key[i] =
                            (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32u) : kptr[i];
                    }
                    key_data = stack_key;
                }
                const HeaderSlice kview(key_data, klen);
                const HeaderSlice vview(vptr + vstart, vend - vstart);
                if (allow_guarded_mutation(bag, kview, vview, is_append)) {
                    if (is_append) {
                        bag->append_normalized(kview, vview, false);
                    } else {
                        bag->set_normalized(kview, vview, false);
                    }
                }
                JS_FreeCString(ctx, kptr);
                JS_FreeCString(ctx, vptr);
                return JS_UNDEFINED;
            }
            JS_FreeCString(ctx, kptr);
        }
        JS_FreeCString(ctx, vptr);
    }

    JSValue name_str = JS_UNDEFINED;
    if (!coerce_header_string(ctx, argv[0], &name_str)) {
        return JS_EXCEPTION;
    }
    if (argc < 2) {
        JS_FreeValue(ctx, name_str);
        return JS_ThrowTypeError(
            ctx, "Failed to execute '%s' on 'Headers': parameter 2 is not of type 'string'.",
            method_name);
    }
    JSValue val_str = JS_UNDEFINED;
    if (!coerce_header_string(ctx, argv[1], &val_str)) {
        JS_FreeValue(ctx, name_str);
        return JS_EXCEPTION;
    }
    if (bag->is_immutable()) {
        JS_FreeValue(ctx, val_str);
        JS_FreeValue(ctx, name_str);
        return JS_ThrowTypeError(ctx, "Can't modify immutable headers.");
    }
    // Validate value BEFORE name to match workerd/WebIDL error order.
    std::string norm_val;
    if (!normalize_header_value_to_std(ctx, val_str, &norm_val)) {
        JS_FreeValue(ctx, val_str);
        JS_FreeValue(ctx, name_str);
        return JS_EXCEPTION;
    }
    JS_FreeValue(ctx, val_str);
    std::string norm_name;
    bool non_ascii = false;
    const bool ok_name = normalize_header_name_to_std(ctx, name_str, &norm_name, &non_ascii);
    JS_FreeValue(ctx, name_str);
    if (!ok_name) {
        return JS_EXCEPTION;
    }
    if (allow_guarded_mutation(bag, norm_name, norm_val, is_append)) {
        if (is_append) {
            bag->append_normalized(norm_name, norm_val, non_ascii);
        } else {
            bag->set_normalized(norm_name, norm_val, non_ascii);
        }
    }
    return JS_UNDEFINED;
}

JSValue js_headers_set(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    return js_headers_mutate(ctx, this_val, argc, argv, false);
}

JSValue js_headers_append(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    return js_headers_mutate(ctx, this_val, argc, argv, true);
}

JSValue js_headers_delete(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    HeaderBagData* bag = get_headers_mutable(ctx, this_val);
    if (bag == nullptr) {
        return JS_ThrowTypeError(ctx, "%s", kHeaderInvocationMessage);
    }
    if (argc < 1) {
        return JS_ThrowTypeError(
            ctx, "Failed to execute 'delete' on 'Headers': parameter 1 is not of type 'string'.");
    }
    JSValue name_str = JS_UNDEFINED;
    if (!coerce_header_string(ctx, argv[0], &name_str)) {
        return JS_EXCEPTION;
    }
    if (bag->is_immutable()) {
        JS_FreeValue(ctx, name_str);
        return JS_ThrowTypeError(ctx, "Can't modify immutable headers.");
    }
    std::string norm_name;
    bool non_ascii = false;
    const bool ok = normalize_header_name_to_std(ctx, name_str, &norm_name, &non_ascii);
    JS_FreeValue(ctx, name_str);
    if (!ok) {
        return JS_EXCEPTION;
    }
    if (bag->guard == HeaderGuard::kRequestNoCors && !is_no_cors_deletable_header_name(norm_name)) {
        return JS_UNDEFINED;
    }
    bag->delete_normalized(norm_name);
    return JS_UNDEFINED;
}

JSValue js_headers_get_set_cookie(JSContext* ctx, JSValueConst this_val, int, JSValueConst*) {
    HeaderBagData* bag = get_headers_mutable(ctx, this_val);
    if (bag == nullptr) {
        return JS_ThrowTypeError(ctx, "%s", kHeaderInvocationMessage);
    }
    JSValue arr = JS_NewArray(ctx);
    if (JS_IsException(arr)) {
        return arr;
    }
    for (size_t i = 0; i < bag->cookies.size(); ++i) {
        JSValue s = JS_NewStringLen(ctx, bag->cookies[i].data(), bag->cookies[i].size());
        if (JS_IsException(s) || JS_DefinePropertyValueUint32(ctx, arr, static_cast<uint32_t>(i), s,
                                                              JS_PROP_C_W_E) < 0) {
            JS_FreeValue(ctx, arr);
            return JS_EXCEPTION;
        }
    }
    return arr;
}

HeadersIteratorData* get_headers_iter(JSContext* ctx, JSValueConst val) {
    if (!JS_IsObject(val)) {
        return nullptr;
    }
    RuntimeClassIds ids;
    if (!fetch_detail::lookup_runtime_ids(JS_GetRuntime(ctx), &ids)) {
        return nullptr;
    }
    return static_cast<HeadersIteratorData*>(JS_GetOpaque(val, ids.headers_iter_id));
}

void build_sorted_header_items(const HeaderBagData* bag, int32_t* inline_buf, size_t inline_cap,
                               std::vector<int32_t>* overflow, uint32_t* out_count) {
    const size_t n = bag->entries.size();
    if (n == 0) {
        *out_count = 0;
        return;
    }
    static constexpr size_t kInlineOrderCap = 16;
    uint32_t inline_order[kInlineOrderCap];
    std::vector<uint32_t> overflow_order;
    uint32_t* order = inline_order;
    if (n > kInlineOrderCap) {
        overflow_order.resize(n);
        order = overflow_order.data();
    }
    for (size_t i = 0; i < n; ++i) {
        order[i] = static_cast<uint32_t>(i);
    }
    if (n > 1) {
        std::sort(order, order + n, [bag](uint32_t a, uint32_t b) {
            return bag->key_view(bag->entries[a]) < bag->key_view(bag->entries[b]);
        });
    }
    const size_t total = bag->wire_count();
    int32_t* dst = inline_buf;
    if (total > inline_cap) {
        overflow->resize(total);
        dst = overflow->data();
    }
    uint32_t pos = 0;
    for (size_t k = 0; k < n; ++k) {
        const uint32_t idx = order[k];
        if (!bag->cookies.empty() && bag->key_view(bag->entries[idx]) == "set-cookie") {
            for (size_t c = 0; c < bag->cookies.size(); ++c) {
                dst[pos++] = ~static_cast<int32_t>(c);
            }
        } else {
            dst[pos++] = static_cast<int32_t>(idx);
        }
    }
    *out_count = pos;
}

bool make_header_item_js(JSContext* ctx, FetchContextState* st, const HeaderBagData* snap,
                         int32_t item, bool need_key, bool need_val, JSValue* key_out,
                         JSValue* val_out) {
    JSValue k_js = JS_UNDEFINED;
    JSValue v_js = JS_UNDEFINED;
    if (item < 0) {
        const size_t ci = static_cast<size_t>(~item);
        if (need_key) {
            k_js = (st != nullptr && !JS_IsUndefined(st->str_set_cookie))
                       ? JS_DupValue(ctx, st->str_set_cookie)
                       : JS_NewStringLen(ctx, "set-cookie", 10);
            if (JS_IsException(k_js)) {
                return false;
            }
        }
        if (need_val) {
            v_js = JS_NewStringLen(ctx, snap->cookies[ci].data(), snap->cookies[ci].size());
            if (JS_IsException(v_js)) {
                JS_FreeValue(ctx, k_js);
                return false;
            }
        }
    } else {
        const HeaderBagData::Entry& e = snap->entries[static_cast<size_t>(item)];
        if (need_key) {
            const HeaderSlice key = snap->key_view(e);
            k_js = JS_NewStringLen(ctx, key.data(), key.size());
            if (JS_IsException(k_js)) {
                return false;
            }
            if (snap->has_non_ascii_key && st != nullptr &&
                JS_IsFunction(ctx, st->helper_display_key)) {
                JSValue displayed = JS_Call(ctx, st->helper_display_key, JS_UNDEFINED, 1, &k_js);
                JS_FreeValue(ctx, k_js);
                if (JS_IsException(displayed)) {
                    return false;
                }
                k_js = displayed;
            }
        }
        if (need_val) {
            const HeaderSlice val = snap->val_view(e);
            v_js = JS_NewStringLen(ctx, val.data(), val.size());
            if (JS_IsException(v_js)) {
                JS_FreeValue(ctx, k_js);
                return false;
            }
        }
    }
    if (key_out != nullptr) {
        *key_out = k_js;
    }
    if (val_out != nullptr) {
        *val_out = v_js;
    }
    return true;
}

JSValue js_headers_iter_next(JSContext* ctx, JSValueConst this_val, int, JSValueConst*, int magic) {
    HeadersIteratorData* it = get_headers_iter(ctx, this_val);
    if (it == nullptr || it->kind != static_cast<uint8_t>(magic)) {
        return JS_ThrowTypeError(ctx, "%s", kHeaderInvocationMessage);
    }
    FetchContextState* st = fetch_detail::get_fetch_state(ctx);
    if (st == nullptr) {
        return JS_ThrowInternalError(ctx, "fetch context state missing");
    }
    JSValue res = JS_NewObject(ctx);
    if (JS_IsException(res)) {
        return res;
    }
    if (it->bag != nullptr && it->cached_version != it->bag->version) {
        build_sorted_header_items(it->bag, it->inline_items, HeadersIteratorData::kInlineItems,
                                  &it->overflow_items, &it->count);
        it->cached_version = it->bag->version;
    }
    if (it->bag == nullptr || it->index >= it->count) {
        if (it->bag != nullptr) {
            it->bag->release();
            it->bag = nullptr;
        }
        if (JS_DefinePropertyValue(ctx, res, st->atom_done, JS_TRUE, JS_PROP_C_W_E) < 0 ||
            JS_DefinePropertyValue(ctx, res, st->atom_value, JS_UNDEFINED, JS_PROP_C_W_E) < 0) {
            JS_FreeValue(ctx, res);
            return JS_EXCEPTION;
        }
        return res;
    }
    const int32_t item = it->items_data()[it->index++];
    const bool need_key = (magic != 2);
    const bool need_val = (magic != 1);
    JSValue k_js = JS_UNDEFINED;
    JSValue v_js = JS_UNDEFINED;
    if (!make_header_item_js(ctx, st, it->bag, item, need_key, need_val, &k_js, &v_js)) {
        JS_FreeValue(ctx, res);
        return JS_EXCEPTION;
    }
    JSValue out_val = JS_UNDEFINED;
    if (magic == 0) {
        JSValue pair_vals[2] = {k_js, v_js};
        out_val = JS_NewArrayFrom(ctx, 2, pair_vals);
        if (JS_IsException(out_val)) {
            JS_FreeValue(ctx, res);
            return JS_EXCEPTION;
        }
    } else if (magic == 1) {
        out_val = k_js;
    } else {
        out_val = v_js;
    }
    if (JS_DefinePropertyValue(ctx, res, st->atom_done, JS_FALSE, JS_PROP_C_W_E) < 0) {
        JS_FreeValue(ctx, out_val);
        JS_FreeValue(ctx, res);
        return JS_EXCEPTION;
    }
    if (JS_DefinePropertyValue(ctx, res, st->atom_value, out_val, JS_PROP_C_W_E) < 0) {
        JS_FreeValue(ctx, res);
        return JS_EXCEPTION;
    }
    return res;
}

JSValue js_headers_iter_self(JSContext* ctx, JSValueConst this_val, int, JSValueConst*, int magic) {
    HeadersIteratorData* it = get_headers_iter(ctx, this_val);
    if (it == nullptr || it->kind != static_cast<uint8_t>(magic)) {
        return JS_ThrowTypeError(ctx, "%s", kHeaderInvocationMessage);
    }
    return JS_DupValue(ctx, this_val);
}

JSValue js_headers_create_iter(JSContext* ctx, JSValueConst this_val, int, JSValueConst*,
                               int magic) {
    HeaderBagData* bag = get_headers_mutable(ctx, this_val);
    if (bag == nullptr) {
        return JS_ThrowTypeError(ctx, "%s", kHeaderInvocationMessage);
    }
    FetchContextState* st = fetch_detail::get_fetch_state(ctx);
    const RuntimeClassIds ids = fetch_detail::ensure_runtime_classes(ctx);
    if (st == nullptr || !JS_IsObject(st->headers_iter_proto[magic])) {
        return JS_ThrowInternalError(ctx, "Headers iterator prototype missing");
    }
    JSValue obj = JS_NewObjectProtoClass(ctx, st->headers_iter_proto[magic], ids.headers_iter_id);
    if (JS_IsException(obj)) {
        return obj;
    }
    HeadersIteratorData* it = HeadersIteratorData::create();
    it->kind = static_cast<uint8_t>(magic);
    it->index = 0;
    it->count = 0;
    it->cached_version = HeadersIteratorData::kUncachedVersion;
    bag->retain();
    it->bag = bag;
    JS_SetOpaque(obj, it);
    return obj;
}

JSValue js_headers_for_each(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    HeaderBagData* bag = get_headers_mutable(ctx, this_val);
    if (bag == nullptr) {
        return JS_ThrowTypeError(ctx, "%s", kHeaderInvocationMessage);
    }
    if (argc < 1 || !JS_IsFunction(ctx, argv[0])) {
        return JS_ThrowTypeError(
            ctx,
            "Failed to execute 'forEach' on 'Headers': parameter 1 is not of type 'function'.");
    }
    FetchContextState* st = fetch_detail::get_fetch_state(ctx);
    bag->retain();
    int32_t inline_items[HeadersIteratorData::kInlineItems];
    std::vector<int32_t> overflow_items;
    uint32_t count = 0;
    uint64_t cached_version = HeadersIteratorData::kUncachedVersion;
    JSValueConst this_arg = argc >= 2 ? argv[1] : JS_UNDEFINED;
    for (uint32_t i = 0;; ++i) {
        if (cached_version != bag->version) {
            build_sorted_header_items(bag, inline_items, HeadersIteratorData::kInlineItems,
                                      &overflow_items, &count);
            cached_version = bag->version;
        }
        if (i >= count) {
            break;
        }
        const int32_t* items =
            count <= HeadersIteratorData::kInlineItems ? inline_items : overflow_items.data();
        JSValue k_js = JS_UNDEFINED;
        JSValue v_js = JS_UNDEFINED;
        if (!make_header_item_js(ctx, st, bag, items[i], true, true, &k_js, &v_js)) {
            bag->release();
            return JS_EXCEPTION;
        }
        JSValue call_args[3] = {v_js, k_js, this_val};
        JSValue ret = JS_Call(ctx, argv[0], this_arg, 3, call_args);
        JS_FreeValue(ctx, v_js);
        JS_FreeValue(ctx, k_js);
        if (JS_IsException(ret)) {
            bag->release();
            return JS_EXCEPTION;
        }
        JS_FreeValue(ctx, ret);
    }
    bag->release();
    return JS_UNDEFINED;
}

// --- Core native helpers exported on `tjs:internal/core` ---

JSValue js_workerlet_install_headers_runtime(JSContext* ctx, JSValueConst, int argc,
                                             JSValueConst* argv) {
    if (argc < 2 || !JS_IsObject(argv[0]) || !JS_IsArray(argv[1])) {
        return JS_ThrowTypeError(ctx, "invalid Headers runtime setup arguments");
    }
    const RuntimeClassIds ids = fetch_detail::ensure_runtime_classes(ctx);
    FetchContextState* st = fetch_detail::ensure_fetch_state(ctx);
    if (st == nullptr) {
        return JS_ThrowInternalError(ctx, "failed to initialize fetch context state");
    }

    JSValueConst proto = argv[0];
    JS_SetClassProto(ctx, ids.headers_id, JS_DupValue(ctx, proto));

    auto load_helper = [ctx, argv](uint32_t idx, JSValue* dst) -> bool {
        JSValue v = JS_GetPropertyUint32(ctx, argv[1], idx);
        if (JS_IsException(v)) {
            return false;
        }
        JS_FreeValue(ctx, *dst);
        *dst = v;
        return true;
    };
    JSValue array_iter_proto = JS_UNDEFINED;
    JSValue sym_to_string_tag = JS_UNDEFINED;
    if (!load_helper(0, &st->helper_init_slow) || !load_helper(1, &st->helper_to_string) ||
        !load_helper(2, &st->helper_lower_non_ascii) ||
        !load_helper(3, &st->helper_norm_val_non_ascii) ||
        !load_helper(4, &st->helper_display_key) || !load_helper(5, &st->helper_object_proto) ||
        !load_helper(6, &st->helper_symbol_iterator) || !load_helper(7, &array_iter_proto) ||
        !load_helper(8, &sym_to_string_tag)) {
        JS_FreeValue(ctx, array_iter_proto);
        JS_FreeValue(ctx, sym_to_string_tag);
        return JS_EXCEPTION;
    }
    if (st->atom_Symbol_iterator != JS_ATOM_NULL) {
        JS_FreeAtom(ctx, st->atom_Symbol_iterator);
        st->atom_Symbol_iterator = JS_ATOM_NULL;
    }
    if (!JS_IsUndefined(st->helper_symbol_iterator)) {
        st->atom_Symbol_iterator = JS_ValueToAtom(ctx, st->helper_symbol_iterator);
    }
    JSAtom atom_to_string_tag = JS_ATOM_NULL;
    if (!JS_IsUndefined(sym_to_string_tag)) {
        atom_to_string_tag = JS_ValueToAtom(ctx, sym_to_string_tag);
    }
    JS_FreeValue(ctx, sym_to_string_tag);

    static const char* kIterLabels[3] = {"EntryIterator", "KeyIterator", "ValueIterator"};
    for (int kind = 0; kind < 3; ++kind) {
        JSValue ip = JS_NewObjectProto(ctx, array_iter_proto);
        if (JS_IsException(ip)) {
            if (atom_to_string_tag != JS_ATOM_NULL) {
                JS_FreeAtom(ctx, atom_to_string_tag);
            }
            JS_FreeValue(ctx, array_iter_proto);
            return JS_EXCEPTION;
        }
        JSValue next_fn = JS_NewCFunctionMagic(ctx, js_headers_iter_next, "next", 0,
                                               JS_CFUNC_generic_magic, kind);
        if (JS_IsException(next_fn)) {
            JS_FreeValue(ctx, ip);
            if (atom_to_string_tag != JS_ATOM_NULL) {
                JS_FreeAtom(ctx, atom_to_string_tag);
            }
            JS_FreeValue(ctx, array_iter_proto);
            return JS_EXCEPTION;
        }
        if (kind == 0) {
            replace_js_value(ctx, &st->headers_iter_next_fn, next_fn);
        }
        if (JS_DefinePropertyValueStr(ctx, ip, "next", next_fn, JS_PROP_C_W_E) < 0) {
            JS_FreeValue(ctx, ip);
            if (atom_to_string_tag != JS_ATOM_NULL) {
                JS_FreeAtom(ctx, atom_to_string_tag);
            }
            JS_FreeValue(ctx, array_iter_proto);
            return JS_EXCEPTION;
        }
        if (st->atom_Symbol_iterator != JS_ATOM_NULL) {
            JSValue sym_fn = JS_NewCFunctionMagic(ctx, js_headers_iter_self, "", 0,
                                                  JS_CFUNC_generic_magic, kind);
            if (JS_IsException(sym_fn) ||
                JS_DefinePropertyValue(ctx, ip, st->atom_Symbol_iterator, sym_fn,
                                       JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE) < 0) {
                JS_FreeValue(ctx, ip);
                if (atom_to_string_tag != JS_ATOM_NULL) {
                    JS_FreeAtom(ctx, atom_to_string_tag);
                }
                JS_FreeValue(ctx, array_iter_proto);
                return JS_EXCEPTION;
            }
        }
        if (atom_to_string_tag != JS_ATOM_NULL) {
            JSValue tag_val = JS_NewString(ctx, kIterLabels[kind]);
            if (JS_IsException(tag_val) ||
                JS_DefinePropertyValue(ctx, ip, atom_to_string_tag, tag_val, JS_PROP_CONFIGURABLE) <
                    0) {
                JS_FreeValue(ctx, ip);
                JS_FreeAtom(ctx, atom_to_string_tag);
                JS_FreeValue(ctx, array_iter_proto);
                return JS_EXCEPTION;
            }
        }
        JS_FreeValue(ctx, st->headers_iter_proto[kind]);
        st->headers_iter_proto[kind] = ip;
    }
    if (atom_to_string_tag != JS_ATOM_NULL) {
        JS_FreeAtom(ctx, atom_to_string_tag);
    }
    JS_FreeValue(ctx, array_iter_proto);

    JSValue ctor = JS_NewCFunction2(ctx, js_headers_ctor, "Headers", 0, JS_CFUNC_constructor, 0);
    if (JS_IsException(ctor)) {
        return ctor;
    }
    JS_SetConstructor(ctx, ctor, proto);
    replace_js_value(ctx, &st->headers_ctor, ctor);
    replace_js_value(ctx, &st->headers_proto, proto);

    struct MethodDef {
        const char* name;
        JSCFunction* fn;
        int length;
    };
    static const MethodDef kMethods[] = {
        {"append", js_headers_append, 2},
        {"delete", js_headers_delete, 1},
        {"forEach", js_headers_for_each, 1},
        {"get", js_headers_get, 1},
        {"getSetCookie", js_headers_get_set_cookie, 0},
        {"has", js_headers_has, 1},
        {"set", js_headers_set, 2},
    };
    for (size_t i = 0; i < sizeof(kMethods) / sizeof(kMethods[0]); ++i) {
        JSValue fn = JS_NewCFunction(ctx, kMethods[i].fn, kMethods[i].name, kMethods[i].length);
        if (JS_IsException(fn) ||
            JS_DefinePropertyValueStr(ctx, proto, kMethods[i].name, fn,
                                      JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0) {
            JS_FreeValue(ctx, ctor);
            return JS_EXCEPTION;
        }
    }
    JSValue entries_fn =
        JS_NewCFunctionMagic(ctx, js_headers_create_iter, "entries", 0, JS_CFUNC_generic_magic, 0);
    if (JS_IsException(entries_fn)) {
        JS_FreeValue(ctx, ctor);
        return JS_EXCEPTION;
    }
    replace_js_value(ctx, &st->headers_entries_fn, entries_fn);
    JSValue entries_alias =
        st->atom_Symbol_iterator != JS_ATOM_NULL ? JS_DupValue(ctx, entries_fn) : JS_UNDEFINED;
    if (JS_DefinePropertyValueStr(ctx, proto, "entries", entries_fn,
                                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0) {
        JS_FreeValue(ctx, entries_alias);
        JS_FreeValue(ctx, ctor);
        return JS_EXCEPTION;
    }
    if (st->atom_Symbol_iterator != JS_ATOM_NULL &&
        JS_DefinePropertyValue(ctx, proto, st->atom_Symbol_iterator, entries_alias,
                               JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0) {
        JS_FreeValue(ctx, ctor);
        return JS_EXCEPTION;
    }
    JSValue keys_fn =
        JS_NewCFunctionMagic(ctx, js_headers_create_iter, "keys", 0, JS_CFUNC_generic_magic, 1);
    if (JS_IsException(keys_fn) ||
        JS_DefinePropertyValueStr(ctx, proto, "keys", keys_fn,
                                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0) {
        JS_FreeValue(ctx, ctor);
        return JS_EXCEPTION;
    }
    JSValue values_fn =
        JS_NewCFunctionMagic(ctx, js_headers_create_iter, "values", 0, JS_CFUNC_generic_magic, 2);
    if (JS_IsException(values_fn) ||
        JS_DefinePropertyValueStr(ctx, proto, "values", values_fn,
                                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0) {
        JS_FreeValue(ctx, ctor);
        return JS_EXCEPTION;
    }
    return ctor;
}

JSValue js_workerlet_bag_create(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    HeaderBagData* bag = HeaderBagData::create();
    if (argc >= 2 && JS_IsString(argv[0]) && JS_IsString(argv[1])) {
        size_t klen = 0;
        const char* kptr = JS_ToCStringLen(ctx, &klen, argv[0]);
        size_t vlen = 0;
        const char* vptr = kptr ? JS_ToCStringLen(ctx, &vlen, argv[1]) : nullptr;
        if (!kptr || !vptr) {
            if (vptr)
                JS_FreeCString(ctx, vptr);
            if (kptr)
                JS_FreeCString(ctx, kptr);
            bag->release();
            return JS_EXCEPTION;
        }
        bag->set_normalized(HeaderSlice(kptr, klen), HeaderSlice(vptr, vlen), false);
        JS_FreeCString(ctx, vptr);
        JS_FreeCString(ctx, kptr);
    }
    return wrap_bag_as_object(ctx, bag);
}

JSValue js_workerlet_bag_clone(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1) {
        return JS_UNDEFINED;
    }
    const HeaderBagData* src = get_any_bag_mutable(ctx, argv[0]);
    if (src == nullptr) {
        return JS_UNDEFINED;
    }
    return wrap_bag_as_object(ctx, src->clone());
}

JSValue js_workerlet_bag_copy_into(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 2) {
        return JS_FALSE;
    }
    HeaderBagData* dst = get_any_bag_mutable(ctx, argv[0]);
    const HeaderBagData* src = get_any_bag_mutable(ctx, argv[1]);
    if (dst == nullptr || src == nullptr) {
        return JS_FALSE;
    }
    if (dst->guard == HeaderGuard::kRequestNoCors) {
        dst->entries.clear();
        dst->arena.clear();
        dst->live_bytes = 0;
        dst->index.clear();
        dst->cookies.clear();
        dst->has_non_ascii_key = false;
        for (size_t i = 0; i < src->entries.size(); ++i) {
            const HeaderSlice k = src->key_view(src->entries[i]);
            const HeaderSlice v = src->val_view(src->entries[i]);
            if (allow_guarded_mutation(dst, k, v, false)) {
                dst->set_normalized(k, v, false);
            }
        }
        ++dst->version;
        return JS_TRUE;
    }
    dst->entries = src->entries;
    dst->arena = src->arena;
    dst->live_bytes = src->live_bytes;
    dst->index = src->index;
    dst->cookies = src->cookies;
    dst->has_non_ascii_key = src->has_non_ascii_key;
    ++dst->version;
    return JS_TRUE;
}

JSValue js_workerlet_bag_wrap_headers(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1) {
        return JS_UNDEFINED;
    }
    HeaderBagData* bag = get_any_bag_mutable(ctx, argv[0]);
    if (bag == nullptr) {
        return JS_UNDEFINED;
    }
    bag->retain();
    FetchContextState* st = fetch_detail::get_fetch_state(ctx);
    if (st != nullptr && JS_IsObject(st->headers_proto)) {
        return wrap_bag_as_headers(ctx, bag, st->headers_proto);
    }
    const RuntimeClassIds ids = fetch_detail::ensure_runtime_classes(ctx);
    JSValue proto = JS_GetClassProto(ctx, ids.headers_id);
    JSValue obj = wrap_bag_as_headers(ctx, bag, proto);
    JS_FreeValue(ctx, proto);
    return obj;
}

JSValue js_workerlet_bag_is_owned(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1) {
        return JS_FALSE;
    }
    return JS_NewBool(ctx, get_headers_mutable(ctx, argv[0]) != nullptr);
}

JSValue js_workerlet_bag_can_fast_copy(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1 || get_headers_mutable(ctx, argv[0]) == nullptr) {
        return JS_FALSE;
    }
    FetchContextState* st = fetch_detail::get_fetch_state(ctx);
    return JS_NewBool(ctx, can_fast_copy_headers(ctx, st, argv[0]));
}

JSValue js_workerlet_bag_init_plain_record(JSContext* ctx, JSValueConst, int argc,
                                           JSValueConst* argv) {
    if (argc < 2) {
        return JS_FALSE;
    }
    HeaderBagData* bag = get_any_bag_mutable(ctx, argv[0]);
    if (bag == nullptr || !JS_IsObject(argv[1])) {
        return JS_FALSE;
    }
    FetchContextState* st = fetch_detail::get_fetch_state(ctx);
    const int res = fetch_detail::try_init_from_plain_record(ctx, st, bag, argv[1]);
    if (res < 0) {
        return JS_EXCEPTION;
    }
    return JS_NewBool(ctx, res == 1);
}

JSValue js_workerlet_bag_get(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 2) {
        return JS_NULL;
    }
    const HeaderBagData* bag = get_any_bag_mutable(ctx, argv[0]);
    if (bag == nullptr) {
        return JS_NULL;
    }
    size_t len = 0;
    const char* ptr = JS_ToCStringLen(ctx, &len, argv[1]);
    if (ptr == nullptr) {
        return JS_EXCEPTION;
    }
    HeaderSlice found;
    const bool hit = bag->get(ptr, len, &found);
    JS_FreeCString(ctx, ptr);
    return hit ? JS_NewStringLen(ctx, found.data(), found.size()) : JS_NULL;
}

JSValue js_workerlet_bag_has(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 2) {
        return JS_FALSE;
    }
    const HeaderBagData* bag = get_any_bag_mutable(ctx, argv[0]);
    if (bag == nullptr) {
        return JS_FALSE;
    }
    size_t len = 0;
    const char* ptr = JS_ToCStringLen(ctx, &len, argv[1]);
    if (ptr == nullptr) {
        return JS_EXCEPTION;
    }
    const bool present = bag->has(ptr, len);
    JS_FreeCString(ctx, ptr);
    return JS_NewBool(ctx, present);
}

JSValue js_workerlet_bag_set_or_append_raw(JSContext* ctx, JSValueConst, int argc,
                                           JSValueConst* argv, bool is_append) {
    if (argc < 3) {
        return JS_UNDEFINED;
    }
    HeaderBagData* bag = get_any_bag_mutable(ctx, argv[0]);
    if (bag == nullptr) {
        return JS_UNDEFINED;
    }
    size_t klen = 0;
    const char* kptr = JS_ToCStringLen(ctx, &klen, argv[1]);
    size_t vlen = 0;
    const char* vptr = kptr ? JS_ToCStringLen(ctx, &vlen, argv[2]) : nullptr;
    if (!kptr || !vptr) {
        if (vptr)
            JS_FreeCString(ctx, vptr);
        if (kptr)
            JS_FreeCString(ctx, kptr);
        return JS_EXCEPTION;
    }
    bool non_ascii_key = false;
    for (size_t i = 0; i < klen; ++i) {
        if (static_cast<uint8_t>(kptr[i]) >= 128u) {
            non_ascii_key = true;
            break;
        }
    }
    const HeaderSlice kview(kptr, klen);
    const HeaderSlice vview(vptr, vlen);
    if (allow_guarded_mutation(bag, kview, vview, is_append)) {
        if (is_append) {
            bag->append_normalized(kview, vview, non_ascii_key);
        } else {
            bag->set_normalized(kview, vview, non_ascii_key);
        }
    }
    JS_FreeCString(ctx, vptr);
    JS_FreeCString(ctx, kptr);
    return JS_UNDEFINED;
}

JSValue js_workerlet_bag_set_raw(JSContext* ctx, JSValueConst this_val, int argc,
                                 JSValueConst* argv) {
    return js_workerlet_bag_set_or_append_raw(ctx, this_val, argc, argv, false);
}

JSValue js_workerlet_bag_append_raw(JSContext* ctx, JSValueConst this_val, int argc,
                                    JSValueConst* argv) {
    return js_workerlet_bag_set_or_append_raw(ctx, this_val, argc, argv, true);
}

JSValue js_workerlet_bag_mark_immutable(JSContext* ctx, JSValueConst, int argc,
                                        JSValueConst* argv) {
    if (argc >= 1) {
        if (HeaderBagData* bag = get_any_bag_mutable(ctx, argv[0])) {
            bag->set_guard(HeaderGuard::kImmutable);
        }
    }
    return JS_UNDEFINED;
}

JSValue js_workerlet_bag_set_guard(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc >= 2) {
        if (HeaderBagData* bag = get_any_bag_mutable(ctx, argv[0])) {
            int32_t g = 0;
            if (JS_ToInt32(ctx, &g, argv[1]) < 0) {
                return JS_EXCEPTION;
            }
            if (g >= 0 && g <= 3) {
                bag->set_guard(static_cast<HeaderGuard>(g));
            }
        }
    }
    return JS_UNDEFINED;
}

JSValue js_workerlet_bag_is_immutable(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1) {
        return JS_FALSE;
    }
    const HeaderBagData* bag = get_any_bag_mutable(ctx, argv[0]);
    return JS_NewBool(ctx, bag != nullptr && bag->is_immutable());
}

JSValue js_workerlet_bag_has_content_length(JSContext* ctx, JSValueConst, int argc,
                                            JSValueConst* argv) {
    if (argc < 1) {
        return JS_FALSE;
    }
    const HeaderBagData* bag = get_any_bag_mutable(ctx, argv[0]);
    return JS_NewBool(ctx, bag != nullptr && bag->has_content_length());
}

// Returns sorted `[displayKey, value]` array matching Headers iteration order.
JSValue js_workerlet_bag_sorted_entries(JSContext* ctx, JSValueConst, int argc,
                                        JSValueConst* argv) {
    if (argc < 1) {
        return JS_ThrowTypeError(ctx, "%s", kHeaderInvocationMessage);
    }
    const HeaderBagData* bag = get_any_bag_mutable(ctx, argv[0]);
    if (bag == nullptr) {
        return JS_ThrowTypeError(ctx, "%s", kHeaderInvocationMessage);
    }
    JSValue out = JS_NewArray(ctx);
    if (JS_IsException(out)) {
        return out;
    }
    if (bag->entries.empty()) {
        return out;
    }
    std::vector<size_t> order(bag->entries.size());
    for (size_t i = 0; i < order.size(); ++i) {
        order[i] = i;
    }
    std::sort(order.begin(), order.end(), [bag](size_t a, size_t b) {
        return bag->key_view(bag->entries[a]) < bag->key_view(bag->entries[b]);
    });
    JSValueConst display_fn = JS_UNDEFINED;
    if (bag->has_non_ascii_key) {
        if (FetchContextState* st = fetch_detail::get_fetch_state(ctx)) {
            display_fn = st->helper_display_key;
        }
    }
    uint32_t out_idx = 0;
    for (size_t k = 0; k < order.size(); ++k) {
        const HeaderBagData::Entry& e = bag->entries[order[k]];
        const HeaderSlice key = bag->key_view(e);
        if (key == "set-cookie") {
            for (size_t c = 0; c < bag->cookies.size(); ++c) {
                JSValue k_js = JS_NewStringLen(ctx, "set-cookie", 10);
                JSValue v_js = JS_NewStringLen(ctx, bag->cookies[c].data(), bag->cookies[c].size());
                if (JS_IsException(k_js) || JS_IsException(v_js)) {
                    JS_FreeValue(ctx, k_js);
                    JS_FreeValue(ctx, v_js);
                    JS_FreeValue(ctx, out);
                    return JS_EXCEPTION;
                }
                JSValue pair_vals[2] = {k_js, v_js};
                JSValue pair = JS_NewArrayFrom(ctx, 2, pair_vals);
                if (JS_IsException(pair) ||
                    JS_DefinePropertyValueUint32(ctx, out, out_idx++, pair, JS_PROP_C_W_E) < 0) {
                    JS_FreeValue(ctx, out);
                    return JS_EXCEPTION;
                }
            }
            continue;
        }
        JSValue key_js = JS_NewStringLen(ctx, key.data(), key.size());
        if (JS_IsException(key_js)) {
            JS_FreeValue(ctx, out);
            return JS_EXCEPTION;
        }
        if (bag->has_non_ascii_key && JS_IsFunction(ctx, display_fn)) {
            JSValue displayed = JS_Call(ctx, display_fn, JS_UNDEFINED, 1, &key_js);
            JS_FreeValue(ctx, key_js);
            if (JS_IsException(displayed)) {
                JS_FreeValue(ctx, out);
                return JS_EXCEPTION;
            }
            key_js = displayed;
        }
        const HeaderSlice val = bag->val_view(e);
        JSValue val_js = JS_NewStringLen(ctx, val.data(), val.size());
        if (JS_IsException(val_js)) {
            JS_FreeValue(ctx, key_js);
            JS_FreeValue(ctx, out);
            return JS_EXCEPTION;
        }
        JSValue pair_vals[2] = {key_js, val_js};
        JSValue pair = JS_NewArrayFrom(ctx, 2, pair_vals);
        if (JS_IsException(pair) ||
            JS_DefinePropertyValueUint32(ctx, out, out_idx++, pair, JS_PROP_C_W_E) < 0) {
            JS_FreeValue(ctx, out);
            return JS_EXCEPTION;
        }
    }
    return out;
}

// Insertion-order `[[name, value], ...]` with `set-cookie` entries emitted last.
JSValue js_workerlet_bag_bridge_pairs(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1) {
        return JS_NewArray(ctx);
    }
    const HeaderBagData* bag = get_any_bag_mutable(ctx, argv[0]);
    if (bag == nullptr) {
        return JS_NULL;
    }
    return fetch_detail::build_bridge_pairs(ctx, bag);
}

// Builds a Headers object directly from flat `[name, value, ...]` incoming pairs
// or wraps an already-built native RuntimeHeaderBag with zero copy.
// If `canonical == true`, skips validation/lowercasing.
JSValue js_workerlet_headers_from_pairs(JSContext* ctx, JSValueConst, int argc,
                                        JSValueConst* argv) {
    if (argc < 1) {
        return fetch_detail::headers_from_pairs_impl(ctx, JS_UNDEFINED, false);
    }
    const bool canonical = argc >= 2 && JS_ToBool(ctx, argv[1]) > 0;
    return fetch_detail::headers_from_pairs_impl(ctx, argv[0], canonical);
}

// Fast ASCII normalize helpers for standalone callers (e.g. Response.redirect, JS slow paths).
JSValue js_workerlet_normalize_header_name(JSContext* ctx, JSValueConst, int argc,
                                           JSValueConst* argv) {
    if (argc < 1 || !JS_IsString(argv[0])) {
        return JS_NULL;
    }
    size_t len = 0;
    const char* ptr = JS_ToCStringLen(ctx, &len, argv[0]);
    if (ptr == nullptr) {
        return JS_EXCEPTION;
    }
    std::string lowered;
    const AsciiScanStatus st = scan_ascii_header_name(ptr, len, &lowered);
    JS_FreeCString(ctx, ptr);
    if (st == AsciiScanStatus::kOkUnchanged) {
        return JS_DupValue(ctx, argv[0]);
    }
    if (st == AsciiScanStatus::kOkModified) {
        return JS_NewStringLen(ctx, lowered.data(), lowered.size());
    }
    return st == AsciiScanStatus::kInvalid ? JS_FALSE : JS_NULL;
}

JSValue js_workerlet_normalize_header_value(JSContext* ctx, JSValueConst, int argc,
                                            JSValueConst* argv) {
    if (argc < 1 || !JS_IsString(argv[0])) {
        return JS_NULL;
    }
    size_t len = 0;
    const char* ptr = JS_ToCStringLen(ctx, &len, argv[0]);
    if (ptr == nullptr) {
        return JS_EXCEPTION;
    }
    size_t start = 0;
    size_t end = 0;
    const AsciiScanStatus st = scan_ascii_header_value(ptr, len, &start, &end);
    if (st == AsciiScanStatus::kOkUnchanged) {
        JS_FreeCString(ctx, ptr);
        return JS_DupValue(ctx, argv[0]);
    }
    if (st == AsciiScanStatus::kOkModified) {
        JSValue out = JS_NewStringLen(ctx, ptr + start, end - start);
        JS_FreeCString(ctx, ptr);
        return out;
    }
    JS_FreeCString(ctx, ptr);
    return st == AsciiScanStatus::kInvalid ? JS_FALSE : JS_NULL;
}

} // namespace

namespace fetch_detail {

bool lookup_runtime_ids(JSRuntime* rt, RuntimeClassIds* out) {
    if (g_tls_runtime_cache.rt == rt && g_tls_runtime_cache.ids.headers_id != 0) {
        *out = g_tls_runtime_cache.ids;
        return true;
    }
    std::lock_guard<std::mutex> lock(g_runtime_ids_mutex);
    std::unordered_map<JSRuntime*, RuntimeEntry>::const_iterator it = g_runtime_ids.find(rt);
    if (it == g_runtime_ids.end()) {
        return false;
    }
    g_tls_runtime_cache.rt = rt;
    g_tls_runtime_cache.ids = it->second.ids;
    *out = it->second.ids;
    return true;
}

RuntimeClassIds ensure_runtime_classes(JSContext* ctx) {
    JSRuntime* rt = JS_GetRuntime(ctx);
    RuntimeClassIds ids;
    if (lookup_runtime_ids(rt, &ids)) {
        return ids;
    }
    JS_NewClassID(rt, &ids.headers_id);
    JS_NewClassID(rt, &ids.headers_iter_id);
    JS_NewClassID(rt, &ids.bag_id);
    JS_NewClassID(rt, &ids.helpers_id);
    JS_NewClassID(rt, &ids.request_id);
    JS_NewClassID(rt, &ids.response_id);
    JS_NewClassID(rt, &ids.fast_stream_id);
    JS_NewClassID(rt, &ids.fast_ctrl_id);
    JS_NewClassID(rt, &ids.url_id);
    JS_NewClassID(rt, &ids.urlsp_id);
    JS_NewClassID(rt, &ids.urlsp_iter_id);
    JS_NewClass(rt, ids.headers_id, &kHeadersClassDef);
    JS_NewClass(rt, ids.headers_iter_id, &kHeadersIterClassDef);
    JS_NewClass(rt, ids.bag_id, &kHeaderBagClassDef);
    JS_NewClass(rt, ids.helpers_id, &kHeadersHelpersClassDef);
    JS_NewClass(rt, ids.request_id, &kRequestClassDef);
    JS_NewClass(rt, ids.response_id, &kResponseClassDef);
    JS_NewClass(rt, ids.fast_stream_id, &kFastStreamClassDef);
    JS_NewClass(rt, ids.fast_ctrl_id, &kFastCtrlClassDef);
    JS_NewClass(rt, ids.url_id, &kUrlClassDef);
    JS_NewClass(rt, ids.urlsp_id, &kUrlspClassDef);
    JS_NewClass(rt, ids.urlsp_iter_id, &kUrlspIterClassDef);
    {
        std::lock_guard<std::mutex> lock(g_runtime_ids_mutex);
        RuntimeEntry entry;
        entry.ids = ids;
        entry.context_count = 0;
        g_runtime_ids[rt] = entry;
    }
    g_tls_runtime_cache.rt = rt;
    g_tls_runtime_cache.ids = ids;
    return ids;
}

FetchContextState* get_fetch_state(JSContext* ctx) {
    RuntimeClassIds ids;
    if (!lookup_runtime_ids(JS_GetRuntime(ctx), &ids)) {
        return nullptr;
    }
    JSValue holder = JS_GetClassProto(ctx, ids.helpers_id);
    FetchContextState* st =
        JS_IsObject(holder) ? static_cast<FetchContextState*>(JS_GetOpaque(holder, ids.helpers_id))
                            : nullptr;
    JS_FreeValue(ctx, holder);
    return st;
}

FetchContextState* ensure_fetch_state(JSContext* ctx) {
    const RuntimeClassIds ids = ensure_runtime_classes(ctx);
    JSValue existing = JS_GetClassProto(ctx, ids.helpers_id);
    if (JS_IsObject(existing)) {
        FetchContextState* st =
            static_cast<FetchContextState*>(JS_GetOpaque(existing, ids.helpers_id));
        JS_FreeValue(ctx, existing);
        if (st != nullptr) {
            return st;
        }
    } else {
        JS_FreeValue(ctx, existing);
    }
    JSValue holder = JS_NewObjectProtoClass(ctx, JS_NULL, ids.helpers_id);
    if (JS_IsException(holder)) {
        return nullptr;
    }
    FetchContextState* st = new FetchContextState();
    init_fetch_state_atoms_and_strings(ctx, st);
    JS_SetOpaque(holder, st);
    {
        std::lock_guard<std::mutex> lock(g_runtime_ids_mutex);
        std::unordered_map<JSRuntime*, RuntimeEntry>::iterator it =
            g_runtime_ids.find(JS_GetRuntime(ctx));
        if (it != g_runtime_ids.end()) {
            ++it->second.context_count;
        }
    }
    JS_SetClassProto(ctx, ids.helpers_id, holder);
    return st;
}

void free_prop_desc(JSContext* ctx, const JSPropertyDescriptor& desc) {
    if ((desc.flags & JS_PROP_GETSET) != 0) {
        JS_FreeValue(ctx, desc.getter);
        JS_FreeValue(ctx, desc.setter);
    } else {
        JS_FreeValue(ctx, desc.value);
    }
}

HeaderBagData* get_headers_mutable(JSContext* ctx, JSValueConst val) {
    if (!JS_IsObject(val)) {
        return nullptr;
    }
    RuntimeClassIds ids;
    if (!lookup_runtime_ids(JS_GetRuntime(ctx), &ids)) {
        return nullptr;
    }
    return static_cast<HeaderBagData*>(JS_GetOpaque(val, ids.headers_id));
}

bool can_fast_copy_headers(JSContext* ctx, FetchContextState* st, JSValueConst init) {
    if (st == nullptr || st->atom_Symbol_iterator == JS_ATOM_NULL ||
        st->atom_next == JS_ATOM_NULL || !JS_IsObject(st->headers_proto) ||
        !JS_IsObject(st->headers_entries_fn) || !JS_IsObject(st->headers_iter_proto[0]) ||
        !JS_IsObject(st->headers_iter_next_fn)) {
        return false;
    }
    JSValue init_proto = JS_GetPrototype(ctx, init);
    if (JS_IsException(init_proto)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        return false;
    }
    const bool same_proto = JS_IsObject(init_proto) &&
                            JS_VALUE_GET_PTR(init_proto) == JS_VALUE_GET_PTR(st->headers_proto);
    JS_FreeValue(ctx, init_proto);
    if (!same_proto) {
        return false;
    }
    JSPropertyDescriptor desc;
    const int own_iter = JS_GetOwnProperty(ctx, &desc, init, st->atom_Symbol_iterator);
    if (own_iter != 0) {
        if (own_iter == 1) {
            free_prop_desc(ctx, desc);
        }
        return false;
    }
    const int proto_iter =
        JS_GetOwnProperty(ctx, &desc, st->headers_proto, st->atom_Symbol_iterator);
    if (proto_iter != 1) {
        return false;
    }
    const bool default_iter =
        (desc.flags & JS_PROP_GETSET) == 0 && JS_IsObject(desc.value) &&
        JS_VALUE_GET_PTR(desc.value) == JS_VALUE_GET_PTR(st->headers_entries_fn);
    free_prop_desc(ctx, desc);
    if (!default_iter) {
        return false;
    }
    const int next_prop = JS_GetOwnProperty(ctx, &desc, st->headers_iter_proto[0], st->atom_next);
    if (next_prop != 1) {
        return false;
    }
    const bool default_next =
        (desc.flags & JS_PROP_GETSET) == 0 && JS_IsObject(desc.value) &&
        JS_VALUE_GET_PTR(desc.value) == JS_VALUE_GET_PTR(st->headers_iter_next_fn);
    free_prop_desc(ctx, desc);
    return default_next;
}

HeaderBagData* get_any_bag_mutable(JSContext* ctx, JSValueConst val) {
    if (!JS_IsObject(val)) {
        return nullptr;
    }
    RuntimeClassIds ids;
    if (!lookup_runtime_ids(JS_GetRuntime(ctx), &ids)) {
        return nullptr;
    }
    if (void* p = JS_GetOpaque(val, ids.headers_id)) {
        return static_cast<HeaderBagData*>(p);
    }
    if (void* p = JS_GetOpaque(val, ids.bag_id)) {
        return static_cast<HeaderBagData*>(p);
    }
    return nullptr;
}

JSValue wrap_bag_as_object(JSContext* ctx, HeaderBagData* bag) {
    const RuntimeClassIds ids = ensure_runtime_classes(ctx);
    JSValue obj = JS_NewObjectProtoClass(ctx, JS_NULL, ids.bag_id);
    if (JS_IsException(obj)) {
        bag->release();
        return obj;
    }
    JS_SetOpaque(obj, bag);
    return obj;
}

JSValue wrap_bag_as_headers(JSContext* ctx, HeaderBagData* bag, JSValueConst proto) {
    const RuntimeClassIds ids = ensure_runtime_classes(ctx);
    JSValue obj = JS_NewObjectProtoClass(ctx, proto, ids.headers_id);
    if (JS_IsException(obj)) {
        bag->release();
        return obj;
    }
    JS_SetOpaque(obj, bag);
    return obj;
}

// Try to initialize `bag` from a plain ASCII record object `{ k: 'v', ... }`
// without invoking any getters or JS callbacks.
// Returns: 1 = succeeded, 0 = bail out cleanly to JS slow path (no mutations),
// -1 = JS exception thrown (invalid header name/value).
int try_init_from_plain_record(JSContext* ctx, FetchContextState* st, HeaderBagData* bag,
                               JSValueConst init, bool bail_on_invalid) {
    if (st == nullptr || JS_IsProxy(init) || JS_IsArray(init) ||
        !JS_IsObject(st->helper_object_proto) || st->atom_Symbol_iterator == JS_ATOM_NULL) {
        return 0;
    }
    JSValue init_proto = JS_GetPrototype(ctx, init);
    if (JS_IsException(init_proto)) {
        return -1;
    }
    const bool is_null_proto = JS_IsNull(init_proto);
    const bool same_proto =
        !is_null_proto && JS_IsObject(init_proto) &&
        JS_VALUE_GET_PTR(st->helper_object_proto) == JS_VALUE_GET_PTR(init_proto);
    JS_FreeValue(ctx, init_proto);
    if (!is_null_proto && !same_proto) {
        return 0;
    }

    JSPropertyDescriptor iter_desc;
    const int own_iter = JS_GetOwnProperty(ctx, &iter_desc, init, st->atom_Symbol_iterator);
    if (own_iter != 0) {
        if (own_iter == 1) {
            free_prop_desc(ctx, iter_desc);
        }
        return own_iter < 0 ? -1 : 0;
    }
    if (same_proto) {
        const int proto_iter =
            JS_GetOwnProperty(ctx, &iter_desc, st->helper_object_proto, st->atom_Symbol_iterator);
        if (proto_iter != 0) {
            if (proto_iter == 1) {
                free_prop_desc(ctx, iter_desc);
            }
            return proto_iter < 0 ? -1 : 0;
        }
    }

    JSPropertyEnum* props = nullptr;
    uint32_t prop_count = 0;
    if (JS_GetOwnPropertyNames(ctx, &props, &prop_count, init,
                               JS_GPN_STRING_MASK | JS_GPN_SYMBOL_MASK | JS_GPN_ENUM_ONLY) < 0) {
        return -1;
    }
    if (prop_count == 0) {
        JS_FreePropertyEnum(ctx, props, prop_count);
        return 1;
    }

    // Phase 1: verify every own enumerable property is a plain string-keyed,
    // string-valued data property (no enumerable Symbols, getters, or coercions).
    static constexpr uint32_t kInlineValuesCap = 16;
    JSValue inline_values[kInlineValuesCap];
    std::vector<JSValue> overflow_values;
    JSValue* values_ptr = inline_values;
    if (prop_count > kInlineValuesCap) {
        overflow_values.resize(prop_count, JS_UNDEFINED);
        values_ptr = overflow_values.data();
    }
    uint32_t collected = 0;
    for (uint32_t i = 0; i < prop_count; ++i) {
        JSValue key_val = JS_AtomToValue(ctx, props[i].atom);
        const bool is_str_key = !JS_IsException(key_val) && JS_IsString(key_val);
        JS_FreeValue(ctx, key_val);
        if (!is_str_key) {
            for (uint32_t k = 0; k < collected; ++k) {
                JS_FreeValue(ctx, values_ptr[k]);
            }
            JS_FreePropertyEnum(ctx, props, prop_count);
            return 0;
        }
        JSPropertyDescriptor desc;
        const int ret = JS_GetOwnProperty(ctx, &desc, init, props[i].atom);
        if (ret != 1 || (desc.flags & JS_PROP_GETSET) != 0 || !JS_IsString(desc.value)) {
            if (ret == 1) {
                free_prop_desc(ctx, desc);
            }
            for (uint32_t k = 0; k < collected; ++k) {
                JS_FreeValue(ctx, values_ptr[k]);
            }
            JS_FreePropertyEnum(ctx, props, prop_count);
            return ret < 0 ? -1 : 0;
        }
        values_ptr[collected++] = desc.value;
    }

    // Phase 2: validate & normalize every (value, name) pair in exact WebIDL order.
    std::string norm_name;
    std::string norm_val;
    int status = 1;
    for (uint32_t i = 0; i < prop_count; ++i) {
        size_t vlen = 0;
        const char* vptr = JS_ToCStringLen(ctx, &vlen, values_ptr[i]);
        if (vptr == nullptr) {
            status = -1;
            break;
        }
        size_t vstart = 0;
        size_t vend = 0;
        const AsciiScanStatus vst = scan_ascii_header_value(vptr, vlen, &vstart, &vend);
        HeaderSlice val_view;
        bool free_vptr = true;
        if (vst == AsciiScanStatus::kNonAscii) {
            JS_FreeCString(ctx, vptr);
            free_vptr = false;
            if (bag->entries.empty()) {
                status = 0;
                break;
            }
            if (!normalize_header_value_to_std(ctx, values_ptr[i], &norm_val)) {
                status = -1;
                break;
            }
            val_view = norm_val;
        } else if (vst == AsciiScanStatus::kInvalid) {
            JS_FreeCString(ctx, vptr);
            if (bail_on_invalid) {
                status = 0;
            } else {
                JS_ThrowTypeError(ctx, "Invalid header value.");
                status = -1;
            }
            break;
        } else {
            val_view = HeaderSlice(vptr + vstart, vend - vstart);
        }

        JSValue key_str = JS_AtomToString(ctx, props[i].atom);
        if (JS_IsException(key_str)) {
            if (free_vptr) {
                JS_FreeCString(ctx, vptr);
            }
            status = -1;
            break;
        }
        size_t klen = 0;
        const char* kptr = JS_ToCStringLen(ctx, &klen, key_str);
        if (kptr == nullptr) {
            JS_FreeValue(ctx, key_str);
            if (free_vptr) {
                JS_FreeCString(ctx, vptr);
            }
            status = -1;
            break;
        }
        char stack_key[128];
        bool has_upper = false;
        bool invalid = (klen == 0);
        for (size_t j = 0; !invalid && j < klen; ++j) {
            const uint8_t c = static_cast<uint8_t>(kptr[j]);
            if (c >= 128u) {
                invalid = true;
                break;
            }
            const uint8_t cls = kHeaderNameTable[c];
            if (cls == 0u) {
                invalid = true;
                break;
            }
            if (cls == 2u) {
                has_upper = true;
            }
        }
        if (invalid) {
            JS_FreeCString(ctx, kptr);
            JS_FreeValue(ctx, key_str);
            if (free_vptr) {
                JS_FreeCString(ctx, vptr);
            }
            if (bail_on_invalid) {
                status = 0;
            } else {
                JS_ThrowTypeError(ctx, "Invalid header name.");
                status = -1;
            }
            break;
        }
        if (!has_upper || klen <= sizeof(stack_key)) {
            const char* kdata = kptr;
            if (has_upper) {
                for (size_t j = 0; j < klen; ++j) {
                    const uint8_t c = static_cast<uint8_t>(kptr[j]);
                    stack_key[j] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32u) : kptr[j];
                }
                kdata = stack_key;
            }
            bag->append_normalized(HeaderSlice(kdata, klen), val_view, false);
            JS_FreeCString(ctx, kptr);
            JS_FreeValue(ctx, key_str);
            if (free_vptr) {
                JS_FreeCString(ctx, vptr);
            }
            continue;
        }
        JS_FreeCString(ctx, kptr);
        bool non_ascii_key = false;
        const bool ok_name = normalize_header_name_to_std(ctx, key_str, &norm_name, &non_ascii_key);
        JS_FreeValue(ctx, key_str);
        if (!ok_name) {
            if (free_vptr) {
                JS_FreeCString(ctx, vptr);
            }
            status = -1;
            break;
        }
        bag->append_normalized(norm_name, val_view, non_ascii_key);
        if (free_vptr) {
            JS_FreeCString(ctx, vptr);
        }
    }

    for (uint32_t k = 0; k < collected; ++k) {
        JS_FreeValue(ctx, values_ptr[k]);
    }
    JS_FreePropertyEnum(ctx, props, prop_count);
    return status;
}

JSValue build_bridge_pairs(JSContext* ctx, const HeaderBagData* bag) {
    JSValue out = JS_NewArray(ctx);
    if (JS_IsException(out) || bag == nullptr) {
        return out;
    }
    uint32_t out_idx = 0;
    for (size_t i = 0; i < bag->entries.size(); ++i) {
        const HeaderBagData::Entry& e = bag->entries[i];
        const HeaderSlice key = bag->key_view(e);
        if (key == "set-cookie") {
            continue;
        }
        const HeaderSlice val = bag->val_view(e);
        JSValue k_js = JS_NewStringLen(ctx, key.data(), key.size());
        JSValue v_js = JS_NewStringLen(ctx, val.data(), val.size());
        if (JS_IsException(k_js) || JS_IsException(v_js)) {
            JS_FreeValue(ctx, k_js);
            JS_FreeValue(ctx, v_js);
            JS_FreeValue(ctx, out);
            return JS_EXCEPTION;
        }
        JSValue pair_vals[2] = {k_js, v_js};
        JSValue pair = JS_NewArrayFrom(ctx, 2, pair_vals);
        if (JS_IsException(pair) ||
            JS_DefinePropertyValueUint32(ctx, out, out_idx++, pair, JS_PROP_C_W_E) < 0) {
            JS_FreeValue(ctx, out);
            return JS_EXCEPTION;
        }
    }
    for (size_t c = 0; c < bag->cookies.size(); ++c) {
        JSValue k_js = JS_NewStringLen(ctx, "set-cookie", 10);
        JSValue v_js = JS_NewStringLen(ctx, bag->cookies[c].data(), bag->cookies[c].size());
        if (JS_IsException(k_js) || JS_IsException(v_js)) {
            JS_FreeValue(ctx, k_js);
            JS_FreeValue(ctx, v_js);
            JS_FreeValue(ctx, out);
            return JS_EXCEPTION;
        }
        JSValue pair_vals[2] = {k_js, v_js};
        JSValue pair = JS_NewArrayFrom(ctx, 2, pair_vals);
        if (JS_IsException(pair) ||
            JS_DefinePropertyValueUint32(ctx, out, out_idx++, pair, JS_PROP_C_W_E) < 0) {
            JS_FreeValue(ctx, out);
            return JS_EXCEPTION;
        }
    }
    return out;
}

JSValue headers_from_pairs_impl(JSContext* ctx, JSValueConst raw_pairs, bool canonical) {
    const RuntimeClassIds ids = ensure_runtime_classes(ctx);
    FetchContextState* st = get_fetch_state(ctx);
    auto wrap_hdr = [ctx, st, ids](HeaderBagData* bag) -> JSValue {
        if (st != nullptr && JS_IsObject(st->headers_proto)) {
            return wrap_bag_as_headers(ctx, bag, st->headers_proto);
        }
        JSValue proto = JS_GetClassProto(ctx, ids.headers_id);
        JSValue obj = wrap_bag_as_headers(ctx, bag, proto);
        JS_FreeValue(ctx, proto);
        return obj;
    };
    if (!JS_IsUndefined(raw_pairs) && !JS_IsNull(raw_pairs)) {
        if (HeaderBagData* existing = get_any_bag_mutable(ctx, raw_pairs)) {
            existing->retain();
            return wrap_hdr(existing);
        }
    }
    HeaderBagData* bag = HeaderBagData::create();
    JSValue obj = wrap_hdr(bag);
    if (JS_IsException(obj)) {
        return obj;
    }
    if (JS_IsNull(raw_pairs) || JS_IsUndefined(raw_pairs)) {
        return obj;
    }
    uint32_t raw_len = 0;
    JSValue len_val =
        JS_GetProperty(ctx, raw_pairs, st != nullptr ? st->atom_length : JS_ATOM_NULL);
    if (st == nullptr) {
        JS_FreeValue(ctx, len_val);
        len_val = JS_GetPropertyStr(ctx, raw_pairs, "length");
    }
    if (JS_IsException(len_val) || JS_ToUint32(ctx, &raw_len, len_val) < 0) {
        JS_FreeValue(ctx, len_val);
        JS_FreeValue(ctx, obj);
        return JS_EXCEPTION;
    }
    JS_FreeValue(ctx, len_val);
    if (raw_len == 0) {
        return obj;
    }
    bag->entries.reserve(raw_len / 2);
    std::string norm_name;
    std::string norm_val;
    for (uint32_t i = 0; i + 1 < raw_len; i += 2) {
        JSValue raw_k = JS_GetPropertyUint32(ctx, raw_pairs, i);
        if (JS_IsException(raw_k)) {
            JS_FreeValue(ctx, obj);
            return JS_EXCEPTION;
        }
        JSValue raw_v = JS_GetPropertyUint32(ctx, raw_pairs, i + 1);
        if (JS_IsException(raw_v)) {
            JS_FreeValue(ctx, raw_k);
            JS_FreeValue(ctx, obj);
            return JS_EXCEPTION;
        }
        if (canonical && JS_IsString(raw_k) && JS_IsString(raw_v)) {
            size_t klen = 0;
            const char* kptr = JS_ToCStringLen(ctx, &klen, raw_k);
            size_t vlen = 0;
            const char* vptr = kptr ? JS_ToCStringLen(ctx, &vlen, raw_v) : nullptr;
            JS_FreeValue(ctx, raw_v);
            JS_FreeValue(ctx, raw_k);
            if (!kptr || !vptr) {
                if (vptr)
                    JS_FreeCString(ctx, vptr);
                if (kptr)
                    JS_FreeCString(ctx, kptr);
                JS_FreeValue(ctx, obj);
                return JS_EXCEPTION;
            }
            bag->append_normalized(HeaderSlice(kptr, klen), HeaderSlice(vptr, vlen), false);
            JS_FreeCString(ctx, vptr);
            JS_FreeCString(ctx, kptr);
            continue;
        }
        JSValue k_str = JS_UNDEFINED;
        JSValue v_str = JS_UNDEFINED;
        const bool ok_v_coerce = coerce_header_string(ctx, raw_v, &v_str);
        JS_FreeValue(ctx, raw_v);
        if (!ok_v_coerce) {
            JS_FreeValue(ctx, raw_k);
            JS_FreeValue(ctx, obj);
            return JS_EXCEPTION;
        }
        const bool ok_v_norm = normalize_header_value_to_std(ctx, v_str, &norm_val);
        JS_FreeValue(ctx, v_str);
        if (!ok_v_norm) {
            JS_FreeValue(ctx, raw_k);
            JS_FreeValue(ctx, obj);
            return JS_EXCEPTION;
        }
        const bool ok_k_coerce = coerce_header_string(ctx, raw_k, &k_str);
        JS_FreeValue(ctx, raw_k);
        if (!ok_k_coerce) {
            JS_FreeValue(ctx, obj);
            return JS_EXCEPTION;
        }
        bool non_ascii = false;
        const bool ok_k_norm = normalize_header_name_to_std(ctx, k_str, &norm_name, &non_ascii);
        JS_FreeValue(ctx, k_str);
        if (!ok_k_norm) {
            JS_FreeValue(ctx, obj);
            return JS_EXCEPTION;
        }
        bag->append_normalized(norm_name, norm_val, non_ascii);
    }
    return obj;
}

} // namespace fetch_detail

// --- HeaderBagData methods ---

size_t HeaderBagData::find_index(const char* key, size_t len) const {
    if (!index.empty()) {
        std::string tmp(key, len);
        std::unordered_map<std::string, size_t>::const_iterator it = index.find(tmp);
        return it == index.end() ? kNpos : it->second;
    }
    const char* base = arena.data();
    for (size_t i = 0; i < entries.size(); ++i) {
        if (entries[i].key_len == len && std::memcmp(base + entries[i].key_off, key, len) == 0) {
            return i;
        }
    }
    return kNpos;
}

bool HeaderBagData::get(const char* key, size_t len, HeaderSlice* out) const {
    const size_t idx = find_index(key, len);
    if (idx == kNpos) {
        return false;
    }
    if (out != nullptr) {
        *out = val_view(entries[idx]);
    }
    return true;
}

bool HeaderBagData::has(const char* key, size_t len) const { return find_index(key, len) != kNpos; }

bool HeaderBagData::has_content_length() const {
    static constexpr size_t kClLen = 14;
    const char* base = arena.data();
    for (size_t i = 0; i < entries.size(); ++i) {
        if (entries[i].key_len == kClLen &&
            std::memcmp(base + entries[i].key_off, "content-length", kClLen) == 0) {
            return true;
        }
    }
    return false;
}

void HeaderBagData::promote_index_if_needed() {
    if (index.empty() && entries.size() >= kIndexPromoteThreshold) {
        rebuild_index();
    }
}

void HeaderBagData::rebuild_index() {
    index.clear();
    index.reserve(entries.size() * 2);
    for (size_t i = 0; i < entries.size(); ++i) {
        const HeaderSlice k = key_view(entries[i]);
        index[std::string(k.data(), k.size())] = i;
    }
}

void HeaderBagData::compact_arena_if_needed() {
    if (arena.size() <= 4096 || live_bytes * 2 >= arena.size()) {
        return;
    }
    std::string compacted;
    compacted.reserve(live_bytes);
    for (size_t i = 0; i < entries.size(); ++i) {
        Entry& e = entries[i];
        const uint32_t new_koff = static_cast<uint32_t>(compacted.size());
        compacted.append(arena.data() + e.key_off, e.key_len);
        const uint32_t new_voff = static_cast<uint32_t>(compacted.size());
        compacted.append(arena.data() + e.val_off, e.val_len);
        e.key_off = new_koff;
        e.val_off = new_voff;
    }
    arena.swap(compacted);
}

namespace {
inline bool ptr_in_string(const std::string& s, const char* p) noexcept {
    if (s.empty() || p == nullptr) {
        return false;
    }
    const uintptr_t addr = reinterpret_cast<uintptr_t>(p);
    const uintptr_t base = reinterpret_cast<uintptr_t>(s.data());
    return addr >= base && addr < base + s.size();
}
} // namespace

void HeaderBagData::append_normalized(HeaderSlice key, HeaderSlice value, bool non_ascii_key) {
    ++version;
    std::string key_copy;
    std::string val_copy;
    if (ptr_in_string(arena, key.data())) {
        key_copy.assign(key.data(), key.size());
        key = key_copy;
    }
    if (ptr_in_string(arena, value.data())) {
        val_copy.assign(value.data(), value.size());
        value = val_copy;
    }
    if (non_ascii_key) {
        has_non_ascii_key = true;
    }
    if (key == "set-cookie") {
        cookies.emplace_back(value.data(), value.size());
    }
    const size_t idx = find_index(key);
    if (idx != kNpos) {
        const uint32_t old_off = entries[idx].val_off;
        const uint32_t old_len = entries[idx].val_len;
        if (static_cast<size_t>(old_off) + static_cast<size_t>(old_len) == arena.size()) {
            arena.append(", ", 2);
            if (!value.empty()) {
                arena.append(value.data(), value.size());
            }
            entries[idx].val_len =
                static_cast<uint32_t>(static_cast<size_t>(old_len) + 2 + value.size());
            live_bytes += 2 + value.size();
            return;
        }
        const size_t new_off = arena.size();
        const size_t new_len = static_cast<size_t>(old_len) + 2 + value.size();
        arena.resize(new_off + new_len);
        if (old_len != 0) {
            std::memcpy(&arena[new_off], &arena[old_off], old_len);
        }
        arena[new_off + old_len] = ',';
        arena[new_off + old_len + 1] = ' ';
        if (!value.empty()) {
            std::memcpy(&arena[new_off + old_len + 2], value.data(), value.size());
        }
        entries[idx].val_off = static_cast<uint32_t>(new_off);
        entries[idx].val_len = static_cast<uint32_t>(new_len);
        live_bytes += 2 + value.size();
        compact_arena_if_needed();
        return;
    }
    const uint32_t key_off = static_cast<uint32_t>(arena.size());
    arena.append(key.data(), key.size());
    const uint32_t val_off = static_cast<uint32_t>(arena.size());
    arena.append(value.data(), value.size());
    const size_t new_idx = entries.size();
    entries.push_back(Entry{key_off, static_cast<uint32_t>(key.size()), val_off,
                            static_cast<uint32_t>(value.size())});
    live_bytes += key.size() + value.size();
    if (!index.empty()) {
        index[std::string(key.data(), key.size())] = new_idx;
    } else {
        promote_index_if_needed();
    }
}

void HeaderBagData::set_normalized(HeaderSlice key, HeaderSlice value, bool non_ascii_key) {
    ++version;
    std::string key_copy;
    std::string val_copy;
    if (ptr_in_string(arena, key.data())) {
        key_copy.assign(key.data(), key.size());
        key = key_copy;
    }
    if (ptr_in_string(arena, value.data())) {
        val_copy.assign(value.data(), value.size());
        value = val_copy;
    }
    if (non_ascii_key) {
        has_non_ascii_key = true;
    }
    if (key == "set-cookie") {
        cookies.clear();
        cookies.emplace_back(value.data(), value.size());
    }
    const size_t idx = find_index(key);
    if (idx != kNpos) {
        Entry& e = entries[idx];
        const size_t old_len = e.val_len;
        const bool at_tail = static_cast<size_t>(e.val_off) + old_len == arena.size();
        if (at_tail) {
            arena.resize(static_cast<size_t>(e.val_off) + value.size());
            if (!value.empty()) {
                std::memcpy(&arena[e.val_off], value.data(), value.size());
            }
            e.val_len = static_cast<uint32_t>(value.size());
            if (value.size() >= old_len) {
                live_bytes += (value.size() - old_len);
            } else {
                live_bytes -= (old_len - value.size());
                compact_arena_if_needed();
            }
            return;
        }
        if (value.size() <= old_len) {
            if (!value.empty()) {
                std::memcpy(&arena[e.val_off], value.data(), value.size());
            }
            e.val_len = static_cast<uint32_t>(value.size());
            live_bytes -= (old_len - value.size());
        } else {
            const uint32_t new_off = static_cast<uint32_t>(arena.size());
            arena.append(value.data(), value.size());
            e.val_off = new_off;
            e.val_len = static_cast<uint32_t>(value.size());
            live_bytes += (value.size() - old_len);
        }
        compact_arena_if_needed();
        return;
    }
    const uint32_t key_off = static_cast<uint32_t>(arena.size());
    arena.append(key.data(), key.size());
    const uint32_t val_off = static_cast<uint32_t>(arena.size());
    arena.append(value.data(), value.size());
    const size_t new_idx = entries.size();
    entries.push_back(Entry{key_off, static_cast<uint32_t>(key.size()), val_off,
                            static_cast<uint32_t>(value.size())});
    live_bytes += key.size() + value.size();
    if (!index.empty()) {
        index[std::string(key.data(), key.size())] = new_idx;
    } else {
        promote_index_if_needed();
    }
}

void HeaderBagData::delete_normalized(HeaderSlice key) {
    if (key == "set-cookie") {
        cookies.clear();
    }
    const size_t idx = find_index(key);
    if (idx == kNpos) {
        return;
    }
    ++version;
    live_bytes -= (entries[idx].key_len + entries[idx].val_len);
    entries.erase(entries.begin() + static_cast<std::ptrdiff_t>(idx));
    if (!index.empty()) {
        if (entries.size() < kIndexPromoteThreshold) {
            index.clear();
        } else {
            rebuild_index();
        }
    }
    if (entries.empty()) {
        arena.clear();
        live_bytes = 0;
    } else {
        compact_arena_if_needed();
    }
}

HeaderBagData* HeaderBagData::create() {
    if (g_header_bag_pool.count > 0) {
        return g_header_bag_pool.items[--g_header_bag_pool.count];
    }
    return new HeaderBagData();
}

void HeaderBagData::recycle(HeaderBagData* bag) {
    if (bag == nullptr) {
        return;
    }
    if (g_header_bag_pool.count < HeaderBagPool::kMaxPooled) {
        static const size_t kEmptyIndexBuckets =
            std::unordered_map<std::string, size_t>().bucket_count();
        bag->ref_count = 1;
        bag->version = 0;
        bag->guard = HeaderGuard::kNone;
        bag->has_non_ascii_key = false;
        bag->entries.clear();
        if (bag->entries.capacity() > 32) {
            std::vector<Entry>().swap(bag->entries);
        }
        bag->arena.clear();
        bag->live_bytes = 0;
        if (bag->arena.capacity() > 4096) {
            std::string().swap(bag->arena);
        }
        if (!bag->index.empty() || bag->index.bucket_count() > kEmptyIndexBuckets) {
            std::unordered_map<std::string, size_t>().swap(bag->index);
        }
        bag->cookies.clear();
        if (bag->cookies.capacity() > 8) {
            std::vector<std::string>().swap(bag->cookies);
        }
        g_header_bag_pool.items[g_header_bag_pool.count++] = bag;
        return;
    }
    delete bag;
}

HeaderBagData* HeaderBagData::clone() const {
    HeaderBagData* copy = HeaderBagData::create();
    copy->guard = HeaderGuard::kNone;
    copy->has_non_ascii_key = has_non_ascii_key;
    copy->entries = entries;
    copy->arena = arena;
    copy->live_bytes = live_bytes;
    copy->index = index;
    copy->cookies = cookies;
    return copy;
}

size_t HeaderBagData::wire_count() const {
    size_t count = entries.size();
    if (!cookies.empty()) {
        // Subtract the single joined "set-cookie" entry in `entries`, add each individual cookie.
        count = count - 1 + cookies.size();
    }
    return count;
}

bool install_fetch_helpers(JSContext* ctx, JSValueConst core) {
    if (fetch_detail::ensure_fetch_state(ctx) == nullptr) {
        return false;
    }
    struct NativeDef {
        const char* name;
        JSCFunction* fn;
        int length;
    };
    static const NativeDef kDefs[] = {
        {"workerletInstallHeadersRuntime", js_workerlet_install_headers_runtime, 2},
        {"workerletBagCreate", js_workerlet_bag_create, 2},
        {"workerletBagClone", js_workerlet_bag_clone, 1},
        {"workerletBagCopyInto", js_workerlet_bag_copy_into, 2},
        {"workerletBagWrapHeaders", js_workerlet_bag_wrap_headers, 1},
        {"workerletBagIsOwned", js_workerlet_bag_is_owned, 1},
        {"workerletBagCanFastCopy", js_workerlet_bag_can_fast_copy, 1},
        {"workerletBagInitPlainRecord", js_workerlet_bag_init_plain_record, 2},
        {"workerletBagGet", js_workerlet_bag_get, 2},
        {"workerletBagHas", js_workerlet_bag_has, 2},
        {"workerletBagSetRaw", js_workerlet_bag_set_raw, 3},
        {"workerletBagAppendRaw", js_workerlet_bag_append_raw, 3},
        {"workerletBagMarkImmutable", js_workerlet_bag_mark_immutable, 1},
        {"workerletBagSetGuard", js_workerlet_bag_set_guard, 2},
        {"workerletBagIsImmutable", js_workerlet_bag_is_immutable, 1},
        {"workerletBagHasContentLength", js_workerlet_bag_has_content_length, 1},
        {"workerletBagSortedEntries", js_workerlet_bag_sorted_entries, 1},
        {"workerletBagBridgePairs", js_workerlet_bag_bridge_pairs, 1},
        {"workerletHeadersFromPairs", js_workerlet_headers_from_pairs, 2},
        {"workerletNormalizeHeaderName", js_workerlet_normalize_header_name, 1},
        {"workerletNormalizeHeaderValue", js_workerlet_normalize_header_value, 1},
    };
    for (size_t i = 0; i < sizeof(kDefs) / sizeof(kDefs[0]); ++i) {
        JSValue fn = JS_NewCFunction(ctx, kDefs[i].fn, kDefs[i].name, kDefs[i].length);
        if (JS_IsException(fn) ||
            JS_DefinePropertyValueStr(ctx, core, kDefs[i].name, fn,
                                      JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0) {
            return false;
        }
    }
    return fetch_detail::install_fetch_http_objects(ctx, core);
}

JSValue wrap_header_bag(JSContext* ctx, HeaderBagData* bag) { return wrap_bag_as_object(ctx, bag); }

const HeaderBagData* get_header_bag(JSContext* ctx, JSValueConst val) {
    return get_any_bag_mutable(ctx, val);
}

} // namespace workerlet
