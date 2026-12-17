#ifndef CAPSID_SRC_WORKER_STARTUP_POLICY_H_
#define CAPSID_SRC_WORKER_STARTUP_POLICY_H_

#include "common/capability_policy.h"
#include "common/egress_policy.h"
#include "common/ipc_validation.h"

#include <cstddef>
#include <vector>

namespace capsid {

// Process-level startup capability summary shared by the User Runtime and all
// in-process Trusted Binding Runtimes (which share one Landlock/seccomp sandbox
// and one libuv threadpool).
struct WorkerStartupCapabilities {
    // True when User egress OR any Trusted Binding ("network-client" profile or
    // non-empty net_rules) may perform outbound network / DNS resolution.
    // When true, pre-sandbox warm-up must prime glibc NSS via uv_getaddrinfo().
    bool any_network_allowed = false;
    // True when User capsid:fs OR any Trusted Binding declares FS read/write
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
                                     const std::vector<WorkerBindingDescriptor>& bindings) {
    WorkerStartupCapabilities out;
    bool user_network_allowed = false;
    if (user_capability_policy.enabled()) {
        user_network_allowed =
            user_capability_policy.net_policy().query_state() != CAPSID_PERMISSION_STATE_DENIED;
        if (user_network_allowed && legacy_egress_configured &&
            user_egress.query_state() == CAPSID_PERMISSION_STATE_DENIED) {
            user_network_allowed = false;
        }
    } else {
        user_network_allowed = user_egress.query_state() != CAPSID_PERMISSION_STATE_DENIED;
    }
    if (user_network_allowed) {
        out.any_network_allowed = true;
    }
    if (user_capability_policy.module_decision("capsid:fs") == kModuleGranted) {
        const std::vector<CapabilityPolicy::Rule>& rules = user_capability_policy.rules();
        for (size_t i = 0; i < rules.size(); ++i) {
            if (rules[i].action == CAPSID_PERMISSION_ALLOW &&
                rules[i].permission == CAPSID_PERMISSION_READ) {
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
    out.default_uv_threadpool_size = (!out.any_network_allowed && !out.any_fs_allowed) ? 1 : 2;
    return out;
}

} // namespace capsid

#endif // CAPSID_SRC_WORKER_STARTUP_POLICY_H_
