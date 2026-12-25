// Host loopback CDP InspectorService (docs/design/debugger/single-worker-cdp.md §7.1–7.2).
//
// Strict dev-only loopback boundary:
//   - binds only 127.0.0.1, [::1], or localhost;
//   - validates Host against {"127.0.0.1", "localhost", "[::1]"} (403 on DNS rebinding);
//   - disables CORS;
//   - validates WS Upgrade Origin (absent, devtools://, or chrome-devtools://; 403 and 0
//     kClientConnected for web/null Origin);
//   - enforces CSPRNG UUIDv4 target paths, single-client exclusivity (409), monotonic conn_seq;
//   - bounds concurrent HTTP discovery/upgrade connections (64 max, 10s read/write timeout) and
//     recovers across transient TCP accept/descriptor errors without stopping the listener;
//   - rejects malformed JSON (-32700) or commands missing a valid scalar JSON-RPC "id" (-32600)
//     locally on the WebSocket without forwarding to the Worker, consuming inbound quota, or
//     mutating PauseGateTracker;
//   - never pauses frontend WS reads: caps regular unacked inbound commands at 256 / 8 MiB and
//     reserves 16 cmds / 64 KiB for unblock commands, closing with WS 1013 Try Again Later on
//     overflow;
//   - caps single-message Worker-to-Host IPC fragment reassembly at 32 MiB, closing with WS 1009
//     Message Too Big and detaching on overflow;
//   - tracks per-(target_id, conn_seq) dual-boolean PauseGateTracker with zero belated op = 3
//     re-emission.

#ifndef WORKERLET_HOST_INSPECTOR_SERVICE_H
#define WORKERLET_HOST_INSPECTOR_SERVICE_H

#include "runtime/client_inspector.h"
#include "common/protocol.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace workerlet::host {

inline constexpr std::size_t kInspectorRegularCmdCapCount = 256u;
inline constexpr std::size_t kInspectorRegularCmdCapBytes = 8u * 1024u * 1024u;
inline constexpr std::size_t kInspectorUnblockCmdCapCount = 16u;
inline constexpr std::size_t kInspectorUnblockCmdCapBytes = 64u * 1024u;
inline constexpr std::size_t kInspectorWsOutboundCapMsgs = 8192u;
inline constexpr std::size_t kInspectorWsOutboundCapBytes = 64u * 1024u * 1024u;
inline constexpr std::size_t kInspectorMaxMessageBytes = 32u * 1024u * 1024u;
inline constexpr std::size_t kInspectorMaxActiveHttpConns = 64u;
inline constexpr std::uint32_t kInspectorDefaultHttpTimeoutMs = 10000u;
inline constexpr std::uint32_t kInspectorAcceptRetryBackoffMs = 50u;

// Validates Host header (stripping optional :port) against {"127.0.0.1", "localhost", "[::1]"}.
bool is_valid_inspector_host_header(std::string_view host_header);

// Validates WS Upgrade Origin header: allowed iff absent, or scheme is devtools:// or
// chrome-devtools:// (ASCII case-insensitive). Rejects http(s)://, null, file://, etc.
bool is_valid_inspector_ws_origin(std::optional<std::string_view> origin_header);

// Parses "on" (-> 127.0.0.1:9229) or loopback:port ("127.0.0.1:P", "[::1]:P", "localhost:P").
// Rejects any non-loopback host or invalid port.
bool parse_inspector_loopback_endpoint(std::string_view spec, std::string* out_host,
                                       std::uint16_t* out_port, std::string* error);

// Returns true iff method is one of the reserved unblock commands (§7.2.2):
// Runtime.terminateExecution, Debugger.pause, Debugger.resume, Debugger.step*, Debugger.disable.
bool is_inspector_unblock_method(std::string_view method);

struct InboundCommandInspection {
    bool valid_json = false;
    bool has_id = false;
    std::string id_key;
    std::string method;
    bool is_unblock = false;
    bool emit_fast_pause = false;
    bool emit_terminate = false;
};

// Per-(target_id, conn_seq) dual-boolean fast-pause gate (§7.2.3).
// Discarded cleanly on disconnect/reconnect. Never emits op = 3 belatedly on command replies.
class PauseGateTracker {
  public:
    InboundCommandInspection on_inbound_command(std::string_view utf8_json);
    // Returns true if this outbound message is a JSON-RPC reply carrying an "id" (and removes it
    // from pending_gate_cmd_ids_ if present). Never emits deferred op = 3.
    bool on_outbound_message(std::string_view utf8_json, std::string* out_reply_id_key = nullptr);

    bool debugger_enabled() const noexcept { return debugger_enabled_; }
    bool user_skip_all_pauses() const noexcept { return user_skip_all_pauses_; }
    std::size_t pending_gate_count() const noexcept { return pending_gate_cmd_ids_.size(); }

  private:
    bool debugger_enabled_ = false;
    bool user_skip_all_pauses_ = false;
    std::unordered_set<std::string> pending_gate_cmd_ids_;
};

// Per-target inbound unacknowledged command quota (§7.2.2):
// regular commands capped at 256 / 8 MiB; reserved unblock bucket of 16 / 64 KiB.
class InboundQuotaTracker {
  public:
    bool try_admit(bool is_unblock, std::size_t bytes, const std::string& id_key);
    void on_reply(const std::string& id_key);

    std::size_t regular_count() const noexcept { return regular_count_; }
    std::size_t regular_bytes() const noexcept { return regular_bytes_; }
    std::size_t unblock_count() const noexcept { return unblock_count_; }
    std::size_t unblock_bytes() const noexcept { return unblock_bytes_; }

  private:
    struct TrackedCmd {
        std::string id_key;
        bool is_unblock = false;
        std::size_t bytes = 0;
    };
    std::size_t regular_count_ = 0;
    std::size_t regular_bytes_ = 0;
    std::size_t unblock_count_ = 0;
    std::size_t unblock_bytes_ = 0;
    std::vector<TrackedCmd> inflight_;
};

// Manages explicit payload ownership, byte accounting, and close sequencing for one
// WebSocket outbound stream (Boost.Beast async_write buffer lifetime contract).
class WsOutboundWriteQueue {
  public:
    enum class EnqueueStatus {
        kAccepted,
        kClosingIgnored,
        kOverflow,
    };

    struct PendingClose {
        std::uint16_t code = 0;
        std::string reason;
    };

    struct CompletionAction {
        std::shared_ptr<std::string> next_write;
        std::optional<PendingClose> deferred_close;
        bool notify_closed = false;
    };

    EnqueueStatus enqueue(std::string msg, std::shared_ptr<std::string>* start_write_out);
    // Discards ONLY waiting messages in pending_outbox_ while preserving explicit ownership
    // of any active in-flight payload through write completion.
    std::optional<PendingClose> request_close(std::uint16_t code, std::string reason,
                                              bool for_shutdown = false);
    // Called once when the active async_write completes (succeeded = !ec).
    CompletionAction on_write_complete(bool succeeded);

    bool writing() const noexcept { return in_flight_payload_ != nullptr; }
    bool closing() const noexcept { return closing_; }
    bool shutting_down() const noexcept { return shutting_down_; }
    std::size_t pending_count() const noexcept { return pending_outbox_.size(); }
    std::size_t pending_bytes() const noexcept { return pending_bytes_; }
    std::size_t in_flight_bytes() const noexcept { return in_flight_bytes_; }
    std::size_t total_bytes() const noexcept { return pending_bytes_ + in_flight_bytes_; }
    std::shared_ptr<std::string> in_flight_payload() const noexcept { return in_flight_payload_; }

  private:
    std::deque<std::string> pending_outbox_;
    std::shared_ptr<std::string> in_flight_payload_;
    std::size_t pending_bytes_ = 0;
    std::size_t in_flight_bytes_ = 0;
    bool closing_ = false;
    bool shutting_down_ = false;
    bool close_dispatched_ = false;
    std::optional<PendingClose> pending_close_;
};

struct InspectorTargetInfo {
    std::uint64_t target_id = 0;
    std::uint8_t kind = workerlet::protocol::kInspectorTargetApp;
    std::string name;
    std::string uuid;
    std::uint8_t pause_state = workerlet::protocol::kInspectorStateRunning;
    bool client_attached = false;
};

struct InspectorTransportSink {
    std::function<bool(std::uint64_t target_id, workerlet::protocol::InspectorControlPayload ctrl)>
        send_control;
    std::function<bool(std::uint64_t target_id, std::uint32_t conn_seq,
                       std::vector<std::uint8_t> utf8_message)>
        send_message;
};

struct InspectorServiceOptions {
    std::string listen_spec = "127.0.0.1:9229";
    int ready_fd = -1;
    bool print_banner = true;
#ifdef WORKERLET_RUNTIME_VERSION
    std::string browser_version = std::string("workerlet/") + WORKERLET_RUNTIME_VERSION;
#else
    std::string browser_version = "workerlet/0.7.1";
#endif
    std::size_t max_active_http_conns = kInspectorMaxActiveHttpConns;
    std::uint32_t http_timeout_ms = kInspectorDefaultHttpTimeoutMs;
    std::size_t max_reassembly_bytes = kInspectorMaxMessageBytes;
    // Optional test-only hook: return true to intercept WebSocket upgrade
    // completion and invoke the callback with `fail_accept = true|false`, or
    // return false to proceed with normal Boost.Beast `ws_.async_accept`.
    std::function<bool(std::function<void(bool fail_accept)>)> accept_hook_for_test;
    // Optional test-only hook: return a non-zero generic POSIX errno (e.g.
    // ECONNABORTED or EMFILE) to inject a synthetic TCP async_accept error
    // before accepting the next real connection.
    std::function<int()> tcp_accept_error_hook_for_test;
};

struct InspectorServiceDiagnostics {
    std::size_t active_http_conns = 0;
    std::size_t closing_ws_sessions = 0;
    std::size_t closing_ws_retained_bytes = 0;
    std::size_t transient_accept_errors = 0;
};

class InspectorServiceImpl;

class InspectorService {
  public:
    InspectorService(InspectorServiceOptions options, InspectorTransportSink sink);
    ~InspectorService();

    InspectorService(const InspectorService&) = delete;
    InspectorService& operator=(const InspectorService&) = delete;

    bool start(std::string* error);
    void stop();

    // Thread-safe: invoked from WorkerExecutor's worker thread on every W -> H inspector event.
    void on_worker_event(const workerlet::inspector::Event& event);

    std::uint16_t bound_port() const;
    std::string bound_authority() const; // e.g. "127.0.0.1:9229" or "[::1]:9229"
    std::string http_base_url() const;   // e.g. "http://127.0.0.1:9229"
    std::vector<InspectorTargetInfo> targets_snapshot() const;
    InspectorServiceDiagnostics diagnostics_snapshot() const;

  private:
    std::shared_ptr<InspectorServiceImpl> impl_;
};

} // namespace workerlet::host

#endif
