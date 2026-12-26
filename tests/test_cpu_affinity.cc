#include "workerlet/runtime.h"

#include <cstdlib>
#include <iostream>

#if defined(__linux__)
#include <sched.h>
#elif defined(_WIN32)
#include "common/win32_compat.h"
#endif

namespace {

void require(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << std::endl;
        std::exit(1);
    }
}

} // namespace

int main(int argc, char** argv) {
#if defined(__linux__)
    require(argc == 2, "worker path argument");
    const uint32_t available = workerlet_available_cpu_count();
    const uint32_t recommended = workerlet_recommended_worker_count();
    require(available > 0, "available CPU count");
    require(recommended > 0 && recommended <= available, "recommended worker count fits affinity");

    uint32_t cpu = 0;
    require(workerlet_available_cpu_at(0, &cpu) == WORKERLET_OK, "first available CPU");

    workerlet_worker_config config;
    workerlet_worker_config_init(&config);
    config.worker_path = argv[1];
    workerlet_worker* worker = NULL;
    require(workerlet_worker_spawn_ex(&config, NULL, &worker) == WORKERLET_OK, "worker spawn");
    require(workerlet_worker_set_cpu_affinity(worker, cpu) == WORKERLET_OK, "worker affinity");

    cpu_set_t assigned;
    CPU_ZERO(&assigned);
    require(sched_getaffinity(static_cast<pid_t>(workerlet_worker_pid(worker)), sizeof(assigned),
                              &assigned) == 0,
            "read worker affinity");
    require(CPU_COUNT(&assigned) == 1, "worker pinned to one CPU");
    require(CPU_ISSET(cpu, &assigned), "worker pinned to requested CPU");
    workerlet_worker_destroy(worker);
    return 0;
#elif defined(_WIN32)
    require(argc == 2, "worker path argument");
    const uint32_t available = workerlet_available_cpu_count();
    const uint32_t recommended = workerlet_recommended_worker_count();
    require(available > 0, "available CPU count");
    require(recommended > 0 && recommended <= available, "recommended worker count fits affinity");

    uint32_t cpu = 0;
    require(workerlet_available_cpu_at(0, &cpu) == WORKERLET_OK, "first available CPU");

    workerlet_worker_config config;
    workerlet_worker_config_init(&config);
    config.worker_path = argv[1];
    workerlet_worker* worker = NULL;
    require(workerlet_worker_spawn_ex(&config, NULL, &worker) == WORKERLET_OK, "worker spawn");
    require(workerlet_worker_set_cpu_affinity(worker, cpu) == WORKERLET_OK, "worker affinity");

    // The child inherits the caller's mask at spawn, so the pin must have
    // taken: the worker process mask is now exactly the one CPU, the
    // GetProcessAffinityMask analogue of the sched_getaffinity probe.
    const HANDLE handle = OpenProcess(PROCESS_QUERY_INFORMATION, FALSE,
                                      static_cast<DWORD>(workerlet_worker_pid(worker)));
    require(handle != NULL, "open worker process for affinity probe");
    DWORD_PTR assigned = 0;
    DWORD_PTR system_mask = 0;
    const BOOL probed = GetProcessAffinityMask(handle, &assigned, &system_mask);
    CloseHandle(handle);
    require(probed != 0, "read worker affinity");
    require(assigned == (static_cast<DWORD_PTR>(1) << cpu), "worker pinned to requested CPU");
    workerlet_worker_destroy(worker);
    return 0;
#else
    (void)argc;
    (void)argv;
    /*
     * CPU affinity has no macOS equivalent (no sched_setaffinity and no
     * public process-affinity API). Exit with the CTest skip code rather
     * than 0 so that the unsupported platform is reported as "not covered"
     * instead of contributing a green pass that asserted nothing.
     */
    std::cerr << "SKIP: CPU affinity requires Linux or Windows" << std::endl;
    return 77;
#endif
}
