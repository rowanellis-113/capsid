#include "runtime/sandboxed_compile.h"

#include "common/win32_compat.h"
#if defined(_WIN32)
#include "common/sandbox_win32_token.h"
#endif

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__linux__)
#include "common/linux_uapi_compat.h"
#if !defined(MFD_CLOEXEC)
#define MFD_CLOEXEC 0x0001U
#endif
#if !defined(MFD_ALLOW_SEALING)
#define MFD_ALLOW_SEALING 0x0002U
#endif
#if !defined(F_ADD_SEALS)
#define F_ADD_SEALS 1033
#endif
#if !defined(F_SEAL_SEAL)
#define F_SEAL_SEAL 0x0001
#define F_SEAL_SHRINK 0x0002
#define F_SEAL_GROW 0x0004
#define F_SEAL_WRITE 0x0008
#endif
#endif
#endif

namespace workerlet {
namespace abi {
void clear_error();
void set_error(const char* detail);
} // namespace abi
} // namespace workerlet

namespace {

static const size_t kMaxSandboxedSourceBytes = 16U * 1024U * 1024U;
static const size_t kMaxSourceNameBytes = 4096U;
static const size_t kMaxCompileStderrBytes = 4096U;
static const uint32_t kDefaultCompileTimeoutMs = 10000U;

#if !defined(_WIN32)
bool create_compile_pipe(int fds[2]) {
#if defined(__linux__)
    return pipe2(fds, O_CLOEXEC) == 0;
#else
    return pipe(fds) == 0 && fcntl(fds[0], F_SETFD, FD_CLOEXEC) == 0 &&
           fcntl(fds[1], F_SETFD, FD_CLOEXEC) == 0;
#endif
}

pid_t spawn_compiler(char* const argv[], int input, int output, int diagnostic) {
    char* envp[] = {NULL};
#if defined(__linux__)
    // The static musl and manylinux_2_28 builds cannot rely on glibc's
    // posix_spawn_file_actions_addclosefrom_np. Only use async-signal-safe
    // operations between fork and exec, including the raw close_range syscall.
    const pid_t pid = fork();
    if (pid == 0) {
        if (dup2(input, STDIN_FILENO) < 0 || dup2(output, STDOUT_FILENO) < 0 ||
            dup2(diagnostic, STDERR_FILENO) < 0) {
            _exit(126);
        }
        if (syscall(__NR_close_range, 3u, ~0u, 0u) != 0) {
            struct rlimit descriptor_limit;
            if (getrlimit(RLIMIT_NOFILE, &descriptor_limit) != 0) {
                _exit(126);
            }
            rlim_t maximum = descriptor_limit.rlim_cur;
            if (maximum == RLIM_INFINITY) {
                maximum = 65536;
            }
            for (rlim_t fd = 3; fd < maximum; ++fd) {
                (void)close(static_cast<int>(fd));
            }
        }
        execve(argv[0], argv, envp);
        _exit(127);
    }
    return pid;
#else
    posix_spawnattr_t attr;
    if (posix_spawnattr_init(&attr) != 0) {
        return -1;
    }
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) {
        posix_spawnattr_destroy(&attr);
        return -1;
    }
    pid_t pid = -1;
    if (posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT) != 0 ||
        posix_spawn_file_actions_adddup2(&actions, input, STDIN_FILENO) != 0 ||
        posix_spawn_file_actions_adddup2(&actions, output, STDOUT_FILENO) != 0 ||
        posix_spawn_file_actions_adddup2(&actions, diagnostic, STDERR_FILENO) != 0 ||
        posix_spawn(&pid, argv[0], &actions, &attr, argv, envp) != 0) {
        pid = -1;
    }
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    return pid;
#endif
}

bool write_all_fd(int fd, const uint8_t* data, size_t size) {
    size_t offset = 0;
    while (offset < size) {
        const ssize_t n = write(fd, data + offset, size - offset);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }
        offset += static_cast<size_t>(n);
    }
    return true;
}

bool create_unlinked_ro_temp_file(const uint8_t* source, size_t source_size, int64_t* out_handle) {
    const char* tmpdir = std::getenv("TMPDIR");
    std::string dir = (tmpdir != NULL && tmpdir[0] != '\0') ? std::string(tmpdir) : "/tmp";
    while (dir.size() > 1 && dir[dir.size() - 1] == '/') {
        dir.pop_back();
    }
    std::string tmpl = dir + "/workerlet-ro-source-XXXXXX";
    std::vector<char> path_buf(tmpl.begin(), tmpl.end());
    path_buf.push_back('\0');
    const int rw_fd = mkstemp(&path_buf[0]);
    if (rw_fd < 0) {
        return false;
    }
    (void)fcntl(rw_fd, F_SETFD, FD_CLOEXEC);
    if (!write_all_fd(rw_fd, source, source_size)) {
        (void)unlink(&path_buf[0]);
        close(rw_fd);
        return false;
    }
    struct stat rw_st;
    std::memset(&rw_st, 0, sizeof(rw_st));
    if (fstat(rw_fd, &rw_st) != 0) {
        (void)unlink(&path_buf[0]);
        close(rw_fd);
        return false;
    }
    const int ro_fd = open(&path_buf[0], O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    (void)unlink(&path_buf[0]);
    close(rw_fd);
    if (ro_fd < 0) {
        return false;
    }
    struct stat ro_st;
    std::memset(&ro_st, 0, sizeof(ro_st));
    if (fstat(ro_fd, &ro_st) != 0 || ro_st.st_dev != rw_st.st_dev || ro_st.st_ino != rw_st.st_ino ||
        !S_ISREG(ro_st.st_mode) || static_cast<uint64_t>(ro_st.st_size) != source_size) {
        close(ro_fd);
        return false;
    }
    *out_handle = static_cast<int64_t>(ro_fd);
    return true;
}

class ScopedThreadSigpipeGuard {
  public:
    ScopedThreadSigpipeGuard() : active_(false), was_blocked_(false) {
        sigemptyset(&pipe_set_);
        sigaddset(&pipe_set_, SIGPIPE);
        if (pthread_sigmask(SIG_BLOCK, &pipe_set_, &old_set_) == 0) {
            active_ = true;
            was_blocked_ = (sigismember(&old_set_, SIGPIPE) == 1);
        }
    }
    ~ScopedThreadSigpipeGuard() {
        if (!active_) {
            return;
        }
        if (!was_blocked_) {
#if defined(__linux__)
            struct timespec ts;
            std::memset(&ts, 0, sizeof(ts));
            while (sigtimedwait(&pipe_set_, NULL, &ts) < 0 && errno == EINTR) {
            }
#else
            sigset_t pending;
            sigemptyset(&pending);
            if (sigpending(&pending) == 0 && sigismember(&pending, SIGPIPE) == 1) {
                int sig = 0;
                while (sigwait(&pipe_set_, &sig) == EINTR) {
                }
            }
#endif
        }
        (void)pthread_sigmask(SIG_SETMASK, &old_set_, NULL);
    }

  private:
    sigset_t pipe_set_;
    sigset_t old_set_;
    bool active_;
    bool was_blocked_;
};
#endif

} // namespace

extern "C" {

workerlet_result workerlet_compile_options_init(workerlet_compile_options* options,
                                                uint32_t caller_size) {
    if (!options || caller_size < sizeof(workerlet_compile_options)) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    std::memset(options, 0, sizeof(workerlet_compile_options));
    options->struct_size = sizeof(workerlet_compile_options);
    options->version = WORKERLET_COMPILE_OPTIONS_VERSION;
    options->strict_sandbox = 1u;
    options->timeout_ms = kDefaultCompileTimeoutMs;
    return WORKERLET_OK;
}

void workerlet_compile_result_free(workerlet_compile_result* result) {
    if (!result) {
        return;
    }
    std::free(result->data);
    result->data = NULL;
    result->size = 0;
}

workerlet_result workerlet_immutable_source_create(const uint8_t* source, size_t source_size,
                                                   int64_t* out_handle) {
    if (!source || !out_handle || source_size == 0 || source_size > kMaxSandboxedSourceBytes) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    *out_handle = -1;
    try {
#if defined(_WIN32)
        const DWORD size_hi =
            static_cast<DWORD>((static_cast<uint64_t>(source_size) >> 32) & 0xffffffffULL);
        const DWORD size_lo = static_cast<DWORD>(source_size & 0xffffffffULL);
        HANDLE rw_map =
            CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, size_hi, size_lo, NULL);
        if (rw_map == NULL) {
            return WORKERLET_SYSTEM_ERROR;
        }
        void* view = MapViewOfFile(rw_map, FILE_MAP_WRITE, 0, 0, source_size);
        if (view == NULL) {
            CloseHandle(rw_map);
            return WORKERLET_SYSTEM_ERROR;
        }
        std::memcpy(view, source, source_size);
        UnmapViewOfFile(view);
        HANDLE ro_map = NULL;
        const BOOL dup_ok = DuplicateHandle(GetCurrentProcess(), rw_map, GetCurrentProcess(),
                                            &ro_map, FILE_MAP_READ, FALSE, 0);
        CloseHandle(rw_map);
        if (!dup_ok || ro_map == NULL) {
            return WORKERLET_SYSTEM_ERROR;
        }
        *out_handle = static_cast<int64_t>(reinterpret_cast<uintptr_t>(ro_map));
        return WORKERLET_OK;
#elif defined(__linux__)
#if defined(SYS_memfd_create)
        const int rw_fd = static_cast<int>(
            syscall(SYS_memfd_create, "workerlet-source", MFD_CLOEXEC | MFD_ALLOW_SEALING));
        if (rw_fd >= 0) {
            if (write_all_fd(rw_fd, source, source_size) && lseek(rw_fd, 0, SEEK_SET) == 0 &&
                fcntl(rw_fd, F_ADD_SEALS,
                      F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE) == 0) {
                char proc_path[64];
                std::snprintf(proc_path, sizeof(proc_path), "/proc/self/fd/%d", rw_fd);
                const int ro_fd = open(proc_path, O_RDONLY | O_CLOEXEC);
                if (ro_fd >= 0) {
                    struct stat st;
                    std::memset(&st, 0, sizeof(st));
                    if (fstat(ro_fd, &st) == 0 && S_ISREG(st.st_mode) &&
                        static_cast<uint64_t>(st.st_size) == source_size) {
                        close(rw_fd);
                        *out_handle = static_cast<int64_t>(ro_fd);
                        return WORKERLET_OK;
                    }
                    close(ro_fd);
                }
            }
            close(rw_fd);
        }
#endif
        return create_unlinked_ro_temp_file(source, source_size, out_handle)
                   ? WORKERLET_OK
                   : WORKERLET_SYSTEM_ERROR;
#else
        return create_unlinked_ro_temp_file(source, source_size, out_handle)
                   ? WORKERLET_OK
                   : WORKERLET_SYSTEM_ERROR;
#endif
    } catch (const std::bad_alloc&) {
        return WORKERLET_OUT_OF_MEMORY;
    } catch (...) {
        return WORKERLET_INTERNAL_ERROR;
    }
}

void workerlet_immutable_source_close(int64_t handle) {
    if (handle < 0) {
        return;
    }
#if defined(_WIN32)
    CloseHandle(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(handle)));
#else
    close(static_cast<int>(handle));
#endif
}

workerlet_result workerlet_compile_module_bytecode(const workerlet_compile_options* options,
                                                   const uint8_t* source, size_t source_size,
                                                   workerlet_compile_result* out_result) {
    return workerlet::compile_module_bytecode(options, source, source_size, out_result, NULL);
}

} // extern "C"

workerlet_result workerlet::compile_module_bytecode(const workerlet_compile_options* options,
                                                    const uint8_t* source, size_t source_size,
                                                    workerlet_compile_result* out_result,
                                                    const std::atomic<bool>* stop_requested) {
    workerlet::abi::clear_error();
    if (!options || !out_result || !source || source_size == 0 ||
        source_size > kMaxSandboxedSourceBytes) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    out_result->data = NULL;
    out_result->size = 0;
    if (options->struct_size < sizeof(workerlet_compile_options) ||
        options->version != WORKERLET_COMPILE_OPTIONS_VERSION || options->reserved != 0 ||
        !options->source_name || options->source_name[0] == '\0' ||
        std::strlen(options->source_name) > kMaxSourceNameBytes || options->strict_sandbox > 1u) {
        return WORKERLET_INVALID_ARGUMENT;
    }
    try {
        const std::string worker_path = (options->worker_path && options->worker_path[0] != '\0')
                                            ? std::string(options->worker_path)
                                            : std::string(WORKERLET_WORKER_DEFAULT_PATH);
        const std::string source_name(options->source_name);
        const bool strict_sandbox = options->strict_sandbox != 0;
        const uint32_t timeout_ms =
            options->timeout_ms > 0 ? options->timeout_ms : kDefaultCompileTimeoutMs;
        const auto cancelled = [stop_requested]() {
            return stop_requested && stop_requested->load(std::memory_order_acquire);
        };
        std::vector<uint8_t> compiled;

#if defined(_WIN32)
        SECURITY_ATTRIBUTES sa;
        std::memset(&sa, 0, sizeof(sa));
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        HANDLE stdin_read = NULL, stdin_write = NULL;
        HANDLE stdout_read = NULL, stdout_write = NULL;
        HANDLE stderr_read = NULL, stderr_write = NULL;
        const auto cleanup_pipes = [&]() {
            if (stdin_read)
                CloseHandle(stdin_read);
            if (stdin_write)
                CloseHandle(stdin_write);
            if (stdout_read)
                CloseHandle(stdout_read);
            if (stdout_write)
                CloseHandle(stdout_write);
            if (stderr_read)
                CloseHandle(stderr_read);
            if (stderr_write)
                CloseHandle(stderr_write);
        };
        if (!CreatePipe(&stdin_read, &stdin_write, &sa, 0) ||
            !CreatePipe(&stdout_read, &stdout_write, &sa, 0) ||
            !CreatePipe(&stderr_read, &stderr_write, &sa, 0) ||
            !SetHandleInformation(stdin_write, HANDLE_FLAG_INHERIT, 0) ||
            !SetHandleInformation(stdout_read, HANDLE_FLAG_INHERIT, 0) ||
            !SetHandleInformation(stderr_read, HANDLE_FLAG_INHERIT, 0)) {
            cleanup_pipes();
            return WORKERLET_SYSTEM_ERROR;
        }
        const auto append_quoted = [](std::string* dst, const std::string& arg) {
            dst->push_back('"');
            size_t backslashes = 0;
            for (size_t i = 0; i < arg.size(); ++i) {
                const char c = arg[i];
                if (c == '\\') {
                    ++backslashes;
                    continue;
                }
                if (c == '"') {
                    dst->append(backslashes * 2U + 1U, '\\');
                    dst->push_back('"');
                    backslashes = 0;
                } else {
                    if (backslashes > 0) {
                        dst->append(backslashes, '\\');
                        backslashes = 0;
                    }
                    dst->push_back(c);
                }
            }
            if (backslashes > 0) {
                dst->append(backslashes * 2U, '\\');
            }
            dst->push_back('"');
        };
        std::string cmd;
        append_quoted(&cmd, worker_path);
        cmd += " --compile-module --source-name ";
        append_quoted(&cmd, source_name);
        if (strict_sandbox) {
            cmd += " --strict-sandbox";
#if !defined(WORKERLET_ASAN_BUILD) && !defined(WORKERLET_SANITIZER_SANDBOX)
            cmd += " --compile-trampolined";
#endif
        }
        static const size_t system_root_prefix = sizeof("SystemRoot=") - 1;
        char worker_env[MAX_PATH + sizeof("SystemRoot=") + 1] = "SystemRoot=";
        const UINT sr_len = GetWindowsDirectoryA(worker_env + system_root_prefix, MAX_PATH + 1);
        if (sr_len == 0 || sr_len > MAX_PATH) {
            cleanup_pipes();
            return WORKERLET_SYSTEM_ERROR;
        }
        worker_env[system_root_prefix + sr_len + 1] = '\0';

        STARTUPINFOEXA si;
        std::memset(&si, 0, sizeof(si));
        si.StartupInfo.cb = sizeof(si);
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput = stdin_read;
        si.StartupInfo.hStdOutput = stdout_write;
        si.StartupInfo.hStdError = stderr_write;
        HANDLE inherited[3] = {stdin_read, stdout_write, stderr_write};
        SIZE_T attr_size = 0;
        (void)InitializeProcThreadAttributeList(NULL, 1, 0, &attr_size);
        si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(
            HeapAlloc(GetProcessHeap(), 0, attr_size));
        if (si.lpAttributeList == NULL ||
            !InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &attr_size) ||
            !UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                       inherited, sizeof(inherited), NULL, NULL)) {
            if (si.lpAttributeList != NULL) {
                DeleteProcThreadAttributeList(si.lpAttributeList);
                HeapFree(GetProcessHeap(), 0, si.lpAttributeList);
            }
            cleanup_pipes();
            return WORKERLET_SYSTEM_ERROR;
        }
        PROCESS_INFORMATION pi;
        std::memset(&pi, 0, sizeof(pi));
        HANDLE compile_job = NULL;
        BOOL created = FALSE;
#if !defined(WORKERLET_ASAN_BUILD) && !defined(WORKERLET_SANITIZER_SANDBOX)
        if (strict_sandbox) {
            workerlet::win32_sandbox::StrictTokenOptions tok_opts;
            HANDLE primary = NULL;
            std::string tok_err;
            static const uint64_t kCompileJobMem = 256ULL * 1024ULL * 1024ULL;
            if (!workerlet::win32_sandbox::create_strict_primary_token(tok_opts, &primary,
                                                                       &tok_err) ||
                !workerlet::win32_sandbox::create_strict_job_object(
                    kCompileJobMem, /*kill_on_job_close=*/true, &compile_job, &tok_err)) {
                if (primary)
                    CloseHandle(primary);
                if (compile_job)
                    CloseHandle(compile_job);
                DeleteProcThreadAttributeList(si.lpAttributeList);
                HeapFree(GetProcessHeap(), 0, si.lpAttributeList);
                cleanup_pipes();
                return WORKERLET_SYSTEM_ERROR;
            }
            created = CreateProcessAsUserA(primary, worker_path.c_str(), &cmd[0], NULL, NULL, TRUE,
                                           EXTENDED_STARTUPINFO_PRESENT | DETACHED_PROCESS |
                                               CREATE_SUSPENDED,
                                           worker_env, NULL, &si.StartupInfo, &pi);
            CloseHandle(primary);
            if (created) {
                if (!AssignProcessToJobObject(compile_job, pi.hProcess) ||
                    ResumeThread(pi.hThread) == static_cast<DWORD>(-1)) {
                    TerminateProcess(pi.hProcess, 1);
                    WaitForSingleObject(pi.hProcess, 5000);
                    CloseHandle(pi.hThread);
                    CloseHandle(pi.hProcess);
                    CloseHandle(compile_job);
                    compile_job = NULL;
                    created = FALSE;
                }
            } else {
                CloseHandle(compile_job);
                compile_job = NULL;
            }
        } else {
            created = CreateProcessA(worker_path.c_str(), &cmd[0], NULL, NULL, TRUE,
                                     EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW, worker_env,
                                     NULL, &si.StartupInfo, &pi);
        }
#else
        created = CreateProcessA(worker_path.c_str(), &cmd[0], NULL, NULL, TRUE,
                                 EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW, worker_env, NULL,
                                 &si.StartupInfo, &pi);
#endif
        DeleteProcThreadAttributeList(si.lpAttributeList);
        HeapFree(GetProcessHeap(), 0, si.lpAttributeList);
        CloseHandle(stdin_read);
        stdin_read = NULL;
        CloseHandle(stdout_write);
        stdout_write = NULL;
        CloseHandle(stderr_write);
        stderr_write = NULL;
        if (!created) {
            if (compile_job)
                CloseHandle(compile_job);
            cleanup_pipes();
            return WORKERLET_CHILD_ERROR;
        }
        CloseHandle(pi.hThread);

        bool overflowed = false;
        std::string stderr_buf;
        std::thread writer([stdin_write, source, source_size]() {
            size_t off = 0;
            while (off < source_size) {
                const DWORD chunk =
                    static_cast<DWORD>(std::min<size_t>(source_size - off, 64U * 1024U));
                DWORD written = 0;
                if (!WriteFile(stdin_write, source + off, chunk, &written, NULL) || written == 0) {
                    break;
                }
                off += written;
            }
            CloseHandle(stdin_write);
        });
        stdin_write = NULL;
        std::thread stderr_reader([stderr_read, &stderr_buf]() {
            char buf[1024];
            DWORD n = 0;
            while (ReadFile(stderr_read, buf, sizeof(buf), &n, NULL) && n > 0) {
                if (stderr_buf.size() < kMaxCompileStderrBytes) {
                    const size_t take = std::min<size_t>(
                        static_cast<size_t>(n), kMaxCompileStderrBytes - stderr_buf.size());
                    stderr_buf.append(buf, take);
                }
            }
            CloseHandle(stderr_read);
        });
        stderr_read = NULL;
        std::thread stdout_reader([stdout_read, &compiled, &overflowed]() {
            uint8_t buf[64 * 1024];
            DWORD n = 0;
            while (ReadFile(stdout_read, buf, sizeof(buf), &n, NULL) && n > 0) {
                if (compiled.size() + n > kMaxSandboxedSourceBytes) {
                    overflowed = true;
                    break;
                }
                compiled.insert(compiled.end(), buf, buf + n);
            }
            CloseHandle(stdout_read);
        });
        stdout_read = NULL;

        const auto wait_start = std::chrono::steady_clock::now();
        DWORD wait_rc = WAIT_TIMEOUT;
        while (!cancelled()) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now() - wait_start)
                                     .count();
            if (elapsed >= timeout_ms) {
                break;
            }
            const DWORD remaining = timeout_ms - static_cast<DWORD>(elapsed);
            wait_rc = WaitForSingleObject(
                pi.hProcess, std::min<DWORD>(remaining, stop_requested ? 50u : INFINITE - 1u));
            if (wait_rc != WAIT_TIMEOUT) {
                break;
            }
        }
        if (wait_rc != WAIT_OBJECT_0) {
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 5000);
        }
        DWORD exit_code = 1;
        (void)GetExitCodeProcess(pi.hProcess, &exit_code);
        CloseHandle(pi.hProcess);
        if (compile_job) {
            CloseHandle(compile_job);
        }
        writer.join();
        stderr_reader.join();
        stdout_reader.join();
        if (cancelled()) {
            workerlet::abi::set_error("compile-module cancelled by shutdown");
            return WORKERLET_CHILD_ERROR;
        }
        if (wait_rc == WAIT_FAILED) {
            workerlet::abi::set_error("cannot wait for compile-module subprocess");
            return WORKERLET_SYSTEM_ERROR;
        }
        if (wait_rc != WAIT_OBJECT_0) {
            workerlet::abi::set_error("compile-module subprocess timed out");
            return WORKERLET_CHILD_ERROR;
        }
        if (overflowed) {
            workerlet::abi::set_error("compile-module output exceeded 16 MiB cap");
            return WORKERLET_CHILD_ERROR;
        }
        if (exit_code != 0 || compiled.empty()) {
            workerlet::abi::set_error(stderr_buf.empty() ? "compile-module subprocess failed"
                                                         : stderr_buf.c_str());
            return WORKERLET_CHILD_ERROR;
        }
#else
        ScopedThreadSigpipeGuard sigpipe_guard;
        int stdin_pipe[2] = {-1, -1};
        int stdout_pipe[2] = {-1, -1};
        int stderr_pipe[2] = {-1, -1};
        const auto close_fd = [](int* fd) {
            if (*fd >= 0) {
                close(*fd);
                *fd = -1;
            }
        };
        if (!create_compile_pipe(stdin_pipe) || !create_compile_pipe(stdout_pipe) ||
            !create_compile_pipe(stderr_pipe) || fcntl(stdin_pipe[1], F_SETFL, O_NONBLOCK) < 0 ||
            fcntl(stdout_pipe[0], F_SETFL, O_NONBLOCK) < 0 ||
            fcntl(stderr_pipe[0], F_SETFL, O_NONBLOCK) < 0) {
            close_fd(&stdin_pipe[0]);
            close_fd(&stdin_pipe[1]);
            close_fd(&stdout_pipe[0]);
            close_fd(&stdout_pipe[1]);
            close_fd(&stderr_pipe[0]);
            close_fd(&stderr_pipe[1]);
            return WORKERLET_SYSTEM_ERROR;
        }
        // When the parent has closed stdio, move child pipe ends above 2
        // so dup2 clears FD_CLOEXEC without clobbering a sibling end.
        const auto lift_above_stdio = [](int* fd) -> bool {
            if (*fd >= 0 && *fd <= STDERR_FILENO) {
                const int moved = fcntl(*fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
                if (moved < 0) {
                    return false;
                }
                close(*fd);
                *fd = moved;
            }
            return *fd > STDERR_FILENO;
        };
        if (!lift_above_stdio(&stdin_pipe[0]) || !lift_above_stdio(&stdout_pipe[1]) ||
            !lift_above_stdio(&stderr_pipe[1])) {
            close_fd(&stdin_pipe[0]);
            close_fd(&stdin_pipe[1]);
            close_fd(&stdout_pipe[0]);
            close_fd(&stdout_pipe[1]);
            close_fd(&stderr_pipe[0]);
            close_fd(&stderr_pipe[1]);
            return WORKERLET_SYSTEM_ERROR;
        }
        char* argv[] = {const_cast<char*>(worker_path.c_str()),
                        const_cast<char*>("--compile-module"),
                        const_cast<char*>("--source-name"),
                        const_cast<char*>(source_name.c_str()),
                        strict_sandbox ? const_cast<char*>("--strict-sandbox") : NULL,
                        NULL};
        const pid_t child_pid = spawn_compiler(argv, stdin_pipe[0], stdout_pipe[1], stderr_pipe[1]);
        close_fd(&stdin_pipe[0]);
        close_fd(&stdout_pipe[1]);
        close_fd(&stderr_pipe[1]);
        if (child_pid <= 0) {
            close_fd(&stdin_pipe[1]);
            close_fd(&stdout_pipe[0]);
            close_fd(&stderr_pipe[0]);
            workerlet::abi::set_error("failed to start compile-module subprocess");
            return WORKERLET_CHILD_ERROR;
        }

        size_t write_off = 0;
        bool overflowed = false;
        bool timed_out = false;
        bool poll_failed = false;
        bool reaped = false;
        int status = 0;
        std::string stderr_buf;
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (!cancelled()) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                timed_out = true;
                break;
            }
            const long long rem =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            const int poll_ms =
                static_cast<int>(std::min<long long>(std::max<long long>(rem, 1), 50));
            struct pollfd pfds[3];
            nfds_t nfds = 0;
            int idx_in = -1, idx_out = -1, idx_err = -1;
            if (stdin_pipe[1] >= 0) {
                idx_in = static_cast<int>(nfds);
                pfds[nfds].fd = stdin_pipe[1];
                pfds[nfds].events = POLLOUT;
                pfds[nfds].revents = 0;
                ++nfds;
            }
            if (stdout_pipe[0] >= 0) {
                idx_out = static_cast<int>(nfds);
                pfds[nfds].fd = stdout_pipe[0];
                pfds[nfds].events = POLLIN;
                pfds[nfds].revents = 0;
                ++nfds;
            }
            if (stderr_pipe[0] >= 0) {
                idx_err = static_cast<int>(nfds);
                pfds[nfds].fd = stderr_pipe[0];
                pfds[nfds].events = POLLIN;
                pfds[nfds].revents = 0;
                ++nfds;
            }
            // EOF does not imply exit. Keep the original deadline and shutdown
            // signal active until the compiler has actually been reaped.
            if (nfds == 0) {
                const pid_t waited = waitpid(child_pid, &status, WNOHANG);
                if (waited == child_pid) {
                    reaped = true;
                    break;
                }
                if (waited < 0 && errno != EINTR) {
                    workerlet::abi::set_error("cannot reap compile-module subprocess");
                    return WORKERLET_CHILD_ERROR;
                }
            }
            const int prc = poll(pfds, nfds, nfds == 0 ? std::min(poll_ms, 2) : poll_ms);
            if (prc < 0) {
                if (errno == EINTR) {
                    continue;
                }
                poll_failed = true;
                break;
            }
            if (idx_in >= 0 && (pfds[idx_in].revents & (POLLOUT | POLLERR | POLLHUP))) {
                if ((pfds[idx_in].revents & (POLLERR | POLLHUP)) != 0 &&
                    (pfds[idx_in].revents & POLLOUT) == 0) {
                    close_fd(&stdin_pipe[1]);
                } else {
                    const ssize_t n =
                        write(stdin_pipe[1], source + write_off, source_size - write_off);
                    if (n > 0) {
                        write_off += static_cast<size_t>(n);
                        if (write_off >= source_size) {
                            close_fd(&stdin_pipe[1]);
                        }
                    } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                        close_fd(&stdin_pipe[1]);
                    }
                }
            }
            if (idx_out >= 0 && (pfds[idx_out].revents & (POLLIN | POLLHUP | POLLERR))) {
                uint8_t buf[64 * 1024];
                const ssize_t n = read(stdout_pipe[0], buf, sizeof(buf));
                if (n > 0) {
                    if (compiled.size() + static_cast<size_t>(n) > kMaxSandboxedSourceBytes) {
                        overflowed = true;
                        break;
                    }
                    compiled.insert(compiled.end(), buf, buf + n);
                } else if (n == 0 ||
                           (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                    close_fd(&stdout_pipe[0]);
                }
            }
            if (idx_err >= 0 && (pfds[idx_err].revents & (POLLIN | POLLHUP | POLLERR))) {
                char buf[1024];
                const ssize_t n = read(stderr_pipe[0], buf, sizeof(buf));
                if (n > 0) {
                    if (stderr_buf.size() < kMaxCompileStderrBytes) {
                        const size_t take = std::min<size_t>(
                            static_cast<size_t>(n), kMaxCompileStderrBytes - stderr_buf.size());
                        stderr_buf.append(buf, take);
                    }
                } else if (n == 0 ||
                           (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                    close_fd(&stderr_pipe[0]);
                }
            }
        }
        close_fd(&stdin_pipe[1]);
        close_fd(&stdout_pipe[0]);
        close_fd(&stderr_pipe[0]);
        if (!reaped) {
            (void)kill(child_pid, SIGKILL);
            while (waitpid(child_pid, &status, 0) < 0 && errno == EINTR) {
            }
        }
        if (cancelled()) {
            workerlet::abi::set_error("compile-module cancelled by shutdown");
            return WORKERLET_CHILD_ERROR;
        }
        if (poll_failed) {
            workerlet::abi::set_error("cannot poll compile-module pipes");
            return WORKERLET_SYSTEM_ERROR;
        }
        if (timed_out) {
            workerlet::abi::set_error("compile-module subprocess timed out");
            return WORKERLET_CHILD_ERROR;
        }
        if (overflowed) {
            workerlet::abi::set_error("compile-module output exceeded 16 MiB cap");
            return WORKERLET_CHILD_ERROR;
        }
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0 || compiled.empty()) {
            workerlet::abi::set_error(stderr_buf.empty() ? "compile-module subprocess failed"
                                                         : stderr_buf.c_str());
            return WORKERLET_CHILD_ERROR;
        }
#endif

        uint8_t* out_buf = static_cast<uint8_t*>(std::malloc(compiled.size()));
        if (!out_buf) {
            return WORKERLET_OUT_OF_MEMORY;
        }
        std::memcpy(out_buf, &compiled[0], compiled.size());
        out_result->data = out_buf;
        out_result->size = compiled.size();
        return WORKERLET_OK;
    } catch (const std::bad_alloc&) {
        return WORKERLET_OUT_OF_MEMORY;
    } catch (...) {
        return WORKERLET_INTERNAL_ERROR;
    }
}
