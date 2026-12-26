#include "worker/worker_runtime_internal.h"

namespace workerlet {
namespace worker {

int WorkerRuntime::interrupt_handler(JSContext*, void* opaque) {
    // §6.2: identity comes from the token of the job actually running,
    // never from a bare global id + responses_ lookup.
    WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
    if (!self) {
        return 0;
    }
#if defined(__APPLE__)
    if (self->config_.process_memory_limit != 0 &&
        ((++self->darwin_mem_check_ticks_) & 15u) == 0u) {
        self->enforce_darwin_memory_limit();
    }
#endif
    const uint64_t now = uv_hrtime();
    if (self->inspector_enabled_ && !self->destroying_runtimes_) {
        if (!self->inspector_targets_.empty()) {
            self->maybe_signal_profiler_sample(self->inspector_targets_[0], now);
        }
        if (!self->in_interrupt_ipc_poll_ &&
            now >= self->inspector_last_interrupt_poll_ns_ + 2000000ULL) {
            self->inspector_last_interrupt_poll_ns_ = now;
            self->poll_ipc_nonblocking_from_interrupt();
        }
    }
    if (self->inspector_user_terminate_requested_) {
        self->inspector_user_terminate_requested_ = false;
        return 1;
    }
    // Poison is a runtime-wide terminal state. It must cap every job,
    // including one carrying an already-terminal request token.
    if (self->poisoned_) {
        return now >= self->poison_deadline_ns_ ? 1 : 0;
    }
    // While paused in the debugger, request deadlines are frozen and will
    // be shifted by pause duration on resume (§7.4.5). Explicit
    // Runtime.terminateExecution is already handled above.
    if (self->inspector_paused_count_ > 0) {
        return 0;
    }
    if (self->interrupted_request_id_ != 0) {
        return 0;
    }
    RequestToken* token = self->current_token_;
    if (!token) {
        return 0;
    }
    if (token->terminal && token->connection_id == 0 && token->connection_dial_id == 0) {
        return 0;
    }
    if (token->deadline_ns == 0) {
        return 0;
    }
    if (now >= token->deadline_ns) {
        self->interrupted_request_id_ = token->request_id;
        return 1;
    }
    return 0;
}

// SQLite runs synchronously on this thread. Do not re-enter JS, poll IPC or
// mark a cooperative database interruption as a fatal QuickJS unwind.
uint64_t WorkerRuntime::sqlite_deadline(void* opaque) {
    WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
    if (self->binding_shutdown_deadline_ns_) {
        return self->binding_shutdown_deadline_ns_;
    }
    if (self->binding_disposal_state_.deadline_ns) {
        return self->binding_disposal_state_.deadline_ns;
    }
    if (self->poisoned_) {
        return self->poison_deadline_ns_;
    }
    if (self->inspector_paused_count_ > 0) {
        return 0;
    }
    // The call scope follows Promise reactions and timers, unlike the
    // dispatch stack. A retired scope must never start more database work.
    const BindingCallScope* scope = self->current_binding_call_scope_;
    if (!scope) {
        return 0;
    }
    if (scope->retired || scope->cancelled) {
        return 1;
    }
    // Console jobs share the synthetic scope of their inspector connection.
    if (self->active_synth_eval_scopes_.count(scope->call_id)) {
        return 0;
    }
    const auto found = self->pending_binding_calls_.find(scope->call_id);
    if (found == self->pending_binding_calls_.end() ||
        found->second.state == BindingCallState::kCanceling) {
        return 1;
    }
    return found->second.deadline_ns;
}

// A cancelled operation may still release resources and settle promises.
// It cannot initiate more I/O. Successful calls may own live streams.
bool WorkerRuntime::binding_io_allowed() const {
    const BindingCallScope* scope = current_binding_call_scope_;
    if (!scope) {
        return true;
    }
    if (scope->retired || scope->cancelled) {
        return false;
    }
    const auto found = pending_binding_calls_.find(scope->call_id);
    return found == pending_binding_calls_.end() || inspector_paused_count_ ||
           !workerlet::is_binding_call_expired(uv_hrtime(), found->second.deadline_ns);
}

// Binding v1 §5.3: the same deadline follows dispatch and async jobs.
int WorkerRuntime::binding_interrupt_handler(JSContext* ctx, void* opaque) {
    WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
    if (!self) {
        return 0;
    }
#if defined(__APPLE__)
    if (self->config_.process_memory_limit != 0 &&
        ((++self->darwin_mem_check_ticks_) & 15u) == 0u) {
        self->enforce_darwin_memory_limit();
    }
#endif
    if (self->inspector_enabled_ && !self->destroying_runtimes_) {
        const uint64_t poll_now = uv_hrtime();
        for (size_t i = 0; i < self->inspector_targets_.size(); ++i) {
            InspectorTarget* t = self->inspector_targets_[i];
            if (t && t->kind == workerlet::protocol::kInspectorTargetBinding && t->ctx == ctx) {
                self->maybe_signal_profiler_sample(t, poll_now);
                break;
            }
        }
        if (!self->in_interrupt_ipc_poll_ &&
            poll_now >= self->inspector_last_interrupt_poll_ns_ + 2000000ULL) {
            self->inspector_last_interrupt_poll_ns_ = poll_now;
            self->poll_ipc_nonblocking_from_interrupt();
        }
    }
    if (self->check_and_consume_binding_terminate(ctx)) {
        return 1;
    }
    if (self->binding_shutdown_deadline_ns_ != 0) {
        if (uv_hrtime() >= self->binding_shutdown_deadline_ns_) {
            self->binding_shutdown_timed_out_ = true;
            return 1;
        }
        return 0;
    }
    if (self->binding_disposal_state_.deadline_ns != 0) {
        return self->binding_disposal_state_.check_interrupt(uv_hrtime()) ? 1 : 0;
    }
    const BindingCallScope* scope = self->current_binding_call_scope_;
    if (!scope || scope->cancelled || self->binding_interrupted_call_id_ != 0) {
        return 0;
    }
    const uint64_t now = uv_hrtime();
    if (self->poisoned_) {
        return now >= self->poison_deadline_ns_ ? 1 : 0;
    }
    // Freeze Binding call deadlines while paused in the debugger (§7.4.5);
    // explicit Runtime.terminateExecution is already handled above.
    if (self->inspector_paused_count_ > 0) {
        return 0;
    }
    const std::map<uint64_t, PendingBindingCall>::iterator found =
        self->pending_binding_calls_.find(scope->call_id);
    if (found == self->pending_binding_calls_.end() ||
        found->second.state != BindingCallState::kDispatched || found->second.deadline_ns == 0 ||
        now < found->second.deadline_ns) {
        return 0;
    }
    self->binding_interrupted_call_id_ = scope->call_id;
    return 1;
}

// WP-02 §6.2 job-context hooks. capture retains the active token (or
// yields a null context when no request is active — module-loading and
// worker-scope jobs are legal); enter/leave restore nesting; release
// drops the retained ref. Hooks never throw across the C boundary.
int WorkerRuntime::job_capture_hook(JSContext*, void* opaque, void** out_job_context) {
    WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
    *out_job_context = NULL;
    if (self && self->current_token_ != NULL) {
        self->retain_token(self->current_token_);
        self->current_token_->job_refs += 1;
        *out_job_context = self->current_token_;
    }
    return 0;
}

int WorkerRuntime::async_job_capture_hook(JSContext*, void* opaque, void** out_job_context) {
    WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
    *out_job_context = NULL;
    if (self && self->current_token_ != NULL) {
        self->retain_token(self->current_token_);
        self->current_token_->async_refs += 1;
        *out_job_context = self->current_token_;
    }
    return 0;
}

void* WorkerRuntime::job_enter_hook(JSContext*, void* job_context, void* opaque) {
    WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
    void* previous = self ? self->current_token_ : NULL;
    if (self) {
        self->current_token_ = static_cast<RequestToken*>(job_context);
        RequestToken* token = self->current_token_;
        if (token && (token->connection_id || token->connection_dial_id) && !token->deadline_ns &&
            !token->connection_jobs_revoked)
            token->deadline_ns = self->connection_execution_deadline();
    }
    return previous;
}

void WorkerRuntime::job_leave_hook(JSContext*, void* previous_context, void* opaque) {
    WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
    if (self) {
        self->current_token_ = static_cast<RequestToken*>(previous_context);
    }
}

void WorkerRuntime::job_release_hook(void* job_context, void* opaque) {
    WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
    RequestToken* token = static_cast<RequestToken*>(job_context);
    if (self && token != NULL) {
        token->job_refs -= 1;
        self->release_token(token);
    }
}

void WorkerRuntime::async_job_release_hook(void* job_context, void* opaque) {
    WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
    RequestToken* token = static_cast<RequestToken*>(job_context);
    if (self && token != NULL) {
        token->async_refs -= 1;
        self->release_token(token);
    }
}

int WorkerRuntime::promise_scope_capture(JSContext* ctx, void* opaque, void** out) {
    WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
    *out = nullptr;
    RequestToken* token = self ? self->current_token_ : nullptr;
    if (!token)
        return 0;
    if (!token->promise_creation_scope) {
        token->promise_creation_scope = new (std::nothrow) PromiseCreationScope(token);
        if (!token->promise_creation_scope) {
            JS_ThrowOutOfMemory(ctx);
            return -1;
        }
    }
    if ((token->connection_id || token->connection_dial_id) &&
        !token->promise_creation_scope->holds_connection_token) {
        self->retain_token(token);
        token->promise_creation_scope->holds_connection_token = true;
    }
    token->promise_creation_scope->refs++;
    *out = token->promise_creation_scope;
    return 0;
}

void WorkerRuntime::promise_scope_release(void* context, void* opaque) {
    PromiseCreationScope* scope = static_cast<PromiseCreationScope*>(context);
    if (!scope)
        return;
    if (--scope->refs == 0) {
        delete scope;
        return;
    }
    if (scope->refs == 1 && scope->holds_connection_token) {
        scope->holds_connection_token = false;
        // Releasing this last engine reference can destroy both token
        // and scope. The registry lease is separately revoked on Close.
        static_cast<WorkerRuntime*>(opaque)->release_token(scope->token);
    }
}

uint64_t WorkerRuntime::io_context_identity(const RequestToken* token) {
    return !token                                                ? 0
           : (token->connection_id || token->connection_dial_id) ? token->origin_generation
                                                                 : token->generation;
}

bool WorkerRuntime::promise_scope_matches(JSContext*, void* context, void* job_context,
                                          void* opaque) {
    const PromiseCreationScope* scope = static_cast<PromiseCreationScope*>(context);
    const WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
    const RequestToken* other = job_context ? static_cast<RequestToken*>(job_context)
                                : self      ? self->current_token_
                                            : nullptr;
    return scope && scope->token && other &&
           io_context_identity(scope->token) == io_context_identity(other);
}

bool WorkerRuntime::promise_scope_can_run(JSContext* ctx, void* context, void* opaque) {
    const PromiseCreationScope* scope = static_cast<PromiseCreationScope*>(context);
    const WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
    const RequestToken* token = scope ? scope->token : nullptr;
    if (!self || self->poisoned_ || !token || token->hard_terminated)
        return false;
    if (token->connection_id || token->connection_dial_id)
        return connection_job_can_run(ctx, scope->token, opaque) &&
               (promise_scope_matches(ctx, context, nullptr, opaque) ||
                !self->connection_resources_closed(token));
    // Ordinary HTTP continuations keep their strict terminal checks. A
    // foreign request cannot revive a Promise from an ended HTTP scope.
    if (promise_scope_matches(ctx, context, nullptr, opaque))
        return true;
    // A committed Upgrade can still be waiting for its peer to accept.
    // Its existing bounded, origin-matched coupling owns that wait after
    // the HTTP response ends; another request may perform the acceptance.
    if (self->has_provisional_coupling(token))
        return true;
    if (!token->terminal && !token->hard_terminated &&
        (token->phase == workerlet::InvocationPhase::kHttpDraining || token->tail_active)) {
        return true;
    }
    const auto response = self->responses_.find(token->request_id);
    return !token->terminal && response != self->responses_.end() &&
           response->second.token == token;
}

void* WorkerRuntime::promise_scope_enter(JSContext* ctx, void* context, void* opaque) {
    const PromiseCreationScope* scope = static_cast<PromiseCreationScope*>(context);
    return job_enter_hook(ctx, scope ? scope->token : nullptr, opaque);
}

uint64_t WorkerRuntime::connection_execution_deadline() const {
    const uint64_t now = uv_hrtime();
    const uint64_t max = std::numeric_limits<uint64_t>::max();
    const uint64_t duration =
        config_.timeout_ms > max / 1000000u ? max : config_.timeout_ms * 1000000u;
    return duration > max - now ? max : now + duration;
}

bool WorkerRuntime::connection_job_can_run(JSContext*, void* context, void* opaque) {
    const RequestToken* token = static_cast<RequestToken*>(context);
    if (!token)
        return true;
    if (token->hard_terminated || token->connection_jobs_revoked)
        return false;
    const WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
    // Deadline interruption ends application work before the next native
    // tick queues the connection failure. Deferred rejection notifications
    // must not re-enter that expired turn. Private cleanup has its own
    // finite token; ordinary HTTP continuation policy stays independent.
    return !((token->connection_id || token->connection_dial_id) &&
             !token->connection_cleanup_task &&
             (token->terminal || (self && self->interrupted_request_id_ == token->request_id)));
}

bool WorkerRuntime::callback_scope_live(const WorkerRuntime* self) {
    const RequestToken* token = self ? self->current_token_ : nullptr;
    return token && !self->poisoned_ && !token->terminal && !token->connection_jobs_revoked;
}

bool WorkerRuntime::scoped_timer_exception(JSContext*, JSValueConst, void* opaque) {
    // Timer exceptions do not report a global error event in the pinned
    // profile. An interrupt keeps its native deadline marker so the next
    // tick cancels only the owning connection/request. Worker scope and
    // terminal continuations retain the existing runtime-stop policy.
    return callback_scope_live(static_cast<WorkerRuntime*>(opaque));
}

bool WorkerRuntime::scoped_microtask_exception(JSContext* ctx, JSValueConst error, void* opaque) {
    WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
    if (!callback_scope_live(self) || !JS_IsFunction(ctx, self->microtask_error_reporter_))
        return false;
    JSValue filename = JS_UNDEFINED;
    int line = 0, column = -1;
    QJS_GetErrorSourceLocation(ctx, error, &filename, &line, &column);
    JSValue location = JS_NewArray(ctx);
    if (JS_IsException(filename) || JS_IsException(location)) {
        JS_FreeValue(ctx, filename);
        JS_FreeValue(ctx, location);
        JSValue failure = JS_GetException(ctx);
        JS_FreeValue(ctx, failure);
        return false;
    }
    if (JS_DefinePropertyValueUint32(ctx, location, 0, filename, JS_PROP_C_W_E) < 0 ||
        JS_DefinePropertyValueUint32(ctx, location, 1, JS_NewInt32(ctx, line), JS_PROP_C_W_E) < 0 ||
        JS_DefinePropertyValueUint32(ctx, location, 2, JS_NewInt32(ctx, column), JS_PROP_C_W_E) <
            0) {
        JS_FreeValue(ctx, location);
        JSValue failure = JS_GetException(ctx);
        JS_FreeValue(ctx, failure);
        return false;
    }
    JSValueConst arguments[] = {error, location};
    JSValue result = JS_Call(ctx, self->microtask_error_reporter_, JS_UNDEFINED, 2, arguments);
    JS_FreeValue(ctx, location);
    if (JS_IsException(result)) {
        // A reporting listener may itself throw. Consume that secondary
        // exception without turning a reported microtask into a realm exit.
        JSValue secondary = JS_GetException(ctx);
        JS_FreeValue(ctx, secondary);
    }
    JS_FreeValue(ctx, result);
    return true;
}

bool WorkerRuntime::connection_http_request_active(const ConnectionOwner& owner) const {
    if (!owner.dial_id)
        return false;
    const auto response = responses_.find(owner.request_id);
    return response != responses_.end() && response->second.token &&
           !response->second.token->terminal &&
           response->second.token->generation == owner.origin_generation;
}

bool WorkerRuntime::origin_has_live_connection(uint64_t origin) const {
    for (const auto& item : connections_) {
        const auto& owner = item.second;
        if (owner.origin_generation == origin && owner.connection_promoted &&
            !owner.resources_closed && !owner.abandoned)
            return true;
    }
    return false;
}

bool WorkerRuntime::connection_resources_closed(const RequestToken* token) const {
    // Accepted sockets from one request share its I/O lifetime. A closed
    // parent's continuations remain live while a promoted sibling owns
    // that origin, even after the parent's transport owner was erased.
    if (origin_has_live_connection(token->origin_generation))
        return false;
    if (token->connection_id) {
        const auto found = connections_.find(token->connection_id);
        return found == connections_.end() ||
               (found->second.resources_closed && !connection_http_request_active(found->second));
    }
    if (token->connection_dial_id) {
        const auto found = pending_connections_.find(token->connection_dial_id);
        return found == pending_connections_.end() ||
               (found->second.resources_closed && !connection_http_request_active(found->second));
    }
    return false;
}

bool WorkerRuntime::connection_timer_allowed(JSContext*, void* context, int operation,
                                             void* opaque) {
    WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
    const RequestToken* token = static_cast<RequestToken*>(context);
    if (!self || !token)
        return true;
    if (operation == 1) {
        const RequestToken* active = self->current_token_;
        if (!active)
            return false;
        const uint64_t origin = (token->connection_id || token->connection_dial_id)
                                    ? token->origin_generation
                                    : token->generation;
        const uint64_t active_origin = (active->connection_id || active->connection_dial_id)
                                           ? active->origin_generation
                                           : active->generation;
        return origin == active_origin;
    }
    return !token->connection_jobs_revoked && !self->connection_resources_closed(token);
}

void WorkerRuntime::connection_checkpoint(JSContext*, void* opaque) {
    WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
    if (self)
        self->finish_connection_turns();
}

bool WorkerRuntime::user_top_level_timer_denied(JSContext* ctx, void* opaque) {
    const WorkerRuntime* self = static_cast<const WorkerRuntime*>(opaque);
    return self != NULL && ctx == self->ctx_ && self->in_user_top_level_eval_;
}

bool WorkerRuntime::resource_matches_io_origin(void* context, void* opaque) {
    const RequestToken* token = static_cast<RequestToken*>(context);
    const RequestToken* owner = static_cast<RequestToken*>(opaque);
    return token && (token->connection_id || token->connection_dial_id) &&
           token->origin_generation == owner->origin_generation;
}

bool WorkerRuntime::resource_matches_exact_token(void* context, void* opaque) {
    return context == opaque;
}

bool WorkerRuntime::resource_matches_settled_http_token(void* context, void* opaque) {
    WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
    const RequestToken* token = static_cast<const RequestToken*>(context);
    if (!self || !token || token->connection_id != 0 || token->connection_dial_id != 0) {
        return false;
    }
    if (self->origin_has_live_connection(token->generation) ||
        self->has_provisional_coupling(token)) {
        return false;
    }
    if (token->terminal) {
        return true;
    }
    if (token->phase == workerlet::InvocationPhase::kHttpDraining || token->tail_active) {
        return false;
    }
    const auto response_it = self->responses_.find(token->request_id);
    if (response_it != self->responses_.end() &&
        (!self->config_.module_worker_present || response_it->second.token == token)) {
        return false;
    }
    return true;
}

bool WorkerRuntime::abandon_origin_dials(uint64_t origin) {
    namespace p = workerlet::protocol;
    if (!origin)
        return true;
    const auto belongs = [origin](const ConnectionOwner& candidate) {
        return candidate.dial_id && !candidate.proxy_peer && !candidate.connection_promoted &&
               !candidate.abandoned && candidate.origin_generation == origin;
    };
    for (auto& item : pending_connections_) {
        auto& child = item.second;
        if (!belongs(child))
            continue;
        child.abandoned = true;
        child.events.clear();
        close_connection_resources(0, child);
        if (child.cancel_requested || child.close_event_queued)
            continue;
        p::ChannelCancelPayload cancel;
        cancel.dial_id = item.first;
        p::Frame frame;
        frame.version = p::kVersion;
        frame.type = p::kChannelCancel;
        p::encode_channel_cancel(cancel, &frame.payload);
        if (!enqueue_channel_control(frame))
            return false;
        child.cancel_requested = true;
    }
    for (auto& item : connections_) {
        auto& child = item.second;
        if (!belongs(child))
            continue;
        child.abandoned = true;
        child.events.clear();
        if (!child.cancel_requested && !child.close_event_queued &&
            channels_->registry().find(item.first, nullptr)) {
            if (!cancel_channel_resource(item.first, p::kCancelLocal))
                return false;
            child.cancel_requested = true;
            child.events.clear();
        }
        close_connection_resources(item.first, child);
    }
    return true;
}

void WorkerRuntime::close_connection_resources(uint32_t id, ConnectionOwner& owner) {
    // A coupled incoming endpoint still owns its outgoing direction after
    // remote EOF. Its local close (or an explicit failure) ends that owner;
    // constructor/fetched endpoints never acquire this incoming lifetime.
    if (!shutting_down_ && owner.transport_disconnected && owner.local_outgoing_open &&
        !owner.abandoned)
        return;
    owner.resources_closed = true;
    // An outbound socket may end while its original HTTP request still
    // awaits the close callback's Promise. That request owns the live I/O
    // context until its response settles; transport EOF alone cannot cancel
    // its timers or reactions. Incoming upgraded connections have no dial.
    if (!shutting_down_ && connection_http_request_active(owner))
        return;
    if (!shutting_down_ && origin_has_live_connection(owner.origin_generation))
        return;
    if (owner.resources_reclaimed)
        return;
    owner.resources_reclaimed = true;
    RequestToken identity(0, 0, 0);
    identity.connection_id = id;
    identity.connection_dial_id = id ? 0 : owner.dial_id;
    identity.origin_generation = owner.origin_generation;
    tjs_cancel_context_timers(ctx_, resource_matches_io_origin, &identity);
    tjs_cancel_context_httpclients(ctx_, resource_matches_io_origin, &identity);
    if (owner.request_id != 0) {
        cancel_binding_calls_for_owner(owner.request_id, owner.origin_generation);
    }
    release_origin_token(owner);
    // The last promoted socket retires the shared origin's remaining
    // handshakes, unaccepted endpoints and unfinished bodies. Earlier
    // parent transport closures cannot revoke a still-live I/O origin.
    // Preserve result ACKs ahead of each queued CANCEL.
    if (!shutting_down_) {
        try {
            if (!abandon_origin_dials(owner.origin_generation))
                enter_poison("connection fetch cancellation control budget exceeded");
        } catch (const std::bad_alloc&) {
            enter_poison("connection fetch cancellation allocation failed");
        }
    }
}

void WorkerRuntime::retire_connection_token(RequestToken* token) {
    token->connection_jobs_revoked = true;
    token->terminal = true;
    token->deadline_ns = 0;
    auto owner = connections_.find(token->connection_id);
    if (owner != connections_.end() && owner->second.active_event == token->generation) {
        owner->second.active_event = 0;
        owner->second.active_message.reset();
    }
    auto pending = pending_connections_.find(token->connection_dial_id);
    if (pending != pending_connections_.end() && pending->second.active_event == token->generation)
        pending->second.active_event = 0;
    // Captured JS reactions can remain reachable after close (for example
    // a resolver retained by the application). They are inert, and own
    // only this context reference, not a live connection/registry lease.
    if (token->registered && (token->connection_id != 0 || token->connection_dial_id != 0)) {
        --active_connection_tokens_;
    }
    token->registered = false;
    token_registry_.erase(token->generation);
    token->connection_retired = true;
    // Intrusive bookkeeping keeps cancellation allocation-free.
    token->retired_next = retired_connection_tokens_;
    if (retired_connection_tokens_)
        retired_connection_tokens_->retired_previous = token;
    retired_connection_tokens_ = token;
    release_token(token);
}

void WorkerRuntime::finish_connection_turns() {
    if ((connections_.empty() && active_connection_tokens_ == 0) || current_token_ ||
        JS_IsJobPending(JS_GetRuntime(ctx_)))
        return;
    bool released_lifetime = false;
    for (auto& item : connections_) {
        auto& owner = item.second;
        if (owner.transport_disconnected && !owner.local_outgoing_open && !owner.resources_closed)
            close_connection_resources(item.first, owner);
        if (owner.lifetime_pinned && owner.resources_closed) {
            if (!queue_connection_lifetime(item.first, false)) {
                enter_poison("connection lifetime control budget exceeded");
                return;
            }
            owner.lifetime_pinned = false;
            released_lifetime = true;
        }
    }
    if (released_lifetime)
        pump_channels();
    if (active_connection_tokens_ == 0)
        return;
    std::vector<uint64_t> candidates;
    candidates.reserve(active_connection_tokens_);
    for (const auto& item : token_registry_) {
        const RequestToken* token = item.second;
        if (token->connection_id || token->connection_dial_id)
            candidates.push_back(item.first);
    }
    for (uint64_t generation : candidates) {
        auto found = token_registry_.find(generation);
        if (found == token_registry_.end())
            continue;
        RequestToken* token = found->second;
        if (!token->connection_id && !token->connection_dial_id)
            continue;
        if (connection_resources_closed(token) &&
            (!token->connection_cleanup_task || token->connection_event_settled)) {
            if (token->upgrade_source_channel) {
                // Revoke reactions before cancelling native resources.
                // A held body or application resolver must not resume the
                // original handler after its final JS-owned source ends.
                try {
                    token->connection_jobs_revoked = true;
                    tjs_cancel_context_timers(ctx_, resource_matches_exact_token, token);
                    tjs_cancel_context_httpclients(ctx_, resource_matches_exact_token, token);
                    if (!abandon_origin_dials(token->origin_generation)) {
                        enter_poison("proxy source cancellation control budget exceeded");
                        return;
                    }
                } catch (const std::bad_alloc&) {
                    enter_poison("proxy source cancellation allocation failed");
                    return;
                }
            }
            retire_connection_token(token);
        } else {
            // Arm a fresh finite CPU budget on the next native callback
            // or Promise job; a parked resource consumes no running turn.
            if (interrupted_request_id_ != token->request_id)
                token->deadline_ns = 0;
        }
    }
}

// Binding v1 §5.1 + v2 F2/R1: the Binding Runtime's job/async hooks
// propagate both binding identity and any active bounded disposal deadline
// across Promise continuations and timers so async cleanup shares the exact
// original 100 ms absolute ceiling (never refreshed).
int WorkerRuntime::binding_job_capture_hook(JSContext*, void* opaque, void** out_job_context) {
    WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
    *out_job_context = NULL;
    if (self &&
        (!self->current_binding_id_.empty() || self->binding_disposal_state_.deadline_ns != 0 ||
         self->current_binding_call_scope_ != NULL)) {
        BindingAsyncContext* captured = new (std::nothrow) BindingAsyncContext();
        if (captured == NULL) {
            return -1;
        }
        captured->binding_id = self->current_binding_id_;
        captured->request_id = self->current_binding_request_id_;
        captured->disposal_deadline_ns = self->binding_disposal_state_.capture_deadline();
        captured->call_scope = retain_binding_call_scope(self->current_binding_call_scope_);
        *out_job_context = captured;
    }
    return 0;
}

void* WorkerRuntime::binding_job_enter_hook(JSContext*, void* job_context, void* opaque) {
    WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
    BindingAsyncContext* previous = NULL;
    if (self &&
        (!self->current_binding_id_.empty() || self->binding_disposal_state_.deadline_ns != 0 ||
         self->binding_disposal_state_.interrupted || self->current_binding_call_scope_ != NULL)) {
        previous = new (std::nothrow) BindingAsyncContext();
        if (previous != NULL) {
            previous->binding_id = self->current_binding_id_;
            previous->request_id = self->current_binding_request_id_;
            previous->disposal_deadline_ns = self->binding_disposal_state_.deadline_ns;
            previous->disposal_interrupted = self->binding_disposal_state_.interrupted;
            previous->call_scope = retain_binding_call_scope(self->current_binding_call_scope_);
        }
    }
    if (self) {
        const BindingAsyncContext* captured = static_cast<const BindingAsyncContext*>(job_context);
        self->current_binding_id_ = captured != NULL ? captured->binding_id : "";
        self->current_binding_request_id_ = captured != NULL ? captured->request_id : 0;
        release_binding_call_scope(self->current_binding_call_scope_);
        self->current_binding_call_scope_ =
            captured != NULL ? retain_binding_call_scope(captured->call_scope) : NULL;
        self->binding_disposal_state_.enter_async(captured != NULL ? captured->disposal_deadline_ns
                                                                   : 0);
    }
    return previous;
}

void WorkerRuntime::binding_job_leave_hook(JSContext*, void* previous_context, void* opaque) {
    WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
    const BindingAsyncContext* previous = static_cast<const BindingAsyncContext*>(previous_context);
    bool async_disposal_interrupted = false;
    if (self) {
        self->current_binding_id_ = previous != NULL ? previous->binding_id : "";
        self->current_binding_request_id_ = previous != NULL ? previous->request_id : 0;
        release_binding_call_scope(self->current_binding_call_scope_);
        self->current_binding_call_scope_ =
            previous != NULL ? retain_binding_call_scope(previous->call_scope) : NULL;
        const uint64_t prev_deadline = previous != NULL ? previous->disposal_deadline_ns : 0;
        const bool prev_interrupted = previous != NULL && previous->disposal_interrupted;
        async_disposal_interrupted = self->binding_disposal_state_.leave_async(prev_deadline);
        if (prev_interrupted) {
            self->binding_disposal_state_.interrupted = true;
        }
    }
    delete previous;
    if (self && self->binding_shutdown_timed_out_ && !self->shutting_down_ &&
        !self->destroying_runtimes_) {
        std::fprintf(stderr, "BINDING SHUTDOWN TIMEOUT: %llu ms exceeded\n",
                     static_cast<unsigned long long>(kBindingShutdownTimeoutMs));
        std::fflush(stderr);
        self->flush_blocking();
        self->shutdown();
        return;
    }
    if (self && async_disposal_interrupted && !self->shutting_down_ &&
        !self->destroying_runtimes_ && !self->poisoned_) {
        self->enter_poison("binding async disposal interrupted");
    }
}

void WorkerRuntime::binding_job_release_hook(void* job_context, void* opaque) {
    (void)opaque;
    delete static_cast<BindingAsyncContext*>(job_context);
}

bool WorkerRuntime::binding_job_can_run_hook(JSContext*, void* context, void* opaque) {
    const WorkerRuntime* self = static_cast<const WorkerRuntime*>(opaque);
    if (!self || self->poisoned_) {
        return false;
    }
    const BindingAsyncContext* captured = static_cast<const BindingAsyncContext*>(context);
    if (!captured) {
        return true;
    }
    if (captured->call_scope && captured->call_scope->retired) {
        return false;
    }
    return true;
}

bool WorkerRuntime::binding_timer_allowed_hook(JSContext*, void* context, int, void* opaque) {
    return binding_job_can_run_hook(NULL, context, opaque);
}

bool WorkerRuntime::match_request_token_context(void* ctx_data, void* predicate_opaque) {
    const RequestToken* target = static_cast<const RequestToken*>(predicate_opaque);
    if (!ctx_data || !target) {
        return false;
    }
    return ctx_data == target;
}

bool WorkerRuntime::match_request_token_subscriber(void* sub_origin, void* predicate_opaque) {
    const RequestToken* target = static_cast<const RequestToken*>(predicate_opaque);
    const PromiseCreationScope* scope = static_cast<const PromiseCreationScope*>(sub_origin);
    return scope != NULL && target != NULL && scope->token == target;
}

bool WorkerRuntime::match_binding_scope_context(void* ctx_data, void* predicate_opaque) {
    const BindingCallScope* target = static_cast<const BindingCallScope*>(predicate_opaque);
    if (!ctx_data || !target) {
        return false;
    }
    const BindingAsyncContext* async_ctx = static_cast<const BindingAsyncContext*>(ctx_data);
    return async_ctx->call_scope && async_ctx->call_scope->call_id == target->call_id;
}

// Unified 4-step isolated hard-unwind settlement for User runtime microtasks
// (single-worker-cdp.md §7.4.6). JS_ExecutePendingJob has already consumed the
// hard-unwind exception into diag (Step 1) before invoking this hook.
int WorkerRuntime::user_job_hard_unwind_hook(JSContext* ctx, void* job_ctx,
                                             const JSHardUnwindDiag* diag, void* opaque) {
    (void)diag;
    WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
    if (!self) {
        return JS_JOB_UNWIND_STOP;
    }
    if (!self->ready_sent_) {
        self->startup_hard_terminated_ = true;
        if (self->runtime_) {
            TJS_StopRuntimeMicrotasks(self->runtime_);
        }
        return JS_JOB_UNWIND_STOP;
    }
    if (self->poisoned_) {
        if (self->runtime_) {
            TJS_StopRuntimeMicrotasks(self->runtime_);
        }
        return JS_JOB_UNWIND_STOP;
    }
    RequestToken* token = job_ctx ? static_cast<RequestToken*>(job_ctx) : self->current_token_;
    if (token) {
        const uint64_t req_id = token->request_id;
        const bool is_deadline_interrupt = self->interrupted_request_id_ == req_id;
        if (is_deadline_interrupt &&
            (token->connection_id != 0 || token->connection_dial_id != 0)) {
            // Connection-turn CPU budget interruption: keep interrupted_request_id_
            // set so connection_job_can_run blocks further turns on this connection
            // and deadline/connection teardown closes the channel cleanly without
            // emitting a spurious HTTP kError frame.
            return JS_JOB_UNWIND_CONTINUE;
        }
        token->hard_terminated = true;
        if (self->config_.module_worker_present && token->tail_active &&
            self->published_tail_groups_.contains(req_id)) {
            self->terminate_published_tail(req_id, is_deadline_interrupt
                                                       ? workerlet::protocol::kTailTimedOut
                                                       : workerlet::protocol::kTailCancelled);
            if (is_deadline_interrupt) {
                self->interrupted_request_id_ = 0;
            }
            return JS_JOB_UNWIND_CONTINUE;
        }
        self->fail_request_hard_terminated(
            req_id, is_deadline_interrupt ? "request deadline exceeded" : "execution terminated",
            is_deadline_interrupt ? workerlet::protocol::kErrorFlagTimeout : 0U);
        (void)JS_CancelJobsMatching(JS_GetRuntime(ctx), match_request_token_context,
                                    match_request_token_subscriber, token);
        tjs_cancel_context_timers(ctx, match_request_token_context, token);
        if (is_deadline_interrupt) {
            self->interrupted_request_id_ = 0;
        }
        return JS_JOB_UNWIND_CONTINUE;
    }
    self->interrupted_request_id_ = 0;
    return JS_JOB_UNWIND_CONTINUE;
}

// Unified 4-step isolated hard-unwind settlement for Binding runtime microtasks
// (single-worker-cdp.md §7.4.6).
int WorkerRuntime::binding_job_hard_unwind_hook(JSContext* ctx, void* job_ctx,
                                                const JSHardUnwindDiag* diag, void* opaque) {
    (void)diag;
    WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
    if (!self) {
        return JS_JOB_UNWIND_STOP;
    }
    TJSRuntime* target_qrt = self->find_binding_tjs_runtime_by_ctx(ctx);
    if (!self->ready_sent_) {
        self->startup_hard_terminated_ = true;
        if (target_qrt) {
            TJS_StopRuntimeMicrotasks(target_qrt);
        }
        return JS_JOB_UNWIND_STOP;
    }
    if (self->poisoned_ || self->binding_shutdown_timed_out_) {
        if (target_qrt) {
            TJS_StopRuntimeMicrotasks(target_qrt);
        }
        return JS_JOB_UNWIND_STOP;
    }
    const BindingAsyncContext* async_ctx = static_cast<const BindingAsyncContext*>(job_ctx);
    BindingCallScope* scope = async_ctx && async_ctx->call_scope
                                  ? async_ctx->call_scope
                                  : self->current_binding_call_scope_;
    if (scope) {
        scope->retired = true;
        const uint64_t cid = scope->call_id;
        if (cid < kSynthCdpCallIdMin) {
            auto found = self->pending_binding_calls_.find(cid);
            if (found != self->pending_binding_calls_.end()) {
                const BindingRuntimeMethodTable& table =
                    self->binding_tables_[found->second.table_index];
                JSValue err = workerlet::materialize_remote_error(
                    ctx, workerlet::RemoteErrorInfo::make_error("binding execution terminated"),
                    &table.intrinsics);
                self->settle_binding_call_error(cid, table, err);
            }
        }
        (void)JS_CancelJobsMatching(JS_GetRuntime(ctx), match_binding_scope_context,
                                    match_binding_scope_context, scope);
        tjs_cancel_context_timers(ctx, match_binding_scope_context, scope);
        if (self->binding_interrupted_call_id_ == cid) {
            self->binding_interrupted_call_id_ = 0;
        }
        return JS_JOB_UNWIND_CONTINUE;
    }
    self->binding_interrupted_call_id_ = 0;
    return JS_JOB_UNWIND_CONTINUE;
}

int WorkerRuntime::binding_resource_authorize_hook(JSContext*, void* owner, void* opaque) {
    WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
    const BindingAsyncContext* captured = static_cast<const BindingAsyncContext*>(owner);
    return self != NULL && owner != NULL && !self->current_binding_id_.empty() &&
                   self->current_binding_id_ == captured->binding_id
               ? 1
               : 0;
}

// Installs the binding identity, isolation, promise, and hard-unwind hooks
// on one Binding Runtime context (single-worker-cdp.md §7.4.6).
void WorkerRuntime::install_binding_async_hooks(JSContext* ctx) {
    JSRuntime* rt = JS_GetRuntime(ctx);
    JSJobContextHooks job_hooks;
    job_hooks.capture = binding_job_capture_hook;
    job_hooks.enter = binding_job_enter_hook;
    job_hooks.leave = binding_job_leave_hook;
    job_hooks.release = binding_job_release_hook;
    JS_SetJobContextHooks(rt, &job_hooks, this);
    JS_SetJobContextCanRunHook(rt, binding_job_can_run_hook, this);
    JSPromiseContextHooks promise_hooks;
    promise_hooks.capture = binding_job_capture_hook;
    promise_hooks.enter = binding_job_enter_hook;
    promise_hooks.leave = binding_job_leave_hook;
    promise_hooks.release = binding_job_release_hook;
    promise_hooks.can_run = binding_job_can_run_hook;
    promise_hooks.same_context = NULL;
    JS_SetPromiseContextHooks(rt, &promise_hooks, this);
    JS_SetJobHardUnwindHook(rt, binding_job_hard_unwind_hook, this);
    TJSAsyncContextHooks async_hooks;
    async_hooks.capture = binding_job_capture_hook;
    async_hooks.enter = binding_job_enter_hook;
    async_hooks.leave = binding_job_leave_hook;
    async_hooks.release = binding_job_release_hook;
    tjs_set_async_context_hooks(ctx, &async_hooks, this);
    TJSAsyncContextControlHooks ctrl_hooks;
    std::memset(&ctrl_hooks, 0, sizeof(ctrl_hooks));
    ctrl_hooks.can_run = binding_job_can_run_hook;
    ctrl_hooks.timer_allowed = binding_timer_allowed_hook;
    tjs_set_async_context_control_hooks(ctx, &ctrl_hooks, this);
    TJSResourceOwnerHooks owner_hooks;
    owner_hooks.capture = binding_job_capture_hook;
    owner_hooks.authorize = binding_resource_authorize_hook;
    owner_hooks.release = binding_job_release_hook;
    tjs_set_resource_owner_hooks(ctx, &owner_hooks, this);
}

// Frees one per-Binding runtime and every JSValue it owns. The User
// runtime stays alive: Binding handles close on the shared loop while
// the loop owner still exists.
void WorkerRuntime::release_binding_table(BindingRuntimeMethodTable* table) {
    if (table == NULL) {
        return;
    }
    if (table->ctx != NULL) {
        JS_FreeValue(table->ctx, table->factory_object);
        table->factory_object = JS_UNDEFINED;
        JS_FreeValue(table->ctx, table->promise_ctor);
        table->promise_ctor = JS_UNDEFINED;
        JS_FreeValue(table->ctx, table->promise_resolve);
        table->promise_resolve = JS_UNDEFINED;
        JS_FreeValue(table->ctx, table->promise_then);
        table->promise_then = JS_UNDEFINED;
        JS_FreeValue(table->ctx, table->abort_controller_ctor);
        table->abort_controller_ctor = JS_UNDEFINED;
        JS_FreeValue(table->ctx, table->abort);
        table->abort = JS_UNDEFINED;
        JS_FreeValue(table->ctx, table->abort_signal_getter);
        table->abort_signal_getter = JS_UNDEFINED;
        JS_FreeValue(table->ctx, table->rpc_target_proto);
        table->rpc_target_proto = JS_UNDEFINED;
        JS_FreeValue(table->ctx, table->clear_user_timing_scope);
        table->clear_user_timing_scope = JS_UNDEFINED;
        table->unscoped_has_user_timing = false;
        for (size_t i = 0; i < table->shutdown_callbacks.size(); ++i) {
            JS_FreeValue(table->ctx, table->shutdown_callbacks[i]);
        }
        table->shutdown_callbacks.clear();
        free_binding_js_bridge(table->ctx, &table->js_bridge);
        workerlet::free_binding_rpc_intrinsics(table->ctx, &table->intrinsics);
    }
    if (table->runtime != NULL) {
        TJS_FreeRuntime(table->runtime);
        table->runtime = NULL;
        table->ctx = NULL;
    }
}

RequestToken* WorkerRuntime::acquire_token(uint64_t generation, uint64_t request_id,
                                           uint64_t deadline_ns) {
    return token_pool_.acquire(generation, request_id, deadline_ns);
}

void WorkerRuntime::recycle_token(RequestToken* token) { token_pool_.recycle(token); }

void WorkerRuntime::retain_token(RequestToken* token) {
    if (token) {
        ++token->refs;
        retained_refs_ += 1;
    }
}

void WorkerRuntime::release_token(RequestToken* token) {
    if (!token || token->refs <= 0) {
        return;
    }
    retained_refs_ -= 1;
    if (--token->refs == 1 && token->terminal && token->registered && !token->connection_id &&
        !token->connection_dial_id && current_token_ != token &&
        responses_.find(token->request_id) == responses_.end()) {
        // All external refs (ResponseState, jobs, async resources) have
        // dropped for this terminal HTTP token; only the registry owner
        // ref remains. Reclaim immediately instead of waiting for the 10ms
        // tick.
        retained_refs_ -= 1;
        token->refs = 0;
        gc_skipped_since_settle_ = true;
    }
    if (token->refs == 0) {
        if (token->has_user_timing) {
            token->has_user_timing = false;
            clear_user_timing_scope(token->generation);
        }
        if (node_compat_) {
            node_compat_->clear_request_env(token->generation);
        }
        if (token->registered && (token->connection_id != 0 || token->connection_dial_id != 0)) {
            --active_connection_tokens_;
        }
        token->registered = false;
        token_registry_.erase(token->generation);
        if (!token->connection_id && !token->connection_dial_id) {
            auto http_it = http_tokens_by_request_id_.find(token->request_id);
            if (http_it != http_tokens_by_request_id_.end() && http_it->second == token) {
                http_tokens_by_request_id_.erase(http_it);
            }
        }
        if (token->connection_retired) {
            if (token->retired_previous)
                token->retired_previous->retired_next = token->retired_next;
            else
                retired_connection_tokens_ = token->retired_next;
            if (token->retired_next)
                token->retired_next->retired_previous = token->retired_previous;
        }
        recycle_token(token);
    }
}

uint64_t WorkerRuntime::active_request_id() const {
    return current_token_ ? current_token_->request_id : 0;
}

// §6.3: unified gate for request-level native APIs. Returns the active
// token, or NULL when the caller is allowed worker scope (audit paths
// with explicit id 0). Any violation throws and identity tampering
// poisons the worker via enter_poison().
RequestToken* WorkerRuntime::require_active_request(JSContext* ctx, uint64_t explicit_id,
                                                    bool has_explicit, bool allow_worker_scope,
                                                    const char* site) {
    if (poisoned_) {
        JS_ThrowInternalError(ctx, "worker poisoned");
        return NULL;
    }
    RequestToken* token = current_token_;
    if (!token) {
        // Worker scope is legal only where explicitly authorized; an
        // active request job always carries a token (capture is
        // fail-closed), so a missing token here means module-loading
        // or worker-scope execution.
        if (allow_worker_scope) {
            return NULL;
        }
        JS_ThrowInternalError(ctx, "no active request");
        return NULL;
    }
    if (has_explicit && (token->connection_id != 0 || token->connection_dial_id != 0)) {
        JS_ThrowInternalError(ctx, "connection event cannot access the HTTP response bridge");
        return NULL;
    }
    if (has_explicit && explicit_id != token->request_id) {
        if (diag_enabled_) {
            std::fprintf(stderr,
                         "POISON SITE identity-mismatch explicit=%llu active=%llu native=%s\n",
                         static_cast<unsigned long long>(explicit_id),
                         static_cast<unsigned long long>(token->request_id), site);
        }
        enter_poison("request identity mismatch");
        JS_ThrowInternalError(ctx, "request identity mismatch");
        return NULL;
    }
    if (token->terminal) {
        JS_ThrowInternalError(ctx, "request already settled");
        return NULL;
    }
    if (!token->registered) {
        if (diag_enabled_) {
            std::fprintf(stderr, "POISON SITE stale-token active=%llu\n",
                         static_cast<unsigned long long>(token->request_id));
        }
        enter_poison("stale request token");
        JS_ThrowInternalError(ctx, "stale request token");
        return NULL;
    }
    return token;
}

void WorkerRuntime::apply_gc_threshold_floor() {
    if (!ctx_) {
        return;
    }
    const size_t limit_quarter = static_cast<size_t>(config_.js_heap_limit / 4u);
    const size_t floor_bytes = std::min<size_t>(8u * 1024u * 1024u, limit_quarter);
    if (floor_bytes == 0) {
        return;
    }
    JSRuntime* rt = JS_GetRuntime(ctx_);
    if (JS_GetGCThreshold(rt) < floor_bytes) {
        JS_SetGCThreshold(rt, floor_bytes);
    }
}

bool WorkerRuntime::settle_request(uint64_t id) {
    auto http_it = http_tokens_by_request_id_.find(id);
    if (http_it == http_tokens_by_request_id_.end()) {
        return false;
    }
    RequestToken* token = http_it->second;
    if (token->terminal) {
        return false; // double settle
    }
    try {
        const bool live_upgrade_origin =
            token->upgrade_source_channel && origin_has_live_connection(token->generation);
        if (!live_upgrade_origin && !abandon_http_dials(token->generation)) {
            enter_poison("HTTP dial cancellation control budget exceeded");
            return false;
        }
    } catch (const std::bad_alloc&) {
        enter_poison("HTTP dial cancellation allocation failed");
        return false;
    }
    // §6.4: settle ends the ResponseState owner ref. The post-drain reclaim
    // then sees only the registry owner (refs==1 -> free) plus any surviving
    // job/resource refs (poison). The response entry itself survives until
    // the transport drains the terminal, so it must tolerate a NULL token
    // (erase_response and the bridges do).
    ResponseMap::iterator found = responses_.find(id);
    if (config_.module_worker_present) {
        if (found != responses_.end()) {
            found->second.settled = true;
            if (found->second.fast_request_signal != nullptr) {
                found->second.fast_request_signal->mark_settled();
                found->second.fast_request_signal = nullptr;
            }
            if (token->phase == workerlet::InvocationPhase::kHttpActive) {
                token->phase = workerlet::InvocationPhase::kHttpDraining;
            }
            return true;
        }
        if (token->tail_active || published_tail_groups_.contains(id)) {
            return true;
        }
        if (!token->upgrade_source_channel) {
            finalize_invocation(token, id);
            return true;
        }
    } else if (found != responses_.end()) {
        found->second.settled = true;
        if (found->second.fast_request_signal != nullptr) {
            found->second.fast_request_signal->mark_settled();
            found->second.fast_request_signal = nullptr;
        }
        release_token(found->second.token);
        found->second.token = NULL;
    }
    if (token->upgrade_source_channel) {
        auto erase_it = http_tokens_by_request_id_.find(id);
        if (erase_it != http_tokens_by_request_id_.end() && erase_it->second == token) {
            http_tokens_by_request_id_.erase(erase_it);
        }
        // Keep the initial Promise/timer scope with the accepted WebSocket
        // origin after the HTTP terminal. A native proxy alone has no
        // application owner and still expires at the next checkpoint.
        // Ordinary HTTP stays terminal.
        const bool was_conn = (token->connection_id != 0 || token->connection_dial_id != 0);
        token->connection_id = token->upgrade_source_channel;
        if (!was_conn && token->registered && token->connection_id != 0) {
            ++active_connection_tokens_;
        }
        token->origin_generation = token->generation;
        token->connection_event_settled = true;
        token->deadline_ns = 0;
        if (token->promise_creation_scope && token->promise_creation_scope->refs > 1 &&
            !token->promise_creation_scope->holds_connection_token) {
            retain_token(token);
            token->promise_creation_scope->holds_connection_token = true;
        }
        request_reclaim(token);
        return true;
    }
    token->terminal = true;
    apply_gc_threshold_floor();
    if (token->refs == 1 && token->registered && !token->connection_id &&
        !token->connection_dial_id && current_token_ != token &&
        responses_.find(id) == responses_.end()) {
        gc_skipped_since_settle_ = true;
        release_token(token);
        return true;
    }
    // §7.4: the normal completion path runs no drain; the deadline tick
    // performs the post-settle reclaim. The settle bridge runs inside the
    // .finally continuation, so the finally promise's own adoption chain is
    // still unwinding. Give the first reclaim round the same grace the
    // cancel path uses: terminalized tokens make every capability call
    // throw, so a one-round deferral cannot re-arm a continuation — it
    // only lets the chain's post-settle promise reactions release before the
    // leak decision.
    token->last_reclaim_refs_ = token->refs;
    token->reclaim_grace = true;
    // §7.4: the normal completion path runs no drain; the deadline tick
    // performs the post-settle reclaim.
    request_reclaim(token);
    if (diag_enabled_) {
        std::fprintf(stderr, "SETTLE request_id=%llu ctx=%p refs=%d job_refs=%d async_refs=%d\n",
                     static_cast<unsigned long long>(id), static_cast<void*>(token), token->refs,
                     token->job_refs, token->async_refs);
    }
    return true;
}

// §6.4.3-5 + §7.4 poison state machine. Idempotent: the first reason
// wins, later triggers only increment the diagnostic counter. On entry
// every inflight token is terminalized once and its response rejected,
// so no capability can produce a side effect afterwards; the worker
// then drains on a strict poison deadline and exits (§7.4/§7.5).
void WorkerRuntime::enter_poison(const char* reason) {
    if (poisoned_) {
        if (reason != NULL) {
            poison_triggers_ += 1;
        }
        return;
    }
    poisoned_ = true;
    ensure_deadline_timer_armed();
    poison_reason_ = reason;
    poison_started_ns_ = uv_hrtime();
    poison_deadline_ns_ = poison_started_ns_ + kPoisonGraceNs;
    std::fprintf(stderr, "WORKER POISONED: %s\n", reason != NULL ? reason : "unspecified");
    for (ResponseMap::iterator it = responses_.begin(); it != responses_.end(); ++it) {
        if (it->second.token != NULL && !it->second.token->terminal) {
            it->second.token->terminal = true;
        }
        reject_pending(it->second, "worker poisoned");
    }
    // Poison is terminal for both heaps. Abort and erase every Binding
    // call now instead of retaining cross-runtime JSValues through the
    // grace period or waiting for an uncooperative Promise to settle.
    cancel_all_tails_local();
    while (!pending_binding_calls_.empty()) {
        cancel_all_binding_calls_for_request(pending_binding_calls_.begin()->second.request_id);
    }
    teardown_all_binding_handles(false);
}

// §7.4: the bounded drain window ends at the poison deadline; the
// worker then flushes and exits unconditionally (EOF -> host EXIT).
void WorkerRuntime::check_poison() {
    if (!poisoned_ || poison_exit_started_) {
        return;
    }
    if (uv_hrtime() >= poison_deadline_ns_) {
        initiate_poison_exit();
    }
}

void WorkerRuntime::initiate_poison_exit() {
    if (poison_exit_started_) {
        return;
    }
    poison_exit_started_ = true;
    if (diag_enabled_) {
        std::fprintf(stderr, "POISON EXIT reason=%s retained=%llu triggers=%llu\n",
                     poison_reason_ != NULL ? poison_reason_ : "unspecified",
                     static_cast<unsigned long long>(retained_refs_),
                     static_cast<unsigned long long>(poison_triggers_));
    }
    flush_blocking();
    shutdown();
}

// §6.4.3-5 + §7.4: after a drain (or the settle tick), a token must be
// held by nothing but the registry. refs==1 with the response gone means
// nothing can ever resume the chain (any live continuation holds a
// captured ref), so the token is reclaimed. A token whose response ended
// while a chain is still unwinding defers inside a bounded window:
// both non-terminal and terminal chains defer only for jobs that are
// already queued or refs that are observably falling. A Promise reaction
// parked on an unfired resource is detached work, not completion-chain
// progress. Past the per-token window any surviving refs poison the
// worker.
bool WorkerRuntime::has_provisional_coupling(const RequestToken* token) const {
    if (!token || token->terminal)
        return false;
    for (const auto& item : connections_) {
        const auto& owner = item.second;
        if (owner.coupling_token == token && owner.origin_generation == token->generation &&
            owner.committed && owner.awaiting_activation && !owner.abandoned)
            return true;
    }
    return false;
}

void WorkerRuntime::release_coupling(ConnectionOwner& owner) {
    RequestToken* token = owner.coupling_token;
    owner.coupling_token = nullptr;
    owner.coupling_deadline_ns = 0;
    if (token) {
        request_reclaim(token);
        release_token(token);
    }
}

void WorkerRuntime::release_origin_token(ConnectionOwner& owner) {
    RequestToken* token = owner.origin_token;
    owner.origin_token = nullptr;
    if (token) {
        token->connection_event_settled = true;
        token->terminal = true;
        request_reclaim(token);
        release_token(token);
    }
}

void WorkerRuntime::reclaim_settled_tokens() {
    if (ctx_ != NULL) {
        tjs_cancel_unreffed_context_timers(ctx_, resource_matches_settled_http_token, this);
    }
    std::vector<uint64_t> reclaimable;
    for (auto it = token_registry_.begin(); it != token_registry_.end(); ++it) {
        RequestToken* token = it->second;
        if ((token->connection_id || token->connection_dial_id) && !token->terminal &&
            token->connection_event_settled && token->refs == 1) {
            reclaimable.push_back(it->first);
            continue;
        }
        if (has_provisional_coupling(token)) {
            // Only the private, origin-matched connection lease grants
            // this exception. expire_connection_events() bounds the wait.
            reclaim_pending_ = true;
            continue;
        }
        if ((token->connection_id || token->connection_dial_id) && token->terminal &&
            !token->connection_event_settled && token->deadline_ns &&
            uv_hrtime() < token->deadline_ns) {
            // Revoked capabilities and a finite Promise cleanup owner
            // are separate. This event is not detached HTTP work.
            reclaim_pending_ = true;
            continue;
        }
        // §7.4: remember the refs of the previous round before
        // updating; a candidate whose refs are still falling is a
        // chain actively unwinding (the cancel continuation's promise
        // reactions release refs across several rounds), not a
        // detached continuation. The baseline is refreshed on every
        // observation so the first candidate round after a cancel
        // compares against the post-continuation count.
        const int prev_reclaim_refs = token->last_reclaim_refs_;
        token->last_reclaim_refs_ = token->refs;
        const auto response_it = responses_.find(token->request_id);
        const bool response_gone = response_it == responses_.end();
        if (config_.module_worker_present && !response_gone && response_it->second.token == token) {
            continue; // ResponseState still owns a ref while draining terminal frame
        }
        if (!token->terminal &&
            (token->connection_id != 0 || token->connection_dial_id != 0 || !response_gone ||
             token->phase == workerlet::InvocationPhase::kHttpDraining || token->tail_active)) {
            continue; // in flight and healthy
        }
        if (token->refs == 1) {
            reclaimable.push_back(it->first);
        } else if ((!token->terminal &&
                    (defer_reclaim_while_live(token) || token->refs < prev_reclaim_refs ||
                     token->reclaim_grace)) ||
                   (token->terminal && reclaim_settle_window_open(token) &&
                    (token->reclaim_grace ||
                     JS_IsJobPendingWithContext(JS_GetRuntime(ctx_), token) ||
                     token->refs < prev_reclaim_refs))) {
            if (token->reclaim_grace) {
                // §7.4: the first reclaim after a settle or cancel
                // defers unconditionally — the completion path's
                // finally/adoption chain is still unwinding and its
                // captured refs fall across later ticks; a terminal
                // token cannot run a side-effecting continuation
                // (require_active_request throws), so the one-round
                // grace only sharpens the leak decision.
                token->reclaim_grace = false;
                if (diag_enabled_) {
                    std::fprintf(stderr, "RECLAIM GRACE id=%llu refs=%llu\n",
                                 static_cast<unsigned long long>(token->request_id),
                                 static_cast<unsigned long long>(token->refs));
                }
            }
            // The response is gone and the chain has not settled.
            // Refs are held by a live JS chain that is actively
            // unwinding — pending jobs or refs falling against the
            // previous round's baseline. Defer the poison decision to
            // the next tick — the tick's drain+GC will reclaim once
            // the chain settles. A non-terminal chain parked on an
            // unfired timer defers nothing: the poison lands before
            // the timer can run its continuation (the timeout-path
            // regression: the 80ms timer's continuation emitted a
            // native LOG inside the poison grace). Bounded by
            // kReclaimSettleWindowNs (see reclaim_settle_window_open).
            if (diag_enabled_) {
                std::fprintf(stderr, "RECLAIM DEFER request_id=%llu refs=%llu\n",
                             static_cast<unsigned long long>(token->request_id),
                             static_cast<unsigned long long>(token->refs));
            }
            reclaim_pending_ = true;
        } else {
            if (diag_enabled_) {
                std::fprintf(stderr,
                             "POISON TRIGGER request_id=%llu refs=%llu terminal=%d"
                             " job_refs=%d async_refs=%d pending=%d ctx=%p\n",
                             static_cast<unsigned long long>(token->request_id),
                             static_cast<unsigned long long>(token->refs), token->terminal ? 1 : 0,
                             token->job_refs, token->async_refs,
                             JS_IsJobPendingWithContext(JS_GetRuntime(ctx_), token) ? 1 : 0,
                             static_cast<void*>(token));
            }
            enter_poison(token->terminal ? "terminal continuation leak"
                                         : "detached resource after response end");
        }
    }
    for (size_t i = 0; i < reclaimable.size(); ++i) {
        release_token(token_registry_[reclaimable[i]]);
    }
}

// §7.4: a fresh reclaim request (settle / cancel / timeout) starts a
// full cycle: any in-flight retry sequence (deferred poison while a
// chain was still live) ends, so the next deadline tick runs the
// unconditional drain+GC before the reclaim decision.
//
// Cancel, timeout and settle share one semantics: a live non-terminal
// token whose response is gone defers only while jobs are pending
// (the chain is actively winding down); a chain parked on an unfired
// timer is a detached continuation and poisons on the next tick. A
// settled token gets the same one-round GC grace but no special parked
// Promise-reaction exemption.
void WorkerRuntime::request_reclaim(RequestToken* token) {
    reclaim_pending_ = true;
    ensure_deadline_timer_armed();
    if (token != NULL && token->reclaim_deadline_ns == 0) {
        token->reclaim_deadline_ns = uv_hrtime() + kReclaimSettleWindowNs;
    }
}

// §7.4: each request receives one absolute settle window. Other requests
// can schedule reclaim work but cannot extend this token's deadline.
bool WorkerRuntime::reclaim_settle_window_open(const RequestToken* token) const {
    return token != NULL && token->reclaim_deadline_ns != 0 &&
           uv_hrtime() < token->reclaim_deadline_ns;
}

// §7.4: true while the JS side still has pending jobs that could
// settle a non-terminal chain (the cancel continuation's promise
// reactions, the reject timers of an abort path). Bounded: past
// kReclaimSettleWindowNs from the first deferral the chain is treated
// as a detached continuation even if jobs remain, and the worker
// poisons instead of deferring forever.
//
// A chain parked on a uv timer that has not fired is NOT a deferral
// reason: letting it fire later would run the continuation — exactly
// the timeout-path hazard where the 80ms timer's continuation emitted
// a native LOG after the request timed out. Timer deferral was removed
// for both hard and soft reclaims; the poison then lands before the
// timer fires and the terminalized token makes the continuation's
// capability call throw (require_active_request).
bool WorkerRuntime::defer_reclaim_while_live(RequestToken* token) {
    if (!reclaim_settle_window_open(token)) {
        return false;
    }
    // Per-request, not runtime-global: unrelated requests' pending jobs
    // must not keep deferring this token's poison decision (an 80ms
    // detached timer otherwise rides on other traffic's job queue).
    return token != NULL && JS_IsJobPendingWithContext(JS_GetRuntime(ctx_), token) != 0;
}

void WorkerRuntime::erase_response(ResponseMap::iterator it) {
    if (it == responses_.end()) {
        return;
    }
    const uint64_t id = it->first;
    if (it->second.fast_request_signal != nullptr) {
        it->second.fast_request_signal->mark_settled();
        it->second.fast_request_signal = nullptr;
    }
    RequestToken* token = it->second.token;
    const bool was_settled = it->second.settled;
    const bool tail_owned = token != NULL && token->tail_active;
    // A response terminal is also the lifetime boundary for every
    // fire-and-forget Binding call created by that request (unless handed
    // off to an active Module Worker tail).
    if (!tail_owned) {
        if (token != NULL) {
            cancel_binding_calls_for_owner(id, io_context_identity(token));
        } else {
            cancel_all_binding_calls_for_request(id);
        }
    }
    if (channels_)
        channels_->teardown_handshake(id);
    if (it->second.upgrade_channel_id) {
        auto owner = connections_.find(it->second.upgrade_channel_id);
        if (owner != connections_.end() && !owner->second.committed) {
            RequestToken* previous = current_token_;
            current_token_ = it->second.token;
            JSValue error = JS_NewString(ctx_, "WebSocket handshake cancelled");
            JSValue result = JS_Call(ctx_, owner->second.reject, JS_UNDEFINED, 1, &error);
            JS_FreeValue(ctx_, result);
            JS_FreeValue(ctx_, error);
            current_token_ = previous;
            JS_FreeValue(ctx_, owner->second.callback);
            JS_FreeValue(ctx_, owner->second.resolve);
            JS_FreeValue(ctx_, owner->second.reject);
            release_coupling(owner->second);
            release_origin_token(owner->second);
            connections_.erase(owner);
        }
    }
    if (token && !tail_owned && !token->connection_id && !token->connection_dial_id &&
        !it->second.upgrade_channel_id && !origin_has_live_connection(token->generation) &&
        !has_provisional_coupling(token)) {
        // A resolved fetch may leave an unread native response reachable
        // from application globals. Its transport belongs to this finished
        // HTTP request; retiring it releases its captured context without
        // running application callbacks after the response terminal.
        // Promoted/provisional connection owners retain their own lifetime.
        tjs_cancel_context_httpclients(ctx_, resource_matches_exact_token, token);
        tjs_cancel_unreffed_context_timers(ctx_, resource_matches_exact_token, token);
    }
    release_token(it->second.token);
    it->second.token = NULL;
    responses_.erase(id);
    if (config_.module_worker_present && was_settled && token != NULL && !tail_owned &&
        !token->upgrade_source_channel && token->phase != workerlet::InvocationPhase::kFinalized &&
        !token->terminal) {
        finalize_invocation(token, id);
        return;
    }
    auto http_it = http_tokens_by_request_id_.find(id);
    if (http_it != http_tokens_by_request_id_.end()) {
        RequestToken* settled = http_it->second;
        if (settled != NULL && settled->terminal && settled->refs == 1 && settled->registered &&
            !settled->connection_id && !settled->connection_dial_id && current_token_ != settled) {
            gc_skipped_since_settle_ = true;
            release_token(settled);
        }
    }
}

bool WorkerRuntime::has_token_needing_gc_reclaim() const {
    for (auto it = token_registry_.begin(); it != token_registry_.end(); ++it) {
        const RequestToken* token = it->second;
        if (!token || token->refs <= 1) {
            continue;
        }
        if (token->terminal) {
            return true;
        }
        if (token->connection_id != 0 || token->connection_dial_id != 0) {
            if (token->connection_event_settled) {
                return true;
            }
            continue;
        }
        if (token->phase == workerlet::InvocationPhase::kHttpDraining || token->tail_active) {
            continue;
        }
        if (responses_.find(token->request_id) == responses_.end()) {
            return true;
        }
    }
    return false;
}

bool WorkerRuntime::is_timer_idle() const {
    return responses_.empty() && candidate_tail_groups_.empty() && published_tail_groups_.empty() &&
           pending_tail_terminals_.empty() && retained_refs_ == 0 && !reclaim_pending_ &&
           !poisoned_ && pending_memory_metrics_ == 0 && pending_binding_calls_.empty() &&
           binding_streams_.empty() && stream_work_queue_.empty() && signal_work_queue_.empty() &&
           binding_handles_.empty() && pending_handle_disposals_.empty() &&
           !binding_scheduler_.has_pending_work() && connections_.empty() &&
           pending_connections_.empty() && channel_controls_.empty() &&
           (!channels_ || channels_->idle());
}

void WorkerRuntime::ensure_deadline_timer_armed() {
    if (!deadline_timer_initialized_ || deadline_timer_started_ || shutting_down_) {
        return;
    }
    channel_clock_ms_ = uv_hrtime() / 1000000;
    if (uv_timer_start(&deadline_timer_, deadline_timer_callback, 10, 10) == 0) {
        deadline_timer_started_ = true;
    }
}

void WorkerRuntime::deadline_timer_callback(uv_timer_t* timer) {
    WorkerRuntime* self = static_cast<WorkerRuntime*>(timer->data);
    if (!self) {
        return;
    }
#if defined(__APPLE__)
    if (self->config_.process_memory_limit != 0) {
        self->enforce_darwin_memory_limit();
    }
#endif
    if (self->channels_) {
        const uint64_t now_ms = uv_hrtime() / 1000000;
        const uint64_t elapsed = now_ms - self->channel_clock_ms_;
        self->channel_clock_ms_ = now_ms;
        if (!self->channels_->advance_time(elapsed)) {
            self->send_error(0, "channel confirmation timeout");
            self->flush_output();
            self->shutdown();
            return;
        }
    }
    self->expire_connection_events();
    self->pump_channels();
    // Binding RPC v2 (M4A/F10/R5): both per-call timeout expirations and
    // handle lease expirations advance strictly through the scheduler's
    // shared per-turn control budget.
    if (!self->binding_tables_.empty()) {
        const uint64_t now = uv_hrtime();
        if (self->has_expired_binding_call(now) ||
            (!self->binding_handles_.empty() &&
             !self->binding_handles_.collect_expired(now).empty())) {
            self->binding_scheduler_.wake();
        }
        self->binding_scheduler_.run_turn();
    }
    // §7.4: settle leaves no drain on the normal path, so the tick
    // performs the post-settle reclaim (may poison), then checks the
    // poison deadline before expiring requests.
    if (self->reclaim_pending_) {
        self->reclaim_pending_ = false;
        self->drain_jobs();
        if (self->pending_memory_metrics_ > 0 || self->has_token_needing_gc_reclaim()) {
            self->gc_skipped_since_settle_ = false;
            JS_RunGC(JS_GetRuntime(self->ctx_));
        } else {
            self->gc_skipped_since_settle_ = true;
        }
        self->reclaim_settled_tokens();
    }
    self->check_poison();
    while (!self->shutting_down_ && self->pending_memory_metrics_ > 0) {
        --self->pending_memory_metrics_;
        if (!self->write_memory_metrics()) {
            self->shutdown();
            return;
        }
    }
    if (!self->diag_enabled_) {
        self->expire_requests();
        self->expire_tails();
        self->pump_pending_tail_terminals();
        if (!self->shutting_down_ && self->deadline_timer_started_ && self->is_timer_idle()) {
            uv_timer_stop(&self->deadline_timer_);
            self->deadline_timer_started_ = false;
        }
        return;
    }
    const size_t index = static_cast<size_t>(self->current_phase_);
    if (index < 5) {
        self->phase_counts_[index] += 1;
    }
    self->phase_samples_ += 1;
    if (self->phase_samples_ % 300 == 0) {
        std::fprintf(stderr, "PHASE idle=%llu read=%llu process=%llu js=%llu flush=%llu\n",
                     static_cast<unsigned long long>(self->phase_counts_[0]),
                     static_cast<unsigned long long>(self->phase_counts_[1]),
                     static_cast<unsigned long long>(self->phase_counts_[2]),
                     static_cast<unsigned long long>(self->phase_counts_[3]),
                     static_cast<unsigned long long>(self->phase_counts_[4]));
        std::fprintf(stderr, "TOKENS retained=%llu\n",
                     static_cast<unsigned long long>(self->retained_refs_));
    }
    self->expire_requests();
    self->expire_tails();
    self->pump_pending_tail_terminals();
}

void WorkerRuntime::execution_context_finalizer(JSRuntime* rt, JSValue val) {
    if (!g_worker || g_worker->execution_context_class_id_ == 0) {
        return;
    }
    ExecutionContextData* data = static_cast<ExecutionContextData*>(
        JS_GetOpaque(val, g_worker->execution_context_class_id_));
    if (data != nullptr) {
        js_free_rt(rt, data);
    }
}

JSValue WorkerRuntime::js_execution_context_ctor(JSContext* ctx, JSValueConst, int, JSValueConst*) {
    return JS_ThrowTypeError(ctx, "Illegal constructor");
}

void WorkerRuntime::emit_wait_until_rejection_log(uint64_t request_id, JSContext* ctx,
                                                  JSValueConst reason) {
    if (poisoned_ || shutting_down_) {
        return;
    }
    const std::string level = "error";
    const std::string message = std::string("waitUntil rejected: ") + to_string(ctx, reason);
    workerlet::protocol::Frame frame;
    frame.type = workerlet::protocol::kLog;
    frame.flags = 0;
    frame.request_id = request_id;
    workerlet::protocol::append_u16(&frame.payload, static_cast<uint16_t>(level.size()));
    frame.payload.insert(frame.payload.end(), level.begin(), level.end());
    const size_t max_msg = workerlet::protocol::kMaxPayloadSize > frame.payload.size()
                               ? workerlet::protocol::kMaxPayloadSize - frame.payload.size()
                               : 0;
    const size_t copy_len = std::min(message.size(), max_msg);
    frame.payload.insert(frame.payload.end(), message.begin(), message.begin() + copy_len);
    queue_output(frame);
}

bool WorkerRuntime::write_tail_lifecycle_frame_now(
    uint64_t request_id, const workerlet::protocol::TailLifecyclePayload& payload) {
    workerlet::protocol::Frame frame;
    frame.version = workerlet::protocol::kVersion;
    frame.type = workerlet::protocol::kTailLifecycle;
    frame.flags = 0;
    frame.request_id = request_id;
    if (!workerlet::protocol::encode_tail_lifecycle(payload, &frame.payload)) {
        return false;
    }
    return queue_output(frame);
}

void WorkerRuntime::pump_pending_tail_terminals() {
    while (!pending_tail_terminals_.empty() &&
           has_output_capacity(workerlet::protocol::kHeaderSize +
                               workerlet::protocol::kTailLifecyclePayloadSize)) {
        const PendingTailTerminal item = pending_tail_terminals_.front();
        if (!write_tail_lifecycle_frame_now(item.request_id, item.payload)) {
            break;
        }
        pending_tail_terminals_.pop_front();
    }
    if (!pending_tail_terminals_.empty()) {
        update_poll();
        ensure_deadline_timer_armed();
    }
}

void WorkerRuntime::enqueue_or_buffer_tail_terminal(
    uint64_t request_id, const workerlet::protocol::TailLifecyclePayload& payload) {
    if (shutting_down_) {
        return;
    }
    if (pending_tail_terminals_.empty() &&
        has_output_capacity(workerlet::protocol::kHeaderSize +
                            workerlet::protocol::kTailLifecyclePayloadSize)) {
        if (write_tail_lifecycle_frame_now(request_id, payload)) {
            return;
        }
    }
    PendingTailTerminal item;
    item.request_id = request_id;
    item.payload = payload;
    pending_tail_terminals_.push_back(item);
    update_poll();
    ensure_deadline_timer_armed();
}

void WorkerRuntime::abandon_tail_channels(uint64_t request_id, uint64_t owner_generation) {
    (void)request_id;
    try {
        (void)abandon_origin_dials(owner_generation);
    } catch (const std::bad_alloc&) {
        enter_poison("tail channel cancellation allocation failed");
    }
}

// Single root invocation finalizer for negotiated Module Worker (module-worker-runtime.md §4.4).
// Strictly isolated from conn_origin_token by token / token->generation.
void WorkerRuntime::finalize_invocation(RequestToken* token, uint64_t request_id) {
    if (!token || token->phase == workerlet::InvocationPhase::kFinalized) {
        return;
    }
    token->phase = workerlet::InvocationPhase::kFinalized;
    token->terminal = true;
    token->hard_terminated = true;
    token->tail_active = false;
    token->deadline_ns = 0;

    auto http_it = http_tokens_by_request_id_.find(request_id);
    if (http_it != http_tokens_by_request_id_.end() && http_it->second == token) {
        http_tokens_by_request_id_.erase(http_it);
    }

    if (ctx_ != NULL) {
        tjs_cancel_context_timers(ctx_, resource_matches_exact_token, token);
        tjs_cancel_context_httpclients(ctx_, resource_matches_exact_token, token);
        cancel_binding_calls_for_owner(request_id, token->generation);
        abandon_tail_channels(request_id, token->generation);
        (void)JS_CancelJobsMatching(JS_GetRuntime(ctx_), match_request_token_context,
                                    match_request_token_subscriber, token);
    }
    apply_gc_threshold_floor();
    if (token->refs == 1 && token->registered && !token->connection_id &&
        !token->connection_dial_id && current_token_ != token &&
        responses_.find(request_id) == responses_.end()) {
        gc_skipped_since_settle_ = true;
        release_token(token);
        return;
    }
    token->last_reclaim_refs_ = token->refs;
    token->reclaim_grace = true;
    request_reclaim(token);
}

void WorkerRuntime::drop_candidate_tail_silent(uint64_t request_id) {
    TailGroup* group = candidate_tail_groups_.find_ptr(request_id);
    if (!group) {
        return;
    }
    RequestToken* tok = group->token;
    candidate_tail_groups_.erase(request_id);
    if (tok != NULL) {
        release_token(tok);
    }
}

void WorkerRuntime::terminate_published_tail(uint64_t request_id, uint8_t terminal_kind) {
    TailGroup* group = published_tail_groups_.find_ptr(request_id);
    if (!group) {
        return;
    }
    RequestToken* tok = group->token;
    const uint32_t settled = tok ? tok->wait_until_settled : 0;
    const uint32_t rejected = tok ? tok->wait_until_rejected : 0;
    published_tail_groups_.erase(request_id);

    workerlet::protocol::TailLifecyclePayload payload;
    payload.event_kind = terminal_kind;
    payload.active_tails_total = static_cast<uint32_t>(published_tail_groups_.size());
    payload.settled_count = settled;
    payload.rejected_count = rejected;
    enqueue_or_buffer_tail_terminal(request_id, payload);

    if (tok != NULL) {
        finalize_invocation(tok, request_id);
        release_token(tok); // Drop the TailGroup's owner ref after finalize.
    }
    flush_output();
}

void WorkerRuntime::expire_tails() {
    if (!config_.module_worker_present || published_tail_groups_.empty() ||
        inspector_paused_count_ > 0) {
        return;
    }
    const uint64_t now = uv_hrtime();
    std::vector<uint64_t> expired;
    for (const auto& slot : published_tail_groups_.raw_slots()) {
        if (!slot.occupied) {
            continue;
        }
        const TailGroup& g = slot.second;
        if (!g.awaiting_http_terminal && g.tail_deadline_ns != 0 && now >= g.tail_deadline_ns) {
            expired.push_back(slot.first);
        }
    }
    for (size_t i = 0; i < expired.size(); ++i) {
        terminate_published_tail(expired[i], workerlet::protocol::kTailTimedOut);
    }
}

void WorkerRuntime::cancel_all_tails_local() {
    std::vector<uint64_t> cands;
    for (const auto& slot : candidate_tail_groups_.raw_slots()) {
        if (slot.occupied) {
            cands.push_back(slot.first);
        }
    }
    for (size_t i = 0; i < cands.size(); ++i) {
        TailGroup* g = candidate_tail_groups_.find_ptr(cands[i]);
        RequestToken* tok = g ? g->token : nullptr;
        candidate_tail_groups_.erase(cands[i]);
        if (tok) {
            finalize_invocation(tok, cands[i]);
            release_token(tok);
        }
    }
    std::vector<uint64_t> pubs;
    for (const auto& slot : published_tail_groups_.raw_slots()) {
        if (slot.occupied) {
            pubs.push_back(slot.first);
        }
    }
    for (size_t i = 0; i < pubs.size(); ++i) {
        TailGroup* g = published_tail_groups_.find_ptr(pubs[i]);
        RequestToken* tok = g ? g->token : nullptr;
        const uint32_t settled = tok ? tok->wait_until_settled : 0;
        const uint32_t rejected = tok ? tok->wait_until_rejected : 0;
        published_tail_groups_.erase(pubs[i]);
        if (!shutting_down_ && !poisoned_) {
            workerlet::protocol::TailLifecyclePayload payload;
            payload.event_kind = workerlet::protocol::kTailCancelled;
            payload.active_tails_total = static_cast<uint32_t>(published_tail_groups_.size());
            payload.settled_count = settled;
            payload.rejected_count = rejected;
            enqueue_or_buffer_tail_terminal(pubs[i], payload);
        }
        if (tok) {
            finalize_invocation(tok, pubs[i]);
            release_token(tok);
        }
    }
}

WorkerRuntime::TailAdmissionResult
WorkerRuntime::admit_or_publish_tail_before_terminal(uint64_t id, ResponseState& state,
                                                     size_t http_terminal_wire_size,
                                                     bool is_upgrade, bool eligible_terminal) {
    if (!config_.module_worker_present) {
        return TailAdmissionResult::kEmitHttpOnly;
    }
    // Check Step 2 of an already-published two-step segmented 101 first.
    if (TailGroup* pub = published_tail_groups_.find_ptr(id)) {
        if (pub->awaiting_http_terminal) {
            return has_output_capacity(http_terminal_wire_size)
                       ? TailAdmissionResult::kPublishedWithHttp
                       : TailAdmissionResult::kDeferBackpressure;
        }
        return TailAdmissionResult::kEmitHttpOnly;
    }
    TailGroup* cand = candidate_tail_groups_.find_ptr(id);
    if (!cand || cand->pending_count == 0) {
        drop_candidate_tail_silent(id);
        return TailAdmissionResult::kEmitHttpOnly;
    }
    const bool eligible = eligible_terminal && !state.cancelled && !poisoned_ && !shutting_down_ &&
                          cand->token != NULL && !cand->token->http_failed_hard &&
                          !cand->token->hard_terminated &&
                          config_.module_worker.tail_timeout_ms > 0 &&
                          published_tail_groups_.size() < config_.module_worker.max_active_tails;
    if (!eligible) {
        drop_candidate_tail_silent(id);
        return TailAdmissionResult::kEmitHttpOnly;
    }
    // Strict cross-request_id FIFO barrier: flush pending_tail_terminals_ before any new
    // kTailEntered.
    if (!pending_tail_terminals_.empty()) {
        pump_pending_tail_terminals();
        if (!pending_tail_terminals_.empty()) {
            return TailAdmissionResult::kDeferBackpressure;
        }
    }
    const size_t kTailFrameWireSize =
        workerlet::protocol::kHeaderSize + workerlet::protocol::kTailLifecyclePayloadSize;
    const size_t max_q = config_.max_queued_bytes;
    if (kTailFrameWireSize + http_terminal_wire_size <= max_q) {
        if (!has_output_capacity(kTailFrameWireSize + http_terminal_wire_size)) {
            return TailAdmissionResult::kDeferBackpressure;
        }
        TailGroup promoted = *cand;
        promoted.awaiting_http_terminal = false;
        promoted.pending_terminal_kind = 0;
        candidate_tail_groups_.erase(id);
        published_tail_groups_.emplace(id, promoted);
        workerlet::protocol::TailLifecyclePayload entered;
        entered.event_kind = workerlet::protocol::kTailEntered;
        entered.active_tails_total = static_cast<uint32_t>(published_tail_groups_.size());
        entered.settled_count = 0;
        entered.rejected_count = 0;
        if (!write_tail_lifecycle_frame_now(id, entered)) {
            enter_poison("failed to write kTailEntered frame");
            return TailAdmissionResult::kDeferBackpressure;
        }
        return TailAdmissionResult::kPublishedWithHttp;
    }
    // Two-step segmented commit for large-header 101 (S <= max_q < 40 + S).
    if (is_upgrade && http_terminal_wire_size <= max_q) {
        if (!has_output_capacity(kTailFrameWireSize)) {
            return TailAdmissionResult::kDeferBackpressure;
        }
        TailGroup promoted = *cand;
        promoted.awaiting_http_terminal = true;
        promoted.pending_terminal_kind = 0;
        candidate_tail_groups_.erase(id);
        published_tail_groups_.emplace(id, promoted);
        workerlet::protocol::TailLifecyclePayload entered;
        entered.event_kind = workerlet::protocol::kTailEntered;
        entered.active_tails_total = static_cast<uint32_t>(published_tail_groups_.size());
        entered.settled_count = 0;
        entered.rejected_count = 0;
        if (!write_tail_lifecycle_frame_now(id, entered)) {
            enter_poison("failed to write segmented kTailEntered frame");
            return TailAdmissionResult::kDeferBackpressure;
        }
        update_poll();
        ensure_deadline_timer_armed();
        return TailAdmissionResult::kStep1PublishedOnly;
    }
    drop_candidate_tail_silent(id);
    return TailAdmissionResult::kEmitHttpOnly;
}

void WorkerRuntime::on_tail_http_terminal_committed(uint64_t id, RequestToken* token) {
    TailGroup* pub = published_tail_groups_.find_ptr(id);
    if (!pub) {
        return;
    }
    pub->awaiting_http_terminal = false;
    if (pub->pending_count == 0 || pub->pending_terminal_kind != 0) {
        const uint8_t kind = pub->pending_terminal_kind != 0
                                 ? pub->pending_terminal_kind
                                 : static_cast<uint8_t>(workerlet::protocol::kTailCompleted);
        terminate_published_tail(id, kind);
        return;
    }
    const uint64_t now = uv_hrtime();
    const uint64_t tail_ns =
        static_cast<uint64_t>(config_.module_worker.tail_timeout_ms) * UINT64_C(1000000);
    const uint64_t deadline = saturating_add_u64(now, tail_ns);
    pub->tail_deadline_ns = deadline;
    RequestToken* tail_tok = pub->token ? pub->token : token;
    if (tail_tok != NULL) {
        tail_tok->phase = workerlet::InvocationPhase::kTailActive;
        tail_tok->tail_active = true;
        tail_tok->deadline_ns = deadline;
    }
    ensure_deadline_timer_armed();
}

JSValue WorkerRuntime::js_wait_until_on_settle(JSContext* ctx, JSValueConst, int argc,
                                               JSValueConst* argv, int magic, JSValue* func_data) {
    WorkerRuntime* self = g_worker;
    if (!self || !func_data) {
        return JS_UNDEFINED;
    }
    uint64_t request_id = 0;
    uint64_t owner_generation = 0;
    if (JS_ToBigUint64(ctx, &request_id, func_data[0]) != 0 ||
        JS_ToBigUint64(ctx, &owner_generation, func_data[1]) != 0) {
        return JS_UNDEFINED;
    }
    auto tok_it = self->token_registry_.find(owner_generation);
    if (tok_it == self->token_registry_.end()) {
        return JS_UNDEFINED;
    }
    RequestToken* token = tok_it->second;
    if (!token || token->request_id != request_id ||
        token->phase == workerlet::InvocationPhase::kFinalized || token->terminal ||
        token->hard_terminated) {
        return JS_UNDEFINED;
    }
    const bool is_rejected = (magic != 0);
    token->wait_until_settled += 1;
    if (is_rejected) {
        token->wait_until_rejected += 1;
        JSValueConst reason = argc > 0 ? argv[0] : JS_UNDEFINED;
        self->emit_wait_until_rejection_log(request_id, ctx, reason);
    }
    if (TailGroup* cand = self->candidate_tail_groups_.find_ptr(request_id)) {
        if (cand->owner_generation == owner_generation && cand->pending_count > 0) {
            cand->pending_count -= 1;
            if (cand->pending_count == 0) {
                self->drop_candidate_tail_silent(request_id);
            }
        }
        return JS_UNDEFINED;
    }
    if (TailGroup* pub = self->published_tail_groups_.find_ptr(request_id)) {
        if (pub->owner_generation == owner_generation && pub->pending_count > 0) {
            pub->pending_count -= 1;
            if (pub->pending_count == 0) {
                if (pub->awaiting_http_terminal) {
                    pub->pending_terminal_kind = workerlet::protocol::kTailCompleted;
                } else {
                    self->terminate_published_tail(request_id, workerlet::protocol::kTailCompleted);
                }
            }
        }
    }
    return JS_UNDEFINED;
}

JSValue WorkerRuntime::js_execution_context_wait_until(JSContext* ctx, JSValueConst this_val,
                                                       int argc, JSValueConst* argv) {
    if (!g_worker || g_worker->execution_context_class_id_ == 0) {
        return JS_ThrowTypeError(ctx, "ExecutionContext is not initialized");
    }
    ExecutionContextData* data = static_cast<ExecutionContextData*>(
        JS_GetOpaque2(ctx, this_val, g_worker->execution_context_class_id_));
    if (data == nullptr) {
        return JS_EXCEPTION;
    }
    RequestToken* token = g_worker->current_token_;
    if (g_worker->poisoned_ || token == nullptr || token->generation != data->owner_generation ||
        token->request_id != data->request_id ||
        token->phase == workerlet::InvocationPhase::kFinalized || token->terminal ||
        token->hard_terminated || token->http_failed_hard) {
        return JS_ThrowTypeError(ctx, "ExecutionContext is no longer active");
    }
    if (argc < 1) {
        return JS_ThrowTypeError(ctx, "ctx.waitUntil requires 1 argument");
    }
    // Step (c): Pre-conversion quota check & reservation (module-worker-runtime.md §4.2).
    if (token->wait_until_registered >= kMaxWaitUntilPromisesPerInvocation) {
        return JS_ThrowRangeError(ctx, "ctx.waitUntil limit exceeded");
    }
    token->wait_until_registered += 1;

    // Step (d): Convert via startup-captured intrinsic Promise.resolve and attach eager
    // settlement callbacks via startup-captured intrinsic Promise.prototype.then.
    JSValue resolved = JS_Call(ctx, g_worker->intrinsic_promise_resolve_,
                               g_worker->intrinsic_promise_ctor_, 1, &argv[0]);
    if (JS_IsException(resolved)) {
        token->wait_until_registered -= 1;
        return JS_EXCEPTION;
    }
    JSValue cb_data[2] = {
        JS_NewBigUint64(ctx, data->request_id),
        JS_NewBigUint64(ctx, data->owner_generation),
    };
    if (JS_IsException(cb_data[0]) || JS_IsException(cb_data[1])) {
        JS_FreeValue(ctx, cb_data[0]);
        JS_FreeValue(ctx, cb_data[1]);
        JS_FreeValue(ctx, resolved);
        token->wait_until_registered -= 1;
        return JS_EXCEPTION;
    }
    JSValue handlers[2] = {
        JS_NewCFunctionData2(ctx, js_wait_until_on_settle, "onWaitUntilFulfill", 1, 0, 2, cb_data),
        JS_NewCFunctionData2(ctx, js_wait_until_on_settle, "onWaitUntilReject", 1, 1, 2, cb_data),
    };
    JS_FreeValue(ctx, cb_data[0]);
    JS_FreeValue(ctx, cb_data[1]);
    if (JS_IsException(handlers[0]) || JS_IsException(handlers[1])) {
        JS_FreeValue(ctx, handlers[0]);
        JS_FreeValue(ctx, handlers[1]);
        JS_FreeValue(ctx, resolved);
        token->wait_until_registered -= 1;
        return JS_EXCEPTION;
    }
    JSValue derived = JS_Call(ctx, g_worker->intrinsic_promise_then_, resolved, 2, handlers);
    JS_FreeValue(ctx, handlers[0]);
    JS_FreeValue(ctx, handlers[1]);
    JS_FreeValue(ctx, resolved);
    if (JS_IsException(derived)) {
        token->wait_until_registered -= 1;
        return JS_EXCEPTION;
    }
    JS_FreeValue(ctx, derived);

    // Step (e): Commit to published_tail_groups_ (if already published) or
    // candidate_tail_groups_.
    if (TailGroup* pub = g_worker->published_tail_groups_.find_ptr(data->request_id)) {
        if (pub->owner_generation == data->owner_generation) {
            pub->pending_count += 1;
            g_worker->ensure_deadline_timer_armed();
            return JS_UNDEFINED;
        }
    }
    if (TailGroup* cand = g_worker->candidate_tail_groups_.find_ptr(data->request_id)) {
        cand->pending_count += 1;
    } else {
        TailGroup fresh;
        fresh.token = token;
        fresh.owner_generation = data->owner_generation;
        fresh.pending_count = 1;
        g_worker->retain_token(token);
        g_worker->candidate_tail_groups_.emplace(data->request_id, fresh);
    }
    g_worker->ensure_deadline_timer_armed();
    return JS_UNDEFINED;
}

JSValue WorkerRuntime::create_execution_context(uint64_t request_id, uint64_t owner_generation) {
    JSValue obj =
        JS_NewObjectProtoClass(ctx_, execution_context_proto_, execution_context_class_id_);
    if (JS_IsException(obj)) {
        return obj;
    }
    ExecutionContextData* data =
        static_cast<ExecutionContextData*>(js_malloc(ctx_, sizeof(ExecutionContextData)));
    if (data == nullptr) {
        JS_FreeValue(ctx_, obj);
        return JS_ThrowOutOfMemory(ctx_);
    }
    data->request_id = request_id;
    data->owner_generation = owner_generation;
    JS_SetOpaque(obj, data);
    return obj;
}

// A request whose response has ended keeps a bounded terminal tombstone:
// the Host may still deliver request-direction frames (body, end) that
// were queued before RESPONSE_END was processed — the IPC is a
// SOCK_STREAM, so no ordering is guaranteed between the Host's writes
// and the Runtime's reads. Frames for a tombstoned id are idempotent
// no-ops; frames for an id that never existed still fail closed.
void WorkerRuntime::notify_event_sources_final(uint64_t id) {
    if (destroying_runtimes_ || ctx_ == NULL || !JS_IsFunction(ctx_, close_event_sources_)) {
        return;
    }
    RequestToken* saved_token = current_token_;
    current_token_ = NULL;
    JSValue arg = JS_NewInt64(ctx_, static_cast<int64_t>(id));
    JSValue res = JS_Call(ctx_, close_event_sources_, JS_UNDEFINED, 1, &arg);
    JS_FreeValue(ctx_, arg);
    if (JS_IsException(res)) {
        JSValue exc = JS_GetException(ctx_);
        JS_FreeValue(ctx_, exc);
    } else {
        JS_FreeValue(ctx_, res);
    }
    current_token_ = saved_token;
}

void WorkerRuntime::clear_user_timing_scope(uint64_t scope_id) {
    if (destroying_runtimes_ || ctx_ == NULL || !JS_IsFunction(ctx_, clear_user_timing_scope_)) {
        return;
    }
    RequestToken* saved_token = current_token_;
    current_token_ = NULL;
    JSValue arg = JS_NewFloat64(ctx_, static_cast<double>(scope_id));
    JSValue res = JS_Call(ctx_, clear_user_timing_scope_, JS_UNDEFINED, 1, &arg);
    JS_FreeValue(ctx_, arg);
    if (JS_IsException(res)) {
        JSValue exc = JS_GetException(ctx_);
        JS_FreeValue(ctx_, exc);
    } else {
        JS_FreeValue(ctx_, res);
    }
    current_token_ = saved_token;
}

void WorkerRuntime::clear_binding_user_timing_scope(BindingRuntimeMethodTable& table,
                                                    uint64_t scope_id) {
    if (destroying_runtimes_ || table.ctx == NULL ||
        !JS_IsFunction(table.ctx, table.clear_user_timing_scope)) {
        return;
    }
    BindingCallScope* saved_scope = current_binding_call_scope_;
    const uint64_t saved_disposal_deadline = binding_disposal_state_.deadline_ns;
    const uint64_t saved_shutdown_deadline = binding_shutdown_deadline_ns_;
    current_binding_call_scope_ = NULL;
    binding_disposal_state_.deadline_ns = 0;
    binding_shutdown_deadline_ns_ = 0;
    JSValue arg = JS_NewFloat64(table.ctx, static_cast<double>(scope_id));
    JSValue res = JS_Call(table.ctx, table.clear_user_timing_scope, JS_UNDEFINED, 1, &arg);
    JS_FreeValue(table.ctx, arg);
    if (JS_IsException(res)) {
        JSValue exc = JS_GetException(table.ctx);
        JS_FreeValue(table.ctx, exc);
    } else {
        JS_FreeValue(table.ctx, res);
    }
    binding_shutdown_deadline_ns_ = saved_shutdown_deadline;
    binding_disposal_state_.deadline_ns = saved_disposal_deadline;
    current_binding_call_scope_ = saved_scope;
}

void WorkerRuntime::flush_unscoped_binding_user_timing_by_index(size_t table_index) {
    if (current_binding_call_scope_ != NULL || table_index >= binding_tables_.size()) {
        return;
    }
    BindingRuntimeMethodTable& table = binding_tables_[table_index];
    if (table.unscoped_has_user_timing) {
        table.unscoped_has_user_timing = false;
        clear_binding_user_timing_scope(table, 0);
    }
}

void WorkerRuntime::flush_unscoped_binding_user_timing_by_id(const std::string& binding_id) {
    auto it = binding_table_index_.find(binding_id);
    if (it != binding_table_index_.end()) {
        flush_unscoped_binding_user_timing_by_index(it->second);
    }
}

void WorkerRuntime::flush_all_unscoped_binding_user_timing() {
    if (current_binding_call_scope_ != NULL) {
        return;
    }
    for (size_t i = 0; i < binding_tables_.size(); ++i) {
        if (binding_tables_[i].unscoped_has_user_timing) {
            binding_tables_[i].unscoped_has_user_timing = false;
            clear_binding_user_timing_scope(binding_tables_[i], 0);
        }
    }
}

void WorkerRuntime::on_binding_scope_final_release(const std::string& binding_id, uint64_t call_id,
                                                   void* opaque) {
    WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
    if (self == NULL || self->destroying_runtimes_) {
        return;
    }
    auto it = self->binding_table_index_.find(binding_id);
    if (it != self->binding_table_index_.end() && it->second < self->binding_tables_.size()) {
        self->clear_binding_user_timing_scope(self->binding_tables_[it->second], call_id);
    }
}

void WorkerRuntime::remember_terminal(uint64_t id) {
    terminal_requests_.insert(id);
    notify_event_sources_final(id);
}

bool WorkerRuntime::is_terminal(uint64_t id) const { return terminal_requests_.contains(id); }

void WorkerRuntime::remember_cancelled(uint64_t id) { cancelled_requests_.insert(id); }

bool WorkerRuntime::is_cancelled_tombstone(uint64_t id) const {
    return cancelled_requests_.contains(id);
}

bool WorkerRuntime::cancel_request(uint64_t id, bool from_channel_cancel) {
    if (id == 0) {
        return false;
    }
    ResponseMap::iterator state = responses_.find(id);
    if (state == responses_.end()) {
        // Under negotiated Module Worker (workerlet/app-v3), a late kCancel(id)
        // after HTTP terminal commit is an idempotent no-op that never
        // disturbs an already-published tail or an active connection owner.
        if (!config_.module_worker_present) {
            cancel_all_binding_calls_for_request(id);
        }
        return true;
    }
    RequestToken* cancelled_token = state->second.token;
    if (cancelled_token != NULL) {
        cancelled_token->http_failed_hard = true;
        cancel_binding_calls_for_owner(id, io_context_identity(cancelled_token));
    } else {
        cancel_all_binding_calls_for_request(id);
    }
    if (config_.module_worker_present) {
        if (TailGroup* pub = published_tail_groups_.find_ptr(id)) {
            if (pub->awaiting_http_terminal) {
                // Aborted in the segmented 101 Step 1 -> Step 2 gap:
                // emit paired kTailCancelled FIRST, erase published group.
                terminate_published_tail(id, workerlet::protocol::kTailCancelled);
            }
        } else {
            drop_candidate_tail_silent(id);
        }
    }
    const bool was_settled = state->second.settled;
    state->second.cancelled = true;
    if (!was_settled) {
        remember_cancelled(id);
        if (state->second.fast_request_signal != nullptr) {
            state->second.fast_request_signal->mark_cancelled();
            state->second.fast_request_signal = nullptr;
        }
    } else if (state->second.fast_request_signal != nullptr) {
        state->second.fast_request_signal->mark_settled();
        state->second.fast_request_signal = nullptr;
    }
    reject_pending(state->second, "request canceled");
    bool called = true;
    if (!was_settled && state->second.has_js_state) {
        RequestToken* saved_token = current_token_;
        current_token_ = state->second.token;
        called = call_id_bridge(cancel_request_, id);
        current_token_ = saved_token;
    }
    if (cancelled_token != NULL) {
        retain_token(cancelled_token);
    }
    if (config_.module_worker_present && !from_channel_cancel) {
        // Module Worker §4.1 Path B1: every wire-transmitted ordinary HTTP
        // request emits exactly one deterministic HTTP terminal frame.
        send_error(id, "request canceled", 0);
        pump_response_output();
        if (interrupted_request_id_ == id) {
            interrupted_request_id_ = 0;
        }
        // Drain cancel microtasks (such as ReadableStream reader.cancel() ->
        // underlyingSource.cancel(), AbortSignal reactions, and finally hooks)
        // BEFORE finalize_invocation() sweeps remaining leaked jobs/timers.
        drain_jobs();
        if (cancelled_token != NULL) {
            const bool already_finalized =
                cancelled_token->phase == workerlet::InvocationPhase::kFinalized;
            release_token(cancelled_token);
            if (!already_finalized) {
                finalize_invocation(cancelled_token, id);
            }
        }
        drain_jobs();
        return called;
    }
    erase_response(state);
    remember_terminal(id);
    pump_response_output();
    if (interrupted_request_id_ == id) {
        interrupted_request_id_ = 0;
    }
    /*
         * cancelRequest aborts the JavaScript Request synchronously, but its
         * Promise reactions (framework error conversion, finally blocks and
         * disposal hooks) are QuickJS jobs. This bridge is driven by our own
         * libuv handle, outside txiki's normal JS-callback job drain.
         */
    drain_jobs();
    if (config_.module_worker_present && cancelled_token != NULL) {
        const bool already_finalized =
            cancelled_token->phase == workerlet::InvocationPhase::kFinalized;
        release_token(cancelled_token);
        if (!already_finalized) {
            finalize_invocation(cancelled_token, id);
        }
        drain_jobs();
    } else if (!config_.module_worker_present && cancelled_token != NULL) {
        release_token(cancelled_token);
        cancelled_token->last_reclaim_refs_ = cancelled_token->refs;
        cancelled_token->reclaim_grace = true;
        request_reclaim(cancelled_token);
    }
    return called;
}

void WorkerRuntime::expire_requests() {
    const uint64_t now = uv_hrtime();
    std::vector<uint64_t> expired;
    for (ResponseMap::const_iterator it = responses_.begin(); it != responses_.end(); ++it) {
        // kOpen and kEndPending both keep a live deadline: deferring
        // a ResponseEnd must not silently cancel the timeout. Once a
        // timeout or error moved the request to kFailurePending the
        // deadline is disarmed and later ticks must not re-run the
        // cancel path (design §3.5).
        if ((it->second.phase == ResponsePhase::kOpen ||
             it->second.phase == ResponsePhase::kEndPending) &&
            it->second.deadline_ns != 0 && now >= it->second.deadline_ns) {
            expired.push_back(it->first);
        }
    }
    for (size_t index = 0; index < expired.size(); ++index) {
        const uint64_t id = expired[index];
        ResponseMap::iterator state = responses_.find(id);
        if (state == responses_.end()) {
            continue;
        }
        RequestToken* expired_token = state->second.token;
        // Timeout fires exactly once: disarm the deadline and move
        // to TerminalPending before the cancel bridge runs, so a
        // saturated queue cannot re-trigger it on the next tick.
        state->second.deadline_ns = 0;
        if (state->second.token != NULL) {
            state->second.token->deadline_ns = 0;
            state->second.token->http_failed_hard = true;
        }
        if (config_.module_worker_present) {
            if (TailGroup* pub = published_tail_groups_.find_ptr(id)) {
                if (pub->awaiting_http_terminal) {
                    terminate_published_tail(id, workerlet::protocol::kTailCancelled);
                }
            } else {
                drop_candidate_tail_silent(id);
            }
        }
        const bool was_settled = state->second.settled;
        state->second.phase = ResponsePhase::kFailurePending;
        state->second.cancelled = true;
        if (!was_settled) {
            remember_cancelled(id);
            if (state->second.fast_request_signal != nullptr) {
                state->second.fast_request_signal->mark_cancelled();
                state->second.fast_request_signal = nullptr;
            }
        } else if (state->second.fast_request_signal != nullptr) {
            state->second.fast_request_signal->mark_settled();
            state->second.fast_request_signal = nullptr;
        }
        reject_pending(state->second, "request timed out");
        if (expired_token != NULL) {
            cancel_binding_calls_for_owner(id, io_context_identity(expired_token));
        } else {
            cancel_all_binding_calls_for_request(id);
        }
        interrupted_request_id_ = id;
        if (!was_settled && state->second.has_js_state) {
            RequestToken* saved_token = current_token_;
            current_token_ = expired_token;
            call_id_bridge(cancel_request_, id);
            current_token_ = saved_token;
        }
        if (expired_token != NULL) {
            retain_token(expired_token);
        }
        send_error(id, "request deadline exceeded", workerlet::protocol::kErrorFlagTimeout);
        interrupted_request_id_ = 0;
        drain_jobs();
        if (config_.module_worker_present && expired_token != NULL) {
            const bool already_finalized =
                expired_token->phase == workerlet::InvocationPhase::kFinalized;
            release_token(expired_token);
            if (!already_finalized) {
                finalize_invocation(expired_token, id);
            }
            drain_jobs();
        } else {
            if (expired_token != NULL) {
                release_token(expired_token);
            }
            request_reclaim(expired_token);
        }
    }
}

bool WorkerRuntime::has_binding_shutdown_callbacks() const {
    for (size_t i = 0; i < binding_tables_.size(); ++i) {
        if (!binding_tables_[i].shutdown_callbacks.empty()) {
            return true;
        }
    }
    return false;
}

void WorkerRuntime::binding_shutdown_timer_callback(uv_timer_t* timer) {
    WorkerRuntime* self = static_cast<WorkerRuntime*>(timer->data);
    if (!self || self->shutting_down_) {
        return;
    }
    self->binding_shutdown_timed_out_ = true;
    std::fprintf(stderr, "BINDING SHUTDOWN TIMEOUT: %llu ms exceeded (%zu pending)\n",
                 static_cast<unsigned long long>(kBindingShutdownTimeoutMs),
                 self->binding_shutdown_pending_ids_.size());
    std::fflush(stderr);
    self->flush_blocking();
    self->shutdown();
}

JSValue WorkerRuntime::on_binding_shutdown_settled(JSContext* ctx, JSValueConst, int argc,
                                                   JSValueConst* argv, int magic,
                                                   JSValue* func_data) {
    WorkerRuntime* self = binding_worker_from_context(ctx);
    if (!self || self->shutting_down_ || self->destroying_runtimes_ ||
        !self->binding_shutdown_in_progress_) {
        return JS_UNDEFINED;
    }
    const bool rejected = magic != 0;
    if (rejected && argc > 0 && !self->binding_shutdown_timed_out_) {
        std::string binding_id;
        if (!JS_IsUndefined(func_data[1])) {
            size_t len = 0;
            const char* text = JS_ToCStringLen(ctx, &len, func_data[1]);
            if (text != NULL) {
                binding_id.assign(text, len);
                JS_FreeCString(ctx, text);
            }
        }
        std::string detail = to_string(ctx, argv[0]);
        if (!binding_id.empty()) {
            self->redact_binding_log(binding_id, &detail);
        }
        std::fprintf(stderr, "BINDING SHUTDOWN ERROR (%s): %s\n",
                     binding_id.empty() ? "unknown" : binding_id.c_str(), detail.c_str());
        std::fflush(stderr);
    }
    uint64_t shutdown_id = 0;
    if (workerlet::binding_call_id_from_js(ctx, func_data[0], &shutdown_id)) {
        self->binding_shutdown_pending_ids_.erase(shutdown_id);
    }
    if (!self->binding_shutdown_dispatching_ &&
        (self->binding_shutdown_timed_out_ || self->binding_shutdown_pending_ids_.empty())) {
        self->flush_blocking();
        self->shutdown();
    }
    return JS_UNDEFINED;
}

void WorkerRuntime::begin_graceful_shutdown() {
    if (shutting_down_ || binding_shutdown_in_progress_) {
        return;
    }
    cancel_all_tails_local();
    if (poisoned_ || destroying_runtimes_ || runtime_ == NULL ||
        !has_binding_shutdown_callbacks()) {
        shutdown();
        return;
    }
    binding_shutdown_in_progress_ = true;
    binding_shutdown_dispatching_ = true;
    binding_shutdown_timed_out_ = false;
    binding_shutdown_pending_ids_.clear();

    // Quiesce User/RPC queues and Host channels while keeping the shared
    // libuv loop and Binding runtimes alive for bounded onShutdown I/O.
    while (!pending_binding_calls_.empty()) {
        cancel_all_binding_calls_for_request(pending_binding_calls_.begin()->second.request_id);
    }
    teardown_all_binding_handles(false);
    teardown_all_binding_streams();
    binding_scheduler_.detach();
    binding_scheduler_.clear_queues();
    clear_connections();
    if (channels_) {
        channels_->teardown_all(workerlet::protocol::kCancelShutdown);
    }
    if (deadline_timer_initialized_) {
        if (deadline_timer_started_) {
            uv_timer_stop(&deadline_timer_);
            deadline_timer_started_ = false;
        }
        if (!uv_is_closing(reinterpret_cast<uv_handle_t*>(&deadline_timer_))) {
            uv_close(reinterpret_cast<uv_handle_t*>(&deadline_timer_), NULL);
        }
        deadline_timer_initialized_ = false;
    }

    // Single absolute monotonic deadline shared across Layer 1 (QuickJS
    // interrupt handler) and Layer 2 (libuv hard timer); never refreshed.
    binding_shutdown_deadline_ns_ = uv_hrtime() + kBindingShutdownTimeoutNs;
    if (uv_timer_init(TJS_GetLoop(runtime_), &binding_shutdown_timer_) != 0) {
        binding_shutdown_dispatching_ = false;
        shutdown();
        return;
    }
    binding_shutdown_timer_.data = this;
    binding_shutdown_timer_initialized_ = true;
    if (uv_timer_start(&binding_shutdown_timer_, binding_shutdown_timer_callback,
                       kBindingShutdownTimeoutMs, 0) != 0) {
        binding_shutdown_dispatching_ = false;
        shutdown();
        return;
    }
    binding_shutdown_timer_started_ = true;

    // Run registered onShutdown callbacks in reverse Binding creation order
    // and LIFO within each Binding, under each Binding's own capability gate.
    for (size_t idx = binding_tables_.size(); idx > 0; --idx) {
        if (binding_shutdown_timed_out_ || shutting_down_) {
            break;
        }
        BindingRuntimeMethodTable& table = binding_tables_[idx - 1];
        if (table.ctx == NULL || table.shutdown_callbacks.empty()) {
            continue;
        }
        std::vector<JSValue> callbacks;
        callbacks.swap(table.shutdown_callbacks);
        BindingWindowGuard binding_window(current_binding_id_, current_binding_request_id_,
                                          table.id, 0);
        for (size_t cb_idx = callbacks.size(); cb_idx > 0; --cb_idx) {
            JSValue cb = callbacks[cb_idx - 1];
            callbacks[cb_idx - 1] = JS_UNDEFINED;
            if (binding_shutdown_timed_out_ || shutting_down_) {
                JS_FreeValue(table.ctx, cb);
                continue;
            }
            JSValue ret = JS_Call(table.ctx, cb, JS_UNDEFINED, 0, NULL);
            JS_FreeValue(table.ctx, cb);
            if (JS_IsException(ret)) {
                JSValue exc = JS_GetException(table.ctx);
                if (!binding_shutdown_timed_out_) {
                    std::string detail = to_string(table.ctx, exc);
                    redact_binding_log(table.id, &detail);
                    std::fprintf(stderr, "BINDING SHUTDOWN ERROR (%s): %s\n", table.id.c_str(),
                                 detail.c_str());
                    std::fflush(stderr);
                }
                JS_FreeValue(table.ctx, exc);
                continue;
            }
            if (JS_IsObject(ret) || JS_IsFunction(table.ctx, ret)) {
                JSValue resolved =
                    JS_Call(table.ctx, table.promise_resolve, table.promise_ctor, 1, &ret);
                JS_FreeValue(table.ctx, ret);
                if (JS_IsException(resolved)) {
                    JSValue exc = JS_GetException(table.ctx);
                    if (!binding_shutdown_timed_out_) {
                        std::string detail = to_string(table.ctx, exc);
                        redact_binding_log(table.id, &detail);
                        std::fprintf(stderr, "BINDING SHUTDOWN ERROR (%s): %s\n", table.id.c_str(),
                                     detail.c_str());
                        std::fflush(stderr);
                    }
                    JS_FreeValue(table.ctx, exc);
                    continue;
                }
                const uint64_t shutdown_id = next_binding_shutdown_id_++;
                JSValue fn_data[2] = {
                    workerlet::binding_call_id_to_js(table.ctx, shutdown_id),
                    JS_NewStringLen(table.ctx, table.id.data(), table.id.size()),
                };
                if (JS_IsException(fn_data[0]) || JS_IsException(fn_data[1])) {
                    JS_FreeValue(table.ctx, fn_data[0]);
                    JS_FreeValue(table.ctx, fn_data[1]);
                    JS_FreeValue(table.ctx, resolved);
                    continue;
                }
                JSValue on_ok = JS_NewCFunctionData2(table.ctx, on_binding_shutdown_settled,
                                                     "onShutdownFulfilled", 1, 0, 2, fn_data);
                JSValue on_err = JS_NewCFunctionData2(table.ctx, on_binding_shutdown_settled,
                                                      "onShutdownRejected", 1, 1, 2, fn_data);
                JS_FreeValue(table.ctx, fn_data[0]);
                JS_FreeValue(table.ctx, fn_data[1]);
                if (JS_IsException(on_ok) || JS_IsException(on_err)) {
                    JS_FreeValue(table.ctx, on_ok);
                    JS_FreeValue(table.ctx, on_err);
                    JS_FreeValue(table.ctx, resolved);
                    continue;
                }
                binding_shutdown_pending_ids_.insert(shutdown_id);
                JSValue then_args[2] = {on_ok, on_err};
                JSValue chained = JS_Call(table.ctx, table.promise_then, resolved, 2, then_args);
                JS_FreeValue(table.ctx, on_ok);
                JS_FreeValue(table.ctx, on_err);
                JS_FreeValue(table.ctx, resolved);
                if (JS_IsException(chained)) {
                    binding_shutdown_pending_ids_.erase(shutdown_id);
                    JSValue exc = JS_GetException(table.ctx);
                    JS_FreeValue(table.ctx, exc);
                } else {
                    JS_FreeValue(table.ctx, chained);
                }
            } else {
                JS_FreeValue(table.ctx, ret);
            }
        }
        for (size_t i = 0; i < callbacks.size(); ++i) {
            JS_FreeValue(table.ctx, callbacks[i]);
        }
    }

    binding_shutdown_dispatching_ = false;
    if (binding_shutdown_timed_out_) {
        std::fprintf(stderr, "BINDING SHUTDOWN TIMEOUT: %llu ms exceeded\n",
                     static_cast<unsigned long long>(kBindingShutdownTimeoutMs));
        std::fflush(stderr);
        flush_blocking();
        shutdown();
        return;
    }
    if (binding_shutdown_pending_ids_.empty()) {
        flush_blocking();
        shutdown();
        return;
    }
    flush_output();
}

void WorkerRuntime::shutdown() {
    if (shutting_down_) {
        return;
    }
    shutting_down_ = true;
    stop_inspector_timers_and_abort();
    notify_event_sources_final(0);
    if (diag_enabled_ && !destroying_runtimes_ && ctx_ != NULL &&
        JS_IsFunction(ctx_, binding_init_stats_fn_)) {
        JSValue arr = JS_Call(ctx_, binding_init_stats_fn_, JS_UNDEFINED, 0, NULL);
        if (!JS_IsException(arr) && JS_IsArray(arr)) {
            int32_t vals[5] = {0, 0, 0, 0, 0};
            for (uint32_t i = 0; i < 5; ++i) {
                JSValue el = JS_GetPropertyUint32(ctx_, arr, i);
                JS_ToInt32(ctx_, &vals[i], el);
                JS_FreeValue(ctx_, el);
            }
            std::fprintf(stderr,
                         "BINDING_INIT_DIAG bridge_init=%d http_tracking=%d req_brands=%d "
                         "res_brands=%d active_js_requests=%d\n",
                         vals[0], vals[1], vals[2], vals[3], vals[4]);
            std::fflush(stderr);
        } else if (JS_IsException(arr)) {
            JSValue exc = JS_GetException(ctx_);
            JS_FreeValue(ctx_, exc);
        }
        JS_FreeValue(ctx_, arr);
    }
    teardown_all_binding_handles(false);
    teardown_all_binding_streams();
    binding_scheduler_.detach();
    binding_scheduler_.clear_queues();
    clear_connections();
    if (channels_)
        channels_->teardown_all(workerlet::protocol::kCancelShutdown);
    if (poll_started_) {
        uv_poll_stop(&poll_);
        if (!uv_is_closing(reinterpret_cast<uv_handle_t*>(&poll_))) {
            uv_close(reinterpret_cast<uv_handle_t*>(&poll_), NULL);
        }
        poll_started_ = false;
    }
    if (deadline_timer_initialized_) {
        if (deadline_timer_started_) {
            uv_timer_stop(&deadline_timer_);
            deadline_timer_started_ = false;
        }
        if (!uv_is_closing(reinterpret_cast<uv_handle_t*>(&deadline_timer_))) {
            uv_close(reinterpret_cast<uv_handle_t*>(&deadline_timer_), NULL);
        }
        deadline_timer_initialized_ = false;
    }
    if (binding_shutdown_timer_initialized_) {
        if (binding_shutdown_timer_started_) {
            uv_timer_stop(&binding_shutdown_timer_);
            binding_shutdown_timer_started_ = false;
        }
        if (!uv_is_closing(reinterpret_cast<uv_handle_t*>(&binding_shutdown_timer_))) {
            uv_close(reinterpret_cast<uv_handle_t*>(&binding_shutdown_timer_), NULL);
        }
        binding_shutdown_timer_initialized_ = false;
    }
    if (runtime_) {
        TJS_Stop(runtime_);
    }
}

} // namespace worker
} // namespace workerlet
