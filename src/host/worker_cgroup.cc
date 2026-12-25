#include "host/worker_cgroup.h"

#include "workerlet/runtime.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string_view>
#include <thread>
#include <vector>

#if defined(__linux__)
#include "common/cgroup_io.h"
#include "host/config.h"
#include <fcntl.h>
#include <linux/magic.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>
#endif

namespace workerlet::host {

namespace {

#if defined(__linux__)
// Serialize creation of the first leaf with removal of the last leaf for the same tenant.
std::mutex g_cgroup_tree_mutex;

struct PendingCgroupRemoval {
    std::string cgroup_root;
    std::string tenant_name;
    std::string leaf_name;
};

constexpr std::size_t kMaxPendingCgroupRemovals = 1024;
std::vector<PendingCgroupRemoval> g_pending_cgroup_removals;

bool has_valid_cgroup_root_syntax(std::string_view root) {
    if (root.empty() || root.front() != '/') {
        return false;
    }
    if (root.find('\0') != std::string_view::npos) {
        return false;
    }
    std::size_t pos = 0;
    while (pos < root.size()) {
        while (pos < root.size() && root[pos] == '/') {
            ++pos;
        }
        if (pos >= root.size()) {
            break;
        }
        const std::size_t next = root.find('/', pos);
        const std::string_view segment =
            next == std::string_view::npos ? root.substr(pos) : root.substr(pos, next - pos);
        if (segment == "..") {
            return false;
        }
        if (next == std::string_view::npos) {
            break;
        }
        pos = next + 1;
    }
    return true;
}

bool is_cgroup2_fd(int fd) {
    struct statfs fs{};
    return fd >= 0 && ::fstatfs(fd, &fs) == 0 &&
           static_cast<unsigned long>(fs.f_type) == CGROUP2_SUPER_MAGIC;
}

int open_verified_cgroup2_dir(const std::string& path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    if (!is_cgroup2_fd(fd)) {
        ::close(fd);
        errno = EINVAL;
        return -1;
    }
    return fd;
}

bool configure_tenant_memory(int directory, std::uint64_t bytes) {
    if (!is_cgroup2_fd(directory)) {
        return false;
    }
    const std::string desired = std::to_string(bytes);
    std::string actual;
    if (!cgroup_read_at(directory, "memory.max", &actual)) {
        return false;
    }
    if (!cgroup_value_matches("memory.max", desired, actual)) {
        // An empty group may survive a Host restart. Never change an occupied group's
        // budget while admitting another generation.
        std::string events;
        if (!cgroup_read_at(directory, "cgroup.events", &events) ||
            ("\n" + events + "\n").find("\npopulated 0\n") == std::string::npos ||
            !cgroup_write_at(directory, "memory.max", desired) ||
            !cgroup_read_at(directory, "memory.max", &actual) ||
            !cgroup_value_matches("memory.max", desired, actual)) {
            return false;
        }
    }
    return cgroup_write_at(directory, "cgroup.subtree_control", "+memory");
}

// Attempts dirfd-relative removal of a single worker leaf (and its tenant
// directory if empty). Returns 0 when removed or already gone (ENOENT),
// EBUSY when the leaf still holds a draining task, or another errno on error.
int try_remove_cgroup_leaf_locked(const std::string& root, const std::string& tenant_name,
                                  const std::string& leaf_name) {
    const int root_fd = open_verified_cgroup2_dir(root);
    if (root_fd < 0) {
        return errno == ENOENT ? 0 : errno;
    }
    int result = 0;
    if (!tenant_name.empty()) {
        const int tenant_fd =
            ::openat(root_fd, tenant_name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (tenant_fd < 0) {
            result = errno == ENOENT ? 0 : errno;
        } else {
            if (!is_cgroup2_fd(tenant_fd)) {
                result = EINVAL;
            } else if (::unlinkat(tenant_fd, leaf_name.c_str(), AT_REMOVEDIR) != 0 &&
                       errno != ENOENT) {
                result = errno;
            }
            ::close(tenant_fd);
            if (result == 0) {
                // Remains EBUSY until the tenant's last worker leaf is gone.
                (void)::unlinkat(root_fd, tenant_name.c_str(), AT_REMOVEDIR);
            }
        }
    } else if (::unlinkat(root_fd, leaf_name.c_str(), AT_REMOVEDIR) != 0 && errno != ENOENT) {
        result = errno;
    }
    ::close(root_fd);
    return result;
}

void sweep_pending_cgroup_removals_locked() {
    if (g_pending_cgroup_removals.empty()) {
        return;
    }
    std::vector<PendingCgroupRemoval> remaining;
    remaining.reserve(g_pending_cgroup_removals.size());
    for (PendingCgroupRemoval& entry : g_pending_cgroup_removals) {
        if (try_remove_cgroup_leaf_locked(entry.cgroup_root, entry.tenant_name, entry.leaf_name) ==
            EBUSY) {
            remaining.push_back(std::move(entry));
        }
    }
    g_pending_cgroup_removals = std::move(remaining);
}
#endif

std::mutex g_worker_cgroup_mutex;
std::map<workerlet_worker*, std::shared_ptr<WorkerCgroupLease>> g_worker_cgroups;

} // namespace

WorkerCgroupLease::~WorkerCgroupLease() { release(); }

void WorkerCgroupLease::release() {
#if defined(__linux__)
    if (!path.empty()) {
        std::lock_guard<std::mutex> lock(g_cgroup_tree_mutex);
        sweep_pending_cgroup_removals_locked();
        if (!cgroup_root.empty() && !leaf_name.empty()) {
            int err = try_remove_cgroup_leaf_locked(cgroup_root, tenant_name, leaf_name);
            for (int attempt = 0; err == EBUSY && attempt < 5; ++attempt) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                err = try_remove_cgroup_leaf_locked(cgroup_root, tenant_name, leaf_name);
            }
            if (err == EBUSY) {
                std::fprintf(stderr,
                             "workerlet: warning: worker cgroup '%s' busy during release; "
                             "queued for deferred cleanup\n",
                             path.c_str());
                if (g_pending_cgroup_removals.size() < kMaxPendingCgroupRemovals) {
                    g_pending_cgroup_removals.push_back(
                        PendingCgroupRemoval{cgroup_root, tenant_name, leaf_name});
                }
            }
        } else {
            ::rmdir(path.c_str());
            if (!tenant_path.empty()) {
                ::rmdir(tenant_path.c_str());
            }
        }
    }
#endif
    path.clear();
    tenant_path.clear();
    cgroup_root.clear();
    tenant_name.clear();
    leaf_name.clear();
}

std::shared_ptr<WorkerCgroupLease> create_worker_cgroup(const std::string& cgroup_root,
                                                        std::string* error,
                                                        const std::string& tenant,
                                                        std::uint64_t hard_memory_bytes) {
#if !defined(__linux__)
    (void)cgroup_root;
    (void)tenant;
    (void)hard_memory_bytes;
    if (error != nullptr) {
        *error = "cgroup v2 isolation requires Linux";
    }
    return nullptr;
#else
    if (!has_valid_cgroup_root_syntax(cgroup_root)) {
        if (error != nullptr) {
            *error = "invalid isolation.cgroupRoot path";
        }
        return nullptr;
    }
    std::string base = cgroup_root;
    while (base.size() > 1 && base.back() == '/') {
        base.pop_back();
    }
    std::lock_guard<std::mutex> lock(g_cgroup_tree_mutex);
    sweep_pending_cgroup_removals_locked();

    const int root_fd = open_verified_cgroup2_dir(base);
    if (root_fd < 0) {
        if (error != nullptr) {
            *error = "isolation.cgroupRoot must be a real cgroup v2 directory";
        }
        return nullptr;
    }

    int parent_fd = root_fd;
    std::string parent_path = base;
    std::string tenant_path;
    std::string tenant_name;
    bool created_tenant = false;
    if (hard_memory_bytes != 0) {
        if (!valid_tenant_id(tenant)) {
            ::close(root_fd);
            if (error)
                *error = "invalid cgroup tenant id";
            return nullptr;
        }
        tenant_name = "tenant-" + tenant;
        tenant_path = base + "/" + tenant_name;
        created_tenant = ::mkdirat(root_fd, tenant_name.c_str(), 0755) == 0;
        if (!created_tenant && errno != EEXIST) {
            ::close(root_fd);
            if (error)
                *error = "cannot create tenant cgroup";
            return nullptr;
        }
        const int tenant_fd =
            ::openat(root_fd, tenant_name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        const bool configured =
            tenant_fd >= 0 && configure_tenant_memory(tenant_fd, hard_memory_bytes);
        if (!configured) {
            if (tenant_fd >= 0) {
                ::close(tenant_fd);
            }
            if (created_tenant) {
                (void)::unlinkat(root_fd, tenant_name.c_str(), AT_REMOVEDIR);
            }
            ::close(root_fd);
            if (error)
                *error = "cannot enforce tenant hardMemory in delegated cgroup";
            return nullptr;
        }
        parent_fd = tenant_fd;
        parent_path = tenant_path;
    }

    static std::atomic<std::uint64_t> counter{0};
    const std::uint64_t seq = counter.fetch_add(1, std::memory_order_relaxed);
    const std::string leaf_name =
        "worker-" + std::to_string(::getpid()) + "-" + std::to_string(seq);
    if (::mkdirat(parent_fd, leaf_name.c_str(), 0755) != 0) {
        const int saved_errno = errno;
        if (parent_fd != root_fd) {
            ::close(parent_fd);
        }
        if (!tenant_name.empty()) {
            (void)::unlinkat(root_fd, tenant_name.c_str(), AT_REMOVEDIR);
        }
        ::close(root_fd);
        if (error != nullptr) {
            *error = std::string("cannot create worker leaf cgroup: ") + std::strerror(saved_errno);
        }
        return nullptr;
    }
    if (parent_fd != root_fd) {
        ::close(parent_fd);
    }
    ::close(root_fd);
    std::string leaf = parent_path + "/" + leaf_name;
    return std::make_shared<WorkerCgroupLease>(std::move(leaf), std::move(tenant_path),
                                               std::move(base), std::move(tenant_name),
                                               std::move(leaf_name));
#endif
}

bool parse_isolation_required_features(const std::vector<std::string>& required,
                                       std::uint32_t* features_out, std::string* error) {
    std::uint32_t mask = 0;
    for (const std::string& entry : required) {
        if (entry == "strict" || entry == "strict-base" || entry == "strict_base") {
            mask |= WORKERLET_SANDBOX_FEATURE_STRICT_BASE;
        } else if (entry == "rlimits") {
            mask |= WORKERLET_SANDBOX_FEATURE_RLIMITS;
        } else if (entry == "no_new_privs" || entry == "no-new-privs") {
            mask |= WORKERLET_SANDBOX_FEATURE_NO_NEW_PRIVS;
        } else if (entry == "seccomp") {
            mask |= WORKERLET_SANDBOX_FEATURE_SECCOMP;
        } else if (entry == "landlock") {
            mask |= WORKERLET_SANDBOX_FEATURE_LANDLOCK;
        } else if (entry == "user_namespace" || entry == "user-ns" || entry == "userns") {
            mask |= WORKERLET_SANDBOX_FEATURE_USER_NAMESPACE;
        } else if (entry == "mount_namespace" || entry == "mount-ns" || entry == "mountns") {
            mask |= WORKERLET_SANDBOX_FEATURE_MOUNT_NAMESPACE;
        } else if (entry == "ipc_namespace" || entry == "ipc-ns" || entry == "ipcns") {
            mask |= WORKERLET_SANDBOX_FEATURE_IPC_NAMESPACE;
        } else if (entry == "uts_namespace" || entry == "uts-ns" || entry == "utsns") {
            mask |= WORKERLET_SANDBOX_FEATURE_UTS_NAMESPACE;
        } else if (entry == "cgroup-v2" || entry == "cgroup_v2" || entry == "cgroup") {
            mask |= WORKERLET_SANDBOX_FEATURE_CGROUP_V2;
        } else if (entry == "network_namespace" || entry == "net-ns" || entry == "netns") {
            mask |= WORKERLET_SANDBOX_FEATURE_NETWORK_NAMESPACE;
        } else if (entry == "pid" || entry == "pid_namespace" || entry == "pid-ns") {
            // PID isolation is always applied when supported by strict spawn.
            continue;
        } else {
            if (error != nullptr) {
                *error = "unsupported isolation.required feature: " + entry;
            }
            return false;
        }
    }
    if (features_out != nullptr) {
        *features_out = mask;
    }
    return true;
}

void register_worker_cgroup(workerlet_worker* worker, std::shared_ptr<WorkerCgroupLease> lease) {
    if (worker == nullptr || !lease) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_worker_cgroup_mutex);
    g_worker_cgroups[worker] = std::move(lease);
}

std::shared_ptr<WorkerCgroupLease> take_worker_cgroup(workerlet_worker* worker) {
    if (worker == nullptr) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(g_worker_cgroup_mutex);
    const auto it = g_worker_cgroups.find(worker);
    if (it == g_worker_cgroups.end()) {
        return nullptr;
    }
    std::shared_ptr<WorkerCgroupLease> lease = std::move(it->second);
    g_worker_cgroups.erase(it);
    return lease;
}

void release_worker_cgroup(workerlet_worker* worker) { (void)take_worker_cgroup(worker); }

} // namespace workerlet::host
