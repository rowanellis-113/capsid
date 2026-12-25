#include "worker/worker_runtime_internal.h"
#include "build_identity.h"
#include "common/node_builtin_modules.h"
#include "worker/lazy_global.h"
#include "worker/node_crypto.h"

#if defined(_WIN32)
#define WORKERLET_FS_ISREG(mode) (((mode) & _S_IFREG) != 0)
#define WORKERLET_FS_ISDIR(mode) (((mode) & _S_IFDIR) != 0)
#else
#define WORKERLET_FS_ISREG(mode) (S_ISREG(mode))
#define WORKERLET_FS_ISDIR(mode) (S_ISDIR(mode))
#endif

namespace workerlet {
namespace worker {

namespace {

#if defined(WORKERLET_DEBUGGER_ENABLED) && WORKERLET_DEBUGGER_ENABLED && defined(QJS_DEBUGGER)
static bool generate_csprng_uuid_v4(std::string* out) {
    if (!out) {
        return false;
    }
    uint8_t bytes[16];
    if (uv_random(NULL, NULL, bytes, sizeof(bytes), 0, NULL) != 0) {
        return false;
    }
    bytes[6] = static_cast<uint8_t>((bytes[6] & 0x0Fu) | 0x40u);
    bytes[8] = static_cast<uint8_t>((bytes[8] & 0x3Fu) | 0x80u);
    char buf[37];
    std::snprintf(buf, sizeof(buf),
                  "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", bytes[0],
                  bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7], bytes[8],
                  bytes[9], bytes[10], bytes[11], bytes[12], bytes[13], bytes[14], bytes[15]);
    out->assign(buf, 36);
    return workerlet::protocol::is_valid_uuid_v4(*out);
}
#endif

// Pre-sandbox resolver pool warm-up. Strict sandboxes deny clone, while
// uv_getaddrinfo creates its process-global libuv worker threads on first
// submission; the first fetch would otherwise abort the process after the
// sandbox is installed. This blocks until one "localhost" lookup completes,
// so the pool threads are guaranteed to exist before apply_sandbox() runs.
void warm_resolve_callback(uv_getaddrinfo_t* request, int status, struct addrinfo* result) {
    (void)status;
    *static_cast<int*>(request->data) = 1;
    if (result != NULL) {
        uv_freeaddrinfo(result);
    }
}

void warm_work_noop_cb(uv_work_t* req) { (void)req; }

void warm_work_after_cb(uv_work_t* req, int status) {
    (void)status;
    *static_cast<int*>(req->data) = 1;
}

/*
 * Preserve short responses and the first 64 KiB of long streams exactly.
 * Profiling showed that earlier coalescing regressed 16/64 KiB L2 latency,
 * while bounded 16 KiB batches after this prefix reduce host-side frame/CGo
 * amplification for 128 KiB streams. These are worker-private copies: IPC
 * credit is charged when bytes are accepted and the public wire protocol is
 * unchanged.
 */
const size_t kStorageNamespaceQuota = 64u * 1024u;
const size_t kStorageEntryLimit = 256u;
const size_t kStorageKeyLimit = 256u;
const size_t kStorageValueLimit = 16u * 1024u;
// Consumed by the workerlet:fs permission module on Linux, macOS and Windows.
const size_t kFsFileLimit = 1024u * 1024u;
const size_t kFsDirectoryEntryLimit = 1024u;

#if defined(_WIN32)
// Windows fs paths use the canonical drive-letter absolute form
// (C:/dir/file). Backslashes are accepted on input but normalized away, so
// the policy compiler, capability policy and worker compare one canonical
// string. Only drive-letter absolute paths are supported; UNC paths and
// drive-relative paths fail closed.
bool normalize_windows_fs_path(const std::string& input, std::string* normalized) {
    if (input.size() < 3 || !std::isalpha(static_cast<unsigned char>(input[0])) ||
        input[1] != ':' || (input[2] != '/' && input[2] != '\\')) {
        return false;
    }
    std::vector<std::string> components;
    std::size_t start = 3;
    while (start <= input.size()) {
        const std::size_t end = input.find_first_of("/\\", start);
        const std::size_t component_end = end == std::string::npos ? input.size() : end;
        const std::string component = input.substr(start, component_end - start);
        if (component.empty() || component == ".") {
            // Repeated separators normalize away.
        } else if (component == "..") {
            if (components.empty()) {
                return false;
            }
            components.pop_back();
        } else {
            components.push_back(component);
        }
        if (component_end == input.size()) {
            break;
        }
        start = component_end + 1;
    }
    std::string out;
    out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(input[0]))));
    out += ":/";
    for (std::size_t index = 0; index < components.size(); ++index) {
        if (index != 0) {
            out.push_back('/');
        }
        out += components[index];
    }
    *normalized = std::move(out);
    return true;
}

std::wstring windows_fs_wide(const std::string& utf8) {
    const int size =
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.c_str(), -1, nullptr, 0);
    if (size <= 0) {
        return {};
    }
    std::wstring wide(static_cast<std::size_t>(size - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.c_str(), -1, &wide[0], size);
    return wide;
}

std::string windows_fs_utf8(const std::wstring& wide) {
    const int size =
        WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (size <= 0) {
        return {};
    }
    std::string utf8(static_cast<std::size_t>(size - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, &utf8[0], size, nullptr, nullptr);
    return utf8;
}

// Opens a canonical Windows fs path without following any reparse point.
// directory=true opens a directory handle, otherwise a read-only file
// handle. On success the returned CRT fd owns the handle.
int open_windows_read_path(const std::string& canonical_path, bool directory) {
    std::string normalized;
    if (!normalize_windows_fs_path(canonical_path, &normalized)) {
        errno = EINVAL;
        return -1;
    }
    std::wstring wide = windows_fs_wide(normalized);
    if (wide.empty()) {
        errno = EINVAL;
        return -1;
    }
    for (wchar_t& character : wide) {
        if (character == L'/') {
            character = L'\\';
        }
    }
    std::wstring current = wide.substr(0, 3);
    const DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    const auto reject_reparse = [](HANDLE handle) -> bool {
        FILE_ATTRIBUTE_TAG_INFO attributes = {};
        if (!GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &attributes,
                                          sizeof(attributes))) {
            return true;
        }
        return (attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    };
    HANDLE dir_handle =
        CreateFileW(current.c_str(), FILE_LIST_DIRECTORY, share, nullptr, OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (dir_handle == INVALID_HANDLE_VALUE) {
        errno = GetLastError() == ERROR_PATH_NOT_FOUND || GetLastError() == ERROR_FILE_NOT_FOUND
                    ? ENOENT
                    : EACCES;
        return -1;
    }
    if (reject_reparse(dir_handle)) {
        CloseHandle(dir_handle);
        errno = ELOOP;
        return -1;
    }
    std::size_t begin = 3;
    while (begin < wide.size()) {
        const std::size_t end = wide.find(L'\\', begin);
        const bool last = end == std::wstring::npos;
        const std::wstring component = wide.substr(begin, last ? std::wstring::npos : end - begin);
        if (component.empty()) {
            break;
        }
        if (!current.empty() && current.back() != L'\\') {
            current.push_back(L'\\');
        }
        current += component;
        const HANDLE next =
            CreateFileW(current.c_str(), last && !directory ? GENERIC_READ : FILE_LIST_DIRECTORY,
                        share, nullptr, OPEN_EXISTING,
                        (last && !directory ? FILE_ATTRIBUTE_NORMAL : FILE_FLAG_BACKUP_SEMANTICS) |
                            FILE_FLAG_OPEN_REPARSE_POINT,
                        nullptr);
        if (next == INVALID_HANDLE_VALUE) {
            const DWORD saved = GetLastError();
            CloseHandle(dir_handle);
            errno =
                saved == ERROR_PATH_NOT_FOUND || saved == ERROR_FILE_NOT_FOUND ? ENOENT : EACCES;
            return -1;
        }
        if (reject_reparse(next)) {
            CloseHandle(next);
            CloseHandle(dir_handle);
            errno = ELOOP;
            return -1;
        }
        if (!last) {
            CloseHandle(dir_handle);
            dir_handle = next;
            begin = end + 1;
            continue;
        }
        CloseHandle(dir_handle);
        const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(next), _O_RDONLY | _O_BINARY);
        if (fd < 0) {
            CloseHandle(next);
            errno = EMFILE;
            return -1;
        }
        return fd;
    }
    // The canonical path was a drive root.
    const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(dir_handle), _O_RDONLY | _O_BINARY);
    if (fd < 0) {
        CloseHandle(dir_handle);
        errno = EMFILE;
        return -1;
    }
    return fd;
}

bool list_windows_directory(const std::string& canonical_path, std::vector<std::string>* entries) {
    const int fd = open_windows_read_path(canonical_path, true);
    if (fd < 0) {
        return false;
    }
    const HANDLE handle = reinterpret_cast<HANDLE>(_get_osfhandle(fd));
    const DWORD needed =
        GetFinalPathNameByHandleW(handle, nullptr, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (needed == 0) {
        _close(fd);
        errno = EIO;
        return false;
    }
    std::wstring directory(needed, L'\0');
    const DWORD written = GetFinalPathNameByHandleW(handle, &directory[0], needed,
                                                    FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (written == 0 || written > needed) {
        _close(fd);
        errno = EIO;
        return false;
    }
    directory.resize(written);
    _close(fd);
    if (!directory.empty() && directory.back() != L'\\') {
        directory.push_back(L'\\');
    }
    directory.push_back(L'*');
    WIN32_FIND_DATAW find_data = {};
    const HANDLE find = FindFirstFileW(directory.c_str(), &find_data);
    if (find == INVALID_HANDLE_VALUE) {
        errno = GetLastError() == ERROR_FILE_NOT_FOUND ? 0 : EIO;
        return false;
    }
    do {
        if (std::wcscmp(find_data.cFileName, L".") == 0 ||
            std::wcscmp(find_data.cFileName, L"..") == 0) {
            continue;
        }
        std::string name = windows_fs_utf8(find_data.cFileName);
        if (name.empty()) {
            FindClose(find);
            errno = EINVAL;
            return false;
        }
        entries->push_back(std::move(name));
    } while (FindNextFileW(find, &find_data) != 0);
    const DWORD saved = GetLastError();
    FindClose(find);
    if (saved != ERROR_NO_MORE_FILES) {
        errno = EIO;
        return false;
    }
    return true;
}
#endif

bool is_utility_module(const char* name) {
    static const char* const modules[] = {"workerlet:assert",  "workerlet:getopts",
                                          "workerlet:hashing", "workerlet:ipaddr",
                                          "workerlet:utils",   "workerlet:uuid"};
    if (!name) {
        return false;
    }
    for (size_t index = 0; index < sizeof(modules) / sizeof(modules[0]); ++index) {
        if (std::strcmp(name, modules[index]) == 0) {
            return true;
        }
    }
    return false;
}

const char* utility_implementation_module(const char* name) {
    struct Mapping {
        const char* public_name;
        const char* implementation_name;
    };
    static const Mapping mappings[] = {
        {"workerlet:assert", "tjs:assert"},   {"workerlet:getopts", "tjs:getopts"},
        {"workerlet:hashing", "tjs:hashing"}, {"workerlet:ipaddr", "tjs:ipaddr"},
        {"workerlet:utils", "tjs:utils"},     {"workerlet:uuid", "tjs:uuid"}};
    for (size_t index = 0; index < sizeof(mappings) / sizeof(mappings[0]); ++index) {
        if (name && std::strcmp(name, mappings[index].public_name) == 0) {
            return mappings[index].implementation_name;
        }
    }
    return NULL;
}

} // namespace

WorkerRuntime* WorkerRuntime::g_worker = NULL;

WorkerRuntime::WorkerRuntime(int fd, int network_namespace_fd, int64_t borrowed_source_handle,
                             uint64_t borrowed_source_size, int64_t tls_ca_handle,
                             const WorkerCoreIo* io)
    : binding_streams_(&binding_ledger_), binding_handles_(&binding_ledger_), fd_(fd),
      network_namespace_fd_(network_namespace_fd), io_(io), runtime_(NULL), ctx_(NULL),
      poll_started_(false), deadline_timer_initialized_(false), deadline_timer_started_(false),
      poll_events_(0), pump_in_progress_(false), diag_samples_(0), flush_syscall_samples_(0),
      flush_syscall_total_(0), bridge_calls_(0), bridge_us_(0), diag_enabled_(false),
      current_phase_(WorkerPhase::kIdle), phase_counts_(), phase_samples_(0), shutting_down_(false),
      bundle_is_trusted_bytecode_(false), bundle_name_("workerlet:app/main"),
      bootstrapping_binding_runtime_(false), application_handler_(JS_UNDEFINED),
      application_handler_this_(JS_UNDEFINED), begin_request_(JS_UNDEFINED),
      request_chunk_(JS_UNDEFINED), request_end_(JS_UNDEFINED), cancel_request_(JS_UNDEFINED),
      handle_slow_result_(JS_UNDEFINED), fail_fast_request_(JS_UNDEFINED),
      settle_js_request_(JS_UNDEFINED), intrinsic_promise_then_(JS_UNDEFINED),
      intrinsic_promise_resolve_(JS_UNDEFINED), intrinsic_promise_ctor_(JS_UNDEFINED),
      intrinsic_promise_proto_(JS_UNDEFINED), intrinsic_promise_species_getter_(JS_UNDEFINED),
      intrinsic_function_proto_(JS_UNDEFINED), intrinsic_func_has_instance_(JS_UNDEFINED),
      attach_stream_reader_(JS_UNDEFINED), is_fetch_channel_stream_(JS_UNDEFINED),
      fetch_channel_stream_state_(JS_UNDEFINED), fetch_channel_stream_flag_(nullptr),
      native_stream_get_reader_(JS_UNDEFINED), native_stream_read_(JS_UNDEFINED),
      readable_stream_proto_(JS_UNDEFINED), wrapped_stream_get_reader_(JS_UNDEFINED),
      default_reader_proto_(JS_UNDEFINED), wrapped_reader_read_(JS_UNDEFINED),
      close_event_sources_(JS_UNDEFINED), clear_user_timing_scope_(JS_UNDEFINED),
      atom_then_(JS_ATOM_NULL), atom_constructor_(JS_ATOM_NULL), atom_symbol_species_(JS_ATOM_NULL),
      atom_symbol_has_instance_(JS_ATOM_NULL), atom_done_(JS_ATOM_NULL), atom_value_(JS_ATOM_NULL),
      atom_read_(JS_ATOM_NULL), atom_get_reader_(JS_ATOM_NULL), atom_cancelled_(JS_ATOM_NULL),
      atom_response_reader_(JS_ATOM_NULL), stream_pump_class_id_(0), execution_context_class_id_(0),
      execution_context_proto_(JS_UNDEFINED), execution_context_ctor_(JS_UNDEFINED),
      module_worker_env_(JS_UNDEFINED), microtask_error_reporter_(JS_UNDEFINED),
      next_token_generation_(0), current_token_(NULL), poisoned_(false), poison_reason_(NULL),
      poison_started_ns_(0), poison_deadline_ns_(0), poison_triggers_(0),
      poison_exit_started_(false), reclaim_pending_(false), gc_skipped_since_settle_(false),
      pending_memory_metrics_(0), retained_refs_(0), interrupted_request_id_(0),
      audit_window_started_ns_(0), audit_window_count_(0), audit_repeat_count_(0),
      borrowed_source_handle_(borrowed_source_handle), borrowed_source_size_(borrowed_source_size),
      tls_ca_handle_(tls_ca_handle),
#if defined(__APPLE__)
      darwin_mem_check_ticks_(0),
#endif
      ro_source_base_(nullptr), ro_source_len_(0), denied_module_() {
    std::memset(&poll_, 0, sizeof(poll_));
    std::memset(&deadline_timer_, 0, sizeof(deadline_timer_));
    std::memset(&binding_shutdown_timer_, 0, sizeof(binding_shutdown_timer_));
    responses_.reserve(128);
    head_frame_scratch_.payload.reserve(512);
    incoming_frame_scratch_.payload.reserve(1024);
    request_header_views_scratch_.reserve(32);
    token_registry_.reserve(128);
    http_tokens_by_request_id_.reserve(128);
}

WorkerRuntime::~WorkerRuntime() {
    destroying_runtimes_ = true;
    if (ctx_) {
        clear_connections();
        for (ResponseMap::iterator it = responses_.begin(); it != responses_.end(); ++it) {
            reject_pending(it->second, "worker shutting down");
        }
        free_bridge_functions();
    }
    // §7.6: free every pending binding call, stream, and handle before runtimes go.
    teardown_all_binding_handles(false);
    teardown_all_binding_streams();
    for (std::map<uint64_t, PendingBindingCall>::iterator it = pending_binding_calls_.begin();
         it != pending_binding_calls_.end(); ++it) {
        self_finish_binding_call(it->second);
    }
    pending_binding_calls_.clear();
    binding_ledger_.clear();
    teardown_inspector_sessions();
    binding_scheduler_.detach();
    binding_scheduler_.clear_queues();
    // §7.5: free every Binding Runtime before the User runtime, so its
    // handles close on the shared loop while the User runtime still
    // owns the loop. Runtimes are freed in reverse creation order.
    for (size_t index = binding_tables_.size(); index > 0; --index) {
        release_binding_table(&binding_tables_[index - 1]);
    }
    binding_tables_.clear();
    release_binding_call_scope(current_binding_call_scope_);
    current_binding_call_scope_ = NULL;
    if (ctx_) {
        JS_FreeValue(ctx_, binding_init_stats_fn_);
        binding_init_stats_fn_ = JS_UNDEFINED;
        free_binding_js_bridge(ctx_, &user_binding_bridge_);
        workerlet::free_binding_rpc_intrinsics(ctx_, &user_binding_intrinsics_);
    }
    if (runtime_) {
        // §7.5: close workerlet-owned loop handles before the txiki
        // runtime frees the loop. TJS_Run can return through paths
        // that never called shutdown() — a job exception stops the
        // runtime from tjs__drain_microtasks (upstream fatal
        // behavior), and the poisoned worker's rejection jobs throw
        // "worker poisoned" from native entry points. TJS_FreeRuntime
        // then finds poll_/deadline_timer_ still open, uv_loop_close
        // fails on the non-internal handles, and debug builds abort
        // on the assertion. shutdown() is idempotent, so the normal
        // exit paths (EOF/poison drain) are unaffected.
        shutdown();
        for (ResponseMap::iterator it = responses_.begin(); it != responses_.end(); ++it) {
            if (it->second.fast_request_signal != nullptr) {
                it->second.fast_request_signal->mark_settled();
                it->second.fast_request_signal = nullptr;
            }
        }
        TJS_FreeRuntime(runtime_);
        // NC-P0-2: release WorkerNodeCompatState only AFTER TJS_FreeRuntime has
        // drained all uv_work_t async KDF callbacks and finalized JS closures.
        node_compat_.reset();
        // §7.5: a poison exit can leave registry tokens behind — refs
        // held by parked JS continuations are never released, because
        // the job machinery does not fire release hooks for values
        // freed by the runtime teardown. The JS side is gone by now;
        // free the survivors. A token released during teardown has
        // already removed itself from the registry.
        http_tokens_by_request_id_.clear();
        for (auto it = token_registry_.begin(); it != token_registry_.end(); ++it) {
            RequestToken* token = it->second;
            token->registered = false;
            delete token;
        }
        token_registry_.clear();
        active_connection_tokens_ = 0;
        while (retired_connection_tokens_) {
            RequestToken* token = retired_connection_tokens_;
            retired_connection_tokens_ = token->retired_next;
            delete token;
        }
    }
    token_pool_.clear();
    workerlet::clear_binding_descriptors(&bindings_);
    startup_state_.clear_sensitive_and_release();
    release_borrowed_source();
    close_tls_ca_handle();
    if (fd_ >= 0) {
        close(fd_);
    }
    if (g_worker == this) {
        g_worker = NULL;
    }
}

int WorkerRuntime::run() {
    if (!read_startup(false)) {
        return 1;
    }
    // §4.3 startup order: every LOAD_BINDING and the App bundle are
    // received (as bounded bytes, no JavaScript) before the sandbox
    // installs, so Binding sandbox profiles can widen the worker's
    // kernel-level union.
    if (!read_startup(true)) {
        return 1;
    }
    // §7.2: zero LOAD_BINDING keeps the exact single-runtime path — an
    // empty list allocates nothing beyond the vector itself. Move
    // descriptors directly so plaintext secret buffers are never copied.
    bindings_ = startup_state_.take_bindings();
    inspector_enabled_ = (config_.host_capabilities & workerlet::protocol::kCapInspector) != 0;
    if (inspector_enabled_) {
#if !(defined(WORKERLET_DEBUGGER_ENABLED) && WORKERLET_DEBUGGER_ENABLED && defined(QJS_DEBUGGER))
        send_error(0, "debugger is disabled in this worker build");
        flush_blocking();
        return 1;
#else
        inspector_config_ = startup_state_.inspector_config();
        if (bundle_is_trusted_bytecode_ &&
            inspector_config_.app_mode == workerlet::protocol::kInspectorAppBrk) {
            send_error(0, "cannot use --inspect-brk with stripped bytecode (.qjsb)");
            flush_blocking();
            return 1;
        }
#endif
    }
    // §7.3: compile the per-Binding policies before any JavaScript
    // runs. The User policy stays exactly as the HELLO compiled it;
    // Binding grants can never widen it.
    std::string binding_policy_error;
    if (!binding_policies_.configure(bindings_, &binding_policy_error)) {
        send_error(0, std::string("binding policy setup failed: ") + binding_policy_error);
        flush_blocking();
        return 1;
    }

    workerlet::SandboxConfig sandbox_config;
    sandbox_config.address_space_limit = config_.process_memory_limit;
    sandbox_config.file_descriptor_limit = config_.file_descriptor_limit;
    sandbox_config.strict = config_.strict_sandbox;
    sandbox_config.inspector_enabled = inspector_enabled_;
    sandbox_config.required_features = config_.sandbox_required_features;
    sandbox_config.preinstalled_features = config_.preinstalled_sandbox_features;
    sandbox_config.network_namespace_fd = network_namespace_fd_;
    if (config_.capability_policy.module_decision("workerlet:fs") == workerlet::kModuleGranted) {
        const std::vector<workerlet::CapabilityPolicy::Rule>& rules =
            config_.capability_policy.rules();
        for (std::vector<workerlet::CapabilityPolicy::Rule>::const_iterator rule = rules.begin();
             rule != rules.end(); ++rule) {
            if (rule->action == WORKERLET_PERMISSION_ALLOW &&
                rule->permission == WORKERLET_PERMISSION_READ) {
                sandbox_config.read_only_paths.push_back(rule->resource);
            }
        }
    }
    // §4.2: the process-level sandbox is the union of the User
    // requirements and every Binding's profile. Profiles never widen
    // the per-origin Native gates compiled above.
    for (std::vector<workerlet::WorkerBindingDescriptor>::const_iterator binding =
             bindings_.begin();
         binding != bindings_.end(); ++binding) {
        sandbox_config.binding_profiles.insert(sandbox_config.binding_profiles.end(),
                                               binding->profiles.begin(), binding->profiles.end());
    }
    // Binding fs paths enter the process-level Landlock union; the
    // per-origin Native gates stay authoritative.
    for (std::vector<workerlet::WorkerBindingDescriptor>::const_iterator binding =
             bindings_.begin();
         binding != bindings_.end(); ++binding) {
        sandbox_config.binding_read_paths.insert(sandbox_config.binding_read_paths.end(),
                                                 binding->fs_read.begin(), binding->fs_read.end());
        sandbox_config.binding_write_paths.insert(sandbox_config.binding_write_paths.end(),
                                                  binding->fs_write.begin(),
                                                  binding->fs_write.end());
    }
    uint32_t sandbox_features = 0;
    uint32_t sandbox_landlock_abi = 0;
    uint32_t sandbox_seccomp_mode = 0;
    const std::string sandbox_namespace_identity =
        workerlet::network_namespace_identity(network_namespace_fd_);
    if (network_namespace_fd_ >= 0 && sandbox_namespace_identity.empty()) {
        send_error(0, "sandbox setup failed: network namespace identity unavailable");
        flush_blocking();
        return 1;
    }
    const workerlet::WorkerStartupCapabilities startup_caps =
        workerlet::evaluate_worker_startup_capabilities(
            config_.egress_policy, config_.legacy_egress_configured, config_.capability_policy,
            bindings_, config_.nodejs_compat_enabled);
    sandbox_config.allow_network_client = startup_caps.any_network_allowed;
    // Configure libuv's process-global threadpool size before the first
    // work submission (respecting any explicit parent UV_THREADPOOL_SIZE):
    // pure compute/in-memory workers use 1 thread (saving 3 idle stacks),
    // while workers with outbound network or FS (User or Trusted Binding)
    // default to 2 so slow blocking DNS cannot head-of-line block
    // SubtleCrypto or Binding core.fs jobs.
    if (std::getenv("UV_THREADPOOL_SIZE") == NULL) {
        const char* pool_size_str = startup_caps.default_uv_threadpool_size == 1 ? "1" : "2";
#if defined(_WIN32)
        (void)_putenv_s("UV_THREADPOOL_SIZE", pool_size_str);
#else
        (void)setenv("UV_THREADPOOL_SIZE", pool_size_str, 0);
#endif
    }
    // libuv's process-global work pool creates its threads on first
    // submission and aborts the process when creation fails; the strict
    // sandbox denies clone, so warm the pool before apply_sandbox().
    // Only run uv_getaddrinfo("localhost") to prime glibc NSS when User
    // egress OR any Trusted Binding allows outbound network; otherwise
    // use a zero-NSS no-op uv_queue_work barrier to avoid dirtying NSS
    // pages.
    if (config_.strict_sandbox) {
        uv_loop_t warm_loop;
        int warm_done = 0;
        if (uv_loop_init(&warm_loop) == 0) {
            if (startup_caps.any_network_allowed) {
                uv_getaddrinfo_t warm_req;
                struct addrinfo hints;
                memset(&hints, 0, sizeof(hints));
                hints.ai_family = AF_UNSPEC;
                hints.ai_socktype = SOCK_STREAM;
                hints.ai_flags = AI_ADDRCONFIG | AI_V4MAPPED;
                warm_req.data = &warm_done;
                if (uv_getaddrinfo(&warm_loop, &warm_req, warm_resolve_callback, "localhost", NULL,
                                   &hints) == 0) {
                    while (warm_done == 0 && uv_run(&warm_loop, UV_RUN_ONCE) != 0) {
                    }
                }
            } else {
                uv_work_t warm_work;
                warm_work.data = &warm_done;
                if (uv_queue_work(&warm_loop, &warm_work, warm_work_noop_cb, warm_work_after_cb) ==
                    0) {
                    while (warm_done == 0 && uv_run(&warm_loop, UV_RUN_ONCE) != 0) {
                    }
                }
            }
            uv_loop_close(&warm_loop);
        }
    }
    std::string source_map_error;
    if (!map_borrowed_source(&source_map_error)) {
        send_error(0, std::string("borrowed source mapping failed: ") + source_map_error);
        flush_blocking();
        return 1;
    }
    std::string ca_load_error;
    if (!preload_tls_ca_bundle(&ca_load_error)) {
        send_error(0, std::string("TLS CA bundle preload failed: ") + ca_load_error);
        flush_blocking();
        return 1;
    }
    std::string sandbox_error;
    if (!workerlet::apply_sandbox(sandbox_config, &sandbox_features, &sandbox_landlock_abi,
                                  &sandbox_seccomp_mode, &sandbox_error)) {
        send_error(0, std::string("sandbox setup failed: ") + sandbox_error);
        flush_blocking();
        return 1;
    }

    TJSRunOptions options;
    TJS_DefaultOptions(&options);
    options.mem_limit = static_cast<int>(
        std::min(config_.js_heap_limit, static_cast<uint64_t>(std::numeric_limits<int>::max())));
    options.stack_size = config_.js_stack_size;
    options.skip_run_main = true;
    options.bootstrap = bootstrap;
    options.bootstrap_opaque = this;

    g_worker = this;
    const char* diag_env = std::getenv("WORKERLET_PERF_DIAG");
    diag_enabled_ = diag_env != NULL && std::strcmp(diag_env, "1") == 0;
    runtime_ = TJS_NewRuntimeOptions(&options);
    if (!runtime_ || !ctx_) {
        send_error(0, "worker runtime initialization failed after sandbox installation");
        flush_blocking();
        return 1;
    }
    JS_SetInterruptHandler(JS_GetRuntime(ctx_), interrupt_handler, this);
    JSJobContextHooks job_hooks;
    job_hooks.capture = job_capture_hook;
    job_hooks.enter = job_enter_hook;
    job_hooks.leave = job_leave_hook;
    job_hooks.release = job_release_hook;
    JS_SetJobContextHooks(JS_GetRuntime(ctx_), &job_hooks, this);
    JS_SetJobContextCanRunHook(JS_GetRuntime(ctx_), connection_job_can_run, this);
    JSPromiseContextHooks promise_hooks;
    promise_hooks.capture = promise_scope_capture;
    promise_hooks.enter = promise_scope_enter;
    promise_hooks.leave = job_leave_hook;
    promise_hooks.release = promise_scope_release;
    promise_hooks.can_run = promise_scope_can_run;
    promise_hooks.same_context = promise_scope_matches;
    JS_SetPromiseContextHooks(JS_GetRuntime(ctx_), &promise_hooks, this);
    JS_SetJobHardUnwindHook(JS_GetRuntime(ctx_), user_job_hard_unwind_hook, this);
    // §7.2: the same four hooks drive the txiki-layer async context so
    // native resources (timers, httpclient, webcrypto ops) capture the
    // owning token across libuv callbacks and re-enter it when their
    // callbacks fire.
    TJSAsyncContextHooks async_ctx_hooks;
    async_ctx_hooks.capture = async_job_capture_hook;
    async_ctx_hooks.enter = job_enter_hook;
    async_ctx_hooks.leave = job_leave_hook;
    async_ctx_hooks.release = async_job_release_hook;
    tjs_set_async_context_hooks(ctx_, &async_ctx_hooks, this);
    TJSAsyncContextControlHooks context_control;
    std::memset(&context_control, 0, sizeof(context_control));
    context_control.can_run = connection_job_can_run;
    context_control.timer_allowed = connection_timer_allowed;
    context_control.checkpoint = connection_checkpoint;
    context_control.top_level_timer_denied = user_top_level_timer_denied;
    tjs_set_async_context_control_hooks(ctx_, &context_control, this);
    tjs_set_timer_exception_hook(ctx_, scoped_timer_exception, this);
    std::string bridge_error;
    if (!load_bridge_functions(&bridge_error)) {
        send_error(0, bridge_error);
        flush_blocking();
        return 1;
    }
    seal_module_loader();
    // §7.5: create the Binding Runtime(s) before inspector attachment so
    // --inspect-brk-binding can register Binding targets and pause on the
    // first Binding module statement before evaluating any user/Binding JS.
    std::string binding_runtime_error;
    if (!init_binding_runtimes(&binding_runtime_error)) {
        send_error(0, std::string("binding runtime setup failed: ") + binding_runtime_error);
        flush_blocking();
        return 1;
    }
#if defined(_WIN32)
    snapshot_win32_baseline_handles();
#endif
    if (inspector_enabled_) {
        std::string inspector_error;
        if (!setup_inspector_before_eval(&inspector_error)) {
            send_error(0, inspector_error);
            flush_blocking();
            return 1;
        }
        if (!run_inspector_startup_barrier(&inspector_error)) {
            if (!inspector_shutdown_prepared_ && !shutting_down_ && !inspector_error.empty()) {
                send_error(0, inspector_error);
                flush_blocking();
            }
            return inspector_shutdown_prepared_ ? 0 : 1;
        }
    }
    if (!load_binding_packages(&binding_runtime_error)) {
        send_error(0, std::string("binding runtime setup failed: ") + binding_runtime_error);
        flush_blocking();
        return 1;
    }
    if (config_.module_worker_present) {
        std::string module_worker_error;
        if (!init_module_worker_runtime(&module_worker_error)) {
            send_error(0, std::string("module worker setup failed: ") + module_worker_error);
            flush_blocking();
            return 1;
        }
    }
    if (config_.nodejs_compat_enabled || config_.service_worker_syntax_enabled) {
        node_compat_.reset(new WorkerNodeCompatState(this));
        std::string compat_error;
        if (config_.nodejs_compat_enabled &&
            !node_compat_->init_nodejs_compat(ctx_, tjs_get_loop(ctx_), &compat_error)) {
            send_error(0, std::string("nodejs_compat setup failed: ") + compat_error);
            flush_blocking();
            return 1;
        }
        if (config_.service_worker_syntax_enabled) {
            if (!config_.module_worker_present) {
                send_error(0, "service_worker_syntax requires kCapModuleWorker tail lifecycle");
                flush_blocking();
                return 1;
            }
            if (!node_compat_->init_service_worker_syntax(ctx_, &compat_error)) {
                send_error(0, std::string("service_worker_syntax setup failed: ") + compat_error);
                flush_blocking();
                return 1;
            }
        }
    }

    const bool allow_eval = config_.capability_policy.engine_operation_allowed("eval");
    QJS_SetAllowDynamicCode(ctx_, allow_eval);
    if (QJS_GetAllowDynamicCode(ctx_) != allow_eval) {
        send_error(0, "worker could not apply the dynamic code policy");
        flush_blocking();
        return 1;
    }

    std::string load_error;
    if (!load_application(&load_error)) {
        if (startup_hard_terminated_ && runtime_) {
            TJS_StopRuntimeMicrotasks(runtime_);
        }
        send_error(0, load_error);
        flush_blocking();
        return 1;
    }
    if (inspector_shutdown_prepared_ || shutting_down_) {
        flush_blocking();
        return 0;
    }
    // A lazy image borrows the IPC bytes through TJS_FreeRuntime.
    if (!bundle_is_trusted_bytecode_) {
        std::vector<uint8_t>().swap(bundle_);
    }

    // Binding RPC v2 (M4A): once both Binding packages and the App bundle
    // have finished module startup, cap per-turn microtasks on User and
    // Binding runtimes so neither runtime can starve its siblings. Zero-
    // Binding workers leave max_jobs_per_turn == 0 (unbounded baseline).
    if (!binding_tables_.empty()) {
        const size_t job_budget = binding_scheduler_.config().max_jobs_per_runtime_turn;
        TJS_SetMaxJobsPerTurn(runtime_, job_budget);
        for (size_t i = 0; i < binding_tables_.size(); ++i) {
            if (binding_tables_[i].runtime != NULL) {
                TJS_SetMaxJobsPerTurn(binding_tables_[i].runtime, job_budget);
            }
        }
    }

    // Reclaim any Property IC slabs allocated during one-shot bootstrap or
    // module initialization before READY so idle worker PSS stays minimal;
    // hot request handlers re-warm lazily after READY.
    JS_PurgePropertyIC(JS_GetRuntime(ctx_));
    for (size_t i = 0; i < binding_tables_.size(); ++i) {
        if (binding_tables_[i].ctx != NULL) {
            JS_PurgePropertyIC(JS_GetRuntime(binding_tables_[i].ctx));
        }
    }

    const std::string binding_profile_digest = workerlet::compute_binding_profile_digest(bindings_);
    workerlet::clear_binding_descriptors(&bindings_);
    startup_state_.clear_sensitive_and_release();

    set_nonblocking();
    if (uv_poll_init(TJS_GetLoop(runtime_), &poll_, fd_) != 0) {
        return 1;
    }
    poll_.data = this;
    poll_started_ = true;
    if (uv_timer_init(TJS_GetLoop(runtime_), &deadline_timer_) != 0) {
        return 1;
    }
    deadline_timer_.data = this;
    deadline_timer_initialized_ = true;
    if (diag_enabled_ || !is_timer_idle()) {
        ensure_deadline_timer_armed();
    }
    update_poll();
    if (top_level_has_user_timing_) {
        clear_user_timing_scope(0);
        top_level_has_user_timing_ = false;
    }
    flush_all_unscoped_binding_user_timing();
    // Reclaim transient bootstrap/module-load cycles, startup IPC parser
    // peak capacity (kLoadBundle / kLoadBindings), and allocator residue
    // strictly in order before advertising READY.
    JS_RunGC(JS_GetRuntime(ctx_));
    for (size_t i = 0; i < binding_tables_.size(); ++i) {
        if (binding_tables_[i].ctx != NULL) {
            JS_RunGC(JS_GetRuntime(binding_tables_[i].ctx));
        }
    }
    parser_.compact_after_startup();
    outbound_.compact_after_startup();
    apply_gc_threshold_floor();
#if defined(__linux__) && defined(__GLIBC__)
    malloc_trim(0);
#endif
    // The READY payload is the 71-byte compatibility ID from the single
    // generated identity source, so a host can compare the running
    // worker against the linked library and the bytecode compiler
    // without trusting either side. sandbox features stay in flags.
    // §4.3: workers with bindings append the sandbox proof; zero
    // binding workers keep the exact baseline payload.
    static_assert(sizeof(WORKERLET_BUILD_COMPATIBILITY_ID) - 1 == 71,
                  "compatibility ID must be sha256: plus 64 hex digits");
    std::vector<uint8_t> ready_payload(
        reinterpret_cast<const std::uint8_t*>(WORKERLET_BUILD_COMPATIBILITY_ID),
        reinterpret_cast<const std::uint8_t*>(WORKERLET_BUILD_COMPATIBILITY_ID) +
            sizeof(WORKERLET_BUILD_COMPATIBILITY_ID) - 1);
    // seccomp_mode/landlock_abi and the namespace identity are filled
    // by the Linux launcher (Binding §7.9); the digest is computed
    // from the canonical profile union either way.
    workerlet::append_ready_proof(&ready_payload, sandbox_features, sandbox_seccomp_mode,
                                  sandbox_landlock_abi, sandbox_namespace_identity,
                                  binding_profile_digest);
    // Channel adapters require the confirmation barrier. Optional
    // fetch metadata is usable only when the Host announces it too;
    // other connections retain ordinary HTTP transport.
    const uint32_t caps = compute_confirmed_capabilities();
    workerlet::protocol::append_u32(&ready_payload, caps);
    workerlet::protocol::append_u32(&ready_payload, 0);
    if (channels_) {
        workerlet::protocol::Frame ready;
        ready.type = workerlet::protocol::kReady;
        ready.flags = sandbox_features;
        ready.payload = ready_payload;
        if (!channels_->commit_local(ready).accepted)
            return 1;
    }
    send_payload(workerlet::protocol::kReady, 0, sandbox_features, ready_payload.data(),
                 ready_payload.size());
    ready_sent_ = true;
    flush_output();

    const int run_result = TJS_Run(runtime_);
    // §7.5: a clean exit — not poisoned and with no response state
    // left (a host EOF with inflight requests legitimately still
    // holds token refs) — must not retain a live continuation on any
    // token. The same discriminator as reclaim_settled_tokens: a
    // token awaiting its tick reclaim (terminal or response already
    // gone, refs == 1, nothing left to resume it) is fine; anything
    // with refs > 1 is a leak. The poison exit path reports its own
    // retained count on POISON EXIT.
    bool token_leak = false;
    if (!poisoned_ && responses_.empty() && connections_.empty() &&
        candidate_tail_groups_.empty() && published_tail_groups_.empty() &&
        pending_tail_terminals_.empty()) {
        // The last response can be followed immediately by Shutdown or
        // host EOF, before the deadline tick performs its scheduled GC.
        // Completed Promise cycles still own captured token references
        // until collected. Collect unreachable values before inspecting
        // those references; live timers/jobs remain reachable and must
        // still fail the unchanged leak check below. Do not run jobs or
        // advance the event loop after the shutdown boundary.
        if (ctx_ != NULL) {
            if (node_compat_) {
                // NC-P0-2: cancel queued async KDF work and release retained
                // RequestTokens / JSValues before GC and the clean-exit leak check.
                node_compat_->shutdown(ctx_);
            }
            tjs_cancel_unreffed_context_timers(ctx_, resource_matches_settled_http_token, this);
        }
        JS_RunGC(JS_GetRuntime(ctx_));
        for (auto it = token_registry_.begin(); it != token_registry_.end(); ++it) {
            const RequestToken* token = it->second;
            const bool response_gone = responses_.find(token->request_id) == responses_.end();
            const bool reclaimable = (token->terminal || response_gone) && token->refs == 1;
            if (!reclaimable) {
                token_leak = true;
            }
        }
        if (!token_leak) {
            // Every survivor now has only its registry reference. Drop
            // that final owner before reporting a successful exit.
            while (!token_registry_.empty()) {
                release_token(token_registry_.begin()->second);
            }
        }
    }
    if (token_leak) {
        std::fprintf(stderr, "TOKEN LEAK on clean exit: retained=%llu\n",
                     static_cast<unsigned long long>(retained_refs_));
        return 1;
    }
    // A poisoned realm or timed-out Binding onShutdown hook is an abnormal
    // Worker termination even when the event loop stopped without a JS exception.
    return (poisoned_ || binding_shutdown_timed_out_) ? 1 : run_result;
}

int WorkerRuntime::bootstrap(TJSRuntime* runtime, JSContext* ctx, void* opaque) {
    StartupGCWindow gc_window(ctx);
    WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
    // Binding v1 §5.1: the Binding Runtime reuses the same bootstrap
    // bytecode for the profile global surface, but must never claim
    // the User runtime pointers or install the User request bridge.
    const bool binding_runtime = self->bootstrapping_binding_runtime_;
    if (!binding_runtime) {
        self->runtime_ = runtime;
        self->ctx_ = ctx;
    }

    JSValue core = TJS_GetInternalCore(runtime);
    if (!self->define_native(ctx, core, "workerletDefineLazyGlobal", js_define_lazy_global, 3) ||
        !self->define_native(ctx, core, "workerletInstallStreamBridge", js_install_stream_bridge,
                             6)) {
        return -1;
    }
    if (binding_runtime) {
        // §4.1: bindings read/write through the raw core.fs module,
        // registered here for the Binding Runtime only and gated per
        // entry point by the binding's FS policy.
        if (workerlet_tjs_install_binding_fs(runtime) != 0) {
            JS_ThrowInternalError(ctx, "failed to install Binding fs module");
            return -1;
        }
        // §3.3: the Binding Runtime has no User request bridge; the
        // bridge natives throw so bootstrap wiring cannot cross the
        // runtime boundary. Fetch limits stay readable (harmless) and
        // workerletInstallBridge becomes a no-op.
        if (!self->define_native(ctx, core, "workerletRequestCredit", js_bridge_forbidden, 2) ||
            !self->define_native(ctx, core, "workerletResponseHead", js_bridge_forbidden, 4) ||
            !self->define_native(ctx, core, "workerletResponseWrite", js_bridge_forbidden, 2) ||
            !self->define_native(ctx, core, "workerletResponseEnd", js_bridge_forbidden, 1) ||
            !self->define_native(ctx, core, "workerletResponseError", js_bridge_forbidden, 2) ||
            !self->define_native(ctx, core, "workerletResponseFinal", js_bridge_forbidden, 5) ||
            !self->define_native(ctx, core, "workerletResponseFixed", js_bridge_forbidden, 5) ||
            !self->define_native(ctx, core, "workerletCompleteResponseFast", js_bridge_forbidden,
                                 3) ||
            !self->define_native(ctx, core, "workerletAttachJsRequestState", js_bridge_forbidden,
                                 1) ||
            !self->define_native(ctx, core, "workerletRequestSettled", js_bridge_forbidden, 1) ||
            !self->define_native(ctx, core, "workerletPumpStreamResponse", js_bridge_forbidden,
                                 3) ||
            !self->install_channel_natives(ctx, core, true) ||
            !self->define_native(ctx, core, "workerletLog", js_log, 2) ||
            !self->define_native(ctx, core, "workerletFetchRequestBodyLimit",
                                 js_fetch_request_body_limit, 0) ||
            !self->define_native(ctx, core, "workerletFetchResponseBodyLimit",
                                 js_fetch_response_body_limit, 0) ||
            !self->define_native(ctx, core, "workerletFixedResponseBodyLimit",
                                 js_fixed_response_body_limit, 0) ||
            !self->define_native(ctx, core, "workerletCurrentRequestId", js_current_request_id,
                                 0) ||
            !self->define_native(ctx, core, "workerletCurrentTimingScope", js_current_timing_scope,
                                 1) ||
            !self->define_native(ctx, core, "workerletWasmDynamicCompileAllowed",
                                 js_wasm_dynamic_compile_allowed, 0) ||
            !self->define_native(ctx, core, "workerletInTopLevelEval", js_in_top_level_eval, 0) ||
            !workerlet::install_encoding_tables(ctx, core) ||
            !workerlet::install_fetch_helpers(ctx, core) ||
            !self->define_native(ctx, core, "workerletInstallBridge", js_install_bridge, 9) ||
            !self->define_native(ctx, core, "workerletInstallBindingBridge",
                                 js_install_binding_bridge, 1)) {
            if (!JS_HasException(ctx)) {
                JS_ThrowInternalError(ctx, "failed to install workerlet binding bootstrap");
            }
            return -1;
        }
        // §7.7: the Binding Runtime's egress gate consults the
        // current binding's policy — never the User policy.
        if (workerlet_tjs_set_cookie_jar_path(runtime, "") != 0 ||
            workerlet_tjs_set_egress_policy(runtime, binding_egress_check, self) != 0 ||
            workerlet_tjs_set_fs_policy(runtime, binding_fs_check, self) != 0 ||
            workerlet_tjs_set_wasm_policy(runtime, wasm_compile_check<true>, sqlite_deadline,
                                          self) != 0 ||
            workerlet_tjs_set_sqlite_deadline(runtime, sqlite_deadline, self) != 0 ||
            workerlet_tjs_set_stdio_policy(runtime, binding_stdio_check, self) != 0 ||
            (!self->tls_ca_pem_blob_.empty() &&
             workerlet_tjs_set_ca_bundle_pem(runtime, self->config_.tls_ca_bundle_path.c_str(),
                                             self->tls_ca_pem_blob_.data(),
                                             self->tls_ca_pem_blob_.size()) != 0)) {
            if (!JS_HasException(ctx)) {
                JS_ThrowInternalError(ctx, "failed to install workerlet binding native gates");
            }
            return -1;
        }
        int bootstrap_result =
            TJS_EvalBytecode(ctx, workerlet__bootstrap, workerlet__bootstrap_size, true);
        if (bootstrap_result == 0) {
            bootstrap_result = TJS_EvalBytecode(ctx, workerlet__binding_bridge,
                                                workerlet__binding_bridge_size, true);
        }
        {
            JSAtom hook_atom = JS_NewAtom(ctx, "workerletInstallBindingBridge");
            JS_DeleteProperty(ctx, core, hook_atom, 0);
            JS_FreeAtom(ctx, hook_atom);
        }
        if (bootstrap_result != 0 || workerlet_tjs_harden_binding_core(runtime) != 0) {
            // Drop host-owned references before txiki tears down the failed runtime.
            free_binding_js_bridge(ctx, &self->pending_binding_bridge_);
            JS_FreeValue(ctx, self->pending_binding_clear_user_timing_scope_);
            self->pending_binding_clear_user_timing_scope_ = JS_UNDEFINED;
            return -1;
        }
        return 0;
    }
    const bool has_bindings = !self->bindings_.empty();
    if (workerlet_tjs_set_cookie_jar_path(runtime, "") != 0 ||
        workerlet_tjs_set_egress_policy(runtime, egress_check, self) != 0 ||
        workerlet_tjs_set_wasm_policy(runtime, wasm_compile_check<false>, user_wasm_deadline,
                                      self) != 0 ||
        (!self->tls_ca_pem_blob_.empty() &&
         workerlet_tjs_set_ca_bundle_pem(runtime, self->config_.tls_ca_bundle_path.c_str(),
                                         self->tls_ca_pem_blob_.data(),
                                         self->tls_ca_pem_blob_.size()) != 0) ||
        !self->define_native(ctx, core, "workerletLog", js_log, 2) ||
        !self->define_native(ctx, core, "workerletRequestCredit", js_request_credit, 2) ||
        !self->define_native(ctx, core, "workerletResponseHead", js_response_head, 4) ||
        !self->define_native(ctx, core, "workerletResponseWrite", js_response_write, 2) ||
        !self->define_native(ctx, core, "workerletResponseEnd", js_response_end, 1) ||
        !self->define_native(ctx, core, "workerletResponseError", js_response_error, 2) ||
        !self->define_native(ctx, core, "workerletResponseFinal", js_response_final, 5) ||
        !self->define_native(ctx, core, "workerletResponseFixed", js_response_fixed, 5) ||
        !self->define_native(ctx, core, "workerletCompleteResponseFast", js_complete_response_fast,
                             3) ||
        !self->define_native(ctx, core, "workerletAttachJsRequestState", js_attach_js_request_state,
                             1) ||
        !self->define_native(ctx, core, "workerletRequestSettled", js_request_settled, 1) ||
        !self->define_native(ctx, core, "workerletPumpStreamResponse", js_pump_stream_response,
                             3) ||
        !self->install_channel_natives(ctx, core, false) ||
        !self->define_native(ctx, core, "workerletFetchRequestBodyLimit",
                             js_fetch_request_body_limit, 0) ||
        !self->define_native(ctx, core, "workerletFetchResponseBodyLimit",
                             js_fetch_response_body_limit, 0) ||
        !self->define_native(ctx, core, "workerletFixedResponseBodyLimit",
                             js_fixed_response_body_limit, 0) ||
        !self->define_native(ctx, core, "workerletCurrentRequestId", js_current_request_id, 0) ||
        !self->define_native(ctx, core, "workerletCurrentTimingScope", js_current_timing_scope,
                             1) ||
        !self->define_native(ctx, core, "workerletWasmDynamicCompileAllowed",
                             js_wasm_dynamic_compile_allowed, 0) ||
        !self->define_native(ctx, core, "workerletInTopLevelEval", js_in_top_level_eval, 0) ||
        !workerlet::install_encoding_tables(ctx, core) ||
        !workerlet::install_fetch_helpers(ctx, core) ||
        !self->define_native(ctx, core, "workerletInstallBridge", js_install_bridge, 9) ||
        (self->diag_enabled_ && !self->define_native(ctx, core, "workerletRegisterBindingInitStats",
                                                     js_register_binding_init_stats, 1)) ||
        (has_bindings && (!self->define_native(ctx, core, "workerletInstallBindingBridge",
                                               js_install_binding_bridge, 1) ||
                          JS_DefinePropertyValueStr(ctx, core, "workerletEnableStreamFencing",
                                                    JS_TRUE, JS_PROP_CONFIGURABLE) < 0))) {
        if (!JS_HasException(ctx)) {
            JS_ThrowInternalError(ctx, "failed to install workerlet native bridge");
        }
        return -1;
    }
    int user_bootstrap_result =
        TJS_EvalBytecode(ctx, workerlet__bootstrap, workerlet__bootstrap_size, true);
    if (user_bootstrap_result == 0 && has_bindings) {
        user_bootstrap_result =
            TJS_EvalBytecode(ctx, workerlet__binding_bridge, workerlet__binding_bridge_size, true);
    }
    if (self->diag_enabled_) {
        JSAtom stats_atom = JS_NewAtom(ctx, "workerletRegisterBindingInitStats");
        JS_DeleteProperty(ctx, core, stats_atom, 0);
        JS_FreeAtom(ctx, stats_atom);
    }
    if (has_bindings) {
        JSAtom hook_atom = JS_NewAtom(ctx, "workerletInstallBindingBridge");
        JS_DeleteProperty(ctx, core, hook_atom, 0);
        JS_FreeAtom(ctx, hook_atom);
        JSAtom fence_atom = JS_NewAtom(ctx, "workerletEnableStreamFencing");
        JS_DeleteProperty(ctx, core, fence_atom, 0);
        JS_FreeAtom(ctx, fence_atom);
    }
    return user_bootstrap_result;
}

JSValue WorkerRuntime::js_current_request_id(JSContext* ctx, JSValueConst, int, JSValueConst*) {
    const uint64_t id = g_worker != NULL ? g_worker->active_request_id() : 0;
    return JS_NewInt64(ctx, static_cast<int64_t>(id));
}

JSValue WorkerRuntime::js_current_timing_scope(JSContext* ctx, JSValueConst, int argc,
                                               JSValueConst* argv) {
    WorkerRuntime* self = g_worker;
    if (self == NULL) {
        return JS_NewInt32(ctx, 0);
    }
    const bool mark_used = argc >= 1 && JS_ToBool(ctx, argv[0]) > 0;
    if (ctx == self->ctx_) {
        if (self->current_token_ != NULL) {
            if (mark_used) {
                self->current_token_->has_user_timing = true;
            }
            return JS_NewFloat64(ctx, static_cast<double>(self->current_token_->generation));
        }
        if (mark_used) {
            self->top_level_has_user_timing_ = true;
        }
        return JS_NewInt32(ctx, 0);
    }
    if (self->current_binding_call_scope_ != NULL) {
        if (mark_used) {
            self->current_binding_call_scope_->has_user_timing = true;
        }
        return JS_NewFloat64(ctx, static_cast<double>(self->current_binding_call_scope_->call_id));
    }
    if (mark_used) {
        if (self->loading_binding_table_ != NULL && self->loading_binding_table_->ctx == ctx) {
            self->loading_binding_table_->unscoped_has_user_timing = true;
        } else {
            for (size_t i = 0; i < self->binding_tables_.size(); ++i) {
                if (self->binding_tables_[i].ctx == ctx) {
                    self->binding_tables_[i].unscoped_has_user_timing = true;
                    break;
                }
            }
        }
    }
    return JS_NewInt32(ctx, 0);
}

JSValue WorkerRuntime::js_wasm_dynamic_compile_allowed(JSContext* ctx, JSValueConst, int,
                                                       JSValueConst*) {
    const WorkerRuntime* self = g_worker;
    if (self != NULL) {
        return JS_NewBool(ctx, self->config_.capability_policy.engine_operation_allowed(
                                   ctx == self->ctx_ ? "wasm" : "binding-wasm"));
    }
    return JS_TRUE;
}

JSValue WorkerRuntime::js_in_top_level_eval(JSContext* ctx, JSValueConst, int, JSValueConst*) {
    const WorkerRuntime* self = g_worker;
    return JS_NewBool(ctx, self != NULL && ctx == self->ctx_ && self->in_user_top_level_eval_);
}

JSValue WorkerRuntime::js_register_binding_init_stats(JSContext* ctx, JSValueConst, int argc,
                                                      JSValueConst* argv) {
    WorkerRuntime* self = g_worker;
    if (self != NULL && argc >= 1 && JS_IsFunction(ctx, argv[0])) {
        JS_FreeValue(ctx, self->binding_init_stats_fn_);
        self->binding_init_stats_fn_ = JS_DupValue(ctx, argv[0]);
    }
    return JS_UNDEFINED;
}

// Fills the diagnostic message a denied fetch reports to the app.
// The hook contract is: reason is written only on deny; callers zero
// it before the check.
void WorkerRuntime::set_egress_deny_reason(char* reason, size_t reason_size,
                                           const std::string& resource,
                                           workerlet::EgressDenyReason deny_reason) {
    if (!reason || reason_size == 0) {
        return;
    }
    switch (deny_reason) {
    case workerlet::EgressDenyReason::kProtected:
        snprintf(reason, reason_size,
                 "Network request denied by egress policy: address "
                 "'%s' is in a protected range and not explicitly "
                 "authorized",
                 resource.c_str());
        break;
    case workerlet::EgressDenyReason::kExplicitDeny:
        snprintf(reason, reason_size,
                 "Network request denied by egress policy: denied by "
                 "an explicit egress rule");
        break;
    case workerlet::EgressDenyReason::kNoMatch:
    case workerlet::EgressDenyReason::kNone:
    default:
        snprintf(reason, reason_size,
                 "Network request denied by egress policy: '%s' is "
                 "not authorized",
                 resource.c_str());
        break;
    }
}

// §7.7: the Binding Runtime's egress gate. The binding id comes from
// the dispatch window (current_binding_id_); no valid binding context
// fails closed before any syscall. The check consults only the named
// Binding policy — never the User policy.
int WorkerRuntime::binding_egress_check(void* opaque, const char* host, uint16_t port,
                                        const struct sockaddr* address, socklen_t address_len,
                                        char* reason, size_t reason_size) {
    WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
    if (reason && reason_size != 0) {
        reason[0] = '\0';
    }
    if (!self || !self->binding_io_allowed() || (!host && !address)) {
        return 0;
    }
    const workerlet::BindingPolicy* policy =
        self->binding_policies_.policy(self->current_binding_id_);
    const bool dns_request = host != NULL && port == 0 && address == NULL;
    if (policy == NULL || !policy->has_net_policy) {
        if (reason && reason_size != 0) {
            const std::string text = dns_request
                                         ? "WORKERLET_DNS_EGRESS_DENIED: " + std::string(host)
                                         : "egress denied: no binding net policy";
            std::snprintf(reason, reason_size, "%s", text.c_str());
        }
        return 0;
    }
    if (dns_request) {
        const std::string host_text(host);
        const workerlet::EgressDecision dns = policy->egress.decide_host_any_port(host_text);
        if (!dns.allowed) {
            if (reason && reason_size != 0) {
                const std::string text = "WORKERLET_DNS_EGRESS_DENIED: " + host_text;
                std::snprintf(reason, reason_size, "%s", text.c_str());
            }
            return 0;
        }
        return 1;
    }

    uint16_t effective_port = port;
    if (effective_port == 0 && address != NULL) {
        if (address->sa_family == AF_INET &&
            address_len >= static_cast<socklen_t>(sizeof(sockaddr_in))) {
            effective_port = ntohs(reinterpret_cast<const sockaddr_in*>(address)->sin_port);
        } else if (address->sa_family == AF_INET6 &&
                   address_len >= static_cast<socklen_t>(sizeof(sockaddr_in6))) {
            effective_port = ntohs(reinterpret_cast<const sockaddr_in6*>(address)->sin6_port);
        }
    }
    if (effective_port == 0) {
        return 0;
    }

    if (host != NULL) {
        const std::string host_text(host);
        const workerlet::EgressDecision host_decision =
            policy->egress.decide_host(host_text, effective_port);
        if (!host_decision.allowed) {
            if (reason && reason_size != 0) {
                const std::string text = "egress denied by binding policy: " + host_text + ":" +
                                         std::to_string(effective_port);
                std::snprintf(reason, reason_size, "%s", text.c_str());
            }
            return 0;
        }
    }
    // A resolved/raw address is checked after its host/literal preflight.
    // Raw TCP/UDP call the same gate a second time with only sockaddr;
    // derive the embedded port so the second stage cannot accidentally
    // fail open or reject every explicitly allowed client connection.
    if (address != NULL) {
        const workerlet::EgressDecision address_decision =
            policy->egress.decide_resolved_address_authoritative(address, address_len,
                                                                 effective_port);
        if (!address_decision.allowed) {
            if (reason && reason_size != 0) {
                const std::string text = "egress denied by binding policy: resolved address";
                std::snprintf(reason, reason_size, "%s", text.c_str());
            }
            return 0;
        }
    }
    return 1;
}

// Check the original path, before any normalization could erase a link.
// New children may be absent. The actual open also rejects a linked leaf.
bool WorkerRuntime::binding_path_allowed(const std::string& path) {
#if defined(__linux__) && defined(SYS_openat2)
    struct open_how how = {};
    how.flags = O_PATH | O_CLOEXEC;
    how.resolve = RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS;
    const int fd =
        static_cast<int>(syscall(SYS_openat2, AT_FDCWD, path.c_str(), &how, sizeof(how)));
    if (fd < 0) {
        return errno == ENOENT;
    }
    close(fd);
    return true;
#else
#if defined(_WIN32)
    std::string normalized;
    if (!normalize_windows_fs_path(path, &normalized))
        return false;
    std::string original = path;
    std::replace(original.begin(), original.end(), '\\', '/');
    original[0] = normalized[0];
    if (original != normalized)
        return false;
    size_t pos = 3;
#else
    const std::string& normalized = path;
    size_t pos = 1;
#endif
    while (pos < normalized.size()) {
        const size_t end = normalized.find('/', pos);
        const std::string prefix = normalized.substr(0, end);
#if defined(_WIN32)
        const auto wide = windows_fs_wide(prefix);
        if (wide.empty())
            return false;
        const DWORD attrs = GetFileAttributesW(wide.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES) {
            const DWORD code = GetLastError();
            return code == ERROR_PATH_NOT_FOUND || code == ERROR_FILE_NOT_FOUND;
        }
        if (attrs & FILE_ATTRIBUTE_REPARSE_POINT)
            return false;
#else
        struct stat st = {};
        if (lstat(prefix.c_str(), &st) < 0)
            return errno == ENOENT;
#if defined(__APPLE__)
        // These aliases are part of the read-only system volume.
        if (S_ISLNK(st.st_mode) && prefix != "/tmp" && prefix != "/var" && prefix != "/etc")
            return false;
#else
        if (S_ISLNK(st.st_mode))
            return false;
#endif
#endif
        if (end == std::string::npos)
            break;
        pos = end + 1;
    }
    return true;
#endif
}

// §3.1: the Binding Runtime's FS gate consults the current
// binding's policy; no valid binding context fails closed before the
// syscall.
int WorkerRuntime::binding_fs_check(void* opaque, const char* path, int access_kind, char* reason,
                                    size_t reason_size) {
    WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
    if (reason && reason_size != 0) {
        reason[0] = '\0';
    }
    if (!self || !self->binding_io_allowed()) {
        return 0;
    }
    // Already-open files and directories have passed the path and owner checks.
    if (access_kind == 3) {
        return 1;
    }
    if (!path) {
        return 0;
    }
    const workerlet::BindingPolicy* policy =
        self->binding_policies_.policy(self->current_binding_id_);
    const bool is_watch = access_kind == 2;
    const bool watch_profile =
        policy != NULL && std::find(policy->profiles.begin(), policy->profiles.end(),
                                    "filesystem-watch") != policy->profiles.end();
    if (policy == NULL || (is_watch && !watch_profile)) {
        if (reason && reason_size != 0) {
            const std::string text = is_watch && policy != NULL ? "WORKERLET_FSWATCH_PROFILE_DENIED"
                                                                : "fs denied: no binding policy";
            std::snprintf(reason, reason_size, "%s", text.c_str());
        }
        return 0;
    }
    const workerlet::PermissionDecision decision = policy->capability.evaluate(
        access_kind == 1 ? WORKERLET_PERMISSION_WRITE : WORKERLET_PERMISSION_READ, path);
    if (decision.state != WORKERLET_PERMISSION_STATE_GRANTED || !binding_path_allowed(path)) {
        if (reason && reason_size != 0) {
            const std::string text = std::string("fs denied by binding policy: ") + path;
            std::snprintf(reason, reason_size, "%s", text.c_str());
        }
        return 0;
    }
#if defined(_WIN32)
    if (!self->win32_handle_quota_allows(1u)) {
        if (reason && reason_size != 0) {
            std::snprintf(reason, reason_size, "EMFILE: worker handle quota exceeded");
        }
        return 0;
    }
#endif
    return 1;
}

// WASI receives only the conventional stream whose exact public name is
// present in the current Binding policy. The stream and Binding origin
// both come from native code, never from a caller-supplied origin value.
int WorkerRuntime::binding_stdio_check(void* opaque, const char* stream, char* reason,
                                       size_t reason_size) {
    WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
    if (reason && reason_size != 0) {
        reason[0] = '\0';
    }
    if (!self || !self->binding_io_allowed() || !stream) {
        return 0;
    }
    const workerlet::BindingPolicy* policy =
        self->binding_policies_.policy(self->current_binding_id_);
    if (policy != NULL &&
        std::find(policy->stdio.begin(), policy->stdio.end(), stream) != policy->stdio.end()) {
        return 1;
    }
    if (reason && reason_size != 0) {
        const std::string text = std::string("stdio denied by binding policy: ") + stream;
        std::snprintf(reason, reason_size, "%s", text.c_str());
    }
    return 0;
}

uint64_t WorkerRuntime::user_wasm_deadline(void* opaque) {
    const auto* self = static_cast<const WorkerRuntime*>(opaque);
    if (self->poisoned_) {
        return self->poison_deadline_ns_;
    }
    const auto* token = self->current_token_;
    if (!token || self->inspector_paused_count_) {
        return 0;
    }
    return token->hard_terminated || token->http_failed_hard ? 1 : token->deadline_ns;
}

bool WorkerRuntime::user_io_allowed() const {
    const auto* token = current_token_;
    return !poisoned_ && (!token || (!token->terminal && !token->hard_terminated &&
                                     !token->http_failed_hard && token->registered));
}

int WorkerRuntime::egress_check(void* opaque, const char* host, uint16_t port,
                                const struct sockaddr* address, socklen_t address_len, char* reason,
                                size_t reason_size) {
    WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
    if (reason && reason_size != 0) {
        reason[0] = '\0';
    }
    if (!self || !self->user_io_allowed() || !host || port == 0) {
        return 0;
    }
    const std::string host_text(host);
    const std::string resource = host_text + ":" + std::to_string(port);
    workerlet::EgressDecision decision;
    if (self->config_.capability_policy.enabled()) {
        decision = self->config_.capability_policy.net_policy().decide_host(host_text, port);
    } else {
        decision = self->config_.egress_policy.decide_host(host_text, port);
    }
    if (!decision.allowed) {
        self->emit_audit(WORKERLET_AUDIT_STAGE_OPERATION, WORKERLET_AUDIT_DENY,
                         self->active_request_id(), decision.rule_id, std::string(), "net", "host",
                         resource);
        set_egress_deny_reason(reason, reason_size, resource, decision.deny_reason);
        return 0;
    }
    if (self->config_.capability_policy.enabled() && self->config_.legacy_egress_configured) {
        const workerlet::EgressDecision legacy =
            self->config_.egress_policy.decide_host(host_text, port);
        if (!legacy.allowed) {
            self->emit_audit(WORKERLET_AUDIT_STAGE_OPERATION, WORKERLET_AUDIT_DENY,
                             self->active_request_id(), legacy.rule_id, std::string(), "net",
                             "host", resource);
            set_egress_deny_reason(reason, reason_size, resource, legacy.deny_reason);
            return 0;
        }
    }
    if (address) {
        // The hostname passed the host stage, so the address being
        // connected came from the fetch engine's own resolution of
        // that authorized hostname: only explicit address rules may
        // still deny it. This applies equally to public and internal
        // DNS names, including when they resolve into a protected range.
        if (self->config_.capability_policy.enabled()) {
            decision =
                self->config_.capability_policy.net_policy().decide_resolved_address_authoritative(
                    address, address_len, port);
        } else {
            decision = self->config_.egress_policy.decide_resolved_address_authoritative(
                address, address_len, port);
        }
        if (!decision.allowed) {
            self->emit_audit(WORKERLET_AUDIT_STAGE_OPERATION, WORKERLET_AUDIT_DENY,
                             self->active_request_id(), decision.rule_id, std::string(), "net",
                             "address", resource);
            set_egress_deny_reason(reason, reason_size, resource, decision.deny_reason);
            return 0;
        }
        if (self->config_.capability_policy.enabled() && self->config_.legacy_egress_configured) {
            const workerlet::EgressDecision legacy =
                self->config_.egress_policy.decide_resolved_address_authoritative(
                    address, address_len, port);
            if (!legacy.allowed) {
                self->emit_audit(WORKERLET_AUDIT_STAGE_OPERATION, WORKERLET_AUDIT_DENY,
                                 self->active_request_id(), legacy.rule_id, std::string(), "net",
                                 "address", resource);
                set_egress_deny_reason(reason, reason_size, resource, legacy.deny_reason);
                return 0;
            }
        }
    } else {
        self->emit_audit(WORKERLET_AUDIT_STAGE_OPERATION, WORKERLET_AUDIT_ALLOW,
                         self->active_request_id(), decision.rule_id, std::string(), "net", "host",
                         resource);
    }
    return 1;
}

// §5.1: natives must be defined with the context that owns `core` —
// the User ctx for the User bootstrap, the Binding ctx for the Binding
// bootstrap. Cross-runtime JSValue mutation corrupts the shape hash.
bool WorkerRuntime::define_native(JSContext* ctx, JSValue core, const char* name,
                                  JSCFunction* function, int length) {
    const int result = JS_DefinePropertyValueStr(
        ctx, core, name, JS_NewCFunction(ctx, function, name, length), JS_PROP_C_W_E);
    return result > 0;
}

JSValue WorkerRuntime::js_log(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (!g_worker || argc < 2) {
        return JS_UNDEFINED;
    }
    // §6.3: LOG is worker-scope legal (module load phase, id 0) but
    // must carry the active token's id during request execution.
    RequestToken* token = g_worker->require_active_request(ctx, 0, false, true);
    if (!token && JS_HasException(ctx)) {
        return JS_EXCEPTION; // poisoned / settled
    }
    const std::string level = to_string(ctx, argv[0]);
    const std::string message = to_string(ctx, argv[1]);
    workerlet::protocol::Frame frame;
    frame.type = workerlet::protocol::kLog;
    frame.flags = 0;
    frame.request_id = token ? token->request_id : 0;
    append_string16(&frame.payload, reinterpret_cast<const uint8_t*>(level.data()), level.size());
    frame.payload.insert(frame.payload.end(), message.begin(), message.end());
    g_worker->queue_output(frame);
    return JS_UNDEFINED;
}

JSValue WorkerRuntime::js_fetch_request_body_limit(JSContext* ctx, JSValueConst, int,
                                                   JSValueConst*) {
    return JS_NewInt64(
        ctx, static_cast<int64_t>(g_worker ? g_worker->config_.max_fetch_request_body_bytes : 0));
}

JSValue WorkerRuntime::js_fetch_response_body_limit(JSContext* ctx, JSValueConst, int,
                                                    JSValueConst*) {
    return JS_NewInt64(
        ctx, static_cast<int64_t>(g_worker ? g_worker->config_.max_fetch_response_body_bytes : 0));
}

JSValue WorkerRuntime::js_fixed_response_body_limit(JSContext* ctx, JSValueConst, int,
                                                    JSValueConst*) {
    return JS_NewInt64(ctx, static_cast<int64_t>(workerlet::protocol::kMaxFixedBodySize));
}

// §6.4: the only lifecycle entry a terminal token may still call. The
// bootstrap calls it after requests.delete(id) and the final cleanup;
// native validates the token and marks it terminal. The post-drain
// reclaim then drops the token (or poisons the worker) by refcount.
JSValue WorkerRuntime::js_request_settled(JSContext* ctx, JSValueConst, int argc,
                                          JSValueConst* argv) {
    uint64_t id = 0;
    if (!g_worker || argc < 1 || JS_ToBigUint64(ctx, &id, argv[0]) || id == 0) {
        return JS_ThrowInternalError(ctx, "invalid settled request id");
    }
    if (g_worker->settle_request(id)) {
        return JS_UNDEFINED;
    }
    return JS_ThrowInternalError(ctx, "cannot settle unknown request");
}

JSValue WorkerRuntime::js_install_stream_bridge(JSContext* ctx, JSValueConst, int argc,
                                                JSValueConst* argv) {
    if (!g_worker || ctx != g_worker->ctx_) {
        return JS_UNDEFINED;
    }
    if (argc != 6 || !JS_IsFunction(ctx, argv[0]) || !JS_IsFunction(ctx, argv[1]) ||
        !JS_IsObject(argv[2]) || !JS_IsFunction(ctx, argv[3]) || !JS_IsObject(argv[4]) ||
        !JS_IsFunction(ctx, argv[5]) || !JS_IsUndefined(g_worker->native_stream_get_reader_)) {
        return JS_ThrowInternalError(ctx, "invalid stream bridge installation");
    }
    g_worker->native_stream_get_reader_ = JS_DupValue(ctx, argv[0]);
    g_worker->native_stream_read_ = JS_DupValue(ctx, argv[1]);
    g_worker->readable_stream_proto_ = JS_DupValue(ctx, argv[2]);
    g_worker->wrapped_stream_get_reader_ = JS_DupValue(ctx, argv[3]);
    g_worker->default_reader_proto_ = JS_DupValue(ctx, argv[4]);
    g_worker->wrapped_reader_read_ = JS_DupValue(ctx, argv[5]);
    return JS_UNDEFINED;
}

JSValue WorkerRuntime::js_install_bridge(JSContext* ctx, JSValueConst, int argc,
                                         JSValueConst* argv) {
    if (!g_worker || argc < 8) {
        return JS_ThrowInternalError(ctx, "invalid workerlet bridge installation");
    }
    if (g_worker->bootstrapping_binding_runtime_) {
        // §3.3/§5.1: the bootstrap bytecode wires the request bridge
        // unconditionally; inside the Binding Runtime the bridge must
        // not exist — accept and drop the request bridge wiring while
        // retaining only the Binding context's own User Timing cleanup
        // handle so per-RPC call_id and startup scopes never leak.
        if (argc >= 9 && JS_IsObject(argv[8])) {
            JS_FreeValue(ctx, g_worker->pending_binding_clear_user_timing_scope_);
            g_worker->pending_binding_clear_user_timing_scope_ = JS_UNDEFINED;
            JSValue fn = JS_GetPropertyStr(ctx, argv[8], "clearUserTimingScope");
            if (JS_IsException(fn)) {
                JS_FreeValue(ctx, JS_GetException(ctx));
            } else {
                g_worker->pending_binding_clear_user_timing_scope_ = fn;
            }
        }
        return JS_UNDEFINED;
    }
    for (int i = 0; i < 8; ++i) {
        if (!JS_IsFunction(ctx, argv[i])) {
            return JS_ThrowTypeError(ctx, "workerlet request bridge entries must be functions");
        }
    }

    JS_FreeValue(ctx, g_worker->begin_request_);
    JS_FreeValue(ctx, g_worker->request_chunk_);
    JS_FreeValue(ctx, g_worker->request_end_);
    JS_FreeValue(ctx, g_worker->cancel_request_);
    JS_FreeValue(ctx, g_worker->handle_slow_result_);
    JS_FreeValue(ctx, g_worker->fail_fast_request_);
    JS_FreeValue(ctx, g_worker->settle_js_request_);
    JS_FreeValue(ctx, g_worker->intrinsic_promise_then_);
    JS_FreeValue(ctx, g_worker->intrinsic_promise_ctor_);
    JS_FreeValue(ctx, g_worker->intrinsic_promise_proto_);
    JS_FreeValue(ctx, g_worker->intrinsic_promise_species_getter_);
    JS_FreeValue(ctx, g_worker->intrinsic_function_proto_);
    JS_FreeValue(ctx, g_worker->intrinsic_func_has_instance_);
    JS_FreeValue(ctx, g_worker->attach_stream_reader_);
    JS_FreeValue(ctx, g_worker->is_fetch_channel_stream_);
    JS_FreeValue(ctx, g_worker->fetch_channel_stream_state_);
    JS_FreeValue(ctx, g_worker->native_stream_get_reader_);
    JS_FreeValue(ctx, g_worker->native_stream_read_);
    JS_FreeValue(ctx, g_worker->readable_stream_proto_);
    JS_FreeValue(ctx, g_worker->wrapped_stream_get_reader_);
    JS_FreeValue(ctx, g_worker->default_reader_proto_);
    JS_FreeValue(ctx, g_worker->wrapped_reader_read_);
    JS_FreeValue(ctx, g_worker->close_event_sources_);
    JS_FreeValue(ctx, g_worker->clear_user_timing_scope_);
    g_worker->fetch_channel_stream_flag_ = nullptr;
    if (g_worker->atom_then_ != JS_ATOM_NULL) {
        JS_FreeAtom(ctx, g_worker->atom_then_);
        g_worker->atom_then_ = JS_ATOM_NULL;
    }
    if (g_worker->atom_constructor_ != JS_ATOM_NULL) {
        JS_FreeAtom(ctx, g_worker->atom_constructor_);
        g_worker->atom_constructor_ = JS_ATOM_NULL;
    }
    if (g_worker->atom_symbol_species_ != JS_ATOM_NULL) {
        JS_FreeAtom(ctx, g_worker->atom_symbol_species_);
        g_worker->atom_symbol_species_ = JS_ATOM_NULL;
    }
    if (g_worker->atom_symbol_has_instance_ != JS_ATOM_NULL) {
        JS_FreeAtom(ctx, g_worker->atom_symbol_has_instance_);
        g_worker->atom_symbol_has_instance_ = JS_ATOM_NULL;
    }
    if (g_worker->atom_done_ != JS_ATOM_NULL) {
        JS_FreeAtom(ctx, g_worker->atom_done_);
        g_worker->atom_done_ = JS_ATOM_NULL;
    }
    if (g_worker->atom_value_ != JS_ATOM_NULL) {
        JS_FreeAtom(ctx, g_worker->atom_value_);
        g_worker->atom_value_ = JS_ATOM_NULL;
    }
    if (g_worker->atom_read_ != JS_ATOM_NULL) {
        JS_FreeAtom(ctx, g_worker->atom_read_);
        g_worker->atom_read_ = JS_ATOM_NULL;
    }
    if (g_worker->atom_get_reader_ != JS_ATOM_NULL) {
        JS_FreeAtom(ctx, g_worker->atom_get_reader_);
        g_worker->atom_get_reader_ = JS_ATOM_NULL;
    }
    if (g_worker->atom_cancelled_ != JS_ATOM_NULL) {
        JS_FreeAtom(ctx, g_worker->atom_cancelled_);
        g_worker->atom_cancelled_ = JS_ATOM_NULL;
    }
    if (g_worker->atom_response_reader_ != JS_ATOM_NULL) {
        JS_FreeAtom(ctx, g_worker->atom_response_reader_);
        g_worker->atom_response_reader_ = JS_ATOM_NULL;
    }
    g_worker->begin_request_ = JS_DupValue(ctx, argv[0]);
    g_worker->request_chunk_ = JS_DupValue(ctx, argv[1]);
    g_worker->request_end_ = JS_DupValue(ctx, argv[2]);
    g_worker->cancel_request_ = JS_DupValue(ctx, argv[3]);
    g_worker->handle_slow_result_ = JS_DupValue(ctx, argv[4]);
    g_worker->fail_fast_request_ = JS_DupValue(ctx, argv[5]);
    g_worker->settle_js_request_ = JS_DupValue(ctx, argv[6]);
    g_worker->intrinsic_promise_then_ = JS_DupValue(ctx, argv[7]);
    g_worker->intrinsic_promise_resolve_ = JS_UNDEFINED;
    g_worker->intrinsic_promise_ctor_ = JS_UNDEFINED;
    g_worker->intrinsic_promise_proto_ = JS_UNDEFINED;
    g_worker->intrinsic_promise_species_getter_ = JS_UNDEFINED;
    g_worker->intrinsic_function_proto_ = JS_UNDEFINED;
    g_worker->intrinsic_func_has_instance_ = JS_UNDEFINED;
    g_worker->attach_stream_reader_ = JS_UNDEFINED;
    g_worker->is_fetch_channel_stream_ = JS_UNDEFINED;
    g_worker->fetch_channel_stream_state_ = JS_UNDEFINED;
    g_worker->fetch_channel_stream_flag_ = nullptr;
    g_worker->native_stream_get_reader_ = JS_UNDEFINED;
    g_worker->native_stream_read_ = JS_UNDEFINED;
    g_worker->readable_stream_proto_ = JS_UNDEFINED;
    g_worker->wrapped_stream_get_reader_ = JS_UNDEFINED;
    g_worker->default_reader_proto_ = JS_UNDEFINED;
    g_worker->wrapped_reader_read_ = JS_UNDEFINED;
    g_worker->close_event_sources_ = JS_UNDEFINED;
    g_worker->clear_user_timing_scope_ = JS_UNDEFINED;
    g_worker->atom_then_ = JS_NewAtomLen(ctx, "then", 4);
    g_worker->atom_constructor_ = JS_NewAtomLen(ctx, "constructor", 11);
    g_worker->atom_done_ = JS_NewAtomLen(ctx, "done", 4);
    g_worker->atom_value_ = JS_NewAtomLen(ctx, "value", 5);
    g_worker->atom_read_ = JS_NewAtomLen(ctx, "read", 4);
    g_worker->atom_get_reader_ = JS_NewAtomLen(ctx, "getReader", 9);
    g_worker->atom_cancelled_ = JS_NewAtomLen(ctx, "cancelled", 9);
    g_worker->atom_response_reader_ = JS_NewAtomLen(ctx, "responseReader", 14);
    if (argc >= 9 && JS_IsObject(argv[8])) {
        auto load_field = [&](const char* name, JSValue* dst) {
            JSValue v = JS_GetPropertyStr(ctx, argv[8], name);
            if (JS_IsException(v)) {
                JS_FreeValue(ctx, JS_GetException(ctx));
            } else {
                *dst = v;
            }
        };
        load_field("attachStreamReader", &g_worker->attach_stream_reader_);
        load_field("isFetchChannelStream", &g_worker->is_fetch_channel_stream_);
        load_field("fetchChannelStreamState", &g_worker->fetch_channel_stream_state_);
        load_field("closeEventSources", &g_worker->close_event_sources_);
        load_field("clearUserTimingScope", &g_worker->clear_user_timing_scope_);
        if (JS_IsObject(g_worker->fetch_channel_stream_state_)) {
            size_t flag_size = 0;
            uint8_t* ptr = JS_GetUint8Array(ctx, &flag_size, g_worker->fetch_channel_stream_state_);
            if (ptr != nullptr && flag_size >= 1) {
                g_worker->fetch_channel_stream_flag_ = ptr;
            } else if (JS_HasException(ctx)) {
                JS_FreeValue(ctx, JS_GetException(ctx));
            }
        }
    }

    JSValue global = JS_GetGlobalObject(ctx);
    JSValue promise_ctor = JS_GetPropertyStr(ctx, global, "Promise");
    JSValue promise_proto = JS_IsObject(promise_ctor)
                                ? JS_GetPropertyStr(ctx, promise_ctor, "prototype")
                                : JS_UNDEFINED;
    JSValue function_ctor = JS_GetPropertyStr(ctx, global, "Function");
    JSValue function_proto = JS_IsObject(function_ctor)
                                 ? JS_GetPropertyStr(ctx, function_ctor, "prototype")
                                 : JS_UNDEFINED;
    JS_FreeValue(ctx, function_ctor);
    JSValue symbol_ctor = JS_GetPropertyStr(ctx, global, "Symbol");
    JSValue symbol_species =
        JS_IsObject(symbol_ctor) ? JS_GetPropertyStr(ctx, symbol_ctor, "species") : JS_UNDEFINED;
    JSValue symbol_has_instance = JS_IsObject(symbol_ctor)
                                      ? JS_GetPropertyStr(ctx, symbol_ctor, "hasInstance")
                                      : JS_UNDEFINED;
    JS_FreeValue(ctx, symbol_ctor);
    JS_FreeValue(ctx, global);

    if (JS_IsSymbol(symbol_species)) {
        g_worker->atom_symbol_species_ = JS_ValueToAtom(ctx, symbol_species);
    }
    JS_FreeValue(ctx, symbol_species);
    if (JS_IsSymbol(symbol_has_instance)) {
        g_worker->atom_symbol_has_instance_ = JS_ValueToAtom(ctx, symbol_has_instance);
    }
    JS_FreeValue(ctx, symbol_has_instance);

    if (JS_IsObject(promise_ctor) && JS_IsObject(promise_proto) &&
        g_worker->atom_symbol_species_ != JS_ATOM_NULL) {
        JSPropertyDescriptor desc;
        if (JS_GetOwnProperty(ctx, &desc, promise_ctor, g_worker->atom_symbol_species_) == 1) {
            if ((desc.flags & JS_PROP_GETSET) != 0 && JS_IsFunction(ctx, desc.getter)) {
                g_worker->intrinsic_promise_ctor_ = JS_DupValue(ctx, promise_ctor);
                g_worker->intrinsic_promise_proto_ = JS_DupValue(ctx, promise_proto);
                g_worker->intrinsic_promise_species_getter_ = JS_DupValue(ctx, desc.getter);
                JSValue p_resolve = JS_GetPropertyStr(ctx, promise_ctor, "resolve");
                if (JS_IsFunction(ctx, p_resolve)) {
                    g_worker->intrinsic_promise_resolve_ = p_resolve;
                } else {
                    JS_FreeValue(ctx, p_resolve);
                }
            }
            JS_FreeValue(ctx, desc.value);
            JS_FreeValue(ctx, desc.getter);
            JS_FreeValue(ctx, desc.setter);
        }
    }
    if (JS_IsObject(function_proto) && g_worker->atom_symbol_has_instance_ != JS_ATOM_NULL) {
        JSPropertyDescriptor hi_desc;
        if (JS_GetOwnProperty(ctx, &hi_desc, function_proto, g_worker->atom_symbol_has_instance_) ==
            1) {
            if ((hi_desc.flags & JS_PROP_GETSET) == 0 && JS_IsFunction(ctx, hi_desc.value)) {
                g_worker->intrinsic_function_proto_ = JS_DupValue(ctx, function_proto);
                g_worker->intrinsic_func_has_instance_ = JS_DupValue(ctx, hi_desc.value);
            }
            JS_FreeValue(ctx, hi_desc.value);
            JS_FreeValue(ctx, hi_desc.getter);
            JS_FreeValue(ctx, hi_desc.setter);
        }
    }
    JS_FreeValue(ctx, function_proto);
    JS_FreeValue(ctx, promise_proto);
    JS_FreeValue(ctx, promise_ctor);
    return JS_UNDEFINED;
}

JSValue WorkerRuntime::js_install_binding_bridge(JSContext* ctx, JSValueConst, int argc,
                                                 JSValueConst* argv) {
    if (!g_worker || argc < 1 || !JS_IsObject(argv[0])) {
        return JS_ThrowInternalError(ctx, "invalid Binding RPC bridge installation");
    }
    BindingJsBridge* target = g_worker->bootstrapping_binding_runtime_
                                  ? &g_worker->pending_binding_bridge_
                                  : &g_worker->user_binding_bridge_;
    free_binding_js_bridge(ctx, target);
    struct Entry {
        const char* name;
        JSValue* slot;
    };
    const Entry entries[] = {
        {"isReadableStream", &target->is_readable_stream},
        {"isWritableStream", &target->is_writable_stream},
        {"checkReadableTransferable", &target->check_readable_transferable},
        {"checkWritableTransferable", &target->check_writable_transferable},
        {"extractBytes", &target->extract_bytes},
        {"attachReadableSource", &target->attach_readable_source},
        {"createReadableProxy", &target->create_readable_proxy},
        {"attachWritableSource", &target->attach_writable_source},
        {"createWritableProxy", &target->create_writable_proxy},
        {"isRequest", &target->is_request},
        {"isResponse", &target->is_response},
        {"inspectRequest", &target->inspect_request},
        {"createProxyRequest", &target->create_proxy_request},
        {"inspectResponse", &target->inspect_response},
        {"createProxyResponse", &target->create_proxy_response},
        {"prepareHttpBodyConsumePlan", &target->prepare_http_body_consume_plan},
        {"applyHttpBodyConsumePlan", &target->apply_http_body_consume_plan},
        {"createProxyAbortController", &target->create_proxy_abort_controller},
        {"RpcTarget", &target->rpc_target_ctor},
        {"isRpcTarget", &target->is_rpc_target},
        {"getRpcTargetLeaseMs", &target->get_rpc_target_lease_ms},
        {"disposeRpcTarget", &target->dispose_rpc_target},
        {"disposeLateValue", &target->dispose_late_value},
    };
    for (size_t i = 0; i < sizeof(entries) / sizeof(entries[0]); ++i) {
        JSValue fn = JS_GetPropertyStr(ctx, argv[0], entries[i].name);
        if (JS_IsException(fn) || !JS_IsFunction(ctx, fn)) {
            if (JS_IsException(fn)) {
                JSValue exc = JS_GetException(ctx);
                JS_FreeValue(ctx, exc);
            } else {
                JS_FreeValue(ctx, fn);
            }
            free_binding_js_bridge(ctx, target);
            return JS_ThrowInternalError(ctx, "missing Binding RPC bridge helper");
        }
        *entries[i].slot = fn;
    }
    return JS_UNDEFINED;
}

// Binding v1 §3.3: the User request bridge never exists inside the
// Binding Runtime; the bootstrap-native stubs throw on any call.
JSValue WorkerRuntime::js_bridge_forbidden(JSContext* ctx, JSValueConst, int argc,
                                           JSValueConst* argv) {
    (void)argc;
    (void)argv;
    return JS_ThrowInternalError(
        ctx, "the workerlet request bridge is unavailable in the Binding Runtime");
}

std::string WorkerRuntime::to_string(JSContext* ctx, JSValueConst value) {
    const char* text = JS_ToCString(ctx, value);
    if (!text) {
        return std::string();
    }
    const std::string result(text);
    JS_FreeCString(ctx, text);
    return result;
}

bool WorkerRuntime::to_bytes(JSContext* ctx, JSValueConst value, std::string* result) {
    size_t size = 0;
    const char* text = JS_ToCStringLen(ctx, &size, value);
    if (!text) {
        return false;
    }
    result->assign(text, size);
    JS_FreeCString(ctx, text);
    return true;
}

void WorkerRuntime::append_string16(std::vector<uint8_t>* output, const uint8_t* data,
                                    size_t size) {
    (void)workerlet::protocol::append_string16(output, data, size);
}

void WorkerRuntime::append_string32(std::vector<uint8_t>* output, const uint8_t* data,
                                    size_t size) {
    (void)workerlet::protocol::append_string32(output, data, size);
}

workerlet_audit_decision WorkerRuntime::audit_decision(workerlet_permission_state state) {
    switch (state) {
    case WORKERLET_PERMISSION_STATE_GRANTED:
        return WORKERLET_AUDIT_ALLOW;
    case WORKERLET_PERMISSION_STATE_PARTIAL:
        return WORKERLET_AUDIT_PARTIAL;
    case WORKERLET_PERMISSION_STATE_UNAVAILABLE:
        return WORKERLET_AUDIT_UNAVAILABLE;
    case WORKERLET_PERMISSION_STATE_DENIED:
        return WORKERLET_AUDIT_DENY;
    }
    return WORKERLET_AUDIT_DENY;
}

void WorkerRuntime::emit_audit(workerlet_audit_stage stage, workerlet_audit_decision decision,
                               uint64_t request_id, uint32_t rule_id, const std::string& module,
                               const std::string& capability, const std::string& resource_kind,
                               const std::string& resource) {
    const uint64_t now = uv_hrtime();
    if (audit_window_started_ns_ == 0 || now - audit_window_started_ns_ >= UINT64_C(1000000000)) {
        audit_window_started_ns_ = now;
        audit_window_count_ = 0;
        audit_repeat_key_.clear();
        audit_repeat_count_ = 0;
    }
    if (decision != WORKERLET_AUDIT_ALLOW) {
        // §6.3: the dedup key must carry request identity, otherwise
        // one repeated deny across two requests collapses into one
        // audit. Worker-scope audits (id 0) still dedup per rule.
        std::string repeat_key =
            std::to_string(request_id) + ":" + std::to_string(static_cast<uint32_t>(stage)) + ":" +
            std::to_string(static_cast<uint32_t>(decision)) + ":" + std::to_string(rule_id);
        const std::string* repeat_fields[] = {&module, &capability, &resource_kind, &resource};
        for (size_t index = 0; index < sizeof(repeat_fields) / sizeof(repeat_fields[0]); ++index) {
            repeat_key.push_back('\0');
            repeat_key.append(*repeat_fields[index]);
        }
        if (repeat_key == audit_repeat_key_) {
            ++audit_repeat_count_;
        } else {
            audit_repeat_key_.swap(repeat_key);
            audit_repeat_count_ = 1;
        }
        if (audit_repeat_count_ > 8) {
            return;
        }
    }
    /* Audit output itself must not become an application-controlled DoS. */
    if (audit_window_count_ >= 64) {
        return;
    }
    ++audit_window_count_;

    workerlet::protocol::Frame frame;
    frame.type = workerlet::protocol::kAudit;
    frame.flags = 0;
    frame.request_id = request_id;
    workerlet::protocol::append_u32(&frame.payload, 1);
    workerlet::protocol::append_u32(&frame.payload, static_cast<uint32_t>(stage));
    workerlet::protocol::append_u32(&frame.payload, static_cast<uint32_t>(decision));
    workerlet::protocol::append_u64(&frame.payload,
#if defined(_WIN32)
                                    static_cast<uint64_t>(workerlet::win32::getpid()));
#else
                                    static_cast<uint64_t>(getpid()));
#endif
    workerlet::protocol::append_u32(&frame.payload, rule_id);
    workerlet::protocol::append_u32(&frame.payload, config_.capability_policy.enabled()
                                                        ? config_.capability_policy.version()
                                                        : 0);
    const std::string& application = config_.capability_policy.application_identity();
    const std::string manifest(workerlet::capability_manifest_hash());
    const std::string* fields[] = {&application,   &module,   &capability,
                                   &resource_kind, &resource, &manifest};
    for (size_t index = 0; index < sizeof(fields) / sizeof(fields[0]); ++index) {
        append_string16(&frame.payload, reinterpret_cast<const uint8_t*>(fields[index]->data()),
                        fields[index]->size());
    }
    queue_output(frame);
}

bool WorkerRuntime::read_startup(bool require_bundle) {
    while (!startup_state_.hello_received() ||
           (require_bundle && !startup_state_.bundle_complete())) {
        workerlet::protocol::Frame frame;
        const workerlet::protocol::ParseResult result = parser_.next(&frame);
        if (result == workerlet::protocol::kParseError) {
            return false;
        }
        if (result == workerlet::protocol::kParseFrame) {
            if (!handle_startup_frame(frame)) {
                return false;
            }
            continue;
        }
        size_t avail = 0;
        uint8_t* dst = parser_.prepare_write(parser_.recommended_read_size(), &avail);
        if (!dst || avail == 0) {
            return false;
        }
        const ssize_t count =
#if defined(_WIN32)
            workerlet::win32::read_fd(fd_, dst, avail);
#else
            read(fd_, dst, avail);
#endif
        if (count > 0) {
            parser_.commit_write(static_cast<size_t>(count));
            continue;
        }
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count < 0 && errno == EAGAIN) {
            // The channel may arrive nonblocking on Windows before
            // set_nonblocking() has been reached (line 532); wait for
            // readability instead of treating the transient state as
            // a dead worker.
            workerlet_pollfd descriptor = {};
            descriptor.fd = fd_;
            descriptor.events = POLLIN;
            const int polled = workerlet::win32::workerlet_poll(&descriptor, 1, 2000);
            if (polled > 0 && (descriptor.revents & POLLIN) != 0) {
                continue;
            }
        }
        return false;
    }
    return true;
}

bool WorkerRuntime::handle_startup_frame(const workerlet::protocol::Frame& frame) {
    std::string error;
    if (!startup_state_.consume(frame, &error)) {
        return false;
    }
    config_ = startup_state_.config();
    std::string injected_fail_end;
    fail_request_end_bridge_ = config_.capability_policy.env_value(
                                   "WORKERLET_TEST_FAIL_REQUEST_END_BRIDGE", &injected_fail_end) &&
                               injected_fail_end == "1";
    if (frame.type == workerlet::protocol::kHello) {
        workerlet::ChannelRegistry::Options options;
        options.local_side = workerlet::ChannelSide::Worker;
        options.max_channels = config_.channel_limits.max_channels;
        options.max_message_bytes = config_.channel_limits.max_message_bytes;
        options.reassembly_budget_bytes = config_.channel_limits.reassembly_budget_bytes;
        options.send_budget_bytes = config_.channel_limits.send_budget_bytes;
        options.per_channel_queue_bytes = config_.channel_limits.per_channel_queue_bytes;
        options.dial_timeout_ms = config_.channel_limits.dial_timeout_ms;
        options.close_timeout_ms = config_.channel_limits.close_timeout_ms;
        options.allow_tail_task_owner = config_.module_worker_present;
        channels_.reset(new workerlet::ChannelIO(options));
        channel_clock_ms_ = uv_hrtime() / 1000000;
        if (!channels_->receive(frame).accepted)
            return false;
    }
    if (startup_state_.bundle_complete()) {
        bundle_.swap(startup_state_.bundle());
        bundle_name_ = startup_state_.bundle_name();
        bundle_is_trusted_bytecode_ = startup_state_.bundle_is_trusted_bytecode();
    }
    return true;
}

void WorkerRuntime::set_nonblocking() {
#if defined(_WIN32)
    workerlet::win32::set_socket_nonblocking(fd_);
#else
    const int flags = fcntl(fd_, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(fd_, F_SETFL, flags | O_NONBLOCK);
    }
#endif
}

bool WorkerRuntime::load_bridge_functions(std::string* error) {
    if (!JS_IsFunction(ctx_, begin_request_) || !JS_IsFunction(ctx_, request_chunk_) ||
        !JS_IsFunction(ctx_, request_end_) || !JS_IsFunction(ctx_, cancel_request_) ||
        !JS_IsFunction(ctx_, handle_slow_result_) || !JS_IsFunction(ctx_, fail_fast_request_) ||
        !JS_IsFunction(ctx_, settle_js_request_) || !JS_IsFunction(ctx_, intrinsic_promise_then_)) {
        *error = "workerlet bootstrap did not install its request bridge";
        return false;
    }
    return true;
}

void WorkerRuntime::free_bridge_functions() {
    JS_FreeValue(ctx_, application_handler_);
    JS_FreeValue(ctx_, application_handler_this_);
    JS_FreeValue(ctx_, begin_request_);
    JS_FreeValue(ctx_, request_chunk_);
    JS_FreeValue(ctx_, request_end_);
    JS_FreeValue(ctx_, cancel_request_);
    JS_FreeValue(ctx_, handle_slow_result_);
    JS_FreeValue(ctx_, fail_fast_request_);
    JS_FreeValue(ctx_, settle_js_request_);
    JS_FreeValue(ctx_, intrinsic_promise_then_);
    JS_FreeValue(ctx_, intrinsic_promise_resolve_);
    JS_FreeValue(ctx_, intrinsic_promise_ctor_);
    JS_FreeValue(ctx_, intrinsic_promise_proto_);
    JS_FreeValue(ctx_, intrinsic_promise_species_getter_);
    JS_FreeValue(ctx_, intrinsic_function_proto_);
    JS_FreeValue(ctx_, intrinsic_func_has_instance_);
    JS_FreeValue(ctx_, attach_stream_reader_);
    JS_FreeValue(ctx_, is_fetch_channel_stream_);
    JS_FreeValue(ctx_, fetch_channel_stream_state_);
    JS_FreeValue(ctx_, native_stream_get_reader_);
    JS_FreeValue(ctx_, native_stream_read_);
    JS_FreeValue(ctx_, readable_stream_proto_);
    JS_FreeValue(ctx_, wrapped_stream_get_reader_);
    JS_FreeValue(ctx_, default_reader_proto_);
    JS_FreeValue(ctx_, wrapped_reader_read_);
    JS_FreeValue(ctx_, close_event_sources_);
    JS_FreeValue(ctx_, clear_user_timing_scope_);
    fetch_channel_stream_flag_ = nullptr;
    if (atom_then_ != JS_ATOM_NULL) {
        JS_FreeAtom(ctx_, atom_then_);
        atom_then_ = JS_ATOM_NULL;
    }
    if (atom_constructor_ != JS_ATOM_NULL) {
        JS_FreeAtom(ctx_, atom_constructor_);
        atom_constructor_ = JS_ATOM_NULL;
    }
    if (atom_symbol_species_ != JS_ATOM_NULL) {
        JS_FreeAtom(ctx_, atom_symbol_species_);
        atom_symbol_species_ = JS_ATOM_NULL;
    }
    if (atom_symbol_has_instance_ != JS_ATOM_NULL) {
        JS_FreeAtom(ctx_, atom_symbol_has_instance_);
        atom_symbol_has_instance_ = JS_ATOM_NULL;
    }
    if (atom_done_ != JS_ATOM_NULL) {
        JS_FreeAtom(ctx_, atom_done_);
        atom_done_ = JS_ATOM_NULL;
    }
    if (atom_value_ != JS_ATOM_NULL) {
        JS_FreeAtom(ctx_, atom_value_);
        atom_value_ = JS_ATOM_NULL;
    }
    if (atom_read_ != JS_ATOM_NULL) {
        JS_FreeAtom(ctx_, atom_read_);
        atom_read_ = JS_ATOM_NULL;
    }
    if (atom_get_reader_ != JS_ATOM_NULL) {
        JS_FreeAtom(ctx_, atom_get_reader_);
        atom_get_reader_ = JS_ATOM_NULL;
    }
    if (atom_cancelled_ != JS_ATOM_NULL) {
        JS_FreeAtom(ctx_, atom_cancelled_);
        atom_cancelled_ = JS_ATOM_NULL;
    }
    if (atom_response_reader_ != JS_ATOM_NULL) {
        JS_FreeAtom(ctx_, atom_response_reader_);
        atom_response_reader_ = JS_ATOM_NULL;
    }
    if (node_compat_) {
        node_compat_->shutdown(ctx_);
    }
    JS_FreeValue(ctx_, module_worker_env_);
    JS_FreeValue(ctx_, execution_context_proto_);
    JS_FreeValue(ctx_, execution_context_ctor_);
    JS_FreeValue(ctx_, microtask_error_reporter_);
    application_handler_ = JS_UNDEFINED;
    application_handler_this_ = JS_UNDEFINED;
    begin_request_ = JS_UNDEFINED;
    request_chunk_ = JS_UNDEFINED;
    request_end_ = JS_UNDEFINED;
    cancel_request_ = JS_UNDEFINED;
    handle_slow_result_ = JS_UNDEFINED;
    fail_fast_request_ = JS_UNDEFINED;
    settle_js_request_ = JS_UNDEFINED;
    intrinsic_promise_then_ = JS_UNDEFINED;
    intrinsic_promise_resolve_ = JS_UNDEFINED;
    intrinsic_promise_ctor_ = JS_UNDEFINED;
    intrinsic_promise_proto_ = JS_UNDEFINED;
    intrinsic_promise_species_getter_ = JS_UNDEFINED;
    intrinsic_function_proto_ = JS_UNDEFINED;
    intrinsic_func_has_instance_ = JS_UNDEFINED;
    attach_stream_reader_ = JS_UNDEFINED;
    is_fetch_channel_stream_ = JS_UNDEFINED;
    fetch_channel_stream_state_ = JS_UNDEFINED;
    native_stream_get_reader_ = JS_UNDEFINED;
    native_stream_read_ = JS_UNDEFINED;
    readable_stream_proto_ = JS_UNDEFINED;
    wrapped_stream_get_reader_ = JS_UNDEFINED;
    default_reader_proto_ = JS_UNDEFINED;
    wrapped_reader_read_ = JS_UNDEFINED;
    module_worker_env_ = JS_UNDEFINED;
    execution_context_proto_ = JS_UNDEFINED;
    execution_context_ctor_ = JS_UNDEFINED;
    close_event_sources_ = JS_UNDEFINED;
    clear_user_timing_scope_ = JS_UNDEFINED;
    microtask_error_reporter_ = JS_UNDEFINED;
}

bool WorkerRuntime::permission_from_name(const std::string& name,
                                         workerlet_permission_name* permission) {
    if (!permission) {
        return false;
    }
    struct Entry {
        const char* name;
        workerlet_permission_name permission;
    };
    static const Entry entries[] = {{"read", WORKERLET_PERMISSION_READ},
                                    {"write", WORKERLET_PERMISSION_WRITE},
                                    {"net", WORKERLET_PERMISSION_NET},
                                    {"env", WORKERLET_PERMISSION_ENV},
                                    {"sys", WORKERLET_PERMISSION_SYS},
                                    {"ffi", WORKERLET_PERMISSION_FFI},
                                    {"rawSocket", WORKERLET_PERMISSION_RAW_SOCKET},
                                    {"stdio", WORKERLET_PERMISSION_STDIO},
                                    {"storage", WORKERLET_PERMISSION_STORAGE},
                                    {"engine", WORKERLET_PERMISSION_ENGINE}};
    for (size_t index = 0; index < sizeof(entries) / sizeof(entries[0]); ++index) {
        if (name == entries[index].name) {
            *permission = entries[index].permission;
            return true;
        }
    }
    return false;
}

workerlet::PermissionDecision WorkerRuntime::effective_query(workerlet_permission_name permission,
                                                             const std::string& resource,
                                                             uint16_t port) const {
    workerlet::PermissionDecision decision =
        config_.capability_policy.query(permission, resource, port);
    if (permission != WORKERLET_PERMISSION_NET || !config_.legacy_egress_configured) {
        return decision;
    }
    if (resource.empty() || port == 0) {
        const workerlet_permission_state legacy = config_.egress_policy.query_state();
        if (decision.state == WORKERLET_PERMISSION_STATE_DENIED ||
            legacy == WORKERLET_PERMISSION_STATE_DENIED) {
            decision.state = WORKERLET_PERMISSION_STATE_DENIED;
        } else if (decision.state == WORKERLET_PERMISSION_STATE_GRANTED &&
                   legacy == WORKERLET_PERMISSION_STATE_GRANTED) {
            decision.state = WORKERLET_PERMISSION_STATE_GRANTED;
        } else {
            decision.state = WORKERLET_PERMISSION_STATE_PARTIAL;
        }
        decision.rule_id = 0;
        return decision;
    }
    const workerlet::EgressDecision legacy = config_.egress_policy.decide_host(resource, port);
    if (decision.state == WORKERLET_PERMISSION_STATE_GRANTED && !legacy.allowed) {
        decision.state = WORKERLET_PERMISSION_STATE_DENIED;
        decision.rule_id = legacy.rule_id;
    }
    return decision;
}

JSValue WorkerRuntime::js_permission_query(JSContext* ctx, JSValueConst, int argc,
                                           JSValueConst* argv) {
    if (!g_worker || argc < 1 || !JS_IsObject(argv[0])) {
        return JS_ThrowTypeError(ctx, "permission query requires a descriptor");
    }
    JSValue name_value = JS_GetPropertyStr(ctx, argv[0], "name");
    if (JS_IsException(name_value)) {
        return JS_EXCEPTION;
    }
    if (!JS_IsString(name_value)) {
        JS_FreeValue(ctx, name_value);
        return JS_ThrowTypeError(ctx, "permission name must be a string");
    }
    const std::string name = to_string(ctx, name_value);
    JS_FreeValue(ctx, name_value);

    // §6.3: permission queries are worker-scope legal (module load)
    // but must be rejected from terminal requests.
    if (!g_worker->require_active_request(ctx, 0, false, true) && JS_HasException(ctx)) {
        return JS_EXCEPTION;
    }

    workerlet_permission_name permission = WORKERLET_PERMISSION_NONE;
    if (!permission_from_name(name, &permission)) {
        g_worker->emit_audit(WORKERLET_AUDIT_STAGE_QUERY, WORKERLET_AUDIT_UNAVAILABLE,
                             g_worker->active_request_id(), 0, "workerlet:permissions", name,
                             "unknown", std::string());
        return JS_ThrowRangeError(ctx, "unknown permission: %s", name.c_str());
    }

    std::string resource;
    uint16_t port = 0;
    const char* property = NULL;
    if (permission == WORKERLET_PERMISSION_NET) {
        JSValue host = JS_GetPropertyStr(ctx, argv[0], "host");
        JSValue port_value = JS_GetPropertyStr(ctx, argv[0], "port");
        if (JS_IsException(host) || JS_IsException(port_value)) {
            JS_FreeValue(ctx, host);
            JS_FreeValue(ctx, port_value);
            return JS_EXCEPTION;
        }
        const bool has_host = !JS_IsUndefined(host);
        const bool has_port = !JS_IsUndefined(port_value);
        if (has_host != has_port || (has_host && !JS_IsString(host))) {
            JS_FreeValue(ctx, host);
            JS_FreeValue(ctx, port_value);
            return JS_ThrowTypeError(ctx, "net query requires both host and port");
        }
        if (has_host) {
            resource = to_string(ctx, host);
            uint32_t port_number = 0;
            if (JS_ToUint32(ctx, &port_number, port_value) || port_number == 0 ||
                port_number > 65535) {
                JS_FreeValue(ctx, host);
                JS_FreeValue(ctx, port_value);
                return JS_ThrowRangeError(ctx, "invalid net query port");
            }
            port = static_cast<uint16_t>(port_number);
        }
        JS_FreeValue(ctx, host);
        JS_FreeValue(ctx, port_value);
    } else {
        switch (permission) {
        case WORKERLET_PERMISSION_READ:
        case WORKERLET_PERMISSION_WRITE:
        case WORKERLET_PERMISSION_FFI:
            property = "path";
            break;
        case WORKERLET_PERMISSION_ENV:
            property = "variable";
            break;
        case WORKERLET_PERMISSION_SYS:
            property = "kind";
            break;
        case WORKERLET_PERMISSION_STDIO:
            property = "stream";
            break;
        case WORKERLET_PERMISSION_STORAGE:
            property = "namespace";
            break;
        case WORKERLET_PERMISSION_ENGINE:
            property = "operation";
            break;
        case WORKERLET_PERMISSION_RAW_SOCKET:
        case WORKERLET_PERMISSION_NONE:
        case WORKERLET_PERMISSION_NET:
            break;
        }
        if (property) {
            JSValue value = JS_GetPropertyStr(ctx, argv[0], property);
            if (JS_IsException(value)) {
                return JS_EXCEPTION;
            }
            if (!JS_IsUndefined(value)) {
                if (!JS_IsString(value)) {
                    JS_FreeValue(ctx, value);
                    return JS_ThrowTypeError(ctx, "permission resource must be a string");
                }
                resource = to_string(ctx, value);
            }
            JS_FreeValue(ctx, value);
        }
    }

    const workerlet::PermissionDecision decision =
        g_worker->effective_query(permission, resource, port);
    const std::string audit_resource = permission == WORKERLET_PERMISSION_NET && !resource.empty()
                                           ? resource + ":" + std::to_string(port)
                                           : resource;
    g_worker->emit_audit(WORKERLET_AUDIT_STAGE_QUERY, audit_decision(decision.state),
                         g_worker->active_request_id(), decision.rule_id, "workerlet:permissions",
                         workerlet::permission_name(permission),
                         workerlet::permission_resource_kind(permission), audit_resource);
    return JS_NewString(ctx, workerlet::permission_state_name(decision.state));
}

int WorkerRuntime::permissions_module_init(JSContext* ctx, JSModuleDef* module) {
    JSValue permissions = JS_NewObject(ctx);
    if (JS_IsException(permissions)) {
        return -1;
    }
    const int defined = JS_DefinePropertyValueStr(
        ctx, permissions, "query", JS_NewCFunction(ctx, js_permission_query, "query", 1),
        JS_PROP_ENUMERABLE);
    if (defined <= 0 || JS_FreezeObject(ctx, permissions) < 0) {
        JS_FreeValue(ctx, permissions);
        return -1;
    }
    return JS_SetModuleExport(ctx, module, "permissions", permissions);
}

JSValue WorkerRuntime::js_env_get(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (!g_worker || argc < 1 || !JS_IsString(argv[0])) {
        return JS_ThrowTypeError(ctx, "environment variable name must be a string");
    }
    const std::string name = to_string(ctx, argv[0]);
    const workerlet::PermissionDecision decision =
        g_worker->config_.capability_policy.evaluate(WORKERLET_PERMISSION_ENV, name);
    if (decision.resource != name || name.find('*') != std::string::npos) {
        return JS_ThrowRangeError(ctx, "invalid environment variable name");
    }
    if (decision.state != WORKERLET_PERMISSION_STATE_GRANTED) {
        g_worker->emit_audit(WORKERLET_AUDIT_STAGE_OPERATION, WORKERLET_AUDIT_DENY,
                             g_worker->active_request_id(), decision.rule_id, "workerlet:env",
                             "env", "variable", decision.resource);
        return JS_ThrowReferenceError(ctx, "environment access denied: %s", name.c_str());
    }
    std::string value;
    const bool present = g_worker->config_.capability_policy.env_value(name, &value);
    g_worker->emit_audit(WORKERLET_AUDIT_STAGE_OPERATION, WORKERLET_AUDIT_ALLOW,
                         g_worker->active_request_id(), decision.rule_id, "workerlet:env", "env",
                         "variable", decision.resource);
    if (!present) {
        return JS_UNDEFINED;
    }
    return JS_NewStringLen(ctx, value.data(), value.size());
}

int WorkerRuntime::env_module_init(JSContext* ctx, JSModuleDef* module) {
    JSValue environment = JS_NewObject(ctx);
    if (JS_IsException(environment)) {
        return -1;
    }
    const int defined = JS_DefinePropertyValueStr(
        ctx, environment, "get", JS_NewCFunction(ctx, js_env_get, "get", 1), JS_PROP_ENUMERABLE);
    if (defined <= 0 || JS_FreezeObject(ctx, environment) < 0) {
        JS_FreeValue(ctx, environment);
        return -1;
    }
    return JS_SetModuleExport(ctx, module, "env", environment);
}

JSValue WorkerRuntime::js_system_get(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (!g_worker || argc < 1 || !JS_IsString(argv[0])) {
        return JS_ThrowTypeError(ctx, "system information kind must be a string");
    }
    const std::string kind = to_string(ctx, argv[0]);
    const bool supported = kind == "runtimeVersion" || kind == "featureFlags";
    if (!supported) {
        g_worker->emit_audit(WORKERLET_AUDIT_STAGE_OPERATION, WORKERLET_AUDIT_UNAVAILABLE,
                             g_worker->active_request_id(), 0, "workerlet:system", "sys", "kind",
                             kind);
        return JS_ThrowRangeError(ctx, "system information is unavailable: %s", kind.c_str());
    }
    const workerlet::PermissionDecision decision =
        g_worker->config_.capability_policy.query(WORKERLET_PERMISSION_SYS, kind, 0);
    if (decision.state != WORKERLET_PERMISSION_STATE_GRANTED) {
        g_worker->emit_audit(WORKERLET_AUDIT_STAGE_OPERATION,
                             decision.state == WORKERLET_PERMISSION_STATE_UNAVAILABLE
                                 ? WORKERLET_AUDIT_UNAVAILABLE
                                 : WORKERLET_AUDIT_DENY,
                             g_worker->active_request_id(), decision.rule_id, "workerlet:system",
                             "sys", "kind", kind);
        return JS_ThrowReferenceError(ctx, "system information access denied: %s", kind.c_str());
    }
    g_worker->emit_audit(WORKERLET_AUDIT_STAGE_OPERATION, WORKERLET_AUDIT_ALLOW,
                         g_worker->active_request_id(), decision.rule_id, "workerlet:system", "sys",
                         "kind", kind);
    if (kind == "runtimeVersion") {
        return JS_NewString(ctx, WORKERLET_RUNTIME_VERSION);
    }

    JSValue flags = JS_NewObject(ctx);
    if (JS_IsException(flags)) {
        return JS_EXCEPTION;
    }
    const int profile = JS_DefinePropertyValueStr(ctx, flags, "profile",
                                                  JS_NewString(ctx, "WORKERLET-MIN-2025-subset-v1"),
                                                  JS_PROP_ENUMERABLE);
    const int bytecode = JS_DefinePropertyValueStr(ctx, flags, "trustedBytecode",
                                                   JS_NewBool(ctx, true), JS_PROP_ENUMERABLE);
    const int wasm =
        JS_DefinePropertyValueStr(ctx, flags, "wasm", JS_NewBool(ctx, true), JS_PROP_ENUMERABLE);
    const int policy = JS_DefinePropertyValueStr(
        ctx, flags, "capabilityPolicyVersion",
        JS_NewUint32(ctx, WORKERLET_CAPABILITY_POLICY_VERSION), JS_PROP_ENUMERABLE);
    if (profile <= 0 || bytecode <= 0 || wasm <= 0 || policy <= 0 ||
        JS_FreezeObject(ctx, flags) < 0) {
        JS_FreeValue(ctx, flags);
        return JS_EXCEPTION;
    }
    return flags;
}

int WorkerRuntime::system_module_init(JSContext* ctx, JSModuleDef* module) {
    JSValue system = JS_NewObject(ctx);
    if (JS_IsException(system)) {
        return -1;
    }
    const int defined = JS_DefinePropertyValueStr(
        ctx, system, "get", JS_NewCFunction(ctx, js_system_get, "get", 1), JS_PROP_ENUMERABLE);
    if (defined <= 0 || JS_FreezeObject(ctx, system) < 0) {
        JS_FreeValue(ctx, system);
        return -1;
    }
    return JS_SetModuleExport(ctx, module, "system", system);
}

bool WorkerRuntime::storage_arguments(JSContext* ctx, int argc, JSValueConst* argv, int required,
                                      std::string* storage_namespace, std::string* key,
                                      std::string* value) {
    if (g_worker && !g_worker->user_io_allowed()) {
        JS_ThrowInternalError(ctx, "request no longer allows I/O");
        return false;
    }
    if (!g_worker || argc < required || !JS_IsString(argv[0]) ||
        (required >= 2 && !JS_IsString(argv[1])) || (required >= 3 && !JS_IsString(argv[2]))) {
        JS_ThrowTypeError(ctx, "storage namespace, key, and value must be strings");
        return false;
    }
    if (!to_bytes(ctx, argv[0], storage_namespace)) {
        return false;
    }
    const workerlet::PermissionDecision decision = g_worker->config_.capability_policy.query(
        WORKERLET_PERMISSION_STORAGE, *storage_namespace, 0);
    if (decision.resource != *storage_namespace) {
        g_worker->emit_audit(WORKERLET_AUDIT_STAGE_OPERATION, WORKERLET_AUDIT_DENY,
                             g_worker->active_request_id(), 0, "workerlet:storage", "storage",
                             "namespace", "<invalid>");
        JS_ThrowRangeError(ctx, "invalid storage namespace");
        return false;
    }
    if (decision.state != WORKERLET_PERMISSION_STATE_GRANTED) {
        g_worker->emit_audit(WORKERLET_AUDIT_STAGE_OPERATION, WORKERLET_AUDIT_DENY,
                             g_worker->active_request_id(), decision.rule_id, "workerlet:storage",
                             "storage", "namespace", decision.resource);
        JS_ThrowReferenceError(ctx, "storage access denied: %s", storage_namespace->c_str());
        return false;
    }
    if (required >= 2) {
        if (!to_bytes(ctx, argv[1], key)) {
            return false;
        }
        if (key->empty() || key->size() > kStorageKeyLimit ||
            key->find('\0') != std::string::npos) {
            g_worker->emit_audit(WORKERLET_AUDIT_STAGE_OPERATION, WORKERLET_AUDIT_DENY,
                                 g_worker->active_request_id(), decision.rule_id,
                                 "workerlet:storage", "storage", "namespace", decision.resource);
            JS_ThrowRangeError(ctx, "invalid storage key");
            return false;
        }
    }
    if (required >= 3) {
        if (!to_bytes(ctx, argv[2], value)) {
            return false;
        }
        if (value->size() > kStorageValueLimit) {
            g_worker->emit_audit(WORKERLET_AUDIT_STAGE_OPERATION, WORKERLET_AUDIT_DENY,
                                 g_worker->active_request_id(), decision.rule_id,
                                 "workerlet:storage", "storage", "namespace", decision.resource);
            JS_ThrowRangeError(ctx, "storage value exceeds 16384 bytes");
            return false;
        }
    }
    if (g_worker->storage_allow_audited_.insert(*storage_namespace).second) {
        g_worker->emit_audit(WORKERLET_AUDIT_STAGE_OPERATION, WORKERLET_AUDIT_ALLOW,
                             g_worker->active_request_id(), decision.rule_id, "workerlet:storage",
                             "storage", "namespace", decision.resource);
    }
    return true;
}

JSValue WorkerRuntime::js_storage_get(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    std::string storage_namespace;
    std::string key;
    std::string unused;
    if (!storage_arguments(ctx, argc, argv, 2, &storage_namespace, &key, &unused)) {
        return JS_EXCEPTION;
    }
    const std::map<std::string, StorageNamespace>::const_iterator space =
        g_worker->storage_.find(storage_namespace);
    if (space == g_worker->storage_.end()) {
        return JS_UNDEFINED;
    }
    const std::map<std::string, std::string>::const_iterator entry =
        space->second.entries.find(key);
    if (entry == space->second.entries.end()) {
        return JS_UNDEFINED;
    }
    return JS_NewStringLen(ctx, entry->second.data(), entry->second.size());
}

JSValue WorkerRuntime::js_storage_set(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    std::string storage_namespace;
    std::string key;
    std::string value;
    if (!storage_arguments(ctx, argc, argv, 3, &storage_namespace, &key, &value)) {
        return JS_EXCEPTION;
    }
    StorageNamespace& space = g_worker->storage_[storage_namespace];
    const std::map<std::string, std::string>::iterator existing = space.entries.find(key);
    const size_t old_size =
        existing == space.entries.end() ? 0 : existing->first.size() + existing->second.size();
    const size_t new_size = key.size() + value.size();
    if ((existing == space.entries.end() && space.entries.size() >= kStorageEntryLimit) ||
        new_size > kStorageNamespaceQuota ||
        space.bytes - old_size > kStorageNamespaceQuota - new_size) {
        const workerlet::PermissionDecision decision = g_worker->config_.capability_policy.query(
            WORKERLET_PERMISSION_STORAGE, storage_namespace, 0);
        g_worker->emit_audit(WORKERLET_AUDIT_STAGE_OPERATION, WORKERLET_AUDIT_DENY,
                             g_worker->active_request_id(), decision.rule_id, "workerlet:storage",
                             "storage", "namespace", storage_namespace);
        return JS_ThrowRangeError(ctx, "storage quota exceeded");
    }
    space.bytes = space.bytes - old_size + new_size;
    space.entries[key] = value;
    return JS_UNDEFINED;
}

JSValue WorkerRuntime::js_storage_delete(JSContext* ctx, JSValueConst, int argc,
                                         JSValueConst* argv) {
    std::string storage_namespace;
    std::string key;
    std::string unused;
    if (!storage_arguments(ctx, argc, argv, 2, &storage_namespace, &key, &unused)) {
        return JS_EXCEPTION;
    }
    std::map<std::string, StorageNamespace>::iterator space =
        g_worker->storage_.find(storage_namespace);
    if (space == g_worker->storage_.end()) {
        return JS_NewBool(ctx, false);
    }
    std::map<std::string, std::string>::iterator entry = space->second.entries.find(key);
    if (entry == space->second.entries.end()) {
        return JS_NewBool(ctx, false);
    }
    space->second.bytes -= entry->first.size() + entry->second.size();
    space->second.entries.erase(entry);
    if (space->second.entries.empty()) {
        g_worker->storage_.erase(space);
    }
    return JS_NewBool(ctx, true);
}

JSValue WorkerRuntime::js_storage_clear(JSContext* ctx, JSValueConst, int argc,
                                        JSValueConst* argv) {
    std::string storage_namespace;
    std::string unused_key;
    std::string unused_value;
    if (!storage_arguments(ctx, argc, argv, 1, &storage_namespace, &unused_key, &unused_value)) {
        return JS_EXCEPTION;
    }
    g_worker->storage_.erase(storage_namespace);
    return JS_UNDEFINED;
}

JSValue WorkerRuntime::js_storage_keys(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    std::string storage_namespace;
    std::string unused_key;
    std::string unused_value;
    if (!storage_arguments(ctx, argc, argv, 1, &storage_namespace, &unused_key, &unused_value)) {
        return JS_EXCEPTION;
    }
    JSValue keys = JS_NewArray(ctx);
    if (JS_IsException(keys)) {
        return keys;
    }
    uint32_t index = 0;
    const std::map<std::string, StorageNamespace>::const_iterator space =
        g_worker->storage_.find(storage_namespace);
    if (space != g_worker->storage_.end()) {
        for (std::map<std::string, std::string>::const_iterator entry =
                 space->second.entries.begin();
             entry != space->second.entries.end(); ++entry) {
            if (JS_SetPropertyUint32(
                    ctx, keys, index++,
                    JS_NewStringLen(ctx, entry->first.data(), entry->first.size())) < 0) {
                JS_FreeValue(ctx, keys);
                return JS_EXCEPTION;
            }
        }
    }
    if (JS_FreezeObject(ctx, keys) < 0) {
        JS_FreeValue(ctx, keys);
        return JS_EXCEPTION;
    }
    return keys;
}

int WorkerRuntime::storage_module_init(JSContext* ctx, JSModuleDef* module) {
    struct Method {
        const char* name;
        JSCFunction* function;
        int argc;
    };
    static const Method methods[] = {{"get", js_storage_get, 2},
                                     {"set", js_storage_set, 3},
                                     {"delete", js_storage_delete, 2},
                                     {"clear", js_storage_clear, 1},
                                     {"keys", js_storage_keys, 1}};
    JSValue storage = JS_NewObject(ctx);
    if (JS_IsException(storage)) {
        return -1;
    }
    for (size_t index = 0; index < sizeof(methods) / sizeof(methods[0]); ++index) {
        if (JS_DefinePropertyValueStr(ctx, storage, methods[index].name,
                                      JS_NewCFunction(ctx, methods[index].function,
                                                      methods[index].name, methods[index].argc),
                                      JS_PROP_ENUMERABLE) <= 0) {
            JS_FreeValue(ctx, storage);
            return -1;
        }
    }
    if (JS_FreezeObject(ctx, storage) < 0) {
        JS_FreeValue(ctx, storage);
        return -1;
    }
    return JS_SetModuleExport(ctx, module, "storage", storage);
}

JSValue WorkerRuntime::js_stdio_write(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (g_worker && !g_worker->user_io_allowed()) {
        JS_ThrowInternalError(ctx, "request no longer allows I/O");
        return JS_EXCEPTION;
    }
    if (!g_worker || argc < 2 || !JS_IsString(argv[0]) || !JS_IsString(argv[1])) {
        return JS_ThrowTypeError(ctx, "stdio stream and message must be strings");
    }
    std::string stream;
    std::string message;
    if (!to_bytes(ctx, argv[0], &stream) || !to_bytes(ctx, argv[1], &message)) {
        return JS_EXCEPTION;
    }
    const workerlet::PermissionDecision decision =
        g_worker->config_.capability_policy.query(WORKERLET_PERMISSION_STDIO, stream, 0);
    if (decision.resource != stream ||
        (stream != "stdin" && stream != "stdout" && stream != "stderr")) {
        g_worker->emit_audit(WORKERLET_AUDIT_STAGE_OPERATION, WORKERLET_AUDIT_DENY,
                             g_worker->active_request_id(), 0, "workerlet:stdio", "stdio", "stream",
                             "<invalid>");
        return JS_ThrowRangeError(ctx, "invalid stdio stream");
    }
    if (decision.state == WORKERLET_PERMISSION_STATE_UNAVAILABLE) {
        g_worker->emit_audit(WORKERLET_AUDIT_STAGE_OPERATION, WORKERLET_AUDIT_UNAVAILABLE,
                             g_worker->active_request_id(), 0, "workerlet:stdio", "stdio", "stream",
                             stream);
        return JS_ThrowReferenceError(ctx, "stdio stream is unavailable: %s", stream.c_str());
    }
    if (decision.state != WORKERLET_PERMISSION_STATE_GRANTED) {
        g_worker->emit_audit(WORKERLET_AUDIT_STAGE_OPERATION, WORKERLET_AUDIT_DENY,
                             g_worker->active_request_id(), decision.rule_id, "workerlet:stdio",
                             "stdio", "stream", stream);
        return JS_ThrowReferenceError(ctx, "stdio access denied: %s", stream.c_str());
    }
    if (message.size() > kStdioMessageLimit) {
        g_worker->emit_audit(WORKERLET_AUDIT_STAGE_OPERATION, WORKERLET_AUDIT_DENY,
                             g_worker->active_request_id(), decision.rule_id, "workerlet:stdio",
                             "stdio", "stream", stream);
        return JS_ThrowRangeError(ctx, "stdio message exceeds 16384 bytes");
    }
    if (g_worker->stdio_allow_audited_.insert(stream).second) {
        g_worker->emit_audit(WORKERLET_AUDIT_STAGE_OPERATION, WORKERLET_AUDIT_ALLOW,
                             g_worker->active_request_id(), decision.rule_id, "workerlet:stdio",
                             "stdio", "stream", stream);
    }
    workerlet::protocol::Frame frame;
    frame.type = workerlet::protocol::kLog;
    frame.flags = 0;
    frame.request_id = g_worker->active_request_id();
    append_string16(&frame.payload, reinterpret_cast<const uint8_t*>(stream.data()), stream.size());
    frame.payload.insert(frame.payload.end(), message.begin(), message.end());
    if (!g_worker->queue_output(frame)) {
        return JS_ThrowInternalError(ctx, "stdio output queue is full");
    }
    return JS_UNDEFINED;
}

int WorkerRuntime::stdio_module_init(JSContext* ctx, JSModuleDef* module) {
    JSValue stdio = JS_NewObject(ctx);
    if (JS_IsException(stdio)) {
        return -1;
    }
    if (JS_DefinePropertyValueStr(ctx, stdio, "write",
                                  JS_NewCFunction(ctx, js_stdio_write, "write", 2),
                                  JS_PROP_ENUMERABLE) <= 0 ||
        JS_FreezeObject(ctx, stdio) < 0) {
        JS_FreeValue(ctx, stdio);
        return -1;
    }
    return JS_SetModuleExport(ctx, module, "stdio", stdio);
}

int WorkerRuntime::open_read_path(const std::string& path, int flags) {
#if defined(__linux__) && defined(SYS_openat2)
    struct open_how how = {};
    how.flags = static_cast<uint64_t>(flags | O_CLOEXEC | O_NONBLOCK);
    how.resolve = RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS;
    return static_cast<int>(syscall(SYS_openat2, AT_FDCWD, path.c_str(), &how, sizeof(how)));
#elif defined(__APPLE__)
    // macOS has no openat2: reproduce the same no-symlink component
    // semantics with a dirfd walk. Every intermediate component is
    // opened O_NOFOLLOW|O_DIRECTORY and the final component is opened
    // O_NOFOLLOW with the caller's flags, so a symlink anywhere in the
    // path fails with ELOOP.
    if (path.empty() || path[0] != '/') {
        errno = EINVAL;
        return -1;
    }
    if (path == "/") {
        return open("/", flags | O_CLOEXEC | O_NONBLOCK);
    }
    int dir_fd = open("/", O_RDONLY | O_CLOEXEC | O_DIRECTORY);
    if (dir_fd < 0) {
        return -1;
    }
    std::size_t begin = 1;
    while (begin < path.size()) {
        const std::size_t end = path.find('/', begin);
        const std::string component =
            path.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
        const bool last = end == std::string::npos;
        if (component.empty() || component == "." || component == "..") {
            close(dir_fd);
            errno = EINVAL;
            return -1;
        }
        const int next =
            openat(dir_fd, component.c_str(),
                   (last ? flags : O_RDONLY | O_DIRECTORY) | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        const int saved = errno;
        close(dir_fd);
        if (next < 0) {
            errno = saved;
            return -1;
        }
        if (last) {
            return next;
        }
        dir_fd = next;
        begin = end + 1;
    }
    close(dir_fd);
    errno = EINVAL;
    return -1;
#elif defined(_WIN32)
    // Drive-letter canonical path opened without following any
    // reparse point. O_DIRECTORY is handled by list_windows_directory.
    (void)flags;
    return open_windows_read_path(path, false);
#else
    (void)path;
    (void)flags;
    errno = ENOSYS;
    return -1;
#endif
}

bool WorkerRuntime::fs_path(JSContext* ctx, int argc, JSValueConst* argv, std::string* path,
                            workerlet::PermissionDecision* decision) {
    if (g_worker && !g_worker->user_io_allowed()) {
        JS_ThrowInternalError(ctx, "request no longer allows I/O");
        return false;
    }
    if (!g_worker || argc < 1 || !JS_IsString(argv[0])) {
        JS_ThrowTypeError(ctx, "filesystem path must be a string");
        return false;
    }
    if (!to_bytes(ctx, argv[0], path)) {
        return false;
    }
#if defined(_WIN32)
    {
        std::string normalized;
        if (!normalize_windows_fs_path(*path, &normalized)) {
            JS_ThrowRangeError(ctx, "invalid filesystem path");
            return false;
        }
        *path = std::move(normalized);
    }
#endif
    *decision = g_worker->config_.capability_policy.query(WORKERLET_PERMISSION_READ, *path, 0);
    if (decision->resource != *path) {
        g_worker->emit_audit(WORKERLET_AUDIT_STAGE_OPERATION, WORKERLET_AUDIT_DENY,
                             g_worker->active_request_id(), 0, "workerlet:fs", "read", "path",
                             "<invalid>");
        JS_ThrowRangeError(ctx, "invalid filesystem path");
        return false;
    }
    if (decision->state != WORKERLET_PERMISSION_STATE_GRANTED) {
        g_worker->emit_audit(WORKERLET_AUDIT_STAGE_OPERATION, WORKERLET_AUDIT_DENY,
                             g_worker->active_request_id(), decision->rule_id, "workerlet:fs",
                             "read", "path", decision->resource);
        JS_ThrowReferenceError(ctx, "filesystem access denied: %s", path->c_str());
        return false;
    }
    if (g_worker->fs_allow_audited_.insert(*path).second) {
        g_worker->emit_audit(WORKERLET_AUDIT_STAGE_OPERATION, WORKERLET_AUDIT_ALLOW,
                             g_worker->active_request_id(), decision->rule_id, "workerlet:fs",
                             "read", "path", decision->resource);
    }
    return true;
}

JSValue WorkerRuntime::fs_open_error(JSContext* ctx, const std::string& path,
                                     const workerlet::PermissionDecision& decision,
                                     int error_number) {
    g_worker->emit_audit(WORKERLET_AUDIT_STAGE_OPERATION, WORKERLET_AUDIT_DENY,
                         g_worker->active_request_id(), decision.rule_id, "workerlet:fs", "read",
                         "path", path);
    if (error_number == ELOOP) {
        return JS_ThrowReferenceError(ctx, "filesystem symlinks are disabled");
    }
    if (error_number == ENOSYS) {
        return JS_ThrowReferenceError(ctx, "secure filesystem access is unavailable");
    }
    return JS_ThrowReferenceError(ctx, "filesystem operation failed");
}

JSValue WorkerRuntime::js_fs_read_text(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    std::string path;
    workerlet::PermissionDecision decision;
    if (!fs_path(ctx, argc, argv, &path, &decision)) {
        return JS_EXCEPTION;
    }
#if defined(_WIN32)
    if (!g_worker->win32_handle_quota_allows(1u)) {
        return fs_open_error(ctx, path, decision, EMFILE);
    }
#endif
    const int descriptor = open_read_path(path, O_RDONLY);
    if (descriptor < 0) {
        return fs_open_error(ctx, path, decision, errno);
    }
    struct stat info = {};
    if (fstat(descriptor, &info) != 0 || !WORKERLET_FS_ISREG(info.st_mode)) {
        const int saved = errno == 0 ? EINVAL : errno;
        close(descriptor);
        return fs_open_error(ctx, path, decision, saved);
    }
    if (info.st_size < 0 || static_cast<uint64_t>(info.st_size) > kFsFileLimit) {
        close(descriptor);
        g_worker->emit_audit(WORKERLET_AUDIT_STAGE_OPERATION, WORKERLET_AUDIT_DENY,
                             g_worker->active_request_id(), decision.rule_id, "workerlet:fs",
                             "read", "path", path);
        return JS_ThrowRangeError(ctx, "filesystem file exceeds 1048576 bytes");
    }
    std::string contents;
    contents.resize(static_cast<size_t>(info.st_size));
    size_t offset = 0;
    while (offset < contents.size()) {
#if defined(_WIN32)
        // MSVC read() takes an unsigned int count; the 1 MiB cap keeps
        // the cast lossless.
        const ssize_t count = read(descriptor, &contents[offset],
                                   static_cast<unsigned int>(contents.size() - offset));
#else
        const ssize_t count = read(descriptor, &contents[offset], contents.size() - offset);
#endif
        if (count > 0) {
            offset += static_cast<size_t>(count);
            continue;
        }
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count < 0 && errno == EAGAIN) {
            continue;
        }
        if (count == 0) {
            contents.resize(offset);
            break;
        }
        const int saved = errno;
        close(descriptor);
        return fs_open_error(ctx, path, decision, saved);
    }
    close(descriptor);
    return JS_NewStringLen(ctx, contents.data(), contents.size());
}

JSValue WorkerRuntime::js_fs_stat(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    std::string path;
    workerlet::PermissionDecision decision;
    if (!fs_path(ctx, argc, argv, &path, &decision)) {
        return JS_EXCEPTION;
    }
#if defined(_WIN32)
    if (!g_worker->win32_handle_quota_allows(1u)) {
        return fs_open_error(ctx, path, decision, EMFILE);
    }
#endif
    const int descriptor = open_read_path(path, O_RDONLY);
    if (descriptor < 0) {
        return fs_open_error(ctx, path, decision, errno);
    }
    struct stat info = {};
    if (fstat(descriptor, &info) != 0 ||
        (!WORKERLET_FS_ISREG(info.st_mode) && !WORKERLET_FS_ISDIR(info.st_mode))) {
        const int saved = errno == 0 ? EINVAL : errno;
        close(descriptor);
        return fs_open_error(ctx, path, decision, saved);
    }
    close(descriptor);
    JSValue result = JS_NewObject(ctx);
    if (JS_IsException(result)) {
        return result;
    }
    const char* type = WORKERLET_FS_ISDIR(info.st_mode) ? "directory" : "file";
    if (JS_DefinePropertyValueStr(ctx, result, "type", JS_NewString(ctx, type),
                                  JS_PROP_ENUMERABLE) <= 0 ||
        JS_DefinePropertyValueStr(ctx, result, "size",
                                  JS_NewInt64(ctx, static_cast<int64_t>(info.st_size)),
                                  JS_PROP_ENUMERABLE) <= 0 ||
        JS_FreezeObject(ctx, result) < 0) {
        JS_FreeValue(ctx, result);
        return JS_EXCEPTION;
    }
    return result;
}

JSValue WorkerRuntime::js_fs_list(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    std::string path;
    workerlet::PermissionDecision decision;
    if (!fs_path(ctx, argc, argv, &path, &decision)) {
        return JS_EXCEPTION;
    }
    std::vector<std::string> entries;
#if defined(_WIN32)
    if (!g_worker->win32_handle_quota_allows(1u)) {
        return fs_open_error(ctx, path, decision, EMFILE);
    }
    if (!list_windows_directory(path, &entries)) {
        if (errno == 0) {
            entries.clear();
        } else {
            return fs_open_error(ctx, path, decision, errno);
        }
    }
#else
    const int descriptor = open_read_path(path, O_RDONLY | O_DIRECTORY);
    if (descriptor < 0) {
        return fs_open_error(ctx, path, decision, errno);
    }
    DIR* directory = fdopendir(descriptor);
    if (!directory) {
        const int saved = errno;
        close(descriptor);
        return fs_open_error(ctx, path, decision, saved);
    }
    errno = 0;
    for (;;) {
        struct dirent* entry = readdir(directory);
        if (!entry) {
            break;
        }
        if (std::strcmp(entry->d_name, ".") == 0 || std::strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        entries.push_back(entry->d_name);
    }
    const int read_error = errno;
    closedir(directory);
    if (read_error != 0) {
        return fs_open_error(ctx, path, decision, read_error);
    }
#endif
    if (entries.size() > kFsDirectoryEntryLimit) {
        g_worker->emit_audit(WORKERLET_AUDIT_STAGE_OPERATION, WORKERLET_AUDIT_DENY,
                             g_worker->active_request_id(), decision.rule_id, "workerlet:fs",
                             "read", "path", path);
        return JS_ThrowRangeError(ctx, "filesystem directory exceeds 1024 entries");
    }
    std::sort(entries.begin(), entries.end());
    JSValue result = JS_NewArray(ctx);
    if (JS_IsException(result)) {
        return result;
    }
    for (uint32_t index = 0; index < entries.size(); ++index) {
        if (JS_SetPropertyUint32(
                ctx, result, index,
                JS_NewStringLen(ctx, entries[index].data(), entries[index].size())) < 0) {
            JS_FreeValue(ctx, result);
            return JS_EXCEPTION;
        }
    }
    if (JS_FreezeObject(ctx, result) < 0) {
        JS_FreeValue(ctx, result);
        return JS_EXCEPTION;
    }
    return result;
}

int WorkerRuntime::fs_module_init(JSContext* ctx, JSModuleDef* module) {
    struct Method {
        const char* name;
        JSCFunction* function;
    };
    static const Method methods[] = {
        {"readText", js_fs_read_text}, {"stat", js_fs_stat}, {"list", js_fs_list}};
    JSValue fs = JS_NewObject(ctx);
    if (JS_IsException(fs)) {
        return -1;
    }
    for (size_t index = 0; index < sizeof(methods) / sizeof(methods[0]); ++index) {
        if (JS_DefinePropertyValueStr(
                ctx, fs, methods[index].name,
                JS_NewCFunction(ctx, methods[index].function, methods[index].name, 1),
                JS_PROP_ENUMERABLE) <= 0) {
            JS_FreeValue(ctx, fs);
            return -1;
        }
    }
    if (JS_FreezeObject(ctx, fs) < 0) {
        JS_FreeValue(ctx, fs);
        return -1;
    }
    return JS_SetModuleExport(ctx, module, "fs", fs);
}

JSModuleDef* WorkerRuntime::module_load(JSContext* ctx, const char* name, void*,
                                        JSValueConst attributes) {
    (void)attributes;
#ifdef WORKERLET_BENCHMARK_SQLITE_ONLY
    if (name && std::strcmp(name, "workerlet:sqlite") == 0) {
        return tjs_module_loader(ctx, "tjs:sqlite", NULL, attributes);
    }
    if (name && std::strcmp(name, "tjs:internal/core") == 0) {
        return tjs_module_loader(ctx, name, NULL, attributes);
    }
#endif
    if (is_utility_module(name)) {
        JSModuleDef* module = tjs__load_builtin(ctx, utility_implementation_module(name));
        if (!module) {
            JS_ThrowReferenceError(ctx, "module is unavailable: %s", name ? name : "<unknown>");
        }
        return module;
    }
    if (name && std::strcmp(name, "tjs:internal/core") == 0) {
        return tjs_module_loader(ctx, name, NULL, attributes);
    }
    if (name && std::strcmp(name, "workerlet:env") == 0) {
        JSModuleDef* module = JS_NewCModule(ctx, name, env_module_init);
        if (!module || JS_AddModuleExport(ctx, module, "env") < 0) {
            return NULL;
        }
        return module;
    }
    if (name && std::strcmp(name, "workerlet:system") == 0) {
        JSModuleDef* module = JS_NewCModule(ctx, name, system_module_init);
        if (!module || JS_AddModuleExport(ctx, module, "system") < 0) {
            return NULL;
        }
        return module;
    }
    if (name && std::strcmp(name, "workerlet:storage") == 0) {
        JSModuleDef* module = JS_NewCModule(ctx, name, storage_module_init);
        if (!module || JS_AddModuleExport(ctx, module, "storage") < 0) {
            return NULL;
        }
        return module;
    }
    if (name && std::strcmp(name, "workerlet:stdio") == 0) {
        JSModuleDef* module = JS_NewCModule(ctx, name, stdio_module_init);
        if (!module || JS_AddModuleExport(ctx, module, "stdio") < 0) {
            return NULL;
        }
        return module;
    }
    if (name && std::strcmp(name, "workerlet:fs") == 0) {
        JSModuleDef* module = JS_NewCModule(ctx, name, fs_module_init);
        if (!module || JS_AddModuleExport(ctx, module, "fs") < 0) {
            return NULL;
        }
        return module;
    }
    if (name && std::strncmp(name, "workerlet:binding/", 18) == 0) {
        return binding_facade_load(ctx, name, NULL, attributes);
    }
    if (g_worker && g_worker->config_.nodejs_compat_enabled && g_worker->node_compat_ && name &&
        std::strncmp(name, "node:", 5) == 0) {
        JSModuleDef* mod = g_worker->node_compat_->load_esm_module(ctx, name);
        if (!mod) {
            JS_ThrowReferenceError(ctx, "ERR_UNSUPPORTED_NODE_MODULE: %s", name);
        }
        return mod;
    }
    if (!name || std::strcmp(name, "workerlet:permissions") != 0) {
        JS_ThrowReferenceError(ctx, "module is unavailable: %s", name ? name : "<unknown>");
        return NULL;
    }
    JSModuleDef* module = JS_NewCModule(ctx, name, permissions_module_init);
    if (!module || JS_AddModuleExport(ctx, module, "permissions") < 0) {
        return NULL;
    }
    return module;
}

JSModuleDef* WorkerRuntime::binding_facade_load(JSContext* ctx, const char* name, void* opaque,
                                                JSValueConst attributes) {
    (void)opaque;
    (void)attributes;
    // normalize_module already verified the binding is declared.
    JSModuleDef* module = JS_NewCModule(ctx, name, binding_facade_init);
    if (module == NULL || JS_AddModuleExport(ctx, module, "default") < 0) {
        return NULL;
    }
    return module;
}

char* WorkerRuntime::normalize_module(JSContext* ctx, const char* base_name, const char* name,
                                      void* opaque) {
    WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
    const std::string module = name ? name : "<unknown>";
#ifdef WORKERLET_BENCHMARK_SQLITE_ONLY
    if (module == "workerlet:sqlite" || module == "tjs:internal/core") {
        self->emit_audit(WORKERLET_AUDIT_STAGE_MODULE, WORKERLET_AUDIT_ALLOW, 0, 0, module,
                         "benchmark-only module", "specifier", module);
        return js_strdup(ctx, module.c_str());
    }
#endif
    const bool trusted_utility_import =
        base_name && std::strcmp(base_name, "tjs:hashing") == 0 && module == "tjs:internal/core";
    if (trusted_utility_import) {
        self->emit_audit(WORKERLET_AUDIT_STAGE_MODULE, WORKERLET_AUDIT_ALLOW, 0, 0, module,
                         "trusted utility dependency", "specifier", module);
        return js_strdup(ctx, module.c_str());
    }
    if (module.compare(0, 18, "workerlet:binding/") == 0) {
        // §2.4/§7.6: Bindings are declared by LOAD_BINDING frames. A
        // declared import resolves to the synthetic facade; an
        // undeclared one fails here — it never lazily creates a
        // Binding Runtime.
        if (self->binding_table_index_.count(module.substr(18)) == 0) {
            self->denied_module_ = module;
            self->module_error_ = "binding is not declared: " + module;
            self->emit_audit(WORKERLET_AUDIT_STAGE_MODULE, WORKERLET_AUDIT_DENY, 0, 0, module,
                             "binding", "specifier", module);
            JS_ThrowReferenceError(ctx, "%s", self->module_error_.c_str());
            return NULL;
        }
        self->emit_audit(WORKERLET_AUDIT_STAGE_MODULE, WORKERLET_AUDIT_ALLOW, 0, 0, module,
                         "binding", "specifier", module);
        return js_strdup(ctx, module.c_str());
    }
    if (self->config_.nodejs_compat_enabled) {
        std::string canonical_node;
        const workerlet::NodeBuiltinKind kind =
            workerlet::classify_node_builtin_specifier(module, &canonical_node);
        if (kind == workerlet::NodeBuiltinKind::kSupported) {
            self->emit_audit(WORKERLET_AUDIT_STAGE_MODULE, WORKERLET_AUDIT_ALLOW, 0, 0,
                             canonical_node, "nodejs_compat", "specifier", module);
            return js_strdup(ctx, canonical_node.c_str());
        }
        if (kind == workerlet::NodeBuiltinKind::kUnsupported) {
            self->denied_module_ = canonical_node;
            self->module_error_ =
                "ERR_UNSUPPORTED_NODE_MODULE: Node.js built-in module is not supported in workerlet: " +
                canonical_node;
            self->emit_audit(WORKERLET_AUDIT_STAGE_MODULE, WORKERLET_AUDIT_DENY, 0, 0,
                             canonical_node, "nodejs_compat", "specifier", module);
            (void)JS_ThrowReferenceError(ctx, "%s", self->module_error_.c_str());
            JSValue exc = JS_GetException(ctx);
            if (JS_IsObject(exc)) {
                JS_DefinePropertyValueStr(ctx, exc, "code",
                                          JS_NewString(ctx, "ERR_UNSUPPORTED_NODE_MODULE"),
                                          JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
            }
            (void)JS_Throw(ctx, exc);
            return NULL;
        }
    }
    const workerlet::ModuleDecision decision =
        self->config_.capability_policy.module_decision(module);
    if (decision == workerlet::kModuleGranted) {
        self->emit_audit(WORKERLET_AUDIT_STAGE_MODULE, WORKERLET_AUDIT_ALLOW, 0, 0, module,
                         "module", "specifier", module);
        return js_strdup(ctx, module.c_str());
    }

    self->denied_module_ = module;
    workerlet_audit_stage stage = WORKERLET_AUDIT_STAGE_MODULE;
    workerlet_audit_decision audit = WORKERLET_AUDIT_DENY;
    if (decision == workerlet::kModuleUnavailable) {
        self->module_error_ = "module is unavailable: " + module;
        stage = WORKERLET_AUDIT_STAGE_BUILD;
        audit = WORKERLET_AUDIT_UNAVAILABLE;
    } else if (decision == workerlet::kModuleForbidden) {
        self->module_error_ = "module is forbidden: " + module;
    } else {
        self->module_error_ = "module is not authorized: " + module;
    }
    self->emit_audit(stage, audit, 0, 0, module, "module", "specifier", module);
    JS_ThrowReferenceError(ctx, "%s", self->module_error_.c_str());
    return NULL;
}

int WorkerRuntime::deny_attributes(JSContext* ctx, void*, JSValueConst attributes) {
    JSPropertyEnum* properties = NULL;
    uint32_t count = 0;
    if (JS_GetOwnPropertyNames(ctx, &properties, &count, attributes,
                               JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY)) {
        return -1;
    }
    JS_FreePropertyEnum(ctx, properties, count);
    if (count != 0) {
        JS_ThrowTypeError(ctx, "import attributes are disabled");
        return -1;
    }
    return 0;
}

void WorkerRuntime::seal_module_loader() {
    JS_SetModuleLoaderFunc2(JS_GetRuntime(ctx_), normalize_module, module_load, deny_attributes,
                            this);
}

bool WorkerRuntime::init_module_worker_runtime(std::string* error) {
    JSRuntime* rt = JS_GetRuntime(ctx_);
    if (execution_context_class_id_ == 0) {
        JS_NewClassID(rt, &execution_context_class_id_);
        JSClassDef def;
        std::memset(&def, 0, sizeof(def));
        def.class_name = "ExecutionContext";
        def.finalizer = execution_context_finalizer;
        if (JS_NewClass(rt, execution_context_class_id_, &def) < 0) {
            *error = "failed to register ExecutionContext class";
            return false;
        }
    }
    execution_context_proto_ = JS_NewObject(ctx_);
    execution_context_ctor_ = JS_NewCFunction2(ctx_, js_execution_context_ctor, "ExecutionContext",
                                               0, JS_CFUNC_constructor, 0);
    JSValue wait_until_fn = JS_NewCFunction(ctx_, js_execution_context_wait_until, "waitUntil", 1);
    if (JS_IsException(execution_context_proto_) || JS_IsException(execution_context_ctor_) ||
        JS_IsException(wait_until_fn)) {
        JS_FreeValue(ctx_, wait_until_fn);
        *error = "failed to allocate ExecutionContext prototype";
        return false;
    }
    if (JS_FreezeObject(ctx_, wait_until_fn) < 0 ||
        JS_DefinePropertyValueStr(ctx_, execution_context_proto_, "waitUntil", wait_until_fn,
                                  JS_PROP_ENUMERABLE) < 0) {
        *error = "failed to install ExecutionContext.prototype.waitUntil";
        return false;
    }
    if (JS_DefinePropertyValueStr(ctx_, execution_context_proto_, "constructor",
                                  JS_DupValue(ctx_, execution_context_ctor_), 0) < 0 ||
        JS_DefinePropertyValueStr(ctx_, execution_context_ctor_, "prototype",
                                  JS_DupValue(ctx_, execution_context_proto_), 0) < 0) {
        *error = "failed to wire ExecutionContext constructor";
        return false;
    }
    JSValue global = JS_GetGlobalObject(ctx_);
    JSValue symbol_ctor = JS_GetPropertyStr(ctx_, global, "Symbol");
    JSValue sym_to_string_tag = JS_IsObject(symbol_ctor)
                                    ? JS_GetPropertyStr(ctx_, symbol_ctor, "toStringTag")
                                    : JS_UNDEFINED;
    JS_FreeValue(ctx_, symbol_ctor);
    JS_FreeValue(ctx_, global);
    if (JS_IsSymbol(sym_to_string_tag)) {
        JSAtom tag_atom = JS_ValueToAtom(ctx_, sym_to_string_tag);
        const int rc = JS_DefinePropertyValue(ctx_, execution_context_proto_, tag_atom,
                                              JS_NewStringLen(ctx_, "ExecutionContext", 16), 0);
        JS_FreeAtom(ctx_, tag_atom);
        JS_FreeValue(ctx_, sym_to_string_tag);
        if (rc < 0) {
            *error = "failed to define ExecutionContext Symbol.toStringTag";
            return false;
        }
    } else {
        JS_FreeValue(ctx_, sym_to_string_tag);
    }
    if (JS_FreezeObject(ctx_, execution_context_ctor_) < 0 ||
        JS_FreezeObject(ctx_, execution_context_proto_) < 0) {
        *error = "failed to freeze ExecutionContext prototype";
        return false;
    }

    // Assemble Generation-stable, recursively frozen env object (module-worker-runtime.md §3.2).
    module_worker_env_ = JS_NewObject(ctx_);
    if (JS_IsException(module_worker_env_)) {
        *error = "failed to allocate module worker env object";
        return false;
    }
    for (const std::pair<std::string, std::string>& kv : config_.capability_policy.env_entries()) {
        JSValue val = JS_NewStringLen(ctx_, kv.second.data(), kv.second.size());
        if (JS_IsException(val) ||
            JS_DefinePropertyValueStr(ctx_, module_worker_env_, kv.first.c_str(), val,
                                      JS_PROP_ENUMERABLE) < 0) {
            *error = "failed to populate module worker env variable";
            return false;
        }
    }
    std::map<std::string, std::string> alias_by_id;
    for (const std::pair<std::string, std::string>& entry :
         config_.module_worker.binding_env_entries) {
        alias_by_id[entry.first] = entry.second;
    }
    for (size_t table_index = 0; table_index < binding_tables_.size(); ++table_index) {
        const std::string& binding_id = binding_tables_[table_index].id;
        const auto found = alias_by_id.find(binding_id);
        const std::string& env_name = found != alias_by_id.end() ? found->second : binding_id;
        JSValue facade = build_binding_facade(ctx_, table_index);
        if (JS_IsException(facade) ||
            JS_DefinePropertyValueStr(ctx_, module_worker_env_, env_name.c_str(), facade,
                                      JS_PROP_ENUMERABLE) < 0) {
            *error = "failed to attach binding facade to module worker env";
            return false;
        }
    }
    if (JS_FreezeObject(ctx_, module_worker_env_) < 0) {
        *error = "failed to freeze module worker env object";
        return false;
    }
    return true;
}

bool WorkerRuntime::load_application(std::string* error) {
    StartupGCWindow gc_window(ctx_);
    if (bundle_.empty()) {
        *error = "application bundle is empty";
        return false;
    }
    denied_module_.clear();
    module_error_.clear();
    JSValue module = JS_UNDEFINED;
    if (bundle_is_trusted_bytecode_) {
        const auto* image = bundle_.data();
        const size_t image_size = bundle_.size();
        if (ro_source_base_) {
            // Only use shared code after matching the complete trusted IPC payload.
            // The mapping outlives the runtime, including all lazy closures.
            size_t source_offset = 0;
            if (ro_source_len_ > image_size && image_size >= 8 &&
                std::memcmp(ro_source_base_, "QBC\0", 4) == 0) {
                if (std::memcmp(ro_source_base_, image, image_size) != 0) {
                    *error = "shared QBC image differs from trusted application bytecode";
                    return false;
                }
                image = reinterpret_cast<const uint8_t*>(ro_source_base_);
                source_offset = image_size;
                std::vector<uint8_t>().swap(bundle_);
            }
            QJS_SetImmutableSource(JS_GetRuntime(ctx_), ro_source_base_ + source_offset,
                                   ro_source_len_ - source_offset);
        }
        module =
            QJS_ReadLazyBytecode(ctx_, image, image_size, nullptr, nullptr, JS_READ_OBJ_BYTECODE);
        if (JS_IsException(module)) {
            const std::string exception = exception_string();
            if (!denied_module_.empty()) {
                *error = std::string("application module resolution failed: "
                                     "ReferenceError: ") +
                         module_error_;
            } else {
                *error = std::string("trusted application bytecode load failed: ") + exception;
            }
            return false;
        }
        if (JS_VALUE_GET_TAG(module) != JS_TAG_MODULE) {
            JS_FreeValue(ctx_, module);
            *error = "trusted application bytecode is not a module";
            return false;
        }
        struct TopLevelEvalGuard {
            WorkerRuntime* self;
            explicit TopLevelEvalGuard(WorkerRuntime* s) : self(s) {
                self->in_user_top_level_eval_ = true;
            }
            ~TopLevelEvalGuard() { self->in_user_top_level_eval_ = false; }
        } top_level_guard(this);

        JSModuleDef* definition = static_cast<JSModuleDef*>(JS_VALUE_GET_PTR(module));
        JSAtom module_name_atom = JS_GetModuleName(ctx_, definition);
        const char* module_name = JS_AtomToCString(ctx_, module_name_atom);
        const bool name_matches = module_name && bundle_name_ == module_name;
        if (module_name) {
            JS_FreeCString(ctx_, module_name);
        }
        JS_FreeAtom(ctx_, module_name_atom);
        if (!name_matches) {
            JS_FreeValue(ctx_, module);
            *error = "trusted application bytecode module name mismatch";
            return false;
        }
    } else {
        /*
             * QuickJS' lexer normally respects input_len, but some
             * end-of-input lookahead paths still expect a readable NUL
             * sentinel. The IPC payload is an exact-sized vector, so provide
             * that sentinel without including it in the source length.
             */
        const size_t source_size = bundle_.size();
        bundle_.push_back(0);
        module = JS_Eval(ctx_, reinterpret_cast<const char*>(&bundle_[0]), source_size,
                         bundle_name_.c_str(), JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    }
    if (JS_IsException(module)) {
        const std::string exception = exception_string();
        if (!denied_module_.empty()) {
            *error = std::string("application module resolution failed: "
                                 "ReferenceError: ") +
                     module_error_;
        } else {
            *error = std::string("application compile failed: ") + exception;
        }
        return false;
    }
    if (JS_ResolveModule(ctx_, module) < 0) {
        const std::string exception = exception_string();
        JS_FreeValue(ctx_, module);
        if (!denied_module_.empty()) {
            *error = std::string("application module resolution failed: "
                                 "ReferenceError: ") +
                     module_error_;
        } else {
            *error = std::string("application module resolution failed: ") + exception;
        }
        return false;
    }

    struct TopLevelEvalGuard {
        WorkerRuntime* self;
        explicit TopLevelEvalGuard(WorkerRuntime* s) : self(s) {
            self->in_user_top_level_eval_ = true;
        }
        ~TopLevelEvalGuard() { self->in_user_top_level_eval_ = false; }
    } top_level_guard(this);

    JSModuleDef* definition = static_cast<JSModuleDef*>(JS_VALUE_GET_PTR(module));
    JSValue evaluation = JS_EvalFunction(ctx_, JS_DupValue(ctx_, module));
    if (JS_IsException(evaluation)) {
        JS_FreeValue(ctx_, module);
        *error = std::string("application evaluation failed: ") + exception_string();
        return false;
    }
    drain_jobs();
    if (JS_PromiseState(ctx_, evaluation) == JS_PROMISE_REJECTED) {
        JSValue reason = JS_PromiseResult(ctx_, evaluation);
        *error = std::string("application evaluation rejected: ") + to_string(ctx_, reason);
        JS_FreeValue(ctx_, reason);
        JS_FreeValue(ctx_, evaluation);
        JS_FreeValue(ctx_, module);
        return false;
    }
    if (JS_PromiseState(ctx_, evaluation) == JS_PROMISE_PENDING) {
        *error = "application top-level await must settle without external I/O";
        JS_FreeValue(ctx_, evaluation);
        JS_FreeValue(ctx_, module);
        return false;
    }
    JS_FreeValue(ctx_, evaluation);

    JSValue module_namespace = JS_GetModuleNamespace(ctx_, definition);
    JSValue default_export = JS_GetPropertyStr(ctx_, module_namespace, "default");
    JSValue handler = JS_UNDEFINED;
    JSValue this_value = JS_UNDEFINED;
    if (JS_IsObject(default_export)) {
        JSValue candidate = JS_GetPropertyStr(ctx_, default_export, "fetch");
        if (JS_IsFunction(ctx_, candidate)) {
            handler = candidate;
            this_value = JS_DupValue(ctx_, default_export);
        } else {
            JS_FreeValue(ctx_, candidate);
        }
    }
    if (!JS_IsFunction(ctx_, handler)) {
        JS_FreeValue(ctx_, handler);
        handler = JS_GetPropertyStr(ctx_, module_namespace, "fetch");
        this_value = JS_UNDEFINED;
    }

    bool installed = false;
    if (JS_IsFunction(ctx_, handler)) {
        application_handler_ = JS_DupValue(ctx_, handler);
        application_handler_this_ = JS_DupValue(ctx_, this_value);
        installed = true;
    } else if (config_.service_worker_syntax_enabled && node_compat_ &&
               node_compat_->has_fetch_listeners()) {
        application_handler_ = node_compat_->get_service_worker_fetch_adapter(ctx_);
        application_handler_this_ = JS_UNDEFINED;
        installed = JS_IsFunction(ctx_, application_handler_) != 0;
    } else {
        *error = "application must export default.fetch or a named fetch function";
    }

    JS_FreeValue(ctx_, this_value);
    JS_FreeValue(ctx_, handler);
    JS_FreeValue(ctx_, default_export);
    JS_FreeValue(ctx_, module_namespace);
    JS_FreeValue(ctx_, module);
    if (installed) {
        // Module evaluation is a completed JavaScript task. Report its
        // deferred rejections before TJS_Run can dispatch already-due
        // timers, including handlers registered while the module ran.
        // Draining promise jobs alone lets such a timer erase the pending
        // rejection before either lifecycle event can be observed.
        PhaseGuard guard(this, WorkerPhase::kJS);
        tjs__execute_jobs(ctx_);
    }
    return installed;
}

void WorkerRuntime::drain_jobs() {
    if (runtime_ == NULL || TJS_AreRuntimeMicrotasksStopped(runtime_)) {
        return;
    }
    PhaseGuard guard(this, WorkerPhase::kJS);
    JSContext* job_ctx = NULL;
    while (!TJS_AreRuntimeMicrotasksStopped(runtime_) && JS_IsJobPending(JS_GetRuntime(ctx_))) {
        const int result = JS_ExecutePendingJob(JS_GetRuntime(ctx_), &job_ctx);
        if (result <= 0) {
            if (result == JS_JOB_TERMINAL_STOP) {
                TJS_StopRuntimeMicrotasks(runtime_);
            }
            if (diag_enabled_ && result < 0) {
                std::fprintf(stderr, "DRAIN EXCEPTION: %s\n", exception_string().c_str());
            }
            if (diag_enabled_) {
                std::fprintf(stderr, "DRAIN STOP result=%d jobs-pending=%d retained=%llu\n", result,
                             JS_IsJobPending(JS_GetRuntime(ctx_)) ? 1 : 0,
                             static_cast<unsigned long long>(retained_refs_));
            }
            break;
        }
    }
    // §7.4: the post-drain reclaim is deferred to the deadline tick
    // (callers set reclaim_pending_). Draining synchronously here
    // would reclaim while uv-loop timers that captured ctx_data at
    // creation (e.g. the abort path's setTimeout(reject, 0)) have
    // not fired yet, false-poisoning a clean cancellation.
    finish_connection_turns();
    if (inspector_enabled_ && inspector_paused_count_ == 0 && !in_interrupt_ipc_poll_) {
        drain_pending_cdp_inboxes();
        drain_deferred_runtime_frames();
        flush_output();
    }
}

std::string WorkerRuntime::exception_string() {
    JSValue exception = JS_GetException(ctx_);
    const std::string description = to_string(ctx_, exception);
    JSValue stack = JS_GetPropertyStr(ctx_, exception, "stack");
    const std::string stack_text = JS_IsUndefined(stack) ? std::string() : to_string(ctx_, stack);
    JS_FreeValue(ctx_, stack);
    JS_FreeValue(ctx_, exception);
    if (stack_text.empty()) {
        return description;
    }
    if (description.empty() || stack_text.find(description) != std::string::npos) {
        return stack_text;
    }
    return description + "\n" + stack_text;
}

void WorkerRuntime::poll_callback(uv_poll_t* handle, int status, int events) {
    WorkerRuntime* self = static_cast<WorkerRuntime*>(handle->data);
    if (status < 0) {
        self->shutdown();
        return;
    }
    if ((events & UV_READABLE) != 0) {
        self->read_input();
    }
    if ((events & UV_WRITABLE) != 0) {
        self->flush_output();
    }
}

bool WorkerRuntime::read_and_parse_ipc_nonblocking(size_t max_read_chunk, IpcReadMode mode) {
    const bool allow_shutdown = (mode != IpcReadMode::kInterruptPoll);
    const char* invalid_msg = (mode == IpcReadMode::kInspectorPausePump)
                                  ? "invalid IPC frame while paused"
                                  : "invalid IPC frame";
    for (;;) {
        size_t avail = 0;
        const size_t chunk = std::min(max_read_chunk, parser_.recommended_read_size());
        uint8_t* dst = parser_.prepare_write(chunk, &avail);
        if (!dst || avail == 0) {
            if (allow_shutdown) {
                shutdown();
                return false;
            }
            return true;
        }
        const ssize_t count =
#if defined(_WIN32)
            workerlet::win32::read_fd(fd_, dst, avail);
#else
            read(fd_, dst, avail);
#endif
        if (count > 0) {
            parser_.commit_write(static_cast<size_t>(count));
            if (mode == IpcReadMode::kEventLoop) {
                process_frames();
                if (shutting_down_) {
                    return false;
                }
            } else {
                workerlet::protocol::Frame frame;
                for (;;) {
                    const workerlet::protocol::ParseResult pr = parser_.next(&frame);
                    if (pr == workerlet::protocol::kParseNeedMore) {
                        if (mode == IpcReadMode::kInspectorPausePump) {
                            maybe_flush_runtime_consumption_ack(true);
                        }
                        break;
                    }
                    if (pr == workerlet::protocol::kParseError) {
                        if (allow_shutdown) {
                            send_error(frame.request_id, invalid_msg);
                            flush_output();
                            shutdown();
                            return false;
                        }
                        return true;
                    }
                    if (!handle_frame(frame) && allow_shutdown) {
                        send_error(frame.request_id, invalid_msg);
                        flush_output();
                        shutdown();
                        return false;
                    }
                }
                if (shutting_down_) {
                    return false;
                }
            }
            continue;
        }
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return true;
        }
        if (allow_shutdown) {
            shutdown();
            return false;
        }
        return true;
    }
}

void WorkerRuntime::read_input() {
    PhaseGuard guard(this, WorkerPhase::kRead);
    (void)read_and_parse_ipc_nonblocking(64 * 1024, IpcReadMode::kEventLoop);
}

void WorkerRuntime::process_frames() {
    PhaseGuard guard(this, WorkerPhase::kProcess);
    for (;;) {
        const workerlet::protocol::ParseResult result = parser_.next(&incoming_frame_scratch_);
        if (result == workerlet::protocol::kParseNeedMore) {
            maybe_flush_runtime_consumption_ack(true);
            return;
        }
        if (result == workerlet::protocol::kParseError || !handle_frame(incoming_frame_scratch_)) {
            send_error(incoming_frame_scratch_.request_id, "invalid IPC frame");
            flush_output();
            shutdown();
            return;
        }
    }
}

bool WorkerRuntime::handle_frame(const workerlet::protocol::Frame& frame) {
    if (frame.type >= workerlet::protocol::kInspectorConfig &&
        frame.type <= workerlet::protocol::kInspectorMessage) {
        if (!inspector_enabled_) {
            return false;
        }
        if (frame.type == workerlet::protocol::kInspectorConfig) {
            // kInspectorConfig (29) is valid only once during startup before READY.
            return false;
        }
        if (frame.type == workerlet::protocol::kInspectorControl) {
            return handle_inspector_control(frame);
        }
        return handle_inspector_message(frame);
    }
    if (inspector_enabled_ && (inspector_paused_count_ > 0 || in_interrupt_ipc_poll_) &&
        !inspector_shutdown_prepared_) {
        return defer_runtime_frame(frame);
    }
    if (binding_shutdown_in_progress_) {
        // Ignore late in-flight frames or duplicate SHUTDOWN once graceful
        // Binding onShutdown teardown has already begun; Host EOF still
        // aborts immediately in read_input().
        return true;
    }
    const bool ok = dispatch_runtime_frame(frame);
    if (ok && inspector_enabled_ && ready_sent_ && frame.type != workerlet::protocol::kShutdown) {
        account_runtime_frame_consumed(frame);
    }
    return ok;
}

bool WorkerRuntime::dispatch_runtime_frame(const workerlet::protocol::Frame& frame) {
    // The worker now shares the endpoint state and native queue core.
    // READY remains carriage-only until the JS connection owner and
    // network adapters are complete; an unnegotiated channel/Upgrade
    // frame is rejected here before it can create an HTTP request.
    workerlet::ChannelRegistry::ApplyResult channel_result;
    if (channels_) {
        channel_result = channels_->receive(frame, true);
        if (!channel_result.accepted)
            return false;
        if (frame.type >= workerlet::protocol::kChannelOpen &&
            frame.type <= workerlet::protocol::kConnectionLifetime) {
            const bool ok = handle_channel_frame(frame, channel_result);
            if (ok && !shutting_down_ && (!is_timer_idle() || diag_enabled_)) {
                ensure_deadline_timer_armed();
            }
            return ok;
        }
    }
    bool ok = false;
    switch (frame.type) {
    case workerlet::protocol::kRequestHead:
        if (inspector_shutdown_prepared_) {
            // Deferred or late kRequestHead after op = 5: record terminal
            // without dispatching new fetch().
            remember_terminal(frame.request_id);
            return true;
        }
        ok = begin_request(frame);
        break;
    case workerlet::protocol::kRequestBody:
        ok = inspector_shutdown_prepared_ ? true : request_body(frame);
        break;
    case workerlet::protocol::kRequestEnd:
        ok = inspector_shutdown_prepared_ ? true : end_request(frame.request_id);
        break;
    case workerlet::protocol::kWindowUpdate:
        ok = inspector_shutdown_prepared_ ? true : add_response_credit(frame);
        break;
    case workerlet::protocol::kCancel:
        ok = cancel_request(frame.request_id);
        break;
    case workerlet::protocol::kMemoryMetricsRequest:
        ok = send_memory_metrics(frame);
        break;
    case workerlet::protocol::kShutdown:
        begin_graceful_shutdown();
        return true;
    default:
        return false;
    }
    if (ok && !shutting_down_ && (!is_timer_idle() || diag_enabled_)) {
        ensure_deadline_timer_armed();
    }
    return ok;
}

uint64_t WorkerRuntime::nonnegative_metric(int64_t value) {
    return value < 0 ? 0 : static_cast<uint64_t>(value);
}

bool WorkerRuntime::send_memory_metrics(const workerlet::protocol::Frame& request) {
    if (request.request_id != 0 || !request.payload.empty()) {
        return false;
    }
    // Input silence does not acknowledge cancellation or the token GC
    // already scheduled for the next deadline tick. Do not snapshot that
    // transient heap before its ordinary reclaim round has run. This does
    // not force an extra GC, await live work, or extend any token deadline.
    if (reclaim_pending_) {
        if (pending_memory_metrics_ == std::numeric_limits<uint64_t>::max()) {
            return false;
        }
        ++pending_memory_metrics_;
        ensure_deadline_timer_armed();
        return true;
    }
    return write_memory_metrics();
}

bool WorkerRuntime::write_memory_metrics() {
    if (gc_skipped_since_settle_) {
        gc_skipped_since_settle_ = false;
        JS_RunGC(JS_GetRuntime(ctx_));
    }
    JSMemoryUsage usage;
    std::memset(&usage, 0, sizeof(usage));
    JS_ComputeMemoryUsage(JS_GetRuntime(ctx_), &usage);

    workerlet::protocol::Frame response;
    response.type = workerlet::protocol::kMemoryMetricsResponse;
    response.flags = 0;
    response.request_id = 0;
    workerlet::protocol::append_u32(&response.payload, WORKERLET_MEMORY_METRICS_VERSION);
    const int64_t fields[] = {
        usage.malloc_size,       usage.malloc_limit,        usage.memory_used_size,
        usage.atom_count,        usage.atom_size,           usage.str_count,
        usage.str_size,          usage.obj_count,           usage.obj_size,
        usage.prop_count,        usage.prop_size,           usage.shape_count,
        usage.shape_size,        usage.js_func_count,       usage.js_func_size,
        usage.js_func_code_size, usage.binary_object_count, usage.binary_object_size};
    for (size_t index = 0; index < sizeof(fields) / sizeof(fields[0]); ++index) {
        workerlet::protocol::append_u64(&response.payload, nonnegative_metric(fields[index]));
    }
    return queue_output(response);
}

// 0 = invalid token byte, 1 = lowercase/non-alpha token byte, 2 = uppercase 'A'..'Z'.
uint8_t WorkerRuntime::canonical_header_token_class(unsigned char c) {
    static const uint8_t kTable[256] = {
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, // 0x00..0x0f
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, // 0x10..0x1f
        0, 1, 0, 1, 1, 1, 1, 1, 0, 0, 1, 1, 0, 1, 1, 0, // 0x20..0x2f (!#$%&'*+-.)
        1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, // 0x30..0x3f (0-9)
        0, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, // 0x40..0x4f (A-O)
        2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 0, 0, 0, 1, 1, // 0x50..0x5f (P-Z^_)
        1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, // 0x60..0x6f (`a-o)
        1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 1, 0, 1, 0, // 0x70..0x7f (p-z|~)
    };
    return kTable[c];
}

bool WorkerRuntime::populate_canonical_request_headers(
    const std::vector<workerlet::WorkerRequestHeaderView>& views, workerlet::HeaderBagData* bag) {
    if (views.empty()) {
        return true;
    }
    bag->entries.reserve(views.size());
    char lower_stack[128];
    std::string lower_heap;
    for (size_t i = 0; i < views.size(); ++i) {
        const workerlet::WorkerSlice raw_name = views[i].name;
        const workerlet::WorkerSlice raw_value = views[i].value;
        if (raw_name.empty()) {
            return false;
        }
        uint8_t name_class_or = 0;
        for (size_t k = 0; k < raw_name.size(); ++k) {
            const uint8_t cls =
                canonical_header_token_class(static_cast<unsigned char>(raw_name[k]));
            if (cls == 0) {
                return false;
            }
            name_class_or |= cls;
        }
        for (size_t k = 0; k < raw_value.size(); ++k) {
            const unsigned char c = static_cast<unsigned char>(raw_value[k]);
            if (!(c == '\t' || (c >= 0x20 && c <= 0x7e))) {
                return false;
            }
        }
        workerlet::HeaderSlice name_view(raw_name.data(), raw_name.size());
        if ((name_class_or & 2u) != 0) {
            if (raw_name.size() <= sizeof(lower_stack)) {
                for (size_t k = 0; k < raw_name.size(); ++k) {
                    const char ch = raw_name[k];
                    lower_stack[k] =
                        (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
                }
                name_view = workerlet::HeaderSlice(lower_stack, raw_name.size());
            } else {
                lower_heap.resize(raw_name.size());
                for (size_t k = 0; k < raw_name.size(); ++k) {
                    const char ch = raw_name[k];
                    lower_heap[k] =
                        (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
                }
                name_view = lower_heap;
            }
        }
        size_t begin = 0;
        size_t end = raw_value.size();
        while (begin < end && (raw_value[begin] == ' ' || raw_value[begin] == '\t')) {
            ++begin;
        }
        while (end > begin && (raw_value[end - 1] == ' ' || raw_value[end - 1] == '\t')) {
            --end;
        }
        bag->append_normalized(
            name_view, workerlet::HeaderSlice(raw_value.data() + begin, end - begin), false);
    }
    return true;
}

bool WorkerRuntime::begin_request(const workerlet::protocol::Frame& frame) {
    if (poisoned_) {
        // §7.4: reject new RequestHead frames. The error terminal plus
        // the pending EXIT makes the host treat the worker as a
        // capacity drop and replace it.
        send_error(frame.request_id, "worker poisoned");
        return true;
    }
    if (responses_.find(frame.request_id) != responses_.end() ||
        responses_.size() >= config_.max_inflight ||
        published_tail_groups_.contains(frame.request_id)) {
        return false;
    }
    workerlet::WorkerRequestHeadView decoded;
    std::string decode_error;
    if (!workerlet::decode_worker_request_head_views(frame, config_.max_header_bytes, &decoded,
                                                     &request_header_views_scratch_,
                                                     &decode_error)) {
        return false;
    }

    const bool is_get =
        decoded.method.size() == 3 && std::memcmp(decoded.method.data(), "GET", 3) == 0;
    const bool is_head =
        decoded.method.size() == 4 && std::memcmp(decoded.method.data(), "HEAD", 4) == 0;

    workerlet::HeaderBagData* bag = workerlet::HeaderBagData::create();
    const bool canonical_ascii =
        populate_canonical_request_headers(request_header_views_scratch_, bag);
    const bool fast_bodyless_dispatch = canonical_ascii && (is_get || is_head);

    workerlet::HeaderBagData* fast_bag = nullptr;
    JSValue headers = JS_UNDEFINED;
    if (canonical_ascii) {
        if (fast_bodyless_dispatch) {
            fast_bag = bag;
        } else {
            headers = workerlet::wrap_header_bag(ctx_, bag);
        }
    } else {
        bag->release();
        headers = JS_NewArray(ctx_);
        for (size_t i = 0; i < request_header_views_scratch_.size(); ++i) {
            const workerlet::WorkerSlice raw_name = request_header_views_scratch_[i].name;
            const workerlet::WorkerSlice raw_value = request_header_views_scratch_[i].value;
            JSValue name_val = JS_NewStringLen(ctx_, raw_name.data(), raw_name.size());
            JSValue val_val = JS_NewStringLen(ctx_, raw_value.data(), raw_value.size());
            JS_SetPropertyUint32(ctx_, headers, static_cast<uint32_t>(i * 2), name_val);
            JS_SetPropertyUint32(ctx_, headers, static_cast<uint32_t>(i * 2 + 1), val_val);
        }
    }

    const uint64_t now = uv_hrtime();
    const uint64_t timeout_ns = config_.timeout_ms > std::numeric_limits<uint64_t>::max() / 1000000u
                                    ? std::numeric_limits<uint64_t>::max()
                                    : config_.timeout_ms * 1000000u;
    const uint64_t deadline_ns = timeout_ns > std::numeric_limits<uint64_t>::max() - now
                                     ? std::numeric_limits<uint64_t>::max()
                                     : now + timeout_ns;
    // WP-02 §6.2: the token is created here, before the bridge runs,
    // and the bridge executes inside the token scope — the handler's
    // first Promise reaction is enqueued by the bridge call itself and
    // must capture the token. Never defer this to a JS-side enter.
    RequestToken* token = acquire_token(next_token_generation_++, frame.request_id, deadline_ns);
    token->registered = true;
    token_registry_[token->generation] = token;
    http_tokens_by_request_id_[token->request_id] = token;
    // Registry owner ref, balanced by the final release_token; keeps
    // retained_refs_ == sum(refs) over live tokens (reaches zero on
    // a clean worker exit).
    retained_refs_ += 1;
    // §6.2: the ResponseState holds an owner reference. Without this
    // retain, the post-drain reclaim sees refs==1 (registry only) once
    // the chain jobs release, frees the token while the response entry
    // still points at it, and the next transport touch (e.g. the
    // deadline tick) is a use-after-free.
    retain_token(token);
    ResponseState& inserted_state = responses_[frame.request_id];
    inserted_state.upgrade_channel_id = decoded.upgrade_channel_id;
    inserted_state.t_begin_ns = diag_enabled_ ? now : 0;
    inserted_state.credit = config_.initial_window;
    // Bodyless requests (kFlagRequestEnd): no request-direction credit
    // and the request direction ends immediately, exactly as if the
    // request-end frame had been processed.
    inserted_state.request_credit = decoded.bodyless ? 0 : config_.initial_window;
    inserted_state.request_ended = decoded.bodyless;
    inserted_state.has_js_state = !fast_bodyless_dispatch;
    inserted_state.deadline_ns = deadline_ns;
    inserted_state.token = token;

    bool called = false;
    if (fast_bodyless_dispatch) {
        JSValue id_val = JS_NewBigUint64(ctx_, frame.request_id);
        JSValue url_val = JS_NewStringLen(ctx_, decoded.url.data(), decoded.url.size());
        workerlet::IncomingRequestSignal* signal_handle = nullptr;
        JSValue req_val = workerlet::create_incoming_bodyless_request(
            ctx_, url_val, is_head, fast_bag, id_val, &signal_handle);
        JS_FreeValue(ctx_, url_val);
        if (!JS_IsException(req_val)) {
            if (signal_handle != nullptr) {
                signal_handle->attach(frame.request_id, this,
                                      &WorkerRuntime::on_incoming_request_gc);
                inserted_state.fast_request_signal = signal_handle;
            }
            RequestToken* saved_token = current_token_;
            current_token_ = token;
            JSValue saved_als = JS_SwapAsyncLocalSnapshot(ctx_, JS_UNDEFINED);
            if (config_.module_worker_present) {
                JSValue ctx_obj = create_execution_context(frame.request_id, token->generation);
                if (!JS_IsException(ctx_obj)) {
                    JSValue job_args[3] = {id_val, req_val, ctx_obj};
                    called = JS_EnqueueJob(ctx_, dispatch_request_job, 3, job_args) >= 0;
                    JS_FreeValue(ctx_, ctx_obj);
                }
            } else {
                JSValue job_args[2] = {id_val, req_val};
                called = JS_EnqueueJob(ctx_, dispatch_request_job, 2, job_args) >= 0;
            }
            JS_FreeValue(ctx_, JS_SwapAsyncLocalSnapshot(ctx_, saved_als));
            current_token_ = saved_token;
            if (!called) {
                if (inserted_state.fast_request_signal != nullptr) {
                    inserted_state.fast_request_signal->mark_settled();
                    inserted_state.fast_request_signal = nullptr;
                }
                JS_FreeValue(ctx_, JS_GetException(ctx_));
            }
        } else {
            JS_FreeValue(ctx_, JS_GetException(ctx_));
        }
        JS_FreeValue(ctx_, req_val);
        JS_FreeValue(ctx_, id_val);
    } else {
        const int flags = (decoded.bodyless ? 1 : 0) | (canonical_ascii ? 2 : 0);
        if (config_.module_worker_present) {
            JSValue ctx_obj = create_execution_context(frame.request_id, token->generation);
            if (JS_IsException(ctx_obj)) {
                JS_FreeValue(ctx_, JS_GetException(ctx_));
                JS_FreeValue(ctx_, headers);
                called = false;
            } else {
                JSValue arguments[9] = {
                    JS_DupValue(ctx_, application_handler_),
                    JS_DupValue(ctx_, application_handler_this_),
                    JS_NewBigUint64(ctx_, frame.request_id),
                    JS_NewStringLen(ctx_, decoded.method.data(), decoded.method.size()),
                    JS_NewStringLen(ctx_, decoded.url.data(), decoded.url.size()),
                    headers,
                    JS_NewInt32(ctx_, flags),
                    JS_DupValue(ctx_, module_worker_env_),
                    ctx_obj,
                };
                RequestToken* saved_token = current_token_;
                current_token_ = token;
                JSValue saved_als = JS_SwapAsyncLocalSnapshot(ctx_, JS_UNDEFINED);
                called = call_bridge(begin_request_, 9, arguments);
                JS_FreeValue(ctx_, JS_SwapAsyncLocalSnapshot(ctx_, saved_als));
                current_token_ = saved_token;
                for (size_t i = 0; i < 9; ++i) {
                    JS_FreeValue(ctx_, arguments[i]);
                }
            }
        } else {
            JSValue arguments[7] = {
                JS_DupValue(ctx_, application_handler_),
                JS_DupValue(ctx_, application_handler_this_),
                JS_NewBigUint64(ctx_, frame.request_id),
                JS_NewStringLen(ctx_, decoded.method.data(), decoded.method.size()),
                JS_NewStringLen(ctx_, decoded.url.data(), decoded.url.size()),
                headers,
                JS_NewInt32(ctx_, flags),
            };
            RequestToken* saved_token = current_token_;
            current_token_ = token;
            JSValue saved_als = JS_SwapAsyncLocalSnapshot(ctx_, JS_UNDEFINED);
            called = call_bridge(begin_request_, 7, arguments);
            JS_FreeValue(ctx_, JS_SwapAsyncLocalSnapshot(ctx_, saved_als));
            current_token_ = saved_token;
            for (size_t i = 0; i < 7; ++i) {
                JS_FreeValue(ctx_, arguments[i]);
            }
        }
    }
    if (called && !decoded.bodyless) {
        // Bodyless requests get no request-direction window update.
        send_window_update(frame.request_id, config_.initial_window);
    }
    if (called && decoded.bodyless && fail_request_end_bridge_) {
        // Preserve test injection for worker_bodyless_end_failure.
        return false;
    }
    return called;
}

bool WorkerRuntime::request_body(const workerlet::protocol::Frame& frame) {
    if (frame.request_id == 0) {
        return false;
    }
    ResponseMap::iterator state = responses_.find(frame.request_id);
    if (state == responses_.end()) {
        // A late request-body frame for a request whose response already
        // ended is an idempotent no-op (see remember_terminal); ids that
        // never existed still fail closed.
        return is_terminal(frame.request_id);
    }
    if (state->second.request_ended || frame.payload.size() > state->second.request_credit) {
        return false;
    }
    state->second.request_credit -= frame.payload.size();
    JSValue arguments[2] = {
        JS_NewBigUint64(ctx_, frame.request_id),
        JS_NewUint8ArrayCopy(ctx_, frame.payload.empty() ? NULL : &frame.payload[0],
                             frame.payload.size()),
    };
    // Request-direction bridges run in the token scope too: their
    // promise reactions are request identity.
    RequestToken* saved_token = current_token_;
    current_token_ = state->second.token;
    const bool called = call_bridge(request_chunk_, 2, arguments);
    current_token_ = saved_token;
    JS_FreeValue(ctx_, arguments[1]);
    JS_FreeValue(ctx_, arguments[0]);
    return called;
}

bool WorkerRuntime::end_request(uint64_t id) {
    if (id == 0) {
        return false;
    }
    ResponseMap::iterator state = responses_.find(id);
    if (state == responses_.end()) {
        // A late request-end for a request whose response already ended
        // is an idempotent no-op (see remember_terminal); ids that never
        // existed still fail closed.
        return is_terminal(id);
    }
    if (state->second.request_ended) {
        return false;
    }
    state->second.request_ended = true;
    if (!state->second.has_js_state) {
        return true;
    }
    RequestToken* saved_token = current_token_;
    current_token_ = state->second.token;
    const bool called = call_id_bridge(request_end_, id);
    current_token_ = saved_token;
    return called;
}

bool WorkerRuntime::call_id_bridge(JSValue function, uint64_t id) {
    if (id == 0) {
        return false;
    }
    JSValue argument = JS_NewBigUint64(ctx_, id);
    const bool result = call_bridge(function, 1, &argument);
    JS_FreeValue(ctx_, argument);
    return result;
}

bool WorkerRuntime::call_bridge(JSValue function, int argc, JSValue* argv) {
    const uint64_t t0 = diag_enabled_ ? uv_hrtime() : 0;
    // NC-P1-2: clear ambient ALS snapshot across host->JS bridge entry points
    // (request chunks, cancels, upgrade/channel callbacks) so no unrelated
    // AsyncLocalStorage store leaks into another request's callback.
    JSValue saved_als = JS_SwapAsyncLocalSnapshot(ctx_, JS_UNDEFINED);
    JSValue result = JS_Call(ctx_, function, JS_UNDEFINED, argc, argv);
    JS_FreeValue(ctx_, JS_SwapAsyncLocalSnapshot(ctx_, saved_als));
    if (diag_enabled_) {
        bridge_calls_ += 1;
        bridge_us_ += uv_hrtime() - t0;
        if (bridge_calls_ % 500 == 0) {
            std::fprintf(stderr, "BRIDGE calls=%llu avg_us=%.1f\n",
                         static_cast<unsigned long long>(bridge_calls_),
                         static_cast<double>(bridge_us_) / bridge_calls_ / 1000.0);
        }
    }
    if (JS_IsHardUnwindActive(JS_GetRuntime(ctx_))) {
        JS_FreeValue(ctx_, result);
        JSHardUnwindDiag diag;
        std::memset(&diag, 0, sizeof(diag));
        diag.line_num = -1;
        diag.col_num = -1;
        (void)JS_ConsumeHardUnwindException(ctx_, &diag);
        (void)user_job_hard_unwind_hook(ctx_, current_token_, &diag, this);
        return false;
    }
    if (JS_IsException(result)) {
        // §7.5: a poisoned worker must not emit identity-0 events; the
        // poison exit path owns all diagnostics.
        if (!poisoned_) {
            send_error(0, exception_string());
        }
        return false;
    }
    JS_FreeValue(ctx_, result);
    return true;
}

uint32_t WorkerRuntime::compute_confirmed_capabilities() const {
    uint32_t caps =
        (config_.host_capabilities & workerlet::protocol::kCapChannelConfirm)
            ? workerlet::protocol::kCapDuplexChannel | workerlet::protocol::kCapUpgrade |
                  workerlet::protocol::kCapChannelLayoutA2 |
                  workerlet::protocol::kCapChannelConfirm |
                  (config_.host_capabilities & (workerlet::protocol::kCapChannelCloseFinal |
                                                workerlet::protocol::kCapFetchUpgrade |
                                                workerlet::protocol::kCapConnectionLifetime))
            : 0;
    if (inspector_enabled_) {
        caps |= workerlet::protocol::kCapInspector;
    }
    if (config_.worker_memory_budget != UINT64_MAX) {
        caps |= workerlet::protocol::kCapWorkerMemory;
    }
    if (config_.module_worker_present) {
        caps |= workerlet::protocol::kCapModuleWorker;
    }
    if (config_.nodejs_compat_enabled) {
        caps |= workerlet::protocol::kCapNodejsCompat;
    }
    if (config_.service_worker_syntax_enabled) {
        caps |= workerlet::protocol::kCapServiceWorker;
    }
    return caps;
}

JSValue WorkerRuntime::create_execution_context_for_sw(uint64_t request_id, uint64_t generation) {
    return create_execution_context(request_id, generation);
}

JSValue WorkerRuntime::invoke_execution_context_wait_until(JSContext* ctx, JSValueConst exec_ctx,
                                                           int argc, JSValueConst* argv) {
    return js_execution_context_wait_until(ctx, exec_ctx, argc, argv);
}

bool WorkerRuntime::mount_service_worker_global_bindings(JSContext* ctx, JSValue global,
                                                         std::string* error) {
    std::map<std::string, std::string> alias_by_id;
    for (const std::pair<std::string, std::string>& entry :
         config_.module_worker.binding_env_entries) {
        alias_by_id[entry.first] = entry.second;
    }
    for (size_t table_index = 0; table_index < binding_tables_.size(); ++table_index) {
        const std::string& binding_id = binding_tables_[table_index].id;
        const auto found = alias_by_id.find(binding_id);
        const std::string& env_name = found != alias_by_id.end() ? found->second : binding_id;
        JSAtom prop_atom = JS_NewAtomLen(ctx, env_name.data(), env_name.size());
        if (prop_atom == JS_ATOM_NULL) {
            if (JS_HasException(ctx)) {
                JS_FreeValue(ctx, JS_GetException(ctx));
            }
            if (error) {
                *error = "failed to allocate global Binding property name";
            }
            return false;
        }
        // RA-P2-1: Check the full prototype chain (JS_HasProperty) so a Binding envName
        // cannot shadow inherited EventTarget.prototype methods (addEventListener, etc.).
        const int has_prop = JS_HasProperty(ctx, global, prop_atom);
        if (has_prop < 0) {
            JS_FreeAtom(ctx, prop_atom);
            if (JS_HasException(ctx)) {
                JS_FreeValue(ctx, JS_GetException(ctx));
            }
            if (error) {
                *error = "failed to inspect global property '" + env_name + "'";
            }
            return false;
        }
        if (has_prop > 0) {
            JS_FreeAtom(ctx, prop_atom);
            if (error) {
                *error = "service_worker_syntax cannot mount global binding '" + env_name +
                         "': collides with existing global property";
            }
            return false;
        }
        JSValue facade = build_binding_facade(ctx, table_index);
        if (JS_IsException(facade)) {
            JS_FreeAtom(ctx, prop_atom);
            JS_FreeValue(ctx, JS_GetException(ctx));
            if (error) {
                *error = "failed to construct global Binding facade for '" + env_name + "'";
            }
            return false;
        }
        const int rc = JS_DefinePropertyValue(ctx, global, prop_atom, facade, 0);
        JS_FreeAtom(ctx, prop_atom);
        if (rc < 0) {
            if (JS_HasException(ctx)) {
                JS_FreeValue(ctx, JS_GetException(ctx));
            }
            if (error) {
                *error = "failed to mount read-only global Binding facade '" + env_name + "'";
            }
            return false;
        }
    }
    return true;
}

TJSRuntime* WorkerRuntime::find_binding_tjs_runtime_by_ctx(JSContext* ctx) const {
    for (size_t i = 0; i < binding_tables_.size(); ++i) {
        if (binding_tables_[i].ctx == ctx) {
            return binding_tables_[i].runtime;
        }
    }
    return NULL;
}

bool WorkerRuntime::check_and_consume_binding_terminate(JSContext* ctx) {
    for (size_t i = 0; i < inspector_targets_.size(); ++i) {
        InspectorTarget* t = inspector_targets_[i];
        if (t && t->kind == workerlet::protocol::kInspectorTargetBinding && t->ctx == ctx &&
            t->terminate_requested) {
            t->terminate_requested = false;
            return true;
        }
    }
    return false;
}

void WorkerRuntime::fail_request_hard_terminated(uint64_t request_id, const std::string& reason,
                                                 uint32_t error_flags) {
    if (request_id == 0) {
        return;
    }
    ResponseMap::iterator it = responses_.find(request_id);
    if (it != responses_.end()) {
        RequestToken* tok = it->second.token;
        if (tok != NULL) {
            tok->http_failed_hard = true;
            cancel_binding_calls_for_owner(request_id, io_context_identity(tok));
        } else {
            cancel_all_binding_calls_for_request(request_id);
        }
        if (config_.module_worker_present) {
            if (TailGroup* pub = published_tail_groups_.find_ptr(request_id)) {
                if (pub->awaiting_http_terminal) {
                    terminate_published_tail(request_id, workerlet::protocol::kTailCancelled);
                }
            } else {
                drop_candidate_tail_silent(request_id);
            }
        }
        if (!it->second.settled) {
            const bool debugger_terminated =
                inspector_enabled_ && ready_sent_ && !shutting_down_ &&
                !inspector_shutdown_prepared_ &&
                (error_flags & workerlet::protocol::kErrorFlagTimeout) == 0 &&
                reason == "execution terminated";
            send_error(request_id, reason, error_flags, debugger_terminated);
            if (config_.module_worker_present && tok != NULL) {
                finalize_invocation(tok, request_id);
            } else if (tok) {
                request_reclaim(tok);
            }
            flush_output();
        }
    } else if (!config_.module_worker_present) {
        cancel_all_binding_calls_for_request(request_id);
    }
}

WorkerRuntime::InspectorTarget* WorkerRuntime::find_inspector_target(uint64_t target_id) {
    for (size_t i = 0; i < inspector_targets_.size(); ++i) {
        if (inspector_targets_[i] && inspector_targets_[i]->target_id == target_id) {
            return inspector_targets_[i];
        }
    }
    return NULL;
}

bool WorkerRuntime::binding_selected_for_inspector(const std::string& binding_id) const {
    if (inspector_config_.all_bindings != 0) {
        return true;
    }
    if (!inspector_config_.brk_binding_id.empty() &&
        inspector_config_.brk_binding_id == binding_id) {
        return true;
    }
    for (size_t i = 0; i < inspector_config_.binding_filter.size(); ++i) {
        if (inspector_config_.binding_filter[i] == binding_id) {
            return true;
        }
    }
    return false;
}

bool WorkerRuntime::send_inspector_control_frame(
    uint64_t target_id, const workerlet::protocol::InspectorControlPayload& ctrl) {
    workerlet::protocol::Frame frame;
    frame.type = workerlet::protocol::kInspectorControl;
    frame.flags = 0;
    frame.request_id = target_id;
    if (!workerlet::protocol::encode_inspector_control(ctrl, &frame.payload)) {
        return false;
    }
    return queue_output(frame);
}

void WorkerRuntime::send_inspector_disconnect_request(uint64_t target_id, uint32_t conn_seq,
                                                      uint16_t ws_close_code,
                                                      const std::string& reason) {
    workerlet::protocol::InspectorControlPayload ctrl;
    ctrl.op = workerlet::protocol::kInspectorOpRequestTargetDisconnect;
    ctrl.conn_seq = conn_seq;
    ctrl.ws_close_code = ws_close_code;
    ctrl.disconnect_reason = reason;
    (void)send_inspector_control_frame(target_id, ctrl);
    flush_output();
}

void WorkerRuntime::send_inspector_pause_state(uint64_t target_id, uint8_t state) {
    workerlet::protocol::InspectorControlPayload ctrl;
    ctrl.op = workerlet::protocol::kInspectorOpPauseStateChanged;
    ctrl.pause_state = state;
    (void)send_inspector_control_frame(target_id, ctrl);
    flush_output();
}

void WorkerRuntime::emit_runtime_consumption_ack() {
    if (!inspector_enabled_ || !ready_sent_ || shutting_down_) {
        return;
    }
    if (runtime_consumed_bytes_ == last_acked_runtime_bytes_ &&
        runtime_consumed_frames_ == last_acked_runtime_frames_) {
        return;
    }
    workerlet::protocol::InspectorControlPayload ctrl;
    ctrl.op = workerlet::protocol::kInspectorOpRuntimeConsumptionAck;
    ctrl.cumulative_consumed_bytes = runtime_consumed_bytes_;
    ctrl.cumulative_consumed_frames = runtime_consumed_frames_;
    if (send_inspector_control_frame(0, ctrl)) {
        last_acked_runtime_bytes_ = runtime_consumed_bytes_;
        last_acked_runtime_frames_ = runtime_consumed_frames_;
        flush_output();
    }
}

void WorkerRuntime::maybe_flush_runtime_consumption_ack(bool end_of_batch) {
    if (!inspector_enabled_ || !ready_sent_) {
        return;
    }
    const uint64_t delta_bytes = runtime_consumed_bytes_ - last_acked_runtime_bytes_;
    const uint64_t delta_frames = runtime_consumed_frames_ - last_acked_runtime_frames_;
    if (delta_frames == 0 && delta_bytes == 0) {
        return;
    }
    if (end_of_batch || delta_bytes >= kInspectorAckCoalesceBytes ||
        delta_frames >= kInspectorAckCoalesceFrames) {
        emit_runtime_consumption_ack();
    }
}

void WorkerRuntime::account_runtime_frame_consumed(const workerlet::protocol::Frame& frame) {
    runtime_consumed_bytes_ +=
        static_cast<uint64_t>(workerlet::protocol::kHeaderSize) + frame.payload.size();
    runtime_consumed_frames_ += 1;
    maybe_flush_runtime_consumption_ack(false);
}

bool WorkerRuntime::defer_runtime_frame(const workerlet::protocol::Frame& frame) {
    const size_t wire_bytes = workerlet::protocol::kHeaderSize + frame.payload.size();
    if (deferred_runtime_frames_.size() >= kInspectorDeferredFramesCapCount ||
        wire_bytes > kInspectorDeferredFramesCapBytes ||
        deferred_runtime_bytes_ > kInspectorDeferredFramesCapBytes - wire_bytes) {
        return false;
    }
    deferred_runtime_frames_.push_back(frame);
    deferred_runtime_bytes_ += wire_bytes;
    return true;
}

void WorkerRuntime::drain_deferred_runtime_frames() {
    while (!deferred_runtime_frames_.empty() &&
           (inspector_paused_count_ == 0 || inspector_shutdown_prepared_) && !shutting_down_) {
        workerlet::protocol::Frame frame = std::move(deferred_runtime_frames_.front());
        deferred_runtime_frames_.pop_front();
        const size_t wire_bytes = workerlet::protocol::kHeaderSize + frame.payload.size();
        deferred_runtime_bytes_ =
            deferred_runtime_bytes_ >= wire_bytes ? deferred_runtime_bytes_ - wire_bytes : 0;
        if (!dispatch_runtime_frame(frame)) {
            send_error(frame.request_id, "invalid deferred IPC frame");
            flush_output();
            shutdown();
            return;
        }
        if (inspector_enabled_ && ready_sent_ && frame.type != workerlet::protocol::kShutdown) {
            account_runtime_frame_consumed(frame);
        }
    }
    maybe_flush_runtime_consumption_ack(true);
}

uint64_t WorkerRuntime::saturating_add_u64(uint64_t base, uint64_t delta) {
    const uint64_t max_u64 = (std::numeric_limits<uint64_t>::max)();
    return (delta > max_u64 - base) ? max_u64 : (base + delta);
}

void WorkerRuntime::shift_worker_clocks_for_pause(uint64_t delta_ns) {
    if (delta_ns == 0) {
        return;
    }
    for (ResponseMap::iterator it = responses_.begin(); it != responses_.end(); ++it) {
        if (it->second.deadline_ns != 0) {
            it->second.deadline_ns = saturating_add_u64(it->second.deadline_ns, delta_ns);
        }
    }
    for (auto it = token_registry_.begin(); it != token_registry_.end(); ++it) {
        RequestToken* token = it->second;
        if (token && token->deadline_ns != 0) {
            token->deadline_ns = saturating_add_u64(token->deadline_ns, delta_ns);
        }
        if (token && token->reclaim_deadline_ns != 0) {
            token->reclaim_deadline_ns = saturating_add_u64(token->reclaim_deadline_ns, delta_ns);
        }
    }
    for (std::map<uint64_t, PendingBindingCall>::iterator it = pending_binding_calls_.begin();
         it != pending_binding_calls_.end(); ++it) {
        if (it->second.deadline_ns != 0) {
            it->second.deadline_ns = saturating_add_u64(it->second.deadline_ns, delta_ns);
        }
    }
    binding_handles_.shift_active_leases(delta_ns);
    for (auto& slot : published_tail_groups_.raw_slots()) {
        if (slot.occupied && slot.second.tail_deadline_ns != 0) {
            slot.second.tail_deadline_ns =
                saturating_add_u64(slot.second.tail_deadline_ns, delta_ns);
        }
    }
    channel_clock_ms_ = saturating_add_u64(channel_clock_ms_, delta_ns / 1000000ULL);
}

void WorkerRuntime::refresh_inspector_loop_clocks(const InspectorTarget* target) {
    uv_loop_t* target_loop = (target && target->tjs_rt) ? TJS_GetLoop(target->tjs_rt) : NULL;
    if (target_loop) {
        uv_update_time(target_loop);
    }
    uv_loop_t* app_loop = runtime_ ? TJS_GetLoop(runtime_) : NULL;
    if (app_loop && app_loop != target_loop) {
        uv_update_time(app_loop);
    }
}

void WorkerRuntime::clear_target_reassembly(InspectorTarget* target) {
    if (!target) {
        return;
    }
    if (inspector_reassembly_total_bytes_ >= target->reassembly_buf.size()) {
        inspector_reassembly_total_bytes_ -= target->reassembly_buf.size();
    } else {
        inspector_reassembly_total_bytes_ = 0;
    }
    target->reassembly_buf.clear();
    target->reassembling = false;
    target->reassembly_conn_seq = 0;
}

void WorkerRuntime::clear_inspector_connection(InspectorTarget* target) {
    if (!target) {
        return;
    }
    if (BindingCallScope* scope = target->eval_scope) {
        target->eval_scope = NULL;
        scope->retired = true;
        active_synth_eval_scopes_.erase(scope->call_id);
        tjs_cancel_context_timers(target->ctx, match_binding_scope_context, scope);
        release_binding_call_scope(scope);
    }
    target->active_inbox.clear();
    target->active_inbox_bytes = 0;
    target->pending_inbox.clear();
    target->pending_inbox_bytes = 0;
}

#if defined(WORKERLET_DEBUGGER_ENABLED) && WORKERLET_DEBUGGER_ENABLED && defined(QJS_DEBUGGER)
void WorkerRuntime::maybe_signal_profiler_sample(InspectorTarget* target, uint64_t now_ns) {
    if (!target || !target->profiler_active || !target->signal) {
        return;
    }
    if (now_ns >= target->profiler_next_sample_ns) {
        target->profiler_next_sample_ns = now_ns + target->profiler_interval_ns;
        (void)QJS_DebugSignalSample(target->signal);
    }
}

void WorkerRuntime::inspector_profiler_timer_cb(uv_timer_t* handle) {
    InspectorTarget* target = static_cast<InspectorTarget*>(handle->data);
    if (target && target->signal && target->profiler_active) {
        target->profiler_next_sample_ns = uv_hrtime() + target->profiler_interval_ns;
        (void)QJS_DebugSignalSample(target->signal);
    }
}

void WorkerRuntime::inspector_cdp_send_cb(const char* json, size_t len, void* opaque) {
    InspectorTarget* target = static_cast<InspectorTarget*>(opaque);
    if (!target || !target->owner || !target->client_connected || target->active_conn_seq == 0 ||
        !json || len == 0 || target->abort_snapshot_flag ||
        target->owner->inspector_shutdown_prepared_ ||
        target->owner->snapshot_saw_shutdown_prepare_ || target->owner->pending_deferred_eof_) {
        return;
    }
    const size_t max_slice = workerlet::protocol::kInspectorMaxMessageSliceBytes;
    size_t offset = 0;
    while (offset < len) {
        const size_t slice_len = std::min(len - offset, max_slice);
        workerlet::protocol::Frame frame;
        frame.type = workerlet::protocol::kInspectorMessage;
        frame.request_id = target->target_id;
        frame.flags = 0;
        if (offset == 0) {
            frame.flags |= workerlet::protocol::kFlagStart;
        }
        if (offset + slice_len == len) {
            frame.flags |= workerlet::protocol::kFlagEnd;
        }
        if (!workerlet::protocol::encode_inspector_message(
                target->active_conn_seq, reinterpret_cast<const uint8_t*>(json + offset), slice_len,
                &frame.payload)) {
            return;
        }
        if (!target->owner->queue_output(frame)) {
            return;
        }
        offset += slice_len;
    }
    target->owner->flush_output();
}

void WorkerRuntime::inspector_on_signal_update_cb(QJSDebugSignal* sig, void* opaque) {
    InspectorTarget* target = static_cast<InspectorTarget*>(opaque);
    if (!target) {
        return;
    }
    if (target->signal) {
        QJS_DebugReleaseSignal(target->signal);
        target->signal = NULL;
    }
    if (sig && target->session) {
        target->signal = QJS_CdpAcquireSignal(target->session);
    }
}

void WorkerRuntime::inspector_on_sampling_change_cb(int active, uint32_t interval_us,
                                                    void* opaque) {
    InspectorTarget* target = static_cast<InspectorTarget*>(opaque);
    if (!target || !target->owner || !target->owner->runtime_) {
        return;
    }
    target->profiler_active = active != 0;
    const uint64_t effective_us =
        std::max<uint64_t>(interval_us > 0 ? static_cast<uint64_t>(interval_us) : 1000u, 100u);
    target->profiler_interval_ns = effective_us * UINT64_C(1000);
    target->profiler_next_sample_ns = target->profiler_active ? uv_hrtime() : 0;
    if (!target->profiler_timer_init) {
        if (uv_timer_init(TJS_GetLoop(target->owner->runtime_), &target->profiler_timer) != 0) {
            return;
        }
        target->profiler_timer.data = target;
        target->profiler_timer_init = true;
    }
    if (target->profiler_active) {
        const uint64_t ms = std::max<uint64_t>(1u, effective_us / 1000u);
        uv_timer_start(&target->profiler_timer, inspector_profiler_timer_cb, ms, ms);
    } else {
        uv_timer_stop(&target->profiler_timer);
    }
}

void WorkerRuntime::inspector_on_pause_state_change_cb(QJSCdpSession*, int is_paused,
                                                       void* opaque) {
    InspectorTarget* target = static_cast<InspectorTarget*>(opaque);
    if (!target || !target->owner) {
        return;
    }
    WorkerRuntime* self = target->owner;
    if (is_paused != 0) {
        if (!target->paused) {
            target->paused = true;
            target->pause_started_ns = uv_hrtime();
            if (target->target_id == 0) {
                self->inspector_app_step_into_request_id_ = 0;
            }
            self->inspector_paused_count_++;
            self->send_inspector_pause_state(target->target_id,
                                             workerlet::protocol::kInspectorStatePaused);
        }
    } else {
        if (target->paused) {
            const uint64_t now_ns = uv_hrtime();
            const uint64_t delta_ns =
                now_ns > target->pause_started_ns ? (now_ns - target->pause_started_ns) : 0;
            target->paused = false;
            if (self->inspector_paused_count_ > 0) {
                self->inspector_paused_count_--;
            }
            self->shift_worker_clocks_for_pause(delta_ns);
            self->refresh_inspector_loop_clocks(target);
            self->send_inspector_pause_state(target->target_id,
                                             workerlet::protocol::kInspectorStateRunning);
        }
    }
}

int WorkerRuntime::inspector_should_abort_snapshot_cb(void* opaque) {
    InspectorTarget* target = static_cast<InspectorTarget*>(opaque);
    if (!target || !target->owner) {
        return 1;
    }
    WorkerRuntime* self = target->owner;
    if (!target->abort_snapshot_flag && target->client_connected &&
        !self->inspector_shutdown_prepared_ && !self->snapshot_saw_shutdown_prepare_ &&
        !self->shutting_down_ && !self->pending_deferred_eof_) {
        self->poll_ipc_nonblocking_for_snapshot_abort(target);
    }
    return (target->abort_snapshot_flag || !target->client_connected ||
            self->inspector_shutdown_prepared_ || self->snapshot_saw_shutdown_prepare_ ||
            self->shutting_down_ || self->pending_deferred_eof_)
               ? 1
               : 0;
}

std::string WorkerRuntime::extract_cdp_method_fast(const std::string& json) {
    const size_t key_pos = json.find("\"method\"");
    if (key_pos == std::string::npos) {
        return std::string();
    }
    size_t pos = key_pos + 8;
    while (pos < json.size() &&
           (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n')) {
        ++pos;
    }
    if (pos >= json.size() || json[pos] != ':') {
        return std::string();
    }
    ++pos;
    while (pos < json.size() &&
           (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n')) {
        ++pos;
    }
    if (pos >= json.size() || json[pos] != '"') {
        return std::string();
    }
    ++pos;
    const size_t end = json.find('"', pos);
    if (end == std::string::npos || end <= pos || end - pos > 128) {
        return std::string();
    }
    return json.substr(pos, end - pos);
}

void WorkerRuntime::poll_ipc_nonblocking_from_interrupt() {
    if (fd_ < 0 || in_interrupt_ipc_poll_ || shutting_down_) {
        return;
    }
    in_interrupt_ipc_poll_ = true;
    (void)read_and_parse_ipc_nonblocking(16 * 1024, IpcReadMode::kInterruptPoll);
    in_interrupt_ipc_poll_ = false;
}

void WorkerRuntime::mark_all_targets_abort_snapshot() {
    for (size_t i = 0; i < inspector_targets_.size(); ++i) {
        if (inspector_targets_[i]) {
            inspector_targets_[i]->abort_snapshot_flag = true;
        }
    }
}

// Parses complete frames already buffered inside parser_ up to max_frames
// without touching the underlying socket. Preserves exact wire arrival
// order between kInspectorControl (e.g., kClientDisconnected ->
// kClientConnected) and subsequent kInspectorMessage frames by queueing
// both into snapshot_deferred_queue_ for FIFO replay after
// QJS_CdpDispatch() returns. Overflow produces a definite 1013 disconnect
// for the affected (target_id, conn_seq) while leaving unaffected targets
// intact and guaranteeing op = 5 shutdown delivery.
bool WorkerRuntime::drain_buffered_parser_frames_for_snapshot_abort(InspectorTarget* active_target,
                                                                    size_t* frames_processed,
                                                                    size_t max_frames) {
    workerlet::protocol::Frame frame;
    while (*frames_processed < max_frames) {
        const workerlet::protocol::ParseResult pr = parser_.next(&frame);
        if (pr == workerlet::protocol::kParseNeedMore) {
            return true;
        }
        if (pr == workerlet::protocol::kParseError) {
            pending_deferred_eof_ = true;
            mark_all_targets_abort_snapshot();
            return false;
        }
        ++(*frames_processed);
        if (frame.type == workerlet::protocol::kInspectorControl) {
            workerlet::protocol::InspectorControlPayload ctrl;
            std::string err;
            const bool decoded =
                frame.flags == 0 && workerlet::protocol::decode_inspector_control(
                                        frame.payload.empty() ? NULL : frame.payload.data(),
                                        frame.payload.size(), &ctrl, &err);
            if (decoded) {
                if (ctrl.op == workerlet::protocol::kInspectorOpShutdownPrepare &&
                    frame.request_id == 0) {
                    snapshot_saw_shutdown_prepare_ = true;
                    mark_all_targets_abort_snapshot();
                } else if (ctrl.op == workerlet::protocol::kInspectorOpClientDisconnected) {
                    InspectorTarget* t = find_inspector_target(frame.request_id);
                    if (t && t->client_connected && ctrl.conn_seq == t->active_conn_seq) {
                        t->abort_snapshot_flag = true;
                    }
                }
            }
            if (frame.request_id == 0 || find_inspector_target(frame.request_id) != NULL) {
                const auto res = snapshot_deferred_queue_.push_control(std::move(frame),
                                                                       decoded ? &ctrl : nullptr);
                if (res ==
                        workerlet::InspectorSnapshotDeferredQueue::AdmitResult::kOverflowedTarget &&
                    active_target &&
                    snapshot_deferred_queue_.is_target_overflowed(active_target->target_id,
                                                                  active_target->active_conn_seq)) {
                    active_target->abort_snapshot_flag = true;
                }
            }
        } else if (frame.type == workerlet::protocol::kInspectorMessage) {
            if (find_inspector_target(frame.request_id) != NULL) {
                const auto res = snapshot_deferred_queue_.push_message(std::move(frame));
                if (res ==
                        workerlet::InspectorSnapshotDeferredQueue::AdmitResult::kOverflowedTarget &&
                    active_target &&
                    snapshot_deferred_queue_.is_target_overflowed(active_target->target_id,
                                                                  active_target->active_conn_seq)) {
                    active_target->abort_snapshot_flag = true;
                }
            }
        } else if (frame.type == workerlet::protocol::kShutdown) {
            mark_all_targets_abort_snapshot();
            if (!defer_runtime_frame(frame)) {
                pending_deferred_eof_ = true;
                return false;
            }
        } else {
            (void)defer_runtime_frame(frame);
        }
        if ((active_target && active_target->abort_snapshot_flag) ||
            snapshot_saw_shutdown_prepare_ || pending_deferred_eof_) {
            return !pending_deferred_eof_;
        }
    }
    return !pending_deferred_eof_;
}

// Bounded, non-reentrant non-blocking IPC poll invoked from inside
// inspector_should_abort_snapshot_cb() during native heap snapshot
// traversal/streaming. First drains complete frames already buffered in
// parser_ (handling controls already in the parser with zero further socket
// reads), then performs at most 4 throttled non-blocking socket reads.
void WorkerRuntime::poll_ipc_nonblocking_for_snapshot_abort(InspectorTarget* active_target) {
    if (in_interrupt_ipc_poll_ || shutting_down_ || pending_deferred_eof_) {
        return;
    }
    static constexpr size_t kMaxFramesPerPoll = 64;
    const bool has_buffered = parser_.buffered_bytes() > 0;
    const uint64_t now = uv_hrtime();
    const bool socket_due = fd_ >= 0 && (inspector_last_snapshot_poll_ns_ == 0 ||
                                         now >= inspector_last_snapshot_poll_ns_ + 1000000ULL);
    if (!has_buffered && !socket_due) {
        return;
    }
    in_interrupt_ipc_poll_ = true;
    size_t frames_processed = 0;
    if (has_buffered) {
        (void)drain_buffered_parser_frames_for_snapshot_abort(active_target, &frames_processed,
                                                              kMaxFramesPerPoll);
        if ((active_target && active_target->abort_snapshot_flag) ||
            snapshot_saw_shutdown_prepare_ || pending_deferred_eof_) {
            in_interrupt_ipc_poll_ = false;
            return;
        }
    }
    if (socket_due && frames_processed < kMaxFramesPerPoll) {
        inspector_last_snapshot_poll_ns_ = now;
        uint8_t buffer[16 * 1024];
        int eintr_retries = 0;
        for (int reads = 0; reads < 4 && frames_processed < kMaxFramesPerPoll; ++reads) {
            const ssize_t count =
#if defined(_WIN32)
                workerlet::win32::read_fd(fd_, buffer, sizeof(buffer));
#else
                read(fd_, buffer, sizeof(buffer));
#endif
            if (count > 0) {
                if (!parser_.append(buffer, static_cast<size_t>(count))) {
                    pending_deferred_eof_ = true;
                    mark_all_targets_abort_snapshot();
                    break;
                }
                if (!drain_buffered_parser_frames_for_snapshot_abort(
                        active_target, &frames_processed, kMaxFramesPerPoll) ||
                    (active_target && active_target->abort_snapshot_flag) ||
                    snapshot_saw_shutdown_prepare_ || pending_deferred_eof_) {
                    break;
                }
                continue;
            }
            if (count == 0) {
                pending_deferred_eof_ = true;
                mark_all_targets_abort_snapshot();
                break;
            }
            if (errno == EINTR && eintr_retries < 4) {
                ++eintr_retries;
                --reads;
                continue;
            }
            break;
        }
    }
    in_interrupt_ipc_poll_ = false;
}

void WorkerRuntime::drain_post_dispatch_deferred_events() {
    if (draining_post_dispatch_) {
        return;
    }
    draining_post_dispatch_ = true;
    workerlet::protocol::Frame shutdown_prep;
    if (snapshot_deferred_queue_.take_shutdown_prepare(&shutdown_prep)) {
        snapshot_deferred_queue_.clear();
        (void)handle_inspector_control(shutdown_prep);
    } else {
        workerlet::InspectorSnapshotDeferredQueue::Entry entry;
        while (snapshot_deferred_queue_.pop_front(&entry)) {
            if (entry.kind == workerlet::InspectorSnapshotDeferredQueue::EntryKind::kControl) {
                (void)handle_inspector_control(entry.frame);
            } else if (entry.kind ==
                       workerlet::InspectorSnapshotDeferredQueue::EntryKind::kMessage) {
                if (!shutting_down_ && !inspector_shutdown_prepared_) {
                    (void)handle_inspector_message(entry.frame);
                }
            }
        }
        const std::vector<workerlet::InspectorSnapshotDeferredQueue::OverflowDisconnect> overflows =
            snapshot_deferred_queue_.take_overflow_disconnects();
        for (size_t i = 0; i < overflows.size(); ++i) {
            InspectorTarget* t = find_inspector_target(overflows[i].target_id);
            if (!t) {
                continue;
            }
            (void)workerlet::apply_snapshot_overflow_disconnect(
                t->client_connected, t->active_conn_seq, &t->max_seen_conn_seq, t->target_id,
                overflows[i].conn_seq,
                [&]() {
                    clear_target_reassembly(t);
                    clear_inspector_connection(t);
                },
                [&](uint64_t tid, uint32_t seq, uint16_t code, const char* reason) {
                    send_inspector_disconnect_request(tid, seq, code, reason);
                });
        }
    }
    snapshot_saw_shutdown_prepare_ = false;
    draining_post_dispatch_ = false;
    if (pending_deferred_eof_) {
        pending_deferred_eof_ = false;
        shutdown();
        return;
    }
    if (inspector_paused_count_ == 0 || inspector_shutdown_prepared_) {
        drain_deferred_runtime_frames();
    }
    if (inspector_paused_count_ == 0 && !inspector_shutdown_prepared_ && !shutting_down_) {
        drain_pending_cdp_inboxes();
    }
}

void WorkerRuntime::dispatch_cdp_json_to_target(InspectorTarget* target, const std::string& json) {
    if (!target || !target->session || !target->client_connected) {
        return;
    }
    const std::string method = extract_cdp_method_fast(json);
    if (method == "Debugger.enable") {
        target->saw_debugger_enable = true;
    } else if (method == "Debugger.disable") {
        target->saw_debugger_enable = false;
        if (target->target_id == 0) {
            inspector_app_step_into_request_id_ = 0;
        }
    } else if (method == "Runtime.runIfWaitingForDebugger") {
        target->saw_run_if_waiting = true;
    } else if (target->target_id == 0) {
        if (method == "Debugger.stepInto" && target->paused && current_token_ != NULL) {
            inspector_app_step_into_request_id_ = current_token_->request_id;
        } else if (method == "Debugger.resume" || method == "Debugger.stepOver" ||
                   method == "Debugger.stepOut") {
            inspector_app_step_into_request_id_ = 0;
        }
    }
    const bool prev_in_dispatch = in_cdp_dispatch_;
    if (!prev_in_dispatch) {
        inspector_last_snapshot_poll_ns_ = 0;
    }
    in_cdp_dispatch_ = true;
    if (target->kind == workerlet::protocol::kInspectorTargetBinding &&
        target->binding_table_index < binding_tables_.size()) {
        if (!target->eval_scope) {
            const uint64_t id = allocate_synth_cdp_call_id();
            if (!id || !(target->eval_scope = new (std::nothrow) BindingCallScope(
                             target->name, 0, id, on_binding_scope_final_release, this))) {
                in_cdp_dispatch_ = prev_in_dispatch;
                return;
            }
            active_synth_eval_scopes_.insert(id);
        }
        BindingWindowGuard guard(current_binding_id_, current_binding_request_id_,
                                 current_binding_call_scope_, target->name, 0, target->eval_scope);
        (void)QJS_CdpDispatch(target->session, json.data(), json.size());
    } else {
        (void)QJS_CdpDispatch(target->session, json.data(), json.size());
    }
    in_cdp_dispatch_ = prev_in_dispatch;
    if (!in_cdp_dispatch_) {
        drain_post_dispatch_deferred_events();
    }
    flush_output();
}

// Blocking poll pump called synchronously on the JS engine thread while paused inside a
// breakpoint, debugger statement, or startup barrier. Reads IPC frames directly without
// spawning any background thread, handles inspector controls/messages immediately, and
// defers runtime frames into deferred_runtime_frames_.
bool WorkerRuntime::pump_ipc_once_for_inspector(int wait_ms) {
    flush_output();
    workerlet_pollfd descriptor = {};
    descriptor.fd = fd_;
    descriptor.events = POLLIN | (!outbound_.drained() ? POLLOUT : 0);
    const int polled = workerlet::win32::workerlet_poll(&descriptor, 1, wait_ms);
    if (polled < 0) {
        return errno == EINTR;
    }
    if (polled == 0) {
        return true;
    }
    if ((descriptor.revents & POLLOUT) != 0) {
        flush_output();
    }
    if ((descriptor.revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
        if (!read_and_parse_ipc_nonblocking(64 * 1024, IpcReadMode::kInspectorPausePump)) {
            return false;
        }
    }
    flush_output();
    return !shutting_down_;
}

int WorkerRuntime::inspector_cdp_pump_cb(QJSCdpSession*, int wait_ms, void* opaque) {
    InspectorTarget* target = static_cast<InspectorTarget*>(opaque);
    if (!target || !target->owner) {
        return -1;
    }
    WorkerRuntime* self = target->owner;
    if (self->shutting_down_ || self->inspector_shutdown_prepared_) {
        return -1;
    }
    // Drain any already-queued messages for this active paused target first.
    while (!target->active_inbox.empty()) {
        PendingCdpMessage msg = std::move(target->active_inbox.front());
        target->active_inbox.pop_front();
        target->active_inbox_bytes = target->active_inbox_bytes >= msg.json.size()
                                         ? target->active_inbox_bytes - msg.json.size()
                                         : 0;
        if (target->client_connected && msg.conn_seq == target->active_conn_seq) {
            self->dispatch_cdp_json_to_target(target, msg.json);
        }
        if (self->shutting_down_ || self->inspector_shutdown_prepared_ || !target->paused) {
            return self->shutting_down_ ? -1 : 0;
        }
    }
    if (!self->pump_ipc_once_for_inspector(wait_ms)) {
        return -1;
    }
    while (!target->active_inbox.empty()) {
        PendingCdpMessage msg = std::move(target->active_inbox.front());
        target->active_inbox.pop_front();
        target->active_inbox_bytes = target->active_inbox_bytes >= msg.json.size()
                                         ? target->active_inbox_bytes - msg.json.size()
                                         : 0;
        if (target->client_connected && msg.conn_seq == target->active_conn_seq) {
            self->dispatch_cdp_json_to_target(target, msg.json);
        }
        if (self->shutting_down_ || self->inspector_shutdown_prepared_ || !target->paused) {
            break;
        }
    }
    return self->shutting_down_ ? -1 : 0;
}

void WorkerRuntime::drain_pending_cdp_inboxes() {
    if (inspector_paused_count_ > 0 || inspector_shutdown_prepared_ || shutting_down_) {
        return;
    }
    for (size_t i = 0; i < inspector_targets_.size(); ++i) {
        InspectorTarget* target = inspector_targets_[i];
        if (!target) {
            continue;
        }
        while (!target->pending_inbox.empty() && inspector_paused_count_ == 0 &&
               !inspector_shutdown_prepared_ && !shutting_down_) {
            PendingCdpMessage msg = std::move(target->pending_inbox.front());
            target->pending_inbox.pop_front();
            target->pending_inbox_bytes = target->pending_inbox_bytes >= msg.json.size()
                                              ? target->pending_inbox_bytes - msg.json.size()
                                              : 0;
            if (target->client_connected && msg.conn_seq == target->active_conn_seq) {
                dispatch_cdp_json_to_target(target, msg.json);
            }
        }
    }
}

bool WorkerRuntime::setup_inspector_before_eval(std::string* error) {
    set_nonblocking();
    // Create app target (target_id = 0) and selected JS Binding targets (1..M).
    auto register_target = [&](uint64_t tid, uint8_t kind, const std::string& name,
                               size_t table_idx, TJSRuntime* tjs_rt, JSContext* ctx,
                               size_t snapshot_cap, bool brk, bool wait) -> bool {
        InspectorTarget* t = new (std::nothrow) InspectorTarget();
        if (!t) {
            *error = "out of memory allocating inspector target";
            return false;
        }
        t->owner = this;
        t->target_id = tid;
        t->kind = kind;
        t->name = name;
        t->binding_table_index = table_idx;
        t->tjs_rt = tjs_rt;
        t->ctx = ctx;
        t->break_on_start = brk;
        t->wait_on_start = wait;
        if (!generate_csprng_uuid_v4(&t->uuid)) {
            delete t;
            *error = "CSPRNG UUIDv4 generation failed for inspector target";
            return false;
        }
        t->session = QJS_CdpCreate(ctx, inspector_cdp_send_cb, inspector_cdp_pump_cb, t);
        if (!t->session) {
            delete t;
            *error = "QJS_CdpCreate failed for target " + name;
            return false;
        }
        QJSCdpEmbedderHooks hooks;
        std::memset(&hooks, 0, sizeof(hooks));
        hooks.struct_size = static_cast<uint32_t>(sizeof(hooks));
        hooks.on_signal_update = inspector_on_signal_update_cb;
        hooks.on_sampling_change = inspector_on_sampling_change_cb;
        hooks.on_pause_state_change = inspector_on_pause_state_change_cb;
        hooks.should_abort_snapshot = inspector_should_abort_snapshot_cb;
        hooks.max_snapshot_native_bytes = snapshot_cap;
        QJS_CdpSetEmbedderHooks(t->session, &hooks, t);
        if (brk) {
            QJS_CdpSetBreakOnStart(t->session, 1);
        }
        inspector_targets_.push_back(t);
        snapshot_deferred_queue_.reserve_target(tid);

        workerlet::protocol::InspectorControlPayload reg;
        reg.op = workerlet::protocol::kInspectorOpTargetRegistered;
        reg.target_kind = kind;
        reg.target_name = name;
        reg.target_uuid = t->uuid;
        if (!send_inspector_control_frame(tid, reg)) {
            *error = "failed to emit kTargetRegistered for " + name;
            return false;
        }
        return true;
    };

    const bool app_brk = inspector_config_.app_mode == workerlet::protocol::kInspectorAppBrk;
    const bool app_wait = inspector_config_.app_mode == workerlet::protocol::kInspectorAppWait;
    const std::string app_name =
        bundle_name_.empty() ? std::string("workerlet:app/main") : bundle_name_;
    if (!register_target(0, workerlet::protocol::kInspectorTargetApp, app_name, 0, runtime_, ctx_,
                         kInspectorAppSnapshotCapBytes, app_brk, app_wait)) {
        return false;
    }
    uint64_t next_tid = 1;
    for (size_t i = 0; i < binding_tables_.size(); ++i) {
        const BindingRuntimeMethodTable& tbl = binding_tables_[i];
        if (!binding_selected_for_inspector(tbl.id)) {
            continue;
        }
        const bool brk_binding =
            !inspector_config_.brk_binding_id.empty() && inspector_config_.brk_binding_id == tbl.id;
        if (!register_target(next_tid++, workerlet::protocol::kInspectorTargetBinding, tbl.id, i,
                             tbl.runtime, tbl.ctx, kInspectorBindingSnapshotCapBytes, brk_binding,
                             false)) {
            return false;
        }
    }

    workerlet::protocol::InspectorControlPayload ready_ctrl;
    ready_ctrl.op = workerlet::protocol::kInspectorOpInspectorReady;
    ready_ctrl.confirmed_capabilities = compute_confirmed_capabilities();
    if (!send_inspector_control_frame(0, ready_ctrl)) {
        *error = "failed to emit kInspectorReady";
        return false;
    }
    flush_output();
    return true;
}

bool WorkerRuntime::run_inspector_startup_barrier(std::string* error) {
    (void)error;
    bool any_barrier = false;
    for (size_t i = 0; i < inspector_targets_.size(); ++i) {
        InspectorTarget* t = inspector_targets_[i];
        if (t && (t->break_on_start || t->wait_on_start)) {
            any_barrier = true;
            t->waiting_for_debugger = true;
            send_inspector_pause_state(t->target_id, workerlet::protocol::kInspectorStateWaiting);
        }
    }
    if (!any_barrier) {
        return true;
    }
    while (!shutting_down_ && !inspector_shutdown_prepared_) {
        bool still_waiting = false;
        for (size_t i = 0; i < inspector_targets_.size(); ++i) {
            InspectorTarget* t = inspector_targets_[i];
            if (!t || !t->waiting_for_debugger) {
                continue;
            }
            bool done = false;
            if (t->break_on_start) {
                done = t->client_connected && t->session && t->saw_debugger_enable &&
                       t->saw_run_if_waiting;
            } else if (t->wait_on_start) {
                done = t->client_connected;
            }
            if (done) {
                t->waiting_for_debugger = false;
                if (t->break_on_start && t->session) {
                    (void)QJS_CdpRequestFastPause(t->session);
                }
                send_inspector_pause_state(t->target_id,
                                           workerlet::protocol::kInspectorStateRunning);
            } else {
                still_waiting = true;
            }
        }
        if (!still_waiting) {
            refresh_inspector_loop_clocks(NULL);
            return true;
        }
        if (!pump_ipc_once_for_inspector(20)) {
            return false;
        }
    }
    return !shutting_down_ && !inspector_shutdown_prepared_;
}

bool WorkerRuntime::handle_inspector_control(const workerlet::protocol::Frame& frame) {
    if (frame.flags != 0) {
        return false;
    }
    workerlet::protocol::InspectorControlPayload ctrl;
    std::string err;
    if (!workerlet::protocol::decode_inspector_control(frame.payload.empty() ? NULL
                                                                             : frame.payload.data(),
                                                       frame.payload.size(), &ctrl, &err)) {
        return false;
    }
    switch (ctrl.op) {
    case workerlet::protocol::kInspectorOpClientConnected: {
        if (inspector_shutdown_prepared_) {
            return false;
        }
        InspectorTarget* target = find_inspector_target(frame.request_id);
        if (!target || ctrl.conn_seq <= target->max_seen_conn_seq) {
            return false;
        }
        target->max_seen_conn_seq = ctrl.conn_seq;
        target->active_conn_seq = ctrl.conn_seq;
        target->abort_snapshot_flag = false;
        target->saw_debugger_enable = false;
        target->saw_run_if_waiting = false;
        clear_target_reassembly(target);
        clear_inspector_connection(target);
        if (QJS_CdpOnClientConnected(target->session) < 0) {
            target->client_connected = false;
            send_inspector_disconnect_request(target->target_id, ctrl.conn_seq, 1011,
                                              "attach failed");
            return true;
        }
        target->client_connected = true;
        return true;
    }
    case workerlet::protocol::kInspectorOpClientDisconnected: {
        InspectorTarget* target = find_inspector_target(frame.request_id);
        if (!target) {
            return false;
        }
        if (target->client_connected && ctrl.conn_seq == target->active_conn_seq) {
            target->client_connected = false;
            target->abort_snapshot_flag = true;
            target->saw_debugger_enable = false;
            target->saw_run_if_waiting = false;
            if (target->target_id == 0) {
                inspector_app_step_into_request_id_ = 0;
            }
            clear_target_reassembly(target);
            clear_inspector_connection(target);
            QJS_CdpOnClientDisconnected(target->session);
            if (inspector_paused_count_ == 0 && !in_interrupt_ipc_poll_) {
                drain_deferred_runtime_frames();
                drain_pending_cdp_inboxes();
            }
        }
        return true;
    }
    case workerlet::protocol::kInspectorOpPauseInterrupt: {
        if (inspector_shutdown_prepared_) {
            return false;
        }
        InspectorTarget* target = find_inspector_target(frame.request_id);
        if (!target) {
            return false;
        }
        if (target->client_connected && ctrl.conn_seq == target->active_conn_seq) {
            (void)QJS_CdpRequestFastPause(target->session);
        }
        return true;
    }
    case workerlet::protocol::kInspectorOpTerminateInterrupt: {
        if (inspector_shutdown_prepared_) {
            return false;
        }
        InspectorTarget* target = find_inspector_target(frame.request_id);
        if (!target) {
            return false;
        }
        if (target->client_connected && ctrl.conn_seq == target->active_conn_seq) {
            if (QJS_CdpIsPaused(target->session)) {
                QJS_CdpTerminateFromPause(target->session);
            } else {
                if (target->target_id == 0) {
                    inspector_user_terminate_requested_ = true;
                } else {
                    target->terminate_requested = true;
                }
                QJS_DebugRequestTerminate(JS_GetRuntime(target->ctx));
            }
        }
        return true;
    }
    case workerlet::protocol::kInspectorOpShutdownPrepare: {
        if (frame.request_id != 0 || inspector_shutdown_prepared_) {
            return false;
        }
        inspector_shutdown_prepared_ = true;
        for (size_t i = 0; i < inspector_targets_.size(); ++i) {
            InspectorTarget* target = inspector_targets_[i];
            if (!target) {
                continue;
            }
            target->abort_snapshot_flag = true;
            target->break_on_start = false;
            target->wait_on_start = false;
            clear_target_reassembly(target);
            clear_inspector_connection(target);
            if (target->ctx) {
                QJS_DebugSetSkipAllPauses(JS_GetRuntime(target->ctx), 1);
            }
            if (target->session) {
                QJS_CdpAbortOutput(target->session);
                if (QJS_CdpIsPaused(target->session)) {
                    QJS_CdpTerminateFromPause(target->session);
                }
            }
            if (target->paused || target->waiting_for_debugger) {
                target->paused = false;
                target->waiting_for_debugger = false;
                send_inspector_pause_state(target->target_id,
                                           workerlet::protocol::kInspectorStateRunning);
            }
        }
        inspector_paused_count_ = 0;
        if (!in_interrupt_ipc_poll_) {
            drain_deferred_runtime_frames();
            emit_runtime_consumption_ack();
            flush_output();
        } else {
            inspector_user_terminate_requested_ = true;
            for (size_t i = 0; i < inspector_targets_.size(); ++i) {
                if (inspector_targets_[i] &&
                    inspector_targets_[i]->kind == workerlet::protocol::kInspectorTargetBinding) {
                    inspector_targets_[i]->terminate_requested = true;
                }
            }
        }
        return true;
    }
    default:
        // Worker -> Host opcodes (10..15) are invalid in Host -> Worker direction.
        return false;
    }
}

bool WorkerRuntime::handle_inspector_message(const workerlet::protocol::Frame& frame) {
    InspectorTarget* target = find_inspector_target(frame.request_id);
    if (!target) {
        return false;
    }
    uint32_t conn_seq = 0;
    const uint8_t* slice_data = NULL;
    size_t slice_size = 0;
    std::string err;
    if (!workerlet::protocol::decode_inspector_message_view(
            frame.payload.empty() ? NULL : frame.payload.data(), frame.payload.size(), &conn_seq,
            &slice_data, &slice_size, &err)) {
        return false;
    }
    if (inspector_shutdown_prepared_ || !target->client_connected ||
        conn_seq != target->active_conn_seq) {
        // Silently drop stale generation or post-shutdown-prepare messages.
        return true;
    }
    const bool is_start = (frame.flags & workerlet::protocol::kFlagStart) != 0;
    const bool is_end = (frame.flags & workerlet::protocol::kFlagEnd) != 0;
    if (is_start) {
        clear_target_reassembly(target);
        target->reassembling = true;
        target->reassembly_conn_seq = conn_seq;
    } else if (!target->reassembling || target->reassembly_conn_seq != conn_seq) {
        return true;
    }
    if (slice_size > kInspectorCrossTargetReassemblyCapBytes ||
        inspector_reassembly_total_bytes_ > kInspectorCrossTargetReassemblyCapBytes - slice_size) {
        clear_target_reassembly(target);
        send_inspector_disconnect_request(target->target_id, conn_seq, 1009, "message too big");
        return true;
    }
    target->reassembly_buf.append(reinterpret_cast<const char*>(slice_data), slice_size);
    inspector_reassembly_total_bytes_ += slice_size;
    if (!is_end) {
        return true;
    }
    std::string complete_msg;
    complete_msg.swap(target->reassembly_buf);
    if (inspector_reassembly_total_bytes_ >= complete_msg.size()) {
        inspector_reassembly_total_bytes_ -= complete_msg.size();
    } else {
        inspector_reassembly_total_bytes_ = 0;
    }
    target->reassembling = false;
    target->reassembly_conn_seq = 0;
    if (!workerlet::protocol::is_valid_utf8(reinterpret_cast<const uint8_t*>(complete_msg.data()),
                                            complete_msg.size())) {
        send_inspector_disconnect_request(target->target_id, conn_seq, 1007, "invalid utf-8");
        return true;
    }
    if (target->paused) {
        if (complete_msg.size() > kInspectorActiveInboxCapBytes ||
            target->active_inbox_bytes > kInspectorActiveInboxCapBytes - complete_msg.size()) {
            send_inspector_disconnect_request(target->target_id, conn_seq, 1013, "inbox full");
            return true;
        }
        target->active_inbox_bytes += complete_msg.size();
        PendingCdpMessage pm;
        pm.conn_seq = conn_seq;
        pm.json = std::move(complete_msg);
        target->active_inbox.push_back(std::move(pm));
        return true;
    }
    if (inspector_paused_count_ > 0 || in_interrupt_ipc_poll_) {
        if (target->pending_inbox.size() >= kInspectorPendingInboxCapMsgs ||
            complete_msg.size() > kInspectorPendingInboxCapBytes ||
            target->pending_inbox_bytes > kInspectorPendingInboxCapBytes - complete_msg.size()) {
            send_inspector_disconnect_request(target->target_id, conn_seq, 1013, "inbox full");
            return true;
        }
        target->pending_inbox_bytes += complete_msg.size();
        PendingCdpMessage pm;
        pm.conn_seq = conn_seq;
        pm.json = std::move(complete_msg);
        target->pending_inbox.push_back(std::move(pm));
        return true;
    }
    dispatch_cdp_json_to_target(target, complete_msg);
    if (inspector_paused_count_ == 0) {
        drain_deferred_runtime_frames();
        drain_pending_cdp_inboxes();
    }
    return true;
}

void WorkerRuntime::stop_inspector_timers_and_abort() {
    for (size_t i = 0; i < inspector_targets_.size(); ++i) {
        InspectorTarget* t = inspector_targets_[i];
        if (!t) {
            continue;
        }
        t->abort_snapshot_flag = true;
        t->profiler_active = false;
        if (t->profiler_timer_init) {
            uv_timer_stop(&t->profiler_timer);
            if (!uv_is_closing(reinterpret_cast<uv_handle_t*>(&t->profiler_timer))) {
                uv_close(reinterpret_cast<uv_handle_t*>(&t->profiler_timer), NULL);
            }
            t->profiler_timer_init = false;
        }
    }
}

void WorkerRuntime::teardown_inspector_sessions() {
    stop_inspector_timers_and_abort();
    for (size_t i = inspector_targets_.size(); i > 0; --i) {
        InspectorTarget* t = inspector_targets_[i - 1];
        if (!t) {
            continue;
        }
        clear_inspector_connection(t);
        if (t->signal) {
            QJS_DebugReleaseSignal(t->signal);
            t->signal = NULL;
        }
        if (t->session) {
            QJS_CdpDestroy(t->session);
            t->session = NULL;
        }
        delete t;
    }
    inspector_targets_.clear();
    deferred_runtime_frames_.clear();
    deferred_runtime_bytes_ = 0;
    snapshot_deferred_queue_.reset_targets();
    inspector_reassembly_total_bytes_ = 0;
}

#endif

bool WorkerRuntime::map_borrowed_source(std::string* error) {
    static constexpr uint64_t kMaxBorrowedSourceBytes = 16ULL * 1024ULL * 1024ULL;
    if (borrowed_source_handle_ < 0) {
        return true;
    }
    if (borrowed_source_size_ == 0 || borrowed_source_size_ > kMaxBorrowedSourceBytes) {
        release_borrowed_source();
        if (error != nullptr) {
            *error = "borrowed source size out of range";
        }
        return false;
    }
#if defined(_WIN32)
    HANDLE handle = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(borrowed_source_handle_));
    borrowed_source_handle_ = -1;
    void* view =
        MapViewOfFile(handle, FILE_MAP_READ, 0, 0, static_cast<SIZE_T>(borrowed_source_size_));
    CloseHandle(handle);
    if (view == nullptr) {
        if (error != nullptr) {
            *error = "MapViewOfFile failed";
        }
        return false;
    }
    ro_source_base_ = static_cast<const char*>(view);
    ro_source_len_ = static_cast<size_t>(borrowed_source_size_);
    return true;
#else
    const int source_fd = static_cast<int>(borrowed_source_handle_);
    borrowed_source_handle_ = -1;
    const int flags = fcntl(source_fd, F_GETFL);
    if (flags < 0 || (flags & O_ACCMODE) != O_RDONLY) {
        close(source_fd);
        if (error != nullptr) {
            *error = "borrowed source descriptor must be O_RDONLY";
        }
        return false;
    }
    struct stat st;
    if (fstat(source_fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        static_cast<uint64_t>(st.st_size) != borrowed_source_size_) {
        close(source_fd);
        if (error != nullptr) {
            *error = "borrowed source descriptor size/type mismatch";
        }
        return false;
    }
    void* mapped = mmap(nullptr, static_cast<size_t>(borrowed_source_size_), PROT_READ, MAP_SHARED,
                        source_fd, 0);
    close(source_fd);
    if (mapped == MAP_FAILED) {
        if (error != nullptr) {
            *error = std::string("mmap failed: ") + std::strerror(errno);
        }
        return false;
    }
    ro_source_base_ = static_cast<const char*>(mapped);
    ro_source_len_ = static_cast<size_t>(borrowed_source_size_);
    return true;
#endif
}

void WorkerRuntime::release_borrowed_source() {
    if (ro_source_base_ != nullptr && ro_source_len_ > 0) {
#if defined(_WIN32)
        UnmapViewOfFile(ro_source_base_);
#else
        munmap(const_cast<char*>(ro_source_base_), ro_source_len_);
#endif
        ro_source_base_ = nullptr;
        ro_source_len_ = 0;
    }
    if (borrowed_source_handle_ >= 0) {
#if defined(_WIN32)
        CloseHandle(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(borrowed_source_handle_)));
#else
        close(static_cast<int>(borrowed_source_handle_));
#endif
        borrowed_source_handle_ = -1;
    }
}

void WorkerRuntime::close_tls_ca_handle() {
    if (tls_ca_handle_ >= 0) {
#if defined(_WIN32)
        CloseHandle(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(tls_ca_handle_)));
#else
        close(static_cast<int>(tls_ca_handle_));
#endif
        tls_ca_handle_ = -1;
    }
}

bool WorkerRuntime::preload_tls_ca_bundle(std::string* error) {
    static constexpr size_t kMaxTlsCaBundleBytes = 4U * 1024U * 1024U;
    if (config_.tls_ca_bundle_path.empty()) {
        close_tls_ca_handle();
        return true;
    }
    std::vector<uint8_t> pem;
#if defined(_WIN32)
    HANDLE h = INVALID_HANDLE_VALUE;
    if (tls_ca_handle_ >= 0) {
        h = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(tls_ca_handle_));
        tls_ca_handle_ = -1;
    } else {
        h = CreateFileA(config_.tls_ca_bundle_path.c_str(), GENERIC_READ,
                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                        FILE_ATTRIBUTE_NORMAL, NULL);
    }
    if (h == INVALID_HANDLE_VALUE) {
        if (error != nullptr) {
            *error = "cannot open TLS CA bundle";
        }
        return false;
    }
    uint8_t chunk[16384];
    for (;;) {
        DWORD n = 0;
        if (!ReadFile(h, chunk, sizeof(chunk), &n, NULL)) {
            CloseHandle(h);
            if (error != nullptr) {
                *error = "cannot read TLS CA bundle";
            }
            return false;
        }
        if (n == 0) {
            break;
        }
        if (pem.size() + static_cast<size_t>(n) > kMaxTlsCaBundleBytes) {
            CloseHandle(h);
            if (error != nullptr) {
                *error = "TLS CA bundle exceeds 4 MiB limit";
            }
            return false;
        }
        pem.insert(pem.end(), chunk, chunk + n);
    }
    CloseHandle(h);
#else
    close_tls_ca_handle();
    const int fd = open(config_.tls_ca_bundle_path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        if (error != nullptr) {
            *error = std::string("cannot open TLS CA bundle: ") + std::strerror(errno);
        }
        return false;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        if (error != nullptr) {
            *error = "TLS CA bundle must be a regular file";
        }
        return false;
    }
    uint8_t chunk[16384];
    for (;;) {
        const ssize_t n = read(fd, chunk, sizeof(chunk));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            const int saved = errno;
            close(fd);
            if (error != nullptr) {
                *error = std::string("cannot read TLS CA bundle: ") + std::strerror(saved);
            }
            return false;
        }
        if (n == 0) {
            break;
        }
        if (pem.size() + static_cast<size_t>(n) > kMaxTlsCaBundleBytes) {
            close(fd);
            if (error != nullptr) {
                *error = "TLS CA bundle exceeds 4 MiB limit";
            }
            return false;
        }
        pem.insert(pem.end(), chunk, chunk + n);
    }
    close(fd);
#endif
    if (pem.empty()) {
        if (error != nullptr) {
            *error = "TLS CA bundle is empty";
        }
        return false;
    }
    tls_ca_pem_blob_.swap(pem);
    return true;
}

void WorkerRuntime::enforce_darwin_memory_limit() const {
#if defined(__APPLE__)
    if (config_.process_memory_limit != 0 &&
        workerlet::darwin_phys_footprint_bytes() > config_.process_memory_limit) {
        _exit(137);
    }
#endif
}

} // namespace worker
} // namespace workerlet

int workerlet_run_worker(int ipc_fd, int network_namespace_fd) {
    return workerlet_run_worker(ipc_fd, network_namespace_fd, -1, 0, -1, nullptr);
}

int workerlet_run_worker(int ipc_fd, int network_namespace_fd, const WorkerCoreIo* io) {
    return workerlet_run_worker(ipc_fd, network_namespace_fd, -1, 0, -1, io);
}

int workerlet_run_worker(int ipc_fd, int network_namespace_fd, int64_t borrowed_source_handle,
                         uint64_t borrowed_source_size, const WorkerCoreIo* io) {
    return workerlet_run_worker(ipc_fd, network_namespace_fd, borrowed_source_handle,
                                borrowed_source_size, -1, io);
}

int workerlet_run_worker(int ipc_fd, int network_namespace_fd, int64_t borrowed_source_handle,
                         uint64_t borrowed_source_size, int64_t tls_ca_handle,
                         const WorkerCoreIo* io) {
    workerlet::worker::WorkerRuntime runtime(ipc_fd, network_namespace_fd, borrowed_source_handle,
                                             borrowed_source_size, tls_ca_handle, io);
    return runtime.run();
}
