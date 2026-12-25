// WP-04 §8.1: the WorkerExecutor owns everything that talks to one
// workerlet_worker process.
//
// The extraction boundary (spec §8.1): the executor exclusively owns the
// workerlet_worker handle, the WorkerEventSource, the command queue, the event
// queue and the worker thread. It accepts an already-READY adopted worker
// or a factory spawn/load/READY, and exposes only submit/cancel/grant, an
// event callback, health, inflight and stop/wait. workerlet_worker_destroy
// runs exclusively on the executor's owner/reaper thread (the worker
// thread's exit path), exactly once.
//
// GenerationPool composes one WorkerExecutor per worker slot (used by both
// LocalDevHost and the managed Host).
//
// Thread model:
//   - the owner/caller threads (ManagedListener io thread and GenerationPool
//     pump/lifecycle paths) call submit(), mark_canceled(),
//     retire_terminal_request(), drain_events(), request_shutdown() and
//     stop_and_join();
//   - the worker thread runs worker_thread_main() and owns the destroy;
//   - the two threads communicate through two mutex-protected queues; the
//     worker thread copies every event payload before posting it, so
//     payload/header views never outlive the next next_event call.
//
// Inflight accounting: every begun request id is inserted at submit() and
// erased exactly once at its terminal point (RESPONSE_END, REQUEST_TIMEOUT,
// mark_canceled from the owner's cancel path, or worker exit). inflight()
// is the number of requests the worker currently owns — the §8.2 load
// signal for pool scheduling.

#ifndef WORKERLET_HOST_WORKER_EXECUTOR_H
#define WORKERLET_HOST_WORKER_EXECUTOR_H

#include "workerlet/runtime.h"
#include "runtime/client_inspector.h"
#include "runtime/client_ipc_metrics.h"
#include "host/request_normalization.h"
#include "host/worker_cgroup.h"
#include "host/worker_event_source.h"
#include "common/ipc_validation.h"
#include "common/worker_exit_status.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace workerlet::host {
class WebSocketDialer;
class ServiceChannelBudget;

constexpr auto kReadyTimeout = std::chrono::seconds(10);
constexpr auto kShutdownGrace = std::chrono::seconds(2);

enum class CommandType {
    kBeginRequest,
    kWriteRequest,
    kEndRequest,
    kCancel,
    kGrantResponseCredit,
    kShutdown,
    // M2 item 6: the active-health probe channel (direction A wiring).
    // The supervisor schedules probes THROUGH the executor — the executor
    // worker thread is the sole IPC event consumer, so a direct supervisor
    // read would steal data-plane response events, and a direct supervisor
    // Runtime call would break the "worker thread owns every Runtime API
    // call" protocol. Probe request ids live in a reserved high range that
    // never collides with data-plane ids; probe response events are folded
    // into probe_state() on the worker thread and never enter the pool's
    // event queue.
    kProbeRequest,
    kProbeCancel,
    kChannelData,
    kChannelGrant,
    kChannelClose,
    kChannelCancel,
    kChannelConfirm,
    kDialAccept,
    kDialReject,
    kInspectorControl,
    kInspectorMessage,
};

// Command classification predicates kept next to CommandType so every hot-path
// gate (cancel-tombstone check, shutdown drop, wake policy, batch notification)
// stays in sync when a new CommandType is added.
inline constexpr bool is_request_cancelable(CommandType type) noexcept {
    return type == CommandType::kWriteRequest || type == CommandType::kEndRequest ||
           type == CommandType::kGrantResponseCredit;
}

inline constexpr bool is_dropped_on_shutdown(CommandType type) noexcept {
    return type == CommandType::kBeginRequest || type == CommandType::kWriteRequest ||
           type == CommandType::kEndRequest || type == CommandType::kGrantResponseCredit ||
           type == CommandType::kProbeRequest || type == CommandType::kInspectorMessage;
}

inline constexpr bool forces_worker_wake(CommandType type) noexcept {
    return type == CommandType::kShutdown || type == CommandType::kInspectorControl ||
           type == CommandType::kInspectorMessage;
}

inline constexpr bool notifies_after_batch(CommandType type) noexcept {
    return type == CommandType::kProbeRequest || type == CommandType::kProbeCancel ||
           type == CommandType::kChannelData || type == CommandType::kChannelGrant ||
           type == CommandType::kChannelClose || type == CommandType::kChannelCancel ||
           type == CommandType::kChannelConfirm || type == CommandType::kDialAccept ||
           type == CommandType::kDialReject || type == CommandType::kShutdown;
}

// Deep-copying smart pointer so Command can use = default copy/move semantics
// while keeping cold optional payloads off the hot inline Command layout.
template <typename T> class CopyablePtr {
  public:
    CopyablePtr() = default;
    CopyablePtr(std::nullptr_t) noexcept {}
    explicit CopyablePtr(std::unique_ptr<T> ptr) noexcept : ptr_(std::move(ptr)) {}
    CopyablePtr(CopyablePtr&&) noexcept = default;
    CopyablePtr& operator=(CopyablePtr&&) noexcept = default;
    CopyablePtr& operator=(std::unique_ptr<T> ptr) noexcept {
        ptr_ = std::move(ptr);
        return *this;
    }
    CopyablePtr(const CopyablePtr& other)
        : ptr_(other.ptr_ ? std::make_unique<T>(*other.ptr_) : nullptr) {}
    CopyablePtr& operator=(const CopyablePtr& other) {
        if (this != &other) {
            ptr_ = other.ptr_ ? std::make_unique<T>(*other.ptr_) : nullptr;
        }
        return *this;
    }
    explicit operator bool() const noexcept { return static_cast<bool>(ptr_); }
    T* get() const noexcept { return ptr_.get(); }
    T* operator->() const noexcept { return ptr_.get(); }
    T& operator*() const noexcept { return *ptr_; }
    void reset() noexcept { ptr_.reset(); }

  private:
    std::unique_ptr<T> ptr_;
};

// Probe request ids are allocated from the top of the uint64 space so a
// data-plane id (allocated from 1 upward) can never collide. The probe
// never participates in inflight accounting (it is not a data-plane
// request); kProbeCancel releases its slot on the Runtime.
inline constexpr std::uint64_t kProbeRequestIdBase = 1ULL << 62;

struct CommandChannelExtra {
    std::string close_reason;
    protocol::FetchUpgradeResponse http_response;
    std::shared_ptr<void> channel_reservation;
};

// A command from the owner thread to the worker thread. Strings are copied
// so the worker thread never reads owner-thread-owned buffers.
struct Command {
    CommandType type = CommandType::kBeginRequest;
    std::uint64_t request_id = 0;
    std::string method;
    std::string url;
    FlatHeaderList headers;
    std::vector<std::uint8_t> body;
    std::uint32_t credit = 0;
    // kBeginRequest only: the request has no body, so the kRequestEnd frame
    // is sent back-to-back with the head in the same flush. A separate end
    // command could land in a different IPC read than its begin, letting the
    // Runtime complete a synchronous handler response (and erase the request)
    // before the end frame arrives — which it rejects as an invalid frame
    // and kills the worker.
    bool end_request = false;
    // kProbeRequest only: the probe id assigned by submit() (from the
    // reserved high range). The probe is a bodyless GET against the App's
    // healthCheck path; the worker thread folds its response events into
    // probe_state() instead of the pool's event queue.
    std::uint64_t probe_id = 0;
    std::uint32_t channel_id = 0;
    std::uint64_t dial_id = 0;
    std::uint32_t channel_flags = 0;
    std::uint64_t channel_credit = 0;
    std::uint64_t channel_max_message = 0;
    std::uint16_t close_code = 0;
    std::uint32_t close_kind = 0;
    bool fetch_upgrade = false;
    bool upgrade_request = false;
    std::size_t channel_charge = 0;
    CopyablePtr<CommandChannelExtra> channel_extra;
    std::uint64_t inspector_target_id = 0;
    std::uint32_t inspector_conn_seq = 0;
    CopyablePtr<workerlet::protocol::InspectorControlPayload> inspector_control;

    Command() = default;
    ~Command() = default;
    Command(Command&&) noexcept = default;
    Command& operator=(Command&&) noexcept = default;
    Command(const Command&) = default;
    Command& operator=(const Command&) = default;

    CommandChannelExtra& ensure_channel_extra() {
        if (!channel_extra) {
            channel_extra = std::make_unique<CommandChannelExtra>();
        }
        return *channel_extra;
    }
    std::string_view close_reason_view() const noexcept {
        return channel_extra ? std::string_view(channel_extra->close_reason) : std::string_view();
    }
    const char* close_reason_cstr() const noexcept {
        return channel_extra ? channel_extra->close_reason.c_str() : "";
    }
    void reset_for_reuse() noexcept {
        type = CommandType::kBeginRequest;
        request_id = 0;
        method.clear();
        if (method.capacity() > 64u) {
            std::string().swap(method);
        }
        url.clear();
        if (url.capacity() > 4096u) {
            std::string().swap(url);
        }
        headers.trim_for_pool();
        body.clear();
        if (body.capacity() > 4096u) {
            std::vector<std::uint8_t>().swap(body);
        }
        credit = 0;
        end_request = false;
        probe_id = 0;
        channel_id = 0;
        dial_id = 0;
        channel_flags = 0;
        channel_credit = 0;
        channel_max_message = 0;
        close_code = 0;
        close_kind = 0;
        fetch_upgrade = false;
        upgrade_request = false;
        channel_charge = 0;
        channel_extra.reset();
        inspector_target_id = 0;
        inspector_conn_seq = 0;
        inspector_control.reset();
    }
};

// M2 item 6 (design §7.4): the active-health probe verdict, written on the
// worker thread and read by the supervisor through probe_state(). A probe
// is complete when a terminal event (RESPONSE_END / REQUEST_TIMEOUT /
// oversized body) arrived; healthy means 2xx and body under the fixed cap.
// in_flight=false with complete=false means no probe is outstanding or the
// worker died mid-probe (the supervisor treats that as a failed verdict).
struct ProbeState {
    bool in_flight = false;
    bool complete = false;
    bool healthy = false;
    std::int32_t status = 0;
    std::uint64_t body_bytes = 0;
};

struct WorkerChannelDialExtra {
    protocol::FetchUpgradeRequest http_request;
    std::vector<std::string> protocols;
};

struct WorkerLogExtra {
    bool binding_log = false;
    std::string log_level;
    std::string binding_id;
    std::string log_fields_json;
    // Host-owned identity attached by the executor/pool, never accepted
    // from worker payload bytes.
    std::string application_id;
    std::string generation_digest;
};

// An event decoded from the workerlet_event protocol on the worker thread and
// handed to the owner thread through drain_events().
struct WorkerEvent {
    enum class Type {
        kRequestCredit,
        kResponseHead,
        kResponseBody,
        kResponseEnd,
        kLog,
        kError,
        kExit,
        kRequestTimeout,
        kRequestFailure,
        kChannelData,
        kChannelCredit,
        kChannelClose,
        kChannelCancel,
        kChannelAck,
        kChannelDial,
        kChannelReady,
    };
    Type type = Type::kLog;
    std::uint64_t request_id = 0;
    std::uint32_t credit = 0;
    std::uint16_t status = 0;
    bool fixed_body = false;
    bool upgrade = false;
    std::uint32_t channel_id = 0;
    std::uint64_t dial_id = 0;
    std::uint64_t channel_max_message = 0;
    bool outbound = false, dial_refused = false;
    std::uint8_t channel_kind = protocol::kChannelKindWebSocket;
    std::uint32_t channel_flags = 0;
    std::uint64_t channel_credit = 0;
    std::uint32_t close_kind = 0;
    std::uint16_t close_code = 0;
    std::uint32_t ack_kind = 0;
    std::size_t channel_charge = 0;
    std::uint32_t fixed_body_size = 0;
    FlatHeaderList headers;
    std::vector<std::uint8_t> body;
    std::string text;
    std::unique_ptr<WorkerChannelDialExtra> dial_extra;
    std::unique_ptr<WorkerLogExtra> log_extra;

    WorkerEvent() = default;
    ~WorkerEvent() = default;
    WorkerEvent(WorkerEvent&&) noexcept = default;
    WorkerEvent& operator=(WorkerEvent&&) noexcept = default;
    WorkerEvent(const WorkerEvent& other)
        : type(other.type), request_id(other.request_id), credit(other.credit),
          status(other.status), fixed_body(other.fixed_body), upgrade(other.upgrade),
          channel_id(other.channel_id), dial_id(other.dial_id),
          channel_max_message(other.channel_max_message), outbound(other.outbound),
          dial_refused(other.dial_refused), channel_kind(other.channel_kind),
          channel_flags(other.channel_flags), channel_credit(other.channel_credit),
          close_kind(other.close_kind), close_code(other.close_code), ack_kind(other.ack_kind),
          channel_charge(other.channel_charge), fixed_body_size(other.fixed_body_size),
          headers(other.headers), body(other.body), text(other.text),
          dial_extra(other.dial_extra ? std::make_unique<WorkerChannelDialExtra>(*other.dial_extra)
                                      : nullptr),
          log_extra(other.log_extra ? std::make_unique<WorkerLogExtra>(*other.log_extra)
                                    : nullptr) {}
    WorkerEvent& operator=(const WorkerEvent& other) {
        if (this == &other) {
            return *this;
        }
        type = other.type;
        request_id = other.request_id;
        credit = other.credit;
        status = other.status;
        fixed_body = other.fixed_body;
        upgrade = other.upgrade;
        channel_id = other.channel_id;
        dial_id = other.dial_id;
        channel_max_message = other.channel_max_message;
        outbound = other.outbound;
        dial_refused = other.dial_refused;
        channel_kind = other.channel_kind;
        channel_flags = other.channel_flags;
        channel_credit = other.channel_credit;
        close_kind = other.close_kind;
        close_code = other.close_code;
        ack_kind = other.ack_kind;
        channel_charge = other.channel_charge;
        fixed_body_size = other.fixed_body_size;
        headers = other.headers;
        body = other.body;
        text = other.text;
        dial_extra = other.dial_extra ? std::make_unique<WorkerChannelDialExtra>(*other.dial_extra)
                                      : nullptr;
        log_extra = other.log_extra ? std::make_unique<WorkerLogExtra>(*other.log_extra) : nullptr;
        return *this;
    }

    WorkerChannelDialExtra& ensure_dial_extra() {
        if (!dial_extra) {
            dial_extra = std::make_unique<WorkerChannelDialExtra>();
        }
        return *dial_extra;
    }
    WorkerLogExtra& ensure_log_extra() {
        if (!log_extra) {
            log_extra = std::make_unique<WorkerLogExtra>();
        }
        return *log_extra;
    }

    void reset_for_reuse() noexcept {
        type = Type::kLog;
        request_id = 0;
        credit = 0;
        status = 0;
        fixed_body = false;
        upgrade = false;
        channel_id = 0;
        dial_id = 0;
        channel_max_message = 0;
        outbound = false;
        dial_refused = false;
        channel_kind = protocol::kChannelKindWebSocket;
        channel_flags = 0;
        channel_credit = 0;
        close_kind = 0;
        close_code = 0;
        ack_kind = 0;
        channel_charge = 0;
        fixed_body_size = 0;
        headers.trim_for_pool();
        if (body.capacity() > 16384u) {
            std::vector<std::uint8_t>().swap(body);
        } else {
            body.clear();
        }
        if (text.capacity() > 256u) {
            std::string().swap(text);
        } else {
            text.clear();
        }
        dial_extra.reset();
        log_extra.reset();
    }
};

// Strict decoder shared by WorkerExecutor and the managed warmup path.
// Authenticated Binding envelopes are length-framed and exact; malformed
// payloads fail closed. Ordinary User-runtime LOG payloads remain opaque.
bool decode_worker_log_event(const workerlet_event& event, WorkerEvent* output, std::string* error);

class WorkerExecutor {
  public:
    // Effective channel capabilities negotiated at READY.
    std::uint32_t effective_channel_caps() const { return effective_channel_caps_; }
    bool module_worker_enabled() const noexcept {
        return module_worker_enabled_.load(std::memory_order_acquire);
    }
    std::uint32_t active_tails() const noexcept {
        return active_tails_.load(std::memory_order_acquire);
    }
    std::uint32_t active_probe_occupancy() const noexcept {
        return active_probe_occupancy_count_.load(std::memory_order_acquire);
    }
    const workerlet::protocol::ChannelLimits& channel_limits() const { return channel_limits_; }
    // Produces a prepared (spawned, bundle loaded and flushed, not yet
    // READY) worker. On failure the factory must destroy the worker it
    // created and return false with *error set: ownership transfers to the
    // executor only on success, and from that moment destroy() runs
    // exclusively on the executor's reaper thread.
    struct WorkerFactory {
        using Callback = std::function<bool(workerlet_worker** worker, std::string* error)>;

        WorkerFactory() = default;
        WorkerFactory(const WorkerFactory&) = default;
        WorkerFactory(WorkerFactory&&) noexcept = default;
        WorkerFactory& operator=(const WorkerFactory&) = default;
        WorkerFactory& operator=(WorkerFactory&&) noexcept = default;

        template <typename F,
                  typename = std::enable_if_t<!std::is_same_v<std::decay_t<F>, WorkerFactory>>>
        WorkerFactory(F&& value) : callback(std::forward<F>(value)) {}

        bool operator()(workerlet_worker** worker, std::string* error) const {
            return callback && callback(worker, error);
        }
        explicit operator bool() const { return static_cast<bool>(callback); }

        Callback callback;
        // Baseline by default. A generation factory with Bindings must set
        // the exact expected proof before it can be consumed by an executor.
        workerlet::WorkerReadyProof expected_ready;
    };
    // Invoked (worker thread or owner thread, never under the executor's
    // mutex) whenever new events are queued, so the owner can schedule its
    // drain. Set once before start()/adopt().
    using EventNotifier = std::function<void()>;

    WorkerExecutor();
    ~WorkerExecutor(); // stop_and_join(); the worker thread owns destroy()
    WorkerExecutor(const WorkerExecutor&) = delete;
    WorkerExecutor& operator=(const WorkerExecutor&) = delete;

    // ---- lifecycle -----------------------------------------------------

    // Spawn/load/READY through the factory (the READY handshake includes
    // the compatibility-ID check). On failure the executor is left in a
    // stopped state: no thread, no worker, stop_and_join() a safe no-op.
    bool start(const WorkerFactory& factory, std::string* error);
    // Takes ownership of an already-READY worker whose READY handshake was
    // consumed by the adopter (the startup service). Skips the handshake.
    bool adopt(workerlet_worker* worker, std::string* error);
    void set_channel_budget(std::shared_ptr<ServiceChannelBudget> budget);

    // Queues the Runtime shutdown frame at most once (idempotent across
    // request_stop, SIGTERM, start-failure and the destructor): a duplicate
    // would trigger a Runtime double shutdown.
    void request_shutdown();
    // request_shutdown() + join the worker thread; idempotent. Blocks until
    // the reaper finished, so callers never leave a joinable thread behind.
    void stop_and_join();
    // OS status retained by the sole reaper. Unknown until teardown has
    // completed; read after stop_and_join() for a final result.
    workerlet::WorkerExitStatus exit_status() const;

    // ---- command direction (owner thread) ------------------------------

    bool submit(Command command);
    // Transfers one pre-claimed DispatchLease directly to an inflight request
    // without letting request_claims_ drop to zero or double-count during handoff.
    bool submit_begin_from_dispatch(Command command);
    bool try_submit_channel(Command command);
    std::uint64_t id() const noexcept { return id_; }
    void acquire_dispatch() noexcept {
        request_claims_.fetch_add(1, std::memory_order_acq_rel);
        pending_dispatches_.fetch_add(1, std::memory_order_acq_rel);
    }
    void release_dispatch() noexcept {
        pending_dispatches_.fetch_sub(1, std::memory_order_acq_rel);
        request_claims_.fetch_sub(1, std::memory_order_acq_rel);
    }
    std::uint64_t pending_dispatches() const noexcept {
        return pending_dispatches_.load(std::memory_order_acquire);
    }
    std::uint64_t active_http_requests() const noexcept {
        return request_claims_.load(std::memory_order_acquire);
    }
    bool is_idle() const;
    // Test-only synchronization hook invoked inside is_idle() to place a
    // concurrent dispatch handoff deterministically inside the idle check window.
    void set_idle_check_hook_for_test(std::function<void()> hook);
    // Test-only synchronization hook invoked on the worker thread right before
    // re-queuing a backpressured local command batch under mutex_, allowing a
    // deterministic concurrent retire_terminal_requests() interleaving.
    void set_before_retry_requeue_hook_for_test(std::function<void()> hook);
    std::uint64_t channels() const { return channels_.load(std::memory_order_relaxed); }
    std::uint64_t retained_contexts() const {
        return retained_contexts_.load(std::memory_order_relaxed);
    }
    // Publish physical channels and retained local owners as one liveness
    // value, so a drain cannot observe a mixed snapshot across an ACK.
    std::uint64_t connection_owners() const {
        return connection_owners_.load(std::memory_order_acquire);
    }
    // Combined least-loaded score used by GenerationPool scheduling.
    std::uint64_t load_score() const noexcept {
        return request_claims_.load(std::memory_order_acquire) +
               connection_owners_.load(std::memory_order_acquire) +
               static_cast<std::uint64_t>(active_tails_.load(std::memory_order_acquire));
    }
    // Per-worker leaf cgroup directory (empty on non-Linux or when cgroup
    // delegation is unconfigured). Released after child reap.
    std::string cgroup_path() const;
    // M2 item 6: fire one bodyless GET probe against the App's
    // healthCheck.path (the absolute data-plane URL shape). The command
    // carries the probe id; the worker thread executes the Runtime call
    // and folds the response events into probe_state(). The supervisor
    // owns the deadline: it polls probe_state() and submits kProbeCancel
    // on expiry.
    void submit_probe(const std::string& url);
    void cancel_probe();
    // The latest probe verdict (thread-safe; a copy under the executor
    // mutex). The probe state resets when the next probe is submitted.
    ProbeState probe_state() const;
    // Tombstone: no further frame for this request may reach the IPC
    // channel — the Runtime erased it (RESPONSE_END / REQUEST_TIMEOUT), or
    // the owner cancelled it. Called by the owner synchronously before the
    // matching kCancel is submitted, and by the worker thread when the
    // Runtime reports the request terminal. Also releases the inflight slot
    // exactly once (idempotent).
    void mark_canceled(std::uint64_t request_id);
    // Acknowledges a terminal event that the Runtime already emitted. It
    // purges owner-queued stale frames without submitting a redundant
    // Runtime cancel or wake. The worker thread retires the tombstone after
    // its current local batch has drained; this preserves the race barrier
    // for commands already swapped out of commands_.
    void retire_terminal_request(std::uint64_t request_id);
    // Batched variant of retire_terminal_request(): retires a whole event
    // batch's terminal requests under a single mutex acquisition.
    void retire_terminal_requests(std::span<const std::uint64_t> request_ids);
    // Test-only read-only diagnostics for terminal cancel-set and debugger
    // termination marker reclamation.
    std::size_t canceled_set_size_for_test() const;
    std::size_t owner_canceled_set_size_for_test() const;
    std::size_t inspector_terminated_requests_size_for_test() const;

    // ---- event direction (worker thread → owner thread) ----------------

    void set_event_notifier(EventNotifier notifier);
    // Single-worker CDP debugger hooks (must be called before start()/adopt()).
    void set_inspector_event_callback(workerlet::inspector::EventCallback cb);
    void set_inspector_attach_timeout_ms(std::uint64_t timeout_ms);
    void set_ready_timeout_for_test(std::chrono::milliseconds timeout);
    bool submit_inspector_control(std::uint64_t target_id,
                                  workerlet::protocol::InspectorControlPayload payload);
    bool submit_inspector_message(std::uint64_t target_id, std::uint32_t conn_seq,
                                  std::vector<std::uint8_t> utf8_message);
    // Must be called before start()/adopt(). These fields are Host-owned
    // metadata appended to decoded log events; the worker cannot forge them.
    void set_log_identity(std::string application_id, std::string generation_digest);
    // Drains every currently queued event into *out cleanly under one lock.
    void drain_events_into(std::vector<WorkerEvent>* out);
    // Returns consumed events / bounded <=16 KiB body buffers from the owner
    // thread back to this executor's bounded reuse pool to avoid cross-thread
    // allocator churn. Oversized buffers are released immediately.
    // Optionally pulls back recycled kBeginRequest Command objects under the
    // same non-blocking try-lock.
    void recycle_events(std::vector<WorkerEvent>& used,
                        std::vector<Command>* recycled_commands_out = nullptr,
                        std::size_t max_recycled_commands = 64);
    void recycle_body_buffer(std::vector<std::uint8_t> buf);
    // Swaps the event queue out under the mutex. The owner drains all
    // events in one call; the notifier fires on every empty→non-empty
    // transition and for the always-last kExit event.
    std::deque<WorkerEvent> drain_events();

    // ---- health / capacity ---------------------------------------------

    // READY and not exited (the owner's pool capacity signal).
    bool available() const;
    bool exited() const;
    // Requests the worker currently owns (relaxed read; see the class
    // comment for the accounting).
    std::uint64_t inflight() const;
    // Monotonic timestamps (ms) captured on READY and on data-plane activity
    // (active health probes intentionally do NOT refresh last_active_at_ms).
    std::uint64_t started_at_ms() const noexcept {
        return started_at_ms_.load(std::memory_order_acquire);
    }
    std::uint64_t last_active_at_ms() const noexcept {
        return last_active_at_ms_.load(std::memory_order_acquire);
    }

    // ---- diagnostics ----------------------------------------------------

    // WORKERLET_HOST_IPC_METRICS=1 only; zero overhead in headline runs.
    struct Metrics {
        std::atomic<std::uint64_t> commands_submitted = 0;
        std::atomic<std::uint64_t> command_batches = 0; // wake-pipe writes
        std::atomic<std::uint64_t> commands_executed = 0;
        std::atomic<std::uint64_t> flush_calls = 0;
        std::atomic<std::uint64_t> flush_eagain = 0;
        std::atomic<std::uint64_t> events_queued = 0;
        std::atomic<std::uint64_t> grant_commands = 0;
        std::atomic<std::uint64_t> credit_bytes_granted = 0;
        std::atomic<std::uint64_t> command_queue_high_water = 0;
        std::atomic<std::uint64_t> event_queue_high_water = 0;
    };
    Metrics& metrics();
    // Set before start()/adopt() by the owner (which owns the env parsing).
    void set_metrics_enabled(bool enabled);
    // Read-and-zero client deltas under the same lock that unpublishes
    // the handle before destruction. After that point this consumes the
    // retained final bank, so teardown cannot lose the last interval.
    // False means no enabled client metrics were available, or null output.
    bool snapshot_client_metrics(workerlet::ClientIpcMetrics* metrics);
    // Borrowed handle for callers already synchronized with the reaper.
    // The returned pointer does not pin the C object after this call;
    // concurrent process observation must use process_id() instead.
    workerlet_worker* worker() const;
    // Cached before the reaper thread starts. Retained after exit; reading
    // process identity never borrows the C handle from its sole owner.
    std::int64_t process_id() const noexcept { return process_id_.load(); }

  private:
    bool submit_command(Command command, bool from_dispatch);
    void retire_inflight_locked(std::uint64_t request_id);
    void retire_inflight_and_tombstone(std::uint64_t request_id);
    void clear_upgrade_tracking_for_request(std::uint64_t request_id);
    const std::uint64_t id_;
    std::uint32_t effective_channel_caps_ = 0;
    std::atomic<bool> module_worker_enabled_{false};
    std::atomic<std::uint32_t> active_tails_{0};
    workerlet::protocol::ChannelLimits channel_limits_;

    void worker_thread_main();
    bool wait_for_ready();
    bool execute_command(Command& command);
    bool batch_flush(std::size_t* flushed_bytes = nullptr);
    bool handle_worker_protocol_event(const workerlet_event& event);
    WorkerEvent acquire_event(WorkerEvent::Type type);
    WorkerEvent& acquire_event_in_batch(WorkerEvent::Type type);
    bool push_event_locked(WorkerEvent&& event);
    void queue_worker_event(WorkerEvent event);
    void flush_event_batch();
    void queue_worker_exit_event();
    bool report_runtime_failure(std::uint64_t request_id, workerlet_result result,
                                const char* operation);

    Metrics metrics_;
    // Atomic: set by the owner before start()/adopt(), but read from the
    // command path while a concurrent pool stop may be mid-start (TSan gate
    // PR-06: submit() vs set_metrics_enabled() race).
    std::atomic<bool> metrics_enabled_ = false;
    // Protected by mutex_; captured after the final IPC operation and
    // before the abortive destroy, which performs no further IPC I/O.
    workerlet::ClientIpcMetrics final_client_metrics_;
    bool final_client_metrics_valid_ = false;
    EventNotifier notifier_;
    // Exactly-once lifecycle gates.
    std::atomic<bool> started_ = false;
    std::atomic<bool> shutdown_requested_ = false;
    workerlet::WorkerExitStatus exit_status_;
    // Publication gate only: a borrowed worker() result is not pinned.
    std::atomic<bool> destroying_ = false;
    std::atomic<std::int64_t> process_id_{0};
    std::shared_ptr<WorkerCgroupLease> cgroup_lease_;

    // Bridge between the owner thread and the worker thread. Mutable: the
    // const accessors (available/exited/worker) read the state under the
    // lock while the worker thread writes it.
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::vector<Command> commands_;
    std::vector<WorkerEvent> events_;
    std::mutex recycle_mutex_;
    bool recycle_closed_ = false;
    std::vector<WorkerEvent> recycled_events_;
    std::vector<std::vector<std::uint8_t>> recycled_bodies_;
    std::vector<Command> recycled_commands_;
    bool batch_has_channel_credit_ = false;
    std::size_t channel_event_bytes_ = 0;
    std::set<std::uint32_t> live_channel_ids_;
    std::set<std::uint32_t> outbound_channel_ids_;
    std::set<std::uint64_t> outbound_dial_ids_;
#ifdef WORKERLET_HOST_NETWORKING
    std::unique_ptr<WebSocketDialer> outbound_;
#endif
    std::set<std::uint32_t> quarantined_channel_ids_;
    std::atomic<std::uint64_t> channels_{0};
    std::atomic<std::uint64_t> retained_contexts_{0};
    std::atomic<std::uint64_t> connection_owners_{0};
    std::size_t channel_command_bytes_ = 0;
    std::uint32_t next_channel_id_ = 1;
    bool command_would_block_ = false;
    bool ipc_write_pending_ = false;
    workerlet::inspector::EventCallback inspector_event_callback_;
    bool inspector_ready_ = false;
    std::uint64_t inspector_attach_timeout_ms_ = 0;
    std::chrono::milliseconds ready_timeout_ = kReadyTimeout;
    std::unordered_set<std::uint64_t> inspector_suspended_targets_;
    std::unordered_set<std::uint64_t> inspector_attached_targets_;
    bool has_unattached_suspended_target_locked() const;
    void refresh_channels();
    void publish_channels(std::uint64_t count);
    // Open-addressed power-of-2 set with backward-shift deletion for the
    // hot per-request id tracking sets (zero node allocations after reserve).
    class FlatU64Set {
      public:
        struct Slot {
            std::uint64_t key = 0;
            bool occupied = false;
        };

        bool empty() const noexcept { return size_ == 0; }
        std::size_t size() const noexcept { return size_; }

        void reserve(std::size_t count) {
            if (count == 0) {
                return;
            }
            std::size_t cap = 16;
            while (cap < count * 2) {
                cap <<= 1;
            }
            if (cap > slots_.size()) {
                rehash(cap);
            }
        }

        template <typename Fn> void for_each(Fn&& fn) const {
            for (const Slot& slot : slots_) {
                if (slot.occupied) {
                    fn(slot.key);
                }
            }
        }

        void clear() noexcept {
            for (Slot& slot : slots_) {
                slot.occupied = false;
            }
            size_ = 0;
        }

        std::size_t count(std::uint64_t key) const noexcept {
            if (size_ == 0) {
                return 0;
            }
            const std::size_t mask = slots_.size() - 1;
            std::size_t idx = hash_u64(key) & mask;
            while (slots_[idx].occupied) {
                if (slots_[idx].key == key) {
                    return 1;
                }
                idx = (idx + 1) & mask;
            }
            return 0;
        }

        bool insert(std::uint64_t key) {
            if (slots_.empty()) {
                rehash(16);
            } else if ((size_ + 1) * 10 >= slots_.size() * 7) {
                rehash(slots_.size() * 2);
            }
            const std::size_t mask = slots_.size() - 1;
            std::size_t idx = hash_u64(key) & mask;
            while (slots_[idx].occupied) {
                if (slots_[idx].key == key) {
                    return false;
                }
                idx = (idx + 1) & mask;
            }
            slots_[idx].key = key;
            slots_[idx].occupied = true;
            ++size_;
            return true;
        }

        std::size_t erase(std::uint64_t key) noexcept {
            if (size_ == 0) {
                return 0;
            }
            const std::size_t mask = slots_.size() - 1;
            std::size_t idx = hash_u64(key) & mask;
            while (slots_[idx].occupied) {
                if (slots_[idx].key == key) {
                    std::size_t hole = idx;
                    std::size_t cur = (hole + 1) & mask;
                    while (slots_[cur].occupied) {
                        const std::size_t home = hash_u64(slots_[cur].key) & mask;
                        const std::size_t dist_cur = (cur - home) & mask;
                        const std::size_t dist_hole = (hole - home) & mask;
                        if (dist_hole < dist_cur) {
                            slots_[hole] = slots_[cur];
                            hole = cur;
                        }
                        cur = (cur + 1) & mask;
                    }
                    slots_[hole].occupied = false;
                    --size_;
                    return 1;
                }
                idx = (idx + 1) & mask;
            }
            return 0;
        }

      private:
        static std::size_t hash_u64(std::uint64_t x) noexcept {
            x ^= x >> 33;
            x *= 0xff51afd7ed558ccdULL;
            x ^= x >> 33;
            x *= 0xc4ceb9fe1a85ec53ULL;
            x ^= x >> 33;
            return static_cast<std::size_t>(x);
        }

        void rehash(std::size_t new_cap) {
            std::vector<Slot> next(new_cap);
            const std::size_t mask = new_cap - 1;
            for (const Slot& slot : slots_) {
                if (!slot.occupied) {
                    continue;
                }
                std::size_t idx = hash_u64(slot.key) & mask;
                while (next[idx].occupied) {
                    idx = (idx + 1) & mask;
                }
                next[idx] = slot;
            }
            slots_.swap(next);
        }

        std::vector<Slot> slots_;
        std::size_t size_ = 0;
    };

    // Tombstones for requests the Runtime already erased (worker thread)
    // or the owner cancelled (owner thread): any queued frame for them is
    // dropped before it reaches the IPC channel.
    FlatU64Set canceled_;
    // Requests locally canceled by the owner under negotiated Module Worker
    // while awaiting wire-transmitted deterministic HTTP terminal retirement.
    FlatU64Set owner_canceled_;
    // Per-probe-ID occupancy covering all wire-transmitted health probes until
    // their exact request_id receives a deterministic HTTP terminal or fails admission.
    FlatU64Set active_probe_occupancy_ids_;
    std::atomic<std::uint32_t> active_probe_occupancy_count_{0};
    // Worker-thread-only upgrade handshake tracking for Path B2 cancel retirement.
    std::unordered_map<std::uint64_t, std::uint32_t> inflight_upgrade_channel_by_request_;
    std::unordered_map<std::uint32_t, std::uint64_t> canceled_upgrade_request_by_channel_;
    // Worker-thread-only set of exact request IDs hard-terminated by DevTools
    // Runtime.terminateExecution (reported via unforgeable Worker->Host
    // kInspectorOpRequestTerminated immediately before kError), so only the
    // actually terminated request maps to 503 while overlapping sibling app
    // errors remain 500 and wire kError flags remain frozen.
    FlatU64Set inspector_terminated_requests_;
    std::atomic<std::size_t> inspector_terminated_requests_size_{0};
    // Terminal-event tombstones acknowledged by the owner. These are
    // cleared only on the worker thread at the start of its next loop
    // iteration (after the prior local batch drained and before swapping in
    // new commands), so an already-swapped stale grant/write cannot race
    // their removal.
    std::vector<std::uint64_t> retire_pending_;
    // M2 item 6: probe state (worker thread writes, supervisor reads).
    // next_probe_id_ is the owner-thread allocator for the reserved high
    // range; the rest lives under mutex_.
    std::atomic<std::uint64_t> next_probe_id_ = kProbeRequestIdBase;
    std::atomic<bool> probe_active_{false};
    bool probe_in_flight_ = false;
    bool probe_complete_ = false;
    bool probe_healthy_ = false;
    std::int32_t probe_status_ = 0;
    std::uint64_t probe_body_bytes_ = 0;
    std::uint64_t probe_id_ = 0;
    // Inflight accounting: every begun request id, erased exactly once at
    // its terminal point. Guards the inflight_ counter against double
    // decrements (a cancel racing an already-queued RESPONSE_END).
    FlatU64Set inflight_ids_;
    std::atomic<std::uint64_t> inflight_ = 0;
    std::atomic<std::uint64_t> pending_dispatches_{0};
    // Single continuous occupancy counter covering pending_dispatches_ +
    // inflight_ so dispatch-to-inflight handoff never exposes a false-idle gap.
    std::atomic<std::uint64_t> request_claims_{0};
    std::function<void()> idle_check_hook_;
    std::function<void()> before_retry_requeue_hook_;
    std::atomic<std::uint64_t> started_at_ms_{0};
    std::atomic<std::uint64_t> last_active_at_ms_{0};
    bool ready_ = false;
    bool ready_match_ = false;
    std::string ready_error_;
    workerlet::WorkerReadyProof expected_ready_;
    std::shared_ptr<ServiceChannelBudget> channel_budget_;
    // Binding v1 §4.3: the parsed READY sandbox proof (default-constructed
    // for a baseline payload).
    workerlet::WorkerReadyProof ready_proof_;
    bool exited_ = false;
    bool exit_event_queued_ = false;
    workerlet_worker* worker_ = nullptr;
    WorkerEventSource source_;
    // Worker-thread-only event batch buffer: accumulates all events from one
    // workerlet_worker_next_event drain loop and publishes them under one mutex_.
    bool batching_events_ = false;
    bool batch_saw_activity_ = false;
    bool batch_notify_idle_ = false;
    bool batch_executed_active_ = false;
    std::vector<Command> local_commands_;
    std::vector<WorkerEvent> batch_events_;
    std::vector<WorkerEvent> local_event_pool_;
    std::vector<std::vector<std::uint8_t>> local_body_pool_;
    std::vector<std::uint64_t> batch_canceled_ids_;
    std::string log_application_id_;
    std::string log_generation_digest_;
    std::optional<std::chrono::steady_clock::time_point> shutdown_deadline_;
    std::thread worker_thread_;
};

} // namespace workerlet::host

#endif
