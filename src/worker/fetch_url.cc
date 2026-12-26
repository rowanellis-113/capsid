#include "worker/fetch_helpers_internal.h"

extern "C" {
#include <ada_c.h>
}

#include <cstring>
#include <string>
#include <vector>

namespace workerlet {
namespace fetch_detail {

namespace {

// --- Native C++ URL, URLSearchParams & URLSearchParamsIterator on Ada ---

struct UsvUtf8Guard {
    JSContext* ctx = nullptr;
    JSValue owned_str = JS_UNDEFINED;
    const char* cstr = nullptr;
    size_t len = 0;
    std::string fixed;
    const char* data = "";

    ~UsvUtf8Guard() {
        if (cstr != nullptr) {
            JS_FreeCString(ctx, cstr);
        }
        if (!JS_IsUndefined(owned_str)) {
            JS_FreeValue(ctx, owned_str);
        }
    }

    bool convert(JSContext* c, JSValueConst val) {
        ctx = c;
        JSValueConst str_val = val;
        if (!JS_IsString(val)) {
            owned_str = JS_ToString(c, val);
            if (JS_IsException(owned_str)) {
                owned_str = JS_UNDEFINED;
                return false;
            }
            str_val = owned_str;
        }
        cstr = JS_ToCStringLen(c, &len, str_val);
        if (cstr == nullptr) {
            return false;
        }
        // Lone UTF-16 surrogates in QuickJS WTF-8 always start with 0xED followed by
        // 0xA0..0xBF, 0x80..0xBF. memchr skips 99.99% of strings in ~2 ns with zero allocs.
        if (len < 3 || std::memchr(cstr, 0xed, len - 2) == nullptr) {
            data = cstr;
            return true;
        }
        const uint8_t* bytes = reinterpret_cast<const uint8_t*>(cstr);
        size_t off = 0;
        const size_t limit = len - 2;
        while (off < limit) {
            const void* found = std::memchr(bytes + off, 0xed, limit - off);
            if (found == nullptr) {
                break;
            }
            const size_t idx = static_cast<const uint8_t*>(found) - bytes;
            if (bytes[idx + 1] >= 0xa0u && bytes[idx + 1] <= 0xbfu && bytes[idx + 2] >= 0x80u &&
                bytes[idx + 2] <= 0xbfu) {
                if (fixed.empty()) {
                    fixed.assign(cstr, len);
                }
                fixed[idx] = static_cast<char>(0xef);
                fixed[idx + 1] = static_cast<char>(0xbf);
                fixed[idx + 2] = static_cast<char>(0xbd);
            }
            off = idx + 1;
        }
        data = fixed.empty() ? cstr : fixed.data();
        return true;
    }
};

struct RuntimeURLSearchParamsData;

struct RuntimeURLData {
    ada_url url = nullptr;
    JSValue search_params = JS_UNDEFINED;
    RuntimeURLSearchParamsData* search_params_data = nullptr;

    static RuntimeURLData* create();
    static void recycle(JSRuntime* rt, RuntimeURLData* u);
};

struct RuntimeURLSearchParamsData {
    ada_url_search_params params = nullptr; // nullptr == logically empty (0 pairs)
    RuntimeURLData* parent_url = nullptr;   // non-owning back-link (symmetric unlink on finalizer)
    uint32_t version = 0;

    static RuntimeURLSearchParamsData* create();
    static void recycle(RuntimeURLSearchParamsData* sp);
};

struct UrlDataPool {
    static constexpr size_t kMaxPooled = 32;
    RuntimeURLData* items[kMaxPooled];
    size_t count = 0;

    ~UrlDataPool() {
        for (size_t i = 0; i < count; ++i) {
            delete items[i];
        }
        count = 0;
    }
};

struct UrlspDataPool {
    static constexpr size_t kMaxPooled = 32;
    RuntimeURLSearchParamsData* items[kMaxPooled];
    size_t count = 0;

    ~UrlspDataPool() {
        for (size_t i = 0; i < count; ++i) {
            delete items[i];
        }
        count = 0;
    }
};

thread_local UrlDataPool g_url_data_pool;
thread_local UrlspDataPool g_urlsp_data_pool;

RuntimeURLData* RuntimeURLData::create() {
    if (g_url_data_pool.count > 0) {
        return g_url_data_pool.items[--g_url_data_pool.count];
    }
    return new RuntimeURLData();
}

void RuntimeURLData::recycle(JSRuntime* rt, RuntimeURLData* u) {
    if (u == nullptr) {
        return;
    }
    if (u->search_params_data != nullptr) {
        u->search_params_data->parent_url = nullptr;
        u->search_params_data = nullptr;
    }
    if (u->url != nullptr) {
        ada_free(u->url);
        u->url = nullptr;
    }
    JS_FreeValueRT(rt, u->search_params);
    u->search_params = JS_UNDEFINED;
    if (g_url_data_pool.count < UrlDataPool::kMaxPooled) {
        g_url_data_pool.items[g_url_data_pool.count++] = u;
        return;
    }
    delete u;
}

RuntimeURLSearchParamsData* RuntimeURLSearchParamsData::create() {
    if (g_urlsp_data_pool.count > 0) {
        return g_urlsp_data_pool.items[--g_urlsp_data_pool.count];
    }
    return new RuntimeURLSearchParamsData();
}

void RuntimeURLSearchParamsData::recycle(RuntimeURLSearchParamsData* sp) {
    if (sp == nullptr) {
        return;
    }
    if (sp->parent_url != nullptr) {
        sp->parent_url->search_params_data = nullptr;
        sp->parent_url = nullptr;
    }
    if (sp->params != nullptr) {
        ada_free_search_params(sp->params);
        sp->params = nullptr;
    }
    sp->version = 0;
    if (g_urlsp_data_pool.count < UrlspDataPool::kMaxPooled) {
        g_urlsp_data_pool.items[g_urlsp_data_pool.count++] = sp;
        return;
    }
    delete sp;
}

struct RuntimeURLSearchParamsIterData {
    JSValue target = JS_UNDEFINED;
    void* ada_iter = nullptr;
    uint32_t index = 0;
    uint32_t expected_version = 0;
    uint8_t kind = 0; // 0 = entry, 1 = key, 2 = value
    bool exhausted = false;

    void free_ada_iter() {
        if (ada_iter == nullptr) {
            return;
        }
        if (kind == 0) {
            ada_free_search_params_entries_iter(ada_iter);
        } else if (kind == 1) {
            ada_free_search_params_keys_iter(ada_iter);
        } else {
            ada_free_search_params_values_iter(ada_iter);
        }
        ada_iter = nullptr;
    }

    static RuntimeURLSearchParamsIterData* create();
    static void recycle(JSRuntime* rt, RuntimeURLSearchParamsIterData* it);
};

struct UrlspIterPool {
    static constexpr size_t kMaxPooled = 32;
    RuntimeURLSearchParamsIterData* items[kMaxPooled];
    size_t count = 0;

    ~UrlspIterPool() {
        for (size_t i = 0; i < count; ++i) {
            delete items[i];
        }
        count = 0;
    }
};

thread_local UrlspIterPool g_urlsp_iter_pool;

RuntimeURLSearchParamsIterData* RuntimeURLSearchParamsIterData::create() {
    if (g_urlsp_iter_pool.count > 0) {
        return g_urlsp_iter_pool.items[--g_urlsp_iter_pool.count];
    }
    return new RuntimeURLSearchParamsIterData();
}

void RuntimeURLSearchParamsIterData::recycle(JSRuntime* rt, RuntimeURLSearchParamsIterData* it) {
    if (it == nullptr) {
        return;
    }
    it->free_ada_iter();
    JS_FreeValueRT(rt, it->target);
    it->target = JS_UNDEFINED;
    if (g_urlsp_iter_pool.count < UrlspIterPool::kMaxPooled) {
        it->index = 0;
        it->expected_version = 0;
        it->kind = 0;
        it->exhausted = false;
        g_urlsp_iter_pool.items[g_urlsp_iter_pool.count++] = it;
        return;
    }
    delete it;
}

void url_finalizer(JSRuntime* rt, JSValue val) {
    const JSClassID id = JS_GetClassID(val);
    RuntimeURLData* u = static_cast<RuntimeURLData*>(JS_GetOpaque(val, id));
    if (u != nullptr) {
        RuntimeURLData::recycle(rt, u);
    }
}

void url_gc_mark(JSRuntime* rt, JSValue val, JS_MarkFunc* mark_func) {
    const JSClassID id = JS_GetClassID(val);
    RuntimeURLData* u = static_cast<RuntimeURLData*>(JS_GetOpaque(val, id));
    if (u != nullptr) {
        JS_MarkValue(rt, u->search_params, mark_func);
    }
}

void urlsp_finalizer(JSRuntime*, JSValue val) {
    const JSClassID id = JS_GetClassID(val);
    RuntimeURLSearchParamsData* sp =
        static_cast<RuntimeURLSearchParamsData*>(JS_GetOpaque(val, id));
    if (sp != nullptr) {
        RuntimeURLSearchParamsData::recycle(sp);
    }
}

void urlsp_gc_mark(JSRuntime*, JSValue, JS_MarkFunc*) {}

void urlsp_iter_finalizer(JSRuntime* rt, JSValue val) {
    const JSClassID id = JS_GetClassID(val);
    RuntimeURLSearchParamsIterData* it =
        static_cast<RuntimeURLSearchParamsIterData*>(JS_GetOpaque(val, id));
    if (it != nullptr) {
        RuntimeURLSearchParamsIterData::recycle(rt, it);
    }
}

void urlsp_iter_gc_mark(JSRuntime* rt, JSValue val, JS_MarkFunc* mark_func) {
    const JSClassID id = JS_GetClassID(val);
    RuntimeURLSearchParamsIterData* it =
        static_cast<RuntimeURLSearchParamsIterData*>(JS_GetOpaque(val, id));
    if (it != nullptr) {
        JS_MarkValue(rt, it->target, mark_func);
    }
}

RuntimeURLData* get_url_data(JSContext* ctx, JSValueConst val) {
    if (!JS_IsObject(val)) {
        return nullptr;
    }
    RuntimeClassIds ids;
    if (!lookup_runtime_ids(JS_GetRuntime(ctx), &ids)) {
        return nullptr;
    }
    return static_cast<RuntimeURLData*>(JS_GetOpaque(val, ids.url_id));
}

RuntimeURLSearchParamsData* get_urlsp_data(JSContext* ctx, JSValueConst val) {
    if (!JS_IsObject(val)) {
        return nullptr;
    }
    RuntimeClassIds ids;
    if (!lookup_runtime_ids(JS_GetRuntime(ctx), &ids)) {
        return nullptr;
    }
    return static_cast<RuntimeURLSearchParamsData*>(JS_GetOpaque(val, ids.urlsp_id));
}

RuntimeURLSearchParamsIterData* get_urlsp_iter_data(JSContext* ctx, JSValueConst val) {
    if (!JS_IsObject(val)) {
        return nullptr;
    }
    RuntimeClassIds ids;
    if (!lookup_runtime_ids(JS_GetRuntime(ctx), &ids)) {
        return nullptr;
    }
    return static_cast<RuntimeURLSearchParamsIterData*>(JS_GetOpaque(val, ids.urlsp_iter_id));
}

JSValue resolve_ctor_proto(JSContext* ctx, FetchContextState* st, JSValueConst new_target,
                           JSValueConst default_ctor, JSValueConst default_proto, bool* owned_out) {
    *owned_out = false;
    if (!JS_IsObject(new_target) ||
        JS_VALUE_GET_PTR(new_target) == JS_VALUE_GET_PTR(default_ctor)) {
        return default_proto;
    }
    JSValue sub_proto = JS_GetProperty(ctx, new_target, st->atom_prototype);
    if (JS_IsException(sub_proto)) {
        return JS_EXCEPTION;
    }
    if (JS_IsObject(sub_proto)) {
        *owned_out = true;
        return sub_proto;
    }
    JS_FreeValue(ctx, sub_proto);
    return default_proto;
}

JSValue new_urlsp_object(JSContext* ctx, JSValueConst proto, ada_url_search_params params,
                         RuntimeURLData* parent_url) {
    const RuntimeClassIds ids = ensure_runtime_classes(ctx);
    JSValue obj = JS_NewObjectProtoClass(ctx, proto, ids.urlsp_id);
    if (JS_IsException(obj)) {
        if (params != nullptr) {
            ada_free_search_params(params);
        }
        return obj;
    }
    RuntimeURLSearchParamsData* sp = RuntimeURLSearchParamsData::create();
    sp->params = params;
    sp->parent_url = parent_url;
    sp->version = 0;
    if (parent_url != nullptr) {
        parent_url->search_params_data = sp;
    }
    JS_SetOpaque(obj, sp);
    return obj;
}

void url_sync_search_params(RuntimeURLData* u) {
    RuntimeURLSearchParamsData* sp = u->search_params_data;
    if (sp == nullptr) {
        return;
    }
    ada_string search = ada_get_search(u->url);
    const bool is_empty = search.length == 0 || (search.length == 1 && search.data[0] == '?');
    if (is_empty) {
        if (sp->params != nullptr) {
            ada_free_search_params(sp->params);
            sp->params = nullptr;
            ++sp->version;
        }
    } else {
        if (sp->params == nullptr) {
            sp->params = ada_parse_search_params(search.data, search.length);
        } else {
            ada_search_params_reset(sp->params, search.data, search.length);
        }
        ++sp->version;
    }
}

void urlsp_sync_to_url(RuntimeURLSearchParamsData* sp) {
    if (sp == nullptr || sp->parent_url == nullptr || sp->parent_url->url == nullptr) {
        return;
    }
    RuntimeURLData* u = sp->parent_url;
    if (sp->params == nullptr) {
        ada_clear_search(u->url);
        return;
    }
    ada_owned_string str = ada_search_params_to_string(sp->params);
    if (str.length == 0) {
        ada_clear_search(u->url);
    } else {
        ada_set_search(u->url, str.data, str.length);
    }
    ada_free_owned_string(str);
}

inline JSValue ada_str_to_js(JSContext* ctx, ada_string s) {
    if (s.length == 0) {
        FetchContextState* st = get_fetch_state(ctx);
        if (st != nullptr && !JS_IsUndefined(st->str_empty)) {
            return JS_DupValue(ctx, st->str_empty);
        }
    }
    return JS_NewStringLen(ctx, s.data, s.length);
}

inline JSValue ada_str_to_js_cached(JSContext* ctx, FetchContextState* st, ada_string s) {
    if (s.length == 0 && st != nullptr && !JS_IsUndefined(st->str_empty)) {
        return JS_DupValue(ctx, st->str_empty);
    }
    return JS_NewStringLen(ctx, s.data, s.length);
}

JSValue js_urlsp_append(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    RuntimeURLSearchParamsData* sp = get_urlsp_data(ctx, this_val);
    if (sp == nullptr) {
        return JS_ThrowTypeError(ctx, "%s", kIllegalInvocationMessage);
    }
    UsvUtf8Guard k_g;
    if (!k_g.convert(ctx, argc > 0 ? argv[0] : JS_UNDEFINED)) {
        return JS_EXCEPTION;
    }
    UsvUtf8Guard v_g;
    if (!v_g.convert(ctx, argc > 1 ? argv[1] : JS_UNDEFINED)) {
        return JS_EXCEPTION;
    }
    if (sp->params == nullptr) {
        sp->params = ada_parse_search_params("", 0);
    }
    ada_search_params_append(sp->params, k_g.data, k_g.len, v_g.data, v_g.len);
    ++sp->version;
    urlsp_sync_to_url(sp);
    return JS_UNDEFINED;
}

JSValue js_urlsp_delete(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    RuntimeURLSearchParamsData* sp = get_urlsp_data(ctx, this_val);
    if (sp == nullptr) {
        return JS_ThrowTypeError(ctx, "%s", kIllegalInvocationMessage);
    }
    UsvUtf8Guard k_g;
    if (!k_g.convert(ctx, argc > 0 ? argv[0] : JS_UNDEFINED)) {
        return JS_EXCEPTION;
    }
    const bool has_val = argc > 1 && !JS_IsUndefined(argv[1]);
    UsvUtf8Guard v_g;
    if (has_val && !v_g.convert(ctx, argv[1])) {
        return JS_EXCEPTION;
    }
    if (sp->params != nullptr) {
        if (has_val) {
            ada_search_params_remove_value(sp->params, k_g.data, k_g.len, v_g.data, v_g.len);
        } else {
            ada_search_params_remove(sp->params, k_g.data, k_g.len);
        }
        ++sp->version;
    }
    urlsp_sync_to_url(sp);
    return JS_UNDEFINED;
}

JSValue js_urlsp_get(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    RuntimeURLSearchParamsData* sp = get_urlsp_data(ctx, this_val);
    if (sp == nullptr) {
        return JS_ThrowTypeError(ctx, "%s", kIllegalInvocationMessage);
    }
    UsvUtf8Guard k_g;
    if (!k_g.convert(ctx, argc > 0 ? argv[0] : JS_UNDEFINED)) {
        return JS_EXCEPTION;
    }
    if (sp->params == nullptr || !ada_search_params_has(sp->params, k_g.data, k_g.len)) {
        return JS_NULL;
    }
    ada_string val = ada_search_params_get(sp->params, k_g.data, k_g.len);
    return ada_str_to_js(ctx, val);
}

JSValue js_urlsp_get_all(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    RuntimeURLSearchParamsData* sp = get_urlsp_data(ctx, this_val);
    if (sp == nullptr) {
        return JS_ThrowTypeError(ctx, "%s", kIllegalInvocationMessage);
    }
    UsvUtf8Guard k_g;
    if (!k_g.convert(ctx, argc > 0 ? argv[0] : JS_UNDEFINED)) {
        return JS_EXCEPTION;
    }
    JSValue arr = JS_NewArray(ctx);
    if (JS_IsException(arr) || sp->params == nullptr) {
        return arr;
    }
    ada_strings strs = ada_search_params_get_all(sp->params, k_g.data, k_g.len);
    const size_t len = ada_strings_size(strs);
    FetchContextState* st = get_fetch_state(ctx);
    for (size_t i = 0; i < len; ++i) {
        JSValue s = ada_str_to_js_cached(ctx, st, ada_strings_get(strs, i));
        if (JS_IsException(s) || JS_DefinePropertyValueUint32(ctx, arr, static_cast<uint32_t>(i), s,
                                                              JS_PROP_C_W_E) < 0) {
            ada_free_strings(strs);
            JS_FreeValue(ctx, arr);
            return JS_EXCEPTION;
        }
    }
    ada_free_strings(strs);
    return arr;
}

JSValue js_urlsp_has(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    RuntimeURLSearchParamsData* sp = get_urlsp_data(ctx, this_val);
    if (sp == nullptr) {
        return JS_ThrowTypeError(ctx, "%s", kIllegalInvocationMessage);
    }
    UsvUtf8Guard k_g;
    if (!k_g.convert(ctx, argc > 0 ? argv[0] : JS_UNDEFINED)) {
        return JS_EXCEPTION;
    }
    const bool has_val = argc > 1 && !JS_IsUndefined(argv[1]);
    UsvUtf8Guard v_g;
    if (has_val && !v_g.convert(ctx, argv[1])) {
        return JS_EXCEPTION;
    }
    if (sp->params == nullptr) {
        return JS_FALSE;
    }
    const bool result =
        has_val ? ada_search_params_has_value(sp->params, k_g.data, k_g.len, v_g.data, v_g.len)
                : ada_search_params_has(sp->params, k_g.data, k_g.len);
    return JS_NewBool(ctx, result);
}

JSValue js_urlsp_set(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    RuntimeURLSearchParamsData* sp = get_urlsp_data(ctx, this_val);
    if (sp == nullptr) {
        return JS_ThrowTypeError(ctx, "%s", kIllegalInvocationMessage);
    }
    UsvUtf8Guard k_g;
    if (!k_g.convert(ctx, argc > 0 ? argv[0] : JS_UNDEFINED)) {
        return JS_EXCEPTION;
    }
    UsvUtf8Guard v_g;
    if (!v_g.convert(ctx, argc > 1 ? argv[1] : JS_UNDEFINED)) {
        return JS_EXCEPTION;
    }
    if (sp->params == nullptr) {
        sp->params = ada_parse_search_params("", 0);
    }
    ada_search_params_set(sp->params, k_g.data, k_g.len, v_g.data, v_g.len);
    ++sp->version;
    urlsp_sync_to_url(sp);
    return JS_UNDEFINED;
}

JSValue js_urlsp_sort(JSContext* ctx, JSValueConst this_val, int, JSValueConst*) {
    RuntimeURLSearchParamsData* sp = get_urlsp_data(ctx, this_val);
    if (sp == nullptr) {
        return JS_ThrowTypeError(ctx, "%s", kIllegalInvocationMessage);
    }
    if (sp->params != nullptr) {
        ada_search_params_sort(sp->params);
        ++sp->version;
    }
    urlsp_sync_to_url(sp);
    return JS_UNDEFINED;
}

JSValue js_urlsp_to_string(JSContext* ctx, JSValueConst this_val, int, JSValueConst*) {
    RuntimeURLSearchParamsData* sp = get_urlsp_data(ctx, this_val);
    if (sp == nullptr) {
        return JS_ThrowTypeError(ctx, "%s", kIllegalInvocationMessage);
    }
    FetchContextState* st = get_fetch_state(ctx);
    if (sp->params == nullptr) {
        return (st != nullptr && !JS_IsUndefined(st->str_empty)) ? JS_DupValue(ctx, st->str_empty)
                                                                 : JS_NewStringLen(ctx, "", 0);
    }
    ada_owned_string str = ada_search_params_to_string(sp->params);
    JSValue out = str.length == 0 && st != nullptr && !JS_IsUndefined(st->str_empty)
                      ? JS_DupValue(ctx, st->str_empty)
                      : JS_NewStringLen(ctx, str.data, str.length);
    ada_free_owned_string(str);
    return out;
}

JSValue js_urlsp_get_size(JSContext* ctx, JSValueConst this_val, int, JSValueConst*) {
    RuntimeURLSearchParamsData* sp = get_urlsp_data(ctx, this_val);
    if (sp == nullptr) {
        return JS_ThrowTypeError(ctx, "%s", kIllegalInvocationMessage);
    }
    if (sp->params == nullptr) {
        return JS_NewUint32(ctx, 0);
    }
    return JS_NewUint32(ctx, static_cast<uint32_t>(ada_search_params_size(sp->params)));
}

JSValue make_iter_result(JSContext* ctx, FetchContextState* st, JSValue value, bool done) {
    JSValue res = JS_NewObject(ctx);
    if (JS_IsException(res)) {
        JS_FreeValue(ctx, value);
        return res;
    }
    if (JS_DefinePropertyValue(ctx, res, st->atom_value, value, JS_PROP_C_W_E) < 0) {
        JS_FreeValue(ctx, res);
        return JS_EXCEPTION;
    }
    if (JS_DefinePropertyValue(ctx, res, st->atom_done, done ? JS_TRUE : JS_FALSE, JS_PROP_C_W_E) <
        0) {
        JS_FreeValue(ctx, res);
        return JS_EXCEPTION;
    }
    return res;
}

JSValue js_urlsp_iter_next(JSContext* ctx, JSValueConst this_val, int, JSValueConst*) {
    RuntimeURLSearchParamsIterData* it = get_urlsp_iter_data(ctx, this_val);
    if (it == nullptr) {
        return JS_ThrowTypeError(ctx, "%s", kIllegalInvocationMessage);
    }
    FetchContextState* st = get_fetch_state(ctx);
    if (st == nullptr) {
        return JS_ThrowInternalError(ctx, "fetch context state missing");
    }
    if (JS_IsUndefined(it->target)) {
        return make_iter_result(ctx, st, JS_UNDEFINED, true);
    }
    RuntimeURLSearchParamsData* sp = get_urlsp_data(ctx, it->target);
    if (sp == nullptr) {
        it->free_ada_iter();
        JS_FreeValue(ctx, it->target);
        it->target = JS_UNDEFINED;
        it->exhausted = true;
        return make_iter_result(ctx, st, JS_UNDEFINED, true);
    }
    if (sp->params == nullptr) {
        it->free_ada_iter();
        it->exhausted = true;
        it->expected_version = sp->version;
        return make_iter_result(ctx, st, JS_UNDEFINED, true);
    }
    if (it->exhausted && it->expected_version == sp->version) {
        return make_iter_result(ctx, st, JS_UNDEFINED, true);
    }
    if (it->ada_iter == nullptr || it->expected_version != sp->version) {
        it->free_ada_iter();
        if (it->kind == 0) {
            it->ada_iter = ada_search_params_get_entries(sp->params);
            for (uint32_t i = 0;
                 i < it->index && ada_search_params_entries_iter_has_next(it->ada_iter); ++i) {
                (void)ada_search_params_entries_iter_next(it->ada_iter);
            }
        } else if (it->kind == 1) {
            it->ada_iter = ada_search_params_get_keys(sp->params);
            for (uint32_t i = 0;
                 i < it->index && ada_search_params_keys_iter_has_next(it->ada_iter); ++i) {
                (void)ada_search_params_keys_iter_next(it->ada_iter);
            }
        } else {
            it->ada_iter = ada_search_params_get_values(sp->params);
            for (uint32_t i = 0;
                 i < it->index && ada_search_params_values_iter_has_next(it->ada_iter); ++i) {
                (void)ada_search_params_values_iter_next(it->ada_iter);
            }
        }
        it->expected_version = sp->version;
        it->exhausted = false;
    }

    if (it->kind == 0) {
        if (!ada_search_params_entries_iter_has_next(it->ada_iter)) {
            it->free_ada_iter();
            it->exhausted = true;
            it->expected_version = sp->version;
            return make_iter_result(ctx, st, JS_UNDEFINED, true);
        }
        ada_string_pair pair = ada_search_params_entries_iter_next(it->ada_iter);
        ++it->index;
        JSValue k = ada_str_to_js_cached(ctx, st, pair.key);
        JSValue v = ada_str_to_js_cached(ctx, st, pair.value);
        if (JS_IsException(k) || JS_IsException(v)) {
            JS_FreeValue(ctx, k);
            JS_FreeValue(ctx, v);
            return JS_EXCEPTION;
        }
        JSValue pair_vals[2] = {k, v};
        JSValue arr = JS_NewArrayFrom(ctx, 2, pair_vals);
        if (JS_IsException(arr)) {
            return JS_EXCEPTION;
        }
        return make_iter_result(ctx, st, arr, false);
    }
    if (it->kind == 1) {
        if (!ada_search_params_keys_iter_has_next(it->ada_iter)) {
            it->free_ada_iter();
            it->exhausted = true;
            it->expected_version = sp->version;
            return make_iter_result(ctx, st, JS_UNDEFINED, true);
        }
        ada_string key = ada_search_params_keys_iter_next(it->ada_iter);
        ++it->index;
        JSValue k = ada_str_to_js_cached(ctx, st, key);
        if (JS_IsException(k)) {
            return JS_EXCEPTION;
        }
        return make_iter_result(ctx, st, k, false);
    }
    if (!ada_search_params_values_iter_has_next(it->ada_iter)) {
        it->free_ada_iter();
        it->exhausted = true;
        it->expected_version = sp->version;
        return make_iter_result(ctx, st, JS_UNDEFINED, true);
    }
    ada_string val = ada_search_params_values_iter_next(it->ada_iter);
    ++it->index;
    JSValue v = ada_str_to_js_cached(ctx, st, val);
    if (JS_IsException(v)) {
        return JS_EXCEPTION;
    }
    return make_iter_result(ctx, st, v, false);
}

JSValue js_urlsp_create_iter(JSContext* ctx, JSValueConst this_val, int, JSValueConst*, int magic) {
    RuntimeURLSearchParamsData* sp = get_urlsp_data(ctx, this_val);
    if (sp == nullptr) {
        return JS_ThrowTypeError(ctx, "%s", kIllegalInvocationMessage);
    }
    FetchContextState* st = get_fetch_state(ctx);
    const RuntimeClassIds ids = ensure_runtime_classes(ctx);
    if (st == nullptr || !JS_IsObject(st->urlsp_iter_proto)) {
        return JS_ThrowInternalError(ctx, "URLSearchParams iterator prototype missing");
    }
    JSValue obj = JS_NewObjectProtoClass(ctx, st->urlsp_iter_proto, ids.urlsp_iter_id);
    if (JS_IsException(obj)) {
        return obj;
    }
    RuntimeURLSearchParamsIterData* it = RuntimeURLSearchParamsIterData::create();
    it->kind = static_cast<uint8_t>(magic);
    it->index = 0;
    it->ada_iter = nullptr;
    it->expected_version = 0;
    // Keep target ref so live mutations before first .next() are observed while still
    // avoiding any ada allocation when sp->params == nullptr.
    it->target = JS_DupValue(ctx, this_val);
    JS_SetOpaque(obj, it);
    return obj;
}

JSValue js_urlsp_for_each(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    RuntimeURLSearchParamsData* sp = get_urlsp_data(ctx, this_val);
    if (sp == nullptr) {
        return JS_ThrowTypeError(ctx, "%s", kIllegalInvocationMessage);
    }
    if (argc < 1 || !JS_IsFunction(ctx, argv[0])) {
        return JS_ThrowTypeError(
            ctx,
            "Failed to execute 'forEach' on 'URLSearchParams': parameter 1 is not of type 'function'.");
    }
    if (sp->params == nullptr) {
        return JS_UNDEFINED;
    }
    FetchContextState* st = get_fetch_state(ctx);
    JSValueConst callback = argv[0];
    JSValueConst this_arg = argc > 1 ? argv[1] : JS_UNDEFINED;
    ada_url_search_params_entries_iter iter = nullptr;
    uint32_t expected_version = 0;
    uint32_t index = 0;
    while (sp->params != nullptr) {
        if (iter == nullptr || expected_version != sp->version) {
            if (iter != nullptr) {
                ada_free_search_params_entries_iter(iter);
            }
            iter = ada_search_params_get_entries(sp->params);
            for (uint32_t i = 0; i < index && ada_search_params_entries_iter_has_next(iter); ++i) {
                (void)ada_search_params_entries_iter_next(iter);
            }
            expected_version = sp->version;
        }
        if (!ada_search_params_entries_iter_has_next(iter)) {
            break;
        }
        ada_string_pair pair = ada_search_params_entries_iter_next(iter);
        ++index;
        JSValue v = ada_str_to_js_cached(ctx, st, pair.value);
        JSValue k = ada_str_to_js_cached(ctx, st, pair.key);
        if (JS_IsException(v) || JS_IsException(k)) {
            JS_FreeValue(ctx, v);
            JS_FreeValue(ctx, k);
            ada_free_search_params_entries_iter(iter);
            return JS_EXCEPTION;
        }
        JSValue call_args[3] = {v, k, this_val};
        JSValue ret = JS_Call(ctx, callback, this_arg, 3, call_args);
        JS_FreeValue(ctx, v);
        JS_FreeValue(ctx, k);
        if (JS_IsException(ret)) {
            ada_free_search_params_entries_iter(iter);
            return JS_EXCEPTION;
        }
        JS_FreeValue(ctx, ret);
    }
    if (iter != nullptr) {
        ada_free_search_params_entries_iter(iter);
    }
    return JS_UNDEFINED;
}

JSValue js_workerlet_urlsp_ctor(JSContext* ctx, JSValueConst new_target, int argc,
                                JSValueConst* argv) {
    FetchContextState* st = get_fetch_state(ctx);
    if (st == nullptr || !JS_IsObject(st->urlsp_proto)) {
        return JS_ThrowInternalError(ctx, "URLSearchParams runtime not initialized");
    }
    bool owned_proto = false;
    JSValue proto =
        resolve_ctor_proto(ctx, st, new_target, st->urlsp_ctor, st->urlsp_proto, &owned_proto);
    if (JS_IsException(proto)) {
        return JS_EXCEPTION;
    }

    ada_url_search_params params = nullptr;
    if (argc > 0 && !JS_IsUndefined(argv[0])) {
        if (JS_IsObject(argv[0])) {
            // Read @@iterator at most once so getters/mutations on init[Symbol.iterator]
            // are observed identically to WebIDL sequence<sequence<USVString>> conversion.
            JSValue iter_prop = JS_UNDEFINED;
            if (st->atom_Symbol_iterator != JS_ATOM_NULL) {
                iter_prop = JS_GetProperty(ctx, argv[0], st->atom_Symbol_iterator);
                if (JS_IsException(iter_prop)) {
                    if (owned_proto) {
                        JS_FreeValue(ctx, proto);
                    }
                    return JS_EXCEPTION;
                }
            }
            RuntimeURLSearchParamsData* other = get_urlsp_data(ctx, argv[0]);
            bool fast_copy = false;
            if (other != nullptr && JS_IsObject(st->urlsp_entries_fn) && JS_IsObject(iter_prop) &&
                JS_VALUE_GET_PTR(iter_prop) == JS_VALUE_GET_PTR(st->urlsp_entries_fn) &&
                JS_IsObject(st->urlsp_iter_proto) && JS_IsObject(st->urlsp_iter_next_fn) &&
                st->atom_next != JS_ATOM_NULL) {
                JSPropertyDescriptor desc;
                const int has_own =
                    JS_GetOwnProperty(ctx, &desc, st->urlsp_iter_proto, st->atom_next);
                if (has_own > 0) {
                    fast_copy =
                        !(desc.flags & JS_PROP_GETSET) && JS_IsObject(desc.value) &&
                        JS_VALUE_GET_PTR(desc.value) == JS_VALUE_GET_PTR(st->urlsp_iter_next_fn);
                    free_prop_desc(ctx, desc);
                }
            }
            if (fast_copy) {
                JS_FreeValue(ctx, iter_prop);
                if (other->params != nullptr) {
                    params = ada_parse_search_params("", 0);
                    ada_url_search_params_entries_iter iter =
                        ada_search_params_get_entries(other->params);
                    while (ada_search_params_entries_iter_has_next(iter)) {
                        ada_string_pair pair = ada_search_params_entries_iter_next(iter);
                        ada_search_params_append(params, pair.key.data, pair.key.length,
                                                 pair.value.data, pair.value.length);
                    }
                    ada_free_search_params_entries_iter(iter);
                }
            } else {
                if (!JS_IsFunction(ctx, st->urlsp_init_slow)) {
                    JS_FreeValue(ctx, iter_prop);
                    if (owned_proto) {
                        JS_FreeValue(ctx, proto);
                    }
                    return JS_ThrowInternalError(ctx, "URLSearchParams slow init helper missing");
                }
                JSValue call_args[2] = {argv[0], iter_prop};
                JSValue pairs = JS_Call(ctx, st->urlsp_init_slow, JS_UNDEFINED, 2, call_args);
                JS_FreeValue(ctx, iter_prop);
                if (JS_IsException(pairs)) {
                    if (owned_proto) {
                        JS_FreeValue(ctx, proto);
                    }
                    return JS_EXCEPTION;
                }
                JSValue len_val = JS_GetProperty(ctx, pairs, st->atom_length);
                int64_t count = 0;
                if (JS_IsException(len_val) || JS_ToInt64(ctx, &count, len_val) < 0) {
                    JS_FreeValue(ctx, len_val);
                    JS_FreeValue(ctx, pairs);
                    if (owned_proto) {
                        JS_FreeValue(ctx, proto);
                    }
                    return JS_EXCEPTION;
                }
                JS_FreeValue(ctx, len_val);
                if (count > 0) {
                    params = ada_parse_search_params("", 0);
                    for (int64_t i = 0; i < count; ++i) {
                        JSValue pair = JS_GetPropertyInt64(ctx, pairs, i);
                        JSValue k_val = JS_IsException(pair) ? JS_EXCEPTION
                                                             : JS_GetPropertyUint32(ctx, pair, 0);
                        JSValue v_val = JS_IsException(k_val) ? JS_EXCEPTION
                                                              : JS_GetPropertyUint32(ctx, pair, 1);
                        size_t klen = 0;
                        const char* kptr =
                            JS_IsException(v_val) ? nullptr : JS_ToCStringLen(ctx, &klen, k_val);
                        size_t vlen = 0;
                        const char* vptr =
                            kptr == nullptr ? nullptr : JS_ToCStringLen(ctx, &vlen, v_val);
                        if (kptr != nullptr && vptr != nullptr) {
                            ada_search_params_append(params, kptr, klen, vptr, vlen);
                        }
                        if (vptr != nullptr) {
                            JS_FreeCString(ctx, vptr);
                        }
                        if (kptr != nullptr) {
                            JS_FreeCString(ctx, kptr);
                        }
                        JS_FreeValue(ctx, v_val);
                        JS_FreeValue(ctx, k_val);
                        JS_FreeValue(ctx, pair);
                        if (kptr == nullptr || vptr == nullptr) {
                            ada_free_search_params(params);
                            JS_FreeValue(ctx, pairs);
                            if (owned_proto) {
                                JS_FreeValue(ctx, proto);
                            }
                            return JS_EXCEPTION;
                        }
                    }
                }
                JS_FreeValue(ctx, pairs);
            }
        } else {
            UsvUtf8Guard g;
            if (!g.convert(ctx, argv[0])) {
                if (owned_proto) {
                    JS_FreeValue(ctx, proto);
                }
                return JS_EXCEPTION;
            }
            const bool is_empty = g.len == 0 || (g.len == 1 && g.data[0] == '?');
            if (!is_empty) {
                params = ada_parse_search_params(g.data, g.len);
            }
        }
    }

    JSValue obj = new_urlsp_object(ctx, proto, params, nullptr);
    if (owned_proto) {
        JS_FreeValue(ctx, proto);
    }
    return obj;
}

} // namespace

JSValue js_workerlet_install_urlsp_runtime(JSContext* ctx, JSValueConst, int argc,
                                           JSValueConst* argv) {
    if (argc < 4 || !JS_IsFunction(ctx, argv[0]) || !JS_IsObject(argv[1])) {
        return JS_ThrowTypeError(ctx, "invalid URLSearchParams runtime setup arguments");
    }

    const RuntimeClassIds ids = ensure_runtime_classes(ctx);
    FetchContextState* st = ensure_fetch_state(ctx);
    if (st == nullptr) {
        return JS_ThrowInternalError(ctx, "failed to initialize fetch context state");
    }

    JSAtom sym_iter_atom = JS_ValueToAtom(ctx, argv[2]);
    JSAtom sym_tag_atom = JS_ValueToAtom(ctx, argv[3]);
    if (st->atom_Symbol_iterator == JS_ATOM_NULL && sym_iter_atom != JS_ATOM_NULL) {
        st->atom_Symbol_iterator = JS_DupAtom(ctx, sym_iter_atom);
    }

    // URLSearchParams Iterator prototype
    JSValue iter_proto = JS_NewObjectProto(ctx, argv[1]);
    if (JS_IsException(iter_proto)) {
        if (sym_iter_atom != JS_ATOM_NULL) {
            JS_FreeAtom(ctx, sym_iter_atom);
        }
        if (sym_tag_atom != JS_ATOM_NULL) {
            JS_FreeAtom(ctx, sym_tag_atom);
        }
        return JS_EXCEPTION;
    }
    JSValue next_fn = JS_NewCFunction(ctx, js_urlsp_iter_next, "next", 0);
    if (JS_IsException(next_fn) ||
        JS_DefinePropertyValueStr(ctx, iter_proto, "next", JS_DupValue(ctx, next_fn),
                                  JS_PROP_C_W_E) < 0) {
        JS_FreeValue(ctx, next_fn);
        JS_FreeValue(ctx, iter_proto);
        if (sym_iter_atom != JS_ATOM_NULL) {
            JS_FreeAtom(ctx, sym_iter_atom);
        }
        if (sym_tag_atom != JS_ATOM_NULL) {
            JS_FreeAtom(ctx, sym_tag_atom);
        }
        return JS_EXCEPTION;
    }
    replace_val(ctx, &st->urlsp_iter_next_fn, next_fn);
    JS_FreeValue(ctx, next_fn);
    if (sym_tag_atom != JS_ATOM_NULL) {
        JSValue tag = JS_NewString(ctx, "URLSearchParams Iterator");
        if (JS_IsException(tag) ||
            JS_DefinePropertyValue(ctx, iter_proto, sym_tag_atom, tag, JS_PROP_CONFIGURABLE) < 0) {
            JS_FreeValue(ctx, iter_proto);
            if (sym_iter_atom != JS_ATOM_NULL) {
                JS_FreeAtom(ctx, sym_iter_atom);
            }
            JS_FreeAtom(ctx, sym_tag_atom);
            return JS_EXCEPTION;
        }
    }

    // URLSearchParams prototype & constructor
    JSValue proto = JS_NewObject(ctx);
    JSValue ctor = JS_NewCFunction2(ctx, js_workerlet_urlsp_ctor, "URLSearchParams", 0,
                                    JS_CFUNC_constructor, 0);
    if (JS_IsException(proto) || JS_IsException(ctor)) {
        JS_FreeValue(ctx, iter_proto);
        JS_FreeValue(ctx, proto);
        JS_FreeValue(ctx, ctor);
        if (sym_iter_atom != JS_ATOM_NULL) {
            JS_FreeAtom(ctx, sym_iter_atom);
        }
        if (sym_tag_atom != JS_ATOM_NULL) {
            JS_FreeAtom(ctx, sym_tag_atom);
        }
        return JS_EXCEPTION;
    }
    JS_SetConstructor(ctx, ctor, proto);
    JS_SetClassProto(ctx, ids.urlsp_id, JS_DupValue(ctx, proto));

    struct MethodDef {
        const char* name;
        JSCFunction* fn;
        int length;
    };
    static const MethodDef kMethods[] = {
        {"append", js_urlsp_append, 2},    {"delete", js_urlsp_delete, 1},
        {"get", js_urlsp_get, 1},          {"getAll", js_urlsp_get_all, 1},
        {"has", js_urlsp_has, 1},          {"set", js_urlsp_set, 2},
        {"sort", js_urlsp_sort, 0},        {"toString", js_urlsp_to_string, 0},
        {"forEach", js_urlsp_for_each, 1},
    };
    bool ok = true;
    for (size_t i = 0; ok && i < sizeof(kMethods) / sizeof(kMethods[0]); ++i) {
        JSValue fn = JS_NewCFunction(ctx, kMethods[i].fn, kMethods[i].name, kMethods[i].length);
        if (JS_IsException(fn) ||
            JS_DefinePropertyValueStr(ctx, proto, kMethods[i].name, fn,
                                      JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0) {
            ok = false;
        }
    }
    JSValue entries_fn = JS_UNDEFINED;
    if (ok) {
        entries_fn = JS_NewCFunctionMagic(ctx, js_urlsp_create_iter, "entries", 0,
                                          JS_CFUNC_generic_magic, 0);
        if (JS_IsException(entries_fn)) {
            ok = false;
        } else {
            replace_val(ctx, &st->urlsp_entries_fn, entries_fn);
            JSValue entries_alias =
                sym_iter_atom != JS_ATOM_NULL ? JS_DupValue(ctx, entries_fn) : JS_UNDEFINED;
            if (JS_DefinePropertyValueStr(ctx, proto, "entries", entries_fn,
                                          JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0) {
                JS_FreeValue(ctx, entries_alias);
                ok = false;
            } else if (sym_iter_atom != JS_ATOM_NULL &&
                       JS_DefinePropertyValue(ctx, proto, sym_iter_atom, entries_alias,
                                              JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0) {
                ok = false;
            }
        }
    }
    if (ok) {
        JSValue keys_fn =
            JS_NewCFunctionMagic(ctx, js_urlsp_create_iter, "keys", 0, JS_CFUNC_generic_magic, 1);
        if (JS_IsException(keys_fn) ||
            JS_DefinePropertyValueStr(ctx, proto, "keys", keys_fn,
                                      JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0) {
            ok = false;
        }
    }
    if (ok) {
        JSValue values_fn =
            JS_NewCFunctionMagic(ctx, js_urlsp_create_iter, "values", 0, JS_CFUNC_generic_magic, 2);
        if (JS_IsException(values_fn) ||
            JS_DefinePropertyValueStr(ctx, proto, "values", values_fn,
                                      JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0) {
            ok = false;
        }
    }
    if (ok) {
        JSValue size_get = JS_NewCFunction(ctx, js_urlsp_get_size, "get size", 0);
        if (JS_IsException(size_get)) {
            ok = false;
        } else {
            JSAtom size_atom = JS_NewAtomLen(ctx, "size", 4);
            const int r = JS_DefinePropertyGetSet(ctx, proto, size_atom, size_get, JS_UNDEFINED,
                                                  JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
            JS_FreeAtom(ctx, size_atom);
            if (r < 0) {
                ok = false;
            }
        }
    }
    if (ok && sym_tag_atom != JS_ATOM_NULL) {
        JSValue tag = JS_NewString(ctx, "URLSearchParams");
        if (JS_IsException(tag) ||
            JS_DefinePropertyValue(ctx, proto, sym_tag_atom, tag, JS_PROP_CONFIGURABLE) < 0) {
            ok = false;
        }
    }
    if (sym_iter_atom != JS_ATOM_NULL) {
        JS_FreeAtom(ctx, sym_iter_atom);
    }
    if (sym_tag_atom != JS_ATOM_NULL) {
        JS_FreeAtom(ctx, sym_tag_atom);
    }
    if (!ok) {
        JS_FreeValue(ctx, iter_proto);
        JS_FreeValue(ctx, proto);
        JS_FreeValue(ctx, ctor);
        return JS_EXCEPTION;
    }

    replace_val(ctx, &st->urlsp_init_slow, argv[0]);
    replace_val(ctx, &st->urlsp_iter_proto, iter_proto);
    replace_val(ctx, &st->urlsp_proto, proto);
    replace_val(ctx, &st->urlsp_ctor, ctor);
    JS_FreeValue(ctx, iter_proto);
    JS_FreeValue(ctx, proto);
    return ctor;
}

namespace {

// --- Native C++ URL ---

#define WORKERLET_URL_GETTER(field)                                                                \
    JSValue js_url_get_##field(JSContext* ctx, JSValueConst this_val, int, JSValueConst*) {        \
        RuntimeURLData* u = get_url_data(ctx, this_val);                                           \
        if (u == nullptr) {                                                                        \
            return JS_ThrowTypeError(ctx, "%s", kIllegalInvocationMessage);                        \
        }                                                                                          \
        return ada_str_to_js(ctx, ada_get_##field(u->url));                                        \
    }

WORKERLET_URL_GETTER(href)
WORKERLET_URL_GETTER(protocol)
WORKERLET_URL_GETTER(username)
WORKERLET_URL_GETTER(password)
WORKERLET_URL_GETTER(host)
WORKERLET_URL_GETTER(hostname)
WORKERLET_URL_GETTER(port)
WORKERLET_URL_GETTER(pathname)
WORKERLET_URL_GETTER(search)
WORKERLET_URL_GETTER(hash)
#undef WORKERLET_URL_GETTER

JSValue js_url_get_origin(JSContext* ctx, JSValueConst this_val, int, JSValueConst*) {
    RuntimeURLData* u = get_url_data(ctx, this_val);
    if (u == nullptr) {
        return JS_ThrowTypeError(ctx, "%s", kIllegalInvocationMessage);
    }
    ada_owned_string s = ada_get_origin(u->url);
    JSValue out = JS_NewStringLen(ctx, s.data, s.length);
    ada_free_owned_string(s);
    return out;
}

JSValue js_url_get_search_params(JSContext* ctx, JSValueConst this_val, int, JSValueConst*) {
    RuntimeURLData* u = get_url_data(ctx, this_val);
    if (u == nullptr) {
        return JS_ThrowTypeError(ctx, "%s", kIllegalInvocationMessage);
    }
    if (JS_IsUndefined(u->search_params)) {
        FetchContextState* st = get_fetch_state(ctx);
        if (st == nullptr || !JS_IsObject(st->urlsp_proto)) {
            return JS_ThrowInternalError(ctx, "URLSearchParams runtime not initialized");
        }
        ada_string search = ada_get_search(u->url);
        const bool is_empty = search.length == 0 || (search.length == 1 && search.data[0] == '?');
        // Empty query fast path: params = nullptr (zero ada allocation!).
        ada_url_search_params params =
            is_empty ? nullptr : ada_parse_search_params(search.data, search.length);
        JSValue sp_obj = new_urlsp_object(ctx, st->urlsp_proto, params, u);
        if (JS_IsException(sp_obj)) {
            return JS_EXCEPTION;
        }
        u->search_params = sp_obj;
    }
    return JS_DupValue(ctx, u->search_params);
}

JSValue js_url_set_href(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    RuntimeURLData* u = get_url_data(ctx, this_val);
    if (u == nullptr) {
        return JS_ThrowTypeError(ctx, "%s", kIllegalInvocationMessage);
    }
    UsvUtf8Guard g;
    if (!g.convert(ctx, argc > 0 ? argv[0] : JS_UNDEFINED)) {
        return JS_EXCEPTION;
    }
    if (!ada_set_href(u->url, g.data, g.len)) {
        return JS_ThrowTypeError(ctx, "Invalid URL");
    }
    url_sync_search_params(u);
    return JS_UNDEFINED;
}

#define WORKERLET_URL_SETTER(field)                                                                \
    JSValue js_url_set_##field(JSContext* ctx, JSValueConst this_val, int argc,                    \
                               JSValueConst* argv) {                                               \
        RuntimeURLData* u = get_url_data(ctx, this_val);                                           \
        if (u == nullptr) {                                                                        \
            return JS_ThrowTypeError(ctx, "%s", kIllegalInvocationMessage);                        \
        }                                                                                          \
        UsvUtf8Guard g;                                                                            \
        if (!g.convert(ctx, argc > 0 ? argv[0] : JS_UNDEFINED)) {                                  \
            return JS_EXCEPTION;                                                                   \
        }                                                                                          \
        ada_set_##field(u->url, g.data, g.len);                                                    \
        return JS_UNDEFINED;                                                                       \
    }

WORKERLET_URL_SETTER(protocol)
WORKERLET_URL_SETTER(username)
WORKERLET_URL_SETTER(password)
WORKERLET_URL_SETTER(host)
WORKERLET_URL_SETTER(hostname)
WORKERLET_URL_SETTER(port)
WORKERLET_URL_SETTER(pathname)
WORKERLET_URL_SETTER(hash)
#undef WORKERLET_URL_SETTER

JSValue js_url_set_search(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    RuntimeURLData* u = get_url_data(ctx, this_val);
    if (u == nullptr) {
        return JS_ThrowTypeError(ctx, "%s", kIllegalInvocationMessage);
    }
    UsvUtf8Guard g;
    if (!g.convert(ctx, argc > 0 ? argv[0] : JS_UNDEFINED)) {
        return JS_EXCEPTION;
    }
    ada_set_search(u->url, g.data, g.len);
    url_sync_search_params(u);
    return JS_UNDEFINED;
}

JSValue js_url_to_string(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    return js_url_get_href(ctx, this_val, argc, argv);
}

JSValue construct_url_impl(JSContext* ctx, FetchContextState* st, JSValueConst new_target, int argc,
                           JSValueConst* argv) {
    if (argc == 0) {
        return JS_ThrowTypeError(ctx, "Failed to construct 'URL': 1 argument required");
    }
    UsvUtf8Guard input_g;
    if (!input_g.convert(ctx, argv[0])) {
        return JS_EXCEPTION;
    }
    const bool has_base = argc >= 2 && !JS_IsUndefined(argv[1]);
    ada_url url = nullptr;
    if (has_base) {
        UsvUtf8Guard base_g;
        if (!base_g.convert(ctx, argv[1])) {
            return JS_EXCEPTION;
        }
        url = ada_parse_with_base(input_g.data, input_g.len, base_g.data, base_g.len);
    } else {
        url = ada_parse(input_g.data, input_g.len);
    }

    if (ada_is_valid(url)) {
        bool owned_proto = false;
        JSValue proto =
            resolve_ctor_proto(ctx, st, new_target, st->url_ctor, st->url_proto, &owned_proto);
        if (JS_IsException(proto)) {
            ada_free(url);
            return JS_EXCEPTION;
        }
        const RuntimeClassIds ids = ensure_runtime_classes(ctx);
        JSValue obj = JS_NewObjectProtoClass(ctx, proto, ids.url_id);
        if (owned_proto) {
            JS_FreeValue(ctx, proto);
        }
        if (JS_IsException(obj)) {
            ada_free(url);
            return JS_EXCEPTION;
        }
        RuntimeURLData* u = RuntimeURLData::create();
        u->url = url;
        u->search_params = JS_UNDEFINED;
        u->search_params_data = nullptr;
        JS_SetOpaque(obj, u);
        return obj;
    }

    ada_free(url);
    if (!has_base && JS_IsFunction(ctx, st->url_fallback_fn)) {
        JSValue usv_input = JS_NewStringLen(ctx, input_g.data, input_g.len);
        if (JS_IsException(usv_input)) {
            return JS_EXCEPTION;
        }
        JSValue fb_args[2] = {usv_input, new_target};
        JSValue fb_res = JS_Call(ctx, st->url_fallback_fn, JS_UNDEFINED, 2, fb_args);
        JS_FreeValue(ctx, usv_input);
        if (JS_IsException(fb_res)) {
            return JS_EXCEPTION;
        }
        if (!JS_IsUndefined(fb_res)) {
            return fb_res;
        }
    }
    return JS_ThrowTypeError(ctx, "Invalid URL");
}

JSValue js_workerlet_url_ctor(JSContext* ctx, JSValueConst new_target, int argc,
                              JSValueConst* argv) {
    FetchContextState* st = get_fetch_state(ctx);
    if (st == nullptr || !JS_IsObject(st->url_proto)) {
        return JS_ThrowInternalError(ctx, "URL runtime not initialized");
    }
    return construct_url_impl(ctx, st, new_target, argc, argv);
}

JSValue js_workerlet_url_can_parse(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    FetchContextState* st = get_fetch_state(ctx);
    if (st == nullptr || !JS_IsObject(st->url_proto) || argc == 0) {
        return JS_FALSE;
    }
    UsvUtf8Guard input_g;
    if (!input_g.convert(ctx, argv[0])) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        return JS_FALSE;
    }
    const bool has_base = argc >= 2 && !JS_IsUndefined(argv[1]);
    bool ok = false;
    if (has_base) {
        UsvUtf8Guard base_g;
        if (!base_g.convert(ctx, argv[1])) {
            JS_FreeValue(ctx, JS_GetException(ctx));
            return JS_FALSE;
        }
        ok = ada_can_parse_with_base(input_g.data, input_g.len, base_g.data, base_g.len);
    } else {
        ok = ada_can_parse(input_g.data, input_g.len);
    }
    if (ok) {
        return JS_TRUE;
    }
    if (!has_base && JS_IsFunction(ctx, st->url_fallback_fn)) {
        JSValue usv_input = JS_NewStringLen(ctx, input_g.data, input_g.len);
        if (JS_IsException(usv_input)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
            return JS_FALSE;
        }
        JSValue fb_args[2] = {usv_input, st->url_ctor};
        JSValue fb_res = JS_Call(ctx, st->url_fallback_fn, JS_UNDEFINED, 2, fb_args);
        JS_FreeValue(ctx, usv_input);
        if (JS_IsException(fb_res)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
            return JS_FALSE;
        }
        const bool fb_ok = !JS_IsUndefined(fb_res);
        JS_FreeValue(ctx, fb_res);
        return JS_NewBool(ctx, fb_ok);
    }
    return JS_FALSE;
}

JSValue js_workerlet_url_parse(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    FetchContextState* st = get_fetch_state(ctx);
    if (st == nullptr || !JS_IsObject(st->url_proto)) {
        return JS_NULL;
    }
    JSValue obj = construct_url_impl(ctx, st, st->url_ctor, argc, argv);
    if (JS_IsException(obj)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        return JS_NULL;
    }
    return obj;
}

} // namespace

JSValue js_workerlet_install_url_runtime(JSContext* ctx, JSValueConst, int argc,
                                         JSValueConst* argv) {
    if (argc < 2 || !JS_IsFunction(ctx, argv[0])) {
        return JS_ThrowTypeError(ctx, "invalid URL runtime setup arguments");
    }
    const RuntimeClassIds ids = ensure_runtime_classes(ctx);
    FetchContextState* st = ensure_fetch_state(ctx);
    if (st == nullptr) {
        return JS_ThrowInternalError(ctx, "failed to initialize fetch context state");
    }

    JSValue proto = JS_NewObject(ctx);
    JSValue ctor = JS_NewCFunction2(ctx, js_workerlet_url_ctor, "URL", 1, JS_CFUNC_constructor, 0);
    if (JS_IsException(proto) || JS_IsException(ctor)) {
        JS_FreeValue(ctx, proto);
        JS_FreeValue(ctx, ctor);
        return JS_EXCEPTION;
    }
    JS_SetConstructor(ctx, ctor, proto);
    JS_SetClassProto(ctx, ids.url_id, JS_DupValue(ctx, proto));

    struct GetSetDef {
        const char* name;
        const char* get_name;
        JSCFunction* getter;
        const char* set_name;
        JSCFunction* setter;
    };
    static const GetSetDef kAccessors[] = {
        {"href", "get href", js_url_get_href, "set href", js_url_set_href},
        {"origin", "get origin", js_url_get_origin, nullptr, nullptr},
        {"protocol", "get protocol", js_url_get_protocol, "set protocol", js_url_set_protocol},
        {"username", "get username", js_url_get_username, "set username", js_url_set_username},
        {"password", "get password", js_url_get_password, "set password", js_url_set_password},
        {"host", "get host", js_url_get_host, "set host", js_url_set_host},
        {"hostname", "get hostname", js_url_get_hostname, "set hostname", js_url_set_hostname},
        {"port", "get port", js_url_get_port, "set port", js_url_set_port},
        {"pathname", "get pathname", js_url_get_pathname, "set pathname", js_url_set_pathname},
        {"search", "get search", js_url_get_search, "set search", js_url_set_search},
        {"searchParams", "get searchParams", js_url_get_search_params, nullptr, nullptr},
        {"hash", "get hash", js_url_get_hash, "set hash", js_url_set_hash},
    };
    bool ok = true;
    for (size_t i = 0; ok && i < sizeof(kAccessors) / sizeof(kAccessors[0]); ++i) {
        JSValue get_fn = JS_NewCFunction(ctx, kAccessors[i].getter, kAccessors[i].get_name, 0);
        JSValue set_fn = kAccessors[i].setter != nullptr
                             ? JS_NewCFunction(ctx, kAccessors[i].setter, kAccessors[i].set_name, 1)
                             : JS_UNDEFINED;
        if (JS_IsException(get_fn) || JS_IsException(set_fn)) {
            JS_FreeValue(ctx, get_fn);
            JS_FreeValue(ctx, set_fn);
            ok = false;
            break;
        }
        JSAtom prop = JS_NewAtom(ctx, kAccessors[i].name);
        const int r = JS_DefinePropertyGetSet(ctx, proto, prop, get_fn, set_fn,
                                              JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
        JS_FreeAtom(ctx, prop);
        if (r < 0) {
            ok = false;
        }
    }
    if (ok) {
        JSValue to_str = JS_NewCFunction(ctx, js_url_to_string, "toString", 0);
        if (JS_IsException(to_str) ||
            JS_DefinePropertyValueStr(ctx, proto, "toString", to_str,
                                      JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0) {
            ok = false;
        }
    }
    if (ok) {
        JSValue to_json = JS_NewCFunction(ctx, js_url_to_string, "toJSON", 0);
        if (JS_IsException(to_json) ||
            JS_DefinePropertyValueStr(ctx, proto, "toJSON", to_json,
                                      JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0) {
            ok = false;
        }
    }
    if (ok && !JS_IsUndefined(argv[1])) {
        JSAtom sym_tag = JS_ValueToAtom(ctx, argv[1]);
        JSValue tag = JS_NewString(ctx, "URL");
        if (sym_tag == JS_ATOM_NULL || JS_IsException(tag) ||
            JS_DefinePropertyValue(ctx, proto, sym_tag, tag, JS_PROP_CONFIGURABLE) < 0) {
            if (sym_tag == JS_ATOM_NULL) {
                JS_FreeValue(ctx, tag);
            }
            ok = false;
        }
        if (sym_tag != JS_ATOM_NULL) {
            JS_FreeAtom(ctx, sym_tag);
        }
    }
    if (ok) {
        JSValue can_parse = JS_NewCFunction(ctx, js_workerlet_url_can_parse, "canParse", 1);
        if (JS_IsException(can_parse) ||
            JS_DefinePropertyValueStr(ctx, ctor, "canParse", can_parse,
                                      JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0) {
            ok = false;
        }
    }
    if (ok) {
        JSValue parse = JS_NewCFunction(ctx, js_workerlet_url_parse, "parse", 1);
        if (JS_IsException(parse) ||
            JS_DefinePropertyValueStr(ctx, ctor, "parse", parse,
                                      JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0) {
            ok = false;
        }
    }
    if (!ok) {
        JS_FreeValue(ctx, proto);
        JS_FreeValue(ctx, ctor);
        return JS_EXCEPTION;
    }

    replace_val(ctx, &st->url_ctor, ctor);
    replace_val(ctx, &st->url_proto, proto);
    replace_val(ctx, &st->url_fallback_fn, argv[0]);
    JS_FreeValue(ctx, proto);
    return ctor;
}

const JSClassDef kUrlClassDef = {
    "URL", url_finalizer, url_gc_mark, nullptr, nullptr,
};

const JSClassDef kUrlspClassDef = {
    "URLSearchParams", urlsp_finalizer, urlsp_gc_mark, nullptr, nullptr,
};

const JSClassDef kUrlspIterClassDef = {
    "URLSearchParamsIterator", urlsp_iter_finalizer, urlsp_iter_gc_mark, nullptr, nullptr,
};

} // namespace fetch_detail
} // namespace workerlet
