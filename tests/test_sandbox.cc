#include "worker/sandbox.h"
#include "workerlet/runtime.h"

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

#if defined(__linux__) || defined(__APPLE__)
#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <netdb.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#if defined(__linux__)
#include <linux/openat2.h>
#include <sys/inotify.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#endif

#if defined(_WIN32)
#include "common/sandbox_win32_token.h"
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#endif

// macOS does not define SOCK_CLOEXEC; these IPC pairs do not cross exec
// on the test paths, so a plain socket type is the portable fallback.
#ifndef SOCK_CLOEXEC
#define SOCK_CLOEXEC 0
#endif

#if defined(__SANITIZE_THREAD__)
#define WORKERLET_TEST_TSAN_BUILD 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define WORKERLET_TEST_TSAN_BUILD 1
#endif
#endif
#if !defined(WORKERLET_TEST_TSAN_BUILD)
#define WORKERLET_TEST_TSAN_BUILD 0
#endif

namespace {

void fail(const std::string& message) {
    std::cerr << "FAIL: " << message << std::endl;
    std::exit(1);
}

void require(bool condition, const char* message) {
    if (!condition) {
        fail(message);
    }
}

#if defined(_WIN32)
void check_write_directory_label(const wchar_t* label, bool expected) {
    wchar_t temp[MAX_PATH] = {};
    const DWORD count = GetTempPathW(MAX_PATH, temp);
    require(count > 0 && count < MAX_PATH, "get temp path for write label");
    std::wstring path =
        std::wstring(temp) + L"workerlet-\u76ee\u5f55-" + std::to_wstring(GetCurrentProcessId());
    require(CreateDirectoryW(path.c_str(), NULL) != 0, "create Unicode write directory");
    PSECURITY_DESCRIPTOR sd = NULL;
    require(ConvertStringSecurityDescriptorToSecurityDescriptorW(label, SDDL_REVISION_1, &sd,
                                                                 NULL) != 0,
            "parse write label");
    BOOL present = FALSE, defaulted = FALSE;
    PACL sacl = NULL;
    require(GetSecurityDescriptorSacl(sd, &present, &sacl, &defaulted) && present && sacl,
            "read write label");
    const DWORD rc = SetNamedSecurityInfoW(&path[0], SE_FILE_OBJECT, LABEL_SECURITY_INFORMATION,
                                           NULL, NULL, NULL, sacl);
    LocalFree(sd);
    require(rc == ERROR_SUCCESS, "set write label");
    const int size = WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1, NULL, 0, NULL, NULL);
    require(size > 0, "size UTF-8 write directory");
    std::string utf8(static_cast<size_t>(size), '\0');
    require(WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1, &utf8[0], size, NULL, NULL) == size,
            "encode UTF-8 write directory");
    utf8.pop_back();
    std::string error;
    const bool dir_ok = workerlet::win32_sandbox::target_allows_low_integrity_write(utf8, &error);
    const bool file_ok =
        workerlet::win32_sandbox::target_allows_low_integrity_write(utf8 + "/new-file", &error);
    require(RemoveDirectoryW(path.c_str()) != 0, "remove Unicode write directory");
    require(dir_ok == expected && !file_ok,
            "write grants require an existing target with its own effective mandatory label");
}
#endif

#if defined(__linux__)

// The diagnostic profile needs process creation for sanitizer tracing. Verify
// that allowance explicitly; the production profile must still deny fork.
bool fork_matches_profile() {
    errno = 0;
    const pid_t child = fork();
    if (child == 0) {
        _exit(0);
    }
#if defined(WORKERLET_SANITIZER_SANDBOX)
    if (child < 0) {
        return false;
    }
    int status = 0;
    return waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
#else
    if (child > 0) {
        waitpid(child, NULL, 0);
    }
    return child < 0 && errno == EPERM;
#endif
}

bool executable_memory_matches_profile(bool succeeded, int failure_errno) {
#if defined(WORKERLET_SANITIZER_SANDBOX)
    (void)failure_errno;
    return succeeded;
#else
    return !succeeded && failure_errno == EPERM;
#endif
}

int verify_permanent_denies(int base, bool network = false) {
    if (!fork_matches_profile()) {
        return base + 1;
    }

    errno = 0;
    const int unix_socket = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (unix_socket >= 0 || errno != EPERM) {
        if (unix_socket >= 0) {
            close(unix_socket);
        }
        return base + 2;
    }

    errno = 0;
    const int raw_socket = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    if (raw_socket >= 0 || errno != EPERM) {
        if (raw_socket >= 0) {
            close(raw_socket);
        }
        return base + 3;
    }

    errno = 0;
    const int network_socket = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (!network) {
        if (network_socket >= 0 || errno != EPERM) {
            if (network_socket >= 0)
                close(network_socket);
            return base + 4;
        }
    } else {
        if (network_socket < 0) {
            return base + 4;
        }
        struct sockaddr_in local = {};
        local.sin_family = AF_INET;
        local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        local.sin_port = 0;
        errno = 0;
        if (bind(network_socket, reinterpret_cast<const struct sockaddr*>(&local), sizeof(local)) ==
                0 ||
            errno != EPERM) {
            close(network_socket);
            return base + 5;
        }
        close(network_socket);
    }
    errno = 0;
    void* const executable = reinterpret_cast<void*>(
        syscall(SYS_mmap, NULL, 4096, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    const bool executable_matches =
        executable_memory_matches_profile(executable != MAP_FAILED, errno);
    if (executable != MAP_FAILED) {
        munmap(executable, 4096);
    }
    if (!executable_matches) {
        return base + 6;
    }
    return 0;
}

int apply_binding_profile(const std::vector<std::string>& profiles,
                          const std::vector<std::string>& read_paths,
                          const std::vector<std::string>& write_paths) {
    const uint32_t available_abi = workerlet::query_landlock_abi();
    if (available_abi == 0 || (!write_paths.empty() && available_abi < 3)) {
        std::cerr << "required Landlock ABI is unavailable" << std::endl;
        return 77;
    }
    workerlet::SandboxConfig config;
    config.address_space_limit = 0;
    config.file_descriptor_limit = 64;
    config.strict = true;
    config.required_features = WORKERLET_SANDBOX_FEATURE_STRICT_BASE;
    config.preinstalled_features = 0;
    config.binding_profiles = profiles;
    config.binding_read_paths = read_paths;
    config.binding_write_paths = write_paths;

    uint32_t features = 0;
    uint32_t landlock_abi = 0;
    uint32_t seccomp_mode = 0;
    std::string error;
    if (!workerlet::apply_sandbox(config, &features, &landlock_abi, &seccomp_mode, &error)) {
        std::cerr << "binding sandbox setup failed: " << error << std::endl;
        return 1;
    }
    if ((features & WORKERLET_SANDBOX_FEATURE_STRICT_BASE) !=
            WORKERLET_SANDBOX_FEATURE_STRICT_BASE ||
        landlock_abi == 0 || seccomp_mode != workerlet::kSeccompModeFilter) {
        return 76;
    }
    return 0;
}

int run_linux_probe(const std::string& allowed_path, const std::string& denied_path,
                    const std::string& allowed_dir) {
    workerlet::SandboxConfig config;
    config.address_space_limit = 0;
    config.file_descriptor_limit = 64;
    config.strict = true;
    config.required_features = WORKERLET_SANDBOX_FEATURE_STRICT_BASE;
    config.preinstalled_features = 0;
    config.allow_network_client = true;
    config.read_only_paths.push_back(allowed_path);
    config.read_only_paths.push_back(allowed_dir);

    uint32_t features = 0;
    std::string error;
    if (!workerlet::apply_sandbox(config, &features, NULL, NULL, &error)) {
        std::cerr << "sandbox setup failed: " << error << std::endl;
        return 10;
    }
    if ((features & WORKERLET_SANDBOX_FEATURE_STRICT_BASE) !=
        WORKERLET_SANDBOX_FEATURE_STRICT_BASE) {
        return 11;
    }
    if (prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) != 1) {
        return 12;
    }

    const int allowed = open(allowed_path.c_str(), O_RDONLY | O_CLOEXEC);
    if (allowed < 0) {
        return 13;
    }
    close(allowed);

    errno = 0;
    const int denied = open(denied_path.c_str(), O_RDONLY | O_CLOEXEC);
    if (denied >= 0 || (errno != EACCES && errno != EPERM)) {
        if (denied >= 0) {
            close(denied);
        }
        return 14;
    }

    errno = 0;
    const int writable = open(allowed_path.c_str(), O_WRONLY | O_APPEND | O_CLOEXEC);
    if (writable >= 0 || (errno != EACCES && errno != EPERM)) {
        if (writable >= 0) {
            close(writable);
        }
        return 15;
    }

#ifdef SYS_openat2
    struct open_how write_how = {};
    write_how.flags = O_WRONLY | O_APPEND | O_CLOEXEC;
    errno = 0;
    const int openat2_writable = static_cast<int>(
        syscall(SYS_openat2, AT_FDCWD, allowed_path.c_str(), &write_how, sizeof(write_how)));
    if (openat2_writable >= 0 || (errno != EACCES && errno != EPERM)) {
        if (openat2_writable >= 0) {
            close(openat2_writable);
        }
        return 20;
    }
#endif

    if (!fork_matches_profile()) {
        return 16;
    }

    errno = 0;
    const int unix_socket = socket(AF_UNIX, SOCK_STREAM, 0);
    if (unix_socket >= 0 || errno != EPERM) {
        if (unix_socket >= 0) {
            close(unix_socket);
        }
        return 17;
    }

    const int network_socket = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (network_socket < 0) {
        return 18;
    }

    errno = 0;
    const int raw_socket = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    if (raw_socket >= 0 || errno != EPERM) {
        if (raw_socket >= 0) {
            close(raw_socket);
        }
        close(network_socket);
        return 19;
    }

    struct sockaddr_in address = {};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    errno = 0;
    const int bind_result =
        bind(network_socket, reinterpret_cast<const struct sockaddr*>(&address), sizeof(address));
    if (bind_result == 0 || errno != EPERM) {
        close(network_socket);
        return 20;
    }

    errno = 0;
    if (listen(network_socket, 1) == 0 || errno != EPERM) {
        close(network_socket);
        return 21;
    }

    errno = 0;
    if (accept(network_socket, NULL, NULL) >= 0 || errno != EPERM) {
        close(network_socket);
        return 22;
    }
    close(network_socket);

    errno = 0;
    void* const executable = reinterpret_cast<void*>(
        syscall(SYS_mmap, NULL, 4096, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    const int executable_errno = errno;
    const bool executable_matches =
        executable_memory_matches_profile(executable != MAP_FAILED, executable_errno);
    if (executable != MAP_FAILED) {
        munmap(executable, 4096);
    }
    if (!executable_matches) {
        return 23;
    }

    void* const writable_mapping =
        mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (writable_mapping == MAP_FAILED) {
        return 24;
    }
    errno = 0;
    const long protected_result =
        syscall(SYS_mprotect, writable_mapping, 4096, PROT_READ | PROT_EXEC);
    const int protected_errno = errno;
    munmap(writable_mapping, 4096);
    if (!executable_memory_matches_profile(protected_result == 0, protected_errno)) {
        return 25;
    }

    // Regression (D3-P2-5): O_TMPFILE includes O_DIRECTORY on Linux; seccomp must
    // mask off O_DIRECTORY so read-only opendir() on a Landlock-permitted
    // directory succeeds in Release as well as Sanitizer builds while O_TMPFILE
    // remains rejected.
    DIR* const dir_handle = opendir(allowed_dir.c_str());
    if (dir_handle == NULL) {
        return 26;
    }
    closedir(dir_handle);

#ifdef O_TMPFILE
    errno = 0;
    const int tmpfile_rw =
        openat(AT_FDCWD, allowed_dir.c_str(), O_RDWR | O_TMPFILE | O_CLOEXEC, 0600);
    if (tmpfile_rw >= 0 || errno != EPERM) {
        if (tmpfile_rw >= 0) {
            close(tmpfile_rw);
        }
        return 27;
    }
    errno = 0;
    const int tmpfile_ro =
        openat(AT_FDCWD, allowed_dir.c_str(), O_RDONLY | O_TMPFILE | O_CLOEXEC, 0600);
    if (tmpfile_ro >= 0 || errno != EPERM) {
        if (tmpfile_ro >= 0) {
            close(tmpfile_ro);
        }
        return 28;
    }
#endif

#ifdef SYS_prlimit64
    // Regression (D3-P1-4): prlimit64 only permits read-only self queries
    // (pid == 0 && new_limit == NULL); mutations or non-zero pid targets must fail
    // closed with EPERM. Use a plain 64-bit kernel ABI struct so Alpine musl 1.2.5+
    // (which removed glibc LFS64 struct rlimit64) compiles cleanly.
    struct KernelRlimit64 {
        uint64_t rlim_cur;
        uint64_t rlim_max;
    };
    KernelRlimit64 old_limit = {};
    if (syscall(SYS_prlimit64, 0L, RLIMIT_NOFILE, static_cast<void*>(nullptr), &old_limit) != 0) {
        return 29;
    }
    KernelRlimit64 lowered_limit = {0, 0};
    errno = 0;
    if (syscall(SYS_prlimit64, 0L, RLIMIT_NOFILE, &lowered_limit, static_cast<void*>(nullptr)) ==
            0 ||
        errno != EPERM) {
        return 30;
    }
    errno = 0;
    if (syscall(SYS_prlimit64, static_cast<long>(getpid()), RLIMIT_NOFILE,
                static_cast<void*>(nullptr), &old_limit) == 0 ||
        errno != EPERM) {
        return 31;
    }
    errno = 0;
    if (syscall(SYS_prlimit64, 1L, RLIMIT_NOFILE, &lowered_limit, static_cast<void*>(nullptr)) ==
            0 ||
        errno != EPERM) {
        return 32;
    }
    if (sizeof(long) >= 8) {
        errno = 0;
        if (syscall(SYS_prlimit64, static_cast<long>(0x100000000ULL), RLIMIT_NOFILE,
                    static_cast<void*>(nullptr), &old_limit) == 0 ||
            errno != EPERM) {
            return 33;
        }
        errno = 0;
        if (syscall(SYS_prlimit64, 0L, RLIMIT_NOFILE,
                    reinterpret_cast<void*>(static_cast<uintptr_t>(0x100000000ULL)),
                    &old_limit) == 0 ||
            errno != EPERM) {
            return 34;
        }
    }
#endif

    return 0;
}

int run_linux_namespace_probe() {
    const uint32_t namespace_features =
        WORKERLET_SANDBOX_FEATURE_USER_NAMESPACE | WORKERLET_SANDBOX_FEATURE_MOUNT_NAMESPACE |
        WORKERLET_SANDBOX_FEATURE_IPC_NAMESPACE | WORKERLET_SANDBOX_FEATURE_UTS_NAMESPACE;
    workerlet::SandboxConfig config;
    config.address_space_limit = 0;
    config.file_descriptor_limit = 64;
    config.strict = true;
    config.required_features = WORKERLET_SANDBOX_FEATURE_STRICT_BASE | namespace_features;
    config.preinstalled_features = 0;

    uint32_t features = 0;
    std::string error;
    if (!workerlet::apply_sandbox(config, &features, NULL, NULL, &error)) {
        std::cerr << "namespace sandbox unavailable: " << error << std::endl;
        return 77;
    }
    return (features & namespace_features) == namespace_features ? 0 : 20;
}

// Binding v1 §7.9: profile conformance probes. Each probe runs in a fresh
// forked child with the binding profiles under test; the parent holds the
// listener and the authorized directory.
int run_binding_write_probe(const std::string& authorized_dir) {
    const int setup = apply_binding_profile({"filesystem-write"}, {}, {authorized_dir});
    if (setup != 0) {
        return setup;
    }
    // Write inside the authorized directory succeeds.
    const std::string inside = authorized_dir + "/binding-probe.txt";
    const int fd = open(inside.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        return 31;
    }
    if (write(fd, "ok", 2) != 2) {
        close(fd);
        return 32;
    }
    close(fd);
    if (unlink(inside.c_str()) != 0) {
        return 33;
    }
    const std::string first = authorized_dir + "/rename-first.txt";
    const std::string second = authorized_dir + "/rename-second.txt";
    const int rename_fd = open(first.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (rename_fd < 0) {
        return 36;
    }
    close(rename_fd);
    if (rename(first.c_str(), second.c_str()) != 0 || unlink(second.c_str()) != 0) {
        return 37;
    }
    const std::string directory = authorized_dir + "/binding-probe-dir";
    if (mkdir(directory.c_str(), 0700) != 0 || rmdir(directory.c_str()) != 0) {
        return 38;
    }
    // Writing outside the authorized directory fails (Landlock).
    errno = 0;
    const int escape_fd =
        open("/tmp/workerlet-binding-escape-probe", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    const int escape_errno = errno;
    if (escape_fd >= 0) {
        close(escape_fd);
        unlink("/tmp/workerlet-binding-escape-probe");
        return 34;
    }
    if (escape_errno != EACCES && escape_errno != EPERM) {
        return 35;
    }
    return verify_permanent_denies(40);
}

int run_binding_read_probe(const std::string& authorized_path, const std::string& denied_path) {
    const int setup = apply_binding_profile({"filesystem-read"}, {authorized_path}, {});
    if (setup != 0) {
        return setup;
    }
    const int allowed = open(authorized_path.c_str(), O_RDONLY | O_CLOEXEC);
    if (allowed < 0) {
        return 50;
    }
    char byte = 0;
    const ssize_t count = read(allowed, &byte, 1);
    close(allowed);
    if (count != 1) {
        return 51;
    }
    errno = 0;
    const int denied = open(denied_path.c_str(), O_RDONLY | O_CLOEXEC);
    if (denied >= 0 || (errno != EACCES && errno != EPERM)) {
        if (denied >= 0) {
            close(denied);
        }
        return 52;
    }
    return verify_permanent_denies(52);
}

int run_binding_watch_probe(const std::string& authorized_path) {
    const int setup =
        apply_binding_profile({"filesystem-read", "filesystem-watch"}, {authorized_path}, {});
    if (setup != 0) {
        return setup;
    }
    const int watcher = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (watcher < 0) {
        return 60;
    }
    const int watch = inotify_add_watch(watcher, authorized_path.c_str(), IN_MODIFY | IN_ATTRIB);
    if (watch < 0) {
        close(watcher);
        return 61;
    }
    if (inotify_rm_watch(watcher, watch) != 0) {
        close(watcher);
        return 62;
    }
    close(watcher);
    return verify_permanent_denies(62);
}

int run_binding_sqlite_probe(const std::string& authorized_dir, const std::string& authorized_path,
                             const std::string& denied_path) {
    const int setup = apply_binding_profile({"filesystem-read", "filesystem-write", "sqlite"},
                                            {authorized_dir}, {authorized_dir});
    if (setup != 0) {
        return setup;
    }
    const int database = open(authorized_path.c_str(), O_RDWR | O_CLOEXEC);
    if (database < 0) {
        return 70;
    }
    if (pwrite(database, "sqlite", 6, 0) != 6 || fsync(database) != 0 ||
        ftruncate(database, 6) != 0 || flock(database, LOCK_EX) != 0 ||
        flock(database, LOCK_UN) != 0) {
        close(database);
        return 71;
    }
    close(database);
    errno = 0;
    const int denied = open(denied_path.c_str(), O_RDWR | O_CLOEXEC);
    if (denied >= 0 || (errno != EACCES && errno != EPERM)) {
        if (denied >= 0) {
            close(denied);
        }
        return 72;
    }
    return verify_permanent_denies(72);
}

int run_binding_network_probe(int listener_fd) {
    const int setup = apply_binding_profile({"network-client"}, {}, {});
    if (setup != 0) {
        return setup;
    }
    // A client connect to the parent's listener succeeds.
    struct sockaddr_in address = {};
    address.sin_family = AF_INET;
    address.sin_port = htons(0);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    // Learn the parent listener port via the inherited fd? The parent
    // binds port 0 and passes the port number via the probe's argv in the
    // fork wrapper — simpler: the probe reconnects to the port recorded in
    // the environment-free global below.
    (void)listener_fd;
    extern int binding_probe_listener_port;
    address.sin_port = htons(static_cast<uint16_t>(binding_probe_listener_port));
    const int client = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (client < 0) {
        return 40;
    }
    if (connect(client, reinterpret_cast<struct sockaddr*>(&address), sizeof(address)) != 0) {
        close(client);
        return 41;
    }
    close(client);
    // Server syscalls stay permanently denied even with network-client.
    return verify_permanent_denies(80, true);
}

int run_binding_wasi_probe(const std::string& authorized_path) {
    const int setup = apply_binding_profile({"filesystem-read", "wasi"}, {authorized_path}, {});
    if (setup != 0) {
        return setup;
    }
    // The full tjs:wasi module executes a wasm fd_close workload in
    // test_worker_zero_binding. At the kernel profile boundary, exercise
    // the controlled-preopen primitive itself: an authorized descriptor
    // can be opened and read with pread.
    const int preopen = open(authorized_path.c_str(), O_RDONLY | O_CLOEXEC);
    if (preopen < 0) {
        return 90;
    }
    char byte = 0;
    const ssize_t count = pread(preopen, &byte, 1, 0);
    close(preopen);
    if (count != 1) {
        return 91;
    }
    return verify_permanent_denies(91);
}

int run_binding_union_probe(const std::string& authorized_dir, const std::string& authorized_path,
                            const std::string& denied_path) {
    const int setup =
        apply_binding_profile({"filesystem-read", "filesystem-write", "filesystem-watch",
                               "network-client", "sqlite", "wasi"},
                              {authorized_dir}, {authorized_dir});
    if (setup != 0) {
        return setup;
    }

    const int database = open(authorized_path.c_str(), O_RDWR | O_CLOEXEC);
    if (database < 0 || pwrite(database, "union", 5, 0) != 5 || fsync(database) != 0 ||
        flock(database, LOCK_EX) != 0 || flock(database, LOCK_UN) != 0) {
        if (database >= 0) {
            close(database);
        }
        return 100;
    }
    close(database);

    const int watcher = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (watcher < 0) {
        return 101;
    }
    const int watch = inotify_add_watch(watcher, authorized_path.c_str(), IN_MODIFY);
    if (watch < 0 || inotify_rm_watch(watcher, watch) != 0) {
        close(watcher);
        return 102;
    }
    close(watcher);

    errno = 0;
    const int denied = open(denied_path.c_str(), O_RDWR | O_CLOEXEC);
    if (denied >= 0 || (errno != EACCES && errno != EPERM)) {
        if (denied >= 0) {
            close(denied);
        }
        return 103;
    }
    return verify_permanent_denies(103, true);
}

int binding_probe_listener_port = 0;

#endif

} // namespace

int main(int argc, char** argv) {
#if defined(__linux__)
#if defined(WORKERLET_SANITIZER_SANDBOX)
    std::cout << "Sandbox probe profile: sanitizer (not production)" << std::endl;
#else
    std::cout << "Sandbox probe profile: production" << std::endl;
#endif
    if (argc == 2 && std::string(argv[1]) == "--binding-setup-error") {
        if (workerlet::query_landlock_abi() == 0) {
            std::cerr << "Landlock is unavailable for the setup-error control" << std::endl;
            return 77;
        }
        char directory[] = "/tmp/workerlet-binding-setup-error-XXXXXX";
        require(mkdtemp(directory) != NULL, "setup-error directory created");
        const std::string missing = std::string(directory) + "/absent";
        const int result = apply_binding_profile({"filesystem-read"}, {missing}, {});
        rmdir(directory);
        require(result == 1, "missing fixture must fail setup, never pass or skip");
        return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--namespaces") {
#if WORKERLET_TEST_TSAN_BUILD
        // This CTest command already owns a dedicated process. TSan
        // restarts a background thread after fork, making the child
        // ineligible for unshare(CLONE_NEWUSER). Execute the same real
        // namespace/profile/feature-mask probe before that extra fork.
        return run_linux_namespace_probe();
#else
        const pid_t pid = fork();
        require(pid >= 0, "namespace sandbox probe forked");
        if (pid == 0) {
            _exit(run_linux_namespace_probe());
        }
        int status = 0;
        require(waitpid(pid, &status, 0) == pid, "namespace sandbox probe reaped");
        if (WIFEXITED(status)) {
            return WEXITSTATUS(status);
        }
        fail("namespace sandbox probe terminated by signal");
#endif
    }
    if (argc == 3 && std::string(argv[1]) == "--binding-write") {
        const pid_t pid = fork();
        require(pid >= 0, "binding write probe forked");
        if (pid == 0) {
            _exit(run_binding_write_probe(argv[2]));
        }
        int status = 0;
        require(waitpid(pid, &status, 0) == pid, "binding write probe reaped");
        return WIFEXITED(status) ? WEXITSTATUS(status) : 60;
    }
    if (argc == 4 && std::string(argv[1]) == "--binding-read") {
        const pid_t pid = fork();
        require(pid >= 0, "binding read probe forked");
        if (pid == 0) {
            _exit(run_binding_read_probe(argv[2], argv[3]));
        }
        int status = 0;
        require(waitpid(pid, &status, 0) == pid, "binding read probe reaped");
        return WIFEXITED(status) ? WEXITSTATUS(status) : 63;
    }
    if (argc == 3 && std::string(argv[1]) == "--binding-watch") {
        const pid_t pid = fork();
        require(pid >= 0, "binding watch probe forked");
        if (pid == 0) {
            _exit(run_binding_watch_probe(argv[2]));
        }
        int status = 0;
        require(waitpid(pid, &status, 0) == pid, "binding watch probe reaped");
        return WIFEXITED(status) ? WEXITSTATUS(status) : 64;
    }
    if (argc == 5 && std::string(argv[1]) == "--binding-sqlite") {
        // An existing database file is a valid exact write grant. Exercise
        // both it and the directory grant without granting any sibling access.
        for (int index : {2, 3}) {
            const pid_t pid = fork();
            require(pid >= 0, "binding sqlite probe forked");
            if (pid == 0) {
                _exit(run_binding_sqlite_probe(argv[index], argv[3], argv[4]));
            }
            int status = 0;
            require(waitpid(pid, &status, 0) == pid, "binding sqlite probe reaped");
            if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
                return WIFEXITED(status) ? WEXITSTATUS(status) : 65;
            }
        }
        return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--binding-network") {
        // Parent holds a listener; the child connects to it.
        const int listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        require(listener >= 0, "binding listener created");
        struct sockaddr_in address = {};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(0);
        require(bind(listener, reinterpret_cast<struct sockaddr*>(&address), sizeof(address)) == 0,
                "binding listener bound");
        socklen_t length = sizeof(address);
        require(getsockname(listener, reinterpret_cast<struct sockaddr*>(&address), &length) == 0,
                "binding listener named");
        require(listen(listener, 4) == 0, "binding listener listening");
        binding_probe_listener_port = ntohs(address.sin_port);
        const pid_t pid = fork();
        require(pid >= 0, "binding network probe forked");
        if (pid == 0) {
            close(listener);
            _exit(run_binding_network_probe(-1));
        }
        int status = 0;
        require(waitpid(pid, &status, 0) == pid, "binding network probe reaped");
        close(listener);
        return WIFEXITED(status) ? WEXITSTATUS(status) : 61;
    }
    if (argc == 3 && std::string(argv[1]) == "--binding-wasi") {
        const pid_t pid = fork();
        require(pid >= 0, "binding wasi probe forked");
        if (pid == 0) {
            _exit(run_binding_wasi_probe(argv[2]));
        }
        int status = 0;
        require(waitpid(pid, &status, 0) == pid, "binding wasi probe reaped");
        return WIFEXITED(status) ? WEXITSTATUS(status) : 62;
    }
    if (argc == 5 && std::string(argv[1]) == "--binding-union") {
        const pid_t pid = fork();
        require(pid >= 0, "binding union probe forked");
        if (pid == 0) {
            _exit(run_binding_union_probe(argv[2], argv[3], argv[4]));
        }
        int status = 0;
        require(waitpid(pid, &status, 0) == pid, "binding union probe reaped");
        return WIFEXITED(status) ? WEXITSTATUS(status) : 66;
    }
    if (argc != 1) {
        fail("unknown sandbox test option");
    }
    char allowed_template[] = "/tmp/workerlet-sandbox-allowed-XXXXXX";
    char denied_template[] = "/tmp/workerlet-sandbox-denied-XXXXXX";
    char allowed_dir_template[] = "/tmp/workerlet-sandbox-dir-XXXXXX";
    const int allowed = mkstemp(allowed_template);
    const int denied = mkstemp(denied_template);
    require(allowed >= 0 && denied >= 0, "temporary probe files created");
    require(mkdtemp(allowed_dir_template) != NULL, "temporary probe directory created");
    require(write(allowed, "allowed", 7) == 7, "allowed probe initialized");
    require(write(denied, "denied", 6) == 6, "denied probe initialized");
    close(allowed);
    close(denied);

    const pid_t pid = fork();
    require(pid >= 0, "sandbox probe forked");
    if (pid == 0) {
        _exit(run_linux_probe(allowed_template, denied_template, allowed_dir_template));
    }
    int status = 0;
    require(waitpid(pid, &status, 0) == pid, "sandbox probe reaped");
    unlink(allowed_template);
    unlink(denied_template);
    rmdir(allowed_dir_template);
    if (!WIFEXITED(status)) {
        fail(std::string("sandbox probe terminated by signal ") + std::to_string(WTERMSIG(status)));
    }
    if (WEXITSTATUS(status) != 0) {
        fail(std::string("sandbox probe failed with code ") + std::to_string(WEXITSTATUS(status)));
    }
#elif defined(__APPLE__)
    if (argc == 2 && std::string(argv[1]) == "--namespaces") {
        return 77;
    }
    if (argc == 2 && std::string(argv[1]) == "--binding-network") {
        return 77;
    }
    if (argc == 3 && std::string(argv[1]) == "--binding-wasi") {
        return 77;
    }
    if (argc == 3 && std::string(argv[1]) == "--binding-write") {
        return 77;
    }
    if (argc == 4 && std::string(argv[1]) == "--binding-read") {
        return 77;
    }
    if (argc == 3 && std::string(argv[1]) == "--binding-watch") {
        return 77;
    }
    if (argc == 5 && std::string(argv[1]) == "--binding-sqlite") {
        return 77;
    }
    if (argc == 5 && std::string(argv[1]) == "--binding-union") {
        return 77;
    }
    if (argc != 1) {
        fail("unknown sandbox test option");
    }

    require(workerlet::darwin_phys_footprint_bytes() > 0,
            "darwin_phys_footprint_bytes must report positive footprint");

    char allowed_file[] = "/tmp/workerlet-darwin-ro-XXXXXX";
    const int afd = mkstemp(allowed_file);
    require(afd >= 0, "create allowed ro file");
    require(write(afd, "ok\n", 3) == 3, "write allowed ro file");
    close(afd);

    char denied_file[] = "/tmp/workerlet-darwin-deny-XXXXXX";
    const int dfd = mkstemp(denied_file);
    require(dfd >= 0, "create denied file");
    require(write(dfd, "no\n", 3) == 3, "write denied file");
    close(dfd);

    char sqlite_file[] = "/tmp/workerlet-darwin-db-XXXXXX";
    const int dbfd = mkstemp(sqlite_file);
    require(dbfd >= 0, "create exact SQLite file");
    close(dbfd);

    char rw_dir[] = "/tmp/workerlet-darwin-rwdir-XXXXXX";
    require(mkdtemp(rw_dir) != NULL, "create rw dir");

    // Loopback TCP listener for outbound allow vs deny checks.
    const int listener = socket(AF_INET, SOCK_STREAM, 0);
    require(listener >= 0, "create loopback listener");
    struct sockaddr_in laddr = {};
    laddr.sin_family = AF_INET;
    laddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    laddr.sin_port = 0;
    require(bind(listener, reinterpret_cast<struct sockaddr*>(&laddr), sizeof(laddr)) == 0,
            "bind loopback listener");
    require(listen(listener, 4) == 0, "listen loopback listener");
    socklen_t llen = sizeof(laddr);
    require(getsockname(listener, reinterpret_cast<struct sockaddr*>(&laddr), &llen) == 0,
            "getsockname loopback listener");
    const uint16_t listen_port = ntohs(laddr.sin_port);

    // 1. Serving strict sandbox (zero network, RO file, RW dir):
    {
        int sv[2] = {-1, -1};
        require(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair");
        const pid_t pid = fork();
        require(pid >= 0, "fork darwin serving probe");
        if (pid == 0) {
            close(sv[0]);
            close(listener);
            workerlet::SandboxConfig cfg;
            cfg.strict = true;
            cfg.allow_network_client = false;
            cfg.file_descriptor_limit = 64;
            cfg.required_features = WORKERLET_SANDBOX_FEATURE_DARWIN_STRICT_BASE;
            cfg.read_only_paths.push_back(allowed_file);
            cfg.binding_write_paths.push_back(rw_dir);
            cfg.binding_profiles.push_back("sqlite");
            cfg.binding_write_paths.push_back(sqlite_file);
            uint32_t features = 0, ll_abi = 99, sc_mode = 99;
            std::string err;
            if (!workerlet::apply_sandbox(cfg, &features, &ll_abi, &sc_mode, &err)) {
                std::cerr << "darwin apply_sandbox failed: " << err << std::endl;
                _exit(10);
            }
            if ((features & WORKERLET_SANDBOX_FEATURE_DARWIN_STRICT_BASE) !=
                    WORKERLET_SANDBOX_FEATURE_DARWIN_STRICT_BASE ||
                ll_abi != 0 || sc_mode != 0) {
                _exit(11);
            }
            // Inherited AF_UNIX socketpair still works without network-outbound.
            const char ping = 'P';
            if (write(sv[1], &ping, 1) != 1) {
                _exit(12);
            }
            // Authorized RO file succeeds.
            const int ro = open(allowed_file, O_RDONLY);
            if (ro < 0) {
                _exit(13);
            }
            close(ro);
            // Unauthorized file read fails.
            if (open(denied_file, O_RDONLY) >= 0) {
                _exit(14);
            }
            if (open("/etc/passwd", O_RDONLY) >= 0) {
                _exit(15);
            }
            const int exact = open(sqlite_file, O_RDWR);
            if (exact < 0) {
                _exit(31);
            }
            close(exact);
            for (const char* suffix : {"-wal", "-shm", "-journal"}) {
                const std::string sibling = std::string(sqlite_file) + suffix;
                if (open(sibling.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600) >= 0) {
                    unlink(sibling.c_str());
                    _exit(32);
                }
            }
            // Authorized RW dir write succeeds.
            const std::string good_write = std::string(rw_dir) + "/ok.txt";
            const int gw = open(good_write.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
            if (gw < 0) {
                _exit(16);
            }
            close(gw);
            unlink(good_write.c_str());
            // Unauthorized write outside RW dir fails.
            const int bw =
                open("/tmp/workerlet-darwin-escape.tmp", O_WRONLY | O_CREAT | O_TRUNC, 0600);
            if (bw >= 0) {
                close(bw);
                unlink("/tmp/workerlet-darwin-escape.tmp");
                _exit(17);
            }
            // fork() denied.
            const pid_t sub = fork();
            if (sub == 0) {
                _exit(0);
            }
            if (sub > 0) {
                _exit(18);
            }
            // Dynamic code generation (MAP_JIT on all Darwin; RWX also on arm64) denied.
            void* jit = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
                             MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
            if (jit != MAP_FAILED) {
                munmap(jit, 4096);
                _exit(19);
            }
#if defined(__aarch64__)
            void* rwx =
                mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON, -1, 0);
            if (rwx != MAP_FAILED) {
                munmap(rwx, 4096);
                _exit(19);
            }
#endif
            // Outbound TCP connect denied when !allow_network_client.
            const int cs = socket(AF_INET, SOCK_STREAM, 0);
            if (cs >= 0) {
                struct sockaddr_in dst = {};
                dst.sin_family = AF_INET;
                dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                dst.sin_port = htons(listen_port);
                const int crc = connect(cs, reinterpret_cast<struct sockaddr*>(&dst), sizeof(dst));
                close(cs);
                if (crc == 0) {
                    _exit(20);
                }
            }
            // Inbound bind denied.
            const int bs = socket(AF_INET, SOCK_STREAM, 0);
            if (bs >= 0) {
                struct sockaddr_in ba = {};
                ba.sin_family = AF_INET;
                ba.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                ba.sin_port = 0;
                const int brc = bind(bs, reinterpret_cast<struct sockaddr*>(&ba), sizeof(ba));
                close(bs);
                if (brc == 0) {
                    _exit(21);
                }
            }
            _exit(0);
        }
        close(sv[1]);
        char pong = 0;
        require(read(sv[0], &pong, 1) == 1 && pong == 'P', "darwin inherited socketpair echo");
        close(sv[0]);
        int st = 0;
        require(waitpid(pid, &st, 0) == pid, "waitpid darwin serving probe");
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
            fail(std::string("darwin serving strict sandbox probe failed: exited=") +
                 std::to_string(WIFEXITED(st) ? 1 : 0) +
                 " code=" + std::to_string(WIFEXITED(st) ? WEXITSTATUS(st) : WTERMSIG(st)));
        }
    }

    // 2. Serving strict sandbox with allow_network_client == true:
    {
        const pid_t pid = fork();
        require(pid >= 0, "fork darwin net probe");
        if (pid == 0) {
            close(listener);
            workerlet::SandboxConfig cfg;
            cfg.strict = true;
            cfg.allow_network_client = true;
            cfg.file_descriptor_limit = 64;
            cfg.required_features = WORKERLET_SANDBOX_FEATURE_DARWIN_STRICT_BASE;
            uint32_t features = 0;
            std::string err;
            if (!workerlet::apply_sandbox(cfg, &features, NULL, NULL, &err)) {
                std::cerr << "darwin net apply_sandbox failed: " << err << std::endl;
                _exit(30);
            }
            struct addrinfo hints = {};
            hints.ai_family = AF_INET;
            hints.ai_socktype = SOCK_STREAM;
            struct addrinfo* res = NULL;
            if (getaddrinfo("localhost", NULL, &hints, &res) != 0 || res == NULL) {
                _exit(31);
            }
            freeaddrinfo(res);
            const int cs = socket(AF_INET, SOCK_STREAM, 0);
            if (cs < 0) {
                _exit(32);
            }
            struct sockaddr_in dst = {};
            dst.sin_family = AF_INET;
            dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            dst.sin_port = htons(listen_port);
            if (connect(cs, reinterpret_cast<struct sockaddr*>(&dst), sizeof(dst)) != 0) {
                close(cs);
                _exit(33);
            }
            close(cs);
            // Inbound bind STILL denied even when allow_network_client == true.
            const int bs = socket(AF_INET, SOCK_STREAM, 0);
            if (bs >= 0) {
                struct sockaddr_in ba = {};
                ba.sin_family = AF_INET;
                ba.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                ba.sin_port = 0;
                const int brc = bind(bs, reinterpret_cast<struct sockaddr*>(&ba), sizeof(ba));
                close(bs);
                if (brc == 0) {
                    _exit(34);
                }
            }
            _exit(0);
        }
        int st = 0;
        require(waitpid(pid, &st, 0) == pid, "waitpid darwin net probe");
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
            fail(std::string("darwin allow_network_client probe failed: exited=") +
                 std::to_string(WIFEXITED(st) ? 1 : 0) +
                 " code=" + std::to_string(WIFEXITED(st) ? WEXITSTATUS(st) : WTERMSIG(st)));
        }
    }

    // 3. Pure-compute compile sandbox (apply_compile_sandbox(true)):
    {
        const pid_t pid = fork();
        require(pid >= 0, "fork darwin compile probe");
        if (pid == 0) {
            close(listener);
            std::string err;
            if (!workerlet::apply_compile_sandbox(true, &err)) {
                std::cerr << "darwin apply_compile_sandbox failed: " << err << std::endl;
                _exit(40);
            }
            if (open("/dev/urandom", O_RDONLY) >= 0) {
                _exit(41);
            }
            if (open(allowed_file, O_RDONLY) >= 0) {
                _exit(42);
            }
            const pid_t sub = fork();
            if (sub == 0)
                _exit(0);
            if (sub > 0)
                _exit(43);
            _exit(0);
        }
        int st = 0;
        require(waitpid(pid, &st, 0) == pid, "waitpid darwin compile probe");
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
            fail(std::string("darwin compile strict sandbox probe failed: exited=") +
                 std::to_string(WIFEXITED(st) ? 1 : 0) +
                 " code=" + std::to_string(WIFEXITED(st) ? WEXITSTATUS(st) : WTERMSIG(st)));
        }
    }

    close(listener);
    unlink(allowed_file);
    unlink(denied_file);
    unlink(sqlite_file);
    rmdir(rw_dir);
#elif defined(_WIN32)
    if (argc == 2 && std::string(argv[1]) == "--namespaces") {
        return 77;
    }
    if (argc == 2 && std::string(argv[1]) == "--binding-network") {
        return 77;
    }
    if (argc == 3 && std::string(argv[1]) == "--binding-wasi") {
        return 77;
    }
    if (argc == 3 && std::string(argv[1]) == "--binding-write") {
        return 77;
    }
    if (argc == 4 && std::string(argv[1]) == "--binding-read") {
        return 77;
    }
    if (argc == 3 && std::string(argv[1]) == "--binding-watch") {
        return 77;
    }
    if (argc == 5 && std::string(argv[1]) == "--binding-sqlite") {
        return 77;
    }
    if (argc == 5 && std::string(argv[1]) == "--binding-union") {
        return 77;
    }
    if (argc == 2 && std::string(argv[1]) == "--win32-child-unrestricted") {
        workerlet::SandboxConfig cfg;
        cfg.strict = true;
        cfg.address_space_limit = 256ULL * 1024ULL * 1024ULL;
        cfg.file_descriptor_limit = 64;
        cfg.required_features = WORKERLET_SANDBOX_FEATURE_WINDOWS_STRICT_BASE;
        uint32_t features = 0, ll_abi = 0, sc_mode = 0;
        std::string err;
        const bool ok = workerlet::apply_sandbox(cfg, &features, &ll_abi, &sc_mode, &err);
#if !defined(WORKERLET_ASAN_BUILD) && !defined(WORKERLET_SANITIZER_SANDBOX)
        if (ok) {
            std::cerr << "win32 unrestricted child unexpectedly passed strict apply_sandbox"
                      << std::endl;
            return 20;
        }
        if ((features & WORKERLET_SANDBOX_FEATURE_RESTRICTED_TOKEN) != 0) {
            std::cerr << "win32 unrestricted child falsely reported RESTRICTED_TOKEN" << std::endl;
            return 21;
        }
#else
        (void)ok;
#endif
        return 0;
    }
    if (argc == 3 && std::string(argv[1]) == "--win32-child") {
        const std::string secret_path = argv[2];
        workerlet::SandboxConfig cfg;
        cfg.strict = true;
        cfg.address_space_limit = 256ULL * 1024ULL * 1024ULL;
        cfg.file_descriptor_limit = 64;
        cfg.required_features = WORKERLET_SANDBOX_FEATURE_WINDOWS_STRICT_BASE;
        uint32_t features = 0, ll_abi = 99, sc_mode = 99;
        std::string err;
        if (!workerlet::apply_sandbox(cfg, &features, &ll_abi, &sc_mode, &err)) {
            std::cerr << "win32 apply_sandbox failed: " << err << std::endl;
            return 10;
        }
        if ((features & WORKERLET_SANDBOX_FEATURE_WINDOWS_STRICT_BASE) !=
                WORKERLET_SANDBOX_FEATURE_WINDOWS_STRICT_BASE ||
            ll_abi != 0 || sc_mode != 0) {
            return 11;
        }
        // Verify token is restricted with 0 privileges and <= Low IL.
        bool restricted = false;
        DWORD rid = 0xFFFFFFFFu, privs = 0xFFFFFFFFu;
        if (!workerlet::win32_sandbox::query_current_token_state(&restricted, &rid, &privs, &err) ||
            !restricted || rid > SECURITY_MANDATORY_LOW_RID || privs != 0) {
            return 12;
        }
        // Verify %USERPROFILE% secret read fails with ERROR_ACCESS_DENIED (5).
        HANDLE hr = CreateFileA(secret_path.c_str(), GENERIC_READ, FILE_SHARE_READ, NULL,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (hr != INVALID_HANDLE_VALUE) {
            CloseHandle(hr);
            return 13;
        }
        if (GetLastError() != ERROR_ACCESS_DENIED) {
            return 14;
        }
        // Verify disk write fails with ERROR_ACCESS_DENIED (5).
        const std::string write_probe = secret_path + ".write";
        HANDLE hw = CreateFileA(write_probe.c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL, NULL);
        if (hw != INVALID_HANDLE_VALUE) {
            CloseHandle(hw);
            DeleteFileA(write_probe.c_str());
            return 15;
        }
        if (GetLastError() != ERROR_ACCESS_DENIED) {
            return 16;
        }
#if !defined(WORKERLET_ASAN_BUILD) && !defined(WORKERLET_SANITIZER_SANDBOX)
        // Verify RWX dynamic code fails with ERROR_DYNAMIC_CODE_BLOCKED (1655).
        void* rwx = VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
        if (rwx != NULL) {
            VirtualFree(rwx, 0, MEM_RELEASE);
            return 17;
        }
        if (GetLastError() != ERROR_DYNAMIC_CODE_BLOCKED) {
            return 18;
        }
#endif
        // Verify child process creation fails (ERROR_CHILD_PROCESS_BLOCKED=367 or
        // ERROR_NOT_ENOUGH_QUOTA=1816).
        STARTUPINFOA csi;
        std::memset(&csi, 0, sizeof(csi));
        csi.cb = sizeof(csi);
        PROCESS_INFORMATION cpi;
        std::memset(&cpi, 0, sizeof(cpi));
        char child_cmd[] = "cmd.exe /c exit 0";
        if (CreateProcessA(NULL, child_cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &csi,
                           &cpi)) {
            TerminateProcess(cpi.hProcess, 1);
            CloseHandle(cpi.hThread);
            CloseHandle(cpi.hProcess);
            return 19;
        }
        return 0;
    }
    if (argc != 1) {
        fail("unknown sandbox test option");
    }
    check_write_directory_label(L"S:(ML;OICI;NW;;;LW)", true);
    check_write_directory_label(L"S:(ML;OICIIO;NW;;;LW)", false);
    char up[MAX_PATH] = {};
    require(GetEnvironmentVariableA("USERPROFILE", up, MAX_PATH) > 0, "USERPROFILE env");
    const std::string secret_path = std::string(up) + "\\workerlet_test_sandbox_secret.txt";
    {
        HANDLE f = CreateFileA(secret_path.c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL, NULL);
        require(f != INVALID_HANDLE_VALUE, "create secret fixture");
        DWORD w = 0;
        require(WriteFile(f, "secret", 6, &w, NULL) && w == 6, "write secret fixture");
        CloseHandle(f);
    }
    char self_exe[MAX_PATH] = {};
    require(GetModuleFileNameA(NULL, self_exe, MAX_PATH) > 0, "GetModuleFileNameA");
    workerlet::win32_sandbox::StrictTokenOptions tok_opts;
    HANDLE primary = NULL;
    HANDLE outer_job = NULL;
    std::string win_err;
    require(workerlet::win32_sandbox::create_strict_primary_token(tok_opts, &primary, &win_err),
            "create_strict_primary_token");
    require(workerlet::win32_sandbox::create_strict_job_object(256ULL * 1024ULL * 1024ULL, true,
                                                               &outer_job, &win_err),
            "create_strict_job_object");
    SECURITY_ATTRIBUTES psa = {};
    psa.nLength = sizeof(psa);
    psa.bInheritHandle = TRUE;
    HANDLE err_rd = NULL, err_wr = NULL;
    require(CreatePipe(&err_rd, &err_wr, &psa, 0) != FALSE, "CreatePipe");
    SetHandleInformation(err_rd, HANDLE_FLAG_INHERIT, 0);
    std::string cmd = std::string("\"") + self_exe + "\" --win32-child \"" + secret_path + "\"";
    STARTUPINFOA si;
    std::memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = INVALID_HANDLE_VALUE;
    si.hStdOutput = err_wr;
    si.hStdError = err_wr;
    PROCESS_INFORMATION pi;
    std::memset(&pi, 0, sizeof(pi));
    const BOOL ok = CreateProcessAsUserA(primary, self_exe, &cmd[0], NULL, NULL, TRUE,
                                         DETACHED_PROCESS | CREATE_SUSPENDED, NULL, NULL, &si, &pi);
    CloseHandle(primary);
    CloseHandle(err_wr);
    require(ok != FALSE, "CreateProcessAsUserA win32 sandbox probe");
    require(AssignProcessToJobObject(outer_job, pi.hProcess) != FALSE, "AssignProcessToJobObject");
    require(ResumeThread(pi.hThread) != static_cast<DWORD>(-1), "ResumeThread");
    CloseHandle(pi.hThread);
    require(WaitForSingleObject(pi.hProcess, 10000) == WAIT_OBJECT_0, "wait win32 probe");
    std::string child_err;
    char ebuf[512];
    DWORD er = 0;
    while (ReadFile(err_rd, ebuf, sizeof(ebuf), &er, NULL) && er > 0) {
        child_err.append(ebuf, er);
    }
    CloseHandle(err_rd);
    DWORD ec = 999;
    require(GetExitCodeProcess(pi.hProcess, &ec) != FALSE, "GetExitCodeProcess");
    CloseHandle(pi.hProcess);
    CloseHandle(outer_job);
    // Verify path_requires_current_user_read() uses real kernel DACL probe
    // instead of lexical USERPROFILE prefix matching (even with USERPROFILE unset).
    {
        require(workerlet::win32_sandbox::path_requires_current_user_read(secret_path),
                "path_requires_current_user_read must detect USERPROFILE file");
        const std::string saved_up(up);
        require(SetEnvironmentVariableA("USERPROFILE", NULL) != FALSE, "unset USERPROFILE");
        const bool secret_without_env =
            workerlet::win32_sandbox::path_requires_current_user_read(secret_path);
        const bool sys_without_env = workerlet::win32_sandbox::path_requires_current_user_read(
            "C:/Windows/System32/kernel32.dll");
        const bool missing_without_env = workerlet::win32_sandbox::path_requires_current_user_read(
            "C:/workerlet_definitely_nonexistent_probe_file_12345.txt");
        (void)SetEnvironmentVariableA("USERPROFILE", saved_up.c_str());
        require(secret_without_env,
                "path_requires_current_user_read must still detect user-owned path when "
                "USERPROFILE is unset");
        require(!sys_without_env,
                "path_requires_current_user_read must return false for Users-readable system path");
        require(!missing_without_env,
                "path_requires_current_user_read must fail closed for nonexistent path");
    }
    DeleteFileA(secret_path.c_str());
    if (ec != 0) {
        fail(std::string("win32 sandbox probe failed with code ") + std::to_string(ec) +
             (child_err.empty() ? "" : (": " + child_err)));
    }
    // Negative control (NEW-P1-1): launching without CreateProcessAsUserA
    // restricted token must fail closed in apply_sandbox(strict=true).
    {
        std::string unres_cmd = std::string("\"") + self_exe + "\" --win32-child-unrestricted";
        STARTUPINFOA usi;
        std::memset(&usi, 0, sizeof(usi));
        usi.cb = sizeof(usi);
        PROCESS_INFORMATION upi;
        std::memset(&upi, 0, sizeof(upi));
        require(CreateProcessA(self_exe, &unres_cmd[0], NULL, NULL, FALSE, DETACHED_PROCESS, NULL,
                               NULL, &usi, &upi) != FALSE,
                "CreateProcessA unrestricted negative control");
        CloseHandle(upi.hThread);
        require(WaitForSingleObject(upi.hProcess, 10000) == WAIT_OBJECT_0,
                "wait unrestricted negative control");
        DWORD uec = 999;
        require(GetExitCodeProcess(upi.hProcess, &uec) != FALSE,
                "GetExitCodeProcess unrestricted negative control");
        CloseHandle(upi.hProcess);
        require(uec == 0, "unrestricted child failed closed verification");
    }
#else
    if (argc == 2 && std::string(argv[1]) == "--namespaces") {
        return 77;
    }
    // Binding v1 §7.9: profile conformance probes skip outside privileged
    // Linux; the Hosted Validity workflow treats skip 77 as a failure.
    if (argc == 2 && std::string(argv[1]) == "--binding-network") {
        return 77;
    }
    if (argc == 3 && std::string(argv[1]) == "--binding-wasi") {
        return 77;
    }
    if (argc == 3 && std::string(argv[1]) == "--binding-write") {
        return 77;
    }
    if (argc == 4 && std::string(argv[1]) == "--binding-read") {
        return 77;
    }
    if (argc == 3 && std::string(argv[1]) == "--binding-watch") {
        return 77;
    }
    if (argc == 5 && std::string(argv[1]) == "--binding-sqlite") {
        return 77;
    }
    if (argc == 5 && std::string(argv[1]) == "--binding-union") {
        return 77;
    }
    if (argc != 1) {
        fail("unknown sandbox test option");
    }
    workerlet::SandboxConfig config;
    config.address_space_limit = 0;
    config.file_descriptor_limit = 64;
    config.strict = true;
    config.required_features = WORKERLET_SANDBOX_FEATURE_STRICT_BASE;
    config.preinstalled_features = 0;
    uint32_t features = 0;
    std::string error;
    require(!workerlet::apply_sandbox(config, &features, NULL, NULL, &error),
            "strict sandbox remains fail-closed outside Linux");
    require(error.find("strict sandbox is unavailable") != std::string::npos,
            "unsupported platform error is explicit");
#endif
    return 0;
}
