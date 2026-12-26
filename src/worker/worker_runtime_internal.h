#ifndef WORKERLET_WORKER_RUNTIME_INTERNAL_H
#define WORKERLET_WORKER_RUNTIME_INTERNAL_H

#include "worker/worker_runtime.h"
#include "worker/worker_runtime_io.h"

#if defined(__linux__)
#include <malloc.h>
#endif

#include "worker/binding_call_id_allocator.h"
#include "worker/binding_handle_table.h"
#include "worker/binding_rpc.h"
#include "worker/binding_rpc_ledger.h"
#include "worker/binding_scheduler.h"
#include "worker/binding_stream_table.h"
#include "common/bounded_id_set.h"
#include "common/capability_policy.h"
#include "common/channel_io.h"
#include "worker/worker_request_token.h"
#include "worker/node_compat.h"
#include "worker/worker_startup_policy.h"
#include <array>
#include <cstdint>

#include "common/egress_policy.h"
#include "worker/encoding_tables.h"
#include "worker/fetch_helpers.h"
#include "common/flat_u64_map.h"
#include "worker/inspector_snapshot_queue.h"
#include "common/ipc_validation.h"
#include "common/json_escape.h"
#include "common/outbound_buffer.h"
#include "common/protocol.h"
#include "worker/sandbox.h"
#include "workerlet/runtime.h"

extern "C" {
#include "quickjs-turbo.h"
#if defined(WORKERLET_DEBUGGER_ENABLED) && WORKERLET_DEBUGGER_ENABLED && defined(QJS_DEBUGGER)
#include "quickjs-turbo-debug.h"
#endif
#include "tjs.h"
#include "utils.h"
#include "uv.h"

int workerlet_tjs_set_ca_bundle_path(TJSRuntime* runtime, const char* path);
int workerlet_tjs_set_ca_bundle_pem(TJSRuntime* runtime, const char* path_label, const uint8_t* pem,
                                    size_t pem_len);
int workerlet_tjs_set_cookie_jar_path(TJSRuntime* runtime, const char* path);
int workerlet_tjs_set_sqlite_deadline(TJSRuntime* runtime, uint64_t (*deadline)(void*),
                                      void* opaque);
int workerlet_tjs_set_fs_policy(TJSRuntime* runtime,
                                int (*check)(void* opaque, const char* path, int access_kind,
                                             char* reason, size_t reason_size),
                                void* opaque);
int workerlet_tjs_set_stdio_policy(TJSRuntime* runtime,
                                   int (*check)(void* opaque, const char* stream, char* reason,
                                                size_t reason_size),
                                   void* opaque);
int workerlet_tjs_set_wasm_policy(TJSRuntime* runtime, int (*check)(void* opaque),
                                  uint64_t (*deadline)(void*), void* opaque);
// Binding v1 §4.1: registers the raw core.fs module on a runtime (the
// Binding Runtime only); every entry point is per-origin gated.
int workerlet_tjs_install_binding_fs(TJSRuntime* runtime);
int workerlet_tjs_harden_binding_core(TJSRuntime* runtime);
int workerlet_tjs_set_egress_policy(TJSRuntime* runtime,
                                    int (*check)(void* opaque, const char* host, uint16_t port,
                                                 const struct sockaddr* address,
                                                 socklen_t address_len, char* reason,
                                                 size_t reason_size),
                                    void* opaque);
JSModuleDef* tjs_module_loader(JSContext* ctx, const char* module_name, void* opaque,
                               JSValueConst attributes);
JSModuleDef* tjs__load_builtin(JSContext* ctx, const char* module_name);
// Binding v1 §5.1: drains a runtime's microtasks and deferred rejections,
// completing async module evaluation (quickjs-ng) before exports are read.
void tjs__execute_jobs(JSContext* ctx);
}

#include <errno.h>
// Included on every platform: workerlet_pollfd/workerlet_poll are used
// unconditionally in read_startup, and the header's POSIX branch is
// self-contained passthroughs.
#include "common/win32_compat.h"
#if !defined(_WIN32)
#include <dirent.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>
#endif
#if defined(__linux__)
#include "common/linux_uapi_compat.h"
#endif

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

extern "C" {
extern const uint8_t workerlet__bootstrap[];
extern const uint32_t workerlet__bootstrap_size;
extern const uint8_t workerlet__binding_bridge[];
extern const uint32_t workerlet__binding_bridge_size;
}

namespace workerlet {
namespace worker {

// Bound startup GC deferral to the existing 8 MiB threshold floor. Turbo
// further clamps the window to the runtime heap limit and restores the
// dynamic collector threshold on every exit, including failed startup.
class StartupGCWindow final {
  public:
    explicit StartupGCWindow(JSContext* ctx) : rt_(JS_GetRuntime(ctx)) {
        QJS_BeginStartupGCWindow(rt_, 8u * 1024u * 1024u);
    }
    ~StartupGCWindow() { QJS_EndStartupGCWindow(rt_); }
    StartupGCWindow(const StartupGCWindow&) = delete;
    StartupGCWindow& operator=(const StartupGCWindow&) = delete;

  private:
    JSRuntime* rt_;
};

// Requests whose response has ended keep at most this many terminal
// tombstones (see remember_terminal). The Host tracks at most
// config_.max_inflight requests at once and never reuses an id, so the
// oldest tombstone is always for a request whose late frames have long
// since drained.
static const size_t kMaxTerminalTombstones = 2048;

// §7.4: a poisoned worker gets a strictly bounded cleanup window. At the
// poison deadline the worker exits unconditionally (flush + stop), so a
// detached resource or leaked continuation cannot hold capacity forever.
static const uint64_t kPoisonGraceNs = 100 * 1000000ull; // 100ms

// Bounded worker-side ceiling for Binding onShutdown callbacks (Layer 1
// QuickJS interrupt + Layer 2 libuv timer), nested inside Host kShutdownGrace
// (2s SIGKILL Layer 3) so a hung or spinning cleanup hook can never stall
// scale-to-zero or drain.
static const uint64_t kBindingShutdownTimeoutMs = 1000;
static const uint64_t kBindingShutdownTimeoutNs = kBindingShutdownTimeoutMs * 1000000ull;

// §7.4: when a response is already gone yet a non-terminal token still
// holds refs, the JS chain may still be live — parked on a uv-loop timer
// that will fire and settle it inertly (the timeout/error paths skip
// workerletRequestSettled, so no settle signal arrives natively). Reclaim
// defers poison while pending JS work exists, but only for this bounded
// window: a timer that never settles (or a perpetual interval) must not
// pin the worker in deferral forever — after the window the token is
// treated as a detached continuation and the worker poisons.
static const uint64_t kReclaimSettleWindowNs = 2 * 1000000000ull; // 2s

static const uint64_t kSynthCdpCallIdMin = workerlet::BindingCallIdAllocator::kSynthMin;

struct BindingCallScope {
    std::string binding_id;
    uint64_t request_id = 0;
    uint64_t call_id = 0;
    uint32_t refs = 1;
    bool retired = false;
    bool cancelled = false;
    bool has_user_timing = false;
    void (*on_final_release)(const std::string& binding_id, uint64_t call_id, void* opaque) = NULL;
    void* release_opaque = NULL;

    BindingCallScope(const std::string& bid, uint64_t rid, uint64_t cid,
                     void (*final_cb)(const std::string&, uint64_t, void*) = NULL,
                     void* opaque = NULL)
        : binding_id(bid), request_id(rid), call_id(cid), refs(1), retired(false),
          has_user_timing(false), on_final_release(final_cb), release_opaque(opaque) {}
};

inline BindingCallScope* retain_binding_call_scope(BindingCallScope* scope) {
    if (scope) {
        ++scope->refs;
    }
    return scope;
}

inline void release_binding_call_scope(BindingCallScope* scope) {
    if (scope && --scope->refs == 0) {
        if (scope->has_user_timing && scope->on_final_release != NULL) {
            scope->has_user_timing = false;
            scope->on_final_release(scope->binding_id, scope->call_id, scope->release_opaque);
        }
        delete scope;
    }
}

// §7.7 + single-worker-cdp.md §7.4.6: restores the binding dispatch window and
// per-call isolation scope on scope exit so native gates and async hooks always
// observe a well-defined binding and call identity.
struct BindingWindowGuard {
    std::string& id_slot;
    uint64_t& request_slot;
    BindingCallScope** scope_slot = NULL;
    const std::string previous_id;
    const uint64_t previous_request;
    BindingCallScope* previous_scope = NULL;
    BindingWindowGuard(std::string& id_slot, uint64_t& request_slot, const std::string& id,
                       uint64_t request_id)
        : id_slot(id_slot), request_slot(request_slot), scope_slot(NULL), previous_id(id_slot),
          previous_request(request_slot), previous_scope(NULL) {
        id_slot = id;
        request_slot = request_id;
    }
    BindingWindowGuard(std::string& id_slot, uint64_t& request_slot, BindingCallScope*& call_slot,
                       const std::string& id, uint64_t request_id, BindingCallScope* next_scope)
        : id_slot(id_slot), request_slot(request_slot), scope_slot(&call_slot),
          previous_id(id_slot), previous_request(request_slot), previous_scope(call_slot) {
        id_slot = id;
        request_slot = request_id;
        call_slot = retain_binding_call_scope(next_scope);
    }
    ~BindingWindowGuard() {
        id_slot = previous_id;
        request_slot = previous_request;
        if (scope_slot != NULL) {
            release_binding_call_scope(*scope_slot);
            *scope_slot = previous_scope;
        }
    }
};

struct BindingAsyncContext {
    std::string binding_id;
    uint64_t request_id = 0;
    uint64_t disposal_deadline_ns = 0;
    bool disposal_interrupted = false;
    BindingCallScope* call_scope = NULL;

    ~BindingAsyncContext() { release_binding_call_scope(call_scope); }
};

typedef workerlet::WorkerStartupConfig WorkerConfig;

const size_t kStdioMessageLimit = 16u * 1024u;

// Result of a response-body enqueue (design §3.1).
enum class EnqueueResult {
    kQueued,     // all bytes entered the wire queue
    kWouldBlock, // no credit / no wire space: promise stays pending
    kFatal,      // protocol/state inconsistency: fail closed
};

struct PendingWrite {
    // Call-time snapshot of the unsent remainder of a blocked write
    // chunk or single-shot response body (design §3.2): copied into
    // native memory at the write call so mutating the source view
    // afterwards cannot alter the response, and segmented into wire
    // frames by pump_one without repeated JS API calls.
    std::vector<uint8_t> data;
    size_t offset; // bytes already written to the wire queue
    size_t size;
    JSValue resolve;
    JSValue reject;

    PendingWrite() : offset(0), size(0), resolve(JS_UNDEFINED), reject(JS_UNDEFINED) {}
};

// A terminal (ResponseEnd / Error) that could not enter the wire queue
// yet. Bounded metadata only; body bytes are discarded for errors.
struct TerminalPending {
    enum class Kind { kResponseEnd, kResponseError };
    Kind kind;
    std::string message;
    uint32_t error_flags = 0;
    bool debugger_terminated = false;
};

// Response lifecycle (design §3.5): explicit phases so the timeout and
// terminal paths execute exactly once even while the wire queue stays
// saturated.
enum class ResponsePhase {
    kOpen,           // normal processing, timeout armed
    kEndPending,     // ResponseEnd deferred (queue full / body draining);
                     // the deadline stays armed — the host may stall and
                     // the request must still time out
    kFailurePending, // error/timeout terminal deferred; deadline disarmed
};

// WP-02 §6.2: request identity token, captured by the QuickJS job-context
// hooks so every Promise reaction of a request carries that request's
// identity. refs: 1 from the registry owner, 1 while a ResponseState owns
// it, +1 per captured job. Freed only when the bootstrap chain settles and
// the post-drain reclaim drops the last (registry) ref.
using workerlet::PromiseCreationScope;
using workerlet::RequestToken;

struct ResponseState {
    uint32_t upgrade_channel_id = 0;
    uint64_t credit;
    uint64_t request_credit;
    uint64_t response_body_bytes_accepted;
    uint64_t deadline_ns;
    bool request_ended;
    bool has_js_state;
    bool settled;
    bool cancelled;
    bool in_pump_order;
    workerlet::IncomingRequestSignal* fast_request_signal;
    // One bounded response head may wait for wire space. Its body and
    // terminal cannot pass it, including when initial body credit is zero.
    workerlet::protocol::Frame pending_head;
    bool head_pending;
    std::vector<PendingWrite> pending;
    size_t pending_cursor;
    // C++11 target: no std::optional; the flag marks a deferred terminal.
    TerminalPending terminal;
    bool terminal_pending;
    ResponsePhase phase;
    // WP-02 §6.2: owner ref on the request token. The token outlives the
    // response (the JS chain settles after the response ends), so the
    // ref is released when this entry is erased, never earlier.
    RequestToken* token;
    // Diagnostic timestamps (performance loop; zero cost when idle).
    uint64_t t_begin_ns;
    uint64_t t_head_ns;
    uint64_t t_write_done_ns;

    ResponseState()
        : credit(0), request_credit(0), response_body_bytes_accepted(0), deadline_ns(0),
          request_ended(false), has_js_state(false), settled(false), cancelled(false),
          in_pump_order(false), fast_request_signal(nullptr), head_pending(false),
          pending_cursor(0), terminal_pending(false), phase(ResponsePhase::kOpen), token(NULL),
          t_begin_ns(0), t_head_ns(0), t_write_done_ns(0) {}

    bool has_pending() const { return pending_cursor < pending.size(); }

    PendingWrite& front_pending() { return pending[pending_cursor]; }

    void pop_pending() {
        ++pending_cursor;
        if (pending_cursor >= pending.size()) {
            pending.clear();
            pending_cursor = 0;
        }
    }
};

struct StorageNamespace {
    std::map<std::string, std::string> entries;
    size_t bytes;

    StorageNamespace() : bytes(0) {}
};

// Diagnostic phase sampler: the deadline tick records which phase the
// worker is in, giving a coarse but cheap attribution of worker CPU.
enum class WorkerPhase {
    kIdle,
    kRead,
    kProcess,
    kJS,
    kFlush,
};

using workerlet::BoundedIdSet;
using workerlet::FlatU64Map;
using workerlet::mix_u64;
static_assert(BoundedIdSet::kCapacity == kMaxTerminalTombstones,
              "BoundedIdSet::kCapacity must match kMaxTerminalTombstones");

class WorkerRuntime {
    using ResponseMap = FlatU64Map<ResponseState>;
    struct ConnectionEvent {
        const char* type = nullptr;
        std::shared_ptr<const workerlet::ChannelMessage> message;
        uint16_t code = 1005;
        std::string reason;
        bool clean = true;
        bool has_http_response = false;
        workerlet::protocol::FetchUpgradeResponse http_response;
    };
    struct ConnectionOwner {
        uint64_t dial_id = 0;
        bool cancel_requested = false;
        bool http_owned_dial = false;
        bool fetch_upgrade = false;
        bool fetch_body = false;
        bool fetch_accepted = false;
        bool connection_promoted = false;
        bool local_outgoing_open = false;
        bool transport_disconnected = false;
        bool lifetime_pinned = false;
        uint32_t proxy_peer = 0;
        bool proxy_stopped = false;
        bool proxy_send_closed = false;
        bool fetch_response_started = false;
        uint64_t withheld_credit = 0;
        bool abandoned = false;
        bool awaiting_activation = false;
        // A committed 101 may wait for the local peer's accept(). This is a
        // finite native owner of the original job, not detached HTTP work.
        RequestToken* coupling_token = nullptr;
        RequestToken* origin_token = nullptr;
        uint64_t coupling_deadline_ns = 0;
        uint64_t request_id = 0;
        uint64_t origin_generation = 0;
        uint64_t handshake_origin_generation = 0;
        bool has_handshake_origin_generation = false;
        JSValue callback = JS_UNDEFINED;
        JSValue resolve = JS_UNDEFINED;
        JSValue reject = JS_UNDEFINED;
        workerlet::protocol::Frame handshake;
        bool committed = false;
        bool close_event_queued = false;
        bool resources_closed = false;
        bool resources_reclaimed = false;
        uint64_t active_event = 0;
        std::shared_ptr<const workerlet::ChannelMessage> active_message;
        std::deque<ConnectionEvent> events;
    };
    // Binding RPC v2 (M4B/M4C): tamper-proof JS helpers captured once during
    // bootstrap via one-shot core.workerletInstallBindingBridge and deleted from
    // core before untrusted code runs.
    struct BindingJsBridge {
        JSValue is_readable_stream = JS_UNDEFINED;
        JSValue is_writable_stream = JS_UNDEFINED;
        JSValue check_readable_transferable = JS_UNDEFINED;
        JSValue check_writable_transferable = JS_UNDEFINED;
        JSValue extract_bytes = JS_UNDEFINED;
        JSValue attach_readable_source = JS_UNDEFINED;
        JSValue create_readable_proxy = JS_UNDEFINED;
        JSValue attach_writable_source = JS_UNDEFINED;
        JSValue create_writable_proxy = JS_UNDEFINED;
        JSValue is_request = JS_UNDEFINED;
        JSValue is_response = JS_UNDEFINED;
        JSValue inspect_request = JS_UNDEFINED;
        JSValue create_proxy_request = JS_UNDEFINED;
        JSValue inspect_response = JS_UNDEFINED;
        JSValue create_proxy_response = JS_UNDEFINED;
        JSValue prepare_http_body_consume_plan = JS_UNDEFINED;
        JSValue apply_http_body_consume_plan = JS_UNDEFINED;
        JSValue create_proxy_abort_controller = JS_UNDEFINED;
        JSValue rpc_target_ctor = JS_UNDEFINED;
        JSValue is_rpc_target = JS_UNDEFINED;
        JSValue get_rpc_target_lease_ms = JS_UNDEFINED;
        JSValue dispose_rpc_target = JS_UNDEFINED;
        JSValue dispose_late_value = JS_UNDEFINED;
    };
    static void free_binding_js_bridge(JSContext* ctx, BindingJsBridge* bridge);

    // §5.1: one QuickJS runtime/context per Binding, created only when
    // bindings exist. Each attaches to the User runtime's loop
    // (shared_loop) and is pumped by it; heaps, globals, module loaders and
    // job queues stay separate between Bindings and from the User runtime.
    struct BindingRuntimeMethodTable {
        BindingRuntimeMethodTable()
            : policy(NULL), runtime(NULL), ctx(NULL), factory_object(JS_UNDEFINED),
              promise_ctor(JS_UNDEFINED), promise_resolve(JS_UNDEFINED), promise_then(JS_UNDEFINED),
              abort_controller_ctor(JS_UNDEFINED), abort(JS_UNDEFINED),
              abort_signal_getter(JS_UNDEFINED), rpc_target_proto(JS_UNDEFINED),
              clear_user_timing_scope(JS_UNDEFINED), unscoped_has_user_timing(false) {}
        std::string id;
        const workerlet::BindingPolicy* policy;
        TJSRuntime* runtime;    // owned; freed before the User runtime
        JSContext* ctx;         // owned by runtime
        JSValue factory_object; // referenced in ctx
        // Captured before any Binding package evaluates so RPC control flow
        // stays independent of mutations to this Binding's global object.
        JSValue promise_ctor;
        JSValue promise_resolve;
        JSValue promise_then;
        JSValue abort_controller_ctor;
        JSValue abort;
        JSValue abort_signal_getter;
        JSValue rpc_target_proto;
        JSValue clear_user_timing_scope;
        bool unscoped_has_user_timing;
        workerlet::BindingRpcIntrinsics intrinsics;
        BindingJsBridge js_bridge;
        std::vector<std::string> method_names;   // Runtime-neutral bytes
        std::vector<JSValue> shutdown_callbacks; // owned in ctx; LIFO on graceful shutdown
    };

    // Binding RPC v2 (M4A): pending call record owned by pending_binding_calls_
    // while BindingScheduler owns fair round-robin dispatch/result/control queues
    // and BindingRpcLedger owns 3-tier quota accounting.
    enum class BindingCallState {
        kQueued,
        kDispatched,
        kSettled,
        kCanceling,
    };

    struct PendingBindingCall {
        PendingBindingCall()
            : handle_id(0), input_accounted_bytes(0), input_frame_reserved(false), request_id(0),
              owner_generation(0), deadline_ns(0), has_custom_timeout(false),
              user_resolve(JS_UNDEFINED), user_reject(JS_UNDEFINED), user_signal(JS_UNDEFINED),
              user_abort_listener(JS_UNDEFINED), abort_controller(JS_UNDEFINED),
              binding_result(JS_UNDEFINED), has_binding_error(false),
              state(BindingCallState::kQueued), owner_scope(NULL) {}
        std::string binding_id;
        size_t table_index = 0;
        uint64_t handle_id; // 0 = Binding facade call; >0 = RpcTarget handle method call
        std::string method;
        workerlet::NeutralValue input;
        size_t input_accounted_bytes;
        bool input_frame_reserved;
        uint64_t request_id;
        uint64_t owner_generation;
        uint64_t deadline_ns;
        bool has_custom_timeout;
        JSValue user_resolve;        // user ctx
        JSValue user_reject;         // user ctx
        JSValue user_signal;         // user ctx (optional caller AbortSignal)
        JSValue user_abort_listener; // user ctx (detachable once-listener)
        JSValue abort_controller;    // binding ctx
        JSValue binding_result;      // binding ctx (fulfillment value)
        workerlet::RemoteErrorInfo binding_error;
        bool has_binding_error;
        workerlet::BindingAbortReason cancel_reason;
        BindingCallState state;
        PromiseCreationScope* owner_scope;
        BindingCallScope* call_scope = NULL;
#if defined(WORKERLET_DEBUGGER_ENABLED) && WORKERLET_DEBUGGER_ENABLED && defined(QJS_DEBUGGER)
        bool step_into_binding = false;
#endif
    };
    // Clear the interruption marker on every exit from a dispatch turn.
    struct BindingDispatchScope {
        WorkerRuntime* self;
        explicit BindingDispatchScope(WorkerRuntime* owner) : self(owner) {}
        ~BindingDispatchScope() { self->binding_interrupted_call_id_ = 0; }
    };
    struct StagedByteBlock {
        std::shared_ptr<const std::vector<std::uint8_t>> data;
        std::size_t offset = 0;
    };

    struct StagedStreamChunk {
        bool is_bytes = false;
        std::deque<StagedByteBlock> blocks;
        workerlet::NeutralValue value;
        std::size_t accounted_bytes = 0;
        std::size_t staged_frames_remaining = 0;
    };

    struct PendingStreamWrite {
        JSValue resolve = JS_UNDEFINED;
        JSValue reject = JS_UNDEFINED;
        StagedStreamChunk staged;
    };

    struct PendingStreamRead {
        bool active = false;
        StagedStreamChunk staged;
    };

    struct ActiveBindingStream {
        // Producer-side JS handles (live in producer_ctx)
        JSValue readable_source = JS_UNDEFINED;     // { pull, cancel }
        JSValue writable_proxy_ctrl = JS_UNDEFINED; // { stream, error }
        JSValue on_chunk_cb = JS_UNDEFINED;
        JSValue on_end_cb = JS_UNDEFINED;
        JSValue on_error_cb = JS_UNDEFINED;
        PendingStreamRead staged_read;
        std::deque<PendingStreamWrite> pending_writes;
        bool close_waiting = false;
        JSValue close_resolve = JS_UNDEFINED;
        JSValue close_reject = JS_UNDEFINED;

        // Consumer-side JS handles (live in consumer_ctx)
        JSValue readable_proxy_ctrl = JS_UNDEFINED; // { enqueue, close, error }
        JSValue pull_resolve = JS_UNDEFINED;
        JSValue pull_reject = JS_UNDEFINED;
        JSValue writable_sink = JS_UNDEFINED; // { write, close, abort }
        bool sink_write_inflight = false;
        bool sink_close_inflight = false;
        std::size_t last_sink_write_bytes = 0;
        JSValue on_write_done_cb = JS_UNDEFINED;
        JSValue on_write_err_cb = JS_UNDEFINED;
        JSValue on_close_done_cb = JS_UNDEFINED;
        JSValue on_close_err_cb = JS_UNDEFINED;
    };

    struct UserRequestTokenGuard {
        WorkerRuntime* self;
        RequestToken* saved;
        UserRequestTokenGuard(WorkerRuntime* owner, uint64_t request_id, uint64_t owner_generation)
            : self(owner), saved(owner->current_token_) {
            auto gen_it = owner->token_registry_.find(owner_generation);
            if (gen_it != owner->token_registry_.end() && gen_it->second != NULL &&
                !gen_it->second->terminal) {
                owner->current_token_ = gen_it->second;
            } else {
                (void)request_id;
            }
        }
        UserRequestTokenGuard(WorkerRuntime* owner, uint64_t request_id)
            : self(owner), saved(owner->current_token_) {
            auto it = owner->http_tokens_by_request_id_.find(request_id);
            if (it != owner->http_tokens_by_request_id_.end() && it->second != NULL &&
                !it->second->terminal) {
                owner->current_token_ = it->second;
            }
        }
        ~UserRequestTokenGuard() { self->current_token_ = saved; }
    };

    template <typename Fn>
    void run_in_stream_side(workerlet::BindingStreamSide side, const std::string& owner_binding_id,
                            uint64_t owner_request_id, uint64_t owner_generation, Fn&& fn) {
        if (side == workerlet::BindingStreamSide::kBinding) {
            BindingWindowGuard guard(current_binding_id_, current_binding_request_id_,
                                     owner_binding_id, owner_request_id);
            fn();
            flush_unscoped_binding_user_timing_by_id(owner_binding_id);
        } else {
            UserRequestTokenGuard guard(this, owner_request_id, owner_generation);
            fn();
        }
    }

    enum class StagedAdmitStatus {
        kBlocked,
        kCompleted,
        kError,
    };
    StagedAdmitStatus admit_staged_chunk(uint64_t stream_id, workerlet::BindingStreamRecord* rec,
                                         StagedStreamChunk* chunk, std::string* err_msg);

    struct ActiveBindingSignalBridge {
        uint64_t bridge_id = 0;
        uint64_t owner_request_id = 0;
        uint64_t owner_generation = 0;
        std::string owner_binding_id;
        size_t table_index = 0;
        workerlet::BindingStreamSide source_side = workerlet::BindingStreamSide::kUser;
        JSValue source_signal = JS_UNDEFINED;
        JSValue source_listener = JS_UNDEFINED;
        JSValue target_controller = JS_UNDEFINED; // { signal, abort }
        bool aborted = false;
        bool abort_pending = false;
        workerlet::BindingAbortReason reason;
    };

    struct BindingHandleStubOpaque {
        WorkerRuntime* worker = NULL;
        uint64_t handle_id = 0;
        uint64_t owner_request_id = 0;
        size_t table_index = 0;
    };

    struct ActiveBindingHandle {
        uint64_t handle_id = 0;
        uint64_t owner_request_id = 0;
        std::string owner_binding_id;
        size_t table_index = 0;
        JSValue target_obj = JS_UNDEFINED; // owned in binding_ctx
        std::map<std::string, JSValue>
            method_fns; // F7: snapshotted validated methods (binding_ctx)
    };

    workerlet::BindingRpcIntrinsics user_binding_intrinsics_;
    BindingJsBridge user_binding_bridge_;
    BindingJsBridge pending_binding_bridge_;
    JSValue pending_binding_clear_user_timing_scope_ = JS_UNDEFINED;
    JSValue binding_init_stats_fn_ = JS_UNDEFINED;
    workerlet::BindingRpcLedger binding_ledger_;
    workerlet::BindingScheduler binding_scheduler_;
    workerlet::BindingStreamTable binding_streams_;
    workerlet::BindingHandleTable binding_handles_;
    std::map<uint64_t, ActiveBindingStream> active_binding_streams_;
    std::deque<uint64_t> stream_work_queue_;
    std::unordered_set<uint64_t> stream_work_set_;
    std::map<uint64_t, ActiveBindingSignalBridge> active_signal_bridges_;
    std::deque<uint64_t> signal_work_queue_;
    uint64_t next_signal_bridge_id_ = 1;
    std::map<uint64_t, ActiveBindingHandle> active_binding_handles_;
    std::deque<uint64_t> pending_handle_disposals_;
    std::unordered_set<uint64_t> pending_handle_disposal_set_;
    JSClassID binding_handle_stub_class_id_ = 0;
    workerlet::BindingDisposalState binding_disposal_state_;
    bool destroying_runtimes_ = false;
    std::map<uint64_t, PendingBindingCall> pending_binding_calls_;
    workerlet::BindingCallIdAllocator binding_call_id_allocator_;
    // The active scope carries the call id through dispatch and async jobs.
    uint64_t binding_interrupted_call_id_ = 0;
    // binding id -> index into binding_tables_.
    std::map<std::string, size_t> binding_table_index_;

  public:
    WorkerRuntime(int fd, int network_namespace_fd, int64_t borrowed_source_handle,
                  uint64_t borrowed_source_size, int64_t tls_ca_handle, const WorkerCoreIo* io);

    ~WorkerRuntime();
    int run();

    static WorkerRuntime* current_instance() { return g_worker; }
    TJSRuntime* tjs_runtime() const { return runtime_; }
    WorkerNodeCompatState* node_compat() const { return node_compat_.get(); }
    RequestToken* active_token() const { return current_token_; }
    bool is_in_user_top_level_eval() const { return in_user_top_level_eval_; }
    bool handle_scoped_microtask_exception(JSContext* ctx, JSValueConst error) {
        return scoped_microtask_exception(ctx, error, this);
    }
    bool is_execution_context(JSValueConst val) const {
        return execution_context_class_id_ != 0 &&
               JS_GetOpaque(val, execution_context_class_id_) != nullptr;
    }
    const std::vector<std::pair<std::string, std::string>>& authorized_env_entries() const {
        return config_.capability_policy.env_entries();
    }
    JSValue create_execution_context_for_sw(uint64_t request_id, uint64_t generation);
    static JSValue invoke_execution_context_wait_until(JSContext* ctx, JSValueConst exec_ctx,
                                                       int argc, JSValueConst* argv);
    bool mount_service_worker_global_bindings(JSContext* ctx, JSValue global, std::string* error);

  private:
    static WorkerRuntime* g_worker;
    static int interrupt_handler(JSContext*, void* opaque);
    static uint64_t sqlite_deadline(void* opaque);

    bool binding_io_allowed() const;
    static int binding_interrupt_handler(JSContext* ctx, void* opaque);
    static int job_capture_hook(JSContext*, void* opaque, void** out_job_context);
    static int async_job_capture_hook(JSContext*, void* opaque, void** out_job_context);
    static void* job_enter_hook(JSContext*, void* job_context, void* opaque);
    static void job_leave_hook(JSContext*, void* previous_context, void* opaque);
    static void job_release_hook(void* job_context, void* opaque);
    static void async_job_release_hook(void* job_context, void* opaque);
    static int promise_scope_capture(JSContext* ctx, void* opaque, void** out);
    static void promise_scope_release(void* context, void* opaque);
    static uint64_t io_context_identity(const RequestToken* token);
    static bool promise_scope_matches(JSContext*, void* context, void* job_context, void* opaque);
    static bool promise_scope_can_run(JSContext* ctx, void* context, void* opaque);
    static void* promise_scope_enter(JSContext* ctx, void* context, void* opaque);

    uint64_t connection_execution_deadline() const;
    static bool connection_job_can_run(JSContext*, void* context, void* opaque);
    static bool callback_scope_live(const WorkerRuntime* self);
    static bool scoped_timer_exception(JSContext*, JSValueConst, void* opaque);
    static bool scoped_microtask_exception(JSContext* ctx, JSValueConst error, void* opaque);

    bool connection_http_request_active(const ConnectionOwner& owner) const;

    bool origin_has_live_connection(uint64_t origin) const;

    bool connection_resources_closed(const RequestToken* token) const;
    static bool connection_timer_allowed(JSContext*, void* context, int operation, void* opaque);
    static void connection_checkpoint(JSContext*, void* opaque);
    static bool user_top_level_timer_denied(JSContext* ctx, void* opaque);
    static bool resource_matches_io_origin(void* context, void* opaque);
    static bool resource_matches_exact_token(void* context, void* opaque);
    static bool resource_matches_settled_http_token(void* context, void* opaque);
    bool abandon_origin_dials(uint64_t origin);
    void close_connection_resources(uint32_t id, ConnectionOwner& owner);
    void retire_connection_token(RequestToken* token);
    void finish_connection_turns();
    static int binding_job_capture_hook(JSContext*, void* opaque, void** out_job_context);
    static void* binding_job_enter_hook(JSContext*, void* job_context, void* opaque);
    static void binding_job_leave_hook(JSContext*, void* previous_context, void* opaque);
    static void binding_job_release_hook(void* job_context, void* opaque);
    static bool binding_job_can_run_hook(JSContext*, void* context, void* opaque);
    static bool binding_timer_allowed_hook(JSContext*, void* context, int, void* opaque);
    static bool match_request_token_context(void* ctx_data, void* predicate_opaque);
    static bool match_request_token_subscriber(void* sub_origin, void* predicate_opaque);
    static bool match_binding_scope_context(void* ctx_data, void* predicate_opaque);
    static int user_job_hard_unwind_hook(JSContext* ctx, void* job_ctx,
                                         const JSHardUnwindDiag* diag, void* opaque);
    static int binding_job_hard_unwind_hook(JSContext* ctx, void* job_ctx,
                                            const JSHardUnwindDiag* diag, void* opaque);
    static int binding_resource_authorize_hook(JSContext*, void* owner, void* opaque);
    void install_binding_async_hooks(JSContext* ctx);
    void release_binding_table(BindingRuntimeMethodTable* table);
    RequestToken* acquire_token(uint64_t generation, uint64_t request_id, uint64_t deadline_ns);
    void recycle_token(RequestToken* token);
    void retain_token(RequestToken* token);
    void release_token(RequestToken* token);

    uint64_t active_request_id() const;
    RequestToken* require_active_request(JSContext* ctx, uint64_t explicit_id, bool has_explicit,
                                         bool allow_worker_scope, const char* site = "");
    void apply_gc_threshold_floor();
    bool settle_request(uint64_t id);
    void enter_poison(const char* reason);
    void check_poison();
    void initiate_poison_exit();

    bool has_provisional_coupling(const RequestToken* token) const;
    void release_coupling(ConnectionOwner& owner);
    void release_origin_token(ConnectionOwner& owner);
    void reclaim_settled_tokens();
    void request_reclaim(RequestToken* token);

    bool reclaim_settle_window_open(const RequestToken* token) const;
    bool defer_reclaim_while_live(RequestToken* token);
    void erase_response(ResponseMap::iterator it);

    bool has_token_needing_gc_reclaim() const;

    bool is_timer_idle() const;
    void ensure_deadline_timer_armed();
    static void deadline_timer_callback(uv_timer_t* timer);
    static int bootstrap(TJSRuntime* runtime, JSContext* ctx, void* opaque);
    static JSValue js_current_request_id(JSContext* ctx, JSValueConst, int, JSValueConst*);
    static JSValue js_current_timing_scope(JSContext* ctx, JSValueConst, int argc,
                                           JSValueConst* argv);
    static JSValue js_wasm_dynamic_compile_allowed(JSContext* ctx, JSValueConst, int,
                                                   JSValueConst*);
    static JSValue js_in_top_level_eval(JSContext* ctx, JSValueConst, int, JSValueConst*);
    static JSValue js_register_binding_init_stats(JSContext* ctx, JSValueConst, int argc,
                                                  JSValueConst* argv);
    static void set_egress_deny_reason(char* reason, size_t reason_size,
                                       const std::string& resource,
                                       workerlet::EgressDenyReason deny_reason);
    static int binding_egress_check(void* opaque, const char* host, uint16_t port,
                                    const struct sockaddr* address, socklen_t address_len,
                                    char* reason, size_t reason_size);
    static bool binding_path_allowed(const std::string& path);
    static int binding_fs_check(void* opaque, const char* path, int access_kind, char* reason,
                                size_t reason_size);
    static int binding_stdio_check(void* opaque, const char* stream, char* reason,
                                   size_t reason_size);
    static uint64_t user_wasm_deadline(void* opaque);

    template <bool Binding> static int wasm_compile_check(void* opaque) {
        const WorkerRuntime* self = static_cast<const WorkerRuntime*>(opaque);
#if defined(__APPLE__)
        if (self != NULL && self->config_.process_memory_limit != 0) {
            self->enforce_darwin_memory_limit();
        }
#endif
        if (self != NULL && !self->config_.capability_policy.engine_operation_allowed(
                                Binding ? "binding-wasm" : "wasm")) {
            return -1;
        }
        return 0;
    }

    bool user_io_allowed() const;
    static int egress_check(void* opaque, const char* host, uint16_t port,
                            const struct sockaddr* address, socklen_t address_len, char* reason,
                            size_t reason_size);
    bool define_native(JSContext* ctx, JSValue core, const char* name, JSCFunction* function,
                       int length);
    static JSValue js_log(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
    static JSValue js_fetch_request_body_limit(JSContext* ctx, JSValueConst, int, JSValueConst*);
    static JSValue js_fetch_response_body_limit(JSContext* ctx, JSValueConst, int, JSValueConst*);
    static JSValue js_fixed_response_body_limit(JSContext* ctx, JSValueConst, int, JSValueConst*);
    static JSValue js_request_settled(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);

    struct StreamPumpState {
        uint64_t request_id = 0;
        JSValue id_val = JS_UNDEFINED;
        JSValue state_obj = JS_UNDEFINED;
        JSValue reader = JS_UNDEFINED;
        JSValue read_fn = JS_UNDEFINED;
        JSValue on_chunk = JS_UNDEFINED;
        JSValue on_drain = JS_UNDEFINED;
        JSValue on_error = JS_UNDEFINED;
        bool finished = false;
    };
    static void stream_pump_gc_mark(JSRuntime* rt, JSValue val, JS_MarkFunc* mark_func);
    static void stream_pump_finalizer(JSRuntime* rt, JSValue val);
    static void release_stream_pump_fields(JSContext* ctx, StreamPumpState* pump);
    bool ensure_stream_pump_class(JSContext* ctx);
    static int classify_fulfilled_read_promise(JSContext* ctx, JSValueConst val);
    static int can_use_native_stream_reader(JSContext* ctx, JSValueConst body);
    static bool stream_pump_is_cancelled(JSContext* ctx, uint64_t id, JSValueConst state_obj);
    static void stream_pump_clear_reader(JSContext* ctx, JSValueConst state_obj,
                                         JSValueConst reader);
    static void stream_pump_fail(JSContext* ctx, uint64_t id, JSValueConst id_val,
                                 JSValueConst state_obj, JSValueConst reader, JSValue err_owned,
                                 StreamPumpState* pump);
    static void stream_pump_finish(JSContext* ctx, uint64_t id, JSValueConst id_val,
                                   JSValueConst state_obj, JSValueConst reader,
                                   StreamPumpState* pump);
    static JSValue js_stream_pump_on_chunk(JSContext* ctx, JSValueConst, int argc,
                                           JSValueConst* argv, int, JSValue* func_data);
    static JSValue js_stream_pump_on_drain(JSContext* ctx, JSValueConst, int, JSValueConst*, int,
                                           JSValue* func_data);
    static JSValue js_stream_pump_on_error(JSContext* ctx, JSValueConst, int argc,
                                           JSValueConst* argv, int, JSValue* func_data);
    static bool stream_pump_ensure_handle(JSContext* ctx, uint64_t id, JSValueConst id_val,
                                          JSValue* state_obj_inout, JSValueConst reader,
                                          JSValueConst read_fn, JSValue* pump_obj_inout,
                                          StreamPumpState** pump_inout);
    static bool stream_pump_handle_result(JSContext* ctx, uint64_t id, JSValueConst id_val,
                                          JSValue* state_obj_inout, JSValueConst reader,
                                          JSValueConst read_fn, JSValueConst result_val,
                                          JSValue* pump_obj_inout, StreamPumpState** pump_inout);
    static void stream_pump_drain(JSContext* ctx, uint64_t id, JSValueConst id_val,
                                  JSValue* state_obj_inout, JSValueConst reader,
                                  JSValueConst read_fn, JSValue* pump_obj_inout,
                                  StreamPumpState** pump_inout);
    static JSValue acquire_stream_reader(JSContext* ctx, JSValueConst body, bool use_native);
    static void start_stream_pump(JSContext* ctx, uint64_t id, JSValueConst id_val,
                                  JSValueConst state, JSValueConst reader, bool use_native);
    static JSValue js_pump_stream_response(JSContext* ctx, JSValueConst, int argc,
                                           JSValueConst* argv);
    bool install_channel_natives(JSContext* ctx, JSValue core, bool binding);
    static JSValue js_install_microtask_reporter(JSContext* ctx, JSValueConst, int argc,
                                                 JSValueConst* argv);
    static JSValue js_channel_context(JSContext* ctx, JSValueConst, int, JSValueConst*);
    static JSValue throw_channel_origin_error(JSContext* ctx);
    static JSValue js_channel_check_context(JSContext* ctx, JSValueConst, int argc,
                                            JSValueConst* argv);
    static JSValue js_channel_limits(JSContext* ctx, JSValueConst, int, JSValueConst*);
    static JSValue js_channel_attach(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
    static JSValue js_channel_activate(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
    static JSValue js_channel_local_close(JSContext* ctx, JSValueConst, int argc,
                                          JSValueConst* argv);
    static bool channel_byte_string(JSContext* ctx, JSValueConst value, std::string* out);
    static JSValue js_channel_open_impl(JSContext* ctx, int argc, JSValueConst* argv, bool fetch);
    static JSValue js_channel_open(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
    static JSValue js_fetch_upgrade_open(JSContext* ctx, JSValueConst, int argc,
                                         JSValueConst* argv);
    static bool return_fetch_credit(uint32_t id, uint64_t bytes);
    static JSValue js_channel_couple(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
    static JSValue js_fetch_upgrade_accept(JSContext* ctx, JSValueConst, int argc,
                                           JSValueConst* argv);
    static JSValue js_stream_observe_promise(JSContext* ctx, JSValueConst, int argc,
                                             JSValueConst* argv);
    static JSValue js_stream_buffer_alias(JSContext* ctx, JSValueConst, int argc,
                                          JSValueConst* argv);
    static JSValue js_fetch_read_pending(JSContext* ctx, JSValueConst, int argc,
                                         JSValueConst* argv);
    static JSValue js_fetch_body_consume(JSContext* ctx, JSValueConst, int argc,
                                         JSValueConst* argv);
    static JSValue js_channel_cancel_dial(JSContext* ctx, JSValueConst, int argc,
                                          JSValueConst* argv);
    static JSValue js_channel_value_kind(JSContext* ctx, JSValueConst, int argc,
                                         JSValueConst* argv);
    static JSValue js_channel_encode_text(JSContext* ctx, JSValueConst, int argc,
                                          JSValueConst* argv);
    static JSValue js_channel_send(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
    static JSValue js_channel_close(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
    static JSValue js_channel_event_started(JSContext* ctx, JSValueConst, int argc,
                                            JSValueConst* argv);
    static JSValue js_channel_event_settled(JSContext* ctx, JSValueConst, int argc,
                                            JSValueConst* argv);
    static JSValue js_channel_cleanup_task(JSContext* ctx, JSValueConst, int, JSValueConst*, int,
                                           JSValue* data);
    static JSValue js_channel_queue_task(JSContext* ctx, JSValueConst, int argc,
                                         JSValueConst* argv);
    void observe_channel_output(WorkerCoreIo::Event event, const workerlet::protocol::Frame& frame);
    static bool channel_writer(const workerlet::protocol::Frame& frame, void* opaque);
    bool enqueue_channel_control(const workerlet::protocol::Frame& frame);
    bool queue_connection_lifetime(uint32_t id, bool retained);
    void queue_connection_close(uint32_t id, uint16_t code, const std::string& reason, bool clean,
                                bool disconnected = false);
    bool cancel_channel_resource(uint32_t id, uint32_t reason);
    bool abandon_http_dials(uint64_t origin);
    bool handle_channel_frame(const workerlet::protocol::Frame& frame,
                              const workerlet::ChannelRegistry::ApplyResult& result);
    static void* free_channel_js_bytes(JSRuntime* runtime, void*, void* pointer, size_t new_size);
    static JSValue channel_byte_string_value(JSContext* ctx, const std::string& bytes);
    static JSValue channel_http_metadata(JSContext* ctx,
                                         const workerlet::protocol::FetchUpgradeResponse& response);
    bool dispatch_connection_event(uint32_t id, ConnectionOwner& owner);
    bool stop_native_proxy(uint32_t id);
    bool pump_native_proxies();

    bool native_proxy_peer_live(const ConnectionOwner& owner) const;
    void pump_channels();
    void expire_connection_events();
    void clear_connections();
    static JSValue js_install_stream_bridge(JSContext* ctx, JSValueConst, int argc,
                                            JSValueConst* argv);
    static JSValue js_install_bridge(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
    static JSValue js_install_binding_bridge(JSContext* ctx, JSValueConst, int argc,
                                             JSValueConst* argv);
    static JSValue js_bridge_forbidden(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
    static JSValue js_request_credit(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
    static bool encode_response_head_from_bag(JSContext* ctx, uint64_t id, uint32_t status,
                                              JSValueConst status_text_value,
                                              const workerlet::HeaderBagData* bag,
                                              bool reserve_fixed_slot,
                                              workerlet::protocol::Frame* frame);
    static bool encode_response_head(JSContext* ctx, uint64_t id, uint32_t status,
                                     JSValueConst status_text_value, JSValueConst headers_value,
                                     bool flat_headers, bool reserve_fixed_slot,
                                     workerlet::protocol::Frame* frame);
    static bool decode_single_shot_body(JSContext* ctx, JSValueConst body_value,
                                        const uint8_t** body_bytes_out, size_t* body_size_out,
                                        const char** body_text_out,
                                        std::vector<uint8_t>* normalized_body);
    static JSValue finish_single_shot_response(JSContext* ctx, uint64_t id, ResponseState* state,
                                               const uint8_t* body_bytes, size_t body_size,
                                               const char* body_text, bool settle);
    static JSValue finish_response_write(JSContext* ctx, uint64_t id, ResponseState* state,
                                         const uint8_t* bytes, size_t size);
    static JSValue js_response_head(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
    static JSValue js_response_final(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
    static JSValue js_response_fixed(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
    static bool is_promise_then_plain_intrinsic(JSContext* ctx);
    static bool complete_response_fast_impl(JSContext* ctx, uint64_t id, JSValueConst id_val,
                                            JSValueConst response, JSValueConst state_obj,
                                            bool* handled_out, bool* settled_out);
    static JSValue js_complete_response_fast(JSContext* ctx, JSValueConst, int argc,
                                             JSValueConst* argv);

    enum AttachJsRequestStateStatus : int32_t {
        kJsRequestActive = 0,
        kJsRequestCancelled = 1,
        kJsRequestSettled = 2,
    };

    enum SlowResultMode : int32_t {
        kSlowResultInvoke = 0,
        kSlowResultComplete = 1,
        kSlowResultThenable = 2,
    };
    static void on_incoming_request_gc(void* owner, uint64_t id,
                                       workerlet::IncomingRequestSignal* handle);
    static JSValue js_attach_js_request_state(JSContext* ctx, JSValueConst, int argc,
                                              JSValueConst* argv);
    static void invoke_bridge_void(JSContext* ctx, JSValueConst fn, int argc, JSValueConst* argv);
    static void call_handle_slow_result(JSContext* ctx, JSValueConst id_val, JSValueConst value,
                                        SlowResultMode mode);
    static void call_fail_fast_request(JSContext* ctx, JSValueConst id_val, JSValue error_owned);
    static void finish_fast_or_slow_response(JSContext* ctx, JSValueConst id_val,
                                             JSValueConst response_val, bool check_thenable);
    static JSValue dispatch_fulfilled_response_job(JSContext* ctx, int argc, JSValueConst* argv);
    static JSValue js_fast_req_on_resolve(JSContext* ctx, JSValueConst, int argc,
                                          JSValueConst* argv, int, JSValue* func_data);
    static JSValue js_fast_req_on_reject(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv,
                                         int, JSValue* func_data);
    static bool has_unmodified_promise_has_instance(JSContext* ctx);
    static bool is_plain_intrinsic_promise_instance(JSContext* ctx, JSValueConst promise);
    static bool has_default_promise_species(JSContext* ctx, JSValueConst promise);
    static JSValue dispatch_request_job(JSContext* ctx, int argc, JSValueConst* argv);
    static JSValue js_response_write(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
    static JSValue js_response_end(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
    static JSValue js_response_error(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
    static std::string to_string(JSContext* ctx, JSValueConst value);
    static bool to_bytes(JSContext* ctx, JSValueConst value, std::string* result);
    static void append_string16(std::vector<uint8_t>* output, const uint8_t* data, size_t size);
    static void append_string32(std::vector<uint8_t>* output, const uint8_t* data, size_t size);
    static workerlet_audit_decision audit_decision(workerlet_permission_state state);
    void emit_audit(workerlet_audit_stage stage, workerlet_audit_decision decision,
                    uint64_t request_id, uint32_t rule_id, const std::string& module,
                    const std::string& capability, const std::string& resource_kind,
                    const std::string& resource);
    bool read_startup(bool require_bundle);
    bool handle_startup_frame(const workerlet::protocol::Frame& frame);
    void set_nonblocking();
    bool load_bridge_functions(std::string* error);
    void free_bridge_functions();
    static bool permission_from_name(const std::string& name,
                                     workerlet_permission_name* permission);

    workerlet::PermissionDecision effective_query(workerlet_permission_name permission,
                                                  const std::string& resource, uint16_t port) const;
    static JSValue js_permission_query(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
    static int permissions_module_init(JSContext* ctx, JSModuleDef* module);
    static JSValue js_env_get(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
    static int env_module_init(JSContext* ctx, JSModuleDef* module);
    static JSValue js_system_get(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
    static int system_module_init(JSContext* ctx, JSModuleDef* module);
    static bool storage_arguments(JSContext* ctx, int argc, JSValueConst* argv, int required,
                                  std::string* storage_namespace, std::string* key,
                                  std::string* value);
    static JSValue js_storage_get(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
    static JSValue js_storage_set(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
    static JSValue js_storage_delete(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
    static JSValue js_storage_clear(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
    static JSValue js_storage_keys(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
    static int storage_module_init(JSContext* ctx, JSModuleDef* module);
    static JSValue js_stdio_write(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
    static int stdio_module_init(JSContext* ctx, JSModuleDef* module);
    static int open_read_path(const std::string& path, int flags);
    static bool fs_path(JSContext* ctx, int argc, JSValueConst* argv, std::string* path,
                        workerlet::PermissionDecision* decision);
    static JSValue fs_open_error(JSContext* ctx, const std::string& path,
                                 const workerlet::PermissionDecision& decision, int error_number);
    static JSValue js_fs_read_text(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
    static JSValue js_fs_stat(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
    static JSValue js_fs_list(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv);
    static int fs_module_init(JSContext* ctx, JSModuleDef* module);
    static JSModuleDef* module_load(JSContext* ctx, const char* name, void*,
                                    JSValueConst attributes);
    static JSModuleDef* binding_facade_load(JSContext* ctx, const char* name, void* opaque,
                                            JSValueConst attributes);
    static char* normalize_module(JSContext* ctx, const char* base_name, const char* name,
                                  void* opaque);
    static int deny_attributes(JSContext* ctx, void*, JSValueConst attributes);
    void seal_module_loader();

    // --- Binding v1 dual runtime (§5) -----------------------------------

    static bool binding_implementation_module(const std::string& public_name,
                                              std::string* implementation_name);
    static bool binding_internal_dependency(const char* base_name,
                                            const std::string& requested_name,
                                            std::string* public_name);
    static char* binding_normalize_module(JSContext* ctx, const char* base_name, const char* name,
                                          void* opaque);
    static JSModuleDef* binding_module_load(JSContext* ctx, const char* name, void* opaque,
                                            JSValueConst attributes);
    static WorkerRuntime* binding_worker_from_context(JSContext* ctx);
    static std::string json_escape_fragment(const std::string& value);
    static bool decode_hex4(const char* p, uint16_t* out);
    static void sanitize_json_lone_surrogates(std::string* json);
    static void replace_all(std::string* text, const std::string& needle, const char* replacement);

    void redact_binding_log(const std::string& binding_id, std::string* text) const;

    void redact_binding_log_fields(const std::string& binding_id, std::string* text) const;
    static JSValue binding_log_fn(JSContext* ctx, JSValue this_val, int argc, JSValue* argv,
                                  int magic, JSValue* func_data);
    JSValue build_binding_log_object(JSContext* ctx, const std::string& binding_id);
    static JSValue binding_on_shutdown_fn(JSContext* ctx, JSValue this_val, int argc, JSValue* argv,
                                          int magic, JSValue* func_data);
    JSValue build_binding_on_shutdown_fn(JSContext* ctx, const std::string& binding_id);
    static bool prepare_binding_init_value(JSContext* ctx, JSValueConst value, size_t depth,
                                           std::string* reason);
    static std::string js_error_text(JSContext* ctx);
    bool load_binding_package(const workerlet::WorkerBindingDescriptor& descriptor,
                              BindingRuntimeMethodTable* table, std::string* error);
    bool init_binding_runtimes(std::string* error);
    bool load_binding_packages(std::string* error);

    // --- Binding v1 RPC (§5.2, §7.6) ------------------------------------

    static JSValue rejected_promise(JSContext* ctx, JSValue error);
    JSValue build_binding_facade(JSContext* ctx, size_t table_index);

    struct ExecutionContextData {
        uint64_t request_id;
        uint64_t owner_generation;
    };
    static void execution_context_finalizer(JSRuntime* rt, JSValue val);
    static JSValue js_execution_context_ctor(JSContext* ctx, JSValueConst, int, JSValueConst*);

    static const uint32_t kMaxWaitUntilPromisesPerInvocation = 64u;

    struct TailGroup {
        RequestToken* token = nullptr;
        uint64_t owner_generation = 0;
        uint32_t pending_count = 0;
        uint64_t tail_deadline_ns = 0;
        bool awaiting_http_terminal = false;
        uint8_t pending_terminal_kind = 0;
    };

    struct PendingTailTerminal {
        uint64_t request_id = 0;
        workerlet::protocol::TailLifecyclePayload payload;
    };

    enum class TailAdmissionResult {
        kEmitHttpOnly = 0,
        kDeferBackpressure,
        kStep1PublishedOnly,
        kPublishedWithHttp,
    };
    void emit_wait_until_rejection_log(uint64_t request_id, JSContext* ctx, JSValueConst reason);
    bool write_tail_lifecycle_frame_now(uint64_t request_id,
                                        const workerlet::protocol::TailLifecyclePayload& payload);
    void pump_pending_tail_terminals();
    void enqueue_or_buffer_tail_terminal(uint64_t request_id,
                                         const workerlet::protocol::TailLifecyclePayload& payload);
    void abandon_tail_channels(uint64_t request_id, uint64_t owner_generation);
    void finalize_invocation(RequestToken* token, uint64_t request_id);
    void drop_candidate_tail_silent(uint64_t request_id);
    void terminate_published_tail(uint64_t request_id, uint8_t terminal_kind);
    void expire_tails();
    void cancel_all_tails_local();
    TailAdmissionResult admit_or_publish_tail_before_terminal(uint64_t id, ResponseState& state,
                                                              size_t http_terminal_wire_size,
                                                              bool is_upgrade,
                                                              bool eligible_terminal);
    void on_tail_http_terminal_committed(uint64_t id, RequestToken* token);
    static JSValue js_wait_until_on_settle(JSContext* ctx, JSValueConst, int argc,
                                           JSValueConst* argv, int magic, JSValue* func_data);
    static JSValue js_execution_context_wait_until(JSContext* ctx, JSValueConst this_val, int argc,
                                                   JSValueConst* argv);
    JSValue create_execution_context(uint64_t request_id, uint64_t owner_generation);
    bool init_module_worker_runtime(std::string* error);
    static int binding_facade_init(JSContext* ctx, JSModuleDef* module);
    uint64_t allocate_binding_call_id();
    uint64_t allocate_synth_cdp_call_id();
    static JSValue binding_facade_call(JSContext* ctx, JSValueConst this_val, int argc,
                                       JSValueConst* argv, int magic, JSValueConst* func_data);
    JSValue enqueue_binding_rpc_call(JSContext* ctx, RequestToken* token, size_t table_index,
                                     uint64_t handle_id, uint64_t lease_deadline_ns,
                                     const std::string& method_name, int argc, JSValueConst* argv);

    // --- Binding RPC v2 (M4D): RpcTarget Handles, Leases & GC Finalizer ---

    static void binding_handle_stub_finalizer(JSRuntime*, JSValue val);
    void enqueue_handle_disposal(uint64_t handle_id);
    void run_bounded_binding_disposal(size_t table_index, uint64_t owner_request_id,
                                      JSValueConst dispose_fn, JSValueConst arg_val,
                                      const char* poison_msg);
    void dispose_binding_handle_now(uint64_t handle_id, bool invoke_js_dispose);
    bool expire_binding_handles(size_t* control_budget);
    bool pump_binding_handle_disposals(size_t* control_budget);
    void teardown_binding_handles_for_owner(uint64_t request_id, uint64_t owner_generation);
    void teardown_all_binding_handles_for_request(uint64_t request_id);
    void teardown_all_binding_handles(bool invoke_js_dispose);
    static JSValue binding_handle_method_call(JSContext* ctx, JSValueConst, int argc,
                                              JSValueConst* argv, int, JSValueConst* func_data);
    static JSValue binding_handle_dispose_call(JSContext* ctx, JSValueConst, int, JSValueConst*,
                                               int magic, JSValueConst* func_data);
    JSValue new_binding_abort_controller(const BindingRuntimeMethodTable& table);
    JSValue binding_abort_signal(const BindingRuntimeMethodTable& table, JSValueConst controller);
    void abort_binding_controller(PendingBindingCall& call, bool use_custom_reason);
    void dispose_late_binding_result(JSContext* binding_ctx, JSValueConst value);

    // --- Binding RPC v2 (M4B): Bidirectional Credit-Based Stream Proxies ---

    struct BindingCloneContext {
        BindingCloneContext() = default;
        BindingCloneContext(const BindingCloneContext&) = delete;
        BindingCloneContext& operator=(const BindingCloneContext&) = delete;

        WorkerRuntime* self = NULL;
        uint64_t request_id = 0;
        uint64_t owner_generation = 0;
        std::string binding_id;
        size_t table_index = 0;
        workerlet::BindingStreamSide side = workerlet::BindingStreamSide::kUser;
        bool reserve_ledger_bytes = false;
        size_t reserved_bytes = 0;
        workerlet::BindingHttpConsumeBatch consume_batch;
        std::vector<uint64_t> opened_streams;
        std::vector<uint64_t> opened_signals;
        std::vector<uint64_t> opened_handles;
    };
    static bool is_pending_consume_target(const BindingCloneContext* cctx, JSValueConst value);
    static bool reserve_binding_clone_bytes(size_t delta, std::string* error, void* opaque);
    static bool read_js_string_prop(JSContext* ctx, JSValueConst obj, const char* name,
                                    std::string* out);
    static JSValue
    make_js_flat_headers(JSContext* ctx,
                         const std::vector<std::pair<std::string, std::string>>& headers);
    uint64_t allocate_signal_bridge_id();
    static JSValue on_binding_request_signal_abort(JSContext* ctx, JSValueConst, int, JSValueConst*,
                                                   int, JSValueConst* func_data);
    void teardown_signal_bridge(uint64_t bridge_id);
    bool pump_binding_signal_bridges(size_t* control_budget);

    JSContext* stream_side_ctx(const workerlet::BindingStreamRecord& rec,
                               workerlet::BindingStreamSide side) const;

    const BindingJsBridge* stream_side_bridge(const workerlet::BindingStreamRecord& rec,
                                              workerlet::BindingStreamSide side) const;

    const workerlet::BindingRpcIntrinsics*
    stream_side_intrinsics(const workerlet::BindingStreamRecord& rec,
                           workerlet::BindingStreamSide side) const;
    void schedule_stream_work(uint64_t stream_id);
    static JSValue resolved_undefined_promise(JSContext* ctx);
    static void call_js_method_ignore(JSContext* ctx, JSValueConst obj, const char* name, int argc,
                                      JSValueConst* argv);
    static void settle_and_clear_promise(JSContext* ctx, JSValue* resolve_slot,
                                         JSValue* reject_slot, bool is_reject, JSValueConst arg);
    static JSValue js_binding_stream_check_owner(JSContext* ctx, JSValueConst, int, JSValueConst*,
                                                 int, JSValueConst* func_data);
    bool verify_user_stream_owner(JSContext* ctx, const workerlet::BindingStreamRecord& rec,
                                  JSValue* out_rejection);

    struct InspectorSkipPausesGuard {
        JSRuntime* rt;
        int prev_skip;
        bool active;
        explicit InspectorSkipPausesGuard(JSContext* ctx) : rt(NULL), prev_skip(0), active(false) {
#if defined(WORKERLET_DEBUGGER_ENABLED) && WORKERLET_DEBUGGER_ENABLED && defined(QJS_DEBUGGER)
            if (ctx != NULL) {
                rt = JS_GetRuntime(ctx);
                if (rt != NULL && QJS_DebugIsAttached(rt)) {
                    prev_skip = QJS_DebugGetSkipAllPauses(rt);
                    if (!prev_skip) {
                        QJS_DebugSetSkipAllPauses(rt, 1);
                        active = true;
                    }
                }
            }
#else
            (void)ctx;
#endif
        }
        ~InspectorSkipPausesGuard() {
#if defined(WORKERLET_DEBUGGER_ENABLED) && WORKERLET_DEBUGGER_ENABLED && defined(QJS_DEBUGGER)
            if (active && rt != NULL && QJS_DebugIsAttached(rt)) {
                QJS_DebugSetSkipAllPauses(rt, prev_skip);
            }
#endif
        }
    };
    static workerlet::BindingCloneHookResult
    try_capture_binding_object(JSContext* ctx, JSValueConst value, workerlet::NeutralValue* out,
                               std::string* error, void* opaque);
    static JSValue materialize_binding_object(JSContext* ctx, const workerlet::NeutralValue& value,
                                              void* opaque);
    bool prepare_opened_proxies(BindingCloneContext& cctx, std::string* error = NULL);
    bool commit_opened_proxies(BindingCloneContext& cctx, std::string* error = NULL);
    void rollback_opened_proxies(BindingCloneContext& cctx);
    void teardown_unmaterialized_streams_in_value(const workerlet::NeutralValue& value);
    static size_t binding_stream_frames_for_bytes(size_t bytes);
    static void split_staged_byte_blocks(const uint8_t* ptr, size_t len,
                                         std::deque<StagedByteBlock>* out);
    static JSValue on_binding_readable_chunk(JSContext* ctx, JSValueConst, int argc,
                                             JSValueConst* argv, int, JSValueConst* func_data);
    static JSValue on_binding_readable_end(JSContext* ctx, JSValueConst, int, JSValueConst*, int,
                                           JSValueConst* func_data);
    static JSValue on_binding_readable_error(JSContext* ctx, JSValueConst, int argc,
                                             JSValueConst* argv, int, JSValueConst* func_data);
    static JSValue js_binding_readable_pull(JSContext* ctx, JSValueConst, int, JSValueConst*, int,
                                            JSValueConst* func_data);
    static JSValue js_binding_readable_cancel(JSContext* ctx, JSValueConst, int argc,
                                              JSValueConst* argv, int, JSValueConst* func_data);
    static JSValue js_binding_writable_write(JSContext* ctx, JSValueConst, int argc,
                                             JSValueConst* argv, int, JSValueConst* func_data);
    static JSValue js_binding_writable_close(JSContext* ctx, JSValueConst, int, JSValueConst*, int,
                                             JSValueConst* func_data);
    static JSValue js_binding_writable_abort(JSContext* ctx, JSValueConst, int argc,
                                             JSValueConst* argv, int, JSValueConst* func_data);
    static JSValue on_binding_writable_write_done(JSContext* ctx, JSValueConst, int, JSValueConst*,
                                                  int, JSValueConst* func_data);
    static JSValue on_binding_writable_write_err(JSContext* ctx, JSValueConst, int argc,
                                                 JSValueConst* argv, int, JSValueConst* func_data);
    static JSValue on_binding_writable_close_done(JSContext* ctx, JSValueConst, int, JSValueConst*,
                                                  int, JSValueConst* func_data);
    static JSValue on_binding_writable_close_err(JSContext* ctx, JSValueConst, int argc,
                                                 JSValueConst* argv, int, JSValueConst* func_data);
    bool pump_binding_streams(size_t* control_budget);
    void advance_binding_stream(uint64_t stream_id);
    void teardown_binding_stream(uint64_t stream_id, bool notify_endpoints,
                                 bool release_only = false);
    void teardown_binding_streams_for_owner(uint64_t request_id, uint64_t owner_generation);
    void teardown_all_binding_streams_for_request(uint64_t request_id);
    void teardown_all_binding_streams();
    static JSValue on_user_binding_call_abort(JSContext* ctx, JSValueConst this_val, int argc,
                                              JSValueConst* argv, int magic,
                                              JSValueConst* func_data);
    static JSValue binding_fulfilled(JSContext* ctx, JSValueConst this_val, int argc,
                                     JSValueConst* argv, int magic, JSValueConst* func_data);
    static JSValue binding_rejected(JSContext* ctx, JSValueConst this_val, int argc,
                                    JSValueConst* argv, int magic, JSValueConst* func_data);
    void settle_binding_call_error(uint64_t call_id, const BindingRuntimeMethodTable& table,
                                   JSValue error);
    JSValue take_binding_exception(const BindingRuntimeMethodTable& table, const char* fallback);
    static bool stage_expire_binding_calls(size_t* budget, void* opaque);
    static bool stage_expire_binding_handles(size_t* budget, void* opaque);
    static bool stage_pump_binding_control_frames(size_t* budget, void* opaque);
    static bool stage_pump_binding_signal_bridges(size_t* budget, void* opaque);
    static bool stage_pump_binding_handle_disposals(size_t* budget, void* opaque);
    static bool stage_pump_binding_streams(size_t* budget, void* opaque);
    static void binding_scheduler_turn(void* opaque);

    bool has_expired_binding_call(uint64_t now) const;
    void expire_single_binding_call(std::map<uint64_t, PendingBindingCall>::iterator found,
                                    bool cancel_from_scheduler);
    bool expire_binding_calls(size_t* control_budget);
    bool pump_binding_control_frames(size_t* control_budget);
    void pump_binding_calls();
    void pump_binding_results();
    void self_finish_binding_call(PendingBindingCall& call);
    void finish_binding_call(std::map<uint64_t, PendingBindingCall>::iterator found);
    void cancel_binding_calls_for_owner(uint64_t request_id, uint64_t owner_generation);
    void cancel_all_binding_calls_for_request(uint64_t request_id);
    bool load_application(std::string* error);
    void drain_jobs();
    std::string exception_string();
    static void poll_callback(uv_poll_t* handle, int status, int events);

    struct PhaseGuard {
        WorkerRuntime* self;
        WorkerPhase phase;
        explicit PhaseGuard(WorkerRuntime* s, WorkerPhase p) : self(s), phase(p) {
            self->current_phase_ = phase;
        }
        ~PhaseGuard() { self->current_phase_ = WorkerPhase::kIdle; }
    };

    enum class IpcReadMode {
        kEventLoop,
        kInspectorPausePump,
        kInterruptPoll,
    };
    bool read_and_parse_ipc_nonblocking(size_t max_read_chunk, IpcReadMode mode);
    void read_input();
    void process_frames();
    bool handle_frame(const workerlet::protocol::Frame& frame);
    bool dispatch_runtime_frame(const workerlet::protocol::Frame& frame);
    static uint64_t nonnegative_metric(int64_t value);
    bool send_memory_metrics(const workerlet::protocol::Frame& request);
    bool write_memory_metrics();
    static uint8_t canonical_header_token_class(unsigned char c);
    static bool
    populate_canonical_request_headers(const std::vector<workerlet::WorkerRequestHeaderView>& views,
                                       workerlet::HeaderBagData* bag);
    bool begin_request(const workerlet::protocol::Frame& frame);
    bool request_body(const workerlet::protocol::Frame& frame);
    bool end_request(uint64_t id);
    void notify_event_sources_final(uint64_t id);
    void clear_user_timing_scope(uint64_t scope_id);
    void clear_binding_user_timing_scope(BindingRuntimeMethodTable& table, uint64_t scope_id);
    void flush_unscoped_binding_user_timing_by_index(size_t table_index);
    void flush_unscoped_binding_user_timing_by_id(const std::string& binding_id);
    void flush_all_unscoped_binding_user_timing();
    static void on_binding_scope_final_release(const std::string& binding_id, uint64_t call_id,
                                               void* opaque);
    void remember_terminal(uint64_t id);

    bool is_terminal(uint64_t id) const;
    void remember_cancelled(uint64_t id);

    bool is_cancelled_tombstone(uint64_t id) const;
    bool cancel_request(uint64_t id, bool from_channel_cancel = false);
    bool add_response_credit(const workerlet::protocol::Frame& frame);
    bool call_id_bridge(JSValue function, uint64_t id);
    bool call_bridge(JSValue function, int argc, JSValue* argv);
    void expire_requests();
    void resolve_pending(ResponseState& state);
    void reject_pending(ResponseState& state, const char* message);
    bool advance_pending(ResponseState& state, uint64_t id, size_t quantum);
    bool try_send_terminal(uint64_t id, ResponseState& state, const TerminalPending& terminal);
    void diag_sample(uint64_t id, const ResponseState& state);
    void queue_terminal_or_defer(uint64_t id, const TerminalPending& terminal);
    void enqueue_pump(uint64_t id);
    void pump_one(uint64_t id);
    void pump_response_output();
    void send_window_update(uint64_t id, uint32_t credit);
    void send_error(uint64_t id, const std::string& message, uint32_t flags = 0,
                    bool debugger_terminated = false);
    void send_simple(uint16_t type, uint64_t id, uint32_t flags = 0);
    void send_payload(uint16_t type, uint64_t id, uint32_t flags, const std::uint8_t* payload,
                      std::size_t payload_size);
    bool queue_response_head(const workerlet::protocol::Frame& frame,
                             ResponseState* direct_state = NULL);
    bool queue_output(const workerlet::protocol::Frame& frame);
    static bool raw_output_writer(const workerlet::protocol::Frame& frame, void* opaque);
    EnqueueResult queue_response_bytes_fast(uint64_t request_id, const uint8_t* payload,
                                            size_t payload_size, ResponseState* state,
                                            size_t* sent_out = NULL);
    static void account_response_body_bytes(ResponseState* state, size_t size);
    bool queue_output_bytes(uint16_t type, uint32_t flags, uint64_t request_id,
                            const uint8_t* payload, size_t payload_size,
                            uint16_t version = workerlet::protocol::kVersion);

    bool has_output_capacity(size_t additional) const;

    size_t wire_payload_capacity() const;

    size_t error_payload_capacity() const;

    // Production writer for OutboundBuffer: the IPC socket, with
    // EINTR retried and EAGAIN mapped to a stall.
    struct WriterOpaque {
        int fd;
        uint64_t calls;
        // Diag-only: write syscalls per frame type. Indexed by the
        // frame type from the frame header at the write cursor; a
        // resume after EAGAIN points mid-frame and is skipped.
        bool diag;
        const WorkerCoreIo* io;
        std::array<uint64_t, 32> frame_types{};
    };
    static ssize_t socket_writer(const uint8_t* data, size_t size, void* opaque);
    static ssize_t runtime_writer(const uint8_t* data, size_t size, void* opaque);
    void flush_output();
    void flush_blocking();
    void update_poll();

    bool has_binding_shutdown_callbacks() const;
    static void binding_shutdown_timer_callback(uv_timer_t* timer);
    static JSValue on_binding_shutdown_settled(JSContext* ctx, JSValueConst, int argc,
                                               JSValueConst* argv, int magic, JSValue* func_data);
    void begin_graceful_shutdown();
    void shutdown();

    int fd_;
    int network_namespace_fd_;
    const WorkerCoreIo* io_;
    TJSRuntime* runtime_;
    JSContext* ctx_;
    uv_poll_t poll_;
    bool poll_started_;
    uv_timer_t deadline_timer_;
    bool deadline_timer_initialized_;
    bool deadline_timer_started_;
    int poll_events_;
    workerlet::OutboundBuffer outbound_;
    WriterOpaque writer_opaque_;
    bool pump_in_progress_;
    uint64_t diag_samples_;
    uint64_t flush_syscall_samples_;
    uint64_t flush_syscall_total_;
    std::array<uint64_t, 32> flush_type_total_{};
    uint64_t bridge_calls_;
    uint64_t bridge_us_;
    bool diag_enabled_;
    volatile WorkerPhase current_phase_;
    uint64_t phase_counts_[5];
    uint64_t phase_samples_;
    bool shutting_down_;
    workerlet::protocol::Parser parser_;
    workerlet::WorkerStartupState startup_state_;
    std::unique_ptr<workerlet::ChannelIO> channels_;
    uint64_t channel_clock_ms_ = 0;
    std::map<uint32_t, ConnectionOwner> connections_;
    std::map<uint64_t, ConnectionOwner> pending_connections_;
    uint64_t next_dial_id_ = 1;
    std::deque<workerlet::protocol::Frame> channel_controls_;
    bool channel_pump_active_ = false;
    WorkerConfig config_;
    std::vector<uint8_t> bundle_;
    bool bundle_is_trusted_bytecode_;
    std::string bundle_name_;
    // Binding v1 descriptors in arrival order; empty for zero-binding
    // workers. No Binding Runtime is created when this stays empty.
    std::vector<workerlet::WorkerBindingDescriptor> bindings_;
    // §7.3: per-Binding policies, compiled from the descriptors above and
    // fully separate from the User policy in config_.
    workerlet::BindingPolicySet binding_policies_;
    std::vector<BindingRuntimeMethodTable> binding_tables_;
    // Native capability identity. Non-empty only inside method dispatch or
    // an async continuation captured from that dispatch.
    std::string current_binding_id_;
    uint64_t current_binding_request_id_ = 0;
    // Plaintext exists only in the worker's Binding startup snapshot and is
    // used here solely to redact Binding log message/fields before IPC.
    std::map<std::string, std::vector<std::string>> binding_log_secret_values_;
    // Import authorization identity used only while a package graph is
    // linked/evaluated. Native resource and operation gates never consult it.
    std::string loading_binding_id_;
    BindingRuntimeMethodTable* loading_binding_table_ = NULL;
    // Bounded graceful Binding onShutdown state (Layer 1 interrupt + Layer 2 timer).
    bool binding_shutdown_in_progress_ = false;
    bool binding_shutdown_dispatching_ = false;
    bool binding_shutdown_timed_out_ = false;
    uint64_t binding_shutdown_deadline_ns_ = 0;
    uint64_t next_binding_shutdown_id_ = 1;
    std::set<uint64_t> binding_shutdown_pending_ids_;
    uv_timer_t binding_shutdown_timer_;
    bool binding_shutdown_timer_initialized_ = false;
    bool binding_shutdown_timer_started_ = false;
    // True while TJS_NewRuntimeOptions bootstraps the Binding Runtime, so
    // the shared bootstrap() switches to the bridge-less native shape.
    bool bootstrapping_binding_runtime_;
    bool fail_request_end_bridge_ = false;
    ResponseMap responses_;
    workerlet::protocol::Frame head_frame_scratch_;
    workerlet::protocol::Frame incoming_frame_scratch_;
    std::vector<uint8_t> stream_coalesce_scratch_;
    std::vector<workerlet::WorkerRequestHeaderView> request_header_views_scratch_;
    workerlet::RequestTokenPool token_pool_;
    // Round-robin rotation order for pump_response_output (design §3.4):
    // a request is enqueued on begin and rotated to the back after each
    // pass, so the pump cursor persists across passes.
    std::deque<uint64_t> pump_order_;
    // Bounded tombstone of ids whose response has ended (see
    // remember_terminal).
    BoundedIdSet terminal_requests_;
    BoundedIdSet cancelled_requests_;
    std::map<std::string, StorageNamespace> storage_;
    std::set<std::string> storage_allow_audited_;
    std::set<std::string> stdio_allow_audited_;
    std::set<std::string> fs_allow_audited_;
    JSValue application_handler_;
    JSValue application_handler_this_;
    bool in_user_top_level_eval_ = false;
    JSValue begin_request_;
    JSValue request_chunk_;
    JSValue request_end_;
    JSValue cancel_request_;
    JSValue handle_slow_result_;
    JSValue fail_fast_request_;
    JSValue settle_js_request_;
    JSValue intrinsic_promise_then_;
    JSValue intrinsic_promise_resolve_;
    JSValue intrinsic_promise_ctor_;
    JSValue intrinsic_promise_proto_;
    JSValue intrinsic_promise_species_getter_;
    JSValue intrinsic_function_proto_;
    JSValue intrinsic_func_has_instance_;
    JSValue attach_stream_reader_;
    JSValue is_fetch_channel_stream_;
    JSValue fetch_channel_stream_state_;
    const uint8_t* fetch_channel_stream_flag_;
    JSValue native_stream_get_reader_;
    JSValue native_stream_read_;
    JSValue readable_stream_proto_;
    JSValue wrapped_stream_get_reader_;
    JSValue default_reader_proto_;
    JSValue wrapped_reader_read_;
    JSValue close_event_sources_;
    JSValue clear_user_timing_scope_;
    bool top_level_has_user_timing_ = false;
    JSAtom atom_then_;
    JSAtom atom_constructor_;
    JSAtom atom_symbol_species_;
    JSAtom atom_symbol_has_instance_;
    JSAtom atom_done_;
    JSAtom atom_value_;
    JSAtom atom_read_;
    JSAtom atom_get_reader_;
    JSAtom atom_cancelled_;
    JSAtom atom_response_reader_;
    JSClassID stream_pump_class_id_;
    JSClassID execution_context_class_id_;
    JSValue execution_context_proto_;
    JSValue execution_context_ctor_;
    JSValue module_worker_env_;
    std::unique_ptr<WorkerNodeCompatState> node_compat_;
    FlatU64Map<TailGroup> candidate_tail_groups_;
    FlatU64Map<TailGroup> published_tail_groups_;
    std::deque<PendingTailTerminal> pending_tail_terminals_;
    JSValue microtask_error_reporter_;
    uint64_t next_token_generation_;
    FlatU64Map<RequestToken*> token_registry_;
    FlatU64Map<RequestToken*> http_tokens_by_request_id_;
    size_t active_connection_tokens_ = 0;
    RequestToken* retired_connection_tokens_ = nullptr;
    RequestToken* current_token_;
    // §7.4 poison state machine. Idempotent: the first reason wins
    // (poison_reason_), later triggers only increment poison_triggers_;
    // poison_deadline_ns_ is an independent monotonic deadline checked by
    // the interrupt handler and the deadline tick.
    bool poisoned_;
    const char* poison_reason_;
    uint64_t poison_started_ns_;
    uint64_t poison_deadline_ns_;
    uint64_t poison_triggers_;
    bool poison_exit_started_;
    // Set by settle_request (the normal completion path runs no drain);
    // the deadline tick performs the post-settle reclaim. Reclaim also
    // re-arms itself while a token's completion chain is still actively
    // unwinding. Each RequestToken owns its non-extendable retry budget.
    bool reclaim_pending_;
    bool gc_skipped_since_settle_;
    // Host diagnostic requests must cross an already-scheduled reclaim tick.
    // Count replies without retaining frames or changing the wire protocol.
    uint64_t pending_memory_metrics_;
    // Sum of refs over live tokens (registry owner + captured jobs and
    // native resources). Must reach zero before exit; printed in diag.
    uint64_t retained_refs_;
    uint64_t interrupted_request_id_;
    uint64_t audit_window_started_ns_;
    uint32_t audit_window_count_;
    std::string audit_repeat_key_;
    uint32_t audit_repeat_count_;
    // ---- Single-Worker Developer CDP Debugger (single-worker-cdp.md §7.3–7.5) ----

#if defined(WORKERLET_DEBUGGER_ENABLED) && WORKERLET_DEBUGGER_ENABLED && defined(QJS_DEBUGGER)
    static const size_t kInspectorActiveInboxCapBytes = 16u * 1024u * 1024u;
    static const size_t kInspectorPendingInboxCapBytes = 16u * 1024u * 1024u;
    static const size_t kInspectorPendingInboxCapMsgs = 2048u;
#endif
    static const size_t kInspectorDeferredFramesCapBytes = 16u * 1024u * 1024u;
    static const size_t kInspectorDeferredFramesCapCount = 2048u;
#if defined(WORKERLET_DEBUGGER_ENABLED) && WORKERLET_DEBUGGER_ENABLED && defined(QJS_DEBUGGER)
    static const size_t kInspectorCrossTargetReassemblyCapBytes = 32u * 1024u * 1024u;
    static const size_t kInspectorAppSnapshotCapBytes = 128u * 1024u * 1024u;
    static const size_t kInspectorBindingSnapshotCapBytes = 64u * 1024u * 1024u;
#endif
    static const uint64_t kInspectorAckCoalesceBytes = 256u * 1024u;
    static const uint64_t kInspectorAckCoalesceFrames = 64u;

    struct PendingCdpMessage {
        uint32_t conn_seq = 0;
        std::string json;
    };

    struct InspectorTarget {
        BindingCallScope* eval_scope = NULL;
        WorkerRuntime* owner = NULL;
        uint64_t target_id = 0;
        uint8_t kind = workerlet::protocol::kInspectorTargetApp;
        std::string name;
        std::string uuid;
        size_t binding_table_index = 0;
        TJSRuntime* tjs_rt = NULL;
        JSContext* ctx = NULL;
#if defined(WORKERLET_DEBUGGER_ENABLED) && WORKERLET_DEBUGGER_ENABLED && defined(QJS_DEBUGGER)
        QJSCdpSession* session = NULL;
        QJSDebugSignal* signal = NULL;
#endif
        uint32_t active_conn_seq = 0;
        uint32_t max_seen_conn_seq = 0;
        bool client_connected = false;
        bool paused = false;
        bool waiting_for_debugger = false;
        bool break_on_start = false;
        bool wait_on_start = false;
        bool saw_debugger_enable = false;
        bool saw_run_if_waiting = false;
        bool terminate_requested = false;
        bool abort_snapshot_flag = false;
        uint64_t pause_started_ns = 0;
        uv_timer_t profiler_timer;
        bool profiler_timer_init = false;
        bool profiler_active = false;
        uint64_t profiler_interval_ns = 1000000ULL;
        uint64_t profiler_next_sample_ns = 0;
        bool reassembling = false;
        uint32_t reassembly_conn_seq = 0;
        std::string reassembly_buf;
        std::deque<PendingCdpMessage> active_inbox;
        size_t active_inbox_bytes = 0;
        std::deque<PendingCdpMessage> pending_inbox;
        size_t pending_inbox_bytes = 0;
    };

    uint32_t compute_confirmed_capabilities() const;

    TJSRuntime* find_binding_tjs_runtime_by_ctx(JSContext* ctx) const;
    bool check_and_consume_binding_terminate(JSContext* ctx);
    void fail_request_hard_terminated(uint64_t request_id, const std::string& reason,
                                      uint32_t error_flags = 0);
    InspectorTarget* find_inspector_target(uint64_t target_id);

    bool binding_selected_for_inspector(const std::string& binding_id) const;
    bool send_inspector_control_frame(uint64_t target_id,
                                      const workerlet::protocol::InspectorControlPayload& ctrl);
    void send_inspector_disconnect_request(uint64_t target_id, uint32_t conn_seq,
                                           uint16_t ws_close_code, const std::string& reason);
    void send_inspector_pause_state(uint64_t target_id, uint8_t state);
    void emit_runtime_consumption_ack();
    void maybe_flush_runtime_consumption_ack(bool end_of_batch);
    void account_runtime_frame_consumed(const workerlet::protocol::Frame& frame);
    bool defer_runtime_frame(const workerlet::protocol::Frame& frame);
    void drain_deferred_runtime_frames();
    static uint64_t saturating_add_u64(uint64_t base, uint64_t delta);
    void shift_worker_clocks_for_pause(uint64_t delta_ns);
    void refresh_inspector_loop_clocks(const InspectorTarget* target);
    void clear_target_reassembly(InspectorTarget* target);
    void clear_inspector_connection(InspectorTarget* target);

#if defined(WORKERLET_DEBUGGER_ENABLED) && WORKERLET_DEBUGGER_ENABLED && defined(QJS_DEBUGGER)
    void maybe_signal_profiler_sample(InspectorTarget* target, uint64_t now_ns);
    static void inspector_profiler_timer_cb(uv_timer_t* handle);
    static void inspector_cdp_send_cb(const char* json, size_t len, void* opaque);
    static void inspector_on_signal_update_cb(QJSDebugSignal* sig, void* opaque);
    static void inspector_on_sampling_change_cb(int active, uint32_t interval_us, void* opaque);
    static void inspector_on_pause_state_change_cb(QJSCdpSession*, int is_paused, void* opaque);
    static int inspector_should_abort_snapshot_cb(void* opaque);
    static std::string extract_cdp_method_fast(const std::string& json);
    void poll_ipc_nonblocking_from_interrupt();
    void mark_all_targets_abort_snapshot();
    bool drain_buffered_parser_frames_for_snapshot_abort(InspectorTarget* active_target,
                                                         size_t* frames_processed,
                                                         size_t max_frames);
    void poll_ipc_nonblocking_for_snapshot_abort(InspectorTarget* active_target);
    void drain_post_dispatch_deferred_events();
    void dispatch_cdp_json_to_target(InspectorTarget* target, const std::string& json);
    bool pump_ipc_once_for_inspector(int wait_ms);
    static int inspector_cdp_pump_cb(QJSCdpSession*, int wait_ms, void* opaque);
    void drain_pending_cdp_inboxes();
    bool setup_inspector_before_eval(std::string* error);
    bool run_inspector_startup_barrier(std::string* error);
    bool handle_inspector_control(const workerlet::protocol::Frame& frame);
    bool handle_inspector_message(const workerlet::protocol::Frame& frame);
    void stop_inspector_timers_and_abort();
    void teardown_inspector_sessions();
#else
    void maybe_signal_profiler_sample(InspectorTarget*, uint64_t) {}
    bool setup_inspector_before_eval(std::string* error) {
        *error = "debugger is disabled in this worker build";
        return false;
    }
    bool run_inspector_startup_barrier(std::string* error) {
        *error = "debugger is disabled in this worker build";
        return false;
    }
    bool handle_inspector_control(const workerlet::protocol::Frame&) { return false; }
    bool handle_inspector_message(const workerlet::protocol::Frame&) { return false; }
    void poll_ipc_nonblocking_from_interrupt() {}
    void drain_pending_cdp_inboxes() {}
    void stop_inspector_timers_and_abort() {}
    void teardown_inspector_sessions() {}
#endif

    bool inspector_enabled_ = false;
    bool ready_sent_ = false;
    bool startup_hard_terminated_ = false;
    bool inspector_shutdown_prepared_ = false;
#if defined(WORKERLET_DEBUGGER_ENABLED) && WORKERLET_DEBUGGER_ENABLED && defined(QJS_DEBUGGER)
    bool snapshot_saw_shutdown_prepare_ = false;
    bool pending_deferred_eof_ = false;
    bool in_cdp_dispatch_ = false;
    bool draining_post_dispatch_ = false;
#endif
    bool inspector_user_terminate_requested_ = false;
    bool in_interrupt_ipc_poll_ = false;
    uint64_t inspector_last_interrupt_poll_ns_ = 0;
#if defined(WORKERLET_DEBUGGER_ENABLED) && WORKERLET_DEBUGGER_ENABLED && defined(QJS_DEBUGGER)
    uint64_t inspector_last_snapshot_poll_ns_ = 0;
#endif
    workerlet::protocol::InspectorConfigPayload inspector_config_;
    std::vector<InspectorTarget*> inspector_targets_;
    size_t inspector_paused_count_ = 0;
#if defined(WORKERLET_DEBUGGER_ENABLED) && WORKERLET_DEBUGGER_ENABLED && defined(QJS_DEBUGGER)
    uint64_t inspector_app_step_into_request_id_ = 0;
#endif
    size_t inspector_reassembly_total_bytes_ = 0;
    std::deque<workerlet::protocol::Frame> deferred_runtime_frames_;
    workerlet::InspectorSnapshotDeferredQueue snapshot_deferred_queue_;
    size_t deferred_runtime_bytes_ = 0;
    uint64_t runtime_consumed_bytes_ = 0;
    uint64_t runtime_consumed_frames_ = 0;
    uint64_t last_acked_runtime_bytes_ = 0;
    uint64_t last_acked_runtime_frames_ = 0;
    BindingCallScope* current_binding_call_scope_ = NULL;
    std::set<uint64_t> active_synth_eval_scopes_;
    bool map_borrowed_source(std::string* error);
    void release_borrowed_source();
    void close_tls_ca_handle();
    bool preload_tls_ca_bundle(std::string* error);

    void enforce_darwin_memory_limit() const;

#if defined(_WIN32)
    static constexpr uint32_t kWin32InternalHandleReserve = 16u;
    uint32_t win32_handle_budget() const {
        return config_.file_descriptor_limit > kWin32InternalHandleReserve
                   ? (config_.file_descriptor_limit - kWin32InternalHandleReserve)
                   : 0u;
    }
    void snapshot_win32_baseline_handles() {
        DWORD count = 0;
        if (GetProcessHandleCount(GetCurrentProcess(), &count)) {
            win32_baseline_os_handles_ = count;
        }
    }
    bool win32_handle_quota_allows(uint32_t additional) const {
        DWORD current_os_handles = 0;
        uint64_t os_delta = 0;
        if (win32_baseline_os_handles_ > 0 &&
            GetProcessHandleCount(GetCurrentProcess(), &current_os_handles) &&
            current_os_handles > win32_baseline_os_handles_) {
            os_delta = static_cast<uint64_t>(current_os_handles - win32_baseline_os_handles_);
        }
        const size_t active_channels = channels_ ? channels_->registry().live_count() : 0u;
        const size_t active_binding_objs =
            binding_handles_.size() + binding_streams_.active_streams();
        const uint64_t tracked =
            static_cast<uint64_t>(active_channels) + static_cast<uint64_t>(active_binding_objs);
        const uint64_t live =
            std::max<uint64_t>(os_delta, tracked) + static_cast<uint64_t>(additional);
        return live <= static_cast<uint64_t>(win32_handle_budget());
    }
#endif

    int64_t borrowed_source_handle_;
    uint64_t borrowed_source_size_;
    int64_t tls_ca_handle_;
#if defined(__APPLE__)
    uint32_t darwin_mem_check_ticks_;
#endif
#if defined(_WIN32)
    DWORD win32_baseline_os_handles_ = 0;
#endif
    std::vector<uint8_t> tls_ca_pem_blob_;
    const char* ro_source_base_;
    size_t ro_source_len_;
    std::string denied_module_;
    std::string module_error_;
};

} // namespace worker
} // namespace workerlet

#endif
