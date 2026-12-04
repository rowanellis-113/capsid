#include "fetch_helpers_internal.h"

extern "C" {
#include <ada_c.h>
}

#include <cmath>
#include <cstring>
#include <string>
#include <vector>

namespace capsid {
namespace fetch_detail {

namespace {

static const char kIllegalInvocationMessage[] = "Illegal invocation";

struct HttpBodySlots {
    bool no_body = true;
    bool body_consumed = false;
    bool body_exposed = false;
    uint8_t body_fast_kind = 0; // 0 = none/stream, 1 = string, 2 = Uint8Array
    int64_t body_size = 0;

    JSValue body_fast_data = JS_NULL;
    JSValue body_stream = JS_NULL;
    JSValue body_init = JS_NULL;
    JSValue pending_commit = JS_NULL;
    JSValue pending_consumed_stream = JS_NULL;

    void mark(JSRuntime* rt, JS_MarkFunc* mark_func) const {
        JS_MarkValue(rt, body_fast_data, mark_func);
        JS_MarkValue(rt, body_stream, mark_func);
        JS_MarkValue(rt, body_init, mark_func);
        JS_MarkValue(rt, pending_commit, mark_func);
        JS_MarkValue(rt, pending_consumed_stream, mark_func);
    }

    void free_rt(JSRuntime* rt) {
        JS_FreeValueRT(rt, body_fast_data);
        JS_FreeValueRT(rt, body_stream);
        JS_FreeValueRT(rt, body_init);
        JS_FreeValueRT(rt, pending_commit);
        JS_FreeValueRT(rt, pending_consumed_stream);
        body_fast_data = JS_NULL;
        body_stream = JS_NULL;
        body_init = JS_NULL;
        pending_commit = JS_NULL;
        pending_consumed_stream = JS_NULL;
    }
};

struct RequestData {
    HeaderBagData* headers_bag = nullptr;
    JSValue headers_obj = JS_NULL;
    JSValue raw_headers = JS_NULL;
    bool raw_headers_canonical = false;

    JSValue url = JS_UNDEFINED;
    JSValue method = JS_UNDEFINED;
    JSValue credentials = JS_UNDEFINED;
    JSValue redirect = JS_UNDEFINED;
    JSValue mode = JS_NULL;
    JSValue referrer = JS_NULL;
    JSValue signal_obj = JS_NULL;
    JSValue signal_state = JS_NULL;
    IncomingRequestSignal incoming_signal;

    HttpBodySlots body;
};

struct ResponseData {
    double status = 200.0;
    bool ok = true;
    bool redirected = false;
    uint8_t type_kind = 0; // 0 = "default", 1 = "error", 2 = custom JSValue

    HeaderBagData* headers_bag = nullptr;
    JSValue headers_obj = JS_NULL;
    JSValue status_text = JS_UNDEFINED;
    JSValue url = JS_UNDEFINED;
    JSValue type_js = JS_UNDEFINED;
    JSValue web_socket = JS_NULL;

    HttpBodySlots body;
};

struct HttpObjectPools {
    static constexpr size_t kMaxPooled = 64;
    RequestData* requests[kMaxPooled];
    ResponseData* responses[kMaxPooled];
    size_t request_count = 0;
    size_t response_count = 0;

    ~HttpObjectPools() {
        for (size_t i = 0; i < request_count; ++i) {
            delete requests[i];
        }
        for (size_t i = 0; i < response_count; ++i) {
            delete responses[i];
        }
        request_count = 0;
        response_count = 0;
    }
};

thread_local HttpObjectPools g_http_object_pools;

inline RequestData* alloc_request_data() {
    if (g_http_object_pools.request_count > 0) {
        return g_http_object_pools.requests[--g_http_object_pools.request_count];
    }
    return new RequestData();
}

inline void free_request_data(RequestData* d) {
    if (g_http_object_pools.request_count < HttpObjectPools::kMaxPooled) {
        d->headers_bag = nullptr;
        d->headers_obj = JS_NULL;
        d->raw_headers = JS_NULL;
        d->raw_headers_canonical = false;
        d->url = JS_UNDEFINED;
        d->method = JS_UNDEFINED;
        d->credentials = JS_UNDEFINED;
        d->redirect = JS_UNDEFINED;
        d->mode = JS_NULL;
        d->referrer = JS_NULL;
        d->signal_obj = JS_NULL;
        d->signal_state = JS_NULL;
        d->incoming_signal.clear();
        d->body = HttpBodySlots();
        g_http_object_pools.requests[g_http_object_pools.request_count++] = d;
        return;
    }
    delete d;
}

inline ResponseData* alloc_response_data() {
    if (g_http_object_pools.response_count > 0) {
        return g_http_object_pools.responses[--g_http_object_pools.response_count];
    }
    return new ResponseData();
}

inline void free_response_data(ResponseData* d) {
    if (g_http_object_pools.response_count < HttpObjectPools::kMaxPooled) {
        d->status = 200.0;
        d->ok = true;
        d->redirected = false;
        d->type_kind = 0;
        d->headers_bag = nullptr;
        d->headers_obj = JS_NULL;
        d->status_text = JS_UNDEFINED;
        d->url = JS_UNDEFINED;
        d->type_js = JS_UNDEFINED;
        d->web_socket = JS_NULL;
        d->body = HttpBodySlots();
        g_http_object_pools.responses[g_http_object_pools.response_count++] = d;
        return;
    }
    delete d;
}

void request_gc_mark(JSRuntime* rt, JSValue val, JS_MarkFunc* mark_func) {
    const JSClassID id = JS_GetClassID(val);
    RequestData* d = static_cast<RequestData*>(JS_GetOpaque(val, id));
    if (d == nullptr) {
        return;
    }
    JS_MarkValue(rt, d->headers_obj, mark_func);
    JS_MarkValue(rt, d->raw_headers, mark_func);
    JS_MarkValue(rt, d->url, mark_func);
    JS_MarkValue(rt, d->method, mark_func);
    JS_MarkValue(rt, d->credentials, mark_func);
    JS_MarkValue(rt, d->redirect, mark_func);
    JS_MarkValue(rt, d->mode, mark_func);
    JS_MarkValue(rt, d->referrer, mark_func);
    JS_MarkValue(rt, d->signal_obj, mark_func);
    JS_MarkValue(rt, d->signal_state, mark_func);
    d->body.mark(rt, mark_func);
}

void request_finalizer(JSRuntime* rt, JSValue val) {
    const JSClassID id = JS_GetClassID(val);
    RequestData* d = static_cast<RequestData*>(JS_GetOpaque(val, id));
    if (d == nullptr) {
        return;
    }
    d->incoming_signal.detach_from_owner();
    if (d->headers_bag != nullptr) {
        d->headers_bag->release();
        d->headers_bag = nullptr;
    }
    JS_FreeValueRT(rt, d->headers_obj);
    JS_FreeValueRT(rt, d->raw_headers);
    JS_FreeValueRT(rt, d->url);
    JS_FreeValueRT(rt, d->method);
    JS_FreeValueRT(rt, d->credentials);
    JS_FreeValueRT(rt, d->redirect);
    JS_FreeValueRT(rt, d->mode);
    JS_FreeValueRT(rt, d->referrer);
    JS_FreeValueRT(rt, d->signal_obj);
    JS_FreeValueRT(rt, d->signal_state);
    d->body.free_rt(rt);
    free_request_data(d);
    JS_SetOpaque(val, nullptr);
}

void response_gc_mark(JSRuntime* rt, JSValue val, JS_MarkFunc* mark_func) {
    const JSClassID id = JS_GetClassID(val);
    ResponseData* d = static_cast<ResponseData*>(JS_GetOpaque(val, id));
    if (d == nullptr) {
        return;
    }
    JS_MarkValue(rt, d->headers_obj, mark_func);
    JS_MarkValue(rt, d->status_text, mark_func);
    JS_MarkValue(rt, d->url, mark_func);
    JS_MarkValue(rt, d->type_js, mark_func);
    JS_MarkValue(rt, d->web_socket, mark_func);
    d->body.mark(rt, mark_func);
}

void response_finalizer(JSRuntime* rt, JSValue val) {
    const JSClassID id = JS_GetClassID(val);
    ResponseData* d = static_cast<ResponseData*>(JS_GetOpaque(val, id));
    if (d == nullptr) {
        return;
    }
    if (d->headers_bag != nullptr) {
        d->headers_bag->release();
        d->headers_bag = nullptr;
    }
    JS_FreeValueRT(rt, d->headers_obj);
    JS_FreeValueRT(rt, d->status_text);
    JS_FreeValueRT(rt, d->url);
    JS_FreeValueRT(rt, d->type_js);
    JS_FreeValueRT(rt, d->web_socket);
    d->body.free_rt(rt);
    free_response_data(d);
    JS_SetOpaque(val, nullptr);
}

inline RequestData* get_request_data(JSContext* ctx, JSValueConst val) {
    if (!JS_IsObject(val)) {
        return nullptr;
    }
    RuntimeClassIds ids;
    if (!lookup_runtime_ids(JS_GetRuntime(ctx), &ids)) {
        return nullptr;
    }
    return static_cast<RequestData*>(JS_GetOpaque(val, ids.request_id));
}

inline ResponseData* get_response_data(JSContext* ctx, JSValueConst val) {
    if (!JS_IsObject(val)) {
        return nullptr;
    }
    RuntimeClassIds ids;
    if (!lookup_runtime_ids(JS_GetRuntime(ctx), &ids)) {
        return nullptr;
    }
    return static_cast<ResponseData*>(JS_GetOpaque(val, ids.response_id));
}

inline HttpBodySlots* get_body_slots(JSContext* ctx, JSValueConst val) {
    if (!JS_IsObject(val)) {
        return nullptr;
    }
    RuntimeClassIds ids;
    if (!lookup_runtime_ids(JS_GetRuntime(ctx), &ids)) {
        return nullptr;
    }
    if (void* p = JS_GetOpaque(val, ids.response_id)) {
        return &static_cast<ResponseData*>(p)->body;
    }
    if (void* p = JS_GetOpaque(val, ids.request_id)) {
        return &static_cast<RequestData*>(p)->body;
    }
    return nullptr;
}

inline int has_own_atom(JSContext* ctx, JSValueConst obj, JSAtom atom);

// --- Native FastDefaultStream & Lazy-Materialized ReadableStreamDefaultController ---

struct FastStreamData {
    uint32_t ref_count = 1;
    bool closed = false;
    bool errored = false;
    bool started = false;
    bool in_start = false;
    bool materialized = false;
    bool drained_fast = false;
    // Owned by stream JSObject (marked & freed ONLY in fast_stream_gc_mark/finalizer).
    JSValue ctrl_obj = JS_UNDEFINED;
    JSValue stored_error = JS_UNDEFINED;
    std::vector<JSValue> chunks;
    // Owned by controller JSObject (marked & freed ONLY in fast_ctrl_gc_mark/finalizer).
    JSValue stream_obj = JS_UNDEFINED;

    void retain() { ++ref_count; }
    void release();
};

struct FastStreamPool {
    static constexpr size_t kMaxPooled = 64;
    FastStreamData* items[kMaxPooled];
    size_t count = 0;

    ~FastStreamPool() {
        for (size_t i = 0; i < count; ++i) {
            delete items[i];
        }
        count = 0;
    }
};

thread_local FastStreamPool g_fast_stream_pool;

FastStreamData* alloc_fast_stream_data() {
    if (g_fast_stream_pool.count > 0) {
        return g_fast_stream_pool.items[--g_fast_stream_pool.count];
    }
    return new FastStreamData();
}

void FastStreamData::release() {
    if (--ref_count != 0) {
        return;
    }
    if (g_fast_stream_pool.count < FastStreamPool::kMaxPooled) {
        ref_count = 1;
        closed = false;
        errored = false;
        started = false;
        in_start = false;
        materialized = false;
        drained_fast = false;
        ctrl_obj = JS_UNDEFINED;
        stored_error = JS_UNDEFINED;
        stream_obj = JS_UNDEFINED;
        chunks.clear();
        if (chunks.capacity() > 32) {
            std::vector<JSValue>().swap(chunks);
        }
        g_fast_stream_pool.items[g_fast_stream_pool.count++] = this;
        return;
    }
    delete this;
}

void fast_stream_gc_mark(JSRuntime* rt, JSValue val, JS_MarkFunc* mark_func) {
    const JSClassID id = JS_GetClassID(val);
    FastStreamData* d = static_cast<FastStreamData*>(JS_GetOpaque(val, id));
    if (d == nullptr) {
        return;
    }
    JS_MarkValue(rt, d->ctrl_obj, mark_func);
    JS_MarkValue(rt, d->stored_error, mark_func);
    for (size_t i = 0; i < d->chunks.size(); ++i) {
        JS_MarkValue(rt, d->chunks[i], mark_func);
    }
}

void fast_stream_finalizer(JSRuntime* rt, JSValue val) {
    const JSClassID id = JS_GetClassID(val);
    FastStreamData* d = static_cast<FastStreamData*>(JS_GetOpaque(val, id));
    if (d == nullptr) {
        return;
    }
    JS_FreeValueRT(rt, d->ctrl_obj);
    JS_FreeValueRT(rt, d->stored_error);
    for (size_t i = 0; i < d->chunks.size(); ++i) {
        JS_FreeValueRT(rt, d->chunks[i]);
    }
    d->ctrl_obj = JS_UNDEFINED;
    d->stored_error = JS_UNDEFINED;
    d->chunks.clear();
    d->release();
    JS_SetOpaque(val, nullptr);
}

void fast_ctrl_gc_mark(JSRuntime* rt, JSValue val, JS_MarkFunc* mark_func) {
    const JSClassID id = JS_GetClassID(val);
    FastStreamData* d = static_cast<FastStreamData*>(JS_GetOpaque(val, id));
    if (d == nullptr) {
        return;
    }
    JS_MarkValue(rt, d->stream_obj, mark_func);
}

void fast_ctrl_finalizer(JSRuntime* rt, JSValue val) {
    const JSClassID id = JS_GetClassID(val);
    FastStreamData* d = static_cast<FastStreamData*>(JS_GetOpaque(val, id));
    if (d == nullptr) {
        return;
    }
    JS_FreeValueRT(rt, d->stream_obj);
    d->stream_obj = JS_UNDEFINED;
    d->release();
    JS_SetOpaque(val, nullptr);
}

inline FastStreamData* get_fast_stream_data(JSContext* ctx, JSValueConst val) {
    if (!JS_IsObject(val)) {
        return nullptr;
    }
    RuntimeClassIds ids;
    if (!lookup_runtime_ids(JS_GetRuntime(ctx), &ids) || ids.fast_stream_id == 0) {
        return nullptr;
    }
    return static_cast<FastStreamData*>(JS_GetOpaque(val, ids.fast_stream_id));
}

inline FastStreamData* get_fast_ctrl_data(JSContext* ctx, JSValueConst val) {
    if (!JS_IsObject(val)) {
        return nullptr;
    }
    RuntimeClassIds ids;
    if (!lookup_runtime_ids(JS_GetRuntime(ctx), &ids) || ids.fast_ctrl_id == 0) {
        return nullptr;
    }
    return static_cast<FastStreamData*>(JS_GetOpaque(val, ids.fast_ctrl_id));
}

bool update_own_prop_value(JSContext* ctx, JSValueConst obj, JSAtom atom, JSValue val_owned) {
    JSPropertyDescriptor desc;
    const int has = JS_GetOwnProperty(ctx, &desc, obj, atom);
    if (has < 0) {
        JS_FreeValue(ctx, val_owned);
        return false;
    }
    if (has == 1) {
        free_prop_desc(ctx, desc);
        const int rc = JS_DefineProperty(ctx, obj, atom, val_owned, JS_UNDEFINED, JS_UNDEFINED,
                                         JS_PROP_HAS_VALUE | JS_PROP_THROW);
        JS_FreeValue(ctx, val_owned);
        return rc >= 0;
    }
    return JS_DefinePropertyValue(ctx, obj, atom, val_owned, JS_PROP_C_W_E | JS_PROP_THROW) >= 0;
}

bool materialize_fast_stream(JSContext* ctx, FetchContextState* st, JSValueConst stream,
                             FastStreamData* d) {
    if (d->materialized) {
        return true;
    }
    if (st == nullptr || !JS_IsObject(st->rs_simple_queue_ctor) ||
        !JS_IsFunction(ctx, st->rs_simple_queue_push) || !JS_IsObject(d->ctrl_obj)) {
        JS_ThrowInternalError(ctx, "fast stream materialization state unavailable");
        return false;
    }
    JSValue queue = JS_CallConstructor(ctx, st->rs_simple_queue_ctor, 0, nullptr);
    if (JS_IsException(queue)) {
        return false;
    }
    const size_t chunk_count = d->drained_fast ? 0 : d->chunks.size();
    for (size_t i = 0; i < chunk_count; ++i) {
        JSValue entry = JS_NewObject(ctx);
        if (JS_IsException(entry)) {
            JS_FreeValue(ctx, queue);
            return false;
        }
        if (JS_DefinePropertyValue(ctx, entry, st->atom_value, JS_DupValue(ctx, d->chunks[i]),
                                   JS_PROP_C_W_E) < 0 ||
            JS_DefinePropertyValue(ctx, entry, st->atom_size, JS_NewInt32(ctx, 1), JS_PROP_C_W_E) <
                0) {
            JS_FreeValue(ctx, entry);
            JS_FreeValue(ctx, queue);
            return false;
        }
        JSValue r = JS_Call(ctx, st->rs_simple_queue_push, queue, 1, &entry);
        JS_FreeValue(ctx, entry);
        if (JS_IsException(r)) {
            JS_FreeValue(ctx, queue);
            return false;
        }
        JS_FreeValue(ctx, r);
    }

    const bool cleared = d->errored || d->drained_fast || (d->closed && chunk_count == 0);
    JSValueConst ctrl = d->ctrl_obj;
    if (!update_own_prop_value(ctx, ctrl, st->atom__controlledReadableStream,
                               JS_DupValue(ctx, stream))) {
        JS_FreeValue(ctx, queue);
        return false;
    }
    if (!update_own_prop_value(ctx, ctrl, st->atom__queue, queue)) {
        return false;
    }
    if (!update_own_prop_value(ctx, ctrl, st->atom__queueTotalSize,
                               JS_NewFloat64(ctx, static_cast<double>(chunk_count))) ||
        !update_own_prop_value(ctx, ctrl, st->atom__started,
                               JS_NewBool(ctx, d->started && !d->in_start)) ||
        !update_own_prop_value(ctx, ctrl, st->atom__closeRequested,
                               JS_NewBool(ctx, d->closed || d->drained_fast)) ||
        !update_own_prop_value(ctx, ctrl, st->atom__pullAgain, JS_FALSE) ||
        !update_own_prop_value(ctx, ctrl, st->atom__pulling, JS_FALSE) ||
        !update_own_prop_value(ctx, ctrl, st->atom__strategySizeAlgorithm,
                               cleared ? JS_UNDEFINED : JS_DupValue(ctx, st->rs_size_algo)) ||
        !update_own_prop_value(ctx, ctrl, st->atom__strategyHWM, JS_NewInt32(ctx, 1)) ||
        !update_own_prop_value(ctx, ctrl, st->atom__pullAlgorithm,
                               cleared ? JS_UNDEFINED : JS_DupValue(ctx, st->rs_noop_pull)) ||
        !update_own_prop_value(ctx, ctrl, st->atom__cancelAlgorithm,
                               cleared ? JS_UNDEFINED : JS_DupValue(ctx, st->rs_noop_cancel))) {
        return false;
    }

    JSPropertyDescriptor sdesc;
    const int shas = JS_GetOwnProperty(ctx, &sdesc, stream, st->atom__readableStreamController);
    if (shas < 0) {
        return false;
    }
    const bool ctrl_prop_configurable = shas == 0 || (sdesc.flags & JS_PROP_CONFIGURABLE) != 0;
    if (shas == 1) {
        free_prop_desc(ctx, sdesc);
    }
    if (ctrl_prop_configurable) {
        if (JS_DefineProperty(ctx, stream, st->atom__readableStreamController, ctrl, JS_UNDEFINED,
                              JS_UNDEFINED,
                              JS_PROP_HAS_VALUE | JS_PROP_HAS_WRITABLE | JS_PROP_HAS_ENUMERABLE |
                                  JS_PROP_HAS_CONFIGURABLE | JS_PROP_C_W_E | JS_PROP_THROW) < 0) {
            return false;
        }
    }

    for (size_t i = 0; i < d->chunks.size(); ++i) {
        JS_FreeValue(ctx, d->chunks[i]);
    }
    d->chunks.clear();
    d->materialized = true;
    return true;
}

JSValue js_fast_stream_ctrl_get(JSContext* ctx, JSValueConst this_val, int, JSValueConst*) {
    FastStreamData* d = get_fast_stream_data(ctx, this_val);
    if (d == nullptr) {
        return JS_UNDEFINED;
    }
    FetchContextState* st = get_fetch_state(ctx);
    if (!d->materialized) {
        // Terminal reads use the stream's stored state. Reader release only
        // calls the default controller's no-op release step and does not need
        // a queue. Keep sealed, still-writable controllers materializable.
        if (st && (d->errored || d->drained_fast || (d->closed && d->chunks.empty()))) {
            JSPropertyDescriptor desc;
            const int found =
                JS_GetOwnProperty(ctx, &desc, d->ctrl_obj, st->atom__controlledReadableStream);
            if (found < 0)
                return JS_EXCEPTION;
            if (found) {
                const bool writable = (desc.flags & JS_PROP_WRITABLE) != 0;
                free_prop_desc(ctx, desc);
                if (!writable)
                    return JS_DupValue(ctx, d->ctrl_obj);
            }
        }
        if (!materialize_fast_stream(ctx, st, this_val, d)) {
            return JS_EXCEPTION;
        }
    }
    return JS_DupValue(ctx, d->ctrl_obj);
}

JSValue js_fast_stream_ctrl_set(JSContext* ctx, JSValueConst this_val, int argc,
                                JSValueConst* argv) {
    FastStreamData* d = get_fast_stream_data(ctx, this_val);
    FetchContextState* st = get_fetch_state(ctx);
    if (d == nullptr || st == nullptr) {
        return JS_UNDEFINED;
    }
    JSValueConst next = argc > 0 ? argv[0] : JS_UNDEFINED;
    JSPropertyDescriptor sdesc;
    const int shas = JS_GetOwnProperty(ctx, &sdesc, this_val, st->atom__readableStreamController);
    if (shas < 0) {
        return JS_EXCEPTION;
    }
    const bool ctrl_prop_configurable = shas == 0 || (sdesc.flags & JS_PROP_CONFIGURABLE) != 0;
    if (shas == 1) {
        free_prop_desc(ctx, sdesc);
    }
    if (ctrl_prop_configurable) {
        if (JS_DefineProperty(ctx, this_val, st->atom__readableStreamController, next, JS_UNDEFINED,
                              JS_UNDEFINED,
                              JS_PROP_HAS_VALUE | JS_PROP_HAS_WRITABLE | JS_PROP_HAS_ENUMERABLE |
                                  JS_PROP_HAS_CONFIGURABLE | JS_PROP_C_W_E | JS_PROP_THROW) < 0) {
            return JS_EXCEPTION;
        }
    } else {
        JS_FreeValue(ctx, d->ctrl_obj);
        d->ctrl_obj = JS_DupValue(ctx, next);
    }
    for (size_t i = 0; i < d->chunks.size(); ++i) {
        JS_FreeValue(ctx, d->chunks[i]);
    }
    d->chunks.clear();
    d->materialized = true;
    return JS_UNDEFINED;
}

JSValue js_fast_ctrl_enqueue(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    FetchContextState* st = get_fetch_state(ctx);
    FastStreamData* d = get_fast_ctrl_data(ctx, this_val);
    if (d != nullptr && !d->materialized) {
        if (d->in_start) {
            if (d->closed || d->errored) {
                return JS_ThrowTypeError(ctx, "The stream is not in a state that permits enqueue");
            }
            d->chunks.push_back(JS_DupValue(ctx, argc > 0 ? argv[0] : JS_UNDEFINED));
            return JS_UNDEFINED;
        }
        if (d->drained_fast) {
            return JS_ThrowTypeError(ctx, "The stream is not in a state that permits enqueue");
        }
        if (!materialize_fast_stream(ctx, st, d->stream_obj, d)) {
            return JS_EXCEPTION;
        }
    }
    if (st == nullptr || !JS_IsFunction(ctx, st->rs_orig_ctrl_enqueue)) {
        return JS_ThrowInternalError(ctx, "original controller enqueue missing");
    }
    return JS_Call(ctx, st->rs_orig_ctrl_enqueue, this_val, argc, argv);
}

JSValue js_fast_ctrl_close(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    FetchContextState* st = get_fetch_state(ctx);
    FastStreamData* d = get_fast_ctrl_data(ctx, this_val);
    if (d != nullptr && !d->materialized) {
        if (d->in_start) {
            if (d->closed || d->errored) {
                return JS_ThrowTypeError(ctx, "The stream is not in a state that permits close");
            }
            d->closed = true;
            if (d->chunks.empty()) {
                if (JS_SetProperty(ctx, d->stream_obj, st->atom__state,
                                   JS_DupValue(ctx, st->str_closed)) < 0) {
                    return JS_EXCEPTION;
                }
            }
            return JS_UNDEFINED;
        }
        if (d->drained_fast) {
            return JS_ThrowTypeError(ctx, "The stream is not in a state that permits close");
        }
        if (!materialize_fast_stream(ctx, st, d->stream_obj, d)) {
            return JS_EXCEPTION;
        }
    }
    if (st == nullptr || !JS_IsFunction(ctx, st->rs_orig_ctrl_close)) {
        return JS_ThrowInternalError(ctx, "original controller close missing");
    }
    return JS_Call(ctx, st->rs_orig_ctrl_close, this_val, argc, argv);
}

JSValue js_fast_ctrl_error(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    FetchContextState* st = get_fetch_state(ctx);
    FastStreamData* d = get_fast_ctrl_data(ctx, this_val);
    if (d != nullptr && !d->materialized) {
        if (d->in_start) {
            const bool is_readable = !d->errored && !(d->closed && d->chunks.empty());
            if (is_readable) {
                JSValueConst err = argc > 0 ? argv[0] : JS_UNDEFINED;
                d->errored = true;
                for (size_t i = 0; i < d->chunks.size(); ++i) {
                    JS_FreeValue(ctx, d->chunks[i]);
                }
                d->chunks.clear();
                JS_FreeValue(ctx, d->stored_error);
                d->stored_error = JS_DupValue(ctx, err);
                if (JS_SetProperty(ctx, d->stream_obj, st->atom__state,
                                   JS_DupValue(ctx, st->str_errored)) < 0 ||
                    JS_SetProperty(ctx, d->stream_obj, st->atom__storedError,
                                   JS_DupValue(ctx, err)) < 0) {
                    return JS_EXCEPTION;
                }
            }
            return JS_UNDEFINED;
        }
        if (d->drained_fast || d->errored || (d->closed && d->chunks.empty())) {
            return JS_UNDEFINED;
        }
        if (!materialize_fast_stream(ctx, st, d->stream_obj, d)) {
            return JS_EXCEPTION;
        }
    }
    if (st == nullptr || !JS_IsFunction(ctx, st->rs_orig_ctrl_error)) {
        return JS_ThrowInternalError(ctx, "original controller error missing");
    }
    return JS_Call(ctx, st->rs_orig_ctrl_error, this_val, argc, argv);
}

JSValue js_fast_ctrl_desired_size_get(JSContext* ctx, JSValueConst this_val, int argc,
                                      JSValueConst* argv) {
    FetchContextState* st = get_fetch_state(ctx);
    FastStreamData* d = get_fast_ctrl_data(ctx, this_val);
    if (d != nullptr && !d->materialized) {
        // Pure read-only query: compute directly from unmaterialized state so
        // frozen/sealed controllers never trigger mutating materialization.
        if (d->errored) {
            return JS_NULL;
        }
        if (d->drained_fast || (d->closed && d->chunks.empty())) {
            return JS_NewInt32(ctx, 0);
        }
        return JS_NewFloat64(ctx, 1.0 - static_cast<double>(d->chunks.size()));
    }
    if (st == nullptr || !JS_IsFunction(ctx, st->rs_orig_ctrl_desired_size_get)) {
        return JS_ThrowInternalError(ctx, "original controller desiredSize getter missing");
    }
    return JS_Call(ctx, st->rs_orig_ctrl_desired_size_get, this_val, argc, argv);
}

JSValue delegate_readable_stream_ctor(JSContext* ctx, FetchContextState* st,
                                      JSValueConst new_target, int argc, JSValueConst* argv) {
    if (JS_IsUndefined(new_target)) {
        return JS_Call(ctx, st->rs_orig_ctor, JS_UNDEFINED, argc, argv);
    }
    if (JS_VALUE_GET_PTR(new_target) == JS_VALUE_GET_PTR(st->rs_ctor)) {
        return JS_CallConstructor(ctx, st->rs_orig_ctor, argc, argv);
    }
    JSValue args_arr = JS_NewArray(ctx);
    if (JS_IsException(args_arr)) {
        return JS_EXCEPTION;
    }
    for (int i = 0; i < argc; ++i) {
        if (JS_DefinePropertyValueUint32(ctx, args_arr, static_cast<uint32_t>(i),
                                         JS_DupValue(ctx, argv[i]), JS_PROP_C_W_E) < 0) {
            JS_FreeValue(ctx, args_arr);
            return JS_EXCEPTION;
        }
    }
    JSValue rc_args[3] = {st->rs_orig_ctor, args_arr, new_target};
    JSValue out = JS_Call(ctx, st->helper_reflect_construct, JS_UNDEFINED, 3, rc_args);
    JS_FreeValue(ctx, args_arr);
    return out;
}

// Inspects an own property on a plain underlying source without invoking getters.
// Returns: 0 = absent or data undefined, 1 = data defined (copied into *out_val),
//          2 = accessor or error -> fall back to original ReadableStream constructor.
int inspect_plain_source_prop(JSContext* ctx, JSValueConst src, JSAtom atom, JSValue* out_val) {
    JSPropertyDescriptor desc;
    const int ret = JS_GetOwnProperty(ctx, &desc, src, atom);
    if (ret < 0) {
        return -1;
    }
    if (ret == 0) {
        return 0;
    }
    if ((desc.flags & JS_PROP_GETSET) != 0) {
        free_prop_desc(ctx, desc);
        return 2;
    }
    if (JS_IsUndefined(desc.value)) {
        free_prop_desc(ctx, desc);
        return 0;
    }
    if (out_val != nullptr) {
        *out_val = JS_DupValue(ctx, desc.value);
    }
    free_prop_desc(ctx, desc);
    return 1;
}

bool object_proto_has_source_key(JSContext* ctx, FetchContextState* st) {
    return has_own_atom(ctx, st->helper_object_proto, st->atom_autoAllocateChunkSize) != 0 ||
           has_own_atom(ctx, st->helper_object_proto, st->atom_cancel) != 0 ||
           has_own_atom(ctx, st->helper_object_proto, st->atom_pull) != 0 ||
           has_own_atom(ctx, st->helper_object_proto, st->atom_start) != 0 ||
           has_own_atom(ctx, st->helper_object_proto, st->atom_type) != 0;
}

JSValue js_capsid_readable_stream_ctor(JSContext* ctx, JSValueConst new_target, int argc,
                                       JSValueConst* argv) {
    FetchContextState* st = get_fetch_state(ctx);
    if (st == nullptr || !JS_IsFunction(ctx, st->rs_orig_ctor)) {
        return JS_ThrowInternalError(ctx, "ReadableStream runtime not initialized");
    }
    if (JS_IsUndefined(new_target) ||
        JS_VALUE_GET_PTR(new_target) != JS_VALUE_GET_PTR(st->rs_ctor) ||
        !st->has_fast_stream_intrinsics || (argc >= 2 && !JS_IsUndefined(argv[1]))) {
        return delegate_readable_stream_ctor(ctx, st, new_target, argc, argv);
    }

    // Default strategy `{}` inherits from Object.prototype and is converted
    // before the underlying source (js/streams.js: convertQueuingStrategy).
    if (has_own_atom(ctx, st->helper_object_proto, st->atom_highWaterMark) != 0 ||
        has_own_atom(ctx, st->helper_object_proto, st->atom_size) != 0) {
        return delegate_readable_stream_ctor(ctx, st, new_target, argc, argv);
    }

    JSValue start_fn = JS_UNDEFINED;
    const bool has_source = (argc >= 1 && !JS_IsUndefined(argv[0]));
    if (!has_source) {
        // Omitted / undefined underlyingSource defaults to `{}` inheriting from
        // Object.prototype; delegate whenever any UnderlyingSource key is present.
        if (object_proto_has_source_key(ctx, st)) {
            return delegate_readable_stream_ctor(ctx, st, new_target, argc, argv);
        }
    } else {
        JSValueConst src = argv[0];
        if (!JS_IsObject(src) || JS_IsProxy(src)) {
            return delegate_readable_stream_ctor(ctx, st, new_target, argc, argv);
        }
        JSValue proto = JS_GetPrototype(ctx, src);
        if (JS_IsException(proto)) {
            return JS_EXCEPTION;
        }
        const bool is_null_proto = JS_IsNull(proto);
        const bool is_obj_proto =
            !is_null_proto && JS_IsObject(proto) &&
            JS_VALUE_GET_PTR(proto) == JS_VALUE_GET_PTR(st->helper_object_proto);
        JS_FreeValue(ctx, proto);
        if (!is_null_proto && !is_obj_proto) {
            return delegate_readable_stream_ctor(ctx, st, new_target, argc, argv);
        }
        if (is_obj_proto && object_proto_has_source_key(ctx, st)) {
            return delegate_readable_stream_ctor(ctx, st, new_target, argc, argv);
        }
        // Check all 5 WebIDL UnderlyingSource fields without invoking any getters.
        const int r_auto =
            inspect_plain_source_prop(ctx, src, st->atom_autoAllocateChunkSize, nullptr);
        if (r_auto < 0) {
            return JS_EXCEPTION;
        }
        const int r_cancel = inspect_plain_source_prop(ctx, src, st->atom_cancel, nullptr);
        if (r_cancel < 0) {
            return JS_EXCEPTION;
        }
        const int r_pull = inspect_plain_source_prop(ctx, src, st->atom_pull, nullptr);
        if (r_pull < 0) {
            return JS_EXCEPTION;
        }
        const int r_type = inspect_plain_source_prop(ctx, src, st->atom_type, nullptr);
        if (r_type < 0) {
            return JS_EXCEPTION;
        }
        if (r_auto != 0 || r_cancel != 0 || r_pull != 0 || r_type != 0) {
            return delegate_readable_stream_ctor(ctx, st, new_target, argc, argv);
        }
        const int r_start = inspect_plain_source_prop(ctx, src, st->atom_start, &start_fn);
        if (r_start < 0) {
            return JS_EXCEPTION;
        }
        if (r_start == 2) {
            return delegate_readable_stream_ctor(ctx, st, new_target, argc, argv);
        }
        if (r_start == 1 && !JS_IsFunction(ctx, start_fn)) {
            JS_FreeValue(ctx, start_fn);
            return delegate_readable_stream_ctor(ctx, st, new_target, argc, argv);
        }
    }

    const RuntimeClassIds ids = ensure_runtime_classes(ctx);
    JSValue stream = JS_NewObjectProtoClass(ctx, st->rs_proto, ids.fast_stream_id);
    if (JS_IsException(stream)) {
        JS_FreeValue(ctx, start_fn);
        return JS_EXCEPTION;
    }
    JSValue ctrl = JS_NewObjectProtoClass(ctx, st->rs_default_ctrl_proto, ids.fast_ctrl_id);
    if (JS_IsException(ctrl)) {
        JS_FreeValue(ctx, stream);
        JS_FreeValue(ctx, start_fn);
        return JS_EXCEPTION;
    }
    FastStreamData* d = alloc_fast_stream_data();
    d->ctrl_obj = ctrl;                       // stream owns ctrl
    d->stream_obj = JS_DupValue(ctx, stream); // ctrl owns stream
    d->retain();                              // ref_count == 2
    JS_SetOpaque(stream, d);
    JS_SetOpaque(ctrl, d);

    if (JS_DefinePropertyValue(ctx, stream, st->atom__state, JS_DupValue(ctx, st->str_readable),
                               JS_PROP_C_W_E) < 0 ||
        JS_DefinePropertyValue(ctx, stream, st->atom__reader, JS_UNDEFINED, JS_PROP_C_W_E) < 0 ||
        JS_DefinePropertyValue(ctx, stream, st->atom__storedError, JS_UNDEFINED, JS_PROP_C_W_E) <
            0 ||
        JS_DefinePropertyValue(ctx, stream, st->atom__disturbed, JS_FALSE, JS_PROP_C_W_E) < 0 ||
        JS_DefineProperty(ctx, stream, st->atom__readableStreamController, JS_UNDEFINED,
                          st->rs_fast_ctrl_getter, st->rs_fast_ctrl_setter,
                          JS_PROP_HAS_GET | JS_PROP_HAS_SET | JS_PROP_HAS_CONFIGURABLE |
                              JS_PROP_HAS_ENUMERABLE | JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE) <
            0 ||
        // Pre-define all controller internal slots before exposing `ctrl` to
        // user code so `Object.seal(ctrl)` / `Object.preventExtensions(ctrl)`
        // never blocks subsequent lazy materialization.
        JS_DefinePropertyValue(ctx, ctrl, st->atom__controlledReadableStream, JS_UNDEFINED,
                               JS_PROP_C_W_E) < 0 ||
        JS_DefinePropertyValue(ctx, ctrl, st->atom__queue, JS_UNDEFINED, JS_PROP_C_W_E) < 0 ||
        JS_DefinePropertyValue(ctx, ctrl, st->atom__queueTotalSize, JS_NewInt32(ctx, 0),
                               JS_PROP_C_W_E) < 0 ||
        JS_DefinePropertyValue(ctx, ctrl, st->atom__started, JS_FALSE, JS_PROP_C_W_E) < 0 ||
        JS_DefinePropertyValue(ctx, ctrl, st->atom__closeRequested, JS_FALSE, JS_PROP_C_W_E) < 0 ||
        JS_DefinePropertyValue(ctx, ctrl, st->atom__pullAgain, JS_FALSE, JS_PROP_C_W_E) < 0 ||
        JS_DefinePropertyValue(ctx, ctrl, st->atom__pulling, JS_FALSE, JS_PROP_C_W_E) < 0 ||
        JS_DefinePropertyValue(ctx, ctrl, st->atom__strategySizeAlgorithm, JS_UNDEFINED,
                               JS_PROP_C_W_E) < 0 ||
        JS_DefinePropertyValue(ctx, ctrl, st->atom__strategyHWM, JS_NewInt32(ctx, 1),
                               JS_PROP_C_W_E) < 0 ||
        JS_DefinePropertyValue(ctx, ctrl, st->atom__pullAlgorithm, JS_UNDEFINED, JS_PROP_C_W_E) <
            0 ||
        JS_DefinePropertyValue(ctx, ctrl, st->atom__cancelAlgorithm, JS_UNDEFINED, JS_PROP_C_W_E) <
            0) {
        JS_FreeValue(ctx, start_fn);
        JS_FreeValue(ctx, stream);
        return JS_EXCEPTION;
    }

    if (JS_IsFunction(ctx, start_fn)) {
        d->in_start = true;
        JSValue start_ret = JS_Call(ctx, start_fn, argv[0], 1, &d->ctrl_obj);
        d->in_start = false;
        JS_FreeValue(ctx, start_fn);
        if (JS_IsException(start_ret)) {
            JS_FreeValue(ctx, stream);
            return JS_EXCEPTION;
        }
        if (JS_IsObject(start_ret) || d->materialized) {
            if (!d->materialized && !materialize_fast_stream(ctx, st, stream, d)) {
                JS_FreeValue(ctx, start_ret);
                JS_FreeValue(ctx, stream);
                return JS_EXCEPTION;
            }
            JSValue fargs[2] = {d->ctrl_obj, start_ret};
            JSValue fres = JS_Call(ctx, st->rs_finish_start_promise, JS_UNDEFINED, 2, fargs);
            JS_FreeValue(ctx, start_ret);
            if (JS_IsException(fres)) {
                JS_FreeValue(ctx, stream);
                return JS_EXCEPTION;
            }
            JS_FreeValue(ctx, fres);
        } else {
            JS_FreeValue(ctx, start_ret);
            d->started = true;
        }
    } else {
        d->started = true;
    }

    return stream;
}

inline void replace_val(JSContext* ctx, JSValue* dst, JSValueConst next) {
    JS_FreeValue(ctx, *dst);
    *dst = JS_DupValue(ctx, next);
}

inline void take_val(JSContext* ctx, JSValue* dst, JSValue next) {
    JS_FreeValue(ctx, *dst);
    *dst = next;
}

inline bool is_null_body_status(double status) {
    return status == 101.0 || status == 204.0 || status == 205.0 || status == 304.0;
}

inline int has_own_atom(JSContext* ctx, JSValueConst obj, JSAtom atom) {
    JSPropertyDescriptor desc;
    const int ret = JS_GetOwnProperty(ctx, &desc, obj, atom);
    if (ret == 1) {
        free_prop_desc(ctx, desc);
    }
    return ret;
}

inline int proto_has_same_getter(JSContext* ctx, JSValueConst proto, JSAtom atom,
                                 JSValueConst expected) {
    JSPropertyDescriptor desc;
    const int ret = JS_GetOwnProperty(ctx, &desc, proto, atom);
    if (ret != 1) {
        return ret < 0 ? -1 : 0;
    }
    const bool match = (desc.flags & JS_PROP_GETSET) != 0 && JS_IsObject(desc.getter) &&
                       JS_IsObject(expected) &&
                       JS_VALUE_GET_PTR(desc.getter) == JS_VALUE_GET_PTR(expected);
    free_prop_desc(ctx, desc);
    return match ? 1 : 0;
}

inline int is_own_data_bool_true(JSContext* ctx, JSValueConst obj, JSAtom atom) {
    if (!JS_IsObject(obj)) {
        return 0;
    }
    JSPropertyDescriptor desc;
    const int ret = JS_GetOwnProperty(ctx, &desc, obj, atom);
    if (ret <= 0) {
        return ret;
    }
    const bool ok = (desc.flags & JS_PROP_GETSET) == 0 && JS_IsBool(desc.value) &&
                    JS_VALUE_GET_BOOL(desc.value) != 0;
    free_prop_desc(ctx, desc);
    return ok ? 1 : 0;
}

inline int check_stream_disturbed_strict(JSContext* ctx, FetchContextState* st,
                                         JSValueConst stream) {
    // Returns: 0 = not disturbed, 1 = disturbed, -1 = tampered (_disturbed is accessor).
    if (!JS_IsObject(stream)) {
        return 0;
    }
    JSPropertyDescriptor desc;
    const int ret = JS_GetOwnProperty(ctx, &desc, stream, st->atom__disturbed);
    if (ret <= 0) {
        return 0;
    }
    if ((desc.flags & JS_PROP_GETSET) != 0) {
        free_prop_desc(ctx, desc);
        return -1;
    }
    const bool disturbed = JS_IsBool(desc.value) && JS_VALUE_GET_BOOL(desc.value) != 0;
    free_prop_desc(ctx, desc);
    return disturbed ? 1 : 0;
}

void sync_slot_if_committed_c(JSContext* ctx, FetchContextState* st, HttpBodySlots* b) {
    if (JS_IsNull(b->pending_commit)) {
        return;
    }
    JSValue committed = JS_GetProperty(ctx, b->pending_commit, st->atom_committed);
    if (JS_IsException(committed)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        return;
    }
    const bool is_committed = JS_IsBool(committed) && JS_VALUE_GET_BOOL(committed) != 0;
    JS_FreeValue(ctx, committed);
    if (!is_committed) {
        return;
    }
    if (!JS_IsNull(b->pending_consumed_stream)) {
        b->no_body = false;
        b->body_fast_kind = 0;
        b->body_size = 0;
        b->body_exposed = true;
        JS_FreeValue(ctx, b->body_fast_data);
        b->body_fast_data = JS_NULL;
        JS_FreeValue(ctx, b->body_stream);
        b->body_stream = b->pending_consumed_stream;
        b->pending_consumed_stream = JS_NULL;
    }
    b->body_consumed = true;
    JS_FreeValue(ctx, b->pending_commit);
    b->pending_commit = JS_NULL;
}

JSValue create_fast_body_stream_c(JSContext* ctx, FetchContextState* st, uint8_t kind,
                                  JSValueConst data) {
    if (st->has_fast_stream_intrinsics) {
        JSValue ctor_proto = JS_GetProperty(ctx, st->rs_ctor, st->atom_prototype);
        const bool intact = JS_IsObject(ctor_proto) &&
                            JS_VALUE_GET_PTR(ctor_proto) == JS_VALUE_GET_PTR(st->rs_proto);
        JS_FreeValue(ctx, ctor_proto);
        if (intact) {
            JSValue stream = JS_NewObjectProto(ctx, st->rs_proto);
            if (JS_IsException(stream)) {
                return JS_EXCEPTION;
            }
            JSValue ctrl = JS_NewObjectProto(ctx, st->rs_default_ctrl_proto);
            if (JS_IsException(ctrl)) {
                JS_FreeValue(ctx, stream);
                return JS_EXCEPTION;
            }
            if (JS_DefinePropertyValue(ctx, stream, st->atom__state,
                                       JS_DupValue(ctx, st->str_readable), JS_PROP_C_W_E) < 0 ||
                JS_DefinePropertyValue(ctx, stream, st->atom__reader, JS_UNDEFINED, JS_PROP_C_W_E) <
                    0 ||
                JS_DefinePropertyValue(ctx, stream, st->atom__storedError, JS_UNDEFINED,
                                       JS_PROP_C_W_E) < 0 ||
                JS_DefinePropertyValue(ctx, stream, st->atom__disturbed, JS_FALSE, JS_PROP_C_W_E) <
                    0 ||
                JS_DefinePropertyValue(ctx, ctrl, st->atom__controlledReadableStream,
                                       JS_DupValue(ctx, stream), JS_PROP_C_W_E) < 0 ||
                JS_DefinePropertyValue(ctx, ctrl, st->atom__queue,
                                       JS_DupValue(ctx, st->rs_empty_queue), JS_PROP_C_W_E) < 0 ||
                JS_DefinePropertyValue(ctx, ctrl, st->atom__queueTotalSize, JS_NewInt32(ctx, 0),
                                       JS_PROP_C_W_E) < 0 ||
                JS_DefinePropertyValue(ctx, ctrl, st->atom__started, JS_TRUE, JS_PROP_C_W_E) < 0 ||
                JS_DefinePropertyValue(ctx, ctrl, st->atom__closeRequested, JS_FALSE,
                                       JS_PROP_C_W_E) < 0 ||
                JS_DefinePropertyValue(ctx, ctrl, st->atom__pullAgain, JS_FALSE, JS_PROP_C_W_E) <
                    0 ||
                JS_DefinePropertyValue(ctx, ctrl, st->atom__pulling, JS_FALSE, JS_PROP_C_W_E) < 0 ||
                JS_DefinePropertyValue(ctx, ctrl, st->atom__strategySizeAlgorithm,
                                       JS_DupValue(ctx, st->rs_size_algo), JS_PROP_C_W_E) < 0 ||
                JS_DefinePropertyValue(ctx, ctrl, st->atom__strategyHWM, JS_NewInt32(ctx, 0),
                                       JS_PROP_C_W_E) < 0 ||
                JS_DefinePropertyValue(ctx, ctrl, st->atom__capsidFastKind, JS_NewInt32(ctx, kind),
                                       JS_PROP_C_W_E) < 0 ||
                JS_DefinePropertyValue(ctx, ctrl, st->atom__capsidFastData, JS_DupValue(ctx, data),
                                       JS_PROP_C_W_E) < 0 ||
                JS_DefinePropertyValue(ctx, ctrl, st->atom__capsidFastPulled, JS_FALSE,
                                       JS_PROP_C_W_E) < 0 ||
                JS_DefinePropertyValue(ctx, ctrl, st->atom__pullAlgorithm,
                                       JS_DupValue(ctx, st->rs_fast_pull), JS_PROP_C_W_E) < 0 ||
                JS_DefinePropertyValue(ctx, ctrl, st->atom__cancelAlgorithm,
                                       JS_DupValue(ctx, st->rs_fast_cancel), JS_PROP_C_W_E) < 0 ||
                JS_DefinePropertyValue(ctx, stream, st->atom__readableStreamController, ctrl,
                                       JS_PROP_C_W_E) < 0) {
                JS_FreeValue(ctx, stream);
                return JS_EXCEPTION;
            }
            return stream;
        }
    }
    if (!JS_IsFunction(ctx, st->helper_create_fallback_fast_stream)) {
        return JS_ThrowInternalError(ctx, "fast stream fallback helper missing");
    }
    JSValue args[2] = {JS_NewInt32(ctx, kind), data};
    return JS_Call(ctx, st->helper_create_fallback_fast_stream, JS_UNDEFINED, 2, args);
}

JSValue create_consumed_fast_body_stream_c(JSContext* ctx, FetchContextState* st) {
    if (st->has_fast_stream_intrinsics) {
        JSValue ctor_proto = JS_GetProperty(ctx, st->rs_ctor, st->atom_prototype);
        const bool intact = JS_IsObject(ctor_proto) &&
                            JS_VALUE_GET_PTR(ctor_proto) == JS_VALUE_GET_PTR(st->rs_proto);
        JS_FreeValue(ctx, ctor_proto);
        if (intact) {
            JSValue stream = JS_NewObjectProto(ctx, st->rs_proto);
            if (JS_IsException(stream)) {
                return JS_EXCEPTION;
            }
            JSValue ctrl = JS_NewObjectProto(ctx, st->rs_default_ctrl_proto);
            if (JS_IsException(ctrl)) {
                JS_FreeValue(ctx, stream);
                return JS_EXCEPTION;
            }
            if (JS_DefinePropertyValue(ctx, stream, st->atom__state,
                                       JS_DupValue(ctx, st->str_closed), JS_PROP_C_W_E) < 0 ||
                JS_DefinePropertyValue(ctx, stream, st->atom__reader,
                                       JS_DupValue(ctx, st->rs_consumed_reader),
                                       JS_PROP_C_W_E) < 0 ||
                JS_DefinePropertyValue(ctx, stream, st->atom__storedError, JS_UNDEFINED,
                                       JS_PROP_C_W_E) < 0 ||
                JS_DefinePropertyValue(ctx, stream, st->atom__disturbed, JS_TRUE, JS_PROP_C_W_E) <
                    0 ||
                JS_DefinePropertyValue(ctx, ctrl, st->atom__controlledReadableStream,
                                       JS_DupValue(ctx, stream), JS_PROP_C_W_E) < 0 ||
                JS_DefinePropertyValue(ctx, ctrl, st->atom__queue,
                                       JS_DupValue(ctx, st->rs_empty_queue), JS_PROP_C_W_E) < 0 ||
                JS_DefinePropertyValue(ctx, ctrl, st->atom__queueTotalSize, JS_NewInt32(ctx, 0),
                                       JS_PROP_C_W_E) < 0 ||
                JS_DefinePropertyValue(ctx, ctrl, st->atom__started, JS_TRUE, JS_PROP_C_W_E) < 0 ||
                JS_DefinePropertyValue(ctx, ctrl, st->atom__closeRequested, JS_TRUE,
                                       JS_PROP_C_W_E) < 0 ||
                JS_DefinePropertyValue(ctx, ctrl, st->atom__pullAgain, JS_FALSE, JS_PROP_C_W_E) <
                    0 ||
                JS_DefinePropertyValue(ctx, ctrl, st->atom__pulling, JS_FALSE, JS_PROP_C_W_E) < 0 ||
                JS_DefinePropertyValue(ctx, ctrl, st->atom__strategySizeAlgorithm, JS_UNDEFINED,
                                       JS_PROP_C_W_E) < 0 ||
                JS_DefinePropertyValue(ctx, ctrl, st->atom__strategyHWM, JS_NewInt32(ctx, 0),
                                       JS_PROP_C_W_E) < 0 ||
                JS_DefinePropertyValue(ctx, ctrl, st->atom__capsidFastKind, JS_NewInt32(ctx, 0),
                                       JS_PROP_C_W_E) < 0 ||
                JS_DefinePropertyValue(ctx, ctrl, st->atom__capsidFastData, JS_NULL,
                                       JS_PROP_C_W_E) < 0 ||
                JS_DefinePropertyValue(ctx, ctrl, st->atom__capsidFastPulled, JS_TRUE,
                                       JS_PROP_C_W_E) < 0 ||
                JS_DefinePropertyValue(ctx, ctrl, st->atom__pullAlgorithm, JS_UNDEFINED,
                                       JS_PROP_C_W_E) < 0 ||
                JS_DefinePropertyValue(ctx, ctrl, st->atom__cancelAlgorithm, JS_UNDEFINED,
                                       JS_PROP_C_W_E) < 0 ||
                JS_DefinePropertyValue(ctx, stream, st->atom__readableStreamController, ctrl,
                                       JS_PROP_C_W_E) < 0) {
                JS_FreeValue(ctx, stream);
                return JS_EXCEPTION;
            }
            return stream;
        }
    }
    if (!JS_IsFunction(ctx, st->helper_create_fallback_consumed_stream)) {
        return JS_ThrowInternalError(ctx, "consumed stream fallback helper missing");
    }
    return JS_Call(ctx, st->helper_create_fallback_consumed_stream, JS_UNDEFINED, 0, nullptr);
}

JSValue materialize_fast_body_c(JSContext* ctx, FetchContextState* st, HttpBodySlots* b,
                                bool exposed) {
    sync_slot_if_committed_c(ctx, st, b);
    if (exposed) {
        b->body_exposed = true;
    }
    if (!JS_IsNull(b->body_stream) || b->body_fast_kind == 0) {
        return JS_DupValue(ctx, b->body_stream);
    }
    const uint8_t kind = b->body_fast_kind;
    JSValue data = b->body_fast_data;
    JSValue stream = create_fast_body_stream_c(ctx, st, kind, data);
    if (JS_IsException(stream)) {
        return JS_EXCEPTION;
    }
    int64_t new_size = -1;
    if (kind == 2) {
        size_t byte_len = 0;
        if (JS_GetUint8Array(ctx, &byte_len, data) != nullptr) {
            new_size = static_cast<int64_t>(byte_len);
        }
    }
    b->no_body = false;
    b->body_size = new_size;
    b->body_fast_kind = 0;
    JS_FreeValue(ctx, b->body_fast_data);
    b->body_fast_data = JS_NULL;
    JS_FreeValue(ctx, b->pending_commit);
    b->pending_commit = JS_NULL;
    JS_FreeValue(ctx, b->pending_consumed_stream);
    b->pending_consumed_stream = JS_NULL;
    b->body_stream = stream;
    return JS_DupValue(ctx, stream);
}

// Consumes an unpulled synthesized FastBodyStream on `b->body_stream` if and
// only if all prototype/own-property/state invariants are intact.
// Returns: 1 = extracted into `*out_data` (owned ref), 0 = not eligible, -1 = exception.
int try_consume_synthesized_fast_stream(JSContext* ctx, FetchContextState* st, HttpBodySlots* b,
                                        JSValue* out_data) {
    if (!st->has_fast_stream_intrinsics || !JS_IsObject(b->body_stream)) {
        return 0;
    }
    if (get_fast_stream_data(ctx, b->body_stream) != nullptr) {
        return 0;
    }
    JSValueConst stream = b->body_stream;
    JSValue s_proto = JS_GetPrototype(ctx, stream);
    const bool s_proto_ok =
        JS_IsObject(s_proto) && JS_VALUE_GET_PTR(s_proto) == JS_VALUE_GET_PTR(st->rs_proto);
    JS_FreeValue(ctx, s_proto);
    if (!s_proto_ok) {
        return 0;
    }

    JSValue ctrl = JS_GetProperty(ctx, stream, st->atom__readableStreamController);
    if (JS_IsException(ctrl)) {
        return -1;
    }
    if (!JS_IsObject(ctrl)) {
        JS_FreeValue(ctx, ctrl);
        return 0;
    }

    // Fast pre-check: own _capsidFastKind > 0 and !_capsidFastPulled.
    JSPropertyDescriptor fk_desc;
    const int has_fk = JS_GetOwnProperty(ctx, &fk_desc, ctrl, st->atom__capsidFastKind);
    if (has_fk != 1) {
        JS_FreeValue(ctx, ctrl);
        return has_fk < 0 ? -1 : 0;
    }
    int32_t fk_val = 0;
    const bool fk_ok = (fk_desc.flags & JS_PROP_GETSET) == 0 && JS_IsNumber(fk_desc.value) &&
                       JS_ToInt32(ctx, &fk_val, fk_desc.value) == 0 && fk_val > 0;
    free_prop_desc(ctx, fk_desc);
    if (!fk_ok) {
        JS_FreeValue(ctx, ctrl);
        return 0;
    }

    JSValue pulled = JS_GetProperty(ctx, ctrl, st->atom__capsidFastPulled);
    if (JS_IsException(pulled)) {
        JS_FreeValue(ctx, ctrl);
        return -1;
    }
    const bool is_pulled = JS_ToBool(ctx, pulled) > 0;
    JS_FreeValue(ctx, pulled);
    if (is_pulled) {
        JS_FreeValue(ctx, ctrl);
        return 0;
    }

    // Prototype & own-property tamper checks matching js/fetch.js exactly.
    JSValue c_proto = JS_GetPrototype(ctx, ctrl);
    const bool c_proto_ok = JS_IsObject(c_proto) && JS_VALUE_GET_PTR(c_proto) ==
                                                        JS_VALUE_GET_PTR(st->rs_default_ctrl_proto);
    JS_FreeValue(ctx, c_proto);
    if (!c_proto_ok) {
        JS_FreeValue(ctx, ctrl);
        return 0;
    }

    int own_gr = has_own_atom(ctx, stream, st->atom_getReader);
    if (own_gr != 0) {
        JS_FreeValue(ctx, ctrl);
        return own_gr < 0 ? -1 : 0;
    }
    int own_lk = has_own_atom(ctx, stream, st->atom_locked);
    if (own_lk != 0) {
        JS_FreeValue(ctx, ctrl);
        return own_lk < 0 ? -1 : 0;
    }

    auto same_prop = [ctx](JSValueConst obj, JSAtom atom, JSValueConst expected) -> int {
        JSValue v = JS_GetProperty(ctx, obj, atom);
        if (JS_IsException(v)) {
            return -1;
        }
        const bool eq = JS_IsObject(v) && JS_IsObject(expected) &&
                        JS_VALUE_GET_PTR(v) == JS_VALUE_GET_PTR(expected);
        JS_FreeValue(ctx, v);
        return eq ? 1 : 0;
    };

    int r = same_prop(st->rs_proto, st->atom_getReader, st->rs_get_reader);
    if (r != 1) {
        JS_FreeValue(ctx, ctrl);
        return r < 0 ? -1 : 0;
    }
    r = same_prop(st->rs_default_reader_proto, st->atom_read, st->rs_default_reader_read);
    if (r != 1) {
        JS_FreeValue(ctx, ctrl);
        return r < 0 ? -1 : 0;
    }
    r = same_prop(st->rs_default_ctrl_proto, st->atom_close, st->rs_default_ctrl_close);
    if (r != 1) {
        JS_FreeValue(ctx, ctrl);
        return r < 0 ? -1 : 0;
    }

    JSValue s_state = JS_GetProperty(ctx, stream, st->atom__state);
    if (JS_IsException(s_state)) {
        JS_FreeValue(ctx, ctrl);
        return -1;
    }
    const bool state_readable = JS_IsStrictEqual(ctx, s_state, st->str_readable);
    JS_FreeValue(ctx, s_state);
    if (!state_readable) {
        JS_FreeValue(ctx, ctrl);
        return 0;
    }

    JSValue s_dist = JS_GetProperty(ctx, stream, st->atom__disturbed);
    if (JS_IsException(s_dist)) {
        JS_FreeValue(ctx, ctrl);
        return -1;
    }
    const bool dist_false = JS_IsBool(s_dist) && JS_VALUE_GET_BOOL(s_dist) == 0;
    JS_FreeValue(ctx, s_dist);
    if (!dist_false) {
        JS_FreeValue(ctx, ctrl);
        return 0;
    }

    JSValue s_reader = JS_GetProperty(ctx, stream, st->atom__reader);
    if (JS_IsException(s_reader)) {
        JS_FreeValue(ctx, ctrl);
        return -1;
    }
    const bool reader_undef = JS_IsUndefined(s_reader);
    JS_FreeValue(ctx, s_reader);
    if (!reader_undef) {
        JS_FreeValue(ctx, ctrl);
        return 0;
    }

    JSValue data = JS_GetProperty(ctx, ctrl, st->atom__capsidFastData);
    if (JS_IsException(data)) {
        JS_FreeValue(ctx, ctrl);
        return -1;
    }

    // Atomically mark synthesized stream closed & disturbed and consume Response body.
    if (JS_SetProperty(ctx, ctrl, st->atom__capsidFastPulled, JS_TRUE) < 0 ||
        JS_SetProperty(ctx, ctrl, st->atom__capsidFastKind, JS_NewInt32(ctx, 0)) < 0 ||
        JS_SetProperty(ctx, ctrl, st->atom__capsidFastData, JS_NULL) < 0 ||
        JS_SetProperty(ctx, ctrl, st->atom__closeRequested, JS_TRUE) < 0 ||
        JS_SetProperty(ctx, ctrl, st->atom__pullAlgorithm, JS_UNDEFINED) < 0 ||
        JS_SetProperty(ctx, ctrl, st->atom__cancelAlgorithm, JS_UNDEFINED) < 0 ||
        JS_SetProperty(ctx, ctrl, st->atom__strategySizeAlgorithm, JS_UNDEFINED) < 0 ||
        JS_SetProperty(ctx, stream, st->atom__disturbed, JS_TRUE) < 0 ||
        JS_SetProperty(ctx, stream, st->atom__state, JS_DupValue(ctx, st->str_closed)) < 0 ||
        JS_SetProperty(ctx, stream, st->atom__reader, JS_DupValue(ctx, st->rs_consumed_reader)) <
            0) {
        JS_FreeValue(ctx, data);
        JS_FreeValue(ctx, ctrl);
        return -1;
    }
    JS_FreeValue(ctx, ctrl);

    JS_FreeValue(ctx, b->pending_commit);
    b->pending_commit = JS_NULL;
    JS_FreeValue(ctx, b->pending_consumed_stream);
    b->pending_consumed_stream = JS_NULL;
    b->body_consumed = true;
    *out_data = data;
    return 1;
}

// --- Method normalization for Request ---

JSValue normalize_method_c(JSContext* ctx, FetchContextState* st, JSValueConst val) {
    JSValue str_val = JS_IsString(val) ? JS_DupValue(ctx, val) : JS_ToString(ctx, val);
    if (JS_IsException(str_val)) {
        return JS_EXCEPTION;
    }
    size_t len = 0;
    const char* ptr = JS_ToCStringLen(ctx, &len, str_val);
    if (ptr == nullptr) {
        JS_FreeValue(ctx, str_val);
        return JS_EXCEPTION;
    }
    // Fast uppercase interned match (GET, POST, HEAD, PUT, DELETE, OPTIONS, PATCH).
    if (len == 3) {
        if (std::memcmp(ptr, "GET", 3) == 0) {
            JS_FreeCString(ctx, ptr);
            JS_FreeValue(ctx, str_val);
            return JS_DupValue(ctx, st->str_GET);
        }
        if (std::memcmp(ptr, "PUT", 3) == 0) {
            JS_FreeCString(ctx, ptr);
            JS_FreeValue(ctx, str_val);
            return JS_DupValue(ctx, st->str_PUT);
        }
    } else if (len == 4) {
        if (std::memcmp(ptr, "POST", 4) == 0) {
            JS_FreeCString(ctx, ptr);
            JS_FreeValue(ctx, str_val);
            return JS_DupValue(ctx, st->str_POST);
        }
        if (std::memcmp(ptr, "HEAD", 4) == 0) {
            JS_FreeCString(ctx, ptr);
            JS_FreeValue(ctx, str_val);
            return JS_DupValue(ctx, st->str_HEAD);
        }
    } else if (len == 5 && std::memcmp(ptr, "PATCH", 5) == 0) {
        JS_FreeCString(ctx, ptr);
        JS_FreeValue(ctx, str_val);
        return JS_DupValue(ctx, st->str_PATCH);
    } else if (len == 6 && std::memcmp(ptr, "DELETE", 6) == 0) {
        JS_FreeCString(ctx, ptr);
        JS_FreeValue(ctx, str_val);
        return JS_DupValue(ctx, st->str_DELETE);
    } else if (len == 7 && std::memcmp(ptr, "OPTIONS", 7) == 0) {
        JS_FreeCString(ctx, ptr);
        JS_FreeValue(ctx, str_val);
        return JS_DupValue(ctx, st->str_OPTIONS);
    }
    // Case-insensitive standard method normalization.
    if (len >= 3 && len <= 7) {
        char up[8];
        for (size_t i = 0; i < len; ++i) {
            const unsigned char c = static_cast<unsigned char>(ptr[i]);
            up[i] = (c >= 'a' && c <= 'z') ? static_cast<char>(c - 32u) : ptr[i];
        }
        up[len] = '\0';
        JSValue interned = JS_UNDEFINED;
        if (len == 3 && std::memcmp(up, "GET", 3) == 0) {
            interned = st->str_GET;
        } else if (len == 3 && std::memcmp(up, "PUT", 3) == 0) {
            interned = st->str_PUT;
        } else if (len == 4 && std::memcmp(up, "POST", 4) == 0) {
            interned = st->str_POST;
        } else if (len == 4 && std::memcmp(up, "HEAD", 4) == 0) {
            interned = st->str_HEAD;
        } else if (len == 5 && std::memcmp(up, "PATCH", 5) == 0) {
            interned = st->str_PATCH;
        } else if (len == 5 && std::memcmp(up, "TRACE", 5) == 0) {
            JS_FreeCString(ctx, ptr);
            JS_FreeValue(ctx, str_val);
            return JS_NewStringLen(ctx, "TRACE", 5);
        } else if (len == 6 && std::memcmp(up, "DELETE", 6) == 0) {
            interned = st->str_DELETE;
        } else if (len == 7 && std::memcmp(up, "OPTIONS", 7) == 0) {
            interned = st->str_OPTIONS;
        } else if (len == 7 && std::memcmp(up, "CONNECT", 7) == 0) {
            JS_FreeCString(ctx, ptr);
            JS_FreeValue(ctx, str_val);
            return JS_NewStringLen(ctx, "CONNECT", 7);
        }
        if (!JS_IsUndefined(interned)) {
            JS_FreeCString(ctx, ptr);
            JS_FreeValue(ctx, str_val);
            return JS_DupValue(ctx, interned);
        }
    }
    JS_FreeCString(ctx, ptr);
    return str_val;
}

// --- Response constructor & accessors ---

bool is_fast_response_init_c(JSContext* ctx, FetchContextState* st, JSValueConst init) {
    if (!JS_IsObject(init) || JS_IsProxy(init)) {
        return false;
    }
    JSValue proto = JS_GetPrototype(ctx, init);
    const bool proto_ok =
        JS_IsObject(proto) && JS_VALUE_GET_PTR(proto) == JS_VALUE_GET_PTR(st->response_proto);
    JS_FreeValue(ctx, proto);
    if (!proto_ok) {
        return false;
    }
    if (has_own_atom(ctx, init, st->atom_headers) != 0 ||
        has_own_atom(ctx, init, st->atom_webSocket) != 0 ||
        has_own_atom(ctx, init, st->atom_status) != 0 ||
        has_own_atom(ctx, init, st->atom_statusText) != 0) {
        return false;
    }
    if (proto_has_same_getter(ctx, st->response_proto, st->atom_headers,
                              st->response_headers_getter) != 1 ||
        proto_has_same_getter(ctx, st->response_proto, st->atom_webSocket,
                              st->response_ws_getter) != 1 ||
        proto_has_same_getter(ctx, st->response_proto, st->atom_status,
                              st->response_status_getter) != 1 ||
        proto_has_same_getter(ctx, st->response_proto, st->atom_statusText,
                              st->response_status_text_getter) != 1) {
        return false;
    }
    return true;
}

// Validates that a JS string contains only Web IDL ByteString code units (<= 0xFF).
// Returns 1 if valid, 0 if invalid (throws TypeError), -1 on internal error.
int validate_bytestring_js(JSContext* ctx, JSValueConst str_val) {
    size_t len = 0;
    const char* ptr = JS_ToCStringLen(ctx, &len, str_val);
    if (ptr == nullptr) {
        return -1;
    }
    size_t char_index = 0;
    for (size_t i = 0; i < len; ++i, ++char_index) {
        const uint8_t c = static_cast<uint8_t>(ptr[i]);
        if (c < 0x80u) {
            continue;
        }
        if ((c == 0xC2u || c == 0xC3u) && i + 1 < len &&
            (static_cast<uint8_t>(ptr[i + 1]) & 0xC0u) == 0x80u) {
            ++i;
            continue;
        }
        JS_FreeCString(ctx, ptr);
        JS_ThrowTypeError(
            ctx,
            "Cannot convert string to ByteString because character at index %zu has value "
            "greater than 255.",
            char_index);
        return 0;
    }
    JS_FreeCString(ctx, ptr);
    return 1;
}

JSValue construct_response_with_bag(JSContext* ctx, FetchContextState* st, JSValueConst proto,
                                    JSValueConst body_arg, HeaderBagData* h_bag,
                                    bool has_init_status, double status_val,
                                    JSValueConst init_status_text, JSValueConst init_ws,
                                    JSValueConst converted_headers = JS_UNDEFINED,
                                    const char* default_content_type = nullptr) {
    const double status = has_init_status ? status_val : 200.0;
    const bool has_ws = !JS_IsUndefined(init_ws) && !JS_IsNull(init_ws);
    if (has_ws) {
        if (!JS_IsFunction(ctx, st->helper_is_ws_endpoint)) {
            h_bag->release();
            return JS_ThrowInternalError(ctx, "WebSocket endpoint helper missing");
        }
        JSValue arg = init_ws;
        JSValue ok_ws = JS_Call(ctx, st->helper_is_ws_endpoint, JS_UNDEFINED, 1, &arg);
        if (JS_IsException(ok_ws)) {
            h_bag->release();
            return JS_EXCEPTION;
        }
        const bool valid_ws = JS_ToBool(ctx, ok_ws) > 0;
        JS_FreeValue(ctx, ok_ws);
        if (!valid_ws) {
            h_bag->release();
            return JS_ThrowTypeError(
                ctx, "Incorrect type for the 'webSocket' field on 'InitializerDict': the provided "
                     "value is not of type 'WebSocket'.");
        }
    }

    JSValue body = JS_DupValue(ctx, body_arg);
    if (status == 101.0) {
        if (!has_ws) {
            JS_FreeValue(ctx, body);
            h_bag->release();
            return JS_ThrowRangeError(
                ctx, "Responses may only be constructed with status codes in the range 200 to 599, "
                     "inclusive.");
        }
        if (!JS_IsNull(body) && !JS_IsUndefined(body)) {
            JSValue arg = body;
            JSValue is_empty = JS_Call(ctx, st->helper_is_empty_fixed_body, JS_UNDEFINED, 1, &arg);
            if (JS_IsException(is_empty)) {
                JS_FreeValue(ctx, body);
                h_bag->release();
                return JS_EXCEPTION;
            }
            if (JS_ToBool(ctx, is_empty) > 0) {
                JS_FreeValue(ctx, body);
                body = JS_NULL;
            }
            JS_FreeValue(ctx, is_empty);
        }
    } else {
        if (has_ws) {
            JS_FreeValue(ctx, body);
            h_bag->release();
            return JS_ThrowRangeError(ctx, "Responses with a WebSocket must have status code 101.");
        }
        if (std::isnan(status) || !(status >= 200.0 && status <= 599.0)) {
            JS_FreeValue(ctx, body);
            h_bag->release();
            char buf[96];
            if (std::isnan(status)) {
                std::snprintf(buf, sizeof(buf),
                              "The status provided (NaN) is outside the range [200, 599].");
            } else {
                std::snprintf(buf, sizeof(buf),
                              "The status provided (%.17g) is outside the range [200, 599].",
                              status);
            }
            return JS_ThrowRangeError(ctx, "%s", buf);
        }
    }

    if (!JS_IsUndefined(converted_headers)) {
        if (!JS_IsFunction(ctx, st->helper_fill_headers_converted)) {
            JS_FreeValue(ctx, body);
            h_bag->release();
            return JS_ThrowInternalError(ctx, "headers fill helper missing");
        }
        h_bag->retain();
        JSValue bag_js = wrap_bag_as_object(ctx, h_bag);
        if (JS_IsException(bag_js)) {
            JS_FreeValue(ctx, body);
            h_bag->release();
            return JS_EXCEPTION;
        }
        JSValue fill_args[2] = {bag_js, converted_headers};
        JSValue fill_r =
            JS_Call(ctx, st->helper_fill_headers_converted, JS_UNDEFINED, 2, fill_args);
        JS_FreeValue(ctx, bag_js);
        if (JS_IsException(fill_r)) {
            JS_FreeValue(ctx, body);
            h_bag->release();
            return JS_EXCEPTION;
        }
        JS_FreeValue(ctx, fill_r);
    }

    if (!JS_IsNull(body) && !JS_IsUndefined(body) && is_null_body_status(status)) {
        JS_FreeValue(ctx, body);
        h_bag->release();
        return JS_ThrowTypeError(
            ctx, "%s",
            status == 101.0
                ? "Response with null body status (101, 204, 205, or 304) cannot have a body."
                : "Response with a null-body status cannot have a body");
    }

    JSValue status_text = JS_UNDEFINED;
    if (JS_IsUndefined(init_status_text)) {
        status_text =
            JS_DupValue(ctx, status == 101.0 ? st->str_switching_protocols : st->str_empty);
    } else if (JS_IsString(init_status_text)) {
        status_text = JS_DupValue(ctx, init_status_text);
    } else {
        status_text = JS_ToString(ctx, init_status_text);
        if (JS_IsException(status_text)) {
            JS_FreeValue(ctx, body);
            h_bag->release();
            return JS_EXCEPTION;
        }
    }

    const RuntimeClassIds ids = ensure_runtime_classes(ctx);
    JSValue res_obj = JS_NewObjectProtoClass(ctx, proto, ids.response_id);
    if (JS_IsException(res_obj)) {
        JS_FreeValue(ctx, status_text);
        JS_FreeValue(ctx, body);
        h_bag->release();
        return JS_EXCEPTION;
    }

    ResponseData* d = alloc_response_data();
    d->status = status;
    d->ok = (status >= 200.0 && status < 300.0);
    d->redirected = false;
    d->type_kind = 0;
    d->headers_bag = h_bag;
    d->status_text = status_text;
    d->url = JS_DupValue(ctx, st->str_empty);
    d->web_socket = status == 101.0 ? JS_DupValue(ctx, init_ws) : JS_NULL;

    bool need_complex_body = false;
    if (JS_IsNull(body) || JS_IsUndefined(body)) {
        d->body.no_body = true;
        d->body.body_init = body; // transfers ownership
        d->body.body_size = 0;
    } else if (JS_IsString(body)) {
        if (JS_IsStrictEqual(ctx, body, st->str_empty)) {
            d->body.no_body = true;
            d->body.body_init = body;
            d->body.body_size = 0;
        } else {
            d->body.no_body = false;
            d->body.body_init = JS_DupValue(ctx, body);
            d->body.body_size = -1;
            d->body.body_fast_kind = 1;
            d->body.body_fast_data = body; // transfers ownership
        }
        if (!h_bag->has("content-type", 12)) {
            h_bag->set_normalized("content-type",
                                  default_content_type != nullptr ? default_content_type
                                                                  : "text/plain;charset=UTF-8",
                                  false);
        }
    } else if (JS_IsObject(body) && st->has_fast_stream_intrinsics) {
        JSValue b_proto = JS_GetPrototype(ctx, body);
        const bool is_rs =
            JS_IsObject(b_proto) && JS_VALUE_GET_PTR(b_proto) == JS_VALUE_GET_PTR(st->rs_proto);
        JS_FreeValue(ctx, b_proto);
        if (is_rs) {
            d->body.no_body = false;
            d->body.body_init = JS_DupValue(ctx, body);
            d->body.body_size = -1;
            d->body.body_stream = body; // transfers ownership
        } else {
            need_complex_body = true;
        }
    } else {
        need_complex_body = true;
    }

    JS_SetOpaque(res_obj, d);
    if (st->binding_http_tracking) {
        ++st->binding_res_brands;
    }

    if (status == 101.0 && JS_IsFunction(ctx, st->helper_set_response_ws)) {
        JSValue ws_args[2] = {res_obj, init_ws};
        JSValue r = JS_Call(ctx, st->helper_set_response_ws, JS_UNDEFINED, 2, ws_args);
        if (JS_IsException(r)) {
            if (need_complex_body) {
                JS_FreeValue(ctx, body);
            }
            JS_FreeValue(ctx, res_obj);
            return JS_EXCEPTION;
        }
        JS_FreeValue(ctx, r);
    }

    if (need_complex_body) {
        if (!JS_IsFunction(ctx, st->helper_init_complex_body)) {
            JS_FreeValue(ctx, body);
            JS_FreeValue(ctx, res_obj);
            return JS_ThrowInternalError(ctx, "complex body helper missing");
        }
        h_bag->retain();
        JSValue bag_js = wrap_bag_as_object(ctx, h_bag);
        if (JS_IsException(bag_js)) {
            JS_FreeValue(ctx, body);
            JS_FreeValue(ctx, res_obj);
            return JS_EXCEPTION;
        }
        JSValue cb_args[3] = {res_obj, body, bag_js};
        JSValue r = JS_Call(ctx, st->helper_init_complex_body, JS_UNDEFINED, 3, cb_args);
        JS_FreeValue(ctx, bag_js);
        JS_FreeValue(ctx, body);
        if (JS_IsException(r)) {
            JS_FreeValue(ctx, res_obj);
            return JS_EXCEPTION;
        }
        JS_FreeValue(ctx, r);
    }

    return res_obj;
}

JSValue js_response_ctor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
    FetchContextState* st = get_fetch_state(ctx);
    if (st == nullptr) {
        return JS_ThrowInternalError(ctx, "Fetch runtime not initialized");
    }
    JSValue proto = JS_UNDEFINED;
    bool free_proto = false;
    if (JS_VALUE_GET_PTR(new_target) == JS_VALUE_GET_PTR(st->response_ctor)) {
        proto = st->response_proto;
    } else {
        proto = JS_GetProperty(ctx, new_target, st->atom_prototype);
        if (JS_IsException(proto)) {
            return JS_EXCEPTION;
        }
        if (!JS_IsObject(proto)) {
            JS_FreeValue(ctx, proto);
            proto = JS_DupValue(ctx, st->response_proto);
        }
        free_proto = true;
    }
    auto cleanup_proto = [ctx, &proto, free_proto]() {
        if (free_proto) {
            JS_FreeValue(ctx, proto);
        }
    };

    JSValueConst body = argc >= 1 ? argv[0] : JS_NULL;
    JSValueConst init = argc >= 2 ? argv[1] : JS_UNDEFINED;

    if (JS_IsUndefined(init) || JS_IsNull(init)) {
        HeaderBagData* h_bag = HeaderBagData::create();
        JSValue out = construct_response_with_bag(ctx, st, proto, body, h_bag, false, 200.0,
                                                  JS_UNDEFINED, JS_UNDEFINED);
        cleanup_proto();
        return out;
    }

    // Ultra-fast path: `new Response(res.body, res)` (Hono c.header() cloning!).
    if (const ResponseData* src = get_response_data(ctx, init)) {
        if (is_fast_response_init_c(ctx, st, init)) {
            const HeaderBagData* src_bag =
                src->headers_bag != nullptr
                    ? src->headers_bag
                    : (!JS_IsNull(src->headers_obj) ? get_headers_mutable(ctx, src->headers_obj)
                                                    : nullptr);
            if (src_bag != nullptr) {
                HeaderBagData* cloned_bag = src_bag->clone();
                JSValue out = construct_response_with_bag(
                    ctx, st, proto, body, cloned_bag, true, src->status, src->status_text,
                    src->status == 101.0 ? src->web_socket : JS_NULL);
                cleanup_proto();
                return out;
            }
        }
    }

    if (!JS_IsObject(init)) {
        cleanup_proto();
        return JS_ThrowTypeError(
            ctx,
            "Failed to construct 'Response': The provided value is not of type 'ResponseInit'.");
    }

    // Standard ResponseInit dictionary path: read and convert each member in
    // canonical Web IDL lexicographical order (headers -> status -> statusText
    // -> webSocket) before reading the next member.
    JSValue init_headers = JS_GetProperty(ctx, init, st->atom_headers);
    if (JS_IsException(init_headers)) {
        cleanup_proto();
        return JS_EXCEPTION;
    }

    // Phase 1 of HeadersInit conversion (Web IDL sequence/record of ByteStrings)
    // runs during dictionary conversion; HTTP field-name/value validation is
    // deferred to Fetch's fill step after all ResponseInit members are converted.
    HeaderBagData* h_bag = nullptr;
    JSValue converted_headers = JS_UNDEFINED;
    if (JS_IsUndefined(init_headers)) {
        h_bag = HeaderBagData::create();
    } else if (!JS_IsObject(init_headers)) {
        JS_FreeValue(ctx, init_headers);
        cleanup_proto();
        return JS_ThrowTypeError(
            ctx, "Failed to construct 'Headers': constructor parameter 1 is not of type "
                 "'Headers or Sequence or object'.");
    } else {
        const HeaderBagData* src_hdr = get_headers_mutable(ctx, init_headers);
        if (src_hdr != nullptr && can_fast_copy_headers(ctx, st, init_headers)) {
            h_bag = src_hdr->clone();
        } else {
            HeaderBagData* tmp_bag = HeaderBagData::create();
            const int plain = try_init_from_plain_record(ctx, st, tmp_bag, init_headers, true);
            if (plain < 0) {
                tmp_bag->release();
                JS_FreeValue(ctx, init_headers);
                cleanup_proto();
                return JS_EXCEPTION;
            }
            if (plain == 1) {
                h_bag = tmp_bag;
            } else {
                tmp_bag->release();
                if (!JS_IsFunction(ctx, st->helper_convert_headers_init)) {
                    JS_FreeValue(ctx, init_headers);
                    cleanup_proto();
                    return JS_ThrowInternalError(ctx, "headers conversion helper missing");
                }
                JSValue conv_arg = init_headers;
                converted_headers =
                    JS_Call(ctx, st->helper_convert_headers_init, JS_UNDEFINED, 1, &conv_arg);
                if (JS_IsException(converted_headers)) {
                    JS_FreeValue(ctx, init_headers);
                    cleanup_proto();
                    return JS_EXCEPTION;
                }
                h_bag = HeaderBagData::create();
            }
        }
    }
    JS_FreeValue(ctx, init_headers);

    JSValue init_status_val = JS_GetProperty(ctx, init, st->atom_status);
    if (JS_IsException(init_status_val)) {
        h_bag->release();
        JS_FreeValue(ctx, converted_headers);
        cleanup_proto();
        return JS_EXCEPTION;
    }
    bool has_status = false;
    double status_num = 200.0;
    if (!JS_IsUndefined(init_status_val)) {
        has_status = true;
        uint32_t raw_u32 = 0;
        if (JS_ToUint32(ctx, &raw_u32, init_status_val) < 0) {
            h_bag->release();
            JS_FreeValue(ctx, converted_headers);
            JS_FreeValue(ctx, init_status_val);
            cleanup_proto();
            return JS_EXCEPTION;
        }
        status_num = static_cast<double>(raw_u32 & 0xFFFFu);
    }
    JS_FreeValue(ctx, init_status_val);

    JSValue init_status_text_raw = JS_GetProperty(ctx, init, st->atom_statusText);
    if (JS_IsException(init_status_text_raw)) {
        h_bag->release();
        JS_FreeValue(ctx, converted_headers);
        cleanup_proto();
        return JS_EXCEPTION;
    }
    JSValue init_status_text = JS_UNDEFINED;
    if (!JS_IsUndefined(init_status_text_raw)) {
        init_status_text = JS_ToString(ctx, init_status_text_raw);
        JS_FreeValue(ctx, init_status_text_raw);
        if (JS_IsException(init_status_text)) {
            h_bag->release();
            JS_FreeValue(ctx, converted_headers);
            cleanup_proto();
            return JS_EXCEPTION;
        }
        if (validate_bytestring_js(ctx, init_status_text) <= 0) {
            h_bag->release();
            JS_FreeValue(ctx, converted_headers);
            JS_FreeValue(ctx, init_status_text);
            cleanup_proto();
            return JS_EXCEPTION;
        }
    }

    JSValue init_ws = JS_GetProperty(ctx, init, st->atom_webSocket);
    if (JS_IsException(init_ws)) {
        h_bag->release();
        JS_FreeValue(ctx, converted_headers);
        JS_FreeValue(ctx, init_status_text);
        cleanup_proto();
        return JS_EXCEPTION;
    }

    JSValue out = construct_response_with_bag(ctx, st, proto, body, h_bag, has_status, status_num,
                                              init_status_text, init_ws, converted_headers);
    JS_FreeValue(ctx, converted_headers);
    JS_FreeValue(ctx, init_ws);
    JS_FreeValue(ctx, init_status_text);
    cleanup_proto();
    return out;
}

// Own-property-defining setter for Response/Request readonly-style metadata attributes
// (preserves strict-mode own shadowing on both spoofed prototypes and tamper tests
// without mutating native private slots!).
JSValue define_own_prop_setter(JSContext* ctx, JSValueConst this_val, JSValueConst val,
                               JSAtom atom) {
    if (!JS_IsObject(this_val)) {
        return JS_ThrowTypeError(ctx, "%s", kIllegalInvocationMessage);
    }
    if (JS_DefinePropertyValue(ctx, this_val, atom, JS_DupValue(ctx, val), JS_PROP_C_W_E) < 0) {
        return JS_EXCEPTION;
    }
    return JS_UNDEFINED;
}

enum ResponseAttrMagic : int {
    kResAttrType = 0,
    kResAttrStatus = 1,
    kResAttrOk = 2,
    kResAttrStatusText = 3,
    kResAttrUrl = 4,
    kResAttrRedirected = 5,
};

JSValue js_response_attr_get(JSContext* ctx, JSValueConst this_val, int, JSValueConst*, int magic) {
    ResponseData* d = get_response_data(ctx, this_val);
    if (d == nullptr) {
        return JS_UNDEFINED;
    }
    FetchContextState* st = get_fetch_state(ctx);
    switch (magic) {
    case kResAttrType:
        if (d->type_kind == 0) {
            return st ? JS_DupValue(ctx, st->str_default) : JS_NewStringLen(ctx, "default", 7);
        }
        if (d->type_kind == 1) {
            return st ? JS_DupValue(ctx, st->str_error) : JS_NewStringLen(ctx, "error", 5);
        }
        return JS_DupValue(ctx, d->type_js);
    case kResAttrStatus:
        return JS_NewFloat64(ctx, d->status);
    case kResAttrOk:
        return JS_NewBool(ctx, d->ok);
    case kResAttrStatusText:
        return JS_DupValue(ctx, d->status_text);
    case kResAttrUrl:
        return JS_DupValue(ctx, d->url);
    case kResAttrRedirected:
        return JS_NewBool(ctx, d->redirected);
    default:
        return JS_UNDEFINED;
    }
}

JSValue js_response_attr_set(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv,
                             int magic) {
    FetchContextState* st = get_fetch_state(ctx);
    if (st == nullptr) {
        return JS_ThrowInternalError(ctx, "Fetch runtime not initialized");
    }
    JSAtom atom = JS_ATOM_NULL;
    switch (magic) {
    case kResAttrType:
        atom = st->atom_type;
        break;
    case kResAttrStatus:
        atom = st->atom_status;
        break;
    case kResAttrOk:
        atom = st->atom_ok;
        break;
    case kResAttrStatusText:
        atom = st->atom_statusText;
        break;
    case kResAttrUrl:
        atom = st->atom_url;
        break;
    case kResAttrRedirected:
        atom = st->atom_redirected;
        break;
    default:
        return JS_UNDEFINED;
    }
    return define_own_prop_setter(ctx, this_val, argc >= 1 ? argv[0] : JS_UNDEFINED, atom);
}

JSValue js_response_get_headers(JSContext* ctx, JSValueConst this_val, int, JSValueConst*) {
    ResponseData* d = get_response_data(ctx, this_val);
    if (d == nullptr) {
        return JS_UNDEFINED;
    }
    if (!JS_IsNull(d->headers_obj)) {
        return JS_DupValue(ctx, d->headers_obj);
    }
    if (d->headers_bag != nullptr) {
        FetchContextState* st = get_fetch_state(ctx);
        d->headers_bag->retain();
        JSValue hdr = wrap_bag_as_headers(ctx, d->headers_bag, st->headers_proto);
        if (JS_IsException(hdr)) {
            return JS_EXCEPTION;
        }
        d->headers_obj = hdr;
        return JS_DupValue(ctx, hdr);
    }
    return JS_NULL;
}

JSValue js_response_set_headers(JSContext* ctx, JSValueConst this_val, int argc,
                                JSValueConst* argv) {
    JSValueConst val = argc >= 1 ? argv[0] : JS_UNDEFINED;
    ResponseData* d = get_response_data(ctx, this_val);
    if (d == nullptr) {
        FetchContextState* st = get_fetch_state(ctx);
        return st ? define_own_prop_setter(ctx, this_val, val, st->atom_headers) : JS_UNDEFINED;
    }
    if (d->headers_bag != nullptr) {
        d->headers_bag->release();
        d->headers_bag = nullptr;
    }
    replace_val(ctx, &d->headers_obj, val);
    return JS_UNDEFINED;
}

JSValue js_response_get_body(JSContext* ctx, JSValueConst this_val, int, JSValueConst*) {
    ResponseData* d = get_response_data(ctx, this_val);
    if (d == nullptr) {
        return JS_UNDEFINED;
    }
    FetchContextState* st = get_fetch_state(ctx);
    sync_slot_if_committed_c(ctx, st, &d->body);
    if (d->body.body_fast_kind != 0) {
        return materialize_fast_body_c(ctx, st, &d->body, true);
    }
    return JS_DupValue(ctx, d->body.body_stream);
}

JSValue js_response_set_body(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    JSValueConst val = argc >= 1 ? argv[0] : JS_UNDEFINED;
    ResponseData* d = get_response_data(ctx, this_val);
    if (d == nullptr) {
        FetchContextState* st = get_fetch_state(ctx);
        return st ? define_own_prop_setter(ctx, this_val, val, st->atom_body) : JS_UNDEFINED;
    }
    d->body.body_exposed = true;
    d->body.no_body = JS_IsNull(val) || JS_IsUndefined(val);
    d->body.body_fast_kind = 0;
    JS_FreeValue(ctx, d->body.body_fast_data);
    d->body.body_fast_data = JS_NULL;
    JS_FreeValue(ctx, d->body.pending_commit);
    d->body.pending_commit = JS_NULL;
    JS_FreeValue(ctx, d->body.pending_consumed_stream);
    d->body.pending_consumed_stream = JS_NULL;
    replace_val(ctx, &d->body.body_stream, val);
    return JS_UNDEFINED;
}

JSValue js_response_get_body_used(JSContext* ctx, JSValueConst this_val, int, JSValueConst*) {
    ResponseData* d = get_response_data(ctx, this_val);
    if (d == nullptr) {
        return JS_FALSE;
    }
    FetchContextState* st = get_fetch_state(ctx);
    sync_slot_if_committed_c(ctx, st, &d->body);
    if (d->body.body_consumed) {
        return JS_TRUE;
    }
    if (JS_IsObject(d->body.body_stream)) {
        const int r = is_own_data_bool_true(ctx, d->body.body_stream, st->atom__disturbed);
        if (r < 0) {
            return JS_EXCEPTION;
        }
        return JS_NewBool(ctx, r == 1);
    }
    return JS_FALSE;
}

JSValue js_response_set_body_used(JSContext* ctx, JSValueConst this_val, int argc,
                                  JSValueConst* argv) {
    JSValueConst val = argc >= 1 ? argv[0] : JS_UNDEFINED;
    ResponseData* d = get_response_data(ctx, this_val);
    if (d == nullptr) {
        FetchContextState* st = get_fetch_state(ctx);
        return st ? define_own_prop_setter(ctx, this_val, val, st->atom_bodyUsed) : JS_UNDEFINED;
    }
    FetchContextState* st = get_fetch_state(ctx);
    sync_slot_if_committed_c(ctx, st, &d->body);
    const bool consumed = JS_ToBool(ctx, val) > 0;
    if (!consumed) {
        JS_FreeValue(ctx, d->body.pending_commit);
        d->body.pending_commit = JS_NULL;
        JS_FreeValue(ctx, d->body.pending_consumed_stream);
        d->body.pending_consumed_stream = JS_NULL;
    }
    d->body.body_consumed = consumed;
    return JS_UNDEFINED;
}

JSValue js_response_get_web_socket(JSContext* ctx, JSValueConst this_val, int, JSValueConst*) {
    ResponseData* d = get_response_data(ctx, this_val);
    if (d == nullptr) {
        return JS_NULL;
    }
    return JS_DupValue(ctx, d->web_socket);
}

// --- Request constructor & accessors ---

JSValue create_native_request_shell(JSContext* ctx, FetchContextState* st, JSValueConst proto,
                                    RequestData** out_data) {
    const RuntimeClassIds ids = ensure_runtime_classes(ctx);
    JSValue obj = JS_NewObjectProtoClass(ctx, proto, ids.request_id);
    if (JS_IsException(obj)) {
        return JS_EXCEPTION;
    }
    RequestData* d = alloc_request_data();
    d->url = JS_DupValue(ctx, st->str_empty);
    d->method = JS_DupValue(ctx, st->str_GET);
    d->credentials = JS_DupValue(ctx, st->str_same_origin);
    d->redirect = JS_DupValue(ctx, st->str_follow);
    d->mode = JS_DupValue(ctx, st->str_cors);
    d->referrer = JS_DupValue(ctx, st->str_about_client);
    JS_SetOpaque(obj, d);
    if (st->binding_http_tracking) {
        ++st->binding_req_brands;
    }
    *out_data = d;
    return obj;
}

// Fast path for `new Request(urlStr, init)` where `init` is undefined/null or a
// plain object `{ method?, headers?, credentials?, redirect?, mode?, signal?, body? }`.
// Returns: 1 = constructed `*out_obj`, 0 = bail to JS slow path, -1 = exception.
int try_construct_request_fast(JSContext* ctx, FetchContextState* st, JSValueConst proto, int argc,
                               JSValueConst* argv, JSValue* out_obj) {
    if (argc < 1 || !JS_IsString(argv[0])) {
        return 0;
    }
    JSValueConst url = argv[0];
    if (argc < 2 || JS_IsUndefined(argv[1]) || JS_IsNull(argv[1])) {
        RequestData* d = nullptr;
        JSValue obj = create_native_request_shell(ctx, st, proto, &d);
        if (JS_IsException(obj)) {
            return -1;
        }
        replace_val(ctx, &d->url, url);
        d->headers_bag = HeaderBagData::create();
        *out_obj = obj;
        return 1;
    }

    JSValueConst init = argv[1];
    if (!JS_IsObject(init) || JS_IsProxy(init) || JS_IsArray(init)) {
        return 0;
    }
    JSValue init_proto = JS_GetPrototype(ctx, init);
    const bool plain_proto =
        JS_IsObject(init_proto) &&
        JS_VALUE_GET_PTR(init_proto) == JS_VALUE_GET_PTR(st->helper_object_proto);
    JS_FreeValue(ctx, init_proto);
    if (!plain_proto) {
        return 0;
    }

    JSPropertyEnum* props = nullptr;
    uint32_t prop_count = 0;
    // Inspect all own string-keyed properties (including non-enumerable ones)
    // so Web IDL dictionary members such as non-enumerable `referrer` or
    // accessor properties never get silently skipped by the fast path.
    if (JS_GetOwnPropertyNames(ctx, &props, &prop_count, init, JS_GPN_STRING_MASK) < 0) {
        return -1;
    }

    JSValue val_method = JS_UNDEFINED;
    JSValue val_headers = JS_UNDEFINED;
    JSValue val_credentials = JS_UNDEFINED;
    JSValue val_redirect = JS_UNDEFINED;
    JSValue val_mode = JS_UNDEFINED;
    JSValue val_signal = JS_UNDEFINED;
    JSValue val_body = JS_UNDEFINED;
    bool has_body_prop = false;
    bool bail = false;

    for (uint32_t i = 0; i < prop_count; ++i) {
        const JSAtom atom = props[i].atom;
        JSPropertyDescriptor desc;
        const int ret = JS_GetOwnProperty(ctx, &desc, init, atom);
        if (ret != 1 || (desc.flags & JS_PROP_GETSET) != 0) {
            if (ret == 1) {
                free_prop_desc(ctx, desc);
            }
            bail = true;
            break;
        }
        if (atom == st->atom_method) {
            take_val(ctx, &val_method, desc.value);
        } else if (atom == st->atom_headers) {
            take_val(ctx, &val_headers, desc.value);
        } else if (atom == st->atom_credentials) {
            take_val(ctx, &val_credentials, desc.value);
        } else if (atom == st->atom_redirect) {
            take_val(ctx, &val_redirect, desc.value);
        } else if (atom == st->atom_mode) {
            take_val(ctx, &val_mode, desc.value);
        } else if (atom == st->atom_signal) {
            take_val(ctx, &val_signal, desc.value);
        } else if (atom == st->atom_body) {
            has_body_prop = true;
            take_val(ctx, &val_body, desc.value);
        } else {
            // Unknown / cache / duplex / custom key -> bail to JS path.
            free_prop_desc(ctx, desc);
            bail = true;
            break;
        }
    }
    JS_FreePropertyEnum(ctx, props, prop_count);

    auto free_locals = [&]() {
        JS_FreeValue(ctx, val_method);
        JS_FreeValue(ctx, val_headers);
        JS_FreeValue(ctx, val_credentials);
        JS_FreeValue(ctx, val_redirect);
        JS_FreeValue(ctx, val_mode);
        JS_FreeValue(ctx, val_signal);
        JS_FreeValue(ctx, val_body);
    };

    if (bail) {
        free_locals();
        return 0;
    }

    // Only keep fast path for simple body values (null/undefined/string).
    if (has_body_prop && !JS_IsNull(val_body) && !JS_IsUndefined(val_body) &&
        !JS_IsString(val_body)) {
        free_locals();
        return 0;
    }
    // Bail to Web IDL JS dictionary conversion if credentials, mode, signal,
    // method, or redirect requires coercion, enum validation, or brand checking.
    if (!JS_IsUndefined(val_credentials)) {
        if (!JS_IsString(val_credentials)) {
            free_locals();
            return 0;
        }
        size_t clen = 0;
        const char* cptr = JS_ToCStringLen(ctx, &clen, val_credentials);
        const bool valid_cred =
            cptr != nullptr && ((clen == 4 && std::memcmp(cptr, "omit", 4) == 0) ||
                                (clen == 11 && std::memcmp(cptr, "same-origin", 11) == 0) ||
                                (clen == 7 && std::memcmp(cptr, "include", 7) == 0));
        if (cptr) {
            JS_FreeCString(ctx, cptr);
        }
        if (!valid_cred) {
            free_locals();
            return 0;
        }
    }
    if (!JS_IsUndefined(val_mode)) {
        if (!JS_IsString(val_mode)) {
            free_locals();
            return 0;
        }
        size_t mlen = 0;
        const char* mptr = JS_ToCStringLen(ctx, &mlen, val_mode);
        const bool valid_mode =
            mptr != nullptr && ((mlen == 8 && std::memcmp(mptr, "navigate", 8) == 0) ||
                                (mlen == 11 && std::memcmp(mptr, "same-origin", 11) == 0) ||
                                (mlen == 7 && std::memcmp(mptr, "no-cors", 7) == 0) ||
                                (mlen == 4 && std::memcmp(mptr, "cors", 4) == 0));
        if (mptr) {
            JS_FreeCString(ctx, mptr);
        }
        if (!valid_mode) {
            free_locals();
            return 0;
        }
    }
    if (!JS_IsUndefined(val_signal) && !JS_IsNull(val_signal)) {
        free_locals();
        return 0;
    }
    if (!JS_IsUndefined(val_method)) {
        if (!JS_IsString(val_method)) {
            free_locals();
            return 0;
        }
        size_t mlen = 0;
        const char* mptr = JS_ToCStringLen(ctx, &mlen, val_method);
        bool ascii_only = (mptr != nullptr);
        if (ascii_only) {
            for (size_t i = 0; i < mlen; ++i) {
                if (static_cast<unsigned char>(mptr[i]) >= 0x80u) {
                    ascii_only = false;
                    break;
                }
            }
        }
        if (mptr) {
            JS_FreeCString(ctx, mptr);
        }
        if (!ascii_only) {
            free_locals();
            return 0;
        }
    }
    // Only keep fast path when redirect is undefined or valid string "follow"/"manual".
    JSValue redirect_js = JS_UNDEFINED;
    if (!JS_IsUndefined(val_redirect)) {
        if (!JS_IsString(val_redirect)) {
            free_locals();
            return 0;
        }
        if (JS_IsStrictEqual(ctx, val_redirect, st->str_follow)) {
            redirect_js = JS_DupValue(ctx, st->str_follow);
        } else {
            size_t rlen = 0;
            const char* rptr = JS_ToCStringLen(ctx, &rlen, val_redirect);
            const bool is_manual =
                rptr != nullptr && rlen == 6 && std::memcmp(rptr, "manual", 6) == 0;
            if (rptr) {
                JS_FreeCString(ctx, rptr);
            }
            if (!is_manual) {
                free_locals();
                return 0; // let JS throw exact redirect error message
            }
            redirect_js = JS_DupValue(ctx, val_redirect);
        }
    } else {
        redirect_js = JS_DupValue(ctx, st->str_follow);
    }

    // Build headers bag via fast paths (Headers copy or plain ASCII record).
    HeaderBagData* h_bag = nullptr;
    if (JS_IsUndefined(val_headers)) {
        h_bag = HeaderBagData::create();
    } else if (!JS_IsObject(val_headers)) {
        JS_FreeValue(ctx, redirect_js);
        free_locals();
        return 0;
    } else {
        const HeaderBagData* src_hdr = get_headers_mutable(ctx, val_headers);
        if (src_hdr != nullptr && can_fast_copy_headers(ctx, st, val_headers)) {
            h_bag = src_hdr->clone();
        } else {
            h_bag = HeaderBagData::create();
            const int plain = try_init_from_plain_record(ctx, st, h_bag, val_headers, true);
            if (plain < 0) {
                h_bag->release();
                JS_FreeValue(ctx, redirect_js);
                free_locals();
                return -1;
            }
            if (plain == 0) {
                h_bag->release();
                JS_FreeValue(ctx, redirect_js);
                free_locals();
                return 0;
            }
        }
    }

    // Normalize method.
    JSValue method_js = JS_UNDEFINED;
    if (JS_IsUndefined(val_method) ||
        (JS_IsString(val_method) && JS_IsStrictEqual(ctx, val_method, st->str_empty))) {
        method_js = JS_DupValue(ctx, st->str_GET);
    } else if (JS_IsString(val_method)) {
        method_js = normalize_method_c(ctx, st, val_method);
        if (JS_IsException(method_js)) {
            h_bag->release();
            JS_FreeValue(ctx, redirect_js);
            free_locals();
            return -1;
        }
    } else {
        h_bag->release();
        JS_FreeValue(ctx, redirect_js);
        free_locals();
        return 0;
    }

    const bool body_truthy = has_body_prop && JS_ToBool(ctx, val_body) > 0;
    if (body_truthy && (JS_IsStrictEqual(ctx, method_js, st->str_GET) ||
                        JS_IsStrictEqual(ctx, method_js, st->str_HEAD))) {
        JS_FreeValue(ctx, method_js);
        h_bag->release();
        JS_FreeValue(ctx, redirect_js);
        free_locals();
        JS_ThrowTypeError(ctx, "Body not allowed for GET or HEAD requests");
        return -1;
    }

    RequestData* d = nullptr;
    JSValue obj = create_native_request_shell(ctx, st, proto, &d);
    if (JS_IsException(obj)) {
        JS_FreeValue(ctx, method_js);
        h_bag->release();
        JS_FreeValue(ctx, redirect_js);
        free_locals();
        return -1;
    }

    replace_val(ctx, &d->url, url);
    take_val(ctx, &d->method, method_js);
    if (JS_ToBool(ctx, val_credentials) > 0) {
        replace_val(ctx, &d->credentials, val_credentials);
    }
    take_val(ctx, &d->redirect, redirect_js);
    if (JS_ToBool(ctx, val_mode) > 0) {
        replace_val(ctx, &d->mode, val_mode);
    }
    if (JS_ToBool(ctx, val_signal) > 0) {
        replace_val(ctx, &d->signal_obj, val_signal);
    }
    d->headers_bag = h_bag;

    if (!has_body_prop || JS_IsNull(val_body) || JS_IsUndefined(val_body)) {
        d->body.no_body = true;
        d->body.body_init = JS_NULL;
        d->body.body_size = 0;
    } else if (JS_IsStrictEqual(ctx, val_body, st->str_empty)) {
        d->body.no_body = true;
        d->body.body_init = JS_DupValue(ctx, val_body);
        d->body.body_size = 0;
        if (!h_bag->has("content-type", 12)) {
            h_bag->set_normalized("content-type", "text/plain;charset=UTF-8", false);
        }
    } else {
        d->body.no_body = false;
        d->body.body_init = JS_DupValue(ctx, val_body);
        d->body.body_size = -1;
        d->body.body_fast_kind = 1;
        d->body.body_fast_data = JS_DupValue(ctx, val_body);
        if (!h_bag->has("content-type", 12)) {
            h_bag->set_normalized("content-type", "text/plain;charset=UTF-8", false);
        }
    }

    free_locals();
    *out_obj = obj;
    return 1;
}

JSValue js_request_ctor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
    FetchContextState* st = get_fetch_state(ctx);
    if (st == nullptr) {
        return JS_ThrowInternalError(ctx, "Fetch runtime not initialized");
    }
    JSValue proto = JS_UNDEFINED;
    bool free_proto = false;
    if (JS_VALUE_GET_PTR(new_target) == JS_VALUE_GET_PTR(st->request_ctor)) {
        proto = st->request_proto;
    } else {
        proto = JS_GetProperty(ctx, new_target, st->atom_prototype);
        if (JS_IsException(proto)) {
            return JS_EXCEPTION;
        }
        if (!JS_IsObject(proto)) {
            JS_FreeValue(ctx, proto);
            proto = JS_DupValue(ctx, st->request_proto);
        }
        free_proto = true;
    }
    auto cleanup_proto = [ctx, &proto, free_proto]() {
        if (free_proto) {
            JS_FreeValue(ctx, proto);
        }
    };

    JSValue fast_obj = JS_UNDEFINED;
    const int fast = try_construct_request_fast(ctx, st, proto, argc, argv, &fast_obj);
    if (fast == 1) {
        cleanup_proto();
        return fast_obj;
    }
    if (fast < 0) {
        cleanup_proto();
        return JS_EXCEPTION;
    }

    // Slow path: Request/NativeRequest clone, non-string input, complex body/init.
    RequestData* d = nullptr;
    JSValue req_obj = create_native_request_shell(ctx, st, proto, &d);
    cleanup_proto();
    if (JS_IsException(req_obj)) {
        return JS_EXCEPTION;
    }
    if (!JS_IsFunction(ctx, st->helper_request_ctor_slow)) {
        JS_FreeValue(ctx, req_obj);
        return JS_ThrowInternalError(ctx, "Request slow ctor helper missing");
    }
    JSValue args[3] = {req_obj, argc >= 1 ? argv[0] : JS_UNDEFINED,
                       argc >= 2 ? argv[1] : JS_UNDEFINED};
    JSValue r = JS_Call(ctx, st->helper_request_ctor_slow, JS_UNDEFINED, 3, args);
    if (JS_IsException(r)) {
        JS_FreeValue(ctx, req_obj);
        return JS_EXCEPTION;
    }
    JS_FreeValue(ctx, r);
    return req_obj;
}

enum RequestAttrMagic : int {
    kReqAttrUrl = 0,
    kReqAttrMethod = 1,
    kReqAttrCredentials = 2,
    kReqAttrRedirect = 3,
    kReqAttrMode = 4,
    kReqAttrReferrer = 5,
};

JSValue js_request_attr_get(JSContext* ctx, JSValueConst this_val, int, JSValueConst*, int magic) {
    RequestData* d = get_request_data(ctx, this_val);
    if (d == nullptr) {
        return JS_UNDEFINED;
    }
    switch (magic) {
    case kReqAttrUrl:
        return JS_DupValue(ctx, d->url);
    case kReqAttrMethod:
        return JS_DupValue(ctx, d->method);
    case kReqAttrCredentials:
        return JS_DupValue(ctx, d->credentials);
    case kReqAttrRedirect:
        return JS_DupValue(ctx, d->redirect);
    case kReqAttrMode:
        return JS_DupValue(ctx, d->mode);
    case kReqAttrReferrer:
        return JS_DupValue(ctx, d->referrer);
    default:
        return JS_UNDEFINED;
    }
}

JSValue js_request_attr_set(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv,
                            int magic) {
    FetchContextState* st = get_fetch_state(ctx);
    if (st == nullptr) {
        return JS_ThrowInternalError(ctx, "Fetch runtime not initialized");
    }
    JSAtom atom = JS_ATOM_NULL;
    switch (magic) {
    case kReqAttrUrl:
        atom = st->atom_url;
        break;
    case kReqAttrMethod:
        atom = st->atom_method;
        break;
    case kReqAttrCredentials:
        atom = st->atom_credentials;
        break;
    case kReqAttrRedirect:
        atom = st->atom_redirect;
        break;
    case kReqAttrMode:
        atom = st->atom_mode;
        break;
    case kReqAttrReferrer:
        atom = st->atom_referrer;
        break;
    default:
        return JS_UNDEFINED;
    }
    return define_own_prop_setter(ctx, this_val, argc >= 1 ? argv[0] : JS_UNDEFINED, atom);
}

JSValue materialize_request_headers_c(JSContext* ctx, FetchContextState* st, RequestData* d) {
    if (!JS_IsNull(d->headers_obj)) {
        return JS_DupValue(ctx, d->headers_obj);
    }
    if (d->headers_bag != nullptr) {
        d->headers_bag->retain();
        JSValue hdr = wrap_bag_as_headers(ctx, d->headers_bag, st->headers_proto);
        if (JS_IsException(hdr)) {
            return JS_EXCEPTION;
        }
        d->headers_obj = hdr;
        return JS_DupValue(ctx, hdr);
    }
    if (!JS_IsNull(d->raw_headers)) {
        JSValue hdr = headers_from_pairs_impl(ctx, d->raw_headers, d->raw_headers_canonical);
        if (JS_IsException(hdr)) {
            return JS_EXCEPTION;
        }
        JS_FreeValue(ctx, d->raw_headers);
        d->raw_headers = JS_NULL;
        d->raw_headers_canonical = false;
        d->headers_obj = hdr;
        if (HeaderBagData* bag = get_headers_mutable(ctx, hdr)) {
            bag->retain();
            d->headers_bag = bag;
        }
        return JS_DupValue(ctx, hdr);
    }
    return JS_NULL;
}

JSValue js_request_get_headers(JSContext* ctx, JSValueConst this_val, int, JSValueConst*) {
    RequestData* d = get_request_data(ctx, this_val);
    if (d == nullptr) {
        return JS_UNDEFINED;
    }
    FetchContextState* st = get_fetch_state(ctx);
    return materialize_request_headers_c(ctx, st, d);
}

JSValue js_request_set_headers(JSContext* ctx, JSValueConst this_val, int argc,
                               JSValueConst* argv) {
    JSValueConst val = argc >= 1 ? argv[0] : JS_UNDEFINED;
    RequestData* d = get_request_data(ctx, this_val);
    if (d == nullptr) {
        FetchContextState* st = get_fetch_state(ctx);
        return st ? define_own_prop_setter(ctx, this_val, val, st->atom_headers) : JS_UNDEFINED;
    }
    if (d->headers_bag != nullptr) {
        d->headers_bag->release();
        d->headers_bag = nullptr;
    }
    JS_FreeValue(ctx, d->raw_headers);
    d->raw_headers = JS_NULL;
    d->raw_headers_canonical = false;
    replace_val(ctx, &d->headers_obj, val);
    return JS_UNDEFINED;
}

JSValue materialize_request_signal_c(JSContext* ctx, FetchContextState* st, RequestData* d) {
    if (!JS_IsNull(d->signal_obj)) {
        return JS_DupValue(ctx, d->signal_obj);
    }
    if (d->incoming_signal.status == IncomingSignalStatus::kSettled ||
        d->incoming_signal.status == IncomingSignalStatus::kCancelled) {
        if (!JS_IsFunction(ctx, st->helper_create_signal_from_state)) {
            return JS_ThrowInternalError(ctx, "signal materializer helper missing");
        }
        JSValue arg =
            d->incoming_signal.status == IncomingSignalStatus::kCancelled ? JS_TRUE : JS_FALSE;
        JSValue sig = JS_Call(ctx, st->helper_create_signal_from_state, JS_UNDEFINED, 1, &arg);
        if (JS_IsException(sig)) {
            return JS_EXCEPTION;
        }
        d->incoming_signal.clear();
        JS_FreeValue(ctx, d->signal_state);
        d->signal_state = JS_NULL;
        d->signal_obj = sig;
        return JS_DupValue(ctx, sig);
    }
    if (!JS_IsNull(d->signal_state)) {
        if (!JS_IsFunction(ctx, st->helper_create_signal_from_state)) {
            return JS_ThrowInternalError(ctx, "signal materializer helper missing");
        }
        JSValue arg = d->signal_state;
        JSValue sig = JS_Call(ctx, st->helper_create_signal_from_state, JS_UNDEFINED, 1, &arg);
        if (JS_IsException(sig)) {
            return JS_EXCEPTION;
        }
        d->incoming_signal.detach_from_owner();
        JS_FreeValue(ctx, d->signal_state);
        d->signal_state = JS_NULL;
        d->signal_obj = sig;
        return JS_DupValue(ctx, sig);
    }
    return JS_NULL;
}

JSValue js_request_get_signal(JSContext* ctx, JSValueConst this_val, int, JSValueConst*) {
    RequestData* d = get_request_data(ctx, this_val);
    if (d == nullptr) {
        return JS_UNDEFINED;
    }
    FetchContextState* st = get_fetch_state(ctx);
    return materialize_request_signal_c(ctx, st, d);
}

JSValue js_request_set_signal(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    JSValueConst val = argc >= 1 ? argv[0] : JS_UNDEFINED;
    RequestData* d = get_request_data(ctx, this_val);
    if (d == nullptr) {
        FetchContextState* st = get_fetch_state(ctx);
        return st ? define_own_prop_setter(ctx, this_val, val, st->atom_signal) : JS_UNDEFINED;
    }
    d->incoming_signal.detach_from_owner();
    JS_FreeValue(ctx, d->signal_state);
    d->signal_state = JS_NULL;
    replace_val(ctx, &d->signal_obj, val);
    return JS_UNDEFINED;
}

JSValue js_request_get_body(JSContext* ctx, JSValueConst this_val, int, JSValueConst*) {
    RequestData* d = get_request_data(ctx, this_val);
    if (d == nullptr) {
        return JS_UNDEFINED;
    }
    FetchContextState* st = get_fetch_state(ctx);
    sync_slot_if_committed_c(ctx, st, &d->body);
    if (d->body.body_fast_kind != 0) {
        return materialize_fast_body_c(ctx, st, &d->body, true);
    }
    return JS_DupValue(ctx, d->body.body_stream);
}

JSValue js_request_set_body(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    JSValueConst val = argc >= 1 ? argv[0] : JS_UNDEFINED;
    RequestData* d = get_request_data(ctx, this_val);
    if (d == nullptr) {
        FetchContextState* st = get_fetch_state(ctx);
        return st ? define_own_prop_setter(ctx, this_val, val, st->atom_body) : JS_UNDEFINED;
    }
    d->body.body_exposed = true;
    d->body.no_body = JS_IsNull(val) || JS_IsUndefined(val);
    d->body.body_fast_kind = 0;
    JS_FreeValue(ctx, d->body.body_fast_data);
    d->body.body_fast_data = JS_NULL;
    JS_FreeValue(ctx, d->body.pending_commit);
    d->body.pending_commit = JS_NULL;
    JS_FreeValue(ctx, d->body.pending_consumed_stream);
    d->body.pending_consumed_stream = JS_NULL;
    replace_val(ctx, &d->body.body_stream, val);
    return JS_UNDEFINED;
}

JSValue js_request_get_body_used(JSContext* ctx, JSValueConst this_val, int, JSValueConst*) {
    RequestData* d = get_request_data(ctx, this_val);
    if (d == nullptr) {
        return JS_FALSE;
    }
    FetchContextState* st = get_fetch_state(ctx);
    sync_slot_if_committed_c(ctx, st, &d->body);
    if (d->body.body_consumed) {
        return JS_TRUE;
    }
    if (JS_IsObject(d->body.body_stream)) {
        const int r = is_own_data_bool_true(ctx, d->body.body_stream, st->atom__disturbed);
        if (r < 0) {
            return JS_EXCEPTION;
        }
        return JS_NewBool(ctx, r == 1);
    }
    return JS_FALSE;
}

JSValue js_request_set_body_used(JSContext* ctx, JSValueConst this_val, int argc,
                                 JSValueConst* argv) {
    JSValueConst val = argc >= 1 ? argv[0] : JS_UNDEFINED;
    RequestData* d = get_request_data(ctx, this_val);
    if (d == nullptr) {
        FetchContextState* st = get_fetch_state(ctx);
        return st ? define_own_prop_setter(ctx, this_val, val, st->atom_bodyUsed) : JS_UNDEFINED;
    }
    FetchContextState* st = get_fetch_state(ctx);
    sync_slot_if_committed_c(ctx, st, &d->body);
    const bool consumed = JS_ToBool(ctx, val) > 0;
    if (!consumed) {
        JS_FreeValue(ctx, d->body.pending_commit);
        d->body.pending_commit = JS_NULL;
        JS_FreeValue(ctx, d->body.pending_consumed_stream);
        d->body.pending_consumed_stream = JS_NULL;
    }
    d->body.body_consumed = consumed;
    return JS_UNDEFINED;
}

// --- Core native Fetch helpers ---

JSValue js_capsid_install_fetch_runtime(JSContext* ctx, JSValueConst, int argc,
                                        JSValueConst* argv) {
    if (argc < 3 || !JS_IsObject(argv[0]) || !JS_IsObject(argv[1]) || !JS_IsArray(argv[2])) {
        return JS_ThrowTypeError(ctx, "invalid Fetch runtime setup arguments");
    }
    const RuntimeClassIds ids = ensure_runtime_classes(ctx);
    FetchContextState* st = ensure_fetch_state(ctx);
    if (st == nullptr) {
        return JS_ThrowInternalError(ctx, "failed to initialize fetch state");
    }

    JSValueConst req_proto = argv[0];
    JSValueConst res_proto = argv[1];
    JS_SetClassProto(ctx, ids.request_id, JS_DupValue(ctx, req_proto));
    JS_SetClassProto(ctx, ids.response_id, JS_DupValue(ctx, res_proto));

    auto load_fn = [ctx, argv](uint32_t idx, JSValue* dst) -> bool {
        JSValue v = JS_GetPropertyUint32(ctx, argv[2], idx);
        if (JS_IsException(v)) {
            return false;
        }
        JS_FreeValue(ctx, *dst);
        *dst = v;
        return true;
    };
    if (!load_fn(0, &st->helper_request_ctor_slow) || !load_fn(1, &st->helper_init_complex_body) ||
        !load_fn(2, &st->helper_is_ws_endpoint) || !load_fn(3, &st->helper_set_response_ws) ||
        !load_fn(4, &st->helper_is_empty_fixed_body) ||
        !load_fn(5, &st->helper_create_signal_from_state) ||
        !load_fn(6, &st->helper_create_fallback_fast_stream) ||
        !load_fn(7, &st->helper_create_fallback_consumed_stream) ||
        !load_fn(8, &st->helper_convert_headers_init) ||
        !load_fn(9, &st->helper_fill_headers_converted)) {
        return JS_EXCEPTION;
    }

    JSValue req_ctor =
        JS_NewCFunction2(ctx, js_request_ctor, "Request", 1, JS_CFUNC_constructor, 0);
    JSValue res_ctor =
        JS_NewCFunction2(ctx, js_response_ctor, "Response", 0, JS_CFUNC_constructor, 0);
    if (JS_IsException(req_ctor) || JS_IsException(res_ctor)) {
        JS_FreeValue(ctx, req_ctor);
        JS_FreeValue(ctx, res_ctor);
        return JS_EXCEPTION;
    }
    JS_SetConstructor(ctx, req_ctor, req_proto);
    JS_SetConstructor(ctx, res_ctor, res_proto);
    replace_val(ctx, &st->request_ctor, req_ctor);
    replace_val(ctx, &st->request_proto, req_proto);
    replace_val(ctx, &st->response_ctor, res_ctor);
    replace_val(ctx, &st->response_proto, res_proto);

    auto define_getset = [ctx](JSValueConst proto, JSAtom atom, JSValue getter, JSValue setter) {
        return JS_DefinePropertyGetSet(ctx, proto, atom, getter, setter,
                                       JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE) >= 0;
    };

    // Request.prototype accessors.
    struct MagicAttr {
        JSAtom atom;
        const char* name;
        int magic;
    };
    const MagicAttr req_attrs[] = {
        {st->atom_url, "url", kReqAttrUrl},
        {st->atom_method, "method", kReqAttrMethod},
        {st->atom_credentials, "credentials", kReqAttrCredentials},
        {st->atom_redirect, "redirect", kReqAttrRedirect},
        {st->atom_mode, "mode", kReqAttrMode},
        {st->atom_referrer, "referrer", kReqAttrReferrer},
    };
    for (size_t i = 0; i < sizeof(req_attrs) / sizeof(req_attrs[0]); ++i) {
        JSValue g = JS_NewCFunctionMagic(ctx, js_request_attr_get, req_attrs[i].name, 0,
                                         JS_CFUNC_generic_magic, req_attrs[i].magic);
        JSValue s = JS_NewCFunctionMagic(ctx, js_request_attr_set, req_attrs[i].name, 1,
                                         JS_CFUNC_generic_magic, req_attrs[i].magic);
        if (!define_getset(req_proto, req_attrs[i].atom, g, s)) {
            JS_FreeValue(ctx, req_ctor);
            JS_FreeValue(ctx, res_ctor);
            return JS_EXCEPTION;
        }
    }
    if (!define_getset(req_proto, st->atom_headers,
                       JS_NewCFunction(ctx, js_request_get_headers, "headers", 0),
                       JS_NewCFunction(ctx, js_request_set_headers, "headers", 1)) ||
        !define_getset(req_proto, st->atom_signal,
                       JS_NewCFunction(ctx, js_request_get_signal, "signal", 0),
                       JS_NewCFunction(ctx, js_request_set_signal, "signal", 1)) ||
        !define_getset(req_proto, st->atom_body,
                       JS_NewCFunction(ctx, js_request_get_body, "body", 0),
                       JS_NewCFunction(ctx, js_request_set_body, "body", 1)) ||
        !define_getset(req_proto, st->atom_bodyUsed,
                       JS_NewCFunction(ctx, js_request_get_body_used, "bodyUsed", 0),
                       JS_NewCFunction(ctx, js_request_set_body_used, "bodyUsed", 1))) {
        JS_FreeValue(ctx, req_ctor);
        JS_FreeValue(ctx, res_ctor);
        return JS_EXCEPTION;
    }

    // Response.prototype accessors.
    const MagicAttr res_attrs[] = {
        {st->atom_type, "type", kResAttrType},
        {st->atom_status, "status", kResAttrStatus},
        {st->atom_ok, "ok", kResAttrOk},
        {st->atom_statusText, "statusText", kResAttrStatusText},
        {st->atom_url, "url", kResAttrUrl},
        {st->atom_redirected, "redirected", kResAttrRedirected},
    };
    for (size_t i = 0; i < sizeof(res_attrs) / sizeof(res_attrs[0]); ++i) {
        JSValue g = JS_NewCFunctionMagic(ctx, js_response_attr_get, res_attrs[i].name, 0,
                                         JS_CFUNC_generic_magic, res_attrs[i].magic);
        JSValue s = JS_NewCFunctionMagic(ctx, js_response_attr_set, res_attrs[i].name, 1,
                                         JS_CFUNC_generic_magic, res_attrs[i].magic);
        if (res_attrs[i].magic == kResAttrStatus) {
            replace_val(ctx, &st->response_status_getter, g);
        } else if (res_attrs[i].magic == kResAttrStatusText) {
            replace_val(ctx, &st->response_status_text_getter, g);
        }
        if (!define_getset(res_proto, res_attrs[i].atom, g, s)) {
            JS_FreeValue(ctx, req_ctor);
            JS_FreeValue(ctx, res_ctor);
            return JS_EXCEPTION;
        }
    }

    JSValue res_hdr_g = JS_NewCFunction(ctx, js_response_get_headers, "headers", 0);
    JSValue res_hdr_s = JS_NewCFunction(ctx, js_response_set_headers, "headers", 1);
    replace_val(ctx, &st->response_headers_getter, res_hdr_g);

    JSValue res_body_g = JS_NewCFunction(ctx, js_response_get_body, "body", 0);
    JSValue res_body_s = JS_NewCFunction(ctx, js_response_set_body, "body", 1);
    replace_val(ctx, &st->response_body_getter, res_body_g);

    JSValue res_ws_g = JS_NewCFunction(ctx, js_response_get_web_socket, "webSocket", 0);
    replace_val(ctx, &st->response_ws_getter, res_ws_g);

    if (!define_getset(res_proto, st->atom_headers, res_hdr_g, res_hdr_s) ||
        !define_getset(res_proto, st->atom_body, res_body_g, res_body_s) ||
        !define_getset(res_proto, st->atom_bodyUsed,
                       JS_NewCFunction(ctx, js_response_get_body_used, "bodyUsed", 0),
                       JS_NewCFunction(ctx, js_response_set_body_used, "bodyUsed", 1)) ||
        !define_getset(res_proto, st->atom_webSocket, res_ws_g, JS_UNDEFINED)) {
        JS_FreeValue(ctx, req_ctor);
        JS_FreeValue(ctx, res_ctor);
        return JS_EXCEPTION;
    }

    JSValue pair[2] = {req_ctor, res_ctor};
    return JS_NewArrayFrom(ctx, 2, pair);
}

JSValue js_capsid_configure_fast_streams(JSContext* ctx, JSValueConst, int argc,
                                         JSValueConst* argv) {
    if (argc < 16) {
        return JS_ThrowTypeError(ctx, "invalid fast stream config");
    }
    FetchContextState* st = get_fetch_state(ctx);
    if (st == nullptr) {
        return JS_UNDEFINED;
    }
    if (JS_IsFunction(ctx, st->rs_orig_ctor) && JS_IsFunction(ctx, st->rs_ctor)) {
        return JS_DupValue(ctx, st->rs_ctor);
    }

    replace_val(ctx, &st->rs_orig_ctor, argv[0]);
    replace_val(ctx, &st->rs_proto, argv[1]);
    replace_val(ctx, &st->rs_get_reader, argv[2]);
    replace_val(ctx, &st->rs_default_reader_proto, argv[3]);
    replace_val(ctx, &st->rs_default_reader_read, argv[4]);
    replace_val(ctx, &st->rs_default_ctrl_proto, argv[5]);
    replace_val(ctx, &st->rs_orig_ctrl_close, argv[6]);
    replace_val(ctx, &st->rs_size_algo, argv[7]);
    replace_val(ctx, &st->rs_fast_pull, argv[8]);
    replace_val(ctx, &st->rs_fast_cancel, argv[9]);
    replace_val(ctx, &st->rs_empty_queue, argv[10]);
    replace_val(ctx, &st->rs_consumed_reader, argv[11]);
    replace_val(ctx, &st->rs_simple_queue_ctor, argv[12]);
    replace_val(ctx, &st->rs_noop_pull, argv[13]);
    replace_val(ctx, &st->rs_noop_cancel, argv[13]);
    replace_val(ctx, &st->rs_finish_start_promise, argv[14]);
    replace_val(ctx, &st->helper_reflect_construct, argv[15]);

    JSValue sq_proto = JS_GetProperty(ctx, st->rs_simple_queue_ctor, st->atom_prototype);
    if (JS_IsException(sq_proto)) {
        return JS_EXCEPTION;
    }
    JSValue sq_push = JS_GetPropertyStr(ctx, sq_proto, "push");
    JS_FreeValue(ctx, sq_proto);
    if (JS_IsException(sq_push)) {
        return JS_EXCEPTION;
    }
    take_val(ctx, &st->rs_simple_queue_push, sq_push);

    // Capture original ReadableStreamDefaultController.prototype operations.
    JSValue orig_enqueue = JS_GetProperty(ctx, st->rs_default_ctrl_proto, st->atom_enqueue);
    JSValue orig_error = JS_GetProperty(ctx, st->rs_default_ctrl_proto, st->atom_error);
    if (JS_IsException(orig_enqueue) || JS_IsException(orig_error)) {
        JS_FreeValue(ctx, orig_enqueue);
        JS_FreeValue(ctx, orig_error);
        return JS_EXCEPTION;
    }
    take_val(ctx, &st->rs_orig_ctrl_enqueue, orig_enqueue);
    take_val(ctx, &st->rs_orig_ctrl_error, orig_error);

    JSPropertyDescriptor ds_desc;
    const int has_ds =
        JS_GetOwnProperty(ctx, &ds_desc, st->rs_default_ctrl_proto, st->atom_desiredSize);
    if (has_ds < 0) {
        return JS_EXCEPTION;
    }
    if (has_ds == 1) {
        if ((ds_desc.flags & JS_PROP_GETSET) != 0 && JS_IsFunction(ctx, ds_desc.getter)) {
            replace_val(ctx, &st->rs_orig_ctrl_desired_size_get, ds_desc.getter);
        }
        free_prop_desc(ctx, ds_desc);
    }

    // Wrap controller methods in-place, preserving enumerable/configurable/writable/name/length.
    JSValue wrapped_enqueue = JS_NewCFunction(ctx, js_fast_ctrl_enqueue, "enqueue", 0);
    JSValue wrapped_close = JS_NewCFunction(ctx, js_fast_ctrl_close, "close", 0);
    JSValue wrapped_error = JS_NewCFunction(ctx, js_fast_ctrl_error, "error", 0);
    JSValue wrapped_ds_get =
        JS_NewCFunction(ctx, js_fast_ctrl_desired_size_get, "get desiredSize", 0);
    JSValue ctrl_getter =
        JS_NewCFunction(ctx, js_fast_stream_ctrl_get, "get _readableStreamController", 0);
    JSValue ctrl_setter =
        JS_NewCFunction(ctx, js_fast_stream_ctrl_set, "set _readableStreamController", 1);
    if (JS_IsException(wrapped_enqueue) || JS_IsException(wrapped_close) ||
        JS_IsException(wrapped_error) || JS_IsException(wrapped_ds_get) ||
        JS_IsException(ctrl_getter) || JS_IsException(ctrl_setter)) {
        JS_FreeValue(ctx, wrapped_enqueue);
        JS_FreeValue(ctx, wrapped_close);
        JS_FreeValue(ctx, wrapped_error);
        JS_FreeValue(ctx, wrapped_ds_get);
        JS_FreeValue(ctx, ctrl_getter);
        JS_FreeValue(ctx, ctrl_setter);
        return JS_EXCEPTION;
    }

    replace_val(ctx, &st->rs_default_ctrl_close, wrapped_close);
    take_val(ctx, &st->rs_fast_ctrl_getter, ctrl_getter);
    take_val(ctx, &st->rs_fast_ctrl_setter, ctrl_setter);

    if (JS_DefinePropertyValue(ctx, st->rs_default_ctrl_proto, st->atom_enqueue, wrapped_enqueue,
                               JS_PROP_C_W_E) < 0 ||
        JS_DefinePropertyValue(ctx, st->rs_default_ctrl_proto, st->atom_close, wrapped_close,
                               JS_PROP_C_W_E) < 0 ||
        JS_DefinePropertyValue(ctx, st->rs_default_ctrl_proto, st->atom_error, wrapped_error,
                               JS_PROP_C_W_E) < 0 ||
        JS_DefineProperty(ctx, st->rs_default_ctrl_proto, st->atom_desiredSize, JS_UNDEFINED,
                          wrapped_ds_get, JS_UNDEFINED,
                          JS_PROP_HAS_GET | JS_PROP_HAS_CONFIGURABLE | JS_PROP_HAS_ENUMERABLE |
                              JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE) < 0) {
        JS_FreeValue(ctx, wrapped_ds_get);
        return JS_EXCEPTION;
    }
    JS_FreeValue(ctx, wrapped_ds_get);

    // Install C++ ReadableStream constructor sharing the exact intrinsic prototype.
    JSValue fast_ctor = JS_NewCFunction2(ctx, js_capsid_readable_stream_ctor, "ReadableStream", 0,
                                         JS_CFUNC_constructor, 0);
    if (JS_IsException(fast_ctor)) {
        return JS_EXCEPTION;
    }
    JS_SetConstructor(ctx, fast_ctor, st->rs_proto);
    JSValue orig_from = JS_GetProperty(ctx, st->rs_orig_ctor, st->atom_from);
    if (JS_IsException(orig_from)) {
        JS_FreeValue(ctx, fast_ctor);
        return JS_EXCEPTION;
    }
    if (JS_IsFunction(ctx, orig_from)) {
        if (JS_DefinePropertyValue(ctx, fast_ctor, st->atom_from, orig_from, JS_PROP_C_W_E) < 0) {
            JS_FreeValue(ctx, fast_ctor);
            return JS_EXCEPTION;
        }
    } else {
        JS_FreeValue(ctx, orig_from);
    }

    replace_val(ctx, &st->rs_ctor, fast_ctor);
    st->has_fast_stream_intrinsics =
        JS_IsObject(st->rs_proto) && JS_IsObject(st->rs_default_ctrl_proto);
    return fast_ctor;
}

// capsidCreateIncomingRequest(url, method, headerEntries, body, hasBody, abortState, canonical)
JSValue js_capsid_create_incoming_request(JSContext* ctx, JSValueConst, int argc,
                                          JSValueConst* argv) {
    if (argc < 7) {
        return JS_ThrowTypeError(ctx, "invalid incoming request args");
    }
    FetchContextState* st = get_fetch_state(ctx);
    if (st == nullptr) {
        return JS_ThrowInternalError(ctx, "Fetch runtime not initialized");
    }
    JSValue method = normalize_method_c(ctx, st, argv[1]);
    if (JS_IsException(method)) {
        return JS_EXCEPTION;
    }
    RequestData* d = nullptr;
    JSValue req = create_native_request_shell(ctx, st, st->request_proto, &d);
    if (JS_IsException(req)) {
        JS_FreeValue(ctx, method);
        return JS_EXCEPTION;
    }
    replace_val(ctx, &d->url, argv[0]);
    take_val(ctx, &d->method, method);

    const bool has_body = JS_ToBool(ctx, argv[4]) > 0;
    const bool canonical = JS_ToBool(ctx, argv[6]) > 0;
    if (HeaderBagData* bag = get_any_bag_mutable(ctx, argv[2])) {
        bag->retain();
        d->headers_bag = bag;
    } else {
        replace_val(ctx, &d->raw_headers, argv[2]);
        d->raw_headers_canonical = canonical;
    }
    replace_val(ctx, &d->signal_state, argv[5]);
    d->body.no_body = !has_body;
    d->body.body_size = has_body ? -1 : 0;
    if (has_body) {
        replace_val(ctx, &d->body.body_init, argv[3]);
        replace_val(ctx, &d->body.body_stream, argv[3]);
    }
    return req;
}

// capsidRequestPopulate(req, url, method, credentials, redirect, mode, headers)
JSValue js_capsid_request_populate(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 8) {
        return JS_UNDEFINED;
    }
    RequestData* d = get_request_data(ctx, argv[0]);
    if (d == nullptr) {
        return JS_ThrowTypeError(ctx, "%s", kIllegalInvocationMessage);
    }
    replace_val(ctx, &d->url, argv[1]);
    replace_val(ctx, &d->method, argv[2]);
    replace_val(ctx, &d->credentials, argv[3]);
    replace_val(ctx, &d->redirect, argv[4]);
    replace_val(ctx, &d->mode, argv[5]);
    if (d->headers_bag != nullptr) {
        d->headers_bag->release();
        d->headers_bag = nullptr;
    }
    replace_val(ctx, &d->headers_obj, argv[6]);
    if (HeaderBagData* bag = get_headers_mutable(ctx, argv[6])) {
        bag->retain();
        d->headers_bag = bag;
    }
    replace_val(ctx, &d->signal_obj, argv[7]);
    if (argc >= 9 && JS_IsString(argv[8])) {
        replace_val(ctx, &d->referrer, argv[8]);
    }
    return JS_UNDEFINED;
}

// capsidResponseCreate(typeKind, status, ok, statusText, hBag, url, redirected,
//                      noBody, bodyInit, bodySize, bodyStream, bodyFastKind, bodyFastData)
JSValue js_capsid_response_create(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 13) {
        return JS_ThrowTypeError(ctx, "invalid capsidResponseCreate args");
    }
    FetchContextState* st = get_fetch_state(ctx);
    const RuntimeClassIds ids = ensure_runtime_classes(ctx);
    JSValue res = JS_NewObjectProtoClass(ctx, st->response_proto, ids.response_id);
    if (JS_IsException(res)) {
        return JS_EXCEPTION;
    }
    int32_t type_kind = 0;
    double status = 200.0;
    int64_t body_size = 0;
    int32_t fast_kind = 0;
    JS_ToInt32(ctx, &type_kind, argv[0]);
    JS_ToFloat64(ctx, &status, argv[1]);
    JS_ToInt64(ctx, &body_size, argv[9]);
    JS_ToInt32(ctx, &fast_kind, argv[11]);

    ResponseData* d = alloc_response_data();
    d->type_kind = static_cast<uint8_t>(type_kind);
    d->status = status;
    d->ok = JS_ToBool(ctx, argv[2]) > 0;
    d->status_text = JS_DupValue(ctx, argv[3]);
    if (HeaderBagData* bag = get_any_bag_mutable(ctx, argv[4])) {
        bag->retain();
        d->headers_bag = bag;
    } else {
        d->headers_bag = HeaderBagData::create();
    }
    d->url = JS_DupValue(ctx, argv[5]);
    d->redirected = JS_ToBool(ctx, argv[6]) > 0;
    d->body.no_body = JS_ToBool(ctx, argv[7]) > 0;
    d->body.body_init = JS_DupValue(ctx, argv[8]);
    d->body.body_size = body_size;
    d->body.body_stream = JS_DupValue(ctx, argv[10]);
    d->body.body_fast_kind = static_cast<uint8_t>(fast_kind);
    d->body.body_fast_data = JS_DupValue(ctx, argv[12]);

    JS_SetOpaque(res, d);
    if (st->binding_http_tracking) {
        ++st->binding_res_brands;
    }
    return res;
}

// capsidResponseCreateWithHeaders(body, hBag, initStatus, initStatusText, initWebSocket,
//                                 convertedHeaders?, isJson?)
JSValue js_capsid_response_create_with_headers(JSContext* ctx, JSValueConst, int argc,
                                               JSValueConst* argv) {
    if (argc < 5) {
        return JS_ThrowTypeError(ctx, "invalid capsidResponseCreateWithHeaders args");
    }
    FetchContextState* st = get_fetch_state(ctx);
    HeaderBagData* h_bag = get_any_bag_mutable(ctx, argv[1]);
    if (h_bag != nullptr) {
        h_bag->retain();
    } else {
        h_bag = HeaderBagData::create();
    }
    bool has_status = false;
    double status_num = 200.0;
    if (!JS_IsUndefined(argv[2])) {
        has_status = true;
        uint32_t raw_u32 = 0;
        if (JS_ToUint32(ctx, &raw_u32, argv[2]) < 0) {
            h_bag->release();
            return JS_EXCEPTION;
        }
        status_num = static_cast<double>(raw_u32 & 0xFFFFu);
    }
    JSValueConst converted_headers = argc >= 6 ? argv[5] : JS_UNDEFINED;
    const bool is_json = argc >= 7 && JS_ToBool(ctx, argv[6]) > 0;
    return construct_response_with_bag(ctx, st, st->response_proto, argv[0], h_bag, has_status,
                                       status_num, argv[3], argv[4], converted_headers,
                                       is_json ? "application/json" : nullptr);
}

// capsidResponseSetMeta(res, url, redirected, type, ok)
JSValue js_capsid_response_set_meta(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 3) {
        return JS_UNDEFINED;
    }
    ResponseData* d = get_response_data(ctx, argv[0]);
    if (d == nullptr) {
        return JS_UNDEFINED;
    }
    FetchContextState* st = get_fetch_state(ctx);
    if (!JS_IsUndefined(argv[1])) {
        replace_val(ctx, &d->url, argv[1]);
    }
    if (!JS_IsUndefined(argv[2])) {
        d->redirected = JS_ToBool(ctx, argv[2]) > 0;
    }
    if (argc >= 4 && !JS_IsUndefined(argv[3])) {
        if (JS_IsStrictEqual(ctx, argv[3], st->str_default)) {
            d->type_kind = 0;
            JS_FreeValue(ctx, d->type_js);
            d->type_js = JS_UNDEFINED;
        } else if (JS_IsStrictEqual(ctx, argv[3], st->str_error)) {
            d->type_kind = 1;
            JS_FreeValue(ctx, d->type_js);
            d->type_js = JS_UNDEFINED;
        } else {
            d->type_kind = 2;
            replace_val(ctx, &d->type_js, argv[3]);
        }
    }
    if (argc >= 5 && !JS_IsUndefined(argv[4])) {
        d->ok = JS_ToBool(ctx, argv[4]) > 0;
    }
    return JS_UNDEFINED;
}

JSValue js_capsid_response_mark_headers_immutable(JSContext* ctx, JSValueConst, int argc,
                                                  JSValueConst* argv) {
    if (argc < 1) {
        return JS_UNDEFINED;
    }
    ResponseData* d = get_response_data(ctx, argv[0]);
    if (d == nullptr) {
        return JS_UNDEFINED;
    }
    if (d->headers_bag != nullptr) {
        d->headers_bag->immutable = true;
    } else if (!JS_IsNull(d->headers_obj)) {
        if (HeaderBagData* bag = get_any_bag_mutable(ctx, d->headers_obj)) {
            bag->immutable = true;
        }
    }
    return JS_UNDEFINED;
}

JSValue js_capsid_response_get_headers_bag(JSContext* ctx, JSValueConst, int argc,
                                           JSValueConst* argv) {
    if (argc < 1) {
        return JS_NULL;
    }
    ResponseData* d = get_response_data(ctx, argv[0]);
    if (d == nullptr) {
        return JS_NULL;
    }
    if (d->headers_bag != nullptr) {
        d->headers_bag->retain();
        return wrap_bag_as_object(ctx, d->headers_bag);
    }
    if (!JS_IsNull(d->headers_obj)) {
        if (HeaderBagData* bag = get_any_bag_mutable(ctx, d->headers_obj)) {
            bag->retain();
            return wrap_bag_as_object(ctx, bag);
        }
    }
    return JS_NULL;
}

// capsidHttpSetBodyFields(target, bodyInit, noBody, bodySize, bodyStream, bodyFastKind, bodyFastData)
JSValue js_capsid_http_set_body_fields(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 7) {
        return JS_UNDEFINED;
    }
    HttpBodySlots* b = get_body_slots(ctx, argv[0]);
    if (b == nullptr) {
        return JS_UNDEFINED;
    }
    int64_t size = 0;
    int32_t kind = 0;
    JS_ToInt64(ctx, &size, argv[3]);
    JS_ToInt32(ctx, &kind, argv[5]);
    JS_FreeValue(ctx, b->pending_commit);
    b->pending_commit = JS_NULL;
    JS_FreeValue(ctx, b->pending_consumed_stream);
    b->pending_consumed_stream = JS_NULL;
    replace_val(ctx, &b->body_init, argv[1]);
    b->no_body = JS_ToBool(ctx, argv[2]) > 0;
    b->body_size = size;
    replace_val(ctx, &b->body_stream, argv[4]);
    b->body_fast_kind = static_cast<uint8_t>(kind);
    replace_val(ctx, &b->body_fast_data, argv[6]);
    return JS_UNDEFINED;
}

// capsidHttpMaterializeBody(target, exposed) -> ReadableStream | null
JSValue js_capsid_http_materialize_body(JSContext* ctx, JSValueConst, int argc,
                                        JSValueConst* argv) {
    if (argc < 2) {
        return JS_NULL;
    }
    HttpBodySlots* b = get_body_slots(ctx, argv[0]);
    if (b == nullptr) {
        return JS_NULL;
    }
    FetchContextState* st = get_fetch_state(ctx);
    return materialize_fast_body_c(ctx, st, b, JS_ToBool(ctx, argv[1]) > 0);
}

// capsidHttpConsumeGuard(target) -> 0 = ok, 1 = already read (reject), 2 = no body
JSValue js_capsid_http_consume_guard(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1) {
        return JS_NewInt32(ctx, 2);
    }
    HttpBodySlots* b = get_body_slots(ctx, argv[0]);
    if (b == nullptr) {
        return JS_NewInt32(ctx, 2);
    }
    FetchContextState* st = get_fetch_state(ctx);
    sync_slot_if_committed_c(ctx, st, b);
    if (b->no_body) {
        return JS_NewInt32(ctx, 2);
    }
    if (b->body_consumed) {
        return JS_NewInt32(ctx, 1);
    }
    if (JS_IsObject(b->body_stream)) {
        const int r = is_own_data_bool_true(ctx, b->body_stream, st->atom__disturbed);
        if (r < 0) {
            return JS_EXCEPTION;
        }
        if (r == 1) {
            return JS_NewInt32(ctx, 1);
        }
    }
    JS_FreeValue(ctx, b->pending_commit);
    b->pending_commit = JS_NULL;
    JS_FreeValue(ctx, b->pending_consumed_stream);
    b->pending_consumed_stream = JS_NULL;
    b->body_consumed = true;
    return JS_NewInt32(ctx, 0);
}

// capsidHttpGetCloneBodyInfo(target) -> [fastKind, fastData, bodyStream]
JSValue js_capsid_http_get_clone_body_info(JSContext* ctx, JSValueConst, int argc,
                                           JSValueConst* argv) {
    if (argc < 1) {
        return JS_NULL;
    }
    HttpBodySlots* b = get_body_slots(ctx, argv[0]);
    if (b == nullptr) {
        return JS_NULL;
    }
    FetchContextState* st = get_fetch_state(ctx);
    sync_slot_if_committed_c(ctx, st, b);
    JSValue vals[3] = {JS_NewInt32(ctx, b->body_fast_kind), JS_DupValue(ctx, b->body_fast_data),
                       JS_DupValue(ctx, b->body_stream)};
    return JS_NewArrayFrom(ctx, 3, vals);
}

// capsidHttpSetTeeStream(target, body1)
JSValue js_capsid_http_set_tee_stream(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 2) {
        return JS_UNDEFINED;
    }
    HttpBodySlots* b = get_body_slots(ctx, argv[0]);
    if (b == nullptr) {
        return JS_UNDEFINED;
    }
    JS_FreeValue(ctx, b->pending_commit);
    b->pending_commit = JS_NULL;
    JS_FreeValue(ctx, b->pending_consumed_stream);
    b->pending_consumed_stream = JS_NULL;
    b->no_body = false;
    b->body_fast_kind = 0;
    JS_FreeValue(ctx, b->body_fast_data);
    b->body_fast_data = JS_NULL;
    replace_val(ctx, &b->body_stream, argv[1]);
    return JS_UNDEFINED;
}

// JS bridge helpers for fallback paths in js/bootstrap.js (streaming / foreign headers).
JSValue js_capsid_consume_fast_response_body(JSContext* ctx, JSValueConst, int argc,
                                             JSValueConst* argv) {
    if (argc < 1) {
        return JS_NULL;
    }
    ResponseData* d = get_response_data(ctx, argv[0]);
    if (d == nullptr) {
        return JS_NULL;
    }
    FetchContextState* st = get_fetch_state(ctx);
    sync_slot_if_committed_c(ctx, st, &d->body);
    if (d->body.body_consumed || has_own_atom(ctx, argv[0], st->atom_body) != 0) {
        return JS_NULL;
    }
    if (d->body.body_fast_kind != 0 && !d->body.body_exposed && JS_IsNull(d->body.body_stream)) {
        return JS_DupValue(ctx, d->body.body_fast_data);
    }
    if (d->body.body_fast_kind == 0 && !JS_IsNull(d->body.body_stream)) {
        JSValue data = JS_NULL;
        const int r = try_consume_synthesized_fast_stream(ctx, st, &d->body, &data);
        if (r < 0) {
            return JS_EXCEPTION;
        }
        if (r == 1) {
            return data;
        }
    }
    return JS_NULL;
}

JSValue js_capsid_get_fast_stream_response_body(JSContext* ctx, JSValueConst, int argc,
                                                JSValueConst* argv) {
    if (argc < 1) {
        return JS_NULL;
    }
    ResponseData* d = get_response_data(ctx, argv[0]);
    if (d == nullptr) {
        return JS_NULL;
    }
    FetchContextState* st = get_fetch_state(ctx);
    sync_slot_if_committed_c(ctx, st, &d->body);
    if (d->body.body_fast_kind != 0 || JS_IsNull(d->body.body_stream) ||
        has_own_atom(ctx, argv[0], st->atom_body) != 0) {
        return JS_NULL;
    }
    if (JS_IsObject(st->rs_ctor) && JS_IsInstanceOf(ctx, d->body.body_stream, st->rs_ctor) == 1) {
        return JS_DupValue(ctx, d->body.body_stream);
    }
    return JS_NULL;
}

JSValue js_capsid_is_null_fast_response_body(JSContext* ctx, JSValueConst, int argc,
                                             JSValueConst* argv) {
    if (argc < 1) {
        return JS_FALSE;
    }
    ResponseData* d = get_response_data(ctx, argv[0]);
    if (d == nullptr) {
        return JS_FALSE;
    }
    FetchContextState* st = get_fetch_state(ctx);
    sync_slot_if_committed_c(ctx, st, &d->body);
    const bool is_null = d->body.body_fast_kind == 0 && !d->body.body_exposed &&
                         JS_IsNull(d->body.body_stream) &&
                         has_own_atom(ctx, argv[0], st->atom_body) == 0;
    return JS_NewBool(ctx, is_null);
}

// --- Binding RPC v2 HTTP tracking, U2 atomic commit, and private snapshots ---

JSValue js_capsid_enable_binding_http_tracking(JSContext* ctx, JSValueConst, int, JSValueConst*) {
    if (FetchContextState* st = get_fetch_state(ctx)) {
        st->binding_http_tracking = true;
    }
    return JS_UNDEFINED;
}

JSValue js_capsid_get_binding_http_tracking_stats(JSContext* ctx, JSValueConst, int,
                                                  JSValueConst*) {
    FetchContextState* st = get_fetch_state(ctx);
    JSValue vals[3] = {
        JS_NewInt32(ctx, (st != nullptr && st->binding_http_tracking) ? 1 : 0),
        JS_NewUint32(ctx, st != nullptr ? st->binding_req_brands : 0),
        JS_NewUint32(ctx, st != nullptr ? st->binding_res_brands : 0),
    };
    return JS_NewArrayFrom(ctx, 3, vals);
}

JSValue js_capsid_is_genuine_request(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    FetchContextState* st = get_fetch_state(ctx);
    const bool ok = argc >= 1 && st != nullptr && st->binding_http_tracking &&
                    get_request_data(ctx, argv[0]) != nullptr;
    return JS_NewBool(ctx, ok);
}

JSValue js_capsid_is_genuine_response(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    FetchContextState* st = get_fetch_state(ctx);
    const bool ok = argc >= 1 && st != nullptr && st->binding_http_tracking &&
                    get_response_data(ctx, argv[0]) != nullptr;
    return JS_NewBool(ctx, ok);
}

JSValue js_capsid_get_private_body_stream(JSContext* ctx, JSValueConst, int argc,
                                          JSValueConst* argv) {
    FetchContextState* st = get_fetch_state(ctx);
    if (argc < 1 || st == nullptr || !st->binding_http_tracking) {
        return JS_NULL;
    }
    HttpBodySlots* b = get_body_slots(ctx, argv[0]);
    if (b == nullptr) {
        return JS_NULL;
    }
    sync_slot_if_committed_c(ctx, st, b);
    return JS_DupValue(ctx, b->body_stream);
}

// capsidHttpPreparePendingCommit(targets, tx) -> validates all targets, pre-allocates
// consumed streams, and links `tx` atomically.
JSValue js_capsid_http_prepare_pending_commit(JSContext* ctx, JSValueConst, int argc,
                                              JSValueConst* argv) {
    if (argc < 2 || !JS_IsObject(argv[0]) || !JS_IsObject(argv[1])) {
        return JS_ThrowTypeError(ctx, "invalid commit plan arguments");
    }
    FetchContextState* st = get_fetch_state(ctx);
    uint32_t count = 0;
    JSValue len_val = JS_GetProperty(ctx, argv[0], st->atom_length);
    if (JS_IsException(len_val) || JS_ToUint32(ctx, &count, len_val) < 0) {
        JS_FreeValue(ctx, len_val);
        return JS_EXCEPTION;
    }
    JS_FreeValue(ctx, len_val);

    std::vector<HttpBodySlots*> slots;
    std::vector<JSValue> streams;
    slots.reserve(count);
    streams.reserve(count);

    for (uint32_t i = 0; i < count; ++i) {
        JSValue target = JS_GetPropertyUint32(ctx, argv[0], i);
        if (JS_IsException(target)) {
            for (size_t k = 0; k < streams.size(); ++k) {
                JS_FreeValue(ctx, streams[k]);
            }
            return JS_EXCEPTION;
        }
        HttpBodySlots* b = get_body_slots(ctx, target);
        JS_FreeValue(ctx, target);
        if (b == nullptr) {
            for (size_t k = 0; k < streams.size(); ++k) {
                JS_FreeValue(ctx, streams[k]);
            }
            return JS_ThrowTypeError(ctx, "HTTP body slot missing for commit");
        }
        sync_slot_if_committed_c(ctx, st, b);
        JSValue consumed = JS_NULL;
        if (b->body_fast_kind != 0) {
            consumed = create_consumed_fast_body_stream_c(ctx, st);
            if (JS_IsException(consumed)) {
                for (size_t k = 0; k < streams.size(); ++k) {
                    JS_FreeValue(ctx, streams[k]);
                }
                return JS_EXCEPTION;
            }
        }
        slots.push_back(b);
        streams.push_back(consumed);
    }

    for (uint32_t i = 0; i < count; ++i) {
        HttpBodySlots* b = slots[i];
        JS_FreeValue(ctx, b->pending_consumed_stream);
        b->pending_consumed_stream = streams[i]; // transfers ownership
        replace_val(ctx, &b->pending_commit, argv[1]);
    }
    return JS_UNDEFINED;
}

JSValue js_capsid_http_apply_pending_commit(JSContext* ctx, JSValueConst, int argc,
                                            JSValueConst* argv) {
    if (argc < 1 || !JS_IsObject(argv[0])) {
        return JS_UNDEFINED;
    }
    FetchContextState* st = get_fetch_state(ctx);
    uint32_t count = 0;
    JSValue len_val = JS_GetProperty(ctx, argv[0], st->atom_length);
    if (JS_IsException(len_val) || JS_ToUint32(ctx, &count, len_val) < 0) {
        JS_FreeValue(ctx, len_val);
        return JS_EXCEPTION;
    }
    JS_FreeValue(ctx, len_val);
    for (uint32_t i = 0; i < count; ++i) {
        JSValue target = JS_GetPropertyUint32(ctx, argv[0], i);
        if (JS_IsException(target)) {
            return JS_EXCEPTION;
        }
        if (HttpBodySlots* b = get_body_slots(ctx, target)) {
            sync_slot_if_committed_c(ctx, st, b);
        }
        JS_FreeValue(ctx, target);
    }
    return JS_UNDEFINED;
}

// Returns authoritative private Request snapshot metadata for Binding RPC v2:
// null if not genuine, { error } if invalid/tampered/used, or:
// [url, method, credentials, redirect, mode, headerPairs, signal,
//  bodyFastKind, bodyFastData, bodyStream]
JSValue js_capsid_snapshot_request_meta(JSContext* ctx, JSValueConst, int argc,
                                        JSValueConst* argv) {
    FetchContextState* st = get_fetch_state(ctx);
    if (argc < 1 || st == nullptr || !st->binding_http_tracking) {
        return JS_NULL;
    }
    RequestData* d = get_request_data(ctx, argv[0]);
    if (d == nullptr) {
        return JS_NULL;
    }
    sync_slot_if_committed_c(ctx, st, &d->body);
    auto make_err = [ctx](const char* msg) -> JSValue {
        JSValue obj = JS_NewObject(ctx);
        if (!JS_IsException(obj)) {
            JS_DefinePropertyValueStr(ctx, obj, "error", JS_NewString(ctx, msg), JS_PROP_C_W_E);
        }
        return obj;
    };
    if (d->body.body_consumed) {
        return make_err("Request body is already used");
    }
    const int dist = check_stream_disturbed_strict(ctx, st, d->body.body_stream);
    if (dist < 0) {
        return make_err("Request internal state was tampered with");
    }
    if (dist == 1) {
        return make_err("Request body is already used");
    }
    if (!JS_IsString(d->url) || !JS_IsString(d->method) || !JS_IsString(d->credentials) ||
        !JS_IsString(d->redirect) || !JS_IsString(d->referrer) ||
        (!JS_IsNull(d->mode) && !JS_IsUndefined(d->mode) && !JS_IsString(d->mode))) {
        return make_err("Request metadata contains tampered properties");
    }

    JSValue header_pairs = JS_UNDEFINED;
    if (d->headers_bag != nullptr) {
        header_pairs = build_bridge_pairs(ctx, d->headers_bag);
    } else if (!JS_IsNull(d->raw_headers)) {
        JSValue hdr = materialize_request_headers_c(ctx, st, d);
        if (JS_IsException(hdr)) {
            return JS_EXCEPTION;
        }
        JS_FreeValue(ctx, hdr);
        header_pairs =
            d->headers_bag != nullptr ? build_bridge_pairs(ctx, d->headers_bag) : JS_NewArray(ctx);
    } else if (!JS_IsNull(d->headers_obj) && !JS_IsUndefined(d->headers_obj)) {
        const HeaderBagData* bag = get_headers_mutable(ctx, d->headers_obj);
        if (bag == nullptr) {
            return make_err("Request headers is not a genuine Headers object");
        }
        header_pairs = build_bridge_pairs(ctx, bag);
    } else {
        header_pairs = JS_NewArray(ctx);
    }
    if (JS_IsException(header_pairs)) {
        return JS_EXCEPTION;
    }

    JSValue sig = materialize_request_signal_c(ctx, st, d);
    if (JS_IsException(sig)) {
        JS_FreeValue(ctx, header_pairs);
        return JS_EXCEPTION;
    }

    JSValue vals[11] = {
        JS_DupValue(ctx, d->url),
        JS_DupValue(ctx, d->method),
        JS_DupValue(ctx, d->credentials),
        JS_DupValue(ctx, d->redirect),
        JS_IsUndefined(d->mode) ? JS_NULL : JS_DupValue(ctx, d->mode),
        header_pairs,
        JS_IsUndefined(sig) ? JS_NULL : sig,
        JS_NewInt32(ctx, d->body.body_fast_kind),
        JS_DupValue(ctx, d->body.body_fast_data),
        JS_DupValue(ctx, d->body.body_stream),
        JS_DupValue(ctx, d->referrer),
    };
    return JS_NewArrayFrom(ctx, 11, vals);
}

// Returns authoritative private Response snapshot metadata for Binding RPC v2:
// null if not genuine, { error } if invalid/tampered/used, or:
// [status, statusText, url, redirected, type, headerPairs,
//  bodyFastKind, bodyFastData, bodyStream]
JSValue js_capsid_snapshot_response_meta(JSContext* ctx, JSValueConst, int argc,
                                         JSValueConst* argv) {
    FetchContextState* st = get_fetch_state(ctx);
    if (argc < 1 || st == nullptr || !st->binding_http_tracking) {
        return JS_NULL;
    }
    ResponseData* d = get_response_data(ctx, argv[0]);
    if (d == nullptr) {
        return JS_NULL;
    }
    sync_slot_if_committed_c(ctx, st, &d->body);
    auto make_err = [ctx](const char* msg) -> JSValue {
        JSValue obj = JS_NewObject(ctx);
        if (!JS_IsException(obj)) {
            JS_DefinePropertyValueStr(ctx, obj, "error", JS_NewString(ctx, msg), JS_PROP_C_W_E);
        }
        return obj;
    };
    if (!JS_IsNull(d->web_socket)) {
        return make_err("Response with attached WebSocket cannot cross Binding RPC");
    }
    if (d->body.body_consumed) {
        return make_err("Response body is already used");
    }
    const int dist = check_stream_disturbed_strict(ctx, st, d->body.body_stream);
    if (dist < 0) {
        return make_err("Response internal state was tampered with");
    }
    if (dist == 1) {
        return make_err("Response body is already used");
    }
    if (std::isnan(d->status) || std::floor(d->status) != d->status ||
        (d->status != 0.0 && (d->status < 100.0 || d->status > 599.0))) {
        return make_err("Response status was tampered with");
    }
    JSValue type_val = d->type_kind == 0 ? JS_DupValue(ctx, st->str_default)
                                         : (d->type_kind == 1 ? JS_DupValue(ctx, st->str_error)
                                                              : JS_DupValue(ctx, d->type_js));
    if (!JS_IsString(d->status_text) || !JS_IsString(d->url) || !JS_IsString(type_val)) {
        JS_FreeValue(ctx, type_val);
        return make_err("Response metadata contains tampered properties");
    }

    JSValue header_pairs = JS_UNDEFINED;
    if (d->headers_bag != nullptr) {
        header_pairs = build_bridge_pairs(ctx, d->headers_bag);
    } else if (!JS_IsNull(d->headers_obj) && !JS_IsUndefined(d->headers_obj)) {
        const HeaderBagData* bag = get_headers_mutable(ctx, d->headers_obj);
        if (bag == nullptr) {
            JS_FreeValue(ctx, type_val);
            return make_err("Response headers is not a genuine Headers object");
        }
        header_pairs = build_bridge_pairs(ctx, bag);
    } else {
        header_pairs = JS_NewArray(ctx);
    }
    if (JS_IsException(header_pairs)) {
        JS_FreeValue(ctx, type_val);
        return JS_EXCEPTION;
    }

    JSValue vals[9] = {
        JS_NewFloat64(ctx, d->status),
        JS_DupValue(ctx, d->status_text),
        JS_DupValue(ctx, d->url),
        JS_NewBool(ctx, d->redirected),
        type_val,
        header_pairs,
        JS_NewInt32(ctx, d->body.body_fast_kind),
        JS_DupValue(ctx, d->body.body_fast_data),
        JS_DupValue(ctx, d->body.body_stream),
    };
    return JS_NewArrayFrom(ctx, 9, vals);
}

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

struct CapsidURLSearchParamsData;

struct CapsidURLData {
    ada_url url = nullptr;
    JSValue search_params = JS_UNDEFINED;
    CapsidURLSearchParamsData* search_params_data = nullptr;

    static CapsidURLData* create();
    static void recycle(JSRuntime* rt, CapsidURLData* u);
};

struct CapsidURLSearchParamsData {
    ada_url_search_params params = nullptr; // nullptr == logically empty (0 pairs)
    CapsidURLData* parent_url = nullptr;    // non-owning back-link (symmetric unlink on finalizer)
    uint32_t version = 0;

    static CapsidURLSearchParamsData* create();
    static void recycle(CapsidURLSearchParamsData* sp);
};

struct UrlDataPool {
    static constexpr size_t kMaxPooled = 32;
    CapsidURLData* items[kMaxPooled];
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
    CapsidURLSearchParamsData* items[kMaxPooled];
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

CapsidURLData* CapsidURLData::create() {
    if (g_url_data_pool.count > 0) {
        return g_url_data_pool.items[--g_url_data_pool.count];
    }
    return new CapsidURLData();
}

void CapsidURLData::recycle(JSRuntime* rt, CapsidURLData* u) {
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

CapsidURLSearchParamsData* CapsidURLSearchParamsData::create() {
    if (g_urlsp_data_pool.count > 0) {
        return g_urlsp_data_pool.items[--g_urlsp_data_pool.count];
    }
    return new CapsidURLSearchParamsData();
}

void CapsidURLSearchParamsData::recycle(CapsidURLSearchParamsData* sp) {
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

struct CapsidURLSearchParamsIterData {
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

    static CapsidURLSearchParamsIterData* create();
    static void recycle(JSRuntime* rt, CapsidURLSearchParamsIterData* it);
};

struct UrlspIterPool {
    static constexpr size_t kMaxPooled = 32;
    CapsidURLSearchParamsIterData* items[kMaxPooled];
    size_t count = 0;

    ~UrlspIterPool() {
        for (size_t i = 0; i < count; ++i) {
            delete items[i];
        }
        count = 0;
    }
};

thread_local UrlspIterPool g_urlsp_iter_pool;

CapsidURLSearchParamsIterData* CapsidURLSearchParamsIterData::create() {
    if (g_urlsp_iter_pool.count > 0) {
        return g_urlsp_iter_pool.items[--g_urlsp_iter_pool.count];
    }
    return new CapsidURLSearchParamsIterData();
}

void CapsidURLSearchParamsIterData::recycle(JSRuntime* rt, CapsidURLSearchParamsIterData* it) {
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
    CapsidURLData* u = static_cast<CapsidURLData*>(JS_GetOpaque(val, id));
    if (u != nullptr) {
        CapsidURLData::recycle(rt, u);
    }
}

void url_gc_mark(JSRuntime* rt, JSValue val, JS_MarkFunc* mark_func) {
    const JSClassID id = JS_GetClassID(val);
    CapsidURLData* u = static_cast<CapsidURLData*>(JS_GetOpaque(val, id));
    if (u != nullptr) {
        JS_MarkValue(rt, u->search_params, mark_func);
    }
}

void urlsp_finalizer(JSRuntime*, JSValue val) {
    const JSClassID id = JS_GetClassID(val);
    CapsidURLSearchParamsData* sp = static_cast<CapsidURLSearchParamsData*>(JS_GetOpaque(val, id));
    if (sp != nullptr) {
        CapsidURLSearchParamsData::recycle(sp);
    }
}

void urlsp_gc_mark(JSRuntime*, JSValue, JS_MarkFunc*) {}

void urlsp_iter_finalizer(JSRuntime* rt, JSValue val) {
    const JSClassID id = JS_GetClassID(val);
    CapsidURLSearchParamsIterData* it =
        static_cast<CapsidURLSearchParamsIterData*>(JS_GetOpaque(val, id));
    if (it != nullptr) {
        CapsidURLSearchParamsIterData::recycle(rt, it);
    }
}

void urlsp_iter_gc_mark(JSRuntime* rt, JSValue val, JS_MarkFunc* mark_func) {
    const JSClassID id = JS_GetClassID(val);
    CapsidURLSearchParamsIterData* it =
        static_cast<CapsidURLSearchParamsIterData*>(JS_GetOpaque(val, id));
    if (it != nullptr) {
        JS_MarkValue(rt, it->target, mark_func);
    }
}

CapsidURLData* get_url_data(JSContext* ctx, JSValueConst val) {
    if (!JS_IsObject(val)) {
        return nullptr;
    }
    RuntimeClassIds ids;
    if (!lookup_runtime_ids(JS_GetRuntime(ctx), &ids)) {
        return nullptr;
    }
    return static_cast<CapsidURLData*>(JS_GetOpaque(val, ids.url_id));
}

CapsidURLSearchParamsData* get_urlsp_data(JSContext* ctx, JSValueConst val) {
    if (!JS_IsObject(val)) {
        return nullptr;
    }
    RuntimeClassIds ids;
    if (!lookup_runtime_ids(JS_GetRuntime(ctx), &ids)) {
        return nullptr;
    }
    return static_cast<CapsidURLSearchParamsData*>(JS_GetOpaque(val, ids.urlsp_id));
}

CapsidURLSearchParamsIterData* get_urlsp_iter_data(JSContext* ctx, JSValueConst val) {
    if (!JS_IsObject(val)) {
        return nullptr;
    }
    RuntimeClassIds ids;
    if (!lookup_runtime_ids(JS_GetRuntime(ctx), &ids)) {
        return nullptr;
    }
    return static_cast<CapsidURLSearchParamsIterData*>(JS_GetOpaque(val, ids.urlsp_iter_id));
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
                         CapsidURLData* parent_url) {
    const RuntimeClassIds ids = ensure_runtime_classes(ctx);
    JSValue obj = JS_NewObjectProtoClass(ctx, proto, ids.urlsp_id);
    if (JS_IsException(obj)) {
        if (params != nullptr) {
            ada_free_search_params(params);
        }
        return obj;
    }
    CapsidURLSearchParamsData* sp = CapsidURLSearchParamsData::create();
    sp->params = params;
    sp->parent_url = parent_url;
    sp->version = 0;
    if (parent_url != nullptr) {
        parent_url->search_params_data = sp;
    }
    JS_SetOpaque(obj, sp);
    return obj;
}

void url_sync_search_params(CapsidURLData* u) {
    CapsidURLSearchParamsData* sp = u->search_params_data;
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

void urlsp_sync_to_url(CapsidURLSearchParamsData* sp) {
    if (sp == nullptr || sp->parent_url == nullptr || sp->parent_url->url == nullptr) {
        return;
    }
    CapsidURLData* u = sp->parent_url;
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
    CapsidURLSearchParamsData* sp = get_urlsp_data(ctx, this_val);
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
    CapsidURLSearchParamsData* sp = get_urlsp_data(ctx, this_val);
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
    CapsidURLSearchParamsData* sp = get_urlsp_data(ctx, this_val);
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
    CapsidURLSearchParamsData* sp = get_urlsp_data(ctx, this_val);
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
    CapsidURLSearchParamsData* sp = get_urlsp_data(ctx, this_val);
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
    CapsidURLSearchParamsData* sp = get_urlsp_data(ctx, this_val);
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
    CapsidURLSearchParamsData* sp = get_urlsp_data(ctx, this_val);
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
    CapsidURLSearchParamsData* sp = get_urlsp_data(ctx, this_val);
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
    CapsidURLSearchParamsData* sp = get_urlsp_data(ctx, this_val);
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
    CapsidURLSearchParamsIterData* it = get_urlsp_iter_data(ctx, this_val);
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
    CapsidURLSearchParamsData* sp = get_urlsp_data(ctx, it->target);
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
    CapsidURLSearchParamsData* sp = get_urlsp_data(ctx, this_val);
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
    CapsidURLSearchParamsIterData* it = CapsidURLSearchParamsIterData::create();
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
    CapsidURLSearchParamsData* sp = get_urlsp_data(ctx, this_val);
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

JSValue js_capsid_urlsp_ctor(JSContext* ctx, JSValueConst new_target, int argc,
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
            CapsidURLSearchParamsData* other = get_urlsp_data(ctx, argv[0]);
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

JSValue js_capsid_install_urlsp_runtime(JSContext* ctx, JSValueConst, int argc,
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
    JSValue ctor =
        JS_NewCFunction2(ctx, js_capsid_urlsp_ctor, "URLSearchParams", 0, JS_CFUNC_constructor, 0);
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

// --- Native C++ URL ---

#define CAPSID_URL_GETTER(field)                                                                   \
    JSValue js_url_get_##field(JSContext* ctx, JSValueConst this_val, int, JSValueConst*) {        \
        CapsidURLData* u = get_url_data(ctx, this_val);                                            \
        if (u == nullptr) {                                                                        \
            return JS_ThrowTypeError(ctx, "%s", kIllegalInvocationMessage);                        \
        }                                                                                          \
        return ada_str_to_js(ctx, ada_get_##field(u->url));                                        \
    }

CAPSID_URL_GETTER(href)
CAPSID_URL_GETTER(protocol)
CAPSID_URL_GETTER(username)
CAPSID_URL_GETTER(password)
CAPSID_URL_GETTER(host)
CAPSID_URL_GETTER(hostname)
CAPSID_URL_GETTER(port)
CAPSID_URL_GETTER(pathname)
CAPSID_URL_GETTER(search)
CAPSID_URL_GETTER(hash)
#undef CAPSID_URL_GETTER

JSValue js_url_get_origin(JSContext* ctx, JSValueConst this_val, int, JSValueConst*) {
    CapsidURLData* u = get_url_data(ctx, this_val);
    if (u == nullptr) {
        return JS_ThrowTypeError(ctx, "%s", kIllegalInvocationMessage);
    }
    ada_owned_string s = ada_get_origin(u->url);
    JSValue out = JS_NewStringLen(ctx, s.data, s.length);
    ada_free_owned_string(s);
    return out;
}

JSValue js_url_get_search_params(JSContext* ctx, JSValueConst this_val, int, JSValueConst*) {
    CapsidURLData* u = get_url_data(ctx, this_val);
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
    CapsidURLData* u = get_url_data(ctx, this_val);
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

#define CAPSID_URL_SETTER(field)                                                                   \
    JSValue js_url_set_##field(JSContext* ctx, JSValueConst this_val, int argc,                    \
                               JSValueConst* argv) {                                               \
        CapsidURLData* u = get_url_data(ctx, this_val);                                            \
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

CAPSID_URL_SETTER(protocol)
CAPSID_URL_SETTER(username)
CAPSID_URL_SETTER(password)
CAPSID_URL_SETTER(host)
CAPSID_URL_SETTER(hostname)
CAPSID_URL_SETTER(port)
CAPSID_URL_SETTER(pathname)
CAPSID_URL_SETTER(hash)
#undef CAPSID_URL_SETTER

JSValue js_url_set_search(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    CapsidURLData* u = get_url_data(ctx, this_val);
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
        CapsidURLData* u = CapsidURLData::create();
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

JSValue js_capsid_url_ctor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
    FetchContextState* st = get_fetch_state(ctx);
    if (st == nullptr || !JS_IsObject(st->url_proto)) {
        return JS_ThrowInternalError(ctx, "URL runtime not initialized");
    }
    return construct_url_impl(ctx, st, new_target, argc, argv);
}

JSValue js_capsid_url_can_parse(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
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

JSValue js_capsid_url_parse(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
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

JSValue js_capsid_install_url_runtime(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 2 || !JS_IsFunction(ctx, argv[0])) {
        return JS_ThrowTypeError(ctx, "invalid URL runtime setup arguments");
    }
    const RuntimeClassIds ids = ensure_runtime_classes(ctx);
    FetchContextState* st = ensure_fetch_state(ctx);
    if (st == nullptr) {
        return JS_ThrowInternalError(ctx, "failed to initialize fetch context state");
    }

    JSValue proto = JS_NewObject(ctx);
    JSValue ctor = JS_NewCFunction2(ctx, js_capsid_url_ctor, "URL", 1, JS_CFUNC_constructor, 0);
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
        JSValue can_parse = JS_NewCFunction(ctx, js_capsid_url_can_parse, "canParse", 1);
        if (JS_IsException(can_parse) ||
            JS_DefinePropertyValueStr(ctx, ctor, "canParse", can_parse,
                                      JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0) {
            ok = false;
        }
    }
    if (ok) {
        JSValue parse = JS_NewCFunction(ctx, js_capsid_url_parse, "parse", 1);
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

JSValue create_incoming_bodyless_request_impl(JSContext* ctx, JSValueConst url, bool is_head,
                                              HeaderBagData* headers_bag, JSValueConst signal_state,
                                              IncomingRequestSignal** out_signal) {
    if (out_signal != nullptr) {
        *out_signal = nullptr;
    }
    FetchContextState* st = get_fetch_state(ctx);
    if (st == nullptr) {
        if (headers_bag != nullptr) {
            headers_bag->release();
        }
        return JS_ThrowInternalError(ctx, "Fetch runtime not initialized");
    }
    RequestData* d = nullptr;
    JSValue req = create_native_request_shell(ctx, st, st->request_proto, &d);
    if (JS_IsException(req)) {
        if (headers_bag != nullptr) {
            headers_bag->release();
        }
        return JS_EXCEPTION;
    }
    replace_val(ctx, &d->url, url);
    replace_val(ctx, &d->method, is_head ? st->str_HEAD : st->str_GET);
    d->headers_bag = headers_bag;
    replace_val(ctx, &d->signal_state, signal_state);
    d->body.no_body = true;
    d->body.body_size = 0;
    if (out_signal != nullptr) {
        *out_signal = &d->incoming_signal;
    }
    return req;
}

} // namespace

const JSClassDef kRequestClassDef = {
    "Request", request_finalizer, request_gc_mark, nullptr, nullptr,
};

const JSClassDef kResponseClassDef = {
    "Response", response_finalizer, response_gc_mark, nullptr, nullptr,
};

const JSClassDef kFastStreamClassDef = {
    "ReadableStream", fast_stream_finalizer, fast_stream_gc_mark, nullptr, nullptr,
};

const JSClassDef kFastCtrlClassDef = {
    "ReadableStreamDefaultController", fast_ctrl_finalizer, fast_ctrl_gc_mark, nullptr, nullptr,
};

const JSClassDef kUrlClassDef = {
    "URL", url_finalizer, url_gc_mark, nullptr, nullptr,
};

const JSClassDef kUrlspClassDef = {
    "URLSearchParams", urlsp_finalizer, urlsp_gc_mark, nullptr, nullptr,
};

const JSClassDef kUrlspIterClassDef = {
    "URLSearchParamsIterator", urlsp_iter_finalizer, urlsp_iter_gc_mark, nullptr, nullptr,
};

bool install_fetch_http_objects(JSContext* ctx, JSValueConst core) {
    struct NativeDef {
        const char* name;
        JSCFunction* fn;
        int length;
    };
    static const NativeDef kDefs[] = {
        {"capsidInstallFetchRuntime", js_capsid_install_fetch_runtime, 3},
        {"capsidConfigureFastStreams", js_capsid_configure_fast_streams, 16},
        {"capsidCreateIncomingRequest", js_capsid_create_incoming_request, 7},
        {"capsidRequestPopulate", js_capsid_request_populate, 8},
        {"capsidResponseCreate", js_capsid_response_create, 13},
        {"capsidResponseCreateWithHeaders", js_capsid_response_create_with_headers, 5},
        {"capsidResponseSetMeta", js_capsid_response_set_meta, 5},
        {"capsidResponseMarkHeadersImmutable", js_capsid_response_mark_headers_immutable, 1},
        {"capsidResponseGetHeadersBag", js_capsid_response_get_headers_bag, 1},
        {"capsidHttpSetBodyFields", js_capsid_http_set_body_fields, 7},
        {"capsidHttpMaterializeBody", js_capsid_http_materialize_body, 2},
        {"capsidHttpConsumeGuard", js_capsid_http_consume_guard, 1},
        {"capsidHttpGetCloneBodyInfo", js_capsid_http_get_clone_body_info, 1},
        {"capsidHttpSetTeeStream", js_capsid_http_set_tee_stream, 2},
        {"capsidConsumeFastResponseBody", js_capsid_consume_fast_response_body, 1},
        {"capsidGetFastStreamResponseBody", js_capsid_get_fast_stream_response_body, 1},
        {"capsidIsNullFastResponseBody", js_capsid_is_null_fast_response_body, 1},
        {"capsidEnableBindingHttpTracking", js_capsid_enable_binding_http_tracking, 0},
        {"capsidGetBindingHttpTrackingStats", js_capsid_get_binding_http_tracking_stats, 0},
        {"capsidIsGenuineRequest", js_capsid_is_genuine_request, 1},
        {"capsidIsGenuineResponse", js_capsid_is_genuine_response, 1},
        {"capsidGetPrivateBodyStream", js_capsid_get_private_body_stream, 1},
        {"capsidHttpPreparePendingCommit", js_capsid_http_prepare_pending_commit, 2},
        {"capsidHttpApplyPendingCommit", js_capsid_http_apply_pending_commit, 1},
        {"capsidSnapshotRequestMeta", js_capsid_snapshot_request_meta, 1},
        {"capsidSnapshotResponseMeta", js_capsid_snapshot_response_meta, 1},
        {"capsidInstallUrlSearchParamsRuntime", js_capsid_install_urlsp_runtime, 4},
        {"capsidInstallUrlRuntime", js_capsid_install_url_runtime, 2},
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

} // namespace fetch_detail

bool is_plain_response_fast_candidate(JSContext* ctx, JSValueConst val) {
    if (fetch_detail::get_response_data(ctx, val) == nullptr) {
        return false;
    }
    fetch_detail::FetchContextState* st = fetch_detail::get_fetch_state(ctx);
    if (st == nullptr || JS_IsProxy(val)) {
        return false;
    }
    JSValue proto = JS_GetPrototype(ctx, val);
    const bool proto_ok =
        JS_IsObject(proto) && JS_VALUE_GET_PTR(proto) == JS_VALUE_GET_PTR(st->response_proto);
    JS_FreeValue(ctx, proto);
    if (!proto_ok) {
        return false;
    }
    JSValue proto_parent = JS_GetPrototype(ctx, st->response_proto);
    const bool parent_ok =
        JS_IsObject(proto_parent) &&
        JS_VALUE_GET_PTR(proto_parent) == JS_VALUE_GET_PTR(st->helper_object_proto);
    JS_FreeValue(ctx, proto_parent);
    return parent_ok;
}

bool try_extract_fast_response(JSContext* ctx, JSValueConst response, FastResponseExtract* out) {
    out->kind = FastResponseKind::kNone;
    out->status = 200;
    out->status_text = JS_UNDEFINED;
    out->headers = nullptr;
    out->body_val = JS_UNDEFINED;

    fetch_detail::ResponseData* d = fetch_detail::get_response_data(ctx, response);
    if (d == nullptr) {
        return true;
    }
    fetch_detail::FetchContextState* st = fetch_detail::get_fetch_state(ctx);
    if (st == nullptr || JS_IsProxy(response)) {
        return true;
    }
    JSValue proto = JS_GetPrototype(ctx, response);
    const bool proto_ok =
        JS_IsObject(proto) && JS_VALUE_GET_PTR(proto) == JS_VALUE_GET_PTR(st->response_proto);
    JS_FreeValue(ctx, proto);
    if (!proto_ok) {
        return true;
    }
    if (fetch_detail::has_own_atom(ctx, response, st->atom_status) != 0 ||
        fetch_detail::has_own_atom(ctx, response, st->atom_statusText) != 0 ||
        fetch_detail::has_own_atom(ctx, response, st->atom_headers) != 0 ||
        fetch_detail::has_own_atom(ctx, response, st->atom_body) != 0) {
        return true;
    }
    if (fetch_detail::proto_has_same_getter(ctx, st->response_proto, st->atom_status,
                                            st->response_status_getter) != 1 ||
        fetch_detail::proto_has_same_getter(ctx, st->response_proto, st->atom_statusText,
                                            st->response_status_text_getter) != 1 ||
        fetch_detail::proto_has_same_getter(ctx, st->response_proto, st->atom_headers,
                                            st->response_headers_getter) != 1 ||
        fetch_detail::proto_has_same_getter(ctx, st->response_proto, st->atom_body,
                                            st->response_body_getter) != 1) {
        return true;
    }
    if (d->status == 101.0 || d->status < 0.0 || d->status > 999.0 ||
        std::floor(d->status) != d->status) {
        return true;
    }

    fetch_detail::sync_slot_if_committed_c(ctx, st, &d->body);
    if (d->body.body_consumed) {
        return true;
    }

    const HeaderBagData* bag =
        d->headers_bag != nullptr
            ? d->headers_bag
            : (!JS_IsNull(d->headers_obj) ? fetch_detail::get_headers_mutable(ctx, d->headers_obj)
                                          : nullptr);
    if (bag == nullptr) {
        return true;
    }

    if (d->body.body_fast_kind != 0 && !d->body.body_exposed && JS_IsNull(d->body.body_stream)) {
        out->kind = FastResponseKind::kBody;
        out->status = static_cast<uint16_t>(d->status);
        out->status_text = d->status_text;
        out->headers = bag;
        out->body_val = JS_DupValue(ctx, d->body.body_fast_data);
        return true;
    }

    if (d->body.body_fast_kind == 0 && !JS_IsNull(d->body.body_stream)) {
        JSValue data = JS_NULL;
        const int r = fetch_detail::try_consume_synthesized_fast_stream(ctx, st, &d->body, &data);
        if (r < 0) {
            return false;
        }
        if (r == 1) {
            out->kind = FastResponseKind::kBody;
            out->status = static_cast<uint16_t>(d->status);
            out->status_text = d->status_text;
            out->headers = bag;
            out->body_val = data;
            return true;
        }
        if (JS_IsObject(st->rs_ctor)) {
            const int is_rs = JS_IsInstanceOf(ctx, d->body.body_stream, st->rs_ctor);
            if (is_rs < 0) {
                return false;
            }
            if (is_rs == 1) {
                out->kind = FastResponseKind::kStream;
                out->status = static_cast<uint16_t>(d->status);
                out->status_text = d->status_text;
                out->headers = bag;
                out->body_val = JS_DupValue(ctx, d->body.body_stream);
                return true;
            }
        }
        return true;
    }

    if (d->body.body_fast_kind == 0 && !d->body.body_exposed && JS_IsNull(d->body.body_stream)) {
        out->kind = FastResponseKind::kNullBody;
        out->status = static_cast<uint16_t>(d->status);
        out->status_text = d->status_text;
        out->headers = bag;
        return true;
    }

    return true;
}

JSValue create_incoming_bodyless_request(JSContext* ctx, JSValueConst url, bool is_head,
                                         HeaderBagData* headers_bag, JSValueConst signal_state,
                                         IncomingRequestSignal** out_signal) {
    return fetch_detail::create_incoming_bodyless_request_impl(ctx, url, is_head, headers_bag,
                                                               signal_state, out_signal);
}

int inspect_fast_default_stream_for_drain(JSContext* ctx, JSValueConst stream,
                                          FastDefaultStreamDrain* out) {
    out->chunks = nullptr;
    out->count = 0;
    out->opaque = nullptr;
    fetch_detail::FastStreamData* d = fetch_detail::get_fast_stream_data(ctx, stream);
    if (d == nullptr || d->materialized || d->drained_fast || !d->closed || d->errored ||
        !d->started || d->in_start) {
        return 0;
    }
    fetch_detail::FetchContextState* st = fetch_detail::get_fetch_state(ctx);
    if (st == nullptr || !st->has_fast_stream_intrinsics) {
        return 0;
    }

    // Verify own internal stream slots have not been replaced or converted to accessors.
    JSPropertyDescriptor desc;
    int r = JS_GetOwnProperty(ctx, &desc, stream, st->atom__state);
    if (r != 1) {
        return r < 0 ? -1 : 0;
    }
    JSValueConst expected_state = d->chunks.empty() ? st->str_closed : st->str_readable;
    const bool state_ok =
        (desc.flags & JS_PROP_GETSET) == 0 && JS_IsStrictEqual(ctx, desc.value, expected_state);
    fetch_detail::free_prop_desc(ctx, desc);
    if (!state_ok) {
        return 0;
    }

    r = JS_GetOwnProperty(ctx, &desc, stream, st->atom__reader);
    if (r != 1) {
        return r < 0 ? -1 : 0;
    }
    const bool reader_ok = (desc.flags & JS_PROP_GETSET) == 0 && JS_IsUndefined(desc.value);
    fetch_detail::free_prop_desc(ctx, desc);
    if (!reader_ok) {
        return 0;
    }

    r = JS_GetOwnProperty(ctx, &desc, stream, st->atom__disturbed);
    if (r != 1) {
        return r < 0 ? -1 : 0;
    }
    const bool dist_ok = (desc.flags & JS_PROP_GETSET) == 0 && JS_IsBool(desc.value) &&
                         JS_VALUE_GET_BOOL(desc.value) == 0;
    fetch_detail::free_prop_desc(ctx, desc);
    if (!dist_ok) {
        return 0;
    }

    r = JS_GetOwnProperty(ctx, &desc, stream, st->atom__readableStreamController);
    if (r != 1) {
        return r < 0 ? -1 : 0;
    }
    const bool ctrl_ok = (desc.flags & JS_PROP_GETSET) != 0 && JS_IsObject(desc.getter) &&
                         JS_VALUE_GET_PTR(desc.getter) == JS_VALUE_GET_PTR(st->rs_fast_ctrl_getter);
    fetch_detail::free_prop_desc(ctx, desc);
    if (!ctrl_ok) {
        return 0;
    }

    out->chunks = d->chunks.empty() ? nullptr : d->chunks.data();
    out->count = d->chunks.size();
    out->opaque = d;
    return 1;
}

void complete_fast_default_stream_drain(JSContext* ctx, JSValueConst stream, void* opaque) {
    fetch_detail::FastStreamData* d = static_cast<fetch_detail::FastStreamData*>(opaque);
    fetch_detail::FetchContextState* st = fetch_detail::get_fetch_state(ctx);
    if (d == nullptr) {
        return;
    }
    d->drained_fast = true;
    for (size_t i = 0; i < d->chunks.size(); ++i) {
        JS_FreeValue(ctx, d->chunks[i]);
    }
    d->chunks.clear();
    // Break the stream <-> controller cycle so QuickJS frees both by refcount
    // immediately after the Response finishes without waiting for cycle GC.
    JS_FreeValue(ctx, d->stream_obj);
    d->stream_obj = JS_UNDEFINED;
    if (st != nullptr) {
        if (JS_SetProperty(ctx, stream, st->atom__state, JS_DupValue(ctx, st->str_closed)) < 0) {
            JS_FreeValue(ctx, JS_GetException(ctx));
        }
        if (JS_SetProperty(ctx, stream, st->atom__disturbed, JS_TRUE) < 0) {
            JS_FreeValue(ctx, JS_GetException(ctx));
        }
        if (JS_SetProperty(ctx, stream, st->atom__reader,
                           JS_DupValue(ctx, st->rs_consumed_reader)) < 0) {
            JS_FreeValue(ctx, JS_GetException(ctx));
        }
    }
}

} // namespace capsid
