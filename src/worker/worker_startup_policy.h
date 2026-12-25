#ifndef WORKERLET_SRC_WORKER_STARTUP_POLICY_H_
#define WORKERLET_SRC_WORKER_STARTUP_POLICY_H_

#include "common/capability_policy.h"
#include "common/egress_policy.h"
#include "common/ipc_validation.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace workerlet {

// A Binding owns an independent heap. Divide the remaining per-process
// allowance once, before constructing any Binding. The 8 MiB headroom is
// for startup/native allocations, not a bound on all native allocations.
inline uint64_t binding_heap_limit(const WorkerStartupConfig& config, size_t count) {
    constexpr uint64_t mib = 1024 * 1024;
    if (!count) {
        return 0;
    }
    uint64_t limit = std::min<uint64_t>(64 * mib, config.js_heap_limit);
    uint64_t budget = config.worker_memory_budget;
    if (config.process_memory_limit) {
        budget = std::min(budget, config.process_memory_limit);
    }
    if (budget != UINT64_MAX) {
        constexpr uint64_t reserve = 8 * mib;
        if (budget <= reserve || config.js_heap_limit >= budget - reserve) {
            return 0;
        }
        limit = std::min(limit, (budget - reserve - config.js_heap_limit) / count);
    }
    return limit;
}

// Process-level startup capability summary shared by the User Runtime and all
// in-process Trusted Binding Runtimes (which share one Landlock/seccomp sandbox
// and one libuv threadpool).
struct WorkerStartupCapabilities {
    // True when User egress OR any Trusted Binding ("network-client" profile or
    // non-empty net_rules) may perform outbound network / DNS resolution.
    // When true, pre-sandbox warm-up must prime glibc NSS via uv_getaddrinfo().
    bool any_network_allowed = false;
    // True when User workerlet:fs OR any Trusted Binding declares FS read/write
    // roots. Intentionally excludes tls_ca_bundle_path (covered by network).
    bool any_fs_allowed = false;
    // Default UV_THREADPOOL_SIZE when the parent environment does not set one:
    // 1 for pure compute/in-memory workers (no net, no FS), 2 when outbound
    // network or FS is enabled (prevents slow blocking DNS from head-of-line
    // blocking SubtleCrypto or Binding core.fs jobs).
    int default_uv_threadpool_size = 1;
};

inline WorkerStartupCapabilities
evaluate_worker_startup_capabilities(const EgressPolicy& user_egress, bool legacy_egress_configured,
                                     const CapabilityPolicy& user_capability_policy,
                                     const std::vector<WorkerBindingDescriptor>& bindings,
                                     bool nodejs_compat_enabled = false) {
    WorkerStartupCapabilities out;
    bool user_network_allowed = false;
    if (user_capability_policy.enabled()) {
        user_network_allowed =
            user_capability_policy.net_policy().query_state() != WORKERLET_PERMISSION_STATE_DENIED;
        if (user_network_allowed && legacy_egress_configured &&
            user_egress.query_state() == WORKERLET_PERMISSION_STATE_DENIED) {
            user_network_allowed = false;
        }
    } else {
        user_network_allowed = user_egress.query_state() != WORKERLET_PERMISSION_STATE_DENIED;
    }
    if (user_network_allowed) {
        out.any_network_allowed = true;
    }
    if (user_capability_policy.module_decision("workerlet:fs") == kModuleGranted) {
        const std::vector<CapabilityPolicy::Rule>& rules = user_capability_policy.rules();
        for (size_t i = 0; i < rules.size(); ++i) {
            if (rules[i].action == WORKERLET_PERMISSION_ALLOW &&
                rules[i].permission == WORKERLET_PERMISSION_READ) {
                out.any_fs_allowed = true;
                break;
            }
        }
    }
    for (size_t i = 0; i < bindings.size(); ++i) {
        const WorkerBindingDescriptor& binding = bindings[i];
        if (!binding.net_rules.empty()) {
            out.any_network_allowed = true;
        }
        for (size_t p = 0; p < binding.profiles.size(); ++p) {
            if (binding.profiles[p] == "network-client") {
                out.any_network_allowed = true;
                break;
            }
        }
        if (!binding.fs_read.empty() || !binding.fs_write.empty()) {
            out.any_fs_allowed = true;
        }
    }
    out.default_uv_threadpool_size =
        (!out.any_network_allowed && !out.any_fs_allowed && !nodejs_compat_enabled) ? 1 : 2;
    return out;
}

} // namespace workerlet

#endif // WORKERLET_SRC_WORKER_STARTUP_POLICY_H_
