#ifndef WORKERLET_HOST_RESOURCE_DIAGNOSTICS_H
#define WORKERLET_HOST_RESOURCE_DIAGNOSTICS_H

#include "workerlet/runtime.h"
#include "host/policy_compiler.h"

#include <cstdint>
#include <string>

namespace workerlet::host {

struct ResourceLimitDiagnostics {
    bool has_configured_memory_max = false;
    std::uint64_t configured_memory_max_bytes = 0;
    std::uint64_t resolved_js_heap_bytes = 0;
    const char* os_memory_mechanism = "unavailable";
    bool has_applied_os_memory_limit = false;
    std::uint64_t applied_os_memory_limit_bytes = 0;
    std::uint64_t file_descriptor_limit = 0;
    const char* file_descriptor_mechanism = "unavailable";
    bool file_descriptor_enforced = false;
};

// Summarizes the configured memory budget, resolved QuickJS heap, active OS
// enforcement mechanism, applied OS limit, and file-descriptor enforcement
// status without altering EffectiveConfig or effective policy identity.
// Unavailable OS mechanisms report null (has_applied_os_memory_limit == false)
// rather than zero so operators can distinguish them from a zero measurement.
inline ResourceLimitDiagnostics inspect_resource_limits(const EffectiveConfig& effective,
                                                        const workerlet_worker_config& config,
                                                        const workerlet_resource_limits& limits,
                                                        bool has_delegated_cgroup) {
    ResourceLimitDiagnostics out;
    out.has_configured_memory_max = effective.memory_bytes > 0;
    out.configured_memory_max_bytes = effective.memory_bytes;
    out.resolved_js_heap_bytes =
        config.js_heap_limit > 0 ? config.js_heap_limit : (64ULL * 1024ULL * 1024ULL);
    if ((limits.enabled_fields & WORKERLET_RESOURCE_LIMIT_FILE_DESCRIPTORS) != 0 &&
        limits.file_descriptors > 0) {
        out.file_descriptor_limit = limits.file_descriptors;
    } else if (effective.file_descriptors > 0) {
        out.file_descriptor_limit = effective.file_descriptors;
    } else {
        out.file_descriptor_limit = 64ULL;
    }

#if defined(__linux__)
    if (has_delegated_cgroup &&
        (limits.enabled_fields & WORKERLET_RESOURCE_LIMIT_CGROUP_MEMORY_MAX) != 0 &&
        limits.cgroup_memory_max_bytes > 0) {
        out.os_memory_mechanism = "cgroup-v2-memory-max";
        out.has_applied_os_memory_limit = true;
        out.applied_os_memory_limit_bytes = limits.cgroup_memory_max_bytes;
    } else if (config.process_memory_limit > 0) {
        out.os_memory_mechanism = "rlimit-as";
        out.has_applied_os_memory_limit = true;
        out.applied_os_memory_limit_bytes = config.process_memory_limit;
    } else {
        out.os_memory_mechanism = "unavailable";
        out.has_applied_os_memory_limit = false;
    }
    out.file_descriptor_mechanism = "rlimit-nofile";
    out.file_descriptor_enforced = true;
#elif defined(_WIN32)
    (void)has_delegated_cgroup;
    (void)limits;
    if (config.process_memory_limit > 0) {
        out.os_memory_mechanism = "windows-job-commit";
        out.has_applied_os_memory_limit = true;
        out.applied_os_memory_limit_bytes = config.process_memory_limit;
    } else {
        out.os_memory_mechanism = "unavailable";
        out.has_applied_os_memory_limit = false;
    }
    if (out.file_descriptor_limit > 0) {
        out.file_descriptor_mechanism = "windows-handle-quota";
        out.file_descriptor_enforced = true;
    } else {
        out.file_descriptor_mechanism = "unavailable";
        out.file_descriptor_enforced = false;
    }
#elif defined(__APPLE__)
    (void)has_delegated_cgroup;
    if (config.process_memory_limit > 0) {
        out.os_memory_mechanism = "darwin-phys-footprint";
        out.has_applied_os_memory_limit = true;
        out.applied_os_memory_limit_bytes = config.process_memory_limit;
    } else {
        out.os_memory_mechanism = "unavailable";
        out.has_applied_os_memory_limit = false;
    }
    out.file_descriptor_mechanism = "rlimit-nofile";
    out.file_descriptor_enforced = true;
#else
    (void)has_delegated_cgroup;
    (void)limits;
    out.os_memory_mechanism = "unavailable";
    out.has_applied_os_memory_limit = false;
    out.file_descriptor_mechanism = "unavailable";
    out.file_descriptor_enforced = false;
#endif
    return out;
}

// Formats a validated JSON object for LogFields::fields.
inline std::string format_resource_limits_fields_json(const ResourceLimitDiagnostics& d) {
    std::string json = "{\"resourceLimits\":{";
    json += "\"configuredMemoryMaxBytes\":";
    json += d.has_configured_memory_max ? std::to_string(d.configured_memory_max_bytes) : "null";
    json += ",\"resolvedJsHeapBytes\":" + std::to_string(d.resolved_js_heap_bytes);
    json += ",\"osMemoryMechanism\":\"";
    json += d.os_memory_mechanism;
    json += "\",\"appliedOsMemoryLimitBytes\":";
    json +=
        d.has_applied_os_memory_limit ? std::to_string(d.applied_os_memory_limit_bytes) : "null";
    json += ",\"fileDescriptorLimit\":" + std::to_string(d.file_descriptor_limit);
    json += ",\"fileDescriptorMechanism\":\"";
    json += d.file_descriptor_mechanism;
    json += "\",\"fileDescriptorEnforced\":";
    json += d.file_descriptor_enforced ? "true" : "false";
    json += "}}";
    return json;
}

inline std::string format_resource_limit_mismatch_error(const ResourceLimitDiagnostics& d,
                                                        bool local_mode) {
    std::string msg =
        "worker jsHeap (" + std::to_string(d.resolved_js_heap_bytes) +
        " bytes) exceeds the active OS memory limit (" +
        (d.has_applied_os_memory_limit ? std::to_string(d.applied_os_memory_limit_bytes) + " bytes"
                                       : std::string("unavailable")) +
        ", mechanism=" + d.os_memory_mechanism + ", configuredMemoryMax=" +
        (d.has_configured_memory_max ? std::to_string(d.configured_memory_max_bytes) + " bytes"
                                     : std::string("omitted")) +
        ")";
#if defined(__linux__)
    if (local_mode) {
        msg += "; per-worker delegated cgroup v2 enforcement is unavailable in local mode";
    } else {
        msg += "; per-worker delegated cgroup v2 enforcement is unavailable";
    }
#else
    (void)local_mode;
    msg += "; lower worker.jsHeap or increase worker.memoryMax";
#endif
    return msg;
}

} // namespace workerlet::host

#endif // WORKERLET_HOST_RESOURCE_DIAGNOSTICS_H
