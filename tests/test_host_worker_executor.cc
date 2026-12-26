// WP-04 PR-06 (spec §8.1): the WorkerExecutor owns everything that talks
// to one workerlet_worker process — the workerlet_worker handle, the
// WorkerEventSource, the command queue, the event queue and the worker
// thread — and exposes only submit/cancel/grant, an event callback,
// health, inflight and stop/wait. workerlet_worker_destroy runs exclusively
// on the executor's reaper thread, exactly once.
//
// Pins the WorkerExecutor public contract:
//   - startup failure: a factory that rejects leaves no thread, no worker
//     and a stop_and_join() that is a safe no-op; a second start is
//     rejected;
//   - factory lifecycle: spawn/load/READY through the factory, a request
//     round-trip (begin → head/body/end with credit grants → inflight
//     returns to 0), the cancel path returns inflight to 0, and shutdown
//     exits the worker and reaps it;
//   - adopt: an already-READY worker (spawned/loaded through the C API
//     directly) can be handed over and serves a request;
//   - exactly-once destroy: after the exit path reaps the worker,
//     worker() is null and repeated stop_and_join() is a no-op.

#include "host/worker_executor.h"

#include "workerlet/runtime.h"
#include "host/binding_compile.h"
#include "common/protocol.h"
#include "common/win32_compat.h"

#ifndef _WIN32
#include <signal.h>
#endif

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/read_until.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/streambuf.hpp>
#include <boost/asio/write.hpp>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <functional>
#include <iostream>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace {

using workerlet::host::Command;
using workerlet::host::CommandType;
using workerlet::host::WorkerEvent;
using workerlet::host::WorkerExecutor;
using workerlet::host::decode_worker_log_event;

[[noreturn]] void fail(const std::string& message) {
    std::cerr << "FAIL " << message << std::endl;
    std::exit(1);
}

void require(bool condition, const std::string& message) {
    if (!condition) {
        fail(message);
    }
}

const char* kBundle = "export default { async fetch(request) {"
                      " return new Response('hello-executor'); } };\n";

void append_string16(std::vector<std::uint8_t>* output, const std::string& value) {
    workerlet::protocol::append_u16(output, static_cast<std::uint16_t>(value.size()));
    output->insert(output->end(), value.begin(), value.end());
}

void append_string32(std::vector<std::uint8_t>* output, const std::string& value) {
    workerlet::protocol::append_u32(output, static_cast<std::uint32_t>(value.size()));
    output->insert(output->end(), value.begin(), value.end());
}

workerlet_event binding_log_event(const std::vector<std::uint8_t>& payload,
                                  std::uint32_t flags = workerlet::protocol::kFlagBindingLog) {
    workerlet_event event = {};
    event.struct_size = sizeof(event);
    event.type = WORKERLET_EVENT_LOG;
    event.flags = flags;
    event.request_id = 108;
    event.payload.data = payload.empty() ? nullptr : payload.data();
    event.payload.size = payload.size();
    return event;
}

void test_binding_log_decoder() {
    std::vector<std::uint8_t> payload;
    append_string16(&payload, "mongo");
    append_string16(&payload, "warn");
    append_string32(&payload, "visible");
    append_string32(&payload, "{\"password\":\"[REDACTED]\",\"safe\":\"yes\"}");
    WorkerEvent decoded;
    std::string error;
    require(decode_worker_log_event(binding_log_event(payload), &decoded, &error),
            "valid Binding log rejected: " + error);
    require(decoded.log_extra && decoded.log_extra->binding_log &&
                decoded.log_extra->binding_id == "mongo" &&
                decoded.log_extra->log_level == "warn" && decoded.request_id == 108 &&
                decoded.text == "visible" &&
                decoded.log_extra->log_fields_json.find("[REDACTED]") != std::string::npos,
            "Binding log envelope decoded incorrectly");

    const std::vector<std::uint8_t> empty;
    require(!decode_worker_log_event(binding_log_event(empty), &decoded, &error),
            "empty Binding log envelope accepted");
    require(!decode_worker_log_event(binding_log_event(payload, 0x80000000U), &decoded, &error),
            "unknown LOG flag accepted");

    std::vector<std::uint8_t> duplicate_fields;
    append_string16(&duplicate_fields, "mongo");
    append_string16(&duplicate_fields, "warn");
    append_string32(&duplicate_fields, "visible");
    append_string32(&duplicate_fields, "{\"x\":1,\"x\":2}");
    require(!decode_worker_log_event(binding_log_event(duplicate_fields), &decoded, &error),
            "duplicate Binding log field accepted");

    workerlet_event ordinary = {};
    ordinary.struct_size = sizeof(ordinary);
    ordinary.type = WORKERLET_EVENT_LOG;
    require(decode_worker_log_event(ordinary, &decoded, &error) &&
                (!decoded.log_extra || !decoded.log_extra->binding_log) && decoded.text.empty(),
            "empty ordinary log did not decode safely");
    std::cout << "PASS: strict Binding log decoder" << std::endl;
}

// Wakes the waiting test thread whenever the executor queues a new event
// batch (the notifier runs on the worker thread).
class EventHarness {
  public:
    explicit EventHarness(WorkerExecutor& executor) {
        executor.set_event_notifier([this] {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                signaled_ = true;
            }
            cv_.notify_all();
        });
    }

    // Drains the executor's event queue into `events` and returns when
    // `done` is satisfied; fails the test on a 15s deadline.
    void observe(WorkerExecutor& executor, std::vector<WorkerEvent>& events,
                 const std::function<bool(const std::vector<WorkerEvent>&)>& done) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        for (;;) {
            std::deque<WorkerEvent> batch = executor.drain_events();
            while (!batch.empty()) {
                events.push_back(std::move(batch.front()));
                batch.pop_front();
            }
            if (done(events)) {
                return;
            }
            std::unique_lock<std::mutex> lock(mutex_);
            if (signaled_) {
                // The notifier fired after the drain above: events are
                // queued, loop again to pick them up.
                signaled_ = false;
                continue;
            }
            if (!cv_.wait_until(lock, deadline, [this] { return signaled_; })) {
                fail("event deadline expired");
            }
            signaled_ = false;
        }
    }

  private:
    std::mutex mutex_;
    std::condition_variable cv_;
    bool signaled_ = false;
};

bool has_response_head_for(const std::vector<WorkerEvent>& events, std::uint64_t request_id) {
    for (const WorkerEvent& event : events) {
        if (event.type == WorkerEvent::Type::kResponseHead && event.request_id == request_id) {
            return true;
        }
    }
    return false;
}

bool has_fixed_response_head_for(const std::vector<WorkerEvent>& events, std::uint64_t request_id,
                                 std::uint32_t body_size) {
    for (const WorkerEvent& event : events) {
        if (event.type == WorkerEvent::Type::kResponseHead && event.request_id == request_id &&
            event.fixed_body && event.fixed_body_size == body_size) {
            return true;
        }
    }
    return false;
}

// Submits a bodyless begin request and observes the round trip, granting
// response credit for every body frame exactly once. Returns when
// RESPONSE_END for `request_id` has arrived (or fails the test).
void begin_and_observe(WorkerExecutor& executor, EventHarness& harness, std::uint64_t request_id,
                       std::vector<WorkerEvent>& events) {
    Command begin;
    begin.type = CommandType::kBeginRequest;
    begin.request_id = request_id;
    begin.method = "GET";
    begin.url = "https://executor.invalid/hello";
    begin.end_request = true; // bodyless fusion: begin + end in one frame
    executor.submit(std::move(begin));
    std::set<std::uint64_t> granted;
    harness.observe(executor, events, [&](const std::vector<WorkerEvent>& all) {
        for (const WorkerEvent& event : all) {
            if (event.type == WorkerEvent::Type::kResponseBody &&
                granted.insert(event.request_id).second) {
                Command grant;
                grant.type = CommandType::kGrantResponseCredit;
                grant.request_id = event.request_id;
                grant.credit = static_cast<std::uint32_t>(event.body.size());
                executor.submit(std::move(grant));
            }
        }
        for (const WorkerEvent& event : all) {
            if (event.type == WorkerEvent::Type::kResponseEnd && event.request_id == request_id) {
                return true;
            }
        }
        return false;
    });
}

void test_startup_failure() {
    WorkerExecutor executor;
    std::string error;
    bool factory_called = false;
    WorkerExecutor::WorkerFactory factory = [&factory_called](workerlet_worker** out,
                                                              std::string* factory_error) -> bool {
        (void)out;
        factory_called = true;
        *factory_error = "injected spawn failure";
        return false;
    };
    require(!executor.start(factory, &error), "start must fail when the factory rejects");
    require(factory_called, "factory must run");
    require(!executor.available(), "no available worker after failed start");
    require(executor.inflight() == 0, "inflight 0 after failed start");
    // No thread was ever started: stop_and_join is a safe no-op and a
    // second start is rejected instead of double-owning a worker.
    executor.stop_and_join();
    require(!executor.start(factory, &error), "second start must fail");
    require(!executor.exit_status().observed && !executor.exit_status().clean(),
            "failed factory must not invent a successful Worker exit");
    require(!executor.adopt(nullptr, &error), "adopt(nullptr) must fail");
    std::cout << "PASS: startup failure leaves nothing behind" << std::endl;
}

WorkerExecutor::WorkerFactory hello_factory(const std::string& worker_path,
                                            std::uint32_t initial_stream_window = 0,
                                            bool metrics_enabled = false) {
    const std::string bundle(kBundle);
    return [worker_path, initial_stream_window, metrics_enabled,
            bundle](workerlet_worker** out, std::string* factory_error) -> bool {
        workerlet_worker_config config;
        workerlet_worker_config_init(&config);
        config.worker_path = worker_path.c_str();
        config.request_timeout_ms = 2000;
        config.initial_stream_window = initial_stream_window;
        workerlet_worker* worker = nullptr;
        if (workerlet_worker_spawn_ex(&config, NULL, &worker) != WORKERLET_OK) {
            *factory_error = "worker spawn failed";
            return false;
        }
        if (metrics_enabled)
            workerlet::client_ipc_metrics_enable(worker, true);
        if (workerlet_worker_load_bundle(worker,
                                         reinterpret_cast<const std::uint8_t*>(bundle.data()),
                                         bundle.size()) != WORKERLET_OK) {
            workerlet_worker_destroy(worker); // the factory cleans its own
            *factory_error = "bundle load failed";
            return false;
        }
        if (workerlet_worker_flush(worker) != WORKERLET_OK) {
            workerlet_worker_destroy(worker);
            *factory_error = "bundle flush failed";
            return false;
        }
        *out = worker;
        return true;
    };
}

WorkerExecutor::WorkerFactory bundle_factory(const std::string& worker_path, std::string bundle) {
    return [worker_path, bundle = std::move(bundle)](workerlet_worker** out,
                                                     std::string* factory_error) -> bool {
        workerlet_worker_config config;
        workerlet_worker_config_init(&config);
        config.worker_path = worker_path.c_str();
        config.request_timeout_ms = 2000;
        workerlet_worker* worker = nullptr;
        if (workerlet_worker_spawn_ex(&config, NULL, &worker) != WORKERLET_OK) {
            *factory_error = "worker spawn failed";
            return false;
        }
        if (workerlet_worker_load_bundle(worker,
                                         reinterpret_cast<const std::uint8_t*>(bundle.data()),
                                         bundle.size()) != WORKERLET_OK ||
            workerlet_worker_flush(worker) != WORKERLET_OK) {
            workerlet_worker_destroy(worker);
            *factory_error = "bundle startup failed";
            return false;
        }
        *out = worker;
        return true;
    };
}

void test_log_identity_is_host_owned(const std::string& worker_path) {
    WorkerExecutor executor;
    executor.set_log_identity("orders", "sha256:generation");
    EventHarness harness(executor);
    std::string error;
    require(executor.start(bundle_factory(worker_path, "console.log('identity-log');"
                                                       "export default { fetch() {"
                                                       " return new Response('ok'); } };\n"),
                           &error),
            "log identity worker start: " + error);
    std::vector<WorkerEvent> events;
    harness.observe(executor, events, [](const std::vector<WorkerEvent>& observed) {
        for (const WorkerEvent& event : observed) {
            if (event.type == WorkerEvent::Type::kLog &&
                event.text.find("identity-log") != std::string::npos) {
                return true;
            }
        }
        return false;
    });
    bool verified = false;
    for (const WorkerEvent& event : events) {
        if (event.type == WorkerEvent::Type::kLog &&
            event.text.find("identity-log") != std::string::npos) {
            verified = event.log_extra != nullptr && event.log_extra->application_id == "orders" &&
                       event.log_extra->generation_digest == "sha256:generation";
        }
    }
    require(verified, "worker-controlled LOG lost Host-owned identity");
    executor.stop_and_join();
    std::cout << "PASS: LOG identity is attached by the Host" << std::endl;
}

void test_factory_ready_proof_is_not_compatibility_only(const std::string& worker_path) {
    WorkerExecutor::WorkerFactory factory = hello_factory(worker_path);
    factory.expected_ready.extended = true;
    factory.expected_ready.applied_feature_bits = WORKERLET_SANDBOX_FEATURE_RLIMITS;
    factory.expected_ready.sandbox_profile_digest = "sha256:" + std::string(64, 'a');

    WorkerExecutor executor;
    std::string error;
    require(!executor.start(factory, &error),
            "compatibility-only READY was accepted for a Binding factory");
    require(error.find("sandbox proof") != std::string::npos,
            "Binding READY rejection lost its proof diagnostic: " + error);
    require(!executor.available(), "proof-mismatched replacement became available");
    std::cout << "PASS: factory pins the complete READY proof" << std::endl;
}

void test_factory_lifecycle(const std::string& worker_path) {
    WorkerExecutor executor;
    executor.set_metrics_enabled(true);
    EventHarness harness(executor);
    std::string error;
    require(executor.start(hello_factory(worker_path), &error), "start: " + error);
    require(executor.available(), "executor must be available after start");
    require(executor.inflight() == 0, "inflight starts at 0");

    // Request lifecycle: begin → head/body/end → inflight back to 0.
    std::vector<WorkerEvent> events;
    begin_and_observe(executor, harness, 7, events);
    require(has_response_head_for(events, 7), "missing RESPONSE_HEAD for request 7");
    require(has_fixed_response_head_for(events, 7, 14),
            "non-streamed response missing exact fixed-body metadata");
    require(executor.inflight() == 0, "inflight 0 after response end");

    // Owner acknowledgement of a Runtime-terminal response is local queue
    // retirement, not another command/wake or a redundant Runtime cancel.
    const auto submitted_before_retire =
        executor.metrics().commands_submitted.load(std::memory_order_relaxed);
    const auto batches_before_retire =
        executor.metrics().command_batches.load(std::memory_order_relaxed);
    executor.retire_terminal_request(7);
    require(executor.metrics().commands_submitted.load(std::memory_order_relaxed) ==
                submitted_before_retire,
            "terminal retirement submitted a command");
    require(executor.metrics().command_batches.load(std::memory_order_relaxed) ==
                batches_before_retire,
            "terminal retirement emitted a wake");

    // The next request proves that an old response-credit command, whether
    // still shared or already swapped locally, cannot poison the worker.
    events.clear();
    begin_and_observe(executor, harness, 9, events);
    require(has_response_head_for(events, 9), "worker unavailable after terminal retirement");
    executor.retire_terminal_request(9);

    // Cancel path: a begun request returns to inflight 0 at mark_canceled
    // (the host no longer counts it), and the cancel frame reaches the
    // worker.
    Command begin;
    begin.type = CommandType::kBeginRequest;
    begin.request_id = 8;
    begin.method = "GET";
    begin.url = "https://executor.invalid/hello";
    begin.end_request = true;
    executor.submit(std::move(begin));
    require(executor.inflight() == 1, "inflight 1 after begin");
    executor.mark_canceled(8);
    require(executor.inflight() == 0, "inflight 0 after mark_canceled");
    Command cancel;
    cancel.type = CommandType::kCancel;
    cancel.request_id = 8;
    executor.submit(std::move(cancel));

    // Shutdown: the worker exits and the reaper destroys it exactly once.
    executor.request_shutdown();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (!executor.exited()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            fail("worker did not exit after request_shutdown");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    require(!executor.available(), "not available after exit");
    require(executor.worker() == nullptr, "worker reaped exactly once");
    executor.stop_and_join();
    executor.stop_and_join(); // idempotent: no second destroy
    require(executor.exit_status().clean(),
            "factory lifecycle did not observe actual Worker exit zero");
    std::cout << "PASS: factory lifecycle + exactly-once reap" << std::endl;
}

void test_batched_terminal_retirement_and_stale_command_purge(const std::string& worker_path) {
    // 0) Direct observable multi-ID retirement (before worker thread drains
    // commands or emits RESPONSE_END): submit 3 distinct requests, retire 2
    // distinct IDs (with a duplicate) in one batch, and observe inflight/claims
    // drop strictly from 3 to 1.
    {
        WorkerExecutor unstarted;
        for (std::uint64_t id : {std::uint64_t{11}, std::uint64_t{12}, std::uint64_t{13}}) {
            Command begin;
            begin.type = CommandType::kBeginRequest;
            begin.request_id = id;
            begin.method = "GET";
            begin.url = "https://executor.invalid/queued";
            begin.end_request = true;
            require(unstarted.submit(std::move(begin)), "unstarted queued begin failed");
        }
        require(unstarted.inflight() == 3 && unstarted.active_http_requests() == 3,
                "unstarted executor must track 3 inflight requests before retire");
        const std::uint64_t retire_two[] = {11, 12, 11};
        unstarted.retire_terminal_requests(retire_two);
        require(unstarted.inflight() == 1 && unstarted.active_http_requests() == 1,
                "batched retire_terminal_requests must reduce inflight/claims from 3 to 1");
    }

    WorkerExecutor executor;
    executor.set_metrics_enabled(true);
    EventHarness harness(executor);
    std::string error;
    require(executor.start(hello_factory(worker_path), &error),
            "batched retire worker start: " + error);

    // 1) Empty span is a no-op with zero command submissions or wakes.
    const auto submitted_base =
        executor.metrics().commands_submitted.load(std::memory_order_relaxed);
    const auto batches_base = executor.metrics().command_batches.load(std::memory_order_relaxed);
    executor.retire_terminal_requests({});
    require(executor.metrics().commands_submitted.load(std::memory_order_relaxed) == submitted_base,
            "empty retire_terminal_requests must not submit commands");
    require(executor.metrics().command_batches.load(std::memory_order_relaxed) == batches_base,
            "empty retire_terminal_requests must not wake worker");

    // 2) Submit a concurrent burst (IDs 101..104), wait for all 4 to finish,
    // and retire them in one batched call (including a duplicate ID for idempotency).
    for (std::uint64_t id = 101; id <= 104; ++id) {
        Command begin;
        begin.type = CommandType::kBeginRequest;
        begin.request_id = id;
        begin.method = "GET";
        begin.url = "https://executor.invalid/hello";
        begin.end_request = true;
        require(executor.submit(std::move(begin)), "burst begin failed");
    }
    std::vector<WorkerEvent> events;
    harness.observe(executor, events, [](const std::vector<WorkerEvent>& observed) {
        int ends = 0;
        for (const WorkerEvent& ev : observed) {
            if (ev.type == WorkerEvent::Type::kResponseEnd && ev.request_id >= 101 &&
                ev.request_id <= 104) {
                ++ends;
            }
        }
        return ends == 4;
    });
    require(executor.inflight() == 0 && executor.active_http_requests() == 0,
            "inflight/claims must be 0 after burst completion");
    const auto submitted_before_batch =
        executor.metrics().commands_submitted.load(std::memory_order_relaxed);
    const auto batches_before_batch =
        executor.metrics().command_batches.load(std::memory_order_relaxed);
    const std::uint64_t batch_ids[] = {101, 102, 103, 104, 101};
    executor.retire_terminal_requests(batch_ids);
    require(executor.inflight() == 0 && executor.active_http_requests() == 0,
            "duplicate ID in batched retire must not underflow counters");
    require(executor.metrics().commands_submitted.load(std::memory_order_relaxed) ==
                submitted_before_batch,
            "batched terminal retirement must not submit a command");
    require(executor.metrics().command_batches.load(std::memory_order_relaxed) ==
                batches_before_batch,
            "batched terminal retirement must not emit a wake");

    // 3) Mixed stale commands + live request: complete 201 and 202, queue
    // stale grants for 201/202 alongside a live begin for 203, then batch-retire
    // {201, 202}. Stale grants must be dropped/purged without killing the
    // worker, and live request 203 must complete cleanly.
    events.clear();
    begin_and_observe(executor, harness, 201, events);
    events.clear();
    begin_and_observe(executor, harness, 202, events);
    for (std::uint64_t stale_id : {std::uint64_t{201}, std::uint64_t{202}}) {
        Command stale_grant;
        stale_grant.type = CommandType::kGrantResponseCredit;
        stale_grant.request_id = stale_id;
        stale_grant.credit = 1024;
        require(executor.submit(std::move(stale_grant)), "stale grant submit failed");
    }
    Command live_begin;
    live_begin.type = CommandType::kBeginRequest;
    live_begin.request_id = 203;
    live_begin.method = "GET";
    live_begin.url = "https://executor.invalid/hello";
    live_begin.end_request = true;
    require(executor.submit(std::move(live_begin)), "live request 203 submit failed");
    const std::uint64_t stale_batch[] = {201, 202};
    executor.retire_terminal_requests(stale_batch);

    events.clear();
    harness.observe(executor, events, [](const std::vector<WorkerEvent>& observed) {
        for (const WorkerEvent& ev : observed) {
            if (ev.type == WorkerEvent::Type::kResponseEnd && ev.request_id == 203) {
                return true;
            }
        }
        return false;
    });
    require(has_response_head_for(events, 203),
            "live request 203 must succeed after batched stale retirement");
    executor.retire_terminal_request(203);

    // 4) Follow-up request exercises the worker thread's next-iteration
    // retire_pending_ tombstone cleanup under the main command-swap lock.
    events.clear();
    begin_and_observe(executor, harness, 204, events);
    require(has_response_head_for(events, 204), "follow-up request 204 failed after cleanup");
    executor.retire_terminal_request(204);
    require(executor.is_idle(), "executor must be idle after batched retirements");

    executor.stop_and_join();
    std::cout << "PASS: batched terminal retirement and stale command purge" << std::endl;
}

void test_backpressure_requeue_drops_retired_tail_and_preserves_order(
    const std::string& worker_path) {
    // Explicit loopback TCP gate held by the test thread so /hold remains
    // inflight deterministically until BOTH backpressure re-queues have been
    // observed, with zero dependence on JS timers or thread scheduling speed.
    boost::asio::io_context gate_io;
    boost::asio::ip::tcp::acceptor gate_acceptor(
        gate_io, boost::asio::ip::tcp::endpoint(boost::asio::ip::make_address_v4("127.0.0.1"), 0));
    const std::uint16_t gate_port = gate_acceptor.local_endpoint().port();

    // Spawn a worker with max_inflight_requests == 1 so a second concurrent
    // kBeginRequest deterministically triggers WORKERLET_WOULD_BLOCK.
    auto single_slot_factory = [worker_path, gate_port](workerlet_worker** out,
                                                        std::string* factory_error) -> bool {
        const std::string bundle = "export default {\n"
                                   "  async fetch(request) {\n"
                                   "    const url = new URL(request.url);\n"
                                   "    if (url.pathname === '/hold') {\n"
                                   "      const r = await fetch('http://127.0.0.1:" +
                                   std::to_string(gate_port) +
                                   "/gate');\n"
                                   "      return new Response('held:' + await r.text());\n"
                                   "    }\n"
                                   "    return new Response('ok:' + url.pathname);\n"
                                   "  },\n"
                                   "};\n";
        workerlet_egress_rule allow_gate;
        workerlet_egress_rule_init(&allow_gate);
        allow_gate.action = WORKERLET_EGRESS_ALLOW;
        allow_gate.target = "127.0.0.1";
        allow_gate.port_start = gate_port;
        allow_gate.port_end = gate_port;
        allow_gate.rule_id = 1;
        workerlet_egress_policy egress_policy;
        workerlet_egress_policy_init(&egress_policy);
        egress_policy.default_action = WORKERLET_EGRESS_DENY;
        egress_policy.rules = &allow_gate;
        egress_policy.rule_count = 1;

        workerlet_worker_config config;
        workerlet_worker_config_init(&config);
        config.worker_path = worker_path.c_str();
        config.request_timeout_ms = 5000;
        config.max_inflight_requests = 1;
        config.egress_policy = &egress_policy;
        workerlet_worker* worker = nullptr;
        if (workerlet_worker_spawn_ex(&config, NULL, &worker) != WORKERLET_OK) {
            *factory_error = "worker spawn failed";
            return false;
        }
        if (workerlet_worker_load_bundle(worker,
                                         reinterpret_cast<const std::uint8_t*>(bundle.data()),
                                         bundle.size()) != WORKERLET_OK ||
            workerlet_worker_flush(worker) != WORKERLET_OK) {
            workerlet_worker_destroy(worker);
            *factory_error = "bundle startup failed";
            return false;
        }
        *out = worker;
        return true;
    };

    WorkerExecutor executor;
    EventHarness harness(executor);
    std::string error;
    require(executor.start(single_slot_factory, &error),
            "backpressure requeue worker start: " + error);

    // 1) Complete request 1 without retiring it yet, so 1 is terminal on the
    // Runtime and its tombstone is active in canceled_.
    std::vector<WorkerEvent> events;
    begin_and_observe(executor, harness, 1, events);
    require(has_response_head_for(events, 1), "request 1 must complete");

    // 2) Fill the single inflight slot with request 2 (/hold blocks on our
    // loopback TCP gate until we explicitly write its HTTP response below).
    boost::asio::ip::tcp::socket gate_socket(gate_io);
    bool gate_accepted = false;
    boost::system::error_code accept_ec;
    gate_acceptor.async_accept(gate_socket, [&](const boost::system::error_code& ec) {
        accept_ec = ec;
        gate_accepted = !ec;
    });
    {
        Command hold;
        hold.type = CommandType::kBeginRequest;
        hold.request_id = 2;
        hold.method = "GET";
        hold.url = "https://executor.invalid/hold";
        hold.end_request = true;
        require(executor.submit(std::move(hold)), "hold request 2 submit failed");
    }
    gate_io.run_for(std::chrono::seconds(5));
    require(gate_accepted, "worker /hold did not connect to loopback gate: " + accept_ec.message());
    {
        boost::asio::streambuf req_buf;
        boost::system::error_code read_ec;
        boost::asio::read_until(gate_socket, req_buf, "\r\n\r\n", read_ec);
        require(!read_ec, "failed reading /hold gate request head: " + read_ec.message());
    }

    executor.set_metrics_enabled(true);
    // The only valid grant in this observation window targets the blocked /hold request.
    // Its distinct byte count also detects swapping it with the retired grant.
    Command live_grant;
    live_grant.type = CommandType::kGrantResponseCredit;
    live_grant.request_id = 2;
    live_grant.credit = 17;
    require(executor.submit(std::move(live_grant)), "live grant submit failed");

    // 3) Deterministically stage [req3, stale_grant(1), req4] inside the SAME
    // local_commands_ batch when req3 hits WORKERLET_WOULD_BLOCK, and call
    // retire_terminal_requests({1}) right before retry_lock re-queues the batch.
    std::atomic<int> requeue_hits{0};
    std::atomic<bool> second_retire_done{false};
    executor.set_before_retry_requeue_hook_for_test([&] {
        const int hit = requeue_hits.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (hit == 1) {
            // commands_ is empty right now, so submitting stale_grant(1) also
            // wakes source_ for an immediate second pass where
            // local_commands_ holds [req3, stale_grant(1), req4] together.
            Command stale_grant;
            stale_grant.type = CommandType::kGrantResponseCredit;
            stale_grant.request_id = 1;
            stale_grant.credit = 1024;
            executor.submit(std::move(stale_grant));

            Command req4;
            req4.type = CommandType::kBeginRequest;
            req4.request_id = 4;
            req4.method = "GET";
            req4.url = "https://executor.invalid/fourth";
            req4.end_request = true;
            executor.submit(std::move(req4));
        } else if (hit == 2) {
            // Exact production race window: local_commands_ holds
            // [req3, stale_grant(1), req4]; req3 just hit WOULD_BLOCK and has
            // not re-queued yet. Retire {1} now so retire_pending_ is populated
            // before retry_lock runs. retry_lock MUST filter out stale_grant(1)
            // so the next iteration's tombstone cleanup cannot expose it.
            const std::uint64_t retired[] = {1};
            executor.retire_terminal_requests(retired);
            second_retire_done.store(true, std::memory_order_release);
        }
    });

    // Trigger WOULD_BLOCK #1 with req3; the wake byte emitted inside hit==1
    // immediately triggers WOULD_BLOCK #2 with [req3, stale_grant(1), req4].
    {
        Command req3;
        req3.type = CommandType::kBeginRequest;
        req3.request_id = 3;
        req3.method = "GET";
        req3.url = "https://executor.invalid/third";
        req3.end_request = true;
        require(executor.submit(std::move(req3)), "request 3 submit failed");
    }
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!second_retire_done.load(std::memory_order_acquire)) {
            if (std::chrono::steady_clock::now() >= deadline) {
                fail("timed out waiting for second backpressure hook retirement");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    executor.set_before_retry_requeue_hook_for_test({});

    // Release /hold only AFTER the second pre-requeue hook's
    // retire_terminal_requests({1}) call has returned (the worker thread then
    // finishes its atomic retry_lock re-queue before reading /hold's response).
    {
        static constexpr char kGateResp[] =
            "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
        boost::system::error_code write_ec;
        boost::asio::write(gate_socket, boost::asio::buffer(kGateResp, sizeof(kGateResp) - 1),
                           write_ec);
        require(!write_ec, "failed releasing /hold gate: " + write_ec.message());
        boost::system::error_code close_ec;
        gate_socket.shutdown(boost::asio::ip::tcp::socket::shutdown_both, close_ec);
        gate_socket.close(close_ec);
        gate_acceptor.close(close_ec);
    }

    // Wait for requests 2, 3, and 4 to complete. With max_inflight_requests==1,
    // request 3 MUST start and finish strictly before request 4, and the worker
    // MUST NOT exit or report a protocol failure from stale_grant(1).
    events.clear();
    harness.observe(executor, events, [](const std::vector<WorkerEvent>& observed) {
        bool end2 = false, end3 = false, end4 = false;
        for (const WorkerEvent& ev : observed) {
            if (ev.type == WorkerEvent::Type::kExit ||
                ev.type == WorkerEvent::Type::kRequestFailure ||
                ev.type == WorkerEvent::Type::kError) {
                return true;
            }
            if (ev.type == WorkerEvent::Type::kResponseEnd) {
                if (ev.request_id == 2)
                    end2 = true;
                if (ev.request_id == 3)
                    end3 = true;
                if (ev.request_id == 4)
                    end4 = true;
            }
        }
        return end2 && end3 && end4;
    });

    std::vector<std::uint64_t> completion_order;
    std::string body3, body4;
    for (const WorkerEvent& ev : events) {
        require(ev.type != WorkerEvent::Type::kExit &&
                    ev.type != WorkerEvent::Type::kRequestFailure &&
                    ev.type != WorkerEvent::Type::kError,
                "stale retired grant poisoned worker across backpressure requeue");
        if (ev.type == WorkerEvent::Type::kResponseBody) {
            if (ev.request_id == 3)
                body3.append(reinterpret_cast<const char*>(ev.body.data()), ev.body.size());
            if (ev.request_id == 4)
                body4.append(reinterpret_cast<const char*>(ev.body.data()), ev.body.size());
        }
        if (ev.type == WorkerEvent::Type::kResponseEnd) {
            completion_order.push_back(ev.request_id);
        }
    }
    const std::vector<std::uint64_t> expected_order = {2, 3, 4};
    require(completion_order == expected_order, "surviving backpressured requests lost FIFO order");
    require(body3 == "ok:/third" && body4 == "ok:/fourth",
            "surviving backpressured requests returned wrong payloads");
    require(executor.metrics().grant_commands.load() == 1 &&
                executor.metrics().credit_bytes_granted.load() == 17,
            "only the live 17-byte grant should reach the Runtime call site");
    const std::uint64_t final_retire[] = {2, 3, 4};
    executor.retire_terminal_requests(final_retire);
    require(executor.is_idle(), "executor must be idle after backpressure test");

    executor.stop_and_join();
    std::cout << "PASS: backpressure requeue drops retired tail and preserves order" << std::endl;
}

void test_fixed_response_requires_credit(const std::string& worker_path) {
    WorkerExecutor executor;
    EventHarness harness(executor);
    std::string error;
    require(executor.start(hello_factory(worker_path, 8), &error), "low-window start: " + error);

    std::vector<WorkerEvent> events;
    begin_and_observe(executor, harness, 10, events);
    require(has_response_head_for(events, 10), "low-window response missing head");
    require(!has_fixed_response_head_for(events, 10, 14),
            "fixed response exceeded available response credit");
    require(executor.inflight() == 0, "low-window response did not drain through ordinary credit");

    executor.stop_and_join();
    std::cout << "PASS: fixed response falls back below body credit" << std::endl;
}

void test_adopt_ready(const std::string& worker_path) {
    // Spawn + load + wait for READY through the C API directly, then hand
    // the live worker to a fresh executor (the §8.1 adopted-worker path).
    workerlet_worker_config config;
    workerlet_worker_config_init(&config);
    config.worker_path = worker_path.c_str();
    config.request_timeout_ms = 2000;
    workerlet_worker* worker = nullptr;
    require(workerlet_worker_spawn_ex(&config, NULL, &worker) == WORKERLET_OK, "spawn");
    require(workerlet_worker_load_bundle(worker, reinterpret_cast<const std::uint8_t*>(kBundle),
                                         std::char_traits<char>::length(kBundle)) == WORKERLET_OK,
            "load");
    require(workerlet_worker_flush(worker) == WORKERLET_OK, "flush");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    for (;;) {
        const workerlet_result flush = workerlet_worker_flush(worker);
        require(flush == WORKERLET_OK || flush == WORKERLET_WOULD_BLOCK,
                "flush while waiting for READY");
        workerlet_event event = {};
        event.struct_size = sizeof(event);
        const workerlet_result result = workerlet_worker_next_event(worker, &event);
        if (result == WORKERLET_OK && event.type == WORKERLET_EVENT_READY) {
            break;
        }
        if (result == WORKERLET_OK &&
            (event.type == WORKERLET_EVENT_ERROR || event.type == WORKERLET_EVENT_EXIT)) {
            fail("startup event before READY");
        }
        if (result != WORKERLET_OK && result != WORKERLET_WOULD_BLOCK) {
            fail("next event while waiting for READY");
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            fail("READY deadline expired");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    WorkerExecutor executor;
    EventHarness harness(executor);
    std::string error;
    const auto adopted_pid = workerlet_worker_pid(worker);
    require(executor.adopt(worker, &error), "adopt: " + error);
    require(executor.process_id() == adopted_pid && adopted_pid > 0,
            "cached adopted process identity");
    require(executor.available(), "available after adopt");

    std::vector<WorkerEvent> events;
    begin_and_observe(executor, harness, 9, events);
    require(has_response_head_for(events, 9), "missing RESPONSE_HEAD for request 9");
    require(executor.inflight() == 0, "inflight 0 after adopted lifecycle");

    executor.stop_and_join(); // blocks until the worker thread reaped it
    require(executor.exited(), "exited after stop_and_join");
    require(executor.worker() == nullptr, "adopted worker reaped");
    require(executor.process_id() == adopted_pid, "cached adopted identity survives reaping");
    std::cout << "PASS: adopted READY worker lifecycle" << std::endl;
}

void require_zero_metrics(const workerlet::ClientIpcMetrics& metrics) {
#define REQUIRE_ZERO(field) require(metrics.field.load() == 0, "unexpected remaining " #field)
    REQUIRE_ZERO(queued_frames);
    REQUIRE_ZERO(queued_wire_bytes);
    REQUIRE_ZERO(queue_would_block);
    REQUIRE_ZERO(flush_calls);
    REQUIRE_ZERO(socket_write_calls);
    REQUIRE_ZERO(socket_write_bytes);
    REQUIRE_ZERO(socket_write_eagain);
    REQUIRE_ZERO(next_event_calls);
    REQUIRE_ZERO(parsed_frames);
    REQUIRE_ZERO(parser_payload_copied_bytes);
    REQUIRE_ZERO(socket_read_calls);
    REQUIRE_ZERO(socket_read_bytes);
    REQUIRE_ZERO(socket_read_eagain);
    REQUIRE_ZERO(queued_bytes_high_water);
#undef REQUIRE_ZERO
}

void test_metrics_disabled_and_failed(const std::string& worker_path) {
    WorkerExecutor failed;
    failed.set_metrics_enabled(true);
    std::string error;
    require(!failed.start([](workerlet_worker**, std::string*) { return false; }, &error),
            "factory failure");
    workerlet::ClientIpcMetrics absent;
    require(!failed.snapshot_client_metrics(&absent), "failed factory has no client counters");
    failed.stop_and_join();
    require(!failed.snapshot_client_metrics(&absent), "failed factory invents no final counters");
    require_zero_metrics(absent);

    WorkerExecutor disabled;
    EventHarness harness(disabled);
    require(disabled.start(hello_factory(worker_path), &error),
            "disabled metrics worker: " + error);
    workerlet::ClientIpcMetrics snapshot;
    require(!disabled.snapshot_client_metrics(&snapshot), "disabled client metrics stay disabled");
    disabled.stop_and_join();
    require(disabled.exit_status().clean(), "disabled metrics worker actual exit zero");
    require(!disabled.snapshot_client_metrics(&snapshot), "disabled final metrics stay absent");
    require_zero_metrics(snapshot);
    std::cout << "PASS: disabled and failed-start metrics remain absent" << std::endl;
}

void test_metrics_retirement(const std::string& worker_path, bool adopted = false) {
    WorkerExecutor executor;
    executor.set_metrics_enabled(true);
    EventHarness harness(executor);
    std::string error;
    if (!adopted) {
        require(executor.start(hello_factory(worker_path, 0, true), &error),
                "metrics worker: " + error);
    } else {
        workerlet_worker* prepared = nullptr;
        const auto factory = hello_factory(worker_path, 0, true);
        require(factory(&prepared, &error), "prepare metrics adoption: " + error);
        bool ready = false;
        {
            workerlet::host::WorkerEventSource source;
            source.set_worker(prepared);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (std::chrono::steady_clock::now() < deadline) {
                workerlet_event event = {};
                event.struct_size = sizeof(event);
                const auto result = workerlet_worker_next_event(prepared, &event);
                if (result == WORKERLET_OK) {
                    if (event.type == WORKERLET_EVENT_READY) {
                        ready = true;
                        break;
                    }
                    if (event.type == WORKERLET_EVENT_EXIT || event.type == WORKERLET_EVENT_ERROR)
                        break;
                } else if (result != WORKERLET_WOULD_BLOCK || !source.wait(deadline)) {
                    break;
                }
            }
        }
        if (!ready || !executor.adopt(prepared, &error)) {
            workerlet_worker_destroy(prepared);
            fail("metrics adoption READY/ownership: " + error);
        }
    }
    workerlet::ClientIpcMetrics startup;
    require(executor.snapshot_client_metrics(&startup), "live client metrics");
    require(startup.queued_frames.load() > 0 && startup.socket_write_bytes.load() > 0,
            "startup snapshot contains actual transport work");
    std::vector<WorkerEvent> events;
    begin_and_observe(executor, harness, 1001, events);
    require(has_response_head_for(events, 1001), "metrics request really served");
    executor.retire_terminal_request(1001);
    executor.stop_and_join();
    require(executor.exit_status().clean(), "metrics worker actual exit zero");
    require(executor.exited() && executor.worker() == nullptr, "metrics worker actually reaped");
    require(!executor.snapshot_client_metrics(nullptr),
            "null output must not consume final counters");
    workerlet::ClientIpcMetrics retired;
    const bool present = executor.snapshot_client_metrics(&retired);
    std::cout << "METRICS retirement mode=" << (adopted ? "adopted" : "factory")
              << " pid=" << executor.process_id()
              << " startup_frames=" << startup.queued_frames.load() << " present=" << present
              << " retired_frames=" << retired.queued_frames.load()
              << " retired_parsed=" << retired.parsed_frames.load() << std::endl;
    require(present, "retired IPC deltas must remain readable after actual reap");
    require(retired.queued_frames.load() >= 2 && retired.socket_write_bytes.load() > 0 &&
                retired.parsed_frames.load() > 0 && retired.socket_read_bytes.load() > 0,
            "request and shutdown counters survive actual reap");
    workerlet::ClientIpcMetrics repeated;
    require(executor.snapshot_client_metrics(&repeated),
            "a retained metrics bank remains readable");
    require_zero_metrics(repeated);
    executor.stop_and_join();
    require(executor.snapshot_client_metrics(&repeated), "repeated stop preserves drained bank");
    require_zero_metrics(repeated);
    require(!executor.snapshot_client_metrics(nullptr), "null metrics target is rejected");
    std::cout << "PASS: actual request/stop/reap retains final deltas exactly once" << std::endl;
}

void add_metrics(workerlet::ClientIpcMetrics& total, const workerlet::ClientIpcMetrics& interval) {
#define ADD_METRIC(field) total.field.fetch_add(interval.field.load())
    ADD_METRIC(queued_frames);
    ADD_METRIC(queued_wire_bytes);
    ADD_METRIC(queue_would_block);
    ADD_METRIC(flush_calls);
    ADD_METRIC(socket_write_calls);
    ADD_METRIC(socket_write_bytes);
    ADD_METRIC(socket_write_eagain);
    ADD_METRIC(next_event_calls);
    ADD_METRIC(parsed_frames);
    ADD_METRIC(parser_payload_copied_bytes);
    ADD_METRIC(socket_read_calls);
    ADD_METRIC(socket_read_bytes);
    ADD_METRIC(socket_read_eagain);
#undef ADD_METRIC
    const auto value = interval.queued_bytes_high_water.load();
    auto old = total.queued_bytes_high_water.load();
    while (old < value && !total.queued_bytes_high_water.compare_exchange_weak(old, value)) {
    }
}

void test_metrics_bank() {
    workerlet::ClientIpcMetrics bank, output;
    std::uint64_t index = 0;
    const std::uint64_t base = (UINT64_C(1) << 40) + 3;
#define SEED_METRIC(field) bank.field.store(base + ++index)
    SEED_METRIC(queued_frames);
    SEED_METRIC(queued_wire_bytes);
    SEED_METRIC(queue_would_block);
    SEED_METRIC(flush_calls);
    SEED_METRIC(socket_write_calls);
    SEED_METRIC(socket_write_bytes);
    SEED_METRIC(socket_write_eagain);
    SEED_METRIC(next_event_calls);
    SEED_METRIC(parsed_frames);
    SEED_METRIC(parser_payload_copied_bytes);
    SEED_METRIC(socket_read_calls);
    SEED_METRIC(socket_read_bytes);
    SEED_METRIC(socket_read_eagain);
#undef SEED_METRIC
    bank.queued_bytes_high_water.store(321);
    require(!workerlet::client_ipc_metrics_drain(&bank, nullptr), "null bank output rejected");
    require(!workerlet::client_ipc_metrics_drain(&bank, &bank),
            "bank alias rejected without consuming");
    require(workerlet::client_ipc_metrics_drain(&bank, &output), "transfer real atomic bank");
    index = 0;
#define CHECK_METRIC(field) require(output.field.load() == base + ++index, "bank transfer: " #field)
    CHECK_METRIC(queued_frames);
    CHECK_METRIC(queued_wire_bytes);
    CHECK_METRIC(queue_would_block);
    CHECK_METRIC(flush_calls);
    CHECK_METRIC(socket_write_calls);
    CHECK_METRIC(socket_write_bytes);
    CHECK_METRIC(socket_write_eagain);
    CHECK_METRIC(next_event_calls);
    CHECK_METRIC(parsed_frames);
    CHECK_METRIC(parser_payload_copied_bytes);
    CHECK_METRIC(socket_read_calls);
    CHECK_METRIC(socket_read_bytes);
    CHECK_METRIC(socket_read_eagain);
#undef CHECK_METRIC
    require(output.queued_bytes_high_water.load() == 321, "bank high-water transfer");
    require_zero_metrics(bank);
    require(workerlet::client_ipc_metrics_drain(&bank, &output), "read drained atomic bank");
    require_zero_metrics(output);
    output.queued_frames.store(71);
    require(!workerlet::client_ipc_metrics_drain(nullptr, &output), "null source rejected");
    require(output.queued_frames.load() == 71, "invalid source preserves caller output");
    std::cout << "PASS: all atomic bank counters transfer once without truncation" << std::endl;
}

void test_metrics_concurrent_retirement(const std::string& worker_path) {
    constexpr unsigned kReaders = 4;
    constexpr unsigned kRounds = 8;
    for (unsigned round = 0; round < kRounds; ++round) {
        WorkerExecutor executor;
        executor.set_metrics_enabled(true);
        std::string error;
        require(executor.start(hello_factory(worker_path, 0, true), &error),
                "concurrent metrics startup: " + error);
        workerlet::ClientIpcMetrics total;
        std::atomic<bool> done{false};
        std::atomic<unsigned> successful_reads{0};
        std::mutex ready_mutex;
        std::condition_variable ready_cv;
        unsigned ready = 0;
        std::vector<std::thread> readers;
        for (unsigned reader = 0; reader < kReaders; ++reader) {
            readers.emplace_back([&] {
                const auto sample = [&] {
                    workerlet::ClientIpcMetrics interval;
                    if (executor.snapshot_client_metrics(&interval)) {
                        add_metrics(total, interval);
                        successful_reads.fetch_add(1);
                    }
                };
                sample();
                {
                    std::lock_guard<std::mutex> lock(ready_mutex);
                    ++ready;
                }
                ready_cv.notify_one();
                while (!done.load()) {
                    sample();
                    std::this_thread::yield();
                }
            });
        }
        bool all_readers_started;
        {
            std::unique_lock<std::mutex> lock(ready_mutex);
            all_readers_started = ready_cv.wait_for(lock, std::chrono::seconds(15),
                                                    [&] { return ready == kReaders; });
        }
        executor.stop_and_join();
        done.store(true);
        for (auto& reader : readers)
            reader.join();
        workerlet::ClientIpcMetrics final;
        const bool final_present = executor.snapshot_client_metrics(&final);
        add_metrics(total, final);
        require(all_readers_started && successful_reads.load() >= kReaders,
                "every sampler actually ran");
        require(executor.exit_status().clean(), "concurrent metrics worker actual exit zero");
        require(executor.exited() && executor.worker() == nullptr && final_present,
                "concurrent metrics worker reaped and final bank retained");
        // The factory resets counters after HELLO, then queues one LOAD_BUNDLE;
        // this idle worker receives exactly one SHUTDOWN. Readers may split
        // these deltas differently but must neither duplicate nor lose them.
        require(total.queued_frames.load() == 2,
                "concurrent deltas preserve both actual queued frames");
        // READY is the one parsed frame for this idle worker. A clean
        // SHUTDOWN closes the stream; next_event constructs EXIT from EOF
        // without parsing an extra frame (client.cc read_size == 0 path).
        require(total.parsed_frames.load() == 1,
                "only READY is parsed; EOF supplies the EXIT event");
        require(total.socket_write_bytes.load() > 0 && total.socket_read_bytes.load() > 0 &&
                    total.queued_bytes_high_water.load() > 0,
                "concurrent samples contain real transport work");
        workerlet::ClientIpcMetrics empty;
        require(executor.snapshot_client_metrics(&empty), "drained concurrent bank");
        require_zero_metrics(empty);
        std::cout << "METRICS concurrency round=" << round << " pid=" << executor.process_id()
                  << " readers=" << kReaders << " samples=" << successful_reads.load()
                  << " frames=" << total.queued_frames.load()
                  << " parsed=" << total.parsed_frames.load() << " os_exit=0" << std::endl;
    }
    std::cout << "PASS: concurrent snapshots and actual reaping across " << kRounds << " workers"
              << std::endl;
}

// Test peer that completes the real HELLO/LOAD_BUNDLE/READY handshake and then
// executes the mode named by the bundle payload:
//   - "PEER_SELF_EXIT": exits cleanly right after READY (concurrent shutdown race).
//   - "PEER_CANCEL_BEFORE_SHUTDOWN": verifies kCancel(1) arrives strictly before kShutdown.
//   - "PEER_WRITE_RECOVERY": pauses reading to trigger outbound write backpressure,
//     then resumes reading until kShutdown arrives and exits 0.
//   - default: stops servicing IPC and exits 42 after 6s (verifies Host 2s kill).
int run_unresponsive_peer(const char* inherited_fd) {
#ifdef _WIN32
    const int fd = _open_osfhandle(static_cast<intptr_t>(std::strtoull(inherited_fd, nullptr, 10)),
                                   _O_RDWR | _O_BINARY);
#else
    const int fd = std::atoi(inherited_fd);
#endif
    workerlet::protocol::Parser parser;
    std::string bundle_mode;
    auto read_next_frame = [&](workerlet::protocol::Frame* out, int timeout_ms) -> bool {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        for (;;) {
            const auto res = parser.next(out);
            if (res == workerlet::protocol::kParseFrame) {
                return true;
            }
            if (res == workerlet::protocol::kParseError) {
                return false;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                return false;
            }
            const int rem = static_cast<int>(
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
            workerlet_pollfd pfd = {};
            pfd.fd = fd;
            pfd.events = POLLIN;
            const int pr = workerlet::win32::workerlet_poll(&pfd, 1, rem > 0 ? rem : 1);
            if (pr <= 0) {
                continue;
            }
            size_t avail = 0;
            std::uint8_t* dst = parser.prepare_write(64 * 1024, &avail);
            if (!dst || avail == 0) {
                return false;
            }
            const ssize_t n = workerlet::win32::read_fd(fd, dst, avail);
            if (n <= 0) {
                return false;
            }
            parser.commit_write(static_cast<size_t>(n));
        }
    };

    // Consume HELLO + LOAD_BUNDLE frames so we know the requested peer mode.
    for (;;) {
        workerlet::protocol::Frame frame;
        if (!read_next_frame(&frame, 5000)) {
            return 71;
        }
        if (frame.type == workerlet::protocol::kLoadBundle) {
            bundle_mode.append(reinterpret_cast<const char*>(frame.payload.data()),
                               frame.payload.size());
            if ((frame.flags & workerlet::protocol::kFlagEnd) != 0) {
                break;
            }
        }
    }

    workerlet_build_info info;
    workerlet_build_info_init(&info);
    require(workerlet_runtime_build_info(&info) == WORKERLET_OK && info.compatibility_id,
            "test peer needs a compatibility ID");
    const std::string id(info.compatibility_id);
    workerlet::protocol::Frame ready;
    ready.type = workerlet::protocol::kReady;
    ready.payload.assign(id.begin(), id.end());
    const std::uint32_t ready_caps =
        bundle_mode == "PEER_CHANNEL_WRITE_RECOVERY"
            ? (workerlet::protocol::kCapDuplexChannel | workerlet::protocol::kCapUpgrade |
               workerlet::protocol::kCapChannelLayoutA2)
            : 0u;
    workerlet::protocol::append_u32(&ready.payload, ready_caps);
    workerlet::protocol::append_u32(&ready.payload, 0);
    auto send_frame = [&](const workerlet::protocol::Frame& frame) {
        std::vector<std::uint8_t> encoded;
        require(
            workerlet::protocol::encode_versioned(workerlet::protocol::kVersion, frame, &encoded),
            "encode peer frame");
        for (std::size_t offset = 0; offset < encoded.size();) {
            const auto n =
                workerlet::win32::send_fd(fd, encoded.data() + offset, encoded.size() - offset, 0);
            require(n > 0, "send peer frame");
            offset += static_cast<std::size_t>(n);
        }
    };
    send_frame(ready);

    if (bundle_mode == "PEER_SELF_EXIT") {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        return 0;
    }
    if (bundle_mode == "PEER_CANCEL_BEFORE_SHUTDOWN") {
        bool saw_cancel_1 = false;
        workerlet::protocol::Frame frame;
        while (read_next_frame(&frame, 4000)) {
            if (frame.type == workerlet::protocol::kCancel && frame.request_id == 1) {
                saw_cancel_1 = true;
            } else if (frame.type == workerlet::protocol::kShutdown) {
                return saw_cancel_1 ? 0 : 77;
            }
        }
        return 78;
    }
    if (bundle_mode == "PEER_WRITE_RECOVERY") {
        // Continuously drain inbound frames without sending any worker events
        // back, so batch_flush() empties the outbound write buffer in the same
        // turn kShutdown hits WORKERLET_WOULD_BLOCK. Exit 0 only when all 20
        // kCancel frames arrive strictly before kShutdown.
        std::set<std::uint64_t> canceled_ids;
        workerlet::protocol::Frame frame;
        while (read_next_frame(&frame, 4000)) {
            if (frame.type == workerlet::protocol::kCancel && frame.request_id >= 1 &&
                frame.request_id <= 20) {
                canceled_ids.insert(frame.request_id);
            } else if (frame.type == workerlet::protocol::kShutdown) {
                return canceled_ids.size() == 20 ? 0 : 79;
            }
        }
        return 80;
    }
    if (bundle_mode == "PEER_CHANNEL_WRITE_RECOVERY") {
        // Accept the initial upgrade request with 101 so channel 1 is open,
        // then send zero further worker events while continuously draining
        // inbound frames. Exit 0 only when all 20 kCancel frames and
        // kChannelClose(channel 1) arrive strictly before kShutdown.
        std::set<std::uint64_t> canceled_ids;
        bool saw_channel_close = false;
        workerlet::protocol::Frame frame;
        while (read_next_frame(&frame, 4000)) {
            if (frame.type == workerlet::protocol::kRequestHead &&
                (frame.flags & workerlet::protocol::kFlagRequestUpgrade) != 0) {
                workerlet::protocol::Frame resp;
                resp.type = workerlet::protocol::kResponseHead;
                resp.flags = workerlet::protocol::kFlagResponseUpgrade;
                resp.request_id = frame.request_id;
                workerlet::protocol::append_u16(&resp.payload, 101);
                workerlet::protocol::append_u16(&resp.payload, 0);
                workerlet::protocol::append_u16(&resp.payload, 0);
                workerlet::protocol::UpgradeTail tail;
                tail.channel_id = 1;
                tail.max_message_bytes = 1024u * 1024u;
                workerlet::protocol::encode_upgrade_tail(tail, &resp.payload);
                send_frame(resp);
            } else if (frame.type == workerlet::protocol::kCancel && frame.request_id >= 2 &&
                       frame.request_id <= 21) {
                canceled_ids.insert(frame.request_id);
            } else if (frame.type == workerlet::protocol::kChannelClose) {
                workerlet::protocol::ChannelClosePayload close;
                std::string decode_err;
                if (workerlet::protocol::decode_channel_close(
                        frame.payload.data(), frame.payload.size(), &close, &decode_err) &&
                    close.channel_id == 1) {
                    saw_channel_close = true;
                }
            } else if (frame.type == workerlet::protocol::kShutdown) {
                return (canceled_ids.size() == 20 && saw_channel_close) ? 0 : 81;
            }
        }
        return 82;
    }

    std::this_thread::sleep_for(std::chrono::seconds(6));
    return 42;
}

void test_executor_enforces_shutdown_grace(const std::string& peer_path) {
    WorkerExecutor executor;
    std::string error;
    const bool ready = executor.start(hello_factory(peer_path), &error);
    require(ready, "unresponsive peer startup: " + error);
    const auto start = std::chrono::steady_clock::now();
    executor.stop_and_join();
    const auto elapsed = std::chrono::steady_clock::now() - start;
    const auto status = executor.exit_status();
    require(status.observed && !status.destroy_forced && status.wait_error == 0,
            "Host shutdown grace must terminate and reap the peer before destroy fallback");
#ifdef _WIN32
    require(status.signal == 0 && status.exit_code == 1, "peer must exit via TerminateProcess");
#else
    require(status.signal == SIGKILL, "peer must exit via SIGKILL");
#endif
    require(
        elapsed >= std::chrono::milliseconds(1750) && elapsed < std::chrono::milliseconds(4500),
        "Host shutdown grace outside two-second window: " +
            std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()) +
            "ms");
}

void test_executor_enforces_shutdown_grace_under_backpressure(const std::string& peer_path) {
    // Spawn the unresponsive peer with max_inflight_requests == 1 so a second
    // kBeginRequest stays continuously backpressured in commands_ when
    // request_shutdown() / stop_and_join() is called.
    WorkerExecutor::WorkerFactory single_slot_peer(
        [peer_path](workerlet_worker** out, std::string* factory_error) -> bool {
            const std::string bundle(kBundle);
            workerlet_worker_config config;
            workerlet_worker_config_init(&config);
            config.worker_path = peer_path.c_str();
            config.request_timeout_ms = 5000;
            config.max_inflight_requests = 1;
            workerlet_worker* worker = nullptr;
            if (workerlet_worker_spawn_ex(&config, NULL, &worker) != WORKERLET_OK) {
                *factory_error = "peer spawn failed";
                return false;
            }
            if (workerlet_worker_load_bundle(worker,
                                             reinterpret_cast<const std::uint8_t*>(bundle.data()),
                                             bundle.size()) != WORKERLET_OK ||
                workerlet_worker_flush(worker) != WORKERLET_OK) {
                workerlet_worker_destroy(worker);
                *factory_error = "peer bundle load failed";
                return false;
            }
            *out = worker;
            return true;
        });

    WorkerExecutor executor;
    std::string error;
    require(executor.start(single_slot_peer, &error),
            "backpressured unresponsive peer startup: " + error);

    std::atomic<bool> saw_backpressure{false};
    executor.set_before_retry_requeue_hook_for_test(
        [&] { saw_backpressure.store(true, std::memory_order_release); });

    {
        Command req1;
        req1.type = CommandType::kBeginRequest;
        req1.request_id = 1;
        req1.method = "GET";
        req1.url = "https://executor.invalid/hold1";
        req1.end_request = true;
        require(executor.submit(std::move(req1)), "submit req1 failed");
    }
    {
        Command req2;
        req2.type = CommandType::kBeginRequest;
        req2.request_id = 2;
        req2.method = "GET";
        req2.url = "https://executor.invalid/hold2";
        req2.end_request = true;
        require(executor.submit(std::move(req2)), "submit req2 failed");
    }

    const auto bp_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!saw_backpressure.load(std::memory_order_acquire)) {
        if (std::chrono::steady_clock::now() >= bp_deadline) {
            fail("timed out waiting for continuous backpressure on req2");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    executor.set_before_retry_requeue_hook_for_test({});

    const auto start = std::chrono::steady_clock::now();
    executor.stop_and_join();
    const auto elapsed = std::chrono::steady_clock::now() - start;
    const auto status = executor.exit_status();
    require(status.observed && !status.destroy_forced && status.wait_error == 0,
            "Host shutdown grace under backpressure must terminate and reap before destroy");
#ifdef _WIN32
    require(status.signal == 0 && status.exit_code == 1,
            "backpressured peer must exit via TerminateProcess");
#else
    require(status.signal == SIGKILL, "backpressured peer must exit via SIGKILL");
#endif
    require(
        elapsed >= std::chrono::milliseconds(1750) && elapsed < std::chrono::milliseconds(4500),
        "Host shutdown grace under backpressure outside two-second window: " +
            std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()) +
            "ms");
    std::cout << "PASS: Host shutdown grace terminates backpressured unresponsive peer"
              << std::endl;
}

void test_executor_concurrent_self_exit_and_shutdown(const std::string& peer_path) {
    // P1 regression: worker self-exits concurrently with request_shutdown(),
    // exercising synchronization between source_.wake() and close_wake_pipe()
    // under mutex_.
    for (int round = 0; round < 16; ++round) {
        WorkerExecutor::WorkerFactory factory(
            [peer_path](workerlet_worker** out, std::string* factory_error) -> bool {
                const std::string mode = "PEER_SELF_EXIT";
                workerlet_worker_config config;
                workerlet_worker_config_init(&config);
                config.worker_path = peer_path.c_str();
                config.request_timeout_ms = 2000;
                workerlet_worker* worker = nullptr;
                if (workerlet_worker_spawn_ex(&config, NULL, &worker) != WORKERLET_OK) {
                    *factory_error = "self-exit peer spawn failed";
                    return false;
                }
                if (workerlet_worker_load_bundle(worker,
                                                 reinterpret_cast<const std::uint8_t*>(mode.data()),
                                                 mode.size()) != WORKERLET_OK ||
                    workerlet_worker_flush(worker) != WORKERLET_OK) {
                    workerlet_worker_destroy(worker);
                    *factory_error = "self-exit peer bundle failed";
                    return false;
                }
                *out = worker;
                return true;
            });
        WorkerExecutor executor;
        std::string error;
        require(executor.start(factory, &error), "self-exit peer start: " + error);
        if ((round & 1) == 1) {
            std::this_thread::sleep_for(std::chrono::milliseconds(round % 4));
        }
        executor.stop_and_join();
        require(executor.exited() && executor.exit_status().clean(),
                "concurrent self-exit/shutdown must observe clean exit 0");
    }
    std::cout << "PASS: concurrent worker self-exit and request_shutdown race-free" << std::endl;
}

void test_executor_preserves_cancel_before_shutdown_under_backpressure(
    const std::string& peer_path) {
    // P2 regression: kCancel submitted before request_shutdown() must still be
    // delivered strictly before kShutdown even when a backpressured
    // kBeginRequest sits ahead of both in commands_.
    WorkerExecutor::WorkerFactory factory([peer_path](workerlet_worker** out,
                                                      std::string* factory_error) -> bool {
        const std::string mode = "PEER_CANCEL_BEFORE_SHUTDOWN";
        workerlet_worker_config config;
        workerlet_worker_config_init(&config);
        config.worker_path = peer_path.c_str();
        config.request_timeout_ms = 5000;
        config.max_inflight_requests = 1;
        workerlet_worker* worker = nullptr;
        if (workerlet_worker_spawn_ex(&config, NULL, &worker) != WORKERLET_OK) {
            *factory_error = "cancel-order peer spawn failed";
            return false;
        }
        if (workerlet_worker_load_bundle(worker, reinterpret_cast<const std::uint8_t*>(mode.data()),
                                         mode.size()) != WORKERLET_OK ||
            workerlet_worker_flush(worker) != WORKERLET_OK) {
            workerlet_worker_destroy(worker);
            *factory_error = "cancel-order peer bundle failed";
            return false;
        }
        *out = worker;
        return true;
    });

    WorkerExecutor executor;
    std::string error;
    require(executor.start(factory, &error), "cancel-order peer start: " + error);

    std::atomic<bool> saw_backpressure{false};
    executor.set_before_retry_requeue_hook_for_test(
        [&] { saw_backpressure.store(true, std::memory_order_release); });

    {
        Command req1;
        req1.type = CommandType::kBeginRequest;
        req1.request_id = 1;
        req1.method = "GET";
        req1.url = "https://executor.invalid/req1";
        req1.end_request = true;
        require(executor.submit(std::move(req1)), "submit req1 failed");
    }
    {
        Command req2;
        req2.type = CommandType::kBeginRequest;
        req2.request_id = 2;
        req2.method = "GET";
        req2.url = "https://executor.invalid/req2";
        req2.end_request = true;
        require(executor.submit(std::move(req2)), "submit req2 failed");
    }
    const auto bp_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!saw_backpressure.load(std::memory_order_acquire)) {
        if (std::chrono::steady_clock::now() >= bp_deadline) {
            fail("timed out waiting for backpressure before kCancel");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    executor.set_before_retry_requeue_hook_for_test({});

    // Submit kCancel(1) strictly before request_shutdown() / stop_and_join().
    executor.mark_canceled(1);
    {
        Command cancel1;
        cancel1.type = CommandType::kCancel;
        cancel1.request_id = 1;
        require(executor.submit(std::move(cancel1)), "submit cancel1 failed");
    }
    const auto start = std::chrono::steady_clock::now();
    executor.stop_and_join();
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - start)
                                .count();
    const auto status = executor.exit_status();
    require(status.clean(),
            "peer must observe kCancel(1) strictly before kShutdown and exit 0 (exit_code=" +
                std::to_string(status.exit_code) + ", signal=" + std::to_string(status.signal) +
                ")");
    require(elapsed_ms < 1500,
            "cooperative cancel+shutdown took too long: " + std::to_string(elapsed_ms) + "ms");
    std::cout << "PASS: kCancel delivered strictly before kShutdown even under backpressure"
              << std::endl;
}

void test_executor_retries_shutdown_after_write_buffer_recovery(const std::string& peer_path) {
    // P2 regression: when kShutdown itself hits WORKERLET_WOULD_BLOCK on a full
    // outbound write buffer and batch_flush() drains the buffer to empty in the
    // same turn (with zero incoming worker events), the executor must retry
    // kShutdown immediately instead of sleeping until the 2-second kill deadline.
    constexpr std::uint32_t kInflight = 20;
    WorkerExecutor::WorkerFactory factory([peer_path](workerlet_worker** out,
                                                      std::string* factory_error) -> bool {
        const std::string mode = "PEER_WRITE_RECOVERY";
        workerlet_worker_config config;
        workerlet_worker_config_init(&config);
        config.worker_path = peer_path.c_str();
        config.request_timeout_ms = 5000;
        config.max_inflight_requests = kInflight;
        // Exact budget for 20 kCancel frames (20 * 24 = 480 bytes), leaving
        // zero room for the trailing kShutdown frame in the same batch.
        config.max_queued_bytes =
            static_cast<std::uint32_t>(workerlet::protocol::kHeaderSize * kInflight);
        workerlet_worker* worker = nullptr;
        if (workerlet_worker_spawn_ex(&config, NULL, &worker) != WORKERLET_OK) {
            *factory_error = "write-recovery peer spawn failed";
            return false;
        }
        workerlet::client_ipc_metrics_enable(worker, true);
        if (workerlet_worker_load_bundle(worker, reinterpret_cast<const std::uint8_t*>(mode.data()),
                                         mode.size()) != WORKERLET_OK ||
            workerlet_worker_flush(worker) != WORKERLET_OK) {
            workerlet_worker_destroy(worker);
            *factory_error = "write-recovery peer bundle failed";
            return false;
        }
        *out = worker;
        return true;
    });

    WorkerExecutor executor;
    executor.set_metrics_enabled(true);
    std::string error;
    require(executor.start(factory, &error), "write-recovery peer start: " + error);

    // Drain initial startup metrics (HELLO / LOAD_BUNDLE).
    workerlet::ClientIpcMetrics initial_metrics;
    require(executor.snapshot_client_metrics(&initial_metrics),
            "write-recovery initial metrics snapshot failed");

    // Fill all 20 inflight slots one by one so write_buffer stays empty and
    // queue_would_block remains 0 before the shutdown batch.
    // Note: snapshot_client_metrics() is a delta drain (exchange(0)), so
    // accumulate deltas across polls.
    std::uint64_t total_queued_frames = 0;
    std::uint64_t pre_shutdown_would_block = 0;
    for (std::uint64_t id = 1; id <= kInflight; ++id) {
        Command begin;
        begin.type = CommandType::kBeginRequest;
        begin.request_id = id;
        begin.method = "GET";
        begin.url = "https://executor.invalid/r";
        begin.end_request = true;
        require(executor.submit(std::move(begin)), "submit GET begin failed");
        const auto step_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        for (;;) {
            workerlet::ClientIpcMetrics snap;
            if (executor.snapshot_client_metrics(&snap)) {
                total_queued_frames += snap.queued_frames.load();
                pre_shutdown_would_block += snap.queue_would_block.load();
                if (total_queued_frames >= id) {
                    break;
                }
            }
            if (std::chrono::steady_clock::now() >= step_deadline) {
                fail("timed out waiting for inflight request to queue");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    std::mutex hook_mutex;
    std::condition_variable hook_cv;
    bool entered_bp_hook = false;
    bool release_bp_hook = false;
    std::atomic<int> hook_calls{0};
    executor.set_before_retry_requeue_hook_for_test([&] {
        const int call = hook_calls.fetch_add(1, std::memory_order_acq_rel);
        if (call == 0) {
            std::unique_lock<std::mutex> lock(hook_mutex);
            entered_bp_hook = true;
            hook_cv.notify_all();
            hook_cv.wait(lock, [&] { return release_bp_hook; });
        }
    });

    // Request 21 hits max_inflight_requests backpressure (not write_buffer) so
    // we can deterministically stage 20 kCancel + kShutdown in one command batch.
    {
        Command req21;
        req21.type = CommandType::kBeginRequest;
        req21.request_id = kInflight + 1;
        req21.method = "GET";
        req21.url = "https://executor.invalid/overflow";
        req21.end_request = true;
        require(executor.submit(std::move(req21)), "submit req21 failed");
    }
    {
        std::unique_lock<std::mutex> lock(hook_mutex);
        require(hook_cv.wait_for(lock, std::chrono::seconds(3), [&] { return entered_bp_hook; }),
                "timed out waiting for req21 backpressure hook");
    }

    workerlet::ClientIpcMetrics pre_shutdown_metrics;
    require(executor.snapshot_client_metrics(&pre_shutdown_metrics) &&
                pre_shutdown_would_block + pre_shutdown_metrics.queue_would_block.load() == 0,
            "expected zero queue_would_block before kCancel + kShutdown batch");

    for (std::uint64_t id = 1; id <= kInflight; ++id) {
        executor.mark_canceled(id);
        Command cancel;
        cancel.type = CommandType::kCancel;
        cancel.request_id = id;
        require(executor.submit(std::move(cancel)), "submit cancel failed");
    }
    const auto start = std::chrono::steady_clock::now();
    executor.request_shutdown();
    {
        std::lock_guard<std::mutex> lock(hook_mutex);
        release_bp_hook = true;
    }
    hook_cv.notify_all();

    executor.stop_and_join();
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - start)
                                .count();
    workerlet::ClientIpcMetrics metrics;
    const bool has_metrics = executor.snapshot_client_metrics(&metrics);
    require(hook_calls.load(std::memory_order_acquire) >= 2,
            "expected kShutdown itself to trigger retry requeue hook");
    require(has_metrics && metrics.queue_would_block.load() >= 1,
            "expected actual WORKERLET_WOULD_BLOCK on outbound write queue for kShutdown");
    const auto status = executor.exit_status();
    require(status.clean(),
            "cooperative peer must receive all 20 kCancel frames then retried kShutdown and exit 0 "
            "(exit_code=" +
                std::to_string(status.exit_code) + ", signal=" + std::to_string(status.signal) +
                ", elapsed=" + std::to_string(elapsed_ms) + "ms)");
    require(elapsed_ms < 1000, "cooperative write-recovery shutdown stalled near 2s deadline: " +
                                   std::to_string(elapsed_ms) + "ms");
    std::cout << "PASS: kShutdown retried immediately after same-turn write-buffer drain "
                 "(queue_would_block="
              << metrics.queue_would_block.load() << ", clean exit 0 in " << elapsed_ms << "ms)"
              << std::endl;
}

void test_executor_retries_channel_command_before_shutdown_after_write_buffer_recovery(
    const std::string& peer_path) {
    // P2 regression: when a channel command (kChannelClose) ahead of kShutdown
    // hits WORKERLET_WOULD_BLOCK on a full outbound write buffer and batch_flush()
    // drains the write queue to empty in the same turn with zero incoming
    // worker events, the executor must retry immediately so both the channel
    // frame and kShutdown reach the cooperative peer (clean exit 0).
    constexpr std::uint32_t kInflight = 20;
    WorkerExecutor::WorkerFactory factory([peer_path](workerlet_worker** out,
                                                      std::string* factory_error) -> bool {
        const std::string mode = "PEER_CHANNEL_WRITE_RECOVERY";
        workerlet_worker_config config;
        workerlet_worker_config_init(&config);
        config.worker_path = peer_path.c_str();
        config.request_timeout_ms = 5000;
        config.max_inflight_requests = kInflight;
        // Exact budget for 20 kCancel frames (20 * 24 = 480 bytes), leaving
        // zero room for the trailing kChannelClose + kShutdown in the same batch.
        config.max_queued_bytes =
            static_cast<std::uint32_t>(workerlet::protocol::kHeaderSize * kInflight);
        workerlet_protocol_options options;
        workerlet_protocol_options_init(&options, sizeof(options));
        options.capabilities = WORKERLET_PROTOCOL_CAP_DUPLEX_CHANNEL |
                               WORKERLET_PROTOCOL_CAP_UPGRADE |
                               WORKERLET_PROTOCOL_CAP_CHANNEL_LAYOUT_A2;
        workerlet_worker* worker = nullptr;
        if (workerlet_worker_spawn_ex(&config, &options, &worker) != WORKERLET_OK) {
            *factory_error = "channel write-recovery peer spawn failed";
            return false;
        }
        workerlet::client_ipc_metrics_enable(worker, true);
        if (workerlet_worker_load_bundle(worker, reinterpret_cast<const std::uint8_t*>(mode.data()),
                                         mode.size()) != WORKERLET_OK ||
            workerlet_worker_flush(worker) != WORKERLET_OK) {
            workerlet_worker_destroy(worker);
            *factory_error = "channel write-recovery peer bundle failed";
            return false;
        }
        *out = worker;
        return true;
    });

    WorkerExecutor executor;
    executor.set_metrics_enabled(true);
    EventHarness harness(executor);
    std::string error;
    require(executor.start(factory, &error), "channel write-recovery peer start: " + error);

    // Open channel 1 via a real upgrade request/101 handshake.
    {
        Command upgrade;
        upgrade.type = CommandType::kBeginRequest;
        upgrade.request_id = 1;
        upgrade.method = "GET";
        upgrade.url = "https://executor.invalid/ws";
        upgrade.end_request = true;
        upgrade.upgrade_request = true;
        upgrade.channel_max_message = 1024u * 1024u;
        require(executor.submit(std::move(upgrade)), "submit upgrade request failed");
    }
    std::vector<WorkerEvent> upgrade_events;
    harness.observe(executor, upgrade_events, [](const std::vector<WorkerEvent>& all) {
        for (const WorkerEvent& ev : all) {
            if (ev.type == WorkerEvent::Type::kResponseHead && ev.request_id == 1 && ev.upgrade &&
                ev.channel_id == 1) {
                return true;
            }
        }
        return false;
    });
    executor.retire_terminal_request(1);

    // Drain startup/upgrade metrics so queue_would_block tracks only the
    // staged kCancel + kChannelClose + kShutdown batch.
    workerlet::ClientIpcMetrics initial_metrics;
    require(executor.snapshot_client_metrics(&initial_metrics),
            "channel write-recovery initial metrics snapshot failed");

    std::uint64_t total_queued_frames = 0;
    std::uint64_t pre_shutdown_would_block = 0;
    for (std::uint64_t i = 0; i < kInflight; ++i) {
        const std::uint64_t id = 2 + i;
        Command begin;
        begin.type = CommandType::kBeginRequest;
        begin.request_id = id;
        begin.method = "GET";
        begin.url = "https://executor.invalid/r";
        begin.end_request = true;
        require(executor.submit(std::move(begin)), "submit GET begin failed");
        const auto step_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        for (;;) {
            workerlet::ClientIpcMetrics snap;
            if (executor.snapshot_client_metrics(&snap)) {
                total_queued_frames += snap.queued_frames.load();
                pre_shutdown_would_block += snap.queue_would_block.load();
                if (total_queued_frames >= i + 1) {
                    break;
                }
            }
            if (std::chrono::steady_clock::now() >= step_deadline) {
                fail("timed out waiting for channel test inflight request to queue");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    std::mutex hook_mutex;
    std::condition_variable hook_cv;
    bool entered_bp_hook = false;
    bool release_bp_hook = false;
    std::atomic<int> hook_calls{0};
    executor.set_before_retry_requeue_hook_for_test([&] {
        const int call = hook_calls.fetch_add(1, std::memory_order_acq_rel);
        if (call == 0) {
            std::unique_lock<std::mutex> lock(hook_mutex);
            entered_bp_hook = true;
            hook_cv.notify_all();
            hook_cv.wait(lock, [&] { return release_bp_hook; });
        }
    });

    // Request 22 hits max_inflight_requests backpressure so we can stage
    // 20 kCancel + kChannelClose(1) + kShutdown in one command batch.
    {
        Command req22;
        req22.type = CommandType::kBeginRequest;
        req22.request_id = 2 + kInflight;
        req22.method = "GET";
        req22.url = "https://executor.invalid/overflow";
        req22.end_request = true;
        require(executor.submit(std::move(req22)), "submit req22 failed");
    }
    {
        std::unique_lock<std::mutex> lock(hook_mutex);
        require(hook_cv.wait_for(lock, std::chrono::seconds(3), [&] { return entered_bp_hook; }),
                "timed out waiting for req22 backpressure hook");
    }

    workerlet::ClientIpcMetrics pre_shutdown_metrics;
    require(executor.snapshot_client_metrics(&pre_shutdown_metrics) &&
                pre_shutdown_would_block + pre_shutdown_metrics.queue_would_block.load() == 0,
            "expected zero queue_would_block before kCancel + kChannelClose + kShutdown batch");

    for (std::uint64_t id = 2; id < 2 + kInflight; ++id) {
        executor.mark_canceled(id);
        Command cancel;
        cancel.type = CommandType::kCancel;
        cancel.request_id = id;
        require(executor.submit(std::move(cancel)), "submit cancel failed");
    }
    {
        Command close_ch;
        close_ch.type = CommandType::kChannelClose;
        close_ch.channel_id = 1;
        close_ch.close_kind = 0;
        close_ch.close_code = 1000;
        require(executor.try_submit_channel(std::move(close_ch)),
                "try_submit_channel(kChannelClose) failed");
    }
    const auto start = std::chrono::steady_clock::now();
    executor.request_shutdown();
    {
        std::lock_guard<std::mutex> lock(hook_mutex);
        release_bp_hook = true;
    }
    hook_cv.notify_all();

    executor.stop_and_join();
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - start)
                                .count();
    workerlet::ClientIpcMetrics metrics;
    const bool has_metrics = executor.snapshot_client_metrics(&metrics);
    require(hook_calls.load(std::memory_order_acquire) >= 2,
            "expected kChannelClose ahead of kShutdown to trigger retry requeue hook");
    require(has_metrics && metrics.queue_would_block.load() >= 1,
            "expected actual WORKERLET_WOULD_BLOCK on outbound write queue for kChannelClose");
    const auto status = executor.exit_status();
    require(status.clean(),
            "cooperative peer must receive all 20 kCancel frames, kChannelClose(1), and kShutdown "
            "and exit 0 (exit_code=" +
                std::to_string(status.exit_code) + ", signal=" + std::to_string(status.signal) +
                ", elapsed=" + std::to_string(elapsed_ms) + "ms)");
    require(elapsed_ms < 1000, "channel write-recovery shutdown stalled near 2s deadline: " +
                                   std::to_string(elapsed_ms) + "ms");
    std::cout << "PASS: kChannelClose ahead of kShutdown retried after same-turn write-buffer "
                 "drain (queue_would_block="
              << metrics.queue_would_block.load() << ", clean exit 0 in " << elapsed_ms << "ms)"
              << std::endl;
}

void test_binding_on_shutdown_tcp_cleanup_and_timeout_via_executor(const std::string& worker_path) {
    // 1) Real TCP server receives /open during request and /close during
    //    Host WorkerExecutor::stop_and_join() (scale-to-zero / drain path),
    //    while unauthorized egress inside onShutdown remains denied.
    {
        boost::asio::io_context srv_io;
        boost::asio::ip::tcp::acceptor acceptor(
            srv_io,
            boost::asio::ip::tcp::endpoint(boost::asio::ip::make_address_v4("127.0.0.1"), 0));
        const std::uint16_t port = acceptor.local_endpoint().port();

        boost::asio::ip::tcp::acceptor denied_acceptor(
            srv_io, {boost::asio::ip::address_v4::loopback(), 0});
        acceptor.non_blocking(true);
        std::atomic<int> open_hits{0};
        std::atomic<int> close_hits{0};
        std::thread server_thread([&] {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);
            for (int i = 0; i < 2; ++i) {
                boost::system::error_code ec;
                boost::asio::ip::tcp::socket sock(srv_io);
                do {
                    acceptor.accept(sock, ec);
                    if (ec != boost::asio::error::would_block &&
                        ec != boost::asio::error::try_again) {
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                } while (std::chrono::steady_clock::now() < deadline);
                if (ec) {
                    break;
                }
                boost::asio::streambuf buf;
                boost::asio::read_until(sock, buf, "\r\n\r\n", ec);
                if (ec) {
                    break;
                }
                std::istream is(&buf);
                std::string req_line;
                std::getline(is, req_line);
                if (req_line.find("GET /open ") != std::string::npos) {
                    open_hits.fetch_add(1, std::memory_order_acq_rel);
                } else if (req_line.find("GET /close ") != std::string::npos) {
                    close_hits.fetch_add(1, std::memory_order_acq_rel);
                }
                static constexpr char kResp[] =
                    "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
                boost::asio::write(sock, boost::asio::buffer(kResp, sizeof(kResp) - 1), ec);
                sock.shutdown(boost::asio::ip::tcp::socket::shutdown_both, ec);
                sock.close(ec);
            }
        });

        workerlet::host::EffectiveBinding db;
        db.id = "db";
        db.request.config_json = "{\"port\":" + std::to_string(port) + ",\"deniedPort\":" +
                                 std::to_string(denied_acceptor.local_endpoint().port()) + "}";
        db.request.net_rules = {"127.0.0.1:" + std::to_string(port)};
        db.profiles = {"network-client"};
        db.package.source = R"JS(
export default function createDb({ config, log, onShutdown }) {
  let opened = false;
  onShutdown(async () => {
    if (!opened) return;
    let denied = false;
    try { await fetch('http://127.0.0.1:' + config.deniedPort + '/denied'); } catch (_) { denied = true; }
    if (!denied) throw new Error('EGRESS_NOT_DENIED_IN_ONSHUTDOWN');
    const r = await fetch('http://127.0.0.1:' + config.port + '/close');
    await r.text();
    log.info('DB_CLOSED_CLEANLY');
  });
  return {
    async open() {
      const r = await fetch('http://127.0.0.1:' + config.port + '/open');
      opened = true;
      return await r.text();
    },
  };
}
)JS";
        workerlet_worker_config proof_config;
        workerlet_worker_config_init(&proof_config);
        proof_config.worker_path = worker_path.c_str();
        proof_config.request_timeout_ms = 5000;

        WorkerExecutor::WorkerFactory binding_factory(
            [worker_path, db](workerlet_worker** out, std::string* factory_error) -> bool {
                const std::string user_bundle = R"JS(
import db from 'workerlet:binding/db';
export default {
  async fetch() { return new Response(await db.open()); },
};
)JS";
                workerlet_worker_config config;
                workerlet_worker_config_init(&config);
                config.worker_path = worker_path.c_str();
                config.request_timeout_ms = 5000;
                workerlet_worker* worker = nullptr;
                if (workerlet_worker_spawn_ex(&config, NULL, &worker) != WORKERLET_OK) {
                    *factory_error = "spawn failed";
                    return false;
                }
                if (!workerlet::host::load_effective_bindings_into_worker(worker, {db},
                                                                          factory_error) ||
                    workerlet_worker_load_bundle(
                        worker, reinterpret_cast<const std::uint8_t*>(user_bundle.data()),
                        user_bundle.size()) != WORKERLET_OK ||
                    workerlet_worker_flush(worker) != WORKERLET_OK) {
                    workerlet_worker_destroy(worker);
                    if (factory_error->empty()) {
                        *factory_error = "bundle load failed";
                    }
                    return false;
                }
                *out = worker;
                return true;
            });
        binding_factory.expected_ready =
            workerlet::host::expected_worker_ready_proof({db}, proof_config);

        WorkerExecutor executor;
        EventHarness harness(executor);
        std::string error;
        require(executor.start(binding_factory, &error),
                "binding tcp cleanup worker start: " + error);

        std::vector<WorkerEvent> events;
        begin_and_observe(executor, harness, 1, events);
        require(has_response_head_for(events, 1), "db.open request must succeed");
        executor.retire_terminal_request(1);
        require(open_hits.load(std::memory_order_acquire) == 1, "/open hit expected");
        require(close_hits.load(std::memory_order_acquire) == 0, "/close must wait for shutdown");

        const auto stop_started = std::chrono::steady_clock::now();
        executor.stop_and_join();
        const auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - stop_started)
                                 .count();
        server_thread.join();
        denied_acceptor.non_blocking(true);
        boost::asio::ip::tcp::socket denied_sock(srv_io);
        boost::system::error_code denied_ec;
        denied_acceptor.accept(denied_sock, denied_ec);
        require(denied_ec == boost::asio::error::would_block ||
                    denied_ec == boost::asio::error::try_again,
                "onShutdown reached the listening port outside the binding egress rules");

        require(close_hits.load(std::memory_order_acquire) == 1,
                "onShutdown did not send /close to TCP server during stop_and_join");
        require(executor.exit_status().clean(),
                "binding TCP onShutdown worker must exit cleanly (0)");
        require(stop_ms < 1000,
                "clean TCP onShutdown took too long: " + std::to_string(stop_ms) + "ms");
    }

    // 2) Blackholed TCP socket inside onShutdown must be bounded by Worker
    //    Layer 2 hard timeout (~1000 ms) before Host Layer 3 SIGKILL (2000 ms).
    {
        boost::asio::io_context hang_io;
        boost::asio::ip::tcp::acceptor acceptor(
            hang_io,
            boost::asio::ip::tcp::endpoint(boost::asio::ip::make_address_v4("127.0.0.1"), 0));
        const std::uint16_t port = acceptor.local_endpoint().port();
        acceptor.non_blocking(true);

        std::atomic<bool> saw_connect{false};
        std::atomic<bool> stop_blackhole{false};
        // The server thread exclusively owns acceptor and held_socket after
        // startup; the main thread only signals stop_blackhole and joins.
        std::thread blackhole_thread([&] {
            boost::system::error_code ec;
            boost::asio::ip::tcp::socket held_socket(hang_io);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);
            while (!stop_blackhole.load(std::memory_order_acquire) &&
                   std::chrono::steady_clock::now() < deadline) {
                acceptor.accept(held_socket, ec);
                if (!ec) {
                    saw_connect.store(true, std::memory_order_release);
                    held_socket.non_blocking(true, ec);
                    char sink[64];
                    while (!stop_blackhole.load(std::memory_order_acquire) &&
                           std::chrono::steady_clock::now() < deadline) {
                        const std::size_t n = held_socket.read_some(boost::asio::buffer(sink), ec);
                        if (ec == boost::asio::error::would_block ||
                            ec == boost::asio::error::try_again) {
                            std::this_thread::sleep_for(std::chrono::milliseconds(2));
                            continue;
                        }
                        if (ec || n == 0) {
                            break;
                        }
                    }
                    break;
                }
                if (ec != boost::asio::error::would_block && ec != boost::asio::error::try_again) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            boost::system::error_code close_ec;
            held_socket.close(close_ec);
            acceptor.close(close_ec);
        });

        workerlet::host::EffectiveBinding db;
        db.id = "db";
        db.request.config_json = "{\"port\":" + std::to_string(port) + "}";
        db.request.net_rules = {"127.0.0.1:" + std::to_string(port)};
        db.profiles = {"network-client"};
        db.package.source = R"JS(
export default function createDb({ config, onShutdown }) {
  onShutdown(async () => {
    await fetch('http://127.0.0.1:' + config.port + '/hang-close');
  });
  return { ping() { return 'ok'; } };
}
)JS";
        workerlet_worker_config proof_config;
        workerlet_worker_config_init(&proof_config);
        proof_config.worker_path = worker_path.c_str();
        proof_config.request_timeout_ms = 5000;

        WorkerExecutor::WorkerFactory hang_factory(
            [worker_path, db](workerlet_worker** out, std::string* factory_error) -> bool {
                const std::string user_bundle = R"JS(
import db from 'workerlet:binding/db';
export default {
  async fetch() { return new Response(await db.ping()); },
};
)JS";
                workerlet_worker_config config;
                workerlet_worker_config_init(&config);
                config.worker_path = worker_path.c_str();
                config.request_timeout_ms = 5000;
                workerlet_worker* worker = nullptr;
                if (workerlet_worker_spawn_ex(&config, NULL, &worker) != WORKERLET_OK) {
                    *factory_error = "spawn failed";
                    return false;
                }
                if (!workerlet::host::load_effective_bindings_into_worker(worker, {db},
                                                                          factory_error) ||
                    workerlet_worker_load_bundle(
                        worker, reinterpret_cast<const std::uint8_t*>(user_bundle.data()),
                        user_bundle.size()) != WORKERLET_OK ||
                    workerlet_worker_flush(worker) != WORKERLET_OK) {
                    workerlet_worker_destroy(worker);
                    if (factory_error->empty()) {
                        *factory_error = "bundle load failed";
                    }
                    return false;
                }
                *out = worker;
                return true;
            });
        hang_factory.expected_ready =
            workerlet::host::expected_worker_ready_proof({db}, proof_config);

        WorkerExecutor executor;
        EventHarness harness(executor);
        std::string error;
        require(executor.start(hang_factory, &error), "binding hung tcp worker start: " + error);

        std::vector<WorkerEvent> events;
        begin_and_observe(executor, harness, 1, events);
        require(has_response_head_for(events, 1), "ping request must succeed");
        executor.retire_terminal_request(1);

        const auto stop_started = std::chrono::steady_clock::now();
        executor.stop_and_join();
        const auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - stop_started)
                                 .count();
        stop_blackhole.store(true, std::memory_order_release);
        blackhole_thread.join();

        require(saw_connect.load(std::memory_order_acquire),
                "worker onShutdown never connected to blackhole TCP server");
        require(executor.exited() && executor.exit_status().observed &&
                    !executor.exit_status().destroy_forced && executor.exit_status().signal == 0 &&
                    executor.exit_status().exit_code == 1,
                "hung TCP onShutdown must terminate via Worker Layer 2 timeout (exit_code=1)");
        require(stop_ms >= 750 && stop_ms <= 2200,
                "hung TCP onShutdown did not hit bounded timeout: " + std::to_string(stop_ms) +
                    "ms");
    }

    std::cout << "PASS: binding onShutdown real TCP cleanup and bounded timeout via executor"
              << std::endl;
}

} // namespace

int main(int argc, char** argv) {
    if (argc >= 3 && std::string(argv[1]) == "--ipc-fd") {
        return run_unresponsive_peer(argv[2]);
    }
    if (argc == 3 && std::string(argv[2]) == "--metrics-retirement") {
        test_metrics_disabled_and_failed(argv[1]);
        test_metrics_retirement(argv[1]);
        test_metrics_retirement(argv[1], true);
        return 0;
    }
    if (argc == 3 && std::string(argv[2]) == "--metrics-bank") {
        test_metrics_bank();
        return 0;
    }
    if (argc == 3 && std::string(argv[2]) == "--metrics-concurrency") {
        test_metrics_concurrent_retirement(argv[1]);
        return 0;
    }
    if (argc != 2) {
        fail("expected workerlet-core path");
    }
    const std::string worker_path = argv[1];
    test_binding_log_decoder();
    test_log_identity_is_host_owned(worker_path);
    test_startup_failure();
    test_factory_ready_proof_is_not_compatibility_only(worker_path);
    test_factory_lifecycle(worker_path);
    test_batched_terminal_retirement_and_stale_command_purge(worker_path);
    test_backpressure_requeue_drops_retired_tail_and_preserves_order(worker_path);
    test_fixed_response_requires_credit(worker_path);
    test_adopt_ready(worker_path);
    test_binding_on_shutdown_tcp_cleanup_and_timeout_via_executor(worker_path);
    test_executor_enforces_shutdown_grace(argv[0]);
    test_executor_enforces_shutdown_grace_under_backpressure(argv[0]);
    test_executor_concurrent_self_exit_and_shutdown(argv[0]);
    test_executor_preserves_cancel_before_shutdown_under_backpressure(argv[0]);
    test_executor_retries_shutdown_after_write_buffer_recovery(argv[0]);
    test_executor_retries_channel_command_before_shutdown_after_write_buffer_recovery(argv[0]);
    std::cout << "PASS: WorkerExecutor ownership contract (WP-04 §8.1)" << std::endl;
    return 0;
}
