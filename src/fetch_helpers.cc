#include "fetch_helpers.h"

#include <algorithm>
#include <cstring>
#include <mutex>

namespace capsid {

namespace {

static const size_t kNpos = static_cast<size_t>(-1);
static const size_t kIndexPromoteThreshold = 16;

static const char kHeaderInvocationMessage[] =
    "Illegal invocation: function called with incorrect `this` reference. "
    "See https://developers.cloudflare.com/workers/observability/errors/"
    "#illegal-invocation-errors for details.";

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
// If kOkModified, writes the lowercased ASCII bytes into `out`.
AsciiScanStatus scan_ascii_header_name(const char* ptr, size_t len, std::string* out) {
    bool has_upper = false;
    for (size_t i = 0; i < len; ++i) {
        const uint8_t c = static_cast<uint8_t>(ptr[i]);
        if (c >= 128u) {
            return AsciiScanStatus::kNonAscii;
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

// Scans a UTF-8 byte sequence from JS_ToCStringLen as an HTTP header value.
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
            return AsciiScanStatus::kNonAscii;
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

struct RuntimeClassIds {
    JSClassID headers_id = 0;
    JSClassID bag_id = 0;
    JSClassID helpers_id = 0;
};

std::mutex g_runtime_ids_mutex;
std::unordered_map<JSRuntime*, RuntimeClassIds> g_runtime_ids;

struct ThreadRuntimeCache {
    JSRuntime* rt = nullptr;
    RuntimeClassIds ids;
};
thread_local ThreadRuntimeCache g_tls_runtime_cache;

inline bool lookup_runtime_ids(JSRuntime* rt, RuntimeClassIds* out) {
    if (g_tls_runtime_cache.rt == rt && g_tls_runtime_cache.ids.headers_id != 0) {
        *out = g_tls_runtime_cache.ids;
        return true;
    }
    std::lock_guard<std::mutex> lock(g_runtime_ids_mutex);
    std::unordered_map<JSRuntime*, RuntimeClassIds>::const_iterator it = g_runtime_ids.find(rt);
    if (it == g_runtime_ids.end()) {
        return false;
    }
    g_tls_runtime_cache.rt = rt;
    g_tls_runtime_cache.ids = it->second;
    *out = it->second;
    return true;
}

// Indices into the per-context JS helpers array stored as property 0 on the
// `helpers_id` holder object in `ctx->class_proto[helpers_id]`.
enum HelperIndex : uint32_t {
    kHelperInitSlow = 0,
    kHelperToString = 1,
    kHelperLowerNonAscii = 2,
    kHelperNormalizeValueNonAscii = 3,
    kHelperDisplayKey = 4,
    kHelperObjectProto = 5,
    kHelperSymbolIterator = 6,
    kHelperCount = 7,
};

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

void headers_helpers_finalizer(JSRuntime* rt, JSValue val) {
    const JSClassID id = JS_GetClassID(val);
    void* opaque = JS_GetOpaque(val, id);
    if (opaque == nullptr) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_runtime_ids_mutex);
        g_runtime_ids.erase(rt);
    }
    if (g_tls_runtime_cache.rt == rt) {
        g_tls_runtime_cache.rt = nullptr;
        g_tls_runtime_cache.ids = RuntimeClassIds();
    }
}

const JSClassDef kHeaderBagClassDef = {
    "CapsidHeaderBag", header_bag_finalizer, nullptr, nullptr, nullptr,
};

const JSClassDef kHeadersClassDef = {
    "Headers", headers_finalizer, nullptr, nullptr, nullptr,
};

const JSClassDef kHeadersHelpersClassDef = {
    "CapsidHeadersHelpers", headers_helpers_finalizer, nullptr, nullptr, nullptr,
};

RuntimeClassIds ensure_runtime_classes(JSContext* ctx) {
    JSRuntime* rt = JS_GetRuntime(ctx);
    RuntimeClassIds ids;
    if (lookup_runtime_ids(rt, &ids)) {
        return ids;
    }
    JS_NewClassID(rt, &ids.headers_id);
    JS_NewClassID(rt, &ids.bag_id);
    JS_NewClassID(rt, &ids.helpers_id);
    JS_NewClass(rt, ids.headers_id, &kHeadersClassDef);
    JS_NewClass(rt, ids.bag_id, &kHeaderBagClassDef);
    JS_NewClass(rt, ids.helpers_id, &kHeadersHelpersClassDef);
    {
        std::lock_guard<std::mutex> lock(g_runtime_ids_mutex);
        g_runtime_ids[rt] = ids;
    }
    g_tls_runtime_cache.rt = rt;
    g_tls_runtime_cache.ids = ids;
    JSValue holder = JS_NewObjectProtoClass(ctx, JS_NULL, ids.helpers_id);
    if (!JS_IsException(holder)) {
        JS_SetOpaque(holder, rt);
        JS_SetClassProto(ctx, ids.helpers_id, holder);
    }
    return ids;
}

inline HeaderBagData* get_headers_mutable(JSContext* ctx, JSValueConst val) {
    if (!JS_IsObject(val)) {
        return nullptr;
    }
    RuntimeClassIds ids;
    if (!lookup_runtime_ids(JS_GetRuntime(ctx), &ids)) {
        return nullptr;
    }
    return static_cast<HeaderBagData*>(JS_GetOpaque(val, ids.headers_id));
}

inline HeaderBagData* get_any_bag_mutable(JSContext* ctx, JSValueConst val) {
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

JSValue get_helper(JSContext* ctx, HelperIndex index) {
    RuntimeClassIds ids;
    if (!lookup_runtime_ids(JS_GetRuntime(ctx), &ids)) {
        return JS_UNDEFINED;
    }
    JSValue holder = JS_GetClassProto(ctx, ids.helpers_id);
    if (!JS_IsObject(holder)) {
        JS_FreeValue(ctx, holder);
        return JS_UNDEFINED;
    }
    JSValue arr = JS_GetPropertyUint32(ctx, holder, 0);
    JS_FreeValue(ctx, holder);
    if (!JS_IsObject(arr)) {
        JS_FreeValue(ctx, arr);
        return JS_UNDEFINED;
    }
    JSValue fn = JS_GetPropertyUint32(ctx, arr, static_cast<uint32_t>(index));
    JS_FreeValue(ctx, arr);
    return fn;
}

void free_prop_desc(JSContext* ctx, const JSPropertyDescriptor& desc) {
    if ((desc.flags & JS_PROP_GETSET) != 0) {
        JS_FreeValue(ctx, desc.getter);
        JS_FreeValue(ctx, desc.setter);
    } else {
        JS_FreeValue(ctx, desc.value);
    }
}

// Coerces a non-string JS argument via JS `headerMutationString`.
// Caller owns returned JSValue (must free).
bool coerce_header_string(JSContext* ctx, JSValueConst arg, JSValue* owned_str_out) {
    if (JS_IsString(arg)) {
        *owned_str_out = JS_DupValue(ctx, arg);
        return true;
    }
    JSValue fn = get_helper(ctx, kHelperToString);
    if (!JS_IsFunction(ctx, fn)) {
        JS_FreeValue(ctx, fn);
        JS_ThrowInternalError(ctx, "header string coercion helper missing");
        return false;
    }
    JSValue arg_copy = arg;
    JSValue res = JS_Call(ctx, fn, JS_UNDEFINED, 1, &arg_copy);
    JS_FreeValue(ctx, fn);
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
    const AsciiScanStatus st = scan_ascii_header_name(ptr, len, key_out);
    if (st == AsciiScanStatus::kOkUnchanged) {
        key_out->assign(ptr, len);
        *non_ascii_out = false;
        JS_FreeCString(ctx, ptr);
        return true;
    }
    JS_FreeCString(ctx, ptr);
    if (st == AsciiScanStatus::kOkModified) {
        *non_ascii_out = false;
        return true;
    }
    if (st == AsciiScanStatus::kInvalid) {
        JS_ThrowTypeError(ctx, "Invalid header name.");
        return false;
    }
    // Non-ASCII fallback: validate ASCII bytes & run exact JS SWAR lowercasing.
    JSValue fn = get_helper(ctx, kHelperLowerNonAscii);
    if (!JS_IsFunction(ctx, fn)) {
        JS_FreeValue(ctx, fn);
        JS_ThrowInternalError(ctx, "header non-ASCII name helper missing");
        return false;
    }
    JSValue arg_copy = str_val;
    JSValue raw = JS_Call(ctx, fn, JS_UNDEFINED, 1, &arg_copy);
    JS_FreeValue(ctx, fn);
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
    const AsciiScanStatus st = scan_ascii_header_value(ptr, len, &start, &end);
    if (st == AsciiScanStatus::kOkUnchanged || st == AsciiScanStatus::kOkModified) {
        val_out->assign(ptr + start, end - start);
        JS_FreeCString(ctx, ptr);
        return true;
    }
    JS_FreeCString(ctx, ptr);
    if (st == AsciiScanStatus::kInvalid) {
        JS_ThrowTypeError(ctx, "Invalid header value.");
        return false;
    }
    // Non-ASCII fallback: run exact JS UTF-8/WTF-8 trim + decode path.
    JSValue fn = get_helper(ctx, kHelperNormalizeValueNonAscii);
    if (!JS_IsFunction(ctx, fn)) {
        JS_FreeValue(ctx, fn);
        JS_ThrowInternalError(ctx, "header non-ASCII value helper missing");
        return false;
    }
    JSValue arg_copy = str_val;
    JSValue norm = JS_Call(ctx, fn, JS_UNDEFINED, 1, &arg_copy);
    JS_FreeValue(ctx, fn);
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
int try_init_from_plain_record(JSContext* ctx, HeaderBagData* bag, JSValueConst init) {
    if (JS_IsProxy(init) || JS_IsArray(init)) {
        return 0;
    }
    JSValue obj_proto = get_helper(ctx, kHelperObjectProto);
    JSValue init_proto = JS_GetPrototype(ctx, init);
    const bool same_proto = JS_IsObject(obj_proto) && JS_IsObject(init_proto) &&
                            JS_VALUE_GET_PTR(obj_proto) == JS_VALUE_GET_PTR(init_proto);
    JS_FreeValue(ctx, init_proto);
    if (!same_proto) {
        JS_FreeValue(ctx, obj_proto);
        return 0;
    }

    // Ensure neither `init` nor `Object.prototype` has an own Symbol.iterator.
    JSValue sym_iter = get_helper(ctx, kHelperSymbolIterator);
    JSAtom iter_atom = JS_ValueToAtom(ctx, sym_iter);
    JS_FreeValue(ctx, sym_iter);
    if (iter_atom == JS_ATOM_NULL) {
        JS_FreeValue(ctx, obj_proto);
        return -1;
    }
    JSPropertyDescriptor iter_desc;
    const int own_iter = JS_GetOwnProperty(ctx, &iter_desc, init, iter_atom);
    if (own_iter != 0) {
        if (own_iter == 1) {
            free_prop_desc(ctx, iter_desc);
        }
        JS_FreeAtom(ctx, iter_atom);
        JS_FreeValue(ctx, obj_proto);
        return own_iter < 0 ? -1 : 0;
    }
    const int proto_iter = JS_GetOwnProperty(ctx, &iter_desc, obj_proto, iter_atom);
    JS_FreeAtom(ctx, iter_atom);
    JS_FreeValue(ctx, obj_proto);
    if (proto_iter != 0) {
        if (proto_iter == 1) {
            free_prop_desc(ctx, iter_desc);
        }
        return proto_iter < 0 ? -1 : 0;
    }

    JSPropertyEnum* props = nullptr;
    uint32_t prop_count = 0;
    if (JS_GetOwnPropertyNames(ctx, &props, &prop_count, init,
                               JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) < 0) {
        return -1;
    }
    if (prop_count == 0) {
        JS_FreePropertyEnum(ctx, props, prop_count);
        return 1;
    }

    // Phase 1: verify every own enumerable property is a plain string data
    // property (no getters, no non-string coercions) before any validation.
    std::vector<JSValue> values;
    values.reserve(prop_count);
    for (uint32_t i = 0; i < prop_count; ++i) {
        JSPropertyDescriptor desc;
        const int ret = JS_GetOwnProperty(ctx, &desc, init, props[i].atom);
        if (ret != 1 || (desc.flags & JS_PROP_GETSET) != 0 || !JS_IsString(desc.value)) {
            if (ret == 1) {
                free_prop_desc(ctx, desc);
            }
            for (size_t k = 0; k < values.size(); ++k) {
                JS_FreeValue(ctx, values[k]);
            }
            JS_FreePropertyEnum(ctx, props, prop_count);
            return ret < 0 ? -1 : 0;
        }
        values.push_back(desc.value);
    }

    // Phase 2: validate & normalize every (value, name) pair in exact WebIDL order.
    std::string norm_name;
    std::string norm_val;
    int status = 1;
    for (uint32_t i = 0; i < prop_count; ++i) {
        size_t vlen = 0;
        const char* vptr = JS_ToCStringLen(ctx, &vlen, values[i]);
        if (vptr == nullptr) {
            status = -1;
            break;
        }
        size_t vstart = 0;
        size_t vend = 0;
        const AsciiScanStatus vst = scan_ascii_header_value(vptr, vlen, &vstart, &vend);
        if (vst == AsciiScanStatus::kNonAscii) {
            JS_FreeCString(ctx, vptr);
            // Only bail out if we haven't mutated bag yet; otherwise delegate single pair.
            if (bag->entries.empty()) {
                status = 0;
                break;
            }
            if (!normalize_header_value_to_std(ctx, values[i], &norm_val)) {
                status = -1;
                break;
            }
        } else if (vst == AsciiScanStatus::kInvalid) {
            JS_FreeCString(ctx, vptr);
            JS_ThrowTypeError(ctx, "Invalid header value.");
            status = -1;
            break;
        } else {
            norm_val.assign(vptr + vstart, vend - vstart);
            JS_FreeCString(ctx, vptr);
        }

        JSValue key_str = JS_AtomToString(ctx, props[i].atom);
        if (JS_IsException(key_str)) {
            status = -1;
            break;
        }
        bool non_ascii_key = false;
        const bool ok_name = normalize_header_name_to_std(ctx, key_str, &norm_name, &non_ascii_key);
        JS_FreeValue(ctx, key_str);
        if (!ok_name) {
            status = -1;
            break;
        }
        bag->append_normalized(norm_name, norm_val, non_ascii_key);
    }

    for (size_t k = 0; k < values.size(); ++k) {
        JS_FreeValue(ctx, values[k]);
    }
    JS_FreePropertyEnum(ctx, props, prop_count);
    return status;
}

// --- Native Headers constructor & prototype methods ---

JSValue js_headers_ctor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
    const RuntimeClassIds ids = ensure_runtime_classes(ctx);
    JSValue proto = JS_GetPropertyStr(ctx, new_target, "prototype");
    if (JS_IsException(proto)) {
        return JS_EXCEPTION;
    }
    if (!JS_IsObject(proto)) {
        JS_FreeValue(ctx, proto);
        proto = JS_GetClassProto(ctx, ids.headers_id);
    }

    if (argc == 0 || JS_IsUndefined(argv[0])) {
        HeaderBagData* bag = new HeaderBagData();
        JSValue obj = wrap_bag_as_headers(ctx, bag, proto);
        JS_FreeValue(ctx, proto);
        return obj;
    }

    JSValueConst init = argv[0];
    if (!JS_IsObject(init)) {
        JS_FreeValue(ctx, proto);
        return JS_ThrowTypeError(
            ctx, "Failed to construct 'Headers': constructor parameter 1 is not of type "
                 "'Headers or Sequence or object'.");
    }

    // Fast path 1: genuine Headers copy (workerd copies internal bag directly
    // even for subclasses or instances with own Symbol.iterator/getSetCookie).
    if (const HeaderBagData* src = get_headers_mutable(ctx, init)) {
        HeaderBagData* cloned = src->clone();
        JSValue obj = wrap_bag_as_headers(ctx, cloned, proto);
        JS_FreeValue(ctx, proto);
        return obj;
    }

    HeaderBagData* bag = new HeaderBagData();
    JSValue obj = wrap_bag_as_headers(ctx, bag, proto);
    JS_FreeValue(ctx, proto);
    if (JS_IsException(obj)) {
        return obj;
    }

    // Fast path 2: plain ASCII record object `{ 'content-type': 'application/json' }`.
    const int plain = try_init_from_plain_record(ctx, bag, init);
    if (plain == 1) {
        return obj;
    }
    if (plain < 0) {
        JS_FreeValue(ctx, obj);
        return JS_EXCEPTION;
    }

    // Slow path: Sequence / Proxy / getter / NativeHeaders / non-ASCII record.
    JSValue init_slow = get_helper(ctx, kHelperInitSlow);
    if (!JS_IsFunction(ctx, init_slow)) {
        JS_FreeValue(ctx, init_slow);
        JS_FreeValue(ctx, obj);
        return JS_ThrowInternalError(ctx, "Headers initSlow helper missing");
    }
    JSValue call_args[2] = {obj, init};
    JSValue res = JS_Call(ctx, init_slow, JS_UNDEFINED, 2, call_args);
    JS_FreeValue(ctx, init_slow);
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
        bool non_ascii = false;
        bool invalid = false;
        for (size_t i = 0; i < len; ++i) {
            const uint8_t c = static_cast<uint8_t>(ptr[i]);
            if (c >= 128u) {
                non_ascii = true;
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
        if (!non_ascii) {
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
                    if (e.key.size() == len && std::memcmp(e.key.data(), lookup_ptr, len) == 0) {
                        JS_FreeCString(ctx, ptr);
                        return JS_NewStringLen(ctx, e.value.data(), e.value.size());
                    }
                }
                JS_FreeCString(ctx, ptr);
                return JS_NULL;
            }
            std::string key_str(lookup_ptr, len);
            JS_FreeCString(ctx, ptr);
            const std::string* found = bag->get(key_str);
            return found ? JS_NewStringLen(ctx, found->data(), found->size()) : JS_NULL;
        }
        JS_FreeCString(ctx, ptr);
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
    const std::string* found = bag->get(norm_name);
    return found ? JS_NewStringLen(ctx, found->data(), found->size()) : JS_NULL;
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
    if (bag->immutable) {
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
    if (is_append) {
        bag->append_normalized(norm_name, norm_val, non_ascii);
    } else {
        bag->set_normalized(norm_name, norm_val, non_ascii);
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
    if (bag->immutable) {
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

// --- Core native helpers exported on `tjs:internal/core` ---

JSValue js_capsid_install_headers_runtime(JSContext* ctx, JSValueConst, int argc,
                                          JSValueConst* argv) {
    if (argc < 2 || !JS_IsObject(argv[0]) || !JS_IsArray(argv[1])) {
        return JS_ThrowTypeError(ctx, "invalid Headers runtime setup arguments");
    }
    const RuntimeClassIds ids = ensure_runtime_classes(ctx);

    JSValueConst proto = argv[0];
    JS_SetClassProto(ctx, ids.headers_id, JS_DupValue(ctx, proto));
    JSValue holder = JS_GetClassProto(ctx, ids.helpers_id);
    if (!JS_IsObject(holder) ||
        JS_SetPropertyUint32(ctx, holder, 0, JS_DupValue(ctx, argv[1])) < 0) {
        JS_FreeValue(ctx, holder);
        return JS_EXCEPTION;
    }
    JS_FreeValue(ctx, holder);

    JSValue ctor = JS_NewCFunction2(ctx, js_headers_ctor, "Headers", 0, JS_CFUNC_constructor, 0);
    if (JS_IsException(ctor)) {
        return ctor;
    }
    JS_SetConstructor(ctx, ctor, proto);

    struct MethodDef {
        const char* name;
        JSCFunction* fn;
        int length;
    };
    static const MethodDef kMethods[] = {
        {"append", js_headers_append, 2}, {"delete", js_headers_delete, 1},
        {"get", js_headers_get, 1},       {"getSetCookie", js_headers_get_set_cookie, 0},
        {"has", js_headers_has, 1},       {"set", js_headers_set, 2},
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
    return ctor;
}

JSValue js_capsid_bag_create(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    HeaderBagData* bag = new HeaderBagData();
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
        bag->set_normalized(std::string(kptr, klen), std::string(vptr, vlen), false);
        JS_FreeCString(ctx, vptr);
        JS_FreeCString(ctx, kptr);
    }
    return wrap_bag_as_object(ctx, bag);
}

JSValue js_capsid_bag_clone(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1) {
        return JS_UNDEFINED;
    }
    const HeaderBagData* src = get_any_bag_mutable(ctx, argv[0]);
    if (src == nullptr) {
        return JS_UNDEFINED;
    }
    return wrap_bag_as_object(ctx, src->clone());
}

JSValue js_capsid_bag_copy_into(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 2) {
        return JS_FALSE;
    }
    HeaderBagData* dst = get_any_bag_mutable(ctx, argv[0]);
    const HeaderBagData* src = get_any_bag_mutable(ctx, argv[1]);
    if (dst == nullptr || src == nullptr) {
        return JS_FALSE;
    }
    dst->entries = src->entries;
    dst->index = src->index;
    dst->cookies = src->cookies;
    dst->has_non_ascii_key = src->has_non_ascii_key;
    return JS_TRUE;
}

JSValue js_capsid_bag_wrap_headers(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1) {
        return JS_UNDEFINED;
    }
    HeaderBagData* bag = get_any_bag_mutable(ctx, argv[0]);
    if (bag == nullptr) {
        return JS_UNDEFINED;
    }
    bag->retain();
    const RuntimeClassIds ids = ensure_runtime_classes(ctx);
    JSValue proto = JS_GetClassProto(ctx, ids.headers_id);
    JSValue obj = wrap_bag_as_headers(ctx, bag, proto);
    JS_FreeValue(ctx, proto);
    return obj;
}

JSValue js_capsid_bag_is_owned(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1) {
        return JS_FALSE;
    }
    return JS_NewBool(ctx, get_headers_mutable(ctx, argv[0]) != nullptr);
}

JSValue js_capsid_bag_init_plain_record(JSContext* ctx, JSValueConst, int argc,
                                        JSValueConst* argv) {
    if (argc < 2) {
        return JS_FALSE;
    }
    HeaderBagData* bag = get_any_bag_mutable(ctx, argv[0]);
    if (bag == nullptr || !JS_IsObject(argv[1])) {
        return JS_FALSE;
    }
    const int res = try_init_from_plain_record(ctx, bag, argv[1]);
    if (res < 0) {
        return JS_EXCEPTION;
    }
    return JS_NewBool(ctx, res == 1);
}

JSValue js_capsid_bag_get(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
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
    std::string key(ptr, len);
    JS_FreeCString(ctx, ptr);
    const std::string* found = bag->get(key);
    return found ? JS_NewStringLen(ctx, found->data(), found->size()) : JS_NULL;
}

JSValue js_capsid_bag_has(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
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
    std::string key(ptr, len);
    JS_FreeCString(ctx, ptr);
    return JS_NewBool(ctx, bag->has(key));
}

JSValue js_capsid_bag_set_or_append_raw(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv,
                                        bool is_append) {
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
    if (is_append) {
        bag->append_normalized(std::string(kptr, klen), std::string(vptr, vlen), non_ascii_key);
    } else {
        bag->set_normalized(std::string(kptr, klen), std::string(vptr, vlen), non_ascii_key);
    }
    JS_FreeCString(ctx, vptr);
    JS_FreeCString(ctx, kptr);
    return JS_UNDEFINED;
}

JSValue js_capsid_bag_set_raw(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    return js_capsid_bag_set_or_append_raw(ctx, this_val, argc, argv, false);
}

JSValue js_capsid_bag_append_raw(JSContext* ctx, JSValueConst this_val, int argc,
                                 JSValueConst* argv) {
    return js_capsid_bag_set_or_append_raw(ctx, this_val, argc, argv, true);
}

JSValue js_capsid_bag_mark_immutable(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc >= 1) {
        if (HeaderBagData* bag = get_any_bag_mutable(ctx, argv[0])) {
            bag->immutable = true;
        }
    }
    return JS_UNDEFINED;
}

JSValue js_capsid_bag_is_immutable(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1) {
        return JS_FALSE;
    }
    const HeaderBagData* bag = get_any_bag_mutable(ctx, argv[0]);
    return JS_NewBool(ctx, bag != nullptr && bag->immutable);
}

JSValue js_capsid_bag_has_content_length(JSContext* ctx, JSValueConst, int argc,
                                         JSValueConst* argv) {
    if (argc < 1) {
        return JS_FALSE;
    }
    const HeaderBagData* bag = get_any_bag_mutable(ctx, argv[0]);
    return JS_NewBool(ctx, bag != nullptr && bag->has_content_length());
}

// Returns sorted `[displayKey, value]` array matching Headers iteration order.
JSValue js_capsid_bag_sorted_entries(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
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
    std::sort(order.begin(), order.end(),
              [bag](size_t a, size_t b) { return bag->entries[a].key < bag->entries[b].key; });
    JSValue display_fn = JS_UNDEFINED;
    if (bag->has_non_ascii_key) {
        display_fn = get_helper(ctx, kHelperDisplayKey);
    }
    uint32_t out_idx = 0;
    for (size_t k = 0; k < order.size(); ++k) {
        const HeaderBagData::Entry& e = bag->entries[order[k]];
        if (e.key == "set-cookie") {
            for (size_t c = 0; c < bag->cookies.size(); ++c) {
                JSValue k_js = JS_NewStringLen(ctx, "set-cookie", 10);
                JSValue v_js = JS_NewStringLen(ctx, bag->cookies[c].data(), bag->cookies[c].size());
                if (JS_IsException(k_js) || JS_IsException(v_js)) {
                    JS_FreeValue(ctx, k_js);
                    JS_FreeValue(ctx, v_js);
                    JS_FreeValue(ctx, display_fn);
                    JS_FreeValue(ctx, out);
                    return JS_EXCEPTION;
                }
                JSValue pair_vals[2] = {k_js, v_js};
                JSValue pair = JS_NewArrayFrom(ctx, 2, pair_vals);
                if (JS_IsException(pair) ||
                    JS_DefinePropertyValueUint32(ctx, out, out_idx++, pair, JS_PROP_C_W_E) < 0) {
                    JS_FreeValue(ctx, display_fn);
                    JS_FreeValue(ctx, out);
                    return JS_EXCEPTION;
                }
            }
            continue;
        }
        JSValue key_js = JS_NewStringLen(ctx, e.key.data(), e.key.size());
        if (JS_IsException(key_js)) {
            JS_FreeValue(ctx, display_fn);
            JS_FreeValue(ctx, out);
            return JS_EXCEPTION;
        }
        if (bag->has_non_ascii_key && JS_IsFunction(ctx, display_fn)) {
            JSValue displayed = JS_Call(ctx, display_fn, JS_UNDEFINED, 1, &key_js);
            JS_FreeValue(ctx, key_js);
            if (JS_IsException(displayed)) {
                JS_FreeValue(ctx, display_fn);
                JS_FreeValue(ctx, out);
                return JS_EXCEPTION;
            }
            key_js = displayed;
        }
        JSValue val_js = JS_NewStringLen(ctx, e.value.data(), e.value.size());
        if (JS_IsException(val_js)) {
            JS_FreeValue(ctx, key_js);
            JS_FreeValue(ctx, display_fn);
            JS_FreeValue(ctx, out);
            return JS_EXCEPTION;
        }
        JSValue pair_vals[2] = {key_js, val_js};
        JSValue pair = JS_NewArrayFrom(ctx, 2, pair_vals);
        if (JS_IsException(pair) ||
            JS_DefinePropertyValueUint32(ctx, out, out_idx++, pair, JS_PROP_C_W_E) < 0) {
            JS_FreeValue(ctx, display_fn);
            JS_FreeValue(ctx, out);
            return JS_EXCEPTION;
        }
    }
    JS_FreeValue(ctx, display_fn);
    return out;
}

// Insertion-order `[[name, value], ...]` with `set-cookie` entries emitted last.
JSValue js_capsid_bag_bridge_pairs(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1) {
        return JS_NewArray(ctx);
    }
    const HeaderBagData* bag = get_any_bag_mutable(ctx, argv[0]);
    if (bag == nullptr) {
        return JS_NULL;
    }
    JSValue out = JS_NewArray(ctx);
    if (JS_IsException(out)) {
        return out;
    }
    uint32_t out_idx = 0;
    for (size_t i = 0; i < bag->entries.size(); ++i) {
        const HeaderBagData::Entry& e = bag->entries[i];
        if (e.key == "set-cookie") {
            continue;
        }
        JSValue k_js = JS_NewStringLen(ctx, e.key.data(), e.key.size());
        JSValue v_js = JS_NewStringLen(ctx, e.value.data(), e.value.size());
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

// Builds a Headers object directly from flat `[name, value, ...]` incoming pairs.
// If `canonical == true`, skips validation/lowercasing.
JSValue js_capsid_headers_from_pairs(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    const RuntimeClassIds ids = ensure_runtime_classes(ctx);
    HeaderBagData* bag = new HeaderBagData();
    JSValue proto = JS_GetClassProto(ctx, ids.headers_id);
    JSValue obj = wrap_bag_as_headers(ctx, bag, proto);
    JS_FreeValue(ctx, proto);
    if (JS_IsException(obj)) {
        return obj;
    }
    if (argc < 1 || JS_IsNull(argv[0]) || JS_IsUndefined(argv[0])) {
        return obj;
    }
    const bool canonical = argc >= 2 && JS_ToBool(ctx, argv[1]) > 0;
    uint32_t raw_len = 0;
    JSValue len_val = JS_GetPropertyStr(ctx, argv[0], "length");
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
        JSValue raw_k = JS_GetPropertyUint32(ctx, argv[0], i);
        if (JS_IsException(raw_k)) {
            JS_FreeValue(ctx, obj);
            return JS_EXCEPTION;
        }
        JSValue raw_v = JS_GetPropertyUint32(ctx, argv[0], i + 1);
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
            bag->append_normalized(std::string(kptr, klen), std::string(vptr, vlen), false);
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

// Fast ASCII normalize helpers for standalone callers (e.g. Response.redirect, JS slow paths).
JSValue js_capsid_normalize_header_name(JSContext* ctx, JSValueConst, int argc,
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

JSValue js_capsid_normalize_header_value(JSContext* ctx, JSValueConst, int argc,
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

// Zero-descriptor-allocation own-property checks and writes.
JSValue js_capsid_can_write_own_data_prop(JSContext* ctx, JSValueConst, int argc,
                                          JSValueConst* argv) {
    if (argc < 2 || !JS_IsObject(argv[0])) {
        return JS_FALSE;
    }
    JSAtom atom = JS_ValueToAtom(ctx, argv[1]);
    if (atom == JS_ATOM_NULL) {
        return JS_EXCEPTION;
    }
    JSPropertyDescriptor desc;
    const int ret = JS_GetOwnProperty(ctx, &desc, argv[0], atom);
    JS_FreeAtom(ctx, atom);
    if (ret < 0) {
        return JS_EXCEPTION;
    }
    if (ret == 0) {
        return JS_FALSE;
    }
    const bool writable =
        (desc.flags & JS_PROP_GETSET) == 0 && (desc.flags & JS_PROP_WRITABLE) != 0;
    free_prop_desc(ctx, desc);
    return JS_NewBool(ctx, writable);
}

JSValue js_capsid_try_set_own_data_prop(JSContext* ctx, JSValueConst, int argc,
                                        JSValueConst* argv) {
    if (argc < 3 || !JS_IsObject(argv[0])) {
        return JS_FALSE;
    }
    JSAtom atom = JS_ValueToAtom(ctx, argv[1]);
    if (atom == JS_ATOM_NULL) {
        return JS_EXCEPTION;
    }
    JSPropertyDescriptor desc;
    const int ret = JS_GetOwnProperty(ctx, &desc, argv[0], atom);
    if (ret < 0) {
        JS_FreeAtom(ctx, atom);
        return JS_EXCEPTION;
    }
    if (ret == 0) {
        JS_FreeAtom(ctx, atom);
        return JS_FALSE;
    }
    const bool writable =
        (desc.flags & JS_PROP_GETSET) == 0 && (desc.flags & JS_PROP_WRITABLE) != 0;
    free_prop_desc(ctx, desc);
    if (!writable) {
        JS_FreeAtom(ctx, atom);
        return JS_FALSE;
    }
    const int set_ret = JS_SetProperty(ctx, argv[0], atom, JS_DupValue(ctx, argv[2]));
    JS_FreeAtom(ctx, atom);
    if (set_ret < 0) {
        return JS_EXCEPTION;
    }
    return JS_TRUE;
}

JSValue js_capsid_is_own_data_true(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 2 || !JS_IsObject(argv[0])) {
        return JS_FALSE;
    }
    JSAtom atom = JS_ValueToAtom(ctx, argv[1]);
    if (atom == JS_ATOM_NULL) {
        return JS_EXCEPTION;
    }
    JSPropertyDescriptor desc;
    const int ret = JS_GetOwnProperty(ctx, &desc, argv[0], atom);
    JS_FreeAtom(ctx, atom);
    if (ret < 0) {
        return JS_EXCEPTION;
    }
    if (ret == 0) {
        return JS_FALSE;
    }
    const bool is_true = (desc.flags & JS_PROP_GETSET) == 0 && JS_IsBool(desc.value) &&
                         JS_VALUE_GET_BOOL(desc.value) != 0;
    free_prop_desc(ctx, desc);
    return JS_NewBool(ctx, is_true);
}

// Replaces tryExtractFastResponseInitHeaders's prototype/hasOwn/2x getOwnPropertyDescriptor
// checks with a single zero-allocation C inspection.
JSValue js_capsid_is_fast_response_init(JSContext* ctx, JSValueConst, int argc,
                                        JSValueConst* argv) {
    if (argc < 4 || !JS_IsObject(argv[0]) || JS_IsProxy(argv[0]) || !JS_IsObject(argv[1])) {
        return JS_FALSE;
    }
    JSValue proto = JS_GetPrototype(ctx, argv[0]);
    const bool proto_ok =
        JS_IsObject(proto) && JS_VALUE_GET_PTR(proto) == JS_VALUE_GET_PTR(argv[1]);
    JS_FreeValue(ctx, proto);
    if (!proto_ok) {
        return JS_FALSE;
    }

    auto has_own_str = [ctx](JSValueConst obj, const char* name, size_t len) -> int {
        JSAtom atom = JS_NewAtomLen(ctx, name, len);
        if (atom == JS_ATOM_NULL) {
            return -1;
        }
        JSPropertyDescriptor desc;
        const int ret = JS_GetOwnProperty(ctx, &desc, obj, atom);
        JS_FreeAtom(ctx, atom);
        if (ret == 1) {
            free_prop_desc(ctx, desc);
        }
        return ret;
    };

    int r = has_own_str(argv[0], "headers", 7);
    if (r != 0)
        return r < 0 ? JS_EXCEPTION : JS_FALSE;
    r = has_own_str(argv[0], "webSocket", 9);
    if (r != 0)
        return r < 0 ? JS_EXCEPTION : JS_FALSE;
    r = has_own_str(argv[0], "status", 6);
    if (r != 1)
        return r < 0 ? JS_EXCEPTION : JS_FALSE;
    r = has_own_str(argv[0], "statusText", 10);
    if (r != 1)
        return r < 0 ? JS_EXCEPTION : JS_FALSE;

    auto same_getter = [ctx](JSValueConst obj, const char* name, size_t len,
                             JSValueConst expected) -> int {
        JSAtom atom = JS_NewAtomLen(ctx, name, len);
        if (atom == JS_ATOM_NULL) {
            return -1;
        }
        JSPropertyDescriptor desc;
        const int ret = JS_GetOwnProperty(ctx, &desc, obj, atom);
        JS_FreeAtom(ctx, atom);
        if (ret != 1) {
            return ret < 0 ? -1 : 0;
        }
        const bool match = (desc.flags & JS_PROP_GETSET) != 0 && JS_IsObject(desc.getter) &&
                           JS_IsObject(expected) &&
                           JS_VALUE_GET_PTR(desc.getter) == JS_VALUE_GET_PTR(expected);
        free_prop_desc(ctx, desc);
        return match ? 1 : 0;
    };

    r = same_getter(argv[1], "headers", 7, argv[2]);
    if (r != 1)
        return r < 0 ? JS_EXCEPTION : JS_FALSE;
    r = same_getter(argv[1], "webSocket", 9, argv[3]);
    if (r != 1)
        return r < 0 ? JS_EXCEPTION : JS_FALSE;

    return JS_TRUE;
}

} // namespace

// --- HeaderBagData methods ---

size_t HeaderBagData::find_index(const std::string& key) const {
    if (!index.empty()) {
        std::unordered_map<std::string, size_t>::const_iterator it = index.find(key);
        return it == index.end() ? kNpos : it->second;
    }
    for (size_t i = 0; i < entries.size(); ++i) {
        if (entries[i].key == key) {
            return i;
        }
    }
    return kNpos;
}

const std::string* HeaderBagData::get(const std::string& key) const {
    const size_t idx = find_index(key);
    return idx == kNpos ? nullptr : &entries[idx].value;
}

bool HeaderBagData::has(const std::string& key) const { return find_index(key) != kNpos; }

bool HeaderBagData::has_content_length() const {
    for (size_t i = 0; i < entries.size(); ++i) {
        if (entries[i].key == "content-length") {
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
        index[entries[i].key] = i;
    }
}

void HeaderBagData::append_normalized(const std::string& key, const std::string& value,
                                      bool non_ascii_key) {
    if (non_ascii_key) {
        has_non_ascii_key = true;
    }
    if (key == "set-cookie") {
        cookies.push_back(value);
    }
    const size_t idx = find_index(key);
    if (idx != kNpos) {
        entries[idx].value.append(", ", 2);
        entries[idx].value.append(value);
        return;
    }
    const size_t new_idx = entries.size();
    entries.push_back(Entry{key, value});
    if (!index.empty()) {
        index[entries[new_idx].key] = new_idx;
    } else {
        promote_index_if_needed();
    }
}

void HeaderBagData::set_normalized(const std::string& key, const std::string& value,
                                   bool non_ascii_key) {
    if (non_ascii_key) {
        has_non_ascii_key = true;
    }
    if (key == "set-cookie") {
        cookies.clear();
        cookies.push_back(value);
    }
    const size_t idx = find_index(key);
    if (idx != kNpos) {
        entries[idx].value = value;
        return;
    }
    const size_t new_idx = entries.size();
    entries.push_back(Entry{key, value});
    if (!index.empty()) {
        index[entries[new_idx].key] = new_idx;
    } else {
        promote_index_if_needed();
    }
}

void HeaderBagData::delete_normalized(const std::string& key) {
    if (key == "set-cookie") {
        cookies.clear();
    }
    const size_t idx = find_index(key);
    if (idx == kNpos) {
        return;
    }
    entries.erase(entries.begin() + static_cast<std::ptrdiff_t>(idx));
    if (!index.empty()) {
        if (entries.size() < kIndexPromoteThreshold) {
            index.clear();
        } else {
            rebuild_index();
        }
    }
}

HeaderBagData* HeaderBagData::clone() const {
    HeaderBagData* copy = new HeaderBagData();
    copy->immutable = false;
    copy->has_non_ascii_key = has_non_ascii_key;
    copy->entries = entries;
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
    ensure_runtime_classes(ctx);
    struct NativeDef {
        const char* name;
        JSCFunction* fn;
        int length;
    };
    static const NativeDef kDefs[] = {
        {"capsidInstallHeadersRuntime", js_capsid_install_headers_runtime, 2},
        {"capsidBagCreate", js_capsid_bag_create, 2},
        {"capsidBagClone", js_capsid_bag_clone, 1},
        {"capsidBagCopyInto", js_capsid_bag_copy_into, 2},
        {"capsidBagWrapHeaders", js_capsid_bag_wrap_headers, 1},
        {"capsidBagIsOwned", js_capsid_bag_is_owned, 1},
        {"capsidBagInitPlainRecord", js_capsid_bag_init_plain_record, 2},
        {"capsidBagGet", js_capsid_bag_get, 2},
        {"capsidBagHas", js_capsid_bag_has, 2},
        {"capsidBagSetRaw", js_capsid_bag_set_raw, 3},
        {"capsidBagAppendRaw", js_capsid_bag_append_raw, 3},
        {"capsidBagMarkImmutable", js_capsid_bag_mark_immutable, 1},
        {"capsidBagIsImmutable", js_capsid_bag_is_immutable, 1},
        {"capsidBagHasContentLength", js_capsid_bag_has_content_length, 1},
        {"capsidBagSortedEntries", js_capsid_bag_sorted_entries, 1},
        {"capsidBagBridgePairs", js_capsid_bag_bridge_pairs, 1},
        {"capsidHeadersFromPairs", js_capsid_headers_from_pairs, 2},
        {"capsidNormalizeHeaderName", js_capsid_normalize_header_name, 1},
        {"capsidNormalizeHeaderValue", js_capsid_normalize_header_value, 1},
        {"capsidCanWriteOwnDataProp", js_capsid_can_write_own_data_prop, 2},
        {"capsidTrySetOwnDataProp", js_capsid_try_set_own_data_prop, 3},
        {"capsidIsOwnDataTrue", js_capsid_is_own_data_true, 2},
        {"capsidIsFastResponseInit", js_capsid_is_fast_response_init, 4},
    };
    for (size_t i = 0; i < sizeof(kDefs) / sizeof(kDefs[0]); ++i) {
        JSValue fn = JS_NewCFunction(ctx, kDefs[i].fn, kDefs[i].name, kDefs[i].length);
        if (JS_IsException(fn) ||
            JS_DefinePropertyValueStr(ctx, core, kDefs[i].name, fn,
                                      JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0) {
            return false;
        }
    }
    return true;
}

const HeaderBagData* get_header_bag(JSContext* ctx, JSValueConst val) {
    return get_any_bag_mutable(ctx, val);
}

} // namespace capsid
