// Permanent regression suite for Stage 5B execution isolation contracts
// (docs/design/debugger/single-worker-cdp.md §7.4.6):
//   [G-P1-EnqueueRetireRace] Same-Binding untagged module pending Promise in BOTH orders:
//     (1) retire Scope A -> Scope B fulfills (pre-enqueue drop, 0 jobs enqueued for A)
//     (2) Scope B fulfills & enqueues -> retire Scope A -> pump runs (pre-execution skip)
//     Verifying A callbacks == 0, active subscriber C runs 1 time under resolver Scope B,
//     B catches ordinary error cleanly, and all 6 subscriber_origin release paths return refcount 0.
//   [G-P2-2-PooledTokenReset] Production RequestTokenPool reuse asserts exact pointer address
//     reuse (tok_b == tok_a), hard_terminated reset to false, B's jobs/Promises run, and A's
//     stale captured PromiseCreationScope stays permanently rejected after address reuse.
//   [G-P3-DisjointCallIdSpaces] Production BindingCallIdAllocator wrap-around at (1ULL << 63) - 1
//     and UINT64_MAX with occupied active IDs confirms zero collision and proper skip.

#include "worker/binding_call_id_allocator.h"
#include "worker/worker_request_token.h"

extern "C" {
#include "quickjs.h"
#include "quickjs-turbo.h"
}

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <unordered_set>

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

struct TestScope {
    std::string name;
    int32_t refs = 0;
    bool retired = false;
    int32_t enter_count = 0;
    int32_t leave_count = 0;
    int32_t captures = 0;
    int32_t releases = 0;
};

struct Harness {
    TestScope* current = nullptr;
    int32_t total_captures = 0;
    int32_t total_releases = 0;
    int32_t hard_unwind_calls = 0;
};

int hook_capture(JSContext*, void* opaque, void** out_data) {
    auto* h = static_cast<Harness*>(opaque);
    if (!h->current) {
        *out_data = nullptr;
        return 0;
    }
    h->current->refs++;
    h->current->captures++;
    h->total_captures++;
    *out_data = h->current;
    return 0;
}

void* hook_enter(JSContext*, void* data, void* opaque) {
    auto* h = static_cast<Harness*>(opaque);
    auto* s = static_cast<TestScope*>(data);
    TestScope* prev = h->current;
    if (s) {
        s->enter_count++;
    }
    h->current = s;
    return prev;
}

void hook_leave(JSContext*, void* prev_data, void* opaque) {
    auto* h = static_cast<Harness*>(opaque);
    auto* cur = h->current;
    if (cur) {
        cur->leave_count++;
    }
    h->current = static_cast<TestScope*>(prev_data);
}

void hook_release(void* data, void* opaque) {
    auto* h = static_cast<Harness*>(opaque);
    auto* s = static_cast<TestScope*>(data);
    if (!s) {
        return;
    }
    require(s->refs > 0, "double release detected on TestScope " + s->name);
    s->refs--;
    s->releases++;
    h->total_releases++;
}

bool hook_can_run(JSContext*, void* data, void*) {
    auto* s = static_cast<TestScope*>(data);
    return !s || !s->retired;
}

bool hook_same_context(JSContext*, void* lhs, void* rhs, void* opaque) {
    auto* h = static_cast<Harness*>(opaque);
    void* a = lhs;
    void* b = rhs ? rhs : h->current;
    return a == b;
}

JSValue js_current_scope_name(JSContext* ctx, JSValueConst, int, JSValueConst*) {
    auto* h = static_cast<Harness*>(JS_GetContextOpaque(ctx));
    const char* name = (h && h->current) ? h->current->name.c_str() : "none";
    return JS_NewString(ctx, name);
}

JSValue eval_check(JSContext* ctx, const char* code, const char* fname) {
    JSValue v = JS_Eval(ctx, code, std::strlen(code), fname, JS_EVAL_TYPE_GLOBAL);
    require(!JS_IsException(v), std::string("eval threw in ") + fname);
    return v;
}

int eval_int(JSContext* ctx, const char* expr) {
    JSValue v = eval_check(ctx, expr, "<expr>");
    int32_t out = 0;
    require(JS_ToInt32(ctx, &out, v) == 0, "JS_ToInt32 failed");
    JS_FreeValue(ctx, v);
    return out;
}

std::string eval_str(JSContext* ctx, const char* expr) {
    JSValue v = eval_check(ctx, expr, "<expr>");
    const char* s = JS_ToCString(ctx, v);
    require(s != nullptr, "JS_ToCString failed");
    std::string out(s);
    JS_FreeCString(ctx, s);
    JS_FreeValue(ctx, v);
    return out;
}

void drain_jobs(JSRuntime* rt) {
    JSContext* pctx = nullptr;
    for (;;) {
        int rc = JS_ExecutePendingJob(rt, &pctx);
        require(rc >= 0, "unexpected job exception during drain_jobs");
        if (rc == 0) {
            break;
        }
    }
}

void run_enqueue_retire_order(bool retire_before_fulfill) {
    JSRuntime* rt = JS_NewRuntime();
    JSContext* ctx = JS_NewContext(rt);
    require(rt && ctx, "runtime/context creation failed");

    Harness h;
    JS_SetContextOpaque(ctx, &h);

    JSJobContextHooks job_hooks = {hook_capture, hook_enter, hook_leave, hook_release};
    JS_SetJobContextHooks(rt, &job_hooks, &h);
    JS_SetJobContextCanRunHook(rt, hook_can_run, &h);

    JSPromiseContextHooks promise_hooks = {
        hook_capture, hook_enter, hook_leave, hook_release, hook_can_run, hook_same_context,
    };
    JS_SetPromiseContextHooks(rt, &promise_hooks, &h);

    JSValue global = JS_GetGlobalObject(ctx);
    JS_SetPropertyStr(ctx, global, "__scope",
                      JS_NewCFunction(ctx, js_current_scope_name, "__scope", 0));
    JS_FreeValue(ctx, global);

    // Create an untagged module-level pending Promise (current == nullptr -> origin == NULL).
    h.current = nullptr;
    JS_FreeValue(ctx, eval_check(ctx,
                                 "globalThis.__aRuns = 0;\n"
                                 "globalThis.__cRuns = 0;\n"
                                 "globalThis.__cScope = '';\n"
                                 "globalThis.__bCaught = 0;\n"
                                 "globalThis.__bOk = 0;\n"
                                 "globalThis.__modPromise = new Promise((res) => {\n"
                                 "  globalThis.__resolveMod = res;\n"
                                 "});\n",
                                 "mod.js"));

    TestScope scope_a{"A"};
    TestScope scope_b{"B"};
    TestScope scope_c{"C"};

    // Scope A subscribes to untagged module Promise (rd->ctx_data == NULL, rd->subscriber_origin ==
    // &scope_a).
    h.current = &scope_a;
    JS_FreeValue(ctx,
                 eval_check(ctx, "__modPromise.then(() => { globalThis.__aRuns++; });", "subA.js"));

    // Active Scope C also subscribes to the same untagged module Promise.
    h.current = &scope_c;
    JS_FreeValue(ctx, eval_check(ctx,
                                 "__modPromise.then((v) => {\n"
                                 "  globalThis.__cRuns++;\n"
                                 "  globalThis.__cScope = __scope() + ':' + v;\n"
                                 "});",
                                 "subC.js"));
    h.current = nullptr;

    if (retire_before_fulfill) {
        // Order 1 (Path 1: pre-enqueue drop): retire A BEFORE B fulfills.
        scope_a.retired = true;
        h.current = &scope_b;
        JS_FreeValue(ctx, eval_check(ctx,
                                     "__resolveMod(42);\n"
                                     "try { throw new TypeError('ordinary'); } catch (e) {\n"
                                     "  globalThis.__bCaught++;\n"
                                     "}\n"
                                     "globalThis.__bOk++;\n",
                                     "fulfillB1.js"));
        h.current = nullptr;
    } else {
        // Order 2 (Path 3: post-enqueue / pre-execution retire): B fulfills & enqueues while A is
        // still active, THEN retire A BEFORE running the microtask pump.
        h.current = &scope_b;
        JS_FreeValue(ctx, eval_check(ctx,
                                     "__resolveMod(42);\n"
                                     "try { throw new TypeError('ordinary'); } catch (e) {\n"
                                     "  globalThis.__bCaught++;\n"
                                     "}\n"
                                     "globalThis.__bOk++;\n",
                                     "fulfillB2.js"));
        h.current = nullptr;
        require(JS_IsJobPending(rt) == 1, "jobs must be pending before retiring A");
        scope_a.retired = true;
    }

    drain_jobs(rt);

    require(eval_int(ctx, "__aRuns") == 0,
            std::string("retired subscriber A must execute 0 times (order=") +
                (retire_before_fulfill ? "retire-then-fulfill" : "fulfill-then-retire") + ")");
    require(eval_int(ctx, "__cRuns") == 1, "active subscriber C must execute exactly 1 time");
    require(eval_str(ctx, "__cScope") == "B:42",
            "active subscriber C on untagged module Promise must inherit resolver Scope B");
    require(eval_int(ctx, "__bCaught") == 1 && eval_int(ctx, "__bOk") == 1,
            "resolver Scope B must catch ordinary error and succeed once");

    // Also verify Path 4 (JS_CancelJobsMatching matching subscriber_origin) and Path 6 (unsettled
    // Promise GC) release subscriber_origin exactly once.
    TestScope scope_d{"D"};
    TestScope scope_e{"E"};
    h.current = nullptr;
    JS_FreeValue(ctx, eval_check(ctx,
                                 "globalThis.__p2 = new Promise((r) => { globalThis.__r2 = r; });\n"
                                 "globalThis.__p3 = new Promise(() => {});\n"
                                 "globalThis.__dRuns = 0;\n",
                                 "extra.js"));
    h.current = &scope_d;
    JS_FreeValue(ctx, eval_check(ctx, "__p2.then(() => { __dRuns++; });", "subD.js"));
    h.current = &scope_e;
    JS_FreeValue(ctx, eval_check(ctx, "__p3.then(() => {});", "subE.js"));
    h.current = &scope_b;
    JS_FreeValue(ctx, eval_check(ctx, "__r2(7);", "fulfillD.js"));
    h.current = nullptr;

    // Cancel pending job matched by subscriber_origin == &scope_d (even though job_ctx == &scope_b).
    auto match_job = [](void*, void*) -> bool { return false; };
    auto match_sub = [](void* sub, void* opaque) -> bool { return sub == opaque; };
    JS_CancelJobsMatching(rt, match_job, match_sub, &scope_d);
    drain_jobs(rt);
    require(eval_int(ctx, "__dRuns") == 0, "cancelled subscriber_origin job must not execute");

    // Drop unsettled Promise __p3 and run GC (Path 6).
    JS_FreeValue(ctx, eval_check(ctx, "globalThis.__p3 = null;", "dropP3.js"));
    JS_RunGC(rt);

    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);

    require(scope_a.refs == 0 && scope_b.refs == 0 && scope_c.refs == 0 && scope_d.refs == 0 &&
                scope_e.refs == 0,
            "every TestScope refcount must return to 0 with exact single-release");
    require(h.total_captures == h.total_releases && h.total_captures > 0,
            "total captures must equal total releases");
}

void test_pooled_request_token_reuse_and_stale_promise_scope() {
    workerlet::RequestTokenPool pool;

    // 1. Acquire RequestToken A from the production pool, capture a PromiseCreationScope
    //    for a JS Promise created under A, and hard-terminate A.
    workerlet::RequestToken* tok_a =
        pool.acquire(/*generation=*/1, /*request_id=*/100, /*deadline=*/1);
    require(tok_a != nullptr && !tok_a->hard_terminated, "fresh tok_a must not be hard_terminated");
    workerlet::PromiseCreationScope* scope_a = workerlet::capture_promise_creation_scope(tok_a);
    require(scope_a != nullptr && scope_a->token == tok_a, "scope_a must reference tok_a");
    require(workerlet::promise_creation_scope_has_live_token(scope_a),
            "scope_a must be runnable before hard termination");

    tok_a->hard_terminated = true;
    require(!workerlet::promise_creation_scope_has_live_token(scope_a),
            "scope_a must be rejected immediately once tok_a->hard_terminated is set");

    // 2. Recycle tok_a back into the production pool (simulating final release_token).
    pool.recycle(tok_a);
    require(pool.pooled_count() == 1, "tok_a must be retained in RequestTokenPool free list");
    require(scope_a->token == nullptr, "recycling tok_a must detach stale PromiseCreationScope A");
    require(!workerlet::promise_creation_scope_has_live_token(scope_a),
            "stale scope_a must remain rejected after recycling");

    // 3. Acquire RequestToken B from the production pool: must reuse the exact address of tok_a
    //    with hard_terminated explicitly reset to false.
    workerlet::RequestToken* tok_b =
        pool.acquire(/*generation=*/2, /*request_id=*/101, /*deadline=*/2);
    require(tok_b == tok_a,
            "[G-P2-2-PooledTokenReset] RequestTokenPool must reuse exact pointer address tok_a");
    require(!tok_b->hard_terminated,
            "[G-P2-2-PooledTokenReset] reused RequestToken must reset hard_terminated to false");
    require(tok_b->generation == 2 && tok_b->request_id == 101 && !tok_b->terminal,
            "reused RequestToken fields must reflect request B");

    workerlet::PromiseCreationScope* scope_b = workerlet::capture_promise_creation_scope(tok_b);
    require(scope_b != nullptr && scope_b != scope_a && scope_b->token == tok_b,
            "request B must get a fresh PromiseCreationScope distinct from stale scope_a");
    require(workerlet::promise_creation_scope_has_live_token(scope_b),
            "request B PromiseCreationScope must be runnable");
    require(!workerlet::promise_creation_scope_has_live_token(scope_a),
            "stale scope_a must remain permanently rejected even after tok_a address is reused");

    // 4. Drive real QuickJS Promise scheduling using the production PromiseCreationScope
    //    objects: A's stale Promise callback executes 0 times while B's executes 1 time.
    struct PoolPromiseHarness {
        workerlet::PromiseCreationScope* active_scope = nullptr;
    };
    auto cap_hook = [](JSContext*, void* opaque, void** out_data) -> int {
        auto* ph = static_cast<PoolPromiseHarness*>(opaque);
        if (ph && ph->active_scope) {
            ++ph->active_scope->refs;
            *out_data = ph->active_scope;
        } else {
            *out_data = nullptr;
        }
        return 0;
    };
    auto enter_hook = [](JSContext*, void* data, void* opaque) -> void* {
        auto* ph = static_cast<PoolPromiseHarness*>(opaque);
        void* prev = ph->active_scope;
        ph->active_scope = static_cast<workerlet::PromiseCreationScope*>(data);
        return prev;
    };
    auto leave_hook = [](JSContext*, void* prev, void* opaque) {
        auto* ph = static_cast<PoolPromiseHarness*>(opaque);
        ph->active_scope = static_cast<workerlet::PromiseCreationScope*>(prev);
    };
    auto rel_hook = [](void* data, void*) {
        workerlet::release_detached_promise_creation_scope(
            static_cast<workerlet::PromiseCreationScope*>(data));
    };
    auto can_run_hook = [](JSContext*, void* data, void*) -> bool {
        if (!data) {
            return true;
        }
        return workerlet::promise_creation_scope_has_live_token(
            static_cast<const workerlet::PromiseCreationScope*>(data));
    };
    auto same_ctx_hook = [](JSContext*, void* lhs, void* rhs, void* opaque) -> bool {
        auto* ph = static_cast<PoolPromiseHarness*>(opaque);
        void* b = rhs ? rhs : ph->active_scope;
        return lhs == b;
    };

    JSRuntime* rt = JS_NewRuntime();
    JSContext* ctx = JS_NewContext(rt);
    require(rt && ctx, "QuickJS runtime/context for pooled token test failed");
    PoolPromiseHarness ph;
    JSPromiseContextHooks promise_hooks = {
        cap_hook, enter_hook, leave_hook, rel_hook, can_run_hook, same_ctx_hook,
    };
    JS_SetPromiseContextHooks(rt, &promise_hooks, &ph);

    ph.active_scope = nullptr;
    JS_FreeValue(ctx, eval_check(ctx,
                                 "globalThis.__staleARuns = 0;\n"
                                 "globalThis.__reusedBRuns = 0;\n",
                                 "pool_init.js"));
    // Schedule a Promise under stale scope_a (whose token address is now owned by B).
    ph.active_scope = scope_a;
    JS_FreeValue(ctx,
                 eval_check(ctx, "Promise.resolve(1).then(() => { globalThis.__staleARuns++; });",
                            "pool_a.js"));
    // Schedule a Promise under reused B's fresh scope_b.
    ph.active_scope = scope_b;
    JS_FreeValue(ctx,
                 eval_check(ctx, "Promise.resolve(2).then(() => { globalThis.__reusedBRuns++; });",
                            "pool_b.js"));
    ph.active_scope = nullptr;

    drain_jobs(rt);
    require(eval_int(ctx, "__staleARuns") == 0,
            "stale request A Promise must remain rejected after tok_a address reuse");
    require(eval_int(ctx, "__reusedBRuns") == 1,
            "reused request B Promise must execute cleanly after tok_a address reuse");

    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);

    workerlet::release_detached_promise_creation_scope(scope_a);
    workerlet::release_detached_promise_creation_scope(scope_b);
    pool.recycle(tok_b);
}

void test_disjoint_call_id_namespaces() {
    workerlet::BindingCallIdAllocator alloc;
    alloc.next_ordinary = workerlet::BindingCallIdAllocator::kOrdinaryMax;
    alloc.next_synth = UINT64_MAX;

    std::unordered_set<uint64_t> active_ordinary = {1};
    std::unordered_set<uint64_t> active_synth = {workerlet::BindingCallIdAllocator::kSynthMin};

    auto alloc_ordinary = [&]() -> uint64_t {
        const uint64_t id = alloc.allocate_ordinary(
            active_ordinary.size(), [&](uint64_t cid) { return active_ordinary.count(cid) != 0; });
        require(id != 0, "production allocate_ordinary unexpectedly returned 0");
        active_ordinary.insert(id);
        return id;
    };

    auto alloc_synth = [&]() -> uint64_t {
        const uint64_t id = alloc.allocate_synth(
            active_synth.size(), [&](uint64_t cid) { return active_synth.count(cid) != 0; });
        require(id != 0, "production allocate_synth unexpectedly returned 0");
        active_synth.insert(id);
        return id;
    };

    const uint64_t o1 = alloc_ordinary();
    const uint64_t o2 = alloc_ordinary(); // wraps past kOrdinaryMax and skips active 1
    const uint64_t o3 = alloc_ordinary();
    require(o1 == workerlet::BindingCallIdAllocator::kOrdinaryMax,
            "first ordinary ID must be (1<<63)-1");
    require(o2 == 2, "wrapped ordinary ID must skip active 1 and return 2");
    require(o3 == 3, "next ordinary ID must be 3");

    const uint64_t s1 = alloc_synth();
    const uint64_t s2 = alloc_synth(); // wraps past UINT64_MAX and skips active (1<<63)
    const uint64_t s3 = alloc_synth();
    require(s1 == UINT64_MAX, "first synthetic ID must be UINT64_MAX");
    require(s2 == workerlet::BindingCallIdAllocator::kSynthMin + 1,
            "wrapped synth ID must skip active (1<<63)");
    require(s3 == workerlet::BindingCallIdAllocator::kSynthMin + 2,
            "next synth ID must be (1<<63)+2");

    // Verify strict mutual exclusion: no active ordinary ID can ever have bit 63 set, and every
    // synthetic ID must have bit 63 set.
    for (uint64_t id : active_ordinary) {
        require(id >= 1 && (id & workerlet::BindingCallIdAllocator::kSynthMin) == 0,
                "ordinary ID leaked into high bit");
        require(active_synth.find(id) == active_synth.end(), "ordinary/synth collision");
    }
    for (uint64_t id : active_synth) {
        require((id & workerlet::BindingCallIdAllocator::kSynthMin) != 0,
                "synth ID leaked into low half");
        require(active_ordinary.find(id) == active_ordinary.end(), "synth/ordinary collision");
    }
}

} // namespace

int main() {
    run_enqueue_retire_order(/*retire_before_fulfill=*/true);
    run_enqueue_retire_order(/*retire_before_fulfill=*/false);
    test_pooled_request_token_reuse_and_stale_promise_scope();
    test_disjoint_call_id_namespaces();
    std::cout << "PASS: inspector_execution_isolation\n";
    return 0;
}
