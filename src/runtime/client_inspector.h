#ifndef WORKERLET_CLIENT_INSPECTOR_H
#define WORKERLET_CLIENT_INSPECTOR_H

#include "workerlet/runtime.h"
#include "common/protocol.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace workerlet {
namespace inspector {

struct LaunchConfig {
    bool enabled = false;
    protocol::InspectorConfigPayload wire_config;
};

enum class EventKind {
    kNone = 0,
    kTargetRegistered,
    kPauseStateChanged,
    kInspectorReady,
    kRequestTargetDisconnect,
    kRequestTerminated,
    kMessage,
};

struct Event {
    EventKind kind = EventKind::kNone;
    uint64_t target_id = 0;
    uint32_t conn_seq = 0;
    uint8_t target_kind = protocol::kInspectorTargetApp;
    std::string target_name;
    std::string target_uuid;
    uint8_t pause_state = protocol::kInspectorStateRunning;
    uint32_t confirmed_capabilities = 0;
    uint16_t ws_close_code = 0;
    std::string reason;
    uint32_t message_flags = 0;
    uint64_t terminated_request_id = 0;
    std::vector<uint8_t> message_slice;
};

using EventCallback = std::function<void(const Event&)>;

struct RuntimeWindowStats {
    uint64_t tx_bytes_total = 0;
    uint64_t tx_frames_total = 0;
    uint64_t acked_bytes = 0;
    uint64_t acked_frames = 0;
    bool inspector_paused = false;
    bool shutting_down = false;
    bool inspector_ready = false;
    bool protocol_ready = false;
};

// Spawns a worker with internal kCapInspector (bit 8) negotiated in HELLO and queues
// kInspectorConfig (29) immediately after HELLO. Keeps public C ABI v8 untouched.
workerlet_result spawn_worker_with_inspector(const workerlet_worker_config* config,
                                             const workerlet_protocol_options* options,
                                             const LaunchConfig& launch_config,
                                             uint64_t memory_bytes, workerlet_worker** out_worker);

// Wraps an existing connected non-blocking IPC socket fd as an inspector-enabled workerlet_worker
// for deterministic unit/contract testing of three-lane scheduling, pre-flush shutdown, and
// op = 14 consumption ack ledgers.
workerlet_result adopt_socket_for_test(int fd, uint32_t capabilities, uint32_t max_queued_bytes,
                                       bool protocol_ready, workerlet_worker** out_worker,
                                       uint32_t request_timeout_ms = 30000);

bool is_inspector_enabled(const workerlet_worker* worker);
bool is_inspector_ready(const workerlet_worker* worker);
bool has_outbound_pending(const workerlet_worker* worker);
uint64_t inspector_rx_sequence(const workerlet_worker* worker);
bool get_runtime_window_stats(const workerlet_worker* worker, RuntimeWindowStats* out);

void set_event_callback(workerlet_worker* worker, EventCallback cb);

// Enqueues a kInspectorControl (30) frame onto Lane 0 (64 KiB quota, highest priority).
workerlet_result send_control(workerlet_worker* worker, uint64_t target_id,
                              const protocol::InspectorControlPayload& payload);

// Fragments a complete UTF-8 CDP JSON message into generation-tagged kInspectorMessage (31)
// frames (<= 65532 UTF-8 bytes per slice) and enqueues them onto Lane 2.
workerlet_result send_message(workerlet_worker* worker, uint64_t target_id, uint32_t conn_seq,
                              const uint8_t* utf8_data, size_t utf8_len);

// Pre-flush shutdown preparation (single-worker-cdp.md §7.4.4.1, invoked at worker_executor.cc:639
// strictly before the turn's first batch_flush()):
//   - preserves any physical frame with current_wire_offset_ >= 1;
//   - withdraws every offset == 0 request completely (0 request frames, 0 kCancel on wire) and
//     refunds runtime_tx_bytes_total_ / runtime_tx_frames_total_;
//   - freezes and clears Lane 2 (inspector_payload_lane_);
//   - sets client_shutting_down_ = true (lifting inspector_paused_ gate for accepted terminal
//     frames while preserving the 8 MiB / 1,024-frame inflight window);
//   - queues the 25-byte op = 5 (kShutdownPrepare) frame into Lane 0's dedicated 64B slot.
// Idempotent; no-op returning WORKERLET_OK when inspector mode is disabled.
workerlet_result prepare_worker_shutdown(workerlet_worker* worker);

// Test-only deterministic byte-budget cap for partial-write flush tests (0 = disabled/unlimited).
void set_write_budget_for_test(workerlet_worker* worker, bool enabled, size_t byte_budget);

} // namespace inspector

// Dual-path local cancel disposition for negotiated Module Worker (workerlet/app-v3)
// connections (module-worker-runtime.md §4.1/§5.3). Public C ABI v8 workerlet_worker_cancel()
// stays frozen; WorkerExecutor calls this internal entry to distinguish zero-byte local
// withdrawal (*withdrawn_locally = true -> release claim once immediately) from
// wire-transmitted cancellation (*withdrawn_locally = false -> retire on deterministic
// peer HTTP terminal or terminal kChannelAck(kind=1)).
workerlet_result cancel_request_with_disposition(workerlet_worker* worker, uint64_t request_id,
                                                 bool* withdrawn_locally);

} // namespace workerlet

#endif
