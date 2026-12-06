// Permanent regression suite for v0.5.0 Stage 1 (engine-foundation-upgrade.md §4.3):
//   1. Runtime-owned resident oom_interrupt_error across multi-context creation & teardown.
//   2. Zero-callback hard unwind (Error.prepareStackTrace delta == 0) vs app-thrown InternalError.
//   3. JSHardUnwindDiag: normal filename+line/col, tagged-int JSAtom filename ("123") with exact
//      FNV-1a64 digest, >255-byte multi-byte UTF-8 codepoint-boundary truncation, and STRIP_DEBUG
//      bytecode (has_frame == 1, has_line_info == 0, line_num == -1, col_num == -1).
//   4. JS_SetJobHardUnwindHook & JS_ExecutePendingJob: app-thrown InternalError/TypeError invoke
//      hook 0 times (return -1); real hard unwind invokes hook once and returns 1 (CONTINUE) or
//      JS_JOB_TERMINAL_STOP (-2) (STOP, distinct from 0 = empty).
//   5. JS_CancelJobsMatching: dual-field matching on job_ctx OR subscriber_origin (including
//      untagged module Promises with job_ctx == NULL), releasing each removed field once.
//   6. TJS_StopRuntimeMicrotasks: persistent cross-turn terminal stop on a shared uv_loop_t that
//      suppresses all subsequent JS microtasks while keeping sibling libuv timers operational.
//   7. qjs-cdp-core serverless API + 4-class heap snapshot allocator/stats + post-detach interrupt
//      resilience (when compiled with QJS_DEBUGGER).

extern "C" {
#include "quickjs.h"
#include "quickjs-turbo.h"
#ifdef QJS_DEBUGGER
#include "quickjs-turbo-debug.h"
#endif
#include "tjs.h"
#include <uv.h>
}

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <map>
#include <string>
#include <vector>

namespace {

void fail(const std::string& msg) {
    std::cerr << "FAIL: " << msg << std::endl;
    std::exit(1);
}

void require(bool cond, const std::string& msg) {
    if (!cond) {
        fail(msg);
    }
}

uint64_t fnv1a64(const std::string& s) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ULL;
    }
    return h;
}

struct InterruptCountdown {
    int remaining = 0;
    int fired = 0;
};

int countdown_interrupt_handler(JSContext*, void* opaque) {
    auto* st = static_cast<InterruptCountdown*>(opaque);
    if (st->remaining <= 0) {
        return 0;
    }
    st->remaining--;
    if (st->remaining == 0) {
        st->fired++;
        return 1;
    }
    return 0;
}

int eval_int(JSContext* ctx, const char* expr) {
    JSValue v = JS_Eval(ctx, expr, std::strlen(expr), "<eval_int>", JS_EVAL_TYPE_GLOBAL);
    require(!JS_IsException(v), std::string("eval_int threw on: ") + expr);
    int32_t out = 0;
    require(JS_ToInt32(ctx, &out, v) == 0, "eval_int JS_ToInt32 failed");
    JS_FreeValue(ctx, v);
    return out;
}

void test_multi_context_and_diagnostics() {
    JSRuntime* rt = JS_NewRuntime();
    require(rt != nullptr, "JS_NewRuntime failed");
    JSContext* ctx1 = JS_NewContext(rt);
    JSContext* ctx2 = JS_NewContext(rt);
    require(ctx1 != nullptr && ctx2 != nullptr, "JS_NewContext failed");

    require(JS_IsHardUnwindActive(rt) == 0, "hard_unwind_active must start 0");
    JSHardUnwindDiag diag = {};
    require(JS_ConsumeHardUnwindException(ctx1, &diag) == 0,
            "consume without active hard unwind must return 0");

    // Install Error.prepareStackTrace counter on ctx1.
    const char* setup_js = "globalThis.__prepCalls = 0;\n"
                           "Error.prepareStackTrace = function(err, frames) {\n"
                           "  globalThis.__prepCalls++;\n"
                           "  return 'custom:' + err.name;\n"
                           "};\n";
    JSValue r = JS_Eval(ctx1, setup_js, std::strlen(setup_js), "setup.js", JS_EVAL_TYPE_GLOBAL);
    require(!JS_IsException(r), "setup.js failed");
    JS_FreeValue(ctx1, r);

    // App-thrown InternalError must still invoke Error.prepareStackTrace and must NOT
    // set hard_unwind_active or be consumed by JS_ConsumeHardUnwindException.
    const char* app_err_js = "const e = new InternalError('app'); void e.stack; throw e;";
    JSValue app_r =
        JS_Eval(ctx1, app_err_js, std::strlen(app_err_js), "app.js", JS_EVAL_TYPE_GLOBAL);
    require(JS_IsException(app_r), "app_err_js must throw");
    require(JS_IsHardUnwindActive(rt) == 0, "app InternalError must not set hard_unwind_active");
    require(JS_ConsumeHardUnwindException(ctx1, &diag) == 0,
            "app InternalError must not be consumed as hard unwind");
    JSValue ex = JS_GetException(ctx1);
    require(!JS_IsNull(ex) && !JS_IsUndefined(ex),
            "app InternalError must remain in exception slot");
    JS_FreeValue(ctx1, ex);
    require(eval_int(ctx1, "globalThis.__prepCalls") == 1,
            "app InternalError must invoke Error.prepareStackTrace");

    InterruptCountdown ic;
    JS_SetInterruptHandler(rt, countdown_interrupt_handler, &ic);

    // Case 2a: normal filename + line/col, Error.prepareStackTrace delta == 0.
    const char* loop_js = "var n = 0;\nfunction spin() {\n  while (true) { n++; }\n}\nspin();\n";
    ic.remaining = 2;
    ic.fired = 0;
    JSValue r1 =
        JS_Eval(ctx1, loop_js, std::strlen(loop_js), "test-unwind.js", JS_EVAL_TYPE_GLOBAL);
    require(JS_IsException(r1), "Case 2a must throw interrupted");
    require(ic.fired == 1, "Case 2a interrupt must fire once");
    require(JS_IsHardUnwindActive(rt) == 1, "Case 2a hard_unwind_active must be 1");
    std::memset(&diag, 0, sizeof(diag));
    require(JS_ConsumeHardUnwindException(ctx1, &diag) == 1, "Case 2a consume must return 1");
    require(JS_IsHardUnwindActive(rt) == 0, "Case 2a hard_unwind_active must clear after consume");
    require(eval_int(ctx1, "globalThis.__prepCalls") == 1,
            "Case 2a Error.prepareStackTrace delta must be 0");
    require(diag.has_frame == 1, "Case 2a has_frame must be 1");
    require(diag.has_line_info == 1, "Case 2a has_line_info must be 1");
    require(diag.line_num == 3, "Case 2a line_num must be 3, got " + std::to_string(diag.line_num));
    require(diag.col_num >= 1, "Case 2a col_num must be >= 1");
    require(std::string(diag.filename) == "test-unwind.js",
            std::string("Case 2a filename mismatch: ") + diag.filename);
    require(diag.filename_truncated == 0, "Case 2a filename_truncated must be 0");
    require(diag.filename_utf8_len == 14, "Case 2a filename_utf8_len must be 14");
    require(diag.filename_fnv1a64 == fnv1a64("test-unwind.js"), "Case 2a FNV-1a64 mismatch");

    // Case 2b: tagged integer JSAtom filename ("123").
    ic.remaining = 2;
    ic.fired = 0;
    JSValue r2 = JS_Eval(ctx1, loop_js, std::strlen(loop_js), "123", JS_EVAL_TYPE_GLOBAL);
    require(JS_IsException(r2), "Case 2b must throw interrupted");
    std::memset(&diag, 0, sizeof(diag));
    require(JS_ConsumeHardUnwindException(ctx1, &diag) == 1, "Case 2b consume must return 1");
    require(diag.has_frame == 1, "Case 2b has_frame must be 1");
    require(std::string(diag.filename) == "123",
            std::string("Case 2b filename mismatch: ") + diag.filename);
    require(diag.filename_utf8_len == 3, "Case 2b filename_utf8_len must be 3");
    require(diag.filename_truncated == 0, "Case 2b filename_truncated must be 0");
    require(diag.filename_fnv1a64 == 0x456fc2181822c4dbULL,
            "Case 2b FNV-1a64 of '123' must match exact spec digest");

    // Case 2c: >255-byte multi-byte UTF-8 filename codepoint-boundary truncation.
    // 253 ASCII 'a' + 3-byte UTF-8 U+4E2D ("\xE4\xB8\xAD") + 'Z' = 257 bytes.
    // Prefix must stop cleanly at 253 bytes (never splitting U+4E2D or appending 'Z').
    std::string long_utf8(253, 'a');
    long_utf8 += "\xE4\xB8\xAD";
    long_utf8 += 'Z';
    require(long_utf8.size() == 257, "long_utf8 size must be 257");
    ic.remaining = 2;
    ic.fired = 0;
    JSValue r3 =
        JS_Eval(ctx1, loop_js, std::strlen(loop_js), long_utf8.c_str(), JS_EVAL_TYPE_GLOBAL);
    require(JS_IsException(r3), "Case 2c must throw interrupted");
    std::memset(&diag, 0, sizeof(diag));
    require(JS_ConsumeHardUnwindException(ctx1, &diag) == 1, "Case 2c consume must return 1");
    require(diag.has_frame == 1, "Case 2c has_frame must be 1");
    require(diag.filename_truncated == 1, "Case 2c filename_truncated must be 1");
    require(diag.filename_utf8_len == 257,
            "Case 2c filename_utf8_len must be 257, got " + std::to_string(diag.filename_utf8_len));
    require(diag.filename_fnv1a64 == fnv1a64(long_utf8), "Case 2c FNV-1a64 mismatch");
    require(std::strlen(diag.filename) == 253,
            "Case 2c prefix must stop at 253 bytes before 3-byte codepoint, got " +
                std::to_string(std::strlen(diag.filename)));
    require(std::string(diag.filename) == std::string(253, 'a'),
            "Case 2c prefix must contain only the first 253 'a' bytes");

    // Case 2d: STRIP_DEBUG bytecode -> has_frame == 1, has_line_info == 0, line_num == -1, col_num == -1.
    JSValue compiled = JS_Eval(ctx1, loop_js, std::strlen(loop_js), "stripped.js",
                               JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_COMPILE_ONLY);
    require(!JS_IsException(compiled), "Case 2d compile failed");
    size_t bc_len = 0;
    uint8_t* bc_buf =
        JS_WriteObject(ctx1, &bc_len, compiled, JS_WRITE_OBJ_BYTECODE | JS_WRITE_OBJ_STRIP_DEBUG);
    JS_FreeValue(ctx1, compiled);
    require(bc_buf != nullptr && bc_len > 0, "Case 2d JS_WriteObject failed");
    JSValue loaded = JS_ReadObject(ctx1, bc_buf, bc_len, JS_READ_OBJ_BYTECODE);
    js_free(ctx1, bc_buf);
    require(!JS_IsException(loaded), "Case 2d JS_ReadObject failed");
    ic.remaining = 2;
    ic.fired = 0;
    JSValue r4 = JS_EvalFunction(ctx1, loaded);
    require(JS_IsException(r4), "Case 2d must throw interrupted");
    std::memset(&diag, 0, sizeof(diag));
    require(JS_ConsumeHardUnwindException(ctx1, &diag) == 1, "Case 2d consume must return 1");
    require(diag.has_frame == 1, "Case 2d has_frame must be 1");
    require(diag.has_line_info == 0, "Case 2d has_line_info must be 0");
    require(diag.line_num == -1 && diag.col_num == -1,
            "Case 2d stripped debug must report line=-1, col=-1");

    // Also verify ctx2 shares the runtime's resident oom_interrupt_error cleanly.
    ic.remaining = 2;
    ic.fired = 0;
    JSValue r5 = JS_Eval(ctx2, loop_js, std::strlen(loop_js), "ctx2.js", JS_EVAL_TYPE_GLOBAL);
    require(JS_IsException(r5), "ctx2 interrupt must throw");
    require(JS_ConsumeHardUnwindException(ctx2, &diag) == 1, "ctx2 consume must return 1");

    JS_FreeContext(ctx2);
    JS_FreeContext(ctx1);
    JS_FreeRuntime(rt);
}

struct MicrotaskHookState {
    void* active_job_ctx = nullptr;
    int unwind_calls = 0;
    int unwind_return_action = JS_JOB_UNWIND_CONTINUE;
    void* last_unwind_job_ctx = nullptr;
    int last_has_frame = 0;
    std::string last_filename;
    int job_releases = 0;
    std::map<void*, int> released_jobs;
    int origin_releases = 0;
    std::map<void*, int> released_origins;
    void* next_origin = nullptr;
};

int job_capture_cb(JSContext*, void* opaque, void** out_ctx) {
    auto* st = static_cast<MicrotaskHookState*>(opaque);
    *out_ctx = st->active_job_ctx;
    return 0;
}

void* job_enter_cb(JSContext*, void* job_ctx, void* opaque) {
    auto* st = static_cast<MicrotaskHookState*>(opaque);
    void* prev = st->active_job_ctx;
    st->active_job_ctx = job_ctx;
    return prev;
}

void job_leave_cb(JSContext*, void* prev_ctx, void* opaque) {
    auto* st = static_cast<MicrotaskHookState*>(opaque);
    st->active_job_ctx = prev_ctx;
}

void job_release_cb(void* job_ctx, void* opaque) {
    auto* st = static_cast<MicrotaskHookState*>(opaque);
    st->job_releases++;
    st->released_jobs[job_ctx]++;
}

int hard_unwind_hook_cb(JSContext*, void* job_ctx, const JSHardUnwindDiag* diag, void* opaque) {
    auto* st = static_cast<MicrotaskHookState*>(opaque);
    st->unwind_calls++;
    st->last_unwind_job_ctx = job_ctx;
    if (diag) {
        st->last_has_frame = diag->has_frame;
        st->last_filename = diag->filename;
    }
    return st->unwind_return_action;
}

int promise_origin_capture_cb(JSContext*, void* opaque, void** out_origin) {
    auto* st = static_cast<MicrotaskHookState*>(opaque);
    *out_origin = st->next_origin;
    return 0;
}

void* promise_origin_enter_cb(JSContext*, void*, void*) { return nullptr; }
void promise_origin_leave_cb(JSContext*, void*, void*) {}

void promise_origin_release_cb(void* origin, void* opaque) {
    auto* st = static_cast<MicrotaskHookState*>(opaque);
    st->origin_releases++;
    st->released_origins[origin]++;
}

bool promise_origin_can_run_cb(JSContext*, void*, void*) { return true; }
bool promise_origin_same_ctx_cb(JSContext*, void*, void*, void*) { return true; }

JSValue run_eval_job(JSContext* ctx, int argc, JSValueConst* argv) {
    if (argc < 2) {
        return JS_UNDEFINED;
    }
    const char* code = JS_ToCString(ctx, argv[0]);
    const char* fname = JS_ToCString(ctx, argv[1]);
    JSValue res = JS_Eval(ctx, code, std::strlen(code), fname, JS_EVAL_TYPE_GLOBAL);
    JS_FreeCString(ctx, code);
    JS_FreeCString(ctx, fname);
    return res;
}

void enqueue_eval_job(JSContext* ctx, const char* code, const char* fname) {
    JSValue args[2] = {JS_NewString(ctx, code), JS_NewString(ctx, fname)};
    int rc = JS_EnqueueJob(ctx, run_eval_job, 2, args);
    JS_FreeValue(ctx, args[0]);
    JS_FreeValue(ctx, args[1]);
    require(rc == 0, "JS_EnqueueJob failed");
}

void test_microtask_hard_unwind_and_cancel_jobs() {
    JSRuntime* rt = JS_NewRuntime();
    JSContext* ctx = JS_NewContext(rt);
    require(rt && ctx, "runtime/context creation failed");

    MicrotaskHookState st;
    JSJobContextHooks jhooks = {job_capture_cb, job_enter_cb, job_leave_cb, job_release_cb};
    JS_SetJobContextHooks(rt, &jhooks, &st);
    JS_SetJobHardUnwindHook(rt, hard_unwind_hook_cb, &st);

    JSPromiseContextHooks phooks = {promise_origin_capture_cb, promise_origin_enter_cb,
                                    promise_origin_leave_cb,   promise_origin_release_cb,
                                    promise_origin_can_run_cb, promise_origin_same_ctx_cb};
    JS_SetPromiseContextHooks(rt, &phooks, &st);

    InterruptCountdown ic;
    JS_SetInterruptHandler(rt, countdown_interrupt_handler, &ic);

    JSValue init = JS_Eval(ctx, "globalThis.__ran = [];", 22, "init.js", JS_EVAL_TYPE_GLOBAL);
    require(!JS_IsException(init), "init.js failed");
    JS_FreeValue(ctx, init);

    // Case 3a: App-thrown InternalError & TypeError in microtask -> hook called 0 times, rc == -1.
    void* tok_err = reinterpret_cast<void*>(static_cast<uintptr_t>(0x101));
    st.active_job_ctx = tok_err;
    enqueue_eval_job(ctx, "throw new InternalError('user-ie');", "ie.js");
    enqueue_eval_job(ctx, "throw new TypeError('user-te');", "te.js");
    st.active_job_ctx = nullptr;

    JSContext* pctx = nullptr;
    int rc = JS_ExecutePendingJob(rt, &pctx);
    require(rc == -1, "app InternalError microtask must return -1");
    require(st.unwind_calls == 0, "app InternalError must invoke on_hard_unwind 0 times");
    JSValue ex = JS_GetException(ctx);
    require(!JS_IsNull(ex) && !JS_IsUndefined(ex), "app InternalError must remain in exception");
    JS_FreeValue(ctx, ex);

    rc = JS_ExecutePendingJob(rt, &pctx);
    require(rc == -1, "app TypeError microtask must return -1");
    require(st.unwind_calls == 0, "app TypeError must invoke on_hard_unwind 0 times");
    ex = JS_GetException(ctx);
    require(!JS_IsNull(ex) && !JS_IsUndefined(ex), "app TypeError must remain in exception");
    JS_FreeValue(ctx, ex);

    // Case 3b: Real hard unwind with JS_JOB_UNWIND_CONTINUE -> returns 1, sibling still runs.
    void* tok_cont = reinterpret_cast<void*>(static_cast<uintptr_t>(0x202));
    void* tok_sib = reinterpret_cast<void*>(static_cast<uintptr_t>(0x203));
    st.active_job_ctx = tok_cont;
    enqueue_eval_job(ctx, "while (true) {}", "job-cont.js");
    st.active_job_ctx = tok_sib;
    enqueue_eval_job(ctx, "globalThis.__ran.push('sib');", "job-sib.js");
    st.active_job_ctx = nullptr;

    st.unwind_return_action = JS_JOB_UNWIND_CONTINUE;
    ic.remaining = 2;
    ic.fired = 0;
    rc = JS_ExecutePendingJob(rt, &pctx);
    require(rc == 1, "JS_JOB_UNWIND_CONTINUE must cause JS_ExecutePendingJob to return 1");
    require(st.unwind_calls == 1, "on_hard_unwind must be called once");
    require(st.last_unwind_job_ctx == tok_cont, "on_hard_unwind job_ctx mismatch");
    require(st.last_has_frame == 1 && st.last_filename == "job-cont.js",
            "on_hard_unwind diag mismatch: " + st.last_filename);

    rc = JS_ExecutePendingJob(rt, &pctx);
    require(rc == 1, "sibling job after CONTINUE must execute");
    require(eval_int(ctx, "globalThis.__ran.length") == 1, "sibling job must have run");

    // Case 3c: Real hard unwind with JS_JOB_UNWIND_STOP -> returns JS_JOB_TERMINAL_STOP (-2).
    void* tok_stop = reinterpret_cast<void*>(static_cast<uintptr_t>(0x204));
    st.active_job_ctx = tok_stop;
    enqueue_eval_job(ctx, "while (true) {}", "job-stop.js");
    st.active_job_ctx = nullptr;
    st.unwind_return_action = JS_JOB_UNWIND_STOP;
    ic.remaining = 2;
    ic.fired = 0;
    rc = JS_ExecutePendingJob(rt, &pctx);
    require(rc == JS_JOB_TERMINAL_STOP,
            "JS_JOB_UNWIND_STOP must return JS_JOB_TERMINAL_STOP (-2), got " + std::to_string(rc));
    require(st.unwind_calls == 2, "on_hard_unwind count must be 2");
    require(st.last_unwind_job_ctx == tok_stop, "stop job_ctx mismatch");

    // Case 4: JS_CancelJobsMatching on both job_ctx AND subscriber_origin (with job_ctx == NULL).
    void* tok_A = reinterpret_cast<void*>(static_cast<uintptr_t>(0x301));
    void* tok_B = reinterpret_cast<void*>(static_cast<uintptr_t>(0x302));
    void* sub_S1 = reinterpret_cast<void*>(static_cast<uintptr_t>(0x401));
    void* sub_S2 = reinterpret_cast<void*>(static_cast<uintptr_t>(0x402));

    st.active_job_ctx = tok_A;
    enqueue_eval_job(ctx, "globalThis.__ran.push('A');", "job-A.js");
    st.active_job_ctx = tok_B;
    enqueue_eval_job(ctx, "globalThis.__ran.push('B');", "job-B.js");

    // Untagged module Promises (created with s->origin == NULL), subscribed under
    // S1 / S2 while active_job_ctx == NULL, then settled so rd->observer_origin moves
    // into JSJobEntry::subscriber_origin with job_ctx == NULL.
    st.active_job_ctx = nullptr;
    st.next_origin = nullptr;
    const char* mk_js = "globalThis.__p1 = new Promise(r => { globalThis.__r1 = r; });\n"
                        "globalThis.__p2 = new Promise(r => { globalThis.__r2 = r; });\n";
    JSValue mk =
        JS_Eval(ctx, mk_js, std::strlen(mk_js), "untagged-promises.js", JS_EVAL_TYPE_GLOBAL);
    require(!JS_IsException(mk), "untagged promises creation failed");
    JS_FreeValue(ctx, mk);

    st.next_origin = sub_S1;
    const char* p1_js = "globalThis.__p1.then(() => { globalThis.__ran.push('S1'); });";
    JSValue p1 = JS_Eval(ctx, p1_js, std::strlen(p1_js), "sub1.js", JS_EVAL_TYPE_GLOBAL);
    require(!JS_IsException(p1), "p1.then failed");
    JS_FreeValue(ctx, p1);

    st.next_origin = sub_S2;
    const char* p2_js = "globalThis.__p2.then(() => { globalThis.__ran.push('S2'); });";
    JSValue p2 = JS_Eval(ctx, p2_js, std::strlen(p2_js), "sub2.js", JS_EVAL_TYPE_GLOBAL);
    require(!JS_IsException(p2), "p2.then failed");
    JS_FreeValue(ctx, p2);

    st.next_origin = nullptr;
    const char* settle_js = "globalThis.__r1(1); globalThis.__r2(2);";
    JSValue settle =
        JS_Eval(ctx, settle_js, std::strlen(settle_js), "settle.js", JS_EVAL_TYPE_GLOBAL);
    require(!JS_IsException(settle), "settle untagged promises failed");
    JS_FreeValue(ctx, settle);

    struct MatchPair {
        void* job_target;
        void* sub_target;
    } targets = {tok_A, sub_S1};

    auto match_job = [](void* job_ctx, void* opaque) -> bool {
        return job_ctx == static_cast<MatchPair*>(opaque)->job_target;
    };
    auto match_sub = [](void* sub_origin, void* opaque) -> bool {
        return sub_origin == static_cast<MatchPair*>(opaque)->sub_target;
    };

    const int rel_A_before = st.released_jobs[tok_A];
    const int rel_S1_before = st.released_origins[sub_S1];
    size_t canceled = JS_CancelJobsMatching(rt, match_job, match_sub, &targets);
    require(canceled == 2, "JS_CancelJobsMatching must cancel exactly 2 jobs (A and S1), got " +
                               std::to_string(canceled));
    require(st.released_jobs[tok_A] == rel_A_before + 1, "canceled job_ctx A must release once");
    require(st.released_origins[sub_S1] >= rel_S1_before + 1,
            "canceled subscriber_origin S1 must release");

    // Drain remaining jobs: B and S2 must execute; A and S1 must NOT execute.
    while ((rc = JS_ExecutePendingJob(rt, &pctx)) > 0) {
    }
    require(rc == 0, "drain after JS_CancelJobsMatching must finish cleanly");
    require(eval_int(ctx, "globalThis.__ran.join(',') === 'sib,B,S2' ? 1 : 0") == 1,
            "remaining jobs must execute strictly B and S2 (not A or S1)");

    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);
}

struct SharedLoopStopState {
    TJSRuntime* qrt = nullptr;
    int timer_fired = 0;
    int unwind_calls = 0;
};

int stop_hook_cb(JSContext*, void*, const JSHardUnwindDiag*, void* opaque) {
    auto* st = static_cast<SharedLoopStopState*>(opaque);
    st->unwind_calls++;
    return JS_JOB_UNWIND_STOP;
}

void test_tjs_stop_runtime_microtasks_on_shared_loop() {
    uv_loop_t shared_loop;
    require(uv_loop_init(&shared_loop) == 0, "uv_loop_init failed");

    TJSRunOptions opts;
    TJS_DefaultOptions(&opts);
    opts.skip_run_main = true;
    opts.shared_loop = &shared_loop;
    opts.bootstrap = [](TJSRuntime*, JSContext* bctx, void*) -> int {
        auto noop = [](JSContext*, JSValueConst, int, JSValueConst*) -> JSValue {
            return JS_UNDEFINED;
        };
        JSValue g = JS_GetGlobalObject(bctx);
        JS_SetPropertyStr(bctx, g, "dispatchEvent",
                          JS_NewCFunction(bctx, noop, "dispatchEvent", 1));
        JS_SetPropertyStr(bctx, g, "Event",
                          JS_NewCFunction2(bctx, noop, "Event", 0, JS_CFUNC_constructor, 0));
        JS_SetPropertyStr(
            bctx, g, "PromiseRejectionEvent",
            JS_NewCFunction2(bctx, noop, "PromiseRejectionEvent", 0, JS_CFUNC_constructor, 0));
        JS_FreeValue(bctx, g);
        return 0;
    };
    TJSRuntime* qrt = TJS_NewRuntimeOptions(&opts);
    require(qrt != nullptr, "TJS_NewRuntimeOptions failed");
    require(!TJS_AreRuntimeMicrotasksStopped(qrt), "microtasks_stopped must start false");

    JSContext* ctx = TJS_GetJSContext(qrt);
    JSRuntime* rt = JS_GetRuntime(ctx);

    SharedLoopStopState st;
    st.qrt = qrt;
    JS_SetJobHardUnwindHook(rt, stop_hook_cb, &st);

    InterruptCountdown ic;
    ic.remaining = 2;
    JS_SetInterruptHandler(rt, countdown_interrupt_handler, &ic);

    const char* script = "globalThis.__afterStop = 0;\n"
                         "Promise.resolve().then(() => { while (true) {} });\n"
                         "Promise.resolve().then(() => { globalThis.__afterStop++; });\n";
    JSValue ev = JS_Eval(ctx, script, std::strlen(script), "stop-loop.js", JS_EVAL_TYPE_GLOBAL);
    require(!JS_IsException(ev), "stop-loop.js eval failed");
    JS_FreeValue(ctx, ev);

    TJS_StartRuntimeJobs(qrt);

    // Run turns via UV_RUN_NOWAIT: first microtask triggers hard unwind -> JS_JOB_TERMINAL_STOP ->
    // TJS_StopRuntimeMicrotasks(qrt) latches microtasks_stopped = true.
    for (int i = 0; i < 64 && !TJS_AreRuntimeMicrotasksStopped(qrt); ++i) {
        uv_run(&shared_loop, UV_RUN_NOWAIT);
    }
    require(st.unwind_calls == 1, "shared-loop hard unwind hook must fire once");
    require(TJS_AreRuntimeMicrotasksStopped(qrt),
            "TJS_AreRuntimeMicrotasksStopped must be latched true after JS_JOB_TERMINAL_STOP");
    require(eval_int(ctx, "globalThis.__afterStop") == 0,
            "second microtask after terminal stop must never run");

    // Enqueue another microtask AND arm an unrelated uv_timer_t on the SAME shared loop.
    // The native timer must still fire while the stopped TJSRuntime runs 0 microtasks.
    const char* extra = "Promise.resolve().then(() => { globalThis.__afterStop += 100; });";
    JSValue ev2 = JS_Eval(ctx, extra, std::strlen(extra), "after-stop.js", JS_EVAL_TYPE_GLOBAL);
    require(!JS_IsException(ev2), "after-stop.js eval failed");
    JS_FreeValue(ctx, ev2);

    uv_timer_t sibling_timer;
    require(uv_timer_init(&shared_loop, &sibling_timer) == 0, "uv_timer_init failed");
    sibling_timer.data = &st;
    require(uv_timer_start(
                &sibling_timer,
                [](uv_timer_t* handle) {
                    auto* s = static_cast<SharedLoopStopState*>(handle->data);
                    s->timer_fired++;
                    uv_close(reinterpret_cast<uv_handle_t*>(handle), nullptr);
                },
                5, 0) == 0,
            "uv_timer_start failed");

    for (int i = 0; i < 100 && st.timer_fired == 0; ++i) {
        uv_run(&shared_loop, UV_RUN_ONCE);
    }
    require(st.timer_fired == 1, "sibling shared-loop uv_timer_t must still fire");
    require(eval_int(ctx, "globalThis.__afterStop") == 0,
            "latched TJSRuntime must run 0 microtasks across subsequent shared-loop turns");

    TJS_FreeRuntime(qrt);
    for (int i = 0; i < 32 && uv_loop_alive(&shared_loop); ++i) {
        uv_run(&shared_loop, UV_RUN_NOWAIT);
    }
    require(uv_loop_close(&shared_loop) == 0, "uv_loop_close failed");
}

#ifdef QJS_DEBUGGER
struct SnapshotAllocLedger {
    std::atomic<size_t> allocs{0};
    std::atomic<size_t> frees{0};
    std::atomic<size_t> live_bytes{0};
    std::atomic<size_t> peak_bytes{0};
};

void* ledger_malloc(void* opaque, size_t size) {
    auto* l = static_cast<SnapshotAllocLedger*>(opaque);
    void* p = std::malloc(size);
    if (p) {
        l->allocs.fetch_add(1, std::memory_order_relaxed);
        size_t cur = l->live_bytes.fetch_add(size, std::memory_order_relaxed) + size;
        size_t prev = l->peak_bytes.load(std::memory_order_relaxed);
        while (cur > prev && !l->peak_bytes.compare_exchange_weak(prev, cur)) {
        }
    }
    return p;
}

void* ledger_calloc(void* opaque, size_t count, size_t elem_size) {
    auto* l = static_cast<SnapshotAllocLedger*>(opaque);
    void* p = std::calloc(count, elem_size);
    if (p) {
        size_t total = count * elem_size;
        l->allocs.fetch_add(1, std::memory_order_relaxed);
        size_t cur = l->live_bytes.fetch_add(total, std::memory_order_relaxed) + total;
        size_t prev = l->peak_bytes.load(std::memory_order_relaxed);
        while (cur > prev && !l->peak_bytes.compare_exchange_weak(prev, cur)) {
        }
    }
    return p;
}

void ledger_free(void* opaque, void* ptr, size_t size) {
    if (!ptr) {
        return;
    }
    auto* l = static_cast<SnapshotAllocLedger*>(opaque);
    l->frees.fetch_add(1, std::memory_order_relaxed);
    l->live_bytes.fetch_sub(size, std::memory_order_relaxed);
    std::free(ptr);
}

void test_cdp_core_hooks_snapshot_and_post_detach_unwind() {
    require(QJS_DebugIsSupported() == 1, "QJS_DebugIsSupported must be 1 when QJS_DEBUGGER=1");

    JSRuntime* rt = JS_NewRuntime();
    JSContext* ctx = JS_NewContext(rt);
    require(rt && ctx, "cdp test runtime/context failed");

    std::vector<std::string> messages;
    auto send_fn = [](const char* json, size_t len, void* opaque) {
        static_cast<std::vector<std::string>*>(opaque)->emplace_back(json, len);
    };
    auto pump_fn = [](QJSCdpSession*, int, void*) -> int { return 0; };

    QJSCdpSession* session = QJS_CdpCreate(ctx, send_fn, pump_fn, &messages);
    require(session != nullptr, "QJS_CdpCreate failed");

    SnapshotAllocLedger ledger;
    QJSDebugSnapshotAllocator alloc = {ledger_malloc, ledger_calloc, nullptr, ledger_free, &ledger};

    int signal_updates = 0;
    QJSCdpEmbedderHooks hooks = {};
    hooks.struct_size = static_cast<uint32_t>(sizeof(hooks));
    hooks.on_signal_update = [](QJSDebugSignal*, void* opaque) { (*static_cast<int*>(opaque))++; };
    hooks.max_snapshot_native_bytes = 64u * 1024u * 1024u;
    hooks.snapshot_allocator = &alloc;
    QJS_CdpSetEmbedderHooks(session, &hooks, &signal_updates);

    require(QJS_CdpOnClientConnected(session) == 0, "QJS_CdpOnClientConnected failed");
    require(QJS_DebugIsAttached(rt) == 1, "runtime must be attached after client connect");
    require(signal_updates >= 1, "on_signal_update hook must fire on client connect");

    // Take a streaming heap snapshot through the custom allocator and verify memory stats.
    QJSDebugHeapSnapshotOptions snap_opts = {};
    snap_opts.struct_size = static_cast<uint32_t>(sizeof(snap_opts));
    snap_opts.max_native_bytes = 64u * 1024u * 1024u;
    snap_opts.allocator = &alloc;
    size_t total_chunk_bytes = 0;
    auto chunk_fn = [](const char*, size_t len, void* opaque) -> int {
        *static_cast<size_t*>(opaque) += len;
        return 0;
    };
    int snap_rc =
        QJS_DebugTakeHeapSnapshot(rt, ctx, &snap_opts, chunk_fn, nullptr, &total_chunk_bytes);
    require(snap_rc == 0, "QJS_DebugTakeHeapSnapshot failed");
    require(total_chunk_bytes > 100, "heap snapshot output must be non-empty");
    require(ledger.allocs.load() > 0, "custom snapshot allocator must be invoked");
    require(ledger.live_bytes.load() == 0, "snapshot allocator live_bytes must return to 0");
    require(ledger.allocs.load() == ledger.frees.load(),
            "snapshot allocator allocs must equal frees");

    size_t last_peak = 0;
    size_t persistent_ids = 0;
    require(QJS_DebugGetHeapSnapshotMemoryStats(rt, &last_peak, &persistent_ids) == 0,
            "QJS_DebugGetHeapSnapshotMemoryStats failed");
    require(last_peak > 0, "last_peak_bytes must be > 0 after heap snapshot");

    // Detach must release persistent heap IDs while keeping resident oom_interrupt_error intact.
    QJS_CdpOnClientDisconnected(session);
    require(QJS_DebugIsAttached(rt) == 0, "runtime must detach after client disconnect");
    require(QJS_DebugGetHeapSnapshotMemoryStats(rt, &last_peak, &persistent_ids) == 0,
            "stats query after detach failed");
    require(persistent_ids == 0, "QJS_DebugDetach must reset persistent_heap_id_bytes to 0");

    InterruptCountdown ic;
    ic.remaining = 2;
    JS_SetInterruptHandler(rt, countdown_interrupt_handler, &ic);
    JSValue post = JS_Eval(ctx, "while (true) {}", 15, "post-detach.js", JS_EVAL_TYPE_GLOBAL);
    require(JS_IsException(post), "post-detach interrupt must throw");
    JSHardUnwindDiag diag = {};
    require(JS_ConsumeHardUnwindException(ctx, &diag) == 1,
            "post-detach hard unwind must still work cleanly");
    require(diag.has_frame == 1 && std::string(diag.filename) == "post-detach.js",
            "post-detach diag mismatch");

    QJS_CdpDestroy(session);
    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);
}
#endif

} // namespace

int main() {
    test_multi_context_and_diagnostics();
    test_microtask_hard_unwind_and_cancel_jobs();
    test_tjs_stop_runtime_microtasks_on_shared_loop();
#ifdef QJS_DEBUGGER
    test_cdp_core_hooks_snapshot_and_post_detach_unwind();
#endif
    std::cout << "PASS: v0.5.0 Stage 1 hard-unwind, microtask-stop, and cdp-core contracts verified"
              << std::endl;
    return 0;
}
