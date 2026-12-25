// Binding RPC v2 (v0.4.0) M4A unit tests:
//   - Three-tier quota ledger (per-request / per-Binding / per-worker) across
//     calls, streams, handles, queued frames, and queued bytes, including
//     overflow protection, atomic rollback, map GC, and slot refill.
//   - Fair round-robin BindingScheduler across multiple Binding queues,
//     cancellation of queued calls, strict reentrancy guard, and immediate
//     libuv loop wakeup + idle stop + clean loop close.

#include "worker/binding_handle_table.h"
#include "worker/binding_rpc_ledger.h"
#include "worker/binding_scheduler.h"

#include <uv.h>

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

namespace {

void require(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "test-binding-rpc-v2-core: FAIL: " << message << std::endl;
        std::exit(1);
    }
}

void test_quota_ledger_calls_and_three_tiers() {
    workerlet::BindingRpcLimits limits;
    limits.max_calls_per_request = 2;
    limits.max_calls_per_binding = 3;
    limits.max_calls_per_worker = 4;
    workerlet::BindingRpcLedger ledger(limits);

    workerlet::BindingQuotaError err = workerlet::BindingQuotaError::kOk;
    // Request 1 -> binding A: 2 calls allowed, 3rd hits request limit.
    require(ledger.reserve_call(1, "a", &err) && err == workerlet::BindingQuotaError::kOk,
            "req1 call1 reserve");
    require(ledger.reserve_call(1, "a", &err) && err == workerlet::BindingQuotaError::kOk,
            "req1 call2 reserve");
    require(!ledger.reserve_call(1, "a", &err) &&
                err == workerlet::BindingQuotaError::kRequestCallLimit,
            "req1 call3 must hit request limit");
    require(std::strcmp(workerlet::binding_quota_error_message(err),
                        "binding request quota exceeded") == 0,
            "v1 request quota message preserved");

    // Request 2 -> binding A: 1 more allowed (binding A now at 3), next hits binding limit.
    require(ledger.reserve_call(2, "a", &err), "req2 call1 on binding a");
    require(!ledger.reserve_call(2, "a", &err) &&
                err == workerlet::BindingQuotaError::kBindingCallLimit,
            "req2 call2 on binding a must hit binding limit");

    // Request 2 -> binding B: 1 more allowed (worker now at 4), next hits worker limit.
    require(ledger.reserve_call(2, "b", &err), "req2 call1 on binding b");
    require(!ledger.reserve_call(3, "b", &err) &&
                err == workerlet::BindingQuotaError::kWorkerCallLimit,
            "req3 call1 must hit worker limit");
    require(std::strcmp(workerlet::binding_quota_error_message(err),
                        "binding call quota exceeded") == 0,
            "v1 worker quota message preserved");

    // Release and verify refill + map entry GC.
    ledger.release_call(1, "a");
    ledger.release_call(1, "a");
    require(ledger.tracked_requests() == 1, "req1 zeroed entry must be GC'd");
    require(ledger.reserve_call(3, "b", &err), "worker slot refilled after release");

    ledger.release_call(2, "a");
    ledger.release_call(2, "b");
    ledger.release_call(3, "b");
    require(ledger.empty(), "ledger must return to empty after all releases");
}

void test_quota_ledger_streams_handles_frames_bytes_and_overflow() {
    workerlet::BindingRpcLimits limits;
    limits.max_streams_per_request = 1;
    limits.max_streams_per_binding = 2;
    limits.max_streams_per_worker = 3;
    limits.max_handles_per_request = 1;
    limits.max_handles_per_binding = 2;
    limits.max_handles_per_worker = 2;
    limits.max_frames_per_request = 2;
    limits.max_frames_per_binding = 3;
    limits.max_frames_per_worker = 4;
    limits.max_bytes_per_request = 100;
    limits.max_bytes_per_binding = 150;
    limits.max_bytes_per_worker = 180;

    workerlet::BindingRpcLedger ledger(limits);
    workerlet::BindingQuotaError err = workerlet::BindingQuotaError::kOk;

    // Streams
    require(ledger.reserve_stream(10, "cache", &err), "stream reserve 1");
    require(!ledger.reserve_stream(10, "cache", &err) &&
                err == workerlet::BindingQuotaError::kRequestStreamLimit,
            "stream per-request limit");
    require(ledger.reserve_stream(11, "cache", &err), "stream reserve 2");
    require(!ledger.reserve_stream(12, "cache", &err) &&
                err == workerlet::BindingQuotaError::kBindingStreamLimit,
            "stream per-binding limit");
    require(ledger.reserve_stream(12, "tcp", &err), "stream reserve 3 on other binding");
    require(!ledger.reserve_stream(13, "tcp", &err) &&
                err == workerlet::BindingQuotaError::kWorkerStreamLimit,
            "stream per-worker limit");

    // Handles
    require(ledger.reserve_handle(10, "cache", &err), "handle reserve 1");
    require(!ledger.reserve_handle(10, "cache", &err) &&
                err == workerlet::BindingQuotaError::kRequestHandleLimit,
            "handle per-request limit");
    require(ledger.reserve_handle(11, "tcp", &err), "handle reserve 2");
    require(!ledger.reserve_handle(12, "tcp", &err) &&
                err == workerlet::BindingQuotaError::kWorkerHandleLimit,
            "handle per-worker limit");

    // Frames + bytes: atomic check (byte failure must NOT leak a frame count!)
    require(ledger.reserve_frame(10, "cache", 60, &err), "frame 1 (60B)");
    require(!ledger.reserve_frame(10, "cache", 50, &err) &&
                err == workerlet::BindingQuotaError::kRequestByteLimit,
            "frame 2 (50B) exceeds 100B request byte cap");
    require(ledger.request_counts(10).frames == 1 && ledger.worker_counts().frames == 1,
            "failed byte reserve must not leak frame count");
    // Overflow safety: SIZE_MAX bytes must fail cleanly without wrapping.
    require(!ledger.reserve_frame(10, "cache", (std::numeric_limits<std::size_t>::max)(), &err) &&
                err == workerlet::BindingQuotaError::kWorkerByteLimit,
            "SIZE_MAX bytes must fail closed");
    require(ledger.reserve_frame(10, "cache", 40, &err), "frame 2 (40B) fits exactly 100B");
    require(!ledger.reserve_frame(10, "cache", 0, &err) &&
                err == workerlet::BindingQuotaError::kRequestFrameLimit,
            "frame 3 exceeds request frame cap");
    require(!ledger.reserve_frame(11, "cache", 60, &err) &&
                err == workerlet::BindingQuotaError::kBindingByteLimit,
            "binding byte cap 150B enforced");
    require(ledger.reserve_frame(11, "cache", 50, &err), "binding byte cap exact 150B");
    require(!ledger.reserve_frame(12, "tcp", 40, &err) &&
                err == workerlet::BindingQuotaError::kWorkerByteLimit,
            "worker byte cap 180B enforced");

    // Clean release everything
    ledger.release_frame(10, "cache", 60);
    ledger.release_frame(10, "cache", 40);
    ledger.release_frame(11, "cache", 50);
    ledger.release_handle(10, "cache");
    ledger.release_handle(11, "tcp");
    ledger.release_stream(10, "cache");
    ledger.release_stream(11, "cache");
    ledger.release_stream(12, "tcp");
    require(ledger.empty(), "all released -> ledger completely empty");
}

void test_scheduler_round_robin_and_cancel() {
    workerlet::BindingScheduler sched;
    sched.configure_bindings(3);

    // Flood binding 0 with 4 calls, then enqueue 2 on binding 1 and 1 on binding 2.
    sched.enqueue_call(0, 101);
    sched.enqueue_call(0, 102);
    sched.enqueue_call(0, 103);
    sched.enqueue_call(0, 104);
    sched.enqueue_call(1, 201);
    sched.enqueue_call(1, 202);
    sched.enqueue_call(2, 301);

    // Cancel call 102 before dispatch.
    require(sched.cancel_call(0, 102), "cancel queued call 102");
    require(!sched.cancel_call(0, 999), "cancel absent call returns false");
    require(sched.pending_calls() == 6, "pending calls count updated");

    // Round-robin must interleave 0 -> 1 -> 2 -> 0 -> 1 -> 0 instead of draining all of 0 first!
    std::vector<std::uint64_t> order;
    std::uint64_t id = 0;
    while (sched.pop_next_call(&id)) {
        order.push_back(id);
    }
    const std::uint64_t expected[] = {101, 201, 301, 103, 202, 104};
    require(order.size() == 6, "popped all 6 calls");
    for (std::size_t i = 0; i < 6; ++i) {
        require(order[i] == expected[i], "round-robin dispatch order matches");
    }
    require(!sched.has_pending_work(), "scheduler idle after draining");
}

struct LoopTestState {
    workerlet::BindingScheduler* sched = nullptr;
    int turns = 0;
    int reentrant_blocked = 0;
    std::vector<std::uint64_t> dispatched;
    std::vector<std::uint64_t> settled;
};

void loop_turn_cb(void* opaque) {
    LoopTestState* st = static_cast<LoopTestState*>(opaque);
    ++st->turns;
    // Attempting a nested turn inside callback must be blocked by reentrancy
    // guard. Only probe on the first 3 turns so the final drain turn lets the
    // scheduler transition cleanly back to idle.
    if (st->turns <= 3) {
        if (!st->sched->begin_turn()) {
            ++st->reentrant_blocked;
        } else {
            require(false, "reentrant begin_turn must fail");
        }
    }
    std::size_t count = 0;
    std::uint64_t id = 0;
    while (count < st->sched->config().max_dispatches_per_turn && st->sched->pop_next_call(&id)) {
        st->dispatched.push_back(id);
        st->sched->enqueue_result(id);
        ++count;
    }
    std::size_t res_count = 0;
    while (res_count < st->sched->config().max_results_per_turn &&
           st->sched->pop_next_result(&id)) {
        st->settled.push_back(id);
        ++res_count;
    }
}

void test_scheduler_immediate_libuv_wake_and_turn_budget() {
    uv_loop_t loop;
    require(uv_loop_init(&loop) == 0, "uv_loop_init");

    workerlet::BindingSchedulerConfig cfg;
    cfg.max_dispatches_per_turn = 2;
    cfg.max_results_per_turn = 2;
    workerlet::BindingScheduler sched(cfg);
    sched.configure_bindings(2);

    LoopTestState st;
    st.sched = &sched;
    require(sched.attach(&loop, loop_turn_cb, &st), "scheduler attach");
    // All scheduler handles must be unreffed so they never pin an idle worker loop.
    require(uv_loop_alive(&loop) == 0, "scheduler handles must be unreffed");

    // Keep the test loop alive (modeling the worker's reffed IPC poll handle).
    uv_async_t keepalive;
    require(uv_async_init(&loop, &keepalive, nullptr) == 0, "uv_async_init");

    // Enqueue 5 calls; with max_dispatches_per_turn=2, requires 3 libuv ticks
    // and must complete immediately (<50ms) WITHOUT any timer armed!
    sched.enqueue_call(0, 1);
    sched.enqueue_call(0, 2);
    sched.enqueue_call(1, 3);
    sched.enqueue_call(1, 4);
    sched.enqueue_call(0, 5);

    const std::uint64_t start_ns = uv_hrtime();
    for (int i = 0; i < 20 && (st.settled.size() < 5 || sched.has_pending_work()); ++i) {
        uv_run(&loop, UV_RUN_ONCE);
    }
    const std::uint64_t elapsed_ms = (uv_hrtime() - start_ns) / 1000000ULL;

    require(st.dispatched.size() == 5, "all 5 calls dispatched");
    require(st.settled.size() == 5, "all 5 results settled");
    require(st.turns >= 3, "bounded per-turn dispatch took >= 3 turns");
    require(st.reentrant_blocked >= 3, "reentrancy guard blocked every nested call");
    require(elapsed_ms < 50, "immediate libuv wake completed in <50ms without 10ms timer delay");
    require(!sched.has_pending_work(), "scheduler idle after completion");

    uv_close(reinterpret_cast<uv_handle_t*>(&keepalive), nullptr);
    sched.detach();
    for (int i = 0; i < 5; ++i) {
        uv_run(&loop, UV_RUN_NOWAIT);
    }
    require(uv_loop_close(&loop) == 0, "uv_loop_close clean after detach");
}

void test_quota_ledger_incremental_bytes() {
    workerlet::BindingRpcLimits limits;
    limits.max_bytes_per_request = 100;
    limits.max_bytes_per_binding = 140;
    limits.max_bytes_per_worker = 170;
    workerlet::BindingRpcLedger ledger(limits);
    workerlet::BindingQuotaError err = workerlet::BindingQuotaError::kOk;

    require(ledger.reserve_bytes(1, "a", 0, &err) && ledger.empty(),
            "zero-byte reserve is a no-op");
    require(ledger.reserve_bytes(1, "a", 60, &err), "req1 60B");
    require(!ledger.reserve_bytes(1, "a", 50, &err) &&
                err == workerlet::BindingQuotaError::kRequestByteLimit,
            "req1 110B exceeds 100B request byte cap");
    require(ledger.request_counts(1).bytes == 60, "failed byte reserve did not mutate count");
    require(!ledger.reserve_bytes(1, "a", (std::numeric_limits<std::size_t>::max)(), &err) &&
                err == workerlet::BindingQuotaError::kWorkerByteLimit,
            "SIZE_MAX incremental bytes rejected");
    require(ledger.reserve_bytes(1, "a", 40, &err), "req1 exact 100B");
    require(!ledger.reserve_bytes(2, "a", 50, &err) &&
                err == workerlet::BindingQuotaError::kBindingByteLimit,
            "binding a 140B cap enforced");
    require(ledger.reserve_bytes(2, "a", 40, &err), "binding a exact 140B");
    require(!ledger.reserve_bytes(3, "b", 40, &err) &&
                err == workerlet::BindingQuotaError::kWorkerByteLimit,
            "worker 170B cap enforced");
    require(ledger.reserve_bytes(3, "b", 30, &err), "worker exact 170B");

    ledger.release_bytes(1, "a", 100);
    require(ledger.tracked_requests() == 2, "req1 zeroed entry GC'd");
    ledger.release_bytes(2, "a", 40);
    ledger.release_bytes(3, "b", 30);
    require(ledger.empty(), "ledger empty after releasing all incremental bytes");
}

// R1/F2: Controllable-clock proof that BindingDisposalState propagates the
// exact original 100 ms absolute deadline across sync cleanup -> async Job 1
// -> async Job 2 without ever refreshing or extending the deadline.
void test_disposal_deadline_state_controllable_clock() {
    workerlet::BindingDisposalState state;
    const std::uint64_t t0 = UINT64_C(5000000000);
    const std::uint64_t expected_deadline = t0 + workerlet::kBindingDisposalBudgetNs;

    // Sync disposal phase at t0.
    const std::uint64_t prev_sync = state.enter_scope(t0);
    require(prev_sync == 0 && state.deadline_ns == expected_deadline,
            "sync disposal armed exact 100 ms absolute deadline");
    require(!state.check_interrupt(t0 + UINT64_C(50000000)),
            "50 ms elapsed must not interrupt sync phase");

    // Nested disposal scope starting at t0 + 50 ms clamps to tighter outer deadline.
    const std::uint64_t prev_nested = state.enter_scope(t0 + UINT64_C(50000000));
    require(prev_nested == expected_deadline && state.deadline_ns == expected_deadline,
            "nested disposal must clamp to tighter outer deadline");
    require(!state.leave_async(prev_nested) && state.deadline_ns == expected_deadline,
            "leaving nested scope restored outer deadline");

    // Capture absolute deadline for async Promise continuation before sync exit.
    const std::uint64_t job1_deadline = state.capture_deadline();
    require(job1_deadline == expected_deadline, "captured async deadline matches original");
    require(!state.leave_async(prev_sync) && state.deadline_ns == 0,
            "sync scope exited cleanly without interrupt");

    // Async Job 1 enters at t0 + 70 ms and spawns Job 2.
    const std::uint64_t prev_j1 = state.enter_async(job1_deadline);
    require(prev_j1 == 0 && state.deadline_ns == expected_deadline,
            "Job 1 restored original absolute disposal deadline");
    require(!state.check_interrupt(t0 + UINT64_C(99999999)),
            "1 ns before deadline must not interrupt Job 1");
    const std::uint64_t job2_deadline = state.capture_deadline();
    require(job2_deadline == expected_deadline,
            "chained Job 2 inherited exact original deadline (never refreshed)");
    require(!state.leave_async(prev_j1) && state.deadline_ns == 0,
            "Job 1 left cleanly before deadline");

    // Async Job 2 enters at t0 + 100 ms -> interrupts immediately and reports tripped!
    const std::uint64_t prev_j2 = state.enter_async(job2_deadline);
    require(state.deadline_ns == expected_deadline, "Job 2 restored original deadline");
    require(state.check_interrupt(expected_deadline),
            "Job 2 must interrupt at exact original 100 ms deadline");
    require(!state.check_interrupt(expected_deadline + 1), "interrupt fires once per activation");
    require(state.leave_async(prev_j2), "leave_async reported disposal interrupt for poison");
    require(state.deadline_ns == 0 && !state.interrupted, "state reset after leave_async");
}

struct FairnessTurnHarness {
    workerlet::BindingScheduler* sched = nullptr;
    workerlet::BindingHandleTable* handles = nullptr;
    std::uint64_t now_ns = 0;
    std::size_t stale_controls_popped = 0;
    std::size_t handles_expired = 0;
    std::vector<std::size_t> control_units_per_turn;
    std::vector<std::size_t> rpc_dispatched_per_turn;
    std::vector<std::size_t> handles_remaining_when_rpc_ran;
};

bool fairness_stage_controls(std::size_t* budget, void* opaque) {
    FairnessTurnHarness* h = static_cast<FairnessTurnHarness*>(opaque);
    while (*budget > 0) {
        std::uint64_t item = 0;
        if (!h->sched->pop_next_control(&item)) {
            break;
        }
        // Stale entry still consumes 1 control budget unit (R5/F10).
        --(*budget);
        ++h->stale_controls_popped;
    }
    return h->sched->pending_controls() > 0;
}

bool fairness_stage_expire_handles(std::size_t* budget, void* opaque) {
    FairnessTurnHarness* h = static_cast<FairnessTurnHarness*>(opaque);
    const std::vector<std::uint64_t> expired = h->handles->collect_expired(h->now_ns);
    std::size_t processed = 0;
    for (; processed < expired.size() && *budget > 0; ++processed) {
        --(*budget);
        h->handles->mark_disposed(expired[processed]);
        h->handles->close_and_erase(expired[processed]);
        ++h->handles_expired;
    }
    return processed < expired.size();
}

void fairness_turn_callback(void* opaque) {
    FairnessTurnHarness* h = static_cast<FairnessTurnHarness*>(opaque);
    static const workerlet::BindingScheduler::ControlStageCallback kStages[2] = {
        fairness_stage_controls,
        fairness_stage_expire_handles,
    };
    const std::size_t consumed = h->sched->run_control_stages(kStages, 2, h);
    h->control_units_per_turn.push_back(consumed);

    // Ordinary RPC calls MUST still be dispatched in the same turn BEFORE the
    // oversized control backlog finishes draining!
    std::size_t dispatched = 0;
    std::uint64_t call_id = 0;
    while (dispatched < h->sched->config().max_dispatches_per_turn &&
           h->sched->pop_next_call(&call_id)) {
        ++dispatched;
    }
    h->rpc_dispatched_per_turn.push_back(dispatched);
    if (dispatched > 0) {
        h->handles_remaining_when_rpc_ran.push_back(h->handles->size());
    }
}

// R5/F10: Controllable-clock multi-turn proof that stale controls + expired
// handles share one 32-unit control budget, defer remaining backlog via wake(),
// and dispatch ordinary RPC calls on Turn 1 BEFORE the backlog clears.
void test_scheduler_shared_control_budget_multiturn_fairness() {
    uv_loop_t loop;
    require(uv_loop_init(&loop) == 0, "uv_loop_init fairness");

    workerlet::BindingRpcLimits limits;
    limits.max_handles_per_request = 64;
    limits.max_handles_per_binding = 64;
    limits.max_handles_per_worker = 64;
    workerlet::BindingRpcLedger ledger(limits);
    workerlet::BindingHandleTable handles(&ledger);

    workerlet::BindingScheduler
        sched; // max_control_frames_per_turn = 32, max_dispatches_per_turn = 16
    sched.configure_bindings(2);

    FairnessTurnHarness h;
    h.sched = &sched;
    h.handles = &handles;
    h.now_ns = 1000;
    require(sched.attach(&loop, fairness_turn_callback, &h), "attach fairness scheduler");

    // Open 40 handles expiring at t = 1500.
    const std::vector<std::string> methods(1, "ping");
    for (std::size_t i = 0; i < 40; ++i) {
        std::uint64_t hid = 0;
        workerlet::BindingQuotaError qerr = workerlet::BindingQuotaError::kOk;
        require(handles.open_handle(1, "svc", 0, 1500, methods, &hid, &qerr), "open handle");
    }
    require(handles.size() == 40, "40 handles active");

    // Enqueue 10 stale control items + 6 ordinary RPC calls.
    for (std::uint64_t c = 1; c <= 10; ++c) {
        sched.enqueue_control(9000 + c);
    }
    for (std::uint64_t id = 1; id <= 6; ++id) {
        sched.enqueue_call(static_cast<std::size_t>(id % 2), id);
    }

    // Advance controllable clock past handle expiry and run Turn 1 explicitly.
    h.now_ns = 2000;
    sched.run_turn();

    require(h.control_units_per_turn.size() == 1, "exactly 1 turn ran");
    require(h.control_units_per_turn[0] == 32,
            "Turn 1 capped strictly at 32 shared control units (10 stale + 22 expired)");
    require(h.stale_controls_popped == 10 && h.handles_expired == 22,
            "Turn 1 counted all 10 stale controls and capped expired handles at 22");
    require(h.rpc_dispatched_per_turn[0] == 6,
            "ordinary RPC dispatched in Turn 1 despite 50-item control backlog");
    require(h.handles_remaining_when_rpc_ran.size() == 1 &&
                h.handles_remaining_when_rpc_ran[0] == 18,
            "ordinary RPC ran BEFORE remaining 18 backlog items cleared");
    require(sched.has_pending_work(), "remaining control backlog re-woke scheduler for Turn 2");

    // Run Turn 2 -> drains remaining 18 expired handles cleanly to 0.
    sched.run_turn();
    require(h.control_units_per_turn.size() == 2 && h.control_units_per_turn[1] == 18,
            "Turn 2 drained remaining 18 control units");
    require(h.handles_expired == 40 && handles.empty() && ledger.empty(),
            "all 40 handles expired and ledger returned to zero");
    require(sched.pending_controls() == 0 && !sched.has_pending_work(),
            "scheduler cleanly idle after Turn 2");

    sched.detach();
    for (int i = 0; i < 5; ++i) {
        uv_run(&loop, UV_RUN_NOWAIT);
    }
    require(uv_loop_close(&loop) == 0, "uv_loop_close clean after fairness test");
}

struct DispatchExpiryCall {
    std::uint64_t id = 0;
    std::uint64_t deadline_ns = 0;
    bool has_custom_timeout = false;
    bool expect_expired = false;
    bool queued = true;
    int provider_entries = 0;
    int settlements = 0;
    bool settled_timeout = false;
    bool settled_ok = false;
};

struct DispatchExpiryHarness {
    workerlet::BindingScheduler* sched = nullptr;
    workerlet::BindingRpcLedger* ledger = nullptr;
    std::uint64_t now_ns = 0;
    std::vector<DispatchExpiryCall> calls;
    std::size_t expired_in_control = 0;
    std::size_t expired_at_dispatch = 0;
    std::size_t dispatched_valid = 0;
};

bool dispatch_expiry_control_stage(std::size_t* budget, void* opaque) {
    DispatchExpiryHarness* h = static_cast<DispatchExpiryHarness*>(opaque);
    bool more = false;
    for (std::size_t i = 0; i < h->calls.size(); ++i) {
        DispatchExpiryCall& c = h->calls[i];
        if (!c.queued || !c.has_custom_timeout ||
            !workerlet::is_binding_call_expired(h->now_ns, c.deadline_ns)) {
            continue;
        }
        if (*budget == 0) {
            more = true;
            break;
        }
        --(*budget);
        h->sched->cancel_call(0, c.id);
        c.queued = false;
        ++c.settlements;
        c.settled_timeout = true;
        h->ledger->release_frame(1, "svc", 64);
        h->ledger->release_call(1, "svc");
        ++h->expired_in_control;
    }
    return more;
}

void dispatch_expiry_turn_callback(void* opaque) {
    DispatchExpiryHarness* h = static_cast<DispatchExpiryHarness*>(opaque);
    static const workerlet::BindingScheduler::ControlStageCallback kStages[1] = {
        dispatch_expiry_control_stage,
    };
    h->sched->run_control_stages(kStages, 1, h);

    // Mirror WorkerRuntime::pump_binding_calls(): check effective deadline at
    // dequeue before ever invoking the provider method.
    const std::size_t budget = h->sched->config().max_dispatches_per_turn;
    for (std::size_t i = 0; i < budget; ++i) {
        std::uint64_t call_id = 0;
        if (!h->sched->pop_next_call(&call_id)) {
            break;
        }
        DispatchExpiryCall& c = h->calls[static_cast<std::size_t>(call_id - 1)];
        if (!c.queued) {
            continue;
        }
        c.queued = false;
        if (workerlet::is_binding_call_expired(h->now_ns, c.deadline_ns)) {
            ++c.settlements;
            c.settled_timeout = true;
            h->ledger->release_frame(1, "svc", 64);
            h->ledger->release_call(1, "svc");
            ++h->expired_at_dispatch;
            continue;
        }
        ++c.provider_entries;
        ++c.settlements;
        c.settled_ok = true;
        h->ledger->release_frame(1, "svc", 64);
        h->ledger->release_call(1, "svc");
        ++h->dispatched_valid;
    }
}

// T2/R5: Controllable-clock proof that when the 32-unit control budget runs
// out with expired queued calls still left in BindingScheduler, dequeue-time
// deadline checks prevent ANY expired call from entering the provider method,
// settle every caller strictly once, and still advance valid queued calls.
void test_scheduler_expired_queued_calls_never_enter_provider() {
    uv_loop_t loop;
    require(uv_loop_init(&loop) == 0, "uv_loop_init dispatch expiry");

    workerlet::BindingRpcLimits limits;
    workerlet::BindingRpcLedger ledger(limits);
    workerlet::BindingScheduler sched; // control budget = 32, dispatch budget = 16
    sched.configure_bindings(1);

    DispatchExpiryHarness h;
    h.sched = &sched;
    h.ledger = &ledger;
    h.now_ns = 1000;
    require(sched.attach(&loop, dispatch_expiry_turn_callback, &h),
            "attach dispatch expiry scheduler");

    // Queue 40 calls expiring at t = 1500 followed by 4 valid calls expiring at t = 5000.
    for (std::uint64_t id = 1; id <= 44; ++id) {
        workerlet::BindingQuotaError qerr = workerlet::BindingQuotaError::kOk;
        require(ledger.reserve_call(1, "svc", &qerr), "reserve call");
        require(ledger.reserve_frame(1, "svc", 64, &qerr), "reserve frame");
        DispatchExpiryCall c;
        c.id = id;
        c.expect_expired = (id <= 40);
        c.has_custom_timeout = (id <= 40);
        c.deadline_ns = (id <= 40) ? 1500 : 5000;
        h.calls.push_back(c);
        sched.enqueue_call(0, id);
    }

    // Advance controllable clock past t = 1500 (still before t = 5000).
    h.now_ns = 2000;
    sched.run_turn();

    // Control stage expired 32 of 40 -> 8 expired + 4 valid remained in call queue.
    // Dispatch stage popped those 8 expired calls (rejecting them at dequeue
    // with ZERO provider entries) AND immediately dispatched all 4 valid calls!
    require(h.expired_in_control == 32, "control budget must cap at 32 expired calls");
    require(h.expired_at_dispatch == 8,
            "remaining 8 expired queued calls must be caught at dequeue boundary");
    require(h.dispatched_valid == 4, "valid queued calls behind expired calls must still advance");
    for (std::size_t i = 0; i < h.calls.size(); ++i) {
        const DispatchExpiryCall& c = h.calls[i];
        require(c.settlements == 1, "every caller must settle strictly once");
        if (c.expect_expired) {
            require(c.provider_entries == 0, "expired queued call must NEVER enter provider");
            require(c.settled_timeout && !c.settled_ok, "expired call must settle as TimeoutError");
        } else {
            require(c.provider_entries == 1 && c.settled_ok && !c.settled_timeout,
                    "valid call must enter provider once and succeed");
        }
    }
    require(sched.pending_calls() == 0 && ledger.empty(),
            "all calls drained and 3-tier ledger returned cleanly to zero");

    sched.detach();
    for (int i = 0; i < 5; ++i) {
        uv_run(&loop, UV_RUN_NOWAIT);
    }
    require(uv_loop_close(&loop) == 0, "uv_loop_close clean after dispatch expiry test");
}

void test_quota_messages_frame_tiers_clear_and_clamping() {
    // Verify every BindingQuotaError enum value maps to its exact canonical text.
    require(std::strcmp(workerlet::binding_quota_error_message(workerlet::BindingQuotaError::kOk),
                        "") == 0,
            "kOk empty message");
    require(std::strcmp(workerlet::binding_quota_error_message(
                            workerlet::BindingQuotaError::kWorkerCallLimit),
                        "binding call quota exceeded") == 0,
            "kWorkerCallLimit message");
    require(std::strcmp(workerlet::binding_quota_error_message(
                            workerlet::BindingQuotaError::kBindingCallLimit),
                        "binding instance call quota exceeded") == 0,
            "kBindingCallLimit message");
    require(std::strcmp(workerlet::binding_quota_error_message(
                            workerlet::BindingQuotaError::kRequestCallLimit),
                        "binding request quota exceeded") == 0,
            "kRequestCallLimit message");
    require(std::strcmp(workerlet::binding_quota_error_message(
                            workerlet::BindingQuotaError::kWorkerStreamLimit),
                        "binding stream quota exceeded") == 0,
            "kWorkerStreamLimit message");
    require(std::strcmp(workerlet::binding_quota_error_message(
                            workerlet::BindingQuotaError::kBindingStreamLimit),
                        "binding instance stream quota exceeded") == 0,
            "kBindingStreamLimit message");
    require(std::strcmp(workerlet::binding_quota_error_message(
                            workerlet::BindingQuotaError::kRequestStreamLimit),
                        "binding request stream quota exceeded") == 0,
            "kRequestStreamLimit message");
    require(std::strcmp(workerlet::binding_quota_error_message(
                            workerlet::BindingQuotaError::kWorkerHandleLimit),
                        "binding handle quota exceeded") == 0,
            "kWorkerHandleLimit message");
    require(std::strcmp(workerlet::binding_quota_error_message(
                            workerlet::BindingQuotaError::kBindingHandleLimit),
                        "binding instance handle quota exceeded") == 0,
            "kBindingHandleLimit message");
    require(std::strcmp(workerlet::binding_quota_error_message(
                            workerlet::BindingQuotaError::kRequestHandleLimit),
                        "binding request handle quota exceeded") == 0,
            "kRequestHandleLimit message");
    require(std::strcmp(workerlet::binding_quota_error_message(
                            workerlet::BindingQuotaError::kWorkerFrameLimit),
                        "binding queued frame quota exceeded") == 0,
            "kWorkerFrameLimit message");
    require(std::strcmp(workerlet::binding_quota_error_message(
                            workerlet::BindingQuotaError::kBindingFrameLimit),
                        "binding instance queued frame quota exceeded") == 0,
            "kBindingFrameLimit message");
    require(std::strcmp(workerlet::binding_quota_error_message(
                            workerlet::BindingQuotaError::kRequestFrameLimit),
                        "binding request queued frame quota exceeded") == 0,
            "kRequestFrameLimit message");
    require(std::strcmp(workerlet::binding_quota_error_message(
                            workerlet::BindingQuotaError::kWorkerByteLimit),
                        "binding queued byte quota exceeded") == 0,
            "kWorkerByteLimit message");
    require(std::strcmp(workerlet::binding_quota_error_message(
                            workerlet::BindingQuotaError::kBindingByteLimit),
                        "binding instance queued byte quota exceeded") == 0,
            "kBindingByteLimit message");
    require(std::strcmp(workerlet::binding_quota_error_message(
                            workerlet::BindingQuotaError::kRequestByteLimit),
                        "binding request queued byte quota exceeded") == 0,
            "kRequestByteLimit message");

    // Exercise kBindingFrameLimit and kWorkerFrameLimit directly.
    workerlet::BindingRpcLimits limits;
    limits.max_frames_per_request = 10;
    limits.max_frames_per_binding = 2;
    limits.max_frames_per_worker = 3;
    limits.max_bytes_per_request = 1024;
    limits.max_bytes_per_binding = 1024;
    limits.max_bytes_per_worker = 1024;
    workerlet::BindingRpcLedger ledger(limits);
    workerlet::BindingQuotaError err = workerlet::BindingQuotaError::kOk;

    require(ledger.reserve_frame(1, "b1", 10, &err), "b1 frame 1");
    require(ledger.reserve_frame(2, "b1", 10, &err), "b1 frame 2");
    require(!ledger.reserve_frame(3, "b1", 10, &err) &&
                err == workerlet::BindingQuotaError::kBindingFrameLimit,
            "b1 frame 3 hits kBindingFrameLimit");
    require(ledger.reserve_frame(3, "b2", 10, &err), "b2 frame 1 fills worker cap");
    require(!ledger.reserve_frame(4, "b2", 10, &err) &&
                err == workerlet::BindingQuotaError::kWorkerFrameLimit,
            "b2 frame 2 hits kWorkerFrameLimit");

    // Zero-byte release_bytes is a safe no-op; releasing absent ids or over-releasing clamps to 0.
    ledger.release_bytes(1, "b1", 0);
    require(ledger.worker_counts().bytes == 30, "release_bytes(0) does not mutate counts");
    ledger.release_call(999, "missing");
    ledger.release_stream(999, "missing");
    ledger.release_handle(999, "missing");
    ledger.release_frame(999, "missing", 5000);
    ledger.release_bytes(999, "missing", 5000);
    require(ledger.worker_counts().bytes == 0 && ledger.worker_counts().frames == 2,
            "clamped release never underflows");

    // BindingRpcLedger::clear() resets all counters and maps cleanly.
    require(ledger.reserve_call(10, "b1", &err), "reserve call before clear");
    require(ledger.reserve_stream(10, "b1", &err), "reserve stream before clear");
    require(ledger.reserve_handle(10, "b1", &err), "reserve handle before clear");
    require(ledger.tracked_requests() > 0 && ledger.tracked_bindings() > 0, "maps populated");
    ledger.clear();
    require(ledger.empty() && ledger.tracked_requests() == 0 && ledger.tracked_bindings() == 0 &&
                ledger.worker_counts().is_zero(),
            "clear() empties all tiers and maps");
    require(ledger.reserve_frame(1, "b1", 10, &err), "ledger reusable after clear()");
    ledger.clear();
}

void test_scheduler_edge_cases_and_clear_queues() {
    uv_loop_t loop;
    require(uv_loop_init(&loop) == 0, "uv_loop_init edge");

    workerlet::BindingScheduler sched;
    // Detached/invalid operations fail closed safely.
    require(!sched.attach(nullptr, loop_turn_cb, nullptr), "attach rejects null loop");
    require(!sched.attach(&loop, nullptr, nullptr), "attach rejects null callback");
    std::uint64_t popped = 0;
    require(!sched.pop_next_call(&popped), "pop_next_call empty");
    require(!sched.pop_next_result(&popped), "pop_next_result empty");
    require(!sched.pop_next_control(&popped), "pop_next_control empty");
    require(!sched.cancel_call(5, 1), "cancel_call out-of-range index returns false");
    require(sched.run_control_stages(nullptr, 1, nullptr) == 0,
            "run_control_stages null stages returns 0");
    static const workerlet::BindingScheduler::ControlStageCallback kEmpty[1] = {nullptr};
    require(sched.run_control_stages(kEmpty, 0, nullptr) == 0,
            "run_control_stages zero count returns 0");
    require(sched.run_control_stages(kEmpty, 1, nullptr) == 0,
            "run_control_stages null slot callback returns 0");
    sched.wake();     // detached wake is safe no-op
    sched.run_turn(); // detached run_turn is safe no-op

    // enqueue_call auto-grows call_queues_ when table_index >= configured size.
    sched.enqueue_call(3, 777);
    require(sched.pending_calls() == 1 && sched.has_pending_work(), "auto-resized call queue");
    sched.enqueue_result(888);
    sched.enqueue_control(999);
    require(sched.pending_results() == 1 && sched.pending_controls() == 1,
            "result and control queues populated");

    // Attach, verify double-attach rejected, run_turn on idle after clear_queues().
    LoopTestState st;
    st.sched = &sched;
    require(sched.attach(&loop, loop_turn_cb, &st), "attach succeeds");
    require(!sched.attach(&loop, loop_turn_cb, &st), "double attach rejected");

    sched.clear_queues();
    require(sched.pending_calls() == 0 && sched.pending_results() == 0 &&
                sched.pending_controls() == 0 && !sched.has_pending_work(),
            "clear_queues drains call/result/control queues and reschedule flag");
    // Idle run_turn does not invoke callback.
    sched.run_turn();
    require(st.turns == 0, "idle run_turn skips callback");

    // Re-enqueue and verify scheduler still functions cleanly after clear_queues().
    sched.enqueue_call(0, 42);
    sched.run_turn();
    require(st.turns == 1 && st.dispatched.size() == 1 && st.dispatched[0] == 42,
            "scheduler operational after clear_queues()");

    sched.detach();
    sched.detach(); // idempotent second detach
    for (int i = 0; i < 5; ++i) {
        uv_run(&loop, UV_RUN_NOWAIT);
    }
    require(uv_loop_close(&loop) == 0, "uv_loop_close clean after edge cases");
}

} // namespace

int main() {
    test_quota_ledger_calls_and_three_tiers();
    test_quota_ledger_streams_handles_frames_bytes_and_overflow();
    test_quota_ledger_incremental_bytes();
    test_scheduler_round_robin_and_cancel();
    test_scheduler_immediate_libuv_wake_and_turn_budget();
    test_disposal_deadline_state_controllable_clock();
    test_scheduler_shared_control_budget_multiturn_fairness();
    test_scheduler_expired_queued_calls_never_enter_provider();
    test_quota_messages_frame_tiers_clear_and_clamping();
    test_scheduler_edge_cases_and_clear_queues();
    std::cout << "test-binding-rpc-v2-core: PASS (10 suites)" << std::endl;
    return 0;
}
