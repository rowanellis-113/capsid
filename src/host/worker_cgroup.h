#ifndef WORKERLET_HOST_WORKER_CGROUP_H
#define WORKERLET_HOST_WORKER_CGROUP_H

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct workerlet_worker;

namespace workerlet::host {

// RAII ownership of a per-worker leaf cgroup directory created by the Host
// beneath isolation.cgroupRoot (Linux only). Destructor removes the leaf
// directory after the worker process has been reaped and cgroup.procs is empty.
struct WorkerCgroupLease {
    std::string path;
    std::string tenant_path;
    std::string cgroup_root;
    std::string tenant_name;
    std::string leaf_name;

    WorkerCgroupLease() = default;
    explicit WorkerCgroupLease(std::string cgroup_path, std::string tenant_group = {},
                               std::string root_dir = {}, std::string tenant_dir_name = {},
                               std::string leaf_dir_name = {})
        : path(std::move(cgroup_path)), tenant_path(std::move(tenant_group)),
          cgroup_root(std::move(root_dir)), tenant_name(std::move(tenant_dir_name)),
          leaf_name(std::move(leaf_dir_name)) {}
    ~WorkerCgroupLease();

    WorkerCgroupLease(const WorkerCgroupLease&) = delete;
    WorkerCgroupLease& operator=(const WorkerCgroupLease&) = delete;
    WorkerCgroupLease(WorkerCgroupLease&& other) noexcept
        : path(std::move(other.path)), tenant_path(std::move(other.tenant_path)),
          cgroup_root(std::move(other.cgroup_root)), tenant_name(std::move(other.tenant_name)),
          leaf_name(std::move(other.leaf_name)) {
        other.path.clear();
        other.tenant_path.clear();
        other.cgroup_root.clear();
        other.tenant_name.clear();
        other.leaf_name.clear();
    }
    WorkerCgroupLease& operator=(WorkerCgroupLease&& other) noexcept {
        if (this != &other) {
            release();
            path = std::move(other.path);
            tenant_path = std::move(other.tenant_path);
            cgroup_root = std::move(other.cgroup_root);
            tenant_name = std::move(other.tenant_name);
            leaf_name = std::move(other.leaf_name);
            other.path.clear();
            other.tenant_path.clear();
            other.cgroup_root.clear();
            other.tenant_name.clear();
            other.leaf_name.clear();
        }
        return *this;
    }

    void release();
};

// A nonzero tenant limit places the worker leaf below the tenant's shared memory.max.
std::shared_ptr<WorkerCgroupLease> create_worker_cgroup(const std::string& cgroup_root,
                                                        std::string* error,
                                                        const std::string& tenant = {},
                                                        std::uint64_t hard_memory_bytes = 0);

// Maps host.json isolation.required feature strings to
// WORKERLET_SANDBOX_FEATURE_* bitflags. Returns false on unrecognized names.
bool parse_isolation_required_features(const std::vector<std::string>& required,
                                       std::uint32_t* features_out, std::string* error);

// Short-lived handoff table bridging spawn_loaded_worker() -> WorkerExecutor
// (adopt/start) or direct destroy paths before executor adoption.
void register_worker_cgroup(workerlet_worker* worker, std::shared_ptr<WorkerCgroupLease> lease);
std::shared_ptr<WorkerCgroupLease> take_worker_cgroup(workerlet_worker* worker);
void release_worker_cgroup(workerlet_worker* worker);

} // namespace workerlet::host

#endif
