// Binding v1 §7.6: the neutral-value structured clone between the User
// and Binding Runtimes. Every allowed value round-trips; getters are
// never executed; functions, promises, symbols, cycles, Map/Set/Weak
// collections, Error/RegExp/class instances, proxies and oversized
// inputs all fail closed.

#include "worker/binding_rpc.h"
#include "worker/binding_rpc_ledger.h"
#include "worker/encoding_tables.h"
#include "worker/fetch_helpers.h"
#include "worker/lazy_global.h"
extern "C" {
#include "quickjs-turbo.h"
#include "tjs.h"
extern const uint8_t workerlet__bootstrap[];
extern const uint32_t workerlet__bootstrap_size;
extern const uint8_t workerlet__binding_bridge[];
extern const uint32_t workerlet__binding_bridge_size;
}

#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

namespace {

void fail(const std::string& message) {
    std::cerr << "test-binding-rpc: " << message << std::endl;
    std::exit(1);
}

void require(bool condition, const char* message) {
    if (!condition) {
        fail(message);
    }
}

int noop_bootstrap(TJSRuntime* runtime, JSContext* ctx, void* opaque) {
    (void)runtime;
    (void)opaque;
    JSValue global = JS_GetGlobalObject(ctx);
    JS_SetPropertyStr(ctx, global, "dispatchEvent", JS_NewCFunction(ctx, NULL, "dispatchEvent", 1));
    JS_SetPropertyStr(
        ctx, global, "PromiseRejectionEvent",
        JS_NewCFunction2(ctx, NULL, "PromiseRejectionEvent", 0, JS_CFUNC_constructor, 0));
    JS_FreeValue(ctx, global);
    return 0;
}

class RuntimeFixture {
  public:
    RuntimeFixture() {
        TJSRunOptions options;
        TJS_DefaultOptions(&options);
        options.skip_run_main = true;
        options.bootstrap = noop_bootstrap;
        runtime_ = TJS_NewRuntimeOptions(&options);
        require(runtime_ != NULL, "runtime creation failed");
        ctx_ = TJS_GetJSContext(runtime_);
    }

    ~RuntimeFixture() { TJS_FreeRuntime(runtime_); }

    JSContext* ctx() const { return ctx_; }

    JSValue eval(const std::string& source) const {
        JSValue result =
            JS_Eval(ctx_, source.c_str(), source.size(), "<test>", JS_EVAL_TYPE_GLOBAL);
        if (JS_IsException(result)) {
            JSValue exception = JS_GetException(ctx_);
            const char* text = JS_ToCString(ctx_, exception);
            fail(std::string("JS exception: ") + (text ? text : "?"));
        }
        return result;
    }

    void require_clone(const std::string& source, const char* label) const {
        JSValue value = eval(source);
        workerlet::NeutralValue neutral;
        std::string error;
        require(workerlet::neutral_from_js(ctx_, value, &neutral, &error),
                (std::string(label) + " was rejected: " + error).c_str());
        JS_FreeValue(ctx_, value);
        JSValue round = workerlet::neutral_to_js(ctx_, neutral);
        require(!JS_IsException(round), (std::string(label) + " round-trip failed").c_str());
        JS_FreeValue(ctx_, round);
    }

    void require_rejected(const std::string& source, const char* needle, const char* label) const {
        JSValue value = eval(source);
        workerlet::NeutralValue neutral;
        std::string error;
        require(!workerlet::neutral_from_js(ctx_, value, &neutral, &error) && !error.empty(),
                (std::string(label) + " was accepted").c_str());
        require(error.find(needle) != std::string::npos,
                (std::string(label) + " error '" + error + "' does not mention '" + needle + "'")
                    .c_str());
        JS_FreeValue(ctx_, value);
    }

  private:
    TJSRuntime* runtime_ = NULL;
    JSContext* ctx_ = NULL;
};

void test_allowed_values_round_trip() {
    RuntimeFixture fixture;
    fixture.require_clone("undefined", "undefined");
    fixture.require_clone("null", "null");
    fixture.require_clone("true", "boolean true");
    fixture.require_clone("false", "boolean false");
    fixture.require_clone("42.5", "number");
    fixture.require_clone("0", "zero");
    fixture.require_clone("9007199254740991n", "bigint");
    fixture.require_clone("'hello'", "string");
    fixture.require_clone("''", "empty string");
    fixture.require_clone("new Date(1700000000000)", "date");
    fixture.require_clone("[1, 'two', [3, null]]", "nested array");
    fixture.require_clone("[]", "empty array");
    fixture.require_clone("({ a: 1, b: 'x', c: { d: [true] } })", "nested object");
    fixture.require_clone("({})", "empty object");
    fixture.require_clone("Object.assign(Object.create(null), { key: 'value' })",
                          "null-prototype object");
    fixture.require_clone("new Uint8Array([1, 2, 3])", "uint8 array");

    // Round-trip byte fidelity: an ArrayBuffer survives with its bytes.
    JSValue bytes = fixture.eval("new Uint8Array([255, 0, 128]).buffer");
    workerlet::NeutralValue neutral;
    std::string error;
    require(workerlet::neutral_from_js(fixture.ctx(), bytes, &neutral, &error),
            "arraybuffer clone failed");
    JS_FreeValue(fixture.ctx(), bytes);
    require(neutral.bytes.size() == 3 && neutral.bytes[0] == 255 && neutral.bytes[1] == 0 &&
                neutral.bytes[2] == 128,
            "arraybuffer bytes are wrong");
}

void test_rejected_values_fail_closed() {
    RuntimeFixture fixture;
    fixture.require_rejected("() => 1", "function", "function");
    fixture.require_rejected("Promise.resolve(1)", "promise", "promise");
    fixture.require_rejected("Symbol('x')", "symbol", "symbol");
    fixture.require_rejected("const a = {}; a.self = a; a", "cyclic", "cycle");
    fixture.require_rejected("const a2 = []; a2.push(a2); a2", "cyclic", "array cycle");
    fixture.require_rejected("new Map([['a', 1]])", "Map", "map");
    fixture.require_rejected("new Set([1])", "Set", "set");
    fixture.require_rejected("new WeakMap()", "WeakMap", "weak map");
    fixture.require_rejected("new WeakSet()", "WeakSet", "weak set");
    fixture.require_rejected("new Error('boom')", "Error", "error");
    fixture.require_rejected("/regex/", "RegExp", "regexp");
    fixture.require_rejected("class Thing { constructor() { this.x = 1; } }; new Thing()", "class",
                             "class instance");
    fixture.require_rejected("new Proxy({}, {})", "Proxy", "proxy");
    fixture.require_rejected("new Int32Array([1])", "class", "non-byte typed array");
    fixture.require_rejected(
        "Object.defineProperty({}, 'x', { get() { return 1; }, enumerable: true })", "accessor",
        "accessor property");
    // The getter must never execute: the marker proves it.
    JSValue marker =
        fixture.eval("globalThis.__getterRan = false;"
                     "Object.defineProperty({}, 'x', { get() {"
                     "  globalThis.__getterRan = true; return 1; }, enumerable: true })");
    workerlet::NeutralValue neutral;
    std::string error;
    require(!workerlet::neutral_from_js(fixture.ctx(), marker, &neutral, &error),
            "accessor property was accepted");
    JS_FreeValue(fixture.ctx(), marker);
    JSValue ran = fixture.eval("globalThis.__getterRan");
    int ran_value = 0;
    JS_ToInt32(fixture.ctx(), &ran_value, ran);
    JS_FreeValue(fixture.ctx(), ran);
    require(ran_value == 0, "clone executed a getter");

    JSValue array_marker =
        fixture.eval("globalThis.__arrayGetterRan = false;"
                     "(() => { const arrayWithGetter = [1];"
                     "Object.defineProperty(arrayWithGetter, '0', { get() {"
                     "  globalThis.__arrayGetterRan = true; return 1; }, enumerable: true });"
                     "return arrayWithGetter; })()");
    error.clear();
    require(!workerlet::neutral_from_js(fixture.ctx(), array_marker, &neutral, &error) &&
                error.find("accessor") != std::string::npos,
            "array accessor property was accepted");
    JS_FreeValue(fixture.ctx(), array_marker);
    JSValue array_ran = fixture.eval("globalThis.__arrayGetterRan");
    JS_ToInt32(fixture.ctx(), &ran_value, array_ran);
    JS_FreeValue(fixture.ctx(), array_ran);
    require(ran_value == 0, "clone executed an array getter");

    fixture.require_rejected("(() => { const key = Symbol('secret'); const value = {};"
                             " value[key] = 1; return value; })()",
                             "symbol", "symbol-keyed property");

    // Native type predicates must remain authoritative even when untrusted
    // code replaces the corresponding globals.
    fixture.require_rejected("(() => { const value = new Proxy({}, {});"
                             " globalThis.Proxy = function() {}; return value; })()",
                             "Proxy", "proxy after global replacement");
    fixture.require_rejected("(() => { const value = new Map([['x', 1]]);"
                             " globalThis.Map = function() {}; return value; })()",
                             "Map", "map after global replacement");

    JSValue date =
        fixture.eval("globalThis.__dateMethodRan = false;"
                     "(() => { const value = new Date(1700000000000);"
                     " value.getTime = () => { globalThis.__dateMethodRan = true; return 0; };"
                     " return value; })()");
    error.clear();
    require(workerlet::neutral_from_js(fixture.ctx(), date, &neutral, &error) &&
                neutral.kind == workerlet::NeutralValue::Kind::kDate &&
                neutral.date_ms == 1700000000000.0,
            "Date clone did not read the internal slot");
    JS_FreeValue(fixture.ctx(), date);
    JSValue date_ran = fixture.eval("globalThis.__dateMethodRan");
    JS_ToInt32(fixture.ctx(), &ran_value, date_ran);
    JS_FreeValue(fixture.ctx(), date_ran);
    require(ran_value == 0, "Date clone executed an overridden method");
}

void test_call_ids_use_full_width_biguint64() {
    RuntimeFixture fixture;
    const std::uint64_t values[] = {
        1,
        UINT64_C(0x7fffffffffffffff),
        UINT64_C(0x8000000000000000),
        UINT64_MAX,
    };
    for (std::uint64_t expected : values) {
        JSValue encoded = workerlet::binding_call_id_to_js(fixture.ctx(), expected);
        require(!JS_IsException(encoded) && JS_IsBigInt(encoded),
                "call id was not encoded as BigUint64");
        std::uint64_t decoded = 0;
        require(workerlet::binding_call_id_from_js(fixture.ctx(), encoded, &decoded) &&
                    decoded == expected,
                "call id lost bits in the JS callback round trip");
        JS_FreeValue(fixture.ctx(), encoded);
    }
    JSValue zero = JS_NewBigUint64(fixture.ctx(), 0);
    std::uint64_t decoded = 9;
    require(!workerlet::binding_call_id_from_js(fixture.ctx(), zero, &decoded),
            "reserved call id zero was accepted");
    JS_FreeValue(fixture.ctx(), zero);
}

void test_neutral_to_js_propagates_conversion_errors() {
    RuntimeFixture fixture;

    workerlet::NeutralValue huge;
    huge.kind = workerlet::NeutralValue::Kind::kBigInt;
    huge.bigint = "1234567890123456789012345678901234567890";
    JSValue exact = workerlet::neutral_to_js(fixture.ctx(), huge);
    require(!JS_IsException(exact) && JS_IsBigInt(exact),
            "large neutral bigint was not reconstructed");
    const char* text = JS_ToCString(fixture.ctx(), exact);
    require(text != NULL && huge.bigint == text, "large neutral bigint lost precision");
    if (text != NULL) {
        JS_FreeCString(fixture.ctx(), text);
    }
    JS_FreeValue(fixture.ctx(), exact);

    workerlet::NeutralValue invalid;
    invalid.kind = workerlet::NeutralValue::Kind::kBigInt;
    invalid.bigint = "not-a-decimal";
    JSValue rejected = workerlet::neutral_to_js(fixture.ctx(), invalid);
    require(JS_IsException(rejected), "invalid neutral bigint was converted to undefined");
    JSValue exception = JS_GetException(fixture.ctx());
    JS_FreeValue(fixture.ctx(), exception);

    workerlet::NeutralValue nested;
    nested.kind = workerlet::NeutralValue::Kind::kArray;
    nested.array.push_back(invalid);
    rejected = workerlet::neutral_to_js(fixture.ctx(), nested);
    require(JS_IsException(rejected), "nested neutral conversion swallowed a child exception");
    exception = JS_GetException(fixture.ctx());
    JS_FreeValue(fixture.ctx(), exception);
}

void test_limits_fail_closed() {
    RuntimeFixture fixture;
    // Depth: 65 nested arrays.
    std::string deep = "0";
    for (int i = 0; i < 65; ++i) {
        deep = "[" + deep + "]";
    }
    fixture.require_rejected(deep, "depth", "deep value");
    std::string deep_ok = "0";
    for (int i = 0; i < 64; ++i) {
        deep_ok = "[" + deep_ok + "]";
    }
    JSValue ok_value = fixture.eval(deep_ok);
    workerlet::NeutralValue ok_neutral;
    std::string error;
    require(workerlet::neutral_from_js(fixture.ctx(), ok_value, &ok_neutral, &error),
            "64-deep value was rejected");
    JS_FreeValue(fixture.ctx(), ok_value);
}

void test_object_key_ordering_and_duplicates() {
    RuntimeFixture fixture;
    JSValue value = fixture.eval("({ z: 1, a: 2, m: 3 })");
    workerlet::NeutralValue neutral;
    std::string error;
    require(workerlet::neutral_from_js(fixture.ctx(), value, &neutral, &error),
            "object clone failed");
    JS_FreeValue(fixture.ctx(), value);
    require(neutral.object.size() == 3 && neutral.object[0].first == "z" &&
                neutral.object[1].first == "a" && neutral.object[2].first == "m",
            "object key order was not preserved");
}

void test_remote_error_structured_and_tamper_proof() {
    RuntimeFixture source;
    RuntimeFixture target;

    // Install minimal DOMException + QuotaExceededError + AbortSignal surfaces
    // mirroring workerlet's bootstrap before capturing intrinsics.
    const char* setup_js =
        "class FakeDOMException extends Error {"
        "  #name; #message;"
        "  constructor(message = '', name = 'Error') {"
        "    super(String(message)); this.#name = String(name); this.#message = String(message);"
        "  }"
        "  get name() { return this.#name; }"
        "  get message() { return this.#message; }"
        "}"
        "globalThis.DOMException = FakeDOMException;"
        "class FakeQuotaExceededError extends FakeDOMException {"
        "  #quota; #requested;"
        "  static _capture(v) {"
        "    if (v === null || typeof v !== 'object' || !(#quota in v)) return null;"
        "    return { message: v.message, quota: v.#quota, requested: v.#requested };"
        "  }"
        "  constructor(message = '', opts = {}) {"
        "    super(message, 'QuotaExceededError');"
        "    this.#quota = opts.quota ?? null; this.#requested = opts.requested ?? null;"
        "  }"
        "  get quota() { return this.#quota; }"
        "  get requested() { return this.#requested; }"
        "}"
        "globalThis.QuotaExceededError = FakeQuotaExceededError;"
        "class FakeAbortSignal {"
        "  #aborted = false; #reason = undefined; #listeners = new Set();"
        "  get aborted() { return this.#aborted; }"
        "  get reason() { return this.#reason; }"
        "  _abort(r) { this.#aborted = true; this.#reason = r; for (const fn of [...this.#listeners]) fn(); }"
        "  addEventListener(t, fn) { if (t === 'abort') this.#listeners.add(fn); }"
        "  removeEventListener(t, fn) { if (t === 'abort') this.#listeners.delete(fn); }"
        "}"
        "globalThis.EventTarget = { prototype: FakeAbortSignal.prototype };"
        "globalThis.AbortSignal = FakeAbortSignal;";
    JS_FreeValue(source.ctx(), source.eval(setup_js));
    JS_FreeValue(target.ctx(), target.eval(setup_js));

    workerlet::BindingRpcIntrinsics src_intrinsics;
    workerlet::BindingRpcIntrinsics dst_intrinsics;
    require(workerlet::capture_binding_rpc_intrinsics(source.ctx(), &src_intrinsics),
            "capture source intrinsics failed");
    require(workerlet::capture_binding_rpc_intrinsics(target.ctx(), &dst_intrinsics),
            "capture target intrinsics failed");

    // Mutate globals after capture: intrinsics must remain immune.
    JS_FreeValue(
        target.ctx(),
        target.eval("globalThis.__origTypeError = TypeError;"
                    "globalThis.__origRangeError = RangeError;"
                    "globalThis.__origDOMException = DOMException;"
                    "globalThis.__origQuotaExceededError = QuotaExceededError;"
                    "globalThis.TypeError = function() { throw new Error('tampered'); };"
                    "globalThis.DOMException = function() { throw new Error('tampered'); };"));

    // Native Error subclasses round-trip cleanly.
    struct Case {
        const char* expr;
        workerlet::RemoteErrorKind kind;
        const char* expected_msg;
        const char* check_expr;
    };
    const Case cases[] = {
        {"new TypeError('bad type')", workerlet::RemoteErrorKind::kTypeError, "bad type",
         "(e instanceof __origTypeError) && e.message === 'bad type'"},
        {"new RangeError('out of bounds')", workerlet::RemoteErrorKind::kRangeError,
         "out of bounds", "(e instanceof __origRangeError) && e.message === 'out of bounds'"},
        {"new SyntaxError('bad json')", workerlet::RemoteErrorKind::kSyntaxError, "bad json",
         "e.name === 'SyntaxError' && e.message === 'bad json'"},
        {"new DOMException('timed out', 'TimeoutError')", workerlet::RemoteErrorKind::kDOMException,
         "timed out",
         "(e instanceof __origDOMException) && e.name === 'TimeoutError' && e.message === 'timed out'"},
        {"new QuotaExceededError('too big', { quota: 64, requested: 128 })",
         workerlet::RemoteErrorKind::kQuotaExceededError, "too big",
         "(e instanceof __origQuotaExceededError) && e.quota === 64 && e.requested === 128 && e.message === 'too big'"},
    };
    for (std::size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        JSValue src_err = source.eval(cases[i].expr);
        workerlet::RemoteErrorInfo info;
        workerlet::capture_remote_error(source.ctx(), src_err, &src_intrinsics, "fallback", &info);
        JS_FreeValue(source.ctx(), src_err);
        require(info.kind == cases[i].kind, "remote error kind mismatch");
        require(info.message == cases[i].expected_msg, "remote error message mismatch");
        JSValue mat = workerlet::materialize_remote_error(target.ctx(), info, &dst_intrinsics);
        require(!JS_IsException(mat), "materialize_remote_error threw");
        JSValue global = JS_GetGlobalObject(target.ctx());
        JS_SetPropertyStr(target.ctx(), global, "e", mat);
        JS_FreeValue(target.ctx(), global);
        JSValue ok = target.eval(cases[i].check_expr);
        require(JS_ToBool(target.ctx(), ok) == 1, "materialized error failed check");
        JS_FreeValue(target.ctx(), ok);
    }

    // Hostile getter on Error.message and Proxy rejection must NEVER execute.
    JSValue hostile = source.eval(
        "globalThis.__errGetterRan = false;"
        "(() => { const err = new Error('ignored');"
        "  Object.defineProperty(err, 'message', { get() { globalThis.__errGetterRan = true; return 'pwn'; }, configurable: true });"
        "  return err; })()");
    workerlet::RemoteErrorInfo hostile_info;
    workerlet::capture_remote_error(source.ctx(), hostile, &src_intrinsics, "safe-fallback",
                                    &hostile_info);
    JS_FreeValue(source.ctx(), hostile);
    require(hostile_info.message == "safe-fallback", "hostile error getter did not fall back");
    JSValue ran = source.eval("globalThis.__errGetterRan");
    require(JS_ToBool(source.ctx(), ran) == 0, "capture_remote_error executed hostile getter");
    JS_FreeValue(source.ctx(), ran);

    JSValue proxy_err =
        source.eval("globalThis.__proxyTrapRan = false;"
                    "new Proxy({}, { get() { globalThis.__proxyTrapRan = true; return 'x'; } })");
    workerlet::RemoteErrorInfo proxy_info;
    workerlet::capture_remote_error(source.ctx(), proxy_err, &src_intrinsics, "proxy-fallback",
                                    &proxy_info);
    JS_FreeValue(source.ctx(), proxy_err);
    require(proxy_info.message == "proxy-fallback", "proxy error did not fall back");
    JSValue trap_ran = source.eval("globalThis.__proxyTrapRan");
    require(JS_ToBool(source.ctx(), trap_ran) == 0, "capture_remote_error triggered proxy trap");
    JS_FreeValue(source.ctx(), trap_ran);

    // Message truncation at kMaxRemoteErrorMessageBytes must not split UTF-8.
    JSValue huge = source.eval("'a'.repeat(5000)");
    workerlet::RemoteErrorInfo huge_info;
    workerlet::capture_remote_error(source.ctx(), huge, &src_intrinsics, "fallback", &huge_info);
    JS_FreeValue(source.ctx(), huge);
    require(huge_info.message.size() == workerlet::kMaxRemoteErrorMessageBytes,
            "oversized remote error message was not truncated to limit");

    // BindingCallOptions strict validation + owned signal survival across GC.
    workerlet::BindingCallOptions opts;
    std::string opt_err;
    JSValue valid_opts = source.eval("({ timeoutMs: 250, signal: new AbortSignal() })");
    require(workerlet::parse_binding_call_options(source.ctx(), valid_opts, &src_intrinsics, &opts,
                                                  &opt_err),
            ("valid options rejected: " + opt_err).c_str());
    require(opts.has_timeout_ms && opts.timeout_ms == 250 && opts.has_signal,
            "valid options did not decode fields");
    // Drop the options object completely and run GC; owned `opts.signal` must
    // remain valid until explicitly released by free_binding_call_options.
    JS_FreeValue(source.ctx(), valid_opts);
    JS_RunGC(JS_GetRuntime(source.ctx()));
    bool signal_aborted = true;
    require(workerlet::binding_signal_is_aborted(source.ctx(), opts.signal, &src_intrinsics,
                                                 &signal_aborted) &&
                !signal_aborted,
            "owned options.signal did not survive container collection");
    workerlet::free_binding_call_options(source.ctx(), &opts);

    const char* bad_opts[] = {
        "123",
        "[]",
        "new Proxy({}, {})",
        "({ unknownKey: 1 })",
        "({ timeoutMs: -1 })",
        "({ timeoutMs: NaN })",
        "({ timeoutMs: Infinity })",
        "({ timeoutMs: '100' })",
        "({ signal: { aborted: false } })",
        "({ signal: new AbortSignal(), timeoutMs: -1 })",
        "({ signal: new AbortSignal(), extraBadKey: 1 })",
        "Object.defineProperty({}, 'timeoutMs', { get() { globalThis.__optGetter = true; return 10; }, enumerable: true })",
    };
    JS_FreeValue(source.ctx(), source.eval("globalThis.__optGetter = false;"));
    for (std::size_t i = 0; i < sizeof(bad_opts) / sizeof(bad_opts[0]); ++i) {
        JSValue bad = source.eval(bad_opts[i]);
        opt_err.clear();
        require(!workerlet::parse_binding_call_options(source.ctx(), bad, &src_intrinsics, &opts,
                                                       &opt_err) &&
                    !opt_err.empty(),
                (std::string("bad options accepted: ") + bad_opts[i]).c_str());
        require(!opts.has_signal && JS_IsUndefined(opts.signal),
                "failed parse leaked signal ownership");
        JS_FreeValue(source.ctx(), bad);
    }
    JSValue opt_ran = source.eval("globalThis.__optGetter");
    require(JS_ToBool(source.ctx(), opt_ran) == 0, "parse_binding_call_options executed getter");
    JS_FreeValue(source.ctx(), opt_ran);

    // Abort reason round-trip (DOMException, plain object, uncloneable fallback).
    JSValue dom_abort = source.eval("new DOMException('user cancel', 'AbortError')");
    workerlet::BindingAbortReason reason;
    workerlet::capture_abort_reason(source.ctx(), dom_abort, &src_intrinsics, &reason);
    JS_FreeValue(source.ctx(), dom_abort);
    require(reason.kind == workerlet::BindingAbortReason::Kind::kRemoteError &&
                reason.error.name == "AbortError" && reason.error.message == "user cancel",
            "DOMException abort reason lost structured metadata");

    JSValue plain_abort = source.eval("({ code: 'STOP', n: 7 })");
    workerlet::capture_abort_reason(source.ctx(), plain_abort, &src_intrinsics, &reason);
    JS_FreeValue(source.ctx(), plain_abort);
    require(reason.kind == workerlet::BindingAbortReason::Kind::kNeutralValue,
            "plain object abort reason was not cloned as NeutralValue");

    JSValue bad_abort = source.eval("() => {}");
    workerlet::capture_abort_reason(source.ctx(), bad_abort, &src_intrinsics, &reason);
    JS_FreeValue(source.ctx(), bad_abort);
    require(reason.kind == workerlet::BindingAbortReason::Kind::kDefaultAbort,
            "uncloneable abort reason did not fall back to default AbortError");

    // Materialize all three abort-reason variants in the target runtime and
    // verify add/remove listener + read_reason helpers directly.
    {
        workerlet::BindingAbortReason def_reason;
        JSValue mat_def =
            workerlet::materialize_abort_reason(target.ctx(), def_reason, &dst_intrinsics);
        require(!JS_IsException(mat_def) && JS_IsObject(mat_def), "materialize default abort");
        JSValue g = JS_GetGlobalObject(target.ctx());
        JS_SetPropertyStr(target.ctx(), g, "__matDef", mat_def);
        JS_FreeValue(target.ctx(), g);
        JSValue chk = target.eval(
            "(__matDef instanceof __origDOMException) && __matDef.name === 'AbortError'");
        require(JS_ToBool(target.ctx(), chk) == 1, "default abort reason is AbortError");
        JS_FreeValue(target.ctx(), chk);

        workerlet::BindingAbortReason err_reason;
        err_reason.kind = workerlet::BindingAbortReason::Kind::kRemoteError;
        err_reason.error =
            workerlet::RemoteErrorInfo::make_dom_exception("TimeoutError", "custom-timeout");
        JSValue mat_err =
            workerlet::materialize_abort_reason(target.ctx(), err_reason, &dst_intrinsics);
        require(!JS_IsException(mat_err), "materialize remote error abort");
        g = JS_GetGlobalObject(target.ctx());
        JS_SetPropertyStr(target.ctx(), g, "__matErr", mat_err);
        JS_FreeValue(target.ctx(), g);
        chk = target.eval(
            "(__matErr instanceof __origDOMException) && __matErr.name === 'TimeoutError' && "
            "__matErr.message === 'custom-timeout'");
        require(JS_ToBool(target.ctx(), chk) == 1, "remote error abort reason mismatch");
        JS_FreeValue(target.ctx(), chk);

        workerlet::BindingAbortReason val_reason;
        val_reason.kind = workerlet::BindingAbortReason::Kind::kNeutralValue;
        val_reason.value.kind = workerlet::NeutralValue::Kind::kString;
        val_reason.value.string.assign("A\0B", 3);
        JSValue mat_val =
            workerlet::materialize_abort_reason(target.ctx(), val_reason, &dst_intrinsics);
        require(!JS_IsException(mat_val) && JS_IsString(mat_val), "materialize value abort");
        g = JS_GetGlobalObject(target.ctx());
        JS_SetPropertyStr(target.ctx(), g, "__matVal", mat_val);
        JS_FreeValue(target.ctx(), g);
        chk = target.eval("__matVal.length === 3 && __matVal.charCodeAt(1) === 0");
        require(JS_ToBool(target.ctx(), chk) == 1, "value abort reason preserved embedded NUL");
        JS_FreeValue(target.ctx(), chk);

        JSValue sig_pair = source.eval("globalThis.__abortCalls = 0;"
                                       "(() => { const s = new AbortSignal();"
                                       "  const fn = () => { globalThis.__abortCalls++; };"
                                       "  return [s, fn]; })()");
        JSValue sig = JS_GetPropertyUint32(source.ctx(), sig_pair, 0);
        JSValue fn = JS_GetPropertyUint32(source.ctx(), sig_pair, 1);
        JS_FreeValue(source.ctx(), sig_pair);
        require(
            workerlet::binding_signal_add_abort_listener(source.ctx(), sig, fn, &src_intrinsics),
            "add abort listener failed");
        workerlet::binding_signal_remove_abort_listener(source.ctx(), sig, fn, &src_intrinsics);
        require(
            workerlet::binding_signal_add_abort_listener(source.ctx(), sig, fn, &src_intrinsics),
            "re-add abort listener failed");
        JSValue sg = JS_GetGlobalObject(source.ctx());
        JS_SetPropertyStr(source.ctx(), sg, "__testSig", JS_DupValue(source.ctx(), sig));
        JS_FreeValue(source.ctx(), sg);
        JS_FreeValue(source.ctx(), source.eval("__testSig._abort('stop-now');"));
        JSValue calls_val = source.eval("globalThis.__abortCalls");
        int calls_i = 0;
        JS_ToInt32(source.ctx(), &calls_i, calls_val);
        JS_FreeValue(source.ctx(), calls_val);
        require(calls_i == 1, "abort listener did not fire exactly once");
        JSValue read_reason = JS_UNDEFINED;
        require(workerlet::binding_signal_read_reason(source.ctx(), sig, &src_intrinsics,
                                                      &read_reason) &&
                    JS_IsString(read_reason),
                "binding_signal_read_reason failed");
        JS_FreeValue(source.ctx(), read_reason);
        JS_FreeValue(source.ctx(), sig);
        JS_FreeValue(source.ctx(), fn);
    }

    // T4: NUL-embedded option key must fail closed as unknown option.
    {
        JSValue nul_opt = source.eval("({ ['timeoutMs\\u0000evil']: 10 })");
        opt_err.clear();
        require(!workerlet::parse_binding_call_options(source.ctx(), nul_opt, &src_intrinsics,
                                                       &opts, &opt_err),
                "NUL-embedded option key must be rejected");
        JS_FreeValue(source.ctx(), nul_opt);
    }

    workerlet::free_binding_rpc_intrinsics(source.ctx(), &src_intrinsics);
    workerlet::free_binding_rpc_intrinsics(target.ctx(), &dst_intrinsics);
}

struct IncrementalCloneLedgerCtx {
    workerlet::BindingRpcLedger* ledger = nullptr;
    std::uint64_t request_id = 1;
    std::string binding_id = "svc";
    std::size_t reserved = 0;
    std::size_t calls = 0;
};

bool test_reserve_clone_bytes(std::size_t delta, std::string* error, void* opaque) {
    IncrementalCloneLedgerCtx* ctx = static_cast<IncrementalCloneLedgerCtx*>(opaque);
    ++ctx->calls;
    workerlet::BindingQuotaError qerr = workerlet::BindingQuotaError::kOk;
    if (!ctx->ledger->reserve_bytes(ctx->request_id, ctx->binding_id, delta, &qerr)) {
        if (error != nullptr) {
            *error = workerlet::binding_quota_error_message(qerr);
        }
        return false;
    }
    ctx->reserved += delta;
    return true;
}

void test_neutral_byte_estimation_and_incremental_reservation() {
    // 1. Direct coverage of estimate_neutral_value_bytes across all kinds,
    // including variable-length HTTP Request/Response metadata, headers, and
    // RpcHandleProxy method tables (R2/F3).
    workerlet::NeutralValue undef_v;
    require(workerlet::estimate_neutral_value_bytes(undef_v) == 1, "undefined weight");
    workerlet::NeutralValue num_v;
    num_v.kind = workerlet::NeutralValue::Kind::kNumber;
    require(workerlet::estimate_neutral_value_bytes(num_v) == 8, "number weight");
    workerlet::NeutralValue str_v;
    str_v.kind = workerlet::NeutralValue::Kind::kString;
    str_v.string = "hello";
    require(workerlet::estimate_neutral_value_bytes(str_v) == 6, "string weight");
    workerlet::NeutralValue big_v;
    big_v.kind = workerlet::NeutralValue::Kind::kBigInt;
    big_v.bigint = "1234567890";
    require(workerlet::estimate_neutral_value_bytes(big_v) == 18, "bigint weight");
    workerlet::NeutralValue bytes_v;
    bytes_v.kind = workerlet::NeutralValue::Kind::kBytes;
    bytes_v.bytes.assign(128, 0xAB);
    require(workerlet::estimate_neutral_value_bytes(bytes_v) == 128, "bytes weight");

    workerlet::NeutralValue req_short;
    req_short.kind = workerlet::NeutralValue::Kind::kRequestProxy;
    req_short.request.url = "https://a.test/";
    req_short.request.method = "GET";
    req_short.request.credentials = "same-origin";
    req_short.request.redirect = "follow";
    req_short.request.headers.push_back(std::make_pair(std::string("x-k"), std::string("v")));

    workerlet::NeutralValue req_long = req_short;
    req_long.request.url += std::string(100, 'u');
    req_long.request.has_mode = true;
    req_long.request.mode = "cors";
    req_long.request.headers.push_back(
        std::make_pair(std::string("x-long-header"), std::string(500, 'h')));
    req_long.request.body_kind = 1;
    req_long.request.inline_bytes.assign(200, 0x11);
    const std::size_t w_req_short = workerlet::estimate_neutral_value_bytes(req_short);
    const std::size_t w_req_long = workerlet::estimate_neutral_value_bytes(req_long);
    const std::size_t expected_req_delta = 100 + 4 + (13 + 500 + 16) + 200;
    require(w_req_long - w_req_short == expected_req_delta,
            "HTTP Request header/url/mode/inline delta mismatch");

    workerlet::NeutralValue res_short;
    res_short.kind = workerlet::NeutralValue::Kind::kResponseProxy;
    res_short.response.status = 200;
    res_short.response.status_text = "OK";
    res_short.response.type = "default";
    workerlet::NeutralValue res_long = res_short;
    res_long.response.url = "https://cdn.test/object";
    res_long.response.headers.push_back(
        std::make_pair(std::string("set-cookie"), std::string(300, 'c')));
    res_long.response.body_kind = 2; // stream proxy
    const std::size_t w_res_short = workerlet::estimate_neutral_value_bytes(res_short);
    const std::size_t w_res_long = workerlet::estimate_neutral_value_bytes(res_long);
    const std::size_t expected_res_delta = res_long.response.url.size() + (10 + 300 + 16) + 16;
    require(w_res_long - w_res_short == expected_res_delta,
            "HTTP Response header/url/stream delta mismatch");

    workerlet::NeutralValue handle_v;
    handle_v.kind = workerlet::NeutralValue::Kind::kRpcHandleProxy;
    handle_v.handle_methods.push_back("alpha");
    handle_v.handle_methods.push_back("betaLongMethod");
    require(workerlet::estimate_neutral_value_bytes(handle_v) == 32 + (5 + 16) + (14 + 16),
            "RpcHandleProxy method name weights mismatch");

    // 2. Incremental byte reservation during structured clone enforces 3-tier
    // byte limits BEFORE completing native allocation and matches estimated
    // weight byte-for-byte.
    RuntimeFixture rt;
    workerlet::BindingRpcLimits limits;
    limits.max_bytes_per_request = 160;
    limits.max_bytes_per_binding = 320;
    limits.max_bytes_per_worker = 640;
    workerlet::BindingRpcLedger ledger(limits);

    IncrementalCloneLedgerCtx ok_ctx;
    ok_ctx.ledger = &ledger;
    workerlet::BindingCloneHooks hooks;
    hooks.reserve_bytes = test_reserve_clone_bytes;
    hooks.opaque = &ok_ctx;

    JSValue fit_js = rt.eval("({ tag: 'ok', arr: [1, 2, 'abc'], raw: new Uint8Array(40) })");
    workerlet::NeutralValue fit_nv;
    std::string err;
    require(workerlet::neutral_from_js_ex(rt.ctx(), fit_js, &fit_nv, &err, &hooks),
            ("fitting object rejected: " + err).c_str());
    JS_FreeValue(rt.ctx(), fit_js);
    const std::size_t est_fit = workerlet::estimate_neutral_value_bytes(fit_nv);
    require(ok_ctx.reserved == est_fit,
            "incremental reserved bytes must equal estimate_neutral_value_bytes");
    require(ledger.request_counts(1).bytes == est_fit &&
                ledger.binding_counts("svc").bytes == est_fit &&
                ledger.worker_counts().bytes == est_fit,
            "all three ledger tiers reflect exact reserved bytes");
    ledger.release_bytes(1, "svc", ok_ctx.reserved);
    require(ledger.empty(), "ledger empty after releasing fit clone bytes");

    // Oversized object aborts mid-clone when incremental reservation crosses 160B.
    IncrementalCloneLedgerCtx fail_ctx;
    fail_ctx.ledger = &ledger;
    hooks.opaque = &fail_ctx;
    JSValue big_js =
        rt.eval("({ a: new Uint8Array(100), b: new Uint8Array(100), c: new Uint8Array(100) })");
    workerlet::NeutralValue big_nv;
    err.clear();
    require(!workerlet::neutral_from_js_ex(rt.ctx(), big_js, &big_nv, &err, &hooks),
            "oversized incremental clone must fail closed");
    JS_FreeValue(rt.ctx(), big_js);
    require(err.find("byte quota") != std::string::npos, "expected byte quota diagnostic");
    require(fail_ctx.reserved <= 160, "incremental reservation never exceeded 160B cap");
    ledger.release_bytes(1, "svc", fail_ctx.reserved);
    require(ledger.empty(), "ledger empty after rollback of failed mid-clone reservation");
}

// T4: Strings with embedded NUL code units and plain objects with empty or
// NUL-containing keys must round-trip losslessly code-unit for code-unit.
void test_string_and_object_key_fidelity() {
    RuntimeFixture fixture;
    JSContext* ctx = fixture.ctx();

    // 1. Embedded NUL strings: [65, 0, 66], [0], [0, 65, 0], and multi-byte UTF-8.
    JSValue str_in =
        fixture.eval("[String.fromCharCode(65, 0, 66), '\\u0000', '\\u0000A\\u0000', '你好🚀']");
    workerlet::NeutralValue str_nv;
    std::string err;
    require(workerlet::neutral_from_js(ctx, str_in, &str_nv, &err),
            ("embedded-NUL string clone failed: " + err).c_str());
    JS_FreeValue(ctx, str_in);
    require(str_nv.kind == workerlet::NeutralValue::Kind::kArray && str_nv.array.size() == 4,
            "string array shape mismatch");
    require(str_nv.array[0].string.size() == 3 && str_nv.array[0].string[0] == 'A' &&
                str_nv.array[0].string[1] == '\0' && str_nv.array[0].string[2] == 'B',
            "neutral string truncated at embedded NUL");
    require(str_nv.array[1].string.size() == 1 && str_nv.array[1].string[0] == '\0',
            "single NUL string lost");
    require(str_nv.array[2].string.size() == 3 && str_nv.array[2].string[0] == '\0' &&
                str_nv.array[2].string[1] == 'A' && str_nv.array[2].string[2] == '\0',
            "leading/trailing NUL string lost");

    JSValue str_out = workerlet::neutral_to_js(ctx, str_nv);
    require(!JS_IsException(str_out), "embedded-NUL string materialization failed");
    JSValue global = JS_GetGlobalObject(ctx);
    JS_SetPropertyStr(ctx, global, "__strOut", str_out);
    JS_FreeValue(ctx, global);
    JSValue str_ok =
        fixture.eval("(() => {"
                     "  const units = (s) => Array.from(s, (c) => c.charCodeAt(0));"
                     "  const u0 = units(__strOut[0]);"
                     "  const u1 = units(__strOut[1]);"
                     "  const u2 = units(__strOut[2]);"
                     "  return u0.length === 3 && u0[0] === 65 && u0[1] === 0 && u0[2] === 66 &&"
                     "         u1.length === 1 && u1[0] === 0 &&"
                     "         u2.length === 3 && u2[0] === 0 && u2[1] === 65 && u2[2] === 0 &&"
                     "         __strOut[3] === '你好🚀';"
                     "})()");
    require(JS_ToBool(ctx, str_ok) == 1, "round-tripped strings lost embedded NUL or UTF-8");
    JS_FreeValue(ctx, str_ok);

    // 2. Plain objects with empty key "" and NUL-embedded keys.
    JSValue obj_in =
        fixture.eval("({ '': 7, name: 'demo', ['a\\u0000b']: 99, ['\\u0000']: 'nul-val' })");
    workerlet::NeutralValue obj_nv;
    err.clear();
    require(workerlet::neutral_from_js(ctx, obj_in, &obj_nv, &err),
            ("special-key object clone failed: " + err).c_str());
    JS_FreeValue(ctx, obj_in);
    require(obj_nv.kind == workerlet::NeutralValue::Kind::kObject && obj_nv.object.size() == 4,
            "special-key object dropped keys");
    require(obj_nv.object[0].first.empty() && obj_nv.object[0].second.number == 7.0,
            "empty key lost in NeutralValue");
    require(obj_nv.object[1].first == "name" && obj_nv.object[1].second.string == "demo",
            "name key mismatch in NeutralValue");
    require(obj_nv.object[2].first.size() == 3 && obj_nv.object[2].first[0] == 'a' &&
                obj_nv.object[2].first[1] == '\0' && obj_nv.object[2].first[2] == 'b' &&
                obj_nv.object[2].second.number == 99.0,
            "NUL-embedded object key truncated in NeutralValue");
    require(obj_nv.object[3].first.size() == 1 && obj_nv.object[3].first[0] == '\0' &&
                obj_nv.object[3].second.string == "nul-val",
            "single-NUL object key lost in NeutralValue");

    JSValue obj_out = workerlet::neutral_to_js(ctx, obj_nv);
    require(!JS_IsException(obj_out), "special-key object materialization failed");
    global = JS_GetGlobalObject(ctx);
    JS_SetPropertyStr(ctx, global, "__objOut", obj_out);
    JS_FreeValue(ctx, global);
    JSValue obj_ok = fixture.eval(
        "(() => {"
        "  const keys = Object.keys(__objOut);"
        "  return keys.length === 4 &&"
        "         keys[0] === '' && __objOut[''] === 7 &&"
        "         keys[1] === 'name' && __objOut.name === 'demo' &&"
        "         keys[2] === 'a\\u0000b' && keys[2].length === 3 && __objOut['a\\u0000b'] === 99 &&"
        "         keys[3] === '\\u0000' && keys[3].length === 1 && __objOut['\\u0000'] === 'nul-val';"
        "})()");
    require(JS_ToBool(ctx, obj_ok) == 1, "round-tripped object lost empty or NUL-embedded keys");
    JS_FreeValue(ctx, obj_ok);
}

// T1/R2: Exact-fit vs 1-byte-short quota boundaries for HTTP Request metadata,
// HTTP Response metadata, header pairs, and RpcTarget method tables — proving
// ZERO native copies occur on rejection and all three ledger tiers stay at
// their exact initial baseline.
void test_precopy_quota_boundaries_and_zero_copy_on_reject() {
    RuntimeFixture rt;
    JSContext* ctx = rt.ctx();
    const std::size_t kBaseline = 17;

    auto make_ledger_at_cap = [&](std::size_t cap) -> workerlet::BindingRpcLedger {
        workerlet::BindingRpcLimits limits;
        limits.max_bytes_per_request = cap;
        limits.max_bytes_per_binding = cap;
        limits.max_bytes_per_worker = cap;
        workerlet::BindingRpcLedger ledger(limits);
        workerlet::BindingQuotaError qerr = workerlet::BindingQuotaError::kOk;
        require(ledger.reserve_bytes(1, "svc", kBaseline, &qerr), "baseline reserve failed");
        return ledger;
    };
    auto check_tiers = [&](const workerlet::BindingRpcLedger& ledger, std::size_t expected,
                           const char* msg) {
        require(ledger.request_counts(1).bytes == expected &&
                    ledger.binding_counts("svc").bytes == expected &&
                    ledger.worker_counts().bytes == expected,
                msg);
    };

    // 1. HTTP Request metadata (64 + url + method + credentials + redirect + mode + referrer).
    JSValue req_info =
        rt.eval("({ url: 'https://t1.test/path/item', method: 'POST', credentials: 'same-origin', "
                "   redirect: 'follow', mode: 'cors' })");
    const std::size_t req_expected = 64 + 25 + 4 + 11 + 6 + 4 + 12; // 126 ("about:client")
    {
        workerlet::BindingRpcLedger ledger = make_ledger_at_cap(kBaseline + req_expected - 1);
        IncrementalCloneLedgerCtx rctx;
        rctx.ledger = &ledger;
        workerlet::NeutralHttpRequest req;
        req.url = "sentinel-url";
        req.method = "PATCH";
        req.credentials = "omit";
        req.redirect = "manual";
        req.has_mode = true;
        req.mode = "no-cors";
        std::string err;
        std::size_t copies = 99;
        require(!workerlet::extract_neutral_http_request_meta(
                    ctx, req_info, &req, test_reserve_clone_bytes, &rctx, &err, &copies),
                "Request meta 1-byte-short must reject");
        require(err.find("byte quota") != std::string::npos, "expected byte quota error");
        require(copies == 0 && req.url == "sentinel-url" && req.method == "PATCH" &&
                    req.credentials == "omit" && req.redirect == "manual" && req.has_mode &&
                    req.mode == "no-cors",
                "Request meta must perform ZERO native copies and leave output untouched on "
                "quota reject");
        require(rctx.reserved == 0, "failed Request meta must not retain reservation");
        check_tiers(ledger, kBaseline, "Request meta reject must leave all 3 tiers at baseline");
    }
    // U5: Missing or invalid required/optional Request metadata fails closed with
    // zero copies, untouched output, and zero ledger mutation.
    {
        const char* bad_reqs[] = {
            "({ method: 'GET', credentials: 'same-origin', redirect: 'follow' })",
            "({ url: 'https://u5.test', credentials: 'same-origin', redirect: 'follow' })",
            "({ url: 'https://u5.test', method: 'GET', credentials: 42, redirect: 'follow' })",
            "({ url: 'https://u5.test', method: 'GET', credentials: 'same-origin', redirect: null "
            "})",
            "({ url: 'https://u5.test', method: 'GET', credentials: 'same-origin', "
            "   redirect: 'follow', mode: 123 })",
            "({ url: 'https://u5.test', method: 'GET', credentials: 'same-origin', "
            "   redirect: 'follow', referrer: 123 })",
        };
        workerlet::BindingRpcLedger ledger = make_ledger_at_cap(kBaseline + 4096);
        for (std::size_t i = 0; i < sizeof(bad_reqs) / sizeof(bad_reqs[0]); ++i) {
            JSValue bad = rt.eval(bad_reqs[i]);
            IncrementalCloneLedgerCtx rctx;
            rctx.ledger = &ledger;
            workerlet::NeutralHttpRequest req;
            req.url = "keep-url";
            req.method = "KEEP";
            req.has_mode = true;
            req.mode = "keep-mode";
            std::string err;
            std::size_t copies = 99;
            require(!workerlet::extract_neutral_http_request_meta(
                        ctx, bad, &req, test_reserve_clone_bytes, &rctx, &err, &copies),
                    "invalid Request metadata must fail closed");
            require(!err.empty() && copies == 0 && rctx.reserved == 0 && req.url == "keep-url" &&
                        req.method == "KEEP" && req.has_mode && req.mode == "keep-mode",
                    "invalid Request metadata must leave output and ledger untouched");
            check_tiers(ledger, kBaseline, "invalid Request metadata must not touch ledger");
            JS_FreeValue(ctx, bad);
        }
        // Valid omitted/null optional `mode` clears stale mode fields cleanly.
        JSValue no_mode = rt.eval("({ url: 'https://u5.test/ok', method: 'GET', "
                                  "   credentials: 'same-origin', redirect: 'follow', mode: null "
                                  "})");
        IncrementalCloneLedgerCtx rctx;
        rctx.ledger = &ledger;
        workerlet::NeutralHttpRequest req;
        req.has_mode = true;
        req.mode = "stale";
        std::string err;
        std::size_t copies = 0;
        require(workerlet::extract_neutral_http_request_meta(
                    ctx, no_mode, &req, test_reserve_clone_bytes, &rctx, &err, &copies),
                ("Request meta with null mode rejected: " + err).c_str());
        require(copies == 4 && !req.has_mode && req.mode.empty() &&
                    req.url == "https://u5.test/ok" && req.referrer == "about:client" &&
                    rctx.reserved == workerlet::estimate_neutral_request_bytes(req),
                "Request meta null mode mismatch");
        ledger.release_bytes(1, "svc", rctx.reserved);
        check_tiers(ledger, kBaseline, "Request meta null mode release restores baseline");
        JS_FreeValue(ctx, no_mode);

        // Explicit no-referrer ("") and permitted URL referrer round-trip.
        JSValue empty_ref =
            rt.eval("({ url: 'https://u5.test/ok', method: 'GET', "
                    "   credentials: 'same-origin', redirect: 'follow', referrer: '' })");
        {
            IncrementalCloneLedgerCtx rctx2;
            rctx2.ledger = &ledger;
            workerlet::NeutralHttpRequest req2;
            std::string err2;
            std::size_t copies2 = 0;
            require(workerlet::extract_neutral_http_request_meta(
                        ctx, empty_ref, &req2, test_reserve_clone_bytes, &rctx2, &err2, &copies2),
                    ("Request meta empty referrer rejected: " + err2).c_str());
            require(copies2 == 5 && req2.referrer.empty() &&
                        rctx2.reserved == workerlet::estimate_neutral_request_bytes(req2),
                    "Request meta empty referrer mismatch");
            ledger.release_bytes(1, "svc", rctx2.reserved);
            check_tiers(ledger, kBaseline, "Request meta empty referrer release restores baseline");
        }
        JS_FreeValue(ctx, empty_ref);

        JSValue url_ref = rt.eval("({ url: 'https://u5.test/ok', method: 'GET', "
                                  "   credentials: 'same-origin', redirect: 'follow', "
                                  "   referrer: 'https://ref.test/origin' })");
        {
            IncrementalCloneLedgerCtx rctx3;
            rctx3.ledger = &ledger;
            workerlet::NeutralHttpRequest req3;
            std::string err3;
            std::size_t copies3 = 0;
            require(workerlet::extract_neutral_http_request_meta(
                        ctx, url_ref, &req3, test_reserve_clone_bytes, &rctx3, &err3, &copies3),
                    ("Request meta URL referrer rejected: " + err3).c_str());
            require(copies3 == 5 && req3.referrer == "https://ref.test/origin" &&
                        rctx3.reserved == workerlet::estimate_neutral_request_bytes(req3),
                    "Request meta URL referrer mismatch");
            ledger.release_bytes(1, "svc", rctx3.reserved);
            check_tiers(ledger, kBaseline, "Request meta URL referrer release restores baseline");
        }
        JS_FreeValue(ctx, url_ref);
    }
    {
        workerlet::BindingRpcLedger ledger = make_ledger_at_cap(kBaseline + req_expected);
        IncrementalCloneLedgerCtx rctx;
        rctx.ledger = &ledger;
        workerlet::NeutralHttpRequest req;
        std::string err;
        std::size_t copies = 0;
        require(workerlet::extract_neutral_http_request_meta(
                    ctx, req_info, &req, test_reserve_clone_bytes, &rctx, &err, &copies),
                ("Request meta exact-fit rejected: " + err).c_str());
        require(copies == 5 && req.url == "https://t1.test/path/item" && req.method == "POST" &&
                    req.has_mode && req.mode == "cors",
                "Request meta exact-fit values mismatch");
        require(rctx.reserved == req_expected &&
                    workerlet::estimate_neutral_request_bytes(req) == req_expected,
                "Request meta reserved bytes mismatch");
        check_tiers(ledger, kBaseline + req_expected, "Request meta exact-fit tier accounting");
        ledger.release_bytes(1, "svc", rctx.reserved);
        check_tiers(ledger, kBaseline, "Request meta release restores baseline");
    }
    JS_FreeValue(ctx, req_info);

    // 2. HTTP Response metadata (64 + statusText + url + type).
    JSValue res_info = rt.eval("({ status: 201, redirected: true, statusText: 'Created', "
                               "   url: 'https://t1.test/res', type: 'default' })");
    const std::size_t res_expected = 64 + 7 + 19 + 7; // 97
    {
        workerlet::BindingRpcLedger ledger = make_ledger_at_cap(kBaseline + res_expected - 1);
        IncrementalCloneLedgerCtx rctx;
        rctx.ledger = &ledger;
        workerlet::NeutralHttpResponse res;
        res.status = 418;
        res.redirected = true;
        res.status_text = "sentinel-text";
        res.url = "sentinel-url";
        res.type = "sentinel-type";
        std::string err;
        std::size_t copies = 99;
        require(!workerlet::extract_neutral_http_response_meta(
                    ctx, res_info, &res, test_reserve_clone_bytes, &rctx, &err, &copies),
                "Response meta 1-byte-short must reject");
        require(err.find("byte quota") != std::string::npos, "expected byte quota error");
        require(copies == 0 && res.status_text == "sentinel-text" && res.url == "sentinel-url" &&
                    res.type == "sentinel-type" && res.status == 418 && res.redirected,
                "Response meta must perform ZERO native copies and leave output untouched on "
                "quota reject");
        check_tiers(ledger, kBaseline, "Response meta reject must leave all 3 tiers at baseline");
    }
    // U5: Missing or invalid required Response metadata fails closed cleanly.
    {
        const char* bad_res[] = {
            "({ redirected: false, statusText: 'OK', url: '', type: 'default' })",
            "({ status: 99, redirected: false, statusText: 'OK', url: '', type: 'default' })",
            "({ status: 600, redirected: false, statusText: 'OK', url: '', type: 'default' })",
            "({ status: '200', redirected: false, statusText: 'OK', url: '', type: 'default' })",
            "({ status: 200, redirected: 1, statusText: 'OK', url: '', type: 'default' })",
            "({ status: 200, redirected: false, url: '', type: 'default' })",
            "({ status: 200, redirected: false, statusText: 'OK', type: 'default' })",
            "({ status: 200, redirected: false, statusText: 'OK', url: '' })",
        };
        workerlet::BindingRpcLedger ledger = make_ledger_at_cap(kBaseline + 4096);
        for (std::size_t i = 0; i < sizeof(bad_res) / sizeof(bad_res[0]); ++i) {
            JSValue bad = rt.eval(bad_res[i]);
            IncrementalCloneLedgerCtx rctx;
            rctx.ledger = &ledger;
            workerlet::NeutralHttpResponse res;
            res.status = 418;
            res.url = "keep-res-url";
            std::string err;
            std::size_t copies = 99;
            require(!workerlet::extract_neutral_http_response_meta(
                        ctx, bad, &res, test_reserve_clone_bytes, &rctx, &err, &copies),
                    "invalid Response metadata must fail closed");
            require(!err.empty() && copies == 0 && rctx.reserved == 0 && res.status == 418 &&
                        res.url == "keep-res-url",
                    "invalid Response metadata must leave output and ledger untouched");
            check_tiers(ledger, kBaseline, "invalid Response metadata must not touch ledger");
            JS_FreeValue(ctx, bad);
        }
        // Valid status 0 (Response.error() network error response) succeeds.
        JSValue err_res = rt.eval("({ status: 0, redirected: false, statusText: '', "
                                  "   url: '', type: 'error' })");
        IncrementalCloneLedgerCtx rctx;
        rctx.ledger = &ledger;
        workerlet::NeutralHttpResponse res;
        std::string err;
        std::size_t copies = 0;
        require(workerlet::extract_neutral_http_response_meta(
                    ctx, err_res, &res, test_reserve_clone_bytes, &rctx, &err, &copies),
                ("Response.error() status=0 rejected: " + err).c_str());
        require(copies == 3 && res.status == 0 && !res.redirected && res.type == "error",
                "Response.error() metadata mismatch");
        ledger.release_bytes(1, "svc", rctx.reserved);
        check_tiers(ledger, kBaseline, "Response.error() release restores baseline");
        JS_FreeValue(ctx, err_res);
    }
    {
        workerlet::BindingRpcLedger ledger = make_ledger_at_cap(kBaseline + res_expected);
        IncrementalCloneLedgerCtx rctx;
        rctx.ledger = &ledger;
        workerlet::NeutralHttpResponse res;
        std::string err;
        std::size_t copies = 0;
        require(workerlet::extract_neutral_http_response_meta(
                    ctx, res_info, &res, test_reserve_clone_bytes, &rctx, &err, &copies),
                ("Response meta exact-fit rejected: " + err).c_str());
        require(copies == 3 && res.status == 201 && res.redirected &&
                    res.status_text == "Created" && res.url == "https://t1.test/res" &&
                    res.type == "default",
                "Response meta exact-fit values mismatch");
        require(rctx.reserved == res_expected &&
                    workerlet::estimate_neutral_response_bytes(res) == res_expected,
                "Response meta reserved bytes mismatch");
        check_tiers(ledger, kBaseline + res_expected, "Response meta exact-fit tier accounting");
        ledger.release_bytes(1, "svc", rctx.reserved);
        check_tiers(ledger, kBaseline, "Response meta release restores baseline");
    }
    JS_FreeValue(ctx, res_info);

    // 3. Header pairs (U3: transactional 2-pass reserve-before-copy; zero copies
    // and untouched output whenever any pair fails validation or quota).
    JSValue hdrs_js = rt.eval("[['x-one', 'alpha'], ['x-two', 'beta-long']]");
    const std::size_t h0_bytes = 5 + 5 + 16; // 26
    const std::size_t h1_bytes = 5 + 9 + 16; // 30
    {
        workerlet::BindingRpcLedger ledger = make_ledger_at_cap(kBaseline + h0_bytes - 1);
        IncrementalCloneLedgerCtx rctx;
        rctx.ledger = &ledger;
        std::vector<std::pair<std::string, std::string>> pairs;
        pairs.push_back(std::make_pair("sentinel-k", "sentinel-v"));
        std::string err;
        std::size_t copies = 99;
        require(!workerlet::extract_neutral_header_pairs(
                    ctx, hdrs_js, &pairs, test_reserve_clone_bytes, &rctx, &err, &copies),
                "Header 0 1-byte-short must reject");
        require(copies == 0 && pairs.size() == 1 && pairs[0].first == "sentinel-k" &&
                    pairs[0].second == "sentinel-v" && rctx.reserved == 0,
                "Header 0 reject must perform ZERO copies and leave output untouched");
        check_tiers(ledger, kBaseline, "Header 0 reject leaves all 3 tiers at baseline");
    }
    {
        workerlet::BindingRpcLedger ledger =
            make_ledger_at_cap(kBaseline + h0_bytes + h1_bytes - 1);
        IncrementalCloneLedgerCtx rctx;
        rctx.ledger = &ledger;
        std::vector<std::pair<std::string, std::string>> pairs;
        pairs.push_back(std::make_pair("sentinel-k", "sentinel-v"));
        std::string err;
        std::size_t copies = 99;
        require(!workerlet::extract_neutral_header_pairs(
                    ctx, hdrs_js, &pairs, test_reserve_clone_bytes, &rctx, &err, &copies),
                "Header block 1-byte-short must reject transactionally");
        require(copies == 0 && pairs.size() == 1 && pairs[0].first == "sentinel-k" &&
                    pairs[0].second == "sentinel-v" && rctx.reserved == 0,
                "Header block reject must perform ZERO copies, zero reservation, and leave "
                "output untouched");
        check_tiers(ledger, kBaseline, "Header block reject leaves all 3 tiers at baseline");
    }
    {
        workerlet::BindingRpcLedger ledger = make_ledger_at_cap(kBaseline + h0_bytes + h1_bytes);
        IncrementalCloneLedgerCtx rctx;
        rctx.ledger = &ledger;
        std::vector<std::pair<std::string, std::string>> pairs;
        pairs.push_back(std::make_pair("stale-k", "stale-v"));
        std::string err;
        std::size_t copies = 0;
        require(workerlet::extract_neutral_header_pairs(
                    ctx, hdrs_js, &pairs, test_reserve_clone_bytes, &rctx, &err, &copies),
                ("Headers exact-fit rejected: " + err).c_str());
        require(copies == 4 && pairs.size() == 2 && pairs[0].first == "x-one" &&
                    pairs[1].first == "x-two" && rctx.reserved == h0_bytes + h1_bytes,
                "Headers exact-fit mismatch");
        check_tiers(ledger, kBaseline + h0_bytes + h1_bytes, "Headers exact-fit tier accounting");
        ledger.release_bytes(1, "svc", rctx.reserved);
        check_tiers(ledger, kBaseline, "Headers release restores baseline");
    }
    JS_FreeValue(ctx, hdrs_js);

    // 4. RpcTarget method table inspection (32 + sum(name.size() + 16)).
    JSValue target_setup = rt.eval("class BaseTarget {};"
                                   "class SampleTarget extends BaseTarget {"
                                   "  alpha() { return 1; }"
                                   "  betaMethod() { return 2; }"
                                   "  dispose() {}"
                                   "}"
                                   "[new SampleTarget(), BaseTarget.prototype, Object.prototype]");
    JSValue target_obj = JS_GetPropertyUint32(ctx, target_setup, 0);
    JSValue base_proto = JS_GetPropertyUint32(ctx, target_setup, 1);
    JSValue obj_proto = JS_GetPropertyUint32(ctx, target_setup, 2);
    JS_FreeValue(ctx, target_setup);
    const std::size_t handle_expected = 32 + (5 + 16) + (10 + 16); // 79
    {
        workerlet::BindingRpcLedger ledger = make_ledger_at_cap(kBaseline + handle_expected - 1);
        IncrementalCloneLedgerCtx rctx;
        rctx.ledger = &ledger;
        std::vector<std::string> methods;
        methods.push_back("keepMethod");
        std::map<std::string, JSValue> method_fns;
        method_fns["keepMethod"] = JS_NewInt32(ctx, 7);
        std::string err;
        std::size_t copies = 99;
        require(!workerlet::inspect_rpc_target_methods(
                    ctx, target_obj, base_proto, obj_proto, 128, &methods, &method_fns,
                    test_reserve_clone_bytes, &rctx, &err, &copies),
                "RpcTarget methods 1-byte-short must reject");
        require(err.find("byte quota") != std::string::npos, "expected byte quota error");
        require(copies == 0 && methods.size() == 1 && methods[0] == "keepMethod" &&
                    method_fns.size() == 1 && rctx.reserved == 0,
                "RpcTarget reject must perform ZERO native method-name copies and leave outputs "
                "untouched");
        JS_FreeValue(ctx, method_fns["keepMethod"]);
        method_fns.clear();
        check_tiers(ledger, kBaseline, "RpcTarget reject leaves all 3 tiers at baseline");
    }
    {
        workerlet::BindingRpcLedger ledger = make_ledger_at_cap(kBaseline + handle_expected);
        IncrementalCloneLedgerCtx rctx;
        rctx.ledger = &ledger;
        std::vector<std::string> methods;
        std::map<std::string, JSValue> method_fns;
        std::string err;
        std::size_t copies = 0;
        require(workerlet::inspect_rpc_target_methods(
                    ctx, target_obj, base_proto, obj_proto, 128, &methods, &method_fns,
                    test_reserve_clone_bytes, &rctx, &err, &copies),
                ("RpcTarget methods exact-fit rejected: " + err).c_str());
        require(copies == 2 && methods.size() == 2 && method_fns.size() == 2 &&
                    rctx.reserved == handle_expected,
                "RpcTarget exact-fit mismatch");
        check_tiers(ledger, kBaseline + handle_expected, "RpcTarget exact-fit tier accounting");
        for (std::map<std::string, JSValue>::iterator mit = method_fns.begin();
             mit != method_fns.end(); ++mit) {
            JS_FreeValue(ctx, mit->second);
        }
        method_fns.clear();
        ledger.release_bytes(1, "svc", rctx.reserved);
        check_tiers(ledger, kBaseline, "RpcTarget release restores baseline");
    }
    // Embedded NUL method name, >1024 property inspection cap, and long accessor
    // name clamping must all fail closed with zero copies/reservations.
    {
        workerlet::BindingRpcLedger ledger = make_ledger_at_cap(kBaseline + 1024);
        IncrementalCloneLedgerCtx rctx;
        rctx.ledger = &ledger;
        JSValue nul_method_target = rt.eval("({ ['ping\\u0000x']() { return 1; } })");
        std::vector<std::string> methods;
        std::map<std::string, JSValue> method_fns;
        std::string err;
        std::size_t copies = 99;
        require(!workerlet::inspect_rpc_target_methods(
                    ctx, nul_method_target, base_proto, obj_proto, 128, &methods, &method_fns,
                    test_reserve_clone_bytes, &rctx, &err, &copies),
                "RpcTarget NUL-embedded method name must reject");
        require(copies == 0 && rctx.reserved == 0, "invalid method name must reserve/copy zero");
        JS_FreeValue(ctx, nul_method_target);
        check_tiers(ledger, kBaseline, "invalid RpcTarget leaves baseline untouched");

        JSValue bloated_target = rt.eval("(() => {"
                                         "  const o = {};"
                                         "  for (let i = 0; i < 1030; ++i) o['p' + i] = i;"
                                         "  return o;"
                                         "})()");
        copies = 99;
        err.clear();
        require(!workerlet::inspect_rpc_target_methods(
                    ctx, bloated_target, base_proto, obj_proto, 128, &methods, &method_fns,
                    test_reserve_clone_bytes, &rctx, &err, &copies),
                "RpcTarget exceeding property inspection cap must reject");
        require(err.find("inspection limit") != std::string::npos && copies == 0 &&
                    rctx.reserved == 0,
                "bloated RpcTarget must reject at bounded inspection cap with zero copies");
        JS_FreeValue(ctx, bloated_target);
        check_tiers(ledger, kBaseline, "bloated RpcTarget leaves baseline untouched");

        JSValue long_accessor_target =
            rt.eval("(() => {"
                    "  const o = {};"
                    "  Object.defineProperty(o, 'a'.repeat(200), { get() { return 1; } });"
                    "  return o;"
                    "})()");
        copies = 99;
        err.clear();
        require(!workerlet::inspect_rpc_target_methods(
                    ctx, long_accessor_target, base_proto, obj_proto, 128, &methods, &method_fns,
                    test_reserve_clone_bytes, &rctx, &err, &copies),
                "RpcTarget accessor with huge name must reject");
        require(copies == 0 && rctx.reserved == 0 &&
                    err == ("RpcTarget cannot expose accessor property: " + std::string(64, 'a')),
                "huge accessor name error must be clamped and reserve/copy zero");
        JS_FreeValue(ctx, long_accessor_target);
        check_tiers(ledger, kBaseline, "accessor RpcTarget leaves baseline untouched");

        require(workerlet::valid_binding_method_name(std::string("okMethod")) &&
                    !workerlet::valid_binding_method_name(std::string("__proto__")),
                "valid_binding_method_name string overload mismatch");
    }
    JS_FreeValue(ctx, target_obj);
    JS_FreeValue(ctx, base_proto);
    JS_FreeValue(ctx, obj_proto);
}

struct InterruptProbe {
    bool armed = false;
    int polls = 0;
    int triggers = 0;
};

InterruptProbe* g_interrupt_probe = NULL;

int test_interrupt_handler(JSContext*, void* opaque) {
    InterruptProbe* probe = static_cast<InterruptProbe*>(opaque);
    if (probe != NULL) {
        probe->polls++;
        if (probe->armed) {
            probe->triggers++;
            return 1;
        }
    }
    return 0;
}

JSValue js_arm_interrupt(JSContext*, JSValueConst, int, JSValueConst*) {
    if (g_interrupt_probe != NULL) {
        g_interrupt_probe->armed = true;
    }
    return JS_UNDEFINED;
}

JSValue js_poll_count(JSContext* ctx, JSValueConst, int, JSValueConst*) {
    return JS_NewInt32(ctx, g_interrupt_probe != NULL ? g_interrupt_probe->polls : 0);
}

// U2 (Round-6/7/8 P2): Single-store atomic HTTP inline-body consumption
// transaction (`BindingHttpConsumeBatch`). Verifies in BOTH input
// (User->Binding) and result (Binding->User) directions:
//   1. Preparation failure on item 2 of 2 leaves 0/2 consumed (returns false).
//   2. Post-prepare rollback (`reset()`) mutates nothing (0/2 consumed).
//   3. Invalid/unwritable commit tokens reject at prepare(); freezing the token
//      before commit() fails closed at publish with 0/2 consumed and 0 apply calls.
//   4. Real QuickJS interrupt firing DURING prepare() after linking item 0 and
//      before linking item 1 leaves tx.committed === false (0/2 consumed).
//   5. Real QuickJS interrupt firing MID-LOOP DURING apply_fn after item 0
//      flushed and before item 1 flushed still transitions ALL 2/2 objects
//      atomically (single-store tx.committed === true already published).
//   6. Happy-path 2-object (normal + frozen) commit transitions 2/2 atomically.
void test_http_consume_batch_two_phase_atomicity() {
    RuntimeFixture user_rt;
    RuntimeFixture binding_rt;

    auto run_direction_checks = [](RuntimeFixture& rt, const char* dir_label) {
        JSContext* ctx = rt.ctx();
        JSRuntime* js_rt = JS_GetRuntime(ctx);
        InterruptProbe probe;
        g_interrupt_probe = &probe;

        JSValue arm_fn = JS_NewCFunction(ctx, js_arm_interrupt, "__testArmInterrupt", 0);
        JSValue global = JS_GetGlobalObject(ctx);
        JS_SetPropertyStr(ctx, global, "__testArmInterrupt", arm_fn);
        JS_FreeValue(ctx, global);

        JSValue harness = rt.eval(
            "(() => {\n"
            "  const slots = new WeakMap();\n"
            "  const canWrite = (obj, key) => {\n"
            "    const desc = Object.getOwnPropertyDescriptor(obj, key);\n"
            "    return desc !== undefined && !Object.hasOwn(desc, 'get') &&\n"
            "           !Object.hasOwn(desc, 'set') && desc.writable === true;\n"
            "  };\n"
            "  const safeSet = (obj, key, val) => {\n"
            "    if (canWrite(obj, key)) obj[key] = val;\n"
            "  };\n"
            "  const syncSlotIfCommitted = (s, target) => {\n"
            "    const tx = s.pendingCommit;\n"
            "    if (tx === null || tx.committed !== true) return;\n"
            "    const stream = s.pendingConsumedStream;\n"
            "    if (stream !== null) {\n"
            "      s.bodyFastKind = 0;\n"
            "      s.bodyFastData = null;\n"
            "      s.bodyStream = stream;\n"
            "    }\n"
            "    s.bodyConsumed = true;\n"
            "    if (target !== undefined) {\n"
            "      if (stream !== null) {\n"
            "        safeSet(target, '_bodyFastKind', 0);\n"
            "        safeSet(target, '_bodyFastData', null);\n"
            "        safeSet(target, '_bodyStream', stream);\n"
            "      }\n"
            "      safeSet(target, '_bodyConsumed', true);\n"
            "    }\n"
            "    s.pendingCommit = null;\n"
            "    s.pendingConsumedStream = null;\n"
            "  };\n"
            "  const makeSource = (payload, freezeObj) => {\n"
            "    const obj = { _bodyFastKind: 1, _bodyFastData: payload, _bodyStream: null,\n"
            "                  _bodyConsumed: false };\n"
            "    slots.set(obj, {\n"
            "      bodyFastKind: 1, bodyFastData: payload, bodyStream: null,\n"
            "      bodyConsumed: false, pendingCommit: null, pendingConsumedStream: null\n"
            "    });\n"
            "    if (freezeObj) Object.freeze(obj);\n"
            "    return obj;\n"
            "  };\n"
            "  const readState = (obj) => {\n"
            "    const s = slots.get(obj);\n"
            "    syncSlotIfCommitted(s, obj);\n"
            "    return { used: s.bodyConsumed, data: s.bodyFastData,\n"
            "             locked: s.bodyStream !== null && s.bodyStream.locked === true,\n"
            "             pubUsed: obj._bodyConsumed };\n"
            "  };\n"
            "  let failOnIndex = -1;\n"
            "  let armPrepareLinkIndex = -1;\n"
            "  let armApplyIndex = -1;\n"
            "  let badTxMode = 0;\n"
            "  let lastTx = null;\n"
            "  let applyCalls = 0;\n"
            "  let applyFlushedCount = 0;\n"
            "  const spinForInterrupt = () => {\n"
            "    __testArmInterrupt();\n"
            "    let acc = 0;\n"
            "    for (let k = 0; k < 50000; ++k) { acc += k; }\n"
            "    return acc;\n"
            "  };\n"
            "  const preparePlan = (targets) => {\n"
            "    const tx = Object.create(null);\n"
            "    if (badTxMode === 1) {\n"
            "      tx.committed = true;\n"
            "    } else if (badTxMode === 2) {\n"
            "      Object.defineProperty(tx, 'committed', { value: false, writable: false });\n"
            "    } else if (badTxMode === 3) {\n"
            "      Object.defineProperty(tx, 'committed', { get() { return false; } });\n"
            "    } else {\n"
            "      tx.committed = false;\n"
            "    }\n"
            "    lastTx = tx;\n"
            "    const count = targets.length;\n"
            "    const planSlots = Object.create(null);\n"
            "    const streams = Object.create(null);\n"
            "    for (let i = 0; i < count; ++i) {\n"
            "      if (i === failOnIndex) {\n"
            "        throw new RangeError('simulated OOM during terminal stream allocation');\n"
            "      }\n"
            "      const s = slots.get(targets[i]);\n"
            "      if (!s) throw new TypeError('missing slot');\n"
            "      syncSlotIfCommitted(s, targets[i]);\n"
            "      planSlots[i] = s;\n"
            "      streams[i] = { closed: true, disturbed: true, locked: true };\n"
            "    }\n"
            "    for (let i = 0; i < count; ++i) {\n"
            "      const s = planSlots[i];\n"
            "      s.pendingConsumedStream = streams[i];\n"
            "      s.pendingCommit = tx;\n"
            "      if (i === armPrepareLinkIndex) {\n"
            "        spinForInterrupt();\n"
            "      }\n"
            "    }\n"
            "    const plan = Object.create(null);\n"
            "    plan.tx = badTxMode === 4 ? null : tx;\n"
            "    plan.count = count;\n"
            "    plan.targets = targets;\n"
            "    plan.slots = planSlots;\n"
            "    return plan;\n"
            "  };\n"
            "  const applyPlan = (plan) => {\n"
            "    applyCalls++;\n"
            "    applyFlushedCount = 0;\n"
            "    for (let i = 0; i < plan.count; ++i) {\n"
            "      syncSlotIfCommitted(plan.slots[i], plan.targets[i]);\n"
            "      applyFlushedCount++;\n"
            "      if (i === armApplyIndex) {\n"
            "        spinForInterrupt();\n"
            "      }\n"
            "    }\n"
            "  };\n"
            "  const configure = (failIdx, prepArm, applyArm, txMode) => {\n"
            "    failOnIndex = failIdx;\n"
            "    armPrepareLinkIndex = prepArm;\n"
            "    armApplyIndex = applyArm;\n"
            "    badTxMode = txMode;\n"
            "  };\n"
            "  const freezeLastTx = () => { if (lastTx) Object.freeze(lastTx); };\n"
            "  const stats = () => ({ applyCalls, applyFlushedCount });\n"
            "  return { makeSource, readState, preparePlan, applyPlan, configure,\n"
            "           freezeLastTx, stats };\n"
            "})()");
        require(!JS_IsException(harness) && JS_IsObject(harness), "atomicity harness init");
        JSValue make_source = JS_GetPropertyStr(ctx, harness, "makeSource");
        JSValue read_state = JS_GetPropertyStr(ctx, harness, "readState");
        JSValue prepare_fn = JS_GetPropertyStr(ctx, harness, "preparePlan");
        JSValue apply_fn = JS_GetPropertyStr(ctx, harness, "applyPlan");
        JSValue configure_fn = JS_GetPropertyStr(ctx, harness, "configure");
        JSValue freeze_last_tx_fn = JS_GetPropertyStr(ctx, harness, "freezeLastTx");
        JSValue stats_fn = JS_GetPropertyStr(ctx, harness, "stats");

        auto make_src = [&](const char* text, bool freeze_obj) -> JSValue {
            JSValue args[2] = {JS_NewString(ctx, text), freeze_obj ? JS_TRUE : JS_FALSE};
            JSValue out = JS_Call(ctx, make_source, JS_UNDEFINED, 2, args);
            JS_FreeValue(ctx, args[0]);
            JS_FreeValue(ctx, args[1]);
            require(!JS_IsException(out) && JS_IsObject(out), "makeSource failed");
            return out;
        };
        auto check_unread = [&](JSValueConst src, const char* expected_text, const char* msg) {
            JSValue arg = JS_DupValue(ctx, src);
            JSValue st = JS_Call(ctx, read_state, JS_UNDEFINED, 1, &arg);
            JS_FreeValue(ctx, arg);
            JSValue used_v = JS_GetPropertyStr(ctx, st, "used");
            JSValue data_v = JS_GetPropertyStr(ctx, st, "data");
            JSValue locked_v = JS_GetPropertyStr(ctx, st, "locked");
            const bool used = JS_ToBool(ctx, used_v) != 0;
            const bool locked = JS_ToBool(ctx, locked_v) != 0;
            const char* ds = JS_ToCString(ctx, data_v);
            const bool ok = !used && !locked && ds != NULL && std::strcmp(ds, expected_text) == 0;
            if (ds != NULL)
                JS_FreeCString(ctx, ds);
            JS_FreeValue(ctx, used_v);
            JS_FreeValue(ctx, data_v);
            JS_FreeValue(ctx, locked_v);
            JS_FreeValue(ctx, st);
            require(ok, (std::string(dir_label) + ": " + msg).c_str());
        };
        auto check_consumed = [&](JSValueConst src, bool expect_pub_used, const char* msg) {
            JSValue arg = JS_DupValue(ctx, src);
            JSValue st = JS_Call(ctx, read_state, JS_UNDEFINED, 1, &arg);
            JS_FreeValue(ctx, arg);
            JSValue used_v = JS_GetPropertyStr(ctx, st, "used");
            JSValue data_v = JS_GetPropertyStr(ctx, st, "data");
            JSValue locked_v = JS_GetPropertyStr(ctx, st, "locked");
            JSValue pub_v = JS_GetPropertyStr(ctx, st, "pubUsed");
            const bool ok = (JS_ToBool(ctx, used_v) != 0) && JS_IsNull(data_v) &&
                            (JS_ToBool(ctx, locked_v) != 0) &&
                            ((JS_ToBool(ctx, pub_v) != 0) == expect_pub_used);
            JS_FreeValue(ctx, used_v);
            JS_FreeValue(ctx, data_v);
            JS_FreeValue(ctx, locked_v);
            JS_FreeValue(ctx, pub_v);
            JS_FreeValue(ctx, st);
            require(ok, (std::string(dir_label) + ": " + msg).c_str());
        };
        auto configure = [&](int fail_idx, int prep_arm, int apply_arm, int tx_mode) {
            JSValue args[4] = {JS_NewInt32(ctx, fail_idx), JS_NewInt32(ctx, prep_arm),
                               JS_NewInt32(ctx, apply_arm), JS_NewInt32(ctx, tx_mode)};
            JSValue r = JS_Call(ctx, configure_fn, JS_UNDEFINED, 4, args);
            for (int i = 0; i < 4; ++i)
                JS_FreeValue(ctx, args[i]);
            JS_FreeValue(ctx, r);
        };
        auto get_stat = [&](const char* key) -> int32_t {
            JSValue st = JS_Call(ctx, stats_fn, JS_UNDEFINED, 0, NULL);
            JSValue v = JS_GetPropertyStr(ctx, st, key);
            int32_t out = 0;
            JS_ToInt32(ctx, &out, v);
            JS_FreeValue(ctx, v);
            JS_FreeValue(ctx, st);
            return out;
        };

        // 1. Controllable preparation failure on object #2 of 2: ZERO partial
        // consumption, caller receives false + error (no false success).
        {
            JSValue s1 = make_src("body-one", false);
            JSValue s2 = make_src("body-two", true);
            workerlet::BindingHttpConsumeBatch batch;
            require(batch.add_target(ctx, s1) && batch.add_target(ctx, s2), "add_target failed");
            require(batch.contains(s1) && batch.contains(s2), "contains mismatch");
            configure(1, -1, -1, 0);
            std::string err;
            require(
                !batch.prepare(prepare_fn, &err),
                (std::string(dir_label) + ": prepare failure on item 2 must fail closed").c_str());
            require(!err.empty(),
                    (std::string(dir_label) + ": prepare error message missing").c_str());
            std::string commit_err;
            require(!batch.commit(apply_fn, &commit_err) && !commit_err.empty(),
                    (std::string(dir_label) + ": commit after failed prepare must reject").c_str());
            check_unread(s1, "body-one", "item 1 must stay unread when item 2 prepare fails");
            check_unread(s2, "body-two", "item 2 must stay unread when item 2 prepare fails");
            JS_FreeValue(ctx, s1);
            JS_FreeValue(ctx, s2);
        }

        // 2. Prepare succeeds for 2 objects, then simulated downstream failure
        // resets batch BEFORE commit: proves Phase 1 leaves tx.committed=false.
        {
            JSValue s1 = make_src("mat-one", false);
            JSValue s2 = make_src("mat-two", true);
            workerlet::BindingHttpConsumeBatch batch;
            require(batch.add_target(ctx, s1) && batch.add_target(ctx, s2), "add_target failed");
            configure(-1, -1, -1, 0);
            std::string err;
            require(batch.prepare(prepare_fn, &err),
                    (std::string(dir_label) + ": prepare unexpectedly failed: " + err).c_str());
            check_unread(s1, "mat-one", "prepare must not mutate item 1 before commit");
            check_unread(s2, "mat-two", "prepare must not mutate item 2 before commit");
            batch.reset();
            require(batch.empty() && !batch.contains(s1), "reset must clear targets");
            check_unread(s1, "mat-one", "reset after prepare must keep item 1 unread");
            check_unread(s2, "mat-two", "reset after prepare must keep item 2 unread");
            JS_FreeValue(ctx, s1);
            JS_FreeValue(ctx, s2);
        }

        // 3. Invalid commit tokens (already true, non-writable, getter, missing)
        // reject at prepare(); freezing the token after prepare() fails closed
        // at single-store publish with 0/2 consumed and zero apply calls.
        for (int bad_mode = 1; bad_mode <= 4; ++bad_mode) {
            JSValue s1 = make_src("badtx-one", false);
            JSValue s2 = make_src("badtx-two", false);
            workerlet::BindingHttpConsumeBatch batch;
            require(batch.add_target(ctx, s1) && batch.add_target(ctx, s2), "add_target failed");
            configure(-1, -1, -1, bad_mode);
            std::string err;
            require(!batch.prepare(prepare_fn, &err) && !err.empty(),
                    (std::string(dir_label) + ": bad tx mode must reject at prepare").c_str());
            if (bad_mode != 1) {
                check_unread(s1, "badtx-one", "rejected bad tx left item 1 unread");
                check_unread(s2, "badtx-two", "rejected bad tx left item 2 unread");
            }
            JS_FreeValue(ctx, s1);
            JS_FreeValue(ctx, s2);
        }
        {
            JSValue s1 = make_src("pubfail-one", false);
            JSValue s2 = make_src("pubfail-two", false);
            workerlet::BindingHttpConsumeBatch batch;
            require(batch.add_target(ctx, s1) && batch.add_target(ctx, s2), "add_target failed");
            configure(-1, -1, -1, 0);
            std::string err;
            require(batch.prepare(prepare_fn, &err), "prepare before frozen tx failed");
            JSValue fr = JS_Call(ctx, freeze_last_tx_fn, JS_UNDEFINED, 0, NULL);
            JS_FreeValue(ctx, fr);
            const int32_t before_apply = get_stat("applyCalls");
            require(
                !batch.commit(apply_fn, &err) && !err.empty(),
                (std::string(dir_label) + ": frozen tx publish failure must return false").c_str());
            require(get_stat("applyCalls") == before_apply,
                    (std::string(dir_label) + ": publish failure must not run apply_fn").c_str());
            check_unread(s1, "pubfail-one", "publish failure must leave item 1 unread");
            check_unread(s2, "pubfail-two", "publish failure must leave item 2 unread");
            JS_FreeValue(ctx, s1);
            JS_FreeValue(ctx, s2);
        }

        // 4. Real QuickJS interrupt firing DURING prepare() after linking
        // item 0 and BEFORE linking item 1: returns false, 0/2 consumed.
        {
            JSValue s1 = make_src("prepirq-one", false);
            JSValue s2 = make_src("prepirq-two", false);
            workerlet::BindingHttpConsumeBatch batch;
            require(batch.add_target(ctx, s1) && batch.add_target(ctx, s2), "add_target failed");
            probe.armed = false;
            probe.triggers = 0;
            JS_SetInterruptHandler(js_rt, test_interrupt_handler, &probe);
            configure(-1, 0, -1, 0);
            std::string err;
            const bool prepared = batch.prepare(prepare_fn, &err);
            probe.armed = false;
            JS_SetInterruptHandler(js_rt, NULL, NULL);
            require(!prepared && !err.empty(),
                    (std::string(dir_label) + ": interrupted prepare must return false").c_str());
            require(probe.triggers > 0,
                    (std::string(dir_label) + ": real QuickJS interrupt did not fire in prepare")
                        .c_str());
            check_unread(s1, "prepirq-one", "interrupted prepare must leave item 1 unread");
            check_unread(s2, "prepirq-two", "interrupted prepare must leave item 2 unread");
            std::string commit_err;
            require(!batch.commit(apply_fn, &commit_err),
                    (std::string(dir_label) + ": commit after interrupted prepare must reject")
                        .c_str());
            JS_FreeValue(ctx, s1);
            JS_FreeValue(ctx, s2);
        }

        // 5. Real QuickJS interrupt firing MID-LOOP DURING apply_fn AFTER
        // item 0 flushed and BEFORE item 1 flushed: because C++ already
        // published tx.committed = true in one uninterruptible store, commit()
        // succeeds and BOTH items observe full committed state (ZERO torn state).
        {
            JSValue s1 = make_src("applyirq-one", false);
            JSValue s2 = make_src("applyirq-two", false);
            workerlet::BindingHttpConsumeBatch batch;
            require(batch.add_target(ctx, s1) && batch.add_target(ctx, s2), "add_target failed");
            configure(-1, -1, 0, 0);
            std::string err;
            require(batch.prepare(prepare_fn, &err), "prepare before apply interrupt failed");
            probe.armed = false;
            probe.triggers = 0;
            JS_SetInterruptHandler(js_rt, test_interrupt_handler, &probe);
            const bool committed = batch.commit(apply_fn, &err);
            probe.armed = false;
            JS_SetInterruptHandler(js_rt, NULL, NULL);
            require(committed, (std::string(dir_label) +
                                ": commit must succeed after single-store publish even if eager "
                                "apply flush is interrupted: " +
                                err)
                                   .c_str());
            require(probe.triggers > 0,
                    (std::string(dir_label) + ": real QuickJS interrupt did not fire in apply")
                        .c_str());
            require(
                get_stat("applyFlushedCount") == 1,
                (std::string(dir_label) + ": apply loop should have stopped after item 0").c_str());
            check_consumed(s1, true, "item 1 must be consumed after mid-apply interrupt");
            check_consumed(s2, true,
                           "item 2 must ALSO observe committed state after mid-apply interrupt");
            JS_FreeValue(ctx, s1);
            JS_FreeValue(ctx, s2);
        }

        // 6. Happy path: 2 objects (one normal, one frozen) prepare + commit
        // atomically together.
        {
            JSValue s1 = make_src("ok-one", false);
            JSValue s2 = make_src("ok-two", true);
            workerlet::BindingHttpConsumeBatch batch;
            require(batch.add_target(ctx, s1) && batch.add_target(ctx, s2), "add_target failed");
            configure(-1, -1, -1, 0);
            std::string err;
            require(batch.prepare(prepare_fn, &err), ("happy-path prepare failed: " + err).c_str());
            require(batch.commit(apply_fn, &err), ("happy-path commit failed: " + err).c_str());
            require(batch.empty(), "commit must reset batch");
            check_consumed(s1, true, "normal item 1 must be consumed after commit");
            check_consumed(s2, false, "frozen item 2 private slot must be consumed after commit");
            JS_FreeValue(ctx, s1);
            JS_FreeValue(ctx, s2);
        }

        JS_FreeValue(ctx, make_source);
        JS_FreeValue(ctx, read_state);
        JS_FreeValue(ctx, prepare_fn);
        JS_FreeValue(ctx, apply_fn);
        JS_FreeValue(ctx, configure_fn);
        JS_FreeValue(ctx, freeze_last_tx_fn);
        JS_FreeValue(ctx, stats_fn);
        JS_FreeValue(ctx, harness);
        g_interrupt_probe = NULL;
    };

    run_direction_checks(user_rt, "input(User->Binding)");
    run_direction_checks(binding_rt, "result(Binding->User)");
}

// Round-8 P2 #1 & #2: Direct production JS (`workerlet__bootstrap` = unmodified
// `js/fetch.js` + `js/streams.js` + `js/binding-rpc-bridge.js`) + production
// C++ `workerlet::BindingHttpConsumeBatch` verification in BOTH input
// (User->Binding) and result (Binding->User) directions.
class ProductionFetchFixture {
  public:
    explicit ProductionFetchFixture(bool warm_streams = false) : warm_streams_(warm_streams) {
        TJSRunOptions options;
        TJS_DefaultOptions(&options);
        options.skip_run_main = true;
        options.bootstrap = production_bootstrap;
        options.bootstrap_opaque = this;
        runtime_ = TJS_NewRuntimeOptions(&options);
        require(runtime_ != NULL, "production fetch runtime creation failed");
        ctx_ = TJS_GetJSContext(runtime_);
        require(JS_IsObject(bridge_), "production binding bridge was not installed");
    }

    ~ProductionFetchFixture() {
        if (ctx_ != NULL) {
            JS_FreeValue(ctx_, bridge_);
        }
        if (runtime_ != NULL) {
            TJS_FreeRuntime(runtime_);
        }
    }

    JSContext* ctx() const { return ctx_; }
    JSValueConst bridge() const { return bridge_; }

    void drain_jobs() const {
        JSRuntime* rt = JS_GetRuntime(ctx_);
        JSContext* job_ctx = NULL;
        for (int guard = 0; guard < 1024; ++guard) {
            const int rc = JS_ExecutePendingJob(rt, &job_ctx);
            if (rc == 0) {
                break;
            }
            if (rc < 0) {
                JSValue exc = JS_GetException(job_ctx != NULL ? job_ctx : ctx_);
                const char* text = JS_ToCString(ctx_, exc);
                std::string msg = text ? text : "?";
                if (text != NULL)
                    JS_FreeCString(ctx_, text);
                JS_FreeValue(ctx_, exc);
                fail("production fetch microtask threw: " + msg);
            }
        }
    }

    JSValue eval(const std::string& source) const {
        JSValue result =
            JS_Eval(ctx_, source.c_str(), source.size(), "<prod-test>", JS_EVAL_TYPE_GLOBAL);
        if (JS_IsException(result)) {
            JSValue exc = JS_GetException(ctx_);
            const char* text = JS_ToCString(ctx_, exc);
            std::string msg = text ? text : "?";
            if (text != NULL)
                JS_FreeCString(ctx_, text);
            JSValue stack = JS_GetPropertyStr(ctx_, exc, "stack");
            const char* stext = JS_ToCString(ctx_, stack);
            std::string smsg = stext ? stext : "";
            if (stext != NULL)
                JS_FreeCString(ctx_, stext);
            JS_FreeValue(ctx_, stack);
            JS_FreeValue(ctx_, exc);
            fail("production fetch JS exception: " + msg + " in: " + source + "\n" + smsg);
        }
        return result;
    }

  private:
    static JSValue js_noop(JSContext*, JSValueConst, int, JSValueConst*) { return JS_UNDEFINED; }
    static JSValue js_stream_installed(JSContext*, JSValueConst, int, JSValueConst*) {
        ++g_installing_fixture_->stream_installs_;
        return JS_UNDEFINED;
    }
    static JSValue js_zero(JSContext* ctx, JSValueConst, int, JSValueConst*) {
        return JS_NewInt32(ctx, 0);
    }
    static JSValue js_req_limit(JSContext* ctx, JSValueConst, int, JSValueConst*) {
        return JS_NewInt64(ctx, 1024 * 1024);
    }
    static JSValue js_res_limit(JSContext* ctx, JSValueConst, int, JSValueConst*) {
        return JS_NewInt64(ctx, 4 * 1024 * 1024);
    }
    static JSValue js_channel_limits(JSContext* ctx, JSValueConst, int, JSValueConst*) {
        JSValue obj = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, obj, "message", JS_NewInt64(ctx, 1024 * 1024));
        JS_SetPropertyStr(ctx, obj, "queue", JS_NewInt64(ctx, 4 * 1024 * 1024));
        JS_SetPropertyStr(ctx, obj, "send", JS_NewInt64(ctx, 1024 * 1024));
        return obj;
    }
    static JSValue js_observe_promise(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        return argc > 0 ? JS_DupValue(ctx, argv[0]) : JS_UNDEFINED;
    }
    static JSValue js_buffer_alias(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        return QJS_NewArrayBufferAlias(ctx, argc > 0 ? argv[0] : JS_UNDEFINED);
    }
    static JSValue js_install_binding_bridge(JSContext* ctx, JSValueConst, int argc,
                                             JSValueConst* argv) {
        if (g_installing_fixture_ != NULL && argc >= 1 && JS_IsObject(argv[0])) {
            JS_FreeValue(ctx, g_installing_fixture_->bridge_);
            g_installing_fixture_->bridge_ = JS_DupValue(ctx, argv[0]);
        }
        return JS_UNDEFINED;
    }
    static bool set_fn(JSContext* ctx, JSValueConst obj, const char* name, JSCFunction* fn,
                       int length) {
        return JS_SetPropertyStr(ctx, obj, name, JS_NewCFunction(ctx, fn, name, length)) >= 0;
    }

    static int production_bootstrap(TJSRuntime* runtime, JSContext* ctx, void* opaque) {
        ProductionFetchFixture* self = static_cast<ProductionFetchFixture*>(opaque);
        g_installing_fixture_ = self;
        JSValue core = TJS_GetInternalCore(runtime);
        if (!set_fn(ctx, core, "workerletLog", js_noop, 2) ||
            !set_fn(ctx, core, "workerletFetchRequestBodyLimit", js_req_limit, 0) ||
            !set_fn(ctx, core, "workerletFetchResponseBodyLimit", js_res_limit, 0) ||
            !set_fn(ctx, core, "workerletFixedResponseBodyLimit", js_res_limit, 0) ||
            !workerlet::install_encoding_tables(ctx, core) ||
            !workerlet::install_fetch_helpers(ctx, core) ||
            !set_fn(ctx, core, "workerletChannelLimits", js_channel_limits, 0) ||
            !set_fn(ctx, core, "workerletChannelValueKind", js_zero, 1) ||
            !set_fn(ctx, core, "workerletStreamObservePromise", js_observe_promise, 1) ||
            !set_fn(ctx, core, "workerletStreamBufferAlias", js_buffer_alias, 1) ||
            !set_fn(ctx, core, "workerletInstallMicrotaskReporter", js_noop, 1) ||
            !set_fn(ctx, core, "workerletDefineLazyGlobal",
                    workerlet::worker::js_define_lazy_global, 3) ||
            !set_fn(ctx, core, "workerletInstallStreamBridge", js_stream_installed, 6) ||
            !set_fn(ctx, core, "workerletInstallBridge", js_noop, 4) ||
            !set_fn(ctx, core, "workerletInstallBindingBridge", js_install_binding_bridge, 1) ||
            JS_DefinePropertyValueStr(ctx, core, "workerletEnableStreamFencing", JS_TRUE,
                                      JS_PROP_CONFIGURABLE) < 0) {
            g_installing_fixture_ = NULL;
            return -1;
        }
        QJSLazyBytecodeStats bootstrap{}, streams{}, bridge{};
        int rc = TJS_EvalBytecode(ctx, workerlet__bootstrap, workerlet__bootstrap_size, true);
        QJS_GetLazyBytecodeStats(JS_GetRuntime(ctx), &bootstrap);
        require(bootstrap.funcs_total > bootstrap.funcs_materialized,
                "expected lazy bootstrap functions");
        if (rc == 0) {
            JSValue global = JS_GetGlobalObject(ctx);
            if (self->warm_streams_) {
                JSValue reader = JS_GetPropertyStr(ctx, global, "ReadableStreamDefaultReader");
                require(JS_IsFunction(ctx, reader), "missing warm reader");
                JS_FreeValue(ctx, reader);
                QJS_GetLazyBytecodeStats(JS_GetRuntime(ctx), &bootstrap);
            }
            rc = TJS_EvalBytecode(ctx, workerlet__binding_bridge, workerlet__binding_bridge_size,
                                  true);
            QJS_GetLazyBytecodeStats(JS_GetRuntime(ctx), &bridge);
            require(bridge.funcs_total > bootstrap.funcs_total &&
                        bridge.funcs_total - bootstrap.funcs_total >
                            bridge.funcs_materialized - bootstrap.funcs_materialized,
                    "expected lazy Binding bridge functions");
            JSValue record = JS_NewObject(ctx);
            for (const char* name : {"isReadableStream", "isWritableStream"}) {
                JSValue fn = JS_GetPropertyStr(ctx, self->bridge_, name);
                JSValue result = JS_Call(ctx, fn, JS_UNDEFINED, 1, &record);
                require(JS_IsBool(result) && !JS_ToBool(ctx, result), "plain RPC record");
                JS_FreeValue(ctx, result);
                JS_FreeValue(ctx, fn);
            }
            JS_FreeValue(ctx, record);
            // QBC counters cover both images. Count the native Streams installation
            // separately so a lookup in the test cannot hide eager initialization.
            require(self->stream_installs_ == (self->warm_streams_ ? 1 : 0),
                    "non-stream Binding work initialized Streams");
            QJS_GetLazyBytecodeStats(JS_GetRuntime(ctx), &bridge);
            JSValue reader = JS_GetPropertyStr(ctx, global, "ReadableStreamDefaultReader");
            require(JS_IsFunction(ctx, reader), "missing guarded reader");
            JSValue proto = JS_GetPropertyStr(ctx, reader, "prototype");
            JSValue ctor = JS_GetPropertyStr(ctx, proto, "constructor");
            require(JS_IsStrictEqual(ctx, reader, ctor), "guarded reader identity");
            JS_FreeValue(ctx, ctor);
            JS_FreeValue(ctx, proto);
            JS_FreeValue(ctx, reader);
            JS_FreeValue(ctx, global);
            QJS_GetLazyBytecodeStats(JS_GetRuntime(ctx), &streams);
            require(
                self->stream_installs_ == 1 &&
                    (self->warm_streams_ || streams.funcs_materialized > bridge.funcs_materialized),
                "expected one on-demand Streams installation");
        }
        JSAtom hook_atom = JS_NewAtom(ctx, "workerletInstallBindingBridge");
        JS_DeleteProperty(ctx, core, hook_atom, 0);
        JS_FreeAtom(ctx, hook_atom);
        JSAtom fence_atom = JS_NewAtom(ctx, "workerletEnableStreamFencing");
        JS_DeleteProperty(ctx, core, fence_atom, 0);
        JS_FreeAtom(ctx, fence_atom);
        g_installing_fixture_ = NULL;
        return rc;
    }

    static ProductionFetchFixture* g_installing_fixture_;
    bool warm_streams_;
    int stream_installs_ = 0;
    TJSRuntime* runtime_ = NULL;
    JSContext* ctx_ = NULL;
    JSValue bridge_ = JS_UNDEFINED;
};

ProductionFetchFixture* ProductionFetchFixture::g_installing_fixture_ = NULL;

void test_production_fetch_atomic_commit_sync_and_freeze() {
    ProductionFetchFixture user_rt;
    ProductionFetchFixture binding_rt(true);

    auto run_prod_direction = [](ProductionFetchFixture& rt, const char* dir_label) {
        JSContext* ctx = rt.ctx();
        JSRuntime* js_rt = JS_GetRuntime(ctx);
        InterruptProbe probe;
        g_interrupt_probe = &probe;

        JSValue global = JS_GetGlobalObject(ctx);
        JS_SetPropertyStr(ctx, global, "__testPollCount",
                          JS_NewCFunction(ctx, js_poll_count, "__testPollCount", 0));
        JS_SetPropertyStr(ctx, global, "__testBridge", JS_DupValue(ctx, rt.bridge()));
        JS_FreeValue(ctx, global);

        JSValue prepare_fn = JS_GetPropertyStr(ctx, rt.bridge(), "prepareHttpBodyConsumePlan");
        JSValue apply_fn = JS_GetPropertyStr(ctx, rt.bridge(), "applyHttpBodyConsumePlan");
        require(JS_IsFunction(ctx, prepare_fn) && JS_IsFunction(ctx, apply_fn),
                "production bridge missing prepare/apply functions");

        const std::string helper_src =
            std::string(
                "(() => {\n"
                "  const bridge = __testBridge;\n"
                "  let lastPlan = null;\n"
                "  const capturePrepare = (targets) => {\n"
                "    lastPlan = bridge.prepareHttpBodyConsumePlan(targets);\n"
                "    return lastPlan;\n"
                "  };\n"
                "  const noopApply = () => {};\n"
                "  const retryLastPlan = () => { bridge.applyHttpBodyConsumePlan(lastPlan); };\n"
                "  const makeReq = (body) =>\n"
                "    new Request('https://u2-prod.test/req', { method: 'POST', body });\n"
                "  const makeRes = (body) => new Response(body);\n"
                "  const readTextSync = (obj) => {\n"
                "    const out = { done: false, value: null, errName: null, errMsg: null };\n"
                "    obj.text().then(\n"
                "      (v) => { out.done = true; out.value = v; },\n"
                "      (e) => { out.done = true; out.errName = e && e.name;\n"
                "               out.errMsg = e && e.message; }\n"
                "    );\n"
                "    return out;\n"
                "  };\n"
                "  const checkConsumedSync = (obj, kind) => {\n"
                "    const firstUsed = obj.bodyUsed;\n"
                "    const secondUsed = obj.bodyUsed;\n"
                "    const stream = obj.body;\n"
                "    const locked = stream !== null && stream.locked === true;\n"
                "    let readerThrew = false;\n"
                "    try { stream.getReader(); } catch (e) { readerThrew = e instanceof TypeError; }\n"
                "    let cloneThrew = false;\n"
                "    try { obj.clone(); } catch (e) { cloneThrew = e instanceof TypeError; }\n"
                "    const snap = kind === 'req'\n"
                "      ? bridge.inspectRequest(obj)\n"
                "      : bridge.inspectResponse(obj);\n"
                "    const snapRejected = Boolean(snap && typeof snap.error === 'string' &&\n"
                "      snap.error.indexOf('already used') >= 0);\n"
                "    const textState = readTextSync(obj);\n"
                "    const noLeakOk = !Object.prototype.hasOwnProperty.call(obj, '_bodyConsumed') &&\n"
                "      obj._bodyConsumed === undefined;\n"
                "    return {\n"
                "      syncOk: firstUsed === true && secondUsed === true && locked &&\n"
                "              readerThrew && cloneThrew && snapRejected && noLeakOk,\n"
                "      textState\n"
                "    };\n"
                "  };\n") +
            "  const alignCounter = (burn) => {\n"
            "    while (__testPollCount() === 0) {}\n"
            "    let acc = 0;\n"
            "    for (let k = 0; k < burn; ++k) { acc += k; }\n"
            "    return acc;\n"
            "  };\n"
            "  const freezeObj = (o) => Object.freeze(o);\n"
            "  return { capturePrepare, noopApply, retryLastPlan, makeReq, makeRes,\n"
            "           readTextSync, checkConsumedSync, alignCounter, freezeObj };\n"
            "})()";

        JSValue helpers = rt.eval(helper_src);
        JSValue capture_prepare = JS_GetPropertyStr(ctx, helpers, "capturePrepare");
        JSValue noop_apply = JS_GetPropertyStr(ctx, helpers, "noopApply");
        JSValue retry_last_plan = JS_GetPropertyStr(ctx, helpers, "retryLastPlan");
        JSValue make_req = JS_GetPropertyStr(ctx, helpers, "makeReq");
        JSValue make_res = JS_GetPropertyStr(ctx, helpers, "makeRes");
        JSValue read_text_sync = JS_GetPropertyStr(ctx, helpers, "readTextSync");
        JSValue check_consumed_sync = JS_GetPropertyStr(ctx, helpers, "checkConsumedSync");
        JSValue align_counter = JS_GetPropertyStr(ctx, helpers, "alignCounter");
        JSValue freeze_obj = JS_GetPropertyStr(ctx, helpers, "freezeObj");

        auto new_req = [&](const char* body) -> JSValue {
            JSValue a = JS_NewString(ctx, body);
            JSValue r = JS_Call(ctx, make_req, JS_UNDEFINED, 1, &a);
            JS_FreeValue(ctx, a);
            require(!JS_IsException(r) && JS_IsObject(r), "makeReq failed");
            return r;
        };
        auto new_res = [&](const char* body) -> JSValue {
            JSValue a = JS_NewString(ctx, body);
            JSValue r = JS_Call(ctx, make_res, JS_UNDEFINED, 1, &a);
            JS_FreeValue(ctx, a);
            require(!JS_IsException(r) && JS_IsObject(r), "makeRes failed");
            return r;
        };
        auto do_freeze = [&](JSValueConst obj) {
            JSValue arg = JS_DupValue(ctx, obj);
            JSValue r = JS_Call(ctx, freeze_obj, JS_UNDEFINED, 1, &arg);
            JS_FreeValue(ctx, arg);
            require(!JS_IsException(r), "Object.freeze failed");
            JS_FreeValue(ctx, r);
        };
        auto verify_unread_text = [&](JSValueConst obj, const char* expected, const char* msg) {
            JSValue used_v = JS_GetPropertyStr(ctx, obj, "bodyUsed");
            require(!JS_IsException(used_v) && !JS_ToBool(ctx, used_v),
                    (std::string(dir_label) + ": expected bodyUsed===false (" + msg + ")").c_str());
            JS_FreeValue(ctx, used_v);
            JSValue arg = JS_DupValue(ctx, obj);
            JSValue out = JS_Call(ctx, read_text_sync, JS_UNDEFINED, 1, &arg);
            JS_FreeValue(ctx, arg);
            require(!JS_IsException(out), "readTextSync threw");
            rt.drain_jobs();
            JSValue done_v = JS_GetPropertyStr(ctx, out, "done");
            JSValue val_v = JS_GetPropertyStr(ctx, out, "value");
            const char* s = JS_ToCString(ctx, val_v);
            const bool ok = JS_ToBool(ctx, done_v) && s != NULL && std::strcmp(s, expected) == 0;
            if (s != NULL)
                JS_FreeCString(ctx, s);
            JS_FreeValue(ctx, done_v);
            JS_FreeValue(ctx, val_v);
            JS_FreeValue(ctx, out);
            require(ok, (std::string(dir_label) + ": " + msg).c_str());
        };
        auto verify_consumed = [&](JSValueConst obj, const char* kind, const char* msg) {
            JSValue args[2] = {
                JS_DupValue(ctx, obj),
                JS_NewString(ctx, kind),
            };
            JSValue res = JS_Call(ctx, check_consumed_sync, JS_UNDEFINED, 2, args);
            for (int i = 0; i < 2; ++i)
                JS_FreeValue(ctx, args[i]);
            require(!JS_IsException(res) && JS_IsObject(res),
                    (std::string(dir_label) + ": checkConsumedSync threw on " + msg).c_str());
            rt.drain_jobs();
            JSValue sync_ok_v = JS_GetPropertyStr(ctx, res, "syncOk");
            JSValue text_st = JS_GetPropertyStr(ctx, res, "textState");
            JSValue done_v = JS_GetPropertyStr(ctx, text_st, "done");
            JSValue ename_v = JS_GetPropertyStr(ctx, text_st, "errName");
            const char* ename = JS_ToCString(ctx, ename_v);
            const bool ok = JS_ToBool(ctx, sync_ok_v) && JS_ToBool(ctx, done_v) && ename != NULL &&
                            std::strcmp(ename, "TypeError") == 0;
            if (ename != NULL)
                JS_FreeCString(ctx, ename);
            JS_FreeValue(ctx, sync_ok_v);
            JS_FreeValue(ctx, done_v);
            JS_FreeValue(ctx, ename_v);
            JS_FreeValue(ctx, text_st);
            JS_FreeValue(ctx, res);
            require(ok, (std::string(dir_label) + ": " + msg).c_str());
        };

        // 1. Production prepare failure on item 2 leaves real Response #1 unread.
        {
            JSValue r1 = new_res("one");
            JSValue bad = JS_NewObject(ctx);
            workerlet::BindingHttpConsumeBatch batch;
            require(batch.add_target(ctx, r1) && batch.add_target(ctx, bad), "add_target failed");
            std::string err;
            require(!batch.prepare(prepare_fn, &err) && !err.empty(),
                    "production prepare must reject missing-slot item 2");
            verify_unread_text(r1, "one", "real Response #1 stays unread on prepare failure");
            JS_FreeValue(ctx, r1);
            JS_FreeValue(ctx, bad);
        }

        // 2. Production prepare + reset() rollback leaves real Request & Response unread.
        {
            JSValue req = new_req("left");
            JSValue res = new_res("right");
            workerlet::BindingHttpConsumeBatch batch;
            require(batch.add_target(ctx, req) && batch.add_target(ctx, res), "add_target failed");
            std::string err;
            require(batch.prepare(prepare_fn, &err), ("prod prepare failed: " + err).c_str());
            batch.reset();
            verify_unread_text(req, "left", "real Request stays unread after reset");
            verify_unread_text(res, "right", "real Response stays unread after reset");
            JS_FreeValue(ctx, req);
            JS_FreeValue(ctx, res);
        }

        // 3. Round-8 P2 #2: ALL 3 freeze timings on REAL Request & Response
        // with lazy post-publish sync (eager apply omitted via noopApply):
        //   mode 0 = frozen BEFORE prepare()
        //   mode 1 = frozen AFTER publish (tx.committed=true) & BEFORE first read
        //   mode 2 = always writable
        for (int mode = 0; mode < 3; ++mode) {
            JSValue req = new_req("req-freeze-case");
            JSValue res = new_res("res-freeze-case");
            if (mode == 0) {
                do_freeze(req);
                do_freeze(res);
            }
            workerlet::BindingHttpConsumeBatch batch;
            require(batch.add_target(ctx, req) && batch.add_target(ctx, res), "add_target failed");
            std::string err;
            require(batch.prepare(capture_prepare, &err),
                    ("freeze-mode prod prepare failed: " + err).c_str());
            require(batch.commit(noop_apply, &err),
                    ("freeze-mode prod publish failed: " + err).c_str());
            if (mode == 1) {
                do_freeze(req);
                do_freeze(res);
            }
            const std::string tag = "freeze mode " + std::to_string(mode);
            verify_consumed(req, "req", ("real Request " + tag).c_str());
            verify_consumed(res, "res", ("real Response " + tag).c_str());
            // Retry production applyHttpBodyConsumePlanForBinding on already-synced
            // / post-frozen objects must remain idempotent and throw-free.
            JSValue retry_ret = JS_Call(ctx, retry_last_plan, JS_UNDEFINED, 0, NULL);
            require(!JS_IsException(retry_ret),
                    (std::string(dir_label) + ": retryLastPlan threw in " + tag).c_str());
            JS_FreeValue(ctx, retry_ret);
            verify_consumed(req, "req", ("real Request post-retry " + tag).c_str());
            verify_consumed(res, "res", ("real Response post-retry " + tag).c_str());
            JS_FreeValue(ctx, req);
            JS_FreeValue(ctx, res);
        }

        // 4. Round-8 P2 #1: Calibrated REAL QuickJS JS_SetInterruptHandler sweep
        // firing directly inside PRODUCTION applyHttpBodyConsumePlanForBinding /
        // syncSlotIfCommitted on real [Request, Response] batches. Verifies
        // real interrupt fires, commit succeeds atomically, and retrying reads
        // (including after freezing post-interrupt) produces 100% consistent
        // consumed/locked state with ZERO torn state.
        {
            static const int kBurnSweep[] = {9999, 9998, 9997, 9996, 9992, 9988};
            int total_triggers = 0;
            for (size_t si = 0; si < sizeof(kBurnSweep) / sizeof(kBurnSweep[0]); ++si) {
                std::vector<JSValue> objs;
                workerlet::BindingHttpConsumeBatch batch;
                for (int pair = 0; pair < 6; ++pair) {
                    JSValue q = new_req("secret-req");
                    JSValue s = new_res("secret-res");
                    require(batch.add_target(ctx, q) && batch.add_target(ctx, s),
                            "add_target sweep failed");
                    objs.push_back(q);
                    objs.push_back(s);
                }
                std::string err;
                require(batch.prepare(prepare_fn, &err),
                        ("sweep prod prepare failed: " + err).c_str());

                probe.armed = false;
                probe.polls = 0;
                probe.triggers = 0;
                JS_SetInterruptHandler(js_rt, test_interrupt_handler, &probe);
                JSValue burn_arg = JS_NewInt32(ctx, kBurnSweep[si]);
                JSValue aligned = JS_Call(ctx, align_counter, JS_UNDEFINED, 1, &burn_arg);
                JS_FreeValue(ctx, burn_arg);
                require(!JS_IsException(aligned), "alignCounter failed");
                JS_FreeValue(ctx, aligned);

                probe.armed = true;
                const bool committed = batch.commit(apply_fn, &err);
                probe.armed = false;
                JS_SetInterruptHandler(js_rt, NULL, NULL);

                require(committed, (std::string(dir_label) +
                                    ": production commit failed under interrupt sweep: " + err)
                                       .c_str());
                total_triggers += probe.triggers;

                // Freeze half the objects after the interrupted eager flush to
                // exercise BOTH retryable sync and post-publish freeze together.
                for (size_t oi = 0; oi < objs.size(); ++oi) {
                    if ((oi % 2) == (si % 2)) {
                        do_freeze(objs[oi]);
                    }
                    verify_consumed(objs[oi], (oi % 2 == 0) ? "req" : "res",
                                    "real object after mid-production-sync interrupt");
                    JS_FreeValue(ctx, objs[oi]);
                }
            }
            require(total_triggers > 0,
                    (std::string(dir_label) +
                     ": real QuickJS interrupt never fired inside production apply")
                        .c_str());
        }

        JS_FreeValue(ctx, capture_prepare);
        JS_FreeValue(ctx, noop_apply);
        JS_FreeValue(ctx, retry_last_plan);
        JS_FreeValue(ctx, make_req);
        JS_FreeValue(ctx, make_res);
        JS_FreeValue(ctx, read_text_sync);
        JS_FreeValue(ctx, check_consumed_sync);
        JS_FreeValue(ctx, align_counter);
        JS_FreeValue(ctx, freeze_obj);
        JS_FreeValue(ctx, helpers);
        JS_FreeValue(ctx, prepare_fn);
        JS_FreeValue(ctx, apply_fn);
        g_interrupt_probe = NULL;
    };

    run_prod_direction(user_rt, "prod-input(User->Binding)");
    run_prod_direction(binding_rt, "prod-result(Binding->User)");
}

static JSValue js_record_abort_callback(JSContext* ctx, JSValueConst this_val, int argc,
                                        JSValueConst* argv) {
    (void)this_val;
    (void)argc;
    (void)argv;
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue prev = JS_GetPropertyStr(ctx, global, "__abortHits");
    int32_t count = 0;
    JS_ToInt32(ctx, &count, prev);
    JS_FreeValue(ctx, prev);
    JS_SetPropertyStr(ctx, global, "__abortHits", JS_NewInt32(ctx, count + 1));
    JS_FreeValue(ctx, global);
    return JS_UNDEFINED;
}

void test_call_options_signals_abort_reasons_and_error_subclasses() {
    ProductionFetchFixture rt;
    JSContext* ctx = rt.ctx();

    // Null-safety on capture/free intrinsics and materialize_remote_error.
    require(!workerlet::capture_binding_rpc_intrinsics(NULL, NULL), "null capture fails");
    workerlet::BindingRpcIntrinsics intr;
    require(workerlet::capture_binding_rpc_intrinsics(ctx, &intr), "capture intrinsics");
    require(JS_IsException(workerlet::materialize_remote_error(
                NULL, workerlet::RemoteErrorInfo::make_error("x"), &intr)),
            "null ctx materialize returns exception");

    // Round-trip every Error subclass through capture_remote_error + materialize_remote_error.
    const struct {
        const char* expr;
        workerlet::RemoteErrorKind expected_kind;
        const char* expected_name;
    } error_cases[] = {
        {"new Error('base-err')", workerlet::RemoteErrorKind::kError, "Error"},
        {"new TypeError('type-err')", workerlet::RemoteErrorKind::kTypeError, "TypeError"},
        {"new RangeError('range-err')", workerlet::RemoteErrorKind::kRangeError, "RangeError"},
        {"new SyntaxError('syntax-err')", workerlet::RemoteErrorKind::kSyntaxError, "SyntaxError"},
        {"new URIError('uri-err')", workerlet::RemoteErrorKind::kURIError, "URIError"},
        {"new ReferenceError('ref-err')", workerlet::RemoteErrorKind::kReferenceError,
         "ReferenceError"},
        {"new EvalError('eval-err')", workerlet::RemoteErrorKind::kEvalError, "EvalError"},
        {"new DOMException('dom-err', 'TimeoutError')", workerlet::RemoteErrorKind::kDOMException,
         "TimeoutError"},
        {"new QuotaExceededError('quota-err', { quota: 100, requested: 150 })",
         workerlet::RemoteErrorKind::kQuotaExceededError, "QuotaExceededError"},
    };
    for (size_t i = 0; i < sizeof(error_cases) / sizeof(error_cases[0]); ++i) {
        JSValue src = rt.eval(error_cases[i].expr);
        workerlet::RemoteErrorInfo info;
        workerlet::capture_remote_error(ctx, src, &intr, "fallback", &info);
        JS_FreeValue(ctx, src);
        require(info.kind == error_cases[i].expected_kind &&
                    info.name == error_cases[i].expected_name,
                "captured error kind/name mismatch");
        JSValue mat = workerlet::materialize_remote_error(ctx, info, &intr);
        require(!JS_IsException(mat) && JS_IsObject(mat), "materialized error object");
        JSValue name_v = JS_GetPropertyStr(ctx, mat, "name");
        const char* name_s = JS_ToCString(ctx, name_v);
        require(name_s != NULL && std::strcmp(name_s, error_cases[i].expected_name) == 0,
                "materialized error name matches");
        JS_FreeCString(ctx, name_s);
        JS_FreeValue(ctx, name_v);
        JS_FreeValue(ctx, mat);
    }

    // Fallback when intrinsics == NULL materializes a basic Error with message preserved.
    {
        workerlet::RemoteErrorInfo info = workerlet::RemoteErrorInfo::make_type_error("no-intr");
        JSValue mat = workerlet::materialize_remote_error(ctx, info, NULL);
        require(!JS_IsException(mat) && JS_IsError(mat), "null-intrinsics fallback error");
        JS_FreeValue(ctx, mat);
    }

    // capture_abort_reason + materialize_abort_reason across all branches:
    // undefined -> kDefaultAbort, QuotaExceededError/DOMException/RangeError -> kRemoteError,
    // plain value -> kNeutralValue, uncloneable Function/Proxy -> kDefaultAbort.
    {
        workerlet::BindingAbortReason r;
        workerlet::capture_abort_reason(ctx, JS_UNDEFINED, &intr, &r);
        require(r.kind == workerlet::BindingAbortReason::Kind::kDefaultAbort,
                "undefined abort reason -> default");
        JSValue m = workerlet::materialize_abort_reason(ctx, r, &intr);
        require(!JS_IsException(m) && JS_IsObject(m), "materialize default abort");
        JS_FreeValue(ctx, m);

        const char* err_reasons[] = {
            "new QuotaExceededError('q-abort', { quota: 10, requested: 20 })",
            "new DOMException('d-abort', 'AbortError')",
            "new RangeError('r-abort')",
        };
        for (size_t i = 0; i < 3; ++i) {
            JSValue v = rt.eval(err_reasons[i]);
            workerlet::capture_abort_reason(ctx, v, &intr, &r);
            JS_FreeValue(ctx, v);
            require(r.kind == workerlet::BindingAbortReason::Kind::kRemoteError,
                    "structured error abort reason captured as kRemoteError");
            JSValue mat = workerlet::materialize_abort_reason(ctx, r, &intr);
            require(!JS_IsException(mat) && JS_IsObject(mat), "materialize error abort reason");
            JS_FreeValue(ctx, mat);
        }

        JSValue plain = rt.eval("({ code: 'CANCELLED', n: 7 })");
        workerlet::capture_abort_reason(ctx, plain, &intr, &r);
        JS_FreeValue(ctx, plain);
        require(r.kind == workerlet::BindingAbortReason::Kind::kNeutralValue,
                "plain object abort reason captured as kNeutralValue");
        JSValue mat_plain = workerlet::materialize_abort_reason(ctx, r, &intr);
        require(!JS_IsException(mat_plain) && JS_IsObject(mat_plain),
                "materialize neutral abort reason");
        JS_FreeValue(ctx, mat_plain);

        JSValue uncloneable = rt.eval("new Proxy({}, {})");
        workerlet::capture_abort_reason(ctx, uncloneable, &intr, &r);
        JS_FreeValue(ctx, uncloneable);
        require(r.kind == workerlet::BindingAbortReason::Kind::kDefaultAbort,
                "uncloneable abort reason falls back safely to kDefaultAbort");
    }

    // binding_signal_* helpers on real AbortController.signal (live listener, remove, reason).
    {
        JSValue global = JS_GetGlobalObject(ctx);
        JS_SetPropertyStr(ctx, global, "__abortHits", JS_NewInt32(ctx, 0));
        JS_FreeValue(ctx, global);

        JSValue ac1 = rt.eval("globalThis.__ac1 = new AbortController(); __ac1.signal");
        JSValue ac2 = rt.eval("globalThis.__ac2 = new AbortController(); __ac2.signal");
        JSValue cb = JS_NewCFunction(ctx, js_record_abort_callback, "onAbort", 0);

        bool aborted = true;
        require(workerlet::binding_signal_is_aborted(ctx, ac1, &intr, &aborted) && !aborted,
                "fresh signal not aborted");
        require(workerlet::binding_signal_add_abort_listener(ctx, ac1, cb, &intr),
                "add abort listener on ac1");
        require(workerlet::binding_signal_add_abort_listener(ctx, ac2, cb, &intr),
                "add abort listener on ac2");
        workerlet::binding_signal_remove_abort_listener(ctx, ac2, cb, &intr);

        JSValue trig = rt.eval("__ac1.abort('stop-now'); __ac2.abort('ignored'); __abortHits");
        int32_t hits = 0;
        require(JS_ToInt32(ctx, &hits, trig) == 0 && hits == 1,
                "only non-removed abort listener fired");
        JS_FreeValue(ctx, trig);

        require(workerlet::binding_signal_is_aborted(ctx, ac1, &intr, &aborted) && aborted,
                "aborted signal reports true");
        JSValue reason = JS_UNDEFINED;
        require(workerlet::binding_signal_read_reason(ctx, ac1, &intr, &reason),
                "read abort reason");
        const char* rstr = JS_ToCString(ctx, reason);
        require(rstr != NULL && std::strcmp(rstr, "stop-now") == 0, "abort reason string matches");
        JS_FreeCString(ctx, rstr);
        JS_FreeValue(ctx, reason);

        // Invalid/proxy/null arguments fail closed cleanly.
        JSValue proxy_sig = rt.eval("new Proxy(__ac1.signal, {})");
        require(!workerlet::binding_signal_is_aborted(ctx, proxy_sig, &intr, &aborted),
                "proxy signal rejected");
        require(!workerlet::binding_signal_read_reason(ctx, proxy_sig, &intr, &reason),
                "proxy signal read_reason rejected");
        require(!workerlet::binding_signal_is_aborted(ctx, ac1, NULL, &aborted),
                "null intrinsics rejected");
        require(!workerlet::binding_signal_read_reason(ctx, ac1, &intr, NULL),
                "null out_reason rejected");
        require(!workerlet::binding_signal_add_abort_listener(ctx, ac1, cb, NULL),
                "add listener null intrinsics rejected");
        workerlet::binding_signal_remove_abort_listener(ctx, proxy_sig, cb, NULL);
        JS_FreeValue(ctx, proxy_sig);
        JS_FreeValue(ctx, cb);
        JS_FreeValue(ctx, ac1);
        JS_FreeValue(ctx, ac2);
    }

    // parse_binding_call_options: valid forms + intrinsics==NULL probe + every rejection branch.
    {
        workerlet::BindingCallOptions opts;
        std::string err;
        require(!workerlet::parse_binding_call_options(NULL, JS_UNDEFINED, &intr, &opts, &err),
                "null ctx rejected");
        require(!workerlet::parse_binding_call_options(ctx, JS_UNDEFINED, &intr, NULL, &err),
                "null out rejected");
        require(workerlet::parse_binding_call_options(ctx, JS_UNDEFINED, &intr, &opts, &err) &&
                    !opts.has_timeout_ms && !opts.has_signal,
                "undefined options accepted");
        require(workerlet::parse_binding_call_options(ctx, JS_NULL, &intr, &opts, &err),
                "null options accepted");

        JSValue valid_obj = rt.eval("({ timeoutMs: 250, signal: new AbortController().signal })");
        require(workerlet::parse_binding_call_options(ctx, valid_obj, &intr, &opts, &err) &&
                    opts.has_timeout_ms && opts.timeout_ms == 250 && opts.has_signal &&
                    JS_IsObject(opts.signal),
                "valid timeoutMs + signal parsed");
        workerlet::free_binding_call_options(ctx, &opts);
        JS_FreeValue(ctx, valid_obj);

        // Undefined property values and null-prototype plain object accepted; intrinsics==NULL
        // prototype probe path exercised.
        JSValue undef_fields = rt.eval("Object.assign(Object.create(null), "
                                       "{ timeoutMs: undefined, signal: undefined })");
        require(workerlet::parse_binding_call_options(ctx, undef_fields, NULL, &opts, &err) &&
                    !opts.has_timeout_ms && !opts.has_signal,
                "null-proto object with undefined fields accepted under null intrinsics");
        workerlet::free_binding_call_options(ctx, &opts);
        JS_FreeValue(ctx, undef_fields);

        const char* bad_opts[] = {
            "42",
            "[]",
            "() => {}",
            "new Proxy({}, {})",
            "new Date()",
            "({ [Symbol('k')]: 1 })",
            "({ get timeoutMs() { return 10; } })",
            "({ timeoutMs: -1 })",
            "({ timeoutMs: NaN })",
            "({ timeoutMs: Infinity })",
            "({ timeoutMs: 1e15 })",
            "({ timeoutMs: '10' })",
            "({ signal: {} })",
            "({ unknownKey: true })",
        };
        for (size_t i = 0; i < sizeof(bad_opts) / sizeof(bad_opts[0]); ++i) {
            JSValue v = rt.eval(bad_opts[i]);
            require(!workerlet::parse_binding_call_options(ctx, v, &intr, &opts, &err) &&
                        !err.empty(),
                    (std::string("bad option was accepted: ") + bad_opts[i]).c_str());
            JS_FreeValue(ctx, v);
        }
    }

    workerlet::free_binding_rpc_intrinsics(ctx, &intr);
}

void test_method_validation_extractors_and_rpc_target_edge_cases() {
    // valid_binding_method_name boundaries.
    require(!workerlet::valid_binding_method_name(NULL, 0), "null name rejected");
    require(!workerlet::valid_binding_method_name(""), "empty name rejected");
    require(!workerlet::valid_binding_method_name(std::string(65, 'a')), ">64 chars rejected");
    require(workerlet::valid_binding_method_name(std::string(64, 'a')), "exact 64 chars accepted");
    require(!workerlet::valid_binding_method_name("1abc"), "leading digit rejected");
    require(!workerlet::valid_binding_method_name("bad-name"), "hyphen rejected");
    require(!workerlet::valid_binding_method_name(std::string("a\0b", 3)), "embedded NUL rejected");
    const char* reserved[] = {"constructor", "prototype", "__proto__", "then", "catch", "finally"};
    for (size_t i = 0; i < sizeof(reserved) / sizeof(reserved[0]); ++i) {
        require(!workerlet::valid_binding_method_name(reserved[i]),
                "reserved method name rejected");
    }
    require(workerlet::valid_binding_method_name("$fetch_1"), "$fetch_1 accepted");
    require(workerlet::valid_binding_method_name("_step"), "_step accepted");

    // estimate_neutral_value_bytes across proxy kinds.
    {
        workerlet::NeutralValue s;
        s.kind = workerlet::NeutralValue::Kind::kReadableStreamProxy;
        require(workerlet::estimate_neutral_value_bytes(s) == 16, "readable stream estimate");
        s.kind = workerlet::NeutralValue::Kind::kWritableStreamProxy;
        require(workerlet::estimate_neutral_value_bytes(s) == 16, "writable stream estimate");
        s.kind = workerlet::NeutralValue::Kind::kRpcHandleProxy;
        s.handle_methods = {"alpha", "beta"};
        require(workerlet::estimate_neutral_value_bytes(s) == 32 + 5 + 16 + 4 + 16,
                "handle proxy estimate");
    }

    RuntimeFixture f;
    JSContext* ctx = f.ctx();
    std::string err;
    size_t copies = 99;

    // extract_neutral_http_request_meta error branches.
    workerlet::NeutralHttpRequest req_meta;
    require(!workerlet::extract_neutral_http_request_meta(NULL, JS_UNDEFINED, &req_meta, NULL, NULL,
                                                          &err, &copies) &&
                copies == 0,
            "req meta null ctx rejected");
    const char* bad_req_metas[] = {
        "42",
        "({ get url() { throw new Error('boom'); } })",
        "({ url: 1, method: 'GET', credentials: 'same-origin', redirect: 'follow' })",
        "({ url: 'https://a/', method: 1, credentials: 'same-origin', redirect: 'follow' })",
        "({ url: 'https://a/', method: 'GET', credentials: 1, redirect: 'follow' })",
        "({ url: 'https://a/', method: 'GET', credentials: 'same-origin', redirect: 1 })",
        "({ url: 'https://a/', method: 'GET', credentials: 'same-origin', redirect: 'follow', "
        "mode: 123 })",
        "({ url: 'https://a/', method: 'GET', credentials: 'same-origin', redirect: 'follow', "
        "get mode() { throw new Error('boom'); } })",
    };
    for (size_t i = 0; i < sizeof(bad_req_metas) / sizeof(bad_req_metas[0]); ++i) {
        JSValue v = f.eval(bad_req_metas[i]);
        require(!workerlet::extract_neutral_http_request_meta(ctx, v, &req_meta, NULL, NULL, &err,
                                                              &copies) &&
                    copies == 0,
                (std::string("bad req meta accepted: ") + bad_req_metas[i]).c_str());
        JS_FreeValue(ctx, v);
    }
    // Optional mode omitted/null succeeds with has_mode == false.
    {
        JSValue v = f.eval("({ url: 'https://a/', method: 'GET', credentials: 'omit', "
                           "redirect: 'follow', mode: null })");
        require(workerlet::extract_neutral_http_request_meta(ctx, v, &req_meta, NULL, NULL, &err,
                                                             &copies) &&
                    !req_meta.has_mode && copies == 4,
                "null optional mode accepted");
        JS_FreeValue(ctx, v);
    }

    // extract_neutral_http_response_meta error branches.
    workerlet::NeutralHttpResponse res_meta;
    require(!workerlet::extract_neutral_http_response_meta(NULL, JS_UNDEFINED, &res_meta, NULL,
                                                           NULL, &err, &copies),
            "res meta null ctx rejected");
    const char* bad_res_metas[] = {
        "null",
        "({ get status() { throw new Error('boom'); } })",
        "({ status: '200', redirected: false, statusText: 'OK', url: '', type: 'default' })",
        "({ status: 99, redirected: false, statusText: 'OK', url: '', type: 'default' })",
        "({ status: 600, redirected: false, statusText: 'OK', url: '', type: 'default' })",
        "({ status: 200.5, redirected: false, statusText: 'OK', url: '', type: 'default' })",
        "({ status: 200, get redirected() { throw new Error('boom'); } })",
        "({ status: 200, redirected: 1, statusText: 'OK', url: '', type: 'default' })",
        "({ status: 200, redirected: false, statusText: 1, url: '', type: 'default' })",
        "({ status: 200, redirected: false, statusText: 'OK', url: 1, type: 'default' })",
        "({ status: 200, redirected: false, statusText: 'OK', url: '', type: 1 })",
    };
    for (size_t i = 0; i < sizeof(bad_res_metas) / sizeof(bad_res_metas[0]); ++i) {
        JSValue v = f.eval(bad_res_metas[i]);
        require(!workerlet::extract_neutral_http_response_meta(ctx, v, &res_meta, NULL, NULL, &err,
                                                               &copies) &&
                    copies == 0,
                (std::string("bad res meta accepted: ") + bad_res_metas[i]).c_str());
        JS_FreeValue(ctx, v);
    }
    // Status 0 (opaque/error response) is valid.
    {
        JSValue v = f.eval("({ status: 0, redirected: false, statusText: '', url: '', "
                           "type: 'opaque' })");
        require(workerlet::extract_neutral_http_response_meta(ctx, v, &res_meta, NULL, NULL, &err,
                                                              &copies) &&
                    res_meta.status == 0 && res_meta.type == "opaque",
                "status 0 opaque response metadata accepted");
        JS_FreeValue(ctx, v);
    }

    // extract_neutral_header_pairs edge cases.
    std::vector<std::pair<std::string, std::string>> headers = {{"keep", "me"}};
    require(!workerlet::extract_neutral_header_pairs(NULL, JS_UNDEFINED, &headers, NULL, NULL, &err,
                                                     &copies),
            "headers null ctx rejected");
    require(workerlet::extract_neutral_header_pairs(ctx, JS_NULL, &headers, NULL, NULL, &err,
                                                    &copies) &&
                headers.empty(),
            "null headers clears out");
    const char* bad_headers[] = {
        "({})",           "Array.from({ length: 257 }, (_, i) => ['h' + i, 'v'])",
        "['not-a-pair']", "[[123, 'v']]",
        "[['k', 456]]",   "[['k', 'x'.repeat(70000)]]",
    };
    for (size_t i = 0; i < sizeof(bad_headers) / sizeof(bad_headers[0]); ++i) {
        headers = {{"sentinel", "untouched"}};
        JSValue v = f.eval(bad_headers[i]);
        require(
            !workerlet::extract_neutral_header_pairs(ctx, v, &headers, NULL, NULL, &err, &copies) &&
                copies == 0 && headers.size() == 1 && headers[0].first == "sentinel",
            (std::string("bad headers accepted or mutated out: ") + bad_headers[i]).c_str());
        JS_FreeValue(ctx, v);
    }

    // inspect_rpc_target_methods edge cases: null args, Proxy proto, shadowed derived method,
    // >1024 props across chain, >max_methods, accessor, invalid method name, empty methods.
    {
        JSValue obj_proto = f.eval("Object.prototype");
        std::vector<std::string> methods;
        std::map<std::string, JSValue> fns;
        auto free_fns = [&]() {
            for (std::map<std::string, JSValue>::iterator it = fns.begin(); it != fns.end(); ++it) {
                JS_FreeValue(ctx, it->second);
            }
            fns.clear();
        };

        require(!workerlet::inspect_rpc_target_methods(NULL, JS_UNDEFINED, JS_UNDEFINED, obj_proto,
                                                       16, &methods, &fns, NULL, NULL, &err,
                                                       &copies),
                "null ctx inspect rejected");

        // Shadowed method in derived class overrides base class without duplication.
        JSValue shadowed = f.eval("(() => { class Base { ping() { return 'base'; } "
                                  "onlyBase() { return 1; } } "
                                  "class Derived extends Base { ping() { return 'derived'; } } "
                                  "const d = new Derived(); d.dataProp = 7; return d; })()");
        require(workerlet::inspect_rpc_target_methods(ctx, shadowed, JS_UNDEFINED, obj_proto, 16,
                                                      &methods, &fns, NULL, NULL, &err, &copies) &&
                    methods.size() == 2 && fns.size() == 2,
                "derived shadowed method deduplicated cleanly");
        // Verify fns["ping"] calls Derived.prototype.ping ('derived').
        JSValue ping_res = JS_Call(ctx, fns["ping"], shadowed, 0, NULL);
        const char* ps = JS_ToCString(ctx, ping_res);
        require(ps != NULL && std::strcmp(ps, "derived") == 0, "derived ping won over base");
        JS_FreeCString(ctx, ps);
        JS_FreeValue(ctx, ping_res);
        free_fns();
        JS_FreeValue(ctx, shadowed);

        // Proxy in prototype chain rejected.
        JSValue proxy_proto = f.eval("Object.create(new Proxy({ ok() {} }, {}))");
        require(!workerlet::inspect_rpc_target_methods(ctx, proxy_proto, JS_UNDEFINED, obj_proto,
                                                       16, &methods, &fns, NULL, NULL, &err,
                                                       &copies) &&
                    err.find("Proxy") != std::string::npos,
                "Proxy in prototype chain rejected");
        JS_FreeValue(ctx, proxy_proto);

        // Multi-level >1024 unique properties across base + derived triggers seen_limit.
        JSValue over_seen = f.eval("(() => { const b = {}; for (let i = 0; i < 600; ++i) "
                                   "b['b' + i] = 1; const d = Object.create(b); "
                                   "for (let i = 0; i < 600; ++i) d['d' + i] = 1; return d; })()");
        require(!workerlet::inspect_rpc_target_methods(ctx, over_seen, JS_UNDEFINED, obj_proto, 16,
                                                       &methods, &fns, NULL, NULL, &err, &copies),
                ">1024 cumulative properties across prototype chain rejected");
        JS_FreeValue(ctx, over_seen);

        // Single object >1024 properties rejected immediately.
        JSValue over_single = f.eval("(() => { const o = {}; for (let i = 0; i < 1030; ++i) "
                                     "o['p' + i] = 1; return o; })()");
        require(!workerlet::inspect_rpc_target_methods(ctx, over_single, JS_UNDEFINED, obj_proto,
                                                       16, &methods, &fns, NULL, NULL, &err,
                                                       &copies),
                ">1024 single-object properties rejected");
        JS_FreeValue(ctx, over_single);

        // Accessor, invalid method name, >max_methods, and empty method set all fail closed.
        const char* bad_targets[] = {
            "({ get trap() { return 1; }, ok() {} })",
            "({ 'bad-name'() {} })",
            "({ then() {} })",
            "({ a() {}, b() {}, c() {} })", // max_methods = 2 below
            "({ x: 1, y: 2 })",
        };
        for (size_t i = 0; i < sizeof(bad_targets) / sizeof(bad_targets[0]); ++i) {
            JSValue v = f.eval(bad_targets[i]);
            require(!workerlet::inspect_rpc_target_methods(ctx, v, JS_UNDEFINED, obj_proto, 2,
                                                           &methods, &fns, NULL, NULL, &err,
                                                           &copies),
                    (std::string("bad RpcTarget accepted: ") + bad_targets[i]).c_str());
            JS_FreeValue(ctx, v);
        }

        JS_FreeValue(ctx, obj_proto);
    }

    // BindingHttpConsumeBatch invalid-state / contains / reset idempotency checks.
    {
        workerlet::BindingHttpConsumeBatch batch;
        require(batch.prepare(JS_UNDEFINED, &err), "prepare on empty batch is a safe no-op");
        require(batch.commit(JS_UNDEFINED, &err), "commit on empty batch is a safe no-op");
        JSValue obj = f.eval("({})");
        require(!batch.contains(JS_UNDEFINED) && !batch.contains(obj),
                "contains false on empty batch");
        require(!batch.add_target(NULL, obj) && !batch.add_target(ctx, JS_UNDEFINED),
                "add_target rejects null ctx and non-object");
        require(batch.add_target(ctx, obj), "add_target accepts valid object");
        require(batch.contains(obj) && batch.targets.size() == 1, "contains finds added target");
        require(!batch.commit(JS_UNDEFINED, &err), "commit on non-empty unprepared batch fails");
        require(batch.empty(), "failed commit resets batch");

        require(batch.add_target(ctx, obj), "re-add target for prepare failure cases");
        require(!batch.prepare(JS_UNDEFINED, &err), "prepare with non-function fails");
        const char* bad_preps[] = {
            "() => ({ tx: null })",
            "() => ({ tx: {} })",
            "() => ({ tx: { committed: true } })",
            "() => ({ tx: Object.freeze({ committed: false }) })",
            "() => { throw new Error('prep-fail'); }",
        };
        for (size_t i = 0; i < sizeof(bad_preps) / sizeof(bad_preps[0]); ++i) {
            JSValue fn = f.eval(bad_preps[i]);
            require(!batch.prepare(fn, &err),
                    (std::string("bad prepare accepted: ") + bad_preps[i]).c_str());
            JS_FreeValue(ctx, fn);
        }
        batch.reset();
        batch.reset();
        JS_FreeValue(ctx, obj);
    }
}

void test_randomized_clone_and_options_fuzz_stress() {
    RuntimeFixture f;
    JSContext* ctx = f.ctx();
    std::uint64_t rng = UINT64_C(0x9E3779B97F4A7C15);
    auto next_u64 = [&]() -> std::uint64_t {
        rng ^= rng << 13;
        rng ^= rng >> 7;
        rng ^= rng << 17;
        return rng;
    };

    struct ByteBudget {
        std::size_t used = 0;
        std::size_t limit = 0;
    };
    auto reserve_cb = [](std::size_t delta, std::string* err, void* opaque) -> bool {
        ByteBudget* b = static_cast<ByteBudget*>(opaque);
        if (delta > b->limit || b->used > b->limit - delta) {
            if (err != NULL) {
                *err = "randomized test byte limit exceeded";
            }
            return false;
        }
        b->used += delta;
        return true;
    };

    // Install a strict structural & value fidelity comparator in JS so every accepted
    // randomized round-trip verifies exact type, Object.is, Date timestamp, Uint8Array
    // byte-for-byte content + buffer isolation, Array elements, and plain-object key order.
    JSValue install_cmp = f.eval(R"JS(
(() => {
  function deepStrictDiff(a, b, path) {
    if (typeof a !== typeof b) return path + ':typeof(' + typeof a + '!=' + typeof b + ')';
    if (a === null || b === null || typeof a !== 'object') {
      return Object.is(a, b) ? '' : (path + ':val(' + String(a) + '!=' + String(b) + ')');
    }
    if (a === b) return path + ':same-ref';
    if (a instanceof Date || b instanceof Date) {
      if (!(a instanceof Date) || !(b instanceof Date)) return path + ':date-type';
      return Object.is(a.getTime(), b.getTime()) ? '' : (path + ':date-ts');
    }
    if (a instanceof Uint8Array || b instanceof Uint8Array) {
      if (!(a instanceof Uint8Array) || !(b instanceof Uint8Array)) return path + ':u8-type';
      if (a.buffer === b.buffer) return path + ':u8-shared-buf';
      if (a.byteLength !== b.byteLength) return path + ':u8-len';
      for (let i = 0; i < a.byteLength; ++i) {
        if (a[i] !== b[i]) return path + ':u8[' + i + ']';
      }
      return '';
    }
    if (Array.isArray(a) || Array.isArray(b)) {
      if (!Array.isArray(a) || !Array.isArray(b)) return path + ':arr-type';
      if (a.length !== b.length) return path + ':arr-len(' + a.length + '!=' + b.length + ')';
      for (let i = 0; i < a.length; ++i) {
        const d = deepStrictDiff(a[i], b[i], path + '[' + i + ']');
        if (d) return d;
      }
      return '';
    }
    if (Object.getPrototypeOf(b) !== null) return path + ':proto';
    const ka = Object.keys(a);
    const kb = Object.keys(b);
    if (ka.length !== kb.length) return path + ':key-len';
    for (let i = 0; i < ka.length; ++i) {
      if (ka[i] !== kb[i]) return path + ':key[' + i + ']';
      const d = deepStrictDiff(a[ka[i]], b[kb[i]], path + '.' + ka[i]);
      if (d) return d;
    }
    return '';
  }
  globalThis.__deepStrictDiff = (a, b) => deepStrictDiff(a, b, '$');
  return true;
})()
)JS");
    require(JS_ToBool(ctx, install_cmp) == 1, "install randomized deepStrictDiff comparator");
    JS_FreeValue(ctx, install_cmp);

    JSValue global_obj = JS_GetGlobalObject(ctx);
    JSValue cmp_fn = JS_GetPropertyStr(ctx, global_obj, "__deepStrictDiff");
    require(JS_IsFunction(ctx, cmp_fn), "__deepStrictDiff must be a function");
    auto assert_deep_strict_equal = [&](JSValue orig, JSValue round, int iter) {
        JSValue argv[2] = {orig, round};
        JSValue diff_val = JS_Call(ctx, cmp_fn, global_obj, 2, argv);
        require(!JS_IsException(diff_val), "deepStrictDiff threw exception");
        const char* diff_cstr = JS_ToCString(ctx, diff_val);
        const std::string diff = diff_cstr ? diff_cstr : "null-cstr";
        if (diff_cstr) {
            JS_FreeCString(ctx, diff_cstr);
        }
        JS_FreeValue(ctx, diff_val);
        const std::string msg =
            "randomized clone fidelity mismatch on iter=" + std::to_string(iter) + ": " + diff;
        require(diff.empty(), msg.c_str());
    };

    // Fixed exact 127B / 128B / 129B tight-budget boundary checks (both raw Uint8Array
    // [exact N bytes] and ASCII string [exact len + 1 overhead bytes]) so any false
    // rejection of valid <=128B values fails immediately instead of hiding behind retries.
    struct FixedBudgetCase {
        const char* expr;
        std::size_t expected_bytes;
        bool accept_under_128;
    };
    const FixedBudgetCase boundary_cases[] = {
        {"new Uint8Array(127)", 127, true},  {"new Uint8Array(128)", 128, true},
        {"new Uint8Array(129)", 129, false}, {"'a'.repeat(126)", 127, true},
        {"'a'.repeat(127)", 128, true},      {"'a'.repeat(128)", 129, false},
    };
    for (int bi = 0; bi < static_cast<int>(sizeof(boundary_cases) / sizeof(boundary_cases[0]));
         ++bi) {
        const FixedBudgetCase& tc = boundary_cases[bi];
        JSValue bval = f.eval(tc.expr);
        ByteBudget b128;
        b128.limit = 128;
        workerlet::BindingCloneHooks bhooks;
        bhooks.reserve_bytes = reserve_cb;
        bhooks.opaque = &b128;
        workerlet::NeutralValue bneutral;
        std::string berr;
        const bool bok = workerlet::neutral_from_js_ex(ctx, bval, &bneutral, &berr, &bhooks);
        if (tc.accept_under_128) {
            require(bok && b128.used == tc.expected_bytes,
                    "127B/128B boundary value must be accepted under 128B budget");
            JSValue bround = workerlet::neutral_to_js_ex(ctx, bneutral, &bhooks);
            require(!JS_IsException(bround), "127B/128B boundary value must materialize cleanly");
            assert_deep_strict_equal(bval, bround, -100 - bi);
            JS_FreeValue(ctx, bround);
        } else {
            require(!bok && berr.find("randomized test byte limit exceeded") != std::string::npos &&
                        b128.used <= 128,
                    "129B boundary value must reject under 128B budget");
            ByteBudget b129;
            b129.limit = 129;
            workerlet::BindingCloneHooks bhooks129;
            bhooks129.reserve_bytes = reserve_cb;
            bhooks129.opaque = &b129;
            workerlet::NeutralValue bneutral129;
            std::string berr129;
            require(workerlet::neutral_from_js_ex(ctx, bval, &bneutral129, &berr129, &bhooks129) &&
                        b129.used == tc.expected_bytes,
                    "129B boundary value must be accepted under 129B budget");
            JSValue bround = workerlet::neutral_to_js_ex(ctx, bneutral129, &bhooks129);
            require(!JS_IsException(bround), "129B boundary value must materialize under 129B");
            assert_deep_strict_equal(bval, bround, -200 - bi);
            JS_FreeValue(ctx, bround);
        }
        JS_FreeValue(ctx, bval);
    }

    // Build randomized JS expressions mixing valid nested structures, slices, dates, bigints,
    // NUL strings, and adversarial values (Proxy, Function, getter, cycle, >64 depth),
    // checking BOTH the exact accept/reject oracle AND full deep value fidelity on every accept.
    std::size_t ok_count = 0;
    std::size_t tight_ok_count = 0;
    std::size_t rej_count = 0;
    std::size_t budget_rej_count = 0;
    for (int iter = 0; iter < 400; ++iter) {
        const std::uint64_t r = next_u64();
        std::string expr;
        bool expect_structurally_valid = true;
        const int mode = static_cast<int>(r % 10);
        if (mode == 0) {
            // Deep nested array: depth <= 64 must accept; depth > 64 must reject.
            const int depth = static_cast<int>((r >> 8) % 72) + 1;
            expect_structurally_valid =
                (depth <= static_cast<int>(workerlet::kMaxBindingCloneDepth));
            for (int d = 0; d < depth; ++d) {
                expr += "[";
            }
            expr += std::to_string(iter);
            for (int d = 0; d < depth; ++d) {
                expr += "]";
            }
        } else if (mode == 1) {
            // Nested object with random keys including empty key and NUL bytes.
            const int keys = static_cast<int>((r >> 8) % 12) + 1;
            expr = "({";
            for (int k = 0; k < keys; ++k) {
                if (k > 0) {
                    expr += ",";
                }
                if (k == 0 && (r & 16)) {
                    expr += "'': 'empty-key-" + std::to_string(iter) + "'";
                } else if (k == 1 && (r & 32)) {
                    expr += "'k\\u0000z': 'v\\u0000w-" + std::to_string(iter) + "'";
                } else {
                    expr += "'k" + std::to_string(k) + "': " +
                            ((k % 3 == 0) ? "BigInt(" + std::to_string(iter * 17 + k) + ")"
                             : (k % 3 == 1)
                                 ? "new Uint8Array([" + std::to_string((iter + k) & 255) + ", 255])"
                                 : "new Date(" + std::to_string(1700000000000LL + iter) + ")");
                }
            }
            expr += "})";
        } else if (mode == 2) {
            // Sliced TypedArray view with non-zero byteOffset over non-zero patterned backing.
            const int off = static_cast<int>((r >> 8) % 8);
            const int len = static_cast<int>((r >> 16) % 16);
            expr = "(() => { const b = new Uint8Array(32); for (let i = 0; i < 32; ++i) b[i] = "
                   "(i * 7 + " +
                   std::to_string(iter & 31) + ") & 255; return new Uint8Array(b.buffer, " +
                   std::to_string(off) + ", " + std::to_string(len) + "); })()";
        } else if (mode == 3) {
            // Adversarial throwing getter (must NEVER execute).
            expect_structurally_valid = false;
            expr = "({ ok: 1, get boom() { globalThis.__fuzzGetterRan = true; return 2; } })";
        } else if (mode == 4) {
            // Adversarial Proxy inside nested structure.
            expect_structurally_valid = false;
            expr = "({ nested: [1, new Proxy({}, { get() { globalThis.__fuzzGetterRan = true; } "
                   "})] })";
        } else if (mode == 5) {
            // Uncloneable function / symbol / RegExp.
            expect_structurally_valid = false;
            const int sub = static_cast<int>((r >> 8) % 3);
            expr = (sub == 0)   ? "({ fn: () => 1 })"
                   : (sub == 1) ? "({ s: Symbol('x') })"
                                : "({ re: /abc/g })";
        } else if (mode == 6) {
            // Cyclic object graph.
            expect_structurally_valid = false;
            expr = "(() => { const a = { x: 1 }; a.self = a; return a; })()";
        } else {
            // Mixed valid nested graph with strings, numbers (incl. -0/NaN), bools, null, undef.
            const int n = static_cast<int>((r >> 8) % 10) + 1;
            expr = "({ arr: [";
            for (int k = 0; k < n; ++k) {
                if (k > 0) {
                    expr += ",";
                }
                expr += (k % 4 == 0)   ? "null"
                        : (k % 4 == 1) ? "undefined"
                        : (k % 4 == 2) ? (k % 2 ? "true" : "false")
                                       : "'str-" + std::to_string(iter + k) + "'";
            }
            const std::string num_expr = (iter % 11 == 0) ? "-0"
                                         : (iter % 13 == 0)
                                             ? "NaN"
                                             : std::to_string((iter % 2 == 0) ? iter * 0.5 : -iter);
            expr += "], num: " + num_expr + " })";
        }

        JSValue val = f.eval(expr);
        const bool tight_budget = (iter % 5 == 0);
        ByteBudget budget;
        budget.limit = tight_budget ? 128 : 64 * 1024;
        workerlet::BindingCloneHooks hooks;
        hooks.reserve_bytes = reserve_cb;
        hooks.opaque = &budget;

        workerlet::NeutralValue neutral;
        std::string err;
        const bool cloned = workerlet::neutral_from_js_ex(ctx, val, &neutral, &err, &hooks);
        if (!expect_structurally_valid) {
            const std::string msg =
                "invalid randomized input must be rejected on iter=" + std::to_string(iter);
            require(!cloned && !err.empty(), msg.c_str());
            ++rej_count;
        } else if (cloned) {
            ++ok_count;
            if (tight_budget) {
                ++tight_ok_count;
            }
            require(budget.used <= budget.limit, "clone byte budget respected");
            JSValue round = workerlet::neutral_to_js_ex(ctx, neutral, &hooks);
            require(!JS_IsException(round), "valid cloned neutral value must materialize cleanly");
            assert_deep_strict_equal(val, round, iter);
            JS_FreeValue(ctx, round);
        } else {
            // A structurally valid sample may reject ONLY under the tight 128B byte budget AND
            // ONLY when its true generous-budget byte cost strictly exceeds 128B; verify both
            // the exact budget diagnostic, generous.used > budget.limit, and full round-trip
            // fidelity under a generous 64 KiB budget!
            const std::string rej_msg =
                "structurally valid randomized input unexpectedly rejected on iter=" +
                std::to_string(iter) + ": " + err;
            require(tight_budget &&
                        err.find("randomized test byte limit exceeded") != std::string::npos,
                    rej_msg.c_str());
            ++budget_rej_count;
            ++rej_count;
            ByteBudget generous;
            generous.limit = 64 * 1024;
            workerlet::BindingCloneHooks generous_hooks;
            generous_hooks.reserve_bytes = reserve_cb;
            generous_hooks.opaque = &generous;
            workerlet::NeutralValue full_neutral;
            std::string full_err;
            const std::string retry_msg =
                "valid sample failed under generous budget on iter=" + std::to_string(iter) + ": " +
                full_err;
            const bool retry_ok =
                workerlet::neutral_from_js_ex(ctx, val, &full_neutral, &full_err, &generous_hooks);
            require(retry_ok, (retry_msg + full_err).c_str());
            const std::string false_rej_msg =
                "tight 128B budget falsely rejected valid sample with actual cost " +
                std::to_string(generous.used) + "B <= 128B on iter=" + std::to_string(iter);
            require(generous.used > budget.limit, false_rej_msg.c_str());
            JSValue round = workerlet::neutral_to_js_ex(ctx, full_neutral, &generous_hooks);
            require(!JS_IsException(round), "valid re-cloned neutral value must materialize");
            assert_deep_strict_equal(val, round, iter);
            JS_FreeValue(ctx, round);
        }
        JS_FreeValue(ctx, val);
    }
    JS_FreeValue(ctx, cmp_fn);
    JS_FreeValue(ctx, global_obj);

    JSValue ran = f.eval("Boolean(globalThis.__fuzzGetterRan)");
    require(JS_ToBool(ctx, ran) == 0, "randomized fuzz stress must never execute getters/traps");
    JS_FreeValue(ctx, ran);
    require(ok_count > 100 && tight_ok_count >= 20 && rej_count > 50 && budget_rej_count > 0,
            "randomized stress hit accept, tight-budget-accept, structural-reject, and "
            "tight-budget-reject paths");
}

void test_header_bag_pool_capacity_trims_after_delete() {
    const size_t empty_index_buckets = std::unordered_map<std::string, size_t>().bucket_count();
    workerlet::HeaderBagData* bag = workerlet::HeaderBagData::create();
    for (int i = 0; i < 256; ++i) {
        bag->append_normalized("set-cookie", "k" + std::to_string(i) + "=v", false);
    }
    require(bag->cookies.size() == 256 && bag->cookies.capacity() >= 256,
            "expected 256 cookies before delete");
    bag->delete_normalized("set-cookie");
    require(bag->cookies.empty() && bag->cookies.capacity() >= 256,
            "delete_normalized clears cookies while retaining vector capacity");

    for (int i = 0; i < 48; ++i) {
        bag->append_normalized("x-hdr-" + std::to_string(i), "val", false);
    }
    require(bag->index.bucket_count() > empty_index_buckets,
            "expected promoted header index bucket table");
    for (int i = 0; i < 48; ++i) {
        bag->delete_normalized("x-hdr-" + std::to_string(i));
    }
    require(bag->entries.empty() && bag->index.empty() &&
                bag->index.bucket_count() > empty_index_buckets,
            "deleting all headers leaves empty index with retained buckets before recycle");

    // Oversized value (>4 KiB) + repeated overwrites must compact dead arena
    // bytes while live, and recycle must release oversized arena capacity.
    std::string big_val(6144, 'z');
    bag->set_normalized("x-big", big_val, false);
    for (int i = 0; i < 64; ++i) {
        bag->set_normalized("x-big", std::string(100 + (i % 17), 'a'), false);
    }
    require(bag->arena.size() <= 4096,
            "repeated HeaderBagData overwrites must compact dead arena space");
    bag->set_normalized("x-big", big_val, false);
    require(bag->arena.capacity() >= 6144, "expected >4 KiB arena before delete/recycle");
    bag->delete_normalized("x-big");

    bag->release();
    workerlet::HeaderBagData* reused = workerlet::HeaderBagData::create();
    require(reused == bag, "expected pooled HeaderBagData to be reused");
    require(reused->cookies.empty() && reused->cookies.capacity() <= 8,
            "recycled HeaderBagData must trim oversized empty cookies capacity");
    require(reused->entries.empty() && reused->entries.capacity() <= 32,
            "recycled HeaderBagData must trim oversized entries capacity");
    require(reused->arena.empty() && reused->arena.capacity() <= 4096,
            "recycled HeaderBagData must release oversized arena capacity");
    require(reused->index.empty() && reused->index.bucket_count() <= empty_index_buckets,
            "recycled HeaderBagData must release oversized empty index buckets");
    reused->release();
}

void test_header_bag_self_alias_and_repeated_append() {
    // 1. Self-aliasing borrowed HeaderSlice into bag->arena across reallocations
    //    must preserve exact bytes for both append_normalized and set_normalized.
    workerlet::HeaderBagData* bag = workerlet::HeaderBagData::create();
    bag->set_normalized("x-seed", "seed-value-0123456789", false);
    bag->set_normalized("x-target", "init", false);
    for (int i = 0; i < 16; ++i) {
        workerlet::HeaderSlice key_alias;
        workerlet::HeaderSlice val_alias;
        require(bag->get("x-seed", &val_alias), "missing x-seed");
        const size_t idx = bag->find_index("x-target");
        require(idx != static_cast<size_t>(-1), "missing x-target");
        key_alias = bag->key_view(bag->entries[idx]);
        bag->append_normalized(key_alias, val_alias, false);
    }
    workerlet::HeaderSlice target_out;
    require(bag->get("x-target", &target_out), "missing x-target after self-alias appends");
    std::string expected = "init";
    for (int i = 0; i < 16; ++i) {
        expected += ", seed-value-0123456789";
    }
    require(std::string(target_out.data(), target_out.size()) == expected,
            "self-alias append_normalized corrupted bytes");

    // Self-alias set_normalized: key and value both borrow from bag->arena while
    // overwriting with a larger self-aliased slice that can reallocate arena.
    bag->set_normalized("x-big-src", std::string(2048, 'Q'), false);
    {
        workerlet::HeaderSlice val_alias;
        require(bag->get("x-big-src", &val_alias), "missing x-big-src");
        const size_t idx = bag->find_index("x-target");
        require(idx != static_cast<size_t>(-1), "missing x-target before self-alias set");
        workerlet::HeaderSlice key_alias = bag->key_view(bag->entries[idx]);
        bag->set_normalized(key_alias, val_alias, false);
    }
    require(bag->get("x-target", &target_out) &&
                std::string(target_out.data(), target_out.size()) == std::string(2048, 'Q'),
            "self-alias set_normalized corrupted bytes");
    bag->release();

    // 2. Repeated 128 appends on the same header key:
    //    Case A (already at arena tail): exact joined bytes and zero dead arena growth.
    workerlet::HeaderBagData* tail_bag = workerlet::HeaderBagData::create();
    std::string expected_128;
    for (int i = 0; i < 128; ++i) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "v%07d", i);
        if (i > 0) {
            expected_128 += ", ";
        }
        expected_128 += buf;
        tail_bag->append_normalized("x-rep", buf, false);
    }
    workerlet::HeaderSlice rep_out;
    require(tail_bag->get("x-rep", &rep_out) &&
                std::string(rep_out.data(), rep_out.size()) == expected_128,
            "tail 128-append HeaderBagData value mismatch");
    require(tail_bag->arena.size() == std::strlen("x-rep") + expected_128.size(),
            "tail 128-append HeaderBagData must append in place without dead bytes");
    // Repeated tail overwrites via set_normalized stay flat in arena size.
    for (int i = 0; i < 64; ++i) {
        tail_bag->set_normalized("x-rep", "short-v" + std::to_string(i), false);
    }
    require(tail_bag->get("x-rep", &rep_out) &&
                std::string(rep_out.data(), rep_out.size()) == "short-v63",
            "tail set_normalized overwrite value mismatch");
    require(tail_bag->arena.size() == std::strlen("x-rep") + std::strlen("short-v63"),
            "tail set_normalized must overwrite in place without dead arena growth");
    tail_bag->release();

    //    Case B (non-tail initial position): 1st append relocates to tail,
    //    subsequent 127 appends grow in place (linear arena size, not O(N^2)).
    workerlet::HeaderBagData* mid_bag = workerlet::HeaderBagData::create();
    mid_bag->append_normalized("x-mid", "v0000000", false);
    mid_bag->append_normalized("x-after", "keep-me", false);
    for (int i = 1; i < 128; ++i) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "v%07d", i);
        mid_bag->append_normalized("x-mid", buf, false);
    }
    workerlet::HeaderSlice mid_out;
    workerlet::HeaderSlice after_out;
    require(mid_bag->get("x-mid", &mid_out) &&
                std::string(mid_out.data(), mid_out.size()) == expected_128,
            "non-tail 128-append HeaderBagData value mismatch");
    require(mid_bag->get("x-after", &after_out) &&
                std::string(after_out.data(), after_out.size()) == "keep-me",
            "sibling header corrupted during 128-append");
    require(mid_bag->arena.size() <= expected_128.size() + 128,
            "non-tail 128-append must stay O(N) in arena bytes");
    mid_bag->release();

    // 3. Tail-shrink compaction: expanding a non-tail entry moves it to the
    //    arena tail leaving a dead hole; shrinking that tail entry back down
    //    must re-evaluate compact_arena_if_needed() so live objects do not
    //    retain oversized dead arena storage.
    workerlet::HeaderBagData* shrink_bag = workerlet::HeaderBagData::create();
    shrink_bag->set_normalized("a", std::string(8192, 'x'), false);
    shrink_bag->set_normalized("b", "q", false);
    shrink_bag->set_normalized("a", std::string(16384, 'y'), false);
    shrink_bag->set_normalized("a", "v", false);
    workerlet::HeaderSlice a_out;
    workerlet::HeaderSlice b_out;
    require(shrink_bag->get("a", &a_out) && a_out == "v",
            "tail-shrink compacted header 'a' value mismatch");
    require(shrink_bag->get("b", &b_out) && b_out == "q",
            "tail-shrink compacted header 'b' value mismatch");
    require(shrink_bag->live_bytes == 4 && shrink_bag->arena.size() == 4,
            "tail-shrink must compact dead arena bytes down to live_bytes");
    shrink_bag->release();
}

void test_round7_headers_url_and_search_params_contracts() {
    ProductionFetchFixture fx;
    JSValue res = fx.eval(R"JS(
(() => {
  const assert = (cond, msg) => {
    if (!cond) throw new Error('Round 7 assertion failed: ' + msg);
  };

  // --- Cut 1: Object.create(null) headers fast path & adversarial bailouts ---
  {
    const emptyNull = Object.create(null);
    const h0 = new Headers(emptyNull);
    assert([...h0].length === 0, 'empty null-proto Headers');
    const r0 = new Response(null, { headers: emptyNull });
    assert([...r0.headers].length === 0, 'empty null-proto Response (null body)');
    const r0Text = new Response('ok', { headers: emptyNull });
    assert(r0Text.headers.get('content-type') === 'text/plain;charset=UTF-8', 'empty null-proto Response (text body)');

    const populated = Object.create(null);
    populated['X-Upper'] = '  val1  ';
    populated['content-type'] = 'application/json';
    populated['Set-Cookie'] = 'a=1';
    for (let i = 0; i < 20; i++) {
      populated['x-k' + String(i).padStart(2, '0')] = 'v' + i;
    }
    const h1 = new Headers(populated);
    assert(h1.get('x-upper') === 'val1', 'null-proto uppercase + trim');
    assert(h1.get('content-type') === 'application/json', 'null-proto lowercase');
    assert(h1.getSetCookie().join(',') === 'a=1', 'null-proto set-cookie');
    assert([...h1].length === 23, 'null-proto >16 overflow count');

    const req1 = new Request('https://example.com/r7', { method: 'POST', headers: populated });
    assert(req1.headers.get('x-upper') === 'val1', 'Request null-proto headers');

    // Getter on Object.create(null) must bail out cleanly to JS slow path in order.
    const trace = [];
    const withGetter = Object.create(null);
    Object.defineProperty(withGetter, 'X-A', {
      enumerable: true,
      get() { trace.push('A'); return '1'; },
    });
    Object.defineProperty(withGetter, 'X-B', {
      enumerable: true,
      get() { trace.push('B'); return '2'; },
    });
    const hg = new Headers(withGetter);
    assert(trace.join(',') === 'A,B', 'null-proto getter order');
    assert(hg.get('x-a') === '1' && hg.get('x-b') === '2', 'null-proto getter values');

    // Own [Symbol.iterator] on Object.create(null) must bail out to sequence path.
    const withIter = Object.create(null);
    withIter['x-ignored'] = 'no';
    withIter[Symbol.iterator] = function* () {
      yield ['X-From-Iter', 'yes'];
    };
    const hi = new Headers(withIter);
    assert(hi.get('x-from-iter') === 'yes' && !hi.has('x-ignored'), 'null-proto own iterator');

    // Polluting Object.prototype[Symbol.iterator] must NOT affect Object.create(null).
    const origProtoIter = Object.getOwnPropertyDescriptor(Object.prototype, Symbol.iterator);
    Object.defineProperty(Object.prototype, Symbol.iterator, {
      configurable: true,
      writable: true,
      value: function* () { yield ['x-proto', 'bad']; },
    });
    try {
      const n2 = Object.create(null);
      n2['x-direct'] = 'ok';
      const hn2 = new Headers(n2);
      assert(hn2.get('x-direct') === 'ok' && !hn2.has('x-proto'), 'null-proto ignores Object.prototype[Symbol.iterator]');
    } finally {
      if (origProtoIter) Object.defineProperty(Object.prototype, Symbol.iterator, origProtoIter);
      else delete Object.prototype[Symbol.iterator];
    }

    // Invalid header name / value on Object.create(null) must throw TypeError.
    let badNameThrew = false;
    try {
      const bad = Object.create(null);
      bad['bad name'] = 'ok';
      new Headers(bad);
    } catch (e) {
      badNameThrew = e instanceof TypeError;
    }
    assert(badNameThrew, 'null-proto invalid name throws TypeError');

    let badValThrew = false;
    try {
      const bad = Object.create(null);
      bad['x-ok'] = 'a\0b';
      new Headers(bad);
    } catch (e) {
      badValThrew = e instanceof TypeError;
    }
    assert(badValThrew, 'null-proto invalid value throws TypeError');
  }

  // --- Cut 2: Native C++ HeadersIterator & forEach ---
  {
    const h = new Headers([
      ['z-last', '3'],
      ['a-first', '1'],
      ['set-cookie', 'c1=1'],
      ['set-cookie', 'c2=2'],
      ['m-mid', '2'],
    ]);
    const eIt = h.entries();
    const kIt = h.keys();
    const vIt = h.values();
    assert(Object.getPrototypeOf(eIt) !== Object.getPrototypeOf(kIt), 'distinct entry/key protos');
    assert(Object.getPrototypeOf(kIt) !== Object.getPrototypeOf(vIt), 'distinct key/value protos');
    assert(eIt.next !== kIt.next && kIt.next !== vIt.next, 'distinct next functions');
    assert(Object.prototype.toString.call(eIt) === '[object EntryIterator]', 'EntryIterator tag');
    assert(Object.prototype.toString.call(kIt) === '[object KeyIterator]', 'KeyIterator tag');
    assert(Object.prototype.toString.call(vIt) === '[object ValueIterator]', 'ValueIterator tag');
    assert(eIt[Symbol.iterator].name === '' && eIt[Symbol.iterator].length === 0, 'anonymous Symbol.iterator');
    assert(typeof eIt.return === 'undefined', 'no return method');

    // Cross-kind & generic receiver rejection.
    let crossThrew = false;
    try { eIt.next.call(kIt); } catch (e) { crossThrew = e instanceof TypeError; }
    assert(crossThrew, 'cross-kind next throws');
    let symThrew = false;
    try { eIt[Symbol.iterator].call({}); } catch (e) { symThrew = e instanceof TypeError; }
    assert(symThrew, 'generic receiver Symbol.iterator throws');

    // Fetch Standard live iteration semantics across mutations during iteration.
    const first = eIt.next();
    assert(Object.keys(first).join(',') === 'done,value', 'result keys order done,value');
    assert(first.done === false && first.value[0] === 'a-first' && first.value[1] === '1', 'first entry');
    h.delete('m-mid');
    h.append('b-new', '9');
    const rest = [...eIt];
    assert(rest.length === 4, 'live iteration observes mutations');
    assert(rest[0][0] === 'b-new' && rest[0][1] === '9' &&
           rest[1][0] === 'set-cookie' && rest[1][1] === 'c1=1' &&
           rest[2][0] === 'set-cookie' && rest[2][1] === 'c2=2' && rest[3][0] === 'z-last',
           'live sorted order with multi set-cookie');
    const doneRes = eIt.next();
    assert(doneRes.done === true && Object.prototype.hasOwnProperty.call(doneRes, 'value') && doneRes.value === undefined,
           'done result shape');

    // Immutable Headers (Response.redirect) iteration + forEach.
    const redir = Response.redirect('https://example.com/next', 302);
    const seen = [];
    redir.headers.forEach((v, k, parent) => {
      assert(parent === redir.headers, 'forEach parent identity');
      seen.push(k + '=' + v);
    });
    assert(seen.join(',') === 'location=https://example.com/next', 'immutable forEach');
    assert([...redir.headers].length === 1, 'immutable iterator');
  }

  // --- Cut 3: Native C++ URL, URLSearchParams & URLSearchParamsIterator ---
  {
    // Empty query zero-alloc path + live append before first .next().
    const u0 = new URL('https://example.com/api/v1');
    const sp0 = u0.searchParams;
    assert(sp0 === u0.searchParams, 'searchParams cached identity');
    assert(sp0.size === 0 && sp0.toString() === '' && sp0.get('a') === null && !sp0.has('a') && sp0.getAll('a').length === 0,
           'empty searchParams accessors');
    assert([...sp0].length === 0 && [...sp0.keys()].length === 0 && [...sp0.values()].length === 0,
           'empty searchParams iterators');
    assert(URLSearchParams.prototype[Symbol.iterator] === URLSearchParams.prototype.entries,
           'URLSearchParams Symbol.iterator === entries');
    assert(Object.prototype.toString.call(sp0.entries()) === '[object URLSearchParams Iterator]',
           'URLSearchParams Iterator tag');

    const liveSp = new URLSearchParams();
    const liveIt = liveSp.entries();
    liveSp.append('k1', 'v1');
    const step1 = liveIt.next();
    assert(!step1.done && step1.value[0] === 'k1' && step1.value[1] === 'v1', 'live append before first next');
    for (let i = 0; i < 40; i++) liveSp.append('extra' + i, String(i));
    const step2 = liveIt.next();
    assert(!step2.done && step2.value[0] === 'extra0' && step2.value[1] === '0', 'live append mid-iteration survives realloc');

    // Live mutation during forEach (triggers ada vector realloc -> ASan safety check).
    const feSp = new URLSearchParams('a=1&b=2&c=3');
    const feSeen = [];
    feSp.forEach((v, k, parent) => {
      assert(parent === feSp, 'urlsp forEach parent');
      feSeen.push(k + '=' + v);
      if (k === 'a') {
        feSp.delete('b');
        for (let i = 0; i < 32; i++) feSp.append('z' + i, String(i));
      }
    });
    assert(feSeen[0] === 'a=1' && feSeen[1] === 'c=3' && feSeen.length === 34, 'urlsp forEach live mutation');

    // Double leading '?' preserves second '?' as part of first key (WPT url-constructor).
    const uDoubleQ = new URL('??a=b&c=d', 'http://example.org/foo/bar');
    assert(uDoubleQ.searchParams.toString() === '%3Fa=b&c=d', 'URL double-? searchParams');
    assert(new URLSearchParams('??a=b').toString() === '%3Fa=b', 'URLSearchParams double-?');

    // Detached searchParams outliving parent URL + user-induced cycle GC safety.
    {
      const detached = new URL('https://example.com/detach?a=1').searchParams;
      detached.append('b', '2');
      assert(detached.toString() === 'a=1&b=2', 'detached searchParams survives parent URL drop');
      for (let i = 0; i < 64; i++) {
        const cyc = new URL('https://example.com/cyc?k=' + i);
        cyc.searchParams.back = cyc;
      }
    }

    // Bidirectional URL <-> URLSearchParams sync including bare '?'.
    const u1 = new URL('https://example.com/p?');
    u1.searchParams.delete('missing');
    assert(u1.href === 'https://example.com/p' && u1.search === '', 'delete clears bare ?');
    u1.searchParams.append('b', '2');
    u1.searchParams.append('a', '1');
    assert(u1.search === '?b=2&a=1', 'append syncs to URL');
    u1.searchParams.sort();
    assert(u1.search === '?a=1&b=2', 'sort syncs to URL');
    u1.search = '?x=9';
    assert(u1.searchParams.get('x') === '9' && u1.searchParams.size === 1, 'url.search syncs to searchParams');
    u1.search = '';
    assert(u1.searchParams.size === 0 && [...u1.searchParams].length === 0, 'url.search clear syncs');

    // USVString lone surrogate replacement + record key deduplication.
    const uSur = new URL('https://example.com/\uD800');
    assert(uSur.pathname === '/%EF%BF%BD', 'URL ctor USVString surrogate');
    uSur.hash = '#\uDC00';
    assert(uSur.hash === '#%EF%BF%BD', 'URL setter USVString surrogate');
    const spSur = new URLSearchParams({ '\uD800': 'first', '\uDC00': 'second' });
    assert(spSur.size === 1 && spSur.get('\uFFFD') === 'second', 'URLSearchParams record USVString dedup');

    // Copy constructor fast path & overridden Symbol.iterator slow path.
    const spCopy = new URLSearchParams(u1.searchParams);
    assert(spCopy.size === 0, 'fast copy empty');
    const spSrc = new URLSearchParams('a=1&a=2');
    const spCopy2 = new URLSearchParams(spSrc);
    assert(spCopy2.toString() === 'a=1&a=2', 'fast copy non-empty');
    spSrc[Symbol.iterator] = function* () { yield ['override', 'yes']; };
    const spCopy3 = new URLSearchParams(spSrc);
    assert(spCopy3.toString() === 'override=yes', 'custom Symbol.iterator slow copy');

    // Subclassing + sealed/frozen read-only queries.
    class SubURL extends URL {}
    class SubSP extends URLSearchParams {}
    const su = new SubURL('https://example.com/sub?q=1');
    const ssp = new SubSP('k=v');
    assert(su instanceof SubURL && su instanceof URL && su.pathname === '/sub', 'URL subclass');
    assert(ssp instanceof SubSP && ssp instanceof URLSearchParams && ssp.get('k') === 'v', 'URLSearchParams subclass');
    Object.freeze(su);
    Object.freeze(ssp);
    assert(su.href === 'https://example.com/sub?q=1' && su.searchParams.get('q') === '1', 'frozen URL readable');
    assert(ssp.size === 1 && [...ssp].length === 1, 'frozen URLSearchParams readable');

    // URL.canParse / URL.parse + Invalid ASCII IDNA fallback without breaking normal URLs.
    assert(URL.canParse('https://example.com/ok') === true, 'canParse valid');
    assert(URL.canParse('not a url') === false, 'canParse invalid');
    assert(URL.parse('https://example.com/ok').pathname === '/ok', 'URL.parse valid');
    assert(URL.parse('not a url') === null, 'URL.parse invalid');
    assert(URL.canParse('http://xn--/path?q=1') === true, 'canParse invalid ASCII IDNA fallback');
    const fb = new URL('http://xn--/path?q=1');
    assert(fb.hostname === 'xn--' && fb.pathname === '/path' && fb.toString() === 'http://xn--/path?q=1' &&
           fb.toJSON() === 'http://xn--/path?q=1' && fb.searchParams.get('q') === '1', 'IDNA fallback getters');
    let fbMutThrew = false;
    try { fb.pathname = '/other'; } catch (e) { fbMutThrew = e instanceof TypeError; }
    assert(fbMutThrew, 'IDNA fallback mutation throws');
    const afterFb = new URL('https://example.com/still-works?x=1');
    assert(afterFb.pathname === '/still-works' && afterFb.searchParams.get('x') === '1', 'normal URL works after fallback');
  }
  return 'ok';
})()
)JS");
    const char* s = JS_ToCString(fx.ctx(), res);
    require(s != NULL && std::strcmp(s, "ok") == 0,
            "test_round7_headers_url_and_search_params_contracts failed");
    JS_FreeCString(fx.ctx(), s);
    JS_FreeValue(fx.ctx(), res);
}

void test_url_search_params_collection_uses_intrinsics() {
    ProductionFetchFixture fx;
    JSValue result = fx.eval(R"JS(
      (() => {
        const sequence = [['x', '1'], ['y', '2']];
        const record = {x: '1', y: '2'};
        function check(init) {
          if (new URLSearchParams(init).toString() !== 'x=1&y=2')
            throw new Error('incorrect URLSearchParams entries');
        }
        function unexpected() { throw new Error('unexpected call to a replaced intrinsic'); }

        const length = Array.prototype.length;
        try {
          Object.defineProperty(Array.prototype, '1', {configurable: true, set: unexpected});
          check(sequence);
          check(record);
        } finally {
          delete Array.prototype[1];
          Array.prototype.length = length;
        }

        const descriptor = {__proto__: null, configurable: true, get: unexpected};
        try {
          Object.defineProperty(Object.prototype, 'get', descriptor);
          Object.defineProperty(Object.prototype, 'set', descriptor);
          check(sequence);
          check(record);
        } finally {
          delete Object.prototype.get;
          delete Object.prototype.set;
        }

        const keys = Object.keys, from = Array.from;
        const set = Map.prototype.set, each = Map.prototype.forEach;
        try {
          Map.prototype.set = Map.prototype.forEach = Object.keys = Array.from = unexpected;
          check(record);
        } finally {
          Map.prototype.set = set;
          Map.prototype.forEach = each;
          Object.keys = keys;
          Array.from = from;
        }
        return true;
      })()
    )JS");
    require(JS_ToBool(fx.ctx(), result) == 1, "URLSearchParams sequence and record collection");
    JS_FreeValue(fx.ctx(), result);
}

void test_shutdown_callback_registration_owner() {
    RuntimeFixture fx;
    JSContext* ctx = fx.ctx();
    std::vector<JSValue> first, second;
    JSValue callback_a = fx.eval("globalThis.calls = ''; () => { calls += 'A'; }");
    JSValue callback_b = fx.eval("() => { calls += 'B'; }");
    require(JS_IsUndefined(workerlet::register_binding_shutdown_callback(ctx, "a", "a", false,
                                                                         &first, callback_a)),
            "register A");
    require(JS_IsUndefined(workerlet::register_binding_shutdown_callback(ctx, "b", "b", false,
                                                                         &second, callback_b)),
            "register B");
    require(JS_IsException(workerlet::register_binding_shutdown_callback(ctx, "b", "a", false,
                                                                         &first, callback_b)),
            "foreign registration succeeded");
    JSValue error = JS_GetException(ctx);
    JSValue global = JS_GetGlobalObject(ctx);
    JS_SetPropertyStr(ctx, global, "foreignError", error);
    JS_FreeValue(ctx, global);
    JSValue rejected = fx.eval("foreignError instanceof TypeError && "
                               "foreignError.message.includes('another binding')");
    require(JS_ToBool(ctx, rejected) == 1, "wrong owner rejection");
    JS_FreeValue(ctx, rejected);
    require(first.size() == 1 && second.size() == 1, "foreign registration changed callbacks");
    for (JSValue callback : {second.front(), first.front()}) {
        JSValue result = JS_Call(ctx, callback, JS_UNDEFINED, 0, nullptr);
        require(!JS_IsException(result), "registered callback failed");
        JS_FreeValue(ctx, result);
    }
    JSValue ordered = fx.eval("calls === 'BA'");
    require(JS_ToBool(ctx, ordered) == 1, "wrong callback owners or invocation counts");
    JS_FreeValue(ctx, ordered);
    JS_FreeValue(ctx, first.front());
    JS_FreeValue(ctx, second.front());
    JS_FreeValue(ctx, callback_a);
    JS_FreeValue(ctx, callback_b);
}

void test_record_deleting_later_key() {
    ProductionFetchFixture fx;
    JSValue result = fx.eval(R"JS(
        (() => {
          // Per Web IDL record<USVString, USVString>, deleting a later own key
          // during an earlier getter omits it (even if present on prototype).
          const proto = { b: 'inherited' };
          const reads = [];
          const init = Object.create(proto);
          Object.defineProperty(init, 'a', {
            enumerable: true, configurable: true,
            get() {
              reads.push('a');
              delete this.b;
              Object.defineProperty(this, 'c', { enumerable: false });
              Object.defineProperty(this, 'd', { enumerable: true });
              return 1;
            },
          });
          Object.defineProperty(init, 'b', {
            enumerable: true, configurable: true,
            get() { reads.push('b'); return 2; },
          });
          Object.defineProperty(init, 'c', {
            enumerable: true, configurable: true,
            get() { reads.push('c'); return 3; },
          });
          Object.defineProperty(init, 'd', {
            enumerable: false, configurable: true,
            get() { reads.push('d'); return 4; },
          });
          const params = new URLSearchParams(init);
          return reads.join() === 'a,d' && !Object.hasOwn(init, 'b') &&
                 params.toString() === 'a=1&d=4' &&
                 [...params.keys()].join() === 'a,d' && params.get('b') === null &&
                 params.get('c') === null && params.get('d') === '4';
        })()
    )JS");
    require(JS_ToBool(fx.ctx(), result) == 1,
            "Web IDL record must re-check own descriptor and enumerability per key");
    JS_FreeValue(fx.ctx(), result);
}

void test_idna_fallback_after_deleting_tojson() {
    ProductionFetchFixture fx;
    JSValue result = fx.eval(R"JS(
        delete URL.prototype.toJSON;
        for (let attempt = 0; attempt < 2; attempt++) {
          const url = new URL('http://xn--/path?q=1');
          if (url.hostname !== 'xn--' || url.searchParams.get('q') !== '1' ||
              Object.hasOwn(URL.prototype, 'toJSON')) {
            throw new Error('IDNA fallback changed the hostname, query, or deleted method');
          }
        }
        true;
    )JS");
    require(JS_ToBool(fx.ctx(), result) == 1, "IDNA fallback on first and subsequent use");
    JS_FreeValue(fx.ctx(), result);
}

void test_round7_urlsp_iterator_and_copy_contracts() {
    ProductionFetchFixture fx;
    JSValue res = fx.eval(R"JS(
(() => {
  function assert(cond, msg) {
    if (!cond) throw new Error('assert failed: ' + msg);
  }
  // URLSearchParams copy must read [Symbol.iterator] at most once, honor a
  // changing getter or overridden iterator.next(), and keep live iterators
  // observing appended entries even after returning { done: true }.
  let getterCalls = 0;
  const spGetter = new URLSearchParams('orig=1');
  Object.defineProperty(spGetter, Symbol.iterator, {
    configurable: true,
    get() {
      getterCalls++;
      const n = getterCalls;
      return function* () { yield ['call', String(n)]; };
    },
  });
  const copiedGetter = new URLSearchParams(spGetter);
  assert(getterCalls === 1 && copiedGetter.toString() === 'call=1', 'copy reads @@iterator once');

  let changingCalls = 0;
  const spChanging = new URLSearchParams('x=1');
  Object.defineProperty(spChanging, Symbol.iterator, {
    configurable: true,
    get() {
      changingCalls++;
      if (changingCalls > 1) throw new Error('second read');
      return URLSearchParams.prototype.entries;
    },
  });
  const copiedChanging = new URLSearchParams(spChanging);
  assert(changingCalls === 1 && copiedChanging.toString() === 'x=1', 'changing getter read once');

  const spCustomNext = new URLSearchParams('orig=1');
  const iterProto = Object.getPrototypeOf(spCustomNext.entries());
  const origNext = iterProto.next;
  let customNextCalls = 0;
  try {
    iterProto.next = function () {
      customNextCalls++;
      if (customNextCalls === 1) return { value: ['custom', '1'], done: false };
      return { value: undefined, done: true };
    };
    const copiedCustom = new URLSearchParams(spCustomNext);
    assert(copiedCustom.toString() === 'custom=1' && customNextCalls === 2, 'custom iterator.next honored');
  } finally {
    iterProto.next = origNext;
  }

  const spLive = new URLSearchParams('a=1');
  const liveIter = spLive.entries();
  const s1 = liveIter.next();
  const s2 = liveIter.next();
  spLive.append('b', '2');
  const s3 = liveIter.next();
  assert(!s1.done && s1.value[0] === 'a' && s1.value[1] === '1', 'live iter step 1');
  assert(s2.done === true, 'live iter step 2 done');
  assert(!s3.done && s3.value[0] === 'b' && s3.value[1] === '2', 'live iter sees append after done');

  const spEmptyLive = new URLSearchParams();
  const emptyLiveIter = spEmptyLive.entries();
  assert(emptyLiveIter.next().done === true, 'empty live iter initially done');
  spEmptyLive.append('k', 'v');
  const s4 = emptyLiveIter.next();
  assert(!s4.done && s4.value[0] === 'k' && s4.value[1] === 'v', 'empty live iter sees append after done');

  // Slow iterator path must invoke @@iterator / next via Reflect.apply (never
  // reading user-defined .call getters), follow Web IDL sequence<sequence<USVString>>
  // element-by-element conversion order before checking pair arity, reject
  // non-iterable array-likes, and never call iterator.return() on step.value,
  // conversion, or arity errors.
  {
    const log = [];
    let done = false;
    function nextFn() {
      log.push('next');
      if (!done) { done = true; return { value: ['x', '1'], done: false }; }
      return { value: undefined, done: true };
    }
    function iterFn() {
      log.push('iter');
      return { next: nextFn };
    }
    Object.defineProperty(iterFn, 'call', { get() { log.push('get-call'); throw new Error('shadowed call'); } });
    Object.defineProperty(nextFn, 'call', { get() { log.push('get-call'); throw new Error('shadowed call'); } });
    const spShadowed = new URLSearchParams({ [Symbol.iterator]: iterFn });
    assert(spShadowed.toString() === 'x=1' && log.join(',') === 'iter,next,next',
           'shadowed .call on iter/next not read');
  }
  {
    // Inner element USVString conversion must happen before stepping to the next inner item.
    const log = [];
    let state = 'before';
    let innerStep = 0;
    const innerIterable = {
      [Symbol.iterator]() {
        return {
          next() {
            innerStep++;
            if (innerStep === 1) {
              log.push('key');
              return {
                done: false,
                value: {
                  toString() {
                    log.push('stringify-key');
                    state = 'after';
                    return 'k';
                  },
                },
              };
            }
            if (innerStep === 2) {
              log.push('value');
              return { done: false, value: state };
            }
            log.push('end');
            return { done: true, value: undefined };
          },
        };
      },
    };
    const spOrder = new URLSearchParams([innerIterable]);
    assert(spOrder.toString() === 'k=after' && log.join(',') === 'key,stringify-key,value,end',
           'inner sequence converts key before reading value');
  }
  {
    // Finite outer iterator with a 1-item entry finishes outer sequence conversion
    // before URLSearchParams throws TypeError, with 0 iterator.return() calls.
    const log = [];
    let step = 0;
    let errName = '';
    try {
      new URLSearchParams({
        [Symbol.iterator]() {
          return {
            next() {
              step++;
              log.push('next' + step);
              if (step === 1) return { value: ['only-one'], done: false };
              return { value: undefined, done: true };
            },
            return() {
              log.push('return');
              return { done: true };
            },
          };
        },
      });
    } catch (e) {
      errName = e.name;
    }
    assert(errName === 'TypeError' && log.join(',') === 'next1,next2',
           'finite wrong-arity checks length after outer iteration with 0 return() calls');
  }
  {
    // Finite outer iterator yielding a 1-item entry then throwing RangeError
    // must propagate RangeError (not early TypeError) with 0 return() calls.
    const log = [];
    let step = 0;
    let errName = '';
    let errMsg = '';
    try {
      new URLSearchParams({
        [Symbol.iterator]() {
          return {
            next() {
              step++;
              log.push('next' + step);
              if (step === 1) return { value: ['only-one'], done: false };
              throw new RangeError('next-failed');
            },
            return() {
              log.push('return');
              return { done: true };
            },
          };
        },
      });
    } catch (e) {
      errName = e.name;
      errMsg = e.message;
    }
    assert(errName === 'RangeError' && errMsg === 'next-failed' && log.join(',') === 'next1,next2',
           'outer RangeError takes precedence over pair arity check with 0 return() calls');
  }
  {
    // Inner element conversion failure propagates directly with 0 return() calls
    // (and never reads a shadowed .call getter on return).
    const log = [];
    let step = 0;
    function retFn() {
      log.push('return');
      return { done: true };
    }
    Object.defineProperty(retFn, 'call', { get() { log.push('get-call'); throw new Error('shadowed call'); } });
    let errMsg = '';
    try {
      new URLSearchParams({
        [Symbol.iterator]() {
          return {
            next() {
              step++;
              log.push('next' + step);
              if (step === 1) {
                return {
                  value: [{ toString() { throw new Error('pair-fail'); } }, 'v'],
                  done: false,
                };
              }
              return { value: undefined, done: true };
            },
            return: retFn,
          };
        },
      });
    } catch (e) {
      errMsg = e.message;
    }
    assert(errMsg === 'pair-fail' && log.join(',') === 'next1',
           'inner conversion throw propagates directly with 0 return() calls');
  }
  {
    // Non-iterable array-like inner entry must throw TypeError per Web IDL sequence<USVString>.
    let threwTypeError = false;
    try {
      new URLSearchParams([{ length: 2, 0: 'x', 1: '1' }]);
    } catch (e) {
      threwTypeError = e instanceof TypeError;
    }
    assert(threwTypeError, 'non-iterable array-like inner entry rejected with TypeError');
  }
  {
    let closeCalls = 0;
    let sawErr = '';
    const badValueStep = {
      done: false,
      get value() { throw new Error('value-getter-boom'); },
    };
    const iterable = {
      [Symbol.iterator]() {
        return {
          next() { return badValueStep; },
          return() { closeCalls++; return { done: true }; },
        };
      },
    };
    try {
      new URLSearchParams(iterable);
    } catch (e) {
      sawErr = e.message;
    }
    assert(sawErr === 'value-getter-boom' && closeCalls === 0,
           'step.value throw must propagate without calling iterator.return()');
  }
  {
    // Sequence collection must never invoke user-replaced Array.prototype.push
    // (either transparent forwarding or throwing) during inner/outer iteration.
    const origPush = Array.prototype.push;
    for (const shouldThrow of [false, true]) {
      let pushCalls = 0;
      let innerIdx = 0;
      let outerIdx = 0;
      const inner = {
        [Symbol.iterator]() {
          return {
            next() {
              innerIdx++;
              if (innerIdx === 1) {
                Array.prototype.push = function (...args) {
                  pushCalls++;
                  if (shouldThrow) throw new Error('unexpected push');
                  return origPush.apply(this, args);
                };
                return { done: false, value: 'x' };
              }
              if (innerIdx === 2) return { done: false, value: '1' };
              return { done: true, value: undefined };
            },
          };
        },
      };
      const outer = {
        [Symbol.iterator]() {
          return {
            next() {
              outerIdx++;
              if (outerIdx === 1) return { done: false, value: inner };
              return { done: true, value: undefined };
            },
          };
        },
      };
      try {
        const sp = new URLSearchParams(outer);
        assert(sp.toString() === 'x=1' && pushCalls === 0,
               'replaced Array.prototype.push must not be invoked (throw=' + shouldThrow + ')');
      } finally {
        Array.prototype.push = origPush;
      }
    }
  }
  return 'ok';
})()
)JS");
    const char* s = JS_ToCString(fx.ctx(), res);
    require(s != NULL && std::strcmp(s, "ok") == 0,
            "test_round7_urlsp_iterator_and_copy_contracts failed");
    JS_FreeCString(fx.ctx(), s);
    JS_FreeValue(fx.ctx(), res);
}

void test_d5_array_prototype_setter_and_bigint_materialization() {
    RuntimeFixture fx;
    JSContext* ctx = fx.ctx();

    // 1. D5-SEC-2: Array.prototype / Object.prototype indexed setters must never fire
    // during neutral_to_js_ex array materialization.
    JSValue setup = fx.eval(
        "globalThis.__d5SetterFired = false;"
        "Object.defineProperty(Array.prototype, '0', {"
        "  configurable: true,"
        "  set() { globalThis.__d5SetterFired = true; throw new Error('Array.prototype[0] hijack'); }"
        "});"
        "Object.defineProperty(Object.prototype, '1', {"
        "  configurable: true,"
        "  set() { globalThis.__d5SetterFired = true; throw new Error('Object.prototype[1] hijack'); }"
        "});");
    JS_FreeValue(ctx, setup);

    workerlet::NeutralValue inner;
    inner.kind = workerlet::NeutralValue::Kind::kArray;
    workerlet::NeutralValue s0;
    s0.kind = workerlet::NeutralValue::Kind::kString;
    s0.string = "alpha";
    workerlet::NeutralValue s1;
    s1.kind = workerlet::NeutralValue::Kind::kString;
    s1.string = "beta";
    inner.array.push_back(s0);
    inner.array.push_back(s1);
    workerlet::NeutralValue outer;
    outer.kind = workerlet::NeutralValue::Kind::kArray;
    outer.array.push_back(inner);

    JSValue mat = workerlet::neutral_to_js(ctx, outer);
    require(!JS_IsException(mat), "neutral_to_js array materialization triggered prototype setter");
    JSValue global = JS_GetGlobalObject(ctx);
    JS_SetPropertyStr(ctx, global, "__d5ArrayOut", mat);
    JS_FreeValue(ctx, global);

    JSValue verify_arr =
        fx.eval("(() => {"
                "  try {"
                "    const d0 = Object.getOwnPropertyDescriptor(__d5ArrayOut[0], '0');"
                "    const d1 = Object.getOwnPropertyDescriptor(__d5ArrayOut[0], '1');"
                "    return !globalThis.__d5SetterFired && Array.isArray(__d5ArrayOut) &&"
                "           Array.isArray(__d5ArrayOut[0]) && __d5ArrayOut[0].length === 2 &&"
                "           __d5ArrayOut[0][0] === 'alpha' && __d5ArrayOut[0][1] === 'beta' &&"
                "           d0 && d0.writable && d0.enumerable && d0.configurable &&"
                "           d1 && d1.writable && d1.enumerable && d1.configurable;"
                "  } finally {"
                "    delete Array.prototype['0'];"
                "    delete Object.prototype['1'];"
                "    delete globalThis.__d5ArrayOut;"
                "  }"
                "})()");
    require(JS_ToBool(ctx, verify_arr) == 1,
            "neutral_to_js array did not define own writable/enumerable/configurable elements");
    JS_FreeValue(ctx, verify_arr);

    // 2. D5-BUG-1: NeutralValue::Kind::kBigInt materializes leading '+', '-', 64-bit boundaries,
    // and multi-limb BigInts in pure C without JS_Eval (zero bytecode execution even under an
    // always-aborting interrupt handler) and without touching globalThis.BigInt.
    JSValue hijack_bigint =
        fx.eval("globalThis.__origBigInt = globalThis.BigInt;"
                "globalThis.BigInt = () => { throw new Error('globalThis.BigInt hijacked'); };");
    JS_FreeValue(ctx, hijack_bigint);
    bool interrupt_polled = false;
    JS_SetInterruptHandler(
        JS_GetRuntime(ctx),
        [](JSContext*, void* opaque) -> int {
            *static_cast<bool*>(opaque) = true;
            return 1;
        },
        &interrupt_polled);

    struct BigIntCase {
        const char* input;
        const char* expected;
    };
    const BigIntCase cases[] = {
        {"0", "0"},
        {"+0", "0"},
        {"-0", "0"},
        {"+00042", "42"},
        {"-00042", "-42"},
        {"+9223372036854775807", "9223372036854775807"},
        {"-9223372036854775808", "-9223372036854775808"},
        {"+18446744073709551615", "18446744073709551615"},
        {"+18446744073709551616", "18446744073709551616"},
        {"-18446744073709551616", "-18446744073709551616"},
        {"-9223372036854775809", "-9223372036854775809"},
        {"+12345678901234567890123456789012345678901234567890",
         "12345678901234567890123456789012345678901234567890"},
        {"-12345678901234567890123456789012345678901234567890",
         "-12345678901234567890123456789012345678901234567890"},
    };
    for (std::size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        workerlet::NeutralValue nv;
        nv.kind = workerlet::NeutralValue::Kind::kBigInt;
        nv.bigint = cases[i].input;
        JSValue js_bi = workerlet::neutral_to_js(ctx, nv);
        require(!JS_IsException(js_bi) && JS_IsBigInt(js_bi),
                (std::string("BigInt materialization failed for ") + cases[i].input).c_str());
        workerlet::NeutralValue back;
        std::string err;
        require(workerlet::neutral_from_js(ctx, js_bi, &back, &err) &&
                    back.kind == workerlet::NeutralValue::Kind::kBigInt &&
                    back.bigint == cases[i].expected,
                (std::string("BigInt round-trip mismatch for ") + cases[i].input + ": got " +
                 back.bigint)
                    .c_str());
        JS_FreeValue(ctx, js_bi);
    }

    const char* invalid_bigints[] = {"", "+", "-", "+12a", " 42", "42n"};
    for (std::size_t i = 0; i < sizeof(invalid_bigints) / sizeof(invalid_bigints[0]); ++i) {
        workerlet::NeutralValue bad;
        bad.kind = workerlet::NeutralValue::Kind::kBigInt;
        bad.bigint = invalid_bigints[i];
        JSValue res = workerlet::neutral_to_js(ctx, bad);
        require(JS_IsException(res), "invalid neutral BigInt did not throw SyntaxError");
        JSValue ex = JS_GetException(ctx);
        JS_FreeValue(ctx, ex);
    }

    require(!interrupt_polled, "neutral_to_js BigInt materialization executed JS bytecode");
    JS_SetInterruptHandler(JS_GetRuntime(ctx), NULL, NULL);
    JSValue restore =
        fx.eval("globalThis.BigInt = globalThis.__origBigInt; delete globalThis.__origBigInt;");
    JS_FreeValue(ctx, restore);
}

} // namespace

int main() {
    // libuv argv/process-title setup belongs to the process, not each runtime.
    static char arg0[] = "test-binding-rpc";
    static char* argv[] = {arg0, nullptr};
    TJS_Initialize(1, argv);
    test_allowed_values_round_trip();
    test_rejected_values_fail_closed();
    test_limits_fail_closed();
    test_object_key_ordering_and_duplicates();
    test_call_ids_use_full_width_biguint64();
    test_neutral_to_js_propagates_conversion_errors();
    test_remote_error_structured_and_tamper_proof();
    test_neutral_byte_estimation_and_incremental_reservation();
    test_string_and_object_key_fidelity();
    test_precopy_quota_boundaries_and_zero_copy_on_reject();
    test_http_consume_batch_two_phase_atomicity();
    test_production_fetch_atomic_commit_sync_and_freeze();
    test_call_options_signals_abort_reasons_and_error_subclasses();
    test_method_validation_extractors_and_rpc_target_edge_cases();
    test_randomized_clone_and_options_fuzz_stress();
    test_header_bag_pool_capacity_trims_after_delete();
    test_header_bag_self_alias_and_repeated_append();
    test_round7_headers_url_and_search_params_contracts();
    test_url_search_params_collection_uses_intrinsics();
    test_shutdown_callback_registration_owner();
    test_record_deleting_later_key();
    test_idna_fallback_after_deleting_tojson();
    test_round7_urlsp_iterator_and_copy_contracts();
    test_d5_array_prototype_setter_and_bigint_materialization();
    return 0;
}
