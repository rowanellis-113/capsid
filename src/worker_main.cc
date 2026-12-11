#include "build_identity.h"
#include "worker_runtime.h"

extern "C" {
#include "quickjs-turbo.h"
#include "tjs.h"
}

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>

#include "win32_compat.h"
#if defined(_WIN32)
#else
#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

#if defined(__linux__)
#include "linux_uapi_compat.h"
#endif

namespace {

void close_unrelated_descriptors(int ipc_fd, int network_namespace_fd) {
#if defined(__linux__) && defined(__NR_close_range)
    // Use close_range to close everything above the highest reserved fd.
    // IPC and network-namespace fds are placed above the range the dynamic
    // linker may reuse during startup (musl reopens fd 3).
    const unsigned int max_reserved =
        static_cast<unsigned int>(network_namespace_fd > ipc_fd ? network_namespace_fd : ipc_fd);
    if (max_reserved >= 3 &&
        syscall(__NR_close_range, max_reserved + 1, ~static_cast<unsigned int>(0), 0) == 0) {
        for (int fd = 3; fd <= static_cast<int>(max_reserved); ++fd) {
            if (fd != ipc_fd && fd != network_namespace_fd) {
                (void)close(fd);
            }
        }
        return;
    }
#endif
#if defined(_WIN32)
    // Windows needs no descriptor sweep: the spawner passes an explicit
    // inheritable-handle list to CreateProcess, so the worker already owns
    // exactly the IPC handle (and stdio when --close-stdio is absent).
    (void)ipc_fd;
    (void)network_namespace_fd;
#else
    struct rlimit limit;
    rlim_t maximum = 65536;
    if (getrlimit(RLIMIT_NOFILE, &limit) == 0 && limit.rlim_max != RLIM_INFINITY) {
        maximum = limit.rlim_max;
    }
    for (rlim_t fd = 3; fd < maximum; ++fd) {
        if (fd != static_cast<rlim_t>(ipc_fd) && fd != static_cast<rlim_t>(network_namespace_fd)) {
            close(static_cast<int>(fd));
        }
    }
#endif
}

bool redirect_stdio_to_dev_null() {
    /*
     * libuv requires every descriptor it owns to be greater than stderr.
     * Leaving 0/1/2 closed lets epoll_create1() reuse fd 0, and libuv then
     * aborts during loop teardown.  Replacing inherited stdio with /dev/null
     * keeps the worker silent without exposing host descriptors. On Windows
     * the same contract maps to NUL.
     */
#if defined(_WIN32)
    const int null_fd = _open("NUL", _O_RDWR);
#else
    const int null_fd = open("/dev/null", O_RDWR | O_CLOEXEC);
#endif
    if (null_fd < 0) {
        return false;
    }
    for (int fd = STDIN_FILENO; fd <= STDERR_FILENO; ++fd) {
        if (dup2(null_fd, fd) < 0) {
            if (null_fd > STDERR_FILENO) {
                close(null_fd);
            }
            return false;
        }
    }
    if (null_fd > STDERR_FILENO) {
        close(null_fd);
    }
    return true;
}

bool parse_non_negative_u64(const char* raw, unsigned long long* out) {
    if (raw == nullptr || raw[0] < '0' || raw[0] > '9') {
        return false;
    }
    errno = 0;
    char* end = nullptr;
    const unsigned long long parsed = std::strtoull(raw, &end, 10);
    if (errno == ERANGE || end == raw || *end != '\0') {
        return false;
    }
    *out = parsed;
    return true;
}

bool parse_non_negative_fd(const char* raw, int* out) {
    unsigned long long parsed = 0;
    if (!parse_non_negative_u64(raw, &parsed) ||
        parsed > static_cast<unsigned long long>(std::numeric_limits<int>::max())) {
        return false;
    }
    *out = static_cast<int>(parsed);
    return true;
}

} // namespace

int capsid_worker_main(int argc, char** argv, const CapsidWorkerIo* io) {
    for (int i = 1; i < argc; ++i) {
        if (argv[i] != nullptr &&
            (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0)) {
            std::cout << "Usage: capsid-worker --ipc-fd <fd> [--network-namespace-fd <fd>] "
                         "[--close-stdio]\n"
                      << "  Internal worker process spawned by capsid-host or the C runtime SDK.\n"
                      << "  -h, --help       Show this help message and exit\n"
                      << "  -V, --version    Show version information and exit\n";
            return 0;
        }
    }
    if (argc == 2 && (std::strcmp(argv[1], "--version") == 0 || std::strcmp(argv[1], "-V") == 0)) {
        std::cout << "capsid-worker " << CAPSID_BUILD_RUNTIME_VERSION
                  << " (abi=" << CAPSID_BUILD_ABI_VERSION
                  << " fetchrpc=" << CAPSID_BUILD_FETCHRPC_VERSION << ")\n";
        return 0;
    }
    int ipc_fd = -1;
    int network_namespace_fd = -1;
    bool close_stdio = false;
    const auto parse_ipc_value = [&ipc_fd](const char* raw) -> bool {
#if defined(_WIN32)
        unsigned long long handle_value = 0;
        if (!parse_non_negative_u64(raw, &handle_value)) {
            return false;
        }
        // The spawner passes the inherited OS handle value; convert it
        // back into a CRT descriptor. Handle values are preserved
        // verbatim across CreateProcess inheritance.
        ipc_fd = _open_osfhandle(static_cast<intptr_t>(handle_value), _O_RDWR | _O_BINARY);
        return ipc_fd >= 0;
#else
        return parse_non_negative_fd(raw, &ipc_fd);
#endif
    };
    for (int i = 1; i < argc; ++i) {
        const char* arg = argv[i];
        if (std::strcmp(arg, "--ipc-fd") == 0) {
            if (i + 1 >= argc || !parse_ipc_value(argv[++i])) {
                std::cerr << "capsid-worker: invalid value for --ipc-fd" << std::endl;
                return 2;
            }
        } else if (std::strncmp(arg, "--ipc-fd=", 9) == 0) {
            if (!parse_ipc_value(arg + 9)) {
                std::cerr << "capsid-worker: invalid value for --ipc-fd" << std::endl;
                return 2;
            }
        } else if (std::strcmp(arg, "--network-namespace-fd") == 0) {
            // Linux-only in practice (the spawner rejects namespace fds
            // outside Linux); parsed for CLI symmetry on every platform.
            if (i + 1 >= argc || !parse_non_negative_fd(argv[++i], &network_namespace_fd)) {
                std::cerr << "capsid-worker: invalid value for --network-namespace-fd" << std::endl;
                return 2;
            }
        } else if (std::strncmp(arg, "--network-namespace-fd=", 23) == 0) {
            if (!parse_non_negative_fd(arg + 23, &network_namespace_fd)) {
                std::cerr << "capsid-worker: invalid value for --network-namespace-fd" << std::endl;
                return 2;
            }
        } else if (std::strcmp(arg, "--close-stdio") == 0) {
            close_stdio = true;
        } else {
            std::cerr << "capsid-worker: unknown argument: " << arg << std::endl;
            return 2;
        }
    }
    if (ipc_fd < 0) {
        std::cerr << "capsid-worker: --ipc-fd is required" << std::endl;
        return 2;
    }

#if defined(_WIN32)
    // CRT defaults: binary file mode for every open()/fopen() in the
    // worker (IPC frames, JS bundle artifacts) and Winsock initialized
    // for the ioctlsocket/CRT-over-socket paths.
    capsid::win32::set_binary_file_defaults();
    (void)capsid::win32::ensure_winsock();
    // The inherited IPC handle is a genuine SOCKET valid in this process
    // (CreateProcess passed it through the inheritable-handle list), so
    // send/recv and libuv's poll work on it directly. Do NOT rebuild it
    // via WSADuplicateSocket(self): a same-process duplicate collides
    // with the original's AFD registration once uv_poll_start calls
    // WSAEventSelect, and the next send fails with ERROR_ALREADY_EXISTS.
#endif

    close_unrelated_descriptors(ipc_fd, network_namespace_fd);
    if (close_stdio && !redirect_stdio_to_dev_null()) {
        return 2;
    }
    // Configure quickjs-turbo via explicit C API before runtime creation (no
    // constructor priority race or process-environment mutation):
    // - own_bytecode_tail = OFF keeps native ASM Property IC active (PIC-only
    //   mode) while avoiding ~634 KiB/worker of eager inline-hint tail copies.
    // - property_ic = ON with warmup = 12 avoids ~196 KiB/worker of cold-start
    //   IC slabs across bootstrap.js while hot request handlers warm lazily.
    // Respect explicit operator environment overrides if already set.
    QJSTurboOptions turbo_opts;
    QJS_TurboOptionsInit(&turbo_opts);
    if (std::getenv("QJS_DISABLE_OWN_BYTECODE_TAIL") == nullptr &&
        std::getenv("QJS_DISABLE_NATIVE_OWN_BYTECODE") == nullptr) {
        turbo_opts.own_bytecode_tail = QJS_TURBO_OFF;
    }
    if (std::getenv("QJS_DISABLE_PROPERTY_IC") == nullptr) {
        turbo_opts.property_ic = QJS_TURBO_ON;
    }
    if (std::getenv("QJS_PROPERTY_IC_WARMUP") == nullptr) {
        turbo_opts.property_ic_warmup = 12;
    }
    (void)QJS_SetTurboDefaults(&turbo_opts);
    TJS_Initialize(argc, argv);
    return capsid_run_worker(ipc_fd, network_namespace_fd, io);
}

#if !defined(CAPSID_WORKER_CUSTOM_ENTRY)
int main(int argc, char** argv) { return capsid_worker_main(argc, argv, nullptr); }
#endif
