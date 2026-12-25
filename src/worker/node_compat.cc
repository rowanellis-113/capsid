// workerlet v0.7.0 nodejs_compat and service_worker_syntax runtime bridge.
//
// Enforces:
// - ENV-ISO-01: process.env reads authorized Host env snapshot, never OS getenv;
//   writes live in a per-RequestToken COW overlay cleared when the token dies.
// - NEXTTICK-01: process.nextTick uses JS_EnqueueJob (inherits RequestToken,
//   ALS snapshot, max_jobs_per_turn budget, hard-unwind stop, and cancellation).
// - ALS-ISO-01: AsyncLocalStorage uses JS_GetAsyncLocalSnapshot /
//   JS_SwapAsyncLocalSnapshot on JSContext's tail slot.
// - PROTO-ISO-01: Startup-captured primordials + C-level authoritative checks.
// - V070-DELTA-P2-2: Strict FetchEvent dispatch state machine with C++
//   RequestToken slot and non-enumerable read-only global Binding facades.

#include "worker/node_compat.h"

#include "common/node_builtin_modules.h"
#include "worker/node_zlib.h"
#include "worker/worker_runtime_internal.h"

#include <cstring>
#include <set>

extern "C" {
extern const uint8_t workerlet__node_compat_globals[];
extern const uint32_t workerlet__node_compat_globals_size;
extern const uint8_t workerlet__node_compat_core[];
extern const uint32_t workerlet__node_compat_core_size;
extern const uint8_t workerlet__node_compat_crypto[];
extern const uint32_t workerlet__node_compat_crypto_size;
extern const uint8_t workerlet__node_compat_zlib[];
extern const uint32_t workerlet__node_compat_zlib_size;
extern const uint8_t workerlet__node_compat_stream[];
extern const uint32_t workerlet__node_compat_stream_size;
}

namespace workerlet {
namespace worker {
namespace {

static JSClassID g_compat_holder_class_id = 0;

// ENV-ISO-01 per-request COW overlay caps to bound C++ heap growth outside
// QuickJS js_heap_limit.
static const size_t kMaxEnvCowEntries = 512;
static const size_t kMaxEnvCowBytes = 256u * 1024u;

struct CompatHolder {
    std::shared_ptr<WorkerNodeCompatState::HolderAnchor> anchor;
    explicit CompatHolder(const std::shared_ptr<WorkerNodeCompatState::HolderAnchor>& a)
        : anchor(a) {}
};

void compat_holder_finalizer(JSRuntime*, JSValue val) {
    auto* h = static_cast<CompatHolder*>(JS_GetOpaque(val, g_compat_holder_class_id));
    delete h;
}

WorkerNodeCompatState* get_compat_state(JSValueConst holder_val) {
    auto* h = static_cast<CompatHolder*>(JS_GetOpaque(holder_val, g_compat_holder_class_id));
    return (h && h->anchor) ? h->anchor->state : nullptr;
}

JSValue throw_dom_invalid_state(JSContext* ctx, const char* msg) {
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue dom_exc = JS_GetPropertyStr(ctx, global, "DOMException");
    JS_FreeValue(ctx, global);
    if (JS_IsConstructor(ctx, dom_exc)) {
        JSValue args[2] = {JS_NewString(ctx, msg), JS_NewString(ctx, "InvalidStateError")};
        JSValue err = JS_CallConstructor(ctx, dom_exc, 2, args);
        JS_FreeValue(ctx, args[0]);
        JS_FreeValue(ctx, args[1]);
        JS_FreeValue(ctx, dom_exc);
        if (!JS_IsException(err)) {
            return JS_Throw(ctx, err);
        }
        return JS_EXCEPTION;
    }
    JS_FreeValue(ctx, dom_exc);
    return JS_ThrowTypeError(ctx, "InvalidStateError: %s", msg);
}

JSValue throw_coded_error(JSContext* ctx, const char* code, const char* msg) {
    (void)JS_ThrowTypeError(ctx, "%s", msg);
    JSValue exc = JS_GetException(ctx);
    if (JS_IsObject(exc)) {
        JS_DefinePropertyValueStr(ctx, exc, "code", JS_NewString(ctx, code),
                                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
    }
    return JS_Throw(ctx, exc);
}

// ---- process.env COW native callbacks (ENV-ISO-01) ----
JSValue js_env_get(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv, int,
                   JSValue* func_data) {
    WorkerNodeCompatState* st = get_compat_state(func_data[0]);
    if (!st || argc < 1)
        return JS_UNDEFINED;
    size_t key_len = 0;
    const char* key = JS_ToCStringLen(ctx, &key_len, argv[0]);
    if (!key)
        return JS_EXCEPTION;
    std::string k(key, key_len);
    JS_FreeCString(ctx, key);
    return st->env_get(ctx, k);
}

JSValue js_env_set(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv, int,
                   JSValue* func_data) {
    WorkerNodeCompatState* st = get_compat_state(func_data[0]);
    if (!st || argc < 2)
        return JS_UNDEFINED;
    size_t key_len = 0;
    const char* key = JS_ToCStringLen(ctx, &key_len, argv[0]);
    if (!key)
        return JS_EXCEPTION;
    size_t val_len = 0;
    const char* val = JS_ToCStringLen(ctx, &val_len, argv[1]);
    if (!val) {
        JS_FreeCString(ctx, key);
        return JS_EXCEPTION;
    }
    std::string k(key, key_len);
    std::string v(val, val_len);
    JS_FreeCString(ctx, key);
    JS_FreeCString(ctx, val);
    if (!st->env_set(ctx, k, v)) {
        return JS_EXCEPTION;
    }
    return JS_UNDEFINED;
}

JSValue js_env_has(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv, int,
                   JSValue* func_data) {
    WorkerNodeCompatState* st = get_compat_state(func_data[0]);
    if (!st || argc < 1)
        return JS_FALSE;
    size_t key_len = 0;
    const char* key = JS_ToCStringLen(ctx, &key_len, argv[0]);
    if (!key)
        return JS_EXCEPTION;
    std::string k(key, key_len);
    JS_FreeCString(ctx, key);
    return JS_NewBool(ctx, st->env_has(k));
}

JSValue js_env_delete(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv, int,
                      JSValue* func_data) {
    WorkerNodeCompatState* st = get_compat_state(func_data[0]);
    if (!st || argc < 1)
        return JS_TRUE;
    size_t key_len = 0;
    const char* key = JS_ToCStringLen(ctx, &key_len, argv[0]);
    if (!key)
        return JS_EXCEPTION;
    std::string k(key, key_len);
    JS_FreeCString(ctx, key);
    if (!st->env_delete(ctx, k)) {
        return JS_EXCEPTION;
    }
    return JS_TRUE;
}

JSValue js_env_keys(JSContext* ctx, JSValueConst, int, JSValueConst*, int, JSValue* func_data) {
    WorkerNodeCompatState* st = get_compat_state(func_data[0]);
    if (!st)
        return JS_NewArray(ctx);
    return st->env_keys(ctx);
}

// ---- NEXTTICK-01: process.nextTick via QuickJS JS_EnqueueJob ----
JSValue next_tick_job(JSContext* ctx, int argc, JSValueConst* argv) {
    if (argc < 1 || !JS_IsFunction(ctx, argv[0])) {
        return JS_UNDEFINED;
    }
    JSValue ret = JS_Call(ctx, argv[0], JS_UNDEFINED, 0, nullptr);
    if (JS_IsException(ret)) {
        JSValue exc = JS_GetException(ctx);
        if (JS_IsHardUnwindActive(JS_GetRuntime(ctx)) || JS_IsUncatchableError(exc)) {
            return JS_Throw(ctx, exc);
        }
        WorkerRuntime* w = WorkerRuntime::current_instance();
        if (w && w->handle_scoped_microtask_exception(ctx, exc)) {
            JS_FreeValue(ctx, exc);
            return JS_UNDEFINED;
        }
        return JS_Throw(ctx, exc);
    }
    return ret;
}

JSValue js_enqueue_next_tick(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1 || !JS_IsFunction(ctx, argv[0])) {
        return JS_ThrowTypeError(ctx, "callback must be a function");
    }
    if (JS_EnqueueJob(ctx, next_tick_job, 1, &argv[0]) < 0) {
        return JS_EXCEPTION;
    }
    return JS_UNDEFINED;
}

// ---- ALS-ISO-01: AsyncLocalStorage C++ hooks ----
JSValue js_als_get_snapshot(JSContext* ctx, JSValueConst, int, JSValueConst*) {
    return JS_GetAsyncLocalSnapshot(ctx);
}

JSValue js_als_swap_snapshot(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    JSValue next = argc >= 1 ? JS_DupValue(ctx, argv[0]) : JS_UNDEFINED;
    return JS_SwapAsyncLocalSnapshot(ctx, next);
}

JSValue js_als_is_top_level(JSContext* ctx, JSValueConst, int, JSValueConst*, int,
                            JSValue* func_data) {
    WorkerNodeCompatState* st = get_compat_state(func_data[0]);
    const bool top_level = !st || !st->worker() || st->worker()->is_in_user_top_level_eval();
    return JS_NewBool(ctx, top_level);
}

// ---- node:module & process.getBuiltinModule C++ bridge ----
JSValue js_list_builtin_modules(JSContext* ctx, JSValueConst, int, JSValueConst*) {
    JSValue arr = JS_NewArray(ctx);
    uint32_t idx = 0;
    for (const char* name : workerlet::kSupportedNodeBuiltinModules) {
        const char* bare = name + 5;
        JS_SetPropertyUint32(ctx, arr, idx++, JS_NewString(ctx, bare));
    }
    for (const char* name : workerlet::kUnsupportedNodeBuiltinModules) {
        const char* bare = name + 5;
        JS_SetPropertyUint32(ctx, arr, idx++, JS_NewString(ctx, bare));
    }
    return arr;
}

JSValue js_is_builtin_module(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1 || !JS_IsString(argv[0]))
        return JS_FALSE;
    const char* s = JS_ToCString(ctx, argv[0]);
    if (!s)
        return JS_EXCEPTION;
    const bool ok = workerlet::is_standard_node_builtin(s);
    JS_FreeCString(ctx, s);
    return JS_NewBool(ctx, ok);
}

JSValue js_get_builtin_module(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv, int,
                              JSValue* func_data) {
    WorkerNodeCompatState* st = get_compat_state(func_data[0]);
    if (!st || argc < 1 || !JS_IsString(argv[0]))
        return JS_UNDEFINED;
    const char* s = JS_ToCString(ctx, argv[0]);
    if (!s)
        return JS_EXCEPTION;
    JSValue mod = st->get_builtin_module_object(ctx, s);
    JS_FreeCString(ctx, s);
    return mod;
}

// ---- util/types native JS_GetClassID / tag inspection ----
// Boxed-primitive & SharedArrayBuffer class IDs are captured once from fresh
// intrinsic instances before user code executes (immune to prototype spoofing).
struct BuiltinClassIds {
    bool initialized = false;
    JSClassID sab = 0;
    JSClassID boxed_number = 0;
    JSClassID boxed_string = 0;
    JSClassID boxed_boolean = 0;
    JSClassID boxed_symbol = 0;
    JSClassID boxed_bigint = 0;
};

static BuiltinClassIds g_builtin_class_ids;

void ensure_builtin_class_ids(JSContext* ctx) {
    if (g_builtin_class_ids.initialized)
        return;
    auto probe = [&](const char* expr) -> JSClassID {
        JSValue v =
            JS_Eval(ctx, expr, std::strlen(expr), "<workerlet:classid>", JS_EVAL_TYPE_GLOBAL);
        if (JS_IsException(v)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
            return 0;
        }
        JSClassID id = JS_IsObject(v) ? JS_GetClassID(v) : 0;
        JS_FreeValue(ctx, v);
        return id;
    };
    g_builtin_class_ids.sab =
        probe("typeof SharedArrayBuffer === 'function' ? new SharedArrayBuffer(0) : null");
    g_builtin_class_ids.boxed_number = probe("new Number(0)");
    g_builtin_class_ids.boxed_string = probe("new String('')");
    g_builtin_class_ids.boxed_boolean = probe("new Boolean(false)");
    g_builtin_class_ids.boxed_symbol = probe("Object(Symbol())");
    g_builtin_class_ids.boxed_bigint = probe("Object(0n)");
    g_builtin_class_ids.initialized = true;
}

JSValue js_util_type_check(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 2)
        return JS_FALSE;
    int32_t kind = 0;
    if (JS_ToInt32(ctx, &kind, argv[1]) < 0)
        return JS_EXCEPTION;
    JSValueConst v = argv[0];
    if (!JS_IsObject(v))
        return JS_FALSE;
    const JSClassID cid = JS_GetClassID(v);
    const bool is_sab = g_builtin_class_ids.sab != 0 && cid == g_builtin_class_ids.sab;
    const int ta = JS_GetTypedArrayType(v);
    switch (kind) {
    case 0:
        return JS_NewBool(ctx, JS_IsArrayBuffer(v) || is_sab);
    case 1:
        return JS_NewBool(ctx, JS_IsArrayBuffer(v) && !is_sab);
    case 2:
        return JS_NewBool(ctx, is_sab);
    case 3:
        return JS_NewBool(ctx, ta >= 0);
    case 4:
        return JS_NewBool(ctx, JS_IsDataView(v));
    case 5:
        return JS_NewBool(ctx, ta == JS_TYPED_ARRAY_UINT8);
    case 6:
        return JS_NewBool(ctx, ta == JS_TYPED_ARRAY_UINT8C);
    case 7:
        return JS_NewBool(ctx, ta == JS_TYPED_ARRAY_INT8);
    case 8:
        return JS_NewBool(ctx, ta == JS_TYPED_ARRAY_UINT16);
    case 9:
        return JS_NewBool(ctx, ta == JS_TYPED_ARRAY_INT16);
    case 10:
        return JS_NewBool(ctx, ta == JS_TYPED_ARRAY_UINT32);
    case 11:
        return JS_NewBool(ctx, ta == JS_TYPED_ARRAY_INT32);
    case 12:
        return JS_NewBool(ctx, ta == JS_TYPED_ARRAY_FLOAT32);
    case 13:
        return JS_NewBool(ctx, ta == JS_TYPED_ARRAY_FLOAT64);
    case 14:
        return JS_NewBool(ctx, ta == JS_TYPED_ARRAY_BIG_INT64);
    case 15:
        return JS_NewBool(ctx, ta == JS_TYPED_ARRAY_BIG_UINT64);
    case 16:
        return JS_NewBool(ctx, JS_IsDate(v));
    case 17:
        return JS_NewBool(ctx, JS_IsRegExp(v));
    case 18:
        return JS_NewBool(ctx, JS_IsPromise(v));
    case 19:
        return JS_NewBool(ctx, JS_IsMap(v));
    case 20:
        return JS_NewBool(ctx, JS_IsSet(v));
    case 21:
        return JS_NewBool(ctx, JS_IsWeakMap(v));
    case 22:
        return JS_NewBool(ctx, JS_IsWeakSet(v));
    case 23:
        return JS_NewBool(ctx, JS_IsProxy(v));
    case 24:
        return JS_NewBool(ctx, JS_IsError(v));
    case 25:
        return JS_NewBool(
            ctx,
            (g_builtin_class_ids.boxed_number != 0 && cid == g_builtin_class_ids.boxed_number) ||
                (g_builtin_class_ids.boxed_string != 0 &&
                 cid == g_builtin_class_ids.boxed_string) ||
                (g_builtin_class_ids.boxed_boolean != 0 &&
                 cid == g_builtin_class_ids.boxed_boolean) ||
                (g_builtin_class_ids.boxed_symbol != 0 &&
                 cid == g_builtin_class_ids.boxed_symbol) ||
                (g_builtin_class_ids.boxed_bigint != 0 && cid == g_builtin_class_ids.boxed_bigint));
    case 26:
        return JS_NewBool(ctx, g_builtin_class_ids.boxed_number != 0 &&
                                   cid == g_builtin_class_ids.boxed_number);
    case 27:
        return JS_NewBool(ctx, g_builtin_class_ids.boxed_string != 0 &&
                                   cid == g_builtin_class_ids.boxed_string);
    case 28:
        return JS_NewBool(ctx, g_builtin_class_ids.boxed_boolean != 0 &&
                                   cid == g_builtin_class_ids.boxed_boolean);
    case 29:
        return JS_NewBool(ctx, g_builtin_class_ids.boxed_symbol != 0 &&
                                   cid == g_builtin_class_ids.boxed_symbol);
    case 30:
        return JS_NewBool(ctx, g_builtin_class_ids.boxed_bigint != 0 &&
                                   cid == g_builtin_class_ids.boxed_bigint);
    default:
        return JS_FALSE;
    }
}

// ---- Dynamic C module init callback for node:* ESM imports ----
int node_c_module_init(JSContext* ctx, JSModuleDef* m) {
    WorkerRuntime* w = WorkerRuntime::current_instance();
    if (!w || !w->node_compat())
        return -1;
    JSValue res = w->node_compat()->populate_c_module_exports(ctx, m);
    if (JS_IsException(res))
        return -1;
    JS_FreeValue(ctx, res);
    return 0;
}

// ---- Strict FetchEvent state machine (V070-DELTA-P2-2) ----
struct FetchEventData {
    WorkerRuntime* worker = nullptr;
    uint64_t request_id = 0;
    uint64_t owner_generation = 0;
    bool host_dispatched = false;
    bool dispatching = false;
    bool respond_with_entered = false;
    JSValue request = JS_UNDEFINED;
    JSValue response_promise = JS_UNDEFINED;
    JSValue exec_ctx = JS_UNDEFINED;
};

static JSClassID g_fetch_event_class_id = 0;

void fetch_event_finalizer(JSRuntime* rt, JSValue val) {
    auto* fe = static_cast<FetchEventData*>(JS_GetOpaque(val, g_fetch_event_class_id));
    if (!fe)
        return;
    JS_FreeValueRT(rt, fe->request);
    JS_FreeValueRT(rt, fe->response_promise);
    JS_FreeValueRT(rt, fe->exec_ctx);
    delete fe;
}

void fetch_event_mark(JSRuntime* rt, JSValueConst val, JS_MarkFunc* mark_func) {
    auto* fe = static_cast<FetchEventData*>(JS_GetOpaque(val, g_fetch_event_class_id));
    if (!fe)
        return;
    JS_MarkValue(rt, fe->request, mark_func);
    JS_MarkValue(rt, fe->response_promise, mark_func);
    JS_MarkValue(rt, fe->exec_ctx, mark_func);
}

JSValue js_fetch_event_create_user_state(JSContext* ctx, JSValueConst, int argc,
                                         JSValueConst* argv) {
    if (argc < 1 || !JS_IsObject(argv[0])) {
        return JS_ThrowTypeError(ctx, "FetchEvent init.request must be a Request object");
    }
    JSValue state_obj = JS_NewObjectClass(ctx, g_fetch_event_class_id);
    if (JS_IsException(state_obj))
        return JS_EXCEPTION;
    auto* fe = new (std::nothrow) FetchEventData();
    if (!fe) {
        JS_FreeValue(ctx, state_obj);
        return JS_ThrowOutOfMemory(ctx);
    }
    fe->host_dispatched = false;
    fe->dispatching = false;
    fe->request = JS_DupValue(ctx, argv[0]);
    JS_SetOpaque(state_obj, fe);
    return state_obj;
}

JSValue js_fetch_event_get_request(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "Illegal invocation");
    auto* fe = static_cast<FetchEventData*>(JS_GetOpaque2(ctx, argv[0], g_fetch_event_class_id));
    if (!fe)
        return JS_EXCEPTION;
    return JS_DupValue(ctx, fe->request);
}

JSValue js_fetch_event_respond_with(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "Illegal invocation");
    auto* fe = static_cast<FetchEventData*>(JS_GetOpaque2(ctx, argv[0], g_fetch_event_class_id));
    if (!fe)
        return JS_EXCEPTION;
    if (!fe->host_dispatched || !fe->dispatching) {
        return throw_dom_invalid_state(
            ctx, "FetchEvent.respondWith() may only be called synchronously during fetch dispatch");
    }
    if (fe->respond_with_entered) {
        return throw_dom_invalid_state(ctx, "FetchEvent.respondWith() has already been called");
    }
    if (argc < 2) {
        return JS_ThrowTypeError(ctx, "FetchEvent.respondWith() requires 1 argument");
    }
    fe->respond_with_entered = true;
    JS_FreeValue(ctx, fe->response_promise);
    fe->response_promise = JS_DupValue(ctx, argv[1]);
    return JS_UNDEFINED;
}

JSValue js_fetch_event_wait_until(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "Illegal invocation");
    auto* fe = static_cast<FetchEventData*>(JS_GetOpaque2(ctx, argv[0], g_fetch_event_class_id));
    if (!fe)
        return JS_EXCEPTION;
    if (!fe->host_dispatched || JS_IsUndefined(fe->exec_ctx) || !fe->worker) {
        return throw_dom_invalid_state(
            ctx, "FetchEvent.waitUntil() is invalid on a detached or user-constructed FetchEvent");
    }
    if (argc < 2) {
        return JS_ThrowTypeError(ctx, "FetchEvent.waitUntil() requires 1 argument");
    }
    return WorkerRuntime::invoke_execution_context_wait_until(ctx, fe->exec_ctx, argc - 1,
                                                              argv + 1);
}

JSValue js_fetch_event_pass_through(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "Illegal invocation");
    auto* fe = static_cast<FetchEventData*>(JS_GetOpaque2(ctx, argv[0], g_fetch_event_class_id));
    if (!fe)
        return JS_EXCEPTION;
    return throw_coded_error(
        ctx, "ERR_UNSUPPORTED_OPERATION",
        "FetchEvent.passThroughOnException() is not supported in workerlet (no origin passthrough)");
}

JSValue js_sw_fetch_adapter(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv, int,
                            JSValue* func_data) {
    WorkerNodeCompatState* st = get_compat_state(func_data[0]);
    if (!st || argc < 1) {
        return JS_ThrowTypeError(ctx, "Service Worker fetch adapter requires a Request");
    }
    JSValueConst existing_exec_ctx = argc >= 3 ? argv[2] : JS_UNDEFINED;
    return st->dispatch_service_worker_fetch(ctx, argv[0], existing_exec_ctx);
}

} // namespace

WorkerNodeCompatState::WorkerNodeCompatState(WorkerRuntime* worker)
    : worker_(worker), crypto_quota_(std::make_shared<NodeCryptoQuotaState>()),
      holder_anchor_(std::make_shared<HolderAnchor>()) {
    holder_anchor_->state = this;
}

WorkerNodeCompatState::~WorkerNodeCompatState() {
    if (holder_anchor_) {
        holder_anchor_->state = nullptr;
    }
    if (ctx_) {
        shutdown(ctx_);
    } else if (crypto_quota_) {
        crypto_quota_->shutting_down.store(true, std::memory_order_release);
    }
}

void WorkerNodeCompatState::shutdown(JSContext* ctx) {
    if (holder_anchor_) {
        holder_anchor_->state = nullptr;
    }
    JSContext* active_ctx = ctx ? ctx : ctx_;
    shutdown_node_crypto(active_ctx, crypto_quota_);
    if (!active_ctx)
        return;
    for (auto& kv : module_cache_) {
        JS_FreeValue(active_ctx, kv.second);
    }
    module_cache_.clear();
    JS_FreeValue(active_ctx, sw_has_listeners_fn_);
    sw_has_listeners_fn_ = JS_UNDEFINED;
    JS_FreeValue(active_ctx, sw_dispatch_fn_);
    sw_dispatch_fn_ = JS_UNDEFINED;
    JS_FreeValue(active_ctx, sw_fetch_adapter_);
    sw_fetch_adapter_ = JS_UNDEFINED;
    JS_FreeValue(active_ctx, primordials_);
    primordials_ = JS_UNDEFINED;
    JS_FreeValue(active_ctx, globals_state_);
    globals_state_ = JS_UNDEFINED;
    JS_FreeValue(active_ctx, native_bridge_);
    native_bridge_ = JS_UNDEFINED;
    env_cow_by_generation_.clear();
    ctx_ = nullptr;
}

void WorkerNodeCompatState::clear_request_env(uint64_t token_generation) {
    env_cow_by_generation_.erase(token_generation);
}

JSValue WorkerNodeCompatState::eval_bytecode_slice_export(JSContext* ctx, const uint8_t* bytes,
                                                          uint32_t size, const char* export_name) {
    JSValue mod = QJS_ReadLazyBytecode(ctx, bytes, size, nullptr, nullptr, JS_READ_OBJ_BYTECODE);
    if (JS_IsException(mod))
        return JS_EXCEPTION;
    if (JS_ResolveModule(ctx, mod) < 0) {
        JS_FreeValue(ctx, mod);
        return JS_EXCEPTION;
    }
    JSModuleDef* def = static_cast<JSModuleDef*>(JS_VALUE_GET_PTR(mod));
    JSValue eval_res = JS_EvalFunction(ctx, mod);
    if (JS_IsException(eval_res)) {
        return JS_EXCEPTION;
    }
    JS_FreeValue(ctx, eval_res);
    JSValue ns = JS_GetModuleNamespace(ctx, def);
    if (JS_IsException(ns))
        return JS_EXCEPTION;
    JSValue fn = JS_GetPropertyStr(ctx, ns, export_name);
    JS_FreeValue(ctx, ns);
    return fn;
}

bool WorkerNodeCompatState::init_nodejs_compat(JSContext* ctx, uv_loop_t* loop,
                                               std::string* error) {
    ctx_ = ctx;
    JSRuntime* rt = JS_GetRuntime(ctx);
    if (g_compat_holder_class_id == 0) {
        JS_NewClassID(rt, &g_compat_holder_class_id);
    }
    if (!JS_IsRegisteredClass(rt, g_compat_holder_class_id)) {
        JSClassDef def;
        std::memset(&def, 0, sizeof(def));
        def.class_name = "NodeCompatHolder";
        def.finalizer = compat_holder_finalizer;
        if (JS_NewClass(rt, g_compat_holder_class_id, &def) < 0) {
            *error = "failed to register NodeCompatHolder class";
            return false;
        }
    }

    ensure_builtin_class_ids(ctx);
    auto* holder = new (std::nothrow) CompatHolder(holder_anchor_);
    if (!holder) {
        *error = "out of memory allocating compat holder";
        return false;
    }
    JSValue holder_val = JS_NewObjectClass(ctx, g_compat_holder_class_id);
    if (JS_IsException(holder_val)) {
        delete holder;
        *error = "failed to create compat holder object";
        return false;
    }
    JS_SetOpaque(holder_val, holder);

    native_bridge_ = JS_NewObjectProto(ctx, JS_NULL);
    if (JS_IsException(native_bridge_)) {
        JS_FreeValue(ctx, holder_val);
        *error = "failed to create node_compat native bridge";
        return false;
    }

    const auto def_data = [&](const char* name, JSCFunctionData* fn, int len) -> bool {
        return JS_DefinePropertyValueStr(ctx, native_bridge_, name,
                                         JS_NewCFunctionData(ctx, fn, len, 0, 1, &holder_val),
                                         0) >= 0;
    };
    const auto def_fn = [&](const char* name, JSCFunction* fn, int len) -> bool {
        return JS_DefinePropertyValueStr(ctx, native_bridge_, name,
                                         JS_NewCFunction(ctx, fn, name, len), 0) >= 0;
    };

#if defined(__aarch64__) || defined(_M_ARM64)
    const char* arch_str = "arm64";
#else
    const char* arch_str = "x64";
#endif
    bool ok = def_data("envGet", js_env_get, 1) && def_data("envSet", js_env_set, 2) &&
              def_data("envHas", js_env_has, 1) && def_data("envDelete", js_env_delete, 1) &&
              def_data("envKeys", js_env_keys, 0) &&
              def_fn("enqueueNextTick", js_enqueue_next_tick, 1) &&
              def_fn("alsGetSnapshot", js_als_get_snapshot, 0) &&
              def_fn("alsSwapSnapshot", js_als_swap_snapshot, 1) &&
              def_data("alsIsTopLevel", js_als_is_top_level, 0) &&
              def_fn("listBuiltinModules", js_list_builtin_modules, 0) &&
              def_fn("isBuiltinModule", js_is_builtin_module, 1) &&
              def_data("getBuiltinModule", js_get_builtin_module, 1) &&
              def_fn("utilTypeCheck", js_util_type_check, 2) &&
              JS_DefinePropertyValueStr(ctx, native_bridge_, "arch", JS_NewString(ctx, arch_str),
                                        0) >= 0 &&
              JS_DefinePropertyValueStr(ctx, native_bridge_, "workerletVersion",
                                        JS_NewString(ctx, WORKERLET_RUNTIME_VERSION), 0) >= 0 &&
              install_node_crypto_natives(ctx, loop, native_bridge_, crypto_quota_) &&
              install_node_zlib_natives(ctx, native_bridge_);

    JS_FreeValue(ctx, holder_val);
    if (!ok) {
        *error = "failed to populate node_compat native bridge";
        return false;
    }

    JSValue init_fn =
        eval_bytecode_slice_export(ctx, workerlet__node_compat_globals,
                                   workerlet__node_compat_globals_size, "initNodeCompatGlobals");
    if (JS_IsException(init_fn) || !JS_IsFunction(ctx, init_fn)) {
        JS_FreeValue(ctx, init_fn);
        *error = "failed to load node_compat globals slice";
        return false;
    }
    JSValue args[1] = {native_bridge_};
    globals_state_ = JS_Call(ctx, init_fn, JS_UNDEFINED, 1, args);
    JS_FreeValue(ctx, init_fn);
    if (JS_IsException(globals_state_) || !JS_IsObject(globals_state_)) {
        *error = "failed to evaluate node_compat globals";
        return false;
    }

    primordials_ = JS_GetPropertyStr(ctx, globals_state_, "primordials");
    JSValue buf_mod = JS_GetPropertyStr(ctx, globals_state_, "bufferModule");
    JSValue proc_mod = JS_GetPropertyStr(ctx, globals_state_, "processModule");
    if (JS_IsException(primordials_) || JS_IsException(buf_mod) || JS_IsException(proc_mod)) {
        JS_FreeValue(ctx, buf_mod);
        JS_FreeValue(ctx, proc_mod);
        *error = "failed to extract buffer/process modules";
        return false;
    }
    module_cache_["node:buffer"] = buf_mod;
    module_cache_["node:process"] = proc_mod;
    return true;
}

bool WorkerNodeCompatState::ensure_slice_loaded(JSContext* ctx, const std::string& canonical_name) {
    if (module_cache_.find(canonical_name) != module_cache_.end()) {
        return true;
    }
    if (canonical_name == "node:crypto") {
        if (crypto_loaded_)
            return false;
        crypto_loaded_ = true;
        JSValue init_fn =
            eval_bytecode_slice_export(ctx, workerlet__node_compat_crypto,
                                       workerlet__node_compat_crypto_size, "initNodeCryptoModule");
        if (JS_IsException(init_fn) || !JS_IsFunction(ctx, init_fn)) {
            JS_FreeValue(ctx, init_fn);
            return false;
        }
        JSValue args[3] = {primordials_, native_bridge_, globals_state_};
        JSValue mod = JS_Call(ctx, init_fn, JS_UNDEFINED, 3, args);
        JS_FreeValue(ctx, init_fn);
        if (JS_IsException(mod) || !JS_IsObject(mod)) {
            JS_FreeValue(ctx, mod);
            return false;
        }
        module_cache_["node:crypto"] = mod;
        return true;
    }
    if (canonical_name == "node:zlib") {
        if (zlib_loaded_)
            return false;
        zlib_loaded_ = true;
        JSValue init_fn =
            eval_bytecode_slice_export(ctx, workerlet__node_compat_zlib,
                                       workerlet__node_compat_zlib_size, "initNodeZlibModule");
        if (JS_IsException(init_fn) || !JS_IsFunction(ctx, init_fn)) {
            JS_FreeValue(ctx, init_fn);
            return false;
        }
        JSValue args[3] = {primordials_, native_bridge_, globals_state_};
        JSValue mod = JS_Call(ctx, init_fn, JS_UNDEFINED, 3, args);
        JS_FreeValue(ctx, init_fn);
        if (JS_IsException(mod) || !JS_IsObject(mod)) {
            JS_FreeValue(ctx, mod);
            return false;
        }
        module_cache_["node:zlib"] = mod;
        return true;
    }
    if (canonical_name == "node:stream" || canonical_name == "node:stream/promises" ||
        canonical_name == "node:stream/web" || canonical_name == "node:stream/consumers") {
        if (stream_loaded_)
            return false;
        // node:stream depends on node:events from core slice.
        if (!ensure_slice_loaded(ctx, "node:events"))
            return false;
        stream_loaded_ = true;
        JSValue init_fn =
            eval_bytecode_slice_export(ctx, workerlet__node_compat_stream,
                                       workerlet__node_compat_stream_size, "initNodeStreamModules");
        if (JS_IsException(init_fn) || !JS_IsFunction(ctx, init_fn)) {
            JS_FreeValue(ctx, init_fn);
            return false;
        }
        JSValue args[3] = {primordials_, native_bridge_, globals_state_};
        JSValue map_obj = JS_Call(ctx, init_fn, JS_UNDEFINED, 3, args);
        JS_FreeValue(ctx, init_fn);
        if (JS_IsException(map_obj) || !JS_IsObject(map_obj)) {
            JS_FreeValue(ctx, map_obj);
            return false;
        }
        static constexpr const char* kStreamMods[] = {"node:stream", "node:stream/promises",
                                                      "node:stream/web", "node:stream/consumers"};
        for (const char* k : kStreamMods) {
            JSValue v = JS_GetPropertyStr(ctx, map_obj, k);
            if (!JS_IsUndefined(v) && !JS_IsException(v)) {
                module_cache_[k] = v;
            } else {
                JS_FreeValue(ctx, v);
            }
        }
        JS_FreeValue(ctx, map_obj);
        return module_cache_.find(canonical_name) != module_cache_.end();
    }
    // Otherwise load core modules slice lazily on first access.
    if (!core_loaded_) {
        core_loaded_ = true;
        JSValue init_fn =
            eval_bytecode_slice_export(ctx, workerlet__node_compat_core,
                                       workerlet__node_compat_core_size, "initNodeCoreModules");
        if (JS_IsException(init_fn) || !JS_IsFunction(ctx, init_fn)) {
            JS_FreeValue(ctx, init_fn);
            return false;
        }
        JSValue args[3] = {primordials_, native_bridge_, globals_state_};
        JSValue map_obj = JS_Call(ctx, init_fn, JS_UNDEFINED, 3, args);
        JS_FreeValue(ctx, init_fn);
        if (JS_IsException(map_obj) || !JS_IsObject(map_obj)) {
            JS_FreeValue(ctx, map_obj);
            return false;
        }
        JSPropertyEnum* props = nullptr;
        uint32_t count = 0;
        if (JS_GetOwnPropertyNames(ctx, &props, &count, map_obj,
                                   JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
            for (uint32_t i = 0; i < count; ++i) {
                const char* key = JS_AtomToCString(ctx, props[i].atom);
                if (key) {
                    JSValue val = JS_GetProperty(ctx, map_obj, props[i].atom);
                    if (!JS_IsException(val)) {
                        module_cache_[key] = val;
                    }
                    JS_FreeCString(ctx, key);
                }
            }
            JS_FreePropertyEnum(ctx, props, count);
        }
        JS_FreeValue(ctx, map_obj);
    }
    return module_cache_.find(canonical_name) != module_cache_.end();
}

JSValue WorkerNodeCompatState::get_builtin_module_object(JSContext* ctx, const char* specifier) {
    if (!specifier || !specifier[0])
        return JS_UNDEFINED;
    std::string canonical;
    if (workerlet::classify_node_builtin_specifier(specifier, &canonical) !=
        workerlet::NodeBuiltinKind::kSupported) {
        return JS_UNDEFINED;
    }
    if (!ensure_slice_loaded(ctx, canonical)) {
        return JS_UNDEFINED;
    }
    auto it = module_cache_.find(canonical);
    if (it == module_cache_.end())
        return JS_UNDEFINED;
    return JS_DupValue(ctx, it->second);
}

JSModuleDef* WorkerNodeCompatState::load_esm_module(JSContext* ctx, const char* canonical_name) {
    if (!canonical_name || !ensure_slice_loaded(ctx, canonical_name)) {
        return nullptr;
    }
    auto it = module_cache_.find(canonical_name);
    if (it == module_cache_.end())
        return nullptr;
    JSValue mod_obj = it->second;

    JSModuleDef* m = JS_NewCModule(ctx, canonical_name, node_c_module_init);
    if (!m)
        return nullptr;

    JSPropertyEnum* props = nullptr;
    uint32_t count = 0;
    if (JS_GetOwnPropertyNames(ctx, &props, &count, mod_obj,
                               JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) < 0) {
        return nullptr;
    }
    bool ok = true;
    for (uint32_t i = 0; i < count; ++i) {
        const char* prop_name = JS_AtomToCString(ctx, props[i].atom);
        if (!prop_name || JS_AddModuleExport(ctx, m, prop_name) < 0) {
            ok = false;
        }
        if (prop_name)
            JS_FreeCString(ctx, prop_name);
        if (!ok)
            break;
    }
    JS_FreePropertyEnum(ctx, props, count);
    return ok ? m : nullptr;
}

JSValue WorkerNodeCompatState::populate_c_module_exports(JSContext* ctx, JSModuleDef* m) {
    JSAtom name_atom = JS_GetModuleName(ctx, m);
    const char* name_c = JS_AtomToCString(ctx, name_atom);
    JS_FreeAtom(ctx, name_atom);
    if (!name_c)
        return JS_EXCEPTION;
    std::string canonical(name_c);
    JS_FreeCString(ctx, name_c);

    auto it = module_cache_.find(canonical);
    if (it == module_cache_.end()) {
        return JS_ThrowReferenceError(ctx, "node module unavailable: %s", canonical.c_str());
    }
    JSValue mod_obj = it->second;
    JSPropertyEnum* props = nullptr;
    uint32_t count = 0;
    if (JS_GetOwnPropertyNames(ctx, &props, &count, mod_obj,
                               JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) < 0) {
        return JS_EXCEPTION;
    }
    bool ok = true;
    for (uint32_t i = 0; i < count; ++i) {
        const char* prop_name = JS_AtomToCString(ctx, props[i].atom);
        JSValue val = JS_GetProperty(ctx, mod_obj, props[i].atom);
        if (!prop_name || JS_IsException(val) || JS_SetModuleExport(ctx, m, prop_name, val) < 0) {
            JS_FreeValue(ctx, val);
            ok = false;
        }
        if (prop_name)
            JS_FreeCString(ctx, prop_name);
        if (!ok)
            break;
    }
    JS_FreePropertyEnum(ctx, props, count);
    return ok ? JS_UNDEFINED : JS_EXCEPTION;
}

// ---- ENV-ISO-01 implementation ----
JSValue WorkerNodeCompatState::env_get(JSContext* ctx, const std::string& key) {
    const RequestToken* tok = worker_->active_token();
    if (tok != nullptr) {
        auto it = env_cow_by_generation_.find(tok->generation);
        if (it != env_cow_by_generation_.end()) {
            auto kv = it->second.entries.find(key);
            if (kv != it->second.entries.end()) {
                if (!kv->second.present)
                    return JS_UNDEFINED;
                return JS_NewStringLen(ctx, kv->second.value.data(), kv->second.value.size());
            }
        }
    }
    const auto& base = worker_->authorized_env_entries();
    for (const auto& entry : base) {
        if (entry.first == key) {
            return JS_NewStringLen(ctx, entry.second.data(), entry.second.size());
        }
    }
    return JS_UNDEFINED;
}

bool WorkerNodeCompatState::env_set(JSContext* ctx, const std::string& key,
                                    const std::string& value) {
    const RequestToken* tok = worker_->active_token();
    if (tok == nullptr) {
        JS_ThrowTypeError(ctx, "process.env is read-only during top-level module evaluation");
        return false;
    }
    EnvCowOverlay& overlay = env_cow_by_generation_[tok->generation];
    const size_t new_entry_bytes = key.size() + value.size();
    auto it = overlay.entries.find(key);
    if (it != overlay.entries.end()) {
        const size_t old_entry_bytes =
            key.size() + (it->second.present ? it->second.value.size() : 0);
        const size_t next_bytes = overlay.bytes - old_entry_bytes + new_entry_bytes;
        if (next_bytes > kMaxEnvCowBytes) {
            (void)JS_ThrowRangeError(ctx, "process.env per-request byte limit exceeded");
            JSValue exc = JS_GetException(ctx);
            if (JS_IsObject(exc)) {
                JS_DefinePropertyValueStr(ctx, exc, "code", JS_NewString(ctx, "ERR_OUT_OF_RANGE"),
                                          JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
            }
            (void)JS_Throw(ctx, exc);
            return false;
        }
        overlay.bytes = next_bytes;
        it->second.present = true;
        it->second.value = value;
        return true;
    }
    if (overlay.entries.size() >= kMaxEnvCowEntries || new_entry_bytes > kMaxEnvCowBytes ||
        overlay.bytes > kMaxEnvCowBytes - new_entry_bytes) {
        (void)JS_ThrowRangeError(ctx, "process.env per-request quota exceeded");
        JSValue exc = JS_GetException(ctx);
        if (JS_IsObject(exc)) {
            JS_DefinePropertyValueStr(ctx, exc, "code", JS_NewString(ctx, "ERR_OUT_OF_RANGE"),
                                      JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
        }
        (void)JS_Throw(ctx, exc);
        return false;
    }
    EnvCowEntry entry;
    entry.present = true;
    entry.value = value;
    overlay.entries.emplace(key, std::move(entry));
    overlay.bytes += new_entry_bytes;
    return true;
}

bool WorkerNodeCompatState::env_has(const std::string& key) {
    const RequestToken* tok = worker_->active_token();
    if (tok != nullptr) {
        auto it = env_cow_by_generation_.find(tok->generation);
        if (it != env_cow_by_generation_.end()) {
            auto kv = it->second.entries.find(key);
            if (kv != it->second.entries.end())
                return kv->second.present;
        }
    }
    const auto& base = worker_->authorized_env_entries();
    for (const auto& entry : base) {
        if (entry.first == key)
            return true;
    }
    return false;
}

bool WorkerNodeCompatState::env_delete(JSContext* ctx, const std::string& key) {
    const RequestToken* tok = worker_->active_token();
    if (tok == nullptr) {
        JS_ThrowTypeError(ctx, "process.env is read-only during top-level module evaluation");
        return false;
    }
    EnvCowOverlay& overlay = env_cow_by_generation_[tok->generation];
    auto it = overlay.entries.find(key);
    if (it != overlay.entries.end()) {
        if (it->second.present) {
            overlay.bytes -= it->second.value.size();
            it->second.value.clear();
            it->second.present = false;
        }
        return true;
    }
    if (overlay.entries.size() >= kMaxEnvCowEntries || key.size() > kMaxEnvCowBytes ||
        overlay.bytes > kMaxEnvCowBytes - key.size()) {
        (void)JS_ThrowRangeError(ctx, "process.env per-request quota exceeded");
        JSValue exc = JS_GetException(ctx);
        if (JS_IsObject(exc)) {
            JS_DefinePropertyValueStr(ctx, exc, "code", JS_NewString(ctx, "ERR_OUT_OF_RANGE"),
                                      JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
        }
        (void)JS_Throw(ctx, exc);
        return false;
    }
    EnvCowEntry tombstone;
    tombstone.present = false;
    overlay.entries.emplace(key, std::move(tombstone));
    overlay.bytes += key.size();
    return true;
}

JSValue WorkerNodeCompatState::env_keys(JSContext* ctx) {
    std::set<std::string> keys;
    for (const auto& kv : worker_->authorized_env_entries()) {
        keys.insert(kv.first);
    }
    const RequestToken* tok = worker_->active_token();
    if (tok != nullptr) {
        auto it = env_cow_by_generation_.find(tok->generation);
        if (it != env_cow_by_generation_.end()) {
            for (const auto& kv : it->second.entries) {
                if (kv.second.present)
                    keys.insert(kv.first);
                else
                    keys.erase(kv.first);
            }
        }
    }
    JSValue arr = JS_NewArray(ctx);
    uint32_t idx = 0;
    for (const std::string& k : keys) {
        JS_SetPropertyUint32(ctx, arr, idx++, JS_NewStringLen(ctx, k.data(), k.size()));
    }
    return arr;
}

// ---- Service Worker syntax (V070-DELTA-P2-2, real Event/EventTarget) ----
bool WorkerNodeCompatState::init_service_worker_syntax(JSContext* ctx, std::string* error) {
    ctx_ = ctx;
    JSRuntime* rt = JS_GetRuntime(ctx);
    if (g_compat_holder_class_id == 0) {
        JS_NewClassID(rt, &g_compat_holder_class_id);
    }
    if (!JS_IsRegisteredClass(rt, g_compat_holder_class_id)) {
        JSClassDef def;
        std::memset(&def, 0, sizeof(def));
        def.class_name = "NodeCompatHolder";
        def.finalizer = compat_holder_finalizer;
        if (JS_NewClass(rt, g_compat_holder_class_id, &def) < 0) {
            *error = "failed to register compat holder class";
            return false;
        }
    }
    if (g_fetch_event_class_id == 0) {
        JS_NewClassID(rt, &g_fetch_event_class_id);
    }
    if (!JS_IsRegisteredClass(rt, g_fetch_event_class_id)) {
        JSClassDef def;
        std::memset(&def, 0, sizeof(def));
        def.class_name = "RuntimeFetchEventState";
        def.finalizer = fetch_event_finalizer;
        def.gc_mark = fetch_event_mark;
        if (JS_NewClass(rt, g_fetch_event_class_id, &def) < 0) {
            *error = "failed to register RuntimeFetchEventState class";
            return false;
        }
    }

    // Install genuine Event-subclass FetchEvent and transparent EventTarget
    // observer using startup-captured intrinsics (PROTO-ISO-01, WHATWG DOM).
    static const char kInitSwJs[] = R"JS(
(function(createUserState, getRequest, respondWith, waitUntil, passThrough, dispatchTrusted) {
  const IntrinsicEvent = globalThis.Event;
  const IntrinsicEventTarget = globalThis.EventTarget;
  const IntrinsicWeakMap = globalThis.WeakMap;
  const IntrinsicSet = globalThis.Set;
  const IntrinsicTypeError = globalThis.TypeError;
  const IntrinsicString = globalThis.String;
  const IntrinsicSymbolToStringTag = globalThis.Symbol.toStringTag;
  const IntrinsicReflectApply = globalThis.Reflect.apply;
  const IntrinsicObjectDefineProperty = globalThis.Object.defineProperty;
  const IntrinsicObjectGetPrototypeOf = globalThis.Object.getPrototypeOf;
  const addListener = IntrinsicEventTarget.prototype.addEventListener;
  const removeListener = IntrinsicEventTarget.prototype.removeEventListener;
  const dispatchEventFn =
    typeof dispatchTrusted === 'function' ? dispatchTrusted : IntrinsicEventTarget.prototype.dispatchEvent;
  const stopImmediateProp = IntrinsicEvent.prototype.stopImmediatePropagation;
  const wmGet = IntrinsicWeakMap.prototype.get;
  const wmSet = IntrinsicWeakMap.prototype.set;
  const setAdd = IntrinsicSet.prototype.add;
  const setDelete = IntrinsicSet.prototype.delete;

  const states = new IntrinsicWeakMap();
  const internalToken = {};
  const fetchCapture = new IntrinsicSet();
  const fetchBubble = new IntrinsicSet();

  class FetchEvent extends IntrinsicEvent {
    constructor(type, init) {
      if (arguments.length === 3 && init === internalToken) {
        super(type);
        wmSet.call(states, this, arguments[2]);
        return;
      }
      if (arguments.length < 2 || init === null || typeof init !== 'object') {
        throw new IntrinsicTypeError('FetchEvent requires (type, { request })');
      }
      const req = init.request;
      if (req === null || typeof req !== 'object') {
        throw new IntrinsicTypeError('FetchEvent init.request must be a Request object');
      }
      super(type, init);
      wmSet.call(states, this, createUserState(req));
    }
    get [IntrinsicSymbolToStringTag]() {
      return 'FetchEvent';
    }
    get request() {
      const st = wmGet.call(states, this);
      if (!st) throw new IntrinsicTypeError('Illegal invocation');
      return getRequest(st);
    }
    respondWith(response) {
      const st = wmGet.call(states, this);
      if (!st) throw new IntrinsicTypeError('Illegal invocation');
      const res = arguments.length === 0 ? respondWith(st) : respondWith(st, response);
      // Service Workers §4.6.7 step 5: stop propagation and immediate propagation once claimed.
      stopImmediateProp.call(this);
      return res;
    }
    waitUntil(promise) {
      const st = wmGet.call(states, this);
      if (!st) throw new IntrinsicTypeError('Illegal invocation');
      return arguments.length === 0 ? waitUntil(st) : waitUntil(st, promise);
    }
    passThroughOnException() {
      const st = wmGet.call(states, this);
      if (!st) throw new IntrinsicTypeError('Illegal invocation');
      return passThrough(st);
    }
  }

  function isCaptureOption(options) {
    if (options !== null && (typeof options === 'object' || typeof options === 'function')) {
      return !!options.capture;
    }
    return !!options;
  }

  const globalProto = IntrinsicObjectGetPrototypeOf(globalThis);
  const hostTarget = globalProto || globalThis;
  IntrinsicObjectDefineProperty(hostTarget, 'addEventListener', {
    value: function addEventListener(type, listener, options) {
      const target = this === undefined || this === null ? globalThis : this;
      const res = IntrinsicReflectApply(addListener, target, arguments);
      if (
        target === globalThis &&
        IntrinsicString(type) === 'fetch' &&
        listener !== null &&
        listener !== undefined &&
        (typeof listener === 'function' || typeof listener === 'object')
      ) {
        setAdd.call(isCaptureOption(options) ? fetchCapture : fetchBubble, listener);
      }
      return res;
    },
    writable: true,
    configurable: true,
    enumerable: true,
  });
  IntrinsicObjectDefineProperty(hostTarget, 'removeEventListener', {
    value: function removeEventListener(type, listener, options) {
      const target = this === undefined || this === null ? globalThis : this;
      const res = IntrinsicReflectApply(removeListener, target, arguments);
      if (
        target === globalThis &&
        IntrinsicString(type) === 'fetch' &&
        listener !== null &&
        listener !== undefined
      ) {
        setDelete.call(isCaptureOption(options) ? fetchCapture : fetchBubble, listener);
      }
      return res;
    },
    writable: true,
    configurable: true,
    enumerable: true,
  });

  IntrinsicObjectDefineProperty(globalThis, 'FetchEvent', {
    value: FetchEvent,
    writable: true,
    configurable: true,
    enumerable: false,
  });

  return {
    hasFetchListeners() {
      return fetchCapture.size > 0 || fetchBubble.size > 0;
    },
    dispatchFetch(nativeState) {
      const ev = new FetchEvent('fetch', internalToken, nativeState);
      IntrinsicReflectApply(dispatchEventFn, globalThis, [ev]);
    },
  };
})
)JS";

    JSValue init_fn =
        JS_Eval(ctx, kInitSwJs, sizeof(kInitSwJs) - 1, "<workerlet:sw-init>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(init_fn)) {
        *error = "failed to compile service_worker_syntax initializer";
        return false;
    }
    JSValue dispatch_trusted = JS_UNDEFINED;
    if (worker_ && worker_->tjs_runtime()) {
        JSValue core = TJS_GetInternalCore(worker_->tjs_runtime());
        dispatch_trusted = JS_GetPropertyStr(ctx, core, "dispatchTrustedEvent");
        if (JS_IsException(dispatch_trusted)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
            dispatch_trusted = JS_UNDEFINED;
        }
    }
    JSValue native_args[6] = {
        JS_NewCFunction(ctx, js_fetch_event_create_user_state, "createUserState", 1),
        JS_NewCFunction(ctx, js_fetch_event_get_request, "getRequest", 1),
        JS_NewCFunction(ctx, js_fetch_event_respond_with, "respondWith", 2),
        JS_NewCFunction(ctx, js_fetch_event_wait_until, "waitUntil", 2),
        JS_NewCFunction(ctx, js_fetch_event_pass_through, "passThrough", 1),
        dispatch_trusted,
    };
    JSValue sw_api = JS_Call(ctx, init_fn, JS_UNDEFINED, 6, native_args);
    JS_FreeValue(ctx, init_fn);
    for (int i = 0; i < 6; ++i) {
        JS_FreeValue(ctx, native_args[i]);
    }
    if (JS_IsException(sw_api)) {
        *error = "failed to initialize service_worker_syntax runtime";
        return false;
    }
    sw_has_listeners_fn_ = JS_GetPropertyStr(ctx, sw_api, "hasFetchListeners");
    sw_dispatch_fn_ = JS_GetPropertyStr(ctx, sw_api, "dispatchFetch");
    JS_FreeValue(ctx, sw_api);
    if (!JS_IsFunction(ctx, sw_has_listeners_fn_) || !JS_IsFunction(ctx, sw_dispatch_fn_)) {
        *error = "service_worker_syntax initializer returned invalid hooks";
        return false;
    }

    auto* holder = new (std::nothrow) CompatHolder(holder_anchor_);
    if (!holder) {
        *error = "out of memory allocating sw holder";
        return false;
    }
    JSValue holder_val = JS_NewObjectClass(ctx, g_compat_holder_class_id);
    if (JS_IsException(holder_val)) {
        delete holder;
        *error = "failed to allocate sw holder object";
        return false;
    }
    JS_SetOpaque(holder_val, holder);
    sw_fetch_adapter_ = JS_NewCFunctionData(ctx, js_sw_fetch_adapter, 1, 0, 1, &holder_val);
    JS_FreeValue(ctx, holder_val);

    JSValue global = JS_GetGlobalObject(ctx);
    // Mount declared Trusted Binding facades as non-enumerable, read-only,
    // non-configurable globals (never mount env vars on globalThis!).
    if (!worker_->mount_service_worker_global_bindings(ctx, global, error)) {
        JS_FreeValue(ctx, global);
        return false;
    }
    JS_FreeValue(ctx, global);
    return !JS_IsException(sw_fetch_adapter_);
}

bool WorkerNodeCompatState::has_fetch_listeners() const {
    if (!ctx_ || !JS_IsFunction(ctx_, sw_has_listeners_fn_))
        return false;
    JSValue r = JS_Call(ctx_, sw_has_listeners_fn_, JS_UNDEFINED, 0, nullptr);
    if (JS_IsException(r)) {
        JS_FreeValue(ctx_, JS_GetException(ctx_));
        return false;
    }
    const bool has = JS_ToBool(ctx_, r) > 0;
    JS_FreeValue(ctx_, r);
    return has;
}

JSValue WorkerNodeCompatState::get_service_worker_fetch_adapter(JSContext* ctx) {
    return JS_DupValue(ctx, sw_fetch_adapter_);
}

JSValue WorkerNodeCompatState::dispatch_service_worker_fetch(JSContext* ctx, JSValueConst request,
                                                             JSValueConst existing_exec_ctx) {
    RequestToken* tok = worker_->active_token();
    if (!tok) {
        return throw_dom_invalid_state(ctx, "No active request for FetchEvent dispatch");
    }
    JSValue exec_ctx = JS_UNDEFINED;
    if (worker_->is_execution_context(existing_exec_ctx)) {
        exec_ctx = JS_DupValue(ctx, existing_exec_ctx);
    } else {
        exec_ctx = worker_->create_execution_context_for_sw(tok->request_id, tok->generation);
        if (JS_IsException(exec_ctx)) {
            return JS_EXCEPTION;
        }
    }
    JSValue state_obj = JS_NewObjectClass(ctx, g_fetch_event_class_id);
    if (JS_IsException(state_obj)) {
        JS_FreeValue(ctx, exec_ctx);
        return JS_EXCEPTION;
    }

    auto* fe = new (std::nothrow) FetchEventData();
    if (!fe) {
        JS_FreeValue(ctx, exec_ctx);
        JS_FreeValue(ctx, state_obj);
        return JS_ThrowOutOfMemory(ctx);
    }
    fe->worker = worker_;
    fe->request_id = tok->request_id;
    fe->owner_generation = tok->generation;
    fe->host_dispatched = true;
    fe->dispatching = true;
    fe->respond_with_entered = false;
    fe->request = JS_DupValue(ctx, request);
    fe->exec_ctx = exec_ctx;
    JS_SetOpaque(state_obj, fe);

    JSValue dispatch_res = JS_Call(ctx, sw_dispatch_fn_, JS_UNDEFINED, 1, &state_obj);
    // End of synchronous dispatch window (V070-DELTA-P2-2).
    fe->dispatching = false;
    if (JS_IsException(dispatch_res)) {
        JS_FreeValue(ctx, state_obj);
        return JS_EXCEPTION;
    }
    JS_FreeValue(ctx, dispatch_res);

    if (!fe->respond_with_entered) {
        JS_FreeValue(ctx, state_obj);
        return JS_ThrowTypeError(ctx, "FetchEvent listener did not call event.respondWith()");
    }
    JSValue resp = JS_DupValue(ctx, fe->response_promise);
    JS_FreeValue(ctx, state_obj);
    return resp;
}

} // namespace worker
} // namespace workerlet
