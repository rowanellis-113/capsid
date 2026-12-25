#ifndef WORKERLET_FETCH_HELPERS_INTERNAL_H
#define WORKERLET_FETCH_HELPERS_INTERNAL_H

#include "worker/fetch_helpers.h"

namespace workerlet {
namespace fetch_detail {

struct RuntimeClassIds {
    JSClassID headers_id = 0;
    JSClassID headers_iter_id = 0;
    JSClassID bag_id = 0;
    JSClassID helpers_id = 0;
    JSClassID request_id = 0;
    JSClassID response_id = 0;
    JSClassID fast_stream_id = 0;
    JSClassID fast_ctrl_id = 0;
    JSClassID url_id = 0;
    JSClassID urlsp_id = 0;
    JSClassID urlsp_iter_id = 0;
};

struct FetchContextState {
    JSRuntime* rt = nullptr;

    // Binding RPC v2 HTTP tracking diagnostics (zero-binding stays 0/0/0).
    bool binding_http_tracking = false;
    uint32_t binding_req_brands = 0;
    uint32_t binding_res_brands = 0;

    // Cached JSAtoms (freed in finalizer via JS_FreeAtomRT).
    JSAtom atom_headers = JS_ATOM_NULL;
    JSAtom atom_status = JS_ATOM_NULL;
    JSAtom atom_statusText = JS_ATOM_NULL;
    JSAtom atom_webSocket = JS_ATOM_NULL;
    JSAtom atom_body = JS_ATOM_NULL;
    JSAtom atom_bodyUsed = JS_ATOM_NULL;
    JSAtom atom_url = JS_ATOM_NULL;
    JSAtom atom_method = JS_ATOM_NULL;
    JSAtom atom_credentials = JS_ATOM_NULL;
    JSAtom atom_redirect = JS_ATOM_NULL;
    JSAtom atom_mode = JS_ATOM_NULL;
    JSAtom atom_referrer = JS_ATOM_NULL;
    JSAtom atom_cache = JS_ATOM_NULL;
    JSAtom atom_keepalive = JS_ATOM_NULL;
    JSAtom atom_referrerPolicy = JS_ATOM_NULL;
    JSAtom atom_integrity = JS_ATOM_NULL;
    JSAtom atom_duplex = JS_ATOM_NULL;
    JSAtom atom_signal = JS_ATOM_NULL;
    JSAtom atom_ok = JS_ATOM_NULL;
    JSAtom atom_type = JS_ATOM_NULL;
    JSAtom atom_redirected = JS_ATOM_NULL;
    JSAtom atom_length = JS_ATOM_NULL;
    JSAtom atom_prototype = JS_ATOM_NULL;
    JSAtom atom_Symbol_iterator = JS_ATOM_NULL;
    JSAtom atom_committed = JS_ATOM_NULL;
    JSAtom atom__state = JS_ATOM_NULL;
    JSAtom atom__reader = JS_ATOM_NULL;
    JSAtom atom__storedError = JS_ATOM_NULL;
    JSAtom atom__disturbed = JS_ATOM_NULL;
    JSAtom atom__readableStreamController = JS_ATOM_NULL;
    JSAtom atom__controlledReadableStream = JS_ATOM_NULL;
    JSAtom atom__queue = JS_ATOM_NULL;
    JSAtom atom__queueTotalSize = JS_ATOM_NULL;
    JSAtom atom__started = JS_ATOM_NULL;
    JSAtom atom__closeRequested = JS_ATOM_NULL;
    JSAtom atom__pullAgain = JS_ATOM_NULL;
    JSAtom atom__pulling = JS_ATOM_NULL;
    JSAtom atom__strategySizeAlgorithm = JS_ATOM_NULL;
    JSAtom atom__strategyHWM = JS_ATOM_NULL;
    JSAtom atom__workerletFastKind = JS_ATOM_NULL;
    JSAtom atom__workerletFastData = JS_ATOM_NULL;
    JSAtom atom__workerletFastPulled = JS_ATOM_NULL;
    JSAtom atom__pullAlgorithm = JS_ATOM_NULL;
    JSAtom atom__cancelAlgorithm = JS_ATOM_NULL;
    JSAtom atom_getReader = JS_ATOM_NULL;
    JSAtom atom_locked = JS_ATOM_NULL;
    JSAtom atom_read = JS_ATOM_NULL;
    JSAtom atom_close = JS_ATOM_NULL;
    JSAtom atom_byteLength = JS_ATOM_NULL;
    JSAtom atom_start = JS_ATOM_NULL;
    JSAtom atom_pull = JS_ATOM_NULL;
    JSAtom atom_cancel = JS_ATOM_NULL;
    JSAtom atom_autoAllocateChunkSize = JS_ATOM_NULL;
    JSAtom atom_enqueue = JS_ATOM_NULL;
    JSAtom atom_error = JS_ATOM_NULL;
    JSAtom atom_desiredSize = JS_ATOM_NULL;
    JSAtom atom_done = JS_ATOM_NULL;
    JSAtom atom_value = JS_ATOM_NULL;
    JSAtom atom_size = JS_ATOM_NULL;
    JSAtom atom_highWaterMark = JS_ATOM_NULL;
    JSAtom atom_from = JS_ATOM_NULL;
    JSAtom atom_next = JS_ATOM_NULL;

    // Cached interned JS strings.
    JSValue str_empty = JS_UNDEFINED;
    JSValue str_set_cookie = JS_UNDEFINED;
    JSValue str_default = JS_UNDEFINED;
    JSValue str_error = JS_UNDEFINED;
    JSValue str_switching_protocols = JS_UNDEFINED;
    JSValue str_same_origin = JS_UNDEFINED;
    JSValue str_follow = JS_UNDEFINED;
    JSValue str_cors = JS_UNDEFINED;
    JSValue str_about_client = JS_UNDEFINED;
    JSValue str_half = JS_UNDEFINED;
    JSValue str_readable = JS_UNDEFINED;
    JSValue str_closed = JS_UNDEFINED;
    JSValue str_errored = JS_UNDEFINED;
    JSValue str_GET = JS_UNDEFINED;
    JSValue str_POST = JS_UNDEFINED;
    JSValue str_HEAD = JS_UNDEFINED;
    JSValue str_PUT = JS_UNDEFINED;
    JSValue str_DELETE = JS_UNDEFINED;
    JSValue str_OPTIONS = JS_UNDEFINED;
    JSValue str_PATCH = JS_UNDEFINED;

    // Headers runtime handles.
    JSValue headers_ctor = JS_UNDEFINED;
    JSValue headers_proto = JS_UNDEFINED;
    JSValue headers_entries_fn = JS_UNDEFINED;
    JSValue headers_iter_next_fn = JS_UNDEFINED;
    JSValue headers_iter_proto[3] = {JS_UNDEFINED, JS_UNDEFINED, JS_UNDEFINED};
    JSValue helper_init_slow = JS_UNDEFINED;
    JSValue helper_to_string = JS_UNDEFINED;
    JSValue helper_lower_non_ascii = JS_UNDEFINED;
    JSValue helper_norm_val_non_ascii = JS_UNDEFINED;
    JSValue helper_display_key = JS_UNDEFINED;
    JSValue helper_object_proto = JS_UNDEFINED;
    JSValue helper_symbol_iterator = JS_UNDEFINED;

    // Request / Response runtime handles.
    JSValue request_ctor = JS_UNDEFINED;
    JSValue request_proto = JS_UNDEFINED;
    JSValue response_ctor = JS_UNDEFINED;
    JSValue response_proto = JS_UNDEFINED;
    JSValue response_headers_getter = JS_UNDEFINED;
    JSValue response_ws_getter = JS_UNDEFINED;
    JSValue response_status_getter = JS_UNDEFINED;
    JSValue response_status_text_getter = JS_UNDEFINED;
    JSValue response_body_getter = JS_UNDEFINED;
    JSValue helper_request_ctor_slow = JS_UNDEFINED;
    JSValue helper_init_complex_body = JS_UNDEFINED;
    JSValue helper_is_ws_endpoint = JS_UNDEFINED;
    JSValue helper_set_response_ws = JS_UNDEFINED;
    JSValue helper_is_empty_fixed_body = JS_UNDEFINED;
    JSValue helper_create_signal_from_state = JS_UNDEFINED;
    JSValue helper_create_fallback_fast_stream = JS_UNDEFINED;
    JSValue helper_create_fallback_consumed_stream = JS_UNDEFINED;
    JSValue helper_convert_headers_init = JS_UNDEFINED;
    JSValue helper_fill_headers_converted = JS_UNDEFINED;

    // FastBodyStream & FastDefaultStream intrinsics (configured by configureFetchLimits).
    bool has_fast_stream_intrinsics = false;
    JSValue rs_ctor = JS_UNDEFINED;
    JSValue rs_orig_ctor = JS_UNDEFINED;
    JSValue rs_proto = JS_UNDEFINED;
    JSValue rs_get_reader = JS_UNDEFINED;
    JSValue rs_default_reader_proto = JS_UNDEFINED;
    JSValue rs_default_reader_read = JS_UNDEFINED;
    JSValue rs_default_ctrl_proto = JS_UNDEFINED;
    JSValue rs_default_ctrl_close = JS_UNDEFINED;
    JSValue rs_orig_ctrl_enqueue = JS_UNDEFINED;
    JSValue rs_orig_ctrl_close = JS_UNDEFINED;
    JSValue rs_orig_ctrl_error = JS_UNDEFINED;
    JSValue rs_orig_ctrl_desired_size_get = JS_UNDEFINED;
    JSValue rs_simple_queue_ctor = JS_UNDEFINED;
    JSValue rs_simple_queue_push = JS_UNDEFINED;
    JSValue rs_size_algo = JS_UNDEFINED;
    JSValue rs_fast_pull = JS_UNDEFINED;
    JSValue rs_fast_cancel = JS_UNDEFINED;
    JSValue rs_noop_pull = JS_UNDEFINED;
    JSValue rs_noop_cancel = JS_UNDEFINED;
    JSValue rs_finish_start_promise = JS_UNDEFINED;
    JSValue rs_fast_ctrl_getter = JS_UNDEFINED;
    JSValue rs_fast_ctrl_setter = JS_UNDEFINED;
    JSValue helper_reflect_construct = JS_UNDEFINED;
    JSValue rs_empty_queue = JS_UNDEFINED;
    JSValue rs_consumed_reader = JS_UNDEFINED;

    // URL & URLSearchParams runtime handles.
    JSValue url_ctor = JS_UNDEFINED;
    JSValue url_proto = JS_UNDEFINED;
    JSValue url_fallback_fn = JS_UNDEFINED;
    JSValue urlsp_ctor = JS_UNDEFINED;
    JSValue urlsp_proto = JS_UNDEFINED;
    JSValue urlsp_iter_proto = JS_UNDEFINED;
    JSValue urlsp_iter_next_fn = JS_UNDEFINED;
    JSValue urlsp_entries_fn = JS_UNDEFINED;
    JSValue urlsp_init_slow = JS_UNDEFINED;
};

extern const char kIllegalInvocationMessage[];
extern const JSClassDef kRequestClassDef;
extern const JSClassDef kResponseClassDef;
extern const JSClassDef kFastStreamClassDef;
extern const JSClassDef kFastCtrlClassDef;
extern const JSClassDef kUrlClassDef;
extern const JSClassDef kUrlspClassDef;
extern const JSClassDef kUrlspIterClassDef;

RuntimeClassIds ensure_runtime_classes(JSContext* ctx);
bool lookup_runtime_ids(JSRuntime* rt, RuntimeClassIds* out);
FetchContextState* ensure_fetch_state(JSContext* ctx);
FetchContextState* get_fetch_state(JSContext* ctx);

void free_prop_desc(JSContext* ctx, const JSPropertyDescriptor& desc);
HeaderBagData* get_headers_mutable(JSContext* ctx, JSValueConst val);
HeaderBagData* get_any_bag_mutable(JSContext* ctx, JSValueConst val);
bool can_fast_copy_headers(JSContext* ctx, FetchContextState* st, JSValueConst init);
JSValue wrap_bag_as_object(JSContext* ctx, HeaderBagData* bag);
JSValue wrap_bag_as_headers(JSContext* ctx, HeaderBagData* bag, JSValueConst proto);
int try_init_from_plain_record(JSContext* ctx, FetchContextState* st, HeaderBagData* bag,
                               JSValueConst init, bool bail_on_invalid = false);
JSValue build_bridge_pairs(JSContext* ctx, const HeaderBagData* bag);
JSValue headers_from_pairs_impl(JSContext* ctx, JSValueConst raw_pairs, bool canonical);

inline void replace_val(JSContext* ctx, JSValue* dst, JSValueConst next) {
    JS_FreeValue(ctx, *dst);
    *dst = JS_DupValue(ctx, next);
}

bool install_fetch_http_objects(JSContext* ctx, JSValueConst core);
JSValue js_workerlet_install_urlsp_runtime(JSContext* ctx, JSValueConst this_val, int argc,
                                           JSValueConst* argv);
JSValue js_workerlet_install_url_runtime(JSContext* ctx, JSValueConst this_val, int argc,
                                         JSValueConst* argv);

} // namespace fetch_detail
} // namespace workerlet

#endif // WORKERLET_FETCH_HELPERS_INTERNAL_H
