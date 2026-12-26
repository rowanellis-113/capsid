#ifndef WORKERLET_HOST_MANAGED_RUNTIME_H
#define WORKERLET_HOST_MANAGED_RUNTIME_H

#include <string>

namespace workerlet::host {

struct ManagedRuntimeOptions {
    std::string host_config_path;
    std::string worker_path;
    // Optional host topology root (--data-dir). Supplies derived defaults for
    // omitted host.json paths (applications, state, secrets/{application},
    // run/admin.sock) and anchors bare filenames in trustedBytecodeKeys under
    // <data-dir>/keys/. Explicit host.json fields override derived defaults;
    // paths.bindings remains strictly opt-in.
    std::string data_dir;
    int ready_fd = -1;
    int stop_fd = -1;
};

// Emits a structured startup-failure JSON line to stderr and exits with code 2.
[[noreturn]] void startup_fail(const std::string& message);

// Runs the cross-platform managed production coordinator (--mode managed) on
// Linux, macOS, and Windows.
int run_managed(const ManagedRuntimeOptions& options);

} // namespace workerlet::host

#endif // WORKERLET_HOST_MANAGED_RUNTIME_H
