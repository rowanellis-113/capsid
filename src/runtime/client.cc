#include "workerlet/runtime.h"
#include "runtime/client_memory.h"

#include "build_identity.h"
#include "common/capability_policy.h"
#include "common/channel_registry.h"
#include "runtime/client_inspector.h"
#include "runtime/client_ipc_metrics.h"
#include "runtime/cpu_topology.h"
#include "common/egress_policy.h"
#include "common/flat_u64_map.h"
#include "common/ipc_validation.h"
#include "common/protocol.h"
#include "common/response_headers.h"
#include "common/worker_exit_status.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <string.h>

#include "common/win32_compat.h"
#if defined(_WIN32)
#include "common/sandbox_win32_token.h"
#else
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#if defined(__linux__)
#include "common/cgroup_io.h"
#include <linux/magic.h>
#include <linux/nsfs.h>
#include <sched.h>
#include <sys/ioctl.h>
#include <sys/vfs.h>
#endif

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <type_traits>
#include <deque>
#include <limits>
#include <map>
#include <new>
#include <set>
#include <string>
#include <thread>
#include <vector>

#ifndef WORKERLET_WORKER_DEFAULT_PATH
#define WORKERLET_WORKER_DEFAULT_PATH "workerlet-core"
#endif

struct workerlet_worker {
    struct RequestState {
        uint32_t upgrade_channel_id = 0;
        uint64_t credit;
        bool ended;
        std::chrono::steady_clock::time_point deadline;
        // Arm once when the cooperative host first observes an overdue
        // read. Continuous polling retains the submission-time watchdog;
        // a host that resumes after withholding reads gets one bounded
        // opportunity to drain already queued worker timeout terminals.
        std::chrono::steady_clock::time_point observed_watchdog_deadline{};

        RequestState() : credit(0), ended(false) {}
    };

    using FlatRequestMap = workerlet::FlatU64Map<RequestState, 70>;

    int fd;
#if defined(_WIN32)
    // Worker process handle; NULL while no process is attached. The
    // public ABI reports the numeric pid via workerlet_worker_pid().
    HANDLE process;
    // Outer KILL_ON_JOB_CLOSE Nested Job Object owned by the parent for strict
    // Windows workers (NULL when non-strict or sanitizer).
    HANDLE job_handle = NULL;
    ~workerlet_worker() {
        if (job_handle != NULL) {
            CloseHandle(job_handle);
            job_handle = NULL;
        }
    }
#else
    pid_t pid;
#endif
    bool closed;
    // Binding v1: set by the first successful workerlet_worker_load_bundle*;
    // workerlet_worker_load_binding after it fails with INVALID_ARGUMENT.
    bool bundle_loaded;
    bool strict_sandbox = false;
    uint32_t sandbox_required_features = 0;
    uint64_t process_memory_limit = 0;
    bool has_cgroup_path = false;
    std::string sandbox_netns_identity;
    size_t loaded_binding_count = 0;
    std::vector<std::string> binding_sandbox_profiles;
    uint64_t request_timeout_ms;
    uint32_t max_inflight_requests;
    uint32_t max_header_bytes;
    uint32_t max_queued_bytes;
    // Startup artifacts larger than the wire queue are encoded incrementally.
    // Keep ownership until flush, including across nonblocking partial writes.
    struct StartupArtifact {
        uint16_t type;
        uint32_t flags;
        std::vector<uint8_t> bytes;
    };
    std::deque<StartupArtifact> startup_artifacts;
    size_t startup_offset = 0;
    size_t startup_bytes = 0;
    size_t write_offset;
    // The C++11 count/value/allocator overload selects a throwing empty
    // constructor, retaining value initialization and Debug iterator checks.
    std::vector<uint8_t> write_buffer{0, uint8_t{0}, std::allocator<uint8_t>{}};
    // Pinned from the spawn config; v4 pins the parser and the Hello
    // capability tail. worker_capabilities lands from the READY tail.
    uint32_t protocol_capabilities = 0;
    uint64_t memory_budget = UINT64_MAX;
    uint32_t worker_capabilities = 0;
    bool protocol_ready = false;
    // FetchRPC v4 A2 (T07): one registry validates both sides of the
    // channel frame stream; only live for spawn_ex at wire version 4.
    bool channel_registry_live = false;
    bool channel_clock_active = false;
    workerlet::ChannelRegistry channel_registry;
    std::chrono::steady_clock::time_point channel_clock = std::chrono::steady_clock::now();
    // Limits snapshot used to compose the Hello A2 extension.
    workerlet::protocol::ChannelLimits protocol_limits;
    // Native Module Worker (v0.5.0, module-worker-runtime.md §5.2/§5.3).
    bool module_worker_enabled = false;
    workerlet::protocol::ModuleWorkerHelloExtension module_worker_ext;
    workerlet::FlatU64Map<uint8_t, 70> active_tail_ids;
    struct PendingCancelState {
        std::chrono::steady_clock::time_point deadline;
        std::chrono::steady_clock::time_point observed_watchdog_deadline{};
        uint32_t upgrade_channel_id = 0;
    };
    using FlatPendingCancelMap = workerlet::FlatU64Map<PendingCancelState, 70>;
    FlatPendingCancelMap pending_cancel_requests;
    workerlet::EgressPolicy user_egress_snapshot;
    workerlet::protocol::Parser parser;
    FlatRequestMap requests;
    std::map<uint64_t, workerlet::protocol::UpgradeTail> staged_upgrades;
    uint32_t announced_channel_id = 0;
    std::set<uint64_t> canceled_requests;
    std::deque<uint64_t> canceled_request_order;
    // §13.2: ids of requests still inflight when the hard timeout killed
    // the worker. They drain one REQUEST_TIMEOUT event per next_event call
    // (stable map order) before the channel reports WORKERLET_CLOSED.
    std::vector<uint64_t> pending_timeouts{0, uint64_t{0}, std::allocator<uint64_t>{}};
    bool ipc_metrics_enabled;
    workerlet::ClientIpcMetrics ipc_metrics;

    // Single-worker developer CDP debugger three-lane IPC state
    // (single-worker-cdp.md §7.4.4). Dormant when inspector_enabled == false so
    // production non-inspector workers retain the flat write_buffer fast path.
    struct OutboundFrame {
        std::vector<uint8_t> wire;
        uint16_t type = 0;
        uint64_t request_id = 0;
        uint32_t conn_seq = 0;
        bool accounts_runtime_window = false;
        bool reserved_shutdown_prepare = false;
    };
    bool inspector_enabled = false;
    bool inspector_ready = false;
    uint32_t inspector_confirmed_capabilities = 0;
    bool inspector_paused = false;
    std::chrono::steady_clock::time_point inspector_pause_started{};
    bool client_shutting_down = false;
    bool shutdown_prepare_sent = false;
    bool has_current_wire_frame = false;
    OutboundFrame current_wire_frame;
    size_t current_wire_offset = 0;
    std::deque<OutboundFrame> inspector_control_lane;
    size_t inspector_control_bytes = 0;
    std::deque<OutboundFrame> runtime_lane;
    size_t runtime_lane_bytes = 0;
    std::deque<OutboundFrame> inspector_payload_lane;
    size_t inspector_payload_bytes = 0;
    bool last_picked_lane2 = false;
    uint64_t runtime_tx_bytes_total = 0;
    uint64_t runtime_tx_frames_total = 0;
    uint64_t runtime_acked_bytes = 0;
    uint64_t runtime_acked_frames = 0;
    uint64_t inspector_rx_frames = 0;
    bool inspector_test_write_budget_enabled = false;
    size_t inspector_test_write_budget = 0;
    workerlet::inspector::EventCallback inspector_event_callback;
};

namespace {

void close_worker_transport(workerlet_worker* worker, bool teardown_channels);

void sync_channel_clock_arm(workerlet_worker* worker) {
    if (!worker->channel_registry_live) {
        worker->channel_clock_active = false;
        return;
    }
    if (worker->channel_registry.has_active_deadlines()) {
        if (!worker->channel_clock_active) {
            worker->channel_clock = std::chrono::steady_clock::now();
            worker->channel_clock_active = true;
        }
    } else {
        worker->channel_clock_active = false;
    }
}

workerlet_result advance_channel_clock(workerlet_worker* worker) {
    if (!worker->channel_registry_live || worker->closed || worker->inspector_paused)
        return WORKERLET_OK;
    if (!worker->channel_registry.has_active_deadlines()) {
        worker->channel_clock_active = false;
        return WORKERLET_OK;
    }
    const auto now = std::chrono::steady_clock::now();
    if (!worker->channel_clock_active) {
        worker->channel_clock = now;
        worker->channel_clock_active = true;
        return WORKERLET_OK;
    }
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(now - worker->channel_clock);
    if (elapsed.count() <= 0)
        return WORKERLET_OK;
    worker->channel_clock += elapsed;
    if (worker->channel_registry.advance_time(static_cast<uint64_t>(elapsed.count()))) {
        if (!worker->channel_registry.has_active_deadlines()) {
            worker->channel_clock_active = false;
        }
        return WORKERLET_OK;
    }
    // A missing barrier invalidates this IPC stream; dropping only the
    // channel record would make a queued acknowledgement unsafe to read.
    close_worker_transport(worker, false);
    return WORKERLET_PROTOCOL_ERROR;
}

const uint64_t kWorkerTimeoutGraceMs = 250;
const uint32_t kCgroupResourceLimitFields =
    WORKERLET_RESOURCE_LIMIT_CGROUP_CPU_MAX | WORKERLET_RESOURCE_LIMIT_CGROUP_CPU_WEIGHT |
    WORKERLET_RESOURCE_LIMIT_CGROUP_MEMORY_HIGH | WORKERLET_RESOURCE_LIMIT_CGROUP_MEMORY_MAX |
    WORKERLET_RESOURCE_LIMIT_CGROUP_MEMORY_SWAP_MAX | WORKERLET_RESOURCE_LIMIT_CGROUP_PIDS_MAX;

uint64_t default_u64(uint64_t value, uint64_t fallback) { return value ? value : fallback; }

uint32_t default_u32(uint32_t value, uint32_t fallback) { return value ? value : fallback; }

void forget_canceled_request(workerlet_worker* worker, uint64_t request_id) {
    if (worker->canceled_requests.empty()) {
        return;
    }
    if (worker->canceled_requests.erase(request_id) == 0) {
        return;
    }
    worker->canceled_request_order.erase(std::remove(worker->canceled_request_order.begin(),
                                                     worker->canceled_request_order.end(),
                                                     request_id),
                                         worker->canceled_request_order.end());
}

void remember_canceled_request(workerlet_worker* worker, uint64_t request_id) {
    if (!worker->canceled_requests.insert(request_id).second) {
        return;
    }
    worker->canceled_request_order.push_back(request_id);
    const size_t configured_limit = static_cast<size_t>(worker->max_inflight_requests);
    const size_t doubled_limit = configured_limit > std::numeric_limits<size_t>::max() / 2
                                     ? std::numeric_limits<size_t>::max()
                                     : configured_limit * 2;
    const size_t limit = std::max<size_t>(64, doubled_limit);
    while (worker->canceled_requests.size() > limit && !worker->canceled_request_order.empty()) {
        const uint64_t oldest = worker->canceled_request_order.front();
        worker->canceled_request_order.pop_front();
        worker->canceled_requests.erase(oldest);
    }
}

bool is_canceled_request_frame(const workerlet::protocol::Frame& frame) {
    switch (frame.type) {
    case workerlet::protocol::kWindowUpdate:
    case workerlet::protocol::kResponseHead:
    case workerlet::protocol::kResponseBody:
    case workerlet::protocol::kResponseEnd:
    case workerlet::protocol::kError:
        return frame.request_id != 0;
    default:
        return false;
    }
}

bool set_nonblocking_cloexec(int fd) {
#if defined(_WIN32)
    // Windows has no FD_CLOEXEC: handles cross the process boundary only
    // through the explicit inheritable-handle list at spawn time.
    return workerlet::win32::set_socket_nonblocking(fd);
#else
    const int status_flags = fcntl(fd, F_GETFL, 0);
    const int descriptor_flags = fcntl(fd, F_GETFD, 0);
    return status_flags >= 0 && descriptor_flags >= 0 &&
           fcntl(fd, F_SETFL, status_flags | O_NONBLOCK) == 0 &&
           fcntl(fd, F_SETFD, descriptor_flags | FD_CLOEXEC) == 0;
#endif
}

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

void record_queued_high_water(workerlet_worker* worker, size_t outstanding) {
    size_t hw = worker->ipc_metrics.queued_bytes_high_water.load(std::memory_order_relaxed);
    while (hw < outstanding && !worker->ipc_metrics.queued_bytes_high_water.compare_exchange_weak(
                                   hw, outstanding, std::memory_order_relaxed)) {
    }
}

workerlet_result queue_wire(workerlet_worker* worker, const std::vector<uint8_t>& wire) {
    if (!worker || worker->closed) {
        return WORKERLET_CLOSED;
    }
    const size_t queued = worker->write_buffer.size() - worker->write_offset;
    if (wire.size() > worker->max_queued_bytes || queued > worker->max_queued_bytes - wire.size()) {
        if (worker->ipc_metrics_enabled) {
            worker->ipc_metrics.queue_would_block.fetch_add(1, std::memory_order_relaxed);
        }
        return WORKERLET_WOULD_BLOCK;
    }
    if (worker->write_offset &&
        (worker->write_offset >= worker->write_buffer.size() / 2 ||
         worker->write_buffer.size() > worker->max_queued_bytes - wire.size())) {
        worker->write_buffer.erase(worker->write_buffer.begin(),
                                   worker->write_buffer.begin() + worker->write_offset);
        worker->write_offset = 0;
    }
    worker->write_buffer.insert(worker->write_buffer.end(), wire.begin(), wire.end());
    if (worker->ipc_metrics_enabled) {
        worker->ipc_metrics.queued_wire_bytes.fetch_add(wire.size(), std::memory_order_relaxed);
        record_queued_high_water(worker, worker->write_buffer.size() - worker->write_offset);
    }
    return WORKERLET_OK;
}

constexpr size_t kInspectorControlQuotaBytes = 64u * 1024u;
constexpr size_t kInspectorPayloadQuotaBytes = 16u * 1024u * 1024u;
constexpr uint64_t kRuntimeWindowMaxBytes = 8u * 1024u * 1024u;
constexpr uint64_t kRuntimeWindowMaxFrames = 1024u;

void clear_inspector_lanes(workerlet_worker* worker) {
    worker->has_current_wire_frame = false;
    worker->current_wire_frame = workerlet_worker::OutboundFrame{};
    worker->current_wire_offset = 0;
    worker->inspector_control_lane.clear();
    worker->inspector_control_bytes = 0;
    worker->runtime_lane.clear();
    worker->runtime_lane_bytes = 0;
    worker->inspector_payload_lane.clear();
    worker->inspector_payload_bytes = 0;
}

void close_worker_transport(workerlet_worker* worker, bool teardown_channels) {
    if (!worker) {
        return;
    }
    worker->closed = true;
    if (teardown_channels) {
        worker->channel_registry.teardown_all(workerlet::protocol::kCancelDisconnect);
    }
    if (worker->fd >= 0) {
        close(worker->fd);
        worker->fd = -1;
    }
    worker->requests.clear();
    worker->pending_cancel_requests.clear();
    worker->active_tail_ids.clear();
    worker->canceled_requests.clear();
    worker->canceled_request_order.clear();
    worker->write_buffer.clear();
    worker->write_offset = 0;
    worker->startup_artifacts.clear();
    worker->startup_bytes = 0;
    worker->startup_offset = 0;
    clear_inspector_lanes(worker);
}

bool is_runtime_lane_frame_type(uint16_t type) {
    return type != workerlet::protocol::kInspectorControl &&
           type != workerlet::protocol::kInspectorMessage;
}

size_t inspector_runtime_queued_bytes(const workerlet_worker* worker) {
    size_t queued = worker->runtime_lane_bytes;
    if (worker->has_current_wire_frame &&
        is_runtime_lane_frame_type(worker->current_wire_frame.type) &&
        worker->current_wire_offset < worker->current_wire_frame.wire.size()) {
        queued += worker->current_wire_frame.wire.size() - worker->current_wire_offset;
    }
    return queued;
}

bool inspector_runtime_window_allows(const workerlet_worker* worker, uint16_t type,
                                     size_t wire_bytes, size_t frame_count) {
    if (!worker->protocol_ready || type == workerlet::protocol::kShutdown) {
        return true;
    }
    // Pause gate pauses all post-READY Lane 1 frames until lifted by op = 5 (client_shutting_down)
    // or worker resume (op = 11 Running).
    if (worker->inspector_paused && !worker->client_shutting_down) {
        return false;
    }
    // Post-READY 8 MiB / 1,024-frame inflight window (preserved even after client_shutting_down so
    // accepted terminals wait for worker op = 14 consumption acks and never overflow the worker).
    const uint64_t inflight_bytes = worker->runtime_tx_bytes_total - worker->runtime_acked_bytes;
    const uint64_t inflight_frames = worker->runtime_tx_frames_total - worker->runtime_acked_frames;
    if (inflight_bytes >= kRuntimeWindowMaxBytes || inflight_frames >= kRuntimeWindowMaxFrames) {
        return false;
    }
    if (wire_bytes > kRuntimeWindowMaxBytes - inflight_bytes ||
        frame_count > kRuntimeWindowMaxFrames - inflight_frames) {
        return false;
    }
    return true;
}

void refund_runtime_window_frame(workerlet_worker* worker,
                                 const workerlet_worker::OutboundFrame& frame) {
    if (!frame.accounts_runtime_window) {
        return;
    }
    const uint64_t sz = static_cast<uint64_t>(frame.wire.size());
    if (worker->runtime_tx_bytes_total >= sz) {
        worker->runtime_tx_bytes_total -= sz;
    }
    if (worker->runtime_tx_frames_total > 0) {
        worker->runtime_tx_frames_total -= 1;
    }
}

workerlet_result queue_runtime_frame_inspector(workerlet_worker* worker, uint16_t type,
                                               uint64_t request_id, std::vector<uint8_t>&& wire) {
    if (!worker || worker->closed) {
        return WORKERLET_CLOSED;
    }
    if (!inspector_runtime_window_allows(worker, type, wire.size(), 1)) {
        if (worker->ipc_metrics_enabled) {
            worker->ipc_metrics.queue_would_block.fetch_add(1, std::memory_order_relaxed);
        }
        return WORKERLET_WOULD_BLOCK;
    }
    if (type != workerlet::protocol::kShutdown) {
        const size_t queued = inspector_runtime_queued_bytes(worker);
        if (wire.size() > worker->max_queued_bytes ||
            queued > worker->max_queued_bytes - wire.size()) {
            if (worker->ipc_metrics_enabled) {
                worker->ipc_metrics.queue_would_block.fetch_add(1, std::memory_order_relaxed);
            }
            return WORKERLET_WOULD_BLOCK;
        }
    }
    workerlet_worker::OutboundFrame outbound;
    outbound.type = type;
    outbound.request_id = request_id;
    outbound.accounts_runtime_window =
        worker->protocol_ready && type != workerlet::protocol::kShutdown;
    const size_t wire_size = wire.size();
    outbound.wire = std::move(wire);
    worker->runtime_lane.push_back(std::move(outbound));
    worker->runtime_lane_bytes += wire_size;
    if (worker->protocol_ready && type != workerlet::protocol::kShutdown) {
        worker->runtime_tx_bytes_total += wire_size;
        worker->runtime_tx_frames_total += 1;
    }
    if (worker->ipc_metrics_enabled) {
        worker->ipc_metrics.queued_wire_bytes.fetch_add(wire_size, std::memory_order_relaxed);
        worker->ipc_metrics.queued_frames.fetch_add(1, std::memory_order_relaxed);
        record_queued_high_water(worker, inspector_runtime_queued_bytes(worker));
    }
    return WORKERLET_OK;
}

// Withdraws an unwritten request at offset == 0 (returning true with 0 request frames and 0
// kCancel ever touching the wire), or drops unwritten follow-up frames when >= 1 byte of
// kRequestHead has already been written to the socket (returning false so caller sends kCancel).
bool withdraw_unwritten_request_inspector(workerlet_worker* worker, uint64_t request_id) {
    if (!worker || !worker->inspector_enabled || request_id == 0) {
        return false;
    }
    const bool head_at_current_zero =
        worker->has_current_wire_frame && worker->current_wire_offset == 0 &&
        worker->current_wire_frame.type == workerlet::protocol::kRequestHead &&
        worker->current_wire_frame.request_id == request_id;
    bool head_in_queue = false;
    if (!head_at_current_zero) {
        for (const auto& f : worker->runtime_lane) {
            if (f.type == workerlet::protocol::kRequestHead && f.request_id == request_id) {
                head_in_queue = true;
                break;
            }
        }
    }
    if (head_at_current_zero || head_in_queue) {
        if (head_at_current_zero) {
            refund_runtime_window_frame(worker, worker->current_wire_frame);
            worker->has_current_wire_frame = false;
            worker->current_wire_frame = workerlet_worker::OutboundFrame{};
            worker->current_wire_offset = 0;
        }
        std::deque<workerlet_worker::OutboundFrame> kept;
        for (auto& f : worker->runtime_lane) {
            if (f.request_id == request_id) {
                worker->runtime_lane_bytes -= f.wire.size();
                refund_runtime_window_frame(worker, f);
            } else {
                kept.push_back(std::move(f));
            }
        }
        worker->runtime_lane.swap(kept);
        return true;
    }
    // kRequestHead already wrote >= 1 byte to the socket. Preserve any partial frame at
    // current_wire_offset >= 1, drop unwritten follow-ups (offset == 0 or still queued).
    if (worker->has_current_wire_frame && worker->current_wire_offset == 0 &&
        worker->current_wire_frame.request_id == request_id &&
        worker->current_wire_frame.type != workerlet::protocol::kCancel) {
        refund_runtime_window_frame(worker, worker->current_wire_frame);
        worker->has_current_wire_frame = false;
        worker->current_wire_frame = workerlet_worker::OutboundFrame{};
        worker->current_wire_offset = 0;
    }
    std::deque<workerlet_worker::OutboundFrame> kept;
    for (auto& f : worker->runtime_lane) {
        if (f.request_id == request_id && f.type != workerlet::protocol::kCancel) {
            worker->runtime_lane_bytes -= f.wire.size();
            refund_runtime_window_frame(worker, f);
        } else {
            kept.push_back(std::move(f));
        }
    }
    worker->runtime_lane.swap(kept);
    return false;
}

workerlet_result queue_frame(workerlet_worker* worker, const workerlet::protocol::Frame& frame) {
    std::vector<uint8_t> wire(0);
    if (!workerlet::protocol::encode(frame, &wire)) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    if (worker && worker->inspector_enabled) {
        return queue_runtime_frame_inspector(worker, frame.type, frame.request_id, std::move(wire));
    }
    const workerlet_result result = queue_wire(worker, wire);
    if (result == WORKERLET_OK && worker->ipc_metrics_enabled) {
        worker->ipc_metrics.queued_frames.fetch_add(1, std::memory_order_relaxed);
    }
    return result;
}

workerlet_result queue_chunked(workerlet_worker* worker, uint16_t type, uint64_t request_id,
                               const uint8_t* data, size_t size, bool mark_start, bool mark_end,
                               uint32_t first_flags = 0) {
    if (size && !data) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    if (!worker || worker->closed) {
        return WORKERLET_CLOSED;
    }
    const size_t frame_count = size == 0
                                   ? 1
                                   : size / workerlet::protocol::kMaxPayloadSize +
                                         (size % workerlet::protocol::kMaxPayloadSize != 0 ? 1 : 0);
    if (frame_count >
        (std::numeric_limits<size_t>::max() - size) / workerlet::protocol::kHeaderSize) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    const size_t wire_size = size + frame_count * workerlet::protocol::kHeaderSize;
    const bool startup =
        type == workerlet::protocol::kLoadBundle || type == workerlet::protocol::kLoadBinding;
    if (startup && !worker->protocol_ready) {
        const size_t queued = worker->inspector_enabled
                                  ? inspector_runtime_queued_bytes(worker)
                                  : worker->write_buffer.size() - worker->write_offset;
        if (!worker->startup_artifacts.empty() || wire_size > worker->max_queued_bytes ||
            queued > worker->max_queued_bytes - wire_size) {
            // Require room for one complete frame. A rejected load consumes no state.
            constexpr size_t max_staged = 64u * 1024u * 1024u;
            if (worker->max_queued_bytes <
                    workerlet::protocol::kMaxPayloadSize + workerlet::protocol::kHeaderSize ||
                wire_size > max_staged - worker->startup_bytes) {
                return WORKERLET_WOULD_BLOCK;
            }
            workerlet_worker::StartupArtifact artifact{type, first_flags, {}};
            if (size) {
                artifact.bytes.assign(data, data + size);
            }
            worker->startup_artifacts.push_back(std::move(artifact));
            worker->startup_bytes += wire_size;
            return WORKERLET_OK;
        }
    }
    if (worker->inspector_enabled) {
        if (!inspector_runtime_window_allows(worker, type, wire_size, frame_count)) {
            if (worker->ipc_metrics_enabled) {
                worker->ipc_metrics.queue_would_block.fetch_add(1, std::memory_order_relaxed);
            }
            return WORKERLET_WOULD_BLOCK;
        }
        const size_t queued = inspector_runtime_queued_bytes(worker);
        if (wire_size > worker->max_queued_bytes || queued > worker->max_queued_bytes - wire_size) {
            if (worker->ipc_metrics_enabled) {
                worker->ipc_metrics.queue_would_block.fetch_add(1, std::memory_order_relaxed);
            }
            return WORKERLET_WOULD_BLOCK;
        }
        std::vector<workerlet_worker::OutboundFrame> frames;
        frames.reserve(frame_count);
        size_t offset = 0;
        bool first = true;
        do {
            const size_t chunk_size =
                std::min(size - offset, static_cast<size_t>(workerlet::protocol::kMaxPayloadSize));
            workerlet::protocol::Frame frame;
            frame.type = type;
            frame.request_id = request_id;
            frame.flags = first ? first_flags : 0;
            if (first && mark_start) {
                frame.flags |= workerlet::protocol::kFlagStart;
            }
            if (offset + chunk_size == size && mark_end) {
                frame.flags |= workerlet::protocol::kFlagEnd;
            }
            if (chunk_size) {
                frame.payload.assign(data + offset, data + offset + chunk_size);
            }
            std::vector<uint8_t> wire(0);
            if (!workerlet::protocol::encode(frame, &wire)) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            workerlet_worker::OutboundFrame outbound;
            outbound.type = type;
            outbound.request_id = request_id;
            outbound.accounts_runtime_window =
                worker->protocol_ready && type != workerlet::protocol::kShutdown;
            outbound.wire = std::move(wire);
            frames.push_back(std::move(outbound));
            offset += chunk_size;
            first = false;
        } while (offset < size || first);
        for (auto& outbound : frames) {
            const size_t sz = outbound.wire.size();
            const bool accounts = outbound.accounts_runtime_window;
            worker->runtime_lane.push_back(std::move(outbound));
            worker->runtime_lane_bytes += sz;
            if (accounts) {
                worker->runtime_tx_bytes_total += sz;
                worker->runtime_tx_frames_total += 1;
            }
        }
        if (worker->ipc_metrics_enabled) {
            worker->ipc_metrics.queued_wire_bytes.fetch_add(wire_size, std::memory_order_relaxed);
            worker->ipc_metrics.queued_frames.fetch_add(frame_count, std::memory_order_relaxed);
            record_queued_high_water(worker, inspector_runtime_queued_bytes(worker));
        }
        return WORKERLET_OK;
    }
    const size_t queued = worker->write_buffer.size() - worker->write_offset;
    if (wire_size > worker->max_queued_bytes || queued > worker->max_queued_bytes - wire_size) {
        if (worker->ipc_metrics_enabled) {
            worker->ipc_metrics.queue_would_block.fetch_add(1, std::memory_order_relaxed);
        }
        return WORKERLET_WOULD_BLOCK;
    }

    std::vector<uint8_t> batch(0);
    batch.reserve(wire_size);
    size_t offset = 0;
    bool first = true;
    do {
        const size_t chunk_size =
            std::min(size - offset, static_cast<size_t>(workerlet::protocol::kMaxPayloadSize));
        workerlet::protocol::Frame frame;
        frame.type = type;
        frame.request_id = request_id;
        frame.flags = first ? first_flags : 0;
        if (first && mark_start) {
            frame.flags |= workerlet::protocol::kFlagStart;
        }
        if (offset + chunk_size == size && mark_end) {
            frame.flags |= workerlet::protocol::kFlagEnd;
        }
        if (chunk_size) {
            frame.payload.assign(data + offset, data + offset + chunk_size);
        }
        std::vector<uint8_t> wire(0);
        if (!workerlet::protocol::encode(frame, &wire)) {
            return WORKERLET_INVALID_ARGUMENT;
        }
        batch.insert(batch.end(), wire.begin(), wire.end());
        offset += chunk_size;
        first = false;
    } while (offset < size || first);
    const workerlet_result result = queue_wire(worker, batch);
    if (result == WORKERLET_OK && worker->ipc_metrics_enabled) {
        worker->ipc_metrics.queued_frames.fetch_add(frame_count, std::memory_order_relaxed);
    }
    return result;
}

using workerlet::protocol::append_string16;
using workerlet::protocol::append_string32;

namespace {

// Validate spawn options before creating a worker or acquiring OS resources.
struct ResolvedProtocol {
    uint64_t memory_budget = UINT64_MAX;
    uint16_t spawn_flags = 0;
    uint32_t capabilities = 0;
    workerlet::protocol::ChannelLimits limits;
    bool module_worker = false;
    workerlet::protocol::ModuleWorkerHelloExtension module_worker_ext;
    int64_t borrowed_source_handle = -1;
    uint64_t borrowed_source_size = 0;
};

// Field reader honoring the caller's descriptor size: only fields fully
// covered by caller_size are read.
bool options_covers(const workerlet_protocol_options* options, size_t field_offset,
                    size_t field_size, uint32_t caller_size) {
    return options != nullptr && field_offset + field_size <= caller_size &&
           field_offset + field_size <= options->struct_size;
}

workerlet_result resolve_protocol_options(const workerlet_protocol_options* options,
                                          ResolvedProtocol* out) {
    if (!options) {
        *out = ResolvedProtocol();
        return WORKERLET_OK;
    }
    const uint32_t caller_size = options->struct_size;
    // Fixed prefix every caller must provide.
    if (caller_size < offsetof(workerlet_protocol_options, capabilities) + sizeof(uint32_t)) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    uint32_t descriptor_version = 0;
    std::memcpy(&descriptor_version, &options->descriptor_version, sizeof(descriptor_version));
    if (descriptor_version != WORKERLET_PROTOCOL_DESCRIPTOR_VERSION &&
        descriptor_version != WORKERLET_PROTOCOL_DESCRIPTOR_VERSION_2 &&
        descriptor_version != WORKERLET_PROTOCOL_DESCRIPTOR_VERSION_3) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    ResolvedProtocol resolved;
    uint16_t spawn_flags = 0;
    std::memcpy(&spawn_flags, &options->spawn_flags, sizeof(spawn_flags));
    std::memcpy(&resolved.capabilities, &options->capabilities, sizeof(resolved.capabilities));
    if ((spawn_flags & ~static_cast<uint16_t>(WORKERLET_SPAWN_FLAGS_KNOWN_MASK)) != 0) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    resolved.spawn_flags = spawn_flags;
    if (options->wire_version != workerlet::protocol::kVersion) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    if ((resolved.capabilities & ~workerlet::protocol::kPublicCapabilitiesKnownMask) != 0 ||
        !workerlet::protocol::capabilities_satisfy_closure(resolved.capabilities)) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    const bool wants_module_worker =
        (resolved.capabilities & workerlet::protocol::kCapModuleWorker) != 0;
    const bool wants_compat_v2 =
        (resolved.capabilities &
         (workerlet::protocol::kCapNodejsCompat | workerlet::protocol::kCapServiceWorker)) != 0;
    if (descriptor_version == WORKERLET_PROTOCOL_DESCRIPTOR_VERSION) {
        if (wants_module_worker || wants_compat_v2) {
            return WORKERLET_INVALID_ARGUMENT;
        }
    } else {
        if (!options_covers(options, offsetof(workerlet_protocol_options, module_worker),
                            sizeof(options->module_worker), caller_size)) {
            return WORKERLET_INVALID_ARGUMENT;
        }
        const workerlet_module_worker_options* mw = nullptr;
        std::memcpy(&mw, &options->module_worker, sizeof(mw));
        if (!wants_module_worker) {
            if (mw != nullptr) {
                return WORKERLET_INVALID_ARGUMENT;
            }
        } else {
            resolved.module_worker = true;
            resolved.module_worker_ext = workerlet::protocol::ModuleWorkerHelloExtension{};
            resolved.module_worker_ext.max_active_tails = 0; // derive from max_inflight if 0
            if (mw != nullptr) {
                if (mw->struct_size != sizeof(workerlet_module_worker_options) ||
                    mw->version != WORKERLET_MODULE_WORKER_OPTIONS_VERSION || mw->reserved != 0 ||
                    mw->tail_timeout_ms > workerlet::protocol::kMaxModuleWorkerTailTimeoutMs ||
                    mw->max_active_tails > workerlet::protocol::kMaxModuleWorkerActiveTails ||
                    mw->binding_env_count >
                        workerlet::protocol::kMaxModuleWorkerBindingEnvEntries ||
                    (mw->binding_env_count != 0 && mw->binding_env_entries == nullptr)) {
                    return WORKERLET_INVALID_ARGUMENT;
                }
                resolved.module_worker_ext.tail_timeout_ms = mw->tail_timeout_ms;
                resolved.module_worker_ext.max_active_tails = mw->max_active_tails;
                resolved.module_worker_ext.binding_env_entries.reserve(mw->binding_env_count);
                for (uint32_t i = 0; i < mw->binding_env_count; ++i) {
                    const workerlet_binding_env_entry& entry = mw->binding_env_entries[i];
                    if (!entry.binding_id || !entry.env_name) {
                        return WORKERLET_INVALID_ARGUMENT;
                    }
                    std::string binding_id(entry.binding_id);
                    std::string env_name(entry.env_name);
                    if (!workerlet::protocol::valid_module_worker_binding_id(binding_id) ||
                        !workerlet::protocol::valid_module_worker_env_name(env_name)) {
                        return WORKERLET_INVALID_ARGUMENT;
                    }
                    resolved.module_worker_ext.binding_env_entries.emplace_back(
                        std::move(binding_id), std::move(env_name));
                }
                std::sort(
                    resolved.module_worker_ext.binding_env_entries.begin(),
                    resolved.module_worker_ext.binding_env_entries.end(),
                    [](const std::pair<std::string, std::string>& a,
                       const std::pair<std::string, std::string>& b) { return a.first < b.first; });
                std::set<std::string> seen_env_names;
                for (size_t i = 0; i < resolved.module_worker_ext.binding_env_entries.size(); ++i) {
                    if (i > 0 && resolved.module_worker_ext.binding_env_entries[i - 1].first ==
                                     resolved.module_worker_ext.binding_env_entries[i].first) {
                        return WORKERLET_INVALID_ARGUMENT;
                    }
                    if (!seen_env_names
                             .insert(resolved.module_worker_ext.binding_env_entries[i].second)
                             .second) {
                        return WORKERLET_INVALID_ARGUMENT;
                    }
                }
                if (workerlet::protocol::hello_module_worker_extension_body_size(
                        resolved.module_worker_ext) >
                    workerlet::protocol::kMaxModuleWorkerHelloExtBytes) {
                    return WORKERLET_INVALID_ARGUMENT;
                }
            }
        }
    }
    if (descriptor_version >= WORKERLET_PROTOCOL_DESCRIPTOR_VERSION_3) {
        static constexpr uint64_t kMaxBorrowedSourceBytes = 16ULL * 1024ULL * 1024ULL;
        if (!options_covers(options, offsetof(workerlet_protocol_options, borrowed_source_handle),
                            sizeof(options->borrowed_source_handle), caller_size) ||
            !options_covers(options, offsetof(workerlet_protocol_options, borrowed_source_size),
                            sizeof(options->borrowed_source_size), caller_size)) {
            return WORKERLET_INVALID_ARGUMENT;
        }
        int64_t handle = -1;
        uint64_t size = 0;
        std::memcpy(&handle, &options->borrowed_source_handle, sizeof(handle));
        std::memcpy(&size, &options->borrowed_source_size, sizeof(size));
        if (handle == -1) {
            if (size != 0) {
                return WORKERLET_INVALID_ARGUMENT;
            }
        } else {
            if (size == 0 || size > kMaxBorrowedSourceBytes) {
                return WORKERLET_INVALID_ARGUMENT;
            }
#if defined(_WIN32)
            if (handle <= 0 ||
                reinterpret_cast<HANDLE>(static_cast<uintptr_t>(handle)) == INVALID_HANDLE_VALUE) {
                return WORKERLET_INVALID_ARGUMENT;
            }
#else
            if (handle < 0 || handle > static_cast<int64_t>(std::numeric_limits<int>::max())) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            const int source_fd = static_cast<int>(handle);
            const int fd_flags = fcntl(source_fd, F_GETFL);
            if (fd_flags < 0 || (fd_flags & O_ACCMODE) != O_RDONLY) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            struct stat st;
            if (fstat(source_fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
                static_cast<uint64_t>(st.st_size) != size) {
                return WORKERLET_INVALID_ARGUMENT;
            }
#endif
            resolved.borrowed_source_handle = handle;
            resolved.borrowed_source_size = size;
        }
    }
    // Channel features ride on the A2 layout (frozen v4.1): every
    // channel capability requires WORKERLET_PROTOCOL_CAP_CHANNEL_LAYOUT_A2
    // and DUPLEX; the closure check above enforces exactly that.
    if (options_covers(options, offsetof(workerlet_protocol_options, reserved32), sizeof(uint32_t),
                       caller_size)) {
        uint32_t reserved32 = 0;
        std::memcpy(&reserved32, &options->reserved32, sizeof(reserved32));
        if (reserved32 != 0) {
            return WORKERLET_INVALID_ARGUMENT;
        }
    }
    // Channel limits (A2): zero selects the deployment default;
    // nonzero values must satisfy the frozen Hello extension bounds
    // (validate_channel_limits mirrors the wire-side contract).
    workerlet::protocol::ChannelLimits limits;
    limits.max_channels = 128;
    limits.max_message_bytes = 1024u * 1024u;
    limits.reassembly_budget_bytes = 16u * 1024u * 1024u;
    limits.send_budget_bytes = 16u * 1024u * 1024u;
    limits.close_timeout_ms = 5000;
    limits.dial_timeout_ms = 10000;
    limits.idle_timeout_ms = 0;
    limits.per_channel_queue_bytes = 4u * 1024u * 1024u;
#define WORKERLET_READ_OPTION_U32(field)                                                           \
    do {                                                                                           \
        if (options_covers(options, offsetof(workerlet_protocol_options, field), sizeof(uint32_t), \
                           caller_size)) {                                                         \
            uint32_t value = 0;                                                                    \
            std::memcpy(&value, &options->field, sizeof(value));                                   \
            if (value != 0) {                                                                      \
                limits.field = value;                                                              \
            }                                                                                      \
        }                                                                                          \
    } while (0)
#define WORKERLET_READ_OPTION_U64(field)                                                           \
    do {                                                                                           \
        if (options_covers(options, offsetof(workerlet_protocol_options, field), sizeof(uint64_t), \
                           caller_size)) {                                                         \
            uint64_t value = 0;                                                                    \
            std::memcpy(&value, &options->field, sizeof(value));                                   \
            if (value != 0) {                                                                      \
                limits.field = value;                                                              \
            }                                                                                      \
        }                                                                                          \
    } while (0)
    WORKERLET_READ_OPTION_U32(max_channels);
    WORKERLET_READ_OPTION_U64(max_message_bytes);
    WORKERLET_READ_OPTION_U64(reassembly_budget_bytes);
    WORKERLET_READ_OPTION_U64(send_budget_bytes);
    WORKERLET_READ_OPTION_U32(close_timeout_ms);
    WORKERLET_READ_OPTION_U32(dial_timeout_ms);
    WORKERLET_READ_OPTION_U32(idle_timeout_ms);
    WORKERLET_READ_OPTION_U32(per_channel_queue_bytes);
#undef WORKERLET_READ_OPTION_U32
#undef WORKERLET_READ_OPTION_U64
    if (!workerlet::protocol::validate_channel_limits(limits)) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    resolved.limits = limits;
    *out = resolved;
    return WORKERLET_OK;
}

} // namespace

workerlet_result send_hello(workerlet_worker* worker, const workerlet_worker_config& config,
                            const workerlet::CapabilityPolicy& validated_capability,
                            uint32_t file_descriptor_limit,
                            uint32_t preinstalled_sandbox_features) {
    workerlet::protocol::Frame frame;
    frame.type = workerlet::protocol::kHello;
    frame.flags = 0;
    frame.request_id = 0;
    // The registry validates the host's own HELLO (bootstrap rule);
    // it needs the wire version on the in-memory frame.
    workerlet::protocol::append_u32(&frame.payload, WORKERLET_ABI_VERSION);
    workerlet::protocol::append_u64(&frame.payload, config.js_heap_limit);
    workerlet::protocol::append_u64(&frame.payload, config.process_memory_limit);
    workerlet::protocol::append_u32(&frame.payload, file_descriptor_limit);
    workerlet::protocol::append_u64(&frame.payload, config.request_timeout_ms);
    workerlet::protocol::append_u32(&frame.payload, config.js_stack_size);
    workerlet::protocol::append_u32(&frame.payload, config.max_inflight_requests);
    workerlet::protocol::append_u32(&frame.payload, config.initial_stream_window);
    workerlet::protocol::append_u32(&frame.payload, config.max_header_bytes);
    workerlet::protocol::append_u32(&frame.payload, config.max_queued_bytes);
    frame.payload.push_back(config.strict_sandbox);
    workerlet::protocol::append_u32(&frame.payload, config.sandbox_required_features);
    workerlet::protocol::append_u32(&frame.payload, preinstalled_sandbox_features);
    const char* ca_bundle = config.tls_ca_bundle_path ? config.tls_ca_bundle_path : "";
    if (!append_string16(&frame.payload, reinterpret_cast<const uint8_t*>(ca_bundle),
                         std::strlen(ca_bundle))) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    workerlet::protocol::append_u64(&frame.payload, config.max_fetch_request_body_bytes);
    workerlet::protocol::append_u64(&frame.payload, config.max_fetch_response_body_bytes);
    const workerlet_egress_policy* policy = config.egress_policy;
    workerlet::protocol::append_u32(
        &frame.payload,
        static_cast<uint32_t>(policy ? policy->default_action : WORKERLET_EGRESS_DENY));
    workerlet::protocol::append_u32(&frame.payload, policy ? policy->rule_count : 0);
    if (policy) {
        for (uint32_t index = 0; index < policy->rule_count; ++index) {
            const workerlet_egress_rule& rule = policy->rules[index];
            workerlet::protocol::append_u32(&frame.payload, static_cast<uint32_t>(rule.action));
            workerlet::protocol::append_u16(&frame.payload, rule.port_start);
            workerlet::protocol::append_u16(&frame.payload, rule.port_end);
            workerlet::protocol::append_u32(&frame.payload, rule.rule_id);
            if (!append_string16(&frame.payload, reinterpret_cast<const uint8_t*>(rule.target),
                                 std::strlen(rule.target))) {
                return WORKERLET_INVALID_ARGUMENT;
            }
        }
    }
    frame.payload.push_back(policy ? 1 : 0);
    const workerlet_capability_policy* capability = config.capability_policy;
    workerlet::protocol::append_u32(&frame.payload, capability ? capability->version : 0);
    const char* application_identity =
        capability && capability->application_identity ? capability->application_identity : "";
    if (!append_string16(&frame.payload, reinterpret_cast<const uint8_t*>(application_identity),
                         std::strlen(application_identity))) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    workerlet::protocol::append_u16(
        &frame.payload, static_cast<uint16_t>(capability ? capability->allowed_module_count : 0));
    if (capability) {
        for (uint32_t index = 0; index < capability->allowed_module_count; ++index) {
            const char* module = capability->allowed_modules[index];
            if (!append_string16(&frame.payload, reinterpret_cast<const uint8_t*>(module),
                                 std::strlen(module))) {
                return WORKERLET_INVALID_ARGUMENT;
            }
        }
    }
    workerlet::protocol::append_u16(&frame.payload,
                                    static_cast<uint16_t>(capability ? capability->rule_count : 0));
    if (capability) {
        for (uint32_t index = 0; index < capability->rule_count; ++index) {
            const workerlet_permission_rule& rule = capability->rules[index];
            workerlet::protocol::append_u32(&frame.payload, static_cast<uint32_t>(rule.action));
            workerlet::protocol::append_u32(&frame.payload, static_cast<uint32_t>(rule.permission));
            workerlet::protocol::append_u32(&frame.payload, rule.rule_id);
            const char* resource = rule.resource ? rule.resource : "";
            if (!append_string16(&frame.payload, reinterpret_cast<const uint8_t*>(resource),
                                 std::strlen(resource))) {
                return WORKERLET_INVALID_ARGUMENT;
            }
        }
    }
    const workerlet_egress_policy* capability_net = capability ? capability->net_policy : NULL;
    workerlet::protocol::append_u32(
        &frame.payload, static_cast<uint32_t>(capability_net ? capability_net->default_action
                                                             : WORKERLET_EGRESS_DENY));
    workerlet::protocol::append_u32(&frame.payload,
                                    capability_net ? capability_net->rule_count : 0);
    if (capability_net) {
        for (uint32_t index = 0; index < capability_net->rule_count; ++index) {
            const workerlet_egress_rule& rule = capability_net->rules[index];
            workerlet::protocol::append_u32(&frame.payload, static_cast<uint32_t>(rule.action));
            workerlet::protocol::append_u16(&frame.payload, rule.port_start);
            workerlet::protocol::append_u16(&frame.payload, rule.port_end);
            workerlet::protocol::append_u32(&frame.payload, rule.rule_id);
            if (!append_string16(&frame.payload, reinterpret_cast<const uint8_t*>(rule.target),
                                 std::strlen(rule.target))) {
                return WORKERLET_INVALID_ARGUMENT;
            }
        }
    }
    const std::vector<std::pair<std::string, std::string>>& environment =
        validated_capability.env_entries();
    workerlet::protocol::append_u16(&frame.payload, static_cast<uint16_t>(environment.size()));
    for (std::vector<std::pair<std::string, std::string>>::const_iterator it = environment.begin();
         it != environment.end(); ++it) {
        if (!append_string16(&frame.payload, reinterpret_cast<const uint8_t*>(it->first.data()),
                             it->first.size())) {
            return WORKERLET_INVALID_ARGUMENT;
        }
        if (!append_string16(&frame.payload, reinterpret_cast<const uint8_t*>(it->second.data()),
                             it->second.size())) {
            return WORKERLET_INVALID_ARGUMENT;
        }
    }
    // Amended §1.2 (v4.1) & module-worker-runtime.md §5.2:
    // [startup payload][optional A2 limits extension][optional Module Worker extension]
    // [8-byte capability tail].
    if ((worker->protocol_capabilities & workerlet::protocol::kCapChannelLayoutA2) != 0 &&
        !workerlet::protocol::append_hello_a2_extension(&frame.payload, worker->protocol_limits)) {
        return WORKERLET_INTERNAL_ERROR;
    }
    if (worker->module_worker_enabled && !workerlet::protocol::append_hello_module_worker_extension(
                                             &frame.payload, worker->module_worker_ext)) {
        return WORKERLET_INTERNAL_ERROR;
    }
    if (worker->memory_budget != UINT64_MAX) {
        workerlet::protocol::append_u64(&frame.payload, worker->memory_budget);
    }
    workerlet::protocol::append_u32(&frame.payload, worker->protocol_capabilities);
    workerlet::protocol::append_u32(&frame.payload, 0);
    // The registry validates the host's own HELLO first (bootstrap
    // rule: HELLO is frame one, from the host).
    if (worker->channel_registry_live) {
        const workerlet::ChannelRegistry::ApplyResult applied =
            worker->channel_registry.apply(workerlet::ChannelSide::Host, frame);
        if (!applied.accepted) {
            return WORKERLET_INTERNAL_ERROR;
        }
    }
    return queue_frame(worker, frame);
}

#if defined(__linux__)
using workerlet::cgroup_read_at;
using workerlet::cgroup_write_at;
using workerlet::cgroup_value_matches;

struct CgroupSetting {
    std::string name;
    std::string desired;
    std::string original;
    bool applied;

    CgroupSetting(const char* setting_name, const std::string& setting_value)
        : name(setting_name), desired(setting_value), applied(false) {}
};

std::string cgroup_limit_value(uint64_t value) {
    return value == WORKERLET_RESOURCE_UNLIMITED ? std::string("max") : std::to_string(value);
}

bool cgroup_pid_list_contains(const std::string& members, const std::string& pid) {
    size_t begin = 0;
    while (begin <= members.size()) {
        const size_t end = members.find('\n', begin);
        const size_t length = end == std::string::npos ? members.size() - begin : end - begin;
        if (length == pid.size() && members.compare(begin, length, pid) == 0) {
            return true;
        }
        if (end == std::string::npos) {
            break;
        }
        begin = end + 1;
    }
    return false;
}

void rollback_cgroup_settings(int directory, std::vector<CgroupSetting>* settings) {
    for (std::vector<CgroupSetting>::reverse_iterator it = settings->rbegin();
         it != settings->rend(); ++it) {
        if (it->applied) {
            cgroup_write_at(directory, it->name.c_str(), it->original);
        }
    }
}

bool configure_and_attach_cgroup_v2(pid_t pid, const char* path,
                                    const workerlet_resource_limits& limits) {
    const int directory = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory < 0) {
        return false;
    }
    struct statfs filesystem;
    if (fstatfs(directory, &filesystem) != 0 ||
        static_cast<unsigned long>(filesystem.f_type) !=
            static_cast<unsigned long>(CGROUP2_SUPER_MAGIC)) {
        close(directory);
        errno = ENOTSUP;
        return false;
    }

    std::vector<CgroupSetting> settings;
    if ((limits.enabled_fields & WORKERLET_RESOURCE_LIMIT_CGROUP_CPU_MAX) != 0) {
        settings.push_back(
            CgroupSetting("cpu.max", cgroup_limit_value(limits.cgroup_cpu_quota_us) + " " +
                                         std::to_string(limits.cgroup_cpu_period_us)));
    }
    if ((limits.enabled_fields & WORKERLET_RESOURCE_LIMIT_CGROUP_CPU_WEIGHT) != 0) {
        settings.push_back(CgroupSetting("cpu.weight", std::to_string(limits.cgroup_cpu_weight)));
    }
    if ((limits.enabled_fields & WORKERLET_RESOURCE_LIMIT_CGROUP_MEMORY_HIGH) != 0) {
        settings.push_back(
            CgroupSetting("memory.high", cgroup_limit_value(limits.cgroup_memory_high_bytes)));
    }
    if ((limits.enabled_fields & WORKERLET_RESOURCE_LIMIT_CGROUP_MEMORY_MAX) != 0) {
        settings.push_back(
            CgroupSetting("memory.max", cgroup_limit_value(limits.cgroup_memory_max_bytes)));
    }
    if ((limits.enabled_fields & WORKERLET_RESOURCE_LIMIT_CGROUP_MEMORY_SWAP_MAX) != 0) {
        settings.push_back(CgroupSetting("memory.swap.max",
                                         cgroup_limit_value(limits.cgroup_memory_swap_max_bytes)));
    }
    if ((limits.enabled_fields & WORKERLET_RESOURCE_LIMIT_CGROUP_PIDS_MAX) != 0) {
        settings.push_back(
            CgroupSetting("pids.max", limits.cgroup_pids_max == WORKERLET_RESOURCE_PIDS_UNLIMITED
                                          ? std::string("max")
                                          : std::to_string(limits.cgroup_pids_max)));
    }

    for (std::vector<CgroupSetting>::iterator it = settings.begin(); it != settings.end(); ++it) {
        if (!cgroup_read_at(directory, it->name.c_str(), &it->original)) {
            close(directory);
            return false;
        }
    }
    for (std::vector<CgroupSetting>::iterator it = settings.begin(); it != settings.end(); ++it) {
        /*
         * Mark it before the write so even an unexpected short controller
         * write is restored from the value captured above.
         */
        it->applied = true;
        if (!cgroup_write_at(directory, it->name.c_str(), it->desired)) {
            const int failure = errno;
            rollback_cgroup_settings(directory, &settings);
            close(directory);
            errno = failure;
            return false;
        }
        std::string actual;
        const bool read_back = cgroup_read_at(directory, it->name.c_str(), &actual);
        if (!read_back || !cgroup_value_matches(it->name, it->desired, actual)) {
            const int failure = read_back ? EIO : errno;
            rollback_cgroup_settings(directory, &settings);
            close(directory);
            errno = failure;
            return false;
        }
    }

    const std::string value = std::to_string(pid);
    if (!cgroup_write_at(directory, "cgroup.procs", value)) {
        const int failure = errno;
        rollback_cgroup_settings(directory, &settings);
        close(directory);
        errno = failure;
        return false;
    }
    std::string members;
    const bool membership_read = cgroup_read_at(directory, "cgroup.procs", &members);
    if (!membership_read || !cgroup_pid_list_contains(members, value)) {
        const int failure = membership_read ? EIO : errno;
        rollback_cgroup_settings(directory, &settings);
        close(directory);
        errno = failure;
        return false;
    }
    close(directory);
    return true;
}
#endif

bool decode_header_at(const workerlet_event* event, size_t wanted_index, size_t* out_count,
                      workerlet_header* out_header);

workerlet_result map_frame_to_event(workerlet_worker* worker,
                                    const workerlet::protocol::Frame& frame,
                                    const uint8_t* payload_data, size_t payload_size,
                                    workerlet_event* event) {
    event->type = WORKERLET_EVENT_NONE;
    event->request_id = frame.request_id;
    event->flags = frame.flags;
    event->status = 0;
    event->credit = 0;

    event->payload.data = payload_size == 0 ? NULL : payload_data;
    event->payload.size = payload_size;

    // FetchRPC v4 A2 channel frames (T07): validate through the
    // shared registry (worker side), then surface as typed channel
    // events whose payload is the raw A2 frame payload for
    // workerlet_channel_event_decode.
    if (frame.type >= workerlet::protocol::kChannelOpen &&
        frame.type <= workerlet::protocol::kConnectionLifetime) {
        if (!worker->channel_registry_live || !event->payload.data) {
            return WORKERLET_PROTOCOL_ERROR;
        }
        workerlet::protocol::Frame registry_frame = frame;
        registry_frame.payload.assign(event->payload.data,
                                      event->payload.data + event->payload.size);
        const workerlet::ChannelRegistry::ApplyResult applied =
            worker->channel_registry.apply(workerlet::ChannelSide::Worker, registry_frame);
        if (!applied.accepted) {
            return WORKERLET_PROTOCOL_ERROR;
        }
        sync_channel_clock_arm(worker);
        if (applied.discard)
            return WORKERLET_OK; // caller loops past EVENT_NONE
        switch (frame.type) {
        case workerlet::protocol::kChannelOpen:
            event->type = WORKERLET_EVENT_CHANNEL_DIAL;
            break;
        case workerlet::protocol::kChannelData:
            event->type = WORKERLET_EVENT_CHANNEL_DATA;
            break;
        case workerlet::protocol::kChannelCredit:
            event->type = WORKERLET_EVENT_CHANNEL_CREDIT;
            break;
        case workerlet::protocol::kChannelHalfClose:
            event->type = WORKERLET_EVENT_CHANNEL_HALF_CLOSE;
            break;
        case workerlet::protocol::kChannelClose:
            event->type = WORKERLET_EVENT_CHANNEL_CLOSE;
            break;
        case workerlet::protocol::kChannelCancel:
            event->type = WORKERLET_EVENT_CHANNEL_CANCEL;
            break;
        case workerlet::protocol::kChannelAck:
            event->type = WORKERLET_EVENT_CHANNEL_ACK;
            if (worker->module_worker_enabled) {
                workerlet::protocol::ChannelAckPayload ack;
                std::string ack_err;
                if (workerlet::protocol::decode_channel_ack(event->payload.data,
                                                            event->payload.size, &ack, &ack_err) &&
                    ack.kind == workerlet::protocol::kAckCancel) {
                    uint64_t matched_request_id = 0;
                    for (const auto& slot : worker->pending_cancel_requests.raw_slots()) {
                        if (slot.occupied && slot.second.upgrade_channel_id == ack.channel_id) {
                            matched_request_id = slot.first;
                            break;
                        }
                    }
                    if (matched_request_id != 0) {
                        worker->pending_cancel_requests.erase(matched_request_id);
                        forget_canceled_request(worker, matched_request_id);
                    }
                }
            }
            break;
        case workerlet::protocol::kConnectionLifetime: {
            event->type = WORKERLET_EVENT_CONNECTION_LIFETIME;
            const size_t retained = worker->channel_registry.retained_owner_count();
            if (retained > std::numeric_limits<uint32_t>::max())
                return WORKERLET_PROTOCOL_ERROR;
            event->credit = static_cast<uint32_t>(retained);
            break;
        }
        default:
            return WORKERLET_PROTOCOL_ERROR;
        }
        event->request_id = 0; // channel frames never carry one
        return WORKERLET_OK;
    }

    // Inspector frames (Wire v4 types 29..31, single-worker-cdp.md §7.3).
    if (frame.type >= workerlet::protocol::kInspectorConfig &&
        frame.type <= workerlet::protocol::kInspectorMessage) {
        if (!worker->inspector_enabled) {
            return WORKERLET_PROTOCOL_ERROR;
        }
        if (frame.type == workerlet::protocol::kInspectorConfig) {
            // H -> W only.
            return WORKERLET_PROTOCOL_ERROR;
        }
        if (frame.type == workerlet::protocol::kInspectorControl) {
            if (frame.flags != 0) {
                return WORKERLET_PROTOCOL_ERROR;
            }
            workerlet::protocol::InspectorControlPayload ctrl;
            std::string decode_error;
            if (!workerlet::protocol::decode_inspector_control(payload_data, payload_size, &ctrl,
                                                               &decode_error)) {
                return WORKERLET_PROTOCOL_ERROR;
            }
            worker->inspector_rx_frames++;
            switch (ctrl.op) {
            case workerlet::protocol::kInspectorOpTargetRegistered: {
                if (worker->inspector_ready || worker->protocol_ready) {
                    return WORKERLET_PROTOCOL_ERROR;
                }
                if (worker->inspector_event_callback) {
                    workerlet::inspector::Event ev;
                    ev.kind = workerlet::inspector::EventKind::kTargetRegistered;
                    ev.target_id = frame.request_id;
                    ev.target_kind = ctrl.target_kind;
                    ev.target_name = std::move(ctrl.target_name);
                    ev.target_uuid = std::move(ctrl.target_uuid);
                    worker->inspector_event_callback(ev);
                }
                return WORKERLET_OK;
            }
            case workerlet::protocol::kInspectorOpPauseStateChanged: {
                if (!worker->inspector_ready) {
                    return WORKERLET_PROTOCOL_ERROR;
                }
                const bool now_paused =
                    ctrl.pause_state != workerlet::protocol::kInspectorStateRunning;
                if (now_paused && !worker->inspector_paused) {
                    worker->inspector_pause_started = std::chrono::steady_clock::now();
                    worker->inspector_paused = true;
                } else if (!now_paused && worker->inspector_paused) {
                    const auto now = std::chrono::steady_clock::now();
                    const auto delta = now > worker->inspector_pause_started
                                           ? (now - worker->inspector_pause_started)
                                           : std::chrono::steady_clock::duration::zero();
                    for (workerlet_worker::FlatRequestMap::Entry& slot :
                         worker->requests.raw_slots()) {
                        if (!slot.occupied) {
                            continue;
                        }
                        slot.second.deadline += delta;
                        if (slot.second.observed_watchdog_deadline !=
                            std::chrono::steady_clock::time_point{}) {
                            slot.second.observed_watchdog_deadline += delta;
                        }
                    }
                    for (workerlet_worker::FlatPendingCancelMap::Entry& slot :
                         worker->pending_cancel_requests.raw_slots()) {
                        if (!slot.occupied) {
                            continue;
                        }
                        slot.second.deadline += delta;
                        if (slot.second.observed_watchdog_deadline !=
                            std::chrono::steady_clock::time_point{}) {
                            slot.second.observed_watchdog_deadline += delta;
                        }
                    }
                    if (worker->channel_clock_active) {
                        worker->channel_clock += delta;
                    }
                    worker->inspector_paused = false;
                }
                if (worker->inspector_event_callback) {
                    workerlet::inspector::Event ev;
                    ev.kind = workerlet::inspector::EventKind::kPauseStateChanged;
                    ev.target_id = frame.request_id;
                    ev.pause_state = ctrl.pause_state;
                    worker->inspector_event_callback(ev);
                }
                return WORKERLET_OK;
            }
            case workerlet::protocol::kInspectorOpInspectorReady: {
                if (frame.request_id != 0 || worker->inspector_ready || worker->protocol_ready) {
                    return WORKERLET_PROTOCOL_ERROR;
                }
                const uint32_t caps = ctrl.confirmed_capabilities;
                if ((caps & ~workerlet::protocol::kCapabilitiesKnownMask) != 0 ||
                    !workerlet::protocol::capabilities_satisfy_closure(caps) ||
                    (caps & workerlet::protocol::kCapInspector) == 0) {
                    return WORKERLET_PROTOCOL_ERROR;
                }
                worker->inspector_ready = true;
                worker->inspector_confirmed_capabilities = caps;
                if (worker->inspector_event_callback) {
                    workerlet::inspector::Event ev;
                    ev.kind = workerlet::inspector::EventKind::kInspectorReady;
                    ev.confirmed_capabilities = caps;
                    worker->inspector_event_callback(ev);
                }
                return WORKERLET_OK;
            }
            case workerlet::protocol::kInspectorOpRequestTargetDisconnect: {
                if (!worker->inspector_ready) {
                    return WORKERLET_PROTOCOL_ERROR;
                }
                if (worker->inspector_event_callback) {
                    workerlet::inspector::Event ev;
                    ev.kind = workerlet::inspector::EventKind::kRequestTargetDisconnect;
                    ev.target_id = frame.request_id;
                    ev.conn_seq = ctrl.conn_seq;
                    ev.ws_close_code = ctrl.ws_close_code;
                    ev.reason = std::move(ctrl.disconnect_reason);
                    worker->inspector_event_callback(ev);
                }
                return WORKERLET_OK;
            }
            case workerlet::protocol::kInspectorOpRuntimeConsumptionAck: {
                if (!worker->protocol_ready || frame.request_id != 0) {
                    return WORKERLET_PROTOCOL_ERROR;
                }
                if (ctrl.cumulative_consumed_bytes < worker->runtime_acked_bytes ||
                    ctrl.cumulative_consumed_frames < worker->runtime_acked_frames ||
                    ctrl.cumulative_consumed_bytes > worker->runtime_tx_bytes_total ||
                    ctrl.cumulative_consumed_frames > worker->runtime_tx_frames_total) {
                    return WORKERLET_PROTOCOL_ERROR;
                }
                worker->runtime_acked_bytes = ctrl.cumulative_consumed_bytes;
                worker->runtime_acked_frames = ctrl.cumulative_consumed_frames;
                return WORKERLET_OK;
            }
            case workerlet::protocol::kInspectorOpRequestTerminated: {
                if (!worker->protocol_ready || frame.request_id != 0 ||
                    ctrl.terminated_request_id == 0) {
                    return WORKERLET_PROTOCOL_ERROR;
                }
                if (worker->inspector_event_callback) {
                    workerlet::inspector::Event ev;
                    ev.kind = workerlet::inspector::EventKind::kRequestTerminated;
                    ev.target_id = frame.request_id;
                    ev.terminated_request_id = ctrl.terminated_request_id;
                    worker->inspector_event_callback(ev);
                }
                return WORKERLET_OK;
            }
            default:
                // H -> W control opcodes (1..5) are invalid in W -> H direction.
                return WORKERLET_PROTOCOL_ERROR;
            }
        }
        // kInspectorMessage = 31.
        if (!worker->inspector_ready) {
            return WORKERLET_PROTOCOL_ERROR;
        }
        uint32_t conn_seq = 0;
        const uint8_t* slice_data = nullptr;
        size_t slice_size = 0;
        std::string decode_error;
        if (!workerlet::protocol::decode_inspector_message_view(
                payload_data, payload_size, &conn_seq, &slice_data, &slice_size, &decode_error)) {
            return WORKERLET_PROTOCOL_ERROR;
        }
        worker->inspector_rx_frames++;
        if (worker->inspector_event_callback) {
            workerlet::inspector::Event ev;
            ev.kind = workerlet::inspector::EventKind::kMessage;
            ev.target_id = frame.request_id;
            ev.conn_seq = conn_seq;
            ev.message_flags = frame.flags;
            ev.message_slice.assign(slice_data, slice_data + slice_size);
            worker->inspector_event_callback(ev);
        }
        return WORKERLET_OK;
    }

    if (frame.type == workerlet::protocol::kTailLifecycle) {
        if (!worker->module_worker_enabled || !worker->protocol_ready || frame.flags != 0 ||
            frame.request_id == 0 || !payload_data) {
            return WORKERLET_PROTOCOL_ERROR;
        }
        workerlet::protocol::TailLifecyclePayload tl;
        std::string decode_error;
        if (!workerlet::protocol::decode_tail_lifecycle(payload_data, payload_size, &tl,
                                                        &decode_error)) {
            return WORKERLET_PROTOCOL_ERROR;
        }
        if (tl.event_kind == workerlet::protocol::kTailEntered) {
            if (!worker->active_tail_ids.emplace(frame.request_id, static_cast<uint8_t>(1))
                     .second) {
                return WORKERLET_PROTOCOL_ERROR;
            }
        } else {
            if (worker->active_tail_ids.erase(frame.request_id) != 1) {
                return WORKERLET_PROTOCOL_ERROR;
            }
        }
        event->type = WORKERLET_EVENT_TAIL_LIFECYCLE;
        event->request_id = frame.request_id;
        event->status = tl.event_kind;
        event->flags = 0;
        event->credit = tl.active_tails_total;
        event->payload.data = payload_data;
        event->payload.size = payload_size;
        return WORKERLET_OK;
    }

    switch (frame.type) {
    case workerlet::protocol::kReady:
        event->type = WORKERLET_EVENT_READY;
        {
            // Amended §1.2 (v4.1): READY appends the worker's
            // capability bitset; unknown bits, nonzero reserved,
            // or a closure violation are protocol errors. The tail
            // is split FIRST and stripped, so the sandbox proof
            // verifier downstream reads exactly the standard
            // compatibility/proof payload and never has to guess
            // the trailing format (GLM plan T07).
            if (event->payload.size < workerlet::protocol::kHelloV4TailSize) {
                return WORKERLET_PROTOCOL_ERROR;
            }
            const uint8_t* tail =
                event->payload.data + event->payload.size - workerlet::protocol::kHelloV4TailSize;
            uint32_t caps = workerlet::protocol::load_u32_at(tail);
            uint32_t reserved = workerlet::protocol::load_u32_at(tail + 4);
            if (reserved != 0 || (caps & ~workerlet::protocol::kCapabilitiesKnownMask) != 0 ||
                !workerlet::protocol::capabilities_satisfy_closure(caps)) {
                return WORKERLET_PROTOCOL_ERROR;
            }
            if (worker->inspector_enabled) {
                if (!worker->inspector_ready || caps != worker->inspector_confirmed_capabilities) {
                    return WORKERLET_PROTOCOL_ERROR;
                }
            }
            if ((caps & workerlet::protocol::kCapWorkerMemory) !=
                (worker->protocol_capabilities & workerlet::protocol::kCapWorkerMemory)) {
                return WORKERLET_PROTOCOL_ERROR;
            }
            if (worker->module_worker_enabled &&
                (caps & workerlet::protocol::kCapModuleWorker) == 0) {
                return WORKERLET_PROTOCOL_ERROR;
            }
            if ((worker->protocol_capabilities & workerlet::protocol::kCapNodejsCompat) != 0 &&
                (caps & workerlet::protocol::kCapNodejsCompat) == 0) {
                return WORKERLET_PROTOCOL_ERROR;
            }
            if ((worker->protocol_capabilities & workerlet::protocol::kCapServiceWorker) != 0 &&
                (caps & workerlet::protocol::kCapServiceWorker) == 0) {
                return WORKERLET_PROTOCOL_ERROR;
            }
            if (worker->channel_registry_live) {
                // the zero-copy parse borrows payload bytes from parser_;
                // attach them for the one-shot READY handshake validation.
                workerlet::protocol::Frame registry_frame = frame;
                registry_frame.payload.assign(event->payload.data,
                                              event->payload.data + event->payload.size);
                const workerlet::ChannelRegistry::ApplyResult applied =
                    worker->channel_registry.apply(workerlet::ChannelSide::Worker, registry_frame);
                if (!applied.accepted) {
                    return WORKERLET_PROTOCOL_ERROR;
                }
            }
            worker->worker_capabilities = caps;
            worker->protocol_ready = true;
            // Reclaim any startup kLoadBundle / kLoadBindings peak capacity
            // once the worker reaches READY while keeping steady-state <=16 KiB
            // allocations hot.
            if (worker->write_offset == worker->write_buffer.size() &&
                worker->write_buffer.capacity() > 16u * 1024u) {
                std::vector<uint8_t> empty(0);
                worker->write_buffer.swap(empty);
                worker->write_offset = 0;
            }
            // Strip the tail in place: the event payload is the original
            // READY identity bytes (compatibility id + proof).
            event->payload.size -= workerlet::protocol::kHelloV4TailSize;
            const std::vector<uint8_t> ready_identity(event->payload.data,
                                                      event->payload.data + event->payload.size);
            if (worker->loaded_binding_count == 0) {
                if ((frame.flags & worker->sandbox_required_features) !=
                    worker->sandbox_required_features) {
                    return WORKERLET_PROTOCOL_ERROR;
                }
                workerlet::WorkerReadyProof proof;
                std::string reported_compat;
                std::string proof_error;
                if (!workerlet::parse_ready_proof(ready_identity, &reported_compat, &proof,
                                                  &proof_error) ||
                    proof.extended || reported_compat != WORKERLET_BUILD_COMPATIBILITY_ID) {
                    return WORKERLET_PROTOCOL_ERROR;
                }
            } else {
                const workerlet::WorkerReadyProof expected_proof =
                    workerlet::compute_expected_ready_proof(
                        worker->binding_sandbox_profiles, true, worker->strict_sandbox,
                        worker->sandbox_required_features, worker->process_memory_limit,
                        worker->has_cgroup_path, worker->inspector_enabled,
                        worker->sandbox_netns_identity);
                if (frame.flags != expected_proof.applied_feature_bits) {
                    return WORKERLET_PROTOCOL_ERROR;
                }
                std::string proof_error;
                if (!workerlet::verify_worker_ready_proof(ready_identity,
                                                          WORKERLET_BUILD_COMPATIBILITY_ID,
                                                          expected_proof, &proof_error)) {
                    return WORKERLET_PROTOCOL_ERROR;
                }
            }
            if (event->payload.size == 0) {
                event->payload.data = NULL;
            }
        }
        break;
    case workerlet::protocol::kWindowUpdate: {
        if (event->payload.size != sizeof(uint32_t)) {
            return WORKERLET_PROTOCOL_ERROR;
        }
        const uint8_t* cursor = event->payload.data;
        const uint8_t* end = cursor + event->payload.size;
        if (!workerlet::protocol::read_u32(&cursor, end, &event->credit) || cursor != end) {
            return WORKERLET_PROTOCOL_ERROR;
        }
        workerlet_worker::RequestState* state = worker->requests.find_ptr(frame.request_id);
        if (!state || state->credit > std::numeric_limits<uint64_t>::max() - event->credit) {
            return WORKERLET_PROTOCOL_ERROR;
        }
        state->credit += event->credit;
        event->type = WORKERLET_EVENT_REQUEST_CREDIT;
        break;
    }
    case workerlet::protocol::kResponseHead: {
        const bool upgraded = (frame.flags & workerlet::protocol::kFlagResponseUpgrade) != 0;
        if (upgraded) {
            if (!worker->channel_registry_live) {
                return WORKERLET_PROTOCOL_ERROR;
            }
            workerlet::protocol::Frame registry_frame = frame;
            if (event->payload.size != 0) {
                registry_frame.payload.assign(event->payload.data,
                                              event->payload.data + event->payload.size);
            }
            if (!worker->channel_registry.apply(workerlet::ChannelSide::Worker, registry_frame)
                     .accepted) {
                return WORKERLET_PROTOCOL_ERROR;
            }
            sync_channel_clock_arm(worker);
            if (!worker->canceled_requests.empty() &&
                worker->canceled_requests.count(frame.request_id)) {
                event->type = WORKERLET_EVENT_NONE;
                return WORKERLET_OK;
            }
        }
        if (event->payload.size < sizeof(uint16_t)) {
            return WORKERLET_PROTOCOL_ERROR;
        }
        const uint8_t* cursor = event->payload.data;
        const uint8_t* end = cursor + event->payload.size;
        if (upgraded) {
            workerlet::protocol::UpgradeTail tail;
            std::string error("");
            if (!workerlet::protocol::decode_upgrade_tail(end - 12, 12, &tail, &error))
                return WORKERLET_PROTOCOL_ERROR;
            event->credit = tail.channel_id;
            end -= 12; // expose only the legacy header block
        }
        uint16_t status = 0;
        if (!workerlet::protocol::read_u16(&cursor, end, &status)) {
            return WORKERLET_PROTOCOL_ERROR;
        }
        if (!upgraded && worker->channel_registry_live) {
            if (!worker->channel_registry.apply_non_upgrade_response_head(
                    frame.version, frame.request_id, status, event->payload.size)) {
                return WORKERLET_PROTOCOL_ERROR;
            }
        }
        event->status = status;
        if ((frame.flags & workerlet::protocol::kFlagResponseFixedBody) != 0) {
            if (!workerlet::protocol::read_u32(&cursor, end, &event->credit) ||
                event->credit > workerlet::protocol::kMaxFixedBodySize) {
                return WORKERLET_PROTOCOL_ERROR;
            }
        }
        event->payload.data = cursor;
        event->payload.size = static_cast<size_t>(end - cursor);
        event->type = WORKERLET_EVENT_RESPONSE_HEAD;
        if (!decode_header_at(event, 0, NULL, NULL)) {
            return WORKERLET_PROTOCOL_ERROR;
        }
        if (upgraded)
            worker->requests.erase(frame.request_id);
        break;
    }
    case workerlet::protocol::kResponseBody:
        event->type = WORKERLET_EVENT_RESPONSE_BODY;
        break;
    case workerlet::protocol::kResponseEnd:
        event->type = WORKERLET_EVENT_RESPONSE_END;
        worker->requests.erase(frame.request_id);
        break;
    case workerlet::protocol::kLog:
        event->type = WORKERLET_EVENT_LOG;
        break;
    case workerlet::protocol::kAudit:
        event->type = WORKERLET_EVENT_AUDIT;
        break;
    case workerlet::protocol::kMemoryMetricsResponse:
        if (frame.request_id != 0) {
            return WORKERLET_PROTOCOL_ERROR;
        }
        event->type = WORKERLET_EVENT_MEMORY_METRICS;
        break;
    case workerlet::protocol::kError:
        event->type = (frame.flags & workerlet::protocol::kErrorFlagTimeout) != 0
                          ? WORKERLET_EVENT_REQUEST_TIMEOUT
                          : WORKERLET_EVENT_ERROR;
        if (frame.request_id != 0) {
            worker->requests.erase(frame.request_id);
            if (worker->channel_registry_live)
                worker->channel_registry.teardown_handshake(frame.request_id);
        }
        break;
    default:
        return WORKERLET_PROTOCOL_ERROR;
    }
    return WORKERLET_OK;
}

#if defined(_WIN32)
bool wait_for_child(HANDLE process, uint32_t timeout_ms, workerlet::WorkerExitStatus* status,
                    bool block = false) {
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        const DWORD result = WaitForSingleObject(process, block ? INFINITE : 0);
        if (result == WAIT_OBJECT_0) {
            DWORD code = 0;
            if (GetExitCodeProcess(process, &code)) {
                status->observed = true;
                status->exit_code = code;
                status->wait_error = 0;
            } else {
                status->wait_error = GetLastError();
            }
            return true;
        }
        if (result == WAIT_FAILED) {
            status->wait_error = GetLastError();
            return false;
        }
        if (!block && std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

bool terminate_process(HANDLE process) {
    return process != NULL && TerminateProcess(process, 1) != 0;
}

void kill_and_reap(HANDLE process) {
    if (!process) {
        return;
    }
    // TerminateProcess requests asynchronous completion. Failed spawn must
    // retain its owned handle until the kernel confirms the process exit.
    TerminateProcess(process, 1);
    WaitForSingleObject(process, INFINITE);
    CloseHandle(process);
}
#else
bool wait_for_child(pid_t pid, uint32_t timeout_ms, workerlet::WorkerExitStatus* observed,
                    bool block = false) {
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        int status = 0;
        const pid_t result = waitpid(pid, &status, block ? 0 : WNOHANG);
        if (result == pid) {
            observed->observed = WIFEXITED(status) || WIFSIGNALED(status);
            observed->exit_code =
                WIFEXITED(status) ? static_cast<std::uint32_t>(WEXITSTATUS(status)) : 0;
            observed->signal = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
            observed->wait_error = 0;
            return true;
        }
        if (result < 0 && errno == ECHILD) {
            // Another owner already reaped it. Never signal a recycled PID
            // or fabricate exit zero from the absence of a child.
            observed->wait_error = static_cast<std::uint32_t>(ECHILD);
            return true;
        }
        if (result < 0 && errno != EINTR) {
            observed->wait_error = static_cast<std::uint32_t>(errno);
            return false;
        }
        if (!block && std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

bool terminate_process(pid_t pid) { return pid > 0 && kill(pid, SIGKILL) == 0; }

void kill_and_reap(pid_t pid) {
    if (pid <= 0) {
        return;
    }
    kill(pid, SIGKILL);
    pid_t result;
    do {
        result = waitpid(pid, NULL, 0);
    } while (result < 0 && errno == EINTR);
}
#endif

bool decode_header_at(const workerlet_event* event, size_t wanted_index, size_t* out_count,
                      workerlet_header* out_header) {
    if (!event || event->type != WORKERLET_EVENT_RESPONSE_HEAD || !event->payload.data ||
        event->payload.size < sizeof(uint16_t) * 2) {
        return false;
    }
    const uint8_t* headers = event->payload.data;
    const uint8_t* end = headers + event->payload.size;
    uint16_t status_text_size = 0;
    if (!workerlet::protocol::read_u16(&headers, end, &status_text_size) ||
        static_cast<size_t>(end - headers) < status_text_size) {
        return false;
    }
    headers += status_text_size;
    workerlet::ResponseHeaderView decoded;
    if (!workerlet::decode_response_headers(headers, static_cast<size_t>(end - headers),
                                            wanted_index, out_count,
                                            out_header ? &decoded : NULL)) {
        return false;
    }
    if (out_header) {
        out_header->name.data = decoded.name;
        out_header->name.size = decoded.name_size;
        out_header->value.data = decoded.value;
        out_header->value.size = decoded.value_size;
    }
    return true;
}

} // namespace

namespace workerlet {

ClientIpcMetrics::ClientIpcMetrics() {}

void client_ipc_metrics_enable(workerlet_worker* worker, bool enabled) {
    if (!worker) {
        return;
    }
    worker->ipc_metrics_enabled = enabled;
    client_ipc_metrics_reset(worker);
}

void client_ipc_metrics_reset(workerlet_worker* worker) {
    if (!worker) {
        return;
    }
#define WORKERLET_METRIC_STORE(field) worker->ipc_metrics.field.store(0, std::memory_order_relaxed)
    WORKERLET_METRIC_STORE(queued_frames);
    WORKERLET_METRIC_STORE(queued_wire_bytes);
    WORKERLET_METRIC_STORE(queue_would_block);
    WORKERLET_METRIC_STORE(flush_calls);
    WORKERLET_METRIC_STORE(socket_write_calls);
    WORKERLET_METRIC_STORE(socket_write_bytes);
    WORKERLET_METRIC_STORE(socket_write_eagain);
    WORKERLET_METRIC_STORE(next_event_calls);
    WORKERLET_METRIC_STORE(parsed_frames);
    WORKERLET_METRIC_STORE(parser_payload_copied_bytes);
    WORKERLET_METRIC_STORE(socket_read_calls);
    WORKERLET_METRIC_STORE(socket_read_bytes);
    WORKERLET_METRIC_STORE(socket_read_eagain);
    WORKERLET_METRIC_STORE(queued_bytes_high_water);
#undef WORKERLET_METRIC_STORE
}

bool client_ipc_metrics_snapshot(workerlet_worker* worker, ClientIpcMetrics* metrics) {
    if (!worker || !metrics || !worker->ipc_metrics_enabled) {
        return false;
    }
    return client_ipc_metrics_drain(&worker->ipc_metrics, metrics);
}

bool client_ipc_metrics_drain(ClientIpcMetrics* source, ClientIpcMetrics* metrics) {
    if (!source || !metrics || source == metrics) {
        return false;
    }
    // Delta snapshot: exchange() reads and zeroes each counter in one
    // atomic step, so the snapshot is the delta accumulated since the
    // previous snapshot (same per-line semantics as the host metrics) and a
    // concurrent increment is never torn or lost.
#define WORKERLET_METRIC_EXCHANGE(field)                                                           \
    metrics->field = source->field.exchange(0, std::memory_order_relaxed)
    WORKERLET_METRIC_EXCHANGE(queued_frames);
    WORKERLET_METRIC_EXCHANGE(queued_wire_bytes);
    WORKERLET_METRIC_EXCHANGE(queue_would_block);
    WORKERLET_METRIC_EXCHANGE(flush_calls);
    WORKERLET_METRIC_EXCHANGE(socket_write_calls);
    WORKERLET_METRIC_EXCHANGE(socket_write_bytes);
    WORKERLET_METRIC_EXCHANGE(socket_write_eagain);
    WORKERLET_METRIC_EXCHANGE(next_event_calls);
    WORKERLET_METRIC_EXCHANGE(parsed_frames);
    WORKERLET_METRIC_EXCHANGE(parser_payload_copied_bytes);
    WORKERLET_METRIC_EXCHANGE(socket_read_calls);
    WORKERLET_METRIC_EXCHANGE(socket_read_bytes);
    WORKERLET_METRIC_EXCHANGE(socket_read_eagain);
    WORKERLET_METRIC_EXCHANGE(queued_bytes_high_water);
#undef WORKERLET_METRIC_EXCHANGE
    return true;
}

} // namespace workerlet

namespace workerlet {
namespace abi {

// Thread-local, fixed-size error detail storage (WP-06, spec §10.1). The
// pointer returned by workerlet_last_error() is valid until the next workerlet
// API call on the same thread; the storage never allocates and OOM paths
// store static text only.
const size_t kErrorDetailCapacity = 384;
thread_local char error_detail[kErrorDetailCapacity];
thread_local bool error_detail_set = false;

void clear_error() { error_detail_set = false; }

void set_error(const char* detail) {
    if (!detail || detail[0] == '\0') {
        error_detail_set = false;
        return;
    }
    size_t i = 0;
    while (detail[i] != '\0' && i + 1 < kErrorDetailCapacity) {
        error_detail[i] = detail[i];
        ++i;
    }
    error_detail[i] = '\0';
    error_detail_set = true;
}

// §10.2: no C++ exception may cross an extern "C" boundary. std::bad_alloc
// becomes WORKERLET_OUT_OF_MEMORY (only static text is stored), any other
// exception becomes WORKERLET_INTERNAL_ERROR. The guard itself allocates
// nothing.
template <typename Fn>
workerlet_result guard_result(Fn&& fn, const char* oom_detail, const char* error_detail_text) {
    clear_error();
    try {
        return fn();
    } catch (const std::bad_alloc&) {
        set_error(oom_detail);
        return WORKERLET_OUT_OF_MEMORY;
    } catch (const std::exception& exception) {
        set_error(error_detail_text ? error_detail_text : exception.what());
        return WORKERLET_INTERNAL_ERROR;
    } catch (...) {
        set_error(error_detail_text);
        return WORKERLET_INTERNAL_ERROR;
    }
}

// §10.2: for non-result entry points (CPU topology) an internal exception
// yields a documented conservative value plus a recorded error.
template <typename Fn, typename Value>
Value guard_value(Fn&& fn, Value conservative, const char* error_detail_text) {
    clear_error();
    try {
        return fn();
    } catch (const std::bad_alloc&) {
        set_error(error_detail_text);
        return conservative;
    } catch (const std::exception& exception) {
        set_error(error_detail_text ? error_detail_text : exception.what());
        return conservative;
    } catch (...) {
        set_error(error_detail_text);
        return conservative;
    }
}

// §10.3: checked accumulation helpers. Every reserve/insert/strlen
// accumulation before a payload write goes through these; overflow is an
// INVALID_ARGUMENT-class failure for the caller.
bool checked_add(size_t a, size_t b, size_t* out) {
    if (a > std::numeric_limits<size_t>::max() - b) {
        return false;
    }
    *out = a + b;
    return true;
}

bool checked_mul(size_t a, size_t b, size_t* out) {
    if (b != 0 && a > std::numeric_limits<size_t>::max() / b) {
        return false;
    }
    *out = a * b;
    return true;
}

} // namespace abi
} // namespace workerlet

extern "C" {

void workerlet_resource_limits_init(workerlet_resource_limits* limits) {
    if (!limits) {
        return;
    }
    std::memset(limits, 0, sizeof(*limits));
    limits->struct_size = sizeof(*limits);
}

workerlet_result workerlet_worker_config_init_sized(workerlet_worker_config* config, uint32_t size,
                                                    uint32_t abi_version) {
    if (!config || size != sizeof(*config) || abi_version != WORKERLET_ABI_VERSION) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    std::memset(config, 0, sizeof(*config));
    config->struct_size = sizeof(*config);
    config->abi_version = WORKERLET_ABI_VERSION;
    config->js_heap_limit = 64u * 1024u * 1024u;
#if defined(WORKERLET_ASAN_BUILD) || defined(WORKERLET_TSAN_BUILD)
    // ASan/TSan reserve large shadow ranges that are incompatible with the
    // production default; instrumented builds still enforce js_heap_limit
    // inside QuickJS.
    config->process_memory_limit = 0;
#else
    config->process_memory_limit = 256u * 1024u * 1024u;
#endif
    config->request_timeout_ms = 30000;
    config->js_stack_size = 1024u * 1024u;
    config->max_inflight_requests = 128;
    config->max_header_bytes = 64u * 1024u;
    config->max_queued_bytes = 4u * 1024u * 1024u;
    config->initial_stream_window = 256u * 1024u;
    config->strict_sandbox = 0;
    config->tls_ca_bundle_path = NULL;
    config->max_fetch_request_body_bytes = 0;
    config->max_fetch_response_body_bytes = 0;
    config->sandbox_required_features = 0;
    config->sandbox_reserved = 0;
    config->sandbox_cgroup_path = NULL;
    config->resource_limits = NULL;
    config->egress_policy = NULL;
    config->capability_policy = NULL;
    config->sandbox_network_namespace_fd = -1;
    config->egress_reserved = 0;
    return WORKERLET_OK;
}

const char* workerlet_result_string(workerlet_result result) {
    // The C ABI accepts unknown numeric codes. Read their representation as
    // the underlying integer without loading an out-of-range C++ enum value.
    std::underlying_type<workerlet_result>::type code;
    std::memcpy(&code, &result, sizeof(code));
    switch (code) {
    case WORKERLET_OK:
        return "ok";
    case WORKERLET_WOULD_BLOCK:
        return "operation would block";
    case WORKERLET_CLOSED:
        return "worker is closed";
    case WORKERLET_INVALID_ARGUMENT:
        return "invalid argument";
    case WORKERLET_PROTOCOL_ERROR:
        return "protocol error";
    case WORKERLET_SYSTEM_ERROR:
        return "system error";
    case WORKERLET_CHILD_ERROR:
        return "worker process error";
    case WORKERLET_OUT_OF_MEMORY:
        return "out of memory";
    case WORKERLET_INTERNAL_ERROR:
        return "internal error";
    }
    return "unknown result";
}

const char* workerlet_last_error(void) {
    return workerlet::abi::error_detail_set ? workerlet::abi::error_detail : NULL;
}

namespace {

workerlet_result spawn_worker_internal(const workerlet_worker_config* input,
                                       const ResolvedProtocol& resolved,
                                       workerlet_worker** out_worker) {
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result {
            if (!input || !out_worker || input->struct_size != sizeof(workerlet_worker_config) ||
                input->abi_version != WORKERLET_ABI_VERSION) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            // WP-06, spec §10.4: clear the output before ANY failure-capable body
            // step — policy validation and the Windows spawn preamble allocate
            // before the later null-out below, and an injected OOM there must
            // still leave the caller's pointer at NULL.
            *out_worker = NULL;

            workerlet_worker_config config = *input;
            workerlet::EgressPolicy validated_egress_policy;
            std::string egress_policy_error("");
            if (!validated_egress_policy.configure(config.egress_policy, &egress_policy_error)) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            workerlet::CapabilityPolicy validated_capability_policy;
            std::string capability_policy_error("");
            const bool allow_injected_env =
                resolved.module_worker ||
                (resolved.capabilities & workerlet::protocol::kCapNodejsCompat) != 0;
            if (!validated_capability_policy.configure(
                    config.capability_policy, &capability_policy_error, allow_injected_env)) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            size_t egress_rule_payload_size = 0;
            if (config.egress_policy) {
                for (uint32_t index = 0; index < config.egress_policy->rule_count; ++index) {
                    // §10.3: checked accumulation before any payload sizing.
                    size_t rule_size = 0;
                    if (!workerlet::abi::checked_add(
                            static_cast<size_t>(14),
                            std::strlen(config.egress_policy->rules[index].target), &rule_size) ||
                        !workerlet::abi::checked_add(egress_rule_payload_size, rule_size,
                                                     &egress_rule_payload_size)) {
                        return WORKERLET_INVALID_ARGUMENT;
                    }
                }
            }
            size_t capability_payload_size = 0;
            if (config.capability_policy) {
                const workerlet_capability_policy& capability = *config.capability_policy;
                if (!workerlet::abi::checked_add(capability_payload_size,
                                                 std::strlen(capability.application_identity
                                                                 ? capability.application_identity
                                                                 : ""),
                                                 &capability_payload_size)) {
                    return WORKERLET_INVALID_ARGUMENT;
                }
                for (uint32_t index = 0; index < capability.allowed_module_count; ++index) {
                    size_t module_size = 0;
                    if (!workerlet::abi::checked_add(static_cast<size_t>(2),
                                                     std::strlen(capability.allowed_modules[index]),
                                                     &module_size) ||
                        !workerlet::abi::checked_add(capability_payload_size, module_size,
                                                     &capability_payload_size)) {
                        return WORKERLET_INVALID_ARGUMENT;
                    }
                }
                for (uint32_t index = 0; index < capability.rule_count; ++index) {
                    size_t rule_size = 0;
                    if (!workerlet::abi::checked_add(
                            static_cast<size_t>(14),
                            std::strlen(capability.rules[index].resource
                                            ? capability.rules[index].resource
                                            : ""),
                            &rule_size) ||
                        !workerlet::abi::checked_add(capability_payload_size, rule_size,
                                                     &capability_payload_size)) {
                        return WORKERLET_INVALID_ARGUMENT;
                    }
                }
                if (capability.net_policy) {
                    for (uint32_t index = 0; index < capability.net_policy->rule_count; ++index) {
                        size_t rule_size = 0;
                        if (!workerlet::abi::checked_add(
                                static_cast<size_t>(14),
                                std::strlen(capability.net_policy->rules[index].target),
                                &rule_size) ||
                            !workerlet::abi::checked_add(capability_payload_size, rule_size,
                                                         &capability_payload_size)) {
                            return WORKERLET_INVALID_ARGUMENT;
                        }
                    }
                }
            }
            const std::vector<std::pair<std::string, std::string>>& validated_environment =
                validated_capability_policy.env_entries();
            if (!workerlet::abi::checked_add(capability_payload_size, static_cast<size_t>(2),
                                             &capability_payload_size)) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            for (std::vector<std::pair<std::string, std::string>>::const_iterator it =
                     validated_environment.begin();
                 it != validated_environment.end(); ++it) {
                size_t entry_size = 0;
                if (!workerlet::abi::checked_add(static_cast<size_t>(4), it->first.size(),
                                                 &entry_size) ||
                    !workerlet::abi::checked_add(entry_size, it->second.size(), &entry_size) ||
                    !workerlet::abi::checked_add(capability_payload_size, entry_size,
                                                 &capability_payload_size)) {
                    return WORKERLET_INVALID_ARGUMENT;
                }
            }
            workerlet_resource_limits resource_limits;
            std::memset(&resource_limits, 0, sizeof(resource_limits));
            resource_limits.struct_size = sizeof(resource_limits);
            if (config.resource_limits) {
                if (config.resource_limits->struct_size != sizeof(workerlet_resource_limits)) {
                    return WORKERLET_INVALID_ARGUMENT;
                }
                resource_limits = *config.resource_limits;
            }
            uint32_t file_descriptor_limit = 64;
            if ((resource_limits.enabled_fields & WORKERLET_RESOURCE_LIMIT_FILE_DESCRIPTORS) != 0) {
                file_descriptor_limit = resource_limits.file_descriptors;
            }
            config.js_heap_limit = default_u64(config.js_heap_limit, 64u * 1024u * 1024u);
            config.request_timeout_ms = default_u64(config.request_timeout_ms, 30000);
            config.js_stack_size = default_u32(config.js_stack_size, 1024u * 1024u);
            config.max_inflight_requests = default_u32(config.max_inflight_requests, 128);
            config.max_header_bytes = default_u32(config.max_header_bytes, 64u * 1024u);
            config.max_queued_bytes = default_u32(config.max_queued_bytes, 4u * 1024u * 1024u);
            config.initial_stream_window = default_u32(config.initial_stream_window, 256u * 1024u);
            const size_t ca_bundle_path_size =
                config.tls_ca_bundle_path ? std::strlen(config.tls_ca_bundle_path) : 0;
            const size_t cgroup_path_size =
                config.sandbox_cgroup_path ? std::strlen(config.sandbox_cgroup_path) : 0;
            const uint64_t max_safe_js_integer = UINT64_C(9007199254740991);
            workerlet::protocol::ModuleWorkerHelloExtension resolved_mw_ext =
                resolved.module_worker_ext;
            if (resolved.module_worker && resolved_mw_ext.max_active_tails == 0) {
                resolved_mw_ext.max_active_tails = static_cast<uint32_t>(std::min<uint64_t>(
                    std::max<uint64_t>(static_cast<uint64_t>(config.max_inflight_requests) * 2ULL,
                                       16ULL),
                    workerlet::protocol::kMaxModuleWorkerActiveTails));
            }
            const size_t mw_ext_wire_size =
                resolved.module_worker
                    ? (4u + workerlet::protocol::hello_module_worker_extension_body_size(
                                resolved_mw_ext))
                    : 0u;
            uint64_t memory_budget = resolved.memory_budget;
            if (resource_limits.enabled_fields & WORKERLET_RESOURCE_LIMIT_CGROUP_MEMORY_MAX) {
                memory_budget = std::min(memory_budget, resource_limits.cgroup_memory_max_bytes);
            }
            const size_t hello_size =
                (memory_budget != UINT64_MAX ? sizeof(uint64_t) : 0) +
                workerlet::protocol::kHelloFixedPayloadSize + ca_bundle_path_size +
                egress_rule_payload_size + capability_payload_size +
                ((resolved.capabilities & workerlet::protocol::kCapChannelLayoutA2)
                     ? workerlet::protocol::kHelloA2ExtensionTotalSize
                     : 0) +
                mw_ext_wire_size;
            if (config.js_heap_limit > static_cast<uint64_t>(std::numeric_limits<int>::max()) ||
                (config.process_memory_limit != 0 &&
                 config.process_memory_limit < config.js_heap_limit) ||
                config.request_timeout_ms >
                    static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) ||
                config.max_header_bytes < 8 ||
                config.max_header_bytes > workerlet::protocol::kMaxPayloadSize ||
                (resolved.module_worker && config.max_queued_bytes < 4096u) ||
                config.max_queued_bytes > workerlet::protocol::kMaxBufferedBytes ||
                ca_bundle_path_size > 4096 || hello_size > workerlet::protocol::kMaxPayloadSize ||
                workerlet::protocol::kHeaderSize + hello_size > config.max_queued_bytes ||
                config.max_fetch_request_body_bytes > max_safe_js_integer ||
                config.max_fetch_response_body_bytes > max_safe_js_integer ||
                config.strict_sandbox > 1 || config.sandbox_reserved != 0 ||
                config.egress_reserved != 0 || config.sandbox_network_namespace_fd < -1 ||
                (config.sandbox_required_features &
                 ~workerlet::platform_valid_sandbox_feature_mask()) != 0 ||
                (!config.strict_sandbox && config.sandbox_required_features != 0) ||
                cgroup_path_size > 4096 ||
                (cgroup_path_size != 0 && config.sandbox_cgroup_path[0] != '/') ||
                resource_limits.reserved != 0 ||
                (resource_limits.enabled_fields &
                 ~static_cast<uint32_t>(WORKERLET_RESOURCE_LIMIT_ALL)) != 0 ||
                ((resource_limits.enabled_fields & WORKERLET_RESOURCE_LIMIT_FILE_DESCRIPTORS) !=
                     0 &&
                 file_descriptor_limit < 4) ||
                ((resource_limits.enabled_fields & WORKERLET_RESOURCE_LIMIT_CGROUP_CPU_WEIGHT) !=
                     0 &&
                 (resource_limits.cgroup_cpu_weight < 1 ||
                  resource_limits.cgroup_cpu_weight > 10000)) ||
                ((resource_limits.enabled_fields & WORKERLET_RESOURCE_LIMIT_CGROUP_CPU_MAX) != 0 &&
                 (resource_limits.cgroup_cpu_period_us < 1000 ||
                  resource_limits.cgroup_cpu_period_us > 1000000 ||
                  resource_limits.cgroup_cpu_quota_us == 0 ||
                  (resource_limits.cgroup_cpu_quota_us != WORKERLET_RESOURCE_UNLIMITED &&
                   resource_limits.cgroup_cpu_quota_us < 1000)))) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            if (config.sandbox_network_namespace_fd >= 0) {
#if defined(__linux__)
                if (!config.strict_sandbox ||
                    ioctl(config.sandbox_network_namespace_fd, NS_GET_NSTYPE) != CLONE_NEWNET) {
                    return WORKERLET_INVALID_ARGUMENT;
                }
                config.sandbox_required_features |= WORKERLET_SANDBOX_FEATURE_NETWORK_NAMESPACE;
#else
                return WORKERLET_INVALID_ARGUMENT;
#endif
            } else if ((config.sandbox_required_features &
                        WORKERLET_SANDBOX_FEATURE_NETWORK_NAMESPACE) != 0) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            if (config.strict_sandbox) {
                const bool inspector_requested =
                    (resolved.capabilities & workerlet::protocol::kCapInspector) != 0;
                config.sandbox_required_features |=
                    workerlet::platform_strict_base_features(inspector_requested);
            }
            if (cgroup_path_size != 0) {
#if !defined(__linux__)
                return WORKERLET_INVALID_ARGUMENT;
#else
                if (!config.strict_sandbox) {
                    return WORKERLET_INVALID_ARGUMENT;
                }
                config.sandbox_required_features |= WORKERLET_SANDBOX_FEATURE_CGROUP_V2;
#endif
            }
            if ((config.sandbox_required_features & WORKERLET_SANDBOX_FEATURE_CGROUP_V2) != 0 &&
                cgroup_path_size == 0) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            if ((resource_limits.enabled_fields & kCgroupResourceLimitFields) != 0 &&
                (!config.strict_sandbox || cgroup_path_size == 0)) {
                return WORKERLET_INVALID_ARGUMENT;
            }

            int sockets[2];
#if defined(_WIN32)
            // Windows worker IPC: a loopback TCP socket pair replaces
            // socketpair(AF_UNIX, SOCK_STREAM). Both ends become CRT fds so the
            // shared read()/send() paths below stay identical to POSIX. Only the
            // child end is marked inheritable, and it is the only handle passed
            // through CreateProcess's explicit handle list — no other parent
            // descriptor crosses the process boundary (stdio is added to the list
            // only when --close-stdio is absent).
            if (!workerlet::win32::ensure_winsock()) {
                return WORKERLET_SYSTEM_ERROR;
            }
            {
                const SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                if (listener == INVALID_SOCKET) {
                    return WORKERLET_SYSTEM_ERROR;
                }
                SOCKET child = INVALID_SOCKET;
                SOCKET parent = INVALID_SOCKET;
                struct sockaddr_in address = {};
                address.sin_family = AF_INET;
                address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                address.sin_port = 0;
                socklen_t address_size = sizeof(address);
                if (bind(listener, reinterpret_cast<const struct sockaddr*>(&address),
                         sizeof(address)) != 0 ||
                    listen(listener, 1) != 0 ||
                    getsockname(listener, reinterpret_cast<struct sockaddr*>(&address),
                                &address_size) != 0 ||
                    (child = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)) == INVALID_SOCKET ||
                    connect(child, reinterpret_cast<const struct sockaddr*>(&address),
                            sizeof(address)) != 0 ||
                    (parent = accept(listener, NULL, NULL)) == INVALID_SOCKET) {
                    if (child != INVALID_SOCKET) {
                        closesocket(child);
                    }
                    if (parent != INVALID_SOCKET) {
                        closesocket(parent);
                    }
                    closesocket(listener);
                    return WORKERLET_SYSTEM_ERROR;
                }
                // Re-bind the accepted socket to the listener's context before
                // the listener closes; AFD recycles the listener's endpoint name
                // and the accepted socket's I/O then collides with it
                // (ERROR_ALREADY_EXISTS) once the teardown lands.
                setsockopt(parent, SOL_SOCKET, SO_UPDATE_ACCEPT_CONTEXT,
                           reinterpret_cast<const char*>(&listener), sizeof(listener));
                closesocket(listener);
                if (!SetHandleInformation(reinterpret_cast<HANDLE>(child), HANDLE_FLAG_INHERIT,
                                          HANDLE_FLAG_INHERIT)) {
                    closesocket(child);
                    closesocket(parent);
                    return WORKERLET_SYSTEM_ERROR;
                }
                sockets[0] = _open_osfhandle(static_cast<intptr_t>(parent), _O_RDWR | _O_BINARY);
                sockets[1] = _open_osfhandle(static_cast<intptr_t>(child), _O_RDWR | _O_BINARY);
                if (sockets[0] < 0 || sockets[1] < 0) {
                    if (sockets[0] >= 0) {
                        close(sockets[0]);
                    }
                    if (sockets[1] >= 0) {
                        close(sockets[1]);
                    }
                    return WORKERLET_SYSTEM_ERROR;
                }
            }
            if (!set_nonblocking_cloexec(sockets[0])) {
                close(sockets[0]);
                close(sockets[1]);
                return WORKERLET_SYSTEM_ERROR;
            }
#else
            if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) != 0) {
                return WORKERLET_SYSTEM_ERROR;
            }
#ifdef SO_NOSIGPIPE
            const int no_sigpipe = 1;
            if (setsockopt(sockets[0], SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof(no_sigpipe)) !=
                    0 ||
                setsockopt(sockets[1], SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof(no_sigpipe)) !=
                    0) {
                close(sockets[0]);
                close(sockets[1]);
                return WORKERLET_SYSTEM_ERROR;
            }
#endif
            if (!set_nonblocking_cloexec(sockets[0])) {
                close(sockets[0]);
                close(sockets[1]);
                return WORKERLET_SYSTEM_ERROR;
            }

            posix_spawn_file_actions_t actions;
            if (posix_spawn_file_actions_init(&actions) != 0) {
                close(sockets[0]);
                close(sockets[1]);
                return WORKERLET_SYSTEM_ERROR;
            }
            const int child_fd = 8;
            const int child_network_namespace_fd = 4;
            const int child_source_fd = 5;
            const int fd_floor =
                std::max(std::max(child_fd, child_network_namespace_fd), child_source_fd) + 1;
            int network_namespace_source_fd = -1;
            int borrowed_source_dup_fd = -1;
            if (config.sandbox_network_namespace_fd >= 0) {
                // Reserve duplicated descriptors strictly above every descriptor the
                // child will receive (8 = IPC, 4 = namespace, 5 = borrowed source):
                // fd_floor = 9 prevents F_DUPFD_CLOEXEC from colliding with child_fd = 8.
                network_namespace_source_fd =
                    fcntl(config.sandbox_network_namespace_fd, F_DUPFD_CLOEXEC, fd_floor);
                if (network_namespace_source_fd < 0) {
                    posix_spawn_file_actions_destroy(&actions);
                    close(sockets[0]);
                    close(sockets[1]);
                    return WORKERLET_SYSTEM_ERROR;
                }
            }
            if (resolved.borrowed_source_handle >= 0) {
                borrowed_source_dup_fd = fcntl(static_cast<int>(resolved.borrowed_source_handle),
                                               F_DUPFD_CLOEXEC, fd_floor);
                if (borrowed_source_dup_fd < 0) {
                    if (network_namespace_source_fd >= 0) {
                        close(network_namespace_source_fd);
                    }
                    posix_spawn_file_actions_destroy(&actions);
                    close(sockets[0]);
                    close(sockets[1]);
                    return WORKERLET_SYSTEM_ERROR;
                }
            }
            posix_spawn_file_actions_addclose(&actions, sockets[0]);
            posix_spawn_file_actions_adddup2(&actions, sockets[1], child_fd);
            if (sockets[1] != child_fd) {
                posix_spawn_file_actions_addclose(&actions, sockets[1]);
            }
            if (network_namespace_source_fd >= 0) {
                posix_spawn_file_actions_adddup2(&actions, network_namespace_source_fd,
                                                 child_network_namespace_fd);
                posix_spawn_file_actions_addclose(&actions, network_namespace_source_fd);
            }
            if (borrowed_source_dup_fd >= 0) {
                posix_spawn_file_actions_adddup2(&actions, borrowed_source_dup_fd, child_source_fd);
                posix_spawn_file_actions_addclose(&actions, borrowed_source_dup_fd);
            }
#if defined(__APPLE__)
            // POSIX_SPAWN_CLOEXEC_DEFAULT closes every descriptor not named in
            // file actions, including stdio (0/1/2). Inherit open stdio FDs
            // explicitly whenever --close-stdio is absent so worker stderr
            // diagnostics remain visible while preventing any host FD > 2 from
            // leaking into the child.
            if (!config.strict_sandbox) {
                for (int stdio_fd = STDIN_FILENO; stdio_fd <= STDERR_FILENO; ++stdio_fd) {
                    if (fcntl(stdio_fd, F_GETFD) >= 0) {
                        posix_spawn_file_actions_addinherit_np(&actions, stdio_fd);
                    }
                }
            }
#endif
#endif

            const char* worker_path =
                config.worker_path ? config.worker_path : WORKERLET_WORKER_DEFAULT_PATH;
            char fd_argument[32];
            std::snprintf(fd_argument, sizeof(fd_argument),
#if defined(_WIN32)
                          // The child inherits the same OS handle value; pass it through the
                          // command line the way POSIX passes the dup2 target fd number.
                          "%llu",
                          static_cast<unsigned long long>(
                              static_cast<uintptr_t>(_get_osfhandle(sockets[1]))));
#else
                          "%d", child_fd);
#endif
#if defined(_WIN32)
            HANDLE dup_source_handle = NULL;
            if (resolved.borrowed_source_handle > 0) {
                const HANDLE src_h = reinterpret_cast<HANDLE>(
                    static_cast<uintptr_t>(resolved.borrowed_source_handle));
                if (!DuplicateHandle(GetCurrentProcess(), src_h, GetCurrentProcess(),
                                     &dup_source_handle, FILE_MAP_READ, TRUE, 0)) {
                    close(sockets[0]);
                    close(sockets[1]);
                    return WORKERLET_SYSTEM_ERROR;
                }
            }
            HANDLE dup_tls_ca_handle = NULL;
            if (config.tls_ca_bundle_path != nullptr && config.tls_ca_bundle_path[0] != '\0') {
                SECURITY_ATTRIBUTES ca_sa = {};
                ca_sa.nLength = sizeof(ca_sa);
                ca_sa.bInheritHandle = TRUE;
                HANDLE ca_file = CreateFileA(config.tls_ca_bundle_path, GENERIC_READ,
                                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                             &ca_sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
                if (ca_file == INVALID_HANDLE_VALUE) {
                    if (dup_source_handle != NULL) {
                        CloseHandle(dup_source_handle);
                    }
                    close(sockets[0]);
                    close(sockets[1]);
                    workerlet::abi::set_error("cannot open tls_ca_bundle_path");
                    return WORKERLET_SYSTEM_ERROR;
                }
                dup_tls_ca_handle = ca_file;
            }
            // CreateProcessA takes the command line as one string. Every argument
            // here is a bareword (--ipc-fd, the numeric fd, --close-stdio), and the
            // worker path is quoted with embedded quotes doubled.
            // Command-line construction can allocate before a child exists.
            // Keep both IPC descriptors and any duplicated handles owned
            // until that construction completes.
            struct CommandLineDescriptors {
                int* descriptors;
                HANDLE* dup_source;
                HANDLE* dup_tls_ca;
                bool active;
                ~CommandLineDescriptors() {
                    if (active) {
                        close(descriptors[0]);
                        close(descriptors[1]);
                        if (dup_source != nullptr && *dup_source != NULL) {
                            CloseHandle(*dup_source);
                            *dup_source = NULL;
                        }
                        if (dup_tls_ca != nullptr && *dup_tls_ca != NULL) {
                            CloseHandle(*dup_tls_ca);
                            *dup_tls_ca = NULL;
                        }
                    }
                }
            } command_line_descriptors = {sockets, &dup_source_handle, &dup_tls_ca_handle, true};
            // Standard Windows UCRT / CommandLineToArgvW argument escaping:
            // consecutive backslashes before '"' become 2*N + 1 backslashes + '"',
            // and trailing backslashes before the closing '"' become 2*N backslashes.
            std::string command_line = "\"";
            size_t backslashes = 0;
            for (const char* cursor = worker_path; *cursor != '\0'; ++cursor) {
                if (*cursor == '\\') {
                    ++backslashes;
                    continue;
                }
                if (*cursor == '"') {
                    command_line.append(backslashes * 2U + 1U, '\\');
                    command_line.push_back('"');
                    backslashes = 0;
                } else {
                    if (backslashes > 0) {
                        command_line.append(backslashes, '\\');
                        backslashes = 0;
                    }
                    command_line.push_back(*cursor);
                }
            }
            if (backslashes > 0) {
                command_line.append(backslashes * 2U, '\\');
            }
            command_line += "\" --ipc-fd ";
            command_line += fd_argument;
            if (dup_source_handle != NULL) {
                char src_args[96];
                std::snprintf(
                    src_args, sizeof(src_args), " --source-fd %llu --source-len %llu",
                    static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(dup_source_handle)),
                    static_cast<unsigned long long>(resolved.borrowed_source_size));
                command_line += src_args;
            }
            if (dup_tls_ca_handle != NULL) {
                char ca_args[64];
                std::snprintf(ca_args, sizeof(ca_args), " --tls-ca-fd %llu",
                              static_cast<unsigned long long>(
                                  reinterpret_cast<uintptr_t>(dup_tls_ca_handle)));
                command_line += ca_args;
            }
            if (config.strict_sandbox) {
                command_line += " --close-stdio";
            }
            command_line_descriptors.active = false;
#else
            char network_namespace_fd_argument[32];
            std::snprintf(network_namespace_fd_argument, sizeof(network_namespace_fd_argument),
                          "%d", child_network_namespace_fd);
            char source_fd_argument[32];
            std::snprintf(source_fd_argument, sizeof(source_fd_argument), "%d", child_source_fd);
            char source_len_argument[32];
            std::snprintf(source_len_argument, sizeof(source_len_argument), "%llu",
                          static_cast<unsigned long long>(resolved.borrowed_source_size));
            char* arguments[12];
            size_t argument_count = 0;
            arguments[argument_count++] = const_cast<char*>(worker_path);
            arguments[argument_count++] = const_cast<char*>("--ipc-fd");
            arguments[argument_count++] = fd_argument;
            if (network_namespace_source_fd >= 0) {
                arguments[argument_count++] = const_cast<char*>("--network-namespace-fd");
                arguments[argument_count++] = network_namespace_fd_argument;
            }
            if (borrowed_source_dup_fd >= 0) {
                arguments[argument_count++] = const_cast<char*>("--source-fd");
                arguments[argument_count++] = source_fd_argument;
                arguments[argument_count++] = const_cast<char*>("--source-len");
                arguments[argument_count++] = source_len_argument;
            }
            if (config.strict_sandbox) {
                arguments[argument_count++] = const_cast<char*>("--close-stdio");
            }
            arguments[argument_count] = NULL;
#endif

#if defined(_WIN32)
            // Winsock expands its provider path through SystemRoot. Supply that
            // one OS-derived value, independently of the parent's environment.
            // Application environment values still come from the HELLO snapshot.
            static const size_t system_root_prefix = sizeof("SystemRoot=") - 1;
            char worker_environment[MAX_PATH + sizeof("SystemRoot=") + 1] = "SystemRoot=";
            const UINT system_root_size =
                GetWindowsDirectoryA(worker_environment + system_root_prefix, MAX_PATH + 1);
            if (system_root_size == 0 || system_root_size > MAX_PATH) {
                if (dup_source_handle != NULL) {
                    CloseHandle(dup_source_handle);
                }
                if (dup_tls_ca_handle != NULL) {
                    CloseHandle(dup_tls_ca_handle);
                }
                close(sockets[0]);
                close(sockets[1]);
                workerlet::abi::set_error("cannot resolve Windows system directory");
                return WORKERLET_SYSTEM_ERROR;
            }
            worker_environment[system_root_prefix + system_root_size + 1] = '\0';

            // EXTENDED_STARTUPINFO_PRESENT + PROC_THREAD_ATTRIBUTE_HANDLE_LIST:
            // only the listed inheritable handles cross the process boundary.
            STARTUPINFOEXA startup;
            std::memset(&startup, 0, sizeof(startup));
            startup.StartupInfo.cb = sizeof(startup);
            HANDLE inherited_handles[8];
            SIZE_T inherited_count = 0;
            const auto add_inherited_handle = [&](HANDLE h) {
                if (h == NULL || h == INVALID_HANDLE_VALUE) {
                    return;
                }
                for (SIZE_T j = 0; j < inherited_count; ++j) {
                    if (inherited_handles[j] == h) {
                        return;
                    }
                }
                if (inherited_count < 8) {
                    inherited_handles[inherited_count++] = h;
                }
            };
            add_inherited_handle(reinterpret_cast<HANDLE>(_get_osfhandle(sockets[1])));
            if (dup_source_handle != NULL) {
                add_inherited_handle(dup_source_handle);
            }
            if (dup_tls_ca_handle != NULL) {
                add_inherited_handle(dup_tls_ca_handle);
            }
            if (!config.strict_sandbox) {
                // Preserve stdio inheritance parity with POSIX spawn (no
                // --close-stdio): the worker's stderr diagnostics stay visible.
                const HANDLE standard_handles[3] = {GetStdHandle(STD_INPUT_HANDLE),
                                                    GetStdHandle(STD_OUTPUT_HANDLE),
                                                    GetStdHandle(STD_ERROR_HANDLE)};
                for (size_t index = 0; index < 3; ++index) {
                    add_inherited_handle(standard_handles[index]);
                }
            }
            SIZE_T attribute_size = 0;
            (void)InitializeProcThreadAttributeList(NULL, 1, 0, &attribute_size);
            startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(
                HeapAlloc(GetProcessHeap(), 0, attribute_size));
            if (startup.lpAttributeList == NULL ||
                !InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0,
                                                   &attribute_size) ||
                !UpdateProcThreadAttribute(startup.lpAttributeList, 0,
                                           PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited_handles,
                                           inherited_count * sizeof(HANDLE), NULL, NULL)) {
                if (startup.lpAttributeList != NULL) {
                    DeleteProcThreadAttributeList(startup.lpAttributeList);
                    HeapFree(GetProcessHeap(), 0, startup.lpAttributeList);
                }
                if (dup_source_handle != NULL) {
                    CloseHandle(dup_source_handle);
                }
                if (dup_tls_ca_handle != NULL) {
                    CloseHandle(dup_tls_ca_handle);
                }
                close(sockets[0]);
                close(sockets[1]);
                return WORKERLET_SYSTEM_ERROR;
            }
            PROCESS_INFORMATION process_info;
            std::memset(&process_info, 0, sizeof(process_info));
            HANDLE outer_job_handle = NULL;
            uint32_t win32_preinstalled_features = 0;
            BOOL created = FALSE;
#if !defined(WORKERLET_ASAN_BUILD) && !defined(WORKERLET_SANITIZER_SANDBOX)
            if (config.strict_sandbox != 0) {
                workerlet::win32_sandbox::StrictTokenOptions token_opts;
                token_opts.keep_current_user =
                    (resolved.spawn_flags & WORKERLET_SPAWN_FLAG_WIN32_USER_FS) != 0;
                if (!token_opts.keep_current_user && config.capability_policy != NULL &&
                    config.capability_policy->rules != NULL) {
                    for (uint32_t ri = 0; ri < config.capability_policy->rule_count; ++ri) {
                        const workerlet_permission_rule& r = config.capability_policy->rules[ri];
                        if (r.action == WORKERLET_PERMISSION_ALLOW &&
                            r.permission == WORKERLET_PERMISSION_READ && r.resource != NULL &&
                            workerlet::win32_sandbox::path_requires_current_user_read(
                                std::string(r.resource))) {
                            token_opts.keep_current_user = true;
                            break;
                        }
                    }
                }
                HANDLE primary_token = NULL;
                std::string win_err;
                if (!workerlet::win32_sandbox::create_strict_primary_token(
                        token_opts, &primary_token, &win_err) ||
                    !workerlet::win32_sandbox::create_strict_job_object(
                        config.process_memory_limit,
                        /*kill_on_job_close=*/true, &outer_job_handle, &win_err)) {
                    if (primary_token != NULL) {
                        CloseHandle(primary_token);
                    }
                    if (outer_job_handle != NULL) {
                        CloseHandle(outer_job_handle);
                    }
                    DeleteProcThreadAttributeList(startup.lpAttributeList);
                    HeapFree(GetProcessHeap(), 0, startup.lpAttributeList);
                    if (dup_source_handle != NULL) {
                        CloseHandle(dup_source_handle);
                    }
                    if (dup_tls_ca_handle != NULL) {
                        CloseHandle(dup_tls_ca_handle);
                    }
                    close(sockets[0]);
                    close(sockets[1]);
                    workerlet::abi::set_error(win_err.c_str());
                    return WORKERLET_SYSTEM_ERROR;
                }
                created = CreateProcessAsUserA(
                    primary_token, worker_path, &command_line[0], NULL, NULL, TRUE,
                    EXTENDED_STARTUPINFO_PRESENT | DETACHED_PROCESS | CREATE_SUSPENDED,
                    worker_environment, NULL, &startup.StartupInfo, &process_info);
                CloseHandle(primary_token);
                if (created) {
                    if (!AssignProcessToJobObject(outer_job_handle, process_info.hProcess) ||
                        ResumeThread(process_info.hThread) == static_cast<DWORD>(-1)) {
                        TerminateProcess(process_info.hProcess, 1);
                        WaitForSingleObject(process_info.hProcess, 5000);
                        CloseHandle(process_info.hThread);
                        CloseHandle(process_info.hProcess);
                        CloseHandle(outer_job_handle);
                        outer_job_handle = NULL;
                        created = FALSE;
                    } else {
                        win32_preinstalled_features = WORKERLET_SANDBOX_FEATURE_JOB_OBJECT |
                                                      WORKERLET_SANDBOX_FEATURE_RESTRICTED_TOKEN;
                    }
                } else {
                    CloseHandle(outer_job_handle);
                    outer_job_handle = NULL;
                }
            } else {
                created = CreateProcessA(worker_path, &command_line[0], NULL, NULL, TRUE,
                                         EXTENDED_STARTUPINFO_PRESENT, worker_environment, NULL,
                                         &startup.StartupInfo, &process_info);
            }
#else
            created = CreateProcessA(worker_path, &command_line[0], NULL, NULL, TRUE,
                                     EXTENDED_STARTUPINFO_PRESENT, worker_environment, NULL,
                                     &startup.StartupInfo, &process_info);
#endif
            DeleteProcThreadAttributeList(startup.lpAttributeList);
            HeapFree(GetProcessHeap(), 0, startup.lpAttributeList);
            if (dup_source_handle != NULL) {
                CloseHandle(dup_source_handle);
            }
            if (dup_tls_ca_handle != NULL) {
                CloseHandle(dup_tls_ca_handle);
            }
            close(sockets[1]);
            if (!created) {
                close(sockets[0]);
                return WORKERLET_CHILD_ERROR;
            }
            CloseHandle(process_info.hThread);
            // Named "pid" like the POSIX branch so the shared post-spawn paths
            // (cgroup rejection, worker construction, reap-on-failure) compile
            // against one identifier: a HANDLE here, pid_t elsewhere.
            HANDLE pid = process_info.hProcess;
#else
            // Never forward host variables, including WORKERLET_* diagnostic controls.
            // A non-null empty vector also avoids platform-dependent NULL semantics.
            char* worker_environment[] = {NULL};

            pid_t pid = -1;
#if defined(__APPLE__)
            posix_spawnattr_t spawn_attr;
            posix_spawnattr_t* spawn_attr_ptr = NULL;
            if (posix_spawnattr_init(&spawn_attr) == 0) {
                (void)posix_spawnattr_setflags(&spawn_attr, POSIX_SPAWN_CLOEXEC_DEFAULT);
                spawn_attr_ptr = &spawn_attr;
            }
            const int spawn_result = posix_spawn(&pid, worker_path, &actions, spawn_attr_ptr,
                                                 arguments, worker_environment);
            if (spawn_attr_ptr != NULL) {
                posix_spawnattr_destroy(spawn_attr_ptr);
            }
#else
            const int spawn_result =
                posix_spawn(&pid, worker_path, &actions, NULL, arguments, worker_environment);
#endif
            posix_spawn_file_actions_destroy(&actions);
            if (network_namespace_source_fd >= 0) {
                close(network_namespace_source_fd);
            }
            if (borrowed_source_dup_fd >= 0) {
                close(borrowed_source_dup_fd);
            }
            close(sockets[1]);
            if (spawn_result != 0) {
                close(sockets[0]);
                return WORKERLET_CHILD_ERROR;
            }
#endif

            uint32_t preinstalled_sandbox_features = 0;
#if defined(_WIN32)
            preinstalled_sandbox_features = win32_preinstalled_features;
#endif
            if (cgroup_path_size != 0) {
#if defined(__linux__)
                bool cgroup_attached = false;
                try {
                    cgroup_attached = configure_and_attach_cgroup_v2(
                        pid, config.sandbox_cgroup_path, resource_limits);
                } catch (...) {
                    // WP-06: an allocating failure inside cgroup attach must not
                    // leak the freshly forked child.
                    close(sockets[0]);
                    kill_and_reap(pid);
                    throw;
                }
                if (!cgroup_attached) {
                    close(sockets[0]);
                    kill_and_reap(pid);
                    return WORKERLET_SYSTEM_ERROR;
                }
                preinstalled_sandbox_features |= WORKERLET_SANDBOX_FEATURE_CGROUP_V2;
#else
                close(sockets[0]);
                kill_and_reap(pid);
#if defined(_WIN32)
                if (outer_job_handle != NULL) {
                    CloseHandle(outer_job_handle);
                    outer_job_handle = NULL;
                }
#endif
                return WORKERLET_INVALID_ARGUMENT;
#endif
            }

            // WP-06, spec §10.4: a failing spawn must never leave a half-built
            // worker behind. The output is cleared before the body runs so every
            // failure path — including one that throws into the ABI guard — has a
            // well-defined out_worker value.
            *out_worker = NULL;

            // WP-06, spec §10.4: std::nothrow only protects the operator new
            // call itself. The workerlet_worker members (vector/map/set/deque/Parser)
            // allocate in the constructor, and a bad_alloc from those propagates
            // past the nothrow guard — the child would leak alive if this were not
            // caught and reaped. The new expression itself runs the matching
            // operator delete when the constructor throws, so only the child and
            // the IPC descriptor need cleanup here.
            workerlet_worker* worker = NULL;
            try {
                worker = new (std::nothrow) workerlet_worker();
            } catch (const std::bad_alloc&) {
                close(sockets[0]);
                kill_and_reap(pid);
#if defined(_WIN32)
                if (outer_job_handle != NULL) {
                    CloseHandle(outer_job_handle);
                }
#endif
                // Uniform OOM contract: same code and detail the ABI guard would
                // have produced.
                workerlet::abi::set_error("workerlet_worker_spawn_ex: out of memory");
                return WORKERLET_OUT_OF_MEMORY;
            } catch (...) {
                close(sockets[0]);
                kill_and_reap(pid);
#if defined(_WIN32)
                if (outer_job_handle != NULL) {
                    CloseHandle(outer_job_handle);
                }
#endif
                throw;
            }
            if (!worker) {
                close(sockets[0]);
                kill_and_reap(pid);
#if defined(_WIN32)
                if (outer_job_handle != NULL) {
                    CloseHandle(outer_job_handle);
                }
#endif
                // WP-06: a nothrow allocation failure is an OOM; report it with
                // the same code and detail the ABI guard would have produced, so
                // callers see a uniform WORKERLET_OUT_OF_MEMORY contract.
                workerlet::abi::set_error("workerlet_worker_spawn_ex: out of memory");
                return WORKERLET_OUT_OF_MEMORY;
            }
#if defined(_WIN32)
            worker->job_handle = outer_job_handle;
            outer_job_handle = NULL;
#endif
            worker->fd = sockets[0];
            // Protocol selection was resolved and validated from the options
            // descriptor BEFORE any OS side effect (spawn_ex); pin the stream
            // here once the worker object exists.
            worker->protocol_capabilities = resolved.capabilities;
            worker->memory_budget = memory_budget;
            if (memory_budget != UINT64_MAX) {
                worker->protocol_capabilities |= workerlet::protocol::kCapWorkerMemory;
            }
            worker->inspector_enabled =
                (resolved.capabilities & workerlet::protocol::kCapInspector) != 0;
            worker->module_worker_enabled = resolved.module_worker;
            try {
                worker->protocol_limits = resolved.limits;
                worker->module_worker_ext = std::move(resolved_mw_ext);
                worker->sandbox_netns_identity =
                    workerlet::network_namespace_identity(config.sandbox_network_namespace_fd);
                if ((worker->protocol_capabilities & workerlet::protocol::kCapDuplexChannel) != 0) {
                    // One registry instance validates both directions of the
                    // channel stream (options already passed the closure and
                    // limits validation).
                    workerlet::ChannelRegistry::Options options;
                    options.max_channels = resolved.limits.max_channels;
                    options.max_message_bytes = resolved.limits.max_message_bytes;
                    options.reassembly_budget_bytes = resolved.limits.reassembly_budget_bytes;
                    options.send_budget_bytes = resolved.limits.send_budget_bytes;
                    options.per_channel_queue_bytes = resolved.limits.per_channel_queue_bytes;
                    options.dial_timeout_ms = resolved.limits.dial_timeout_ms;
                    options.close_timeout_ms = resolved.limits.close_timeout_ms;
                    options.allow_tail_task_owner = resolved.module_worker;
                    worker->channel_registry = workerlet::ChannelRegistry(options);
                    worker->channel_registry_live = true;
                }
            } catch (...) {
                close(sockets[0]);
                kill_and_reap(pid);
                delete worker;
                throw;
            }
#if defined(_WIN32)
            worker->process = pid;
#else
            worker->pid = pid;
#endif
            worker->closed = false;
            worker->bundle_loaded = false;
            worker->strict_sandbox = config.strict_sandbox != 0;
            worker->sandbox_required_features = config.sandbox_required_features;
            worker->process_memory_limit = config.process_memory_limit;
            worker->has_cgroup_path = cgroup_path_size != 0;
            worker->request_timeout_ms = config.request_timeout_ms;
            worker->max_inflight_requests = config.max_inflight_requests;
            worker->max_header_bytes = config.max_header_bytes;
            worker->max_queued_bytes = config.max_queued_bytes;
            worker->write_offset = 0;
            worker->ipc_metrics_enabled = false;

            // WP-06, spec §10.2/§10.4: allocations between fork and the first
            // wire frame (cgroup attach, hello encode/queue) may throw; the child
            // must be reaped before the exception reaches the ABI guard, or it
            // leaks as a zombie.
            workerlet_result hello_result = WORKERLET_INTERNAL_ERROR;
            try {
                // Copy the validated spawn-time authority, including capability
                // policy precedence. No caller-owned descriptor survives spawn.
                worker->user_egress_snapshot = validated_capability_policy.enabled()
                                                   ? validated_capability_policy.net_policy()
                                                   : validated_egress_policy;
                hello_result = send_hello(worker, config, validated_capability_policy,
                                          file_descriptor_limit, preinstalled_sandbox_features);
            } catch (...) {
                close(sockets[0]);
                kill_and_reap(pid);
                delete worker;
                throw;
            }
            if (hello_result != WORKERLET_OK) {
                workerlet_worker_destroy(worker);
                return hello_result;
            }
            *out_worker = worker;
            return WORKERLET_OK;
        },
        "workerlet_worker_spawn_ex: out of memory", "workerlet_worker_spawn_ex: internal error");
}

} // namespace

workerlet_result workerlet_protocol_options_init(workerlet_protocol_options* options,
                                                 uint32_t caller_size) {
    if (!options) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    // Fixed prefix every caller must provide (through capabilities).
    if (caller_size < offsetof(workerlet_protocol_options, capabilities) + sizeof(uint32_t)) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    // Two-way size negotiation: write only what the caller's buffer
    // covers; struct_size records the caller's allocation so spawn_ex
    // reads exactly the fields init could have set.
    const size_t write_size = caller_size < sizeof(*options) ? caller_size : sizeof(*options);
    std::memset(options, 0, write_size);
    options->struct_size = caller_size;
    options->descriptor_version = WORKERLET_PROTOCOL_DESCRIPTOR_VERSION;
    options->wire_version = workerlet::protocol::kVersion;
    if (caller_size >= offsetof(workerlet_protocol_options, borrowed_source_handle) +
                           sizeof(options->borrowed_source_handle)) {
        options->borrowed_source_handle = -1;
    }
    return WORKERLET_OK;
}

workerlet_result workerlet_worker_spawn_ex(const workerlet_worker_config* config,
                                           const workerlet_protocol_options* options,
                                           workerlet_worker** out_worker) {
    return workerlet::spawn_with_memory_budget(config, options, UINT64_MAX, out_worker);
}

// ---------------------------------------------------------------------
// FetchRPC v4 A2 channel ABI (T07); see runtime.h for the frozen
// contract of each entry point.
// ---------------------------------------------------------------------

namespace {

// Shared precondition: a live v4 channel registry (spawn_ex with the
// negotiated DUPLEX|A2 bits). Inputs are validated and COPIED before
// any frame is queued; nothing borrows caller memory past the return.
workerlet_result channel_abi_readiness(workerlet_worker* worker) {
    if (!worker)
        return WORKERLET_INVALID_ARGUMENT;
    if (worker->closed)
        return WORKERLET_CLOSED;
    if (!worker->channel_registry_live)
        return WORKERLET_PROTOCOL_ERROR;
    const auto clock_result = advance_channel_clock(worker);
    if (clock_result != WORKERLET_OK)
        return clock_result;
    return worker->protocol_ready ? WORKERLET_OK : WORKERLET_WOULD_BLOCK;
}

workerlet_result apply_and_queue_host(workerlet_worker* worker, workerlet::protocol::Frame* frame) {
    // the registry pins the connection's wire version
    frame->version = workerlet::protocol::kVersion;
    workerlet::ChannelRegistry next = worker->channel_registry;
    const workerlet::ChannelRegistry::ApplyResult applied =
        next.apply(workerlet::ChannelSide::Host, *frame);
    if (!applied.accepted) {
        return WORKERLET_PROTOCOL_ERROR;
    }
    const workerlet_result queued = queue_frame(worker, *frame);
    if (queued == WORKERLET_OK) {
        worker->channel_registry = std::move(next);
        sync_channel_clock_arm(worker);
        if (frame->type == workerlet::protocol::kChannelAccept) {
            worker->announced_channel_id =
                workerlet::protocol::load_u32_at(frame->payload.data() + 8);
        }
    }
    return queued;
}

} // namespace

workerlet_result workerlet_channel_event_init_sized(workerlet_channel_event* event,
                                                    uint32_t caller_size) {
    if (!event || caller_size < offsetof(workerlet_channel_event, kind) + sizeof(uint32_t)) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    workerlet_channel_event initialized = {};
    initialized.struct_size = caller_size;
    initialized.version = WORKERLET_CHANNEL_EVENT_VERSION;
    std::memcpy(event, &initialized, std::min<size_t>(caller_size, sizeof(initialized)));
    return WORKERLET_OK;
}

workerlet_result workerlet_channel_event_decode(const workerlet_event* event,
                                                workerlet_channel_event* out,
                                                uint32_t caller_size) {
    if (!event || !out || event->struct_size != sizeof(*event) ||
        (event->payload.size != 0 && event->payload.data == nullptr)) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    if (event->type < WORKERLET_EVENT_CHANNEL_DIAL || event->type > WORKERLET_EVENT_CHANNEL_ACK) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    if (caller_size < offsetof(workerlet_channel_event, kind) + sizeof(uint32_t)) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    const size_t write_size = caller_size < sizeof(*out) ? caller_size : sizeof(*out);
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result {
            workerlet_channel_event decoded = {};
            workerlet_channel_event* view = &decoded;
            view->struct_size = caller_size;
            view->version = WORKERLET_CHANNEL_EVENT_VERSION;
            view->kind = static_cast<uint32_t>(event->type);

            namespace p = workerlet::protocol;
            const uint8_t* data = event->payload.data;
            const size_t size = event->payload.size;
            std::string error("");
            switch (event->type) {
            case WORKERLET_EVENT_CHANNEL_DIAL: {
                p::ChannelOpenPayload open;
                if (!p::decode_channel_open(data, size, &open, &error)) {
                    return WORKERLET_PROTOCOL_ERROR;
                }
                view->dial_id = open.dial_id;
                view->owner_kind = open.owner_kind;
                // borrow INTO the event payload: the fixed A2 open prefix is
                // 32 bytes, then u32 url_size, then the url bytes (the local
                // decode struct dies with this frame)
                if (size < 36 + open.url.size()) {
                    return WORKERLET_PROTOCOL_ERROR;
                }
                view->url.data = data + 36;
                view->url.size = open.url.size();
                break;
            }
            case WORKERLET_EVENT_CHANNEL_DATA: {
                uint32_t id = 0;
                if (!p::decode_channel_data_id(data, size, &id, &error)) {
                    return WORKERLET_PROTOCOL_ERROR;
                }
                view->channel_id = id;
                view->message.data = data + sizeof(uint32_t);
                view->message.size = size - sizeof(uint32_t);
                break;
            }
            case WORKERLET_EVENT_CHANNEL_CREDIT: {
                p::ChannelCreditPayload grant;
                if (!p::decode_channel_credit(data, size, &grant, &error)) {
                    return WORKERLET_PROTOCOL_ERROR;
                }
                view->channel_id = grant.channel_id;
                view->credit = grant.credit;
                break;
            }
            case WORKERLET_EVENT_CHANNEL_HALF_CLOSE: {
                uint32_t id = 0;
                if (!p::decode_channel_data_id(data, size, &id, &error) ||
                    size != sizeof(uint32_t)) {
                    return WORKERLET_PROTOCOL_ERROR;
                }
                view->channel_id = id;
                break;
            }
            case WORKERLET_EVENT_CHANNEL_CLOSE: {
                p::ChannelClosePayload close;
                if (!p::decode_channel_close(data, size, &close, &error)) {
                    return WORKERLET_PROTOCOL_ERROR;
                }
                view->channel_id = close.channel_id;
                view->close_kind = close.close_kind;
                view->code = (close.flags & p::kCloseFlagCodePresent) != 0 ? close.code : 0;
                view->diagnostic.data = data + 10;
                view->diagnostic.size = close.reason.size();
                break;
            }
            case WORKERLET_EVENT_CHANNEL_CANCEL: {
                p::ChannelCancelPayload cancel;
                if (!p::decode_channel_cancel(data, size, &cancel, &error)) {
                    return WORKERLET_PROTOCOL_ERROR;
                }
                view->channel_id = cancel.channel_id;
                view->dial_id = cancel.dial_id;
                break;
            }
            case WORKERLET_EVENT_CHANNEL_ACK: {
                p::ChannelAckPayload ack;
                if (!p::decode_channel_ack(data, size, &ack, &error))
                    return WORKERLET_PROTOCOL_ERROR;
                view->channel_id = ack.channel_id;
                view->dial_id = ack.dial_id;
                break;
            }
            default:
                return WORKERLET_INVALID_ARGUMENT;
            }
            std::memcpy(out, &decoded, write_size);
            return WORKERLET_OK;
        },
        "workerlet_channel_event_decode: out of memory",
        "workerlet_channel_event_decode: internal error");
}

workerlet_result workerlet_channel_cancel_reason(const workerlet_event* event,
                                                 uint32_t* out_reason) {
    if (!event || !out_reason || event->struct_size != sizeof(*event) ||
        event->type != WORKERLET_EVENT_CHANNEL_CANCEL ||
        (!event->payload.data && event->payload.size)) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result {
            workerlet::protocol::ChannelCancelPayload cancel;
            std::string error("");
            if (!workerlet::protocol::decode_channel_cancel(event->payload.data,
                                                            event->payload.size, &cancel, &error))
                return WORKERLET_PROTOCOL_ERROR;
            *out_reason = cancel.terminal_reason;
            return WORKERLET_OK;
        },
        "workerlet_channel_cancel_reason: out of memory",
        "workerlet_channel_cancel_reason: internal error");
}

workerlet_result workerlet_channel_ack_kind(const workerlet_event* event, uint32_t* out_kind) {
    if (!event || !out_kind || event->struct_size != sizeof(*event) ||
        event->type != WORKERLET_EVENT_CHANNEL_ACK || (!event->payload.data && event->payload.size))
        return WORKERLET_INVALID_ARGUMENT;
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result {
            workerlet::protocol::ChannelAckPayload ack;
            std::string error("");
            if (!workerlet::protocol::decode_channel_ack(event->payload.data, event->payload.size,
                                                         &ack, &error))
                return WORKERLET_PROTOCOL_ERROR;
            *out_kind = ack.kind;
            return WORKERLET_OK;
        },
        "workerlet_channel_ack_kind: out of memory", "workerlet_channel_ack_kind: internal error");
}

workerlet_result workerlet_worker_channel_confirm(workerlet_worker* worker, uint32_t channel_id,
                                                  uint64_t dial_id, uint32_t kind) {
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result {
            const auto readiness = channel_abi_readiness(worker);
            if (readiness != WORKERLET_OK)
                return readiness;
            workerlet::protocol::ChannelAckPayload ack;
            ack.channel_id = channel_id;
            ack.dial_id = dial_id;
            ack.kind = kind;
            workerlet::protocol::Frame frame;
            frame.type = workerlet::protocol::kChannelAck;
            if (!workerlet::protocol::encode_channel_ack(ack, &frame.payload))
                return WORKERLET_INVALID_ARGUMENT;
            return apply_and_queue_host(worker, &frame);
        },
        "workerlet_worker_channel_confirm: out of memory",
        "workerlet_worker_channel_confirm: internal error");
}

workerlet_result workerlet_worker_channel_send(workerlet_worker* worker, uint32_t channel_id,
                                               const uint8_t* data, size_t size, uint32_t flags) {
    const workerlet_result readiness = channel_abi_readiness(worker);
    if (readiness != WORKERLET_OK)
        return readiness;
    if (channel_id == 0 || (size && !data) ||
        size > workerlet::protocol::kMaxPayloadSize - sizeof(uint32_t) ||
        (flags & ~(WORKERLET_CHANNEL_FLAG_START | WORKERLET_CHANNEL_FLAG_END |
                   WORKERLET_CHANNEL_FLAG_TEXT)) != 0) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result {
            workerlet::protocol::Frame frame;
            frame.type = workerlet::protocol::kChannelData;
            frame.flags = flags;
            workerlet::protocol::append_u32(&frame.payload, channel_id);
            if (size)
                frame.payload.insert(frame.payload.end(), data, data + size);
            return apply_and_queue_host(worker, &frame);
        },
        "workerlet_worker_channel_send: out of memory",
        "workerlet_worker_channel_send: internal error");
}

workerlet_result workerlet_worker_channel_grant(workerlet_worker* worker, uint32_t channel_id,
                                                uint64_t credit) {
    const workerlet_result readiness = channel_abi_readiness(worker);
    if (readiness != WORKERLET_OK)
        return readiness;
    if (channel_id == 0 || credit == 0) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result {
            workerlet::protocol::Frame frame;
            frame.type = workerlet::protocol::kChannelCredit;
            workerlet::protocol::ChannelCreditPayload grant;
            grant.channel_id = channel_id;
            grant.credit = credit;
            if (!workerlet::protocol::encode_channel_credit(grant, &frame.payload)) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            return apply_and_queue_host(worker, &frame);
        },
        "workerlet_worker_channel_grant: out of memory",
        "workerlet_worker_channel_grant: internal error");
}

workerlet_result workerlet_worker_channel_half_close(workerlet_worker* worker,
                                                     uint32_t channel_id) {
    const workerlet_result readiness = channel_abi_readiness(worker);
    if (readiness != WORKERLET_OK)
        return readiness;
    if (channel_id == 0) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    if ((worker->protocol_capabilities & worker->worker_capabilities &
         workerlet::protocol::kCapHalfClose) == 0) {
        return WORKERLET_PROTOCOL_ERROR;
    }
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result {
            workerlet::protocol::Frame frame;
            frame.type = workerlet::protocol::kChannelHalfClose;
            workerlet::protocol::append_u32(&frame.payload, channel_id);
            return apply_and_queue_host(worker, &frame);
        },
        "workerlet_worker_channel_half_close: out of memory",
        "workerlet_worker_channel_half_close: internal error");
}

workerlet_result workerlet_worker_channel_close(workerlet_worker* worker, uint32_t channel_id,
                                                uint16_t code, const char* reason) {
    return workerlet_worker_channel_close_ex(worker, channel_id, 0, code, reason);
}

workerlet_result workerlet_worker_channel_close_ex(workerlet_worker* worker, uint32_t channel_id,
                                                   uint32_t kind, uint16_t code,
                                                   const char* reason) {
    return workerlet_worker_channel_close_bytes(worker, channel_id, kind, code,
                                                reinterpret_cast<const uint8_t*>(reason),
                                                reason ? std::strlen(reason) : 0);
}

workerlet_result workerlet_worker_channel_close_bytes(workerlet_worker* worker, uint32_t channel_id,
                                                      uint32_t kind, uint16_t code,
                                                      const uint8_t* reason, size_t reason_size) {
    const workerlet_result readiness = channel_abi_readiness(worker);
    if (readiness != WORKERLET_OK)
        return readiness;
    if (channel_id == 0 || (reason_size && !reason) ||
        (kind != 2 && code == 0 && reason_size != 0) ||
        reason_size > workerlet::protocol::kMaxCloseReasonBytes) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result {
            workerlet::protocol::ChannelClosePayload close;
            if (kind > workerlet::protocol::kCloseFinal)
                return WORKERLET_INVALID_ARGUMENT;
            close.close_kind = static_cast<uint8_t>(kind);
            close.channel_id = channel_id;
            close.flags = code == 0 ? 0 : workerlet::protocol::kCloseFlagCodePresent;
            close.code = code;
            if (reason_size)
                close.reason.assign(reinterpret_cast<const char*>(reason), reason_size);
            workerlet::protocol::Frame frame;
            frame.type = workerlet::protocol::kChannelClose;
            if (!workerlet::protocol::encode_channel_close(close, &frame.payload)) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            return apply_and_queue_host(worker, &frame);
        },
        "workerlet_worker_channel_close: out of memory",
        "workerlet_worker_channel_close: internal error");
}

workerlet_result workerlet_worker_channel_cancel(workerlet_worker* worker, uint32_t channel_id,
                                                 uint32_t reason) {
    const workerlet_result readiness = channel_abi_readiness(worker);
    if (readiness != WORKERLET_OK)
        return readiness;
    if (channel_id == 0 || reason > WORKERLET_CANCEL_REASON_PROTOCOL_VIOLATION) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    for (auto it = worker->staged_upgrades.begin(); it != worker->staged_upgrades.end(); ++it) {
        if (it->second.channel_id == channel_id) {
            worker->channel_registry.teardown_channel(channel_id, reason);
            worker->staged_upgrades.erase(it);
            return WORKERLET_OK; // the reservation was never announced to the peer
        }
    }
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result {
            workerlet::protocol::ChannelCancelPayload cancel;
            cancel.channel_id = channel_id;
            cancel.terminal_reason = reason;
            workerlet::protocol::Frame frame;
            frame.type = workerlet::protocol::kChannelCancel;
            if (!workerlet::protocol::encode_channel_cancel(cancel, &frame.payload)) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            return apply_and_queue_host(worker, &frame);
        },
        "workerlet_worker_channel_cancel: out of memory",
        "workerlet_worker_channel_cancel: internal error");
}

workerlet_result workerlet_worker_upgrade_begin(workerlet_worker* worker, uint64_t request_id,
                                                uint32_t channel_id, uint64_t max_message_bytes) {
    const workerlet_result readiness = channel_abi_readiness(worker);
    if (readiness != WORKERLET_OK)
        return readiness;
    if (request_id == 0 || channel_id == 0 ||
        max_message_bytes < workerlet::protocol::kMinMessageBytes ||
        max_message_bytes > workerlet::protocol::kMaxMessageBytes) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    if (!worker->protocol_ready)
        return WORKERLET_WOULD_BLOCK;
    if (worker->requests.contains(request_id) || worker->staged_upgrades.count(request_id)) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result {
            workerlet::protocol::Frame probe;
            probe.version = workerlet::protocol::kVersion;
            probe.type = workerlet::protocol::kRequestHead;
            probe.flags = workerlet::protocol::kFlagRequestUpgrade;
            probe.request_id = request_id;
            // Reserve off-wire using a complete head; the caller supplies the
            // actual method, URL and headers through begin_request afterwards.
            const char method[] = "GET";
            const char url[] = "https://reservation.invalid/";
            append_string16(&probe.payload, reinterpret_cast<const uint8_t*>(method), 3);
            append_string32(&probe.payload, reinterpret_cast<const uint8_t*>(url), sizeof(url) - 1);
            workerlet::protocol::append_u16(&probe.payload, 0);
            workerlet::protocol::UpgradeTail tail;
            tail.channel_id = channel_id;
            tail.max_message_bytes = max_message_bytes;
            workerlet::protocol::encode_upgrade_tail(tail, &probe.payload);
            workerlet::ChannelRegistry next = worker->channel_registry;
            if (!next.apply(workerlet::ChannelSide::Host, probe).accepted) {
                return WORKERLET_PROTOCOL_ERROR;
            }
            worker->staged_upgrades.emplace(request_id, tail);
            worker->channel_registry = std::move(next);
            sync_channel_clock_arm(worker);
            return WORKERLET_OK;
        },
        "workerlet_worker_upgrade_begin: out of memory",
        "workerlet_worker_upgrade_begin: internal error");
}

workerlet_result workerlet_worker_dial_accept(workerlet_worker* worker, uint64_t dial_id,
                                              uint32_t channel_id, uint64_t max_message_bytes,
                                              const char* selected_protocol) {
    const workerlet_result readiness = channel_abi_readiness(worker);
    if (readiness != WORKERLET_OK)
        return readiness;
    if (dial_id == 0 || channel_id == 0 ||
        max_message_bytes < workerlet::protocol::kMinMessageBytes ||
        max_message_bytes > workerlet::protocol::kMaxMessageBytes) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    const size_t protocol_size = selected_protocol != nullptr ? std::strlen(selected_protocol) : 0;
    if (protocol_size > workerlet::protocol::kMaxProtocolBytes) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result {
            workerlet::protocol::ChannelAcceptPayload accept;
            accept.dial_id = dial_id;
            accept.channel_id = channel_id;
            accept.accepted_max_message_bytes = max_message_bytes;
            accept.selected_protocol.assign(selected_protocol != nullptr ? selected_protocol : "",
                                            protocol_size);
            workerlet::protocol::Frame frame;
            frame.type = workerlet::protocol::kChannelAccept;
            if (!workerlet::protocol::encode_channel_accept(accept, &frame.payload)) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            return apply_and_queue_host(worker, &frame);
        },
        "workerlet_worker_dial_accept: out of memory",
        "workerlet_worker_dial_accept: internal error");
}

workerlet_result
workerlet_worker_dial_accept_http(workerlet_worker* worker, uint64_t dial_id, uint32_t channel_id,
                                  uint64_t max_message_bytes,
                                  const workerlet_fetch_upgrade_response* response) {
    namespace p = workerlet::protocol;
    const workerlet_result readiness = channel_abi_readiness(worker);
    if (readiness != WORKERLET_OK)
        return readiness;
    const uint32_t capabilities = worker->channel_registry.effective_capabilities();
    if (!(capabilities & p::kCapFetchUpgrade))
        return WORKERLET_PROTOCOL_ERROR;
    if (!response || response->struct_size < sizeof(*response) ||
        response->version != WORKERLET_FETCH_UPGRADE_RESPONSE_VERSION || dial_id == 0 ||
        channel_id == 0 || max_message_bytes < p::kMinMessageBytes ||
        max_message_bytes > p::kMaxMessageBytes ||
        (response->status != 101 && (response->status < 200 || response->status > 599)) ||
        response->redirected > 1 ||
        response->status_text.size > p::kMaxChannelHttpStatusTextBytes || response->url.size == 0 ||
        response->url.size > p::kMaxUrlBytes ||
        (!response->status_text.data && response->status_text.size) || !response->url.data ||
        response->header_count > p::kMaxChannelHttpHeaders ||
        (!response->headers && response->header_count)) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    size_t header_bytes = 2;
    for (size_t index = 0; index < response->header_count; ++index) {
        const workerlet_header& header = response->headers[index];
        if (header.name.size == 0 || header.name.size > UINT16_MAX ||
            header.value.size > UINT16_MAX || !header.name.data ||
            (!header.value.data && header.value.size))
            return WORKERLET_INVALID_ARGUMENT;
        const size_t encoded = 4 + header.name.size + header.value.size;
        if (encoded > p::kMaxChannelHttpHeaderBytes - header_bytes)
            return WORKERLET_INVALID_ARGUMENT;
        header_bytes += encoded;
    }
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result {
            p::ChannelAcceptPayload accept;
            accept.dial_id = dial_id;
            accept.channel_id = channel_id;
            accept.accepted_max_message_bytes = max_message_bytes;
            accept.has_http_response = true;
            auto& http = accept.http_response;
            http.status = static_cast<uint16_t>(response->status);
            http.redirected = response->redirected != 0;
            http.status_text.assign(response->status_text.data
                                        ? reinterpret_cast<const char*>(response->status_text.data)
                                        : "",
                                    response->status_text.size);
            http.url.assign(reinterpret_cast<const char*>(response->url.data), response->url.size);
            http.headers.reserve(response->header_count);
            for (size_t index = 0; index < response->header_count; ++index) {
                const workerlet_header& header = response->headers[index];
                http.headers.emplace_back(
                    std::string(reinterpret_cast<const char*>(header.name.data), header.name.size),
                    std::string(header.value.data ? reinterpret_cast<const char*>(header.value.data)
                                                  : "",
                                header.value.size));
            }
            p::Frame frame;
            frame.type = p::kChannelAccept;
            if (!p::encode_channel_accept(accept, &frame.payload, capabilities))
                return WORKERLET_INVALID_ARGUMENT;
            return apply_and_queue_host(worker, &frame);
        },
        "workerlet_worker_dial_accept_http: out of memory",
        "workerlet_worker_dial_accept_http: internal error");
}

workerlet_result workerlet_worker_dial_reject(workerlet_worker* worker, uint64_t dial_id,
                                              uint32_t reason_code, const char* diagnostic) {
    const workerlet_result readiness = channel_abi_readiness(worker);
    if (readiness != WORKERLET_OK)
        return readiness;
    if (dial_id == 0 || reason_code > 9) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    const size_t diagnostic_size = diagnostic != nullptr ? std::strlen(diagnostic) : 0;
    if (diagnostic_size > workerlet::protocol::kMaxDiagnosticBytes) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result {
            workerlet::protocol::ChannelRejectPayload reject;
            reject.dial_id = dial_id;
            reject.channel_id = 0;
            reject.reason_code = reason_code;
            reject.diagnostic.assign(diagnostic != nullptr ? diagnostic : "", diagnostic_size);
            workerlet::protocol::Frame frame;
            frame.type = workerlet::protocol::kChannelReject;
            if (!workerlet::protocol::encode_channel_reject(reject, &frame.payload)) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            return apply_and_queue_host(worker, &frame);
        },
        "workerlet_worker_dial_reject: out of memory",
        "workerlet_worker_dial_reject: internal error");
}

workerlet_result workerlet_worker_get_protocol_info(const workerlet_worker* worker,
                                                    workerlet_protocol_info* out_info,
                                                    uint32_t caller_size) {
    if (!worker || !out_info) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    if (caller_size < offsetof(workerlet_protocol_info, host_capabilities) + sizeof(uint32_t)) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    if (!worker->protocol_ready) {
        return WORKERLET_WOULD_BLOCK;
    }
    workerlet_protocol_info info = {};
    info.struct_size = caller_size;
    info.descriptor_version = WORKERLET_PROTOCOL_DESCRIPTOR_VERSION;
    info.wire_version = workerlet::protocol::kVersion;
    info.host_capabilities = worker->protocol_capabilities;
    info.worker_capabilities = worker->worker_capabilities;
    info.effective_capabilities = worker->protocol_capabilities & worker->worker_capabilities;
    std::memcpy(out_info, &info, std::min<size_t>(caller_size, sizeof(info)));
    return WORKERLET_OK;
}

void workerlet_worker_destroy(workerlet_worker* worker) {
    (void)workerlet::destroy_worker_with_status(worker);
}

extern "C++" {
workerlet::WorkerExitStatus
workerlet::destroy_worker_with_status(workerlet_worker* worker) noexcept {
    WorkerExitStatus status;
    if (!worker) {
        return status;
    }
    // §13.3: abortive cleanup. destroy never attempts graceful shutdown —
    // a caller who wants a graceful stop must run the documented sequence
    // shutdown → flush → drain EXIT → destroy explicitly (the Host's
    // normal-stop path does). In-flight requests are terminated without
    // warning; the worker is SIGKILLed (cooperative SIGTERM is not part of
    // the abortive contract). Teardown allocates nothing and never throws
    // (spec §10.2): close, signal and reap below are unconditional, and
    // the child is always reaped before destroy returns.
    if (worker->fd >= 0) {
        close(worker->fd);
        worker->fd = -1;
    }
    worker->closed = true;
#if defined(_WIN32)
    if (worker->process != NULL) {
        // A short natural-exit window keeps the reap cheap for workers that
        // are already gone; anything still alive is terminated and reaped.
        if (!wait_for_child(worker->process, 50, &status)) {
            status.destroy_forced = true;
            terminate_process(worker->process);
            wait_for_child(worker->process, 250, &status, true);
        }
        CloseHandle(worker->process);
        worker->process = NULL;
    }
    if (worker->job_handle != NULL) {
        CloseHandle(worker->job_handle);
        worker->job_handle = NULL;
    }
#else
    if (worker->pid > 0) {
        // A short natural-exit window keeps the reap cheap for workers that
        // are already gone; anything still alive is SIGKILLed and reaped.
        if (!wait_for_child(worker->pid, 50, &status)) {
            status.destroy_forced = true;
            kill(worker->pid, SIGKILL);
            wait_for_child(worker->pid, 250, &status, true);
        }
    }
#endif
    delete worker;
    return status;
}
} // extern "C++"

int workerlet_worker_fd(const workerlet_worker* worker) {
    return worker && !worker->closed ? worker->fd : -1;
}

int64_t workerlet_worker_pid(const workerlet_worker* worker) {
#if defined(_WIN32)
    return worker && worker->process != NULL ? static_cast<int64_t>(GetProcessId(worker->process))
                                             : -1;
#else
    return worker ? static_cast<int64_t>(worker->pid) : -1;
#endif
}

static uint32_t workerlet_available_cpu_count_impl(void);
static uint32_t workerlet_recommended_worker_count_impl(void);

uint32_t workerlet_available_cpu_count(void) {
    // Frozen conservative fallback (spec §10.2): 1 CPU on internal error,
    // with workerlet_last_error() set. Documented in runtime.h.
    return workerlet::abi::guard_value(&workerlet_available_cpu_count_impl,
                                       /*conservative=*/1,
                                       "workerlet_available_cpu_count: topology query failed");
}

static uint32_t workerlet_available_cpu_count_impl(void) {
    const size_t count = workerlet::topology::available_cpus().size();
    return count > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(count);
}

workerlet_result workerlet_available_cpu_at(uint32_t index, uint32_t* out_cpu) {
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result {
            if (!out_cpu) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            const std::vector<uint32_t> cpus = workerlet::topology::available_cpus();
            if (index >= cpus.size()) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            *out_cpu = cpus[index];
            return WORKERLET_OK;
        },
        "workerlet_available_cpu_at: out of memory",
        "workerlet_available_cpu_at: topology query failed");
}

uint32_t workerlet_recommended_worker_count(void) {
    // Frozen conservative fallback (spec §10.2): 1 worker on internal
    // error, with workerlet_last_error() set. Documented in runtime.h.
    return workerlet::abi::guard_value(&workerlet_recommended_worker_count_impl,
                                       /*conservative=*/1,
                                       "workerlet_recommended_worker_count: topology query failed");
}

static uint32_t workerlet_recommended_worker_count_impl(void) {
    const std::vector<uint32_t> cpus = workerlet::topology::available_cpus();
    return workerlet::topology::recommended_worker_count(
        cpus.size(), workerlet::topology::cgroup_v2_cpu_quota());
}

workerlet_result workerlet_worker_set_cpu_affinity(workerlet_worker* worker, uint32_t cpu) {
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result {
#if defined(_WIN32)
            if (!worker || worker->process == NULL) {
                return WORKERLET_INVALID_ARGUMENT;
            }
#else
            if (!worker || worker->pid <= 0) {
                return WORKERLET_INVALID_ARGUMENT;
            }
#endif
#if defined(__linux__)
            if (cpu >= CPU_SETSIZE) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            const std::vector<uint32_t> cpus = workerlet::topology::available_cpus();
            if (std::find(cpus.begin(), cpus.end(), cpu) == cpus.end()) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            cpu_set_t affinity;
            CPU_ZERO(&affinity);
            CPU_SET(cpu, &affinity);
            return sched_setaffinity(worker->pid, sizeof(affinity), &affinity) == 0
                       ? WORKERLET_OK
                       : WORKERLET_SYSTEM_ERROR;
#elif defined(_WIN32)
            // SetProcessAffinityMask restricts the whole worker process to the
            // given CPU, mirroring sched_setaffinity(pid) on Linux: the child's
            // threads all inherit the process mask. The cpu must fall inside the
            // caller's own mask (the worker inherits it at spawn), validated
            // through the same topology surface as the Linux branch. The mask is
            // one DWORD_PTR (current processor group only), so CPUs outside that
            // width are not representable and reject here; available_cpus()
            // never returns them.
            const uint32_t width = sizeof(DWORD_PTR) * 8;
            if (cpu >= width) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            const std::vector<uint32_t> cpus = workerlet::topology::available_cpus();
            if (std::find(cpus.begin(), cpus.end(), cpu) == cpus.end()) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            if (!SetProcessAffinityMask(worker->process, static_cast<DWORD_PTR>(1) << cpu)) {
                errno = GetLastError() == ERROR_INVALID_PARAMETER ? EINVAL : EIO;
                return WORKERLET_SYSTEM_ERROR;
            }
            return WORKERLET_OK;
#else
            (void)cpu;
            errno = ENOTSUP;
            return WORKERLET_SYSTEM_ERROR;
#endif
        },
        "workerlet_worker_set_cpu_affinity: out of memory",
        "workerlet_worker_set_cpu_affinity: internal error");
}

workerlet_result workerlet_worker_load_bundle(workerlet_worker* worker, const uint8_t* bundle,
                                              size_t bundle_size) {
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result {
            if (bundle_size > workerlet::kMaxStartupBundleBytes) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            const workerlet_result result = queue_chunked(worker, workerlet::protocol::kLoadBundle,
                                                          0, bundle, bundle_size, true, true);
            if (result == WORKERLET_OK) {
                // The bundle seals the binding sequence (§6): further
                // workerlet_worker_load_binding calls fail with INVALID_ARGUMENT.
                worker->bundle_loaded = true;
            }
            return result;
        },
        "workerlet_worker_load_bundle: out of memory",
        "workerlet_worker_load_bundle: internal error");
}

namespace {

bool valid_api_list(const char* const* items, uint32_t count, size_t max_count,
                    size_t max_item_bytes, bool (*check)(const std::string&)) {
    if (count > max_count) {
        return false;
    }
    if (count != 0 && !items) {
        return false;
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (!items[i]) {
            return false;
        }
        const std::string item(items[i]);
        if (item.empty() || item.size() > max_item_bytes || (check != NULL && !check(item))) {
            return false;
        }
    }
    return true;
}

bool append_api_string16(std::vector<uint8_t>* output, const std::string& value) {
    return append_string16(output, reinterpret_cast<const uint8_t*>(value.data()), value.size());
}

} // namespace

workerlet_result workerlet_worker_load_binding(workerlet_worker* worker,
                                               const workerlet_binding_descriptor* binding) {
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result {
            if (!worker || !binding) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            if (worker->bundle_loaded) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            if (binding->version != WORKERLET_BINDING_DESCRIPTOR_VERSION ||
                binding->struct_size < sizeof(workerlet_binding_descriptor) ||
                !binding->binding_name) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            const std::string name(binding->binding_name);
            if (!workerlet::valid_binding_name(name)) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            if (binding->source.size > workerlet::kMaxBindingSourceBytes ||
                (binding->source.size != 0 && !binding->source.data)) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            if (binding->config_json.size > workerlet::kMaxBindingConfigBytes ||
                (binding->config_json.size != 0 && !binding->config_json.data)) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            if (binding->secret_count > workerlet::kMaxBindingSecrets ||
                (binding->secret_count != 0 && !binding->secrets)) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            for (uint32_t i = 0; i < binding->secret_count; ++i) {
                if (!binding->secrets[i].key) {
                    return WORKERLET_INVALID_ARGUMENT;
                }
                const std::string key(binding->secrets[i].key);
                if (!workerlet::valid_binding_secret_key(key) ||
                    binding->secrets[i].value.size > workerlet::kMaxBindingSecretValueBytes ||
                    (binding->secrets[i].value.size != 0 && !binding->secrets[i].value.data)) {
                    return WORKERLET_INVALID_ARGUMENT;
                }
            }
            const workerlet_binding_policy* policy = binding->policy;
            const workerlet_sandbox_requirements* sandbox = binding->sandbox;
            if (!policy || !sandbox) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            if (!valid_api_list(policy->modules, policy->module_count,
                                workerlet::kMaxBindingModules, 64, NULL) ||
                !valid_api_list(policy->net_rules, policy->net_rule_count,
                                workerlet::kMaxBindingRules, 1024, NULL) ||
                !valid_api_list(policy->fs_read, policy->fs_read_count, workerlet::kMaxBindingRules,
                                workerlet::kMaxBindingPathBytes, NULL) ||
                !valid_api_list(policy->fs_write, policy->fs_write_count,
                                workerlet::kMaxBindingRules, workerlet::kMaxBindingPathBytes,
                                NULL) ||
                !valid_api_list(policy->env, policy->env_count, workerlet::kMaxBindingEnvEntries,
                                256, NULL) ||
                !valid_api_list(policy->stdio, policy->stdio_count,
                                workerlet::kMaxBindingStdioEntries, 16, NULL) ||
                !valid_api_list(sandbox->profiles, sandbox->profile_count, 6, 64, NULL)) {
                return WORKERLET_INVALID_ARGUMENT;
            }

            // Blob: u32 descriptor length, the descriptor sections, then the raw
            // source bytes (mirrors the worker's LOAD_BINDING decoder).
            std::vector<uint8_t> descriptor(0);
            if (!append_api_string16(&descriptor, name) ||
                !append_string32(&descriptor, binding->config_json.data,
                                 binding->config_json.size)) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            workerlet::protocol::append_u32(&descriptor, binding->secret_count);
            for (uint32_t i = 0; i < binding->secret_count; ++i) {
                if (!append_api_string16(&descriptor, std::string(binding->secrets[i].key)) ||
                    !append_string32(&descriptor, binding->secrets[i].value.data,
                                     binding->secrets[i].value.size)) {
                    return WORKERLET_INVALID_ARGUMENT;
                }
            }
            const struct {
                const char* const* items;
                uint32_t count;
            } lists[] = {
                {sandbox->profiles, sandbox->profile_count},
                {policy->modules, policy->module_count},
                {policy->net_rules, policy->net_rule_count},
                {policy->fs_read, policy->fs_read_count},
                {policy->fs_write, policy->fs_write_count},
                {policy->env, policy->env_count},
                {policy->stdio, policy->stdio_count},
            };
            for (size_t list = 0; list < sizeof(lists) / sizeof(lists[0]); ++list) {
                workerlet::protocol::append_u32(&descriptor, lists[list].count);
                for (uint32_t i = 0; i < lists[list].count; ++i) {
                    if (!append_api_string16(&descriptor, std::string(lists[list].items[i]))) {
                        return WORKERLET_INVALID_ARGUMENT;
                    }
                }
            }

            std::vector<uint8_t> blob(0);
            workerlet::protocol::append_u32(&blob, static_cast<uint32_t>(descriptor.size()));
            blob.insert(blob.end(), descriptor.begin(), descriptor.end());
            if (binding->source.size != 0) {
                blob.insert(blob.end(), binding->source.data,
                            binding->source.data + binding->source.size);
            }
            const workerlet_result queued =
                queue_chunked(worker, workerlet::protocol::kLoadBinding, 0,
                              blob.empty() ? NULL : &blob[0], blob.size(), true, true);
            if (queued == WORKERLET_OK) {
                worker->loaded_binding_count += 1;
                for (uint32_t i = 0; i < sandbox->profile_count; ++i) {
                    worker->binding_sandbox_profiles.push_back(std::string(sandbox->profiles[i]));
                }
            }
            return queued;
        },
        "workerlet_worker_load_binding: out of memory",
        "workerlet_worker_load_binding: internal error");
}

extern "C++" {
namespace {

workerlet_result load_named_bundle_impl(workerlet_worker* worker, const uint8_t* bytes, size_t size,
                                        const char* source_name, bool require_non_empty,
                                        uint32_t extra_flags) {
    if (!source_name || !source_name[0] ||
        (require_non_empty ? (size == 0 || !bytes) : (size != 0 && !bytes))) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    const size_t name_size = std::strlen(source_name);
    if (name_size > 4096 || size > workerlet::kMaxStartupBundleBytes ||
        size > std::numeric_limits<size_t>::max() - name_size - sizeof(uint16_t)) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    const size_t named_size = sizeof(uint16_t) + name_size + size;
    std::vector<uint8_t> named(named_size);
    named[0] = static_cast<uint8_t>(name_size);
    named[1] = static_cast<uint8_t>(name_size >> 8);
    std::memcpy(&named[sizeof(uint16_t)], source_name, name_size);
    if (size != 0) {
        std::memcpy(&named[sizeof(uint16_t) + name_size], bytes, size);
    }
    const workerlet_result result =
        queue_chunked(worker, workerlet::protocol::kLoadBundle, 0, &named[0], named.size(), true,
                      true, workerlet::protocol::kFlagBundleName | extra_flags);
    if (result == WORKERLET_OK) {
        worker->bundle_loaded = true;
    }
    return result;
}

void write_request_head_bytes(uint8_t* dst, uint64_t request_id, uint32_t frame_flags,
                              size_t payload_size, const char* method, size_t method_size,
                              const char* url, size_t url_size, const workerlet_header* headers,
                              size_t header_count) {
    workerlet::protocol::store_frame_header(dst, workerlet::protocol::kVersion,
                                            workerlet::protocol::kRequestHead, frame_flags,
                                            request_id, static_cast<uint32_t>(payload_size));
    dst += workerlet::protocol::kHeaderSize;
    workerlet::protocol::store_u16(dst, static_cast<uint16_t>(method_size));
    dst += sizeof(uint16_t);
    std::memcpy(dst, method, method_size);
    dst += method_size;
    workerlet::protocol::store_u32(dst, static_cast<uint32_t>(url_size));
    dst += sizeof(uint32_t);
    std::memcpy(dst, url, url_size);
    dst += url_size;
    workerlet::protocol::store_u16(dst, static_cast<uint16_t>(header_count));
    dst += sizeof(uint16_t);
    for (size_t i = 0; i < header_count; ++i) {
        const size_t nlen = headers[i].name.size;
        workerlet::protocol::store_u16(dst, static_cast<uint16_t>(nlen));
        dst += sizeof(uint16_t);
        std::memcpy(dst, headers[i].name.data, nlen);
        dst += nlen;
        const size_t vlen = headers[i].value.size;
        workerlet::protocol::store_u32(dst, static_cast<uint32_t>(vlen));
        dst += sizeof(uint32_t);
        if (vlen != 0) {
            std::memcpy(dst, headers[i].value.data, vlen);
            dst += vlen;
        }
    }
}

} // namespace
} // extern "C++"

workerlet_result workerlet_worker_load_bundle_named(workerlet_worker* worker, const uint8_t* bundle,
                                                    size_t bundle_size, const char* source_name) {
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result {
            return load_named_bundle_impl(worker, bundle, bundle_size, source_name, false, 0);
        },
        "workerlet_worker_load_bundle_named: out of memory",
        "workerlet_worker_load_bundle_named: internal error");
}

workerlet_result workerlet_worker_load_trusted_bytecode_named(workerlet_worker* worker,
                                                              const uint8_t* bytecode,
                                                              size_t bytecode_size,
                                                              const char* source_name) {
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result {
            return load_named_bundle_impl(worker, bytecode, bytecode_size, source_name, true,
                                          workerlet::protocol::kFlagTrustedBytecode);
        },
        "workerlet_worker_load_trusted_bytecode_named: out of memory",
        "workerlet_worker_load_trusted_bytecode_named: internal error");
}

// This private implementation can throw while assembling or queuing a frame.
// MSVC /EHsc assumes C-linkage functions do not throw, so keep C++ linkage
// until the public entry points translate exceptions with guard_result.
extern "C++" {
static workerlet_result begin_request_impl(workerlet_worker* worker, uint64_t request_id,
                                           const char* method, const char* url,
                                           const workerlet_header* headers, size_t header_count,
                                           uint32_t flags) {
    if (!worker || request_id == 0 || !method || !url || (header_count && !headers) ||
        header_count > std::numeric_limits<uint16_t>::max()) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    const size_t method_size = std::strlen(method);
    const size_t url_size = std::strlen(url);
    if (method_size == 0 || url_size == 0 || method_size > std::numeric_limits<uint16_t>::max() ||
        url_size > std::numeric_limits<uint32_t>::max()) {
        return WORKERLET_INVALID_ARGUMENT;
    }

    size_t payload_size =
        sizeof(uint16_t) + method_size + sizeof(uint32_t) + url_size + sizeof(uint16_t);
    const auto upgrade = worker->staged_upgrades.find(request_id);
    if (upgrade != worker->staged_upgrades.end() &&
        upgrade->second.channel_id <= worker->announced_channel_id) {
        return WORKERLET_PROTOCOL_ERROR;
    }
    if (upgrade != worker->staged_upgrades.end())
        payload_size += 12;
    if (payload_size > worker->max_header_bytes) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    for (size_t i = 0; i < header_count; ++i) {
        if (!headers[i].name.data || headers[i].name.size == 0 ||
            (!headers[i].value.data && headers[i].value.size) ||
            headers[i].name.size > std::numeric_limits<uint16_t>::max() ||
            headers[i].value.size > std::numeric_limits<uint32_t>::max()) {
            return WORKERLET_INVALID_ARGUMENT;
        }
        const size_t overhead = sizeof(uint16_t) + sizeof(uint32_t);
        if (headers[i].name.size > worker->max_header_bytes - payload_size ||
            overhead > worker->max_header_bytes - payload_size - headers[i].name.size ||
            headers[i].value.size >
                worker->max_header_bytes - payload_size - headers[i].name.size - overhead) {
            return WORKERLET_INVALID_ARGUMENT;
        }
        payload_size += overhead + headers[i].name.size + headers[i].value.size;
    }

    if (payload_size > workerlet::protocol::kMaxPayloadSize) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    if (worker->closed) {
        return WORKERLET_CLOSED;
    }
    if (worker->requests.contains(request_id) ||
        worker->pending_cancel_requests.contains(request_id) ||
        worker->active_tail_ids.count(request_id) != 0) {
        if (worker->pending_cancel_requests.contains(request_id) ||
            worker->active_tail_ids.count(request_id) != 0) {
            workerlet::abi::set_error("request_id is retiring or has an active tail");
        }
        return WORKERLET_INVALID_ARGUMENT;
    }
    if (worker->requests.size() >= worker->max_inflight_requests) {
        return WORKERLET_WOULD_BLOCK;
    }
    const size_t wire_size = workerlet::protocol::kHeaderSize + payload_size;
    if (worker->inspector_enabled) {
        if (!inspector_runtime_window_allows(worker, workerlet::protocol::kRequestHead, wire_size,
                                             1)) {
            if (worker->ipc_metrics_enabled) {
                worker->ipc_metrics.queue_would_block.fetch_add(1, std::memory_order_relaxed);
            }
            return WORKERLET_WOULD_BLOCK;
        }
        const size_t queued = inspector_runtime_queued_bytes(worker);
        if (wire_size > worker->max_queued_bytes || queued > worker->max_queued_bytes - wire_size) {
            if (worker->ipc_metrics_enabled) {
                worker->ipc_metrics.queue_would_block.fetch_add(1, std::memory_order_relaxed);
            }
            return WORKERLET_WOULD_BLOCK;
        }
    } else {
        const size_t queued = worker->write_buffer.size() - worker->write_offset;
        if (wire_size > worker->max_queued_bytes || queued > worker->max_queued_bytes - wire_size) {
            if (worker->ipc_metrics_enabled) {
                worker->ipc_metrics.queue_would_block.fetch_add(1, std::memory_order_relaxed);
            }
            return WORKERLET_WOULD_BLOCK;
        }
    }

    uint32_t frame_flags = flags;
    if (upgrade != worker->staged_upgrades.end()) {
        frame_flags |=
            workerlet::protocol::kFlagRequestUpgrade | workerlet::protocol::kFlagRequestEnd;
    }
    {
        workerlet_worker::RequestState state;
        if (upgrade != worker->staged_upgrades.end())
            state.upgrade_channel_id = upgrade->second.channel_id;
        state.ended = (frame_flags & workerlet::protocol::kFlagRequestEnd) != 0;
        const uint64_t hard_timeout_ms =
            worker->request_timeout_ms >
                    std::numeric_limits<uint64_t>::max() - kWorkerTimeoutGraceMs
                ? std::numeric_limits<uint64_t>::max()
                : worker->request_timeout_ms + kWorkerTimeoutGraceMs;
        state.deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(hard_timeout_ms);
        worker->requests.emplace(request_id, state); // allocate before queuing any bytes
    }

    if (worker->inspector_enabled) {
        std::vector<uint8_t> wire;
        try {
            const bool has_upgrade = upgrade != worker->staged_upgrades.end();
            const size_t head_bytes = has_upgrade ? (wire_size - 12) : wire_size;
            wire.reserve(wire_size);
            wire.resize(head_bytes);
            write_request_head_bytes(wire.data(), request_id, frame_flags, payload_size, method,
                                     method_size, url, url_size, headers, header_count);
            if (has_upgrade) {
                workerlet::protocol::encode_upgrade_tail(upgrade->second, &wire);
            }
            const workerlet_result qr = queue_runtime_frame_inspector(
                worker, workerlet::protocol::kRequestHead, request_id, std::move(wire));
            if (qr != WORKERLET_OK) {
                worker->requests.erase(request_id);
                return qr;
            }
        } catch (...) {
            worker->requests.erase(request_id);
            throw;
        }
        forget_canceled_request(worker, request_id);
        if (upgrade != worker->staged_upgrades.end()) {
            worker->announced_channel_id = upgrade->second.channel_id;
            worker->staged_upgrades.erase(upgrade);
        }
        return WORKERLET_OK;
    }

    if (worker->write_offset &&
        (worker->write_offset >= worker->write_buffer.size() / 2 ||
         worker->write_buffer.size() > worker->max_queued_bytes - wire_size)) {
        worker->write_buffer.erase(worker->write_buffer.begin(),
                                   worker->write_buffer.begin() + worker->write_offset);
        worker->write_offset = 0;
    }
    const size_t saved_write_size = worker->write_buffer.size();
    try {
        const bool has_upgrade = upgrade != worker->staged_upgrades.end();
        const size_t head_bytes = has_upgrade ? (wire_size - 12) : wire_size;
        worker->write_buffer.reserve(saved_write_size + wire_size);
        worker->write_buffer.resize(saved_write_size + head_bytes);
        write_request_head_bytes(worker->write_buffer.data() + saved_write_size, request_id,
                                 frame_flags, payload_size, method, method_size, url, url_size,
                                 headers, header_count);
        if (has_upgrade) {
            workerlet::protocol::encode_upgrade_tail(upgrade->second, &worker->write_buffer);
        }
    } catch (...) {
        worker->write_buffer.resize(saved_write_size);
        worker->requests.erase(request_id);
        throw;
    }
    if (worker->ipc_metrics_enabled) {
        worker->ipc_metrics.queued_wire_bytes.fetch_add(wire_size, std::memory_order_relaxed);
        record_queued_high_water(worker, worker->write_buffer.size() - worker->write_offset);
        worker->ipc_metrics.queued_frames.fetch_add(1, std::memory_order_relaxed);
    }
    forget_canceled_request(worker, request_id);
    if (upgrade != worker->staged_upgrades.end()) {
        worker->announced_channel_id = upgrade->second.channel_id;
        worker->staged_upgrades.erase(upgrade);
    }
    return WORKERLET_OK;
}

} // extern "C++"

// begin_request with kFlagRequestEnd: worker marks request_ended
// immediately and skips initial request-direction credit.
workerlet_result workerlet_worker_begin_bodyless_request(workerlet_worker* worker,
                                                         uint64_t request_id, const char* method,
                                                         const char* url,
                                                         const workerlet_header* headers,
                                                         size_t header_count) {
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result {
            // Reuse the validation and frame assembly of begin_request by setting
            // the flag; the shared impl below handles it.
            return begin_request_impl(worker, request_id, method, url, headers, header_count,
                                      workerlet::protocol::kFlagRequestEnd);
        },
        "workerlet_worker_begin_bodyless_request: out of memory",
        "workerlet_worker_begin_bodyless_request: internal error");
}

workerlet_result workerlet_worker_begin_request(workerlet_worker* worker, uint64_t request_id,
                                                const char* method, const char* url,
                                                const workerlet_header* headers,
                                                size_t header_count) {
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result {
            return begin_request_impl(worker, request_id, method, url, headers, header_count, 0);
        },
        "workerlet_worker_begin_request: out of memory",
        "workerlet_worker_begin_request: internal error");
}

workerlet_result workerlet_worker_write_request(workerlet_worker* worker, uint64_t request_id,
                                                const uint8_t* data, size_t size) {
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result {
            if (!worker || request_id == 0 || (size && !data)) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            workerlet_worker::RequestState* state = worker->requests.find_ptr(request_id);
            if (!state || state->ended) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            if (size > state->credit) {
                return WORKERLET_WOULD_BLOCK;
            }
            const workerlet_result result = queue_chunked(worker, workerlet::protocol::kRequestBody,
                                                          request_id, data, size, false, false);
            if (result == WORKERLET_OK) {
                state->credit -= size;
            }
            return result;
        },
        "workerlet_worker_write_request: out of memory",
        "workerlet_worker_write_request: internal error");
}

workerlet_result workerlet_worker_end_request(workerlet_worker* worker, uint64_t request_id) {
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result {
            if (!worker || request_id == 0) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            workerlet_worker::RequestState* state = worker->requests.find_ptr(request_id);
            if (!state || state->ended) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            workerlet::protocol::Frame frame;
            frame.type = workerlet::protocol::kRequestEnd;
            frame.flags = 0;
            frame.request_id = request_id;
            const workerlet_result result = queue_frame(worker, frame);
            if (result == WORKERLET_OK) {
                state->ended = true;
            }
            return result;
        },
        "workerlet_worker_end_request: out of memory",
        "workerlet_worker_end_request: internal error");
}

workerlet_result workerlet_worker_grant_response_credit(workerlet_worker* worker,
                                                        uint64_t request_id, uint32_t credit) {
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result {
            if (!worker || request_id == 0 || credit == 0) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            if (!worker->requests.contains(request_id)) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            workerlet::protocol::Frame frame;
            frame.type = workerlet::protocol::kWindowUpdate;
            frame.flags = 0;
            frame.request_id = request_id;
            workerlet::protocol::append_u32(&frame.payload, credit);
            return queue_frame(worker, frame);
        },
        "workerlet_worker_grant_response_credit: out of memory",
        "workerlet_worker_grant_response_credit: internal error");
}

// Private implementation can throw while queuing cancel frames or updating
// pending_cancel_requests. Keep C++ linkage under MSVC /EHsc until public
// entry points translate exceptions with guard_result.
extern "C++" {
namespace {

workerlet_result cancel_request_impl(workerlet_worker* worker, uint64_t request_id,
                                     bool* withdrawn_locally) {
    if (withdrawn_locally) {
        *withdrawn_locally = false;
    }
    if (!worker || request_id == 0) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    workerlet_worker::RequestState* state = worker->requests.find_ptr(request_id);
    if (!state) {
        return WORKERLET_OK;
    }
    if (worker->inspector_enabled && withdraw_unwritten_request_inspector(worker, request_id)) {
        if (state->upgrade_channel_id != 0 && worker->channel_registry_live) {
            worker->channel_registry.teardown_channel(state->upgrade_channel_id,
                                                      workerlet::protocol::kCancelLocal);
            sync_channel_clock_arm(worker);
        }
        worker->requests.erase(request_id);
        if (withdrawn_locally) {
            *withdrawn_locally = true;
        }
        return WORKERLET_OK;
    }
    workerlet::protocol::Frame frame;
    frame.type = workerlet::protocol::kCancel;
    frame.flags = 0;
    frame.request_id = request_id;
    const uint32_t upgrade_channel_id = state->upgrade_channel_id;
    const auto deadline = state->deadline;
    const auto observed_watchdog = state->observed_watchdog_deadline;
    const workerlet_result result =
        upgrade_channel_id ? workerlet_worker_channel_cancel(worker, upgrade_channel_id,
                                                             WORKERLET_CANCEL_REASON_LOCAL)
                           : queue_frame(worker, frame);
    if (result == WORKERLET_OK) {
        if (worker->module_worker_enabled) {
            workerlet_worker::PendingCancelState pending;
            pending.deadline = deadline;
            pending.observed_watchdog_deadline = observed_watchdog;
            pending.upgrade_channel_id = upgrade_channel_id;
            worker->pending_cancel_requests.emplace(request_id, pending);
            if (upgrade_channel_id != 0) {
                remember_canceled_request(worker, request_id);
            }
        } else {
            remember_canceled_request(worker, request_id);
        }
        worker->requests.erase(request_id);
    }
    return result;
}

} // namespace
} // extern "C++"

workerlet_result workerlet_worker_cancel(workerlet_worker* worker, uint64_t request_id) {
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result { return cancel_request_impl(worker, request_id, nullptr); },
        "workerlet_worker_cancel: out of memory", "workerlet_worker_cancel: internal error");
}

workerlet_result workerlet_worker_request_memory_metrics(workerlet_worker* worker) {
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result {
            if (!worker) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            workerlet::protocol::Frame frame;
            frame.type = workerlet::protocol::kMemoryMetricsRequest;
            frame.flags = 0;
            frame.request_id = 0;
            return queue_frame(worker, frame);
        },
        "workerlet_worker_request_memory_metrics: out of memory",
        "workerlet_worker_request_memory_metrics: internal error");
}

namespace {

workerlet_result write_slice_with_poll(workerlet_worker* worker, const uint8_t* base,
                                       size_t total_size, size_t* offset, bool allow_poll_wait,
                                       bool honor_test_budget,
                                       std::chrono::steady_clock::time_point* eagain_poll_deadline,
                                       size_t* flushed_bytes) {
    while (*offset < total_size) {
        if (honor_test_budget && worker->inspector_test_write_budget_enabled &&
            worker->inspector_test_write_budget == 0) {
            return WORKERLET_WOULD_BLOCK;
        }
        const uint8_t* data = base + *offset;
        size_t size = total_size - *offset;
        if (honor_test_budget && worker->inspector_test_write_budget_enabled &&
            size > worker->inspector_test_write_budget) {
            size = worker->inspector_test_write_budget;
        }
        if (worker->ipc_metrics_enabled) {
            worker->ipc_metrics.socket_write_calls.fetch_add(1, std::memory_order_relaxed);
        }
        const ssize_t written = write_socket(worker->fd, data, size);
        if (written > 0) {
            if (honor_test_budget && worker->inspector_test_write_budget_enabled) {
                worker->inspector_test_write_budget -= static_cast<size_t>(written);
            }
            if (worker->ipc_metrics_enabled) {
                worker->ipc_metrics.socket_write_bytes.fetch_add(static_cast<uint64_t>(written),
                                                                 std::memory_order_relaxed);
            }
            if (flushed_bytes) {
                *flushed_bytes += static_cast<size_t>(written);
            }
            *offset += static_cast<size_t>(written);
            continue;
        }
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (worker->ipc_metrics_enabled) {
                worker->ipc_metrics.socket_write_eagain.fetch_add(1, std::memory_order_relaxed);
            }
            if (!allow_poll_wait) {
                return WORKERLET_WOULD_BLOCK;
            }
            // A bundle larger than the socket send buffer blocks the first
            // flush: the peer drains asynchronously, so retry on writability
            // for a bounded total window on both POSIX and Windows instead of
            // failing spawn outright.
            static constexpr int kFlushPollTotalTimeoutMs = 5000;
            if (*eagain_poll_deadline == std::chrono::steady_clock::time_point{}) {
                *eagain_poll_deadline = std::chrono::steady_clock::now() +
                                        std::chrono::milliseconds(kFlushPollTotalTimeoutMs);
            }
            bool writable_ready = false;
            for (;;) {
                const auto remaining_ms =
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        *eagain_poll_deadline - std::chrono::steady_clock::now())
                        .count();
                if (remaining_ms <= 0) {
                    break;
                }
                workerlet_pollfd writable = {};
                writable.fd = worker->fd;
                writable.events = POLLOUT;
                int poll_result;
                do {
                    poll_result = workerlet::win32::workerlet_poll(&writable, 1,
                                                                   static_cast<int>(remaining_ms));
                } while (poll_result < 0 && errno == EINTR);
                if (poll_result <= 0) {
                    break;
                }
                // POLLOUT lets the write loop retry; POLLERR/POLLHUP also fall
                // through to write_socket() so it observes EPIPE/ECONNRESET
                // and transitions to WORKERLET_CLOSED.
                if (writable.revents & (POLLOUT | POLLERR | POLLHUP)) {
                    writable_ready = true;
                    break;
                }
            }
            if (!writable_ready) {
                return WORKERLET_WOULD_BLOCK;
            }
            continue;
        }
        close_worker_transport(worker, false);
        return WORKERLET_CLOSED;
    }
    return WORKERLET_OK;
}

// Called only after all earlier runtime frames have drained.
workerlet_result refill_startup_queue(workerlet_worker* worker) {
    while (!worker->startup_artifacts.empty()) {
        const auto& artifact = worker->startup_artifacts.front();
        const size_t offset = worker->startup_offset;
        const size_t count =
            std::min<size_t>(workerlet::protocol::kMaxPayloadSize, artifact.bytes.size() - offset);
        const size_t queued = worker->inspector_enabled
                                  ? inspector_runtime_queued_bytes(worker)
                                  : worker->write_buffer.size() - worker->write_offset;
        if (queued + count + workerlet::protocol::kHeaderSize > worker->max_queued_bytes) {
            break;
        }
        workerlet::protocol::Frame frame;
        frame.type = artifact.type;
        frame.request_id = 0;
        frame.flags = offset == 0 ? artifact.flags | workerlet::protocol::kFlagStart : 0;
        const bool last = offset + count == artifact.bytes.size();
        if (last) {
            frame.flags |= workerlet::protocol::kFlagEnd;
        }
        frame.payload.assign(artifact.bytes.begin() + offset,
                             artifact.bytes.begin() + offset + count);
        const workerlet_result result = queue_frame(worker, frame);
        if (result != WORKERLET_OK) {
            return result;
        }
        worker->startup_offset += count;
        if (last) {
            worker->startup_artifacts.pop_front();
            worker->startup_offset = 0;
        }
    }
    if (worker->startup_artifacts.empty()) {
        worker->startup_bytes = 0;
    }
    return WORKERLET_OK;
}

workerlet_result flush_worker_outbound(workerlet_worker* worker, bool allow_poll_wait,
                                       size_t* flushed_bytes = nullptr) {
    if (flushed_bytes) {
        *flushed_bytes = 0;
    }
    if (!worker || worker->closed) {
        return WORKERLET_CLOSED;
    }
    const auto clock_result = advance_channel_clock(worker);
    if (clock_result != WORKERLET_OK)
        return clock_result;
    if (worker->ipc_metrics_enabled) {
        worker->ipc_metrics.flush_calls.fetch_add(1, std::memory_order_relaxed);
    }
    // Total EAGAIN retry window for this flush call: once the first
    // WOULD_BLOCK appears, all subsequent EAGAIN waits share one deadline
    // instead of resetting a fresh per-poll timeout each time.
    std::chrono::steady_clock::time_point eagain_poll_deadline{};
    if (worker->inspector_enabled) {
        for (;;) {
            if (!worker->has_current_wire_frame) {
                if (!worker->inspector_control_lane.empty()) {
                    worker->current_wire_frame = std::move(worker->inspector_control_lane.front());
                    worker->inspector_control_lane.pop_front();
                    if (!worker->current_wire_frame.reserved_shutdown_prepare) {
                        worker->inspector_control_bytes -= worker->current_wire_frame.wire.size();
                    }
                    worker->has_current_wire_frame = true;
                    worker->current_wire_offset = 0;
                } else {
                    if (worker->runtime_lane.empty() && !worker->startup_artifacts.empty()) {
                        const workerlet_result result = refill_startup_queue(worker);
                        if (result != WORKERLET_OK) {
                            return result;
                        }
                    }
                    const bool has_l1 = !worker->runtime_lane.empty();
                    const bool has_l2 =
                        !worker->client_shutting_down && !worker->inspector_payload_lane.empty();
                    if (!has_l1 && !has_l2) {
                        return WORKERLET_OK;
                    }
                    const bool pick_l2 = has_l2 && (!has_l1 || !worker->last_picked_lane2);
                    if (pick_l2) {
                        worker->current_wire_frame =
                            std::move(worker->inspector_payload_lane.front());
                        worker->inspector_payload_lane.pop_front();
                        worker->inspector_payload_bytes -= worker->current_wire_frame.wire.size();
                        worker->last_picked_lane2 = true;
                    } else {
                        worker->current_wire_frame = std::move(worker->runtime_lane.front());
                        worker->runtime_lane.pop_front();
                        worker->runtime_lane_bytes -= worker->current_wire_frame.wire.size();
                        worker->last_picked_lane2 = false;
                    }
                    worker->has_current_wire_frame = true;
                    worker->current_wire_offset = 0;
                }
            }
            const workerlet_result wr = write_slice_with_poll(
                worker, worker->current_wire_frame.wire.data(),
                worker->current_wire_frame.wire.size(), &worker->current_wire_offset,
                allow_poll_wait, true, &eagain_poll_deadline, flushed_bytes);
            if (wr != WORKERLET_OK) {
                return wr;
            }
            worker->has_current_wire_frame = false;
            worker->current_wire_frame = workerlet_worker::OutboundFrame{};
            worker->current_wire_offset = 0;
        }
    }
    for (;;) {
        const workerlet_result wr = write_slice_with_poll(
            worker, worker->write_buffer.data(), worker->write_buffer.size(), &worker->write_offset,
            allow_poll_wait, false, &eagain_poll_deadline, flushed_bytes);
        if (wr != WORKERLET_OK) {
            return wr;
        }
        worker->write_buffer.clear();
        worker->write_offset = 0;
        if (worker->startup_artifacts.empty()) {
            break;
        }
        const workerlet_result result = refill_startup_queue(worker);
        if (result != WORKERLET_OK) {
            return result;
        }
    }
    const size_t shrink_threshold = worker->protocol_ready ? (128u * 1024u) : (16u * 1024u);
    if (worker->write_buffer.capacity() > shrink_threshold) {
        std::vector<uint8_t> compact(0);
        if (worker->protocol_ready) {
            compact.reserve(16u * 1024u);
        }
        worker->write_buffer.swap(compact);
    }
    return WORKERLET_OK;
}

} // namespace

workerlet_result workerlet_worker_flush(workerlet_worker* worker) {
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result { return flush_worker_outbound(worker, true); },
        "workerlet_worker_flush: out of memory", "workerlet_worker_flush: internal error");
}

workerlet_result workerlet_worker_next_event(workerlet_worker* worker, workerlet_event* event) {
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result {
            if (!worker || !event || event->struct_size < sizeof(workerlet_event)) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            const auto clock_result = advance_channel_clock(worker);
            if (clock_result != WORKERLET_OK)
                return clock_result;
            if (worker->ipc_metrics_enabled) {
                worker->ipc_metrics.next_event_calls.fetch_add(1, std::memory_order_relaxed);
            }
            // §13.2: the hard timeout killed the worker with requests inflight;
            // deliver the remaining terminal reasons before reporting the closed
            // channel. The construction mirrors the timeout branch (all fields
            // deterministic).
            if (worker->closed && !worker->pending_timeouts.empty()) {
                event->type = WORKERLET_EVENT_REQUEST_TIMEOUT;
                event->request_id = worker->pending_timeouts.front();
                worker->pending_timeouts.erase(worker->pending_timeouts.begin());
                event->flags = workerlet::protocol::kErrorFlagTimeout;
                event->status = 0;
                event->credit = 0;
                event->payload.data = NULL;
                event->payload.size = 0;
                return WORKERLET_OK;
            }
            for (;;) {
                // The hard-timeout path closes the descriptor and marks the
                // worker closed; once the terminal reasons have drained there is
                // nothing left to read. Reading a closed descriptor is UB on
                // Windows (_get_osfhandle indexes the CRT table), so report the
                // closed channel instead.
                if (worker->closed) {
                    return WORKERLET_CLOSED;
                }
                workerlet::protocol::Frame frame;
                const uint8_t* payload_data = NULL;
                size_t payload_size = 0;
                workerlet::protocol::ParseResult parse_result =
                    worker->parser.next_view(&frame, &payload_data, &payload_size);
                if (parse_result == workerlet::protocol::kParseError) {
                    return WORKERLET_PROTOCOL_ERROR;
                }
                if (parse_result == workerlet::protocol::kParseNeedMore) {
                    for (;;) {
                        size_t avail = 0;
                        uint8_t* dst = worker->parser.prepare_write(
                            worker->parser.recommended_read_size(), &avail);
                        if (!dst || avail == 0) {
                            return WORKERLET_PROTOCOL_ERROR;
                        }
                        if (worker->ipc_metrics_enabled) {
                            worker->ipc_metrics.socket_read_calls.fetch_add(
                                1, std::memory_order_relaxed);
                        }
                        const ssize_t read_size =
#if defined(_WIN32)
                            workerlet::win32::read_fd(worker->fd, dst, avail);
#else
                            read(worker->fd, dst, avail);
#endif
                        if (read_size > 0) {
                            if (worker->ipc_metrics_enabled) {
                                worker->ipc_metrics.socket_read_bytes.fetch_add(
                                    static_cast<uint64_t>(read_size), std::memory_order_relaxed);
                            }
                            worker->parser.commit_write(static_cast<size_t>(read_size));
                            break;
                        }
                        if (read_size == 0) {
                            close_worker_transport(worker, true);
                            // §13.1: every event construction must leave the unused
                            // fields at a deterministic value. next_event writes
                            // only what an event needs, so a reuser of one
                            // workerlet_event would otherwise see a previous event's
                            // flags/status/credit on EXIT (REQUEST_TIMEOUT zeroes
                            // all three; EXIT must match).
                            event->type = WORKERLET_EVENT_EXIT;
                            event->request_id = 0;
                            event->flags = 0;
                            event->status = 0;
                            event->credit = 0;
                            event->payload.data = NULL;
                            event->payload.size = 0;
                            return WORKERLET_OK;
                        }
                        if (errno == EINTR) {
                            continue;
                        }
                        if (errno == EAGAIN || errno == EWOULDBLOCK) {
                            if (worker->ipc_metrics_enabled) {
                                worker->ipc_metrics.socket_read_eagain.fetch_add(
                                    1, std::memory_order_relaxed);
                            }
                            if ((!worker->requests.empty() ||
                                 !worker->pending_cancel_requests.empty()) &&
                                !worker->inspector_paused) {
                                const std::chrono::steady_clock::time_point now =
                                    std::chrono::steady_clock::now();
                                uint64_t timed_out_id = 0;
                                bool has_timeout = false;
                                const auto check_watchdog =
                                    [&](uint64_t req_id,
                                        std::chrono::steady_clock::time_point deadline,
                                        std::chrono::steady_clock::time_point* observed) {
                                        const auto soft_deadline =
                                            deadline -
                                            std::chrono::milliseconds(kWorkerTimeoutGraceMs);
                                        if (now >= soft_deadline &&
                                            *observed == std::chrono::steady_clock::time_point{}) {
                                            *observed = now < deadline
                                                            ? deadline
                                                            : now + std::chrono::milliseconds(
                                                                        kWorkerTimeoutGraceMs);
                                        }
                                        if (*observed != std::chrono::steady_clock::time_point{} &&
                                            now >= *observed) {
                                            if (!has_timeout || req_id < timed_out_id) {
                                                timed_out_id = req_id;
                                                has_timeout = true;
                                            }
                                        }
                                    };
                                for (workerlet_worker::FlatRequestMap::Entry& slot :
                                     worker->requests.raw_slots()) {
                                    if (!slot.occupied) {
                                        continue;
                                    }
                                    check_watchdog(slot.first, slot.second.deadline,
                                                   &slot.second.observed_watchdog_deadline);
                                }
                                for (workerlet_worker::FlatPendingCancelMap::Entry& slot :
                                     worker->pending_cancel_requests.raw_slots()) {
                                    if (!slot.occupied) {
                                        continue;
                                    }
                                    check_watchdog(slot.first, slot.second.deadline,
                                                   &slot.second.observed_watchdog_deadline);
                                }
                                if (has_timeout) {
                                    terminate_process(
#if defined(_WIN32)
                                        worker->process);
#else
                                        worker->pid);
#endif
                                    // §13.2: every request still inflight is gone
                                    // with the killed worker and must receive a
                                    // terminal reason. The lowest timed-out id is
                                    // reported first; the rest drain in ascending id order.
                                    worker->pending_timeouts.clear();
                                    for (const workerlet_worker::FlatRequestMap::Entry& slot :
                                         worker->requests.raw_slots()) {
                                        if (slot.occupied && slot.first != timed_out_id) {
                                            worker->pending_timeouts.push_back(slot.first);
                                        }
                                    }
                                    for (const workerlet_worker::FlatPendingCancelMap::Entry& slot :
                                         worker->pending_cancel_requests.raw_slots()) {
                                        if (slot.occupied && slot.first != timed_out_id) {
                                            worker->pending_timeouts.push_back(slot.first);
                                        }
                                    }
                                    std::sort(worker->pending_timeouts.begin(),
                                              worker->pending_timeouts.end());
                                    close_worker_transport(worker, false);
                                    event->type = WORKERLET_EVENT_REQUEST_TIMEOUT;
                                    event->request_id = timed_out_id;
                                    event->flags = workerlet::protocol::kErrorFlagTimeout;
                                    event->status = 0;
                                    event->credit = 0;
                                    event->payload.data = NULL;
                                    event->payload.size = 0;
                                    return WORKERLET_OK;
                                }
                            }
                            return WORKERLET_WOULD_BLOCK;
                        }
                        close_worker_transport(worker, false);
                        return WORKERLET_CLOSED;
                    }
                    parse_result = worker->parser.next_view(&frame, &payload_data, &payload_size);
                }
                if (parse_result == workerlet::protocol::kParseNeedMore) {
                    return WORKERLET_WOULD_BLOCK;
                }
                if (parse_result == workerlet::protocol::kParseError) {
                    return WORKERLET_PROTOCOL_ERROR;
                }
                if (worker->ipc_metrics_enabled) {
                    worker->ipc_metrics.parsed_frames.fetch_add(1, std::memory_order_relaxed);
                }
                if (frame.request_id != 0) {
                    if (workerlet_worker::PendingCancelState* pending =
                            worker->pending_cancel_requests.find_ptr(frame.request_id)) {
                        if (pending->upgrade_channel_id == 0) {
                            if (frame.type == workerlet::protocol::kWindowUpdate ||
                                frame.type == workerlet::protocol::kResponseHead ||
                                frame.type == workerlet::protocol::kResponseBody) {
                                continue;
                            }
                            if (frame.type == workerlet::protocol::kResponseEnd ||
                                frame.type == workerlet::protocol::kError) {
                                worker->pending_cancel_requests.erase(frame.request_id);
                                forget_canceled_request(worker, frame.request_id);
                                // Fall through to map_frame_to_event to surface deterministic HTTP
                                // terminal.
                            }
                        } else {
                            // Path B2 canceled upgrade handshake: let crossing 101 ResponseHead
                            // reach map_frame_to_event so ChannelRegistry validates and suppresses
                            // it; surface deterministic non-101 terminal (e.g. Worker timeout
                            // kError) and retire pending_cancel_requests.
                            if (frame.type == workerlet::protocol::kResponseEnd ||
                                frame.type == workerlet::protocol::kError) {
                                worker->pending_cancel_requests.erase(frame.request_id);
                                forget_canceled_request(worker, frame.request_id);
                            } else if (frame.type == workerlet::protocol::kWindowUpdate ||
                                       frame.type == workerlet::protocol::kResponseBody ||
                                       (frame.type == workerlet::protocol::kResponseHead &&
                                        (frame.flags & workerlet::protocol::kFlagResponseUpgrade) ==
                                            0)) {
                                continue;
                            }
                        }
                    } else if (!worker->canceled_requests.empty() &&
                               is_canceled_request_frame(frame) &&
                               worker->canceled_requests.find(frame.request_id) !=
                                   worker->canceled_requests.end()) {
                        const bool is_upgrade_101 =
                            frame.type == workerlet::protocol::kResponseHead &&
                            (frame.flags & workerlet::protocol::kFlagResponseUpgrade) != 0;
                        if (!is_upgrade_101) {
                            if (frame.type == workerlet::protocol::kResponseEnd ||
                                frame.type == workerlet::protocol::kError) {
                                forget_canceled_request(worker, frame.request_id);
                            }
                            continue;
                        }
                    }
                }
                const auto mapped =
                    map_frame_to_event(worker, frame, payload_data, payload_size, event);
                if (mapped == WORKERLET_OK && event->type == WORKERLET_EVENT_NONE)
                    continue;
                return mapped;
            }
        },
        "workerlet_worker_next_event: out of memory",
        "workerlet_worker_next_event: internal error");
}

workerlet_result workerlet_worker_shutdown(workerlet_worker* worker) {
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result {
            workerlet::protocol::Frame frame;
            frame.type = workerlet::protocol::kShutdown;
            frame.flags = 0;
            frame.request_id = 0;
            return queue_frame(worker, frame);
        },
        "workerlet_worker_shutdown: out of memory", "workerlet_worker_shutdown: internal error");
}

workerlet_result workerlet_worker_terminate(workerlet_worker* worker) {
#if defined(_WIN32)
    if (!worker || worker->process == NULL) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    return terminate_process(worker->process) ? WORKERLET_OK : WORKERLET_SYSTEM_ERROR;
#else
    if (!worker || worker->pid <= 0) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    return kill(worker->pid, SIGKILL) == 0 ? WORKERLET_OK : WORKERLET_SYSTEM_ERROR;
#endif
}

workerlet_result workerlet_response_header_count(const workerlet_event* event, size_t* out_count) {
    if (!out_count) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    size_t count = 0;
    if (!decode_header_at(event, 0, &count, NULL)) {
        return WORKERLET_PROTOCOL_ERROR;
    }
    *out_count = count;
    return WORKERLET_OK;
}

workerlet_result workerlet_response_header_at(const workerlet_event* event, size_t index,
                                              workerlet_header* out_header) {
    if (!out_header) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    std::memset(out_header, 0, sizeof(*out_header));
    return decode_header_at(event, index, NULL, out_header) ? WORKERLET_OK
                                                            : WORKERLET_PROTOCOL_ERROR;
}

workerlet_result workerlet_response_status_text(const workerlet_event* event,
                                                workerlet_bytes* out_status_text) {
    if (!out_status_text) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    out_status_text->data = NULL;
    out_status_text->size = 0;
    if (!event || event->type != WORKERLET_EVENT_RESPONSE_HEAD || !event->payload.data ||
        event->payload.size < sizeof(uint16_t) * 2) {
        return WORKERLET_PROTOCOL_ERROR;
    }
    const uint8_t* cursor = event->payload.data;
    const uint8_t* end = cursor + event->payload.size;
    uint16_t size = 0;
    if (!workerlet::protocol::read_u16(&cursor, end, &size) ||
        static_cast<size_t>(end - cursor) < size) {
        return WORKERLET_PROTOCOL_ERROR;
    }
    out_status_text->data = size == 0 ? NULL : cursor;
    out_status_text->size = size;
    return WORKERLET_OK;
}

workerlet_result workerlet_tail_lifecycle_decode(const workerlet_event* event,
                                                 workerlet_tail_lifecycle* out,
                                                 uint32_t caller_size) {
    if (!event || !out || event->struct_size != sizeof(*event) ||
        event->type != WORKERLET_EVENT_TAIL_LIFECYCLE ||
        (event->payload.size != 0 && event->payload.data == nullptr)) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    if (caller_size < offsetof(workerlet_tail_lifecycle, event_kind) + sizeof(uint32_t)) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    workerlet::protocol::TailLifecyclePayload decoded_wire;
    std::string error;
    if (!workerlet::protocol::decode_tail_lifecycle(event->payload.data, event->payload.size,
                                                    &decoded_wire, &error)) {
        return WORKERLET_PROTOCOL_ERROR;
    }
    workerlet_tail_lifecycle view = {};
    view.struct_size = caller_size;
    view.version = WORKERLET_TAIL_LIFECYCLE_VERSION;
    view.event_kind = decoded_wire.event_kind;
    view.active_tails_total = decoded_wire.active_tails_total;
    view.settled_count = decoded_wire.settled_count;
    view.rejected_count = decoded_wire.rejected_count;
    const size_t copy_size = caller_size < sizeof(view) ? caller_size : sizeof(view);
    std::memcpy(out, &view, copy_size);
    return WORKERLET_OK;
}

} // extern "C"

namespace workerlet {

workerlet_result spawn_with_memory_budget(const workerlet_worker_config* config,
                                          const workerlet_protocol_options* options,
                                          uint64_t memory_bytes, workerlet_worker** out_worker) {
    if (out_worker) {
        *out_worker = nullptr;
    }
    // Every option field is validated BEFORE any process, socketpair,
    // cgroup, or handle is created: a rejected spawn leaves nothing
    // behind (design §2.2, plan T01/T02).
    ResolvedProtocol resolved;
    const workerlet_result validation = workerlet::abi::guard_result(
        [&]() -> workerlet_result { return resolve_protocol_options(options, &resolved); },
        "workerlet_worker_spawn_ex: out of memory", "workerlet_worker_spawn_ex: internal error");
    if (validation != WORKERLET_OK) {
        return validation;
    }
    resolved.memory_budget = memory_bytes;
    return spawn_worker_internal(config, resolved, out_worker);
}

workerlet_result cancel_request_with_disposition(workerlet_worker* worker, uint64_t request_id,
                                                 bool* withdrawn_locally) {
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result {
            return cancel_request_impl(worker, request_id, withdrawn_locally);
        },
        "cancel_request_with_disposition: out of memory",
        "cancel_request_with_disposition: internal error");
}
bool client_channel_snapshot(const workerlet_worker* worker, uint32_t id, ChannelEntry* out) {
    return worker && worker->channel_registry_live && worker->channel_registry.find(id, out);
}
bool client_channel_limits(const workerlet_worker* worker, protocol::ChannelLimits* out) {
    if (!worker || !out)
        return false;
    *out = worker->protocol_limits;
    return true;
}
bool client_pending_dial(const workerlet_worker* worker, uint64_t id, ChannelEntry* entry,
                         bool* cancelled, bool* unresolved) {
    return worker && worker->channel_registry_live &&
           worker->channel_registry.pending_dial(id, entry, cancelled, unresolved);
}
bool client_egress_snapshot(const workerlet_worker* worker, EgressPolicy* out) {
    if (!worker || !out)
        return false;
    *out = worker->user_egress_snapshot;
    return true;
}
bool client_dial_must_reject(const workerlet_worker* worker, uint64_t id, uint32_t* reason) {
    return worker && worker->channel_registry_live &&
           worker->channel_registry.dial_must_reject(id, reason);
}
workerlet_result client_flush_nonblocking(workerlet_worker* worker, size_t* flushed_bytes) {
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result { return flush_worker_outbound(worker, false, flushed_bytes); },
        "client_flush_nonblocking: out of memory", "client_flush_nonblocking: internal error");
}

namespace inspector {

workerlet_result spawn_worker_with_inspector(const workerlet_worker_config* config,
                                             const workerlet_protocol_options* options,
                                             const LaunchConfig& launch_config,
                                             uint64_t memory_bytes, workerlet_worker** out_worker) {
    if (out_worker) {
        *out_worker = nullptr;
    }
    ResolvedProtocol resolved;
    const workerlet_result validation = resolve_protocol_options(options, &resolved);
    if (validation != WORKERLET_OK) {
        return validation;
    }
    resolved.memory_budget = memory_bytes;
    if (!launch_config.enabled) {
        return spawn_worker_internal(config, resolved, out_worker);
    }
    std::vector<uint8_t> config_payload;
    if (!workerlet::protocol::encode_inspector_config(launch_config.wire_config, &config_payload)) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    resolved.capabilities |= workerlet::protocol::kCapInspector;
    workerlet_worker* worker = nullptr;
    const workerlet_result spawned = spawn_worker_internal(config, resolved, &worker);
    if (spawned != WORKERLET_OK) {
        return spawned;
    }
    workerlet::protocol::Frame cfg_frame;
    cfg_frame.type = workerlet::protocol::kInspectorConfig;
    cfg_frame.flags = 0;
    cfg_frame.request_id = 0;
    cfg_frame.payload = std::move(config_payload);
    const workerlet_result cfg_res = queue_frame(worker, cfg_frame);
    if (cfg_res != WORKERLET_OK) {
        workerlet_worker_destroy(worker);
        return cfg_res;
    }
    *out_worker = worker;
    return WORKERLET_OK;
}

workerlet_result adopt_socket_for_test(int fd, uint32_t capabilities, uint32_t max_queued_bytes,
                                       bool protocol_ready, workerlet_worker** out_worker,
                                       uint32_t request_timeout_ms) {
    if (!out_worker || fd < 0) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    *out_worker = nullptr;
    if ((capabilities & ~workerlet::protocol::kCapabilitiesKnownMask) != 0 ||
        !workerlet::protocol::capabilities_satisfy_closure(capabilities)) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    workerlet_worker* worker = new (std::nothrow) workerlet_worker();
    if (!worker) {
        return WORKERLET_OUT_OF_MEMORY;
    }
    worker->fd = fd;
#if defined(_WIN32)
    worker->process = NULL;
#else
    worker->pid = 0;
#endif
    worker->closed = false;
    worker->bundle_loaded = protocol_ready;
    worker->request_timeout_ms = request_timeout_ms ? request_timeout_ms : 30000;
    worker->max_inflight_requests = 4096;
    worker->max_header_bytes = 64u * 1024u;
    worker->max_queued_bytes = max_queued_bytes ? max_queued_bytes : (16u * 1024u * 1024u);
    worker->write_offset = 0;
    worker->ipc_metrics_enabled = false;
    worker->protocol_capabilities = capabilities | workerlet::protocol::kCapInspector;
    worker->worker_capabilities = worker->protocol_capabilities;
    worker->inspector_enabled = true;
    worker->module_worker_enabled =
        (worker->protocol_capabilities & workerlet::protocol::kCapModuleWorker) != 0;
    if ((worker->protocol_capabilities & workerlet::protocol::kCapDuplexChannel) != 0) {
        workerlet::ChannelRegistry::Options opts;
        opts.allow_tail_task_owner = worker->module_worker_enabled;
        worker->channel_registry = workerlet::ChannelRegistry(opts);
        worker->channel_registry_live = true;
        if (protocol_ready) {
            workerlet::protocol::Frame hello_f;
            hello_f.version = workerlet::protocol::kVersion;
            hello_f.type = workerlet::protocol::kHello;
            workerlet::protocol::append_u32(&hello_f.payload, worker->protocol_capabilities);
            workerlet::protocol::append_u32(&hello_f.payload, 0u);
            (void)worker->channel_registry.apply(workerlet::ChannelSide::Host, hello_f);

            workerlet::protocol::Frame ready_f;
            ready_f.version = workerlet::protocol::kVersion;
            ready_f.type = workerlet::protocol::kReady;
            workerlet::protocol::append_u32(&ready_f.payload, worker->worker_capabilities);
            workerlet::protocol::append_u32(&ready_f.payload, 0u);
            (void)worker->channel_registry.apply(workerlet::ChannelSide::Worker, ready_f);
        }
    }
    worker->inspector_ready = protocol_ready;
    worker->inspector_confirmed_capabilities = worker->protocol_capabilities;
    worker->protocol_ready = protocol_ready;
    *out_worker = worker;
    return WORKERLET_OK;
}

bool is_inspector_enabled(const workerlet_worker* worker) {
    return worker && worker->inspector_enabled;
}

bool is_inspector_ready(const workerlet_worker* worker) {
    return worker && worker->inspector_ready;
}

bool has_outbound_pending(const workerlet_worker* worker) {
    if (!worker || worker->closed) {
        return false;
    }
    if (!worker->startup_artifacts.empty()) {
        return true;
    }
    if (worker->inspector_enabled) {
        return worker->has_current_wire_frame || !worker->inspector_control_lane.empty() ||
               !worker->runtime_lane.empty() ||
               (!worker->client_shutting_down && !worker->inspector_payload_lane.empty());
    }
    return worker->write_offset < worker->write_buffer.size();
}

uint64_t inspector_rx_sequence(const workerlet_worker* worker) {
    return worker ? worker->inspector_rx_frames : 0;
}

bool get_runtime_window_stats(const workerlet_worker* worker, RuntimeWindowStats* out) {
    if (!worker || !out) {
        return false;
    }
    out->tx_bytes_total = worker->runtime_tx_bytes_total;
    out->tx_frames_total = worker->runtime_tx_frames_total;
    out->acked_bytes = worker->runtime_acked_bytes;
    out->acked_frames = worker->runtime_acked_frames;
    out->inspector_paused = worker->inspector_paused;
    out->shutting_down = worker->client_shutting_down;
    out->inspector_ready = worker->inspector_ready;
    out->protocol_ready = worker->protocol_ready;
    return true;
}

void set_event_callback(workerlet_worker* worker, EventCallback cb) {
    if (worker) {
        worker->inspector_event_callback = std::move(cb);
    }
}

workerlet_result send_control(workerlet_worker* worker, uint64_t target_id,
                              const protocol::InspectorControlPayload& payload) {
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result {
            if (!worker || !worker->inspector_enabled) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            if (worker->closed) {
                return WORKERLET_CLOSED;
            }
            if (payload.op == protocol::kInspectorOpShutdownPrepare) {
                return prepare_worker_shutdown(worker);
            }
            if (payload.op != protocol::kInspectorOpClientConnected &&
                payload.op != protocol::kInspectorOpClientDisconnected &&
                payload.op != protocol::kInspectorOpPauseInterrupt &&
                payload.op != protocol::kInspectorOpTerminateInterrupt) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            if (worker->client_shutting_down &&
                payload.op != protocol::kInspectorOpClientDisconnected) {
                return WORKERLET_CLOSED;
            }
            workerlet::protocol::Frame frame;
            frame.type = workerlet::protocol::kInspectorControl;
            frame.flags = 0;
            frame.request_id = target_id;
            if (!workerlet::protocol::encode_inspector_control(payload, &frame.payload)) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            std::vector<uint8_t> wire;
            if (!workerlet::protocol::encode(frame, &wire)) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            if (wire.size() > kInspectorControlQuotaBytes ||
                worker->inspector_control_bytes > kInspectorControlQuotaBytes - wire.size()) {
                return WORKERLET_WOULD_BLOCK;
            }
            workerlet_worker::OutboundFrame outbound;
            outbound.type = workerlet::protocol::kInspectorControl;
            outbound.request_id = target_id;
            const size_t wire_size = wire.size();
            outbound.wire = std::move(wire);
            worker->inspector_control_lane.push_back(std::move(outbound));
            worker->inspector_control_bytes += wire_size;
            return WORKERLET_OK;
        },
        "inspector::send_control: out of memory", "inspector::send_control: internal error");
}

workerlet_result send_message(workerlet_worker* worker, uint64_t target_id, uint32_t conn_seq,
                              const uint8_t* utf8_data, size_t utf8_len) {
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result {
            if (!worker || !worker->inspector_enabled || conn_seq == 0 || !utf8_data ||
                utf8_len == 0) {
                return WORKERLET_INVALID_ARGUMENT;
            }
            if (worker->closed || worker->client_shutting_down) {
                return WORKERLET_CLOSED;
            }
            const size_t max_slice = workerlet::protocol::kInspectorMaxMessageSliceBytes;
            const size_t frag_count = (utf8_len + max_slice - 1u) / max_slice;
            const size_t total_wire_bytes =
                utf8_len + frag_count * (workerlet::protocol::kHeaderSize + sizeof(uint32_t));
            if (total_wire_bytes > kInspectorPayloadQuotaBytes ||
                worker->inspector_payload_bytes > kInspectorPayloadQuotaBytes - total_wire_bytes) {
                return WORKERLET_WOULD_BLOCK;
            }
            std::vector<workerlet_worker::OutboundFrame> frags;
            frags.reserve(frag_count);
            size_t offset = 0;
            while (offset < utf8_len) {
                const size_t slice_len = std::min(utf8_len - offset, max_slice);
                workerlet::protocol::Frame frame;
                frame.type = workerlet::protocol::kInspectorMessage;
                frame.request_id = target_id;
                frame.flags = 0;
                if (offset == 0) {
                    frame.flags |= workerlet::protocol::kFlagStart;
                }
                if (offset + slice_len == utf8_len) {
                    frame.flags |= workerlet::protocol::kFlagEnd;
                }
                if (!workerlet::protocol::encode_inspector_message(conn_seq, utf8_data + offset,
                                                                   slice_len, &frame.payload)) {
                    return WORKERLET_INVALID_ARGUMENT;
                }
                std::vector<uint8_t> wire;
                if (!workerlet::protocol::encode(frame, &wire)) {
                    return WORKERLET_INVALID_ARGUMENT;
                }
                workerlet_worker::OutboundFrame outbound;
                outbound.type = workerlet::protocol::kInspectorMessage;
                outbound.request_id = target_id;
                outbound.conn_seq = conn_seq;
                outbound.wire = std::move(wire);
                frags.push_back(std::move(outbound));
                offset += slice_len;
            }
            for (auto& frag : frags) {
                const size_t sz = frag.wire.size();
                worker->inspector_payload_lane.push_back(std::move(frag));
                worker->inspector_payload_bytes += sz;
            }
            return WORKERLET_OK;
        },
        "inspector::send_message: out of memory", "inspector::send_message: internal error");
}

workerlet_result prepare_worker_shutdown(workerlet_worker* worker) {
    return workerlet::abi::guard_result(
        [&]() -> workerlet_result {
            if (!worker || !worker->inspector_enabled || worker->closed) {
                return WORKERLET_OK;
            }
            if (worker->client_shutting_down) {
                return WORKERLET_OK;
            }
            // 1. Preserve any physical frame with current_wire_offset >= 1. If offset == 0 and
            //    current_wire_frame is an unwritten kRequestHead, withdraw the entire request.
            //    If offset == 0 and current_wire_frame is a Lane 2 kInspectorMessage, drop it.
            if (worker->has_current_wire_frame && worker->current_wire_offset == 0) {
                if (worker->current_wire_frame.type == workerlet::protocol::kRequestHead &&
                    worker->current_wire_frame.request_id != 0) {
                    const uint64_t rid = worker->current_wire_frame.request_id;
                    withdraw_unwritten_request_inspector(worker, rid);
                    worker->requests.erase(rid);
                } else if (worker->current_wire_frame.type ==
                           workerlet::protocol::kInspectorMessage) {
                    worker->has_current_wire_frame = false;
                    worker->current_wire_frame = workerlet_worker::OutboundFrame{};
                    worker->current_wire_offset = 0;
                }
            }
            // 2. Withdraw every queued kRequestHead still sitting at 0 written bytes in Lane 1.
            std::vector<uint64_t> unwritten_requests;
            for (const auto& f : worker->runtime_lane) {
                if (f.type == workerlet::protocol::kRequestHead && f.request_id != 0) {
                    unwritten_requests.push_back(f.request_id);
                }
            }
            for (const uint64_t rid : unwritten_requests) {
                withdraw_unwritten_request_inspector(worker, rid);
                worker->requests.erase(rid);
            }
            // 3. Freeze and clear Lane 2 (inspector payload lane).
            worker->inspector_payload_lane.clear();
            worker->inspector_payload_bytes = 0;
            // 4. Lift the inspector_paused gate for accepted terminal frames while preserving
            //    the 8 MiB / 1,024-frame inflight window.
            worker->client_shutting_down = true;
            // 5. Queue the single 25-byte op = 5 (kShutdownPrepare) frame into Lane 0's dedicated
            //    64-byte slot (guaranteed never blocked by the regular 64 KiB Lane 0 quota).
            if (!worker->shutdown_prepare_sent) {
                workerlet::protocol::InspectorControlPayload prep;
                prep.op = workerlet::protocol::kInspectorOpShutdownPrepare;
                workerlet::protocol::Frame frame;
                frame.type = workerlet::protocol::kInspectorControl;
                frame.flags = 0;
                frame.request_id = 0;
                if (!workerlet::protocol::encode_inspector_control(prep, &frame.payload)) {
                    return WORKERLET_INTERNAL_ERROR;
                }
                std::vector<uint8_t> wire;
                if (!workerlet::protocol::encode(frame, &wire)) {
                    return WORKERLET_INTERNAL_ERROR;
                }
                workerlet_worker::OutboundFrame outbound;
                outbound.type = workerlet::protocol::kInspectorControl;
                outbound.request_id = 0;
                outbound.reserved_shutdown_prepare = true;
                outbound.wire = std::move(wire);
                worker->inspector_control_lane.push_back(std::move(outbound));
                worker->shutdown_prepare_sent = true;
            }
            return WORKERLET_OK;
        },
        "inspector::prepare_worker_shutdown: out of memory",
        "inspector::prepare_worker_shutdown: internal error");
}

void set_write_budget_for_test(workerlet_worker* worker, bool enabled, size_t byte_budget) {
    if (!worker) {
        return;
    }
    worker->inspector_test_write_budget_enabled = enabled;
    worker->inspector_test_write_budget = byte_budget;
}

} // namespace inspector
}
