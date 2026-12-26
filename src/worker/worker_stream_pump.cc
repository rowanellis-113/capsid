#include "worker/worker_runtime_internal.h"

namespace workerlet {
namespace worker {

namespace {

ssize_t write_socket(int fd, const uint8_t* data, size_t size) {
#if defined(_WIN32)
    // Winsock send() takes the raw SOCKET handle, not the CRT fd.
    return workerlet::win32::send_fd(fd, data, size, 0);
#elif defined(MSG_NOSIGNAL)
    return send(fd, data, size, MSG_NOSIGNAL);
#else
    return send(fd, data, size, 0);
#endif
}

} // namespace

void WorkerRuntime::stream_pump_gc_mark(JSRuntime* rt, JSValue val, JS_MarkFunc* mark_func) {
    const JSClassID id = JS_GetClassID(val);
    StreamPumpState* pump = static_cast<StreamPumpState*>(JS_GetOpaque(val, id));
    if (!pump) {
        return;
    }
    JS_MarkValue(rt, pump->id_val, mark_func);
    JS_MarkValue(rt, pump->state_obj, mark_func);
    JS_MarkValue(rt, pump->reader, mark_func);
    JS_MarkValue(rt, pump->read_fn, mark_func);
    JS_MarkValue(rt, pump->on_chunk, mark_func);
    JS_MarkValue(rt, pump->on_drain, mark_func);
    JS_MarkValue(rt, pump->on_error, mark_func);
}

void WorkerRuntime::stream_pump_finalizer(JSRuntime* rt, JSValue val) {
    const JSClassID id = JS_GetClassID(val);
    StreamPumpState* pump = static_cast<StreamPumpState*>(JS_GetOpaque(val, id));
    if (!pump) {
        return;
    }
    JS_FreeValueRT(rt, pump->id_val);
    JS_FreeValueRT(rt, pump->state_obj);
    JS_FreeValueRT(rt, pump->reader);
    JS_FreeValueRT(rt, pump->read_fn);
    JS_FreeValueRT(rt, pump->on_chunk);
    JS_FreeValueRT(rt, pump->on_drain);
    JS_FreeValueRT(rt, pump->on_error);
    delete pump;
    JS_SetOpaque(val, nullptr);
}

void WorkerRuntime::release_stream_pump_fields(JSContext* ctx, StreamPumpState* pump) {
    if (!pump) {
        return;
    }
    pump->finished = true;
    JS_FreeValue(ctx, pump->id_val);
    JS_FreeValue(ctx, pump->state_obj);
    JS_FreeValue(ctx, pump->reader);
    JS_FreeValue(ctx, pump->read_fn);
    JS_FreeValue(ctx, pump->on_chunk);
    JS_FreeValue(ctx, pump->on_drain);
    JS_FreeValue(ctx, pump->on_error);
    pump->id_val = JS_UNDEFINED;
    pump->state_obj = JS_UNDEFINED;
    pump->reader = JS_UNDEFINED;
    pump->read_fn = JS_UNDEFINED;
    pump->on_chunk = JS_UNDEFINED;
    pump->on_drain = JS_UNDEFINED;
    pump->on_error = JS_UNDEFINED;
}

bool WorkerRuntime::ensure_stream_pump_class(JSContext* ctx) {
    if (stream_pump_class_id_ != 0) {
        return true;
    }
    JSRuntime* rt = JS_GetRuntime(ctx);
    JS_NewClassID(rt, &stream_pump_class_id_);
    JSClassDef def;
    std::memset(&def, 0, sizeof(def));
    def.class_name = "RuntimeStreamPump";
    def.finalizer = stream_pump_finalizer;
    def.gc_mark = stream_pump_gc_mark;
    return JS_NewClass(rt, stream_pump_class_id_, &def) >= 0;
}

// Returns 1 if `val` can be synchronously unwrapped as an untampered
// fulfilled intrinsic Promise (matching the original JS classifier), 0 if
// it must be awaited through intrinsic_promise_then_, or -1 if reading a
// Promise.prototype.then accessor or Proxy trap threw a JS exception.
int WorkerRuntime::classify_fulfilled_read_promise(JSContext* ctx, JSValueConst val) {
    if (!g_worker || !JS_IsObject(val) || JS_IsFunction(ctx, val) ||
        !JS_IsObject(g_worker->intrinsic_promise_proto_) ||
        !JS_IsFunction(ctx, g_worker->intrinsic_promise_then_)) {
        return 0;
    }
    JSPropertyDescriptor then_desc;
    const int own_then = JS_GetOwnProperty(ctx, &then_desc, g_worker->intrinsic_promise_proto_,
                                           g_worker->atom_then_);
    if (own_then < 0) {
        return -1;
    }
    bool proto_then_ok = false;
    if (own_then == 1 && (then_desc.flags & JS_PROP_GETSET) == 0) {
        proto_then_ok =
            JS_IsObject(then_desc.value) && JS_VALUE_GET_PTR(then_desc.value) ==
                                                JS_VALUE_GET_PTR(g_worker->intrinsic_promise_then_);
        JS_FreeValue(ctx, then_desc.value);
        JS_FreeValue(ctx, then_desc.getter);
        JS_FreeValue(ctx, then_desc.setter);
        if (!proto_then_ok) {
            return 0;
        }
        if (!JS_IsProxy(val) && JS_PromiseState(ctx, val) != JS_PROMISE_FULFILLED) {
            return 0;
        }
    } else {
        if (own_then == 1) {
            JS_FreeValue(ctx, then_desc.value);
            JS_FreeValue(ctx, then_desc.getter);
            JS_FreeValue(ctx, then_desc.setter);
        }
        JSValue cur_then =
            JS_GetProperty(ctx, g_worker->intrinsic_promise_proto_, g_worker->atom_then_);
        if (JS_IsException(cur_then)) {
            return -1;
        }
        proto_then_ok =
            JS_IsObject(cur_then) &&
            JS_VALUE_GET_PTR(cur_then) == JS_VALUE_GET_PTR(g_worker->intrinsic_promise_then_);
        JS_FreeValue(ctx, cur_then);
        if (!proto_then_ok) {
            return 0;
        }
    }
    JSValue proto = JS_GetPrototype(ctx, val);
    if (JS_IsException(proto)) {
        return -1;
    }
    const bool proto_ok =
        JS_IsObject(proto) &&
        JS_VALUE_GET_PTR(proto) == JS_VALUE_GET_PTR(g_worker->intrinsic_promise_proto_);
    JS_FreeValue(ctx, proto);
    if (!proto_ok) {
        return 0;
    }
    const int has_own_then = JS_GetOwnProperty(ctx, NULL, val, g_worker->atom_then_);
    if (has_own_then < 0) {
        return -1;
    }
    if (has_own_then != 0) {
        return 0;
    }
    return JS_PromiseState(ctx, val) == JS_PROMISE_FULFILLED ? 1 : 0;
}

// Both response paths must observe overridden methods, including prototype getters.
// Return 1 for native reads, 0 for dynamic lookup and -1 for a JS exception.
int WorkerRuntime::can_use_native_stream_reader(JSContext* ctx, JSValueConst body) {
    if (!g_worker || !JS_IsFunction(ctx, g_worker->native_stream_get_reader_) ||
        !JS_IsFunction(ctx, g_worker->native_stream_read_) ||
        !JS_IsObject(g_worker->readable_stream_proto_) ||
        !JS_IsObject(g_worker->default_reader_proto_)) {
        return 0;
    }
    if (g_worker->fetch_channel_stream_flag_ != nullptr &&
        g_worker->fetch_channel_stream_flag_[0] != 0 &&
        JS_IsFunction(ctx, g_worker->is_fetch_channel_stream_)) {
        JSValue arg = body;
        JSValue is_fc = JS_Call(ctx, g_worker->is_fetch_channel_stream_, JS_UNDEFINED, 1, &arg);
        if (JS_IsException(is_fc)) {
            return -1;
        }
        const bool fetch_channel = JS_ToBool(ctx, is_fc) > 0;
        JS_FreeValue(ctx, is_fc);
        if (fetch_channel) {
            return 0;
        }
    }
    JSValue proto = JS_GetPrototype(ctx, body);
    if (JS_IsException(proto)) {
        return -1;
    }
    const bool proto_ok =
        JS_IsObject(proto) &&
        JS_VALUE_GET_PTR(proto) == JS_VALUE_GET_PTR(g_worker->readable_stream_proto_);
    JS_FreeValue(ctx, proto);
    if (!proto_ok) {
        return 0;
    }
    const int has_own_get_reader = JS_GetOwnProperty(ctx, NULL, body, g_worker->atom_get_reader_);
    if (has_own_get_reader < 0) {
        return -1;
    }
    if (has_own_get_reader != 0) {
        return 0;
    }
    const auto matches = [ctx](JSValueConst proto, JSAtom key, JSValueConst expected) {
        JSValue current = JS_GetProperty(ctx, proto, key);
        if (JS_IsException(current)) {
            return -1;
        }
        const bool same = JS_IsObject(current) && JS_IsStrictEqual(ctx, current, expected);
        JS_FreeValue(ctx, current);
        return same ? 1 : 0;
    };
    const int get_reader = matches(g_worker->readable_stream_proto_, g_worker->atom_get_reader_,
                                   g_worker->wrapped_stream_get_reader_);
    return get_reader == 1 ? matches(g_worker->default_reader_proto_, g_worker->atom_read_,
                                     g_worker->wrapped_reader_read_)
                           : get_reader;
}

bool WorkerRuntime::stream_pump_is_cancelled(JSContext* ctx, uint64_t id, JSValueConst state_obj) {
    if (!JS_IsObject(state_obj)) {
        ResponseMap::iterator it = g_worker->responses_.find(id);
        return it == g_worker->responses_.end() || it->second.cancelled;
    }
    JSValue cancelled_val = JS_GetProperty(ctx, state_obj, g_worker->atom_cancelled_);
    if (JS_IsException(cancelled_val)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        return true;
    }
    const bool cancelled = JS_ToBool(ctx, cancelled_val) > 0;
    JS_FreeValue(ctx, cancelled_val);
    return cancelled;
}

void WorkerRuntime::stream_pump_clear_reader(JSContext* ctx, JSValueConst state_obj,
                                             JSValueConst reader) {
    if (!JS_IsObject(state_obj)) {
        return;
    }
    JSValue cur = JS_GetProperty(ctx, state_obj, g_worker->atom_response_reader_);
    if (JS_IsException(cur)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        return;
    }
    const bool same = JS_IsObject(cur) && JS_IsObject(reader) &&
                      JS_VALUE_GET_PTR(cur) == JS_VALUE_GET_PTR(reader);
    JS_FreeValue(ctx, cur);
    if (same) {
        if (JS_SetProperty(ctx, state_obj, g_worker->atom_response_reader_, JS_NULL) < 0) {
            JS_FreeValue(ctx, JS_GetException(ctx));
        }
    }
}

void WorkerRuntime::stream_pump_fail(JSContext* ctx, uint64_t id, JSValueConst id_val,
                                     JSValueConst state_obj, JSValueConst reader, JSValue err_owned,
                                     StreamPumpState* pump) {
    stream_pump_clear_reader(ctx, state_obj, reader);
    const bool already_cancelled = stream_pump_is_cancelled(ctx, id, state_obj);
    JSValue id_copy = JS_DupValue(ctx, id_val);
    if (pump) {
        release_stream_pump_fields(ctx, pump);
    }
    if (!already_cancelled) {
        call_fail_fast_request(ctx, id_copy, err_owned);
    } else {
        JS_FreeValue(ctx, err_owned);
    }
    JS_FreeValue(ctx, id_copy);
}

void WorkerRuntime::stream_pump_finish(JSContext* ctx, uint64_t id, JSValueConst id_val,
                                       JSValueConst state_obj, JSValueConst reader,
                                       StreamPumpState* pump) {
    stream_pump_clear_reader(ctx, state_obj, reader);
    const bool cancelled = stream_pump_is_cancelled(ctx, id, state_obj);
    bool need_js_settle = JS_IsObject(state_obj);
    JSValue id_copy = JS_DupValue(ctx, id_val);
    if (!cancelled) {
        if (!g_worker->require_active_request(ctx, id, true, false, "js_response_end")) {
            JSValue err = JS_GetException(ctx);
            if (pump) {
                release_stream_pump_fields(ctx, pump);
            }
            call_fail_fast_request(ctx, id_copy, err);
            JS_FreeValue(ctx, id_copy);
            return;
        }
        ResponseMap::iterator resp_it = g_worker->responses_.find(id);
        if (resp_it != g_worker->responses_.end()) {
            need_js_settle = need_js_settle || resp_it->second.has_js_state;
            TerminalPending terminal;
            terminal.kind = TerminalPending::Kind::kResponseEnd;
            terminal.error_flags = 0;
            g_worker->queue_terminal_or_defer(id, terminal);
            if (!g_worker->settle_request(id)) {
                (void)JS_ThrowInternalError(ctx, "cannot settle unknown request");
                JSValue err = JS_GetException(ctx);
                if (pump) {
                    release_stream_pump_fields(ctx, pump);
                }
                call_fail_fast_request(ctx, id_copy, err);
                JS_FreeValue(ctx, id_copy);
                return;
            }
        }
    }
    if (pump) {
        release_stream_pump_fields(ctx, pump);
    }
    if (need_js_settle) {
        invoke_bridge_void(ctx, g_worker->settle_js_request_, 1, &id_copy);
    }
    JS_FreeValue(ctx, id_copy);
}

JSValue WorkerRuntime::js_stream_pump_on_chunk(JSContext* ctx, JSValueConst, int argc,
                                               JSValueConst* argv, int, JSValue* func_data) {
    if (!g_worker || g_worker->shutting_down_ || g_worker->stream_pump_class_id_ == 0) {
        return JS_UNDEFINED;
    }
    JSValue pump_obj = JS_DupValue(ctx, func_data[0]);
    StreamPumpState* pump =
        static_cast<StreamPumpState*>(JS_GetOpaque(pump_obj, g_worker->stream_pump_class_id_));
    if (!pump || pump->finished) {
        JS_FreeValue(ctx, pump_obj);
        return JS_UNDEFINED;
    }
    JSValueConst result = argc > 0 ? argv[0] : JS_UNDEFINED;
    if (stream_pump_handle_result(ctx, pump->request_id, pump->id_val, &pump->state_obj,
                                  pump->reader, pump->read_fn, result, &pump_obj, &pump)) {
        stream_pump_drain(ctx, pump->request_id, pump->id_val, &pump->state_obj, pump->reader,
                          pump->read_fn, &pump_obj, &pump);
    }
    JS_FreeValue(ctx, pump_obj);
    return JS_UNDEFINED;
}

JSValue WorkerRuntime::js_stream_pump_on_drain(JSContext* ctx, JSValueConst, int, JSValueConst*,
                                               int, JSValue* func_data) {
    if (!g_worker || g_worker->shutting_down_ || g_worker->stream_pump_class_id_ == 0) {
        return JS_UNDEFINED;
    }
    JSValue pump_obj = JS_DupValue(ctx, func_data[0]);
    StreamPumpState* pump =
        static_cast<StreamPumpState*>(JS_GetOpaque(pump_obj, g_worker->stream_pump_class_id_));
    if (!pump || pump->finished) {
        JS_FreeValue(ctx, pump_obj);
        return JS_UNDEFINED;
    }
    stream_pump_drain(ctx, pump->request_id, pump->id_val, &pump->state_obj, pump->reader,
                      pump->read_fn, &pump_obj, &pump);
    JS_FreeValue(ctx, pump_obj);
    return JS_UNDEFINED;
}

JSValue WorkerRuntime::js_stream_pump_on_error(JSContext* ctx, JSValueConst, int argc,
                                               JSValueConst* argv, int, JSValue* func_data) {
    if (!g_worker || g_worker->shutting_down_ || g_worker->stream_pump_class_id_ == 0) {
        return JS_UNDEFINED;
    }
    JSValue pump_obj = JS_DupValue(ctx, func_data[0]);
    StreamPumpState* pump =
        static_cast<StreamPumpState*>(JS_GetOpaque(pump_obj, g_worker->stream_pump_class_id_));
    if (!pump || pump->finished) {
        JS_FreeValue(ctx, pump_obj);
        return JS_UNDEFINED;
    }
    JSValue err = argc > 0 ? JS_DupValue(ctx, argv[0]) : JS_UNDEFINED;
    stream_pump_fail(ctx, pump->request_id, pump->id_val, pump->state_obj, pump->reader, err, pump);
    JS_FreeValue(ctx, pump_obj);
    return JS_UNDEFINED;
}

bool WorkerRuntime::stream_pump_ensure_handle(JSContext* ctx, uint64_t id, JSValueConst id_val,
                                              JSValue* state_obj_inout, JSValueConst reader,
                                              JSValueConst read_fn, JSValue* pump_obj_inout,
                                              StreamPumpState** pump_inout) {
    if (*pump_inout != nullptr) {
        return true;
    }
    if (JS_IsUndefined(*state_obj_inout)) {
        if (!JS_IsFunction(ctx, g_worker->attach_stream_reader_)) {
            JS_ThrowInternalError(ctx, "stream reader bridge unavailable");
            return false;
        }
        JSValue args[2] = {id_val, reader};
        JSValue attached = JS_Call(ctx, g_worker->attach_stream_reader_, JS_UNDEFINED, 2, args);
        if (JS_IsException(attached)) {
            return false;
        }
        *state_obj_inout = attached;
    } else if (JS_IsObject(*state_obj_inout)) {
        if (JS_SetProperty(ctx, *state_obj_inout, g_worker->atom_response_reader_,
                           JS_DupValue(ctx, reader)) < 0) {
            return false;
        }
    }
    if (!g_worker->ensure_stream_pump_class(ctx)) {
        return false;
    }
    JSValue obj = JS_NewObjectClass(ctx, g_worker->stream_pump_class_id_);
    if (JS_IsException(obj)) {
        return false;
    }
    StreamPumpState* pump = new StreamPumpState();
    pump->request_id = id;
    pump->id_val = JS_DupValue(ctx, id_val);
    pump->state_obj = JS_DupValue(ctx, *state_obj_inout);
    pump->reader = JS_DupValue(ctx, reader);
    pump->read_fn = JS_DupValue(ctx, read_fn);
    JS_SetOpaque(obj, pump);

    JSValue data = obj;
    pump->on_chunk = JS_NewCFunctionData(ctx, js_stream_pump_on_chunk, 1, 0, 1, &data);
    pump->on_drain = JS_NewCFunctionData(ctx, js_stream_pump_on_drain, 0, 0, 1, &data);
    pump->on_error = JS_NewCFunctionData(ctx, js_stream_pump_on_error, 1, 0, 1, &data);
    if (JS_IsException(pump->on_chunk) || JS_IsException(pump->on_drain) ||
        JS_IsException(pump->on_error)) {
        release_stream_pump_fields(ctx, pump);
        JS_FreeValue(ctx, obj);
        return false;
    }
    *pump_obj_inout = obj;
    *pump_inout = pump;
    return true;
}

bool WorkerRuntime::stream_pump_handle_result(JSContext* ctx, uint64_t id, JSValueConst id_val,
                                              JSValue* state_obj_inout, JSValueConst reader,
                                              JSValueConst read_fn, JSValueConst result_val,
                                              JSValue* pump_obj_inout,
                                              StreamPumpState** pump_inout) {
    JSValue done_val = JS_GetProperty(ctx, result_val, g_worker->atom_done_);
    if (JS_IsException(done_val)) {
        stream_pump_fail(ctx, id, id_val, *state_obj_inout, reader, JS_GetException(ctx),
                         *pump_inout);
        return false;
    }
    const int done_flag = JS_ToBool(ctx, done_val);
    JS_FreeValue(ctx, done_val);
    if (done_flag < 0) {
        stream_pump_fail(ctx, id, id_val, *state_obj_inout, reader, JS_GetException(ctx),
                         *pump_inout);
        return false;
    }
    if (done_flag != 0 || stream_pump_is_cancelled(ctx, id, *state_obj_inout)) {
        stream_pump_finish(ctx, id, id_val, *state_obj_inout, reader, *pump_inout);
        return false;
    }
    JSValue chunk_val = JS_GetProperty(ctx, result_val, g_worker->atom_value_);
    if (JS_IsException(chunk_val)) {
        stream_pump_fail(ctx, id, id_val, *state_obj_inout, reader, JS_GetException(ctx),
                         *pump_inout);
        return false;
    }
    if (!g_worker->require_active_request(ctx, id, true, false, "js_response_write")) {
        JS_FreeValue(ctx, chunk_val);
        stream_pump_fail(ctx, id, id_val, *state_obj_inout, reader, JS_GetException(ctx),
                         *pump_inout);
        return false;
    }
    ResponseMap::iterator resp_it = g_worker->responses_.find(id);
    if (resp_it == g_worker->responses_.end()) {
        JS_FreeValue(ctx, chunk_val);
        return true;
    }
    size_t size = 0;
    uint8_t* bytes = JS_GetUint8Array(ctx, &size, chunk_val);
    if (!bytes) {
        JS_FreeValue(ctx, chunk_val);
        stream_pump_fail(ctx, id, id_val, *state_obj_inout, reader, JS_GetException(ctx),
                         *pump_inout);
        return false;
    }
    if (size == 0) {
        JS_FreeValue(ctx, chunk_val);
        return true;
    }
    JSValue pending = finish_response_write(ctx, id, &resp_it->second, bytes, size);
    JS_FreeValue(ctx, chunk_val);
    if (JS_IsException(pending)) {
        stream_pump_fail(ctx, id, id_val, *state_obj_inout, reader, JS_GetException(ctx),
                         *pump_inout);
        return false;
    }
    if (JS_IsUndefined(pending)) {
        return true;
    }
    if (!stream_pump_ensure_handle(ctx, id, id_val, state_obj_inout, reader, read_fn,
                                   pump_obj_inout, pump_inout)) {
        JS_FreeValue(ctx, pending);
        stream_pump_fail(ctx, id, id_val, *state_obj_inout, reader, JS_GetException(ctx),
                         *pump_inout);
        return false;
    }
    JSValue handlers[2] = {(*pump_inout)->on_drain, (*pump_inout)->on_error};
    JSValue derived = JS_Call(ctx, g_worker->intrinsic_promise_then_, pending, 2, handlers);
    JS_FreeValue(ctx, pending);
    if (JS_IsException(derived)) {
        stream_pump_fail(ctx, id, id_val, *state_obj_inout, reader, JS_GetException(ctx),
                         *pump_inout);
        return false;
    }
    JS_FreeValue(ctx, derived);
    return false;
}

void WorkerRuntime::stream_pump_drain(JSContext* ctx, uint64_t id, JSValueConst id_val,
                                      JSValue* state_obj_inout, JSValueConst reader,
                                      JSValueConst read_fn, JSValue* pump_obj_inout,
                                      StreamPumpState** pump_inout) {
    while (true) {
        if (!g_worker || g_worker->shutting_down_) {
            if (*pump_inout) {
                release_stream_pump_fields(ctx, *pump_inout);
            }
            return;
        }
        if (stream_pump_is_cancelled(ctx, id, *state_obj_inout)) {
            stream_pump_finish(ctx, id, id_val, *state_obj_inout, reader, *pump_inout);
            return;
        }
        JSValue read_promise = JS_UNDEFINED;
        if (JS_IsFunction(ctx, read_fn)) {
            read_promise = JS_Call(ctx, read_fn, reader, 0, NULL);
        } else {
            JSValue dyn_read = JS_GetProperty(ctx, reader, g_worker->atom_read_);
            if (JS_IsException(dyn_read)) {
                stream_pump_fail(ctx, id, id_val, *state_obj_inout, reader, JS_GetException(ctx),
                                 *pump_inout);
                return;
            }
            read_promise = JS_Call(ctx, dyn_read, reader, 0, NULL);
            JS_FreeValue(ctx, dyn_read);
        }
        if (JS_IsException(read_promise)) {
            stream_pump_fail(ctx, id, id_val, *state_obj_inout, reader, JS_GetException(ctx),
                             *pump_inout);
            return;
        }
        const int sync_kind = classify_fulfilled_read_promise(ctx, read_promise);
        if (sync_kind < 0) {
            JS_FreeValue(ctx, read_promise);
            stream_pump_fail(ctx, id, id_val, *state_obj_inout, reader, JS_GetException(ctx),
                             *pump_inout);
            return;
        }
        if (sync_kind == 1) {
            JSValue sync_result = JS_PromiseResult(ctx, read_promise);
            JS_FreeValue(ctx, read_promise);
            const bool keep_going =
                stream_pump_handle_result(ctx, id, id_val, state_obj_inout, reader, read_fn,
                                          sync_result, pump_obj_inout, pump_inout);
            JS_FreeValue(ctx, sync_result);
            if (!keep_going) {
                return;
            }
            continue;
        }
        if (!stream_pump_ensure_handle(ctx, id, id_val, state_obj_inout, reader, read_fn,
                                       pump_obj_inout, pump_inout)) {
            JS_FreeValue(ctx, read_promise);
            stream_pump_fail(ctx, id, id_val, *state_obj_inout, reader, JS_GetException(ctx),
                             *pump_inout);
            return;
        }
        JSValue handlers[2] = {(*pump_inout)->on_chunk, (*pump_inout)->on_error};
        JSValue derived =
            JS_Call(ctx, g_worker->intrinsic_promise_then_, read_promise, 2, handlers);
        JS_FreeValue(ctx, read_promise);
        if (JS_IsException(derived)) {
            stream_pump_fail(ctx, id, id_val, *state_obj_inout, reader, JS_GetException(ctx),
                             *pump_inout);
            return;
        }
        JS_FreeValue(ctx, derived);
        return;
    }
}

JSValue WorkerRuntime::acquire_stream_reader(JSContext* ctx, JSValueConst body, bool use_native) {
    return use_native ? JS_Call(ctx, g_worker->native_stream_get_reader_, body, 0, nullptr)
                      : JS_Invoke(ctx, body, g_worker->atom_get_reader_, 0, nullptr);
}

void WorkerRuntime::start_stream_pump(JSContext* ctx, uint64_t id, JSValueConst id_val,
                                      JSValueConst state, JSValueConst reader, bool use_native) {
    JSValue local_state = JS_DupValue(ctx, state);
    JSValue pump_obj = JS_UNDEFINED;
    StreamPumpState* pump = nullptr;
    JSValueConst read_fn = use_native ? g_worker->native_stream_read_ : JS_NULL;
    stream_pump_drain(ctx, id, id_val, &local_state, reader, read_fn, &pump_obj, &pump);
    JS_FreeValue(ctx, pump_obj);
    JS_FreeValue(ctx, local_state);
}

JSValue WorkerRuntime::js_pump_stream_response(JSContext* ctx, JSValueConst, int argc,
                                               JSValueConst* argv) {
    uint64_t id = 0;
    if (!g_worker || argc < 3 || JS_ToBigUint64(ctx, &id, argv[0]) || id == 0 ||
        !JS_IsObject(argv[1]) || !JS_IsObject(argv[2])) {
        return JS_EXCEPTION;
    }
    const int use_native = can_use_native_stream_reader(ctx, argv[2]);
    if (use_native < 0) {
        return JS_EXCEPTION;
    }
    JSValue reader = acquire_stream_reader(ctx, argv[2], use_native > 0);
    if (JS_IsException(reader)) {
        return JS_EXCEPTION;
    }
    if (!JS_IsObject(reader)) {
        JS_FreeValue(ctx, reader);
        return JS_ThrowTypeError(ctx, "ReadableStream.getReader() must return an object");
    }
    // The JS response path already has request state when the first read runs.
    if (JS_SetProperty(ctx, argv[1], g_worker->atom_response_reader_, JS_DupValue(ctx, reader)) <
        0) {
        JS_FreeValue(ctx, reader);
        return JS_EXCEPTION;
    }
    start_stream_pump(ctx, id, argv[0], argv[1], reader, use_native > 0);
    JS_FreeValue(ctx, reader);
    return JS_UNDEFINED;
}

JSValue WorkerRuntime::js_request_credit(JSContext* ctx, JSValueConst, int argc,
                                         JSValueConst* argv) {
    uint64_t id = 0;
    uint32_t credit = 0;
    if (!g_worker || argc < 2 || JS_ToBigUint64(ctx, &id, argv[0]) ||
        JS_ToUint32(ctx, &credit, argv[1]) || id == 0 || credit == 0) {
        return JS_EXCEPTION;
    }
    if (!g_worker->require_active_request(ctx, id, true, false, "js_request_credit")) {
        return JS_EXCEPTION;
    }
    ResponseMap::iterator state = g_worker->responses_.find(id);
    if (state == g_worker->responses_.end() ||
        state->second.request_credit > g_worker->config_.initial_window ||
        credit > g_worker->config_.initial_window - state->second.request_credit) {
        return JS_ThrowRangeError(ctx, "invalid request credit update");
    }
    state->second.request_credit += credit;
    g_worker->send_window_update(id, credit);
    return JS_UNDEFINED;
}

bool WorkerRuntime::encode_response_head_from_bag(JSContext* ctx, uint64_t id, uint32_t status,
                                                  JSValueConst status_text_value,
                                                  const workerlet::HeaderBagData* bag,
                                                  bool reserve_fixed_slot,
                                                  workerlet::protocol::Frame* frame) {
    if (!frame || !bag) {
        return false;
    }
    frame->type = workerlet::protocol::kResponseHead;
    frame->flags = 0;
    frame->request_id = id;
    frame->payload.clear();
    const size_t base_max = g_worker->config_.max_header_bytes;
    const size_t max_bytes =
        reserve_fixed_slot && base_max <= std::numeric_limits<size_t>::max() - sizeof(uint32_t)
            ? base_max + sizeof(uint32_t)
            : base_max;
    const size_t fixed_prefix = sizeof(uint16_t) + (reserve_fixed_slot ? sizeof(uint32_t) : 0);
    if (fixed_prefix > max_bytes) {
        return false;
    }
    size_t status_len = 0;
    const char* status_text = JS_ToCStringLen(ctx, &status_len, status_text_value);
    if (!status_text) {
        return false;
    }
    const size_t wire_count = bag->wire_count();
    if (status_len > std::numeric_limits<uint16_t>::max() ||
        wire_count > std::numeric_limits<uint16_t>::max() ||
        status_len + sizeof(uint16_t) + sizeof(uint16_t) > max_bytes - fixed_prefix) {
        JS_FreeCString(ctx, status_text);
        return false;
    }
    size_t total_size = fixed_prefix + sizeof(uint16_t) + status_len + sizeof(uint16_t);
    const size_t overhead = sizeof(uint16_t) + sizeof(uint32_t);
    for (size_t i = 0; i < bag->entries.size(); ++i) {
        const workerlet::HeaderBagData::Entry& e = bag->entries[i];
        const workerlet::HeaderSlice key = bag->key_view(e);
        if (key == "set-cookie") {
            continue;
        }
        const workerlet::HeaderSlice val = bag->val_view(e);
        if (key.size() > std::numeric_limits<uint16_t>::max() ||
            val.size() > std::numeric_limits<uint32_t>::max() ||
            key.size() > max_bytes - total_size || overhead > max_bytes - total_size - key.size() ||
            val.size() > max_bytes - total_size - key.size() - overhead) {
            JS_FreeCString(ctx, status_text);
            return false;
        }
        total_size += overhead + key.size() + val.size();
    }
    static const size_t kSetCookieLen = 10;
    for (size_t c = 0; c < bag->cookies.size(); ++c) {
        const std::string& cookie = bag->cookies[c];
        if (cookie.size() > std::numeric_limits<uint32_t>::max() ||
            kSetCookieLen > max_bytes - total_size ||
            overhead > max_bytes - total_size - kSetCookieLen ||
            cookie.size() > max_bytes - total_size - kSetCookieLen - overhead) {
            JS_FreeCString(ctx, status_text);
            return false;
        }
        total_size += overhead + kSetCookieLen + cookie.size();
    }
    frame->payload.resize(total_size);
    uint8_t* dst = frame->payload.data();
    workerlet::protocol::store_u16(dst, static_cast<uint16_t>(status));
    dst += sizeof(uint16_t);
    if (reserve_fixed_slot) {
        workerlet::protocol::store_u32(dst, 0);
        dst += sizeof(uint32_t);
    }
    workerlet::protocol::store_u16(dst, static_cast<uint16_t>(status_len));
    dst += sizeof(uint16_t);
    if (status_len != 0) {
        std::memcpy(dst, status_text, status_len);
        dst += status_len;
    }
    JS_FreeCString(ctx, status_text);
    workerlet::protocol::store_u16(dst, static_cast<uint16_t>(wire_count));
    dst += sizeof(uint16_t);
    for (size_t i = 0; i < bag->entries.size(); ++i) {
        const workerlet::HeaderBagData::Entry& e = bag->entries[i];
        const workerlet::HeaderSlice key = bag->key_view(e);
        if (key == "set-cookie") {
            continue;
        }
        const workerlet::HeaderSlice val = bag->val_view(e);
        workerlet::protocol::store_u16(dst, static_cast<uint16_t>(key.size()));
        dst += sizeof(uint16_t);
        if (key.size() != 0) {
            std::memcpy(dst, key.data(), key.size());
            dst += key.size();
        }
        workerlet::protocol::store_u32(dst, static_cast<uint32_t>(val.size()));
        dst += sizeof(uint32_t);
        if (val.size() != 0) {
            std::memcpy(dst, val.data(), val.size());
            dst += val.size();
        }
    }
    for (size_t c = 0; c < bag->cookies.size(); ++c) {
        const std::string& cookie = bag->cookies[c];
        workerlet::protocol::store_u16(dst, static_cast<uint16_t>(kSetCookieLen));
        dst += sizeof(uint16_t);
        std::memcpy(dst, "set-cookie", kSetCookieLen);
        dst += kSetCookieLen;
        workerlet::protocol::store_u32(dst, static_cast<uint32_t>(cookie.size()));
        dst += sizeof(uint32_t);
        if (!cookie.empty()) {
            std::memcpy(dst, cookie.data(), cookie.size());
            dst += cookie.size();
        }
    }
    return true;
}

// Encodes ResponseHead from either flat [k0, v0, ...] arrays (HTTP hot path)
// or nested [[k, v], ...] pair arrays (101 upgrades) into `frame`.
bool WorkerRuntime::encode_response_head(JSContext* ctx, uint64_t id, uint32_t status,
                                         JSValueConst status_text_value, JSValueConst headers_value,
                                         bool flat_headers, bool reserve_fixed_slot,
                                         workerlet::protocol::Frame* frame) {
    if (!frame) {
        return false;
    }
    if (const workerlet::HeaderBagData* bag = workerlet::get_header_bag(ctx, headers_value)) {
        return encode_response_head_from_bag(ctx, id, status, status_text_value, bag,
                                             reserve_fixed_slot, frame);
    }
    frame->type = workerlet::protocol::kResponseHead;
    frame->flags = 0;
    frame->request_id = id;
    frame->payload.clear();
    const size_t base_max = g_worker->config_.max_header_bytes;
    const size_t max_bytes =
        reserve_fixed_slot && base_max <= std::numeric_limits<size_t>::max() - sizeof(uint32_t)
            ? base_max + sizeof(uint32_t)
            : base_max;
    workerlet::protocol::append_u16(&frame->payload, static_cast<uint16_t>(status));
    if (reserve_fixed_slot) {
        frame->payload.resize(frame->payload.size() + sizeof(uint32_t), 0);
    }
    if (frame->payload.size() > max_bytes) {
        return false;
    }
    size_t status_len = 0;
    const char* status_text = JS_ToCStringLen(ctx, &status_len, status_text_value);
    if (!status_text) {
        return false;
    }
    if (status_len > std::numeric_limits<uint16_t>::max() ||
        status_len + sizeof(uint16_t) > max_bytes - frame->payload.size()) {
        JS_FreeCString(ctx, status_text);
        return false;
    }
    append_string16(&frame->payload, reinterpret_cast<const uint8_t*>(status_text), status_len);
    JS_FreeCString(ctx, status_text);

    uint32_t raw_len = 0;
    JSValue length_value = JS_GetPropertyStr(ctx, headers_value, "length");
    if (JS_ToUint32(ctx, &raw_len, length_value)) {
        JS_FreeValue(ctx, length_value);
        return false;
    }
    JS_FreeValue(ctx, length_value);
    if (flat_headers && (raw_len & 1u) != 0) {
        return false;
    }
    const uint32_t count = flat_headers ? (raw_len >> 1) : raw_len;
    if (count > std::numeric_limits<uint16_t>::max() ||
        sizeof(uint16_t) > max_bytes - frame->payload.size()) {
        return false;
    }
    workerlet::protocol::append_u16(&frame->payload, static_cast<uint16_t>(count));
    const size_t overhead = sizeof(uint16_t) + sizeof(uint32_t);
    const uint32_t step = flat_headers ? 2u : 1u;
    for (uint32_t i = 0; i < raw_len; i += step) {
        JSValue name_value;
        JSValue value_value;
        if (flat_headers) {
            name_value = JS_GetPropertyUint32(ctx, headers_value, i);
            value_value = JS_GetPropertyUint32(ctx, headers_value, i + 1);
        } else {
            JSValue pair = JS_GetPropertyUint32(ctx, headers_value, i);
            name_value = JS_GetPropertyUint32(ctx, pair, 0);
            value_value = JS_GetPropertyUint32(ctx, pair, 1);
            JS_FreeValue(ctx, pair);
        }
        size_t name_len = 0;
        const char* name = JS_ToCStringLen(ctx, &name_len, name_value);
        size_t value_len = 0;
        const char* value = name ? JS_ToCStringLen(ctx, &value_len, value_value) : NULL;
        JS_FreeValue(ctx, value_value);
        JS_FreeValue(ctx, name_value);
        if (!name || !value || name_len > std::numeric_limits<uint16_t>::max() ||
            value_len > std::numeric_limits<uint32_t>::max() || frame->payload.size() > max_bytes ||
            name_len > max_bytes - frame->payload.size() ||
            overhead > max_bytes - frame->payload.size() - name_len ||
            value_len > max_bytes - frame->payload.size() - name_len - overhead) {
            if (value)
                JS_FreeCString(ctx, value);
            if (name)
                JS_FreeCString(ctx, name);
            return false;
        }
        append_string16(&frame->payload, reinterpret_cast<const uint8_t*>(name), name_len);
        append_string32(&frame->payload, reinterpret_cast<const uint8_t*>(value), value_len);
        JS_FreeCString(ctx, value);
        JS_FreeCString(ctx, name);
    }
    return frame->payload.size() <= max_bytes;
}

bool WorkerRuntime::decode_single_shot_body(JSContext* ctx, JSValueConst body_value,
                                            const uint8_t** body_bytes_out, size_t* body_size_out,
                                            const char** body_text_out,
                                            std::vector<uint8_t>* normalized_body) {
    *body_bytes_out = NULL;
    *body_size_out = 0;
    *body_text_out = NULL;
    if (JS_IsNull(body_value) || JS_IsUndefined(body_value)) {
        return true;
    }
    if (JS_IsString(body_value)) {
        size_t size = 0;
        const char* text = JS_ToCStringLen(ctx, &size, body_value);
        if (!text) {
            return false;
        }
        *body_text_out = text;
        *body_size_out = size;
        const uint8_t* bytes = reinterpret_cast<const uint8_t*>(text);
        // JS_ToCStringLen preserves unmatched UTF-16 surrogate code points as
        // three-byte UTF-8 encodings; Fetch requires U+FFFD replacement.
        const size_t surrogate_search_size = size > 2 ? size - 2 : 0;
        size_t search_offset = 0;
        while (search_offset < surrogate_search_size) {
            const void* found =
                std::memchr(bytes + search_offset, 0xed, surrogate_search_size - search_offset);
            if (!found) {
                break;
            }
            const size_t i = static_cast<const uint8_t*>(found) - bytes;
            if (bytes[i] == 0xed && bytes[i + 1] >= 0xa0 && bytes[i + 1] <= 0xbf &&
                bytes[i + 2] >= 0x80 && bytes[i + 2] <= 0xbf) {
                if (normalized_body->empty()) {
                    normalized_body->assign(bytes, bytes + size);
                }
                (*normalized_body)[i] = 0xef;
                (*normalized_body)[i + 1] = 0xbf;
                (*normalized_body)[i + 2] = 0xbd;
            }
            search_offset = i + 1;
        }
        *body_bytes_out = normalized_body->empty() ? bytes : &(*normalized_body)[0];
        return true;
    }
    *body_bytes_out = JS_GetUint8Array(ctx, body_size_out, body_value);
    return true;
}

JSValue WorkerRuntime::finish_single_shot_response(JSContext* ctx, uint64_t id,
                                                   ResponseState* state, const uint8_t* body_bytes,
                                                   size_t body_size, const char* body_text,
                                                   bool settle) {
    if (body_bytes != NULL && body_size > 0) {
        size_t fast_sent = 0;
        const EnqueueResult result =
            g_worker->queue_response_bytes_fast(id, body_bytes, body_size, state, &fast_sent);
        if (result == EnqueueResult::kFatal) {
            if (body_text) {
                JS_FreeCString(ctx, body_text);
            }
            return JS_ThrowInternalError(ctx, "response output is wedged");
        }
        if (result == EnqueueResult::kWouldBlock) {
            PendingWrite pending;
            pending.data.assign(body_bytes + fast_sent, body_bytes + body_size);
            pending.offset = 0;
            pending.size = pending.data.size();
            pending.resolve = JS_UNDEFINED;
            pending.reject = JS_UNDEFINED;
            state->pending.push_back(std::move(pending));
            g_worker->enqueue_pump(id);
        }
    }
    if (body_text) {
        JS_FreeCString(ctx, body_text);
    }
    TerminalPending terminal;
    terminal.kind = TerminalPending::Kind::kResponseEnd;
    terminal.error_flags = 0;
    g_worker->queue_terminal_or_defer(id, terminal);
    if (settle && !g_worker->settle_request(id)) {
        return JS_ThrowInternalError(ctx, "cannot settle unknown request");
    }
    return JS_UNDEFINED;
}

JSValue WorkerRuntime::finish_response_write(JSContext* ctx, uint64_t id, ResponseState* state,
                                             const uint8_t* bytes, size_t size) {
    // Contract #3: pressure must never raise RangeError. The blocked path
    // returns a promise while the bytes await credit / wire space; the
    // unblocked path returns undefined without allocating a promise (E13a).
    size_t fast_sent = 0;
    const EnqueueResult result =
        g_worker->queue_response_bytes_fast(id, bytes, size, state, &fast_sent);
    if (result == EnqueueResult::kQueued) {
        return JS_UNDEFINED;
    }
    if (result == EnqueueResult::kFatal) {
        return JS_ThrowInternalError(ctx, "response output is wedged");
    }
    JSValue resolving[2];
    JSValue promise = JS_NewPromiseCapability(ctx, resolving);
    if (JS_IsException(promise)) {
        return promise;
    }
    PendingWrite pending;
    pending.data.assign(bytes + fast_sent, bytes + size);
    pending.offset = 0;
    pending.size = pending.data.size();
    pending.resolve = resolving[0];
    pending.reject = resolving[1];
    state->pending.push_back(std::move(pending));
    g_worker->enqueue_pump(id);
    g_worker->pump_one(id);
    return promise;
}

JSValue WorkerRuntime::js_response_head(JSContext* ctx, JSValueConst, int argc,
                                        JSValueConst* argv) {
    uint64_t id = 0;
    uint32_t status = 0;
    if (!g_worker || argc < 4 || JS_ToBigUint64(ctx, &id, argv[0]) ||
        JS_ToUint32(ctx, &status, argv[1]) || id == 0 || status > 999) {
        return JS_EXCEPTION;
    }
    if (!g_worker->require_active_request(ctx, id, true, false, "js_response_head")) {
        return JS_EXCEPTION;
    }
    ResponseMap::iterator head_state = g_worker->responses_.find(id);
    if (head_state == g_worker->responses_.end()) {
        return JS_UNDEFINED;
    }
    head_state->second.t_head_ns = g_worker->diag_enabled_ ? uv_hrtime() : 0;
    workerlet::protocol::Frame& head = g_worker->head_frame_scratch_;
    if (!encode_response_head(ctx, id, status, argv[2], argv[3], true, false, &head) ||
        !g_worker->queue_response_head(head, &head_state->second)) {
        return JS_ThrowInternalError(ctx, "response head encoding failed");
    }
    return JS_UNDEFINED;
}

// Ordinary single-shot response for non-streamed bodies. This is kept
// separate from js_response_fixed so the high-volume large-body path
// retains its original head-first pipeline and has no fixed-body branch.
JSValue WorkerRuntime::js_response_final(JSContext* ctx, JSValueConst, int argc,
                                         JSValueConst* argv) {
    uint64_t id = 0;
    uint32_t status = 0;
    if (!g_worker || argc < 5 || JS_ToBigUint64(ctx, &id, argv[0]) ||
        JS_ToUint32(ctx, &status, argv[1]) || id == 0 || status > 999) {
        return JS_EXCEPTION;
    }
    bool settle = false;
    if (argc >= 6) {
        const int flag = JS_ToBool(ctx, argv[5]);
        if (flag < 0) {
            return JS_EXCEPTION;
        }
        settle = flag != 0;
    }
    if (!g_worker->require_active_request(ctx, id, true, false, "js_response_final")) {
        return JS_EXCEPTION;
    }
    ResponseMap::iterator state = g_worker->responses_.find(id);
    if (state == g_worker->responses_.end()) {
        return JS_UNDEFINED;
    }
    state->second.t_head_ns = g_worker->diag_enabled_ ? uv_hrtime() : 0;
    workerlet::protocol::Frame& head = g_worker->head_frame_scratch_;
    if (!encode_response_head(ctx, id, status, argv[2], argv[3], true, false, &head) ||
        !g_worker->queue_response_head(head, &state->second)) {
        return JS_ThrowInternalError(ctx, "response head encoding failed");
    }
    size_t body_size = 0;
    const uint8_t* body_bytes = NULL;
    const char* body_text = NULL;
    std::vector<uint8_t> normalized_body;
    if (!decode_single_shot_body(ctx, argv[4], &body_bytes, &body_size, &body_text,
                                 &normalized_body)) {
        return JS_EXCEPTION;
    }
    return finish_single_shot_response(ctx, id, &state->second, body_bytes, body_size, body_text,
                                       settle);
}

// Bounded single-shot response. The JS bootstrap calls this entry only
// when its representation proves the body may fit the fixed-response
// bound; native still checks the exact encoded byte count.
JSValue WorkerRuntime::js_response_fixed(JSContext* ctx, JSValueConst, int argc,
                                         JSValueConst* argv) {
    uint64_t id = 0;
    uint32_t status = 0;
    if (!g_worker || argc < 5 || JS_ToBigUint64(ctx, &id, argv[0]) ||
        JS_ToUint32(ctx, &status, argv[1]) || id == 0 || status > 999) {
        return JS_EXCEPTION;
    }
    bool settle = false;
    if (argc >= 6) {
        const int flag = JS_ToBool(ctx, argv[5]);
        if (flag < 0) {
            return JS_EXCEPTION;
        }
        settle = flag != 0;
    }
    if (!g_worker->require_active_request(ctx, id, true, false, "js_response_final")) {
        return JS_EXCEPTION;
    }
    ResponseMap::iterator state = g_worker->responses_.find(id);
    if (state == g_worker->responses_.end()) {
        return JS_UNDEFINED;
    }
    state->second.t_head_ns = g_worker->diag_enabled_ ? uv_hrtime() : 0;
    workerlet::protocol::Frame& head = g_worker->head_frame_scratch_;
    if (!encode_response_head(ctx, id, status, argv[2], argv[3], true, true, &head)) {
        return JS_ThrowInternalError(ctx, "response head encoding failed");
    }
    size_t body_size = 0;
    const uint8_t* body_bytes = NULL;
    const char* body_text = NULL;
    std::vector<uint8_t> normalized_body;
    if (!decode_single_shot_body(ctx, argv[4], &body_bytes, &body_size, &body_text,
                                 &normalized_body)) {
        return JS_EXCEPTION;
    }
    const bool fixed_body =
        body_size <= workerlet::protocol::kMaxFixedBodySize && body_size <= state->second.credit;
    if (fixed_body) {
        if (head.payload.size() > g_worker->config_.max_header_bytes) {
            if (body_text) {
                JS_FreeCString(ctx, body_text);
            }
            return JS_ThrowInternalError(ctx, "response head encoding failed");
        }
        head.flags = workerlet::protocol::kFlagResponseFixedBody;
        const uint32_t size = static_cast<uint32_t>(body_size);
        head.payload[2] = static_cast<uint8_t>(size);
        head.payload[3] = static_cast<uint8_t>(size >> 8);
        head.payload[4] = static_cast<uint8_t>(size >> 16);
        head.payload[5] = static_cast<uint8_t>(size >> 24);
    } else {
        head.payload.erase(head.payload.begin() + 2, head.payload.begin() + 6);
        if (head.payload.size() > g_worker->config_.max_header_bytes) {
            if (body_text) {
                JS_FreeCString(ctx, body_text);
            }
            return JS_ThrowInternalError(ctx, "response head encoding failed");
        }
    }
    if (!g_worker->queue_response_head(head, &state->second)) {
        if (body_text) {
            JS_FreeCString(ctx, body_text);
        }
        return JS_ThrowInternalError(ctx, "response head encoding failed");
    }
    return finish_single_shot_response(ctx, id, &state->second, body_bytes, body_size, body_text,
                                       settle);
}

bool WorkerRuntime::is_promise_then_plain_intrinsic(JSContext* ctx) {
    if (!g_worker || !JS_IsObject(g_worker->intrinsic_promise_proto_) ||
        !JS_IsFunction(ctx, g_worker->intrinsic_promise_then_)) {
        return false;
    }
    JSPropertyDescriptor desc;
    const int own =
        JS_GetOwnProperty(ctx, &desc, g_worker->intrinsic_promise_proto_, g_worker->atom_then_);
    if (own != 1) {
        if (own < 0) {
            JS_FreeValue(ctx, JS_GetException(ctx));
        }
        return false;
    }
    const bool ok =
        (desc.flags & JS_PROP_GETSET) == 0 && JS_IsObject(desc.value) &&
        JS_VALUE_GET_PTR(desc.value) == JS_VALUE_GET_PTR(g_worker->intrinsic_promise_then_);
    JS_FreeValue(ctx, desc.value);
    JS_FreeValue(ctx, desc.getter);
    JS_FreeValue(ctx, desc.setter);
    return ok;
}

// Single-call HTTP response fast path: extracts status/headers/body directly
// from native ResponseData (including unpulled synthesized FastBodyStream
// and ReadableStream bodies), encodes ResponseHead + body, and either
// finishes synchronously (*settled_out = true) or hands off to the C++
// stream pump (*handled_out = true, *settled_out = false).
// Returns false if a JS exception is pending.
bool WorkerRuntime::complete_response_fast_impl(JSContext* ctx, uint64_t id, JSValueConst id_val,
                                                JSValueConst response, JSValueConst state_obj,
                                                bool* handled_out, bool* settled_out) {
    *handled_out = false;
    *settled_out = false;
    workerlet::FastResponseExtract fast;
    if (!workerlet::try_extract_fast_response(ctx, response, &fast)) {
        return false;
    }
    if (fast.kind == workerlet::FastResponseKind::kNone) {
        return true;
    }
    if (!g_worker->require_active_request(ctx, id, true, false, "js_complete_response_fast")) {
        JS_FreeValue(ctx, fast.body_val);
        return false;
    }
    ResponseMap::iterator state = g_worker->responses_.find(id);
    if (state == g_worker->responses_.end()) {
        JS_FreeValue(ctx, fast.body_val);
        *handled_out = true;
        *settled_out = true;
        return true;
    }
    state->second.t_head_ns = g_worker->diag_enabled_ ? uv_hrtime() : 0;
    workerlet::protocol::Frame& head = g_worker->head_frame_scratch_;

    if (fast.kind == workerlet::FastResponseKind::kStream) {
        if (!encode_response_head_from_bag(ctx, id, fast.status, fast.status_text, fast.headers,
                                           false, &head) ||
            !g_worker->queue_response_head(head, &state->second)) {
            JS_FreeValue(ctx, fast.body_val);
            JS_ThrowInternalError(ctx, "response head encoding failed");
            return false;
        }
        const int use_native = can_use_native_stream_reader(ctx, fast.body_val);
        if (use_native < 0) {
            JS_FreeValue(ctx, fast.body_val);
            return false;
        }
        if (use_native > 0 && is_promise_then_plain_intrinsic(ctx)) {
            workerlet::FastDefaultStreamDrain drain;
            const int drain_ok =
                workerlet::inspect_fast_default_stream_for_drain(ctx, fast.body_val, &drain);
            if (drain_ok < 0) {
                JS_FreeValue(ctx, fast.body_val);
                return false;
            }
            if (drain_ok == 1) {
                size_t total_bytes = 0;
                bool all_u8 = true;
                for (size_t i = 0; i < drain.count; ++i) {
                    size_t chunk_len = 0;
                    uint8_t* ptr = JS_GetUint8Array(ctx, &chunk_len, drain.chunks[i]);
                    if (ptr == NULL) {
                        if (JS_HasException(ctx)) {
                            JS_FreeValue(ctx, JS_GetException(ctx));
                        }
                        all_u8 = false;
                        break;
                    }
                    if (chunk_len > state->second.credit - total_bytes) {
                        all_u8 = false;
                        break;
                    }
                    total_bytes += chunk_len;
                }
                if (all_u8) {
                    uint8_t stack_buf[4096];
                    const uint8_t* out_ptr = NULL;
                    bool used_scratch = false;
                    if (total_bytes > 0) {
                        uint8_t* dst = stack_buf;
                        if (total_bytes > sizeof(stack_buf)) {
                            g_worker->stream_coalesce_scratch_.resize(total_bytes);
                            dst = g_worker->stream_coalesce_scratch_.data();
                            used_scratch = true;
                        }
                        size_t off = 0;
                        for (size_t i = 0; i < drain.count; ++i) {
                            size_t chunk_len = 0;
                            uint8_t* ptr = JS_GetUint8Array(ctx, &chunk_len, drain.chunks[i]);
                            if (chunk_len > 0 && ptr != NULL) {
                                std::memcpy(dst + off, ptr, chunk_len);
                                off += chunk_len;
                            }
                        }
                        out_ptr = dst;
                    }
                    workerlet::complete_fast_default_stream_drain(ctx, fast.body_val, drain.opaque);
                    JSValue r = finish_single_shot_response(ctx, id, &state->second, out_ptr,
                                                            total_bytes, NULL, true);
                    if (used_scratch) {
                        g_worker->stream_coalesce_scratch_.clear();
                        if (g_worker->stream_coalesce_scratch_.capacity() > 16384u) {
                            std::vector<uint8_t>().swap(g_worker->stream_coalesce_scratch_);
                        }
                    }
                    JS_FreeValue(ctx, fast.body_val);
                    if (JS_IsException(r)) {
                        return false;
                    }
                    *handled_out = true;
                    *settled_out = true;
                    return true;
                }
            }
        }
        JSValue reader = acquire_stream_reader(ctx, fast.body_val, use_native > 0);
        JS_FreeValue(ctx, fast.body_val);
        if (JS_IsException(reader)) {
            return false;
        }
        start_stream_pump(ctx, id, id_val, state_obj, reader, use_native > 0);
        JS_FreeValue(ctx, reader);
        *handled_out = true;
        *settled_out = false;
        return true;
    }

    if (fast.kind == workerlet::FastResponseKind::kNullBody) {
        if (!encode_response_head_from_bag(ctx, id, fast.status, fast.status_text, fast.headers,
                                           false, &head) ||
            !g_worker->queue_response_head(head, &state->second)) {
            JS_ThrowInternalError(ctx, "response head encoding failed");
            return false;
        }
        TerminalPending terminal;
        terminal.kind = TerminalPending::Kind::kResponseEnd;
        terminal.error_flags = 0;
        g_worker->queue_terminal_or_defer(id, terminal);
        if (!g_worker->settle_request(id)) {
            JS_ThrowInternalError(ctx, "cannot settle unknown request");
            return false;
        }
        *handled_out = true;
        *settled_out = true;
        return true;
    }

    size_t body_size = 0;
    const uint8_t* body_bytes = NULL;
    const char* body_text = NULL;
    std::vector<uint8_t> normalized_body;
    if (!decode_single_shot_body(ctx, fast.body_val, &body_bytes, &body_size, &body_text,
                                 &normalized_body)) {
        JS_FreeValue(ctx, fast.body_val);
        return false;
    }
    const bool want_fixed = !fast.headers->has_content_length() &&
                            body_size <= workerlet::protocol::kMaxFixedBodySize &&
                            body_size <= state->second.credit;
    if (!encode_response_head_from_bag(ctx, id, fast.status, fast.status_text, fast.headers,
                                       want_fixed, &head)) {
        if (body_text) {
            JS_FreeCString(ctx, body_text);
        }
        JS_FreeValue(ctx, fast.body_val);
        JS_ThrowInternalError(ctx, "response head encoding failed");
        return false;
    }
    if (want_fixed) {
        if (head.payload.size() > g_worker->config_.max_header_bytes) {
            if (body_text) {
                JS_FreeCString(ctx, body_text);
            }
            JS_FreeValue(ctx, fast.body_val);
            JS_ThrowInternalError(ctx, "response head encoding failed");
            return false;
        }
        head.flags = workerlet::protocol::kFlagResponseFixedBody;
        const uint32_t size = static_cast<uint32_t>(body_size);
        head.payload[2] = static_cast<uint8_t>(size);
        head.payload[3] = static_cast<uint8_t>(size >> 8);
        head.payload[4] = static_cast<uint8_t>(size >> 16);
        head.payload[5] = static_cast<uint8_t>(size >> 24);
    }
    if (!g_worker->queue_response_head(head, &state->second)) {
        if (body_text) {
            JS_FreeCString(ctx, body_text);
        }
        JS_FreeValue(ctx, fast.body_val);
        JS_ThrowInternalError(ctx, "response head encoding failed");
        return false;
    }
    JSValue r = finish_single_shot_response(ctx, id, &state->second, body_bytes, body_size,
                                            body_text, true);
    JS_FreeValue(ctx, fast.body_val);
    if (JS_IsException(r)) {
        return false;
    }
    *handled_out = true;
    *settled_out = true;
    return true;
}

// Returns 0 (fallback to JS), 1 (single-shot settled in C++), or 2 (stream pump owns finish).
JSValue WorkerRuntime::js_complete_response_fast(JSContext* ctx, JSValueConst, int argc,
                                                 JSValueConst* argv) {
    uint64_t id = 0;
    if (!g_worker || argc < 2 || JS_ToBigUint64(ctx, &id, argv[0]) || id == 0) {
        return JS_EXCEPTION;
    }
    JSValueConst state_obj = (argc >= 3 && JS_IsObject(argv[2])) ? argv[2] : JS_UNDEFINED;
    bool handled = false;
    bool settled = false;
    if (!complete_response_fast_impl(ctx, id, argv[0], argv[1], state_obj, &handled, &settled)) {
        return JS_EXCEPTION;
    }
    return JS_NewInt32(ctx, !handled ? 0 : (settled ? 1 : 2));
}

void WorkerRuntime::on_incoming_request_gc(void* owner, uint64_t id,
                                           workerlet::IncomingRequestSignal* handle) {
    WorkerRuntime* self = static_cast<WorkerRuntime*>(owner);
    if (!self) {
        return;
    }
    ResponseMap::iterator it = self->responses_.find(id);
    if (it != self->responses_.end() && it->second.fast_request_signal == handle) {
        it->second.fast_request_signal = nullptr;
    }
}

JSValue WorkerRuntime::js_attach_js_request_state(JSContext* ctx, JSValueConst, int argc,
                                                  JSValueConst* argv) {
    uint64_t id = 0;
    if (!g_worker || argc < 1 || JS_ToBigUint64(ctx, &id, argv[0]) || id == 0) {
        return JS_EXCEPTION;
    }
    ResponseMap::iterator it = g_worker->responses_.find(id);
    if (it != g_worker->responses_.end()) {
        if (it->second.cancelled) {
            return JS_NewInt32(ctx, kJsRequestCancelled);
        }
        if (it->second.settled) {
            return JS_NewInt32(ctx, kJsRequestSettled);
        }
        it->second.has_js_state = true;
        return JS_NewInt32(ctx, kJsRequestActive);
    }
    if (g_worker->is_cancelled_tombstone(id)) {
        return JS_NewInt32(ctx, kJsRequestCancelled);
    }
    return JS_NewInt32(ctx, kJsRequestSettled);
}

void WorkerRuntime::invoke_bridge_void(JSContext* ctx, JSValueConst fn, int argc,
                                       JSValueConst* argv) {
    JSValue r = JS_Call(ctx, fn, JS_UNDEFINED, argc, argv);
    if (JS_IsException(r)) {
        JSValue exc = JS_GetException(ctx);
        JS_FreeValue(ctx, exc);
    } else {
        JS_FreeValue(ctx, r);
    }
}

void WorkerRuntime::call_handle_slow_result(JSContext* ctx, JSValueConst id_val, JSValueConst value,
                                            SlowResultMode mode) {
    JSValue args[3] = {id_val, value, JS_NewInt32(ctx, static_cast<int32_t>(mode))};
    invoke_bridge_void(ctx, g_worker->handle_slow_result_, 3, args);
}

void WorkerRuntime::call_fail_fast_request(JSContext* ctx, JSValueConst id_val,
                                           JSValue error_owned) {
    JSValue args[2] = {id_val, error_owned};
    invoke_bridge_void(ctx, g_worker->fail_fast_request_, 2, args);
    JS_FreeValue(ctx, error_owned);
}

void WorkerRuntime::finish_fast_or_slow_response(JSContext* ctx, JSValueConst id_val,
                                                 JSValueConst response_val, bool check_thenable) {
    if (!g_worker || g_worker->shutting_down_) {
        return;
    }
    uint64_t id = 0;
    if (JS_ToBigUint64(ctx, &id, id_val) != 0 || id == 0) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        return;
    }
    if (check_thenable) {
        if (!has_unmodified_promise_has_instance(ctx) ||
            !workerlet::is_plain_response_fast_candidate(ctx, response_val)) {
            call_handle_slow_result(ctx, id_val, response_val, kSlowResultInvoke);
            return;
        }
        JSValue then_val = JS_GetProperty(ctx, response_val, g_worker->atom_then_);
        if (JS_IsException(then_val)) {
            call_fail_fast_request(ctx, id_val, JS_GetException(ctx));
            return;
        }
        const bool is_thenable = JS_IsFunction(ctx, then_val);
        JS_FreeValue(ctx, then_val);
        if (is_thenable) {
            call_handle_slow_result(ctx, id_val, response_val, kSlowResultThenable);
            return;
        }
    }
    ResponseMap::iterator it = g_worker->responses_.find(id);
    if (it == g_worker->responses_.end() || it->second.cancelled || it->second.settled) {
        call_handle_slow_result(ctx, id_val, response_val, kSlowResultComplete);
        return;
    }
    const bool had_js_state = it->second.has_js_state;
    bool handled = false;
    bool settled = false;
    if (!complete_response_fast_impl(ctx, id, id_val, response_val, JS_UNDEFINED, &handled,
                                     &settled)) {
        call_fail_fast_request(ctx, id_val, JS_GetException(ctx));
        return;
    }
    if (handled) {
        if (settled && had_js_state) {
            JSValue arg = id_val;
            invoke_bridge_void(ctx, g_worker->settle_js_request_, 1, &arg);
        }
        return;
    }
    call_handle_slow_result(ctx, id_val, response_val, kSlowResultComplete);
}

JSValue WorkerRuntime::dispatch_fulfilled_response_job(JSContext* ctx, int argc,
                                                       JSValueConst* argv) {
    if (argc >= 2) {
        finish_fast_or_slow_response(ctx, argv[0], argv[1], false);
    }
    return JS_UNDEFINED;
}

JSValue WorkerRuntime::js_fast_req_on_resolve(JSContext* ctx, JSValueConst, int argc,
                                              JSValueConst* argv, int, JSValue* func_data) {
    finish_fast_or_slow_response(ctx, func_data[0], argc > 0 ? argv[0] : JS_UNDEFINED, false);
    return JS_UNDEFINED;
}

JSValue WorkerRuntime::js_fast_req_on_reject(JSContext* ctx, JSValueConst, int argc,
                                             JSValueConst* argv, int, JSValue* func_data) {
    if (!g_worker || g_worker->shutting_down_) {
        return JS_UNDEFINED;
    }
    JSValue err = argc > 0 ? JS_DupValue(ctx, argv[0]) : JS_UNDEFINED;
    call_fail_fast_request(ctx, func_data[0], err);
    return JS_UNDEFINED;
}

bool WorkerRuntime::has_unmodified_promise_has_instance(JSContext* ctx) {
    if (!g_worker || !JS_IsObject(g_worker->intrinsic_promise_ctor_) ||
        !JS_IsObject(g_worker->intrinsic_function_proto_) ||
        !JS_IsObject(g_worker->intrinsic_func_has_instance_) ||
        g_worker->atom_symbol_has_instance_ == JS_ATOM_NULL) {
        return false;
    }
    if (JS_GetOwnProperty(ctx, NULL, g_worker->intrinsic_promise_ctor_,
                          g_worker->atom_symbol_has_instance_) != 0) {
        return false;
    }
    JSValue ctor_proto = JS_GetPrototype(ctx, g_worker->intrinsic_promise_ctor_);
    const bool ctor_proto_ok =
        JS_IsObject(ctor_proto) &&
        JS_VALUE_GET_PTR(ctor_proto) == JS_VALUE_GET_PTR(g_worker->intrinsic_function_proto_);
    JS_FreeValue(ctx, ctor_proto);
    if (!ctor_proto_ok) {
        return false;
    }
    JSPropertyDescriptor hi_desc;
    if (JS_GetOwnProperty(ctx, &hi_desc, g_worker->intrinsic_function_proto_,
                          g_worker->atom_symbol_has_instance_) != 1) {
        return false;
    }
    const bool hi_ok =
        (hi_desc.flags & JS_PROP_GETSET) == 0 && JS_IsObject(hi_desc.value) &&
        JS_VALUE_GET_PTR(hi_desc.value) == JS_VALUE_GET_PTR(g_worker->intrinsic_func_has_instance_);
    JS_FreeValue(ctx, hi_desc.value);
    JS_FreeValue(ctx, hi_desc.getter);
    JS_FreeValue(ctx, hi_desc.setter);
    return hi_ok;
}

bool WorkerRuntime::is_plain_intrinsic_promise_instance(JSContext* ctx, JSValueConst promise) {
    if (!g_worker || JS_IsProxy(promise) || !JS_IsObject(g_worker->intrinsic_promise_proto_) ||
        !has_unmodified_promise_has_instance(ctx)) {
        return false;
    }
    JSValue proto = JS_GetPrototype(ctx, promise);
    const bool proto_ok =
        JS_IsObject(proto) &&
        JS_VALUE_GET_PTR(proto) == JS_VALUE_GET_PTR(g_worker->intrinsic_promise_proto_);
    JS_FreeValue(ctx, proto);
    return proto_ok;
}

bool WorkerRuntime::has_default_promise_species(JSContext* ctx, JSValueConst promise) {
    if (!g_worker || !JS_IsObject(g_worker->intrinsic_promise_ctor_) ||
        !JS_IsObject(g_worker->intrinsic_promise_proto_) ||
        !JS_IsObject(g_worker->intrinsic_promise_species_getter_) ||
        g_worker->atom_constructor_ == JS_ATOM_NULL ||
        g_worker->atom_symbol_species_ == JS_ATOM_NULL) {
        return false;
    }
    if (JS_GetOwnProperty(ctx, NULL, promise, g_worker->atom_constructor_) != 0) {
        return false;
    }
    JSPropertyDescriptor ctor_desc;
    if (JS_GetOwnProperty(ctx, &ctor_desc, g_worker->intrinsic_promise_proto_,
                          g_worker->atom_constructor_) != 1) {
        return false;
    }
    const bool ctor_ok =
        (ctor_desc.flags & JS_PROP_GETSET) == 0 && JS_IsObject(ctor_desc.value) &&
        JS_VALUE_GET_PTR(ctor_desc.value) == JS_VALUE_GET_PTR(g_worker->intrinsic_promise_ctor_);
    JS_FreeValue(ctx, ctor_desc.value);
    JS_FreeValue(ctx, ctor_desc.getter);
    JS_FreeValue(ctx, ctor_desc.setter);
    if (!ctor_ok) {
        return false;
    }
    JSPropertyDescriptor species_desc;
    if (JS_GetOwnProperty(ctx, &species_desc, g_worker->intrinsic_promise_ctor_,
                          g_worker->atom_symbol_species_) != 1) {
        return false;
    }
    const bool species_ok = (species_desc.flags & JS_PROP_GETSET) != 0 &&
                            JS_IsObject(species_desc.getter) &&
                            JS_VALUE_GET_PTR(species_desc.getter) ==
                                JS_VALUE_GET_PTR(g_worker->intrinsic_promise_species_getter_);
    JS_FreeValue(ctx, species_desc.value);
    JS_FreeValue(ctx, species_desc.getter);
    JS_FreeValue(ctx, species_desc.setter);
    return species_ok;
}

JSValue WorkerRuntime::dispatch_request_job(JSContext* ctx, int argc, JSValueConst* argv) {
    if (!g_worker || g_worker->shutting_down_ || argc < 2) {
        return JS_UNDEFINED;
    }
    JSValueConst id_val = argv[0];
    JSValueConst req_val = argv[1];
    JSValue result = JS_UNDEFINED;
    if (g_worker->config_.module_worker_present && argc >= 3) {
        JSValueConst call_args[3] = {req_val, g_worker->module_worker_env_, argv[2]};
        result = JS_Call(ctx, g_worker->application_handler_, g_worker->application_handler_this_,
                         3, call_args);
    } else {
        result = JS_Call(ctx, g_worker->application_handler_, g_worker->application_handler_this_,
                         1, &req_val);
    }
    if (JS_IsHardUnwindActive(JS_GetRuntime(ctx))) {
        JS_FreeValue(ctx, result);
        JSHardUnwindDiag diag;
        std::memset(&diag, 0, sizeof(diag));
        diag.line_num = -1;
        diag.col_num = -1;
        (void)JS_ConsumeHardUnwindException(ctx, &diag);
        (void)user_job_hard_unwind_hook(ctx, g_worker->current_token_, &diag, g_worker);
        return JS_UNDEFINED;
    }
    if (JS_IsException(result)) {
        call_fail_fast_request(ctx, id_val, JS_GetException(ctx));
        return JS_UNDEFINED;
    }
    if (JS_IsObject(result)) {
        const JSPromiseStateEnum pstate = JS_PromiseState(ctx, result);
        if (pstate == JS_PROMISE_FULFILLED || pstate == JS_PROMISE_PENDING ||
            pstate == JS_PROMISE_REJECTED) {
            if (pstate == JS_PROMISE_REJECTED ||
                !is_plain_intrinsic_promise_instance(ctx, result)) {
                call_handle_slow_result(ctx, id_val, result, kSlowResultInvoke);
                JS_FreeValue(ctx, result);
                return JS_UNDEFINED;
            }
            if (pstate == JS_PROMISE_FULFILLED && has_default_promise_species(ctx, result)) {
                JSValue fulfilled = JS_PromiseResult(ctx, result);
                JSValue job_args[2] = {id_val, fulfilled};
                const int enq = JS_EnqueueJob(ctx, dispatch_fulfilled_response_job, 2, job_args);
                JS_FreeValue(ctx, fulfilled);
                if (enq < 0) {
                    call_handle_slow_result(ctx, id_val, result, kSlowResultInvoke);
                }
                JS_FreeValue(ctx, result);
                return JS_UNDEFINED;
            }
            JSValue id_copy = id_val;
            JSValue handlers[2] = {
                JS_NewCFunctionData(ctx, js_fast_req_on_resolve, 1, 0, 1, &id_copy),
                JS_NewCFunctionData(ctx, js_fast_req_on_reject, 1, 0, 1, &id_copy),
            };
            if (!JS_IsException(handlers[0]) && !JS_IsException(handlers[1])) {
                JSValue derived =
                    JS_Call(ctx, g_worker->intrinsic_promise_then_, result, 2, handlers);
                JS_FreeValue(ctx, handlers[0]);
                JS_FreeValue(ctx, handlers[1]);
                if (JS_IsException(derived)) {
                    call_fail_fast_request(ctx, id_val, JS_GetException(ctx));
                } else {
                    JS_FreeValue(ctx, derived);
                }
                JS_FreeValue(ctx, result);
                return JS_UNDEFINED;
            }
            JS_FreeValue(ctx, handlers[0]);
            JS_FreeValue(ctx, handlers[1]);
            JS_FreeValue(ctx, JS_GetException(ctx));
            call_handle_slow_result(ctx, id_val, result, kSlowResultInvoke);
            JS_FreeValue(ctx, result);
            return JS_UNDEFINED;
        }
    }
    finish_fast_or_slow_response(ctx, id_val, result, true);
    JS_FreeValue(ctx, result);
    return JS_UNDEFINED;
}

JSValue WorkerRuntime::js_response_write(JSContext* ctx, JSValueConst, int argc,
                                         JSValueConst* argv) {
    uint64_t id = 0;
    size_t size = 0;
    if (!g_worker || argc < 2 || JS_ToBigUint64(ctx, &id, argv[0]) || id == 0) {
        return JS_EXCEPTION;
    }
    if (!g_worker->require_active_request(ctx, id, true, false, "js_response_write")) {
        return JS_EXCEPTION;
    }
    ResponseMap::iterator state = g_worker->responses_.find(id);
    if (state == g_worker->responses_.end()) {
        return JS_UNDEFINED;
    }
    uint8_t* bytes = JS_GetUint8Array(ctx, &size, argv[1]);
    if (!bytes) {
        return JS_EXCEPTION;
    }
    if (size == 0) {
        return JS_UNDEFINED;
    }
    return finish_response_write(ctx, id, &state->second, bytes, size);
}

JSValue WorkerRuntime::js_response_end(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    uint64_t id = 0;
    if (!g_worker || argc < 1 || JS_ToBigUint64(ctx, &id, argv[0]) || id == 0) {
        return JS_EXCEPTION;
    }
    bool settle = false;
    if (argc >= 2) {
        const int flag = JS_ToBool(ctx, argv[1]);
        if (flag < 0) {
            return JS_EXCEPTION;
        }
        settle = flag != 0;
    }
    if (!g_worker->require_active_request(ctx, id, true, false, "js_response_end")) {
        return JS_EXCEPTION;
    }
    ResponseMap::iterator state = g_worker->responses_.find(id);
    if (state == g_worker->responses_.end()) {
        return JS_UNDEFINED;
    }
    // Contract #5/#6: a terminal must never be dropped because the
    // queue is full. While body bytes are still pending, the end is
    // deferred until they drain; the pump then sends it. Never throw
    // "not ready to end" either.
    TerminalPending terminal;
    terminal.kind = TerminalPending::Kind::kResponseEnd;
    terminal.error_flags = 0;
    g_worker->queue_terminal_or_defer(id, terminal);
    if (settle && !g_worker->settle_request(id)) {
        return JS_ThrowInternalError(ctx, "cannot settle unknown request");
    }
    return JS_UNDEFINED;
}

JSValue WorkerRuntime::js_response_error(JSContext* ctx, JSValueConst, int argc,
                                         JSValueConst* argv) {
    uint64_t id = 0;
    if (!g_worker || argc < 2 || JS_ToBigUint64(ctx, &id, argv[0]) || id == 0) {
        return JS_EXCEPTION;
    }
    if (!g_worker->require_active_request(ctx, id, true, false, "js_response_error")) {
        return JS_EXCEPTION;
    }
    ResponseMap::iterator state = g_worker->responses_.find(id);
    if (state == g_worker->responses_.end()) {
        return JS_UNDEFINED;
    }
    const bool timed_out = g_worker->interrupted_request_id_ == id;
    const std::string message = to_string(ctx, argv[1]);
    const uint32_t flags = timed_out ? workerlet::protocol::kErrorFlagTimeout : 0;
    // Discard the unsent body, then guarantee the error terminal.
    g_worker->reject_pending(state->second, timed_out ? "request timed out" : "response failed");
    TerminalPending terminal;
    terminal.kind = TerminalPending::Kind::kResponseError;
    terminal.message = message;
    terminal.error_flags = flags;
    g_worker->queue_terminal_or_defer(id, terminal);
    if (timed_out) {
        g_worker->interrupted_request_id_ = 0;
    }
    return JS_UNDEFINED;
}

bool WorkerRuntime::add_response_credit(const workerlet::protocol::Frame& frame) {
    ResponseMap::iterator state_it = responses_.find(frame.request_id);
    if (frame.payload.size() != sizeof(uint32_t)) {
        return false;
    }
    if (state_it == responses_.end()) {
        /*
             * A final body frame and RESPONSE_END can already be queued before
             * the host's credit replenishment arrives. Treat that late update
             * as an idempotent no-op.
             */
        return frame.request_id != 0;
    }
    const uint8_t* cursor = &frame.payload[0];
    const uint8_t* end = cursor + frame.payload.size();
    uint32_t credit = 0;
    if (!workerlet::protocol::read_u32(&cursor, end, &credit) || cursor != end || credit == 0) {
        return false;
    }
    ResponseState& state = state_it->second;
    if (state.credit > std::numeric_limits<uint64_t>::max() - credit) {
        return false;
    }
    state.credit += credit;
    pump_one(frame.request_id);
    return true;
}

// Resolves and frees the front pending write (fully accepted by the
// wire queue). Single release point for the JS values.
//
// WP-02 §6.2: the credit-driven pump runs in the native read/poll
// callback, outside any QuickJS job, so a bare resolve here would
// enqueue the awaiting continuation with no captured token and the
// strict response gates would throw "no active request" inside it —
// the chain dies and the terminal is never queued. Resume inside the
// request's token scope (the same wrapping the bridges use) so the
// continuation captures the token at enqueue time. A NULL token
// (post-settle) resumes worker-scope, which is the fail-closed case.
void WorkerRuntime::resolve_pending(ResponseState& state) {
    state.t_write_done_ns = diag_enabled_ ? uv_hrtime() : 0;
    PendingWrite& pending = state.front_pending();
    // Snapshot writes have no JS promise callbacks. Only streaming
    // writes resume a continuation in the owning request context.
    if (!JS_IsUndefined(pending.resolve)) {
        RequestToken* saved_token = current_token_;
        current_token_ = state.token;
        JSValue result = JS_Call(ctx_, pending.resolve, JS_UNDEFINED, 0, NULL);
        current_token_ = saved_token;
        if (JS_IsException(result)) {
            JS_FreeValue(ctx_, JS_GetException(ctx_));
        }
        JS_FreeValue(ctx_, result);
    }
    JS_FreeValue(ctx_, pending.resolve);
    JS_FreeValue(ctx_, pending.reject);
    state.pop_pending();
}

void WorkerRuntime::reject_pending(ResponseState& state, const char* message) {
    while (state.has_pending()) {
        PendingWrite& pending = state.front_pending();
        if (!JS_IsUndefined(pending.reject)) {
            JSValue argument = JS_NewString(ctx_, message);
            // Native callbacks preserve the request context for the
            // promise rejection just as resolve_pending does.
            RequestToken* saved_token = current_token_;
            current_token_ = state.token;
            JSValue result = JS_Call(ctx_, pending.reject, JS_UNDEFINED, 1, &argument);
            current_token_ = saved_token;
            JS_FreeValue(ctx_, result);
            JS_FreeValue(ctx_, argument);
        }
        JS_FreeValue(ctx_, pending.resolve);
        JS_FreeValue(ctx_, pending.reject);
        state.pop_pending();
    }
}

// Advances the front pending chunk by up to `quantum` bytes: reads
// from the held JS view, writes frames into the wire queue, resolves
// the promise once the chunk is fully accepted. Single-request byte
// order is preserved. Returns true when any progress was made.
bool WorkerRuntime::advance_pending(ResponseState& state, uint64_t id, size_t quantum) {
    bool progressed = false;
    if (state.head_pending) {
        if (!has_output_capacity(workerlet::protocol::kHeaderSize +
                                 state.pending_head.payload.size()))
            return false;
        // The frame was validated before deferral. A failed write here
        // is fatal rather than an indefinitely retried invalid frame.
        if (!queue_output(state.pending_head)) {
            shutdown();
            return false;
        }
        state.head_pending = false;
        state.pending_head = workerlet::protocol::Frame();
        progressed = true;
    }
    while (state.has_pending() && state.credit > 0 && quantum > 0) {
        PendingWrite& pending = state.front_pending();
        if (pending.offset == pending.size) {
            resolve_pending(state);
            progressed = true;
            continue;
        }
        const size_t remaining = pending.size - pending.offset;
        size_t chunk_size = static_cast<size_t>(
            std::min<uint64_t>(std::min<uint64_t>(remaining, workerlet::protocol::kMaxPayloadSize),
                               std::min<uint64_t>(state.credit, quantum)));
        const size_t cap = wire_payload_capacity();
        if (chunk_size > cap) {
            chunk_size = cap;
        }
        if (chunk_size == 0) {
            break;
        }
        const size_t wire = chunk_size + workerlet::protocol::kHeaderSize;
        if (!has_output_capacity(wire)) {
            break;
        }
        if (!outbound_.append(workerlet::protocol::kResponseBody, 0, id,
                              &pending.data[pending.offset], chunk_size,
                              workerlet::protocol::kVersion)) {
            return false;
        }
        pending.offset += chunk_size;
        state.credit -= chunk_size;
        quantum -= chunk_size;
        account_response_body_bytes(&state, chunk_size);
        progressed = true;
        if (pending.offset == pending.size) {
            resolve_pending(state);
        }
    }
    return progressed;
}

// Returns true when the terminal frame entered the wire queue (the
// caller erases the response); false defers the terminal (bounded
// metadata) for a later pump. Never drops it.
bool WorkerRuntime::try_send_terminal(uint64_t id, ResponseState& state,
                                      const TerminalPending& terminal) {
    if (terminal.kind == TerminalPending::Kind::kResponseEnd) {
        // The end waits until every body byte is on the wire.
        if (state.head_pending || state.has_pending()) {
            state.terminal = terminal;
            state.terminal_pending = true;
            state.phase = ResponsePhase::kEndPending;
            return false;
        }
        const TailAdmissionResult tail_res = admit_or_publish_tail_before_terminal(
            id, state, workerlet::protocol::kHeaderSize, false, true);
        if (tail_res == TailAdmissionResult::kDeferBackpressure) {
            state.terminal = terminal;
            state.terminal_pending = true;
            state.phase = ResponsePhase::kEndPending;
            return false;
        }
        workerlet::protocol::Frame frame;
        frame.type = workerlet::protocol::kResponseEnd;
        frame.flags = 0;
        frame.request_id = id;
        if (!queue_output(frame)) {
            state.terminal = terminal;
            state.terminal_pending = true;
            state.phase = ResponsePhase::kEndPending;
            return false;
        }
        if (tail_res == TailAdmissionResult::kPublishedWithHttp) {
            on_tail_http_terminal_committed(id, state.token);
        }
        return true;
    }
    workerlet::protocol::Frame frame;
    frame.type = workerlet::protocol::kError;
    state.head_pending = false;
    state.pending_head = workerlet::protocol::Frame();
    frame.flags = terminal.error_flags;
    frame.request_id = id;
    const bool error_tail_eligible =
        config_.module_worker_present && terminal.error_flags == 0 && !state.cancelled &&
        state.token != NULL && !state.token->http_failed_hard && !state.token->hard_terminated &&
        candidate_tail_groups_.contains(id);
    size_t max_err_payload = error_payload_capacity();
    if (error_tail_eligible) {
        const size_t reserved_overhead = workerlet::protocol::kHeaderSize +
                                         workerlet::protocol::kHeaderSize +
                                         workerlet::protocol::kTailLifecyclePayloadSize;
        const size_t tail_err_cap = config_.max_queued_bytes > reserved_overhead
                                        ? config_.max_queued_bytes - reserved_overhead
                                        : 0;
        max_err_payload = std::min(max_err_payload, tail_err_cap);
    }
    const size_t size = std::min<size_t>(terminal.message.size(), max_err_payload);
    const TailAdmissionResult tail_res = admit_or_publish_tail_before_terminal(
        id, state, workerlet::protocol::kHeaderSize + size, false, error_tail_eligible);
    if (tail_res == TailAdmissionResult::kDeferBackpressure) {
        state.terminal = terminal;
        state.terminal_pending = true;
        state.phase = ResponsePhase::kFailurePending;
        return false;
    }
    frame.payload.assign(terminal.message.begin(), terminal.message.begin() + size);
    const bool emit_inspector_terminated = terminal.debugger_terminated && inspector_enabled_ &&
                                           ready_sent_ && !shutting_down_ &&
                                           !inspector_shutdown_prepared_;
    std::vector<uint8_t> inspector_terminated_payload;
    if (emit_inspector_terminated) {
        workerlet::protocol::InspectorControlPayload ctrl;
        ctrl.op = workerlet::protocol::kInspectorOpRequestTerminated;
        ctrl.terminated_request_id = id;
        if (!workerlet::protocol::encode_inspector_control(ctrl, &inspector_terminated_payload)) {
            state.terminal = terminal;
            state.terminal_pending = true;
            state.phase = ResponsePhase::kFailurePending;
            return false;
        }
        const size_t total_wire =
            (workerlet::protocol::kHeaderSize + inspector_terminated_payload.size()) +
            (workerlet::protocol::kHeaderSize + frame.payload.size());
        if (!has_output_capacity(total_wire)) {
            state.terminal = terminal;
            state.terminal_pending = true;
            state.phase = ResponsePhase::kFailurePending;
            return false;
        }
        workerlet::protocol::Frame ctrl_frame;
        ctrl_frame.type = workerlet::protocol::kInspectorControl;
        ctrl_frame.flags = 0;
        ctrl_frame.request_id = 0;
        ctrl_frame.payload = std::move(inspector_terminated_payload);
        if (!queue_output(ctrl_frame)) {
            state.terminal = terminal;
            state.terminal_pending = true;
            state.phase = ResponsePhase::kFailurePending;
            return false;
        }
    }
    const bool accepted = queue_output(frame);
    if (io_ && io_->observe_http_terminal) {
        io_->observe_http_terminal(frame, outbound_.logical_size(), config_.max_queued_bytes,
                                   accepted, io_->opaque);
    }
    if (!accepted) {
        state.terminal = terminal;
        state.terminal_pending = true;
        state.phase = ResponsePhase::kFailurePending;
        return false;
    }
    if (tail_res == TailAdmissionResult::kPublishedWithHttp) {
        on_tail_http_terminal_committed(id, state.token);
    }
    return true;
}

// Diagnostic sampling: every 256 completed responses, print the
// per-request breakdown (handler / write / tail) to stderr.
void WorkerRuntime::diag_sample(uint64_t id, const ResponseState& state) {
    (void)id;
    if (!diag_enabled_) {
        return;
    }
    diag_samples_ += 1;
    if (diag_samples_ % 256 != 0) {
        return;
    }
    const uint64_t now = uv_hrtime();
    const uint64_t total = state.t_begin_ns != 0 ? now - state.t_begin_ns : 0;
    const uint64_t handler = state.t_head_ns != 0 ? state.t_head_ns - state.t_begin_ns : 0;
    const uint64_t write = state.t_write_done_ns != 0 ? state.t_write_done_ns - state.t_head_ns : 0;
    const uint64_t tail = now - state.t_write_done_ns;
    std::fprintf(stderr, "DIAG total=%.3fms handler=%.3fms write=%.3fms tail=%.3fms\n",
                 total / 1000000.0, handler / 1000000.0, write / 1000000.0, tail / 1000000.0);
}

// Terminal entry point from JS (responseEnd / responseError). Sends
// immediately when possible; otherwise the terminal is deferred and
// the pump completes it (contract #5/#6).
void WorkerRuntime::queue_terminal_or_defer(uint64_t id, const TerminalPending& terminal) {
    ResponseMap::iterator state_it = responses_.find(id);
    if (state_it == responses_.end()) {
        return;
    }
    ResponseState& state = state_it->second;
    if (try_send_terminal(id, state, terminal)) {
        if (terminal.kind == TerminalPending::Kind::kResponseEnd) {
            g_worker->diag_sample(id, state);
        }
        erase_response(state_it);
        remember_terminal(id);
    } else {
        enqueue_pump(id);
        pump_one(id);
    }
}

// Adds a request to the global rotation if not already present
// (requests with pending bytes or a deferred head/terminal). O(1) via
// per-ResponseState membership flag.
void WorkerRuntime::enqueue_pump(uint64_t id) {
    ResponseMap::iterator it = responses_.find(id);
    if (it != responses_.end() && !it->second.in_pump_order) {
        it->second.in_pump_order = true;
        pump_order_.push_back(id);
    }
}

// Advances one request's pending/terminal state; erases the
// response when the terminal entered the wire queue. Used for
// credit-driven progress, which is per-request O(1) — a global pass
// per credit frame would multiply the cost by the concurrency.
void WorkerRuntime::pump_one(uint64_t id) {
    ResponseMap::iterator it = responses_.find(id);
    if (it == responses_.end()) {
        return;
    }
    ResponseState& state = it->second;
    const bool progressed = advance_pending(state, id, workerlet::protocol::kMaxPayloadSize);
    if (!state.has_pending() && state.terminal_pending) {
        TerminalPending terminal = state.terminal;
        state.terminal_pending = false;
        if (try_send_terminal(id, state, terminal)) {
            erase_response(it);
            remember_terminal(id);
            return;
        }
    }
    if ((state.head_pending || state.has_pending() || state.terminal_pending) &&
        (state.credit > 0 || state.head_pending || state.terminal_pending) &&
        !state.in_pump_order) {
        state.in_pump_order = true;
        pump_order_.push_back(id);
    }
    if (progressed) {
        update_poll();
    }
}

// One unified advance pass (contract #7): each response moves at
// most one quantum (kMaxPayloadSize) per pass, so a large response
// cannot starve a small one. Triggered on socket space release and
// after new writes / terminal deferrals; credit arrival uses the
// cheaper pump_one instead.
void WorkerRuntime::pump_response_output() {
    pump_pending_tail_terminals();
    if (pump_in_progress_ || pump_order_.empty()) {
        return;
    }
    pump_in_progress_ = true;
    std::vector<uint64_t> done;
    // True round-robin (design §3.4): the rotation cursor survives
    // across pump passes. Each pass walks the requests currently in
    // pump_order_ front-to-back, advances one quantum each, and
    // re-queues them at the back; the next pass starts where this
    // one ended, so a low-id large response can never claim every
    // pass's first slot.
    const size_t rounds = pump_order_.size();
    for (size_t i = 0; i < rounds; ++i) {
        if (pump_order_.empty()) {
            break;
        }
        const uint64_t id = pump_order_.front();
        pump_order_.pop_front();
        ResponseMap::iterator it = responses_.find(id);
        if (it == responses_.end()) {
            // Completed/erased since enqueue: drop from the rotation.
            continue;
        }
        ResponseState& state = it->second;
        state.in_pump_order = false;
        if (state.credit == 0 && !state.terminal_pending && !state.head_pending) {
            // No credit and no deferred terminal: this request can
            // make no progress on wire space alone; its credit
            // arrival drives pump_one directly. Drop it from the
            // rotation so the global pass does not re-examine it
            // every frame.
            continue;
        }
        const bool progressed = advance_pending(state, id, workerlet::protocol::kMaxPayloadSize);
        if (!state.has_pending() && state.terminal_pending) {
            TerminalPending terminal = state.terminal;
            state.terminal_pending = false;
            if (try_send_terminal(id, state, terminal)) {
                done.push_back(id);
                continue; // erased below; not requeued
            }
        }
        if (progressed) {
            update_poll();
        }
        if (state.head_pending || state.has_pending() || state.terminal_pending) {
            state.in_pump_order = true;
            pump_order_.push_back(id);
        }
    }
    for (std::vector<uint64_t>::const_iterator id = done.begin(); id != done.end(); ++id) {
        ResponseMap::iterator it = responses_.find(*id);
        if (it != responses_.end()) {
            erase_response(it);
            remember_terminal(*id);
        }
    }
    pump_in_progress_ = false;
}

void WorkerRuntime::send_window_update(uint64_t id, uint32_t credit) {
    workerlet::protocol::Frame frame;
    frame.type = workerlet::protocol::kWindowUpdate;
    frame.flags = 0;
    frame.request_id = id;
    workerlet::protocol::append_u32(&frame.payload, credit);
    queue_output(frame);
}

void WorkerRuntime::send_error(uint64_t id, const std::string& message, uint32_t flags,
                               bool debugger_terminated) {
    if (id != 0) {
        ResponseMap::iterator state_it = responses_.find(id);
        if (state_it != responses_.end()) {
            // Discard the unsent body, then guarantee the error
            // terminal (defer when the queue is full).
            reject_pending(state_it->second, "request failed");
            state_it->second.phase = ResponsePhase::kFailurePending;
            TerminalPending terminal;
            terminal.kind = TerminalPending::Kind::kResponseError;
            terminal.message = message;
            terminal.error_flags = flags;
            terminal.debugger_terminated = debugger_terminated;
            queue_terminal_or_defer(id, terminal);
            return;
        }
    }
    // Startup / broadcast errors (id == 0) or already-erased
    // requests: no response state is waiting. The queue cannot be
    // saturated at startup; send directly.
    workerlet::protocol::Frame frame;
    frame.type = workerlet::protocol::kError;
    frame.flags = flags;
    frame.request_id = id;
    const size_t size = std::min<size_t>(message.size(), error_payload_capacity());
    frame.payload.assign(message.begin(), message.begin() + size);
    queue_output(frame);
}

void WorkerRuntime::send_simple(uint16_t type, uint64_t id, uint32_t flags) {
    workerlet::protocol::Frame frame;
    frame.type = type;
    frame.flags = flags;
    frame.request_id = id;
    queue_output(frame);
}

void WorkerRuntime::send_payload(uint16_t type, uint64_t id, uint32_t flags,
                                 const std::uint8_t* payload, std::size_t payload_size) {
    workerlet::protocol::Frame frame;
    frame.type = type;
    frame.flags = flags;
    frame.request_id = id;
    frame.payload.assign(payload, payload + payload_size);
    queue_output(frame);
}

bool WorkerRuntime::queue_response_head(const workerlet::protocol::Frame& frame,
                                        ResponseState* direct_state) {
    ResponseState* target_state = direct_state;
    if (!target_state) {
        const auto found = responses_.find(frame.request_id);
        if (found == responses_.end()) {
            return false;
        }
        target_state = &found->second;
    }
    if (target_state->head_pending || frame.payload.size() > config_.max_queued_bytes ||
        workerlet::protocol::kHeaderSize > config_.max_queued_bytes - frame.payload.size()) {
        return false;
    }
    if (has_output_capacity(workerlet::protocol::kHeaderSize + frame.payload.size()))
        return queue_output(frame);
    if (channels_) {
        std::string error;
        // ChannelIO commits only after its writer succeeds. Validate a
        // deferred head without changing channel ownership or emitting it.
        channels_->transmit(
            frame, [](const workerlet::protocol::Frame&, void*) { return false; }, nullptr, &error);
        if (!error.empty())
            return false;
    }
    target_state->pending_head = frame;
    target_state->head_pending = true;
    enqueue_pump(frame.request_id);
    return true;
}

bool WorkerRuntime::queue_output(const workerlet::protocol::Frame& frame) {
    if (channels_ && frame.type == workerlet::protocol::kResponseHead &&
        !(frame.flags & workerlet::protocol::kFlagResponseUpgrade)) {
        std::string error;
        return channels_->transmit(frame, raw_output_writer, this, &error);
    }
    return queue_output_bytes(frame.type, frame.flags, frame.request_id,
                              frame.payload.empty() ? NULL : &frame.payload[0],
                              frame.payload.size(), frame.version);
}

bool WorkerRuntime::raw_output_writer(const workerlet::protocol::Frame& frame, void* opaque) {
    WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
    return self->queue_output_bytes(frame.type, frame.flags, frame.request_id,
                                    frame.payload.empty() ? NULL : frame.payload.data(),
                                    frame.payload.size(), frame.version);
}

// Fast path: writes as many bytes as credit and wire capacity allow,
// segmented to kMaxPayloadSize. The caller turns kWouldBlock into a
// pending entry (JS view held, no native copy) and the pump advances
// the remainder. Never raises RangeError on pressure (contract #3).
EnqueueResult WorkerRuntime::queue_response_bytes_fast(uint64_t request_id, const uint8_t* payload,
                                                       size_t payload_size, ResponseState* state,
                                                       size_t* sent_out) {
    if (!payload || payload_size == 0 || !state) {
        return EnqueueResult::kFatal;
    }
    if (state->head_pending) {
        if (sent_out)
            *sent_out = 0;
        return EnqueueResult::kWouldBlock;
    }
    size_t sent = 0;
    while (sent < payload_size && state->credit > 0) {
        const size_t remaining = payload_size - sent;
        size_t chunk_size = static_cast<size_t>(std::min<uint64_t>(
            std::min<uint64_t>(remaining, workerlet::protocol::kMaxPayloadSize), state->credit));
        const size_t cap = wire_payload_capacity();
        if (chunk_size > cap) {
            chunk_size = cap;
        }
        if (chunk_size == 0) {
            break;
        }
        const size_t wire = chunk_size + workerlet::protocol::kHeaderSize;
        if (!has_output_capacity(wire)) {
            break;
        }
        if (!outbound_.append(workerlet::protocol::kResponseBody, 0, request_id, payload + sent,
                              chunk_size, workerlet::protocol::kVersion)) {
            return EnqueueResult::kFatal;
        }
        sent += chunk_size;
        state->credit -= chunk_size;
        account_response_body_bytes(state, chunk_size);
    }
    if (sent > 0) {
        update_poll();
    }
    if (sent_out != NULL) {
        *sent_out = sent;
    }
    return sent == payload_size ? EnqueueResult::kQueued : EnqueueResult::kWouldBlock;
}

void WorkerRuntime::account_response_body_bytes(ResponseState* state, size_t size) {
    if (!state || size == 0) {
        return;
    }
    const uint64_t amount = static_cast<uint64_t>(size);
    if (state->response_body_bytes_accepted > std::numeric_limits<uint64_t>::max() - amount) {
        state->response_body_bytes_accepted = std::numeric_limits<uint64_t>::max();
        return;
    }
    state->response_body_bytes_accepted += amount;
}

bool WorkerRuntime::queue_output_bytes(uint16_t type, uint32_t flags, uint64_t request_id,
                                       const uint8_t* payload, size_t payload_size,
                                       uint16_t version) {
    if (payload_size > workerlet::protocol::kMaxPayloadSize) {
        return false;
    }
    const size_t wire_size = workerlet::protocol::kHeaderSize + payload_size;
    if (!has_output_capacity(wire_size)) {
        return false;
    }
    if (!outbound_.append(type, flags, request_id, payload, payload_size, version)) {
        return false;
    }
    update_poll();
    return true;
}

bool WorkerRuntime::has_output_capacity(size_t additional) const {
    // Contract #8: the encoded outbound wire queue never exceeds
    // max_queued_bytes. Unsent PendingWrite native snapshots live
    // outside outbound_ and enter this budget frame-by-frame as wire
    // space and response credit become available.
    const size_t limit = config_.max_queued_bytes;
    const size_t queued = outbound_.logical_size();
    return queued <= limit && additional <= limit - queued;
}

// Largest payload that fits the wire queue right now, after the
// frame header. A queue smaller than one frame still accepts
// payloads up to limit - header (segmented), never zero-sized
// frames.
size_t WorkerRuntime::wire_payload_capacity() const {
    const size_t limit = config_.max_queued_bytes;
    const size_t queued = outbound_.logical_size();
    if (queued > limit || limit - queued < workerlet::protocol::kHeaderSize) {
        return 0;
    }
    return limit - queued - workerlet::protocol::kHeaderSize;
}

// Largest error payload that fits a single frame in this queue:
// never exceed the wire budget, so a long error message cannot
// wedge the terminal forever (design §3.5).
size_t WorkerRuntime::error_payload_capacity() const {
    const size_t limit = config_.max_queued_bytes;
    const size_t max_by_queue =
        limit > workerlet::protocol::kHeaderSize ? limit - workerlet::protocol::kHeaderSize : 0;
    return std::min<size_t>(workerlet::protocol::kMaxPayloadSize, max_by_queue);
}

ssize_t WorkerRuntime::socket_writer(const uint8_t* data, size_t size, void* opaque) {
    WriterOpaque* state = static_cast<WriterOpaque*>(opaque);
    state->calls += 1;
    if (state->diag && size >= workerlet::protocol::kHeaderSize) {
        const uint16_t type = static_cast<uint16_t>(data[6]) | static_cast<uint16_t>(data[7] << 8);
        if (type < state->frame_types.size()) {
            state->frame_types[type] += 1;
        }
    }
    for (;;) {
        const ssize_t count = write_socket(state->fd, data, size);
        if (count >= 0) {
            return count;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return 0; // stall
        }
        return -1;
    }
}

ssize_t WorkerRuntime::runtime_writer(const uint8_t* data, size_t size, void* opaque) {
    auto* state = static_cast<WriterOpaque*>(opaque);
    if (state->io && state->io->write)
        return state->io->write(data, size, socket_writer, opaque, state->io->opaque);
    return socket_writer(data, size, opaque);
}

void WorkerRuntime::flush_output() {
    PhaseGuard guard(this, WorkerPhase::kFlush);
    writer_opaque_.fd = fd_;
    writer_opaque_.calls = 0;
    writer_opaque_.diag = diag_enabled_;
    writer_opaque_.io = io_;
    writer_opaque_.frame_types.fill(0);
    if (!outbound_.flush(runtime_writer, &writer_opaque_)) {
        shutdown();
        return;
    }
    if (diag_enabled_ && writer_opaque_.calls > 0) {
        flush_syscall_samples_ += 1;
        flush_syscall_total_ += writer_opaque_.calls;
        for (size_t i = 0; i < writer_opaque_.frame_types.size(); ++i) {
            flush_type_total_[i] += writer_opaque_.frame_types[i];
        }
        if (flush_syscall_samples_ % 200 == 0) {
            const uint64_t named = flush_type_total_[workerlet::protocol::kResponseHead] +
                                   flush_type_total_[workerlet::protocol::kResponseBody] +
                                   flush_type_total_[workerlet::protocol::kResponseEnd] +
                                   flush_type_total_[workerlet::protocol::kWindowUpdate];
            std::fprintf(stderr,
                         "FLUSH syscalls=%llu samples=%llu avg=%.2f"
                         " types(head=%llu body=%llu end=%llu"
                         " win=%llu other=%llu)\n",
                         static_cast<unsigned long long>(flush_syscall_total_),
                         static_cast<unsigned long long>(flush_syscall_samples_),
                         static_cast<double>(flush_syscall_total_) / flush_syscall_samples_,
                         static_cast<unsigned long long>(
                             flush_type_total_[workerlet::protocol::kResponseHead]),
                         static_cast<unsigned long long>(
                             flush_type_total_[workerlet::protocol::kResponseBody]),
                         static_cast<unsigned long long>(
                             flush_type_total_[workerlet::protocol::kResponseEnd]),
                         static_cast<unsigned long long>(
                             flush_type_total_[workerlet::protocol::kWindowUpdate]),
                         static_cast<unsigned long long>(flush_syscall_total_ - named));
        }
    }
    pump_pending_tail_terminals();
    pump_channels();
    if (outbound_.drained()) {
        pump_response_output();
    }
    update_poll();
}

void WorkerRuntime::flush_blocking() {
    // Startup path: the descriptor is still in blocking mode, so
    // the writer's single call sends everything buffered. The writer
    // reads the full WriterOpaque — handing it the bare fd pointer
    // aliases past an int and trips UBSan's invalid-bool load on the
    // diag flag.
    WriterOpaque opaque;
    opaque.fd = fd_;
    opaque.calls = 0;
    opaque.diag = false;
    opaque.io = io_;
    outbound_.flush(runtime_writer, &opaque);
}

void WorkerRuntime::update_poll() {
    if (shutting_down_ || !poll_started_ || uv_is_closing(reinterpret_cast<uv_handle_t*>(&poll_))) {
        return;
    }
    int events = UV_READABLE;
    if (!outbound_.drained()) {
        events |= UV_WRITABLE;
    }
    // Re-arming an unchanged uv_poll_t invalidates pending kqueue events
    // for this fd. A writable callback must not erase a same-batch read.
    if (events == poll_events_)
        return;
    poll_events_ = events;
    uv_poll_start(&poll_, poll_events_, poll_callback);
}

} // namespace worker
} // namespace workerlet
