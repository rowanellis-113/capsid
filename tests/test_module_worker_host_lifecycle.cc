// Permanent regression gates for Native Module Worker Stage M4
// (docs/design/runtime/module-worker-runtime.md §§4.1, 4.5, 5.3, 7):
//   [G-MW-LocalCancelDualPathAndWatchdog]
//   [G-MW-HealthProbeTail]
//   [G-MW-ExitDispatchLeaseOwnership]

#include "workerlet/runtime.h"
#include "runtime/client_channel_state.h"
#include "runtime/client_inspector.h"
#include "host/generation_pool.h"
#include "host/worker_executor.h"
#include "common/protocol.h"
#include "common/win32_compat.h"

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

using workerlet::host::Command;
using workerlet::host::CommandType;
using workerlet::host::GenerationPool;
using workerlet::host::GenerationPoolOptions;
using workerlet::host::ProbeState;
using workerlet::host::WorkerEvent;
using workerlet::host::WorkerExecutor;
using workerlet::host::WorkerRecoveryPolicy;

[[noreturn]] void fail(const std::string& msg) {
    std::cerr << "FAIL: " << msg << std::endl;
    std::exit(1);
}

void require(bool cond, const std::string& msg) {
    if (!cond) {
        fail(msg);
    }
}

bool wait_for(const std::function<bool()>& pred, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

bool make_socket_pair(int out_fds[2]) {
#if defined(_WIN32)
    if (!workerlet::win32::create_socket_pair(out_fds)) {
        return false;
    }
    return workerlet::win32::set_socket_nonblocking(out_fds[0]) &&
           workerlet::win32::set_socket_nonblocking(out_fds[1]);
#else
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, out_fds) != 0) {
        return false;
    }
    for (int i = 0; i < 2; ++i) {
        int fl = fcntl(out_fds[i], F_GETFL, 0);
        if (fl < 0 || fcntl(out_fds[i], F_SETFL, fl | O_NONBLOCK) != 0) {
            close(out_fds[0]);
            close(out_fds[1]);
            return false;
        }
    }
    return true;
#endif
}

WorkerExecutor::WorkerFactory
make_mw_factory(const std::string& worker_path, const std::string& bundle,
                uint32_t tail_timeout_ms = 5000, uint32_t max_active_tails = 16,
                uint32_t max_inflight = 16, uint32_t timeout_ms = 5000,
                bool enable_module_worker = true) {
    return [worker_path, bundle, tail_timeout_ms, max_active_tails, max_inflight, timeout_ms,
            enable_module_worker](workerlet_worker** out, std::string* factory_error) -> bool {
        workerlet_worker_config cfg;
        workerlet_worker_config_init(&cfg);
        cfg.worker_path = worker_path.c_str();
        cfg.strict_sandbox = 0;
        cfg.max_inflight_requests = max_inflight;
        cfg.request_timeout_ms = timeout_ms;

        workerlet_module_worker_options mw = {};
        mw.struct_size = sizeof(mw);
        mw.version = WORKERLET_MODULE_WORKER_OPTIONS_VERSION;
        mw.tail_timeout_ms = tail_timeout_ms;
        mw.max_active_tails = max_active_tails;

        workerlet_protocol_options opts;
        if (workerlet_protocol_options_init(&opts, sizeof(opts)) != WORKERLET_OK) {
            if (factory_error) {
                *factory_error = "protocol options init failed";
            }
            return false;
        }
        opts.capabilities =
            WORKERLET_PROTOCOL_CAP_DUPLEX_CHANNEL | WORKERLET_PROTOCOL_CAP_UPGRADE |
            WORKERLET_PROTOCOL_CAP_CHANNEL_LAYOUT_A2 | WORKERLET_PROTOCOL_CAP_CHANNEL_CONFIRM |
            WORKERLET_PROTOCOL_CAP_CHANNEL_CLOSE_FINAL | WORKERLET_PROTOCOL_CAP_CONNECTION_LIFETIME;
        if (enable_module_worker) {
            opts.descriptor_version = WORKERLET_PROTOCOL_DESCRIPTOR_VERSION_2;
            opts.capabilities |= WORKERLET_PROTOCOL_CAP_MODULE_WORKER;
            opts.module_worker = &mw;
        }
        workerlet_worker* w = nullptr;
        workerlet_result res = workerlet_worker_spawn_ex(&cfg, &opts, &w);
        if (res != WORKERLET_OK) {
            if (factory_error) {
                *factory_error = std::string("spawn failed: ") + workerlet_result_string(res);
            }
            return false;
        }
        res = workerlet_worker_load_bundle(w, reinterpret_cast<const uint8_t*>(bundle.data()),
                                           bundle.size());
        if (res != WORKERLET_OK) {
            workerlet_worker_destroy(w);
            if (factory_error) {
                *factory_error = std::string("load bundle failed: ") + workerlet_result_string(res);
            }
            return false;
        }
        res = workerlet_worker_flush(w);
        if (res != WORKERLET_OK && res != WORKERLET_WOULD_BLOCK) {
            workerlet_worker_destroy(w);
            if (factory_error) {
                *factory_error = std::string("flush failed: ") + workerlet_result_string(res);
            }
            return false;
        }
        *out = w;
        return true;
    };
}

struct SyncHttpResponse {
    uint16_t status = 0;
    std::string body;
    bool ended = false;
    bool failed = false;
};

SyncHttpResponse send_and_wait_http(WorkerExecutor* exec, uint64_t req_id, const std::string& path,
                                    std::mutex* ev_mu, std::vector<WorkerEvent>* collected_events) {
    Command cmd;
    cmd.type = CommandType::kBeginRequest;
    cmd.request_id = req_id;
    cmd.method = "GET";
    cmd.url = "http://example.local" + path;
    cmd.end_request = true;
    require(exec->submit(std::move(cmd)), "submit GET " + path);

    SyncHttpResponse resp;
    const bool ok = wait_for(
        [&] {
            std::vector<WorkerEvent> batch;
            exec->drain_events_into(&batch);
            std::lock_guard<std::mutex> lock(*ev_mu);
            for (auto& ev : batch) {
                if (ev.request_id == req_id) {
                    if (ev.type == WorkerEvent::Type::kResponseHead) {
                        resp.status = ev.status;
                    } else if (ev.type == WorkerEvent::Type::kResponseBody) {
                        resp.body.append(reinterpret_cast<const char*>(ev.body.data()),
                                         ev.body.size());
                    } else if (ev.type == WorkerEvent::Type::kResponseEnd) {
                        resp.ended = true;
                    } else if (ev.type == WorkerEvent::Type::kRequestFailure ||
                               ev.type == WorkerEvent::Type::kRequestTimeout) {
                        resp.failed = true;
                    }
                }
                collected_events->push_back(std::move(ev));
            }
            return resp.ended || resp.failed;
        },
        std::chrono::milliseconds(5000));
    require(ok, "timed out waiting for HTTP " + path);
    exec->retire_terminal_request(req_id);
    return resp;
}

// ============================================================================
// Gate 1: [G-MW-LocalCancelDualPathAndWatchdog]
// ============================================================================
void test_local_cancel_dual_path_and_watchdog(const char* worker_path, bool with_inspector) {
    const std::string bundle = R"JS(
let hits = 0;
let releaseTail = null;
let releaseSlow = null;
export default {
  async fetch(request, env, ctx) {
    const url = new URL(request.url);
    if (url.pathname === '/count') {
      hits += 1;
      return new Response('hit=' + hits + ':' + (url.searchParams.get('tag') || ''));
    }
    if (url.pathname === '/stats') {
      return new Response('hits=' + hits);
    }
    if (url.pathname === '/slow-with-tail') {
      hits += 1;
      ctx.waitUntil(new Promise((r) => {
        releaseTail = r;
        setTimeout(r, 2000);
      }));
      return new Response('tail-started');
    }
    if (url.pathname === '/slow-cancel') {
      hits += 1;
      await new Promise((r) => {
        releaseSlow = r;
        setTimeout(r, 2000);
      });
      return new Response('slow-done');
    }
    if (url.pathname === '/release-tail') {
      if (releaseTail) {
        const fn = releaseTail;
        releaseTail = null;
        fn();
      }
      return new Response('released');
    }
    return new Response('ok');
  }
};
)JS";

    // Subcase 1 & 2: Single live Worker with BOTH kCapModuleWorker and kCapInspector enabled
    // (runs when debugger is compiled in; synthetic socketpair dual-path runs in all builds).
    if (with_inspector) {
        workerlet_worker_config cfg;
        workerlet_worker_config_init(&cfg);
        cfg.worker_path = worker_path;
        cfg.strict_sandbox = 0;
        cfg.request_timeout_ms = 5000;

        workerlet_module_worker_options mw = {};
        mw.struct_size = sizeof(mw);
        mw.version = WORKERLET_MODULE_WORKER_OPTIONS_VERSION;
        mw.tail_timeout_ms = 4000;
        mw.max_active_tails = 16;

        workerlet_protocol_options opts;
        require(workerlet_protocol_options_init(&opts, sizeof(opts)) == WORKERLET_OK, "init opts");
        opts.descriptor_version = WORKERLET_PROTOCOL_DESCRIPTOR_VERSION_2;
        opts.capabilities =
            WORKERLET_PROTOCOL_CAP_DUPLEX_CHANNEL | WORKERLET_PROTOCOL_CAP_UPGRADE |
            WORKERLET_PROTOCOL_CAP_CHANNEL_LAYOUT_A2 | WORKERLET_PROTOCOL_CAP_CHANNEL_CONFIRM |
            WORKERLET_PROTOCOL_CAP_CHANNEL_CLOSE_FINAL |
            WORKERLET_PROTOCOL_CAP_CONNECTION_LIFETIME | WORKERLET_PROTOCOL_CAP_MODULE_WORKER;
        opts.module_worker = &mw;

        workerlet::inspector::LaunchConfig launch;
        launch.enabled = true;
        launch.wire_config.app_mode = workerlet::protocol::kInspectorAppRun;

        workerlet_worker* w = nullptr;
        require(workerlet::inspector::spawn_worker_with_inspector(&cfg, &opts, launch, UINT64_MAX,
                                                                  &w) == WORKERLET_OK,
                "spawn worker with inspector + module_worker");
        require(workerlet_worker_load_bundle(w, reinterpret_cast<const uint8_t*>(bundle.data()),
                                             bundle.size()) == WORKERLET_OK,
                "load bundle");

        auto next_ev = [&](int timeout_ms, const char* what) -> workerlet_event {
            for (int i = 0; i < timeout_ms / 10 + 1; ++i) {
                (void)workerlet::client_flush_nonblocking(w, nullptr);
                workerlet_event ev = {};
                ev.struct_size = sizeof(ev);
                const workerlet_result r = workerlet_worker_next_event(w, &ev);
                if (r == WORKERLET_OK) {
                    return ev;
                }
                require(r == WORKERLET_WOULD_BLOCK,
                        std::string(what) + " next_event: " + workerlet_result_string(r));
                workerlet_pollfd pfd = {};
                pfd.fd = workerlet_worker_fd(w);
                pfd.events = POLLIN;
                workerlet::win32::workerlet_poll(&pfd, 1, 10);
            }
            fail(std::string(what) + ": timeout");
        };

        // Wait for READY.
        for (;;) {
            workerlet_event ev = next_ev(5000, "ready");
            if (ev.type == WORKERLET_EVENT_READY) {
                break;
            }
            require(ev.type != WORKERLET_EVENT_EXIT, "unexpected exit before READY");
        }

        // (1) First-write blocked offset == 0 withdrawal:
        // Block outbound writes with byte_budget = 0 -> begin_bodyless_request(id=10) ->
        // cancel_request_with_disposition(id=10) -> withdrawn_locally == true!
        workerlet::inspector::set_write_budget_for_test(w, true, 0);
        require(workerlet_worker_begin_bodyless_request(w, 10, "GET",
                                                        "http://example.local/count?tag=withdrawn1",
                                                        nullptr, 0) == WORKERLET_OK,
                "begin req 10 blocked at offset 0");
        bool withdrawn = false;
        require(workerlet::cancel_request_with_disposition(w, 10, &withdrawn) == WORKERLET_OK &&
                    withdrawn,
                "offset == 0 must withdraw locally");
        // Immediately reuse id=10 via begin_request (bodied) while still blocked at offset 0, then
        // withdraw again!
        require(workerlet_worker_begin_request(w, 10, "POST",
                                               "http://example.local/count?tag=withdrawn2", nullptr,
                                               0) == WORKERLET_OK,
                "immediate reuse id=10 via begin_request after Path A withdrawal");
        withdrawn = false;
        require(workerlet::cancel_request_with_disposition(w, 10, &withdrawn) == WORKERLET_OK &&
                    withdrawn,
                "second offset == 0 must withdraw locally");

        // Unblock writes and verify hits == 0 (0 frames ever reached the Worker)!
        workerlet::inspector::set_write_budget_for_test(w, false, 0);
        require(workerlet_worker_begin_bodyless_request(w, 10, "GET", "http://example.local/stats",
                                                        nullptr, 0) == WORKERLET_OK,
                "reuse id=10 for /stats");
        std::string stats_body;
        for (;;) {
            workerlet_event ev = next_ev(5000, "stats");
            if (ev.request_id == 10 && ev.type == WORKERLET_EVENT_RESPONSE_BODY) {
                stats_body.append(reinterpret_cast<const char*>(ev.payload.data), ev.payload.size);
            } else if (ev.request_id == 10 && ev.type == WORKERLET_EVENT_RESPONSE_END) {
                break;
            }
        }
        require(stats_body == "hits=0",
                "Path A withdrawal must cause 0 handler invocations, got: " + stats_body);

        // (2) Partial first-write offset >= 1 cancel (wire-transmitted Path B):
        // Allow only 8 bytes to write -> flush writes 8 bytes of kRequestHead -> cancel locally ->
        // withdrawn_locally == false! Both begin APIs must reject reusing id=20 while retiring!
        workerlet::inspector::set_write_budget_for_test(w, true, 8);
        require(workerlet_worker_begin_bodyless_request(w, 20, "GET",
                                                        "http://example.local/slow-with-tail",
                                                        nullptr, 0) == WORKERLET_OK,
                "begin req 20 partial");
        size_t flushed = 0;
        const workerlet_result partial_fl = workerlet::client_flush_nonblocking(w, &flushed);
        require(partial_fl == WORKERLET_WOULD_BLOCK && flushed == 8,
                "must flush exactly 8 partial bytes");
        withdrawn = true;
        require(workerlet::cancel_request_with_disposition(w, 20, &withdrawn) == WORKERLET_OK &&
                    !withdrawn,
                "offset >= 1 cancel must take Path B (withdrawn_locally == false)");
        // While retiring in pending_cancel_requests, BOTH begin APIs must reject id=20!
        require(workerlet_worker_begin_request(w, 20, "GET", "http://example.local/stats", nullptr,
                                               0) == WORKERLET_INVALID_ARGUMENT,
                "begin_request must reject retiring id=20");
        require(workerlet_worker_begin_bodyless_request(w, 20, "GET", "http://example.local/stats",
                                                        nullptr, 0) == WORKERLET_INVALID_ARGUMENT,
                "begin_bodyless_request must reject retiring id=20");

        // Unblock writes so the partial kRequestHead + kCancel reach the Worker.
        // The Worker completes either kError("request canceled") or kTailEntered + kResponseEnd;
        // either way, once the HTTP terminal arrives, if a tail was published, id=20 remains
        // blocked until kTailCompleted!
        workerlet::inspector::set_write_budget_for_test(w, false, 0);
        bool saw_http_term = false;
        bool saw_tail_entered = false;
        bool saw_tail_done = false;
        while (!saw_http_term) {
            workerlet_event ev = next_ev(5000, "wait req 20 terminal");
            if (ev.request_id == 20 && ev.type == WORKERLET_EVENT_TAIL_LIFECYCLE &&
                ev.status == WORKERLET_TAIL_EVENT_ENTERED) {
                saw_tail_entered = true;
            } else if (ev.request_id == 20 && (ev.type == WORKERLET_EVENT_RESPONSE_END ||
                                               ev.type == WORKERLET_EVENT_ERROR)) {
                saw_http_term = true;
            }
        }
        if (saw_tail_entered) {
            require(workerlet_worker_begin_bodyless_request(w, 20, "GET",
                                                            "http://example.local/stats", nullptr,
                                                            0) == WORKERLET_INVALID_ARGUMENT,
                    "active tail must continue blocking id=20 reuse after HTTP end");
            require(workerlet_worker_begin_bodyless_request(w, 21, "GET",
                                                            "http://example.local/release-tail",
                                                            nullptr, 0) == WORKERLET_OK,
                    "release tail");
            while (!saw_tail_done) {
                workerlet_event ev = next_ev(5000, "wait tail done");
                if (ev.request_id == 20 && ev.type == WORKERLET_EVENT_TAIL_LIFECYCLE &&
                    ev.status == WORKERLET_TAIL_EVENT_COMPLETED) {
                    saw_tail_done = true;
                }
            }
        }
        // Now id=20 is completely retired and reusable with a distinguishable response!
        require(workerlet_worker_begin_bodyless_request(w, 20, "GET",
                                                        "http://example.local/count?tag=reused20",
                                                        nullptr, 0) == WORKERLET_OK,
                "id=20 must be reusable after full retirement");
        std::string reuse_body;
        for (;;) {
            workerlet_event ev = next_ev(5000, "reused20");
            if (ev.request_id == 20 && ev.type == WORKERLET_EVENT_RESPONSE_BODY) {
                reuse_body.append(reinterpret_cast<const char*>(ev.payload.data), ev.payload.size);
            } else if (ev.request_id == 20 && ev.type == WORKERLET_EVENT_RESPONSE_END) {
                break;
            }
        }
        require(reuse_body.find(":reused20") != std::string::npos,
                "reused id=20 must return distinguishable response, got: " + reuse_body);

        workerlet_worker_shutdown(w);
        workerlet_worker_flush(w);
        workerlet_worker_destroy(w);
    }

    // Subcase 4: Wire-transmitted cancel against a wedged peer preserves original hard-deadline
    // watchdog in pending_cancel_requests and fires WORKERLET_EVENT_REQUEST_TIMEOUT!
    {
        int fds[2] = {-1, -1};
        require(make_socket_pair(fds), "socketpair watchdog");
        workerlet_worker* w = nullptr;
        const uint32_t watchdog_caps =
            WORKERLET_PROTOCOL_CAP_DUPLEX_CHANNEL | WORKERLET_PROTOCOL_CAP_UPGRADE |
            WORKERLET_PROTOCOL_CAP_CHANNEL_LAYOUT_A2 | WORKERLET_PROTOCOL_CAP_CHANNEL_CONFIRM |
            WORKERLET_PROTOCOL_CAP_CHANNEL_CLOSE_FINAL |
            WORKERLET_PROTOCOL_CAP_CONNECTION_LIFETIME | WORKERLET_PROTOCOL_CAP_MODULE_WORKER;
        require(workerlet::inspector::adopt_socket_for_test(fds[0], watchdog_caps, 65536,
                                                            /*protocol_ready=*/true, &w,
                                                            /*request_timeout_ms=*/120) ==
                        WORKERLET_OK &&
                    w != nullptr,
                "adopt socket for watchdog test");
        require(workerlet_worker_begin_bodyless_request(w, 77, "GET", "http://example.local/wedged",
                                                        nullptr, 0) == WORKERLET_OK,
                "begin req 77");
        require(workerlet_worker_flush(w) == WORKERLET_OK, "flush req 77");
        bool withdrawn = true;
        require(workerlet::cancel_request_with_disposition(w, 77, &withdrawn) == WORKERLET_OK &&
                    !withdrawn,
                "wire-transmitted cancel on wedged peer must enter pending_cancel_requests");
        require(workerlet_worker_flush(w) == WORKERLET_OK, "flush cancel 77");

        // Peer intentionally sends NOTHING (wedged). Watchdog must expire on original hard deadline
        // and emit WORKERLET_EVENT_REQUEST_TIMEOUT for id=77!
        bool saw_timeout = false;
        const auto start = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - start < std::chrono::milliseconds(2000)) {
            workerlet_event ev = {};
            ev.struct_size = sizeof(ev);
            const workerlet_result r = workerlet_worker_next_event(w, &ev);
            if (r == WORKERLET_OK) {
                if (ev.type == WORKERLET_EVENT_REQUEST_TIMEOUT && ev.request_id == 77) {
                    saw_timeout = true;
                    break;
                }
            } else {
                require(r == WORKERLET_WOULD_BLOCK, "expected WOULD_BLOCK while waiting watchdog");
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
            }
        }
        require(saw_timeout, "pending_cancel_requests must preserve original hard-deadline "
                             "watchdog against a wedged peer");
        workerlet_worker_destroy(w);
        close(fds[1]);
    }

    // Subcase 5: app-v2 control preserves immediate-reuse compatibility without kCapModuleWorker.
    {
        WorkerExecutor exec;
        std::string err;
        const std::string v2_bundle =
            "export default { async fetch() { return new Response('v2-ok'); } };\n";
        require(exec.start(make_mw_factory(worker_path, v2_bundle, 0, 16, 16, 5000,
                                           /*enable_module_worker=*/false),
                           &err),
                "start v2 worker: " + err);
        require(!exec.module_worker_enabled(),
                "v2 worker must have module_worker_enabled == false");
        exec.mark_canceled(500);
        require(exec.is_idle(), "v2 worker stays idle");
        exec.stop_and_join();
    }
}

// ============================================================================
// Gate 2: [G-MW-HealthProbeTail] + GenerationPool active_tails scheduling & drain
// ============================================================================
void test_health_probe_tail_and_pool_scheduling(const char* worker_path) {
    const std::string bundle = R"JS(
let releaseProbeTail = null;
let releaseDataTail = null;
let probeSeq = 0;

export default {
  async fetch(request, env, ctx) {
    const url = new URL(request.url);
    if (url.pathname === '/health-slow') {
      probeSeq += 1;
      const mySeq = probeSeq;
      if (mySeq === 1) {
        // First slow probe: sleeps until canceled by Host kProbeCancel (no global resolver leak!).
        await new Promise((r) => setTimeout(r, 4000));
        return new Response('slow-1');
      }
      // Second slow probe: stays open ~250ms so probe 1's late terminal arrives while probe 2 is
      // still in flight!
      await new Promise((r) => setTimeout(r, 250));
      return new Response('slow-2');
    }
    if (url.pathname === '/health-tail') {
      ctx.waitUntil(new Promise((r) => {
        releaseProbeTail = r;
        setTimeout(r, 4000);
      }));
      return new Response('probe-tail-ok');
    }
    if (url.pathname === '/release-probe-tail') {
      if (releaseProbeTail) {
        const fn = releaseProbeTail;
        releaseProbeTail = null;
        fn();
      }
      return new Response('released-probe-tail');
    }
    if (url.pathname === '/health-zero') {
      return new Response('probe-zero-ok');
    }
    if (url.pathname === '/data-tail') {
      ctx.waitUntil(new Promise((r) => {
        releaseDataTail = r;
        setTimeout(r, 4000);
      }));
      return new Response('data-tail-ok');
    }
    if (url.pathname === '/release-data-tail') {
      if (releaseDataTail) {
        const fn = releaseDataTail;
        releaseDataTail = null;
        fn();
      }
      return new Response('released-data-tail');
    }
    if (url.pathname === '/hold-slot') {
      await new Promise((r) => setTimeout(r, 120));
      return new Response('held');
    }
    return new Response('ok');
  }
};
)JS";

    // Part A: Sequential health probe subcases (1)-(4) on the same live WorkerExecutor!
    {
        WorkerExecutor exec;
        std::string err;
        // max_inflight = 2 so we can saturate admission for subcase (1) easily!
        require(exec.start(make_mw_factory(worker_path, bundle, /*tail_timeout_ms=*/4000,
                                           /*max_active_tails=*/16, /*max_inflight=*/2, 5000, true),
                           &err),
                "start probe worker: " + err);
        require(exec.module_worker_enabled(), "probe worker must negotiate module_worker");
        require(exec.is_idle(), "fresh worker must be idle");

        std::mutex ev_mu;
        std::vector<WorkerEvent> events;

        // (1) Probe admission failure (max_inflight == 2 saturated -> begin_bodyless_request fails
        // with WORKERLET_WOULD_BLOCK) -> zero stranded occupancy, Worker remains healthy!
        {
            Command h1;
            h1.type = CommandType::kBeginRequest;
            h1.request_id = 1;
            h1.method = "GET";
            h1.url = "http://example.local/hold-slot";
            h1.end_request = true;
            Command h2 = h1;
            h2.request_id = 2;
            require(exec.submit(std::move(h1)), "submit hold 1");
            require(exec.submit(std::move(h2)), "submit hold 2");
            // Wait briefly for the worker thread to execute both begins before submitting the
            // probe so the 3rd request hits max_inflight == 2.
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
            exec.submit_probe("http://example.local/health-zero");
            require(wait_for(
                        [&] {
                            std::vector<WorkerEvent> batch;
                            exec.drain_events_into(&batch);
                            for (const auto& ev : batch) {
                                if (ev.type == WorkerEvent::Type::kResponseEnd) {
                                    exec.retire_terminal_request(ev.request_id);
                                }
                            }
                            return exec.is_idle();
                        },
                        std::chrono::milliseconds(3000)),
                    "probe admission failure must leave zero stranded occupancy");
            require(exec.active_probe_occupancy() == 0 && exec.active_tails() == 0,
                    "probe admission failure counts must return to 0");
        }

        // (2) Wire-transmitted probe timeout overlapping a newer probe -> old probe's late
        // terminal never clears the newer probe's occupancy!
        {
            exec.submit_probe("http://example.local/health-slow");
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            require(exec.active_probe_occupancy() == 1 && !exec.is_idle(),
                    "probe 1 must hold occupancy 1");
            // Cancel probe 1 (wire-transmitted Path B -> occupancy stays 1 until terminal).
            exec.cancel_probe();
            // Immediately start probe 2 BEFORE probe 1's terminal arrives!
            exec.submit_probe("http://example.local/health-slow");
            // Wait for probe 1's cancel terminal to drain while probe 2 (250ms) is still in flight.
            std::this_thread::sleep_for(std::chrono::milliseconds(80));
            require(exec.active_probe_occupancy() >= 1 && !exec.is_idle(),
                    "old probe's late terminal must NEVER clear newer probe 2's occupancy");
            // Wait for probe 2 to finish with healthy 200.
            require(wait_for(
                        [&] {
                            const ProbeState st = exec.probe_state();
                            return st.complete && st.healthy && exec.is_idle();
                        },
                        std::chrono::milliseconds(3000)),
                    "probe 2 must complete healthy and return worker to idle");
            require(exec.active_probe_occupancy() == 0, "probe occupancy must return to 0");
        }

        // (3) Healthy 200 probe registering a gated ctx.waitUntil -> healthy HTTP verdict
        // recorded, WORKERLET_EVENT_TAIL_LIFECYCLE handled BEFORE probe filter keeps active_tails == 1
        // and is_idle() == false, then releasing gate returns to idle!
        {
            exec.submit_probe("http://example.local/health-tail");
            require(wait_for(
                        [&] {
                            const ProbeState st = exec.probe_state();
                            return st.complete && st.healthy && st.status == 200;
                        },
                        std::chrono::milliseconds(3000)),
                    "health-tail probe must record healthy 200 verdict");
            require(exec.active_tails() == 1 && exec.active_probe_occupancy() == 0 &&
                        !exec.is_idle(),
                    "probe waitUntil tail must hold active_tails == 1 and keep is_idle() == false");
            const auto rel = send_and_wait_http(&exec, 30, "/release-probe-tail", &ev_mu, &events);
            require(rel.status == 200 && rel.body == "released-probe-tail",
                    "release-probe-tail failed");
            require(wait_for([&] { return exec.active_tails() == 0 && exec.is_idle(); },
                             std::chrono::milliseconds(3000)),
                    "releasing probe tail must emit kTailCompleted and restore is_idle() == true");
        }

        // (4) Zero-tail probe control.
        {
            exec.submit_probe("http://example.local/health-zero");
            require(wait_for(
                        [&] {
                            const ProbeState st = exec.probe_state();
                            return st.complete && st.healthy && exec.is_idle();
                        },
                        std::chrono::milliseconds(3000)),
                    "zero-tail probe must return healthy and idle immediately");
            require(exec.active_tails() == 0 && exec.active_probe_occupancy() == 0,
                    "zero-tail probe must leave 0 tails and 0 occupancy");
        }

        exec.stop_and_join();
    }

    // Part B: GenerationPool least-loaded (inflight + active_tails) routing & drain protection!
    {
        GenerationPoolOptions pool_opts;
        pool_opts.application_id = "mw-pool-app";
        pool_opts.version = "v1";
        pool_opts.generation_digest =
            "sha256:1111111111111111111111111111111111111111111111111111111111111111";
        pool_opts.workers = 2;
        pool_opts.factory = make_mw_factory(worker_path, bundle, 4000, 16, 16, 5000, true);
        pool_opts.recovery.max_events = 5;
        pool_opts.recovery.window_ms = 60000;
        pool_opts.recovery.backoff_initial_ms = 50;
        pool_opts.recovery.backoff_maximum_ms = 200;
        pool_opts.recovery.stable_reset_ms = 60000;
        pool_opts.recovery.replacements_concurrent_per_app = 1;

        std::atomic<int> ended_count{0};
        pool_opts.shared_event_sink = [&](std::shared_ptr<WorkerExecutor> ex, WorkerEvent ev) {
            if (ev.type == WorkerEvent::Type::kResponseEnd) {
                ex->retire_terminal_request(ev.request_id);
                ended_count.fetch_add(1, std::memory_order_acq_rel);
            }
        };

        std::string err;
        auto pool = GenerationPool::create(std::move(pool_opts), &err);
        require(pool != nullptr, "create 2-worker pool: " + err);

        // Put 1 active tail on worker A (picked first with lowest slot tie-break).
        auto lease_a = pool->acquire_worker();
        require(static_cast<bool>(lease_a), "acquire worker A");
        WorkerExecutor* worker_a = lease_a.get();
        {
            Command cmd;
            cmd.type = CommandType::kBeginRequest;
            cmd.request_id = 101;
            cmd.method = "GET";
            cmd.url = "http://example.local/data-tail";
            cmd.end_request = true;
            require(lease_a.submit_begin(std::move(cmd)), "submit /data-tail to worker A");
        }
        require(wait_for(
                    [&] {
                        return ended_count.load(std::memory_order_acquire) == 1 &&
                               worker_a->active_tails() == 1 && worker_a->inflight() == 0;
                    },
                    std::chrono::milliseconds(3000)),
                "worker A must have inflight=0 and active_tails=1");

        // Now acquire_worker() MUST prefer worker B (inflight=0, active_tails=0 -> load_score=0)
        // over worker A (inflight=0, active_tails=1 -> load_score=1)!
        auto lease_b = pool->acquire_worker();
        require(static_cast<bool>(lease_b), "acquire worker B");
        require(lease_b.get() != worker_a,
                "GenerationPool::select_best_worker_locked must prefer lower (inflight + "
                "active_tails)");
        lease_b.release();

        // Request drain with generous deadline: worker A MUST stay alive while active_tails == 1!
        pool->request_drain(std::chrono::milliseconds(4000));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        require(!worker_a->exited() && !worker_a->is_idle(),
                "draining pool must keep worker A alive while active_tails == 1");

        // Release worker A's tail -> active_tails drops 1 -> 0 -> wakes pump_loop -> pool drains
        // cleanly well before the 4s deadline!
        {
            Command rel;
            rel.type = CommandType::kBeginRequest;
            rel.request_id = 102;
            rel.method = "GET";
            rel.url = "http://example.local/release-data-tail";
            rel.end_request = true;
            require(worker_a->submit(std::move(rel)), "submit release-data-tail");
        }
        const auto drain_start = std::chrono::steady_clock::now();
        std::string wait_err;
        require(pool->wait(&wait_err), "pool drain must complete cleanly");
        const auto drain_elapsed = std::chrono::steady_clock::now() - drain_start;
        require(drain_elapsed < std::chrono::milliseconds(2000),
                "releasing active_tails must wake pool drain immediately");
    }
}

// ============================================================================
// Gate 3: [G-MW-ExitDispatchLeaseOwnership]
// ============================================================================
void test_exit_dispatch_lease_ownership(const char* worker_path) {
    const std::string bundle = R"JS(
export default {
  async fetch(request, env, ctx) {
    const url = new URL(request.url);
    if (url.pathname === '/tail') {
      ctx.waitUntil(new Promise((r) => setTimeout(r, 5000)));
      return new Response('tail');
    }
    if (url.pathname === '/slow') {
      await new Promise((r) => setTimeout(r, 5000));
      return new Response('slow');
    }
    return new Response('ok');
  }
};
)JS";

    auto run_exit_lease_case = [&](bool test_submit_begin_after_exit) {
        auto exec = std::make_shared<WorkerExecutor>();
        std::string err;
        require(exec->start(make_mw_factory(worker_path, bundle, 5000, 16, 16, 5000, true), &err),
                "start exit-lease worker: " + err);

        // Start 1 active tail + 1 inflight HTTP request + 1 active probe so all Worker-owned
        // counters are non-zero before EXIT!
        {
            Command tail_cmd;
            tail_cmd.type = CommandType::kBeginRequest;
            tail_cmd.request_id = 1;
            tail_cmd.method = "GET";
            tail_cmd.url = "http://example.local/tail";
            tail_cmd.end_request = true;
            require(exec->submit(std::move(tail_cmd)), "submit /tail");
            require(wait_for([&] { return exec->active_tails() == 1; },
                             std::chrono::milliseconds(3000)),
                    "wait active_tails == 1");
        }
        {
            Command slow_cmd;
            slow_cmd.type = CommandType::kBeginRequest;
            slow_cmd.request_id = 2;
            slow_cmd.method = "GET";
            slow_cmd.url = "http://example.local/slow";
            slow_cmd.end_request = true;
            require(exec->submit(std::move(slow_cmd)), "submit /slow");
        }
        exec->submit_probe("http://example.local/slow");
        require(
            wait_for([&] { return exec->inflight() == 1 && exec->active_probe_occupancy() == 1; },
                     std::chrono::milliseconds(3000)),
            "wait inflight=1 and probe=1");

        // Acquire a DispatchLease BEFORE worker EXIT!
        // request_claims_ == 2 (1 inflight + 1 pending_dispatch), pending_dispatches_ == 1.
        auto lease = std::make_unique<GenerationPool::DispatchLease>(exec);
        require(exec->pending_dispatches() == 1 && exec->active_http_requests() == 2,
                "pre-exit claims must equal inflight(1) + pending_dispatches(1)");

        // Trigger worker EXIT while lease is still held!
        exec->stop_and_join();
        require(exec->exited(), "worker must have exited");

        // Ownership-based EXIT settlement: Worker-owned mirrors are 0, adopted inflight (1) was
        // subtracted, and the still-held DispatchLease keeps request_claims_ == 1 (NOT 0)!
        require(exec->active_tails() == 0, "active_tails must be 0 after EXIT");
        require(exec->active_probe_occupancy() == 0, "active_probe_occupancy must be 0 after EXIT");
        require(exec->inflight() == 0, "inflight must be 0 after EXIT");
        require(exec->pending_dispatches() == 1, "pending_dispatches must stay 1 while lease held");
        require(exec->active_http_requests() == 1,
                "request_claims must preserve DispatchLease claim across EXIT");

        if (test_submit_begin_after_exit) {
            // (2) Post-exit rejected submit_begin_from_dispatch() returns false and releases the
            // single DispatchLease claim cleanly without UINT64_MAX underflow!
            Command late;
            late.type = CommandType::kBeginRequest;
            late.request_id = 3;
            late.method = "GET";
            late.url = "http://example.local/ok";
            late.end_request = true;
            require(!lease->submit_begin(std::move(late)),
                    "submit_begin after EXIT must return false");
            lease.reset();
        } else {
            // (1) Late ~DispatchLease() destruction releases the single claim cleanly!
            lease.reset();
        }

        require(exec->pending_dispatches() == 0, "pending_dispatches must be 0 after lease return");
        require(exec->active_http_requests() == 0,
                "request_claims must be 0 after lease return (never UINT64_MAX underflow)");
        require(exec->is_idle(), "executor must be idle after EXIT + lease return");
    };

    run_exit_lease_case(/*test_submit_begin_after_exit=*/false);
    run_exit_lease_case(/*test_submit_begin_after_exit=*/true);
}

// ============================================================================
// Gate 4: Worker-terminated requests must return both canceled_ and
// owner_canceled_ sets to zero (no stale ID retention after app errors).
// ============================================================================
void test_worker_error_does_not_leak_cancel_sets(const char* worker_path) {
    const std::string bundle = R"JS(
export default {
  async fetch(request) {
    const url = new URL(request.url);
    if (url.pathname === '/throw') {
      throw new Error('app-error');
    }
    return new Response('healthy-sibling');
  },
};
)JS";
    WorkerExecutor exec;
    std::string err;
    require(exec.start(make_mw_factory(worker_path, bundle, /*tail_timeout_ms=*/5000,
                                       /*max_active_tails=*/16, /*max_inflight=*/16,
                                       /*timeout_ms=*/5000, /*enable_module_worker=*/true),
                       &err),
            "start cancel-set regression worker: " + err);
    require(exec.module_worker_enabled(), "module_worker_enabled must be true");

    std::mutex ev_mu;
    std::vector<WorkerEvent> events;

    // 1. Failing request settled by worker error.
    const SyncHttpResponse failed = send_and_wait_http(&exec, 101, "/throw", &ev_mu, &events);
    require(failed.failed, "failing request must report terminal failure");

    // Simulate a late Host cancel racing after the worker already retired req 101:
    // mark_canceled() must NOT re-register an already-terminated ID.
    exec.mark_canceled(101);
    Command late_cancel;
    late_cancel.type = CommandType::kCancel;
    late_cancel.request_id = 101;
    require(exec.submit(std::move(late_cancel)), "submit late cancel for already-terminated req");

    // 2. Healthy sibling request on the same long-lived Module Worker.
    const SyncHttpResponse healthy = send_and_wait_http(&exec, 102, "/ok", &ev_mu, &events);
    require(healthy.ended && healthy.status == 200 && healthy.body == "healthy-sibling",
            "healthy sibling request failed after app error");

    // 3. Both cancel sets must return to 0 once retire_pending_ drains.
    const bool reclaimed = wait_for(
        [&] {
            return exec.canceled_set_size_for_test() == 0 &&
                   exec.owner_canceled_set_size_for_test() == 0 && exec.is_idle();
        },
        std::chrono::milliseconds(3000));
    require(reclaimed,
            "cancel sets retained stale entries after worker error + healthy sibling: canceled=" +
                std::to_string(exec.canceled_set_size_for_test()) +
                " owner_canceled=" + std::to_string(exec.owner_canceled_set_size_for_test()));

    exec.stop_and_join();
}

// ============================================================================
// Gate 5: Concurrent retire_terminal_requests() and worker exit (wake pipe
// close) must stay race-free under TSan.
// ============================================================================
void test_retire_terminal_requests_concurrent_with_exit(const char* worker_path) {
    const std::string bundle = R"JS(
export default {
  fetch() {
    return new Response('ok');
  },
};
)JS";
    for (int iter = 0; iter < 24; ++iter) {
        WorkerExecutor exec;
        std::string err;
        require(exec.start(make_mw_factory(worker_path, bundle, /*tail_timeout_ms=*/5000,
                                           /*max_active_tails=*/16, /*max_inflight=*/16,
                                           /*timeout_ms=*/5000, /*enable_module_worker=*/true),
                           &err),
                "start retire-vs-exit worker: " + err);

        std::mutex ev_mu;
        std::vector<WorkerEvent> events;
        const SyncHttpResponse resp = send_and_wait_http(
            &exec, static_cast<std::uint64_t>(200 + iter), "/ok", &ev_mu, &events);
        require(resp.ended && resp.status == 200, "retire-vs-exit warmup request failed");

        std::atomic<bool> go{false};
        std::thread retirer([&] {
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (std::uint64_t j = 0; j < 64; ++j) {
                exec.retire_terminal_request(10000u + static_cast<std::uint64_t>(iter) * 100u + j);
            }
        });
        go.store(true, std::memory_order_release);
        exec.stop_and_join();
        retirer.join();
        require(exec.exited(), "retire-vs-exit worker must report exited");
        require(exec.is_idle(), "retire-vs-exit worker must be idle after stop_and_join");
    }
}

// ============================================================================
// Gate 6: A Module Worker request that receives BOTH client/owner cancel AND
// debugger termination (kInspectorOpRequestTerminated + kError) must reclaim
// its debugger termination marker even on the suppressed_owner_cancel early
// return path.
// ============================================================================
void test_owner_cancel_plus_debugger_terminate_reclaims_marker() {
#if !defined(_WIN32)
    int fds[2] = {-1, -1};
    require(make_socket_pair(fds), "socketpair owner-cancel+debugger-terminate");
    workerlet_worker* w = nullptr;
    const uint32_t caps =
        WORKERLET_PROTOCOL_CAP_DUPLEX_CHANNEL | WORKERLET_PROTOCOL_CAP_UPGRADE |
        WORKERLET_PROTOCOL_CAP_CHANNEL_LAYOUT_A2 | WORKERLET_PROTOCOL_CAP_CHANNEL_CONFIRM |
        WORKERLET_PROTOCOL_CAP_CHANNEL_CLOSE_FINAL | WORKERLET_PROTOCOL_CAP_CONNECTION_LIFETIME |
        WORKERLET_PROTOCOL_CAP_MODULE_WORKER | workerlet::protocol::kCapInspector;
    require(workerlet::inspector::adopt_socket_for_test(
                fds[0], caps, 65536, /*protocol_ready=*/true, &w,
                /*request_timeout_ms=*/5000) == WORKERLET_OK &&
                w != nullptr,
            "adopt socket for owner-cancel+debugger-terminate test");

    WorkerExecutor exec;
    std::string err;
    require(exec.adopt(w, &err), "adopt executor: " + err);
    require(exec.module_worker_enabled(), "adopted executor must have module_worker_enabled");

    const auto write_all_peer = [](int fd, const std::vector<uint8_t>& buf) {
        size_t off = 0;
        while (off < buf.size()) {
            const ssize_t n = write(fd, buf.data() + off, buf.size() - off);
            if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            require(n > 0, "peer socket write failed");
            off += static_cast<size_t>(n);
        }
    };

    workerlet::protocol::Parser peer_parser;
    const auto drain_peer_frame = [&peer_parser](int fd, uint16_t expected_type,
                                                 uint64_t expected_id) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
        uint8_t chunk[4096];
        while (std::chrono::steady_clock::now() < deadline) {
            workerlet::protocol::Frame f;
            while (peer_parser.next(&f) == workerlet::protocol::kParseFrame) {
                if (f.type == expected_type && f.request_id == expected_id) {
                    return;
                }
            }
            const ssize_t n = read(fd, chunk, sizeof(chunk));
            if (n > 0) {
                require(peer_parser.append(chunk, static_cast<size_t>(n)), "peer parser append");
                continue;
            }
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }
            require(false, "peer socket closed unexpectedly");
        }
        require(false, "timed out waiting for peer frame");
    };

    for (uint64_t req_id = 301; req_id <= 303; ++req_id) {
        Command begin;
        begin.type = CommandType::kBeginRequest;
        begin.request_id = req_id;
        begin.method = "GET";
        begin.url = "http://example.local/spin";
        begin.end_request = true;
        require(exec.submit(std::move(begin)), "submit begin for owner-cancel+debugger-terminate");
        drain_peer_frame(fds[1], workerlet::protocol::kRequestHead, req_id);

        // Owner cancels while the request is wire-transmitted (Path B sets owner_canceled_).
        exec.mark_canceled(req_id);
        Command cancel;
        cancel.type = CommandType::kCancel;
        cancel.request_id = req_id;
        require(exec.submit(std::move(cancel)),
                "submit cancel for owner-cancel+debugger-terminate");
        drain_peer_frame(fds[1], workerlet::protocol::kCancel, req_id);

        // Worker concurrently emits kInspectorOpRequestTerminated + kError("execution terminated").
        workerlet::protocol::InspectorControlPayload ctrl;
        ctrl.op = workerlet::protocol::kInspectorOpRequestTerminated;
        ctrl.terminated_request_id = req_id;
        workerlet::protocol::Frame ctrl_frame;
        ctrl_frame.type = workerlet::protocol::kInspectorControl;
        ctrl_frame.flags = 0;
        ctrl_frame.request_id = 0;
        require(workerlet::protocol::encode_inspector_control(ctrl, &ctrl_frame.payload),
                "encode kInspectorOpRequestTerminated");
        std::vector<uint8_t> wire;
        require(workerlet::protocol::encode(ctrl_frame, &wire), "encode ctrl frame");
        write_all_peer(fds[1], wire);

        const std::string err_text = "execution terminated";
        workerlet::protocol::Frame err_frame;
        err_frame.type = workerlet::protocol::kError;
        err_frame.flags = 0;
        err_frame.request_id = req_id;
        err_frame.payload.assign(err_text.begin(), err_text.end());
        wire.clear();
        require(workerlet::protocol::encode(err_frame, &wire), "encode error frame");
        write_all_peer(fds[1], wire);

        require(wait_for([&] { return exec.inflight() == 0 && exec.is_idle(); },
                         std::chrono::milliseconds(3000)),
                "wait idle after owner-cancel+debugger-terminate");
    }

    require(exec.inflight() == 0, "inflight must be 0");
    require(exec.canceled_set_size_for_test() == 0, "canceled_ must be 0");
    require(exec.owner_canceled_set_size_for_test() == 0, "owner_canceled_ must be 0");
    require(exec.inspector_terminated_requests_size_for_test() == 0,
            "inspector_terminated_requests_ must retain 0 markers after owner-canceled debugger "
            "termination, got " +
                std::to_string(exec.inspector_terminated_requests_size_for_test()));

    close(fds[1]);
    exec.stop_and_join();
#endif
}

} // namespace

int main(int argc, char** argv) {
    require(argc > 1 && argv[1][0] != '\0', "worker path argument required");
    bool with_inspector = false;
    for (int i = 2; i < argc; ++i) {
        if (std::strcmp(argv[i], "--with-inspector") == 0) {
            with_inspector = true;
        }
    }
    test_local_cancel_dual_path_and_watchdog(argv[1], with_inspector);
    test_health_probe_tail_and_pool_scheduling(argv[1]);
    test_exit_dispatch_lease_ownership(argv[1]);
    test_worker_error_does_not_leak_cancel_sets(argv[1]);
    test_retire_terminal_requests_concurrent_with_exit(argv[1]);
    test_owner_cancel_plus_debugger_terminate_reclaims_marker();
    std::printf("PASS: module_worker_host_lifecycle\n");
    return 0;
}
