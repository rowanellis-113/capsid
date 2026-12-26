#ifndef WORKERLET_SANDBOX_H
#define WORKERLET_SANDBOX_H

#include <stdint.h>

#include <string>
#include <vector>

#include "workerlet/runtime.h"
#include "common/ipc_validation.h"

namespace workerlet {

struct SandboxConfig {
    SandboxConfig()
        : address_space_limit(0), file_descriptor_limit(64), strict(false),
          allow_network_client(false), inspector_enabled(false), required_features(0),
          preinstalled_features(0), network_namespace_fd(-1) {}

    uint64_t address_space_limit;
    uint32_t file_descriptor_limit;
    bool strict;
    bool allow_network_client;
    bool inspector_enabled;
    uint32_t required_features;
    uint32_t preinstalled_features;
    int network_namespace_fd;
    std::vector<std::string> read_only_paths;
    // Binding v1 §4.1: the union of every Binding's sandbox.requires
    // profiles. The process-level filter is the union; per-origin gates
    // stay separate. Consumed by the Linux launcher (Binding §7.9);
    // ignored on platforms without kernel-level profiles.
    std::vector<std::string> binding_profiles;
    // Binding fs paths entering the process-level Landlock union; the
    // per-origin Native gates stay separate and authoritative.
    std::vector<std::string> binding_read_paths;
    std::vector<std::string> binding_write_paths;
};

bool apply_sandbox(const SandboxConfig& config, uint32_t* applied_features, uint32_t* landlock_abi,
                   uint32_t* seccomp_mode, std::string* error);

// Installs the pure-compute compile-only sandbox for `workerlet-core --compile-module`.
// Caller must close unrelated descriptors before invoking. On Linux, installs RLIMITs
// (omitting RLIMIT_AS under WORKERLET_SANITIZER_SANDBOX), PR_SET_NO_NEW_PRIVS, empty
// Landlock, and a strict EPERM seccomp-BPF filter permitting stdio/memory compute
// syscalls (including musl writev, fstat/newfstatat, madvise) while denying filesystem
// open, networking, and process creation. When strict is true on Linux, failure to
// install Landlock/seccomp fails closed.
bool apply_compile_sandbox(bool strict, std::string* error);

#if defined(__APPLE__)
bool darwin_apply_compile_sandbox(bool strict, std::string* error);
bool darwin_apply_worker_sandbox(const SandboxConfig& config, uint32_t* features,
                                 std::string* error);
uint64_t darwin_phys_footprint_bytes();
#endif

#if defined(_WIN32)
bool win32_apply_compile_sandbox(bool strict, uint64_t memory_limit_bytes, std::string* error);
bool win32_apply_worker_sandbox(const SandboxConfig& config, uint32_t* features,
                                std::string* error);
#endif

} // namespace workerlet

#endif
