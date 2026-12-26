// WorkerExecutor implementation — see worker_executor.h. Owns everything that
// talks to one workerlet_worker process. Callers submit commands and drain
// events; the worker thread owns the workerlet_worker exclusively and reaps
// it (workerlet_worker_destroy) in its exit path — the only destroy site.

#include "host/worker_executor.h"
#include <stdexcept>
#include "host/websocket_dialer.h"
#include "runtime/client_channel_state.h"

#include "host/binding_compile.h"
#include "host/config.h"

#include <jansson.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

namespace workerlet::host {

namespace {

using SteadyClock = std::chrono::steady_clock;

// M2 item 6 (design §7.4): the fixed small probe response cap. A probe
// body beyond this fails the verdict regardless of status; bodies under
// the worker's initial stream window flow without any credit grant.
inline constexpr std::size_t kProbeResponseBodyCap = 4096;

void write_stderr(std::string_view message) {
    std::fwrite(message.data(), 1, message.size(), stderr);
    std::fputc('\n', stderr);
}

std::uint64_t steady_now_ms() noexcept {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now().time_since_epoch())
            .count());
}

} // namespace

bool decode_worker_log_event(const workerlet_event& event, WorkerEvent* output,
                             std::string* error) {
    if (output == nullptr || error == nullptr || event.type != WORKERLET_EVENT_LOG) {
        return false;
    }
    *output = WorkerEvent();
    output->type = WorkerEvent::Type::kLog;
    output->request_id = event.request_id;
    error->clear();
    if (event.flags == 0) {
        if (event.payload.size != 0 && event.payload.data == nullptr) {
            *error = "invalid application log payload";
            return false;
        }
        if (event.payload.size != 0) {
            output->text.assign(reinterpret_cast<const char*>(event.payload.data),
                                event.payload.size);
        }
        return true;
    }
    if (event.flags != workerlet::protocol::kFlagBindingLog || event.payload.size == 0 ||
        event.payload.data == nullptr) {
        *error = "invalid Binding log flags or payload";
        return false;
    }
    const std::uint8_t* cursor = event.payload.data;
    const std::uint8_t* end = cursor + event.payload.size;
    const auto read_string16 = [&cursor, end](std::string* value) {
        std::uint16_t size = 0;
        if (!workerlet::protocol::read_u16(&cursor, end, &size) ||
            static_cast<std::size_t>(end - cursor) < size) {
            return false;
        }
        value->assign(reinterpret_cast<const char*>(cursor), size);
        cursor += size;
        return true;
    };
    const auto read_string32 = [&cursor, end](std::string* value) {
        std::uint32_t size = 0;
        if (!workerlet::protocol::read_u32(&cursor, end, &size) ||
            static_cast<std::size_t>(end - cursor) < size) {
            return false;
        }
        value->assign(reinterpret_cast<const char*>(cursor), size);
        cursor += size;
        return true;
    };
    auto& log_extra = output->ensure_log_extra();
    if (!read_string16(&log_extra.binding_id) || !read_string16(&log_extra.log_level) ||
        !read_string32(&output->text) || !read_string32(&log_extra.log_fields_json) ||
        cursor != end || !valid_binding_id(log_extra.binding_id) ||
        (log_extra.log_level != "debug" && log_extra.log_level != "info" &&
         log_extra.log_level != "warn" && log_extra.log_level != "error") ||
        output->text.size() > 16U * 1024U || log_extra.log_fields_json.size() > 16U * 1024U ||
        log_extra.log_fields_json.size() < 2 || log_extra.log_fields_json.front() != '{' ||
        log_extra.log_fields_json.back() != '}') {
        *error = "invalid Binding log envelope";
        return false;
    }
    json_error_t json_error = {};
    json_t* fields = json_loadb(log_extra.log_fields_json.data(), log_extra.log_fields_json.size(),
                                JSON_REJECT_DUPLICATES | JSON_DECODE_ANY, &json_error);
    if (fields == nullptr || !json_is_object(fields)) {
        if (fields != nullptr) {
            json_decref(fields);
        }
        *error = "invalid Binding log fields";
        return false;
    }
    char* canonical_fields = json_dumps(fields, JSON_COMPACT | JSON_ENSURE_ASCII | JSON_SORT_KEYS);
    json_decref(fields);
    if (canonical_fields == nullptr) {
        *error = "cannot canonicalize Binding log fields";
        return false;
    }
    log_extra.log_fields_json.assign(canonical_fields);
    std::free(canonical_fields);
    if (log_extra.log_fields_json.size() > 16U * 1024U) {
        *error = "canonical Binding log fields exceed the size limit";
        return false;
    }
    log_extra.binding_log = true;
    return true;
}

WorkerExecutor::WorkerExecutor()
    : id_([] {
          static std::atomic<std::uint64_t> g_next_executor_id{1};
          return g_next_executor_id.fetch_add(1, std::memory_order_relaxed);
      }()) {
    canceled_.reserve(8);
    owner_canceled_.reserve(8);
    active_probe_occupancy_ids_.reserve(4);
    retire_pending_.reserve(8);
    inflight_ids_.reserve(8);
    commands_.reserve(8);
    local_commands_.reserve(8);
    events_.reserve(16);
    batch_events_.reserve(16);
    recycled_events_.reserve(16);
    local_event_pool_.reserve(16);
    recycled_bodies_.reserve(8);
    local_body_pool_.reserve(8);
    recycled_commands_.reserve(8);
    batch_canceled_ids_.reserve(8);
}
void WorkerExecutor::set_channel_budget(std::shared_ptr<ServiceChannelBudget> budget) {
    if (started_)
        throw std::logic_error("channel budget must be set before worker startup");
    channel_budget_ = std::move(budget);
}
WorkerExecutor::~WorkerExecutor() { stop_and_join(); }

bool WorkerExecutor::start(const WorkerFactory& factory, std::string* error) {
    if (started_.exchange(true)) {
        if (error != nullptr) {
            *error = "executor already started";
        }
        return false;
    }
    workerlet_worker* worker = nullptr;
    if (!factory(&worker, error)) {
        // The factory destroyed its own worker on failure (it never handed
        // ownership over), so there is nothing to reap and no thread to
        // join; stop_and_join() stays a safe no-op.
        return false;
    }
    expected_ready_ = factory.expected_ready;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        worker_ = worker;
        process_id_.store(workerlet_worker_pid(worker));
        cgroup_lease_ = take_worker_cgroup(worker);
    }
    if (workerlet::inspector::is_inspector_enabled(worker)) {
        workerlet::inspector::set_event_callback(
            worker, [this](const workerlet::inspector::Event& ev) {
                if (ev.kind == workerlet::inspector::EventKind::kInspectorReady) {
                    std::unique_lock<std::mutex> lock(mutex_);
                    inspector_ready_ = true;
                    cv_.notify_all();
                } else if (ev.kind == workerlet::inspector::EventKind::kPauseStateChanged) {
                    std::unique_lock<std::mutex> lock(mutex_);
                    if (ev.pause_state == workerlet::protocol::kInspectorStateWaiting ||
                        ev.pause_state == workerlet::protocol::kInspectorStatePaused) {
                        inspector_suspended_targets_.insert(ev.target_id);
                    } else {
                        inspector_suspended_targets_.erase(ev.target_id);
                    }
                    cv_.notify_all();
                } else if (ev.kind == workerlet::inspector::EventKind::kRequestTerminated) {
                    if (ev.terminated_request_id != 0) {
                        inspector_terminated_requests_.insert(ev.terminated_request_id);
                        inspector_terminated_requests_size_.store(
                            inspector_terminated_requests_.size(), std::memory_order_release);
                    }
                }
                if (inspector_event_callback_) {
                    inspector_event_callback_(ev);
                }
            });
    }
    source_.set_worker(worker);

    // The worker thread takes exclusive ownership of every further Runtime
    // API call (READY arrives through next_event).
    worker_thread_ = std::thread([this] { worker_thread_main(); });
    if (!wait_for_ready()) {
        // The worker thread owns the destroy: its exit path is the reaper,
        // and the bounded terminate backstop forces the blocking destroy to
        // finish promptly. The shutdown command wakes the blocking wait.
        stop_and_join();
        if (error != nullptr) {
            std::unique_lock<std::mutex> lock(mutex_);
            *error = ready_error_.empty() ? "worker did not become READY" : ready_error_;
        }
        return false;
    }
    return true;
}

bool WorkerExecutor::adopt(workerlet_worker* worker, std::string* error) {
    if (started_.exchange(true)) {
        if (error != nullptr) {
            *error = "executor already started";
        }
        return false;
    }
    if (worker == nullptr) {
        if (error != nullptr) {
            *error = "adopt requires a live worker";
        }
        return false;
    }
    // The adopter consumed the READY handshake (including the compatibility
    // check); ownership transfers here, and from now on destroy runs only
    // on this executor's reaper thread.
    source_.set_worker(worker);
    if (workerlet::inspector::is_inspector_enabled(worker)) {
        workerlet::inspector::set_event_callback(
            worker, [this](const workerlet::inspector::Event& ev) {
                if (ev.kind == workerlet::inspector::EventKind::kRequestTerminated &&
                    ev.terminated_request_id != 0) {
                    inspector_terminated_requests_.insert(ev.terminated_request_id);
                    inspector_terminated_requests_size_.store(inspector_terminated_requests_.size(),
                                                              std::memory_order_release);
                }
                if (inspector_event_callback_) {
                    inspector_event_callback_(ev);
                }
            });
    }
    {
        std::unique_lock<std::mutex> lock(mutex_);
        worker_ = worker;
        process_id_.store(workerlet_worker_pid(worker));
        cgroup_lease_ = take_worker_cgroup(worker);
        workerlet_protocol_info info;
        if (workerlet_worker_get_protocol_info(worker, &info, sizeof(info)) == WORKERLET_OK) {
            effective_channel_caps_ = info.effective_capabilities;
            module_worker_enabled_.store(
                (effective_channel_caps_ & WORKERLET_PROTOCOL_CAP_MODULE_WORKER) != 0,
                std::memory_order_release);
        }
        workerlet::client_channel_limits(worker, &channel_limits_);
        ready_ = true;
        ready_match_ = true;
        const std::uint64_t now_ms = steady_now_ms();
        started_at_ms_.store(now_ms, std::memory_order_release);
        last_active_at_ms_.store(now_ms, std::memory_order_release);
    }
    worker_thread_ = std::thread([this] { worker_thread_main(); });
    return true;
}

void WorkerExecutor::request_shutdown() {
    if (!shutdown_requested_.exchange(true)) {
        Command shutdown;
        shutdown.type = CommandType::kShutdown;
        submit(std::move(shutdown));
    }
}

void WorkerExecutor::stop_and_join() {
    request_shutdown();
    if (worker_thread_.joinable()) {
        worker_thread_.join();
    }
#ifdef WORKERLET_HOST_NETWORKING
    if (outbound_)
        outbound_->stop_and_join();
#endif
}

bool WorkerExecutor::submit(Command command) { return submit_command(std::move(command), false); }

void WorkerExecutor::set_inspector_event_callback(workerlet::inspector::EventCallback cb) {
    inspector_event_callback_ = std::move(cb);
}

void WorkerExecutor::set_inspector_attach_timeout_ms(std::uint64_t timeout_ms) {
    std::unique_lock<std::mutex> lock(mutex_);
    inspector_attach_timeout_ms_ = timeout_ms;
}

void WorkerExecutor::set_ready_timeout_for_test(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    ready_timeout_ = timeout;
}

bool WorkerExecutor::has_unattached_suspended_target_locked() const {
    for (const std::uint64_t target_id : inspector_suspended_targets_) {
        if (inspector_attached_targets_.find(target_id) == inspector_attached_targets_.end()) {
            return true;
        }
    }
    return false;
}

bool WorkerExecutor::submit_inspector_control(
    std::uint64_t target_id, workerlet::protocol::InspectorControlPayload payload) {
    if (payload.op == workerlet::protocol::kInspectorOpClientConnected) {
        std::unique_lock<std::mutex> lock(mutex_);
        inspector_attached_targets_.insert(target_id);
        cv_.notify_all();
    } else if (payload.op == workerlet::protocol::kInspectorOpClientDisconnected) {
        std::unique_lock<std::mutex> lock(mutex_);
        inspector_attached_targets_.erase(target_id);
        cv_.notify_all();
    }
    Command cmd;
    cmd.type = CommandType::kInspectorControl;
    cmd.inspector_target_id = target_id;
    cmd.inspector_control =
        std::make_unique<workerlet::protocol::InspectorControlPayload>(std::move(payload));
    return submit_command(std::move(cmd), false);
}

bool WorkerExecutor::submit_inspector_message(std::uint64_t target_id, std::uint32_t conn_seq,
                                              std::vector<std::uint8_t> utf8_message) {
    Command cmd;
    cmd.type = CommandType::kInspectorMessage;
    cmd.inspector_target_id = target_id;
    cmd.inspector_conn_seq = conn_seq;
    cmd.body = std::move(utf8_message);
    return submit_command(std::move(cmd), false);
}

bool WorkerExecutor::submit_begin_from_dispatch(Command command) {
    return submit_command(std::move(command), true);
}

bool WorkerExecutor::submit_command(Command command, bool from_dispatch) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (exit_event_queued_ || destroying_ || exited_) {
        if (from_dispatch)
            release_dispatch();
        return false;
    }
    if (command.type == CommandType::kBeginRequest && inflight_ids_.insert(command.request_id)) {
        if (from_dispatch)
            pending_dispatches_.fetch_sub(1, std::memory_order_acq_rel);
        else
            request_claims_.fetch_add(1, std::memory_order_acq_rel);
        inflight_.fetch_add(1, std::memory_order_acq_rel);
    } else if (from_dispatch) {
        release_dispatch();
    }
    if (command.type == CommandType::kShutdown && !shutdown_deadline_.has_value()) {
        // Start the Host 2-second grace clock immediately at request_shutdown()
        // under mutex_ so backpressured commands ahead of kShutdown cannot defer
        // the deadline, while preserving FIFO order relative to prior kCancel.
        shutdown_deadline_ = SteadyClock::now() + kShutdownGrace;
    }
    const bool was_empty = commands_.empty();
    const bool force_wake = forces_worker_wake(command.type);
    commands_.push_back(std::move(command));
    // Always invoke source_.wake() while holding mutex_ (synchronized with
    // source_.close_wake_pipe() in worker_exit). Wake unconditionally on
    // kShutdown even when commands_ is non-empty due to backpressure.
    if (was_empty || force_wake)
        source_.wake();
    if (metrics_enabled_.load(std::memory_order_relaxed)) {
        metrics_.commands_submitted.fetch_add(1, std::memory_order_relaxed);
        if (was_empty)
            metrics_.command_batches.fetch_add(1, std::memory_order_relaxed);
        const std::uint64_t size = static_cast<std::uint64_t>(commands_.size());
        std::uint64_t hw = metrics_.command_queue_high_water.load(std::memory_order_relaxed);
        while (hw < size && !metrics_.command_queue_high_water.compare_exchange_weak(
                                hw, size, std::memory_order_relaxed)) {
        }
    }
    if (!ready_)
        cv_.notify_one();
    return true;
}

bool WorkerExecutor::is_idle() const {
    const std::uint64_t claims_before = request_claims_.load(std::memory_order_acquire);
    if (idle_check_hook_) {
        idle_check_hook_();
    }
    if (claims_before != 0) {
        return false;
    }
    return request_claims_.load(std::memory_order_acquire) == 0 &&
           connection_owners_.load(std::memory_order_acquire) == 0 &&
           active_tails_.load(std::memory_order_acquire) == 0 &&
           (!module_worker_enabled_.load(std::memory_order_acquire) ||
            active_probe_occupancy_count_.load(std::memory_order_acquire) == 0);
}

void WorkerExecutor::set_idle_check_hook_for_test(std::function<void()> hook) {
    idle_check_hook_ = std::move(hook);
}

void WorkerExecutor::set_before_retry_requeue_hook_for_test(std::function<void()> hook) {
    std::unique_lock<std::mutex> lock(mutex_);
    before_retry_requeue_hook_ = std::move(hook);
}

bool WorkerExecutor::try_submit_channel(Command command) {
    const size_t limit = command.type == CommandType::kChannelData ? 16u * 1024u * 1024u - 65536
                                                                   : 16u * 1024u * 1024u;
    size_t charge = 1024;
    const auto add_charge = [&](size_t bytes) {
        if (bytes > limit - charge)
            return false;
        charge += bytes;
        return true;
    };
    if (!add_charge(command.body.size()))
        return false;
    if (command.channel_extra) {
        if (!add_charge(command.channel_extra->close_reason.size()) ||
            !add_charge(command.channel_extra->http_response.url.size()) ||
            !add_charge(command.channel_extra->http_response.status_text.size()))
            return false;
        for (const auto& header : command.channel_extra->http_response.headers)
            if (!add_charge(header.first.size()) || !add_charge(header.second.size()) ||
                !add_charge(64))
                return false;
    }
    std::unique_lock<std::mutex> lock(mutex_);
    if (exit_event_queued_ || destroying_ || exited_ || charge > limit ||
        channel_command_bytes_ > limit - charge)
        return false;
    const bool was_empty = commands_.empty();
    command.channel_charge = charge;
    commands_.push_back(std::move(command));
    channel_command_bytes_ += charge;
    if (was_empty)
        source_.wake();
    if (!ready_)
        cv_.notify_one();
    return true;
}

void WorkerExecutor::submit_probe(const std::string& url) {
    Command probe;
    probe.type = CommandType::kProbeRequest;
    probe.url = url;
    probe.probe_id = next_probe_id_.fetch_add(1, std::memory_order_relaxed);
    const std::uint64_t probe_id = probe.probe_id;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        // A fresh probe: any earlier verdict is stale (the supervisor
        // consumed or cancelled it). The worker thread clears the rest on
        // execute.
        if (exit_event_queued_ || destroying_ || exited_)
            return;
        active_probe_occupancy_ids_.insert(probe_id);
        active_probe_occupancy_count_.store(
            static_cast<std::uint32_t>(active_probe_occupancy_ids_.size()),
            std::memory_order_release);
        probe_in_flight_ = true;
        probe_active_.store(true, std::memory_order_release);
        probe_complete_ = false;
    }
    if (!submit(std::move(probe))) {
        std::unique_lock<std::mutex> lock(mutex_);
        if (active_probe_occupancy_ids_.erase(probe_id) == 1) {
            active_probe_occupancy_count_.store(
                static_cast<std::uint32_t>(active_probe_occupancy_ids_.size()),
                std::memory_order_release);
        }
        probe_in_flight_ = false;
        probe_active_.store(!active_probe_occupancy_ids_.empty(), std::memory_order_release);
    }
}

void WorkerExecutor::cancel_probe() {
    Command cancel;
    cancel.type = CommandType::kProbeCancel;
    submit(std::move(cancel));
}

ProbeState WorkerExecutor::probe_state() const {
    std::unique_lock<std::mutex> lock(mutex_);
    ProbeState state;
    state.in_flight = probe_in_flight_;
    state.complete = probe_complete_;
    state.healthy = probe_healthy_;
    state.status = probe_status_;
    state.body_bytes = probe_body_bytes_;
    return state;
}

void WorkerExecutor::retire_inflight_locked(std::uint64_t request_id) {
    if (inflight_ids_.erase(request_id) == 1) {
        inflight_.fetch_sub(1, std::memory_order_acq_rel);
        request_claims_.fetch_sub(1, std::memory_order_acq_rel);
    }
}

void WorkerExecutor::retire_inflight_and_tombstone(std::uint64_t request_id) {
    std::unique_lock<std::mutex> lock(mutex_);
    canceled_.insert(request_id);
    owner_canceled_.erase(request_id);
    retire_inflight_locked(request_id);
}

void WorkerExecutor::clear_upgrade_tracking_for_request(std::uint64_t request_id) {
    auto it = inflight_upgrade_channel_by_request_.find(request_id);
    if (it != inflight_upgrade_channel_by_request_.end()) {
        const std::uint32_t ch = it->second;
        inflight_upgrade_channel_by_request_.erase(it);
        auto cit = canceled_upgrade_request_by_channel_.find(ch);
        if (cit != canceled_upgrade_request_by_channel_.end() && cit->second == request_id) {
            canceled_upgrade_request_by_channel_.erase(cit);
        }
    }
}

void WorkerExecutor::mark_canceled(std::uint64_t request_id) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (module_worker_enabled_.load(std::memory_order_acquire)) {
        // Under negotiated Module Worker, local cancel defers inflight /
        // request_claims_ release until kCancel resolves Path A (offset == 0
        // local withdrawal) or Path B (wire-transmitted peer HTTP terminal /
        // upgrade kChannelAck(kind = 1)). If the worker already retired this
        // request (not in inflight_ids_), do not re-register a dead ID that
        // will never receive another terminal or ACK.
        if (inflight_ids_.count(request_id) == 0) {
            return;
        }
        canceled_.insert(request_id);
        owner_canceled_.insert(request_id);
        return;
    }
    canceled_.insert(request_id);
    // The inflight slot is released exactly once per begun request: the
    // first terminal point (owner cancel, or the worker-side RESPONSE_END /
    // REQUEST_TIMEOUT) wins; a cancel racing an already-queued RESPONSE_END
    // cannot double-count.
    retire_inflight_locked(request_id);
}

std::size_t WorkerExecutor::canceled_set_size_for_test() const {
    std::unique_lock<std::mutex> lock(mutex_);
    return canceled_.size();
}

std::size_t WorkerExecutor::owner_canceled_set_size_for_test() const {
    std::unique_lock<std::mutex> lock(mutex_);
    return owner_canceled_.size();
}

std::size_t WorkerExecutor::inspector_terminated_requests_size_for_test() const {
    return inspector_terminated_requests_size_.load(std::memory_order_acquire);
}

void WorkerExecutor::retire_terminal_request(std::uint64_t request_id) {
    const std::uint64_t ids[1] = {request_id};
    retire_terminal_requests(ids);
}

void WorkerExecutor::retire_terminal_requests(std::span<const std::uint64_t> request_ids) {
    if (request_ids.empty()) {
        return;
    }
    std::unique_lock<std::mutex> lock(mutex_);
    const bool was_empty = retire_pending_.empty();
    std::uint64_t erased_inflight = 0;
    for (const std::uint64_t request_id : request_ids) {
        canceled_.insert(request_id);
        owner_canceled_.erase(request_id);
        if (inflight_ids_.erase(request_id) == 1) {
            ++erased_inflight;
        }
        retire_pending_.push_back(request_id);
    }
    if (erased_inflight != 0) {
        inflight_.fetch_sub(erased_inflight, std::memory_order_acq_rel);
        request_claims_.fetch_sub(erased_inflight, std::memory_order_acq_rel);
    }
    // Anything still in the shared queue has not reached the Runtime and is
    // stale now. A command already swapped into the worker's local batch is
    // protected by canceled_ until the next loop iteration retires it.
    if (!commands_.empty()) {
        if (request_ids.size() == 1) {
            const std::uint64_t only_id = request_ids[0];
            commands_.erase(std::remove_if(commands_.begin(), commands_.end(),
                                           [only_id](const Command& command) {
                                               return command.request_id == only_id;
                                           }),
                            commands_.end());
        } else {
            commands_.erase(std::remove_if(commands_.begin(), commands_.end(),
                                           [request_ids](const Command& command) {
                                               return std::find(
                                                          request_ids.begin(), request_ids.end(),
                                                          command.request_id) != request_ids.end();
                                           }),
                            commands_.end());
        }
    }
    if (was_empty && !retire_pending_.empty() && !exit_event_queued_ && !destroying_ && !exited_) {
        // Keep the non-blocking wake inside mutex_ so it cannot race
        // source_.close_wake_pipe() on the worker exit path.
        source_.wake();
    }
}

void WorkerExecutor::set_event_notifier(EventNotifier notifier) { notifier_ = std::move(notifier); }

void WorkerExecutor::set_log_identity(std::string application_id, std::string generation_digest) {
    if (started_.load(std::memory_order_relaxed)) {
        return;
    }
    log_application_id_ = std::move(application_id);
    log_generation_digest_ = std::move(generation_digest);
}

void WorkerExecutor::drain_events_into(std::vector<WorkerEvent>* out) {
    std::unique_lock<std::mutex> lock(mutex_);
    out->clear();
    out->swap(events_);
    for (const auto& event : *out) {
        channel_event_bytes_ -= event.channel_charge;
    }
}

void WorkerExecutor::recycle_events(std::vector<WorkerEvent>& used,
                                    std::vector<Command>* recycled_commands_out,
                                    std::size_t max_recycled_commands) {
    static constexpr std::size_t kMaxRecycledEvents = 64;
    for (WorkerEvent& ev : used) {
        ev.reset_for_reuse();
    }
    {
        std::unique_lock<std::mutex> lock(recycle_mutex_, std::try_to_lock);
        if (lock.owns_lock() && !recycle_closed_) {
            if (!used.empty()) {
                const std::size_t room = recycled_events_.size() < kMaxRecycledEvents
                                             ? (kMaxRecycledEvents - recycled_events_.size())
                                             : 0;
                const std::size_t take = std::min(room, used.size());
                for (std::size_t i = 0; i < take; ++i) {
                    recycled_events_.push_back(std::move(used[i]));
                }
            }
            if (recycled_commands_out != nullptr && !recycled_commands_.empty()) {
                while (!recycled_commands_.empty() &&
                       recycled_commands_out->size() < max_recycled_commands) {
                    recycled_commands_out->push_back(std::move(recycled_commands_.back()));
                    recycled_commands_.pop_back();
                }
            }
        }
    }
    used.clear();
}

void WorkerExecutor::recycle_body_buffer(std::vector<std::uint8_t> buf) {
    static constexpr std::size_t kMaxRecycledBodies = 32;
    static constexpr std::size_t kMaxRecycledBodyBytes = 16384u;
    if (buf.capacity() == 0 || buf.capacity() > kMaxRecycledBodyBytes) {
        return;
    }
    buf.clear();
    std::unique_lock<std::mutex> lock(recycle_mutex_, std::try_to_lock);
    if (lock.owns_lock() && !recycle_closed_ && recycled_bodies_.size() < kMaxRecycledBodies) {
        recycled_bodies_.push_back(std::move(buf));
    }
}

WorkerEvent WorkerExecutor::acquire_event(WorkerEvent::Type type) {
    WorkerEvent ev;
    if (!local_event_pool_.empty()) {
        ev = std::move(local_event_pool_.back());
        local_event_pool_.pop_back();
    }
    ev.type = type;
    return ev;
}

WorkerEvent& WorkerExecutor::acquire_event_in_batch(WorkerEvent::Type type) {
    if (!local_event_pool_.empty()) {
        batch_events_.push_back(std::move(local_event_pool_.back()));
        local_event_pool_.pop_back();
    } else {
        batch_events_.emplace_back();
    }
    WorkerEvent& ev = batch_events_.back();
    ev.type = type;
    return ev;
}

std::deque<WorkerEvent> WorkerExecutor::drain_events() {
    std::vector<WorkerEvent> drained;
    drain_events_into(&drained);
    std::deque<WorkerEvent> local;
    for (auto& event : drained) {
        local.push_back(std::move(event));
    }
    return local;
}

bool WorkerExecutor::available() const {
    std::unique_lock<std::mutex> lock(mutex_);
    return ready_ && !exit_event_queued_ && !destroying_ && !exited_;
}

bool WorkerExecutor::exited() const {
    std::unique_lock<std::mutex> lock(mutex_);
    return exited_;
}

std::uint64_t WorkerExecutor::inflight() const { return inflight_.load(std::memory_order_acquire); }

std::string WorkerExecutor::cgroup_path() const {
    std::unique_lock<std::mutex> lock(mutex_);
    return cgroup_lease_ ? cgroup_lease_->path : std::string();
}

WorkerExecutor::Metrics& WorkerExecutor::metrics() { return metrics_; }

void WorkerExecutor::set_metrics_enabled(bool enabled) {
    // Relaxed: the flag is a metrics gate, and the store is ordered against
    // the mutex the readers hold (or is set before any thread exists).
    metrics_enabled_.store(enabled, std::memory_order_relaxed);
}

workerlet_worker* WorkerExecutor::worker() const {
    std::unique_lock<std::mutex> lock(mutex_);
    // This accessor only observes publication. A diagnostic reader must
    // use snapshot_client_metrics(), which holds the owner lock through
    // the actual reads instead of borrowing this pointer.
    return destroying_ ? nullptr : worker_;
}

bool WorkerExecutor::snapshot_client_metrics(workerlet::ClientIpcMetrics* metrics) {
    if (metrics == nullptr) {
        return false;
    }
    std::unique_lock<std::mutex> lock(mutex_);
    if (worker_ != nullptr && !destroying_) {
        return workerlet::client_ipc_metrics_snapshot(worker_, metrics);
    }
    return final_client_metrics_valid_ &&
           workerlet::client_ipc_metrics_drain(&final_client_metrics_, metrics);
}

workerlet::WorkerExitStatus WorkerExecutor::exit_status() const {
    std::unique_lock<std::mutex> lock(mutex_);
    return exit_status_;
}

void WorkerExecutor::worker_thread_main() {
    bool initial_notify_sent = false;
    bool shutdown_terminated = false;
    bool shutdown_prepared = false;
    for (;;) {
        // Drain command wake bytes before swapping: a command pushed before
        // this drain is either already in the queue (the swap picks it up)
        // or was pushed after the swap (its wake byte is still in the pipe
        // and wakes the poll below). Draining first keeps both orderings
        // safe.
        source_.drain_wake_bytes();
        std::optional<SteadyClock::time_point> until;
        bool post_flush_progress = false;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            // Any request already acknowledged in retire_pending_ has had all
            // stale commands purged from commands_ under mutex_, and the prior
            // local_commands_ batch is empty. Retiring those tombstones here
            // avoids a second post-batch mutex acquisition on the hot path.
            if (!retire_pending_.empty()) {
                for (const std::uint64_t request_id : retire_pending_) {
                    canceled_.erase(request_id);
                }
                retire_pending_.clear();
            }
            local_commands_.clear();
            local_commands_.swap(commands_);
            until = shutdown_deadline_;
            if (until.has_value() && SteadyClock::now() >= *until) {
                if (!shutdown_terminated && worker_) {
                    shutdown_terminated = true;
                    workerlet_worker_terminate(worker_);
                }
                // Avoid busy-spinning on a past deadline while the kernel
                // finishes closing the killed worker's IPC descriptor.
                until = SteadyClock::now() + std::chrono::milliseconds(10);
            }
            lock.unlock();
            // Pre-flush shutdown preparation (single-worker-cdp.md §7.4.4.1):
            // executed strictly before the turn's first batch_flush() and command
            // selection so offset == 0 requests are withdrawn cleanly, offset >= 1
            // partial frames finish, Lane 2 is frozen/cleared, inspector_paused is
            // lifted for accepted terminals, and op = 5 (kShutdownPrepare) enters
            // Lane 0's reserved slot before any socket write.
            if (until.has_value() && !shutdown_prepared && worker_) {
                shutdown_prepared = true;
                if (workerlet::inspector::prepare_worker_shutdown(worker_) != WORKERLET_OK) {
                    queue_worker_exit_event();
                    goto worker_exit;
                }
                if (workerlet::inspector::has_outbound_pending(worker_)) {
                    ipc_write_pending_ = true;
                }
            }
            // If the previous iteration left outbound IPC bytes pending and
            // POLLOUT just woke us, flush before running local_commands_ so
            // freed write-buffer space is immediately available to queued
            // channel, kCancel, and kShutdown commands.
            if (ipc_write_pending_) {
                if (!batch_flush()) {
                    queue_worker_exit_event();
                    goto worker_exit;
                }
            }
            size_t total_charge = 0;
            bool notify_after_batch = !initial_notify_sent;
            initial_notify_sent = true;
            bool saw_shutdown = false;
            bool any_recyclable_begin = false;
            batch_executed_active_ = false;
            command_would_block_ = false;
            for (std::size_t cmd_idx = 0; cmd_idx < local_commands_.size(); ++cmd_idx) {
                Command& command = local_commands_[cmd_idx];
                const CommandType command_type = command.type;
                const size_t charge = command.channel_charge;
                if (until.has_value() && is_dropped_on_shutdown(command_type)) {
                    // Once shutdown has been requested, drop queued/backpressured
                    // request data-plane work and Lane 2 inspector messages so they
                    // can neither start new work nor head-of-line block already-queued
                    // kCancel and kShutdown.
                    if (command_type == CommandType::kProbeRequest && command.probe_id != 0) {
                        std::unique_lock<std::mutex> drop_lock(mutex_);
                        if (active_probe_occupancy_ids_.erase(command.probe_id) == 1) {
                            active_probe_occupancy_count_.store(
                                static_cast<std::uint32_t>(active_probe_occupancy_ids_.size()),
                                std::memory_order_release);
                        }
                        if (probe_id_ == command.probe_id) {
                            probe_in_flight_ = false;
                        }
                        probe_active_.store(probe_in_flight_ ||
                                                !active_probe_occupancy_ids_.empty(),
                                            std::memory_order_release);
                    }
                    total_charge += charge;
                    continue;
                }
                if (command_type == CommandType::kBeginRequest) {
                    any_recyclable_begin = true;
                }
                if (charge > 0 || notifies_after_batch(command_type)) {
                    notify_after_batch = true;
                }
                if (command_type == CommandType::kShutdown) {
                    saw_shutdown = true;
                }
                command_would_block_ = false;
                if (!execute_command(command)) {
                    // A closed or wedged worker: fail every pending request
                    // on the io thread and reap below.
                    local_commands_.clear();
                    queue_worker_exit_event();
                    goto worker_exit;
                }
                if (command_would_block_) {
                    std::function<void()> requeue_hook;
                    {
                        std::unique_lock<std::mutex> hook_lock(mutex_);
                        requeue_hook = before_retry_requeue_hook_;
                    }
                    if (requeue_hook) {
                        requeue_hook();
                    }
                    std::unique_lock<std::mutex> retry_lock(mutex_);
                    const auto is_stale_canceled = [this](const Command& cmd) {
                        return cmd.request_id != 0 && is_request_cancelable(cmd.type) &&
                               canceled_.count(cmd.request_id) != 0;
                    };
                    // Re-queue the blocked command and remaining local tail in
                    // one atomic lock acquisition, dropping any cancelable
                    // commands for requests that were retired/canceled while
                    // this batch was running. This guarantees commands_ never
                    // re-admits a retired request_id before the next loop
                    // iteration clears retire_pending_.
                    std::vector<Command> requeued;
                    requeued.reserve((local_commands_.size() - cmd_idx) + commands_.size());
                    for (std::size_t i = cmd_idx; i < local_commands_.size(); ++i) {
                        Command& pending_cmd = local_commands_[i];
                        if (is_stale_canceled(pending_cmd)) {
                            total_charge += pending_cmd.channel_charge;
                            continue;
                        }
                        requeued.push_back(std::move(pending_cmd));
                    }
                    for (Command& newer_cmd : commands_) {
                        requeued.push_back(std::move(newer_cmd));
                    }
                    commands_.swap(requeued);
                    if (total_charge > 0) {
                        channel_command_bytes_ -= total_charge;
                        total_charge = 0;
                    }
                    break;
                }
                total_charge += charge;
            }
            if (!command_would_block_ && any_recyclable_begin) {
                std::unique_lock<std::mutex> rlock(recycle_mutex_, std::try_to_lock);
                if (rlock.owns_lock() && !recycle_closed_) {
                    static constexpr std::size_t kMaxRecycledCommands = 64;
                    for (Command& cmd : local_commands_) {
                        if (recycled_commands_.size() >= kMaxRecycledCommands) {
                            break;
                        }
                        if (cmd.type == CommandType::kBeginRequest) {
                            cmd.reset_for_reuse();
                            recycled_commands_.push_back(std::move(cmd));
                        }
                    }
                }
            }
            local_commands_.clear();
            if (batch_executed_active_) {
                last_active_at_ms_.store(steady_now_ms(), std::memory_order_release);
                batch_executed_active_ = false;
            }
            // Batch flush: every queued frame reaches the worker in one
            // write syscall instead of one per command.
            std::size_t post_batch_flushed = 0;
            if (!batch_flush(&post_batch_flushed)) {
                queue_worker_exit_event();
                goto worker_exit;
            }
            post_flush_progress = post_batch_flushed > 0;
            if (notify_after_batch && notifier_)
                notifier_(); // probes and channel commands can complete without worker events
            if (total_charge > 0 || saw_shutdown) {
                std::unique_lock<std::mutex> post_lock(mutex_);
                if (total_charge > 0) {
                    channel_command_bytes_ -= total_charge;
                }
                if (saw_shutdown) {
                    until = shutdown_deadline_;
                }
            }
        }

        // Drain every pending event; next_event returns WOULD_BLOCK when the
        // IPC channel is idle. Batch events across the full drain loop so the
        // owner wakes and acquires mutex_ once per batch instead of once per frame.
        batching_events_ = true;
        batch_saw_activity_ = false;
        batch_notify_idle_ = false;
        bool drained_any_event = false;
        bool worker_exited = false;
        const std::uint64_t inspector_rx_before =
            workerlet::inspector::inspector_rx_sequence(worker_);
        for (;;) {
            // struct_size is the size-negotiation contract of the Runtime
            // API: a value-uninitialized workerlet_event reads as garbage and
            // next_event rejects it, so zero the struct and state its size.
            workerlet_event event = {};
            event.struct_size = sizeof(event);
            const workerlet_result result = workerlet_worker_next_event(worker_, &event);
            if (result == WORKERLET_OK) {
                drained_any_event = true;
                if (!handle_worker_protocol_event(event)) {
                    worker_exited = true;
                    break;
                }
                continue;
            }
            if (result == WORKERLET_WOULD_BLOCK) {
                break;
            }
            // The IPC channel is closed or corrupt: the worker is gone.
            batching_events_ = false;
            flush_event_batch();
            queue_worker_exit_event();
            worker_exited = true;
            break;
        }
        batching_events_ = false;
        flush_event_batch();
        if (worker_exited) {
            goto worker_exit;
        }
        // Retry immediately without sleeping when a backpressured command can
        // now make progress: either worker events arrived, or batch_flush()
        // drained outbound write-buffer bytes (freeing write-queue capacity for
        // channel commands, kCancel, kShutdown, etc. without busy-spinning when
        // the write buffer was already empty).
        const bool inspector_progressed =
            workerlet::inspector::inspector_rx_sequence(worker_) != inspector_rx_before;
        if (command_would_block_ &&
            (drained_any_event || post_flush_progress || inspector_progressed)) {
            continue;
        }

        // Block until the worker IPC descriptor is readable, a command wake
        // arrives, or the shutdown deadline passes. The owner thread's wake
        // byte keeps command pickup latency at poll latency instead of a
        // polling period; the worker thread never busy-polls.
        const bool waited = ipc_write_pending_ ? source_.wait_writable_or_wake(until) !=
                                                     WorkerEventSource::WakeResult::kError
                                               : source_.wait(until);
        if (!waited) {
            queue_worker_exit_event();
            goto worker_exit;
        }
    }

worker_exit:
#ifdef WORKERLET_HOST_NETWORKING
    if (outbound_)
        outbound_->request_stop();
#endif
    // The worker thread remains the sole owner up to and including the
    // blocking destroy (§8.1: workerlet_worker_destroy runs only on the
    // owner/reaper thread). Snapshot and unpublication share the same
    // lock. The abortive destroy only closes/signals/reaps: every IPC
    // increment has happened before this final transfer.
    workerlet_worker* retired_worker = nullptr;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        destroying_ = true;
        retired_worker = worker_;
        final_client_metrics_valid_ =
            workerlet::client_ipc_metrics_snapshot(retired_worker, &final_client_metrics_);
        worker_ = nullptr;
        // A worker that died mid-probe leaves no verdict: the supervisor
        // sees in_flight=false/complete=false and treats the probe as
        // failed (the pool owns the instability decision).
        probe_in_flight_ = false;
        probe_active_.store(false, std::memory_order_release);
        probe_complete_ = false;
        active_tails_.store(0, std::memory_order_release);
        active_probe_occupancy_ids_.clear();
        active_probe_occupancy_count_.store(0, std::memory_order_release);
        owner_canceled_.clear();
    }
    inflight_upgrade_channel_by_request_.clear();
    canceled_upgrade_request_by_channel_.clear();
    source_.set_worker(nullptr);
    const workerlet::WorkerExitStatus status =
        workerlet::destroy_worker_with_status(retired_worker);
    std::shared_ptr<WorkerCgroupLease> retired_cgroup;
    std::size_t cleared_inflight = 0;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        exit_status_ = status;
        worker_ = nullptr;
        destroying_ = false;
        exited_ = true;
        // Close the wake pipe immediately under mutex_ (synchronized with
        // submit()/try_submit_channel()) so exited executors never retain OS
        // descriptors while any observer or mailbox still references them.
        source_.close_wake_pipe();
        retired_cgroup = std::move(cgroup_lease_);
        // Every request still owned by this worker is gone with it; the
        // pool sees inflight 0 and routes new work to a replacement.
        cleared_inflight = inflight_ids_.size();
        inflight_ids_.clear();
        if (cleared_inflight > 0) {
            inflight_.fetch_sub(cleared_inflight, std::memory_order_acq_rel);
            request_claims_.fetch_sub(cleared_inflight, std::memory_order_acq_rel);
        }
    }
    {
        std::unique_lock<std::mutex> rlock(recycle_mutex_);
        recycle_closed_ = true;
        std::vector<WorkerEvent>().swap(recycled_events_);
        std::vector<std::vector<std::uint8_t>>().swap(recycled_bodies_);
        std::vector<Command>().swap(recycled_commands_);
    }
    std::vector<Command>().swap(local_commands_);
    std::vector<WorkerEvent>().swap(local_event_pool_);
    std::vector<std::vector<std::uint8_t>>().swap(local_body_pool_);
    // Remove the per-worker leaf cgroup only after wait_for_child() reaped
    // the worker and cgroup.procs is empty.
    if (retired_cgroup) {
        retired_cgroup->release();
        retired_cgroup.reset();
    }
    retained_contexts_.store(0, std::memory_order_relaxed);
    publish_channels(0);
    cv_.notify_all();
    // The exit event (and its notifier) fired before the blocking destroy
    // above; this second notify carries the exited_ flip. An owner whose
    // wait predicate reads exited() state — the generation pool's
    // drain-completion check — would otherwise miss the flip: it woke on
    // the exit event, saw exited_ still false, went back to sleep, and no
    // later event ever woke it.
    if (notifier_) {
        notifier_();
    }
}

// A Runtime call failed for a reason other than a full queue: the owner and
// the Runtime disagree about the request's state (WOULD_BLOCK on admission,
// INVALID_ARGUMENT for a frame the Runtime no longer accepts). The request
// fails closed on the client side instead of leaving the owner and the
// Runtime silently out of sync. Returns false when the worker itself is
// gone, which takes the exit path and fails every pending request.
bool WorkerExecutor::report_runtime_failure(std::uint64_t request_id, workerlet_result result,
                                            const char* operation) {
    if (result == WORKERLET_CLOSED) {
        return false;
    }
    write_stderr(std::string("workerlet: worker ") + operation + " failed: " +
                 workerlet_result_string(result) + " (request " + std::to_string(request_id) + ")");
    WorkerEvent failure;
    failure.type = WorkerEvent::Type::kRequestFailure;
    failure.request_id = request_id;
    queue_worker_event(std::move(failure));
    return true;
}

bool WorkerExecutor::execute_command(Command& command) {
    if (metrics_enabled_.load(std::memory_order_relaxed)) {
        metrics_.commands_executed.fetch_add(1, std::memory_order_relaxed);
    }
    // Commands for a cancelled request are dropped before execution: the
    // worker may have already expired the request (and erased its state), so
    // a late write/end/grant frame would be rejected as an invalid IPC frame
    // and kill the worker. An explicit owner cancel removes its tombstone
    // when kCancel reaches this thread; a Runtime-terminal request removes
    // it at the safe post-batch retirement point.
    if (is_request_cancelable(command.type)) {
        std::unique_lock<std::mutex> lock(mutex_);
        if (canceled_.count(command.request_id) != 0) {
            return true;
        }
    }
    switch (command.type) {
    case CommandType::kBeginRequest: {
        if (command.upgrade_request && command.channel_id == 0) {
            if (next_channel_id_ == 0)
                return report_runtime_failure(command.request_id, WORKERLET_INVALID_ARGUMENT,
                                              "channel id exhaustion");
            command.channel_id = next_channel_id_++;
            const auto reserved = workerlet_worker_upgrade_begin(
                worker_, command.request_id, command.channel_id, command.channel_max_message);
            if (reserved != WORKERLET_OK)
                return report_runtime_failure(command.request_id, reserved, "upgrade reserve");
        }
        constexpr std::size_t kInlineHeadersCap = 32;
        workerlet_header inline_headers[kInlineHeadersCap];
        std::vector<workerlet_header> heap_headers;
        const std::size_t header_count = command.headers.size();
        workerlet_header* header_ptr = nullptr;
        if (header_count > 0) {
            if (header_count <= kInlineHeadersCap) {
                header_ptr = inline_headers;
            } else {
                heap_headers.resize(header_count);
                header_ptr = heap_headers.data();
            }
            for (std::size_t i = 0; i < header_count; ++i) {
                const std::string_view name = command.headers.name_at(i);
                const std::string_view value = command.headers.value_at(i);
                header_ptr[i] = workerlet_header{
                    {reinterpret_cast<const std::uint8_t*>(name.data()), name.size()},
                    {reinterpret_cast<const std::uint8_t*>(value.data()), value.size()},
                };
            }
        }
        workerlet_result result;
        if (command.end_request) {
            result = workerlet_worker_begin_bodyless_request(
                worker_, command.request_id, command.method.c_str(), command.url.c_str(),
                header_ptr, header_count);
        } else {
            result =
                workerlet_worker_begin_request(worker_, command.request_id, command.method.c_str(),
                                               command.url.c_str(), header_ptr, header_count);
        }
        if (result == WORKERLET_WOULD_BLOCK) {
            command_would_block_ = true;
            return true;
        }
        if (result != WORKERLET_OK) {
            if (command.upgrade_request)
                (void)workerlet_worker_channel_cancel(worker_, command.channel_id,
                                                      WORKERLET_CANCEL_REASON_LOCAL);
            {
                std::unique_lock<std::mutex> fail_lock(mutex_);
                owner_canceled_.erase(command.request_id);
                retire_inflight_locked(command.request_id);
            }
            return report_runtime_failure(command.request_id, result, "begin_request");
        }
        if (command.upgrade_request) {
            inflight_upgrade_channel_by_request_[command.request_id] = command.channel_id;
            live_channel_ids_.insert(command.channel_id);
            publish_channels(live_channel_ids_.size());
        }
        batch_executed_active_ = true;
        break;
    }
    case CommandType::kWriteRequest: {
        const workerlet_result result = workerlet_worker_write_request(
            worker_, command.request_id, command.body.data(), command.body.size());
        if (result == WORKERLET_WOULD_BLOCK) {
            // The Runtime did not consume the chunk (credit or write queue
            // full); retry the same chunk before any later request-body
            // chunk. Nothing was queued, so no flush is needed.
            command_would_block_ = true;
            return true;
        }
        if (result != WORKERLET_OK) {
            return report_runtime_failure(command.request_id, result, "write_request");
        }
        batch_executed_active_ = true;
        break;
    }
    case CommandType::kEndRequest: {
        const workerlet_result result = workerlet_worker_end_request(worker_, command.request_id);
        if (result != WORKERLET_OK) {
            return report_runtime_failure(command.request_id, result, "end_request");
        }
        batch_executed_active_ = true;
        break;
    }
    case CommandType::kCancel: {
        bool withdrawn_locally = false;
        const workerlet_result result = workerlet::cancel_request_with_disposition(
            worker_, command.request_id, &withdrawn_locally);
        if (result == WORKERLET_WOULD_BLOCK) {
            command_would_block_ = true;
            return true;
        }
        if (result == WORKERLET_CLOSED) {
            return false;
        }
        if (result != WORKERLET_OK) {
            // Cancel is best-effort: the Runtime already forgot the request
            // or the channel is wedged. Log and continue; the request is
            // gone from the owner either way.
            write_stderr(std::string("workerlet: worker cancel failed: ") +
                         workerlet_result_string(result) + " (request " +
                         std::to_string(command.request_id) + ")");
        } else if (!module_worker_enabled_.load(std::memory_order_acquire)) {
            // Legacy app-v2: the cancel reached the worker, so the tombstone
            // entry is no longer needed.
            std::unique_lock<std::mutex> lock(mutex_);
            canceled_.erase(command.request_id);
        } else if (withdrawn_locally) {
            // Negotiated Module Worker Path A (offset == 0 zero-byte local
            // withdrawal): 0 frames touched the wire and no peer terminal or
            // ACK will arrive. Release HTTP claim and any upgrade channel
            // mirror immediately in a single shot.
            const bool had_upgrade =
                inflight_upgrade_channel_by_request_.erase(command.request_id) > 0;
            if (had_upgrade) {
                refresh_channels();
            }
            {
                std::unique_lock<std::mutex> lock(mutex_);
                canceled_.erase(command.request_id);
                owner_canceled_.erase(command.request_id);
                retire_inflight_locked(command.request_id);
            }
            if (notifier_) {
                notifier_();
            }
        } else {
            // Negotiated Module Worker Path B (wire-transmitted cancel): keep
            // inflight_ids_ / request_claims_ held until deterministic peer
            // HTTP terminal (Path B1) or upgrade kChannelAck(kind = 1) (Path B2).
            auto upg = inflight_upgrade_channel_by_request_.find(command.request_id);
            if (upg != inflight_upgrade_channel_by_request_.end()) {
                canceled_upgrade_request_by_channel_[upg->second] = command.request_id;
                refresh_channels();
            }
            std::unique_lock<std::mutex> lock(mutex_);
            if (inflight_ids_.count(command.request_id) != 0) {
                canceled_.insert(command.request_id);
                owner_canceled_.insert(command.request_id);
            } else {
                canceled_.erase(command.request_id);
                owner_canceled_.erase(command.request_id);
            }
        }
        break;
    }
    case CommandType::kGrantResponseCredit: {
        if (metrics_enabled_.load(std::memory_order_relaxed)) {
            metrics_.grant_commands.fetch_add(1, std::memory_order_relaxed);
            metrics_.credit_bytes_granted.fetch_add(command.credit, std::memory_order_relaxed);
        }
        const workerlet_result result =
            workerlet_worker_grant_response_credit(worker_, command.request_id, command.credit);
        if (result == WORKERLET_WOULD_BLOCK) {
            command_would_block_ = true;
            return true;
        }
        if (result != WORKERLET_OK) {
            // Grants are only submitted for requests whose response has not
            // ended (see the write completion guard) and dropped by the
            // tombstone once a request ends or is cancelled, so any other
            // rejection is a genuine owner/Runtime state mismatch.
            return report_runtime_failure(command.request_id, result, "grant_response_credit");
        }
        break;
    }
    case CommandType::kChannelData:
    case CommandType::kChannelGrant:
    case CommandType::kChannelClose:
    case CommandType::kChannelCancel:
    case CommandType::kChannelConfirm: {
        workerlet::ChannelEntry entry;
        if (!command.channel_id && command.type == CommandType::kChannelConfirm) {
            bool cancelled = false;
            if (!workerlet::client_pending_dial(worker_, command.dial_id, &entry, &cancelled) ||
                !cancelled)
                return true;
        } else if (!workerlet::client_channel_snapshot(worker_, command.channel_id, &entry))
            return true;
        const auto& host = entry.direction[0];
        const auto& peer = entry.direction[1];
        if (command.type != CommandType::kChannelConfirm &&
            (host.close_sent || host.terminal_sent ||
             entry.phase == workerlet::ChannelPhase::Cancelling))
            return true;
        workerlet_result result = WORKERLET_INVALID_ARGUMENT;
        switch (command.type) {
        case CommandType::kChannelData:
            result = workerlet_worker_channel_send(worker_, command.channel_id, command.body.data(),
                                                   command.body.size(), command.channel_flags);
            break;
        case CommandType::kChannelGrant:
            result =
                workerlet_worker_channel_grant(worker_, command.channel_id, command.channel_credit);
            break;
        case CommandType::kChannelClose: {
            const std::string_view reason = command.close_reason_view();
            result = workerlet_worker_channel_close_bytes(
                worker_, command.channel_id, command.close_kind, command.close_code,
                reinterpret_cast<const uint8_t*>(reason.data()), reason.size());
            break;
        }
        case CommandType::kChannelCancel:
            result =
                workerlet_worker_channel_cancel(worker_, command.channel_id, command.channel_flags);
            break;
        case CommandType::kChannelConfirm:
            if (command.channel_id && (!peer.terminal_sent || host.terminal_ack_sent))
                return true;
            result = workerlet_worker_channel_confirm(worker_, command.channel_id, command.dial_id,
                                                      command.channel_flags);
            break;
        default:
            break;
        }
        if (result == WORKERLET_WOULD_BLOCK) {
            command_would_block_ = true;
            return true;
        }
        if (result != WORKERLET_OK)
            return false;
        refresh_channels();
        batch_executed_active_ = true;
        break;
    }
    case CommandType::kDialAccept:
    case CommandType::kDialReject: {
        workerlet::ChannelEntry entry;
        bool cancelled = false, unresolved = false;
        if (!workerlet::client_pending_dial(worker_, command.dial_id, &entry, &cancelled,
                                            &unresolved) ||
            cancelled || !unresolved)
            return true;
        uint32_t rejection = 8;
        const bool capacity =
            live_channel_ids_.size() >= channel_limits_.max_channels ||
            workerlet::client_dial_must_reject(worker_, command.dial_id, &rejection);
        if (command.type == CommandType::kDialAccept && (capacity || !next_channel_id_)) {
            command.type = CommandType::kDialReject;
            command.channel_flags = rejection;
            command.ensure_channel_extra().close_reason =
                "WebSocket worker channel capacity exhausted";
        }
        const bool accepting = command.type == CommandType::kDialAccept;
        const uint32_t assigned = accepting ? next_channel_id_ : 0;
        workerlet_result result;
        if (accepting && command.fetch_upgrade && command.channel_extra) {
            const auto& http_response = command.channel_extra->http_response;
            std::vector<workerlet_header> headers;
            headers.reserve(http_response.headers.size());
            for (const auto& header : http_response.headers)
                headers.push_back(
                    {{reinterpret_cast<const uint8_t*>(header.first.data()), header.first.size()},
                     {reinterpret_cast<const uint8_t*>(header.second.data()),
                      header.second.size()}});
            workerlet_fetch_upgrade_response response{};
            response.struct_size = sizeof(response);
            response.version = WORKERLET_FETCH_UPGRADE_RESPONSE_VERSION;
            response.status = http_response.status;
            response.redirected = http_response.redirected;
            response.status_text = {
                reinterpret_cast<const uint8_t*>(http_response.status_text.data()),
                http_response.status_text.size()};
            response.url = {reinterpret_cast<const uint8_t*>(http_response.url.data()),
                            http_response.url.size()};
            response.headers = headers.data();
            response.header_count = headers.size();
            result = workerlet_worker_dial_accept_http(worker_, command.dial_id, assigned,
                                                       command.channel_max_message, &response);
        } else if (accepting)
            result = workerlet_worker_dial_accept(worker_, command.dial_id, assigned,
                                                  command.channel_max_message,
                                                  command.close_reason_cstr());
        else
            result = workerlet_worker_dial_reject(worker_, command.dial_id, command.channel_flags,
                                                  command.close_reason_cstr());
        if (result == WORKERLET_WOULD_BLOCK) {
            command_would_block_ = true;
            return true;
        }
        if (result != WORKERLET_OK)
            return false;
        if (accepting) {
            ++next_channel_id_;
            live_channel_ids_.insert(assigned);
            outbound_channel_ids_.insert(assigned);
        }
        WorkerEvent ready;
        ready.type = WorkerEvent::Type::kChannelReady;
        ready.outbound = true;
        ready.dial_id = command.dial_id;
        ready.channel_id = assigned;
        queue_worker_event(std::move(ready));
        refresh_channels();
        break;
    }
    case CommandType::kShutdown: {
        const workerlet_result result = workerlet_worker_shutdown(worker_);
        if (result == WORKERLET_WOULD_BLOCK) {
            command_would_block_ = true;
            return true;
        }
        if (result == WORKERLET_CLOSED) {
            return false;
        }
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (!shutdown_deadline_.has_value()) {
                shutdown_deadline_ = SteadyClock::now() + kShutdownGrace;
            }
        }
        break;
    }
    case CommandType::kProbeRequest: {
        // M2 item 6: one bodyless GET against the App's healthCheck path.
        // The probe id is owner-allocated from the reserved high range, so
        // it never collides with a data-plane id; the response events are
        // folded into probe_state() in handle_worker_protocol_event and
        // never reach the pool's event queue.
        const workerlet_result result = workerlet_worker_begin_bodyless_request(
            worker_, command.probe_id, "GET", command.url.c_str(), nullptr, 0);
        {
            std::unique_lock<std::mutex> lock(mutex_);
            probe_id_ = command.probe_id;
            probe_in_flight_ = true;
            probe_active_.store(true, std::memory_order_release);
            probe_complete_ = false;
            probe_status_ = 0;
            probe_body_bytes_ = 0;
        }
        if (result != WORKERLET_OK) {
            // A failed probe delivery is a failed verdict (the supervisor
            // sees complete=false with in_flight=false after the clear
            // below). Never queue a kRequestFailure for the probe — it is
            // not a data-plane request and the listener would reject it.
            // Admission failure never strands probe occupancy.
            std::unique_lock<std::mutex> lock(mutex_);
            if (active_probe_occupancy_ids_.erase(command.probe_id) == 1) {
                active_probe_occupancy_count_.store(
                    static_cast<std::uint32_t>(active_probe_occupancy_ids_.size()),
                    std::memory_order_release);
            }
            probe_in_flight_ = false;
            probe_active_.store(!active_probe_occupancy_ids_.empty(), std::memory_order_release);
            lock.unlock();
            if (result == WORKERLET_CLOSED) {
                return false; // the worker is gone; the exit path reaps it
            }
            write_stderr(std::string("workerlet: worker probe failed: ") +
                         workerlet_result_string(result));
        }
        break;
    }
    case CommandType::kProbeCancel: {
        bool outstanding = false;
        std::uint64_t probe_id = 0;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            outstanding = probe_in_flight_;
            probe_id = probe_id_;
        }
        bool withdrawn_locally = false;
        if (outstanding) {
            const workerlet_result cancel_res =
                workerlet::cancel_request_with_disposition(worker_, probe_id, &withdrawn_locally);
            if (cancel_res == WORKERLET_WOULD_BLOCK) {
                command_would_block_ = true;
                return true;
            }
            if (cancel_res == WORKERLET_CLOSED) {
                return false;
            }
        }
        {
            std::unique_lock<std::mutex> lock(mutex_);
            probe_in_flight_ = false;
            probe_complete_ = false;
            if (!outstanding || withdrawn_locally ||
                !module_worker_enabled_.load(std::memory_order_acquire)) {
                if (probe_id != 0 && active_probe_occupancy_ids_.erase(probe_id) == 1) {
                    active_probe_occupancy_count_.store(
                        static_cast<std::uint32_t>(active_probe_occupancy_ids_.size()),
                        std::memory_order_release);
                }
            }
            probe_active_.store(!active_probe_occupancy_ids_.empty(), std::memory_order_release);
        }
        break;
    }
    case CommandType::kInspectorControl: {
        if (!command.inspector_control) {
            break;
        }
        const workerlet_result result = workerlet::inspector::send_control(
            worker_, command.inspector_target_id, *command.inspector_control);
        if (result == WORKERLET_WOULD_BLOCK) {
            command_would_block_ = true;
            return true;
        }
        if (result == WORKERLET_CLOSED) {
            return !workerlet::inspector::is_inspector_enabled(worker_) ||
                   shutdown_requested_.load(std::memory_order_acquire);
        }
        break;
    }
    case CommandType::kInspectorMessage: {
        if (command.body.empty()) {
            break;
        }
        const workerlet_result result = workerlet::inspector::send_message(
            worker_, command.inspector_target_id, command.inspector_conn_seq, command.body.data(),
            command.body.size());
        if (result == WORKERLET_WOULD_BLOCK) {
            command_would_block_ = true;
            return true;
        }
        if (result == WORKERLET_CLOSED) {
            return shutdown_requested_.load(std::memory_order_acquire);
        }
        break;
    }
    }
    // Frames were queued; the caller (worker thread main loop) batches the
    // flush across all commands of this batch.
    return true;
}

// batch_flush sends every queued frame that the current command batch
// produced. It is called once per command drain, not per command, so a
// batch of N GET requests produces one write syscall instead of N.
bool WorkerExecutor::batch_flush(std::size_t* flushed_bytes) {
    const workerlet_result result = workerlet::client_flush_nonblocking(worker_, flushed_bytes);
    ipc_write_pending_ = result == WORKERLET_WOULD_BLOCK;
    if (result == WORKERLET_OK || result == WORKERLET_WOULD_BLOCK) {
        // WOULD_BLOCK is fine — the frames are in the worker's input buffer;
        // the next batch's poll/wait will drain and flush more.
        return true;
    }
    write_stderr(std::string("workerlet: worker batch flush failed: ") +
                 workerlet_result_string(result));
    return false;
}

void WorkerExecutor::publish_channels(std::uint64_t count) {
    channels_.store(count, std::memory_order_relaxed);
    connection_owners_.store(count + retained_contexts_.load(std::memory_order_relaxed),
                             std::memory_order_release);
}

void WorkerExecutor::refresh_channels() {
    for (auto it = live_channel_ids_.begin(); it != live_channel_ids_.end();) {
        if (!workerlet::client_channel_snapshot(worker_, *it, nullptr)) {
            quarantined_channel_ids_.erase(*it);
            outbound_channel_ids_.erase(*it);
            it = live_channel_ids_.erase(it);
        } else
            ++it;
    }
    size_t pending_count = 0;
    for (auto it = outbound_dial_ids_.begin(); it != outbound_dial_ids_.end();) {
        workerlet::ChannelEntry entry;
        if (!workerlet::client_pending_dial(worker_, *it, &entry))
            it = outbound_dial_ids_.erase(it);
        else {
            if (!entry.channel_id)
                ++pending_count;
            ++it;
        }
    }
    publish_channels(live_channel_ids_.size() + pending_count);
}

bool WorkerExecutor::handle_worker_protocol_event(const workerlet_event& event) {
    // Stage M4 (module-worker-runtime.md §5.3): consume WORKERLET_EVENT_TAIL_LIFECYCLE
    // strictly BEFORE the health probe filter so probe-initiated waitUntil tails
    // still update active_tails_ and wake GenerationPool::pump_loop.
    if (event.type == WORKERLET_EVENT_TAIL_LIFECYCLE) {
        active_tails_.store(event.credit, std::memory_order_release);
        if (event.request_id < kProbeRequestIdBase) {
            if (batching_events_) {
                batch_saw_activity_ = true;
            } else {
                last_active_at_ms_.store(steady_now_ms(), std::memory_order_release);
            }
        }
        if (notifier_) {
            notifier_();
        }
        return true;
    }
    // M2 item 6 + Stage M4 per-ID probe occupancy: fold probe response events
    // into probe_state() on the worker thread. Probe ids live in the reserved
    // high range (>= kProbeRequestIdBase), so no data-plane event can match
    // them; late terminals from an older timed-out probe erase ONLY their own
    // probe_id from active_probe_occupancy_ids_ and never disturb a newer probe.
    if (event.request_id >= kProbeRequestIdBase && probe_active_.load(std::memory_order_acquire)) {
        bool notify_probe = false;
        const bool is_probe_terminal = event.type == WORKERLET_EVENT_RESPONSE_END ||
                                       event.type == WORKERLET_EVENT_REQUEST_TIMEOUT ||
                                       event.type == WORKERLET_EVENT_ERROR;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (probe_in_flight_ && event.request_id == probe_id_) {
                const bool was_complete = probe_complete_;
                switch (event.type) {
                case WORKERLET_EVENT_RESPONSE_HEAD:
                    probe_status_ = static_cast<std::int32_t>(event.status);
                    break;
                case WORKERLET_EVENT_RESPONSE_BODY:
                    probe_body_bytes_ += event.payload.size;
                    if (probe_body_bytes_ > kProbeResponseBodyCap) {
                        // §7.4: the fixed small response cap is a protocol
                        // failure; the verdict fails and the supervisor
                        // cancels the outstanding request.
                        probe_complete_ = true;
                        probe_healthy_ = false;
                    }
                    break;
                case WORKERLET_EVENT_RESPONSE_END:
                    probe_complete_ = true;
                    probe_healthy_ = probe_status_ >= 200 && probe_status_ <= 299 &&
                                     probe_body_bytes_ <= kProbeResponseBodyCap;
                    break;
                case WORKERLET_EVENT_REQUEST_TIMEOUT:
                case WORKERLET_EVENT_ERROR:
                    probe_complete_ = true;
                    probe_healthy_ = false;
                    break;
                default:
                    break;
                }
                if (!was_complete && probe_complete_) {
                    notify_probe = true;
                }
            }
            if (is_probe_terminal) {
                if (active_probe_occupancy_ids_.erase(event.request_id) == 1) {
                    active_probe_occupancy_count_.store(
                        static_cast<std::uint32_t>(active_probe_occupancy_ids_.size()),
                        std::memory_order_release);
                    notify_probe = true;
                }
                probe_active_.store(probe_in_flight_ || !active_probe_occupancy_ids_.empty(),
                                    std::memory_order_release);
            }
        }
        if (notify_probe && notifier_) {
            notifier_();
        }
        return true;
    }
    switch (event.type) {
    case WORKERLET_EVENT_READY: {
        // GLM T08: capture the negotiated channel capability set (the
        // client already split and stripped the v4 tail; the typed
        // getter is the only reader). Zero = channels unavailable.
        {
            workerlet_protocol_info protocol_info;
            if (workerlet_worker_get_protocol_info(worker_, &protocol_info,
                                                   sizeof(protocol_info)) == WORKERLET_OK) {
                effective_channel_caps_ = protocol_info.effective_capabilities;
                module_worker_enabled_.store(
                    (effective_channel_caps_ & WORKERLET_PROTOCOL_CAP_MODULE_WORKER) != 0,
                    std::memory_order_release);
                workerlet::client_channel_limits(worker_, &channel_limits_);
            }
        }
        // §4.3: the payload is the 71-byte compatibility id plus, for
        // workers with bindings, the sandbox proof. The id prefix must
        // match exactly; a malformed extension fails the ready match.
        workerlet::WorkerReadyProof proof;
        std::string compat_id;
        std::string proof_error;
        const std::vector<uint8_t> ready_payload(event.payload.data,
                                                 event.payload.data + event.payload.size);
        const bool parsed =
            workerlet::parse_ready_proof(ready_payload, &compat_id, &proof, &proof_error);
        workerlet_build_info info;
        workerlet_build_info_init(&info);
        const workerlet_result result = workerlet_runtime_build_info(&info);
        bool match = false;
        std::string ready_error = proof_error;
        if (parsed && result == WORKERLET_OK && info.compatibility_id != nullptr) {
            match = workerlet::host::verify_worker_ready(ready_payload, info.compatibility_id,
                                                         expected_ready_, &ready_error);
        }
        std::unique_lock<std::mutex> lock(mutex_);
        ready_ = true;
        ready_match_ = match;
        ready_error_ = match ? std::string() : ready_error;
        ready_proof_ = proof;
        if (match) {
            const std::uint64_t now_ms = steady_now_ms();
            started_at_ms_.store(now_ms, std::memory_order_release);
            last_active_at_ms_.store(now_ms, std::memory_order_release);
        }
        cv_.notify_all();
        return true;
    }
    case WORKERLET_EVENT_CONNECTION_LIFETIME:
        retained_contexts_.store(event.credit, std::memory_order_relaxed);
        publish_channels(channels_.load(std::memory_order_relaxed));
        if (notifier_)
            notifier_();
        return true;
    case WORKERLET_EVENT_REQUEST_CREDIT: {
        if (batching_events_) {
            WorkerEvent& worker_event = acquire_event_in_batch(WorkerEvent::Type::kRequestCredit);
            worker_event.request_id = event.request_id;
            worker_event.credit = event.credit;
        } else {
            WorkerEvent worker_event = acquire_event(WorkerEvent::Type::kRequestCredit);
            worker_event.request_id = event.request_id;
            worker_event.credit = event.credit;
            queue_worker_event(std::move(worker_event));
        }
        return true;
    }
    case WORKERLET_EVENT_RESPONSE_HEAD: {
        auto populate_head = [&](WorkerEvent& dst) {
            dst.request_id = event.request_id;
            dst.status = static_cast<std::uint16_t>(event.status);
            dst.upgrade = (event.flags & WORKERLET_RESPONSE_HEAD_FLAG_UPGRADE) != 0;
            dst.channel_id = dst.upgrade ? event.credit : 0;
            if (dst.upgrade) {
                clear_upgrade_tracking_for_request(event.request_id);
                retire_inflight_and_tombstone(event.request_id);
            }
            if (dst.upgrade || !live_channel_ids_.empty() || !outbound_dial_ids_.empty()) {
                refresh_channels();
            }
            dst.fixed_body = (event.flags & WORKERLET_RESPONSE_HEAD_FLAG_FIXED_BODY) != 0;
            dst.fixed_body_size = dst.fixed_body ? event.credit : 0;
            // Single-pass O(N) decode of the already-validated ResponseHead block:
            // [u16 status_text_len][status_text][u16 count][{u16 klen, k, u32 vlen, v}*].
            if (event.payload.data != nullptr && event.payload.size >= sizeof(std::uint16_t) * 2) {
                const std::uint8_t* cursor = event.payload.data;
                const std::uint8_t* end = cursor + event.payload.size;
                std::uint16_t status_text_size = 0;
                std::uint16_t count = 0;
                if (workerlet::protocol::read_u16(&cursor, end, &status_text_size) &&
                    static_cast<std::size_t>(end - cursor) >= status_text_size) {
                    cursor += status_text_size;
                    if (workerlet::protocol::read_u16(&cursor, end, &count)) {
                        dst.headers.reserve(count, static_cast<std::size_t>(end - cursor));
                        for (std::size_t index = 0; index < count; ++index) {
                            std::uint16_t name_size = 0;
                            std::uint32_t value_size = 0;
                            if (!workerlet::protocol::read_u16(&cursor, end, &name_size) ||
                                static_cast<std::size_t>(end - cursor) < name_size) {
                                break;
                            }
                            const char* name_ptr = reinterpret_cast<const char*>(cursor);
                            cursor += name_size;
                            if (!workerlet::protocol::read_u32(&cursor, end, &value_size) ||
                                static_cast<std::uint64_t>(end - cursor) < value_size) {
                                break;
                            }
                            const char* value_ptr = reinterpret_cast<const char*>(cursor);
                            cursor += value_size;
                            dst.headers.append(std::string_view(name_ptr, name_size),
                                               std::string_view(value_ptr, value_size));
                        }
                    }
                }
            }
        };
        if (batching_events_) {
            populate_head(acquire_event_in_batch(WorkerEvent::Type::kResponseHead));
        } else {
            WorkerEvent local_ev = acquire_event(WorkerEvent::Type::kResponseHead);
            populate_head(local_ev);
            queue_worker_event(std::move(local_ev));
        }
        return true;
    }
    case WORKERLET_EVENT_CHANNEL_DIAL: {
#ifdef WORKERLET_HOST_NETWORKING
        if (!outbound_) {
            workerlet::EgressPolicy authority;
            if (!workerlet::client_egress_snapshot(worker_, &authority))
                return false;
            WebSocketDialerOptions options;
            options.budget = channel_budget_;
            outbound_ = std::make_unique<WebSocketDialer>(
                std::move(authority), channel_limits_,
                [this](Command command) { return try_submit_channel(std::move(command)); },
                [this](size_t bytes) {
                    std::unique_lock<std::mutex> lock(mutex_);
                    channel_event_bytes_ -= bytes;
                },
                std::move(options));
        }
#endif
        workerlet::protocol::ChannelOpenPayload open;
        std::string error;
        if (!workerlet::protocol::decode_channel_open(event.payload.data, event.payload.size, &open,
                                                      &error, effective_channel_caps()))
            return false;
        outbound_dial_ids_.insert(open.dial_id);
        WorkerEvent output;
        output.type = WorkerEvent::Type::kChannelDial;
        output.outbound = true;
        output.dial_id = open.dial_id;
        output.channel_max_message = open.max_message_bytes;
        output.channel_kind = open.channel_kind;
        output.text = std::move(open.url);
        auto& dial_extra = output.ensure_dial_extra();
        dial_extra.http_request = std::move(open.http_request);
        dial_extra.protocols = std::move(open.protocols);
        output.dial_refused =
            workerlet::client_dial_must_reject(worker_, open.dial_id, &output.channel_flags);
        if (output.channel_kind == workerlet::protocol::kChannelKindFetchUpgrade) {
            size_t charge = output.text.size() + 1024;
            for (const auto& header : dial_extra.http_request.headers)
                charge += header.first.size() + header.second.size() + 64;
            bool exhausted;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                exhausted = charge > 16u * 1024u * 1024u ||
                            channel_event_bytes_ > 16u * 1024u * 1024u - charge;
                if (!exhausted) {
                    channel_event_bytes_ += charge;
                    output.channel_charge = charge;
                }
            }
            if (exhausted) {
                Command rejected;
                rejected.type = CommandType::kDialReject;
                rejected.dial_id = open.dial_id;
                rejected.channel_flags = 8;
                rejected.ensure_channel_extra().close_reason = "HTTP upgrade event queue exhausted";
                return execute_command(rejected);
            }
        }
#ifndef WORKERLET_HOST_NETWORKING
        Command rejected;
        rejected.type = CommandType::kDialReject;
        rejected.dial_id = open.dial_id;
        rejected.channel_flags = 8;
        rejected.ensure_channel_extra().close_reason = "Host WebSocket networking is unavailable";
        if (!execute_command(rejected))
            return false;
#endif
        queue_worker_event(std::move(output));
        refresh_channels();
        return true;
    }
    case WORKERLET_EVENT_CHANNEL_DATA:
    case WORKERLET_EVENT_CHANNEL_CREDIT:
    case WORKERLET_EVENT_CHANNEL_CLOSE:
    case WORKERLET_EVENT_CHANNEL_CANCEL:
    case WORKERLET_EVENT_CHANNEL_ACK: {
        workerlet_channel_event view;
        workerlet_channel_event_init(&view);
        if (workerlet_channel_event_decode(&event, &view, sizeof(view)) != WORKERLET_OK)
            return false;
        WorkerEvent output;
        output.channel_id = view.channel_id;
        output.dial_id = view.dial_id;
        output.outbound =
            outbound_channel_ids_.count(view.channel_id) || outbound_dial_ids_.count(view.dial_id);
        output.channel_flags = event.flags;
        output.channel_credit = view.credit;
        output.close_kind = view.close_kind;
        output.close_code = view.code;
        if (view.diagnostic.size)
            output.text.assign(reinterpret_cast<const char*>(view.diagnostic.data),
                               view.diagnostic.size);
        if (event.type == WORKERLET_EVENT_CHANNEL_DATA) {
            if (quarantined_channel_ids_.count(view.channel_id))
                return true;
            bool exhausted = false;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                const size_t charge = view.message.size + 1024;
                exhausted = charge > 16u * 1024u * 1024u ||
                            channel_event_bytes_ > 16u * 1024u * 1024u - charge;
                if (!exhausted)
                    channel_event_bytes_ += charge;
            }
            if (exhausted) {
                // Stop only this producer. The owner's bounded terminal
                // event will close its network socket and release its pin.
                Command cancel;
                cancel.type = CommandType::kChannelCancel;
                cancel.channel_id = view.channel_id;
                cancel.channel_flags = WORKERLET_CANCEL_REASON_RESOURCE_LIMITS;
                quarantined_channel_ids_.insert(view.channel_id);
                if (!execute_command(cancel))
                    return false;
                output.type = WorkerEvent::Type::kChannelCancel;
            } else {
                output.type = WorkerEvent::Type::kChannelData;
                output.channel_charge = view.message.size + 1024;
                output.body.assign(view.message.data, view.message.data + view.message.size);
            }
        } else if (event.type == WORKERLET_EVENT_CHANNEL_CREDIT) {
            output.type = WorkerEvent::Type::kChannelCredit;
            if (batching_events_) {
                batch_has_channel_credit_ = true;
            }
        } else if (event.type == WORKERLET_EVENT_CHANNEL_CLOSE)
            output.type = WorkerEvent::Type::kChannelClose;
        else if (event.type == WORKERLET_EVENT_CHANNEL_CANCEL)
            output.type = WorkerEvent::Type::kChannelCancel;
        else {
            output.type = WorkerEvent::Type::kChannelAck;
            if (workerlet_channel_ack_kind(&event, &output.ack_kind) != WORKERLET_OK)
                return false;
            if (output.ack_kind == workerlet::protocol::kAckCancel) {
                auto cit = canceled_upgrade_request_by_channel_.find(view.channel_id);
                if (cit != canceled_upgrade_request_by_channel_.end()) {
                    const std::uint64_t retired_req_id = cit->second;
                    canceled_upgrade_request_by_channel_.erase(cit);
                    inflight_upgrade_channel_by_request_.erase(retired_req_id);
                    {
                        std::unique_lock<std::mutex> lock(mutex_);
                        canceled_.erase(retired_req_id);
                        owner_canceled_.erase(retired_req_id);
                        retire_inflight_locked(retired_req_id);
                    }
                    if (batching_events_) {
                        batch_notify_idle_ = true;
                    } else if (notifier_) {
                        notifier_();
                    }
                }
            }
        }
#ifndef WORKERLET_HOST_NETWORKING
        if (output.outbound && event.type == WORKERLET_EVENT_CHANNEL_CANCEL && !view.channel_id) {
            Command confirmation;
            confirmation.type = CommandType::kChannelConfirm;
            confirmation.dial_id = view.dial_id;
            confirmation.channel_flags = 1;
            if (!execute_command(confirmation))
                return false;
        }
#endif
        refresh_channels();
        if (batching_events_) {
            batch_saw_activity_ = true;
        } else {
            last_active_at_ms_.store(steady_now_ms(), std::memory_order_release);
        }
        queue_worker_event(std::move(output));
        return true;
    }
    case WORKERLET_EVENT_RESPONSE_BODY: {
        if (batching_events_) {
            batch_saw_activity_ = true;
            WorkerEvent& dst = acquire_event_in_batch(WorkerEvent::Type::kResponseBody);
            dst.request_id = event.request_id;
            if (dst.body.capacity() < event.payload.size && !local_body_pool_.empty()) {
                std::size_t pick = local_body_pool_.size() - 1;
                for (std::size_t i = 0; i < local_body_pool_.size(); ++i) {
                    if (local_body_pool_[i].capacity() >= event.payload.size) {
                        pick = i;
                        break;
                    }
                }
                dst.body = std::move(local_body_pool_[pick]);
                if (pick + 1 != local_body_pool_.size()) {
                    local_body_pool_[pick] = std::move(local_body_pool_.back());
                }
                local_body_pool_.pop_back();
            }
            dst.body.assign(event.payload.data, event.payload.data + event.payload.size);
        } else {
            last_active_at_ms_.store(steady_now_ms(), std::memory_order_release);
            WorkerEvent worker_event = acquire_event(WorkerEvent::Type::kResponseBody);
            worker_event.request_id = event.request_id;
            worker_event.body.assign(event.payload.data, event.payload.data + event.payload.size);
            queue_worker_event(std::move(worker_event));
        }
        return true;
    }
    case WORKERLET_EVENT_RESPONSE_END: {
        if (inspector_terminated_requests_.erase(event.request_id) == 1) {
            inspector_terminated_requests_size_.store(inspector_terminated_requests_.size(),
                                                      std::memory_order_release);
        }
        clear_upgrade_tracking_for_request(event.request_id);
        if (module_worker_enabled_.load(std::memory_order_acquire)) {
            bool suppressed_owner_cancel = false;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                if (owner_canceled_.erase(event.request_id) == 1) {
                    canceled_.erase(event.request_id);
                    retire_inflight_locked(event.request_id);
                    suppressed_owner_cancel = true;
                }
            }
            if (suppressed_owner_cancel) {
                if (batching_events_) {
                    batch_notify_idle_ = true;
                } else if (notifier_) {
                    notifier_();
                }
                return true;
            }
        }
        if (batching_events_) {
            batch_saw_activity_ = true;
            batch_canceled_ids_.push_back(event.request_id);
            acquire_event_in_batch(WorkerEvent::Type::kResponseEnd).request_id = event.request_id;
        } else {
            last_active_at_ms_.store(steady_now_ms(), std::memory_order_release);
            retire_inflight_and_tombstone(event.request_id);
            WorkerEvent worker_event = acquire_event(WorkerEvent::Type::kResponseEnd);
            worker_event.request_id = event.request_id;
            queue_worker_event(std::move(worker_event));
        }
        return true;
    }
    case WORKERLET_EVENT_LOG: {
        WorkerEvent worker_event;
        std::string log_error;
        if (!decode_worker_log_event(event, &worker_event, &log_error)) {
            write_stderr(std::string("workerlet: ") + log_error);
            return false;
        }
        auto& log_extra = worker_event.ensure_log_extra();
        log_extra.application_id = log_application_id_;
        log_extra.generation_digest = log_generation_digest_;
        queue_worker_event(std::move(worker_event));
        return true;
    }
    case WORKERLET_EVENT_ERROR: {
        const bool had_debugger_termination =
            event.request_id != 0 && inspector_terminated_requests_.erase(event.request_id) == 1;
        if (had_debugger_termination) {
            inspector_terminated_requests_size_.store(inspector_terminated_requests_.size(),
                                                      std::memory_order_release);
        }
        if (event.request_id != 0) {
            clear_upgrade_tracking_for_request(event.request_id);
            if (module_worker_enabled_.load(std::memory_order_acquire)) {
                bool suppressed_owner_cancel = false;
                {
                    std::unique_lock<std::mutex> lock(mutex_);
                    if (owner_canceled_.erase(event.request_id) == 1) {
                        canceled_.erase(event.request_id);
                        retire_inflight_locked(event.request_id);
                        suppressed_owner_cancel = true;
                    }
                }
                if (suppressed_owner_cancel) {
                    if (batching_events_) {
                        batch_notify_idle_ = true;
                    } else if (notifier_) {
                        notifier_();
                    }
                    return true;
                }
            }
        }
        const std::string text(reinterpret_cast<const char*>(event.payload.data),
                               event.payload.size);
        const bool debugger_terminated = had_debugger_termination && text == "execution terminated";
        if (!text.empty()) {
            std::unique_lock<std::mutex> lock(mutex_);
            if (!ready_ && ready_error_.empty()) {
                ready_error_ = text;
            }
        }
        WorkerEvent worker_event;
        worker_event.type = WorkerEvent::Type::kError;
        worker_event.request_id = event.request_id;
        worker_event.status = debugger_terminated ? 503 : 500;
        worker_event.text = text;
        queue_worker_event(std::move(worker_event));
        if (event.request_id != 0 && event.request_id < kProbeRequestIdBase) {
            if (batching_events_) {
                batch_canceled_ids_.push_back(event.request_id);
            } else {
                retire_inflight_and_tombstone(event.request_id);
            }
            WorkerEvent failure_event;
            failure_event.type = WorkerEvent::Type::kRequestFailure;
            failure_event.request_id = event.request_id;
            failure_event.text = text;
            queue_worker_event(std::move(failure_event));
        }
        return true;
    }
    case WORKERLET_EVENT_REQUEST_TIMEOUT: {
        if (inspector_terminated_requests_.erase(event.request_id) == 1) {
            inspector_terminated_requests_size_.store(inspector_terminated_requests_.size(),
                                                      std::memory_order_release);
        }
        clear_upgrade_tracking_for_request(event.request_id);
        if (module_worker_enabled_.load(std::memory_order_acquire)) {
            bool suppressed_owner_cancel = false;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                if (owner_canceled_.erase(event.request_id) == 1) {
                    canceled_.erase(event.request_id);
                    retire_inflight_locked(event.request_id);
                    suppressed_owner_cancel = true;
                }
            }
            if (suppressed_owner_cancel) {
                if (batching_events_) {
                    batch_notify_idle_ = true;
                } else if (notifier_) {
                    notifier_();
                }
                return true;
            }
        }
        // Mark the request cancelled on the worker thread before the timeout
        // event is delivered: the worker has already erased the request, so
        // any late command for it must be dropped before it reaches the IPC
        // channel or the worker rejects it as an invalid frame.
        if (batching_events_) {
            batch_canceled_ids_.push_back(event.request_id);
        } else {
            retire_inflight_and_tombstone(event.request_id);
        }
        WorkerEvent worker_event;
        worker_event.type = WorkerEvent::Type::kRequestTimeout;
        worker_event.request_id = event.request_id;
        queue_worker_event(std::move(worker_event));
        return true;
    }
    case WORKERLET_EVENT_EXIT:
        inspector_terminated_requests_.clear();
        inspector_terminated_requests_size_.store(0, std::memory_order_release);
        if (batching_events_) {
            batching_events_ = false;
            flush_event_batch();
        }
        queue_worker_exit_event();
        return false;
    default:
        // AUDIT and MEMORY_METRICS are not part of the M1A data plane.
        return true;
    }
}

bool WorkerExecutor::push_event_locked(WorkerEvent&& event) {
    if (event.type == WorkerEvent::Type::kChannelCredit) {
        for (auto& queued : events_) {
            if (queued.type == event.type && queued.channel_id == event.channel_id &&
                event.channel_credit <=
                    std::numeric_limits<std::uint64_t>::max() - queued.channel_credit) {
                queued.channel_credit += event.channel_credit;
                return false;
            }
        }
    }
    if (metrics_enabled_.load(std::memory_order_relaxed)) {
        metrics_.events_queued.fetch_add(1, std::memory_order_relaxed);
        const std::uint64_t size = static_cast<std::uint64_t>(events_.size() + 1);
        std::uint64_t hw = metrics_.event_queue_high_water.load(std::memory_order_relaxed);
        while (hw < size && !metrics_.event_queue_high_water.compare_exchange_weak(
                                hw, size, std::memory_order_relaxed)) {
        }
    }
    const bool was_empty = events_.empty();
    events_.push_back(std::move(event));
    return was_empty;
}

void WorkerExecutor::queue_worker_event(WorkerEvent event) {
    if (event.outbound) {
#ifdef WORKERLET_HOST_NETWORKING
        if (outbound_)
            outbound_->post(std::move(event));
#else
        std::unique_lock<std::mutex> lock(mutex_);
        channel_event_bytes_ -= event.channel_charge;
#endif
        return;
    }
    if (batching_events_) {
        batch_events_.push_back(std::move(event));
        return;
    }
    bool need_notify = false;
    {
        // The event-queue size must be read under the mutex: this function
        // runs on both the owner thread and the worker thread, and the other
        // side may be mutating events_ concurrently.
        std::unique_lock<std::mutex> lock(mutex_);
        need_notify = push_event_locked(std::move(event));
    }
    // Only notify when the queue was empty — the owner drains everything
    // in one call. New events that arrive while the drain is running will
    // see the (now-empty) queue and schedule their own notify.
    if (batch_notify_idle_) {
        batch_notify_idle_ = false;
        need_notify = true;
    }
    if (need_notify && notifier_) {
        notifier_();
    }
}

void WorkerExecutor::flush_event_batch() {
    if (batch_saw_activity_) {
        last_active_at_ms_.store(steady_now_ms(), std::memory_order_release);
        batch_saw_activity_ = false;
    }
    if (batch_events_.empty() && batch_canceled_ids_.empty()) {
        if (batch_notify_idle_) {
            batch_notify_idle_ = false;
            if (notifier_) {
                notifier_();
            }
        }
        return;
    }
    if (local_event_pool_.size() < 32 || local_body_pool_.size() < 16) {
        std::unique_lock<std::mutex> rlock(recycle_mutex_, std::try_to_lock);
        if (rlock.owns_lock()) {
            if (!recycled_events_.empty()) {
                if (local_event_pool_.empty()) {
                    local_event_pool_.swap(recycled_events_);
                } else {
                    static constexpr std::size_t kMaxLocalEvents = 64;
                    for (WorkerEvent& ev : recycled_events_) {
                        if (local_event_pool_.size() >= kMaxLocalEvents) {
                            break;
                        }
                        local_event_pool_.push_back(std::move(ev));
                    }
                    recycled_events_.clear();
                }
            }
            if (!recycled_bodies_.empty()) {
                if (local_body_pool_.empty()) {
                    local_body_pool_.swap(recycled_bodies_);
                } else {
                    static constexpr std::size_t kMaxLocalBodies = 32;
                    for (auto& buf : recycled_bodies_) {
                        if (local_body_pool_.size() >= kMaxLocalBodies) {
                            break;
                        }
                        local_body_pool_.push_back(std::move(buf));
                    }
                    recycled_bodies_.clear();
                }
            }
        }
    }
    bool need_notify = false;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        for (const std::uint64_t request_id : batch_canceled_ids_) {
            canceled_.insert(request_id);
            if (inflight_ids_.erase(request_id) == 1) {
                inflight_.fetch_sub(1, std::memory_order_acq_rel);
                request_claims_.fetch_sub(1, std::memory_order_acq_rel);
            }
        }
        batch_canceled_ids_.clear();
        if (events_.empty() && !batch_has_channel_credit_ &&
            !metrics_enabled_.load(std::memory_order_relaxed)) {
            need_notify = !batch_events_.empty();
            events_.swap(batch_events_);
            batch_has_channel_credit_ = false;
        } else {
            for (WorkerEvent& event : batch_events_) {
                if (push_event_locked(std::move(event))) {
                    need_notify = true;
                }
            }
            batch_events_.clear();
            batch_has_channel_credit_ = false;
        }
    }
    if (batch_notify_idle_) {
        batch_notify_idle_ = false;
        need_notify = true;
    }
    if (need_notify && notifier_) {
        notifier_();
    }
}

void WorkerExecutor::queue_worker_exit_event() {
    bool notify = false;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        if (!exit_event_queued_) {
            WorkerEvent exit_event;
            exit_event.type = WorkerEvent::Type::kExit;
            events_.push_back(std::move(exit_event));
            exit_event_queued_ = true;
            // The exit event is always the last one, so a notify is needed
            // even if the queue was non-empty — the owner may already be
            // draining earlier queued events and won't see this one without
            // a notify.
            notify = true;
        }
    }
    if (notify && notifier_) {
        notifier_();
    }
}

bool WorkerExecutor::wait_for_ready() {
    std::unique_lock<std::mutex> lock(mutex_);
    std::chrono::nanoseconds remaining_budget =
        std::chrono::duration_cast<std::chrono::nanoseconds>(ready_timeout_);
    std::optional<SteadyClock::time_point> attach_deadline;

    // Enforce ready_timeout_ across ordinary startup and unpaused --inspect
    // module evaluation, freezing the budget exclusively while one or more
    // inspector targets are explicitly Waiting (--inspect-wait/--inspect-brk)
    // or Paused (breakpoint / debugger statement).
    while (!ready_ && !exited_) {
        if (!inspector_suspended_targets_.empty()) {
            const bool awaiting_attach =
                inspector_attach_timeout_ms_ > 0 && has_unattached_suspended_target_locked();
            if (awaiting_attach) {
                if (!attach_deadline.has_value()) {
                    attach_deadline = SteadyClock::now() +
                                      std::chrono::milliseconds(inspector_attach_timeout_ms_);
                }
                const bool woke = cv_.wait_until(lock, *attach_deadline, [this] {
                    return ready_ || exited_ || inspector_suspended_targets_.empty() ||
                           !has_unattached_suspended_target_locked();
                });
                if (!woke && !ready_ && !exited_ && !inspector_suspended_targets_.empty() &&
                    has_unattached_suspended_target_locked()) {
                    ready_error_ = "inspector attach timeout expired before debugger attached";
                    write_stderr("workerlet: " + ready_error_);
                    return false;
                }
            } else {
                // All suspended targets currently have an attached debugger client (or no
                // attach timeout is set). Reset attach_deadline so a disconnect before startup
                // completes re-arms the bounded attach timeout immediately.
                attach_deadline.reset();
                cv_.wait(lock, [this] {
                    return ready_ || exited_ || inspector_suspended_targets_.empty() ||
                           (inspector_attach_timeout_ms_ > 0 &&
                            has_unattached_suspended_target_locked());
                });
            }
            continue;
        }
        attach_deadline.reset();

        if (remaining_budget <= std::chrono::nanoseconds::zero()) {
            ready_error_ = "worker did not become READY in time";
            write_stderr("workerlet: " + ready_error_);
            return false;
        }

        const auto started_wait = SteadyClock::now();
        const bool woke = cv_.wait_for(lock, remaining_budget, [this] {
            return ready_ || exited_ || !inspector_suspended_targets_.empty();
        });
        const auto elapsed = SteadyClock::now() - started_wait;
        if (elapsed >= remaining_budget) {
            remaining_budget = std::chrono::nanoseconds::zero();
        } else {
            remaining_budget -= elapsed;
        }
        if (!woke && !ready_ && !exited_ && inspector_suspended_targets_.empty()) {
            ready_error_ = "worker did not become READY in time";
            write_stderr("workerlet: " + ready_error_);
            return false;
        }
    }
    if (exited_) {
        write_stderr(ready_error_.empty()
                         ? std::string("workerlet: worker exited before READY")
                         : ("workerlet: worker exited before READY: " + ready_error_));
        return false;
    }
    if (!ready_match_) {
        write_stderr("workerlet: " + (ready_error_.empty()
                                          ? std::string("worker compatibility ID mismatch")
                                          : ready_error_));
        return false;
    }
    return true;
}

} // namespace workerlet::host
