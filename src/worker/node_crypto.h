#ifndef CAPSID_WORKER_NODE_CRYPTO_H
#define CAPSID_WORKER_NODE_CRYPTO_H

#include <quickjs.h>
#include <uv.h>

#include <atomic>
#include <cstdint>
#include <string>

namespace capsid {
namespace worker {

// Worker-wide atomic KDF concurrency and memory fence (CRYPTO-QUOTA-01).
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
};

// Pre-warms OpenSSL 3 crypto providers and CSPRNG strictly before
// apply_sandbox() when nodejs_compat is enabled (V070-DELTA-P0-2).
// Pure Web Workers (nodejs_compat == false) MUST NOT call this function so
// zero OpenSSL heap pages are dirtied.
bool warm_openssl_for_nodejs_compat(std::string* error);

// Installs all native OpenSSL EVP bindings onto the private node_compat
// native bridge object (never exposed directly on globalThis).
bool install_node_crypto_natives(JSContext* ctx, uv_loop_t* loop, JSValue native_obj,
                                 NodeCryptoQuotaState* quota);

} // namespace worker
} // namespace capsid

#endif // CAPSID_WORKER_NODE_CRYPTO_H
