#include "build_identity.h"
#include "sandbox.h"
#include "worker_runtime.h"

extern "C" {
#include "quickjs-turbo.h"
#include "tjs.h"
}

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

#include "win32_compat.h"
#if defined(_WIN32)
#include <io.h>
#else
#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

#if defined(__linux__)
#include "linux_uapi_compat.h"
#endif

namespace {

constexpr std::size_t kMaxCompileSourceBytes = 16U * 1024U * 1024U;
constexpr std::size_t kCompileJsHeapLimitBytes = 128U * 1024U * 1024U;
constexpr std::size_t kCompileJsStackLimitBytes = 4U * 1024U * 1024U;

void close_unrelated_descriptors(int ipc_fd, int network_namespace_fd, int source_fd) {
#if defined(__linux__) && defined(__NR_close_range)
    // Use close_range to close everything above the highest reserved fd.
    // IPC and network-namespace fds are placed above the range the dynamic
    // linker may reuse during startup (musl reopens fd 3).
    int max_fd = ipc_fd;
    if (network_namespace_fd > max_fd) {
        max_fd = network_namespace_fd;
    }
    if (source_fd > max_fd) {
        max_fd = source_fd;
    }
    const unsigned int max_reserved = max_fd >= 2 ? static_cast<unsigned int>(max_fd) : 2u;
    if (syscall(__NR_close_range, max_reserved + 1, ~static_cast<unsigned int>(0), 0) == 0) {
        for (int fd = 3; fd <= static_cast<int>(max_reserved); ++fd) {
            if (fd != ipc_fd && fd != network_namespace_fd && fd != source_fd) {
                (void)close(fd);
            }
        }
        return;
    }
#endif
#if defined(_WIN32)
    // Windows needs no descriptor sweep: the spawner passes an explicit
    // inheritable-handle list to CreateProcess, so the worker already owns
    // exactly the listed handles (and stdio when --close-stdio is absent).
    (void)ipc_fd;
    (void)network_namespace_fd;
    (void)source_fd;
#else
    struct rlimit limit;
    rlim_t maximum = 65536;
    if (getrlimit(RLIMIT_NOFILE, &limit) == 0 && limit.rlim_max != RLIM_INFINITY) {
        maximum = limit.rlim_max;
    }
    for (rlim_t fd = 3; fd < maximum; ++fd) {
        if (fd != static_cast<rlim_t>(ipc_fd) && fd != static_cast<rlim_t>(network_namespace_fd) &&
            fd != static_cast<rlim_t>(source_fd)) {
            close(static_cast<int>(fd));
        }
    }
#endif
}

int compile_dummy_module_init(JSContext* ctx, JSModuleDef* module) {
    (void)ctx;
    (void)module;
    return 0;
}

// Mirror qjsc.c:223-225 (P0-5): compile-only JS_Eval executes
// js_resolve_module() before returning. Returning an empty C module stub
// lets bundles importing capsid:* (or future node:*) compile cleanly;
// JS_WriteModule serializes only the module specifier strings, and the
// executing worker's JS_ResolveModule enforces real capability policy.
JSModuleDef* compile_placeholder_module_loader(JSContext* ctx, const char* module_name, void*) {
    if (module_name == nullptr || module_name[0] == '\0') {
        JS_ThrowReferenceError(ctx, "module specifier is empty");
        return nullptr;
    }
    return JS_NewCModule(ctx, module_name, compile_dummy_module_init);
}

int run_compile_module(const std::string& source_name, bool strict_sandbox) {
    if (source_name.empty() || source_name.size() > 4096U) {
        std::cerr << "capsid-worker: --compile-module requires a valid --source-name" << std::endl;
        return 2;
    }
#if defined(_WIN32)
    capsid::win32::set_binary_file_defaults();
    (void)_setmode(_fileno(stdin), _O_BINARY);
    (void)_setmode(_fileno(stdout), _O_BINARY);
#endif
    close_unrelated_descriptors(-1, -1, -1);

    std::string sandbox_error;
    if (!capsid::apply_compile_sandbox(strict_sandbox, &sandbox_error)) {
        std::cerr << "capsid-worker: compile sandbox failed: " << sandbox_error << std::endl;
        return 1;
    }

    std::vector<std::uint8_t> source;
    std::uint8_t chunk[64 * 1024];
    for (;;) {
        const std::size_t n = std::fread(chunk, 1, sizeof(chunk), stdin);
        if (n > 0) {
            if (source.size() + n > kMaxCompileSourceBytes) {
                std::cerr << "capsid-worker: compile source exceeds 16 MiB limit" << std::endl;
                return 1;
            }
            source.insert(source.end(), chunk, chunk + n);
        }
        if (n < sizeof(chunk)) {
            if (std::ferror(stdin)) {
                std::cerr << "capsid-worker: failed to read compile source from stdin" << std::endl;
                return 1;
            }
            break;
        }
    }
    if (source.empty()) {
        std::cerr << "capsid-worker: compile source is empty" << std::endl;
        return 1;
    }
    const std::size_t source_size = source.size();
    source.push_back(0); // NUL sentinel for QuickJS lexer lookahead

    QJSTurboOptions turbo_opts;
    QJS_TurboOptionsInit(&turbo_opts);
    turbo_opts.own_bytecode_tail = QJS_TURBO_OFF;
    turbo_opts.property_ic = QJS_TURBO_OFF;
    (void)QJS_SetTurboDefaults(&turbo_opts);

    JSRuntime* runtime = JS_NewRuntime();
    if (runtime == nullptr) {
        std::cerr << "capsid-worker: JS_NewRuntime failed" << std::endl;
        return 1;
    }
    JS_SetMemoryLimit(runtime, kCompileJsHeapLimitBytes);
    JS_SetMaxStackSize(runtime, kCompileJsStackLimitBytes);
    JSContext* ctx = JS_NewContext(runtime);
    if (ctx == nullptr) {
        JS_FreeRuntime(runtime);
        std::cerr << "capsid-worker: JS_NewContext failed" << std::endl;
        return 1;
    }
    JS_SetModuleLoaderFunc(runtime, nullptr, compile_placeholder_module_loader, nullptr);

    // Register source buffer as immutable BEFORE JS_Eval so js_func_materialize_source
    // keeps b->source pointing into source[] (0 js_strndup copies) and JS_WriteObject
    // emits compact (source_len, source_offset) entries via JS_WRITE_OBJ_SOURCE_OFFSETS.
    QJS_SetImmutableSource(runtime, reinterpret_cast<const char*>(source.data()), source_size);

    JSValue module = JS_Eval(ctx, reinterpret_cast<const char*>(source.data()), source_size,
                             source_name.c_str(), JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    if (JS_IsException(module)) {
        JSValue exc = JS_GetException(ctx);
        const char* msg = JS_ToCString(ctx, exc);
        if (msg != nullptr) {
            const std::size_t msg_len = std::strlen(msg);
            const std::size_t capped = msg_len > 4096U ? 4096U : msg_len;
            std::cerr.write(msg, static_cast<std::streamsize>(capped));
            std::cerr << '\n';
            JS_FreeCString(ctx, msg);
        } else {
            std::cerr << "capsid-worker: module compile failed" << std::endl;
        }
        JS_FreeValue(ctx, exc);
        JS_FreeContext(ctx);
        JS_FreeRuntime(runtime);
        return 1;
    }

    std::size_t bc_len = 0;
    std::uint8_t* bc =
        JS_WriteObject(ctx, &bc_len, module, JS_WRITE_OBJ_BYTECODE | JS_WRITE_OBJ_SOURCE_OFFSETS);
    JS_FreeValue(ctx, module);
    if (bc == nullptr || bc_len == 0) {
        if (bc != nullptr) {
            js_free(ctx, bc);
        }
        JS_FreeContext(ctx);
        JS_FreeRuntime(runtime);
        std::cerr << "capsid-worker: JS_WriteObject failed" << std::endl;
        return 1;
    }

    const std::size_t written = std::fwrite(bc, 1, bc_len, stdout);
    const bool flush_ok = std::fflush(stdout) == 0;
    js_free(ctx, bc);
    JS_FreeContext(ctx);
    JS_FreeRuntime(runtime);
    if (written != bc_len || !flush_ok) {
        std::cerr << "capsid-worker: failed to write bytecode to stdout" << std::endl;
        return 1;
    }
    return 0;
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
    std::int64_t borrowed_source_handle = -1;
    std::uint64_t borrowed_source_size = 0;
    bool has_source_fd = false;
    bool has_source_len = false;
    bool compile_module_mode = false;
    bool compile_strict_sandbox = false;
    std::string compile_source_name;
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
    const auto parse_source_handle_value = [&borrowed_source_handle](const char* raw) -> bool {
#if defined(_WIN32)
        // P1-3: a CreateFileMapping Section HANDLE is NOT a CRT descriptor;
        // preserve the raw 64-bit HANDLE value without calling _open_osfhandle().
        unsigned long long handle_value = 0;
        if (!parse_non_negative_u64(raw, &handle_value) || handle_value == 0 ||
            handle_value >
                static_cast<unsigned long long>(std::numeric_limits<std::int64_t>::max())) {
            return false;
        }
        borrowed_source_handle = static_cast<std::int64_t>(handle_value);
        return true;
#else
        int fd_value = -1;
        if (!parse_non_negative_fd(raw, &fd_value)) {
            return false;
        }
        borrowed_source_handle = static_cast<std::int64_t>(fd_value);
        return true;
#endif
    };
    const auto parse_source_len_value = [&borrowed_source_size](const char* raw) -> bool {
        unsigned long long size_value = 0;
        if (!parse_non_negative_u64(raw, &size_value) || size_value == 0 ||
            size_value > kMaxCompileSourceBytes) {
            return false;
        }
        borrowed_source_size = static_cast<std::uint64_t>(size_value);
        return true;
    };
    for (int i = 1; i < argc; ++i) {
        const char* arg = argv[i];
        if (std::strcmp(arg, "--compile-module") == 0) {
            compile_module_mode = true;
        } else if (std::strcmp(arg, "--source-name") == 0) {
            if (i + 1 >= argc) {
                std::cerr << "capsid-worker: missing value for --source-name" << std::endl;
                return 2;
            }
            compile_source_name = argv[++i];
        } else if (std::strncmp(arg, "--source-name=", 14) == 0) {
            compile_source_name = arg + 14;
        } else if (std::strcmp(arg, "--strict-sandbox") == 0) {
            compile_strict_sandbox = true;
        } else if (std::strcmp(arg, "--ipc-fd") == 0) {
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
        } else if (std::strcmp(arg, "--source-fd") == 0) {
            if (i + 1 >= argc || !parse_source_handle_value(argv[++i])) {
                std::cerr << "capsid-worker: invalid value for --source-fd" << std::endl;
                return 2;
            }
            has_source_fd = true;
        } else if (std::strncmp(arg, "--source-fd=", 12) == 0) {
            if (!parse_source_handle_value(arg + 12)) {
                std::cerr << "capsid-worker: invalid value for --source-fd" << std::endl;
                return 2;
            }
            has_source_fd = true;
        } else if (std::strcmp(arg, "--source-len") == 0) {
            if (i + 1 >= argc || !parse_source_len_value(argv[++i])) {
                std::cerr << "capsid-worker: invalid value for --source-len" << std::endl;
                return 2;
            }
            has_source_len = true;
        } else if (std::strncmp(arg, "--source-len=", 13) == 0) {
            if (!parse_source_len_value(arg + 13)) {
                std::cerr << "capsid-worker: invalid value for --source-len" << std::endl;
                return 2;
            }
            has_source_len = true;
        } else if (std::strcmp(arg, "--close-stdio") == 0) {
            close_stdio = true;
        } else {
            std::cerr << "capsid-worker: unknown argument: " << arg << std::endl;
            return 2;
        }
    }
    if (compile_module_mode) {
        if (ipc_fd >= 0 || network_namespace_fd >= 0 || has_source_fd || has_source_len) {
            std::cerr << "capsid-worker: --compile-module cannot be combined with worker IPC flags"
                      << std::endl;
            return 2;
        }
        return run_compile_module(compile_source_name, compile_strict_sandbox);
    }
    if (has_source_fd != has_source_len) {
        std::cerr << "capsid-worker: --source-fd and --source-len must be provided together"
                  << std::endl;
        return 2;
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

#if defined(_WIN32)
    close_unrelated_descriptors(ipc_fd, network_namespace_fd, -1);
#else
    close_unrelated_descriptors(ipc_fd, network_namespace_fd,
                                has_source_fd ? static_cast<int>(borrowed_source_handle) : -1);
#endif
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
    return capsid_run_worker(ipc_fd, network_namespace_fd, borrowed_source_handle,
                             borrowed_source_size, io);
}

#if !defined(CAPSID_WORKER_CUSTOM_ENTRY)
int main(int argc, char** argv) { return capsid_worker_main(argc, argv, nullptr); }
#endif
