#ifndef WORKERLET_WORKER_NODE_CRYPTO_H
#define WORKERLET_WORKER_NODE_CRYPTO_H

#if defined(_WIN32) && !defined(NOMINMAX)
#define NOMINMAX
#endif

#include <quickjs.h>
#include <uv.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

namespace workerlet {
namespace worker {

struct AsyncKdfWork;

// Worker-wide atomic KDF concurrency and memory fence (CRYPTO-QUOTA-01).
// Owned via std::shared_ptr so in-flight libuv worker jobs outlive
// WorkerNodeCompatState cleanly on teardown without UAF (NC-P0-2).
struct NodeCryptoQuotaState {
    static constexpr uint32_t kMaxInflightKdfJobs = 4;
    static constexpr uint64_t kMaxInflightKdfBytes = 64ULL * 1024ULL * 1024ULL;
    static constexpr uint64_t kMaxScryptMaxMem = 32ULL * 1024ULL * 1024ULL;
    static constexpr uint64_t kMaxScryptN = 1ULL << 20;
    static constexpr uint32_t kMaxPbkdf2Iterations = 1000000U;
    static constexpr uint32_t kMaxKdfKeylen = 4096U;

    std::atomic<uint32_t> inflight_kdf_jobs{0};
    std::atomic<uint64_t> inflight_kdf_bytes{0};
    std::atomic<bool> shutting_down{false};

    // Main-thread (T0) registry of active uv_work_t KDF jobs so worker shutdown
    // can cancel queued work and detach RequestToken/JSValue ownership before
    // pre-teardown GC and token-leak checks.
    std::vector<AsyncKdfWork*> active_jobs;
};

// Installs all native mbedcrypto + ed25519 + RFC 7914 scrypt bindings onto the
// private node_compat native bridge object (never exposed directly on globalThis).
bool install_node_crypto_natives(JSContext* ctx, uv_loop_t* loop, JSValue native_obj,
                                 const std::shared_ptr<NodeCryptoQuotaState>& quota);

// Called on the event-loop thread before GC / token-leak verification and
// TJS_FreeRuntime: marks shutting_down, best-effort cancels queued uv_work_t
// jobs, and detaches RequestToken & JSValue references held by in-flight jobs.
void shutdown_node_crypto(JSContext* ctx, const std::shared_ptr<NodeCryptoQuotaState>& quota);

} // namespace worker
} // namespace workerlet

#endif // WORKERLET_WORKER_NODE_CRYPTO_H
