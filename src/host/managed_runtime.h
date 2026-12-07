#ifndef CAPSID_HOST_MANAGED_RUNTIME_H
#define CAPSID_HOST_MANAGED_RUNTIME_H

#include <string>

namespace capsid::host {

// Emits a structured startup-failure JSON line to stderr and exits with code 2.
[[noreturn]] void startup_fail(const std::string& message);

#if !defined(_WIN32)
// Runs the POSIX managed production coordinator (--mode managed).
int run_managed(const std::string& host_config_path, const std::string& worker_path);
#endif

} // namespace capsid::host

#endif // CAPSID_HOST_MANAGED_RUNTIME_H
