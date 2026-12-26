#ifndef WORKERLET_WORKER_REQUEST_TOKEN_H
#define WORKERLET_WORKER_REQUEST_TOKEN_H

#include <cstddef>
#include <cstdint>
#include <new>
#include <vector>

namespace workerlet {

struct RequestToken;

enum class InvocationPhase : uint8_t {
    kHttpActive = 0,
    kHttpDraining = 1,
    kTailActive = 2,
    kFinalized = 3,
};

// Promise objects remember their creation scope without keeping that request
// active. The token owns one reference and invalidates the pointer on release
// or pool recycle; engine Promise finalizers release the remaining inert
// references.
struct PromiseCreationScope {
    RequestToken* token;
    size_t refs;
    bool holds_connection_token = false;
    explicit PromiseCreationScope(RequestToken* owner) : token(owner), refs(1) {}
};

struct RequestToken {
    PromiseCreationScope* promise_creation_scope = nullptr;
    // A connection event has its own finite async owner, independent of
    // the already-terminal handshake token. Zero denotes an HTTP token.
    uint32_t connection_id = 0;
    uint64_t connection_dial_id = 0;
    // A committed 101 converts its initial HTTP creation scope into the
    // shared I/O origin. Accepted application sockets keep it live; native
    // proxy pumps alone do not retain timers or Promise continuations.
    uint32_t upgrade_source_channel = 0;
    bool connection_open_event = false;
    bool connection_event_settled = false;
    // Event completion and connection lifetime are independent. A settled
    // callback can leave timers/Promise reactions owned by its live connection.
    bool connection_jobs_revoked = false;
    bool connection_cleanup_task = false;
    bool connection_retired = false;
    RequestToken* retired_previous = nullptr;
    RequestToken* retired_next = nullptr;
    uint64_t origin_generation = 0;
    uint64_t generation;
    uint64_t request_id;
    uint64_t deadline_ns;
    bool terminal;
    bool registered;
    int refs;
    // Diagnostic ref breakdown: job_refs counts QuickJS job-context
    // captures, async_refs counts txiki async-resource captures
    // (timers/HttpClient/webcrypto). Sum + 1 registry + ResponseState or
    // provisional coupling owner, plus the optional connection Promise
    // identity reference, equals refs. HTTP Promise identities are weak.
    int job_refs;
    int async_refs;
    // §7.4: refs observed by the previous reclaim round. A chain that is
    // still unwinding after a cancel drops refs round over round; the
    // reclaim judges a candidate token against this baseline so it never
    // poisons in the gap between the chain's jobs (no pending job, refs
    // momentarily stable). A refs count that stops falling is a detached
    // continuation.
    int last_reclaim_refs_;
    // Per-token absolute reclaim budget. It is assigned once when reclaim
    // is first requested and is never extended by another request.
    uint64_t reclaim_deadline_ns;
    // The cancel path sets this for one round: the cancel's own drain
    // runs the chain to completion, but the completed chain's captured
    // refs release only when a later GC round collects it (promise
    // finalizers are two-phase). The first reclaim after a cancel defers
    // unconditionally; poison decisions resume on the next round.
    bool reclaim_grace;
    // Stage 5B [G-P2-2-PooledTokenReset]: permanently rejects all remaining
    // jobs and Promises of a hard-terminated request; explicitly reset to false
    // inside RequestToken::reset() when the pooled token address is reused.
    bool hard_terminated;
    // Native Module Worker (workerlet/app-v3) invocation-level lifecycle and
    // ctx.waitUntil() cumulative counters (module-worker-runtime.md §4.1/§4.2).
    // All explicitly reset inside RequestToken::reset().
    InvocationPhase phase;
    bool tail_active;
    bool http_failed_hard;
    uint32_t wait_until_registered;
    uint32_t wait_until_settled;
    uint32_t wait_until_rejected;
    bool has_user_timing;

    RequestToken(uint64_t gen, uint64_t id, uint64_t deadline)
        : generation(gen), request_id(id), deadline_ns(deadline), terminal(false),
          registered(false), refs(1), job_refs(0), async_refs(0), last_reclaim_refs_(0),
          reclaim_deadline_ns(0), reclaim_grace(false), hard_terminated(false),
          phase(InvocationPhase::kHttpActive), tail_active(false), http_failed_hard(false),
          wait_until_registered(0), wait_until_settled(0), wait_until_rejected(0),
          has_user_timing(false) {}

    void detach_promise_creation_scope() {
        if (promise_creation_scope) {
            promise_creation_scope->token = nullptr;
            if (--promise_creation_scope->refs == 0) {
                delete promise_creation_scope;
            }
            promise_creation_scope = nullptr;
        }
    }

    void reset(uint64_t gen, uint64_t id, uint64_t deadline) {
        detach_promise_creation_scope();
        connection_id = 0;
        connection_dial_id = 0;
        upgrade_source_channel = 0;
        connection_open_event = false;
        connection_event_settled = false;
        connection_jobs_revoked = false;
        connection_cleanup_task = false;
        connection_retired = false;
        retired_previous = nullptr;
        retired_next = nullptr;
        origin_generation = 0;
        generation = gen;
        request_id = id;
        deadline_ns = deadline;
        terminal = false;
        registered = false;
        refs = 1;
        job_refs = 0;
        async_refs = 0;
        last_reclaim_refs_ = 0;
        reclaim_deadline_ns = 0;
        reclaim_grace = false;
        hard_terminated = false;
        phase = InvocationPhase::kHttpActive;
        tail_active = false;
        http_failed_hard = false;
        wait_until_registered = 0;
        wait_until_settled = 0;
        wait_until_rejected = 0;
        has_user_timing = false;
    }

    ~RequestToken() { detach_promise_creation_scope(); }
};

inline bool promise_creation_scope_has_live_token(const PromiseCreationScope* scope,
                                                  bool poisoned = false) {
    const RequestToken* token = scope ? scope->token : nullptr;
    return !poisoned && token != nullptr && !token->hard_terminated;
}

inline PromiseCreationScope* capture_promise_creation_scope(RequestToken* token) {
    if (!token) {
        return nullptr;
    }
    if (!token->promise_creation_scope) {
        token->promise_creation_scope = new (std::nothrow) PromiseCreationScope(token);
        if (!token->promise_creation_scope) {
            return nullptr;
        }
    }
    ++token->promise_creation_scope->refs;
    return token->promise_creation_scope;
}

inline void release_detached_promise_creation_scope(PromiseCreationScope* scope) {
    if (!scope) {
        return;
    }
    if (--scope->refs == 0) {
        delete scope;
    }
}

class RequestTokenPool {
  public:
    static constexpr size_t kMaxPooled = 64;

    RequestTokenPool() { free_list_.reserve(kMaxPooled); }

    ~RequestTokenPool() { clear(); }

    RequestTokenPool(const RequestTokenPool&) = delete;
    RequestTokenPool& operator=(const RequestTokenPool&) = delete;

    RequestToken* acquire(uint64_t generation, uint64_t request_id, uint64_t deadline_ns) {
        if (!free_list_.empty()) {
            RequestToken* token = free_list_.back();
            free_list_.pop_back();
            token->reset(generation, request_id, deadline_ns);
            return token;
        }
        return new RequestToken(generation, request_id, deadline_ns);
    }

    void recycle(RequestToken* token) {
        if (!token) {
            return;
        }
        if (free_list_.size() < kMaxPooled) {
            token->detach_promise_creation_scope();
            free_list_.push_back(token);
        } else {
            delete token;
        }
    }

    void clear() {
        for (size_t i = 0; i < free_list_.size(); ++i) {
            delete free_list_[i];
        }
        free_list_.clear();
    }

    size_t pooled_count() const noexcept { return free_list_.size(); }

  private:
    std::vector<RequestToken*> free_list_;
};

} // namespace workerlet

#endif
