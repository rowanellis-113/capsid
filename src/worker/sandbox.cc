#include "worker/sandbox.h"

#include <errno.h>

#include <cstdio>
#include <cstring>
#include <limits>

#if defined(_WIN32)
#include "common/win32_compat.h"
#else
#include <sys/resource.h>
#endif

#if defined(__linux__)
#include "common/linux_uapi_compat.h"

#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sched.h>
#include <stddef.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <vector>
#endif

namespace workerlet {

namespace {

#if !defined(_WIN32)
bool set_limit(const char* name, int resource, rlim_t current, rlim_t maximum, std::string* error) {
    struct rlimit limit;
    limit.rlim_cur = current;
    limit.rlim_max = maximum;
    if (setrlimit(resource, &limit) == 0) {
        return true;
    }
    if (error) {
        *error = std::string(name) + ": " + std::strerror(errno);
    }
    return false;
}
#endif // !defined(_WIN32)

#if defined(__linux__)

bool fail_errno(const char* operation, std::string* error) {
    if (error) {
        *error = std::string(operation) + ": " + std::strerror(errno);
    }
    return false;
}

bool write_all(int fd, const char* data, size_t size) {
    size_t offset = 0;
    while (offset < size) {
        const ssize_t count = write(fd, data + offset, size - offset);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            return false;
        }
        offset += static_cast<size_t>(count);
    }
    return true;
}

bool write_control_file(const char* path, const std::string& value, bool optional,
                        std::string* error) {
    const int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        if (optional && errno == ENOENT) {
            return true;
        }
        return fail_errno(path, error);
    }
    const bool ok = write_all(fd, value.data(), value.size());
    const int saved_errno = errno;
    close(fd);
    errno = saved_errno;
    return ok ? true : fail_errno(path, error);
}

bool install_namespaces(uint32_t required, uint32_t* features, std::string* error) {
    const uint32_t namespace_mask =
        WORKERLET_SANDBOX_FEATURE_USER_NAMESPACE | WORKERLET_SANDBOX_FEATURE_MOUNT_NAMESPACE |
        WORKERLET_SANDBOX_FEATURE_IPC_NAMESPACE | WORKERLET_SANDBOX_FEATURE_UTS_NAMESPACE;
    if ((required & namespace_mask) == 0) {
        return true;
    }

    const uid_t uid = getuid();
    const gid_t gid = getgid();
    if (unshare(CLONE_NEWUSER) != 0) {
        return fail_errno("unshare(CLONE_NEWUSER)", error);
    }
    if (!write_control_file("/proc/self/setgroups", "deny\n", true, error) ||
        !write_control_file("/proc/self/uid_map", std::string("0 ") + std::to_string(uid) + " 1\n",
                            false, error) ||
        !write_control_file("/proc/self/gid_map", std::string("0 ") + std::to_string(gid) + " 1\n",
                            false, error)) {
        return false;
    }
    if (setresgid(0, 0, 0) != 0 || setresuid(0, 0, 0) != 0) {
        return fail_errno("enter user namespace identity", error);
    }
    *features |= WORKERLET_SANDBOX_FEATURE_USER_NAMESPACE;

    int flags = 0;
    if ((required & WORKERLET_SANDBOX_FEATURE_MOUNT_NAMESPACE) != 0) {
        flags |= CLONE_NEWNS;
    }
    if ((required & WORKERLET_SANDBOX_FEATURE_IPC_NAMESPACE) != 0) {
        flags |= CLONE_NEWIPC;
    }
    if ((required & WORKERLET_SANDBOX_FEATURE_UTS_NAMESPACE) != 0) {
        flags |= CLONE_NEWUTS;
    }
    if (flags != 0 && unshare(flags) != 0) {
        return fail_errno("unshare(additional namespaces)", error);
    }
    if ((flags & CLONE_NEWNS) != 0) {
        if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0) {
            return fail_errno("make mount namespace private", error);
        }
        *features |= WORKERLET_SANDBOX_FEATURE_MOUNT_NAMESPACE;
    }
    if ((flags & CLONE_NEWIPC) != 0) {
        *features |= WORKERLET_SANDBOX_FEATURE_IPC_NAMESPACE;
    }
    if ((flags & CLONE_NEWUTS) != 0) {
        *features |= WORKERLET_SANDBOX_FEATURE_UTS_NAMESPACE;
    }
    return true;
}

bool install_network_namespace(int descriptor, uint32_t required, uint32_t* features,
                               std::string* error) {
    const bool expected = (required & WORKERLET_SANDBOX_FEATURE_NETWORK_NAMESPACE) != 0;
    if (!expected && descriptor < 0) {
        return true;
    }
    if (!expected || descriptor < 0) {
        if (error) {
            *error = "network namespace descriptor/feature mismatch";
        }
        if (descriptor >= 0) {
            close(descriptor);
        }
        return false;
    }
    const int result = setns(descriptor, CLONE_NEWNET);
    const int saved_errno = errno;
    close(descriptor);
    errno = saved_errno;
    if (result != 0) {
        return fail_errno("setns(CLONE_NEWNET)", error);
    }
    *features |= WORKERLET_SANDBOX_FEATURE_NETWORK_NAMESPACE;
    return true;
}

uint64_t landlock_access_for_abi(int abi) {
    uint64_t access =
        LANDLOCK_ACCESS_FS_EXECUTE | LANDLOCK_ACCESS_FS_WRITE_FILE | LANDLOCK_ACCESS_FS_READ_FILE |
        LANDLOCK_ACCESS_FS_READ_DIR | LANDLOCK_ACCESS_FS_REMOVE_DIR |
        LANDLOCK_ACCESS_FS_REMOVE_FILE | LANDLOCK_ACCESS_FS_MAKE_CHAR |
        LANDLOCK_ACCESS_FS_MAKE_DIR | LANDLOCK_ACCESS_FS_MAKE_REG | LANDLOCK_ACCESS_FS_MAKE_SOCK |
        LANDLOCK_ACCESS_FS_MAKE_FIFO | LANDLOCK_ACCESS_FS_MAKE_BLOCK | LANDLOCK_ACCESS_FS_MAKE_SYM;
#ifdef LANDLOCK_ACCESS_FS_REFER
    if (abi >= 2) {
        access |= LANDLOCK_ACCESS_FS_REFER;
    }
#endif
#ifdef LANDLOCK_ACCESS_FS_TRUNCATE
    if (abi >= 3) {
        access |= LANDLOCK_ACCESS_FS_TRUNCATE;
    }
#endif
    return access;
}

bool add_landlock_path(int ruleset_fd, const std::string& path, bool optional,
                       uint64_t allowed_access, std::string* error) {
    int path_fd = open(path.c_str(), O_PATH | O_CLOEXEC | O_NOFOLLOW);
    if (path_fd < 0) {
        if (optional && (errno == ENOENT || errno == ENOTDIR)) {
            return true;
        }
        return fail_errno((std::string("open Landlock path ") + path).c_str(), error);
    }
    struct stat info;
    if (fstat(path_fd, &info) != 0) {
        const int saved_errno = errno;
        close(path_fd);
        errno = saved_errno;
        return fail_errno((std::string("stat Landlock path ") + path).c_str(), error);
    }
    if (S_ISLNK(info.st_mode)) {
        close(path_fd);
        if (!optional) {
            if (error) {
                *error = std::string("Landlock path must not be a symlink: ") + path;
            }
            return false;
        }
        path_fd = open(path.c_str(), O_PATH | O_CLOEXEC);
        if (path_fd < 0 || fstat(path_fd, &info) != 0) {
            const int saved_errno = errno;
            if (path_fd >= 0) {
                close(path_fd);
            }
            errno = saved_errno;
            return fail_errno((std::string("open resolved Landlock path ") + path).c_str(), error);
        }
    }
    struct landlock_path_beneath_attr rule = {};
    rule.parent_fd = path_fd;
    if (allowed_access == 0) {
        allowed_access = LANDLOCK_ACCESS_FS_READ_FILE;
        if (S_ISDIR(info.st_mode)) {
            allowed_access |= LANDLOCK_ACCESS_FS_READ_DIR;
        }
    }
    // Creation, removal and rename rights only apply to directory rules.
    // Never widen an exact file grant to its parent to accommodate sidecars.
    if (S_ISREG(info.st_mode)) {
        uint64_t file_rights = LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_WRITE_FILE |
                               LANDLOCK_ACCESS_FS_EXECUTE;
#ifdef LANDLOCK_ACCESS_FS_TRUNCATE
        file_rights |= LANDLOCK_ACCESS_FS_TRUNCATE;
#endif
        allowed_access &= file_rights;
    }
    rule.allowed_access = allowed_access;
    const int result = static_cast<int>(
        syscall(SYS_landlock_add_rule, ruleset_fd, LANDLOCK_RULE_PATH_BENEATH, &rule, 0));
    const int saved_errno = errno;
    close(path_fd);
    errno = saved_errno;
    return result == 0 ? true
                       : fail_errno((std::string("add Landlock rule ") + path).c_str(), error);
}

bool install_landlock(const std::vector<std::string>& required_paths,
                      const std::vector<std::string>& write_paths, std::string* error) {
#if defined(SYS_landlock_create_ruleset) && defined(SYS_landlock_add_rule) &&                      \
    defined(SYS_landlock_restrict_self)
    const int abi = static_cast<int>(
        syscall(SYS_landlock_create_ruleset, NULL, 0, LANDLOCK_CREATE_RULESET_VERSION));
    if (abi < 1) {
        return fail_errno("query Landlock ABI", error);
    }
    // Binding v1 §4.2: filesystem-write needs the access mask the ABI can
    // express; an older kernel fails the worker startup, never degrades.
    if (!write_paths.empty() && abi < 3) {
        if (error) {
            *error = "kernel Landlock ABI is too old for filesystem-write";
        }
        return false;
    }

    struct landlock_ruleset_attr attr = {};
    attr.handled_access_fs = landlock_access_for_abi(abi);
    const int ruleset_fd =
        static_cast<int>(syscall(SYS_landlock_create_ruleset, &attr, sizeof(attr), 0));
    if (ruleset_fd < 0) {
        return fail_errno("create Landlock ruleset", error);
    }

    static const char* const optional_paths[] = {
        "/etc/resolv.conf",
        "/etc/hosts",
        "/etc/nsswitch.conf",
        "/etc/gai.conf",
        "/etc/localtime",
        "/etc/ssl/certs",
        "/etc/pki/tls/certs/ca-bundle.crt",
        "/etc/ca-certificates/extracted/tls-ca-bundle.pem",
        "/dev/urandom",
        "/dev/random",
    };
    for (size_t i = 0; i < sizeof(optional_paths) / sizeof(optional_paths[0]); ++i) {
        if (!add_landlock_path(ruleset_fd, optional_paths[i], true, 0, error)) {
            close(ruleset_fd);
            return false;
        }
    }

#if defined(WORKERLET_SANITIZER_SANDBOX)
    // Diagnostic builds need process introspection and the system symbolizer.
    if (!add_landlock_path(ruleset_fd, "/proc", true, 0, error) ||
        !add_landlock_path(ruleset_fd, "/proc/self/exe", true, LANDLOCK_ACCESS_FS_READ_FILE,
                           error)) {
        close(ruleset_fd);
        return false;
    }
    static const char* const sanitizer_symbolizer_paths[] = {
        "/usr/bin",
        "/usr/lib",
        "/lib",
        "/lib64",
    };
    for (const char* path : sanitizer_symbolizer_paths) {
        if (!add_landlock_path(ruleset_fd, path, true,
                               LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_EXECUTE, error)) {
            close(ruleset_fd);
            return false;
        }
    }
#endif
    for (size_t i = 0; i < required_paths.size(); ++i) {
        if (!add_landlock_path(ruleset_fd, required_paths[i], false, 0, error)) {
            close(ruleset_fd);
            return false;
        }
    }
    // Binding write paths: Landlock allows the file mutations the profile
    // promises (regular files, dirs, remove) but never devices, FIFOs or
    // sockets (MAKE_CHAR/MAKE_FIFO/MAKE_SOCK are not granted).
    uint64_t write_access = LANDLOCK_ACCESS_FS_WRITE_FILE | LANDLOCK_ACCESS_FS_MAKE_REG |
                            LANDLOCK_ACCESS_FS_REMOVE_FILE | LANDLOCK_ACCESS_FS_MAKE_DIR |
                            LANDLOCK_ACCESS_FS_REMOVE_DIR;
#ifdef LANDLOCK_ACCESS_FS_REFER
    if (abi >= 2) {
        write_access |= LANDLOCK_ACCESS_FS_REFER;
    }
#endif
#ifdef LANDLOCK_ACCESS_FS_TRUNCATE
    if (abi >= 3) {
        write_access |= LANDLOCK_ACCESS_FS_TRUNCATE;
    }
#endif
    for (size_t i = 0; i < write_paths.size(); ++i) {
        if (!add_landlock_path(ruleset_fd, write_paths[i], false, write_access, error)) {
            close(ruleset_fd);
            return false;
        }
    }
    if (syscall(SYS_landlock_restrict_self, ruleset_fd, 0) != 0) {
        const int saved_errno = errno;
        close(ruleset_fd);
        errno = saved_errno;
        return fail_errno("enforce Landlock ruleset", error);
    }
    close(ruleset_fd);
    return true;
#else
    (void)required_paths;
    (void)write_paths;
    if (error) {
        *error = "Landlock syscall numbers are unavailable in Linux headers";
    }
    return false;
#endif
}

void bpf_statement(std::vector<struct sock_filter>* filter, uint16_t code, uint32_t value) {
    struct sock_filter instruction = {};
    instruction.code = code;
    instruction.k = value;
    filter->push_back(instruction);
}

void bpf_jump(std::vector<struct sock_filter>* filter, uint16_t code, uint32_t value,
              uint8_t jump_true, uint8_t jump_false) {
    struct sock_filter instruction = {};
    instruction.code = code;
    instruction.jt = jump_true;
    instruction.jf = jump_false;
    instruction.k = value;
    filter->push_back(instruction);
}

uint32_t seccomp_errno_action() {
    return SECCOMP_RET_ERRNO | (static_cast<uint32_t>(EPERM) & SECCOMP_RET_DATA);
}

void deny_syscall(std::vector<struct sock_filter>* filter, int number) {
    bpf_jump(filter, BPF_JMP | BPF_JEQ | BPF_K, static_cast<uint32_t>(number), 0, 1);
    bpf_statement(filter, BPF_RET | BPF_K, seccomp_errno_action());
}

void allow_syscall(std::vector<struct sock_filter>* filter, int number) {
    bpf_jump(filter, BPF_JMP | BPF_JEQ | BPF_K, static_cast<uint32_t>(number), 0, 1);
    bpf_statement(filter, BPF_RET | BPF_K, SECCOMP_RET_ALLOW);
}

void filter_open_syscall(std::vector<struct sock_filter>* filter, int number,
                         size_t flags_argument) {
    uint32_t forbidden = O_WRONLY | O_RDWR | O_CREAT | O_TRUNC | O_APPEND;
#ifdef O_TMPFILE
    // O_TMPFILE is (__O_TMPFILE | O_DIRECTORY); mask off O_DIRECTORY so
    // read-only opendir() / openat(..., O_RDONLY | O_DIRECTORY) on
    // Landlock-permitted directories works in Release as well as Sanitizer builds.
    forbidden |= (O_TMPFILE & ~O_DIRECTORY);
#endif
    bpf_jump(filter, BPF_JMP | BPF_JEQ | BPF_K, static_cast<uint32_t>(number), 0, 4);
    bpf_statement(filter, BPF_LD | BPF_W | BPF_ABS,
                  static_cast<uint32_t>(offsetof(struct seccomp_data, args) +
                                        flags_argument * sizeof(uint64_t)));
    bpf_jump(filter, BPF_JMP | BPF_JSET | BPF_K, forbidden, 0, 1);
    bpf_statement(filter, BPF_RET | BPF_K, seccomp_errno_action());
    bpf_statement(filter, BPF_RET | BPF_K, SECCOMP_RET_ALLOW);
    bpf_statement(filter, BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
}

void filter_executable_memory(std::vector<struct sock_filter>* filter, int number) {
    bpf_jump(filter, BPF_JMP | BPF_JEQ | BPF_K, static_cast<uint32_t>(number), 0, 4);
    bpf_statement(filter, BPF_LD | BPF_W | BPF_ABS,
                  static_cast<uint32_t>(offsetof(struct seccomp_data, args[2])));
    bpf_jump(filter, BPF_JMP | BPF_JSET | BPF_K, PROT_EXEC, 0, 1);
    bpf_statement(filter, BPF_RET | BPF_K, seccomp_errno_action());
    bpf_statement(filter, BPF_RET | BPF_K, SECCOMP_RET_ALLOW);
    bpf_statement(filter, BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
}

void filter_socket_syscall(std::vector<struct sock_filter>* filter) {
#ifdef __NR_socket
    bpf_jump(filter, BPF_JMP | BPF_JEQ | BPF_K, static_cast<uint32_t>(__NR_socket), 0, 10);
    bpf_statement(filter, BPF_LD | BPF_W | BPF_ABS,
                  static_cast<uint32_t>(offsetof(struct seccomp_data, args[0])));
    bpf_jump(filter, BPF_JMP | BPF_JEQ | BPF_K, AF_INET, 2, 0);
    bpf_jump(filter, BPF_JMP | BPF_JEQ | BPF_K, AF_INET6, 1, 0);
    bpf_statement(filter, BPF_RET | BPF_K, seccomp_errno_action());
    bpf_statement(filter, BPF_LD | BPF_W | BPF_ABS,
                  static_cast<uint32_t>(offsetof(struct seccomp_data, args[1])));
    bpf_statement(filter, BPF_ALU | BPF_AND | BPF_K,
                  static_cast<uint32_t>(~(SOCK_NONBLOCK | SOCK_CLOEXEC)));
    bpf_jump(filter, BPF_JMP | BPF_JEQ | BPF_K, SOCK_STREAM, 1, 0);
    bpf_jump(filter, BPF_JMP | BPF_JEQ | BPF_K, SOCK_DGRAM, 0, 1);
    bpf_statement(filter, BPF_RET | BPF_K, SECCOMP_RET_ALLOW);
    bpf_statement(filter, BPF_RET | BPF_K, seccomp_errno_action());
    bpf_statement(filter, BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
#else
    (void)filter;
#endif
}

void filter_prctl_syscall(std::vector<struct sock_filter>* filter) {
#ifdef __NR_prctl
    bpf_jump(filter, BPF_JMP | BPF_JEQ | BPF_K, static_cast<uint32_t>(__NR_prctl), 0, 4);
    bpf_statement(filter, BPF_LD | BPF_W | BPF_ABS,
                  static_cast<uint32_t>(offsetof(struct seccomp_data, args[0])));
    bpf_jump(filter, BPF_JMP | BPF_JEQ | BPF_K, PR_GET_NO_NEW_PRIVS, 0, 1);
    bpf_statement(filter, BPF_RET | BPF_K, SECCOMP_RET_ALLOW);
    bpf_statement(filter, BPF_RET | BPF_K, seccomp_errno_action());
    bpf_statement(filter, BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
#else
    (void)filter;
#endif
}

void filter_prlimit64_syscall(std::vector<struct sock_filter>* filter) {
#ifdef __NR_prlimit64
    // Only allow read-only queries on the calling process itself:
    //   args[0] == 0 (pid == 0) AND args[2] == 0 (new_limit == NULL).
    // Check both 32-bit halves of each 64-bit argument so non-zero upper bits
    // cannot bypass the filter on 64-bit platforms.
    bpf_jump(filter, BPF_JMP | BPF_JEQ | BPF_K, static_cast<uint32_t>(__NR_prlimit64), 0, 10);
    bpf_statement(filter, BPF_LD | BPF_W | BPF_ABS,
                  static_cast<uint32_t>(offsetof(struct seccomp_data, args[0])));
    bpf_jump(filter, BPF_JMP | BPF_JEQ | BPF_K, 0, 0, 7);
    bpf_statement(filter, BPF_LD | BPF_W | BPF_ABS,
                  static_cast<uint32_t>(offsetof(struct seccomp_data, args[0]) + sizeof(uint32_t)));
    bpf_jump(filter, BPF_JMP | BPF_JEQ | BPF_K, 0, 0, 5);
    bpf_statement(filter, BPF_LD | BPF_W | BPF_ABS,
                  static_cast<uint32_t>(offsetof(struct seccomp_data, args[2])));
    bpf_jump(filter, BPF_JMP | BPF_JEQ | BPF_K, 0, 0, 3);
    bpf_statement(filter, BPF_LD | BPF_W | BPF_ABS,
                  static_cast<uint32_t>(offsetof(struct seccomp_data, args[2]) + sizeof(uint32_t)));
    bpf_jump(filter, BPF_JMP | BPF_JEQ | BPF_K, 0, 0, 1);
    bpf_statement(filter, BPF_RET | BPF_K, SECCOMP_RET_ALLOW);
    bpf_statement(filter, BPF_RET | BPF_K, seccomp_errno_action());
    bpf_statement(filter, BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
#else
    (void)filter;
#endif
}

bool has_binding_profile(const std::vector<std::string>& profiles, const char* name) {
    for (const std::string& profile : profiles) {
        if (profile == name) {
            return true;
        }
    }
    return false;
}

bool install_seccomp(const SandboxConfig& config, std::string* error) {
    const auto& binding_profiles = config.binding_profiles;
    const bool network =
        config.allow_network_client || has_binding_profile(binding_profiles, "network-client");
    const bool allow_fs_write = has_binding_profile(binding_profiles, "filesystem-write");
    const bool allow_fs_watch = has_binding_profile(binding_profiles, "filesystem-watch");
    const bool allow_sqlite = has_binding_profile(binding_profiles, "sqlite");
    std::vector<struct sock_filter> filter;
    bpf_statement(&filter, BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch));
#if defined(__x86_64__)
    bpf_jump(&filter, BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_X86_64, 1, 0);
#elif defined(__aarch64__)
    bpf_jump(&filter, BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_AARCH64, 1, 0);
#else
    if (error) {
        *error = "seccomp policy supports Linux x86_64 and aarch64 only";
    }
    return false;
#endif
    bpf_statement(&filter, BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
    bpf_statement(&filter, BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));

#if defined(WORKERLET_SANITIZER_SANDBOX)
// Diagnostic-only process operations required by sanitizer tracing and symbolization.
#ifdef __NR_clone
    allow_syscall(&filter, __NR_clone);
#endif
#ifdef __NR_clone3
    allow_syscall(&filter, __NR_clone3);
#endif
#ifdef __NR_fork
    allow_syscall(&filter, __NR_fork);
#endif
#ifdef __NR_vfork
    allow_syscall(&filter, __NR_vfork);
#endif
#ifdef __NR_execve
    allow_syscall(&filter, __NR_execve);
#endif
#ifdef __NR_execveat
    allow_syscall(&filter, __NR_execveat);
#endif
#ifdef __NR_ptrace
    allow_syscall(&filter, __NR_ptrace);
#endif
#ifdef __NR_process_vm_readv
    allow_syscall(&filter, __NR_process_vm_readv);
#endif
#ifdef __NR_wait4
    allow_syscall(&filter, __NR_wait4);
#endif
#ifdef __NR_waitid
    allow_syscall(&filter, __NR_waitid);
#endif
#ifdef __NR_kill
    allow_syscall(&filter, __NR_kill);
#endif
#ifdef __NR_tkill
    allow_syscall(&filter, __NR_tkill);
#endif
#ifdef __NR_tgkill
    allow_syscall(&filter, __NR_tgkill);
#endif
#ifdef __NR_prctl
    allow_syscall(&filter, __NR_prctl);
#endif
#ifdef __NR_mmap
    allow_syscall(&filter, __NR_mmap);
#endif
#ifdef __NR_mmap2
    allow_syscall(&filter, __NR_mmap2);
#endif
#ifdef __NR_mprotect
    allow_syscall(&filter, __NR_mprotect);
#endif
#ifdef __NR_pkey_mprotect
    allow_syscall(&filter, __NR_pkey_mprotect);
#endif
#endif

#define WORKERLET_DENY_SYSCALL(name)                                                               \
    do {                                                                                           \
        /* NOLINTNEXTLINE(bugprone-macro-parentheses) */                                           \
        deny_syscall(&filter, __NR_##name);                                                        \
    } while (0)
    if (!network) {
#ifdef __NR_socket
        WORKERLET_DENY_SYSCALL(socket);
#endif
#ifdef __NR_connect
        WORKERLET_DENY_SYSCALL(connect);
#endif
    }
#ifdef __NR_accept
    WORKERLET_DENY_SYSCALL(accept);
#endif
#ifdef __NR_accept4
    WORKERLET_DENY_SYSCALL(accept4);
#endif
#ifdef __NR_bind
    WORKERLET_DENY_SYSCALL(bind);
#endif
#ifdef __NR_listen
    WORKERLET_DENY_SYSCALL(listen);
#endif
#ifdef __NR_clone
    WORKERLET_DENY_SYSCALL(clone);
#endif
#ifdef __NR_clone3
    WORKERLET_DENY_SYSCALL(clone3);
#endif
#ifdef __NR_fork
    WORKERLET_DENY_SYSCALL(fork);
#endif
#ifdef __NR_vfork
    WORKERLET_DENY_SYSCALL(vfork);
#endif
#ifdef __NR_execve
    WORKERLET_DENY_SYSCALL(execve);
#endif
#ifdef __NR_execveat
    WORKERLET_DENY_SYSCALL(execveat);
#endif
#ifdef __NR_ptrace
    WORKERLET_DENY_SYSCALL(ptrace);
#endif
#ifdef __NR_process_vm_readv
    WORKERLET_DENY_SYSCALL(process_vm_readv);
#endif
#ifdef __NR_process_vm_writev
    WORKERLET_DENY_SYSCALL(process_vm_writev);
#endif
#ifdef __NR_kill
    WORKERLET_DENY_SYSCALL(kill);
#endif
#ifdef __NR_tkill
    WORKERLET_DENY_SYSCALL(tkill);
#endif
#ifdef __NR_tgkill
    WORKERLET_DENY_SYSCALL(tgkill);
#endif
#ifdef __NR_bpf
    WORKERLET_DENY_SYSCALL(bpf);
#endif
#ifdef __NR_perf_event_open
    WORKERLET_DENY_SYSCALL(perf_event_open);
#endif
#ifdef __NR_userfaultfd
    WORKERLET_DENY_SYSCALL(userfaultfd);
#endif
#ifdef __NR_mount
    WORKERLET_DENY_SYSCALL(mount);
#endif
#ifdef __NR_umount2
    WORKERLET_DENY_SYSCALL(umount2);
#endif
#ifdef __NR_pivot_root
    WORKERLET_DENY_SYSCALL(pivot_root);
#endif
#ifdef __NR_chroot
    WORKERLET_DENY_SYSCALL(chroot);
#endif
#ifdef __NR_setns
    WORKERLET_DENY_SYSCALL(setns);
#endif
#ifdef __NR_unshare
    WORKERLET_DENY_SYSCALL(unshare);
#endif
#ifdef __NR_keyctl
    WORKERLET_DENY_SYSCALL(keyctl);
#endif
#ifdef __NR_add_key
    WORKERLET_DENY_SYSCALL(add_key);
#endif
#ifdef __NR_request_key
    WORKERLET_DENY_SYSCALL(request_key);
#endif
#ifdef __NR_memfd_create
    WORKERLET_DENY_SYSCALL(memfd_create);
#endif
#ifdef __NR_io_uring_setup
    WORKERLET_DENY_SYSCALL(io_uring_setup);
#endif
#ifdef __NR_io_uring_enter
    WORKERLET_DENY_SYSCALL(io_uring_enter);
#endif
#ifdef __NR_io_uring_register
    WORKERLET_DENY_SYSCALL(io_uring_register);
#endif
    // Binding v1 §4.2: filesystem-write lifts the frozen deny set for the
    // exact mutation syscalls its profile promises. The permanent denies
    // above (exec, clone, ptrace, mount, raw sockets, io_uring, ...) stay.
    if (!allow_fs_write) {
#ifdef __NR_creat
        WORKERLET_DENY_SYSCALL(creat);
#endif
#ifdef __NR_unlink
        WORKERLET_DENY_SYSCALL(unlink);
#endif
#ifdef __NR_unlinkat
        WORKERLET_DENY_SYSCALL(unlinkat);
#endif
#ifdef __NR_rename
        WORKERLET_DENY_SYSCALL(rename);
#endif
#ifdef __NR_renameat
        WORKERLET_DENY_SYSCALL(renameat);
#endif
#ifdef __NR_renameat2
        WORKERLET_DENY_SYSCALL(renameat2);
#endif
#ifdef __NR_mkdir
        WORKERLET_DENY_SYSCALL(mkdir);
#endif
#ifdef __NR_mkdirat
        WORKERLET_DENY_SYSCALL(mkdirat);
#endif
#ifdef __NR_rmdir
        WORKERLET_DENY_SYSCALL(rmdir);
#endif
    }
#undef WORKERLET_DENY_SYSCALL

#ifdef __NR_open
    if (allow_fs_write) {
        allow_syscall(&filter, __NR_open);
    } else {
        filter_open_syscall(&filter, __NR_open, 1);
    }
#endif
#ifdef __NR_openat
    if (allow_fs_write) {
        allow_syscall(&filter, __NR_openat);
    } else {
        filter_open_syscall(&filter, __NR_openat, 2);
    }
#endif
#ifdef __NR_openat2
    /*
     * workerlet's read-only fs surface uses openat2 with
     * RESOLVE_NO_SYMLINKS. Landlock remains the path authority and denies
     * every write even though seccomp cannot inspect the pointed-to
     * open_how structure.
     */
    allow_syscall(&filter, __NR_openat2);
#endif
#ifdef __NR_mmap
    filter_executable_memory(&filter, __NR_mmap);
#endif
#ifdef __NR_mprotect
    filter_executable_memory(&filter, __NR_mprotect);
#endif
    if (network) {
        filter_socket_syscall(&filter);
    }
    filter_prctl_syscall(&filter);

#define WORKERLET_ALLOW_SYSCALL(name)                                                              \
    do {                                                                                           \
        allow_syscall(&filter, __NR_##name);                                                       \
    } while (0)
#ifdef __NR_read
    WORKERLET_ALLOW_SYSCALL(read);
#endif
#ifdef __NR_write
    WORKERLET_ALLOW_SYSCALL(write);
#endif
#ifdef __NR_readv
    WORKERLET_ALLOW_SYSCALL(readv);
#endif
#ifdef __NR_writev
    WORKERLET_ALLOW_SYSCALL(writev);
#endif
#ifdef __NR_pread64
    WORKERLET_ALLOW_SYSCALL(pread64);
#endif
#ifdef __NR_preadv
    WORKERLET_ALLOW_SYSCALL(preadv);
#endif
#ifdef __NR_preadv2
    WORKERLET_ALLOW_SYSCALL(preadv2);
#endif
#ifdef __NR_close
    WORKERLET_ALLOW_SYSCALL(close);
#endif
#ifdef __NR_close_range
    WORKERLET_ALLOW_SYSCALL(close_range);
#endif
#ifdef __NR_lseek
    WORKERLET_ALLOW_SYSCALL(lseek);
#endif
#ifdef __NR_fstat
    WORKERLET_ALLOW_SYSCALL(fstat);
#endif
#ifdef __NR_newfstatat
    WORKERLET_ALLOW_SYSCALL(newfstatat);
#endif
#ifdef __NR_stat
    WORKERLET_ALLOW_SYSCALL(stat);
#endif
#ifdef __NR_lstat
    WORKERLET_ALLOW_SYSCALL(lstat);
#endif
#ifdef __NR_statx
    WORKERLET_ALLOW_SYSCALL(statx);
#endif
#ifdef __NR_access
    WORKERLET_ALLOW_SYSCALL(access);
#endif
#ifdef __NR_faccessat
    WORKERLET_ALLOW_SYSCALL(faccessat);
#endif
#ifdef __NR_faccessat2
    WORKERLET_ALLOW_SYSCALL(faccessat2);
#endif
#ifdef __NR_getdents64
    WORKERLET_ALLOW_SYSCALL(getdents64);
#endif
#ifdef __NR_readlink
    WORKERLET_ALLOW_SYSCALL(readlink);
#endif
#ifdef __NR_readlinkat
    WORKERLET_ALLOW_SYSCALL(readlinkat);
#endif
#ifdef __NR_getcwd
    WORKERLET_ALLOW_SYSCALL(getcwd);
#endif
#ifdef __NR_fcntl
    WORKERLET_ALLOW_SYSCALL(fcntl);
#endif
#ifdef __NR_ioctl
    WORKERLET_ALLOW_SYSCALL(ioctl);
#endif
#ifdef __NR_dup
    WORKERLET_ALLOW_SYSCALL(dup);
#endif
#ifdef __NR_dup2
    WORKERLET_ALLOW_SYSCALL(dup2);
#endif
#ifdef __NR_dup3
    WORKERLET_ALLOW_SYSCALL(dup3);
#endif
#ifdef __NR_pipe
    WORKERLET_ALLOW_SYSCALL(pipe);
#endif
#ifdef __NR_pipe2
    WORKERLET_ALLOW_SYSCALL(pipe2);
#endif
#ifdef __NR_eventfd
    WORKERLET_ALLOW_SYSCALL(eventfd);
#endif
#ifdef __NR_eventfd2
    WORKERLET_ALLOW_SYSCALL(eventfd2);
#endif
#ifdef __NR_poll
    WORKERLET_ALLOW_SYSCALL(poll);
#endif
#ifdef __NR_ppoll
    WORKERLET_ALLOW_SYSCALL(ppoll);
#endif
#ifdef __NR_select
    WORKERLET_ALLOW_SYSCALL(select);
#endif
#ifdef __NR_pselect6
    WORKERLET_ALLOW_SYSCALL(pselect6);
#endif
#ifdef __NR_epoll_create
    WORKERLET_ALLOW_SYSCALL(epoll_create);
#endif
#ifdef __NR_epoll_create1
    WORKERLET_ALLOW_SYSCALL(epoll_create1);
#endif
#ifdef __NR_epoll_ctl
    WORKERLET_ALLOW_SYSCALL(epoll_ctl);
#endif
#ifdef __NR_epoll_wait
    WORKERLET_ALLOW_SYSCALL(epoll_wait);
#endif
#ifdef __NR_epoll_pwait
    WORKERLET_ALLOW_SYSCALL(epoll_pwait);
#endif
#ifdef __NR_epoll_pwait2
    WORKERLET_ALLOW_SYSCALL(epoll_pwait2);
#endif
#ifdef __NR_connect
    if (network) {
        WORKERLET_ALLOW_SYSCALL(connect);
    }
#endif
#ifdef __NR_shutdown
    WORKERLET_ALLOW_SYSCALL(shutdown);
#endif
#ifdef __NR_getsockname
    WORKERLET_ALLOW_SYSCALL(getsockname);
#endif
#ifdef __NR_getpeername
    WORKERLET_ALLOW_SYSCALL(getpeername);
#endif
#ifdef __NR_getsockopt
    WORKERLET_ALLOW_SYSCALL(getsockopt);
#endif
#ifdef __NR_setsockopt
    WORKERLET_ALLOW_SYSCALL(setsockopt);
#endif
#ifdef __NR_sendto
    // Linux send() on the connected Host IPC descriptor uses sendto().
    WORKERLET_ALLOW_SYSCALL(sendto);
#endif
#ifdef __NR_recvfrom
    WORKERLET_ALLOW_SYSCALL(recvfrom);
#endif
#ifdef __NR_sendmsg
    WORKERLET_ALLOW_SYSCALL(sendmsg);
#endif
#ifdef __NR_recvmsg
    WORKERLET_ALLOW_SYSCALL(recvmsg);
#endif
#ifdef __NR_sendmmsg
    WORKERLET_ALLOW_SYSCALL(sendmmsg);
#endif
#ifdef __NR_recvmmsg
    WORKERLET_ALLOW_SYSCALL(recvmmsg);
#endif
#ifdef __NR_brk
    WORKERLET_ALLOW_SYSCALL(brk);
#endif
#ifdef __NR_munmap
    WORKERLET_ALLOW_SYSCALL(munmap);
#endif
#ifdef __NR_mremap
    WORKERLET_ALLOW_SYSCALL(mremap);
#endif
#ifdef __NR_madvise
    WORKERLET_ALLOW_SYSCALL(madvise);
#endif
#ifdef __NR_mincore
    WORKERLET_ALLOW_SYSCALL(mincore);
#endif
#ifdef __NR_futex
    WORKERLET_ALLOW_SYSCALL(futex);
#endif
#ifdef __NR_futex_waitv
    WORKERLET_ALLOW_SYSCALL(futex_waitv);
#endif
#ifdef __NR_sched_yield
    WORKERLET_ALLOW_SYSCALL(sched_yield);
#endif
#ifdef __NR_sched_getaffinity
    WORKERLET_ALLOW_SYSCALL(sched_getaffinity);
#endif
#ifdef __NR_clock_gettime
    WORKERLET_ALLOW_SYSCALL(clock_gettime);
#endif
#ifdef __NR_clock_getres
    WORKERLET_ALLOW_SYSCALL(clock_getres);
#endif
#ifdef __NR_clock_nanosleep
    WORKERLET_ALLOW_SYSCALL(clock_nanosleep);
#endif
#ifdef __NR_nanosleep
    WORKERLET_ALLOW_SYSCALL(nanosleep);
#endif
#ifdef __NR_gettimeofday
    WORKERLET_ALLOW_SYSCALL(gettimeofday);
#endif
#ifdef __NR_time
    WORKERLET_ALLOW_SYSCALL(time);
#endif
#ifdef __NR_getrandom
    WORKERLET_ALLOW_SYSCALL(getrandom);
#endif
#ifdef __NR_uname
    WORKERLET_ALLOW_SYSCALL(uname);
#endif
#ifdef __NR_sysinfo
    WORKERLET_ALLOW_SYSCALL(sysinfo);
#endif
#ifdef __NR_getpid
    WORKERLET_ALLOW_SYSCALL(getpid);
#endif
#ifdef __NR_gettid
    WORKERLET_ALLOW_SYSCALL(gettid);
#endif
#ifdef __NR_getuid
    WORKERLET_ALLOW_SYSCALL(getuid);
#endif
#ifdef __NR_geteuid
    WORKERLET_ALLOW_SYSCALL(geteuid);
#endif
#ifdef __NR_getgid
    WORKERLET_ALLOW_SYSCALL(getgid);
#endif
#ifdef __NR_getegid
    WORKERLET_ALLOW_SYSCALL(getegid);
#endif
#ifdef __NR_getppid
    WORKERLET_ALLOW_SYSCALL(getppid);
#endif
#ifdef __NR_getrlimit
    WORKERLET_ALLOW_SYSCALL(getrlimit);
#endif
#ifdef __NR_prlimit64
    filter_prlimit64_syscall(&filter);
#endif
#ifdef __NR_getrusage
    WORKERLET_ALLOW_SYSCALL(getrusage);
#endif
#ifdef __NR_rt_sigaction
    WORKERLET_ALLOW_SYSCALL(rt_sigaction);
#endif
#ifdef __NR_rt_sigprocmask
    WORKERLET_ALLOW_SYSCALL(rt_sigprocmask);
#endif
#ifdef __NR_rt_sigreturn
    WORKERLET_ALLOW_SYSCALL(rt_sigreturn);
#endif
#ifdef __NR_sigaltstack
    WORKERLET_ALLOW_SYSCALL(sigaltstack);
#endif
#ifdef __NR_restart_syscall
    WORKERLET_ALLOW_SYSCALL(restart_syscall);
#endif
#ifdef __NR_arch_prctl
    WORKERLET_ALLOW_SYSCALL(arch_prctl);
#endif
#ifdef __NR_set_tid_address
    WORKERLET_ALLOW_SYSCALL(set_tid_address);
#endif
#ifdef __NR_set_robust_list
    WORKERLET_ALLOW_SYSCALL(set_robust_list);
#endif
#ifdef __NR_rseq
    WORKERLET_ALLOW_SYSCALL(rseq);
#endif
#ifdef __NR_getcpu
    WORKERLET_ALLOW_SYSCALL(getcpu);
#endif
#ifdef __NR_membarrier
    WORKERLET_ALLOW_SYSCALL(membarrier);
#endif
#ifdef __NR_exit
    WORKERLET_ALLOW_SYSCALL(exit);
#endif
#ifdef __NR_exit_group
    WORKERLET_ALLOW_SYSCALL(exit_group);
#endif
#undef WORKERLET_ALLOW_SYSCALL

#define WORKERLET_PROFILE_ALLOW_SYSCALL(name)                                                      \
    do {                                                                                           \
        allow_syscall(&filter, __NR_##name);                                                       \
    } while (0)
    if (allow_fs_write) {
#ifdef __NR_creat
        WORKERLET_PROFILE_ALLOW_SYSCALL(creat);
#endif
#ifdef __NR_unlink
        WORKERLET_PROFILE_ALLOW_SYSCALL(unlink);
#endif
#ifdef __NR_unlinkat
        WORKERLET_PROFILE_ALLOW_SYSCALL(unlinkat);
#endif
#ifdef __NR_rename
        WORKERLET_PROFILE_ALLOW_SYSCALL(rename);
#endif
#ifdef __NR_renameat
        WORKERLET_PROFILE_ALLOW_SYSCALL(renameat);
#endif
#ifdef __NR_renameat2
        WORKERLET_PROFILE_ALLOW_SYSCALL(renameat2);
#endif
#ifdef __NR_mkdir
        WORKERLET_PROFILE_ALLOW_SYSCALL(mkdir);
#endif
#ifdef __NR_mkdirat
        WORKERLET_PROFILE_ALLOW_SYSCALL(mkdirat);
#endif
#ifdef __NR_rmdir
        WORKERLET_PROFILE_ALLOW_SYSCALL(rmdir);
#endif
#ifdef __NR_fsync
        WORKERLET_PROFILE_ALLOW_SYSCALL(fsync);
#endif
#ifdef __NR_fdatasync
        WORKERLET_PROFILE_ALLOW_SYSCALL(fdatasync);
#endif
#ifdef __NR_truncate
        WORKERLET_PROFILE_ALLOW_SYSCALL(truncate);
#endif
#ifdef __NR_ftruncate
        WORKERLET_PROFILE_ALLOW_SYSCALL(ftruncate);
#endif
    }
    if (allow_fs_watch) {
#ifdef __NR_inotify_init
        WORKERLET_PROFILE_ALLOW_SYSCALL(inotify_init);
#endif
#ifdef __NR_inotify_init1
        WORKERLET_PROFILE_ALLOW_SYSCALL(inotify_init1);
#endif
#ifdef __NR_inotify_add_watch
        WORKERLET_PROFILE_ALLOW_SYSCALL(inotify_add_watch);
#endif
#ifdef __NR_inotify_rm_watch
        WORKERLET_PROFILE_ALLOW_SYSCALL(inotify_rm_watch);
#endif
    }
    if (allow_sqlite) {
#ifdef __NR_pwrite64
        WORKERLET_PROFILE_ALLOW_SYSCALL(pwrite64);
#endif
#ifdef __NR_pwritev
        WORKERLET_PROFILE_ALLOW_SYSCALL(pwritev);
#endif
#ifdef __NR_pwritev2
        WORKERLET_PROFILE_ALLOW_SYSCALL(pwritev2);
#endif
#ifdef __NR_fsync
        WORKERLET_PROFILE_ALLOW_SYSCALL(fsync);
#endif
#ifdef __NR_fdatasync
        WORKERLET_PROFILE_ALLOW_SYSCALL(fdatasync);
#endif
#ifdef __NR_ftruncate
        WORKERLET_PROFILE_ALLOW_SYSCALL(ftruncate);
#endif
#ifdef __NR_flock
        WORKERLET_PROFILE_ALLOW_SYSCALL(flock);
#endif
    }
#undef WORKERLET_PROFILE_ALLOW_SYSCALL

    bpf_statement(&filter, BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);

    struct sock_fprog program;
    program.len = static_cast<unsigned short>(filter.size());
    program.filter = &filter[0];
    if (syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &program) != 0) {
        return fail_errno("install seccomp filter", error);
    }
    return true;
}

#if defined(WORKERLET_SANITIZER_SANDBOX) || defined(__SANITIZE_ADDRESS__) ||                       \
    defined(__SANITIZE_THREAD__)
#define WORKERLET_COMPILE_SANITIZER_ACTIVE 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define WORKERLET_COMPILE_SANITIZER_ACTIVE 1
#endif
#endif

#if !defined(WORKERLET_COMPILE_SANITIZER_ACTIVE)
bool install_compile_seccomp(std::string* error) {
    std::vector<struct sock_filter> filter;
    bpf_statement(&filter, BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch));
#if defined(__x86_64__)
    bpf_jump(&filter, BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_X86_64, 1, 0);
#elif defined(__aarch64__)
    bpf_jump(&filter, BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_AARCH64, 1, 0);
#else
    if (error) {
        *error = "seccomp policy supports Linux x86_64 and aarch64 only";
    }
    return false;
#endif
    bpf_statement(&filter, BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
    bpf_statement(&filter, BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));

#ifdef __NR_mmap
    filter_executable_memory(&filter, __NR_mmap);
#endif
#ifdef __NR_mmap2
    filter_executable_memory(&filter, __NR_mmap2);
#endif
#ifdef __NR_mprotect
    filter_executable_memory(&filter, __NR_mprotect);
#endif
#ifdef __NR_prctl
    filter_prctl_syscall(&filter);
#endif

#define WORKERLET_COMPILE_ALLOW(name)                                                              \
    do {                                                                                           \
        /* NOLINTNEXTLINE(bugprone-macro-parentheses) */                                           \
        allow_syscall(&filter, __NR_##name);                                                       \
    } while (0)

#ifdef __NR_read
    WORKERLET_COMPILE_ALLOW(read);
#endif
#ifdef __NR_write
    WORKERLET_COMPILE_ALLOW(write);
#endif
#ifdef __NR_writev
    WORKERLET_COMPILE_ALLOW(writev);
#endif
#ifdef __NR_close
    WORKERLET_COMPILE_ALLOW(close);
#endif
#ifdef __NR_fstat
    WORKERLET_COMPILE_ALLOW(fstat);
#endif
#ifdef __NR_newfstatat
    WORKERLET_COMPILE_ALLOW(newfstatat);
#endif
#ifdef __NR_statx
    WORKERLET_COMPILE_ALLOW(statx);
#endif
#ifdef __NR_lseek
    WORKERLET_COMPILE_ALLOW(lseek);
#endif
#ifdef __NR_brk
    WORKERLET_COMPILE_ALLOW(brk);
#endif
#ifdef __NR_munmap
    WORKERLET_COMPILE_ALLOW(munmap);
#endif
#ifdef __NR_mremap
    WORKERLET_COMPILE_ALLOW(mremap);
#endif
#ifdef __NR_madvise
    WORKERLET_COMPILE_ALLOW(madvise);
#endif
#ifdef __NR_futex
    WORKERLET_COMPILE_ALLOW(futex);
#endif
#ifdef __NR_clock_gettime
    WORKERLET_COMPILE_ALLOW(clock_gettime);
#endif
#ifdef __NR_gettimeofday
    WORKERLET_COMPILE_ALLOW(gettimeofday);
#endif
#ifdef __NR_getrandom
    WORKERLET_COMPILE_ALLOW(getrandom);
#endif
#ifdef __NR_sched_getaffinity
    WORKERLET_COMPILE_ALLOW(sched_getaffinity);
#endif
#ifdef __NR_rseq
    WORKERLET_COMPILE_ALLOW(rseq);
#endif
#ifdef __NR_sigaltstack
    WORKERLET_COMPILE_ALLOW(sigaltstack);
#endif
#ifdef __NR_rt_sigaction
    WORKERLET_COMPILE_ALLOW(rt_sigaction);
#endif
#ifdef __NR_rt_sigprocmask
    WORKERLET_COMPILE_ALLOW(rt_sigprocmask);
#endif
#ifdef __NR_rt_sigreturn
    WORKERLET_COMPILE_ALLOW(rt_sigreturn);
#endif
#ifdef __NR_getpid
    WORKERLET_COMPILE_ALLOW(getpid);
#endif
#ifdef __NR_gettid
    WORKERLET_COMPILE_ALLOW(gettid);
#endif
#ifdef __NR_tgkill
    WORKERLET_COMPILE_ALLOW(tgkill);
#endif
#ifdef __NR_prlimit64
    filter_prlimit64_syscall(&filter);
#endif
#ifdef __NR_exit
    WORKERLET_COMPILE_ALLOW(exit);
#endif
#ifdef __NR_exit_group
    WORKERLET_COMPILE_ALLOW(exit_group);
#endif
#undef WORKERLET_COMPILE_ALLOW

    // Default EPERM (rather than KILL) avoids brittle SIGSYS crashes on
    // benign libc/musl/sanitizer probes while denying open/socket/clone/execve.
    bpf_statement(&filter, BPF_RET | BPF_K, seccomp_errno_action());

    struct sock_fprog program;
    program.len = static_cast<unsigned short>(filter.size());
    program.filter = &filter[0];
    if (syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &program) != 0) {
        return fail_errno("install compile seccomp filter", error);
    }
    return true;
}
#endif

#endif

} // namespace

bool apply_compile_sandbox(bool strict, std::string* error) {
    static constexpr uint64_t kCompileAddressSpaceBytes = 256ULL * 1024ULL * 1024ULL;
#if defined(_WIN32)
    return win32_apply_compile_sandbox(strict, kCompileAddressSpaceBytes, error);
#else
    if (!set_limit("RLIMIT_CORE", RLIMIT_CORE, 0, 0, error)) {
        return false;
    }
    if (!set_limit("RLIMIT_FSIZE", RLIMIT_FSIZE, 0, 0, error)) {
        return false;
    }
    if (!set_limit("RLIMIT_CPU", RLIMIT_CPU, 10, 10, error)) {
        return false;
    }
    if (!set_limit("RLIMIT_NOFILE", RLIMIT_NOFILE, 16, 16, error)) {
        return false;
    }
#if defined(__linux__) && defined(RLIMIT_AS) && !defined(WORKERLET_COMPILE_SANITIZER_ACTIVE)
    if (!set_limit("RLIMIT_AS", RLIMIT_AS, static_cast<rlim_t>(kCompileAddressSpaceBytes),
                   static_cast<rlim_t>(kCompileAddressSpaceBytes), error)) {
        return false;
    }
#else
    (void)kCompileAddressSpaceBytes;
#endif
#if defined(__linux__) && !defined(WORKERLET_COMPILE_SANITIZER_ACTIVE)
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
        if (strict) {
            return fail_errno("PR_SET_NO_NEW_PRIVS", error);
        }
        return true;
    }
    std::string ll_error;
    if (!install_landlock({}, {}, &ll_error)) {
        if (strict) {
            if (error) {
                *error = ll_error;
            }
            return false;
        }
    }
    std::string sc_error;
    if (!install_compile_seccomp(&sc_error)) {
        if (strict) {
            if (error) {
                *error = sc_error;
            }
            return false;
        }
    }
#elif defined(__APPLE__)
    if (!darwin_apply_compile_sandbox(strict, error)) {
        return false;
    }
#else
    (void)strict;
#endif
    return true;
#endif
}

bool apply_sandbox(const SandboxConfig& config, uint32_t* applied_features, uint32_t* landlock_abi,
                   uint32_t* seccomp_mode, std::string* error) {
    if (landlock_abi) {
        *landlock_abi = 0;
    }
    if (seccomp_mode) {
        *seccomp_mode = 0;
    }
    uint32_t features = config.preinstalled_features;
#if defined(_WIN32)
    if (!win32_apply_worker_sandbox(config, &features, error)) {
        return false;
    }
    if (applied_features) {
        *applied_features = features;
    }
    return true;
#else
    if (!set_limit("RLIMIT_CORE", RLIMIT_CORE, 0, 0, error)) {
        return false;
    }
    if (!set_limit("RLIMIT_NOFILE", RLIMIT_NOFILE,
                   static_cast<rlim_t>(config.file_descriptor_limit),
                   static_cast<rlim_t>(config.file_descriptor_limit), error)) {
        return false;
    }
#if defined(__APPLE__)
    // Darwin ignores RLIMIT_AS for mmap allocations; process_memory_limit is
    // enforced in-worker via task_info(mach_task_self(), TASK_VM_INFO)
    // phys_footprint checks.
#elif defined(RLIMIT_AS)
    if (config.address_space_limit &&
        !set_limit("RLIMIT_AS", RLIMIT_AS, static_cast<rlim_t>(config.address_space_limit),
                   static_cast<rlim_t>(config.address_space_limit), error)) {
        return false;
    }
#endif
    features |= WORKERLET_SANDBOX_FEATURE_RLIMITS;

    if (!config.strict) {
#if defined(__linux__)
        if (config.network_namespace_fd >= 0) {
            close(config.network_namespace_fd);
            if (error) {
                *error = "network namespace requires strict sandbox mode";
            }
            return false;
        }
#endif
        if (applied_features) {
            *applied_features = features;
        }
        return true;
    }

#if defined(__linux__)
    if (!install_network_namespace(config.network_namespace_fd, config.required_features, &features,
                                   error)) {
        return false;
    }
    if (!install_namespaces(config.required_features, &features, error)) {
        return false;
    }
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
        return fail_errno("PR_SET_NO_NEW_PRIVS", error);
    }
    features |= WORKERLET_SANDBOX_FEATURE_NO_NEW_PRIVS;
    // Binding v1 §4.1: wasi runs under the controlled preopen set — the
    // WASM runtime's syscalls sit inside the frozen base allow list and
    // its file access is Landlock-read bounded, so the profile needs no
    // extra kernel surface.
    std::vector<std::string> landlock_read_paths = config.read_only_paths;
    for (const std::string& path : config.binding_read_paths) {
        landlock_read_paths.push_back(path);
    }
    if (!install_landlock(landlock_read_paths, config.binding_write_paths, error)) {
        return false;
    }
    features |= WORKERLET_SANDBOX_FEATURE_LANDLOCK;
    if (landlock_abi) {
#if defined(SYS_landlock_create_ruleset)
        *landlock_abi = query_landlock_abi();
#endif
    }
    if (!install_seccomp(config, error)) {
        return false;
    }
    features |= WORKERLET_SANDBOX_FEATURE_SECCOMP;
    if (seccomp_mode) {
        // The state constant (mode 2), not the SET operation constant.
        *seccomp_mode = kSeccompModeFilter;
    }
    const uint32_t missing = config.required_features & ~features;
    if (missing != 0) {
        if (error) {
            char value[11];
            std::snprintf(value, sizeof(value), "0x%08x", missing);
            *error = std::string("required sandbox features unavailable: ") + value;
        }
        return false;
    }
    if (applied_features) {
        *applied_features = features;
    }
    return true;
#elif defined(__APPLE__)
    if (!darwin_apply_worker_sandbox(config, &features, error)) {
        return false;
    }
    if (applied_features) {
        *applied_features = features;
    }
    return true;
#else
    (void)config;
    if (error) {
        *error = "strict sandbox is unavailable on this platform/build";
    }
    return false;
#endif
#endif // !defined(_WIN32)
}

} // namespace workerlet
