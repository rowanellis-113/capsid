// Permanent regression suite for [G-P2-1-PreFlushShutdown] (single-worker-cdp.md §7.4.4):
//   1a. Block first send at offset == 0, request shutdown, unblock line-644 flush:
//       peer sees op=5 -> accepted terminals -> kShutdown with 0 frames for the withdrawn request
//       (0 kRequestHead, 0 kCancel) and 0 dropped Lane 2 inspector messages.
//   1b. 1+-byte written partial-frame control: partial kRequestHead completes intact, followed by
//       op=5 -> kCancel -> kShutdown.
//   2a. Pre-fill 8 MiB byte window before closing Host pause gate (op=11 Paused), then shut down
//       without frontend resume: peer receives op=5 on Lane 0, sends op=14 ack, and receives every
//       accepted terminal once before kShutdown.
//   2b. Pre-fill 1,024-frame window before closing Host pause gate, then shut down without resume:
//       peer receives op=5, sends op=14 ack, receives terminals -> kShutdown.
//   2c. Paused-with-headroom shutdown without resume: client_shutting_down lifts inspector_paused
//       immediately and delivers op=5 -> terminals -> kShutdown.
//   2d. >= 3-window cumulative op=14 consumption ack ledger + monotonicity/over-ack
//       WORKERLET_PROTOCOL_ERROR enforcement.

#include "build_identity.h"
#include "workerlet/runtime.h"
#include "runtime/client_channel_state.h"
#include "runtime/client_inspector.h"
#include "host/worker_executor.h"
#include "worker/inspector_snapshot_queue.h"
#include "common/protocol.h"
#include "common/win32_compat.h"

#if !defined(_WIN32)
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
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

bool flush_all_with_idle_timeout(workerlet_worker* w, int idle_timeout_ms,
                                 std::string* out_reason = nullptr) {
    auto last_progress = std::chrono::steady_clock::now();
    for (;;) {
        size_t flushed_bytes = 0;
        const workerlet_result r = workerlet::client_flush_nonblocking(w, &flushed_bytes);
        if (r == WORKERLET_OK) {
            return true;
        }
        if (r != WORKERLET_WOULD_BLOCK) {
            if (out_reason) {
                *out_reason = "result=" + std::to_string(static_cast<int>(r));
            }
            return false;
        }
        const auto now = std::chrono::steady_clock::now();
        if (flushed_bytes > 0) {
            last_progress = now;
        }
        if (now - last_progress >= std::chrono::milliseconds(idle_timeout_ms)) {
            if (out_reason) {
                *out_reason = "idle_timeout_ms=" + std::to_string(idle_timeout_ms);
            }
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

bool make_socket_pair(int out_fds[2], int sndbuf_bytes = 0) {
#if defined(_WIN32)
    if (!workerlet::win32::create_socket_pair(out_fds)) {
        return false;
    }
    if (sndbuf_bytes > 0) {
        SOCKET s0 = static_cast<SOCKET>(_get_osfhandle(out_fds[0]));
        SOCKET s1 = static_cast<SOCKET>(_get_osfhandle(out_fds[1]));
        setsockopt(s0, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&sndbuf_bytes),
                   sizeof(sndbuf_bytes));
        setsockopt(s1, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&sndbuf_bytes),
                   sizeof(sndbuf_bytes));
    }
    return workerlet::win32::set_socket_nonblocking(out_fds[0]) &&
           workerlet::win32::set_socket_nonblocking(out_fds[1]);
#else
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, out_fds) != 0) {
        return false;
    }
    if (sndbuf_bytes > 0) {
        (void)setsockopt(out_fds[0], SOL_SOCKET, SO_SNDBUF, &sndbuf_bytes, sizeof(sndbuf_bytes));
        (void)setsockopt(out_fds[1], SOL_SOCKET, SO_RCVBUF, &sndbuf_bytes, sizeof(sndbuf_bytes));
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

ssize_t peer_send_all(int fd, const uint8_t* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
#if defined(_WIN32)
        ssize_t n = workerlet::win32::send_fd(fd, data + sent, len - sent, 0);
#else
        ssize_t n = send(fd, data + sent, len - sent, MSG_NOSIGNAL);
#endif
        if (n > 0) {
            sent += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        return -1;
    }
    return static_cast<ssize_t>(sent);
}

bool peer_send_frame(int fd, const workerlet::protocol::Frame& f) {
    std::vector<uint8_t> wire;
    if (!workerlet::protocol::encode(f, &wire)) {
        return false;
    }
    return peer_send_all(fd, wire.data(), wire.size()) == static_cast<ssize_t>(wire.size());
}

bool peer_send_pause_state(int fd, uint64_t target_id, uint8_t st) {
    workerlet::protocol::InspectorControlPayload ctrl;
    ctrl.op = workerlet::protocol::kInspectorOpPauseStateChanged;
    ctrl.pause_state = st;
    workerlet::protocol::Frame f;
    f.type = workerlet::protocol::kInspectorControl;
    f.flags = 0;
    f.request_id = target_id;
    require(workerlet::protocol::encode_inspector_control(ctrl, &f.payload), "encode pause state");
    return peer_send_frame(fd, f);
}

bool peer_send_consumption_ack(int fd, uint64_t bytes, uint64_t frames) {
    workerlet::protocol::InspectorControlPayload ctrl;
    ctrl.op = workerlet::protocol::kInspectorOpRuntimeConsumptionAck;
    ctrl.cumulative_consumed_bytes = bytes;
    ctrl.cumulative_consumed_frames = frames;
    workerlet::protocol::Frame f;
    f.type = workerlet::protocol::kInspectorControl;
    f.flags = 0;
    f.request_id = 0;
    require(workerlet::protocol::encode_inspector_control(ctrl, &f.payload), "encode ack");
    return peer_send_frame(fd, f);
}

bool peer_read_frames_until(
    int fd, workerlet::protocol::Parser* parser, std::vector<workerlet::protocol::Frame>* out,
    const std::function<bool(const std::vector<workerlet::protocol::Frame>&)>& stop_pred,
    int timeout_ms = 5000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    uint8_t buf[65536];
    while (std::chrono::steady_clock::now() < deadline) {
        for (;;) {
            workerlet::protocol::Frame f;
            const auto res = parser->next(&f);
            if (res == workerlet::protocol::kParseError) {
                return false;
            }
            if (res == workerlet::protocol::kParseNeedMore) {
                break;
            }
            out->push_back(std::move(f));
            if (stop_pred(*out)) {
                return true;
            }
        }
#if defined(_WIN32)
        ssize_t n = workerlet::win32::read_fd(fd, buf, sizeof(buf));
#else
        ssize_t n = read(fd, buf, sizeof(buf));
#endif
        if (n > 0) {
            require(parser->append(buf, static_cast<size_t>(n)), "peer parser append");
            continue;
        }
        if (n == 0) {
            return stop_pred(*out);
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }
        return false;
    }
    return stop_pred(*out);
}

bool is_op5_shutdown_prepare(const workerlet::protocol::Frame& f) {
    if (f.type != workerlet::protocol::kInspectorControl || f.request_id != 0 || f.flags != 0) {
        return false;
    }
    workerlet::protocol::InspectorControlPayload ctrl;
    std::string err;
    return workerlet::protocol::decode_inspector_control(f.payload.data(), f.payload.size(), &ctrl,
                                                         &err) &&
           ctrl.op == workerlet::protocol::kInspectorOpShutdownPrepare;
}

// 1a + 1b: Direct client + WorkerExecutor pre-flush shutdown with offset == 0 withdrawal AND
// >= 1-byte partial-frame completion control.
void test_preflush_zero_byte_withdrawal_and_partial_control() {
    namespace p = workerlet::protocol;
    // --- Part 1a: offset == 0 withdrawal at WorkerExecutor::worker_thread_main() line 639 ---
    {
        int fds[2] = {-1, -1};
        require(make_socket_pair(fds, 8192), "make_socket_pair 1a");
        workerlet_worker* w = nullptr;
        require(workerlet::inspector::adopt_socket_for_test(
                    fds[0], p::kCapInspector, 16u * 1024u * 1024u, true, &w) == WORKERLET_OK,
                "adopt_socket_for_test 1a");

        // Send request 100 first so it is a legitimately inflight request whose kCancel is an
        // accepted terminal.
        require(workerlet_worker_begin_bodyless_request(w, 100, "GET", "http://127.0.0.1/r100",
                                                        nullptr, 0) == WORKERLET_OK,
                "begin req 100");
        require(workerlet::client_flush_nonblocking(w, nullptr) == WORKERLET_OK, "flush req 100");

        // Saturate the kernel send buffer with valid kMemoryMetricsRequest frames until a frame
        // lands at EAGAIN so we can align cleanly, OR queue a large kInspectorMessage to fill the
        // buffer until flush returns WOULD_BLOCK, leaving the NEXT queued kRequestHead(101)
        // completely unwritten at offset == 0!
        std::vector<uint8_t> filler(32768, 'A');
        size_t filler_msgs = 0;
        while (filler_msgs < 256) {
            require(workerlet::inspector::send_message(w, 0, 1, filler.data(), filler.size()) ==
                        WORKERLET_OK,
                    "queue filler msg");
            size_t flushed = 0;
            const workerlet_result fr = workerlet::client_flush_nonblocking(w, &flushed);
            filler_msgs++;
            if (fr == WORKERLET_WOULD_BLOCK) {
                break;
            }
            require(fr == WORKERLET_OK, "filler flush must not fail");
        }
        require(filler_msgs < 256, "socket send buffer must saturate under backpressure");

        // Now queue request 101 (offset == 0 in runtime_lane_) AND an extra Lane 2 message.
        // Because the socket is full and a filler frame is currently stalled (or finished right at
        // the boundary), request 101 has 0 bytes written on the wire.
        require(workerlet_worker_begin_bodyless_request(w, 101, "GET", "http://127.0.0.1/r101",
                                                        nullptr, 0) == WORKERLET_OK,
                "begin req 101 at offset 0");
        const char* dropped_cdp = "{\"id\":99,\"method\":\"Runtime.evaluate\"}";
        require(workerlet::inspector::send_message(w, 0, 1,
                                                   reinterpret_cast<const uint8_t*>(dropped_cdp),
                                                   std::strlen(dropped_cdp)) == WORKERLET_OK,
                "queue trailing Lane 2 msg");

        // Verify direct pre-flush shutdown via WorkerExecutor: adopt w into WorkerExecutor,
        // submit accepted terminal kCancel(100) + kShutdown, then unblock the peer reader.
        workerlet::host::WorkerExecutor exec;
        std::string err;
        require(exec.adopt(w, &err), "exec.adopt 1a: " + err);

        workerlet::host::Command cancel100;
        cancel100.type = workerlet::host::CommandType::kCancel;
        cancel100.request_id = 100;
        require(exec.submit(std::move(cancel100)), "submit cancel 100");
        exec.request_shutdown();

        // Give the executor a moment to hit line 639 prepare_worker_shutdown before peer drains.
        std::this_thread::sleep_for(std::chrono::milliseconds(30));

        p::Parser parser;
        std::vector<p::Frame> frames;
        require(peer_read_frames_until(fds[1], &parser, &frames,
                                       [](const std::vector<p::Frame>& fs) {
                                           return !fs.empty() && fs.back().type == p::kShutdown;
                                       }),
                "peer must receive kShutdown in 1a");

        // Close peer socket cleanly so executor exits.
        close(fds[1]);
        exec.stop_and_join();

        int idx_op5 = -1;
        int idx_cancel100 = -1;
        int idx_shutdown = -1;
        int req101_frames = 0;
        int dropped_cdp_seen = 0;
        for (size_t i = 0; i < frames.size(); ++i) {
            const auto& f = frames[i];
            if (f.request_id == 101) {
                req101_frames++;
            }
            if (is_op5_shutdown_prepare(f)) {
                require(idx_op5 == -1, "op=5 must appear at most once");
                idx_op5 = static_cast<int>(i);
            }
            if (f.type == p::kCancel && f.request_id == 100) {
                idx_cancel100 = static_cast<int>(i);
            }
            if (f.type == p::kShutdown) {
                idx_shutdown = static_cast<int>(i);
            }
            if (f.type == p::kInspectorMessage &&
                f.payload.size() >= 4 + std::strlen(dropped_cdp) &&
                std::memcmp(f.payload.data() + 4, dropped_cdp, std::strlen(dropped_cdp)) == 0) {
                dropped_cdp_seen++;
            }
        }
        require(req101_frames == 0,
                "offset==0 request 101 must be completely withdrawn (0 frames on wire)");
        require(dropped_cdp_seen == 0, "queued Lane 2 message must be cleared on shutdown prep");
        require(idx_op5 >= 0 && idx_cancel100 > idx_op5 && idx_shutdown > idx_cancel100,
                "wire order must be op=5 -> accepted terminal kCancel(100) -> kShutdown");
    }

    // --- Part 1b: offset >= 1 partial-write control ---
    {
        int fds[2] = {-1, -1};
        require(make_socket_pair(fds, 8192), "make_socket_pair 1b");
        workerlet_worker* w = nullptr;
        require(workerlet::inspector::adopt_socket_for_test(
                    fds[0], p::kCapInspector, 16u * 1024u * 1024u, true, &w) == WORKERLET_OK,
                "adopt_socket_for_test 1b");

        // Use a deterministic 16-byte write budget so kRequestHead(200) writes exactly 16 bytes
        // (>= 1 byte, < 24-byte header) and stalls mid-frame on every platform (Linux, macOS,
        // Windows) regardless of OS loopback socket buffer sizing.
        const uint64_t partial_req_id = 200;
        workerlet::inspector::set_write_budget_for_test(w, true, 16);
        require(workerlet_worker_begin_request(w, partial_req_id, "POST", "http://127.0.0.1/big",
                                               nullptr, 0) == WORKERLET_OK,
                "begin partial req 200");
        size_t flushed = 0;
        const workerlet_result fr = workerlet::client_flush_nonblocking(w, &flushed);
        require(fr == WORKERLET_WOULD_BLOCK && flushed == 16,
                "must observe exact 16-byte partial write of kRequestHead");

        // Also queue an unwritten kRequestEnd follow-up for partial_req_id (must be dropped when
        // cancel/shutdown runs) and an unwritten request 999 (must be withdrawn at offset == 0).
        require(workerlet_worker_end_request(w, partial_req_id) == WORKERLET_OK,
                "queue unwritten kRequestEnd for partial req 200");
        require(workerlet_worker_begin_bodyless_request(w, 999, "GET", "http://127.0.0.1/r999",
                                                        nullptr, 0) == WORKERLET_OK,
                "begin unwritten req 999");

        require(workerlet::inspector::prepare_worker_shutdown(w) == WORKERLET_OK,
                "prepare_worker_shutdown 1b");
        require(workerlet_worker_cancel(w, partial_req_id) == WORKERLET_OK,
                "cancel partially written request");
        require(workerlet_worker_shutdown(w) == WORKERLET_OK, "queue kShutdown 1b");

        // Lift write cap and flush concurrently while peer drains everything.
        workerlet::inspector::set_write_budget_for_test(w, false, 0);
        std::atomic<bool> flush_done{false};
        std::thread flusher([&]() {
            while (!flush_done.load()) {
                size_t bytes = 0;
                const workerlet_result fl = workerlet::client_flush_nonblocking(w, &bytes);
                if (fl == WORKERLET_OK) {
                    flush_done.store(true);
                    break;
                }
                require(fl == WORKERLET_WOULD_BLOCK, "flusher 1b failed");
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });

        p::Parser parser;
        std::vector<p::Frame> frames;
        require(peer_read_frames_until(fds[1], &parser, &frames,
                                       [](const std::vector<p::Frame>& fs) {
                                           return !fs.empty() && fs.back().type == p::kShutdown;
                                       }),
                "peer must parse intact partial kRequestHead + op=5 + kCancel + kShutdown");
        flusher.join();
        close(fds[1]);
        workerlet_worker_destroy(w);

        int idx_partial_head = -1;
        int idx_op5 = -1;
        int idx_cancel = -1;
        int idx_shutdown = -1;
        int req999_frames = 0;
        for (size_t i = 0; i < frames.size(); ++i) {
            const auto& f = frames[i];
            if (f.request_id == 999) {
                req999_frames++;
            }
            if (f.type == p::kRequestHead && f.request_id == partial_req_id) {
                idx_partial_head = static_cast<int>(i);
            }
            if (is_op5_shutdown_prepare(f)) {
                idx_op5 = static_cast<int>(i);
            }
            if (f.type == p::kCancel && f.request_id == partial_req_id) {
                idx_cancel = static_cast<int>(i);
            }
            if (f.type == p::kShutdown) {
                idx_shutdown = static_cast<int>(i);
            }
        }
        require(req999_frames == 0, "unwritten req 999 must be withdrawn in 1b");
        require(idx_partial_head >= 0 && idx_op5 == idx_partial_head + 1 && idx_cancel > idx_op5 &&
                    idx_shutdown > idx_cancel,
                "1b must finish partial kRequestHead -> op=5 -> kCancel -> kShutdown");
    }
}

// 2a / 2b / 2c: Pre-filled 8 MiB byte window, pre-filled 1,024-frame window, and paused-with-
// headroom shutdown without frontend resume.
void test_prefilled_windows_and_paused_shutdown_without_resume() {
    namespace p = workerlet::protocol;

    auto run_window_case = [](const char* label, bool fill_8mib_bytes, bool fill_1024_frames) {
        int fds[2] = {-1, -1};
        require(make_socket_pair(fds, 0), std::string("socketpair ") + label);
        workerlet_worker* w = nullptr;
        require(workerlet::inspector::adopt_socket_for_test(
                    fds[0], p::kCapInspector, 16u * 1024u * 1024u, true, &w) == WORKERLET_OK,
                std::string("adopt ") + label);

        // Background peer reads frames continuously so the socket never blocks during pre-fill,
        // tracks consumed bytes/frames, pauses Host via op=11, and when it receives op=5
        // (kShutdownPrepare) it sends op=11 (Running) + op=14 (kRuntimeConsumptionAck) WITHOUT
        // any frontend Debugger.resume, then verifies accepted terminal kCancel arrives before
        // kShutdown!
        std::atomic<bool> prefill_done{false};
        std::atomic<bool> peer_ok{false};
        std::atomic<int> peer_op5_count{0};
        std::atomic<int> peer_cancel_before_shutdown{0};
        std::string peer_exit_reason = "unknown";
        std::thread peer([&]() {
            p::Parser parser;
            uint64_t consumed_bytes = 0;
            uint64_t consumed_frames = 0;
            bool saw_op5 = false;
            bool saw_cancel = false;
            bool saw_shutdown = false;
            uint8_t buf[65536];
            auto last_prefill_progress = std::chrono::steady_clock::now();
            bool shutdown_timer_started = false;
            std::chrono::steady_clock::time_point shutdown_deadline{};
            while (!saw_shutdown) {
                const auto now = std::chrono::steady_clock::now();
                if (!prefill_done.load(std::memory_order_acquire)) {
                    if (now - last_prefill_progress >= std::chrono::seconds(5)) {
                        peer_exit_reason = "prefill_stall_timeout";
                        break;
                    }
                } else {
                    if (!shutdown_timer_started) {
                        shutdown_timer_started = true;
                        shutdown_deadline = now + std::chrono::seconds(10);
                    }
                    if (now >= shutdown_deadline) {
                        peer_exit_reason = "shutdown_timeout";
                        break;
                    }
                }
                for (;;) {
                    p::Frame f;
                    const auto res = parser.next(&f);
                    if (res == p::kParseError) {
                        peer_exit_reason = "parse_error";
                        close(fds[1]);
                        return;
                    }
                    if (res == p::kParseNeedMore) {
                        break;
                    }
                    if (f.type == p::kInspectorControl) {
                        if (is_op5_shutdown_prepare(f)) {
                            saw_op5 = true;
                            peer_op5_count.fetch_add(1);
                            // Cooperative worker unblocks on op=5 without frontend resume:
                            require(peer_send_pause_state(fds[1], 0, p::kInspectorStateRunning),
                                    "peer send Running");
                            if (consumed_frames > 0) {
                                require(peer_send_consumption_ack(fds[1], consumed_bytes,
                                                                  consumed_frames),
                                        "peer send op=14 ack");
                            }
                        }
                    } else if (f.type == p::kShutdown) {
                        saw_shutdown = true;
                        peer_exit_reason = "ok";
                        break;
                    } else {
                        consumed_bytes += p::kHeaderSize + f.payload.size();
                        consumed_frames += 1;
                        if (f.type == p::kCancel && f.request_id == 1) {
                            if (saw_op5 && !saw_shutdown) {
                                saw_cancel = true;
                                peer_cancel_before_shutdown.fetch_add(1);
                            }
                        }
                        if (saw_op5) {
                            require(
                                peer_send_consumption_ack(fds[1], consumed_bytes, consumed_frames),
                                "peer post-op5 ack");
                        }
                    }
                }
                if (saw_shutdown) {
                    break;
                }
#if defined(_WIN32)
                ssize_t n = workerlet::win32::read_fd(fds[1], buf, sizeof(buf));
#else
                ssize_t n = read(fds[1], buf, sizeof(buf));
#endif
                if (n > 0) {
                    last_prefill_progress = std::chrono::steady_clock::now();
                    require(parser.append(buf, static_cast<size_t>(n)), "peer append");
                } else if (n == 0) {
                    peer_exit_reason = "peer_eof";
                    break;
                } else if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                } else {
                    peer_exit_reason = "read_errno=" + std::to_string(errno);
                    break;
                }
            }
            peer_ok.store(saw_op5 && saw_cancel && saw_shutdown);
            close(fds[1]);
        });

        auto require_flush = [](workerlet_worker* worker, const char* context) {
            std::string flush_reason;
            const bool flushed = flush_all_with_idle_timeout(worker, 2000, &flush_reason);
            require(flushed, std::string(context) + ": " + flush_reason);
        };

        // Request 1 stays inflight so we can send an accepted terminal kCancel(1) at shutdown.
        require(workerlet_worker_begin_bodyless_request(w, 1, "GET", "http://127.0.0.1/r1", nullptr,
                                                        0) == WORKERLET_OK,
                "begin req 1");
        require_flush(w, "flush req 1");

        if (fill_8mib_bytes) {
            std::string pad(60000, 'B');
            workerlet_header hdr = {};
            hdr.name = {reinterpret_cast<const uint8_t*>("x-fill"), 6};
            hdr.value = {reinterpret_cast<const uint8_t*>(pad.data()), pad.size()};
            uint64_t rid = 2;
            while (workerlet_worker_begin_bodyless_request(w, rid, "GET", "http://127.0.0.1/fill",
                                                           &hdr, 1) == WORKERLET_OK) {
                require_flush(w, "flush 8MiB prefill");
                rid++;
            }
            workerlet::inspector::RuntimeWindowStats stats;
            require(workerlet::inspector::get_runtime_window_stats(w, &stats), "stats 8MiB");
            require(stats.tx_bytes_total > 8u * 1024u * 1024u - 65536u,
                    "8 MiB byte window must be filled");
        } else if (fill_1024_frames) {
            uint64_t rid = 2;
            while (workerlet_worker_begin_bodyless_request(w, rid, "GET", "http://127.0.0.1/f",
                                                           nullptr, 0) == WORKERLET_OK) {
                require_flush(w, "flush 1024 prefill");
                rid++;
            }
            workerlet::inspector::RuntimeWindowStats stats;
            require(workerlet::inspector::get_runtime_window_stats(w, &stats), "stats 1024");
            require(stats.tx_frames_total == 1024u, "1,024-frame window must be exactly filled");
        }

        // Now peer closes the Host pause gate (op = 11 Paused).
        require(peer_send_pause_state(fds[1], 0, p::kInspectorStatePaused), "send op=11 Paused");
        // Pump next_event until inspector_paused == true.
        const auto pause_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (std::chrono::steady_clock::now() < pause_deadline) {
            workerlet_event ev = {};
            ev.struct_size = sizeof(ev);
            const workerlet_result r = workerlet_worker_next_event(w, &ev);
            require(r == WORKERLET_WOULD_BLOCK, "op=11 handled internally");
            workerlet::inspector::RuntimeWindowStats stats;
            require(workerlet::inspector::get_runtime_window_stats(w, &stats), "stats paused");
            if (stats.inspector_paused) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        workerlet::inspector::RuntimeWindowStats paused_stats;
        require(workerlet::inspector::get_runtime_window_stats(w, &paused_stats) &&
                    paused_stats.inspector_paused,
                std::string(label) + ": host pause gate must be closed");
        // Confirm new Lane 1 work is blocked while paused.
        require(workerlet_worker_begin_bodyless_request(w, 99999, "GET", "http://127.0.0.1/blocked",
                                                        nullptr, 0) == WORKERLET_WOULD_BLOCK,
                std::string(label) + ": paused host must block new Lane 1 requests");

        // Hand off to WorkerExecutor and submit accepted terminal kCancel(1) + shutdown WITHOUT
        // any frontend Debugger.resume.
        prefill_done.store(true, std::memory_order_release);
        workerlet::host::WorkerExecutor exec;
        std::string err;
        require(exec.adopt(w, &err), std::string("adopt exec ") + label + ": " + err);

        workerlet::host::Command cancel1;
        cancel1.type = workerlet::host::CommandType::kCancel;
        cancel1.request_id = 1;
        require(exec.submit(std::move(cancel1)), "submit cancel 1");
        exec.request_shutdown();
        exec.stop_and_join();
        peer.join();

        require(peer_op5_count.load() == 1,
                std::string(label) + ": op=5 must arrive once (peer=" + peer_exit_reason + ")");
        require(peer_cancel_before_shutdown.load() == 1,
                std::string(label) +
                    ": accepted terminal kCancel(1) must arrive once before "
                    "kShutdown (peer=" +
                    peer_exit_reason + ")");
        require(peer_ok.load(),
                std::string(label) +
                    ": cooperative peer shutdown check failed (peer=" + peer_exit_reason + ")");
    };

    run_window_case("8MiB-window-paused", true, false);
    run_window_case("1024-frame-window-paused", false, true);
    run_window_case("paused-with-headroom", false, false);
}

// 2d: >= 3-window cumulative op = 14 consumption ack ledger + over-ack / regression rejection.
void test_multi_window_op14_ledger_and_overack() {
    namespace p = workerlet::protocol;
    int fds[2] = {-1, -1};
    require(make_socket_pair(fds, 0), "socketpair 2d");
    workerlet_worker* w = nullptr;
    require(workerlet::inspector::adopt_socket_for_test(
                fds[0], p::kCapInspector, 16u * 1024u * 1024u, true, &w) == WORKERLET_OK,
            "adopt 2d");

    // Stream 3,300 frames (> 3 full 1,024-frame windows) while acknowledging in 256-frame batches.
    p::Parser peer_parser;
    uint64_t peer_bytes = 0;
    uint64_t peer_frames = 0;
    auto drain_peer_and_parse = [&]() {
        uint8_t buf[65536];
        for (;;) {
#if defined(_WIN32)
            ssize_t n = workerlet::win32::read_fd(fds[1], buf, sizeof(buf));
#else
            ssize_t n = read(fds[1], buf, sizeof(buf));
#endif
            if (n > 0) {
                require(peer_parser.append(buf, static_cast<size_t>(n)), "peer append 2d");
                continue;
            }
            break;
        }
        p::Frame f;
        while (peer_parser.next(&f) == p::kParseFrame) {
            peer_bytes += p::kHeaderSize + f.payload.size();
            peer_frames += 1;
        }
    };
    for (uint64_t i = 1; i <= 3300; ++i) {
        workerlet_result r = workerlet_worker_request_memory_metrics(w);
        if (r == WORKERLET_WOULD_BLOCK) {
            while (workerlet::client_flush_nonblocking(w, nullptr) == WORKERLET_WOULD_BLOCK) {
                drain_peer_and_parse();
            }
            drain_peer_and_parse();
            require(peer_send_consumption_ack(fds[1], peer_bytes, peer_frames), "send ack 2d");
            workerlet_event ev = {};
            ev.struct_size = sizeof(ev);
            require(workerlet_worker_next_event(w, &ev) == WORKERLET_WOULD_BLOCK,
                    "consume op=14 ack 2d");
            r = workerlet_worker_request_memory_metrics(w);
        }
        require(r == WORKERLET_OK, "memory metrics enqueue after op=14 ack");
        if ((i % 256u) == 0) {
            while (workerlet::client_flush_nonblocking(w, nullptr) == WORKERLET_WOULD_BLOCK) {
                drain_peer_and_parse();
            }
            drain_peer_and_parse();
        }
    }
    while (workerlet::client_flush_nonblocking(w, nullptr) == WORKERLET_WOULD_BLOCK) {
        drain_peer_and_parse();
    }
    drain_peer_and_parse();
    workerlet::inspector::RuntimeWindowStats stats;
    require(workerlet::inspector::get_runtime_window_stats(w, &stats), "stats 2d");
    require(stats.tx_frames_total == 3300u && stats.acked_frames >= 3072u,
            "must traverse >= 3 full 1,024-frame windows");

    // Regression (acked_frames < previous acked_frames) -> WORKERLET_PROTOCOL_ERROR.
    require(peer_send_consumption_ack(fds[1], stats.acked_bytes, stats.acked_frames - 1),
            "send regressing ack");
    {
        workerlet_event ev = {};
        ev.struct_size = sizeof(ev);
        require(workerlet_worker_next_event(w, &ev) == WORKERLET_PROTOCOL_ERROR,
                "regressing op=14 ack must fail with WORKERLET_PROTOCOL_ERROR");
    }
    close(fds[1]);
    workerlet_worker_destroy(w);

    // Over-acknowledgement (acked_frames > tx_frames_total) -> WORKERLET_PROTOCOL_ERROR.
    require(make_socket_pair(fds, 0), "socketpair 2d-overack");
    w = nullptr;
    require(workerlet::inspector::adopt_socket_for_test(
                fds[0], p::kCapInspector, 16u * 1024u * 1024u, true, &w) == WORKERLET_OK,
            "adopt 2d-overack");
    require(workerlet_worker_request_memory_metrics(w) == WORKERLET_OK, "send 1 frame");
    require(peer_send_consumption_ack(fds[1], 24, 2), "send over-ack");
    {
        workerlet_event ev = {};
        ev.struct_size = sizeof(ev);
        require(workerlet_worker_next_event(w, &ev) == WORKERLET_PROTOCOL_ERROR,
                "over-acknowledgement op=14 must fail with WORKERLET_PROTOCOL_ERROR");
    }
    close(fds[1]);
    workerlet_worker_destroy(w);
}

bool peer_send_inspector_ready(int fd) {
    workerlet::protocol::InspectorControlPayload ctrl;
    ctrl.op = workerlet::protocol::kInspectorOpInspectorReady;
    ctrl.confirmed_capabilities = workerlet::protocol::kCapInspector;
    workerlet::protocol::Frame f;
    f.type = workerlet::protocol::kInspectorControl;
    f.flags = 0;
    f.request_id = 0;
    require(workerlet::protocol::encode_inspector_control(ctrl, &f.payload),
            "encode inspector ready");
    return peer_send_frame(fd, f);
}

bool peer_send_ready(int fd) {
    const std::string compat(WORKERLET_BUILD_COMPATIBILITY_ID);
    workerlet::protocol::Frame f;
    f.type = workerlet::protocol::kReady;
    f.flags = 0;
    f.request_id = 0;
    f.payload.assign(compat.begin(), compat.end());
    workerlet::protocol::append_u32(&f.payload, workerlet::protocol::kCapInspector);
    workerlet::protocol::append_u32(&f.payload, 0);
    return peer_send_frame(fd, f);
}

// 3. Startup readiness watchdog budget under inspector mode (F1 closure):
//   3a. Ordinary --inspect (no Waiting/Paused): exceeding ready_timeout fails with READY timeout.
//   3b. --inspect-wait / --inspect-brk waiting LONGER than ready_timeout + fast init: succeeds.
//   3c. --inspect-wait / --inspect-brk resumes, then post-resume init exceeds remaining budget:
//       fails with READY timeout.
//   3d. Breakpoint pause during startup longer than ready_timeout + fast finish: succeeds.
void test_inspector_startup_readiness_watchdog() {
    namespace p = workerlet::protocol;
    const auto kTestBudget = std::chrono::milliseconds(350);

    auto run_case = [&](const char* label, bool expect_ready,
                        const std::function<void(int peer_fd)>& peer_script) {
        int fds[2] = {-1, -1};
        require(make_socket_pair(fds, 0), std::string("socketpair ") + label);

        std::thread peer([peer_fd = fds[1], &peer_script]() {
            peer_script(peer_fd);
            close(peer_fd);
        });

        workerlet::host::WorkerExecutor exec;
        exec.set_ready_timeout_for_test(kTestBudget);
        workerlet::host::WorkerExecutor::WorkerFactory factory =
            [client_fd = fds[0]](workerlet_worker** out_worker, std::string* err) -> bool {
            const workerlet_result r = workerlet::inspector::adopt_socket_for_test(
                client_fd, p::kCapInspector, 16u * 1024u * 1024u, /*protocol_ready=*/false,
                out_worker);
            if (r != WORKERLET_OK) {
                if (err) {
                    *err = "adopt_socket_for_test failed";
                }
                close(client_fd);
                return false;
            }
            return true;
        };

        std::string start_err;
        const bool ok = exec.start(factory, &start_err);
        exec.stop_and_join();
        peer.join();

        if (expect_ready) {
            require(ok, std::string(label) + " expected READY success, got error: " + start_err);
        } else {
            require(!ok, std::string(label) + " expected READY timeout failure, but succeeded");
            require(start_err.find("did not become READY in time") != std::string::npos,
                    std::string(label) + " expected READY timeout message, got: " + start_err);
        }
    };

    // 3a: Ordinary --inspect (kInspectorReady only, never Waiting/Paused) exceeds budget -> fail.
    run_case("3a-ordinary-inspect-timeout", /*expect_ready=*/false, [](int peer_fd) {
        require(peer_send_inspector_ready(peer_fd), "3a inspector ready");
        p::Parser parser;
        std::vector<p::Frame> frames;
        (void)peer_read_frames_until(
            peer_fd, &parser, &frames,
            [](const std::vector<p::Frame>& fs) {
                return !fs.empty() && fs.back().type == p::kShutdown;
            },
            3000);
    });

    // 3b: --inspect-wait / --inspect-brk waits 550ms (> 350ms budget), resumes, finishes in 30ms.
    run_case("3b-wait-longer-than-budget-then-ready", /*expect_ready=*/true, [](int peer_fd) {
        require(peer_send_inspector_ready(peer_fd), "3b inspector ready");
        require(peer_send_pause_state(peer_fd, 0, p::kInspectorStateWaiting), "3b waiting");
        std::this_thread::sleep_for(std::chrono::milliseconds(550));
        require(peer_send_pause_state(peer_fd, 0, p::kInspectorStateRunning), "3b running");
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        require(peer_send_ready(peer_fd), "3b ready");
        p::Parser parser;
        std::vector<p::Frame> frames;
        (void)peer_read_frames_until(
            peer_fd, &parser, &frames,
            [](const std::vector<p::Frame>& fs) {
                return !fs.empty() && fs.back().type == p::kShutdown;
            },
            3000);
    });

    // 3c: --inspect-wait resumes after 200ms, then module init hangs past remaining budget -> fail.
    run_case("3c-post-resume-init-exceeds-budget", /*expect_ready=*/false, [](int peer_fd) {
        require(peer_send_inspector_ready(peer_fd), "3c inspector ready");
        require(peer_send_pause_state(peer_fd, 0, p::kInspectorStateWaiting), "3c waiting");
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        require(peer_send_pause_state(peer_fd, 0, p::kInspectorStateRunning), "3c running");
        p::Parser parser;
        std::vector<p::Frame> frames;
        (void)peer_read_frames_until(
            peer_fd, &parser, &frames,
            [](const std::vector<p::Frame>& fs) {
                return !fs.empty() && fs.back().type == p::kShutdown;
            },
            3000);
    });

    // 3d: Breakpoint pause during startup lasts 550ms (> 350ms budget), resumes, finishes in 30ms.
    run_case("3d-startup-breakpoint-pause-then-ready", /*expect_ready=*/true, [](int peer_fd) {
        require(peer_send_inspector_ready(peer_fd), "3d inspector ready");
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        require(peer_send_pause_state(peer_fd, 0, p::kInspectorStatePaused), "3d paused");
        std::this_thread::sleep_for(std::chrono::milliseconds(550));
        require(peer_send_pause_state(peer_fd, 0, p::kInspectorStateRunning), "3d running");
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        require(peer_send_ready(peer_fd), "3d ready");
        p::Parser parser;
        std::vector<p::Frame> frames;
        (void)peer_read_frames_until(
            peer_fd, &parser, &frames,
            [](const std::vector<p::Frame>& fs) {
                return !fs.empty() && fs.back().type == p::kShutdown;
            },
            3000);
    });
}

// 3e. Bounded snapshot replay queue with small injected test budget (C2 closure):
//     verifies last admitted frame, first rejected frame -> definite 1013 disconnect with clean
//     partial-message purge, unaffected target recovery, bounded retained control frames, and
//     guaranteed op = 5 shutdown delivery even when both queues are 100% full.
void test_snapshot_deferred_queue_bounded_overflow_and_recovery() {
    namespace p = workerlet::protocol;
    using Queue = workerlet::InspectorSnapshotDeferredQueue;

    auto make_msg_frame = [](uint64_t target_id, uint32_t conn_seq, uint32_t flags,
                             const std::string& slice) {
        p::Frame f;
        f.type = p::kInspectorMessage;
        f.flags = flags;
        f.request_id = target_id;
        require(p::encode_inspector_message(conn_seq,
                                            reinterpret_cast<const uint8_t*>(slice.data()),
                                            slice.size(), &f.payload),
                "encode snapshot queue msg");
        return f;
    };

    auto make_ctrl_frame = [](uint64_t target_id, const p::InspectorControlPayload& ctrl) {
        p::Frame f;
        f.type = p::kInspectorControl;
        f.flags = 0;
        f.request_id = target_id;
        require(p::encode_inspector_control(ctrl, &f.payload), "encode snapshot queue ctrl");
        return f;
    };

    Queue::Budget small_budget;
    small_budget.max_message_frames = 3;
    small_budget.max_message_bytes = 256;
    small_budget.max_control_frames = 2;
    small_budget.max_control_bytes = 128;
    Queue q(small_budget);
    q.reserve_target(0);
    q.reserve_target(1);

    // 1. Unaffected Target 1 admits 1 message frame.
    p::Frame t1_msg1 = make_msg_frame(1, 10, p::kFlagStart | p::kFlagEnd, "{\"id\":1}");
    const size_t t1_msg1_bytes = p::kHeaderSize + t1_msg1.payload.size();
    require(q.push_message(std::move(t1_msg1)) == Queue::AdmitResult::kAdmitted,
            "C2: unaffected Target 1 msg1 must admit");

    // 2. Target 0 (conn_seq=1) admits a partial START fragment + middle fragment (3rd = last
    //    admitted frame at exact frame budget!).
    require(q.push_message(make_msg_frame(0, 1, p::kFlagStart, "{\"id\":2,")) ==
                Queue::AdmitResult::kAdmitted,
            "C2: Target 0 partial frag1 must admit");
    require(q.push_message(make_msg_frame(0, 1, 0, "\"method\":")) == Queue::AdmitResult::kAdmitted,
            "C2: Target 0 partial frag2 (last admitted frame) must admit");
    require(q.message_frames() == 3, "C2: queue must be at exact max_message_frames == 3");

    // 3. First rejected frame for Target 0 (conn_seq=1): definite overflow outcome, clean purge
    //    of Target 0's partial fragments, leaving unaffected Target 1 intact!
    require(q.push_message(make_msg_frame(0, 1, p::kFlagEnd, "\"Runtime.enable\"}")) ==
                Queue::AdmitResult::kOverflowedTarget,
            "C2: first rejected frame must return kOverflowedTarget");
    require(q.is_target_overflowed(0, 1), "C2: Target 0 gen 1 must be marked overflowed");
    require(q.message_frames() == 1 && q.message_bytes() == t1_msg1_bytes,
            "C2: partial fragments of overflowed Target 0 must be purged cleanly");

    // Further frames for the already-overflowed (0, 1) are cleanly dropped without consuming budget.
    require(q.push_message(make_msg_frame(0, 1, p::kFlagStart | p::kFlagEnd, "{\"id\":3}")) ==
                Queue::AdmitResult::kDroppedAlreadyOverflowed,
            "C2: subsequent frame for overflowed generation must be dropped cleanly");

    // Unaffected Target 1 can still admit a second message using the reclaimed budget!
    require(q.push_message(make_msg_frame(1, 10, p::kFlagStart | p::kFlagEnd, "{\"id\":2}")) ==
                Queue::AdmitResult::kAdmitted,
            "C2: unaffected Target 1 must recover and admit msg2");

    // New generation (conn_seq=2) on Target 0 clears overflow state and admits cleanly.
    p::InspectorControlPayload conn2;
    conn2.op = p::kInspectorOpClientConnected;
    conn2.conn_seq = 2;
    require(q.push_control(make_ctrl_frame(0, conn2), &conn2) == Queue::AdmitResult::kAdmitted,
            "C2: new gen connect control must admit");
    require(!q.is_target_overflowed(0, 2), "C2: new gen 2 must not inherit gen 1 overflow");
    require(q.overflow_disconnect_count() == 0,
            "C2: admitting gen 2 must supersede gen 1 overflow disconnect");
    require(q.push_message(make_msg_frame(0, 2, p::kFlagStart | p::kFlagEnd, "{\"id\":1}")) ==
                Queue::AdmitResult::kAdmitted,
            "C2: Target 0 gen 2 first command must admit cleanly");

    // Drain and verify exact entries & clean final accounting.
    std::vector<Queue::Entry> drained;
    Queue::Entry e;
    while (q.pop_front(&e)) {
        drained.push_back(std::move(e));
    }
    require(drained.size() == 4, "C2: expected t1_msg1, t1_msg2, conn2, t0_gen2_msg");
    require(drained[0].kind == Queue::EntryKind::kMessage && drained[0].target_id == 1,
            "C2: entry 0 must be unaffected Target 1 msg1");
    require(drained[1].kind == Queue::EntryKind::kMessage && drained[1].target_id == 1,
            "C2: entry 1 must be unaffected Target 1 msg2");
    require(drained[2].kind == Queue::EntryKind::kControl && drained[2].target_id == 0 &&
                drained[2].conn_seq == 2,
            "C2: entry 2 must be conn2 control");
    require(drained[3].kind == Queue::EntryKind::kMessage && drained[3].target_id == 0 &&
                drained[3].conn_seq == 2,
            "C2: entry 3 must be Target 0 gen 2 msg");
    require(q.take_overflow_disconnects().empty(),
            "C2: superseded Target 0 gen 1 must not emit stale disconnect");
    require(q.message_frames() == 0 && q.message_bytes() == 0 && q.control_frames() == 0 &&
                q.control_bytes() == 0,
            "C2: all counters must return to 0 after drain");

    // 4. Two distinct registered targets BOTH rejected at a 1-slot saturated control queue ->
    //    because each registered target owns a pre-reserved overflow slot, BOTH targets and
    //    generations receive exact ONE 1013 close while total retained entries stay bounded!
    {
        Queue::Budget b;
        b.max_message_frames = 3;
        b.max_message_bytes = 256;
        b.max_control_frames = 1;
        b.max_control_bytes = 128;
        Queue qc(b);
        qc.reserve_target(0);
        qc.reserve_target(1);
        qc.reserve_target(2);
        qc.reserve_target(3);

        // Preserve sibling Target 3 message alongside saturated 1-slot control queue.
        require(qc.push_message(make_msg_frame(3, 10, p::kFlagStart | p::kFlagEnd, "{\"s\":1}")) ==
                    Queue::AdmitResult::kAdmitted,
                "C2-conn: sibling msg must admit");
        p::InspectorControlPayload d0;
        d0.op = p::kInspectorOpClientDisconnected;
        d0.conn_seq = 1;
        require(qc.push_control(make_ctrl_frame(0, d0), &d0) == Queue::AdmitResult::kAdmitted,
                "C2-conn: disconnect occupies single control slot");

        // TWO distinct newly accepted Host generations (target=1 gen 7, target=2 gen 9) arrive
        // while the single ordinary control slot is occupied!
        p::InspectorControlPayload c_t1;
        c_t1.op = p::kInspectorOpClientConnected;
        c_t1.conn_seq = 7;
        require(qc.push_control(make_ctrl_frame(1, c_t1), &c_t1) ==
                    Queue::AdmitResult::kOverflowedTarget,
                "C2-conn: Target 1 gen 7 at full control queue must overflow cleanly");
        require(qc.push_message(make_msg_frame(1, 7, p::kFlagStart | p::kFlagEnd, "{\"id\":1}")) ==
                    Queue::AdmitResult::kDroppedAlreadyOverflowed,
                "C2-conn: messages for rejected Target 1 gen 7 must be dropped cleanly");

        p::InspectorControlPayload c_t2;
        c_t2.op = p::kInspectorOpClientConnected;
        c_t2.conn_seq = 9;
        require(qc.push_control(make_ctrl_frame(2, c_t2), &c_t2) ==
                    Queue::AdmitResult::kOverflowedTarget,
                "C2-conn: Target 2 gen 9 at full control queue must overflow cleanly");
        require(qc.push_message(make_msg_frame(2, 9, p::kFlagStart | p::kFlagEnd, "{\"id\":1}")) ==
                    Queue::AdmitResult::kDroppedAlreadyOverflowed,
                "C2-conn: messages for rejected Target 2 gen 9 must be dropped cleanly");

        // Verify strict retained-entry bound BEFORE replay:
        // entries_ = 2 (1 sibling msg + 1 disconnect control) <= max_msg + max_ctrl (4)
        // overflow_disconnect_count = 2 <= registered_target_count (4)
        // total_retained_entries = 4 <= max_msg + max_ctrl + registered_target_count
        require(qc.entry_count() == 2 && qc.overflow_disconnect_count() == 2 &&
                    qc.total_retained_entries() == 4 &&
                    qc.total_retained_entries() <=
                        b.max_message_frames + b.max_control_frames + qc.registered_target_count(),
                "C2-conn: retained entries before replay must stay within strict bound");

        // Replay through the exact production Worker overflow gate: BOTH Target 1 gen 7 AND
        // Target 2 gen 9 MUST receive exact ONE generation-matched 1013 close!
        std::vector<Queue::Entry> entries;
        Queue::Entry ent;
        while (qc.pop_front(&ent)) {
            entries.push_back(std::move(ent));
        }
        bool sibling_seen = false;
        for (const auto& item : entries) {
            if (item.kind == Queue::EntryKind::kMessage && item.target_id == 3) {
                sibling_seen = true;
            }
        }
        require(sibling_seen, "C2-conn: sibling Target 3 command must be preserved");

        const auto ovs = qc.take_overflow_disconnects();
        require(ovs.size() == 2, "C2-conn: both distinct targets must retain overflow outcomes");
        uint32_t t1_max_seen = 6;
        uint32_t t2_max_seen = 8;
        int t1_closes = 0;
        int t2_closes = 0;
        uint32_t t1_close_seq = 0;
        uint32_t t2_close_seq = 0;
        uint16_t t1_close_code = 0;
        uint16_t t2_close_code = 0;
        for (const auto& od : ovs) {
            if (od.target_id == 1) {
                require(workerlet::apply_snapshot_overflow_disconnect(
                            /*client_connected=*/false, /*active_conn_seq=*/0, &t1_max_seen, 1,
                            od.conn_seq, []() {},
                            [&](uint64_t tid, uint32_t seq, uint16_t code, const char*) {
                                require(tid == 1, "C2-conn: target 1 close id");
                                ++t1_closes;
                                t1_close_seq = seq;
                                t1_close_code = code;
                            }),
                        "C2-conn: replay helper must emit 1013 close for Target 1 gen 7");
            } else if (od.target_id == 2) {
                require(workerlet::apply_snapshot_overflow_disconnect(
                            /*client_connected=*/false, /*active_conn_seq=*/0, &t2_max_seen, 2,
                            od.conn_seq, []() {},
                            [&](uint64_t tid, uint32_t seq, uint16_t code, const char*) {
                                require(tid == 2, "C2-conn: target 2 close id");
                                ++t2_closes;
                                t2_close_seq = seq;
                                t2_close_code = code;
                            }),
                        "C2-conn: replay helper must emit 1013 close for Target 2 gen 9");
            } else {
                fail("C2-conn: unexpected overflow target_id");
            }
        }
        require(t1_closes == 1 && t1_close_seq == 7 && t1_close_code == 1013 && t1_max_seen == 7,
                "C2-conn: Target 1 must receive exact one 1013 close for gen 7");
        require(t2_closes == 1 && t2_close_seq == 9 && t2_close_code == 1013 && t2_max_seen == 9,
                "C2-conn: Target 2 must receive exact one 1013 close for gen 9");
    }

    // 5. Eviction of a pending kClientConnected for a DIFFERENT target by kClientDisconnected ->
    //    evicted victim target MUST get exact ONE generation-matched 1013 close and its queued
    //    messages purged, while sibling commands remain delivered!
    {
        Queue::Budget b;
        b.max_message_frames = 3;
        b.max_message_bytes = 256;
        b.max_control_frames = 1;
        b.max_control_bytes = 128;
        Queue qe(b);
        qe.reserve_target(0);
        qe.reserve_target(1);
        qe.reserve_target(2);

        p::InspectorControlPayload c_victim;
        c_victim.op = p::kInspectorOpClientConnected;
        c_victim.conn_seq = 5;
        require(qe.push_control(make_ctrl_frame(1, c_victim), &c_victim) ==
                    Queue::AdmitResult::kAdmitted,
                "C2-evict: pending connect for Target 1 gen 5 admitted");
        require(qe.push_message(make_msg_frame(1, 5, p::kFlagStart | p::kFlagEnd, "{\"v\":1}")) ==
                    Queue::AdmitResult::kAdmitted,
                "C2-evict: Target 1 gen 5 msg admitted");
        require(qe.push_message(make_msg_frame(2, 1, p::kFlagStart | p::kFlagEnd, "{\"s\":2}")) ==
                    Queue::AdmitResult::kAdmitted,
                "C2-evict: unaffected sibling Target 2 msg admitted");

        // Essential kClientDisconnected for Target 0 evicts Target 1's pending connect!
        p::InspectorControlPayload d0;
        d0.op = p::kInspectorOpClientDisconnected;
        d0.conn_seq = 1;
        require(qe.push_control(make_ctrl_frame(0, d0), &d0) == Queue::AdmitResult::kAdmitted,
                "C2-evict: essential disconnect for Target 0 must evict and admit");
        require(qe.is_target_overflowed(1, 5),
                "C2-evict: evicted victim Target 1 gen 5 must be recorded as overflowed");
        require(qe.message_frames() == 1,
                "C2-evict: victim Target 1 msg purged, leaving only sibling Target 2 msg");

        std::vector<Queue::Entry> entries;
        Queue::Entry ent;
        while (qe.pop_front(&ent)) {
            entries.push_back(std::move(ent));
        }
        require(entries.size() == 2, "C2-evict: expected sibling Target 2 msg + Target 0 disc");
        require(entries[0].kind == Queue::EntryKind::kMessage && entries[0].target_id == 2,
                "C2-evict: sibling Target 2 msg must remain intact");
        require(entries[1].kind == Queue::EntryKind::kControl && entries[1].target_id == 0,
                "C2-evict: Target 0 disconnect control must be delivered");

        const auto ovs = qe.take_overflow_disconnects();
        require(ovs.size() == 1 && ovs[0].target_id == 1 && ovs[0].conn_seq == 5,
                "C2-evict: evicted victim Target 1 gen 5 must have definite overflow disconnect");
        uint32_t t1_max_seen = 4;
        int victim_closes = 0;
        uint16_t victim_code = 0;
        uint32_t victim_seq = 0;
        require(workerlet::apply_snapshot_overflow_disconnect(
                    /*client_connected=*/false, /*active_conn_seq=*/0, &t1_max_seen, 1,
                    ovs[0].conn_seq, []() {},
                    [&](uint64_t tid, uint32_t seq, uint16_t code, const char*) {
                        require(tid == 1, "C2-evict: close target must be 1");
                        ++victim_closes;
                        victim_seq = seq;
                        victim_code = code;
                    }),
                "C2-evict: evicted victim Target 1 must receive 1013 close");
        require(victim_closes == 1 && victim_seq == 5 && victim_code == 1013 && t1_max_seen == 5,
                "C2-evict: victim Target 1 must receive exact one 1013 close for gen 5");
    }

    // 6. Fixed upper bound on ALL retained entries across 50 successive generations BEFORE replay,
    //    preserving sibling command delivery AND dedicated op = 5 shutdown slot!
    {
        Queue::Budget b;
        b.max_message_frames = 3;
        b.max_message_bytes = 256;
        b.max_control_frames = 2;
        b.max_control_bytes = 128;
        Queue qb(b);
        qb.reserve_target(0);
        qb.reserve_target(1);
        qb.reserve_target(8);
        qb.reserve_target(9);

        // Sibling Target 1 message stays queued throughout.
        require(qb.push_message(make_msg_frame(1, 10, p::kFlagStart | p::kFlagEnd, "{\"ok\":1}")) ==
                    Queue::AdmitResult::kAdmitted,
                "C2-bound: sibling Target 1 msg admitted");
        const size_t fixed_upper_bound = b.max_message_frames + b.max_control_frames + 1u;

        // Drive 50 successive generations on inactive Target 0 while repeatedly hitting overflow
        // BEFORE any replay happens!
        for (uint32_t gen = 1; gen <= 50; ++gen) {
            p::InspectorControlPayload cg;
            cg.op = p::kInspectorOpClientConnected;
            cg.conn_seq = gen;
            (void)qb.push_control(make_ctrl_frame(0, cg), &cg);
            for (int m = 0; m < 4; ++m) {
                (void)qb.push_message(
                    make_msg_frame(0, gen, p::kFlagStart | p::kFlagEnd, "{\"g\":1}"));
            }
            require(qb.entry_count() <= b.max_message_frames + b.max_control_frames,
                    "C2-bound: entries_ must never exceed message+control frame budget");
            require(qb.overflow_disconnect_count() <= 1,
                    "C2-bound: single inactive target must hold at most 1 overflow entry");
            require(qb.total_retained_entries() <= fixed_upper_bound,
                    "C2-bound: total retained entries must stay under fixed upper bound");
        }

        // Also verify 50 consecutive rejected kClientConnected generations at a saturated control
        // queue stay strictly bounded and collapse to the single latest generation!
        p::InspectorControlPayload d8;
        d8.op = p::kInspectorOpClientDisconnected;
        d8.conn_seq = 1;
        require(qb.push_control(make_ctrl_frame(8, d8), &d8) == Queue::AdmitResult::kAdmitted,
                "C2-bound: saturate control slot 1/2");
        require(qb.push_control(make_ctrl_frame(9, d8), &d8) == Queue::AdmitResult::kAdmitted,
                "C2-bound: saturate control slot 2/2");
        for (uint32_t gen = 51; gen <= 100; ++gen) {
            p::InspectorControlPayload cg;
            cg.op = p::kInspectorOpClientConnected;
            cg.conn_seq = gen;
            require(qb.push_control(make_ctrl_frame(0, cg), &cg) ==
                        Queue::AdmitResult::kOverflowedTarget,
                    "C2-bound: rejected connect at full control queue must overflow");
            require(qb.entry_count() <= b.max_message_frames + b.max_control_frames,
                    "C2-bound: rejected connects must never grow entries_");
            require(qb.overflow_disconnect_count() == 1,
                    "C2-bound: rejected connects must update single per-target slot in place");
            require(qb.total_retained_entries() <= fixed_upper_bound,
                    "C2-bound: total retained entries stays strictly bounded across 100 gens");
        }

        // Dedicated op = 5 shutdown slot STILL succeeds even at full queue!
        p::InspectorControlPayload stop_prep;
        stop_prep.op = p::kInspectorOpShutdownPrepare;
        require(qb.push_control(make_ctrl_frame(0, stop_prep), &stop_prep) ==
                    Queue::AdmitResult::kShutdownPrepared,
                "C2-bound: op=5 kShutdownPrepare must succeed via dedicated slot");
        require(qb.total_retained_entries() <= fixed_upper_bound + 1u,
                "C2-bound: total retained entries with dedicated op=5 slot stays bounded");
        p::Frame taken;
        require(qb.take_shutdown_prepare(&taken) && is_op5_shutdown_prepare(taken),
                "C2-bound: take_shutdown_prepare must return exact op=5 frame");

        // Verify sibling command survived all 100 generations and Target 0 resolves cleanly to
        // its latest generation (gen 100).
        bool sibling_intact = false;
        Queue::Entry ent;
        while (qb.pop_front(&ent)) {
            if (ent.kind == Queue::EntryKind::kMessage && ent.target_id == 1) {
                sibling_intact = true;
            }
        }
        require(sibling_intact, "C2-bound: sibling Target 1 command must survive 100 gens");
        const auto ovs = qb.take_overflow_disconnects();
        require(ovs.size() == 1 && ovs[0].target_id == 0 && ovs[0].conn_seq == 100,
                "C2-bound: Target 0 must collapse to single latest overflow gen 100");
        qb.clear();
        require(qb.empty() && qb.total_retained_entries() == 0,
                "C2-bound: clear must reset all state cleanly");
    }
}

void append_wire_inspector_control(std::vector<uint8_t>* out, uint64_t target_id,
                                   const workerlet::protocol::InspectorControlPayload& ctrl) {
    workerlet::protocol::Frame f;
    f.type = workerlet::protocol::kInspectorControl;
    f.flags = 0;
    f.request_id = target_id;
    require(workerlet::protocol::encode_inspector_control(ctrl, &f.payload), "encode ctrl");
    std::vector<uint8_t> wire;
    require(workerlet::protocol::encode(f, &wire), "encode ctrl wire");
    out->insert(out->end(), wire.begin(), wire.end());
}

void append_wire_inspector_message(std::vector<uint8_t>* out, uint64_t target_id, uint32_t conn_seq,
                                   const std::string& json) {
    workerlet::protocol::Frame f;
    f.type = workerlet::protocol::kInspectorMessage;
    f.flags = workerlet::protocol::kFlagStart | workerlet::protocol::kFlagEnd;
    f.request_id = target_id;
    require(workerlet::protocol::encode_inspector_message(
                conn_seq, reinterpret_cast<const uint8_t*>(json.data()), json.size(), &f.payload),
            "encode msg");
    std::vector<uint8_t> wire;
    require(workerlet::protocol::encode(f, &wire), "encode msg wire");
    out->insert(out->end(), wire.begin(), wire.end());
}

// 4. Deterministic worker-side snapshot cancellation, buffered-parser control handling (zero
//    further socket reads), FIFO connection-transition + first-command delivery, and post-abort
//    HTTP request serving (R1 closure).
void test_worker_snapshot_abort_buffered_and_checkpointed(const std::string& worker_bin) {
    namespace p = workerlet::protocol;

    workerlet_worker_config cfg = {};
    require(workerlet_worker_config_init(&cfg) == WORKERLET_OK, "init cfg");
    cfg.worker_path = worker_bin.c_str();
    cfg.request_timeout_ms = 10000;

    workerlet::inspector::LaunchConfig launch;
    launch.enabled = true;
    launch.wire_config.app_mode = p::kInspectorAppRun;

    workerlet_worker* w = nullptr;
    const workerlet_result spawn_rc =
        workerlet::inspector::spawn_worker_with_inspector(&cfg, nullptr, launch, UINT64_MAX, &w);
    require(spawn_rc == WORKERLET_OK,
            std::string("spawn_worker_with_inspector for R1 test failed: ") +
                workerlet_result_string(spawn_rc));

    struct ObservedMsg {
        uint32_t conn_seq = 0;
        std::string json;
    };
    struct Reasm {
        bool active = false;
        uint32_t conn_seq = 0;
        std::string buf;
    };
    Reasm reasm;
    std::vector<ObservedMsg> messages;
    bool inspector_ready = false;

    workerlet::inspector::set_event_callback(w, [&](const workerlet::inspector::Event& ev) {
        if (ev.kind == workerlet::inspector::EventKind::kInspectorReady) {
            inspector_ready = true;
            return;
        }
        if (ev.kind != workerlet::inspector::EventKind::kMessage || ev.target_id != 0) {
            return;
        }
        const bool is_start = (ev.message_flags & p::kFlagStart) != 0;
        const bool is_end = (ev.message_flags & p::kFlagEnd) != 0;
        if (is_start) {
            reasm.active = true;
            reasm.conn_seq = ev.conn_seq;
            reasm.buf.clear();
        } else if (!reasm.active || reasm.conn_seq != ev.conn_seq) {
            return;
        }
        reasm.buf.append(reinterpret_cast<const char*>(ev.message_slice.data()),
                         ev.message_slice.size());
        if (is_end) {
            messages.push_back(ObservedMsg{ev.conn_seq, std::move(reasm.buf)});
            reasm.buf.clear();
            reasm.active = false;
            reasm.conn_seq = 0;
        }
    });

    const std::string bundle =
        "const g = [];\n"
        "for (let i = 0; i < 65000; ++i) g.push({ id: i, tag: 'n' + i, pair: [i, i + 1] });\n"
        "globalThis.__graph = g;\n"
        "export default { fetch() { return new Response('ok:' + globalThis.__graph.length); } };\n";
    require(workerlet_worker_load_bundle(w, reinterpret_cast<const uint8_t*>(bundle.data()),
                                         bundle.size()) == WORKERLET_OK,
            "load R1 bundle");
    while (workerlet::client_flush_nonblocking(w, nullptr) == WORKERLET_WOULD_BLOCK) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    auto pump_until = [&](const std::function<bool()>& pred, int timeout_ms,
                          std::vector<workerlet_event_type>* seen_events = nullptr,
                          std::string* last_body = nullptr) {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < deadline) {
            if (pred()) {
                return true;
            }
            workerlet_event ev = {};
            ev.struct_size = sizeof(ev);
            const workerlet_result r = workerlet_worker_next_event(w, &ev);
            if (r == WORKERLET_OK) {
                if (seen_events) {
                    seen_events->push_back(ev.type);
                }
                if (ev.type == WORKERLET_EVENT_RESPONSE_BODY && last_body && ev.payload.data) {
                    last_body->append(reinterpret_cast<const char*>(ev.payload.data),
                                      ev.payload.size);
                }
                if (pred()) {
                    return true;
                }
                continue;
            }
            if (r == WORKERLET_WOULD_BLOCK) {
                workerlet_pollfd pfd = {};
                pfd.fd = workerlet_worker_fd(w);
                pfd.events = POLLIN;
                (void)workerlet::win32::workerlet_poll(&pfd, 1, 5);
                continue;
            }
            fail("workerlet_worker_next_event failed with rc=" +
                 std::to_string(static_cast<int>(r)));
        }
        return pred();
    };

    bool worker_ready = false;
    std::vector<workerlet_event_type> boot_events;
    require(pump_until(
                [&]() {
                    for (auto t : boot_events) {
                        if (t == WORKERLET_EVENT_READY) {
                            worker_ready = true;
                        }
                    }
                    return worker_ready && inspector_ready;
                },
                10000, &boot_events),
            "R1 worker must reach READY + kInspectorReady");

    auto flush_client = [&]() {
        while (workerlet::client_flush_nonblocking(w, nullptr) == WORKERLET_WOULD_BLOCK) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };

    auto count_replies_for = [&](uint32_t seq, const std::string& id_substr) {
        int count = 0;
        for (const auto& m : messages) {
            if (m.conn_seq == seq && m.json.find(id_substr) != std::string::npos) {
                ++count;
            }
        }
        return count;
    };

    auto send_http_ok = [&](uint64_t req_id) {
        require(workerlet_worker_begin_bodyless_request(w, req_id, "GET", "http://127.0.0.1/ok",
                                                        nullptr, 0) == WORKERLET_OK,
                "begin HTTP request");
        flush_client();
        std::vector<workerlet_event_type> evs;
        std::string body;
        require(pump_until(
                    [&]() {
                        for (auto t : evs) {
                            if (t == WORKERLET_EVENT_RESPONSE_END) {
                                return true;
                            }
                        }
                        return false;
                    },
                    5000, &evs, &body),
                "worker must serve HTTP request after snapshot abort");
        require(body == "ok:65000", "unexpected HTTP response body: " + body);
    };

    // Connect conn_seq=1 and enable HeapProfiler cleanly.
    p::InspectorControlPayload conn1;
    conn1.op = p::kInspectorOpClientConnected;
    conn1.conn_seq = 1;
    require(workerlet::inspector::send_control(w, 0, conn1) == WORKERLET_OK, "connect 1");
    const std::string hp_en = R"({"id":1,"method":"HeapProfiler.enable"})";
    require(workerlet::inspector::send_message(w, 0, 1,
                                               reinterpret_cast<const uint8_t*>(hp_en.data()),
                                               hp_en.size()) == WORKERLET_OK,
            "send HeapProfiler.enable");
    flush_client();
    require(pump_until([&]() { return count_replies_for(1, "\"id\":1") == 1; }, 5000),
            "conn 1 HeapProfiler.enable reply");

    // --- 4a: Buffered control frame ALREADY in parser_ with ZERO further socket read ---
    // Write [takeHeapSnapshot(seq=1, id=2), kClientDisconnected(1), kClientConnected(2),
    // Runtime.enable(seq=2, id=1)] in a SINGLE raw socket write so frames 2..4 land in parser_
    // in the same read as takeHeapSnapshot without any subsequent socket read!
    messages.clear();
    const int raw_fd = workerlet_worker_fd(w);
    {
        std::vector<uint8_t> coalesced;
        append_wire_inspector_message(
            &coalesced, 0, 1,
            R"({"id":2,"method":"HeapProfiler.takeHeapSnapshot","params":{"reportProgress":true}})");
        p::InspectorControlPayload disc1;
        disc1.op = p::kInspectorOpClientDisconnected;
        disc1.conn_seq = 1;
        append_wire_inspector_control(&coalesced, 0, disc1);
        p::InspectorControlPayload conn2;
        conn2.op = p::kInspectorOpClientConnected;
        conn2.conn_seq = 2;
        append_wire_inspector_control(&coalesced, 0, conn2);
        append_wire_inspector_message(&coalesced, 0, 2, R"({"id":1,"method":"Runtime.enable"})");
        require(peer_send_all(raw_fd, coalesced.data(), coalesced.size()) ==
                    static_cast<ssize_t>(coalesced.size()),
                "single coalesced write for 4a");
    }
    require(pump_until([&]() { return count_replies_for(2, "\"id\":1") >= 1; }, 5000),
            "4a: new connection seq=2 first command Runtime.enable (id=1) must receive reply");
    require(count_replies_for(2, "\"id\":1") == 1,
            "4a: new connection seq=2 first command must receive exactly 1 reply");
    require(count_replies_for(1, "\"id\":2") == 0,
            "4a: old conn_seq=1 takeHeapSnapshot must abort before completion");
    send_http_ok(1001);

    // --- 4b: Deterministic worker-side progress checkpoint mid-snapshot abort + reconnect ---
    messages.clear();
    {
        std::vector<uint8_t> enable_and_snap;
        append_wire_inspector_message(&enable_and_snap, 0, 2,
                                      R"({"id":10,"method":"HeapProfiler.enable"})");
        append_wire_inspector_message(
            &enable_and_snap, 0, 2,
            R"({"id":11,"method":"HeapProfiler.takeHeapSnapshot","params":{"reportProgress":true}})");
        require(peer_send_all(raw_fd, enable_and_snap.data(), enable_and_snap.size()) ==
                    static_cast<ssize_t>(enable_and_snap.size()),
                "send 4b enable+snapshot");
    }
    // Wait deterministically for the worker to emit a non-finished progress or chunk checkpoint
    // during snapshot traversal/streaming (zero arbitrary sleeps!).
    require(pump_until(
                [&]() {
                    for (const auto& m : messages) {
                        if (m.conn_seq != 2) {
                            continue;
                        }
                        if (m.json.find("HeapProfiler.addHeapSnapshotChunk") != std::string::npos) {
                            return true;
                        }
                        if (m.json.find("HeapProfiler.reportHeapSnapshotProgress") !=
                                std::string::npos &&
                            m.json.find("\"finished\":true") == std::string::npos) {
                            return true;
                        }
                    }
                    return false;
                },
                10000),
            "4b: worker must reach deterministic snapshot progress/chunk checkpoint");
    require(count_replies_for(2, "\"id\":11") == 0,
            "4b: snapshot must still be in progress at deterministic checkpoint");

    // Immediately deliver coalesced disconnect(2) -> connect(3) -> Runtime.enable(id=1) ->
    // Runtime.evaluate(id=2).
    {
        std::vector<uint8_t> reconnect_burst;
        p::InspectorControlPayload disc2;
        disc2.op = p::kInspectorOpClientDisconnected;
        disc2.conn_seq = 2;
        append_wire_inspector_control(&reconnect_burst, 0, disc2);
        p::InspectorControlPayload conn3;
        conn3.op = p::kInspectorOpClientConnected;
        conn3.conn_seq = 3;
        append_wire_inspector_control(&reconnect_burst, 0, conn3);
        append_wire_inspector_message(&reconnect_burst, 0, 3,
                                      R"({"id":1,"method":"Runtime.enable"})");
        append_wire_inspector_message(
            &reconnect_burst, 0, 3,
            R"({"id":2,"method":"Runtime.evaluate","params":{"expression":"1 + 1","returnByValue":true}})");
        require(peer_send_all(raw_fd, reconnect_burst.data(), reconnect_burst.size()) ==
                    static_cast<ssize_t>(reconnect_burst.size()),
                "send 4b coalesced reconnect burst");
    }
    require(pump_until([&]() { return count_replies_for(3, "\"id\":2") >= 1; }, 5000),
            "4b: conn_seq=3 Runtime.evaluate (id=2) must reply cleanly");
    require(count_replies_for(3, "\"id\":1") == 1,
            "4b: conn_seq=3 first command Runtime.enable must receive exactly 1 reply");
    require(count_replies_for(3, "\"id\":2") == 1 && count_replies_for(3, "\"value\":2") >= 1,
            "4b: conn_seq=3 Runtime.evaluate must return 2");
    require(count_replies_for(2, "\"id\":11") == 0,
            "4b: aborted conn_seq=2 snapshot must never emit completion reply");
    send_http_ok(1002);

    // Clean shutdown.
    require(workerlet::inspector::prepare_worker_shutdown(w) == WORKERLET_OK, "shutdown prep R1");
    require(workerlet_worker_shutdown(w) == WORKERLET_OK, "shutdown R1");
    flush_client();
    workerlet_worker_destroy(w);
}

} // namespace

int main(int argc, char** argv) {
    std::string worker_bin;
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::string(argv[i]) == "--worker") {
            worker_bin = argv[i + 1];
        }
    }
    test_preflush_zero_byte_withdrawal_and_partial_control();
    test_prefilled_windows_and_paused_shutdown_without_resume();
    test_multi_window_op14_ledger_and_overack();
    test_inspector_startup_readiness_watchdog();
    test_snapshot_deferred_queue_bounded_overflow_and_recovery();
    if (!worker_bin.empty()) {
        test_worker_snapshot_abort_buffered_and_checkpointed(worker_bin);
        std::cout << "PASS: [G-P2-1-PreFlushShutdown] pre-flush shutdown, 3-lane scheduling, "
                     "op=14 consumption acks, startup readiness watchdog, bounded snapshot "
                     "replay queue, and real-worker snapshot abort verified"
                  << std::endl;
    } else {
        std::cout << "PASS: [G-P2-1-PreFlushShutdown] pre-flush shutdown, 3-lane scheduling, "
                     "op=14 consumption acks, startup readiness watchdog, and bounded snapshot "
                     "replay queue (simulated transport only) verified"
                  << std::endl;
    }
    return 0;
}
