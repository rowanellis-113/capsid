#include "worker/worker_runtime.h"
#include "worker/worker_runtime_io.h"

#if defined(__linux__)
#include <malloc.h>
#endif

#include "worker/binding_call_id_allocator.h"
#include "worker/binding_handle_table.h"
#include "worker/binding_rpc.h"
#include "worker/binding_rpc_ledger.h"
#include "worker/binding_scheduler.h"
#include "worker/binding_stream_table.h"
#include "common/bounded_id_set.h"
#include "build_identity.h"
#include "common/capability_policy.h"
#include "common/channel_io.h"
#include "worker/worker_request_token.h"
#include "worker/worker_startup_policy.h"
#include <array>
#include <cstdint>

#include "common/egress_policy.h"
#include "worker/encoding_tables.h"
#include "worker/fetch_helpers.h"
#include "common/flat_u64_map.h"
#include "worker/inspector_snapshot_queue.h"
#include "common/ipc_validation.h"
#include "common/json_escape.h"
#include "common/outbound_buffer.h"
#include "common/protocol.h"
#include "worker/sandbox.h"
#include "capsid/runtime.h"

extern "C" {
#include "quickjs-turbo.h"
#if defined(CAPSID_DEBUGGER_ENABLED) && CAPSID_DEBUGGER_ENABLED && defined(QJS_DEBUGGER)
#include "quickjs-turbo-debug.h"
#endif
#include "tjs.h"
#include "utils.h"
#include "uv.h"

int capsid_tjs_set_ca_bundle_path(TJSRuntime* runtime, const char* path);
int capsid_tjs_set_ca_bundle_pem(TJSRuntime* runtime, const char* path_label, const uint8_t* pem,
                                 size_t pem_len);
int capsid_tjs_set_cookie_jar_path(TJSRuntime* runtime, const char* path);
int capsid_tjs_set_sqlite_deadline(TJSRuntime* runtime, uint64_t (*deadline)(void*), void* opaque);
int capsid_tjs_set_fs_policy(TJSRuntime* runtime,
                             int (*check)(void* opaque, const char* path, int access_kind,
                                          char* reason, size_t reason_size),
                             void* opaque);
int capsid_tjs_set_stdio_policy(TJSRuntime* runtime,
                                int (*check)(void* opaque, const char* stream, char* reason,
                                             size_t reason_size),
                                void* opaque);
int capsid_tjs_set_wasm_policy(TJSRuntime* runtime, int (*check)(void* opaque),
                               uint64_t (*deadline)(void*), void* opaque);
// Binding v1 §4.1: registers the raw core.fs module on a runtime (the
// Binding Runtime only); every entry point is per-origin gated.
int capsid_tjs_install_binding_fs(TJSRuntime* runtime);
int capsid_tjs_harden_binding_core(TJSRuntime* runtime);
int capsid_tjs_set_egress_policy(TJSRuntime* runtime,
                                 int (*check)(void* opaque, const char* host, uint16_t port,
                                              const struct sockaddr* address, socklen_t address_len,
                                              char* reason, size_t reason_size),
                                 void* opaque);
JSModuleDef* tjs_module_loader(JSContext* ctx, const char* module_name, void* opaque,
                               JSValueConst attributes);
JSModuleDef* tjs__load_builtin(JSContext* ctx, const char* module_name);
// Binding v1 §5.1: drains a runtime's microtasks and deferred rejections,
// completing async module evaluation (quickjs-ng) before exports are read.
void tjs__execute_jobs(JSContext* ctx);
}

#include <errno.h>
// Included on every platform: capsid_pollfd/capsid_poll are used
// unconditionally in read_startup, and the header's POSIX branch is
// self-contained passthroughs.
#include "common/win32_compat.h"
#if !defined(_WIN32)
#include <dirent.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>
#endif
#if defined(__linux__)
#include "common/linux_uapi_compat.h"
#endif

#if defined(_WIN32)
#define CAPSID_FS_ISREG(mode) (((mode) & _S_IFREG) != 0)
#define CAPSID_FS_ISDIR(mode) (((mode) & _S_IFDIR) != 0)
#else
#define CAPSID_FS_ISREG(mode) (S_ISREG(mode))
#define CAPSID_FS_ISDIR(mode) (S_ISDIR(mode))
#endif

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <deque>
#include <limits>
#include <map>
#include <new>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

extern "C" {
extern const uint8_t capsid__bootstrap[];
extern const uint32_t capsid__bootstrap_size;
extern const uint8_t capsid__binding_bridge[];
extern const uint32_t capsid__binding_bridge_size;
}

namespace {

// Requests whose response has ended keep at most this many terminal
// tombstones (see remember_terminal). The Host tracks at most
// config_.max_inflight requests at once and never reuses an id, so the
// oldest tombstone is always for a request whose late frames have long
// since drained.
static const size_t kMaxTerminalTombstones = 2048;

// §7.4: a poisoned worker gets a strictly bounded cleanup window. At the
// poison deadline the worker exits unconditionally (flush + stop), so a
// detached resource or leaked continuation cannot hold capacity forever.
static const uint64_t kPoisonGraceNs = 100 * 1000000ull; // 100ms

// Bounded worker-side ceiling for Binding onShutdown callbacks (Layer 1
// QuickJS interrupt + Layer 2 libuv timer), nested inside Host kShutdownGrace
// (2s SIGKILL Layer 3) so a hung or spinning cleanup hook can never stall
// scale-to-zero or drain.
static const uint64_t kBindingShutdownTimeoutMs = 1000;
static const uint64_t kBindingShutdownTimeoutNs = kBindingShutdownTimeoutMs * 1000000ull;

// §7.4: when a response is already gone yet a non-terminal token still
// holds refs, the JS chain may still be live — parked on a uv-loop timer
// that will fire and settle it inertly (the timeout/error paths skip
// capsidRequestSettled, so no settle signal arrives natively). Reclaim
// defers poison while pending JS work exists, but only for this bounded
// window: a timer that never settles (or a perpetual interval) must not
// pin the worker in deferral forever — after the window the token is
// treated as a detached continuation and the worker poisons.
static const uint64_t kReclaimSettleWindowNs = 2 * 1000000000ull; // 2s

ssize_t write_socket(int fd, const uint8_t* data, size_t size) {
#if defined(_WIN32)
    // Winsock send() takes the raw SOCKET handle, not the CRT fd.
    return capsid::win32::send_fd(fd, data, size, 0);
#elif defined(MSG_NOSIGNAL)
    return send(fd, data, size, MSG_NOSIGNAL);
#else
    return send(fd, data, size, 0);
#endif
}

static const uint64_t kSynthCdpCallIdMin = capsid::BindingCallIdAllocator::kSynthMin;

struct BindingCallScope {
    std::string binding_id;
    uint64_t request_id = 0;
    uint64_t call_id = 0;
    uint32_t refs = 1;
    bool retired = false;
    bool cancelled = false;
    bool has_user_timing = false;
    void (*on_final_release)(const std::string& binding_id, uint64_t call_id, void* opaque) = NULL;
    void* release_opaque = NULL;

    BindingCallScope(const std::string& bid, uint64_t rid, uint64_t cid,
                     void (*final_cb)(const std::string&, uint64_t, void*) = NULL,
                     void* opaque = NULL)
        : binding_id(bid), request_id(rid), call_id(cid), refs(1), retired(false),
          has_user_timing(false), on_final_release(final_cb), release_opaque(opaque) {}
};

static BindingCallScope* retain_binding_call_scope(BindingCallScope* scope) {
    if (scope) {
        ++scope->refs;
    }
    return scope;
}

static void release_binding_call_scope(BindingCallScope* scope) {
    if (scope && --scope->refs == 0) {
        if (scope->has_user_timing && scope->on_final_release != NULL) {
            scope->has_user_timing = false;
            scope->on_final_release(scope->binding_id, scope->call_id, scope->release_opaque);
        }
        delete scope;
    }
}

// §7.7 + single-worker-cdp.md §7.4.6: restores the binding dispatch window and
// per-call isolation scope on scope exit so native gates and async hooks always
// observe a well-defined binding and call identity.
struct BindingWindowGuard {
    std::string& id_slot;
    uint64_t& request_slot;
    BindingCallScope** scope_slot = NULL;
    const std::string previous_id;
    const uint64_t previous_request;
    BindingCallScope* previous_scope = NULL;
    BindingWindowGuard(std::string& id_slot, uint64_t& request_slot, const std::string& id,
                       uint64_t request_id)
        : id_slot(id_slot), request_slot(request_slot), scope_slot(NULL), previous_id(id_slot),
          previous_request(request_slot), previous_scope(NULL) {
        id_slot = id;
        request_slot = request_id;
    }
    BindingWindowGuard(std::string& id_slot, uint64_t& request_slot, BindingCallScope*& call_slot,
                       const std::string& id, uint64_t request_id, BindingCallScope* next_scope)
        : id_slot(id_slot), request_slot(request_slot), scope_slot(&call_slot),
          previous_id(id_slot), previous_request(request_slot), previous_scope(call_slot) {
        id_slot = id;
        request_slot = request_id;
        call_slot = retain_binding_call_scope(next_scope);
    }
    ~BindingWindowGuard() {
        id_slot = previous_id;
        request_slot = previous_request;
        if (scope_slot != NULL) {
            release_binding_call_scope(*scope_slot);
            *scope_slot = previous_scope;
        }
    }
};

struct BindingAsyncContext {
    std::string binding_id;
    uint64_t request_id = 0;
    uint64_t disposal_deadline_ns = 0;
    bool disposal_interrupted = false;
    BindingCallScope* call_scope = NULL;

    ~BindingAsyncContext() { release_binding_call_scope(call_scope); }
};

#if defined(CAPSID_DEBUGGER_ENABLED) && CAPSID_DEBUGGER_ENABLED && defined(QJS_DEBUGGER)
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
    return capsid::protocol::is_valid_uuid_v4(*out);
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

typedef capsid::WorkerStartupConfig WorkerConfig;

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
const size_t kStdioMessageLimit = 16u * 1024u;
// Consumed by the capsid:fs permission module on Linux, macOS and Windows.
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
    static const char* const modules[] = {"capsid:assert", "capsid:getopts", "capsid:hashing",
                                          "capsid:ipaddr", "capsid:utils",   "capsid:uuid"};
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
        {"capsid:assert", "tjs:assert"},   {"capsid:getopts", "tjs:getopts"},
        {"capsid:hashing", "tjs:hashing"}, {"capsid:ipaddr", "tjs:ipaddr"},
        {"capsid:utils", "tjs:utils"},     {"capsid:uuid", "tjs:uuid"}};
    for (size_t index = 0; index < sizeof(mappings) / sizeof(mappings[0]); ++index) {
        if (name && std::strcmp(name, mappings[index].public_name) == 0) {
            return mappings[index].implementation_name;
        }
    }
    return NULL;
}

// Result of a response-body enqueue (design §3.1).
enum class EnqueueResult {
    kQueued,     // all bytes entered the wire queue
    kWouldBlock, // no credit / no wire space: promise stays pending
    kFatal,      // protocol/state inconsistency: fail closed
};

struct PendingWrite {
    // Call-time snapshot of the unsent remainder of a blocked write
    // chunk or single-shot response body (design §3.2): copied into
    // native memory at the write call so mutating the source view
    // afterwards cannot alter the response, and segmented into wire
    // frames by pump_one without repeated JS API calls.
    std::vector<uint8_t> data;
    size_t offset; // bytes already written to the wire queue
    size_t size;
    JSValue resolve;
    JSValue reject;

    PendingWrite() : offset(0), size(0), resolve(JS_UNDEFINED), reject(JS_UNDEFINED) {}
};

// A terminal (ResponseEnd / Error) that could not enter the wire queue
// yet. Bounded metadata only; body bytes are discarded for errors.
struct TerminalPending {
    enum class Kind { kResponseEnd, kResponseError };
    Kind kind;
    std::string message;
    uint32_t error_flags = 0;
    bool debugger_terminated = false;
};

// Response lifecycle (design §3.5): explicit phases so the timeout and
// terminal paths execute exactly once even while the wire queue stays
// saturated.
enum class ResponsePhase {
    kOpen,           // normal processing, timeout armed
    kEndPending,     // ResponseEnd deferred (queue full / body draining);
                     // the deadline stays armed — the host may stall and
                     // the request must still time out
    kFailurePending, // error/timeout terminal deferred; deadline disarmed
};

// WP-02 §6.2: request identity token, captured by the QuickJS job-context
// hooks so every Promise reaction of a request carries that request's
// identity. refs: 1 from the registry owner, 1 while a ResponseState owns
// it, +1 per captured job. Freed only when the bootstrap chain settles and
// the post-drain reclaim drops the last (registry) ref.
using capsid::PromiseCreationScope;
using capsid::RequestToken;

struct ResponseState {
    uint32_t upgrade_channel_id = 0;
    uint64_t credit;
    uint64_t request_credit;
    uint64_t response_body_bytes_accepted;
    uint64_t deadline_ns;
    bool request_ended;
    bool has_js_state;
    bool settled;
    bool cancelled;
    bool in_pump_order;
    capsid::IncomingRequestSignal* fast_request_signal;
    // One bounded response head may wait for wire space. Its body and
    // terminal cannot pass it, including when initial body credit is zero.
    capsid::protocol::Frame pending_head;
    bool head_pending;
    std::vector<PendingWrite> pending;
    size_t pending_cursor;
    // C++11 target: no std::optional; the flag marks a deferred terminal.
    TerminalPending terminal;
    bool terminal_pending;
    ResponsePhase phase;
    // WP-02 §6.2: owner ref on the request token. The token outlives the
    // response (the JS chain settles after the response ends), so the
    // ref is released when this entry is erased, never earlier.
    RequestToken* token;
    // Diagnostic timestamps (performance loop; zero cost when idle).
    uint64_t t_begin_ns;
    uint64_t t_head_ns;
    uint64_t t_write_done_ns;

    ResponseState()
        : credit(0), request_credit(0), response_body_bytes_accepted(0), deadline_ns(0),
          request_ended(false), has_js_state(false), settled(false), cancelled(false),
          in_pump_order(false), fast_request_signal(nullptr), head_pending(false),
          pending_cursor(0), terminal_pending(false), phase(ResponsePhase::kOpen), token(NULL),
          t_begin_ns(0), t_head_ns(0), t_write_done_ns(0) {}

    bool has_pending() const { return pending_cursor < pending.size(); }

    PendingWrite& front_pending() { return pending[pending_cursor]; }

    void pop_pending() {
        ++pending_cursor;
        if (pending_cursor >= pending.size()) {
            pending.clear();
            pending_cursor = 0;
        }
    }
};

struct StorageNamespace {
    std::map<std::string, std::string> entries;
    size_t bytes;

    StorageNamespace() : bytes(0) {}
};

// Diagnostic phase sampler: the deadline tick records which phase the
// worker is in, giving a coarse but cheap attribution of worker CPU.
enum class WorkerPhase {
    kIdle,
    kRead,
    kProcess,
    kJS,
    kFlush,
};

using capsid::BoundedIdSet;
using capsid::FlatU64Map;
using capsid::mix_u64;
static_assert(BoundedIdSet::kCapacity == kMaxTerminalTombstones,
              "BoundedIdSet::kCapacity must match kMaxTerminalTombstones");

class WorkerRuntime {
    using ResponseMap = FlatU64Map<ResponseState>;
    struct ConnectionEvent {
        const char* type = nullptr;
        std::shared_ptr<const capsid::ChannelMessage> message;
        uint16_t code = 1005;
        std::string reason;
        bool clean = true;
        bool has_http_response = false;
        capsid::protocol::FetchUpgradeResponse http_response;
    };
    struct ConnectionOwner {
        uint64_t dial_id = 0;
        bool cancel_requested = false;
        bool http_owned_dial = false;
        bool fetch_upgrade = false;
        bool fetch_body = false;
        bool fetch_accepted = false;
        bool connection_promoted = false;
        bool local_outgoing_open = false;
        bool transport_disconnected = false;
        bool lifetime_pinned = false;
        uint32_t proxy_peer = 0;
        bool proxy_stopped = false;
        bool proxy_send_closed = false;
        bool fetch_response_started = false;
        uint64_t withheld_credit = 0;
        bool abandoned = false;
        bool awaiting_activation = false;
        // A committed 101 may wait for the local peer's accept(). This is a
        // finite native owner of the original job, not detached HTTP work.
        RequestToken* coupling_token = nullptr;
        RequestToken* origin_token = nullptr;
        uint64_t coupling_deadline_ns = 0;
        uint64_t request_id = 0;
        uint64_t origin_generation = 0;
        uint64_t handshake_origin_generation = 0;
        bool has_handshake_origin_generation = false;
        JSValue callback = JS_UNDEFINED;
        JSValue resolve = JS_UNDEFINED;
        JSValue reject = JS_UNDEFINED;
        capsid::protocol::Frame handshake;
        bool committed = false;
        bool close_event_queued = false;
        bool resources_closed = false;
        bool resources_reclaimed = false;
        uint64_t active_event = 0;
        std::shared_ptr<const capsid::ChannelMessage> active_message;
        std::deque<ConnectionEvent> events;
    };
    // Binding RPC v2 (M4B/M4C): tamper-proof JS helpers captured once during
    // bootstrap via one-shot core.capsidInstallBindingBridge and deleted from
    // core before untrusted code runs.
    struct BindingJsBridge {
        JSValue is_readable_stream = JS_UNDEFINED;
        JSValue is_writable_stream = JS_UNDEFINED;
        JSValue check_readable_transferable = JS_UNDEFINED;
        JSValue check_writable_transferable = JS_UNDEFINED;
        JSValue extract_bytes = JS_UNDEFINED;
        JSValue attach_readable_source = JS_UNDEFINED;
        JSValue create_readable_proxy = JS_UNDEFINED;
        JSValue attach_writable_source = JS_UNDEFINED;
        JSValue create_writable_proxy = JS_UNDEFINED;
        JSValue is_request = JS_UNDEFINED;
        JSValue is_response = JS_UNDEFINED;
        JSValue inspect_request = JS_UNDEFINED;
        JSValue create_proxy_request = JS_UNDEFINED;
        JSValue inspect_response = JS_UNDEFINED;
        JSValue create_proxy_response = JS_UNDEFINED;
        JSValue prepare_http_body_consume_plan = JS_UNDEFINED;
        JSValue apply_http_body_consume_plan = JS_UNDEFINED;
        JSValue create_proxy_abort_controller = JS_UNDEFINED;
        JSValue rpc_target_ctor = JS_UNDEFINED;
        JSValue is_rpc_target = JS_UNDEFINED;
        JSValue get_rpc_target_lease_ms = JS_UNDEFINED;
        JSValue dispose_rpc_target = JS_UNDEFINED;
        JSValue dispose_late_value = JS_UNDEFINED;
    };

    static void free_binding_js_bridge(JSContext* ctx, BindingJsBridge* bridge) {
        if (ctx == NULL || bridge == NULL) {
            return;
        }
        JSValue* fields[] = {
            &bridge->is_readable_stream,
            &bridge->is_writable_stream,
            &bridge->check_readable_transferable,
            &bridge->check_writable_transferable,
            &bridge->extract_bytes,
            &bridge->attach_readable_source,
            &bridge->create_readable_proxy,
            &bridge->attach_writable_source,
            &bridge->create_writable_proxy,
            &bridge->is_request,
            &bridge->is_response,
            &bridge->inspect_request,
            &bridge->create_proxy_request,
            &bridge->inspect_response,
            &bridge->create_proxy_response,
            &bridge->prepare_http_body_consume_plan,
            &bridge->apply_http_body_consume_plan,
            &bridge->create_proxy_abort_controller,
            &bridge->rpc_target_ctor,
            &bridge->is_rpc_target,
            &bridge->get_rpc_target_lease_ms,
            &bridge->dispose_rpc_target,
            &bridge->dispose_late_value,
        };
        for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i) {
            JS_FreeValue(ctx, *fields[i]);
            *fields[i] = JS_UNDEFINED;
        }
    }

    // §5.1: one QuickJS runtime/context per Binding, created only when
    // bindings exist. Each attaches to the User runtime's loop
    // (shared_loop) and is pumped by it; heaps, globals, module loaders and
    // job queues stay separate between Bindings and from the User runtime.
    struct BindingRuntimeMethodTable {
        BindingRuntimeMethodTable()
            : policy(NULL), runtime(NULL), ctx(NULL), factory_object(JS_UNDEFINED),
              promise_ctor(JS_UNDEFINED), promise_resolve(JS_UNDEFINED), promise_then(JS_UNDEFINED),
              abort_controller_ctor(JS_UNDEFINED), abort(JS_UNDEFINED),
              abort_signal_getter(JS_UNDEFINED), rpc_target_proto(JS_UNDEFINED),
              clear_user_timing_scope(JS_UNDEFINED), unscoped_has_user_timing(false) {}
        std::string id;
        const capsid::BindingPolicy* policy;
        TJSRuntime* runtime;    // owned; freed before the User runtime
        JSContext* ctx;         // owned by runtime
        JSValue factory_object; // referenced in ctx
        // Captured before any Binding package evaluates so RPC control flow
        // stays independent of mutations to this Binding's global object.
        JSValue promise_ctor;
        JSValue promise_resolve;
        JSValue promise_then;
        JSValue abort_controller_ctor;
        JSValue abort;
        JSValue abort_signal_getter;
        JSValue rpc_target_proto;
        JSValue clear_user_timing_scope;
        bool unscoped_has_user_timing;
        capsid::BindingRpcIntrinsics intrinsics;
        BindingJsBridge js_bridge;
        std::vector<std::string> method_names;   // Runtime-neutral bytes
        std::vector<JSValue> shutdown_callbacks; // owned in ctx; LIFO on graceful shutdown
    };

    // Binding RPC v2 (M4A): pending call record owned by pending_binding_calls_
    // while BindingScheduler owns fair round-robin dispatch/result/control queues
    // and BindingRpcLedger owns 3-tier quota accounting.
    enum class BindingCallState {
        kQueued,
        kDispatched,
        kSettled,
        kCanceling,
    };

    struct PendingBindingCall {
        PendingBindingCall()
            : handle_id(0), input_accounted_bytes(0), input_frame_reserved(false), request_id(0),
              owner_generation(0), deadline_ns(0), has_custom_timeout(false),
              user_resolve(JS_UNDEFINED), user_reject(JS_UNDEFINED), user_signal(JS_UNDEFINED),
              user_abort_listener(JS_UNDEFINED), abort_controller(JS_UNDEFINED),
              binding_result(JS_UNDEFINED), has_binding_error(false),
              state(BindingCallState::kQueued), owner_scope(NULL) {}
        std::string binding_id;
        size_t table_index = 0;
        uint64_t handle_id; // 0 = Binding facade call; >0 = RpcTarget handle method call
        std::string method;
        capsid::NeutralValue input;
        size_t input_accounted_bytes;
        bool input_frame_reserved;
        uint64_t request_id;
        uint64_t owner_generation;
        uint64_t deadline_ns;
        bool has_custom_timeout;
        JSValue user_resolve;        // user ctx
        JSValue user_reject;         // user ctx
        JSValue user_signal;         // user ctx (optional caller AbortSignal)
        JSValue user_abort_listener; // user ctx (detachable once-listener)
        JSValue abort_controller;    // binding ctx
        JSValue binding_result;      // binding ctx (fulfillment value)
        capsid::RemoteErrorInfo binding_error;
        bool has_binding_error;
        capsid::BindingAbortReason cancel_reason;
        BindingCallState state;
        PromiseCreationScope* owner_scope;
        BindingCallScope* call_scope = NULL;
#if defined(CAPSID_DEBUGGER_ENABLED) && CAPSID_DEBUGGER_ENABLED && defined(QJS_DEBUGGER)
        bool step_into_binding = false;
#endif
    };
    // Clear the interruption marker on every exit from a dispatch turn.
    struct BindingDispatchScope {
        WorkerRuntime* self;
        explicit BindingDispatchScope(WorkerRuntime* owner) : self(owner) {}
        ~BindingDispatchScope() { self->binding_interrupted_call_id_ = 0; }
    };
    struct StagedByteBlock {
        std::shared_ptr<const std::vector<std::uint8_t>> data;
        std::size_t offset = 0;
    };

    struct StagedStreamChunk {
        bool is_bytes = false;
        std::deque<StagedByteBlock> blocks;
        capsid::NeutralValue value;
        std::size_t accounted_bytes = 0;
        std::size_t staged_frames_remaining = 0;
    };

    struct PendingStreamWrite {
        JSValue resolve = JS_UNDEFINED;
        JSValue reject = JS_UNDEFINED;
        StagedStreamChunk staged;
    };

    struct PendingStreamRead {
        bool active = false;
        StagedStreamChunk staged;
    };

    struct ActiveBindingStream {
        // Producer-side JS handles (live in producer_ctx)
        JSValue readable_source = JS_UNDEFINED;     // { pull, cancel }
        JSValue writable_proxy_ctrl = JS_UNDEFINED; // { stream, error }
        JSValue on_chunk_cb = JS_UNDEFINED;
        JSValue on_end_cb = JS_UNDEFINED;
        JSValue on_error_cb = JS_UNDEFINED;
        PendingStreamRead staged_read;
        std::deque<PendingStreamWrite> pending_writes;
        bool close_waiting = false;
        JSValue close_resolve = JS_UNDEFINED;
        JSValue close_reject = JS_UNDEFINED;

        // Consumer-side JS handles (live in consumer_ctx)
        JSValue readable_proxy_ctrl = JS_UNDEFINED; // { enqueue, close, error }
        JSValue pull_resolve = JS_UNDEFINED;
        JSValue pull_reject = JS_UNDEFINED;
        JSValue writable_sink = JS_UNDEFINED; // { write, close, abort }
        bool sink_write_inflight = false;
        bool sink_close_inflight = false;
        std::size_t last_sink_write_bytes = 0;
        JSValue on_write_done_cb = JS_UNDEFINED;
        JSValue on_write_err_cb = JS_UNDEFINED;
        JSValue on_close_done_cb = JS_UNDEFINED;
        JSValue on_close_err_cb = JS_UNDEFINED;
    };

    struct UserRequestTokenGuard {
        WorkerRuntime* self;
        RequestToken* saved;
        UserRequestTokenGuard(WorkerRuntime* owner, uint64_t request_id, uint64_t owner_generation)
            : self(owner), saved(owner->current_token_) {
            auto gen_it = owner->token_registry_.find(owner_generation);
            if (gen_it != owner->token_registry_.end() && gen_it->second != NULL &&
                !gen_it->second->terminal) {
                owner->current_token_ = gen_it->second;
            } else {
                (void)request_id;
            }
        }
        UserRequestTokenGuard(WorkerRuntime* owner, uint64_t request_id)
            : self(owner), saved(owner->current_token_) {
            auto it = owner->http_tokens_by_request_id_.find(request_id);
            if (it != owner->http_tokens_by_request_id_.end() && it->second != NULL &&
                !it->second->terminal) {
                owner->current_token_ = it->second;
            }
        }
        ~UserRequestTokenGuard() { self->current_token_ = saved; }
    };

    template <typename Fn>
    void run_in_stream_side(capsid::BindingStreamSide side, const std::string& owner_binding_id,
                            uint64_t owner_request_id, uint64_t owner_generation, Fn&& fn) {
        if (side == capsid::BindingStreamSide::kBinding) {
            BindingWindowGuard guard(current_binding_id_, current_binding_request_id_,
                                     owner_binding_id, owner_request_id);
            fn();
            flush_unscoped_binding_user_timing_by_id(owner_binding_id);
        } else {
            UserRequestTokenGuard guard(this, owner_request_id, owner_generation);
            fn();
        }
    }

    enum class StagedAdmitStatus {
        kBlocked,
        kCompleted,
        kError,
    };

    StagedAdmitStatus admit_staged_chunk(uint64_t stream_id, capsid::BindingStreamRecord* rec,
                                         StagedStreamChunk* chunk, std::string* err_msg) {
        if (chunk->is_bytes) {
            if (chunk->blocks.empty()) {
                const bool ok = binding_streams_.admit_staged_shared_bytes(
                    stream_id, std::shared_ptr<const std::vector<std::uint8_t>>(), 0, 0, 0,
                    chunk->staged_frames_remaining, err_msg);
                chunk->staged_frames_remaining = 0;
                return ok ? StagedAdmitStatus::kCompleted : StagedAdmitStatus::kError;
            }
            while (!chunk->blocks.empty() && rec->credit_bytes > 0) {
                StagedByteBlock& blk = chunk->blocks.front();
                const size_t blk_size = blk.data ? blk.data->size() : 0;
                const size_t remaining = blk_size - blk.offset;
                const size_t piece =
                    (std::min)(remaining,
                               (std::min)(rec->credit_bytes, capsid::kBindingStreamMaxChunkBytes));
                const bool completes_block = (blk.offset + piece >= blk_size);
                const size_t transfer_bytes = completes_block ? blk_size : 0;
                const size_t consume_frames =
                    completes_block
                        ? (chunk->blocks.size() == 1 ? chunk->staged_frames_remaining
                                                     : (chunk->staged_frames_remaining > 1 ? 1 : 0))
                        : 0;
                if (!binding_streams_.admit_staged_shared_bytes(stream_id, blk.data, blk.offset,
                                                                piece, transfer_bytes,
                                                                consume_frames, err_msg)) {
                    return StagedAdmitStatus::kError;
                }
                blk.offset += piece;
                chunk->staged_frames_remaining -= consume_frames;
                if (completes_block) {
                    chunk->blocks.pop_front();
                }
            }
            return chunk->blocks.empty() ? StagedAdmitStatus::kCompleted
                                         : StagedAdmitStatus::kBlocked;
        }
        const size_t weight = chunk->accounted_bytes > 0 ? chunk->accounted_bytes : 1;
        if (rec->credit_bytes < weight) {
            return StagedAdmitStatus::kBlocked;
        }
        const bool ok = binding_streams_.admit_staged_value(stream_id, std::move(chunk->value),
                                                            weight, err_msg);
        chunk->staged_frames_remaining = 0;
        return ok ? StagedAdmitStatus::kCompleted : StagedAdmitStatus::kError;
    }

    struct ActiveBindingSignalBridge {
        uint64_t bridge_id = 0;
        uint64_t owner_request_id = 0;
        uint64_t owner_generation = 0;
        std::string owner_binding_id;
        size_t table_index = 0;
        capsid::BindingStreamSide source_side = capsid::BindingStreamSide::kUser;
        JSValue source_signal = JS_UNDEFINED;
        JSValue source_listener = JS_UNDEFINED;
        JSValue target_controller = JS_UNDEFINED; // { signal, abort }
        bool aborted = false;
        bool abort_pending = false;
        capsid::BindingAbortReason reason;
    };

    struct BindingHandleStubOpaque {
        WorkerRuntime* worker = NULL;
        uint64_t handle_id = 0;
        uint64_t owner_request_id = 0;
        size_t table_index = 0;
    };

    struct ActiveBindingHandle {
        uint64_t handle_id = 0;
        uint64_t owner_request_id = 0;
        std::string owner_binding_id;
        size_t table_index = 0;
        JSValue target_obj = JS_UNDEFINED; // owned in binding_ctx
        std::map<std::string, JSValue>
            method_fns; // F7: snapshotted validated methods (binding_ctx)
    };

    capsid::BindingRpcIntrinsics user_binding_intrinsics_;
    BindingJsBridge user_binding_bridge_;
    BindingJsBridge pending_binding_bridge_;
    JSValue pending_binding_clear_user_timing_scope_ = JS_UNDEFINED;
    JSValue binding_init_stats_fn_ = JS_UNDEFINED;
    capsid::BindingRpcLedger binding_ledger_;
    capsid::BindingScheduler binding_scheduler_;
    capsid::BindingStreamTable binding_streams_;
    capsid::BindingHandleTable binding_handles_;
    std::map<uint64_t, ActiveBindingStream> active_binding_streams_;
    std::deque<uint64_t> stream_work_queue_;
    std::unordered_set<uint64_t> stream_work_set_;
    std::map<uint64_t, ActiveBindingSignalBridge> active_signal_bridges_;
    std::deque<uint64_t> signal_work_queue_;
    uint64_t next_signal_bridge_id_ = 1;
    std::map<uint64_t, ActiveBindingHandle> active_binding_handles_;
    std::deque<uint64_t> pending_handle_disposals_;
    std::unordered_set<uint64_t> pending_handle_disposal_set_;
    JSClassID binding_handle_stub_class_id_ = 0;
    capsid::BindingDisposalState binding_disposal_state_;
    bool destroying_runtimes_ = false;
    std::map<uint64_t, PendingBindingCall> pending_binding_calls_;
    capsid::BindingCallIdAllocator binding_call_id_allocator_;
    // The active scope carries the call id through dispatch and async jobs.
    uint64_t binding_interrupted_call_id_ = 0;
    // binding id -> index into binding_tables_.
    std::map<std::string, size_t> binding_table_index_;

  public:
    WorkerRuntime(int fd, int network_namespace_fd, int64_t borrowed_source_handle,
                  uint64_t borrowed_source_size, int64_t tls_ca_handle, const CapsidWorkerIo* io)
        : binding_streams_(&binding_ledger_), binding_handles_(&binding_ledger_), fd_(fd),
          network_namespace_fd_(network_namespace_fd), io_(io), runtime_(NULL), ctx_(NULL),
          poll_started_(false), deadline_timer_initialized_(false), deadline_timer_started_(false),
          poll_events_(0), pump_in_progress_(false), diag_samples_(0), flush_syscall_samples_(0),
          flush_syscall_total_(0), bridge_calls_(0), bridge_us_(0), diag_enabled_(false),
          current_phase_(WorkerPhase::kIdle), phase_counts_(), phase_samples_(0),
          shutting_down_(false), bundle_is_trusted_bytecode_(false),
          bundle_name_("capsid:app/main"), bootstrapping_binding_runtime_(false),
          application_handler_(JS_UNDEFINED), application_handler_this_(JS_UNDEFINED),
          begin_request_(JS_UNDEFINED), request_chunk_(JS_UNDEFINED), request_end_(JS_UNDEFINED),
          cancel_request_(JS_UNDEFINED), handle_slow_result_(JS_UNDEFINED),
          fail_fast_request_(JS_UNDEFINED), settle_js_request_(JS_UNDEFINED),
          intrinsic_promise_then_(JS_UNDEFINED), intrinsic_promise_resolve_(JS_UNDEFINED),
          intrinsic_promise_ctor_(JS_UNDEFINED), intrinsic_promise_proto_(JS_UNDEFINED),
          intrinsic_promise_species_getter_(JS_UNDEFINED), intrinsic_function_proto_(JS_UNDEFINED),
          intrinsic_func_has_instance_(JS_UNDEFINED), attach_stream_reader_(JS_UNDEFINED),
          is_fetch_channel_stream_(JS_UNDEFINED), fetch_channel_stream_state_(JS_UNDEFINED),
          fetch_channel_stream_flag_(nullptr), native_stream_get_reader_(JS_UNDEFINED),
          native_stream_read_(JS_UNDEFINED), readable_stream_proto_(JS_UNDEFINED),
          wrapped_stream_get_reader_(JS_UNDEFINED), default_reader_proto_(JS_UNDEFINED),
          wrapped_reader_read_(JS_UNDEFINED), close_event_sources_(JS_UNDEFINED),
          clear_user_timing_scope_(JS_UNDEFINED), atom_then_(JS_ATOM_NULL),
          atom_constructor_(JS_ATOM_NULL), atom_symbol_species_(JS_ATOM_NULL),
          atom_symbol_has_instance_(JS_ATOM_NULL), atom_done_(JS_ATOM_NULL),
          atom_value_(JS_ATOM_NULL), atom_read_(JS_ATOM_NULL), atom_get_reader_(JS_ATOM_NULL),
          atom_cancelled_(JS_ATOM_NULL), atom_response_reader_(JS_ATOM_NULL),
          stream_pump_class_id_(0), execution_context_class_id_(0),
          execution_context_proto_(JS_UNDEFINED), execution_context_ctor_(JS_UNDEFINED),
          module_worker_env_(JS_UNDEFINED), microtask_error_reporter_(JS_UNDEFINED),
          next_token_generation_(0), current_token_(NULL), poisoned_(false), poison_reason_(NULL),
          poison_started_ns_(0), poison_deadline_ns_(0), poison_triggers_(0),
          poison_exit_started_(false), reclaim_pending_(false), gc_skipped_since_settle_(false),
          pending_memory_metrics_(0), retained_refs_(0), interrupted_request_id_(0),
          audit_window_started_ns_(0), audit_window_count_(0), audit_repeat_count_(0),
          borrowed_source_handle_(borrowed_source_handle),
          borrowed_source_size_(borrowed_source_size), tls_ca_handle_(tls_ca_handle),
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

    ~WorkerRuntime() {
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
            capsid::free_binding_rpc_intrinsics(ctx_, &user_binding_intrinsics_);
        }
        if (runtime_) {
            // §7.5: close capsid-owned loop handles before the txiki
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
        capsid::clear_binding_descriptors(&bindings_);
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

    int run() {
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
        inspector_enabled_ = (config_.host_capabilities & capsid::protocol::kCapInspector) != 0;
        if (inspector_enabled_) {
#if !(defined(CAPSID_DEBUGGER_ENABLED) && CAPSID_DEBUGGER_ENABLED && defined(QJS_DEBUGGER))
            send_error(0, "debugger is disabled in this worker build");
            flush_blocking();
            return 1;
#else
            inspector_config_ = startup_state_.inspector_config();
            if (bundle_is_trusted_bytecode_ &&
                inspector_config_.app_mode == capsid::protocol::kInspectorAppBrk) {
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

        capsid::SandboxConfig sandbox_config;
        sandbox_config.address_space_limit = config_.process_memory_limit;
        sandbox_config.file_descriptor_limit = config_.file_descriptor_limit;
        sandbox_config.strict = config_.strict_sandbox;
        sandbox_config.inspector_enabled = inspector_enabled_;
        sandbox_config.required_features = config_.sandbox_required_features;
        sandbox_config.preinstalled_features = config_.preinstalled_sandbox_features;
        sandbox_config.network_namespace_fd = network_namespace_fd_;
        if (config_.capability_policy.module_decision("capsid:fs") == capsid::kModuleGranted) {
            const std::vector<capsid::CapabilityPolicy::Rule>& rules =
                config_.capability_policy.rules();
            for (std::vector<capsid::CapabilityPolicy::Rule>::const_iterator rule = rules.begin();
                 rule != rules.end(); ++rule) {
                if (rule->action == CAPSID_PERMISSION_ALLOW &&
                    rule->permission == CAPSID_PERMISSION_READ) {
                    sandbox_config.read_only_paths.push_back(rule->resource);
                }
            }
        }
        // §4.2: the process-level sandbox is the union of the User
        // requirements and every Binding's profile. Profiles never widen
        // the per-origin Native gates compiled above.
        for (std::vector<capsid::WorkerBindingDescriptor>::const_iterator binding =
                 bindings_.begin();
             binding != bindings_.end(); ++binding) {
            sandbox_config.binding_profiles.insert(sandbox_config.binding_profiles.end(),
                                                   binding->profiles.begin(),
                                                   binding->profiles.end());
        }
        // Binding fs paths enter the process-level Landlock union; the
        // per-origin Native gates stay authoritative.
        for (std::vector<capsid::WorkerBindingDescriptor>::const_iterator binding =
                 bindings_.begin();
             binding != bindings_.end(); ++binding) {
            sandbox_config.binding_read_paths.insert(sandbox_config.binding_read_paths.end(),
                                                     binding->fs_read.begin(),
                                                     binding->fs_read.end());
            sandbox_config.binding_write_paths.insert(sandbox_config.binding_write_paths.end(),
                                                      binding->fs_write.begin(),
                                                      binding->fs_write.end());
        }
        uint32_t sandbox_features = 0;
        uint32_t sandbox_landlock_abi = 0;
        uint32_t sandbox_seccomp_mode = 0;
        const std::string sandbox_namespace_identity =
            capsid::network_namespace_identity(network_namespace_fd_);
        if (network_namespace_fd_ >= 0 && sandbox_namespace_identity.empty()) {
            send_error(0, "sandbox setup failed: network namespace identity unavailable");
            flush_blocking();
            return 1;
        }
        const capsid::WorkerStartupCapabilities startup_caps =
            capsid::evaluate_worker_startup_capabilities(config_.egress_policy,
                                                         config_.legacy_egress_configured,
                                                         config_.capability_policy, bindings_);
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
                    if (uv_getaddrinfo(&warm_loop, &warm_req, warm_resolve_callback, "localhost",
                                       NULL, &hints) == 0) {
                        while (warm_done == 0 && uv_run(&warm_loop, UV_RUN_ONCE) != 0) {
                        }
                    }
                } else {
                    uv_work_t warm_work;
                    warm_work.data = &warm_done;
                    if (uv_queue_work(&warm_loop, &warm_work, warm_work_noop_cb,
                                      warm_work_after_cb) == 0) {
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
        if (!capsid::apply_sandbox(sandbox_config, &sandbox_features, &sandbox_landlock_abi,
                                   &sandbox_seccomp_mode, &sandbox_error)) {
            send_error(0, std::string("sandbox setup failed: ") + sandbox_error);
            flush_blocking();
            return 1;
        }

        TJSRunOptions options;
        TJS_DefaultOptions(&options);
        options.mem_limit = static_cast<int>(std::min(
            config_.js_heap_limit, static_cast<uint64_t>(std::numeric_limits<int>::max())));
        options.stack_size = config_.js_stack_size;
        options.skip_run_main = true;
        options.bootstrap = bootstrap;
        options.bootstrap_opaque = this;

        g_worker = this;
        const char* diag_env = std::getenv("CAPSID_PERF_DIAG");
        diag_enabled_ = diag_env != NULL && std::strcmp(diag_env, "1") == 0;
        runtime_ = TJS_NewRuntimeOptions(&options);
        if (!runtime_ || !ctx_) {
            send_error(0, "worker runtime initialization failed after sandbox installation");
            flush_blocking();
            return 1;
        }
        if (ro_source_base_ != nullptr && ro_source_len_ > 0) {
            QJS_SetImmutableSource(JS_GetRuntime(ctx_), ro_source_base_, ro_source_len_);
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

        JS_SetAllowDynamicCode(ctx_, config_.capability_policy.engine_operation_allowed("eval"));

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
        std::vector<uint8_t>().swap(bundle_);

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

        const std::string binding_profile_digest =
            capsid::compute_binding_profile_digest(bindings_);
        capsid::clear_binding_descriptors(&bindings_);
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
        static_assert(sizeof(CAPSID_BUILD_COMPATIBILITY_ID) - 1 == 71,
                      "compatibility ID must be sha256: plus 64 hex digits");
        std::vector<uint8_t> ready_payload(
            reinterpret_cast<const std::uint8_t*>(CAPSID_BUILD_COMPATIBILITY_ID),
            reinterpret_cast<const std::uint8_t*>(CAPSID_BUILD_COMPATIBILITY_ID) +
                sizeof(CAPSID_BUILD_COMPATIBILITY_ID) - 1);
        // seccomp_mode/landlock_abi and the namespace identity are filled
        // by the Linux launcher (Binding §7.9); the digest is computed
        // from the canonical profile union either way.
        capsid::append_ready_proof(&ready_payload, sandbox_features, sandbox_seccomp_mode,
                                   sandbox_landlock_abi, sandbox_namespace_identity,
                                   binding_profile_digest);
        // Channel adapters require the confirmation barrier. Optional
        // fetch metadata is usable only when the Host announces it too;
        // other connections retain ordinary HTTP transport.
        const uint32_t caps = compute_confirmed_capabilities();
        capsid::protocol::append_u32(&ready_payload, caps);
        capsid::protocol::append_u32(&ready_payload, 0);
        if (channels_) {
            capsid::protocol::Frame ready;
            ready.type = capsid::protocol::kReady;
            ready.flags = sandbox_features;
            ready.payload = ready_payload;
            if (!channels_->commit_local(ready).accepted)
                return 1;
        }
        send_payload(capsid::protocol::kReady, 0, sandbox_features, ready_payload.data(),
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

  private:
    static WorkerRuntime* g_worker;

    static int interrupt_handler(JSContext*, void* opaque) {
        // §6.2: identity comes from the token of the job actually running,
        // never from a bare global id + responses_ lookup.
        WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
        if (!self) {
            return 0;
        }
#if defined(__APPLE__)
        if (self->config_.process_memory_limit != 0 &&
            ((++self->darwin_mem_check_ticks_) & 15u) == 0u) {
            self->enforce_darwin_memory_limit();
        }
#endif
        const uint64_t now = uv_hrtime();
        if (self->inspector_enabled_ && !self->destroying_runtimes_) {
            if (!self->inspector_targets_.empty()) {
                self->maybe_signal_profiler_sample(self->inspector_targets_[0], now);
            }
            if (!self->in_interrupt_ipc_poll_ &&
                now >= self->inspector_last_interrupt_poll_ns_ + 2000000ULL) {
                self->inspector_last_interrupt_poll_ns_ = now;
                self->poll_ipc_nonblocking_from_interrupt();
            }
        }
        if (self->inspector_user_terminate_requested_) {
            self->inspector_user_terminate_requested_ = false;
            return 1;
        }
        // Poison is a runtime-wide terminal state. It must cap every job,
        // including one carrying an already-terminal request token.
        if (self->poisoned_) {
            return now >= self->poison_deadline_ns_ ? 1 : 0;
        }
        // While paused in the debugger, request deadlines are frozen and will
        // be shifted by pause duration on resume (§7.4.5). Explicit
        // Runtime.terminateExecution is already handled above.
        if (self->inspector_paused_count_ > 0) {
            return 0;
        }
        if (self->interrupted_request_id_ != 0) {
            return 0;
        }
        RequestToken* token = self->current_token_;
        if (!token) {
            return 0;
        }
        if (token->terminal && token->connection_id == 0 && token->connection_dial_id == 0) {
            return 0;
        }
        if (token->deadline_ns == 0) {
            return 0;
        }
        if (now >= token->deadline_ns) {
            self->interrupted_request_id_ = token->request_id;
            return 1;
        }
        return 0;
    }

    // SQLite runs synchronously on this thread. Do not re-enter JS, poll IPC or
    // mark a cooperative database interruption as a fatal QuickJS unwind.
    static uint64_t sqlite_deadline(void* opaque) {
        WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
        if (self->binding_shutdown_deadline_ns_) {
            return self->binding_shutdown_deadline_ns_;
        }
        if (self->binding_disposal_state_.deadline_ns) {
            return self->binding_disposal_state_.deadline_ns;
        }
        if (self->poisoned_) {
            return self->poison_deadline_ns_;
        }
        if (self->inspector_paused_count_ > 0) {
            return 0;
        }
        // The call scope follows Promise reactions and timers, unlike the
        // dispatch stack. A retired scope must never start more database work.
        const BindingCallScope* scope = self->current_binding_call_scope_;
        if (!scope) {
            return 0;
        }
        if (scope->retired || scope->cancelled) {
            return 1;
        }
        // Console jobs share the synthetic scope of their inspector connection.
        if (self->active_synth_eval_scopes_.count(scope->call_id)) {
            return 0;
        }
        const auto found = self->pending_binding_calls_.find(scope->call_id);
        if (found == self->pending_binding_calls_.end() ||
            found->second.state == BindingCallState::kCanceling) {
            return 1;
        }
        return found->second.deadline_ns;
    }

    // A cancelled operation may still release resources and settle promises.
    // It cannot initiate more I/O. Successful calls may own live streams.
    bool binding_io_allowed() const {
        const BindingCallScope* scope = current_binding_call_scope_;
        if (!scope) {
            return true;
        }
        if (scope->retired || scope->cancelled) {
            return false;
        }
        const auto found = pending_binding_calls_.find(scope->call_id);
        return found == pending_binding_calls_.end() || inspector_paused_count_ ||
               !capsid::is_binding_call_expired(uv_hrtime(), found->second.deadline_ns);
    }

    // Binding v1 §5.3: the same deadline follows dispatch and async jobs.
    static int binding_interrupt_handler(JSContext* ctx, void* opaque) {
        WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
        if (!self) {
            return 0;
        }
#if defined(__APPLE__)
        if (self->config_.process_memory_limit != 0 &&
            ((++self->darwin_mem_check_ticks_) & 15u) == 0u) {
            self->enforce_darwin_memory_limit();
        }
#endif
        if (self->inspector_enabled_ && !self->destroying_runtimes_) {
            const uint64_t poll_now = uv_hrtime();
            for (size_t i = 0; i < self->inspector_targets_.size(); ++i) {
                InspectorTarget* t = self->inspector_targets_[i];
                if (t && t->kind == capsid::protocol::kInspectorTargetBinding && t->ctx == ctx) {
                    self->maybe_signal_profiler_sample(t, poll_now);
                    break;
                }
            }
            if (!self->in_interrupt_ipc_poll_ &&
                poll_now >= self->inspector_last_interrupt_poll_ns_ + 2000000ULL) {
                self->inspector_last_interrupt_poll_ns_ = poll_now;
                self->poll_ipc_nonblocking_from_interrupt();
            }
        }
        if (self->check_and_consume_binding_terminate(ctx)) {
            return 1;
        }
        if (self->binding_shutdown_deadline_ns_ != 0) {
            if (uv_hrtime() >= self->binding_shutdown_deadline_ns_) {
                self->binding_shutdown_timed_out_ = true;
                return 1;
            }
            return 0;
        }
        if (self->binding_disposal_state_.deadline_ns != 0) {
            return self->binding_disposal_state_.check_interrupt(uv_hrtime()) ? 1 : 0;
        }
        const BindingCallScope* scope = self->current_binding_call_scope_;
        if (!scope || scope->cancelled || self->binding_interrupted_call_id_ != 0) {
            return 0;
        }
        const uint64_t now = uv_hrtime();
        if (self->poisoned_) {
            return now >= self->poison_deadline_ns_ ? 1 : 0;
        }
        // Freeze Binding call deadlines while paused in the debugger (§7.4.5);
        // explicit Runtime.terminateExecution is already handled above.
        if (self->inspector_paused_count_ > 0) {
            return 0;
        }
        const std::map<uint64_t, PendingBindingCall>::iterator found =
            self->pending_binding_calls_.find(scope->call_id);
        if (found == self->pending_binding_calls_.end() ||
            found->second.state != BindingCallState::kDispatched ||
            found->second.deadline_ns == 0 || now < found->second.deadline_ns) {
            return 0;
        }
        self->binding_interrupted_call_id_ = scope->call_id;
        return 1;
    }

    // WP-02 §6.2 job-context hooks. capture retains the active token (or
    // yields a null context when no request is active — module-loading and
    // worker-scope jobs are legal); enter/leave restore nesting; release
    // drops the retained ref. Hooks never throw across the C boundary.
    static int job_capture_hook(JSContext*, void* opaque, void** out_job_context) {
        WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
        *out_job_context = NULL;
        if (self && self->current_token_ != NULL) {
            self->retain_token(self->current_token_);
            self->current_token_->job_refs += 1;
            *out_job_context = self->current_token_;
        }
        return 0;
    }

    static int async_job_capture_hook(JSContext*, void* opaque, void** out_job_context) {
        WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
        *out_job_context = NULL;
        if (self && self->current_token_ != NULL) {
            self->retain_token(self->current_token_);
            self->current_token_->async_refs += 1;
            *out_job_context = self->current_token_;
        }
        return 0;
    }

    static void* job_enter_hook(JSContext*, void* job_context, void* opaque) {
        WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
        void* previous = self ? self->current_token_ : NULL;
        if (self) {
            self->current_token_ = static_cast<RequestToken*>(job_context);
            RequestToken* token = self->current_token_;
            if (token && (token->connection_id || token->connection_dial_id) &&
                !token->deadline_ns && !token->connection_jobs_revoked)
                token->deadline_ns = self->connection_execution_deadline();
        }
        return previous;
    }

    static void job_leave_hook(JSContext*, void* previous_context, void* opaque) {
        WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
        if (self) {
            self->current_token_ = static_cast<RequestToken*>(previous_context);
        }
    }

    static void job_release_hook(void* job_context, void* opaque) {
        WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
        RequestToken* token = static_cast<RequestToken*>(job_context);
        if (self && token != NULL) {
            token->job_refs -= 1;
            self->release_token(token);
        }
    }

    static void async_job_release_hook(void* job_context, void* opaque) {
        WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
        RequestToken* token = static_cast<RequestToken*>(job_context);
        if (self && token != NULL) {
            token->async_refs -= 1;
            self->release_token(token);
        }
    }

    static int promise_scope_capture(JSContext* ctx, void* opaque, void** out) {
        WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
        *out = nullptr;
        RequestToken* token = self ? self->current_token_ : nullptr;
        if (!token)
            return 0;
        if (!token->promise_creation_scope) {
            token->promise_creation_scope = new (std::nothrow) PromiseCreationScope(token);
            if (!token->promise_creation_scope) {
                JS_ThrowOutOfMemory(ctx);
                return -1;
            }
        }
        if ((token->connection_id || token->connection_dial_id) &&
            !token->promise_creation_scope->holds_connection_token) {
            self->retain_token(token);
            token->promise_creation_scope->holds_connection_token = true;
        }
        token->promise_creation_scope->refs++;
        *out = token->promise_creation_scope;
        return 0;
    }

    static void promise_scope_release(void* context, void* opaque) {
        PromiseCreationScope* scope = static_cast<PromiseCreationScope*>(context);
        if (!scope)
            return;
        if (--scope->refs == 0) {
            delete scope;
            return;
        }
        if (scope->refs == 1 && scope->holds_connection_token) {
            scope->holds_connection_token = false;
            // Releasing this last engine reference can destroy both token
            // and scope. The registry lease is separately revoked on Close.
            static_cast<WorkerRuntime*>(opaque)->release_token(scope->token);
        }
    }

    static uint64_t io_context_identity(const RequestToken* token) {
        return !token                                                ? 0
               : (token->connection_id || token->connection_dial_id) ? token->origin_generation
                                                                     : token->generation;
    }

    static bool promise_scope_matches(JSContext*, void* context, void* job_context, void* opaque) {
        const PromiseCreationScope* scope = static_cast<PromiseCreationScope*>(context);
        const WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
        const RequestToken* other = job_context ? static_cast<RequestToken*>(job_context)
                                    : self      ? self->current_token_
                                                : nullptr;
        return scope && scope->token && other &&
               io_context_identity(scope->token) == io_context_identity(other);
    }

    static bool promise_scope_can_run(JSContext* ctx, void* context, void* opaque) {
        const PromiseCreationScope* scope = static_cast<PromiseCreationScope*>(context);
        const WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
        const RequestToken* token = scope ? scope->token : nullptr;
        if (!self || self->poisoned_ || !token || token->hard_terminated)
            return false;
        if (token->connection_id || token->connection_dial_id)
            return connection_job_can_run(ctx, scope->token, opaque) &&
                   (promise_scope_matches(ctx, context, nullptr, opaque) ||
                    !self->connection_resources_closed(token));
        // Ordinary HTTP continuations keep their strict terminal checks. A
        // foreign request cannot revive a Promise from an ended HTTP scope.
        if (promise_scope_matches(ctx, context, nullptr, opaque))
            return true;
        // A committed Upgrade can still be waiting for its peer to accept.
        // Its existing bounded, origin-matched coupling owns that wait after
        // the HTTP response ends; another request may perform the acceptance.
        if (self->has_provisional_coupling(token))
            return true;
        if (!token->terminal && !token->hard_terminated &&
            (token->phase == capsid::InvocationPhase::kHttpDraining || token->tail_active)) {
            return true;
        }
        const auto response = self->responses_.find(token->request_id);
        return !token->terminal && response != self->responses_.end() &&
               response->second.token == token;
    }

    static void* promise_scope_enter(JSContext* ctx, void* context, void* opaque) {
        const PromiseCreationScope* scope = static_cast<PromiseCreationScope*>(context);
        return job_enter_hook(ctx, scope ? scope->token : nullptr, opaque);
    }

    uint64_t connection_execution_deadline() const {
        const uint64_t now = uv_hrtime();
        const uint64_t max = std::numeric_limits<uint64_t>::max();
        const uint64_t duration =
            config_.timeout_ms > max / 1000000u ? max : config_.timeout_ms * 1000000u;
        return duration > max - now ? max : now + duration;
    }

    static bool connection_job_can_run(JSContext*, void* context, void* opaque) {
        const RequestToken* token = static_cast<RequestToken*>(context);
        if (!token)
            return true;
        if (token->hard_terminated || token->connection_jobs_revoked)
            return false;
        const WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
        // Deadline interruption ends application work before the next native
        // tick queues the connection failure. Deferred rejection notifications
        // must not re-enter that expired turn. Private cleanup has its own
        // finite token; ordinary HTTP continuation policy stays independent.
        return !((token->connection_id || token->connection_dial_id) &&
                 !token->connection_cleanup_task &&
                 (token->terminal || (self && self->interrupted_request_id_ == token->request_id)));
    }

    static bool callback_scope_live(const WorkerRuntime* self) {
        const RequestToken* token = self ? self->current_token_ : nullptr;
        return token && !self->poisoned_ && !token->terminal && !token->connection_jobs_revoked;
    }

    static bool scoped_timer_exception(JSContext*, JSValueConst, void* opaque) {
        // Timer exceptions do not report a global error event in the pinned
        // profile. An interrupt keeps its native deadline marker so the next
        // tick cancels only the owning connection/request. Worker scope and
        // terminal continuations retain the existing runtime-stop policy.
        return callback_scope_live(static_cast<WorkerRuntime*>(opaque));
    }

    static bool scoped_microtask_exception(JSContext* ctx, JSValueConst error, void* opaque) {
        WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
        if (!callback_scope_live(self) || !JS_IsFunction(ctx, self->microtask_error_reporter_))
            return false;
        JSValue filename = JS_UNDEFINED;
        int line = 0, column = -1;
        JS_GetErrorSourceLocation(ctx, error, &filename, &line, &column);
        JSValue location = JS_NewArray(ctx);
        if (JS_IsException(filename) || JS_IsException(location)) {
            JS_FreeValue(ctx, filename);
            JS_FreeValue(ctx, location);
            JSValue failure = JS_GetException(ctx);
            JS_FreeValue(ctx, failure);
            return false;
        }
        if (JS_DefinePropertyValueUint32(ctx, location, 0, filename, JS_PROP_C_W_E) < 0 ||
            JS_DefinePropertyValueUint32(ctx, location, 1, JS_NewInt32(ctx, line), JS_PROP_C_W_E) <
                0 ||
            JS_DefinePropertyValueUint32(ctx, location, 2, JS_NewInt32(ctx, column),
                                         JS_PROP_C_W_E) < 0) {
            JS_FreeValue(ctx, location);
            JSValue failure = JS_GetException(ctx);
            JS_FreeValue(ctx, failure);
            return false;
        }
        JSValueConst arguments[] = {error, location};
        JSValue result = JS_Call(ctx, self->microtask_error_reporter_, JS_UNDEFINED, 2, arguments);
        JS_FreeValue(ctx, location);
        if (JS_IsException(result)) {
            // A reporting listener may itself throw. Consume that secondary
            // exception without turning a reported microtask into a realm exit.
            JSValue secondary = JS_GetException(ctx);
            JS_FreeValue(ctx, secondary);
        }
        JS_FreeValue(ctx, result);
        return true;
    }

    bool connection_http_request_active(const ConnectionOwner& owner) const {
        if (!owner.dial_id)
            return false;
        const auto response = responses_.find(owner.request_id);
        return response != responses_.end() && response->second.token &&
               !response->second.token->terminal &&
               response->second.token->generation == owner.origin_generation;
    }

    bool origin_has_live_connection(uint64_t origin) const {
        for (const auto& item : connections_) {
            const auto& owner = item.second;
            if (owner.origin_generation == origin && owner.connection_promoted &&
                !owner.resources_closed && !owner.abandoned)
                return true;
        }
        return false;
    }

    bool connection_resources_closed(const RequestToken* token) const {
        // Accepted sockets from one request share its I/O lifetime. A closed
        // parent's continuations remain live while a promoted sibling owns
        // that origin, even after the parent's transport owner was erased.
        if (origin_has_live_connection(token->origin_generation))
            return false;
        if (token->connection_id) {
            const auto found = connections_.find(token->connection_id);
            return found == connections_.end() || (found->second.resources_closed &&
                                                   !connection_http_request_active(found->second));
        }
        if (token->connection_dial_id) {
            const auto found = pending_connections_.find(token->connection_dial_id);
            return found == pending_connections_.end() ||
                   (found->second.resources_closed &&
                    !connection_http_request_active(found->second));
        }
        return false;
    }

    static bool connection_timer_allowed(JSContext*, void* context, int operation, void* opaque) {
        WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
        const RequestToken* token = static_cast<RequestToken*>(context);
        if (!self || !token)
            return true;
        if (operation == 1) {
            const RequestToken* active = self->current_token_;
            if (!active)
                return false;
            const uint64_t origin = (token->connection_id || token->connection_dial_id)
                                        ? token->origin_generation
                                        : token->generation;
            const uint64_t active_origin = (active->connection_id || active->connection_dial_id)
                                               ? active->origin_generation
                                               : active->generation;
            return origin == active_origin;
        }
        return !token->connection_jobs_revoked && !self->connection_resources_closed(token);
    }

    static void connection_checkpoint(JSContext*, void* opaque) {
        WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
        if (self)
            self->finish_connection_turns();
    }

    static bool user_top_level_timer_denied(JSContext* ctx, void* opaque) {
        const WorkerRuntime* self = static_cast<const WorkerRuntime*>(opaque);
        return self != NULL && ctx == self->ctx_ && self->in_user_top_level_eval_;
    }

    static bool resource_matches_io_origin(void* context, void* opaque) {
        const RequestToken* token = static_cast<RequestToken*>(context);
        const RequestToken* owner = static_cast<RequestToken*>(opaque);
        return token && (token->connection_id || token->connection_dial_id) &&
               token->origin_generation == owner->origin_generation;
    }

    static bool resource_matches_exact_token(void* context, void* opaque) {
        return context == opaque;
    }

    static bool resource_matches_settled_http_token(void* context, void* opaque) {
        WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
        const RequestToken* token = static_cast<const RequestToken*>(context);
        if (!self || !token || token->connection_id != 0 || token->connection_dial_id != 0) {
            return false;
        }
        if (self->origin_has_live_connection(token->generation) ||
            self->has_provisional_coupling(token)) {
            return false;
        }
        if (token->terminal) {
            return true;
        }
        if (token->phase == capsid::InvocationPhase::kHttpDraining || token->tail_active) {
            return false;
        }
        const auto response_it = self->responses_.find(token->request_id);
        if (response_it != self->responses_.end() &&
            (!self->config_.module_worker_present || response_it->second.token == token)) {
            return false;
        }
        return true;
    }

    bool abandon_origin_dials(uint64_t origin) {
        namespace p = capsid::protocol;
        if (!origin)
            return true;
        const auto belongs = [origin](const ConnectionOwner& candidate) {
            return candidate.dial_id && !candidate.proxy_peer && !candidate.connection_promoted &&
                   !candidate.abandoned && candidate.origin_generation == origin;
        };
        for (auto& item : pending_connections_) {
            auto& child = item.second;
            if (!belongs(child))
                continue;
            child.abandoned = true;
            child.events.clear();
            close_connection_resources(0, child);
            if (child.cancel_requested || child.close_event_queued)
                continue;
            p::ChannelCancelPayload cancel;
            cancel.dial_id = item.first;
            p::Frame frame;
            frame.version = p::kVersion;
            frame.type = p::kChannelCancel;
            p::encode_channel_cancel(cancel, &frame.payload);
            if (!enqueue_channel_control(frame))
                return false;
            child.cancel_requested = true;
        }
        for (auto& item : connections_) {
            auto& child = item.second;
            if (!belongs(child))
                continue;
            child.abandoned = true;
            child.events.clear();
            if (!child.cancel_requested && !child.close_event_queued &&
                channels_->registry().find(item.first, nullptr)) {
                if (!cancel_channel_resource(item.first, p::kCancelLocal))
                    return false;
                child.cancel_requested = true;
                child.events.clear();
            }
            close_connection_resources(item.first, child);
        }
        return true;
    }

    void close_connection_resources(uint32_t id, ConnectionOwner& owner) {
        // A coupled incoming endpoint still owns its outgoing direction after
        // remote EOF. Its local close (or an explicit failure) ends that owner;
        // constructor/fetched endpoints never acquire this incoming lifetime.
        if (!shutting_down_ && owner.transport_disconnected && owner.local_outgoing_open &&
            !owner.abandoned)
            return;
        owner.resources_closed = true;
        // An outbound socket may end while its original HTTP request still
        // awaits the close callback's Promise. That request owns the live I/O
        // context until its response settles; transport EOF alone cannot cancel
        // its timers or reactions. Incoming upgraded connections have no dial.
        if (!shutting_down_ && connection_http_request_active(owner))
            return;
        if (!shutting_down_ && origin_has_live_connection(owner.origin_generation))
            return;
        if (owner.resources_reclaimed)
            return;
        owner.resources_reclaimed = true;
        RequestToken identity(0, 0, 0);
        identity.connection_id = id;
        identity.connection_dial_id = id ? 0 : owner.dial_id;
        identity.origin_generation = owner.origin_generation;
        tjs_cancel_context_timers(ctx_, resource_matches_io_origin, &identity);
        tjs_cancel_context_httpclients(ctx_, resource_matches_io_origin, &identity);
        if (owner.request_id != 0) {
            cancel_binding_calls_for_owner(owner.request_id, owner.origin_generation);
        }
        release_origin_token(owner);
        // The last promoted socket retires the shared origin's remaining
        // handshakes, unaccepted endpoints and unfinished bodies. Earlier
        // parent transport closures cannot revoke a still-live I/O origin.
        // Preserve result ACKs ahead of each queued CANCEL.
        if (!shutting_down_) {
            try {
                if (!abandon_origin_dials(owner.origin_generation))
                    enter_poison("connection fetch cancellation control budget exceeded");
            } catch (const std::bad_alloc&) {
                enter_poison("connection fetch cancellation allocation failed");
            }
        }
    }

    void retire_connection_token(RequestToken* token) {
        token->connection_jobs_revoked = true;
        token->terminal = true;
        token->deadline_ns = 0;
        auto owner = connections_.find(token->connection_id);
        if (owner != connections_.end() && owner->second.active_event == token->generation) {
            owner->second.active_event = 0;
            owner->second.active_message.reset();
        }
        auto pending = pending_connections_.find(token->connection_dial_id);
        if (pending != pending_connections_.end() &&
            pending->second.active_event == token->generation)
            pending->second.active_event = 0;
        // Captured JS reactions can remain reachable after close (for example
        // a resolver retained by the application). They are inert, and own
        // only this context reference, not a live connection/registry lease.
        if (token->registered && (token->connection_id != 0 || token->connection_dial_id != 0)) {
            --active_connection_tokens_;
        }
        token->registered = false;
        token_registry_.erase(token->generation);
        token->connection_retired = true;
        // Intrusive bookkeeping keeps cancellation allocation-free.
        token->retired_next = retired_connection_tokens_;
        if (retired_connection_tokens_)
            retired_connection_tokens_->retired_previous = token;
        retired_connection_tokens_ = token;
        release_token(token);
    }

    void finish_connection_turns() {
        if ((connections_.empty() && active_connection_tokens_ == 0) || current_token_ ||
            JS_IsJobPending(JS_GetRuntime(ctx_)))
            return;
        bool released_lifetime = false;
        for (auto& item : connections_) {
            auto& owner = item.second;
            if (owner.transport_disconnected && !owner.local_outgoing_open &&
                !owner.resources_closed)
                close_connection_resources(item.first, owner);
            if (owner.lifetime_pinned && owner.resources_closed) {
                if (!queue_connection_lifetime(item.first, false)) {
                    enter_poison("connection lifetime control budget exceeded");
                    return;
                }
                owner.lifetime_pinned = false;
                released_lifetime = true;
            }
        }
        if (released_lifetime)
            pump_channels();
        if (active_connection_tokens_ == 0)
            return;
        std::vector<uint64_t> candidates;
        candidates.reserve(active_connection_tokens_);
        for (const auto& item : token_registry_) {
            const RequestToken* token = item.second;
            if (token->connection_id || token->connection_dial_id)
                candidates.push_back(item.first);
        }
        for (uint64_t generation : candidates) {
            auto found = token_registry_.find(generation);
            if (found == token_registry_.end())
                continue;
            RequestToken* token = found->second;
            if (!token->connection_id && !token->connection_dial_id)
                continue;
            if (connection_resources_closed(token) &&
                (!token->connection_cleanup_task || token->connection_event_settled)) {
                if (token->upgrade_source_channel) {
                    // Revoke reactions before cancelling native resources.
                    // A held body or application resolver must not resume the
                    // original handler after its final JS-owned source ends.
                    try {
                        token->connection_jobs_revoked = true;
                        tjs_cancel_context_timers(ctx_, resource_matches_exact_token, token);
                        tjs_cancel_context_httpclients(ctx_, resource_matches_exact_token, token);
                        if (!abandon_origin_dials(token->origin_generation)) {
                            enter_poison("proxy source cancellation control budget exceeded");
                            return;
                        }
                    } catch (const std::bad_alloc&) {
                        enter_poison("proxy source cancellation allocation failed");
                        return;
                    }
                }
                retire_connection_token(token);
            } else {
                // Arm a fresh finite CPU budget on the next native callback
                // or Promise job; a parked resource consumes no running turn.
                if (interrupted_request_id_ != token->request_id)
                    token->deadline_ns = 0;
            }
        }
    }

    // Binding v1 §5.1 + v2 F2/R1: the Binding Runtime's job/async hooks
    // propagate both binding identity and any active bounded disposal deadline
    // across Promise continuations and timers so async cleanup shares the exact
    // original 100 ms absolute ceiling (never refreshed).
    static int binding_job_capture_hook(JSContext*, void* opaque, void** out_job_context) {
        WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
        *out_job_context = NULL;
        if (self &&
            (!self->current_binding_id_.empty() || self->binding_disposal_state_.deadline_ns != 0 ||
             self->current_binding_call_scope_ != NULL)) {
            BindingAsyncContext* captured = new (std::nothrow) BindingAsyncContext();
            if (captured == NULL) {
                return -1;
            }
            captured->binding_id = self->current_binding_id_;
            captured->request_id = self->current_binding_request_id_;
            captured->disposal_deadline_ns = self->binding_disposal_state_.capture_deadline();
            captured->call_scope = retain_binding_call_scope(self->current_binding_call_scope_);
            *out_job_context = captured;
        }
        return 0;
    }

    static void* binding_job_enter_hook(JSContext*, void* job_context, void* opaque) {
        WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
        BindingAsyncContext* previous = NULL;
        if (self &&
            (!self->current_binding_id_.empty() || self->binding_disposal_state_.deadline_ns != 0 ||
             self->binding_disposal_state_.interrupted ||
             self->current_binding_call_scope_ != NULL)) {
            previous = new (std::nothrow) BindingAsyncContext();
            if (previous != NULL) {
                previous->binding_id = self->current_binding_id_;
                previous->request_id = self->current_binding_request_id_;
                previous->disposal_deadline_ns = self->binding_disposal_state_.deadline_ns;
                previous->disposal_interrupted = self->binding_disposal_state_.interrupted;
                previous->call_scope = retain_binding_call_scope(self->current_binding_call_scope_);
            }
        }
        if (self) {
            const BindingAsyncContext* captured =
                static_cast<const BindingAsyncContext*>(job_context);
            self->current_binding_id_ = captured != NULL ? captured->binding_id : "";
            self->current_binding_request_id_ = captured != NULL ? captured->request_id : 0;
            release_binding_call_scope(self->current_binding_call_scope_);
            self->current_binding_call_scope_ =
                captured != NULL ? retain_binding_call_scope(captured->call_scope) : NULL;
            self->binding_disposal_state_.enter_async(
                captured != NULL ? captured->disposal_deadline_ns : 0);
        }
        return previous;
    }

    static void binding_job_leave_hook(JSContext*, void* previous_context, void* opaque) {
        WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
        const BindingAsyncContext* previous =
            static_cast<const BindingAsyncContext*>(previous_context);
        bool async_disposal_interrupted = false;
        if (self) {
            self->current_binding_id_ = previous != NULL ? previous->binding_id : "";
            self->current_binding_request_id_ = previous != NULL ? previous->request_id : 0;
            release_binding_call_scope(self->current_binding_call_scope_);
            self->current_binding_call_scope_ =
                previous != NULL ? retain_binding_call_scope(previous->call_scope) : NULL;
            const uint64_t prev_deadline = previous != NULL ? previous->disposal_deadline_ns : 0;
            const bool prev_interrupted = previous != NULL && previous->disposal_interrupted;
            async_disposal_interrupted = self->binding_disposal_state_.leave_async(prev_deadline);
            if (prev_interrupted) {
                self->binding_disposal_state_.interrupted = true;
            }
        }
        delete previous;
        if (self && self->binding_shutdown_timed_out_ && !self->shutting_down_ &&
            !self->destroying_runtimes_) {
            std::fprintf(stderr, "BINDING SHUTDOWN TIMEOUT: %llu ms exceeded\n",
                         static_cast<unsigned long long>(kBindingShutdownTimeoutMs));
            std::fflush(stderr);
            self->flush_blocking();
            self->shutdown();
            return;
        }
        if (self && async_disposal_interrupted && !self->shutting_down_ &&
            !self->destroying_runtimes_ && !self->poisoned_) {
            self->enter_poison("binding async disposal interrupted");
        }
    }

    static void binding_job_release_hook(void* job_context, void* opaque) {
        (void)opaque;
        delete static_cast<BindingAsyncContext*>(job_context);
    }

    static bool binding_job_can_run_hook(JSContext*, void* context, void* opaque) {
        const WorkerRuntime* self = static_cast<const WorkerRuntime*>(opaque);
        if (!self || self->poisoned_) {
            return false;
        }
        const BindingAsyncContext* captured = static_cast<const BindingAsyncContext*>(context);
        if (!captured) {
            return true;
        }
        if (captured->call_scope && captured->call_scope->retired) {
            return false;
        }
        return true;
    }

    static bool binding_timer_allowed_hook(JSContext*, void* context, int, void* opaque) {
        return binding_job_can_run_hook(NULL, context, opaque);
    }

    static bool match_request_token_context(void* ctx_data, void* predicate_opaque) {
        const RequestToken* target = static_cast<const RequestToken*>(predicate_opaque);
        if (!ctx_data || !target) {
            return false;
        }
        return ctx_data == target;
    }

    static bool match_request_token_subscriber(void* sub_origin, void* predicate_opaque) {
        const RequestToken* target = static_cast<const RequestToken*>(predicate_opaque);
        const PromiseCreationScope* scope = static_cast<const PromiseCreationScope*>(sub_origin);
        return scope != NULL && target != NULL && scope->token == target;
    }

    static bool match_binding_scope_context(void* ctx_data, void* predicate_opaque) {
        const BindingCallScope* target = static_cast<const BindingCallScope*>(predicate_opaque);
        if (!ctx_data || !target) {
            return false;
        }
        const BindingAsyncContext* async_ctx = static_cast<const BindingAsyncContext*>(ctx_data);
        return async_ctx->call_scope && async_ctx->call_scope->call_id == target->call_id;
    }

    // Unified 4-step isolated hard-unwind settlement for User runtime microtasks
    // (single-worker-cdp.md §7.4.6). JS_ExecutePendingJob has already consumed the
    // hard-unwind exception into diag (Step 1) before invoking this hook.
    static int user_job_hard_unwind_hook(JSContext* ctx, void* job_ctx,
                                         const JSHardUnwindDiag* diag, void* opaque) {
        (void)diag;
        WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
        if (!self) {
            return JS_JOB_UNWIND_STOP;
        }
        if (!self->ready_sent_) {
            self->startup_hard_terminated_ = true;
            if (self->runtime_) {
                TJS_StopRuntimeMicrotasks(self->runtime_);
            }
            return JS_JOB_UNWIND_STOP;
        }
        if (self->poisoned_) {
            if (self->runtime_) {
                TJS_StopRuntimeMicrotasks(self->runtime_);
            }
            return JS_JOB_UNWIND_STOP;
        }
        RequestToken* token = job_ctx ? static_cast<RequestToken*>(job_ctx) : self->current_token_;
        if (token) {
            const uint64_t req_id = token->request_id;
            const bool is_deadline_interrupt = self->interrupted_request_id_ == req_id;
            if (is_deadline_interrupt &&
                (token->connection_id != 0 || token->connection_dial_id != 0)) {
                // Connection-turn CPU budget interruption: keep interrupted_request_id_
                // set so connection_job_can_run blocks further turns on this connection
                // and deadline/connection teardown closes the channel cleanly without
                // emitting a spurious HTTP kError frame.
                return JS_JOB_UNWIND_CONTINUE;
            }
            token->hard_terminated = true;
            if (self->config_.module_worker_present && token->tail_active &&
                self->published_tail_groups_.contains(req_id)) {
                self->terminate_published_tail(req_id, is_deadline_interrupt
                                                           ? capsid::protocol::kTailTimedOut
                                                           : capsid::protocol::kTailCancelled);
                if (is_deadline_interrupt) {
                    self->interrupted_request_id_ = 0;
                }
                return JS_JOB_UNWIND_CONTINUE;
            }
            self->fail_request_hard_terminated(
                req_id,
                is_deadline_interrupt ? "request deadline exceeded" : "execution terminated",
                is_deadline_interrupt ? capsid::protocol::kErrorFlagTimeout : 0U);
            (void)JS_CancelJobsMatching(JS_GetRuntime(ctx), match_request_token_context,
                                        match_request_token_subscriber, token);
            tjs_cancel_context_timers(ctx, match_request_token_context, token);
            if (is_deadline_interrupt) {
                self->interrupted_request_id_ = 0;
            }
            return JS_JOB_UNWIND_CONTINUE;
        }
        self->interrupted_request_id_ = 0;
        return JS_JOB_UNWIND_CONTINUE;
    }

    // Unified 4-step isolated hard-unwind settlement for Binding runtime microtasks
    // (single-worker-cdp.md §7.4.6).
    static int binding_job_hard_unwind_hook(JSContext* ctx, void* job_ctx,
                                            const JSHardUnwindDiag* diag, void* opaque) {
        (void)diag;
        WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
        if (!self) {
            return JS_JOB_UNWIND_STOP;
        }
        TJSRuntime* target_qrt = self->find_binding_tjs_runtime_by_ctx(ctx);
        if (!self->ready_sent_) {
            self->startup_hard_terminated_ = true;
            if (target_qrt) {
                TJS_StopRuntimeMicrotasks(target_qrt);
            }
            return JS_JOB_UNWIND_STOP;
        }
        if (self->poisoned_ || self->binding_shutdown_timed_out_) {
            if (target_qrt) {
                TJS_StopRuntimeMicrotasks(target_qrt);
            }
            return JS_JOB_UNWIND_STOP;
        }
        const BindingAsyncContext* async_ctx = static_cast<const BindingAsyncContext*>(job_ctx);
        BindingCallScope* scope = async_ctx && async_ctx->call_scope
                                      ? async_ctx->call_scope
                                      : self->current_binding_call_scope_;
        if (scope) {
            scope->retired = true;
            const uint64_t cid = scope->call_id;
            if (cid < kSynthCdpCallIdMin) {
                auto found = self->pending_binding_calls_.find(cid);
                if (found != self->pending_binding_calls_.end()) {
                    const BindingRuntimeMethodTable& table =
                        self->binding_tables_[found->second.table_index];
                    JSValue err = capsid::materialize_remote_error(
                        ctx, capsid::RemoteErrorInfo::make_error("binding execution terminated"),
                        &table.intrinsics);
                    self->settle_binding_call_error(cid, table, err);
                }
            }
            (void)JS_CancelJobsMatching(JS_GetRuntime(ctx), match_binding_scope_context,
                                        match_binding_scope_context, scope);
            tjs_cancel_context_timers(ctx, match_binding_scope_context, scope);
            if (self->binding_interrupted_call_id_ == cid) {
                self->binding_interrupted_call_id_ = 0;
            }
            return JS_JOB_UNWIND_CONTINUE;
        }
        self->binding_interrupted_call_id_ = 0;
        return JS_JOB_UNWIND_CONTINUE;
    }

    static int binding_resource_authorize_hook(JSContext*, void* owner, void* opaque) {
        WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
        const BindingAsyncContext* captured = static_cast<const BindingAsyncContext*>(owner);
        return self != NULL && owner != NULL && !self->current_binding_id_.empty() &&
                       self->current_binding_id_ == captured->binding_id
                   ? 1
                   : 0;
    }

    // Installs the binding identity, isolation, promise, and hard-unwind hooks
    // on one Binding Runtime context (single-worker-cdp.md §7.4.6).
    void install_binding_async_hooks(JSContext* ctx) {
        JSRuntime* rt = JS_GetRuntime(ctx);
        JSJobContextHooks job_hooks;
        job_hooks.capture = binding_job_capture_hook;
        job_hooks.enter = binding_job_enter_hook;
        job_hooks.leave = binding_job_leave_hook;
        job_hooks.release = binding_job_release_hook;
        JS_SetJobContextHooks(rt, &job_hooks, this);
        JS_SetJobContextCanRunHook(rt, binding_job_can_run_hook, this);
        JSPromiseContextHooks promise_hooks;
        promise_hooks.capture = binding_job_capture_hook;
        promise_hooks.enter = binding_job_enter_hook;
        promise_hooks.leave = binding_job_leave_hook;
        promise_hooks.release = binding_job_release_hook;
        promise_hooks.can_run = binding_job_can_run_hook;
        promise_hooks.same_context = NULL;
        JS_SetPromiseContextHooks(rt, &promise_hooks, this);
        JS_SetJobHardUnwindHook(rt, binding_job_hard_unwind_hook, this);
        TJSAsyncContextHooks async_hooks;
        async_hooks.capture = binding_job_capture_hook;
        async_hooks.enter = binding_job_enter_hook;
        async_hooks.leave = binding_job_leave_hook;
        async_hooks.release = binding_job_release_hook;
        tjs_set_async_context_hooks(ctx, &async_hooks, this);
        TJSAsyncContextControlHooks ctrl_hooks;
        std::memset(&ctrl_hooks, 0, sizeof(ctrl_hooks));
        ctrl_hooks.can_run = binding_job_can_run_hook;
        ctrl_hooks.timer_allowed = binding_timer_allowed_hook;
        tjs_set_async_context_control_hooks(ctx, &ctrl_hooks, this);
        TJSResourceOwnerHooks owner_hooks;
        owner_hooks.capture = binding_job_capture_hook;
        owner_hooks.authorize = binding_resource_authorize_hook;
        owner_hooks.release = binding_job_release_hook;
        tjs_set_resource_owner_hooks(ctx, &owner_hooks, this);
    }

    // Frees one per-Binding runtime and every JSValue it owns. The User
    // runtime stays alive: Binding handles close on the shared loop while
    // the loop owner still exists.
    void release_binding_table(BindingRuntimeMethodTable* table) {
        if (table == NULL) {
            return;
        }
        if (table->ctx != NULL) {
            JS_FreeValue(table->ctx, table->factory_object);
            table->factory_object = JS_UNDEFINED;
            JS_FreeValue(table->ctx, table->promise_ctor);
            table->promise_ctor = JS_UNDEFINED;
            JS_FreeValue(table->ctx, table->promise_resolve);
            table->promise_resolve = JS_UNDEFINED;
            JS_FreeValue(table->ctx, table->promise_then);
            table->promise_then = JS_UNDEFINED;
            JS_FreeValue(table->ctx, table->abort_controller_ctor);
            table->abort_controller_ctor = JS_UNDEFINED;
            JS_FreeValue(table->ctx, table->abort);
            table->abort = JS_UNDEFINED;
            JS_FreeValue(table->ctx, table->abort_signal_getter);
            table->abort_signal_getter = JS_UNDEFINED;
            JS_FreeValue(table->ctx, table->rpc_target_proto);
            table->rpc_target_proto = JS_UNDEFINED;
            JS_FreeValue(table->ctx, table->clear_user_timing_scope);
            table->clear_user_timing_scope = JS_UNDEFINED;
            table->unscoped_has_user_timing = false;
            for (size_t i = 0; i < table->shutdown_callbacks.size(); ++i) {
                JS_FreeValue(table->ctx, table->shutdown_callbacks[i]);
            }
            table->shutdown_callbacks.clear();
            free_binding_js_bridge(table->ctx, &table->js_bridge);
            capsid::free_binding_rpc_intrinsics(table->ctx, &table->intrinsics);
        }
        if (table->runtime != NULL) {
            TJS_FreeRuntime(table->runtime);
            table->runtime = NULL;
            table->ctx = NULL;
        }
    }

    RequestToken* acquire_token(uint64_t generation, uint64_t request_id, uint64_t deadline_ns) {
        return token_pool_.acquire(generation, request_id, deadline_ns);
    }

    void recycle_token(RequestToken* token) { token_pool_.recycle(token); }

    void retain_token(RequestToken* token) {
        if (token) {
            ++token->refs;
            retained_refs_ += 1;
        }
    }

    void release_token(RequestToken* token) {
        if (!token || token->refs <= 0) {
            return;
        }
        retained_refs_ -= 1;
        if (--token->refs == 1 && token->terminal && token->registered && !token->connection_id &&
            !token->connection_dial_id && current_token_ != token &&
            responses_.find(token->request_id) == responses_.end()) {
            // All external refs (ResponseState, jobs, async resources) have
            // dropped for this terminal HTTP token; only the registry owner
            // ref remains. Reclaim immediately instead of waiting for the 10ms
            // tick.
            retained_refs_ -= 1;
            token->refs = 0;
            gc_skipped_since_settle_ = true;
        }
        if (token->refs == 0) {
            if (token->has_user_timing) {
                token->has_user_timing = false;
                clear_user_timing_scope(token->generation);
            }
            if (token->registered &&
                (token->connection_id != 0 || token->connection_dial_id != 0)) {
                --active_connection_tokens_;
            }
            token->registered = false;
            token_registry_.erase(token->generation);
            if (!token->connection_id && !token->connection_dial_id) {
                auto http_it = http_tokens_by_request_id_.find(token->request_id);
                if (http_it != http_tokens_by_request_id_.end() && http_it->second == token) {
                    http_tokens_by_request_id_.erase(http_it);
                }
            }
            if (token->connection_retired) {
                if (token->retired_previous)
                    token->retired_previous->retired_next = token->retired_next;
                else
                    retired_connection_tokens_ = token->retired_next;
                if (token->retired_next)
                    token->retired_next->retired_previous = token->retired_previous;
            }
            recycle_token(token);
        }
    }

    uint64_t active_request_id() const { return current_token_ ? current_token_->request_id : 0; }

    // §6.3: unified gate for request-level native APIs. Returns the active
    // token, or NULL when the caller is allowed worker scope (audit paths
    // with explicit id 0). Any violation throws and identity tampering
    // poisons the worker via enter_poison().
    RequestToken* require_active_request(JSContext* ctx, uint64_t explicit_id, bool has_explicit,
                                         bool allow_worker_scope, const char* site = "") {
        if (poisoned_) {
            JS_ThrowInternalError(ctx, "worker poisoned");
            return NULL;
        }
        RequestToken* token = current_token_;
        if (!token) {
            // Worker scope is legal only where explicitly authorized; an
            // active request job always carries a token (capture is
            // fail-closed), so a missing token here means module-loading
            // or worker-scope execution.
            if (allow_worker_scope) {
                return NULL;
            }
            JS_ThrowInternalError(ctx, "no active request");
            return NULL;
        }
        if (has_explicit && (token->connection_id != 0 || token->connection_dial_id != 0)) {
            JS_ThrowInternalError(ctx, "connection event cannot access the HTTP response bridge");
            return NULL;
        }
        if (has_explicit && explicit_id != token->request_id) {
            if (diag_enabled_) {
                std::fprintf(stderr,
                             "POISON SITE identity-mismatch explicit=%llu active=%llu native=%s\n",
                             static_cast<unsigned long long>(explicit_id),
                             static_cast<unsigned long long>(token->request_id), site);
            }
            enter_poison("request identity mismatch");
            JS_ThrowInternalError(ctx, "request identity mismatch");
            return NULL;
        }
        if (token->terminal) {
            JS_ThrowInternalError(ctx, "request already settled");
            return NULL;
        }
        if (!token->registered) {
            if (diag_enabled_) {
                std::fprintf(stderr, "POISON SITE stale-token active=%llu\n",
                             static_cast<unsigned long long>(token->request_id));
            }
            enter_poison("stale request token");
            JS_ThrowInternalError(ctx, "stale request token");
            return NULL;
        }
        return token;
    }

    void apply_gc_threshold_floor() {
        if (!ctx_) {
            return;
        }
        const size_t limit_quarter = static_cast<size_t>(config_.js_heap_limit / 4u);
        const size_t floor_bytes = std::min<size_t>(8u * 1024u * 1024u, limit_quarter);
        if (floor_bytes == 0) {
            return;
        }
        JSRuntime* rt = JS_GetRuntime(ctx_);
        if (JS_GetGCThreshold(rt) < floor_bytes) {
            JS_SetGCThreshold(rt, floor_bytes);
        }
    }

    bool settle_request(uint64_t id) {
        auto http_it = http_tokens_by_request_id_.find(id);
        if (http_it == http_tokens_by_request_id_.end()) {
            return false;
        }
        RequestToken* token = http_it->second;
        if (token->terminal) {
            return false; // double settle
        }
        try {
            const bool live_upgrade_origin =
                token->upgrade_source_channel && origin_has_live_connection(token->generation);
            if (!live_upgrade_origin && !abandon_http_dials(token->generation)) {
                enter_poison("HTTP dial cancellation control budget exceeded");
                return false;
            }
        } catch (const std::bad_alloc&) {
            enter_poison("HTTP dial cancellation allocation failed");
            return false;
        }
        // §6.4: settle ends the ResponseState owner ref. The post-drain reclaim
        // then sees only the registry owner (refs==1 -> free) plus any surviving
        // job/resource refs (poison). The response entry itself survives until
        // the transport drains the terminal, so it must tolerate a NULL token
        // (erase_response and the bridges do).
        ResponseMap::iterator found = responses_.find(id);
        if (config_.module_worker_present) {
            if (found != responses_.end()) {
                found->second.settled = true;
                if (found->second.fast_request_signal != nullptr) {
                    found->second.fast_request_signal->mark_settled();
                    found->second.fast_request_signal = nullptr;
                }
                if (token->phase == capsid::InvocationPhase::kHttpActive) {
                    token->phase = capsid::InvocationPhase::kHttpDraining;
                }
                return true;
            }
            if (token->tail_active || published_tail_groups_.contains(id)) {
                return true;
            }
            if (!token->upgrade_source_channel) {
                finalize_invocation(token, id);
                return true;
            }
        } else if (found != responses_.end()) {
            found->second.settled = true;
            if (found->second.fast_request_signal != nullptr) {
                found->second.fast_request_signal->mark_settled();
                found->second.fast_request_signal = nullptr;
            }
            release_token(found->second.token);
            found->second.token = NULL;
        }
        if (token->upgrade_source_channel) {
            auto erase_it = http_tokens_by_request_id_.find(id);
            if (erase_it != http_tokens_by_request_id_.end() && erase_it->second == token) {
                http_tokens_by_request_id_.erase(erase_it);
            }
            // Keep the initial Promise/timer scope with the accepted WebSocket
            // origin after the HTTP terminal. A native proxy alone has no
            // application owner and still expires at the next checkpoint.
            // Ordinary HTTP stays terminal.
            const bool was_conn = (token->connection_id != 0 || token->connection_dial_id != 0);
            token->connection_id = token->upgrade_source_channel;
            if (!was_conn && token->registered && token->connection_id != 0) {
                ++active_connection_tokens_;
            }
            token->origin_generation = token->generation;
            token->connection_event_settled = true;
            token->deadline_ns = 0;
            if (token->promise_creation_scope && token->promise_creation_scope->refs > 1 &&
                !token->promise_creation_scope->holds_connection_token) {
                retain_token(token);
                token->promise_creation_scope->holds_connection_token = true;
            }
            request_reclaim(token);
            return true;
        }
        token->terminal = true;
        apply_gc_threshold_floor();
        if (token->refs == 1 && token->registered && !token->connection_id &&
            !token->connection_dial_id && current_token_ != token &&
            responses_.find(id) == responses_.end()) {
            gc_skipped_since_settle_ = true;
            release_token(token);
            return true;
        }
        // §7.4: the normal completion path runs no drain; the deadline tick
        // performs the post-settle reclaim. The settle bridge runs inside the
        // .finally continuation, so the finally promise's own adoption chain is
        // still unwinding. Give the first reclaim round the same grace the
        // cancel path uses: terminalized tokens make every capability call
        // throw, so a one-round deferral cannot re-arm a continuation — it
        // only lets the chain's post-settle promise reactions release before the
        // leak decision.
        token->last_reclaim_refs_ = token->refs;
        token->reclaim_grace = true;
        // §7.4: the normal completion path runs no drain; the deadline tick
        // performs the post-settle reclaim.
        request_reclaim(token);
        if (diag_enabled_) {
            std::fprintf(stderr,
                         "SETTLE request_id=%llu ctx=%p refs=%d job_refs=%d async_refs=%d\n",
                         static_cast<unsigned long long>(id), static_cast<void*>(token),
                         token->refs, token->job_refs, token->async_refs);
        }
        return true;
    }

    // §6.4.3-5 + §7.4 poison state machine. Idempotent: the first reason
    // wins, later triggers only increment the diagnostic counter. On entry
    // every inflight token is terminalized once and its response rejected,
    // so no capability can produce a side effect afterwards; the worker
    // then drains on a strict poison deadline and exits (§7.4/§7.5).
    void enter_poison(const char* reason) {
        if (poisoned_) {
            if (reason != NULL) {
                poison_triggers_ += 1;
            }
            return;
        }
        poisoned_ = true;
        ensure_deadline_timer_armed();
        poison_reason_ = reason;
        poison_started_ns_ = uv_hrtime();
        poison_deadline_ns_ = poison_started_ns_ + kPoisonGraceNs;
        std::fprintf(stderr, "WORKER POISONED: %s\n", reason != NULL ? reason : "unspecified");
        for (ResponseMap::iterator it = responses_.begin(); it != responses_.end(); ++it) {
            if (it->second.token != NULL && !it->second.token->terminal) {
                it->second.token->terminal = true;
            }
            reject_pending(it->second, "worker poisoned");
        }
        // Poison is terminal for both heaps. Abort and erase every Binding
        // call now instead of retaining cross-runtime JSValues through the
        // grace period or waiting for an uncooperative Promise to settle.
        cancel_all_tails_local();
        while (!pending_binding_calls_.empty()) {
            cancel_all_binding_calls_for_request(pending_binding_calls_.begin()->second.request_id);
        }
        teardown_all_binding_handles(false);
    }

    // §7.4: the bounded drain window ends at the poison deadline; the
    // worker then flushes and exits unconditionally (EOF -> host EXIT).
    void check_poison() {
        if (!poisoned_ || poison_exit_started_) {
            return;
        }
        if (uv_hrtime() >= poison_deadline_ns_) {
            initiate_poison_exit();
        }
    }

    void initiate_poison_exit() {
        if (poison_exit_started_) {
            return;
        }
        poison_exit_started_ = true;
        if (diag_enabled_) {
            std::fprintf(stderr, "POISON EXIT reason=%s retained=%llu triggers=%llu\n",
                         poison_reason_ != NULL ? poison_reason_ : "unspecified",
                         static_cast<unsigned long long>(retained_refs_),
                         static_cast<unsigned long long>(poison_triggers_));
        }
        flush_blocking();
        shutdown();
    }

    // §6.4.3-5 + §7.4: after a drain (or the settle tick), a token must be
    // held by nothing but the registry. refs==1 with the response gone means
    // nothing can ever resume the chain (any live continuation holds a
    // captured ref), so the token is reclaimed. A token whose response ended
    // while a chain is still unwinding defers inside a bounded window:
    // both non-terminal and terminal chains defer only for jobs that are
    // already queued or refs that are observably falling. A Promise reaction
    // parked on an unfired resource is detached work, not completion-chain
    // progress. Past the per-token window any surviving refs poison the
    // worker.
    bool has_provisional_coupling(const RequestToken* token) const {
        if (!token || token->terminal)
            return false;
        for (const auto& item : connections_) {
            const auto& owner = item.second;
            if (owner.coupling_token == token && owner.origin_generation == token->generation &&
                owner.committed && owner.awaiting_activation && !owner.abandoned)
                return true;
        }
        return false;
    }

    void release_coupling(ConnectionOwner& owner) {
        RequestToken* token = owner.coupling_token;
        owner.coupling_token = nullptr;
        owner.coupling_deadline_ns = 0;
        if (token) {
            request_reclaim(token);
            release_token(token);
        }
    }

    void release_origin_token(ConnectionOwner& owner) {
        RequestToken* token = owner.origin_token;
        owner.origin_token = nullptr;
        if (token) {
            token->connection_event_settled = true;
            token->terminal = true;
            request_reclaim(token);
            release_token(token);
        }
    }

    void reclaim_settled_tokens() {
        if (ctx_ != NULL) {
            tjs_cancel_unreffed_context_timers(ctx_, resource_matches_settled_http_token, this);
        }
        std::vector<uint64_t> reclaimable;
        for (auto it = token_registry_.begin(); it != token_registry_.end(); ++it) {
            RequestToken* token = it->second;
            if ((token->connection_id || token->connection_dial_id) && !token->terminal &&
                token->connection_event_settled && token->refs == 1) {
                reclaimable.push_back(it->first);
                continue;
            }
            if (has_provisional_coupling(token)) {
                // Only the private, origin-matched connection lease grants
                // this exception. expire_connection_events() bounds the wait.
                reclaim_pending_ = true;
                continue;
            }
            if ((token->connection_id || token->connection_dial_id) && token->terminal &&
                !token->connection_event_settled && token->deadline_ns &&
                uv_hrtime() < token->deadline_ns) {
                // Revoked capabilities and a finite Promise cleanup owner
                // are separate. This event is not detached HTTP work.
                reclaim_pending_ = true;
                continue;
            }
            // §7.4: remember the refs of the previous round before
            // updating; a candidate whose refs are still falling is a
            // chain actively unwinding (the cancel continuation's promise
            // reactions release refs across several rounds), not a
            // detached continuation. The baseline is refreshed on every
            // observation so the first candidate round after a cancel
            // compares against the post-continuation count.
            const int prev_reclaim_refs = token->last_reclaim_refs_;
            token->last_reclaim_refs_ = token->refs;
            const auto response_it = responses_.find(token->request_id);
            const bool response_gone = response_it == responses_.end();
            if (config_.module_worker_present && !response_gone &&
                response_it->second.token == token) {
                continue; // ResponseState still owns a ref while draining terminal frame
            }
            if (!token->terminal &&
                (token->connection_id != 0 || token->connection_dial_id != 0 || !response_gone ||
                 token->phase == capsid::InvocationPhase::kHttpDraining || token->tail_active)) {
                continue; // in flight and healthy
            }
            if (token->refs == 1) {
                reclaimable.push_back(it->first);
            } else if ((!token->terminal &&
                        (defer_reclaim_while_live(token) || token->refs < prev_reclaim_refs ||
                         token->reclaim_grace)) ||
                       (token->terminal && reclaim_settle_window_open(token) &&
                        (token->reclaim_grace ||
                         JS_IsJobPendingWithContext(JS_GetRuntime(ctx_), token) ||
                         token->refs < prev_reclaim_refs))) {
                if (token->reclaim_grace) {
                    // §7.4: the first reclaim after a settle or cancel
                    // defers unconditionally — the completion path's
                    // finally/adoption chain is still unwinding and its
                    // captured refs fall across later ticks; a terminal
                    // token cannot run a side-effecting continuation
                    // (require_active_request throws), so the one-round
                    // grace only sharpens the leak decision.
                    token->reclaim_grace = false;
                    if (diag_enabled_) {
                        std::fprintf(stderr, "RECLAIM GRACE id=%llu refs=%llu\n",
                                     static_cast<unsigned long long>(token->request_id),
                                     static_cast<unsigned long long>(token->refs));
                    }
                }
                // The response is gone and the chain has not settled.
                // Refs are held by a live JS chain that is actively
                // unwinding — pending jobs or refs falling against the
                // previous round's baseline. Defer the poison decision to
                // the next tick — the tick's drain+GC will reclaim once
                // the chain settles. A non-terminal chain parked on an
                // unfired timer defers nothing: the poison lands before
                // the timer can run its continuation (the timeout-path
                // regression: the 80ms timer's continuation emitted a
                // native LOG inside the poison grace). Bounded by
                // kReclaimSettleWindowNs (see reclaim_settle_window_open).
                if (diag_enabled_) {
                    std::fprintf(stderr, "RECLAIM DEFER request_id=%llu refs=%llu\n",
                                 static_cast<unsigned long long>(token->request_id),
                                 static_cast<unsigned long long>(token->refs));
                }
                reclaim_pending_ = true;
            } else {
                if (diag_enabled_) {
                    std::fprintf(stderr,
                                 "POISON TRIGGER request_id=%llu refs=%llu terminal=%d"
                                 " job_refs=%d async_refs=%d pending=%d ctx=%p\n",
                                 static_cast<unsigned long long>(token->request_id),
                                 static_cast<unsigned long long>(token->refs),
                                 token->terminal ? 1 : 0, token->job_refs, token->async_refs,
                                 JS_IsJobPendingWithContext(JS_GetRuntime(ctx_), token) ? 1 : 0,
                                 static_cast<void*>(token));
                }
                enter_poison(token->terminal ? "terminal continuation leak"
                                             : "detached resource after response end");
            }
        }
        for (size_t i = 0; i < reclaimable.size(); ++i) {
            release_token(token_registry_[reclaimable[i]]);
        }
    }

    // §7.4: a fresh reclaim request (settle / cancel / timeout) starts a
    // full cycle: any in-flight retry sequence (deferred poison while a
    // chain was still live) ends, so the next deadline tick runs the
    // unconditional drain+GC before the reclaim decision.
    //
    // Cancel, timeout and settle share one semantics: a live non-terminal
    // token whose response is gone defers only while jobs are pending
    // (the chain is actively winding down); a chain parked on an unfired
    // timer is a detached continuation and poisons on the next tick. A
    // settled token gets the same one-round GC grace but no special parked
    // Promise-reaction exemption.
    void request_reclaim(RequestToken* token) {
        reclaim_pending_ = true;
        ensure_deadline_timer_armed();
        if (token != NULL && token->reclaim_deadline_ns == 0) {
            token->reclaim_deadline_ns = uv_hrtime() + kReclaimSettleWindowNs;
        }
    }

    // §7.4: each request receives one absolute settle window. Other requests
    // can schedule reclaim work but cannot extend this token's deadline.
    bool reclaim_settle_window_open(const RequestToken* token) const {
        return token != NULL && token->reclaim_deadline_ns != 0 &&
               uv_hrtime() < token->reclaim_deadline_ns;
    }

    // §7.4: true while the JS side still has pending jobs that could
    // settle a non-terminal chain (the cancel continuation's promise
    // reactions, the reject timers of an abort path). Bounded: past
    // kReclaimSettleWindowNs from the first deferral the chain is treated
    // as a detached continuation even if jobs remain, and the worker
    // poisons instead of deferring forever.
    //
    // A chain parked on a uv timer that has not fired is NOT a deferral
    // reason: letting it fire later would run the continuation — exactly
    // the timeout-path hazard where the 80ms timer's continuation emitted
    // a native LOG after the request timed out. Timer deferral was removed
    // for both hard and soft reclaims; the poison then lands before the
    // timer fires and the terminalized token makes the continuation's
    // capability call throw (require_active_request).
    bool defer_reclaim_while_live(RequestToken* token) {
        if (!reclaim_settle_window_open(token)) {
            return false;
        }
        // Per-request, not runtime-global: unrelated requests' pending jobs
        // must not keep deferring this token's poison decision (an 80ms
        // detached timer otherwise rides on other traffic's job queue).
        return token != NULL && JS_IsJobPendingWithContext(JS_GetRuntime(ctx_), token) != 0;
    }

    void erase_response(ResponseMap::iterator it) {
        if (it == responses_.end()) {
            return;
        }
        const uint64_t id = it->first;
        if (it->second.fast_request_signal != nullptr) {
            it->second.fast_request_signal->mark_settled();
            it->second.fast_request_signal = nullptr;
        }
        RequestToken* token = it->second.token;
        const bool was_settled = it->second.settled;
        const bool tail_owned = token != NULL && token->tail_active;
        // A response terminal is also the lifetime boundary for every
        // fire-and-forget Binding call created by that request (unless handed
        // off to an active Module Worker tail).
        if (!tail_owned) {
            if (token != NULL) {
                cancel_binding_calls_for_owner(id, io_context_identity(token));
            } else {
                cancel_all_binding_calls_for_request(id);
            }
        }
        if (channels_)
            channels_->teardown_handshake(id);
        if (it->second.upgrade_channel_id) {
            auto owner = connections_.find(it->second.upgrade_channel_id);
            if (owner != connections_.end() && !owner->second.committed) {
                RequestToken* previous = current_token_;
                current_token_ = it->second.token;
                JSValue error = JS_NewString(ctx_, "WebSocket handshake cancelled");
                JSValue result = JS_Call(ctx_, owner->second.reject, JS_UNDEFINED, 1, &error);
                JS_FreeValue(ctx_, result);
                JS_FreeValue(ctx_, error);
                current_token_ = previous;
                JS_FreeValue(ctx_, owner->second.callback);
                JS_FreeValue(ctx_, owner->second.resolve);
                JS_FreeValue(ctx_, owner->second.reject);
                release_coupling(owner->second);
                release_origin_token(owner->second);
                connections_.erase(owner);
            }
        }
        if (token && !tail_owned && !token->connection_id && !token->connection_dial_id &&
            !it->second.upgrade_channel_id && !origin_has_live_connection(token->generation) &&
            !has_provisional_coupling(token)) {
            // A resolved fetch may leave an unread native response reachable
            // from application globals. Its transport belongs to this finished
            // HTTP request; retiring it releases its captured context without
            // running application callbacks after the response terminal.
            // Promoted/provisional connection owners retain their own lifetime.
            tjs_cancel_context_httpclients(ctx_, resource_matches_exact_token, token);
            tjs_cancel_unreffed_context_timers(ctx_, resource_matches_exact_token, token);
        }
        release_token(it->second.token);
        it->second.token = NULL;
        responses_.erase(id);
        if (config_.module_worker_present && was_settled && token != NULL && !tail_owned &&
            !token->upgrade_source_channel && token->phase != capsid::InvocationPhase::kFinalized &&
            !token->terminal) {
            finalize_invocation(token, id);
            return;
        }
        auto http_it = http_tokens_by_request_id_.find(id);
        if (http_it != http_tokens_by_request_id_.end()) {
            RequestToken* settled = http_it->second;
            if (settled != NULL && settled->terminal && settled->refs == 1 && settled->registered &&
                !settled->connection_id && !settled->connection_dial_id &&
                current_token_ != settled) {
                gc_skipped_since_settle_ = true;
                release_token(settled);
            }
        }
    }

    bool has_token_needing_gc_reclaim() const {
        for (auto it = token_registry_.begin(); it != token_registry_.end(); ++it) {
            const RequestToken* token = it->second;
            if (!token || token->refs <= 1) {
                continue;
            }
            if (token->terminal) {
                return true;
            }
            if (token->connection_id != 0 || token->connection_dial_id != 0) {
                if (token->connection_event_settled) {
                    return true;
                }
                continue;
            }
            if (token->phase == capsid::InvocationPhase::kHttpDraining || token->tail_active) {
                continue;
            }
            if (responses_.find(token->request_id) == responses_.end()) {
                return true;
            }
        }
        return false;
    }

    bool is_timer_idle() const {
        return responses_.empty() && candidate_tail_groups_.empty() &&
               published_tail_groups_.empty() && pending_tail_terminals_.empty() &&
               retained_refs_ == 0 && !reclaim_pending_ && !poisoned_ &&
               pending_memory_metrics_ == 0 && pending_binding_calls_.empty() &&
               binding_streams_.empty() && stream_work_queue_.empty() &&
               signal_work_queue_.empty() && binding_handles_.empty() &&
               pending_handle_disposals_.empty() && !binding_scheduler_.has_pending_work() &&
               connections_.empty() && pending_connections_.empty() && channel_controls_.empty() &&
               (!channels_ || channels_->idle());
    }

    void ensure_deadline_timer_armed() {
        if (!deadline_timer_initialized_ || deadline_timer_started_ || shutting_down_) {
            return;
        }
        channel_clock_ms_ = uv_hrtime() / 1000000;
        if (uv_timer_start(&deadline_timer_, deadline_timer_callback, 10, 10) == 0) {
            deadline_timer_started_ = true;
        }
    }

    static void deadline_timer_callback(uv_timer_t* timer) {
        WorkerRuntime* self = static_cast<WorkerRuntime*>(timer->data);
        if (!self) {
            return;
        }
#if defined(__APPLE__)
        if (self->config_.process_memory_limit != 0) {
            self->enforce_darwin_memory_limit();
        }
#endif
        if (self->channels_) {
            const uint64_t now_ms = uv_hrtime() / 1000000;
            const uint64_t elapsed = now_ms - self->channel_clock_ms_;
            self->channel_clock_ms_ = now_ms;
            if (!self->channels_->advance_time(elapsed)) {
                self->send_error(0, "channel confirmation timeout");
                self->flush_output();
                self->shutdown();
                return;
            }
        }
        self->expire_connection_events();
        self->pump_channels();
        // Binding RPC v2 (M4A/F10/R5): both per-call timeout expirations and
        // handle lease expirations advance strictly through the scheduler's
        // shared per-turn control budget.
        if (!self->binding_tables_.empty()) {
            const uint64_t now = uv_hrtime();
            if (self->has_expired_binding_call(now) ||
                (!self->binding_handles_.empty() &&
                 !self->binding_handles_.collect_expired(now).empty())) {
                self->binding_scheduler_.wake();
            }
            self->binding_scheduler_.run_turn();
        }
        // §7.4: settle leaves no drain on the normal path, so the tick
        // performs the post-settle reclaim (may poison), then checks the
        // poison deadline before expiring requests.
        if (self->reclaim_pending_) {
            self->reclaim_pending_ = false;
            self->drain_jobs();
            if (self->pending_memory_metrics_ > 0 || self->has_token_needing_gc_reclaim()) {
                self->gc_skipped_since_settle_ = false;
                JS_RunGC(JS_GetRuntime(self->ctx_));
            } else {
                self->gc_skipped_since_settle_ = true;
            }
            self->reclaim_settled_tokens();
        }
        self->check_poison();
        while (!self->shutting_down_ && self->pending_memory_metrics_ > 0) {
            --self->pending_memory_metrics_;
            if (!self->write_memory_metrics()) {
                self->shutdown();
                return;
            }
        }
        if (!self->diag_enabled_) {
            self->expire_requests();
            self->expire_tails();
            self->pump_pending_tail_terminals();
            if (!self->shutting_down_ && self->deadline_timer_started_ && self->is_timer_idle()) {
                uv_timer_stop(&self->deadline_timer_);
                self->deadline_timer_started_ = false;
            }
            return;
        }
        const size_t index = static_cast<size_t>(self->current_phase_);
        if (index < 5) {
            self->phase_counts_[index] += 1;
        }
        self->phase_samples_ += 1;
        if (self->phase_samples_ % 300 == 0) {
            std::fprintf(stderr, "PHASE idle=%llu read=%llu process=%llu js=%llu flush=%llu\n",
                         static_cast<unsigned long long>(self->phase_counts_[0]),
                         static_cast<unsigned long long>(self->phase_counts_[1]),
                         static_cast<unsigned long long>(self->phase_counts_[2]),
                         static_cast<unsigned long long>(self->phase_counts_[3]),
                         static_cast<unsigned long long>(self->phase_counts_[4]));
            std::fprintf(stderr, "TOKENS retained=%llu\n",
                         static_cast<unsigned long long>(self->retained_refs_));
        }
        self->expire_requests();
        self->expire_tails();
        self->pump_pending_tail_terminals();
    }

    static int bootstrap(TJSRuntime* runtime, JSContext* ctx, void* opaque) {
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
        if (binding_runtime) {
            // §4.1: bindings read/write through the raw core.fs module,
            // registered here for the Binding Runtime only and gated per
            // entry point by the binding's FS policy.
            if (capsid_tjs_install_binding_fs(runtime) != 0) {
                JS_ThrowInternalError(ctx, "failed to install Binding fs module");
                return -1;
            }
            // §3.3: the Binding Runtime has no User request bridge; the
            // bridge natives throw so bootstrap wiring cannot cross the
            // runtime boundary. Fetch limits stay readable (harmless) and
            // capsidInstallBridge becomes a no-op.
            if (!self->define_native(ctx, core, "capsidRequestCredit", js_bridge_forbidden, 2) ||
                !self->define_native(ctx, core, "capsidResponseHead", js_bridge_forbidden, 4) ||
                !self->define_native(ctx, core, "capsidResponseWrite", js_bridge_forbidden, 2) ||
                !self->define_native(ctx, core, "capsidResponseEnd", js_bridge_forbidden, 1) ||
                !self->define_native(ctx, core, "capsidResponseError", js_bridge_forbidden, 2) ||
                !self->define_native(ctx, core, "capsidResponseFinal", js_bridge_forbidden, 5) ||
                !self->define_native(ctx, core, "capsidResponseFixed", js_bridge_forbidden, 5) ||
                !self->define_native(ctx, core, "capsidCompleteResponseFast", js_bridge_forbidden,
                                     3) ||
                !self->define_native(ctx, core, "capsidAttachJsRequestState", js_bridge_forbidden,
                                     1) ||
                !self->define_native(ctx, core, "capsidRequestSettled", js_bridge_forbidden, 1) ||
                !self->define_native(ctx, core, "capsidPumpStreamResponse", js_bridge_forbidden,
                                     4) ||
                !self->install_channel_natives(ctx, core, true) ||
                !self->define_native(ctx, core, "capsidLog", js_log, 2) ||
                !self->define_native(ctx, core, "capsidFetchRequestBodyLimit",
                                     js_fetch_request_body_limit, 0) ||
                !self->define_native(ctx, core, "capsidFetchResponseBodyLimit",
                                     js_fetch_response_body_limit, 0) ||
                !self->define_native(ctx, core, "capsidFixedResponseBodyLimit",
                                     js_fixed_response_body_limit, 0) ||
                !self->define_native(ctx, core, "capsidCurrentRequestId", js_current_request_id,
                                     0) ||
                !self->define_native(ctx, core, "capsidCurrentTimingScope", js_current_timing_scope,
                                     1) ||
                !self->define_native(ctx, core, "capsidWasmDynamicCompileAllowed",
                                     js_wasm_dynamic_compile_allowed, 0) ||
                !self->define_native(ctx, core, "capsidInTopLevelEval", js_in_top_level_eval, 0) ||
                !capsid::install_encoding_tables(ctx, core) ||
                !capsid::install_fetch_helpers(ctx, core) ||
                !self->define_native(ctx, core, "capsidInstallBridge", js_install_bridge, 9) ||
                !self->define_native(ctx, core, "capsidInstallBindingBridge",
                                     js_install_binding_bridge, 1)) {
                if (!JS_HasException(ctx)) {
                    JS_ThrowInternalError(ctx, "failed to install Capsid binding bootstrap");
                }
                return -1;
            }
            // §7.7: the Binding Runtime's egress gate consults the
            // current binding's policy — never the User policy.
            if (capsid_tjs_set_cookie_jar_path(runtime, "") != 0 ||
                capsid_tjs_set_egress_policy(runtime, binding_egress_check, self) != 0 ||
                capsid_tjs_set_fs_policy(runtime, binding_fs_check, self) != 0 ||
                capsid_tjs_set_wasm_policy(runtime, wasm_compile_check<true>, sqlite_deadline,
                                           self) != 0 ||
                capsid_tjs_set_sqlite_deadline(runtime, sqlite_deadline, self) != 0 ||
                capsid_tjs_set_stdio_policy(runtime, binding_stdio_check, self) != 0 ||
                (!self->tls_ca_pem_blob_.empty() &&
                 capsid_tjs_set_ca_bundle_pem(runtime, self->config_.tls_ca_bundle_path.c_str(),
                                              self->tls_ca_pem_blob_.data(),
                                              self->tls_ca_pem_blob_.size()) != 0)) {
                if (!JS_HasException(ctx)) {
                    JS_ThrowInternalError(ctx, "failed to install Capsid binding native gates");
                }
                return -1;
            }
            int bootstrap_result =
                TJS_EvalBytecode(ctx, capsid__bootstrap, capsid__bootstrap_size, true);
            if (bootstrap_result == 0) {
                bootstrap_result = TJS_EvalBytecode(ctx, capsid__binding_bridge,
                                                    capsid__binding_bridge_size, true);
            }
            {
                JSAtom hook_atom = JS_NewAtom(ctx, "capsidInstallBindingBridge");
                JS_DeleteProperty(ctx, core, hook_atom, 0);
                JS_FreeAtom(ctx, hook_atom);
            }
            if (bootstrap_result != 0 || capsid_tjs_harden_binding_core(runtime) != 0) {
                // Drop host-owned references before txiki tears down the failed runtime.
                free_binding_js_bridge(ctx, &self->pending_binding_bridge_);
                JS_FreeValue(ctx, self->pending_binding_clear_user_timing_scope_);
                self->pending_binding_clear_user_timing_scope_ = JS_UNDEFINED;
                return -1;
            }
            return 0;
        }
        const bool has_bindings = !self->bindings_.empty();
        if (capsid_tjs_set_cookie_jar_path(runtime, "") != 0 ||
            capsid_tjs_set_egress_policy(runtime, egress_check, self) != 0 ||
            capsid_tjs_set_wasm_policy(runtime, wasm_compile_check<false>, user_wasm_deadline,
                                       self) != 0 ||
            (!self->tls_ca_pem_blob_.empty() &&
             capsid_tjs_set_ca_bundle_pem(runtime, self->config_.tls_ca_bundle_path.c_str(),
                                          self->tls_ca_pem_blob_.data(),
                                          self->tls_ca_pem_blob_.size()) != 0) ||
            !self->define_native(ctx, core, "capsidLog", js_log, 2) ||
            !self->define_native(ctx, core, "capsidRequestCredit", js_request_credit, 2) ||
            !self->define_native(ctx, core, "capsidResponseHead", js_response_head, 4) ||
            !self->define_native(ctx, core, "capsidResponseWrite", js_response_write, 2) ||
            !self->define_native(ctx, core, "capsidResponseEnd", js_response_end, 1) ||
            !self->define_native(ctx, core, "capsidResponseError", js_response_error, 2) ||
            !self->define_native(ctx, core, "capsidResponseFinal", js_response_final, 5) ||
            !self->define_native(ctx, core, "capsidResponseFixed", js_response_fixed, 5) ||
            !self->define_native(ctx, core, "capsidCompleteResponseFast", js_complete_response_fast,
                                 3) ||
            !self->define_native(ctx, core, "capsidAttachJsRequestState",
                                 js_attach_js_request_state, 1) ||
            !self->define_native(ctx, core, "capsidRequestSettled", js_request_settled, 1) ||
            !self->define_native(ctx, core, "capsidPumpStreamResponse", js_pump_stream_response,
                                 4) ||
            !self->install_channel_natives(ctx, core, false) ||
            !self->define_native(ctx, core, "capsidFetchRequestBodyLimit",
                                 js_fetch_request_body_limit, 0) ||
            !self->define_native(ctx, core, "capsidFetchResponseBodyLimit",
                                 js_fetch_response_body_limit, 0) ||
            !self->define_native(ctx, core, "capsidFixedResponseBodyLimit",
                                 js_fixed_response_body_limit, 0) ||
            !self->define_native(ctx, core, "capsidCurrentRequestId", js_current_request_id, 0) ||
            !self->define_native(ctx, core, "capsidCurrentTimingScope", js_current_timing_scope,
                                 1) ||
            !self->define_native(ctx, core, "capsidWasmDynamicCompileAllowed",
                                 js_wasm_dynamic_compile_allowed, 0) ||
            !self->define_native(ctx, core, "capsidInTopLevelEval", js_in_top_level_eval, 0) ||
            !capsid::install_encoding_tables(ctx, core) ||
            !capsid::install_fetch_helpers(ctx, core) ||
            !self->define_native(ctx, core, "capsidInstallBridge", js_install_bridge, 9) ||
            (self->diag_enabled_ &&
             !self->define_native(ctx, core, "capsidRegisterBindingInitStats",
                                  js_register_binding_init_stats, 1)) ||
            (has_bindings && (!self->define_native(ctx, core, "capsidInstallBindingBridge",
                                                   js_install_binding_bridge, 1) ||
                              JS_DefinePropertyValueStr(ctx, core, "capsidEnableStreamFencing",
                                                        JS_TRUE, JS_PROP_CONFIGURABLE) < 0))) {
            if (!JS_HasException(ctx)) {
                JS_ThrowInternalError(ctx, "failed to install Capsid native bridge");
            }
            return -1;
        }
        int user_bootstrap_result =
            TJS_EvalBytecode(ctx, capsid__bootstrap, capsid__bootstrap_size, true);
        if (user_bootstrap_result == 0 && has_bindings) {
            user_bootstrap_result =
                TJS_EvalBytecode(ctx, capsid__binding_bridge, capsid__binding_bridge_size, true);
        }
        if (self->diag_enabled_) {
            JSAtom stats_atom = JS_NewAtom(ctx, "capsidRegisterBindingInitStats");
            JS_DeleteProperty(ctx, core, stats_atom, 0);
            JS_FreeAtom(ctx, stats_atom);
        }
        if (has_bindings) {
            JSAtom hook_atom = JS_NewAtom(ctx, "capsidInstallBindingBridge");
            JS_DeleteProperty(ctx, core, hook_atom, 0);
            JS_FreeAtom(ctx, hook_atom);
            JSAtom fence_atom = JS_NewAtom(ctx, "capsidEnableStreamFencing");
            JS_DeleteProperty(ctx, core, fence_atom, 0);
            JS_FreeAtom(ctx, fence_atom);
        }
        return user_bootstrap_result;
    }

    static JSValue js_current_request_id(JSContext* ctx, JSValueConst, int, JSValueConst*) {
        const uint64_t id = g_worker != NULL ? g_worker->active_request_id() : 0;
        return JS_NewInt64(ctx, static_cast<int64_t>(id));
    }

    static JSValue js_current_timing_scope(JSContext* ctx, JSValueConst, int argc,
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
            return JS_NewFloat64(ctx,
                                 static_cast<double>(self->current_binding_call_scope_->call_id));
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

    static JSValue js_wasm_dynamic_compile_allowed(JSContext* ctx, JSValueConst, int,
                                                   JSValueConst*) {
        const WorkerRuntime* self = g_worker;
        if (self != NULL) {
            return JS_NewBool(ctx, self->config_.capability_policy.engine_operation_allowed(
                                       ctx == self->ctx_ ? "wasm" : "binding-wasm"));
        }
        return JS_TRUE;
    }

    static JSValue js_in_top_level_eval(JSContext* ctx, JSValueConst, int, JSValueConst*) {
        const WorkerRuntime* self = g_worker;
        return JS_NewBool(ctx, self != NULL && ctx == self->ctx_ && self->in_user_top_level_eval_);
    }

    static JSValue js_register_binding_init_stats(JSContext* ctx, JSValueConst, int argc,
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
    static void set_egress_deny_reason(char* reason, size_t reason_size,
                                       const std::string& resource,
                                       capsid::EgressDenyReason deny_reason) {
        if (!reason || reason_size == 0) {
            return;
        }
        switch (deny_reason) {
        case capsid::EgressDenyReason::kProtected:
            snprintf(reason, reason_size,
                     "Network request denied by egress policy: address "
                     "'%s' is in a protected range and not explicitly "
                     "authorized",
                     resource.c_str());
            break;
        case capsid::EgressDenyReason::kExplicitDeny:
            snprintf(reason, reason_size,
                     "Network request denied by egress policy: denied by "
                     "an explicit egress rule");
            break;
        case capsid::EgressDenyReason::kNoMatch:
        case capsid::EgressDenyReason::kNone:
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
    static int binding_egress_check(void* opaque, const char* host, uint16_t port,
                                    const struct sockaddr* address, socklen_t address_len,
                                    char* reason, size_t reason_size) {
        WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
        if (reason && reason_size != 0) {
            reason[0] = '\0';
        }
        if (!self || !self->binding_io_allowed() || (!host && !address)) {
            return 0;
        }
        const capsid::BindingPolicy* policy =
            self->binding_policies_.policy(self->current_binding_id_);
        const bool dns_request = host != NULL && port == 0 && address == NULL;
        if (policy == NULL || !policy->has_net_policy) {
            if (reason && reason_size != 0) {
                const std::string text = dns_request
                                             ? "CAPSID_DNS_EGRESS_DENIED: " + std::string(host)
                                             : "egress denied: no binding net policy";
                std::snprintf(reason, reason_size, "%s", text.c_str());
            }
            return 0;
        }
        if (dns_request) {
            const std::string host_text(host);
            const capsid::EgressDecision dns = policy->egress.decide_host_any_port(host_text);
            if (!dns.allowed) {
                if (reason && reason_size != 0) {
                    const std::string text = "CAPSID_DNS_EGRESS_DENIED: " + host_text;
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
            const capsid::EgressDecision host_decision =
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
            const capsid::EgressDecision address_decision =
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
    static bool binding_path_allowed(const std::string& path) {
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
    static int binding_fs_check(void* opaque, const char* path, int access_kind, char* reason,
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
        const capsid::BindingPolicy* policy =
            self->binding_policies_.policy(self->current_binding_id_);
        const bool is_watch = access_kind == 2;
        const bool watch_profile =
            policy != NULL && std::find(policy->profiles.begin(), policy->profiles.end(),
                                        "filesystem-watch") != policy->profiles.end();
        if (policy == NULL || (is_watch && !watch_profile)) {
            if (reason && reason_size != 0) {
                const std::string text = is_watch && policy != NULL
                                             ? "CAPSID_FSWATCH_PROFILE_DENIED"
                                             : "fs denied: no binding policy";
                std::snprintf(reason, reason_size, "%s", text.c_str());
            }
            return 0;
        }
        const capsid::PermissionDecision decision = policy->capability.evaluate(
            access_kind == 1 ? CAPSID_PERMISSION_WRITE : CAPSID_PERMISSION_READ, path);
        if (decision.state != CAPSID_PERMISSION_STATE_GRANTED || !binding_path_allowed(path)) {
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
    static int binding_stdio_check(void* opaque, const char* stream, char* reason,
                                   size_t reason_size) {
        WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
        if (reason && reason_size != 0) {
            reason[0] = '\0';
        }
        if (!self || !self->binding_io_allowed() || !stream) {
            return 0;
        }
        const capsid::BindingPolicy* policy =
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

    static uint64_t user_wasm_deadline(void* opaque) {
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

    template <bool Binding> static int wasm_compile_check(void* opaque) {
        const WorkerRuntime* self = static_cast<const WorkerRuntime*>(opaque);
#if defined(__APPLE__)
        if (self != NULL && self->config_.process_memory_limit != 0) {
            self->enforce_darwin_memory_limit();
        }
#endif
        if (self != NULL && !self->config_.capability_policy.engine_operation_allowed(
                                Binding ? "binding-wasm" : "wasm")) {
            return -1;
        }
        return 0;
    }

    bool user_io_allowed() const {
        const auto* token = current_token_;
        return !poisoned_ && (!token || (!token->terminal && !token->hard_terminated &&
                                         !token->http_failed_hard && token->registered));
    }

    static int egress_check(void* opaque, const char* host, uint16_t port,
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
        capsid::EgressDecision decision;
        if (self->config_.capability_policy.enabled()) {
            decision = self->config_.capability_policy.net_policy().decide_host(host_text, port);
        } else {
            decision = self->config_.egress_policy.decide_host(host_text, port);
        }
        if (!decision.allowed) {
            self->emit_audit(CAPSID_AUDIT_STAGE_OPERATION, CAPSID_AUDIT_DENY,
                             self->active_request_id(), decision.rule_id, std::string(), "net",
                             "host", resource);
            set_egress_deny_reason(reason, reason_size, resource, decision.deny_reason);
            return 0;
        }
        if (self->config_.capability_policy.enabled() && self->config_.legacy_egress_configured) {
            const capsid::EgressDecision legacy =
                self->config_.egress_policy.decide_host(host_text, port);
            if (!legacy.allowed) {
                self->emit_audit(CAPSID_AUDIT_STAGE_OPERATION, CAPSID_AUDIT_DENY,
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
                decision = self->config_.capability_policy.net_policy()
                               .decide_resolved_address_authoritative(address, address_len, port);
            } else {
                decision = self->config_.egress_policy.decide_resolved_address_authoritative(
                    address, address_len, port);
            }
            if (!decision.allowed) {
                self->emit_audit(CAPSID_AUDIT_STAGE_OPERATION, CAPSID_AUDIT_DENY,
                                 self->active_request_id(), decision.rule_id, std::string(), "net",
                                 "address", resource);
                set_egress_deny_reason(reason, reason_size, resource, decision.deny_reason);
                return 0;
            }
            if (self->config_.capability_policy.enabled() &&
                self->config_.legacy_egress_configured) {
                const capsid::EgressDecision legacy =
                    self->config_.egress_policy.decide_resolved_address_authoritative(
                        address, address_len, port);
                if (!legacy.allowed) {
                    self->emit_audit(CAPSID_AUDIT_STAGE_OPERATION, CAPSID_AUDIT_DENY,
                                     self->active_request_id(), legacy.rule_id, std::string(),
                                     "net", "address", resource);
                    set_egress_deny_reason(reason, reason_size, resource, legacy.deny_reason);
                    return 0;
                }
            }
        } else {
            self->emit_audit(CAPSID_AUDIT_STAGE_OPERATION, CAPSID_AUDIT_ALLOW,
                             self->active_request_id(), decision.rule_id, std::string(), "net",
                             "host", resource);
        }
        return 1;
    }

    // §5.1: natives must be defined with the context that owns `core` —
    // the User ctx for the User bootstrap, the Binding ctx for the Binding
    // bootstrap. Cross-runtime JSValue mutation corrupts the shape hash.
    bool define_native(JSContext* ctx, JSValue core, const char* name, JSCFunction* function,
                       int length) {
        const int result = JS_DefinePropertyValueStr(
            ctx, core, name, JS_NewCFunction(ctx, function, name, length), JS_PROP_C_W_E);
        return result > 0;
    }

    static JSValue js_log(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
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
        capsid::protocol::Frame frame;
        frame.type = capsid::protocol::kLog;
        frame.flags = 0;
        frame.request_id = token ? token->request_id : 0;
        append_string16(&frame.payload, reinterpret_cast<const uint8_t*>(level.data()),
                        level.size());
        frame.payload.insert(frame.payload.end(), message.begin(), message.end());
        g_worker->queue_output(frame);
        return JS_UNDEFINED;
    }

    static JSValue js_fetch_request_body_limit(JSContext* ctx, JSValueConst, int, JSValueConst*) {
        return JS_NewInt64(ctx, static_cast<int64_t>(
                                    g_worker ? g_worker->config_.max_fetch_request_body_bytes : 0));
    }

    static JSValue js_fetch_response_body_limit(JSContext* ctx, JSValueConst, int, JSValueConst*) {
        return JS_NewInt64(
            ctx,
            static_cast<int64_t>(g_worker ? g_worker->config_.max_fetch_response_body_bytes : 0));
    }

    static JSValue js_fixed_response_body_limit(JSContext* ctx, JSValueConst, int, JSValueConst*) {
        return JS_NewInt64(ctx, static_cast<int64_t>(capsid::protocol::kMaxFixedBodySize));
    }

    // §6.4: the only lifecycle entry a terminal token may still call. The
    // bootstrap calls it after requests.delete(id) and the final cleanup;
    // native validates the token and marks it terminal. The post-drain
    // reclaim then drops the token (or poisons the worker) by refcount.
    static JSValue js_request_settled(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        uint64_t id = 0;
        if (!g_worker || argc < 1 || JS_ToBigUint64(ctx, &id, argv[0]) || id == 0) {
            return JS_ThrowInternalError(ctx, "invalid settled request id");
        }
        if (g_worker->settle_request(id)) {
            return JS_UNDEFINED;
        }
        return JS_ThrowInternalError(ctx, "cannot settle unknown request");
    }

    struct StreamPumpState {
        uint64_t request_id = 0;
        JSValue id_val = JS_UNDEFINED;
        JSValue state_obj = JS_UNDEFINED;
        JSValue reader = JS_UNDEFINED;
        JSValue read_fn = JS_UNDEFINED;
        JSValue on_chunk = JS_UNDEFINED;
        JSValue on_drain = JS_UNDEFINED;
        JSValue on_error = JS_UNDEFINED;
        bool finished = false;
    };

    static void stream_pump_gc_mark(JSRuntime* rt, JSValue val, JS_MarkFunc* mark_func) {
        const JSClassID id = JS_GetClassID(val);
        StreamPumpState* pump = static_cast<StreamPumpState*>(JS_GetOpaque(val, id));
        if (!pump) {
            return;
        }
        JS_MarkValue(rt, pump->id_val, mark_func);
        JS_MarkValue(rt, pump->state_obj, mark_func);
        JS_MarkValue(rt, pump->reader, mark_func);
        JS_MarkValue(rt, pump->read_fn, mark_func);
        JS_MarkValue(rt, pump->on_chunk, mark_func);
        JS_MarkValue(rt, pump->on_drain, mark_func);
        JS_MarkValue(rt, pump->on_error, mark_func);
    }

    static void stream_pump_finalizer(JSRuntime* rt, JSValue val) {
        const JSClassID id = JS_GetClassID(val);
        StreamPumpState* pump = static_cast<StreamPumpState*>(JS_GetOpaque(val, id));
        if (!pump) {
            return;
        }
        JS_FreeValueRT(rt, pump->id_val);
        JS_FreeValueRT(rt, pump->state_obj);
        JS_FreeValueRT(rt, pump->reader);
        JS_FreeValueRT(rt, pump->read_fn);
        JS_FreeValueRT(rt, pump->on_chunk);
        JS_FreeValueRT(rt, pump->on_drain);
        JS_FreeValueRT(rt, pump->on_error);
        delete pump;
        JS_SetOpaque(val, nullptr);
    }

    static void release_stream_pump_fields(JSContext* ctx, StreamPumpState* pump) {
        if (!pump) {
            return;
        }
        pump->finished = true;
        JS_FreeValue(ctx, pump->id_val);
        JS_FreeValue(ctx, pump->state_obj);
        JS_FreeValue(ctx, pump->reader);
        JS_FreeValue(ctx, pump->read_fn);
        JS_FreeValue(ctx, pump->on_chunk);
        JS_FreeValue(ctx, pump->on_drain);
        JS_FreeValue(ctx, pump->on_error);
        pump->id_val = JS_UNDEFINED;
        pump->state_obj = JS_UNDEFINED;
        pump->reader = JS_UNDEFINED;
        pump->read_fn = JS_UNDEFINED;
        pump->on_chunk = JS_UNDEFINED;
        pump->on_drain = JS_UNDEFINED;
        pump->on_error = JS_UNDEFINED;
    }

    bool ensure_stream_pump_class(JSContext* ctx) {
        if (stream_pump_class_id_ != 0) {
            return true;
        }
        JSRuntime* rt = JS_GetRuntime(ctx);
        JS_NewClassID(rt, &stream_pump_class_id_);
        JSClassDef def;
        std::memset(&def, 0, sizeof(def));
        def.class_name = "CapsidStreamPump";
        def.finalizer = stream_pump_finalizer;
        def.gc_mark = stream_pump_gc_mark;
        return JS_NewClass(rt, stream_pump_class_id_, &def) >= 0;
    }

    // Returns 1 if `val` can be synchronously unwrapped as an untampered
    // fulfilled intrinsic Promise (matching the original JS classifier), 0 if
    // it must be awaited through intrinsic_promise_then_, or -1 if reading a
    // Promise.prototype.then accessor or Proxy trap threw a JS exception.
    static int classify_fulfilled_read_promise(JSContext* ctx, JSValueConst val) {
        if (!g_worker || !JS_IsObject(val) || JS_IsFunction(ctx, val) ||
            !JS_IsObject(g_worker->intrinsic_promise_proto_) ||
            !JS_IsFunction(ctx, g_worker->intrinsic_promise_then_)) {
            return 0;
        }
        JSPropertyDescriptor then_desc;
        const int own_then = JS_GetOwnProperty(ctx, &then_desc, g_worker->intrinsic_promise_proto_,
                                               g_worker->atom_then_);
        if (own_then < 0) {
            return -1;
        }
        bool proto_then_ok = false;
        if (own_then == 1 && (then_desc.flags & JS_PROP_GETSET) == 0) {
            proto_then_ok = JS_IsObject(then_desc.value) &&
                            JS_VALUE_GET_PTR(then_desc.value) ==
                                JS_VALUE_GET_PTR(g_worker->intrinsic_promise_then_);
            JS_FreeValue(ctx, then_desc.value);
            JS_FreeValue(ctx, then_desc.getter);
            JS_FreeValue(ctx, then_desc.setter);
            if (!proto_then_ok) {
                return 0;
            }
            if (!JS_IsProxy(val) && JS_PromiseState(ctx, val) != JS_PROMISE_FULFILLED) {
                return 0;
            }
        } else {
            if (own_then == 1) {
                JS_FreeValue(ctx, then_desc.value);
                JS_FreeValue(ctx, then_desc.getter);
                JS_FreeValue(ctx, then_desc.setter);
            }
            JSValue cur_then =
                JS_GetProperty(ctx, g_worker->intrinsic_promise_proto_, g_worker->atom_then_);
            if (JS_IsException(cur_then)) {
                return -1;
            }
            proto_then_ok =
                JS_IsObject(cur_then) &&
                JS_VALUE_GET_PTR(cur_then) == JS_VALUE_GET_PTR(g_worker->intrinsic_promise_then_);
            JS_FreeValue(ctx, cur_then);
            if (!proto_then_ok) {
                return 0;
            }
        }
        JSValue proto = JS_GetPrototype(ctx, val);
        if (JS_IsException(proto)) {
            return -1;
        }
        const bool proto_ok =
            JS_IsObject(proto) &&
            JS_VALUE_GET_PTR(proto) == JS_VALUE_GET_PTR(g_worker->intrinsic_promise_proto_);
        JS_FreeValue(ctx, proto);
        if (!proto_ok) {
            return 0;
        }
        const int has_own_then = JS_GetOwnProperty(ctx, NULL, val, g_worker->atom_then_);
        if (has_own_then < 0) {
            return -1;
        }
        if (has_own_then != 0) {
            return 0;
        }
        return JS_PromiseState(ctx, val) == JS_PROMISE_FULFILLED ? 1 : 0;
    }

    // Returns 1 if the stream can use the cached native getReader/read fast
    // path (matching bootstrap.js pumpStreamResponse), 0 if it must fall back
    // to dynamic JS property lookups, or -1 if a getter or Proxy trap threw a
    // JS exception.
    static int can_use_native_stream_reader(JSContext* ctx, JSValueConst body) {
        if (!g_worker || !JS_IsFunction(ctx, g_worker->native_stream_get_reader_) ||
            !JS_IsFunction(ctx, g_worker->native_stream_read_) ||
            !JS_IsObject(g_worker->readable_stream_proto_) ||
            !JS_IsObject(g_worker->default_reader_proto_)) {
            return 0;
        }
        if (g_worker->fetch_channel_stream_flag_ != nullptr &&
            g_worker->fetch_channel_stream_flag_[0] != 0 &&
            JS_IsFunction(ctx, g_worker->is_fetch_channel_stream_)) {
            JSValue arg = body;
            JSValue is_fc = JS_Call(ctx, g_worker->is_fetch_channel_stream_, JS_UNDEFINED, 1, &arg);
            if (JS_IsException(is_fc)) {
                return -1;
            }
            const bool fetch_channel = JS_ToBool(ctx, is_fc) > 0;
            JS_FreeValue(ctx, is_fc);
            if (fetch_channel) {
                return 0;
            }
        }
        JSValue proto = JS_GetPrototype(ctx, body);
        if (JS_IsException(proto)) {
            return -1;
        }
        const bool proto_ok =
            JS_IsObject(proto) &&
            JS_VALUE_GET_PTR(proto) == JS_VALUE_GET_PTR(g_worker->readable_stream_proto_);
        JS_FreeValue(ctx, proto);
        if (!proto_ok) {
            return 0;
        }
        const int has_own_get_reader =
            JS_GetOwnProperty(ctx, NULL, body, g_worker->atom_get_reader_);
        if (has_own_get_reader < 0) {
            return -1;
        }
        if (has_own_get_reader != 0) {
            return 0;
        }
        JSPropertyDescriptor desc;
        const int own_gr = JS_GetOwnProperty(ctx, &desc, g_worker->readable_stream_proto_,
                                             g_worker->atom_get_reader_);
        if (own_gr < 0) {
            return -1;
        }
        bool gr_ok = false;
        if (own_gr == 1 && (desc.flags & JS_PROP_GETSET) == 0) {
            gr_ok = JS_IsObject(desc.value) &&
                    JS_VALUE_GET_PTR(desc.value) ==
                        JS_VALUE_GET_PTR(g_worker->wrapped_stream_get_reader_);
            JS_FreeValue(ctx, desc.value);
            JS_FreeValue(ctx, desc.getter);
            JS_FreeValue(ctx, desc.setter);
        } else {
            if (own_gr == 1) {
                JS_FreeValue(ctx, desc.value);
                JS_FreeValue(ctx, desc.getter);
                JS_FreeValue(ctx, desc.setter);
            }
            JSValue cur_gr =
                JS_GetProperty(ctx, g_worker->readable_stream_proto_, g_worker->atom_get_reader_);
            if (JS_IsException(cur_gr)) {
                return -1;
            }
            gr_ok =
                JS_IsObject(cur_gr) &&
                JS_VALUE_GET_PTR(cur_gr) == JS_VALUE_GET_PTR(g_worker->wrapped_stream_get_reader_);
            JS_FreeValue(ctx, cur_gr);
        }
        if (!gr_ok) {
            return 0;
        }
        const int own_rd =
            JS_GetOwnProperty(ctx, &desc, g_worker->default_reader_proto_, g_worker->atom_read_);
        if (own_rd < 0) {
            return -1;
        }
        bool rd_ok = false;
        if (own_rd == 1 && (desc.flags & JS_PROP_GETSET) == 0) {
            rd_ok = JS_IsObject(desc.value) && JS_VALUE_GET_PTR(desc.value) ==
                                                   JS_VALUE_GET_PTR(g_worker->wrapped_reader_read_);
            JS_FreeValue(ctx, desc.value);
            JS_FreeValue(ctx, desc.getter);
            JS_FreeValue(ctx, desc.setter);
        } else {
            if (own_rd == 1) {
                JS_FreeValue(ctx, desc.value);
                JS_FreeValue(ctx, desc.getter);
                JS_FreeValue(ctx, desc.setter);
            }
            JSValue cur_rd =
                JS_GetProperty(ctx, g_worker->default_reader_proto_, g_worker->atom_read_);
            if (JS_IsException(cur_rd)) {
                return -1;
            }
            rd_ok = JS_IsObject(cur_rd) &&
                    JS_VALUE_GET_PTR(cur_rd) == JS_VALUE_GET_PTR(g_worker->wrapped_reader_read_);
            JS_FreeValue(ctx, cur_rd);
        }
        return rd_ok ? 1 : 0;
    }

    static bool stream_pump_is_cancelled(JSContext* ctx, uint64_t id, JSValueConst state_obj) {
        if (!JS_IsObject(state_obj)) {
            ResponseMap::iterator it = g_worker->responses_.find(id);
            return it == g_worker->responses_.end() || it->second.cancelled;
        }
        JSValue cancelled_val = JS_GetProperty(ctx, state_obj, g_worker->atom_cancelled_);
        if (JS_IsException(cancelled_val)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
            return true;
        }
        const bool cancelled = JS_ToBool(ctx, cancelled_val) > 0;
        JS_FreeValue(ctx, cancelled_val);
        return cancelled;
    }

    static void stream_pump_clear_reader(JSContext* ctx, JSValueConst state_obj,
                                         JSValueConst reader) {
        if (!JS_IsObject(state_obj)) {
            return;
        }
        JSValue cur = JS_GetProperty(ctx, state_obj, g_worker->atom_response_reader_);
        if (JS_IsException(cur)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
            return;
        }
        const bool same = JS_IsObject(cur) && JS_IsObject(reader) &&
                          JS_VALUE_GET_PTR(cur) == JS_VALUE_GET_PTR(reader);
        JS_FreeValue(ctx, cur);
        if (same) {
            if (JS_SetProperty(ctx, state_obj, g_worker->atom_response_reader_, JS_NULL) < 0) {
                JS_FreeValue(ctx, JS_GetException(ctx));
            }
        }
    }

    static void stream_pump_fail(JSContext* ctx, uint64_t id, JSValueConst id_val,
                                 JSValueConst state_obj, JSValueConst reader, JSValue err_owned,
                                 StreamPumpState* pump) {
        stream_pump_clear_reader(ctx, state_obj, reader);
        const bool already_cancelled = stream_pump_is_cancelled(ctx, id, state_obj);
        JSValue id_copy = JS_DupValue(ctx, id_val);
        if (pump) {
            release_stream_pump_fields(ctx, pump);
        }
        if (!already_cancelled) {
            call_fail_fast_request(ctx, id_copy, err_owned);
        } else {
            JS_FreeValue(ctx, err_owned);
        }
        JS_FreeValue(ctx, id_copy);
    }

    static void stream_pump_finish(JSContext* ctx, uint64_t id, JSValueConst id_val,
                                   JSValueConst state_obj, JSValueConst reader,
                                   StreamPumpState* pump) {
        stream_pump_clear_reader(ctx, state_obj, reader);
        const bool cancelled = stream_pump_is_cancelled(ctx, id, state_obj);
        bool need_js_settle = JS_IsObject(state_obj);
        JSValue id_copy = JS_DupValue(ctx, id_val);
        if (!cancelled) {
            if (!g_worker->require_active_request(ctx, id, true, false, "js_response_end")) {
                JSValue err = JS_GetException(ctx);
                if (pump) {
                    release_stream_pump_fields(ctx, pump);
                }
                call_fail_fast_request(ctx, id_copy, err);
                JS_FreeValue(ctx, id_copy);
                return;
            }
            ResponseMap::iterator resp_it = g_worker->responses_.find(id);
            if (resp_it != g_worker->responses_.end()) {
                need_js_settle = need_js_settle || resp_it->second.has_js_state;
                TerminalPending terminal;
                terminal.kind = TerminalPending::Kind::kResponseEnd;
                terminal.error_flags = 0;
                g_worker->queue_terminal_or_defer(id, terminal);
                if (!g_worker->settle_request(id)) {
                    (void)JS_ThrowInternalError(ctx, "cannot settle unknown request");
                    JSValue err = JS_GetException(ctx);
                    if (pump) {
                        release_stream_pump_fields(ctx, pump);
                    }
                    call_fail_fast_request(ctx, id_copy, err);
                    JS_FreeValue(ctx, id_copy);
                    return;
                }
            }
        }
        if (pump) {
            release_stream_pump_fields(ctx, pump);
        }
        if (need_js_settle) {
            invoke_bridge_void(ctx, g_worker->settle_js_request_, 1, &id_copy);
        }
        JS_FreeValue(ctx, id_copy);
    }

    static JSValue js_stream_pump_on_chunk(JSContext* ctx, JSValueConst, int argc,
                                           JSValueConst* argv, int, JSValue* func_data) {
        if (!g_worker || g_worker->shutting_down_ || g_worker->stream_pump_class_id_ == 0) {
            return JS_UNDEFINED;
        }
        JSValue pump_obj = JS_DupValue(ctx, func_data[0]);
        StreamPumpState* pump =
            static_cast<StreamPumpState*>(JS_GetOpaque(pump_obj, g_worker->stream_pump_class_id_));
        if (!pump || pump->finished) {
            JS_FreeValue(ctx, pump_obj);
            return JS_UNDEFINED;
        }
        JSValueConst result = argc > 0 ? argv[0] : JS_UNDEFINED;
        if (stream_pump_handle_result(ctx, pump->request_id, pump->id_val, &pump->state_obj,
                                      pump->reader, pump->read_fn, result, &pump_obj, &pump)) {
            stream_pump_drain(ctx, pump->request_id, pump->id_val, &pump->state_obj, pump->reader,
                              pump->read_fn, &pump_obj, &pump);
        }
        JS_FreeValue(ctx, pump_obj);
        return JS_UNDEFINED;
    }

    static JSValue js_stream_pump_on_drain(JSContext* ctx, JSValueConst, int, JSValueConst*, int,
                                           JSValue* func_data) {
        if (!g_worker || g_worker->shutting_down_ || g_worker->stream_pump_class_id_ == 0) {
            return JS_UNDEFINED;
        }
        JSValue pump_obj = JS_DupValue(ctx, func_data[0]);
        StreamPumpState* pump =
            static_cast<StreamPumpState*>(JS_GetOpaque(pump_obj, g_worker->stream_pump_class_id_));
        if (!pump || pump->finished) {
            JS_FreeValue(ctx, pump_obj);
            return JS_UNDEFINED;
        }
        stream_pump_drain(ctx, pump->request_id, pump->id_val, &pump->state_obj, pump->reader,
                          pump->read_fn, &pump_obj, &pump);
        JS_FreeValue(ctx, pump_obj);
        return JS_UNDEFINED;
    }

    static JSValue js_stream_pump_on_error(JSContext* ctx, JSValueConst, int argc,
                                           JSValueConst* argv, int, JSValue* func_data) {
        if (!g_worker || g_worker->shutting_down_ || g_worker->stream_pump_class_id_ == 0) {
            return JS_UNDEFINED;
        }
        JSValue pump_obj = JS_DupValue(ctx, func_data[0]);
        StreamPumpState* pump =
            static_cast<StreamPumpState*>(JS_GetOpaque(pump_obj, g_worker->stream_pump_class_id_));
        if (!pump || pump->finished) {
            JS_FreeValue(ctx, pump_obj);
            return JS_UNDEFINED;
        }
        JSValue err = argc > 0 ? JS_DupValue(ctx, argv[0]) : JS_UNDEFINED;
        stream_pump_fail(ctx, pump->request_id, pump->id_val, pump->state_obj, pump->reader, err,
                         pump);
        JS_FreeValue(ctx, pump_obj);
        return JS_UNDEFINED;
    }

    static bool stream_pump_ensure_handle(JSContext* ctx, uint64_t id, JSValueConst id_val,
                                          JSValue* state_obj_inout, JSValueConst reader,
                                          JSValueConst read_fn, JSValue* pump_obj_inout,
                                          StreamPumpState** pump_inout) {
        if (*pump_inout != nullptr) {
            return true;
        }
        if (JS_IsUndefined(*state_obj_inout)) {
            if (!JS_IsFunction(ctx, g_worker->attach_stream_reader_)) {
                JS_ThrowInternalError(ctx, "stream reader bridge unavailable");
                return false;
            }
            JSValue args[2] = {id_val, reader};
            JSValue attached = JS_Call(ctx, g_worker->attach_stream_reader_, JS_UNDEFINED, 2, args);
            if (JS_IsException(attached)) {
                return false;
            }
            *state_obj_inout = attached;
        } else if (JS_IsObject(*state_obj_inout)) {
            if (JS_SetProperty(ctx, *state_obj_inout, g_worker->atom_response_reader_,
                               JS_DupValue(ctx, reader)) < 0) {
                return false;
            }
        }
        if (!g_worker->ensure_stream_pump_class(ctx)) {
            return false;
        }
        JSValue obj = JS_NewObjectClass(ctx, g_worker->stream_pump_class_id_);
        if (JS_IsException(obj)) {
            return false;
        }
        StreamPumpState* pump = new StreamPumpState();
        pump->request_id = id;
        pump->id_val = JS_DupValue(ctx, id_val);
        pump->state_obj = JS_DupValue(ctx, *state_obj_inout);
        pump->reader = JS_DupValue(ctx, reader);
        pump->read_fn = JS_DupValue(ctx, read_fn);
        JS_SetOpaque(obj, pump);

        JSValue data = obj;
        pump->on_chunk = JS_NewCFunctionData(ctx, js_stream_pump_on_chunk, 1, 0, 1, &data);
        pump->on_drain = JS_NewCFunctionData(ctx, js_stream_pump_on_drain, 0, 0, 1, &data);
        pump->on_error = JS_NewCFunctionData(ctx, js_stream_pump_on_error, 1, 0, 1, &data);
        if (JS_IsException(pump->on_chunk) || JS_IsException(pump->on_drain) ||
            JS_IsException(pump->on_error)) {
            release_stream_pump_fields(ctx, pump);
            JS_FreeValue(ctx, obj);
            return false;
        }
        *pump_obj_inout = obj;
        *pump_inout = pump;
        return true;
    }

    static bool stream_pump_handle_result(JSContext* ctx, uint64_t id, JSValueConst id_val,
                                          JSValue* state_obj_inout, JSValueConst reader,
                                          JSValueConst read_fn, JSValueConst result_val,
                                          JSValue* pump_obj_inout, StreamPumpState** pump_inout) {
        JSValue done_val = JS_GetProperty(ctx, result_val, g_worker->atom_done_);
        if (JS_IsException(done_val)) {
            stream_pump_fail(ctx, id, id_val, *state_obj_inout, reader, JS_GetException(ctx),
                             *pump_inout);
            return false;
        }
        const int done_flag = JS_ToBool(ctx, done_val);
        JS_FreeValue(ctx, done_val);
        if (done_flag < 0) {
            stream_pump_fail(ctx, id, id_val, *state_obj_inout, reader, JS_GetException(ctx),
                             *pump_inout);
            return false;
        }
        if (done_flag != 0 || stream_pump_is_cancelled(ctx, id, *state_obj_inout)) {
            stream_pump_finish(ctx, id, id_val, *state_obj_inout, reader, *pump_inout);
            return false;
        }
        JSValue chunk_val = JS_GetProperty(ctx, result_val, g_worker->atom_value_);
        if (JS_IsException(chunk_val)) {
            stream_pump_fail(ctx, id, id_val, *state_obj_inout, reader, JS_GetException(ctx),
                             *pump_inout);
            return false;
        }
        if (!g_worker->require_active_request(ctx, id, true, false, "js_response_write")) {
            JS_FreeValue(ctx, chunk_val);
            stream_pump_fail(ctx, id, id_val, *state_obj_inout, reader, JS_GetException(ctx),
                             *pump_inout);
            return false;
        }
        ResponseMap::iterator resp_it = g_worker->responses_.find(id);
        if (resp_it == g_worker->responses_.end()) {
            JS_FreeValue(ctx, chunk_val);
            return true;
        }
        size_t size = 0;
        uint8_t* bytes = JS_GetUint8Array(ctx, &size, chunk_val);
        if (!bytes) {
            JS_FreeValue(ctx, chunk_val);
            stream_pump_fail(ctx, id, id_val, *state_obj_inout, reader, JS_GetException(ctx),
                             *pump_inout);
            return false;
        }
        if (size == 0) {
            JS_FreeValue(ctx, chunk_val);
            return true;
        }
        JSValue pending = finish_response_write(ctx, id, &resp_it->second, bytes, size);
        JS_FreeValue(ctx, chunk_val);
        if (JS_IsException(pending)) {
            stream_pump_fail(ctx, id, id_val, *state_obj_inout, reader, JS_GetException(ctx),
                             *pump_inout);
            return false;
        }
        if (JS_IsUndefined(pending)) {
            return true;
        }
        if (!stream_pump_ensure_handle(ctx, id, id_val, state_obj_inout, reader, read_fn,
                                       pump_obj_inout, pump_inout)) {
            JS_FreeValue(ctx, pending);
            stream_pump_fail(ctx, id, id_val, *state_obj_inout, reader, JS_GetException(ctx),
                             *pump_inout);
            return false;
        }
        JSValue handlers[2] = {(*pump_inout)->on_drain, (*pump_inout)->on_error};
        JSValue derived = JS_Call(ctx, g_worker->intrinsic_promise_then_, pending, 2, handlers);
        JS_FreeValue(ctx, pending);
        if (JS_IsException(derived)) {
            stream_pump_fail(ctx, id, id_val, *state_obj_inout, reader, JS_GetException(ctx),
                             *pump_inout);
            return false;
        }
        JS_FreeValue(ctx, derived);
        return false;
    }

    static void stream_pump_drain(JSContext* ctx, uint64_t id, JSValueConst id_val,
                                  JSValue* state_obj_inout, JSValueConst reader,
                                  JSValueConst read_fn, JSValue* pump_obj_inout,
                                  StreamPumpState** pump_inout) {
        while (true) {
            if (!g_worker || g_worker->shutting_down_) {
                if (*pump_inout) {
                    release_stream_pump_fields(ctx, *pump_inout);
                }
                return;
            }
            if (stream_pump_is_cancelled(ctx, id, *state_obj_inout)) {
                stream_pump_finish(ctx, id, id_val, *state_obj_inout, reader, *pump_inout);
                return;
            }
            JSValue read_promise = JS_UNDEFINED;
            if (JS_IsFunction(ctx, read_fn)) {
                read_promise = JS_Call(ctx, read_fn, reader, 0, NULL);
            } else {
                JSValue dyn_read = JS_GetProperty(ctx, reader, g_worker->atom_read_);
                if (JS_IsException(dyn_read)) {
                    stream_pump_fail(ctx, id, id_val, *state_obj_inout, reader,
                                     JS_GetException(ctx), *pump_inout);
                    return;
                }
                read_promise = JS_Call(ctx, dyn_read, reader, 0, NULL);
                JS_FreeValue(ctx, dyn_read);
            }
            if (JS_IsException(read_promise)) {
                stream_pump_fail(ctx, id, id_val, *state_obj_inout, reader, JS_GetException(ctx),
                                 *pump_inout);
                return;
            }
            const int sync_kind = classify_fulfilled_read_promise(ctx, read_promise);
            if (sync_kind < 0) {
                JS_FreeValue(ctx, read_promise);
                stream_pump_fail(ctx, id, id_val, *state_obj_inout, reader, JS_GetException(ctx),
                                 *pump_inout);
                return;
            }
            if (sync_kind == 1) {
                JSValue sync_result = JS_PromiseResult(ctx, read_promise);
                JS_FreeValue(ctx, read_promise);
                const bool keep_going =
                    stream_pump_handle_result(ctx, id, id_val, state_obj_inout, reader, read_fn,
                                              sync_result, pump_obj_inout, pump_inout);
                JS_FreeValue(ctx, sync_result);
                if (!keep_going) {
                    return;
                }
                continue;
            }
            if (!stream_pump_ensure_handle(ctx, id, id_val, state_obj_inout, reader, read_fn,
                                           pump_obj_inout, pump_inout)) {
                JS_FreeValue(ctx, read_promise);
                stream_pump_fail(ctx, id, id_val, *state_obj_inout, reader, JS_GetException(ctx),
                                 *pump_inout);
                return;
            }
            JSValue handlers[2] = {(*pump_inout)->on_chunk, (*pump_inout)->on_error};
            JSValue derived =
                JS_Call(ctx, g_worker->intrinsic_promise_then_, read_promise, 2, handlers);
            JS_FreeValue(ctx, read_promise);
            if (JS_IsException(derived)) {
                stream_pump_fail(ctx, id, id_val, *state_obj_inout, reader, JS_GetException(ctx),
                                 *pump_inout);
                return;
            }
            JS_FreeValue(ctx, derived);
            return;
        }
    }

    static JSValue js_pump_stream_response(JSContext* ctx, JSValueConst, int argc,
                                           JSValueConst* argv) {
        uint64_t id = 0;
        if (!g_worker || argc < 4 || JS_ToBigUint64(ctx, &id, argv[0]) || id == 0 ||
            !JS_IsObject(argv[1]) || !JS_IsObject(argv[2])) {
            return JS_EXCEPTION;
        }
        JSValue local_state = JS_DupValue(ctx, argv[1]);
        JSValue pump_obj = JS_UNDEFINED;
        StreamPumpState* pump = nullptr;
        stream_pump_drain(ctx, id, argv[0], &local_state, argv[2], argv[3], &pump_obj, &pump);
        if (!JS_IsUndefined(pump_obj)) {
            JS_FreeValue(ctx, pump_obj);
        }
        JS_FreeValue(ctx, local_state);
        return JS_UNDEFINED;
    }

    bool install_channel_natives(JSContext* ctx, JSValue core, bool binding) {
        return JS_DefinePropertyValueStr(ctx, core, "capsidUserRuntime", JS_NewBool(ctx, !binding),
                                         0) >= 0 &&
               define_native(ctx, core, "capsidInstallMicrotaskReporter",
                             js_install_microtask_reporter, 1) &&
               define_native(ctx, core, "capsidChannelLimits", js_channel_limits, 0) &&
               define_native(ctx, core, "capsidChannelContext",
                             binding ? js_bridge_forbidden : js_channel_context, 0) &&
               define_native(ctx, core, "capsidChannelCheckContext",
                             binding ? js_bridge_forbidden : js_channel_check_context, 1) &&
               define_native(ctx, core, "capsidChannelOpen",
                             binding ? js_bridge_forbidden : js_channel_open, 3) &&
               define_native(ctx, core, "capsidFetchUpgradeOpen",
                             binding ? js_bridge_forbidden : js_fetch_upgrade_open, 4) &&
               define_native(ctx, core, "capsidFetchUpgradeAccept",
                             binding ? js_bridge_forbidden : js_fetch_upgrade_accept, 1) &&
               define_native(ctx, core, "capsidFetchBodyConsume",
                             binding ? js_bridge_forbidden : js_fetch_body_consume, 2) &&
               define_native(ctx, core, "capsidFetchReadPending", js_fetch_read_pending, 1) &&
               define_native(ctx, core, "capsidStreamBufferAlias", js_stream_buffer_alias, 1) &&
               define_native(ctx, core, "capsidStreamObservePromise", js_stream_observe_promise,
                             1) &&
               define_native(ctx, core, "capsidChannelCancelDial",
                             binding ? js_bridge_forbidden : js_channel_cancel_dial, 1) &&
               define_native(ctx, core, "capsidChannelAttach",
                             binding ? js_bridge_forbidden : js_channel_attach, 4) &&
               define_native(ctx, core, "capsidChannelActivate",
                             binding ? js_bridge_forbidden : js_channel_activate, 1) &&
               define_native(ctx, core, "capsidChannelCouple",
                             binding ? js_bridge_forbidden : js_channel_couple, 2) &&
               define_native(ctx, core, "capsidChannelLocalClose",
                             binding ? js_bridge_forbidden : js_channel_local_close, 1) &&
               define_native(ctx, core, "capsidChannelEncodeText", js_channel_encode_text, 1) &&
               define_native(ctx, core, "capsidChannelValueKind", js_channel_value_kind, 1) &&
               define_native(ctx, core, "capsidChannelSend",
                             binding ? js_bridge_forbidden : js_channel_send, 3) &&
               define_native(ctx, core, "capsidChannelClose",
                             binding ? js_bridge_forbidden : js_channel_close, 3) &&
               define_native(ctx, core, "capsidChannelEventStarted",
                             binding ? js_bridge_forbidden : js_channel_event_started, 1) &&
               define_native(ctx, core, "capsidChannelQueueTask",
                             binding ? js_bridge_forbidden : js_channel_queue_task, 1) &&
               define_native(ctx, core, "capsidChannelEventSettled",
                             binding ? js_bridge_forbidden : js_channel_event_settled, 1);
    }

    static JSValue js_install_microtask_reporter(JSContext* ctx, JSValueConst, int argc,
                                                 JSValueConst* argv) {
        if (!g_worker || argc < 1 || !JS_IsFunction(ctx, argv[0]))
            return JS_ThrowTypeError(ctx, "invalid microtask error reporter");
        if (g_worker->bootstrapping_binding_runtime_)
            return JS_UNDEFINED;
        JS_FreeValue(ctx, g_worker->microtask_error_reporter_);
        g_worker->microtask_error_reporter_ = JS_DupValue(ctx, argv[0]);
        JS_SetMicrotaskExceptionHook(JS_GetRuntime(ctx), scoped_microtask_exception, g_worker);
        return JS_UNDEFINED;
    }

    static JSValue js_channel_context(JSContext* ctx, JSValueConst, int, JSValueConst*) {
        if (!g_worker || !g_worker->current_token_)
            return JS_NewBigUint64(ctx, 0);
        const RequestToken* token = g_worker->current_token_;
        // This numeric identity does not retain the HTTP token.
        const uint64_t origin = (token->connection_id || token->connection_dial_id)
                                    ? token->origin_generation
                                    : token->generation;
        return JS_NewBigUint64(ctx, origin);
    }

    static JSValue throw_channel_origin_error(JSContext* ctx) {
        static const char message[] =
            "Cannot perform I/O on a WebSocket or native stream outside its owning request: "
            "this resource belongs to a different request or an ended request context. "
            "(resource: WebSocket/Native)";
        JSValue error = JS_NewError(ctx);
        if (JS_IsException(error))
            return JS_EXCEPTION;
        JSValue text = JS_NewString(ctx, message);
        if (JS_IsException(text)) {
            JS_FreeValue(ctx, error);
            return JS_EXCEPTION;
        }
        if (JS_DefinePropertyValueStr(ctx, error, "message", text,
                                      JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0) {
            JS_FreeValue(ctx, error);
            return JS_EXCEPTION;
        }
        return JS_Throw(ctx, error);
    }

    static JSValue js_channel_check_context(JSContext* ctx, JSValueConst, int argc,
                                            JSValueConst* argv) {
        uint64_t origin = 0;
        if (!g_worker || argc < 1 || JS_ToBigUint64(ctx, &origin, argv[0]))
            return JS_EXCEPTION;
        const RequestToken* token =
            g_worker->require_active_request(ctx, 0, false, false, "channel context");
        if (!token)
            return JS_EXCEPTION;
        const uint64_t active_origin = (token->connection_id || token->connection_dial_id)
                                           ? token->origin_generation
                                           : token->generation;
        if (origin != active_origin)
            return throw_channel_origin_error(ctx);
        return JS_UNDEFINED;
    }

    static JSValue js_channel_limits(JSContext* ctx, JSValueConst, int, JSValueConst*) {
        if (!g_worker)
            return JS_ThrowInternalError(ctx, "worker unavailable");
        const auto& limits = g_worker->config_.channel_limits;
        JSValue result = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, result, "message", JS_NewInt64(ctx, limits.max_message_bytes));
        JS_SetPropertyStr(ctx, result, "queue", JS_NewInt64(ctx, limits.per_channel_queue_bytes));
        JS_SetPropertyStr(ctx, result, "send", JS_NewInt64(ctx, limits.send_budget_bytes));
        return result;
    }

    static JSValue js_channel_attach(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        uint64_t request_id = 0;
        if (!g_worker || argc < 4 || JS_ToBigUint64(ctx, &request_id, argv[0]) ||
            !JS_IsFunction(ctx, argv[3]))
            return JS_ThrowTypeError(ctx, "invalid WebSocket transfer");
        RequestToken* token =
            g_worker->require_active_request(ctx, request_id, true, false, "channel attach");
        if (!token)
            return JS_EXCEPTION;
        auto response = g_worker->responses_.find(request_id);
        if (!g_worker->channels_ || response == g_worker->responses_.end() ||
            response->second.upgrade_channel_id == 0)
            return JS_ThrowTypeError(ctx, "request is not a negotiated WebSocket upgrade");
        const uint32_t id = response->second.upgrade_channel_id;
        size_t retained_local_scopes = 0;
        for (const auto& item : g_worker->connections_)
            if (item.second.transport_disconnected && item.second.local_outgoing_open)
                ++retained_local_scopes;
        if (retained_local_scopes >= g_worker->config_.channel_limits.max_channels)
            return JS_ThrowRangeError(ctx, "WebSocket owner budget exceeded");
        capsid::ChannelEntry entry;
        if (!g_worker->channels_->registry().find(id, &entry) || g_worker->connections_.count(id))
            return JS_ThrowTypeError(ctx, "WebSocket already transferred");
        capsid::protocol::Frame head;
        if (!encode_response_head(ctx, request_id, 101, argv[1], argv[2], false, false, &head))
            return JS_ThrowTypeError(ctx, "invalid WebSocket response headers");
        head.version = capsid::protocol::kVersion;
        head.flags = capsid::protocol::kFlagResponseUpgrade;
        capsid::protocol::UpgradeTail tail;
        tail.channel_id = id;
        tail.max_message_bytes = entry.max_message_bytes;
        capsid::protocol::encode_upgrade_tail(tail, &head.payload);
        JSValue resolving[2];
        JSValue promise = JS_NewPromiseCapability(ctx, resolving);
        if (JS_IsException(promise))
            return promise;
        try {
            auto inserted = g_worker->connections_.emplace(id, ConnectionOwner());
            auto& owner = inserted.first->second;
            owner.request_id = request_id;
            owner.origin_generation = token->generation;
            owner.awaiting_activation = true;
            const uint64_t now = uv_hrtime();
            const uint64_t wait_ns = 10000000000ULL;
            const uint64_t deadline = now > std::numeric_limits<uint64_t>::max() - wait_ns
                                          ? std::numeric_limits<uint64_t>::max()
                                          : now + wait_ns;
            owner.coupling_deadline_ns =
                token->deadline_ns ? std::min(deadline, token->deadline_ns) : deadline;
            g_worker->retain_token(token);
            owner.coupling_token = token;
            token->upgrade_source_channel = id;
            owner.handshake = std::move(head);
            owner.callback = JS_DupValue(ctx, argv[3]);
            owner.resolve = resolving[0];
            owner.reject = resolving[1];
        } catch (const std::bad_alloc&) {
            JS_FreeValue(ctx, resolving[0]);
            JS_FreeValue(ctx, resolving[1]);
            JS_FreeValue(ctx, promise);
            return JS_ThrowOutOfMemory(ctx);
        }
        // Resolving functions now belong to the connection owner. A pump
        // failure may follow a committed 101; never free the old local
        // handles a second time or pretend the transfer rolled back.
        try {
            g_worker->pump_channels();
        } catch (const std::bad_alloc&) {
            g_worker->enter_poison("native channel pump allocation failed");
        }
        return promise;
    }

    static JSValue js_channel_activate(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        uint32_t id = 0;
        if (!g_worker || argc < 1 || JS_ToUint32(ctx, &id, argv[0]))
            return JS_EXCEPTION;
        const RequestToken* token =
            g_worker->require_active_request(ctx, 0, false, false, "channel activation");
        if (!token)
            return JS_EXCEPTION;
        auto found = g_worker->connections_.find(id);
        if (found == g_worker->connections_.end() || found->second.dial_id ||
            !found->second.committed || !found->second.awaiting_activation ||
            found->second.abandoned)
            return JS_ThrowTypeError(ctx, "invalid WebSocket coupling");
        auto& owner = found->second;
        const uint64_t origin = (token->connection_id || token->connection_dial_id)
                                    ? token->origin_generation
                                    : token->generation;
        if (owner.origin_generation != origin &&
            (!owner.has_handshake_origin_generation || owner.handshake_origin_generation != origin))
            return JS_ThrowTypeError(
                ctx, "Cannot couple WebSocket outside its owning request: owned by a different "
                     "request");
        // A peer terminal may already be awaiting the JS coupling decision.
        // Activating that owner delivers its terminal, without reviving I/O.
        if (!g_worker->channels_->registry().find(id, nullptr) && !owner.close_event_queued)
            return JS_ThrowTypeError(ctx, "WebSocket closed before coupling");
        owner.awaiting_activation = false;
        owner.connection_promoted = true;
        owner.local_outgoing_open =
            !owner.resources_closed && !(argc > 1 && JS_ToBool(ctx, argv[1]));
        g_worker->release_coupling(owner);
        try {
            g_worker->pump_channels();
        } catch (const std::bad_alloc&) {
            return JS_ThrowOutOfMemory(ctx);
        }
        return JS_NewBigUint64(ctx, owner.origin_generation);
    }

    static JSValue js_channel_local_close(JSContext* ctx, JSValueConst, int argc,
                                          JSValueConst* argv) {
        uint32_t id = 0;
        if (!g_worker || argc < 1 || JS_ToUint32(ctx, &id, argv[0]))
            return JS_EXCEPTION;
        const auto* token =
            g_worker->require_active_request(ctx, 0, false, false, "local outgoing close");
        if (!token)
            return JS_EXCEPTION;
        auto found = g_worker->connections_.find(id);
        if (found == g_worker->connections_.end())
            return JS_UNDEFINED;
        const uint64_t origin = (token->connection_id || token->connection_dial_id)
                                    ? token->origin_generation
                                    : token->generation;
        if (origin != found->second.origin_generation)
            return throw_channel_origin_error(ctx);
        if (found->second.dial_id)
            return JS_ThrowTypeError(ctx, "invalid incoming WebSocket owner");
        // Defer cancellation until the normal pump/checkpoint, so the current
        // synchronous turn and its queued microtasks can finish normally.
        found->second.local_outgoing_open = false;
        return JS_UNDEFINED;
    }

    static bool channel_byte_string(JSContext* ctx, JSValueConst value, std::string* out) {
        size_t size = 0;
        const char* text = JS_ToCStringLen(ctx, &size, value);
        if (!text)
            return false;
        try {
            out->clear();
            out->reserve(size);
            for (size_t index = 0; index < size; ++index) {
                const auto byte = static_cast<unsigned char>(text[index]);
                if (byte < 128)
                    out->push_back(static_cast<char>(byte));
                else if ((byte == 0xc2 || byte == 0xc3) && index + 1 < size &&
                         (static_cast<unsigned char>(text[index + 1]) & 0xc0) == 0x80) {
                    out->push_back(static_cast<char>(
                        ((byte & 3) << 6) | (static_cast<unsigned char>(text[++index]) & 63)));
                } else {
                    JS_FreeCString(ctx, text);
                    JS_ThrowTypeError(ctx, "HTTP header is not a ByteString");
                    return false;
                }
            }
        } catch (...) {
            JS_FreeCString(ctx, text);
            throw;
        }
        JS_FreeCString(ctx, text);
        return true;
    }
    static JSValue js_channel_open_impl(JSContext* ctx, int argc, JSValueConst* argv, bool fetch) {
        namespace p = capsid::protocol;
        const int callback = fetch ? 3 : 2;
        if (!g_worker || argc <= callback || !JS_IsFunction(ctx, argv[callback]))
            return JS_ThrowTypeError(ctx, "invalid WebSocket dial");
        RequestToken* token =
            g_worker->require_active_request(ctx, 0, false, false, "WebSocket dial");
        if (!token)
            return JS_EXCEPTION;
        if (!g_worker->channels_ ||
            !(g_worker->channels_->registry().effective_capabilities() & p::kCapChannelConfirm))
            return JS_ThrowTypeError(ctx, "WebSocket channels were not negotiated");
        if (fetch &&
            !(g_worker->channels_->registry().effective_capabilities() & p::kCapFetchUpgrade))
            return JS_ThrowTypeError(ctx, "HTTP Upgrade fetch was not negotiated");
        if (g_worker->pending_connections_.size() >=
                g_worker->config_.channel_limits.max_channels ||
            !g_worker->next_dial_id_)
            return JS_ThrowRangeError(ctx, "WebSocket pending dial budget exceeded");
        p::ChannelOpenPayload open;
        open.dial_id = g_worker->next_dial_id_;
        if (g_worker->config_.module_worker_present && token->tail_active) {
            open.owner_kind = p::kOwnerTailTask;
            open.owner_request_id = token->request_id;
        } else {
            open.owner_kind = p::kOwnerStandalone;
        }
        open.channel_kind = fetch ? static_cast<uint8_t>(p::kChannelKindFetchUpgrade)
                                  : static_cast<uint8_t>(p::kChannelKindWebSocket);
        open.max_message_bytes = g_worker->config_.channel_limits.max_message_bytes;
        size_t size = 0;
        const char* url = JS_ToCStringLen(ctx, &size, argv[0]);
        if (!url)
            return JS_EXCEPTION;
        try {
            open.url.assign(url, size);
        } catch (...) {
            JS_FreeCString(ctx, url);
            return JS_ThrowOutOfMemory(ctx);
        }
        JS_FreeCString(ctx, url);
        JSValue length_value = JS_GetPropertyStr(ctx, argv[1], "length");
        if (JS_IsException(length_value))
            return JS_EXCEPTION;
        uint32_t count = 0;
        const int converted = JS_ToUint32(ctx, &count, length_value);
        JS_FreeValue(ctx, length_value);
        if (converted || count > 128)
            return JS_ThrowTypeError(ctx, "invalid WebSocket protocols");
        try {
            if (fetch) {
                uint32_t redirect = 0;
                if (JS_ToUint32(ctx, &redirect, argv[2]) || redirect > p::kFetchRedirectError)
                    return JS_ThrowTypeError(ctx, "invalid fetch redirect mode");
                open.http_request.redirect = static_cast<uint8_t>(redirect);
            }
            for (uint32_t i = 0; i < count; ++i) {
                JSValue value = JS_GetPropertyUint32(ctx, argv[1], i);
                if (fetch) {
                    if (JS_IsException(value))
                        return JS_EXCEPTION;
                    JSValue name = JS_GetPropertyUint32(ctx, value, 0);
                    if (JS_IsException(name)) {
                        JS_FreeValue(ctx, value);
                        return JS_EXCEPTION;
                    }
                    JSValue content = JS_GetPropertyUint32(ctx, value, 1);
                    JS_FreeValue(ctx, value);
                    if (JS_IsException(content)) {
                        JS_FreeValue(ctx, name);
                        return JS_EXCEPTION;
                    }
                    std::string header_name, header_value;
                    bool valid;
                    try {
                        valid = channel_byte_string(ctx, name, &header_name) &&
                                channel_byte_string(ctx, content, &header_value);
                    } catch (...) {
                        JS_FreeValue(ctx, name);
                        JS_FreeValue(ctx, content);
                        throw;
                    }
                    JS_FreeValue(ctx, name);
                    JS_FreeValue(ctx, content);
                    if (!valid)
                        return JS_EXCEPTION;
                    open.http_request.headers.emplace_back(std::move(header_name),
                                                           std::move(header_value));
                    continue;
                }
                const char* protocol = JS_ToCStringLen(ctx, &size, value);
                JS_FreeValue(ctx, value);
                if (!protocol)
                    return JS_EXCEPTION;
                try {
                    open.protocols.emplace_back(protocol, size);
                } catch (...) {
                    JS_FreeCString(ctx, protocol);
                    throw;
                }
                JS_FreeCString(ctx, protocol);
            }
            p::Frame frame;
            frame.version = p::kVersion;
            frame.type = p::kChannelOpen;
            if (!p::encode_channel_open(open, &frame.payload,
                                        g_worker->channels_->registry().effective_capabilities()))
                return JS_ThrowRangeError(ctx, "invalid WebSocket dial payload");
            if (frame.payload.size() + p::kHeaderSize > g_worker->config_.max_queued_bytes)
                return JS_ThrowRangeError(ctx, "WebSocket dial exceeds IPC writer budget");
            auto inserted = g_worker->pending_connections_.emplace(open.dial_id, ConnectionOwner());
            auto& owner = inserted.first->second;
            owner.dial_id = open.dial_id;
            owner.request_id = token->request_id;
            owner.fetch_upgrade = fetch;
            owner.http_owned_dial = !token->connection_id && !token->connection_dial_id;
            owner.origin_generation = (token->connection_id || token->connection_dial_id)
                                          ? token->origin_generation
                                          : token->generation;
            owner.callback = JS_DupValue(ctx, argv[callback]);
            owner.handshake = std::move(frame);
            ++g_worker->next_dial_id_;
            g_worker->pump_channels();
            auto pending = g_worker->pending_connections_.find(open.dial_id);
            if (pending != g_worker->pending_connections_.end() &&
                !pending->second.handshake.payload.empty()) {
                // No OPEN was committed, so nothing exists at the peer to
                // cancel. Constructor admission is synchronous and bounded;
                // it cannot leave an unannounced owner after HTTP completion.
                JS_FreeValue(ctx, pending->second.callback);
                g_worker->pending_connections_.erase(pending);
                return JS_ThrowRangeError(ctx, "WebSocket IPC writer budget exceeded");
            }
            return JS_NewBigUint64(ctx, open.dial_id);
        } catch (const std::bad_alloc&) {
            g_worker->enter_poison("native dial allocation failed");
            return JS_ThrowOutOfMemory(ctx);
        }
    }

    static JSValue js_channel_open(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        return js_channel_open_impl(ctx, argc, argv, false);
    }
    static JSValue js_fetch_upgrade_open(JSContext* ctx, JSValueConst, int argc,
                                         JSValueConst* argv) {
        return js_channel_open_impl(ctx, argc, argv, true);
    }
    static bool return_fetch_credit(uint32_t id, uint64_t bytes) {
        namespace p = capsid::protocol;
        if (!bytes)
            return true;
        p::ChannelCreditPayload credit;
        credit.channel_id = id;
        credit.credit = bytes;
        p::Frame frame;
        frame.version = p::kVersion;
        frame.type = p::kChannelCredit;
        return p::encode_channel_credit(credit, &frame.payload) &&
               g_worker->enqueue_channel_control(frame);
    }
    static JSValue js_channel_couple(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        uint32_t incoming = 0, outgoing = 0;
        if (!g_worker || argc < 2 || JS_ToUint32(ctx, &incoming, argv[0]) ||
            JS_ToUint32(ctx, &outgoing, argv[1]))
            return JS_EXCEPTION;
        const auto* token =
            g_worker->require_active_request(ctx, 0, false, false, "native WebSocket coupling");
        if (!token)
            return JS_EXCEPTION;
        auto first = g_worker->connections_.find(incoming),
             second = g_worker->connections_.find(outgoing);
        if (incoming == outgoing || first == g_worker->connections_.end() ||
            second == g_worker->connections_.end())
            return JS_ThrowTypeError(ctx, "invalid fetched WebSocket coupling");
        auto& local = first->second;
        auto& remote = second->second;
        const uint64_t origin = (token->connection_id || token->connection_dial_id)
                                    ? token->origin_generation
                                    : token->generation;
        if (local.origin_generation != origin || remote.origin_generation != origin)
            return throw_channel_origin_error(ctx);
        if (!local.committed || local.dial_id || !local.awaiting_activation || local.abandoned ||
            !local.coupling_token || local.coupling_token->connection_id ||
            local.coupling_token->connection_dial_id ||
            local.coupling_token->generation != origin || !remote.committed ||
            !remote.fetch_upgrade || remote.fetch_body || remote.fetch_accepted ||
            remote.abandoned || local.proxy_peer || remote.proxy_peer)
            return JS_ThrowTypeError(ctx, "invalid fetched WebSocket coupling");
        try {
            // Pre-accept buffering used one bounded receive window. Release it
            // so a message larger than that window can finish assembling.
            capsid::ChannelEntry entry;
            if (g_worker->channels_->registry().find(outgoing, &entry) &&
                entry.phase == capsid::ChannelPhase::Open &&
                !return_fetch_credit(outgoing, remote.withheld_credit))
                return JS_ThrowRangeError(ctx, "fetch credit control budget exceeded");
            remote.withheld_credit = 0;
            local.proxy_peer = outgoing;
            remote.proxy_peer = incoming;
            local.awaiting_activation = false;
            local.connection_promoted = remote.connection_promoted = false;
            local.local_outgoing_open = remote.local_outgoing_open = false;
            local.resources_closed = remote.resources_closed = true;
            remote.fetch_accepted = true;
            remote.http_owned_dial = false;
            local.coupling_token->upgrade_source_channel = incoming;
            // No application callback or JS byte buffer participates in the
            // native pumps after ownership is released to the proxy.
            JS_FreeValue(ctx, local.callback);
            local.callback = JS_UNDEFINED;
            JS_FreeValue(ctx, remote.callback);
            remote.callback = JS_UNDEFINED;
            g_worker->release_coupling(local);
            g_worker->pump_channels();
            return JS_UNDEFINED;
        } catch (const std::bad_alloc&) {
            g_worker->enter_poison("native WebSocket coupling allocation failed");
            return JS_ThrowOutOfMemory(ctx);
        }
    }

    static JSValue js_fetch_upgrade_accept(JSContext* ctx, JSValueConst, int argc,
                                           JSValueConst* argv) {
        uint32_t id = 0;
        if (!g_worker || argc < 1 || JS_ToUint32(ctx, &id, argv[0]))
            return JS_EXCEPTION;
        const auto* token =
            g_worker->require_active_request(ctx, 0, false, false, "fetch WebSocket accept");
        if (!token)
            return JS_EXCEPTION;
        auto found = g_worker->connections_.find(id);
        if (found == g_worker->connections_.end() || !found->second.fetch_upgrade ||
            found->second.fetch_body || found->second.abandoned)
            return JS_ThrowTypeError(ctx, "invalid fetched WebSocket");
        auto& owner = found->second;
        const uint64_t origin = (token->connection_id || token->connection_dial_id)
                                    ? token->origin_generation
                                    : token->generation;
        if (owner.origin_generation != origin)
            return throw_channel_origin_error(ctx);
        try {
            capsid::ChannelEntry entry;
            if (g_worker->channels_->registry().find(id, &entry) &&
                entry.phase == capsid::ChannelPhase::Open &&
                !return_fetch_credit(id, owner.withheld_credit))
                return JS_ThrowRangeError(ctx, "fetch credit control budget exceeded");
            owner.withheld_credit = 0;
            owner.fetch_accepted = true;
            owner.connection_promoted = true;
            owner.http_owned_dial = false;
            g_worker->pump_channels();
            return JS_UNDEFINED;
        } catch (const std::bad_alloc&) {
            return JS_ThrowOutOfMemory(ctx);
        }
    }
    static JSValue js_stream_observe_promise(JSContext* ctx, JSValueConst, int argc,
                                             JSValueConst* argv) {
        if (argc < 1)
            return JS_ThrowTypeError(ctx, "invalid stream observation promise");
        if (JS_MarkPromiseReactionsPassive(ctx, argv[0]) < 0)
            return JS_EXCEPTION;
        return JS_DupValue(ctx, argv[0]);
    }
    static JSValue js_stream_buffer_alias(JSContext* ctx, JSValueConst, int argc,
                                          JSValueConst* argv) {
        return QJS_NewArrayBufferAlias(ctx, argc ? argv[0] : JS_UNDEFINED);
    }
    static JSValue js_fetch_read_pending(JSContext* ctx, JSValueConst, int argc,
                                         JSValueConst* argv) {
        // Observe the actual native read promise without running application
        // accessors. Cancellation must not replace an already fulfilled read.
        return JS_NewBool(ctx, argc == 1 && JS_PromiseState(ctx, argv[0]) == JS_PROMISE_PENDING);
    }
    static JSValue js_fetch_body_consume(JSContext* ctx, JSValueConst, int argc,
                                         JSValueConst* argv) {
        uint32_t id = 0;
        uint64_t bytes = 0;
        if (!g_worker || argc < 2 || JS_ToUint32(ctx, &id, argv[0]) ||
            JS_ToIndex(ctx, &bytes, argv[1]))
            return JS_EXCEPTION;
        const auto* token =
            g_worker->require_active_request(ctx, 0, false, false, "fetch body read");
        if (!token)
            return JS_EXCEPTION;
        auto found = g_worker->connections_.find(id);
        // A completed EOF may have reclaimed its native owner while the
        // independently owned stream still has a bounded buffered tail.
        if (found == g_worker->connections_.end())
            return JS_UNDEFINED;
        auto& owner = found->second;
        const uint64_t origin = (token->connection_id || token->connection_dial_id)
                                    ? token->origin_generation
                                    : token->generation;
        if (owner.origin_generation != origin)
            return throw_channel_origin_error(ctx);
        if (!owner.fetch_body || bytes > owner.withheld_credit)
            return JS_ThrowRangeError(ctx, "invalid consumed fetch bytes");
        try {
            capsid::ChannelEntry entry;
            if (g_worker->channels_->registry().find(id, &entry) &&
                entry.phase == capsid::ChannelPhase::Open && !owner.cancel_requested &&
                !return_fetch_credit(id, bytes))
                return JS_ThrowRangeError(ctx, "fetch credit control budget exceeded");
            owner.withheld_credit -= bytes;
            g_worker->pump_channels();
            return JS_UNDEFINED;
        } catch (const std::bad_alloc&) {
            return JS_ThrowOutOfMemory(ctx);
        }
    }

    static JSValue js_channel_cancel_dial(JSContext* ctx, JSValueConst, int argc,
                                          JSValueConst* argv) {
        uint64_t dial = 0;
        if (!g_worker || argc < 1 || JS_ToBigUint64(ctx, &dial, argv[0]) ||
            !g_worker->require_active_request(ctx, 0, false, false, "WebSocket cancel"))
            return JS_EXCEPTION;
        auto found = g_worker->pending_connections_.find(dial);
        auto* token = g_worker->current_token_;
        const uint64_t origin = (token->connection_id || token->connection_dial_id)
                                    ? token->origin_generation
                                    : token->generation;
        if (found == g_worker->pending_connections_.end()) {
            // ACCEPT may already have been read while its result ACK/open
            // callback is still waiting for writer or job capacity. The JS
            // socket remains CONNECTING; cancel the assigned identity after
            // the queued result ACK, and suppress its pending open event.
            for (auto& item : g_worker->connections_) {
                auto& owner = item.second;
                if (owner.dial_id != dial)
                    continue;
                if (owner.origin_generation != origin)
                    return JS_ThrowTypeError(
                        ctx, "Cannot cancel WebSocket dial outside its owning request: owned by a "
                             "different request");
                if (owner.fetch_upgrade && owner.close_event_queued)
                    return JS_UNDEFINED;
                if (owner.cancel_requested)
                    return JS_UNDEFINED;
                try {
                    const bool close_queued = owner.close_event_queued;
                    owner.close_event_queued = false;
                    if (!g_worker->cancel_channel_resource(item.first,
                                                           capsid::protocol::kCancelLocal)) {
                        owner.close_event_queued = close_queued;
                        return JS_ThrowRangeError(ctx, "channel control budget exceeded");
                    }
                    owner.cancel_requested = true;
                    owner.events.back().type = "failure";
                    g_worker->pump_channels();
                } catch (const std::bad_alloc&) {
                    g_worker->enter_poison("native dial cancel allocation failed");
                    return JS_ThrowOutOfMemory(ctx);
                }
                return JS_UNDEFINED;
            }
            return JS_UNDEFINED;
        }
        if (found->second.origin_generation != origin)
            return JS_ThrowTypeError(
                ctx, "Cannot cancel WebSocket dial outside its owning request: owned by a "
                     "different request");
        if (found->second.cancel_requested)
            return JS_UNDEFINED;
        capsid::protocol::ChannelCancelPayload cancel;
        cancel.dial_id = dial;
        capsid::protocol::Frame frame;
        frame.version = capsid::protocol::kVersion;
        frame.type = capsid::protocol::kChannelCancel;
        capsid::protocol::encode_channel_cancel(cancel, &frame.payload);
        try {
            if (!g_worker->enqueue_channel_control(frame))
                return JS_ThrowRangeError(ctx, "channel control budget exceeded");
            found->second.cancel_requested = true;
            g_worker->pump_channels();
        } catch (const std::bad_alloc&) {
            g_worker->enter_poison("native dial cancel allocation failed");
            return JS_ThrowOutOfMemory(ctx);
        }
        return JS_UNDEFINED;
    }

    static JSValue js_channel_value_kind(JSContext* ctx, JSValueConst, int argc,
                                         JSValueConst* argv) {
        // Exception serialization must inspect engine brands without invoking
        // application prototypes, Symbol.hasInstance, or Proxy traps. The
        // private JS consumer uses 1=Error, 2=ordinary object, 3=Array, 4=Proxy.
        if (argc < 1 || !JS_IsObject(argv[0]))
            return JS_NewInt32(ctx, 0);
        if (JS_IsError(argv[0]))
            return JS_NewInt32(ctx, 1);
        if (JS_IsProxy(argv[0]))
            return JS_NewInt32(ctx, 4);
        if (JS_IsArray(argv[0]))
            return JS_NewInt32(ctx, 3);
        JSValue marker = JS_NewObject(ctx);
        if (JS_IsException(marker))
            return JS_EXCEPTION;
        const bool ordinary = JS_GetClassID(argv[0]) == JS_GetClassID(marker);
        JS_FreeValue(ctx, marker);
        return JS_NewInt32(ctx, ordinary ? 2 : 0);
    }

    static JSValue js_channel_encode_text(JSContext* ctx, JSValueConst, int argc,
                                          JSValueConst* argv) {
        if (argc < 1)
            return JS_ThrowTypeError(ctx, "WebSocket text argument required");
        // WHATWG WebSocket send() converts text to USVString before UTF-8
        // encoding (RFC 6455 §5.6). QuickJS encodes valid surrogate pairs as
        // 4-byte UTF-8 scalars and lone surrogates as 3-byte CESU-8 sequences
        // (0xED 0xA0..0xBF 0x80..0xBF); replace every lone surrogate in place
        // with U+FFFD (EF BF BD) without changing byte length.
        size_t size = 0;
        const char* text = JS_ToCStringLen(ctx, &size, argv[0]);
        if (!text)
            return JS_EXCEPTION;
        JSValue bytes = JS_NewUint8ArrayCopy(ctx, reinterpret_cast<const uint8_t*>(text), size);
        JS_FreeCString(ctx, text);
        if (JS_IsException(bytes))
            return bytes;
        size_t out_size = 0;
        uint8_t* out = JS_GetUint8Array(ctx, &out_size, bytes);
        if (out) {
            for (size_t i = 0; i + 2 < out_size; ++i) {
                if (out[i] == 0xed && out[i + 1] >= 0xa0 && out[i + 1] <= 0xbf &&
                    out[i + 2] >= 0x80 && out[i + 2] <= 0xbf) {
                    out[i] = 0xef;
                    out[i + 1] = 0xbf;
                    out[i + 2] = 0xbd;
                    i += 2;
                }
            }
        }
        return bytes;
    }

    static JSValue js_channel_send(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        uint32_t id = 0;
        if (!g_worker || argc < 3 || JS_ToUint32(ctx, &id, argv[0]))
            return JS_EXCEPTION;
        const auto owner = g_worker->connections_.find(id);
        if (owner == g_worker->connections_.end())
            return JS_ThrowTypeError(ctx, "WebSocket closed");
        // Sends arrive either from a handler's synchronous stack (the
        // token scopes the origin check) or from the endpoint's serial
        // commit chain: any current token must still be active and match
        // the connection origin. With no token the channel id scopes the
        // internal commit; a terminal token must not bypass its checks.
        if (g_worker->current_token_ != nullptr) {
            if (!g_worker->require_active_request(ctx, 0, false, false, "channel send"))
                return JS_EXCEPTION;
            const auto active_origin = (g_worker->current_token_->connection_id ||
                                        g_worker->current_token_->connection_dial_id)
                                           ? g_worker->current_token_->origin_generation
                                           : g_worker->current_token_->generation;
            const auto& conn_owner = g_worker->connections_.at(id);
            const bool initial_handshake_flush = argc >= 4 && JS_ToBool(ctx, argv[3]);
            if (conn_owner.origin_generation != active_origin &&
                !(initial_handshake_flush && conn_owner.has_handshake_origin_generation &&
                  conn_owner.handshake_origin_generation == active_origin))
                return throw_channel_origin_error(ctx);
        }
        size_t size = 0;
        const uint8_t* bytes = JS_GetUint8Array(ctx, &size, argv[1]);
        if (!bytes)
            return JS_EXCEPTION;
        const int text = JS_ToBool(ctx, argv[2]);
        std::string error;
        try {
            if (!g_worker->channels_->queue_message(id, bytes, size, text != 0, &error))
                return JS_ThrowRangeError(ctx, "%s", error.c_str());
            g_worker->pump_channels();
        } catch (const std::bad_alloc&) {
            return JS_ThrowOutOfMemory(ctx);
        }
        return JS_UNDEFINED;
    }

    static JSValue js_channel_close(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        uint32_t id = 0, code = 0;
        if (!g_worker || argc < 3 || JS_ToUint32(ctx, &id, argv[0]) ||
            JS_ToUint32(ctx, &code, argv[1]) ||
            !g_worker->require_active_request(ctx, 0, false, false, "channel close"))
            return JS_EXCEPTION;
        auto owner = g_worker->connections_.find(id);
        if (owner == g_worker->connections_.end())
            return JS_ThrowTypeError(ctx, "WebSocket closed");
        if (g_worker->current_token_ != nullptr) {
            const auto active_origin = (g_worker->current_token_->connection_id ||
                                        g_worker->current_token_->connection_dial_id)
                                           ? g_worker->current_token_->origin_generation
                                           : g_worker->current_token_->generation;
            const bool initial_handshake_flush = argc >= 5 && JS_ToBool(ctx, argv[4]);
            if (owner->second.origin_generation != active_origin &&
                !(initial_handshake_flush && owner->second.has_handshake_origin_generation &&
                  owner->second.handshake_origin_generation == active_origin))
                return throw_channel_origin_error(ctx);
        }
        if (owner->second.transport_disconnected) {
            owner->second.local_outgoing_open = false;
            return JS_UNDEFINED;
        }
        if (code == 1006 && owner->second.awaiting_activation) {
            // A committed header does not mean the application endpoint was
            // coupled. Abort the network owner without dispatching into that
            // invalid/unaccepted endpoint. An already-observed peer terminal
            // must not enqueue another marker against a retired identity.
            owner->second.abandoned = true;
            owner->second.events.clear();
            g_worker->release_coupling(owner->second);
            if (owner->second.close_event_queued ||
                !g_worker->channels_->registry().find(id, nullptr)) {
                g_worker->pump_channels();
                return JS_UNDEFINED;
            }
        }
        // With no synchronous callback on the stack (async abort from a
        // failed handler) the channel id itself is the scope.
        capsid::protocol::ChannelClosePayload close;
        close.channel_id = id;
        close.code = static_cast<uint16_t>(code);
        close.flags = code ? capsid::protocol::kCloseFlagCodePresent : 0;
        // 1006 is the synthesized abort observation: never a network
        // close frame — the host aborts the transport instead (C17).
        close.close_kind = static_cast<uint8_t>(code == 1006 ? capsid::protocol::kCloseTransport
                                                             : capsid::protocol::kCloseInitiated);
        const int final_close = argc > 3 ? JS_ToBool(ctx, argv[3]) : 0;
        if (final_close < 0)
            return JS_EXCEPTION;
        if (final_close) {
            if (!(g_worker->channels_->registry().effective_capabilities() &
                  capsid::protocol::kCapChannelCloseFinal))
                return JS_ThrowTypeError(ctx, "atomic final Close was not negotiated");
            close.close_kind = capsid::protocol::kCloseFinal;
        }
        if (code > 65535 || !to_bytes(ctx, argv[2], &close.reason))
            return JS_ThrowTypeError(ctx, "invalid WebSocket close");
        capsid::protocol::Frame frame;
        frame.type = capsid::protocol::kChannelClose;
        frame.version = capsid::protocol::kVersion;
        if (!capsid::protocol::encode_channel_close(close, &frame.payload))
            return JS_ThrowTypeError(ctx, "invalid WebSocket close");
        try {
            if (!g_worker->enqueue_channel_control(frame))
                return JS_ThrowRangeError(ctx, "channel control budget exceeded");
            if (final_close || code == 1006)
                g_worker->close_connection_resources(id, owner->second);
            g_worker->pump_channels();
        } catch (const std::bad_alloc&) {
            return JS_ThrowOutOfMemory(ctx);
        }
        return JS_UNDEFINED;
    }

    static JSValue js_channel_event_started(JSContext* ctx, JSValueConst, int argc,
                                            JSValueConst* argv) {
        uint64_t generation = 0;
        if (!g_worker || argc < 1 || JS_ToBigUint64(ctx, &generation, argv[0]))
            return JS_EXCEPTION;
        auto found = g_worker->token_registry_.find(generation);
        if (found == g_worker->token_registry_.end())
            return JS_FALSE;
        RequestToken* token = found->second;
        ConnectionOwner* owner = nullptr;
        if (token->connection_id) {
            auto connection = g_worker->connections_.find(token->connection_id);
            if (connection != g_worker->connections_.end())
                owner = &connection->second;
        } else if (token->connection_dial_id) {
            auto pending = g_worker->pending_connections_.find(token->connection_dial_id);
            if (pending != g_worker->pending_connections_.end())
                owner = &pending->second;
        }
        if (!owner || owner->abandoned || token->terminal || token->connection_event_settled)
            return JS_FALSE;
        if (g_worker->current_token_ != token)
            return JS_ThrowInternalError(ctx, "invalid connection event context");
        // Promotion happens when JS begins the open job, not merely when an
        // ACCEPT frame arrives or its ACK waits for writer capacity.
        if (token->connection_open_event) {
            if (owner->fetch_upgrade)
                owner->fetch_response_started = true;
            else {
                owner->http_owned_dial = false;
                owner->connection_promoted = true;
            }
        }
        return JS_TRUE;
    }

    static JSValue js_channel_event_settled(JSContext* ctx, JSValueConst, int argc,
                                            JSValueConst* argv) {
        uint64_t generation = 0;
        if (!g_worker || argc < 1 || JS_ToBigUint64(ctx, &generation, argv[0]))
            return JS_EXCEPTION;
        // Concurrent handlers mean settled() may run long after its
        // callback returned; retire by generation, not by the
        // synchronously-current token.
        RequestToken* token = nullptr;
        {
            const auto found = g_worker->token_registry_.find(generation);
            if (found == g_worker->token_registry_.end() || found->second->connection_event_settled)
                return JS_ThrowInternalError(ctx, "invalid connection event owner");
            token = found->second;
        }
        if (!token->connection_id && !token->connection_dial_id)
            return JS_ThrowInternalError(ctx, "invalid connection event owner");
        token->connection_event_settled = true;
        if (g_worker->interrupted_request_id_ == token->request_id)
            g_worker->interrupted_request_id_ = 0;
        // The callback has completed; timers and reactions still belong to
        // the accepted connection until its transport reaches a terminal.
        token->last_reclaim_refs_ = token->refs;
        token->reclaim_grace = true;
        g_worker->request_reclaim(token);
        auto owner = g_worker->connections_.find(token->connection_id);
        if (owner != g_worker->connections_.end() && owner->second.active_event == generation) {
            owner->second.active_event = 0;
            owner->second.active_message.reset();
        }
        if (!token->connection_id && token->connection_dial_id) {
            auto pending = g_worker->pending_connections_.find(token->connection_dial_id);
            if (pending != g_worker->pending_connections_.end() &&
                pending->second.active_event == generation)
                pending->second.active_event = 0;
        }
        g_worker->pump_channels();
        return JS_UNDEFINED;
    }

    static JSValue js_channel_cleanup_task(JSContext* ctx, JSValueConst, int, JSValueConst*, int,
                                           JSValue* data) {
        uint64_t generation = 0;
        if (!g_worker || JS_ToBigUint64(ctx, &generation, data[1]))
            return JS_EXCEPTION;
        const auto found = g_worker->token_registry_.find(generation);
        if (found == g_worker->token_registry_.end())
            return JS_UNDEFINED;
        RequestToken* token = found->second;
        JSValue result = JS_Call(ctx, data[0], JS_UNDEFINED, 0, nullptr);
        token->connection_event_settled = true;
        g_worker->request_reclaim(token);
        return result;
    }

    static JSValue js_channel_queue_task(JSContext* ctx, JSValueConst, int argc,
                                         JSValueConst* argv) {
        if (!g_worker || argc < 1 || !JS_IsFunction(ctx, argv[0]))
            return JS_ThrowTypeError(ctx, "invalid connection cleanup task");
        RequestToken* parent =
            g_worker->require_active_request(ctx, 0, false, false, "connection cleanup");
        if (!parent)
            return JS_EXCEPTION;
        if (!parent->connection_id && !parent->connection_dial_id)
            return JS_ThrowTypeError(ctx, "connection cleanup requires an event owner");
        std::unique_ptr<RequestToken> allocation(
            new RequestToken(g_worker->next_token_generation_++, parent->request_id,
                             g_worker->connection_execution_deadline()));
        RequestToken* token = allocation.get();
        token->connection_id = parent->connection_id;
        token->connection_dial_id = parent->connection_dial_id;
        token->origin_generation = parent->origin_generation;
        token->connection_cleanup_task = true;
        JSValue data[] = {argv[0], JS_NewBigUint64(ctx, token->generation)};
        JSValue callback = JS_NewCFunctionData(ctx, js_channel_cleanup_task, 0, 0, 2, data);
        JS_FreeValue(ctx, data[1]);
        if (JS_IsException(callback))
            return callback;
        token->registered = true;
        g_worker->token_registry_.emplace(token->generation, token);
        ++g_worker->active_connection_tokens_;
        allocation.release();
        g_worker->retained_refs_ += 1;
        RequestToken* previous = g_worker->current_token_;
        g_worker->current_token_ = token;
        JSValue result = tjs_queue_async_cleanup(ctx, callback);
        g_worker->current_token_ = previous;
        JS_FreeValue(ctx, callback);
        if (JS_IsException(result)) {
            token->connection_event_settled = true;
            g_worker->request_reclaim(token);
        }
        return result;
    }

    void observe_channel_output(CapsidWorkerIo::Event event, const capsid::protocol::Frame& frame) {
        if (!io_ || !io_->observe)
            return;
        const uint32_t id =
            frame.payload.size() >= 4 ? capsid::protocol::load_u32_at(frame.payload.data()) : 0;
        const auto owner = connections_.find(id);
        io_->observe(event, frame, outbound_.logical_size(), config_.max_queued_bytes,
                     owner != connections_.end(),
                     owner != connections_.end() && owner->second.committed, io_->opaque);
    }

    static bool channel_writer(const capsid::protocol::Frame& frame, void* opaque) {
        WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
        // Leave a small reserved control window. Pending controls run
        // before both channel DATA and the ordinary HTTP response pump.
        if (frame.type == capsid::protocol::kChannelData) {
            const size_t reserve = std::min<size_t>(4096, self->config_.max_queued_bytes / 4);
            if (!self->has_output_capacity(frame.payload.size() + capsid::protocol::kHeaderSize +
                                           reserve))
                return false;
        }
        const bool accepted = self->queue_output(frame);
        self->observe_channel_output(accepted ? CapsidWorkerIo::Event::kWriteAccepted
                                              : CapsidWorkerIo::Event::kWriteBlocked,
                                     frame);
        return accepted;
    }

    bool enqueue_channel_control(const capsid::protocol::Frame& frame) {
        namespace p = capsid::protocol;
        const uint32_t id = p::load_u32_at(frame.payload.data());
        if (frame.type == p::kChannelCredit) {
            for (auto& queued : channel_controls_) {
                if (p::load_u32_at(queued.payload.data()) != id)
                    continue;
                if (queued.type == p::kChannelCancel || queued.type == p::kChannelClose)
                    return true;
                if (queued.type == p::kChannelCredit) {
                    const uint8_t* cursor = queued.payload.data() + 4;
                    uint64_t existing = 0, added = 0;
                    p::read_u64(&cursor, queued.payload.data() + queued.payload.size(), &existing);
                    cursor = frame.payload.data() + 4;
                    p::read_u64(&cursor, frame.payload.data() + frame.payload.size(), &added);
                    if (added > std::numeric_limits<uint64_t>::max() - existing)
                        return false;
                    p::ChannelCreditPayload credit;
                    credit.channel_id = id;
                    credit.credit = existing + added;
                    std::vector<uint8_t> bytes;
                    p::encode_channel_credit(credit, &bytes);
                    queued.payload.swap(bytes);
                    return true;
                }
            }
        }
        if (frame.type == p::kChannelCancel && id != 0) {
            for (auto it = channel_controls_.begin(); it != channel_controls_.end();) {
                if (p::load_u32_at(it->payload.data()) == id && it->type != p::kChannelAck &&
                    it->type != p::kConnectionLifetime)
                    it = channel_controls_.erase(it);
                else
                    ++it;
            }
        }
        if (channel_controls_.size() >= size_t(config_.channel_limits.max_channels) * 4)
            return false;
        channel_controls_.push_back(frame);
        observe_channel_output(CapsidWorkerIo::Event::kControlQueued, frame);
        return true;
    }

    bool queue_connection_lifetime(uint32_t id, bool retained) {
        namespace p = capsid::protocol;
        p::ConnectionLifetimePayload lifetime;
        lifetime.channel_id = id;
        lifetime.retained = retained ? 1 : 0;
        p::Frame frame;
        frame.version = p::kVersion;
        frame.type = p::kConnectionLifetime;
        return p::encode_connection_lifetime(lifetime, &frame.payload) &&
               enqueue_channel_control(frame);
    }

    void queue_connection_close(uint32_t id, uint16_t code, const std::string& reason, bool clean,
                                bool disconnected = false) {
        auto found = connections_.find(id);
        if (found == connections_.end())
            return;
        if (found->second.fetch_body) {
            if (found->second.close_event_queued)
                return;
            ConnectionEvent event;
            event.type = clean ? "bodyend" : "bodyerror";
            event.clean = clean;
            event.reason = reason;
            // HTTP metadata and already accepted chunks precede either EOF
            // or a body error, even if all frames arrive in one IPC read.
            found->second.events.push_back(std::move(event));
            found->second.close_event_queued = true;
            close_connection_resources(id, found->second);
            return;
        }
        if (disconnected)
            found->second.transport_disconnected = true;
        else if (!clean)
            found->second.local_outgoing_open = false;
        const bool pending_fetch =
            found->second.fetch_upgrade && !found->second.fetch_response_started;
        capsid::ChannelEntry entry;
        if (!clean || !channels_->registry().find(id, &entry) ||
            (entry.direction[0].close_sent && entry.direction[1].close_sent))
            close_connection_resources(id, found->second);
        if (found->second.close_event_queued)
            return;
        // A disconnected parent can still have awaiting handlers owned by a
        // promoted sibling from the same I/O origin. Retiring those tokens
        // here would revoke valid continuations and trigger the terminal
        // continuation leak guard while their native fetch remains live.
        if (!clean && !pending_fetch && !connection_http_request_active(found->second) &&
            !origin_has_live_connection(found->second.origin_generation)) {
            for (auto& item : token_registry_) {
                RequestToken* token = item.second;
                if (token->connection_id != id || token->connection_event_settled)
                    continue;
                token->terminal = true;
                token->deadline_ns =
                    std::min(token->deadline_ns, uv_hrtime() + kReclaimSettleWindowNs);
                token->last_reclaim_refs_ = token->refs;
                token->reclaim_grace = true;
                request_reclaim(token);
            }
            cancel_binding_calls_for_owner(found->second.request_id,
                                           found->second.origin_generation);
        }
        ConnectionEvent event;
        event.type = disconnected ? "disconnect" : nullptr;
        event.code = code;
        event.reason = reason;
        event.clean = clean;
        if (!clean && !pending_fetch)
            found->second.events.clear();
        found->second.events.push_back(std::move(event));
        found->second.close_event_queued = true;
    }

    bool cancel_channel_resource(uint32_t id, uint32_t reason) {
        capsid::protocol::ChannelCancelPayload cancel;
        cancel.channel_id = id;
        cancel.terminal_reason = reason;
        capsid::protocol::Frame frame;
        frame.version = capsid::protocol::kVersion;
        frame.type = capsid::protocol::kChannelCancel;
        capsid::protocol::encode_channel_cancel(cancel, &frame.payload);
        if (!enqueue_channel_control(frame))
            return false;
        queue_connection_close(id, 1006, "WebSocket resource limit", false);
        return true;
    }

    bool abandon_http_dials(uint64_t origin) {
        namespace p = capsid::protocol;
        bool changed = false;
        for (auto& item : pending_connections_) {
            auto& owner = item.second;
            if (!owner.http_owned_dial || owner.origin_generation != origin || owner.abandoned)
                continue;
            owner.abandoned = true;
            changed = true;
            owner.events.clear();
            if (owner.cancel_requested || owner.close_event_queued)
                continue;
            p::ChannelCancelPayload cancel;
            cancel.dial_id = item.first;
            p::Frame frame;
            frame.version = p::kVersion;
            frame.type = p::kChannelCancel;
            p::encode_channel_cancel(cancel, &frame.payload);
            if (!enqueue_channel_control(frame))
                return false;
            owner.cancel_requested = true;
        }
        for (auto& item : connections_) {
            auto& owner = item.second;
            if (!owner.http_owned_dial || owner.origin_generation != origin || owner.abandoned)
                continue;
            owner.abandoned = true;
            changed = true;
            owner.events.clear();
            if (owner.cancel_requested || owner.close_event_queued ||
                !channels_->registry().find(item.first, nullptr))
                continue;
            if (!cancel_channel_resource(item.first, p::kCancelLocal))
                return false;
            owner.cancel_requested = true;
            owner.events.clear();
        }
        if (changed)
            pump_channels();
        return true;
    }

    bool handle_channel_frame(const capsid::protocol::Frame& frame,
                              const capsid::ChannelRegistry::ApplyResult& result) {
        namespace p = capsid::protocol;
        if (frame.type == p::kChannelAccept || frame.type == p::kChannelReject) {
            p::ChannelAcceptPayload accepted;
            p::ChannelRejectPayload rejected;
            std::string error;
            const bool success = frame.type == p::kChannelAccept;
            if (success ? !p::decode_channel_accept(frame.payload.data(), frame.payload.size(),
                                                    &accepted, &error,
                                                    channels_->registry().effective_capabilities())
                        : !p::decode_channel_reject(frame.payload.data(), frame.payload.size(),
                                                    &rejected, &error))
                return false;
            const uint64_t dial = success ? accepted.dial_id : rejected.dial_id;
            auto pending = pending_connections_.find(dial);
            if (pending == pending_connections_.end())
                return false;
            if (result.discard) {
                pump_channels();
                return true;
            }
            p::ChannelAckPayload ack;
            ack.dial_id = dial;
            ack.channel_id = success ? accepted.channel_id : 0;
            p::Frame confirmation;
            confirmation.version = p::kVersion;
            confirmation.type = p::kChannelAck;
            p::encode_channel_ack(ack, &confirmation.payload);
            if (success) {
                auto inserted =
                    connections_.emplace(accepted.channel_id, std::move(pending->second));
                pending_connections_.erase(pending);
                auto& owner = inserted.first->second;
                owner.fetch_body = owner.fetch_upgrade && accepted.http_response.status != 101;
                channels_->register_authority(accepted.channel_id, capsid::ChannelAuthority());
                if (owner.cancel_requested) {
                    // A cancel waiting for writer capacity may cross an
                    // observed ACCEPT. Confirm the result, then cancel its
                    // assigned identity. Never send the pending form late.
                    for (auto it = channel_controls_.begin(); it != channel_controls_.end();) {
                        p::ChannelCancelPayload cancel;
                        if (it->type == p::kChannelCancel &&
                            p::decode_channel_cancel(it->payload.data(), it->payload.size(),
                                                     &cancel, &error) &&
                            cancel.dial_id == dial)
                            it = channel_controls_.erase(it);
                        else
                            ++it;
                    }
                    if (!enqueue_channel_control(confirmation))
                        return false;
                    if (!cancel_channel_resource(accepted.channel_id, p::kCancelLocal))
                        return false;
                    owner.events.back().type = "failure";
                } else {
                    ConnectionEvent event;
                    event.type = owner.fetch_upgrade ? "fetchresponse" : "open";
                    event.reason = accepted.selected_protocol;
                    event.has_http_response = accepted.has_http_response;
                    event.http_response = std::move(accepted.http_response);
                    owner.events.push_back(std::move(event));
                    if (!enqueue_channel_control(confirmation))
                        return false;
                }
            } else {
                // The result was observed before a queued pending cancel.
                for (auto it = channel_controls_.begin(); it != channel_controls_.end();) {
                    p::ChannelCancelPayload cancel;
                    if (it->type == p::kChannelCancel &&
                        p::decode_channel_cancel(it->payload.data(), it->payload.size(), &cancel,
                                                 &error) &&
                        cancel.dial_id == dial)
                        it = channel_controls_.erase(it);
                    else
                        ++it;
                }
                ConnectionEvent event;
                event.type = "failure";
                event.code = 1006;
                event.clean = false;
                event.reason = rejected.diagnostic;
                pending->second.events.push_back(std::move(event));
                pending->second.close_event_queued = true;
                if (!enqueue_channel_control(confirmation))
                    return false;
            }
            pump_channels();
            return true;
        }
        const uint32_t id = p::load_u32_at(frame.payload.data());
        if (frame.type == p::kChannelCancel) {
            capsid::ChannelEntry entry;
            if (channels_->registry().find(id, &entry) && entry.owner_kind == p::kOwnerHandshake &&
                responses_.count(entry.owner_request_id) &&
                !cancel_request(entry.owner_request_id, true))
                return false;
        }
        if (result.resource_exhausted && !cancel_channel_resource(id, p::kCancelResourceLimits))
            return false;
        if (frame.type == p::kChannelData && !result.discard) {
            // Return byte credit per copied fragment, otherwise a message
            // larger than the 64 KiB initial window would deadlock.
            const uint64_t bytes = frame.payload.size() - 4;
            capsid::ChannelEntry entry;
            const bool credit_open =
                channels_->registry().find(id, &entry) && !entry.direction[1].close_sent;
            auto source = connections_.find(id);
            const bool withhold =
                source != connections_.end() &&
                ((source->second.fetch_upgrade &&
                  (source->second.fetch_body || !source->second.fetch_accepted)) ||
                 (source->second.proxy_peer &&
                  ((frame.flags & p::kFlagEnd) ||
                   channels_->has_pending_send(source->second.proxy_peer) ||
                   !source->second.events.empty())));
            if (withhold) {
                if (bytes > std::numeric_limits<uint64_t>::max() - source->second.withheld_credit)
                    return false;
                source->second.withheld_credit += bytes;
            } else if (bytes && credit_open) {
                p::ChannelCreditPayload credit;
                credit.channel_id = id;
                credit.credit = bytes;
                p::Frame update;
                update.version = p::kVersion;
                update.type = p::kChannelCredit;
                p::encode_channel_credit(credit, &update.payload);
                if (!enqueue_channel_control(update))
                    return false;
            }
            while (auto message = channels_->take_message()) {
                auto owner = connections_.find(message->channel_id());
                if (owner == connections_.end() || owner->second.close_event_queued)
                    continue;
                ConnectionEvent event;
                event.message = std::move(message);
                owner->second.events.push_back(std::move(event));
            }
        } else if (frame.type == p::kChannelClose || frame.type == p::kChannelCancel) {
            bool terminal = frame.type == p::kChannelCancel;
            if (frame.type == p::kChannelClose) {
                p::ChannelClosePayload close;
                std::string error;
                if (!p::decode_channel_close(frame.payload.data(), frame.payload.size(), &close,
                                             &error))
                    return false;
                terminal =
                    close.close_kind == p::kCloseTransport || close.close_kind == p::kCloseFinal;
                const bool failed = close.close_kind == p::kCloseTransport;
                queue_connection_close(id,
                                       failed        ? 1006
                                       : close.flags ? close.code
                                                     : 1005,
                                       close.reason, !failed);
            } else {
                p::ChannelCancelPayload cancel;
                std::string error;
                if (!p::decode_channel_cancel(frame.payload.data(), frame.payload.size(), &cancel,
                                              &error))
                    return false;
                const bool disconnected = cancel.terminal_reason == p::kCancelDisconnect;
                queue_connection_close(id, 1006,
                                       disconnected
                                           ? "WebSocket disconnected without sending Close frame."
                                           : "WebSocket disconnected",
                                       false, disconnected);
            }
            if (terminal) {
                p::ChannelAckPayload ack;
                ack.channel_id = id;
                ack.kind = frame.type == p::kChannelCancel ? p::kAckCancel : p::kAckTransportClose;
                p::Frame response;
                response.version = p::kVersion;
                response.type = p::kChannelAck;
                p::encode_channel_ack(ack, &response.payload);
                // Stop the producer before acknowledging the peer marker.
                for (auto it = channel_controls_.begin(); it != channel_controls_.end();) {
                    if (p::load_u32_at(it->payload.data()) == id && it->type != p::kChannelAck &&
                        it->type != p::kChannelCancel && it->type != p::kConnectionLifetime)
                        it = channel_controls_.erase(it);
                    else
                        ++it;
                }
                auto owner = connections_.find(id);
                if (owner != connections_.end() && !owner->second.dial_id &&
                    owner->second.transport_disconnected && owner->second.local_outgoing_open &&
                    owner->second.connection_promoted && !owner->second.abandoned &&
                    !owner->second.lifetime_pinned &&
                    (channels_->registry().effective_capabilities() & p::kCapConnectionLifetime)) {
                    // Publish the generation pin before ACK can free the last
                    // transport reservation in the opposite IPC direction.
                    if (!queue_connection_lifetime(id, true))
                        return false;
                    owner->second.lifetime_pinned = true;
                }
                if (!enqueue_channel_control(response))
                    return false;
            }
        } else if (frame.type != p::kChannelData && frame.type != p::kChannelCredit &&
                   frame.type != p::kChannelAck && frame.type != p::kChannelHalfClose)
            return false;
        // The registry validates and drains DATA already in flight when a
        // local cancel or receive quarantine stops delivery. Discarded DATA
        // must still reach the pump so the terminal ACK can retire the owner.
        pump_channels();
        return true;
    }

    static void* free_channel_js_bytes(JSRuntime* runtime, void*, void* pointer, size_t new_size) {
        if (new_size == 0) {
            js_free_rt(runtime, pointer);
            return NULL;
        }
        return NULL;
    }

    static JSValue channel_byte_string_value(JSContext* ctx, const std::string& bytes) {
        std::string utf8;
        utf8.reserve(bytes.size() * 2);
        for (unsigned char byte : bytes) {
            if (byte < 128)
                utf8.push_back(static_cast<char>(byte));
            else {
                utf8.push_back(static_cast<char>(0xc0 | (byte >> 6)));
                utf8.push_back(static_cast<char>(0x80 | (byte & 63)));
            }
        }
        return JS_NewStringLen(ctx, utf8.data(), utf8.size());
    }
    static JSValue channel_http_metadata(JSContext* ctx,
                                         const capsid::protocol::FetchUpgradeResponse& response) {
        JSValue result = JS_NewObject(ctx);
        if (JS_IsException(result))
            return result;
        if (JS_SetPropertyStr(ctx, result, "status", JS_NewUint32(ctx, response.status)) < 0 ||
            JS_SetPropertyStr(ctx, result, "statusText",
                              channel_byte_string_value(ctx, response.status_text)) < 0 ||
            JS_SetPropertyStr(ctx, result, "url",
                              JS_NewStringLen(ctx, response.url.data(), response.url.size())) < 0 ||
            JS_SetPropertyStr(ctx, result, "redirected", JS_NewBool(ctx, response.redirected)) <
                0) {
            JS_FreeValue(ctx, result);
            return JS_EXCEPTION;
        }
        JSValue headers = JS_NewArray(ctx);
        if (JS_IsException(headers)) {
            JS_FreeValue(ctx, result);
            return headers;
        }
        for (size_t index = 0; index < response.headers.size(); ++index) {
            JSValue pair = JS_NewArray(ctx);
            if (JS_IsException(pair) ||
                JS_SetPropertyUint32(
                    ctx, pair, 0, channel_byte_string_value(ctx, response.headers[index].first)) <
                    0 ||
                JS_SetPropertyUint32(
                    ctx, pair, 1, channel_byte_string_value(ctx, response.headers[index].second)) <
                    0) {
                JS_FreeValue(ctx, pair);
                JS_FreeValue(ctx, headers);
                JS_FreeValue(ctx, result);
                return JS_EXCEPTION;
            }
            if (JS_SetPropertyUint32(ctx, headers, static_cast<uint32_t>(index), pair) < 0) {
                JS_FreeValue(ctx, headers);
                JS_FreeValue(ctx, result);
                return JS_EXCEPTION;
            }
        }
        if (JS_SetPropertyStr(ctx, result, "headers", headers) < 0) {
            JS_FreeValue(ctx, result);
            return JS_EXCEPTION;
        }
        return result;
    }

    bool dispatch_connection_event(uint32_t id, ConnectionOwner& owner) {
        // C15 (reference): handlers run CONCURRENTLY — a previous
        // handler's pending promise does not gate the next event. Each
        // dispatch mints its own token (budget per event) and settled()
        // retires by registry lookup; the JS side preserves per-message
        // send order through the dispatch-sequence commit flush.
        if (owner.abandoned) {
            owner.events.clear();
            return true;
        }
        if (owner.proxy_peer)
            return true;
        if (!owner.committed || owner.events.empty())
            return true;
        if (id && owner.fetch_upgrade && !owner.fetch_body && !owner.fetch_accepted &&
            !owner.cancel_requested && !owner.events.front().has_http_response)
            return true;
        if (owner.awaiting_activation) {
            const auto terminal = std::find_if(
                owner.events.begin(), owner.events.end(), [](const ConnectionEvent& event) {
                    return (!event.message && !event.clean) ||
                           (event.type && (std::strcmp(event.type, "disconnect") == 0 ||
                                           std::strcmp(event.type, "failure") == 0));
                });
            if (terminal == owner.events.end())
                return true;
            // Bound messages in their existing native reservations until peer
            // acceptance. A terminal cancels that wait and drops prior data.
            owner.events.erase(owner.events.begin(), terminal);
        }
        ConnectionEvent& event = owner.events.front();
        const uint64_t now = uv_hrtime();
        const uint64_t duration =
            config_.timeout_ms > std::numeric_limits<uint64_t>::max() / 1000000u
                ? std::numeric_limits<uint64_t>::max()
                : config_.timeout_ms * 1000000u;
        const uint64_t deadline = duration > std::numeric_limits<uint64_t>::max() - now
                                      ? std::numeric_limits<uint64_t>::max()
                                      : now + duration;
        std::unique_ptr<RequestToken> allocation(
            new RequestToken(next_token_generation_++, owner.request_id, deadline));
        RequestToken* token = allocation.get();
        token->connection_id = id;
        token->connection_dial_id = id ? 0 : owner.dial_id;
        token->connection_open_event =
            event.type &&
            (std::strcmp(event.type, "open") == 0 || std::strcmp(event.type, "fetchresponse") == 0);
        token->origin_generation = owner.origin_generation;
        token->registered = true;
        token_registry_.emplace(token->generation, token);
        if (token->connection_id != 0 || token->connection_dial_id != 0) {
            ++active_connection_tokens_;
        }
        allocation.release();
        retained_refs_ += 1;
        owner.active_event = token->generation;
        owner.active_message = event.message;
        JSValue bytes = JS_UNDEFINED;
        if (event.message) {
            const size_t size = static_cast<size_t>(event.message->size());
            uint8_t* buffer = static_cast<uint8_t*>(js_malloc(ctx_, size ? size : 1));
            if (!buffer) {
                JS_ThrowOutOfMemory(ctx_);
                return false;
            }
            size_t offset = 0;
            for (const auto& chunk : event.message->chunks()) {
                if (chunk.size())
                    std::memcpy(buffer + offset, chunk.data(), chunk.size());
                offset += chunk.size();
            }
            // ArrayBuffer creation has not taken ownership on failure in
            // this pinned QuickJS. Free the JS-accounted native buffer on
            // that path; once created the ArrayBuffer owns it, including
            // typed-array constructor failure.
            JSValue backing =
                JS_NewArrayBuffer(ctx_, buffer, size, 0, free_channel_js_bytes, NULL, false);
            if (JS_IsException(backing)) {
                js_free(ctx_, buffer);
                return false;
            }
            // This C API calls the pinned constructor directly; unlike a
            // JS call it does not pad optional arguments with undefined.
            JSValue view_arguments[] = {backing, JS_NewInt32(ctx_, 0), JS_UNDEFINED};
            bytes = JS_NewTypedArray(ctx_, 3, view_arguments, JS_TYPED_ARRAY_UINT8);
            JS_FreeValue(ctx_, backing);
            if (JS_IsException(bytes))
                return false;
        }
        JSValue metadata = event.has_http_response
                               ? channel_http_metadata(ctx_, event.http_response)
                               : JS_UNDEFINED;
        if (JS_IsException(metadata)) {
            JS_FreeValue(ctx_, bytes);
            return false;
        }
        JSValue arguments[] = {JS_NewBigUint64(ctx_, token->generation),
                               JS_NewString(ctx_, event.type      ? event.type
                                                  : event.message ? "message"
                                                                  : "close"),
                               bytes,
                               JS_NewBool(ctx_, event.message && event.message->text()),
                               JS_NewUint32(ctx_, event.code),
                               JS_NewStringLen(ctx_, event.reason.data(), event.reason.size()),
                               JS_NewBool(ctx_, event.clean),
                               JS_NewUint32(ctx_, id),
                               metadata};
        RequestToken* previous = current_token_;
        current_token_ = token;
        const bool called = call_bridge(owner.callback, 9, arguments);
        current_token_ = previous;
        for (auto argument : arguments)
            JS_FreeValue(ctx_, argument);
        owner.events.pop_front();
        return called;
    }

    bool stop_native_proxy(uint32_t id) {
        namespace p = capsid::protocol;
        auto found = connections_.find(id);
        if (found == connections_.end())
            return true;
        const uint32_t ids[] = {id, found->second.proxy_peer};
        for (uint32_t current : ids) {
            auto item = connections_.find(current);
            if (item == connections_.end() || item->second.proxy_stopped)
                continue;
            auto& owner = item->second;
            owner.proxy_stopped = true;
            owner.abandoned = true;
            owner.local_outgoing_open = false;
            owner.events.clear();
            owner.withheld_credit = 0;
            capsid::ChannelEntry entry;
            if (!owner.cancel_requested && channels_->registry().find(current, &entry) &&
                (entry.phase == capsid::ChannelPhase::Open ||
                 entry.phase == capsid::ChannelPhase::Closing)) {
                if (!cancel_channel_resource(current, p::kCancelLocal))
                    return false;
                owner.cancel_requested = true;
            }
            close_connection_resources(current, owner);
        }
        return true;
    }

    bool pump_native_proxies() {
        namespace p = capsid::protocol;
        for (auto& item : connections_) {
            auto& owner = item.second;
            if (!owner.proxy_peer || owner.proxy_stopped || owner.active_event)
                continue;
            auto peer = connections_.find(owner.proxy_peer);
            if (peer == connections_.end()) {
                if (!stop_native_proxy(item.first))
                    return false;
                continue;
            }
            while (!owner.events.empty()) {
                auto& event = owner.events.front();
                if (event.message) {
                    std::string error;
                    if (!channels_->forward_message(owner.proxy_peer, event.message, &error)) {
                        if (error == "channel send budget exceeded")
                            break;
                        if (!stop_native_proxy(item.first))
                            return false;
                        break;
                    }
                } else if (!event.clean) {
                    if (!stop_native_proxy(item.first))
                        return false;
                    break;
                } else {
                    capsid::ChannelEntry entry;
                    if (!peer->second.proxy_send_closed &&
                        channels_->registry().find(owner.proxy_peer, &entry) &&
                        (entry.phase == capsid::ChannelPhase::Open ||
                         entry.phase == capsid::ChannelPhase::Closing) &&
                        !entry.direction[1].close_sent) {
                        p::ChannelClosePayload close;
                        close.channel_id = owner.proxy_peer;
                        close.close_kind = p::kCloseInitiated;
                        close.code = event.code == 1005 ? 0 : event.code;
                        close.flags = close.code ? p::kCloseFlagCodePresent : 0;
                        close.reason = event.reason;
                        p::Frame frame;
                        frame.version = p::kVersion;
                        frame.type = p::kChannelClose;
                        if (!p::encode_channel_close(close, &frame.payload) ||
                            !enqueue_channel_control(frame))
                            return false;
                        peer->second.proxy_send_closed = true;
                        peer->second.local_outgoing_open = false;
                    }
                }
                owner.events.pop_front();
            }
        }
        return true;
    }

    bool native_proxy_peer_live(const ConnectionOwner& owner) const {
        if (!owner.proxy_peer || owner.proxy_stopped)
            return false;
        const auto peer = connections_.find(owner.proxy_peer);
        return peer != connections_.end() &&
               (!peer->second.events.empty() || channels_->has_pending_send(owner.proxy_peer) ||
                channels_->registry().find(owner.proxy_peer, nullptr));
    }

    void pump_channels() {
        if (!channels_ || channel_pump_active_ || shutting_down_)
            return;
        channel_pump_active_ = true;
        struct Reset {
            bool& value;
            ~Reset() { value = false; }
        } reset{channel_pump_active_};
        std::string error;
        for (auto& item : pending_connections_) {
            auto& owner = item.second;
            if (owner.handshake.payload.empty())
                continue;
            if (!channels_->transmit(owner.handshake, channel_writer, this, &error)) {
                if (!error.empty()) {
                    enter_poison("channel OPEN sequence");
                    return;
                }
                break;
            }
            std::vector<uint8_t>().swap(owner.handshake.payload);
        }
        for (auto& item : connections_) {
            auto& owner = item.second;
            if (owner.committed || owner.dial_id)
                continue;
            auto response = responses_.find(owner.request_id);
            if (response == responses_.end() || response->second.phase != ResponsePhase::kOpen)
                continue;
            RequestToken* http_token = response->second.token;
            const bool had_root_wait_until = config_.module_worker_present &&
                                             (candidate_tail_groups_.contains(owner.request_id) ||
                                              published_tail_groups_.contains(owner.request_id));
            const size_t handshake_wire_size =
                capsid::protocol::kHeaderSize + owner.handshake.payload.size();
            const TailAdmissionResult tail_res = admit_or_publish_tail_before_terminal(
                owner.request_id, response->second, handshake_wire_size, true, true);
            if (tail_res == TailAdmissionResult::kDeferBackpressure ||
                tail_res == TailAdmissionResult::kStep1PublishedOnly) {
                continue;
            }
            if (!channels_->transmit(owner.handshake, channel_writer, this, &error)) {
                if (!error.empty()) {
                    enter_poison("channel upgrade sequence");
                    return;
                }
                continue;
            }
            capsid::ChannelAuthority authority; // immutable User origin
            channels_->register_authority(item.first, authority);
            owner.committed = true;
            if (had_root_wait_until && http_token != NULL) {
                // Branch B dual ownership split (module-worker-runtime.md §4.3):
                // allocate an independent conn_origin_token (generation_C != generation_T)
                // so connection events/resources never collide with the root tail token.
                RequestToken* conn_origin =
                    acquire_token(next_token_generation_++, owner.request_id, 0);
                conn_origin->registered = true;
                token_registry_[conn_origin->generation] = conn_origin;
                retained_refs_ += 1;
                conn_origin->connection_id = item.first;
                ++active_connection_tokens_;
                conn_origin->origin_generation = conn_origin->generation;
                conn_origin->connection_event_settled = false;
                conn_origin->deadline_ns = 0;

                http_token->upgrade_source_channel = 0;
                owner.handshake_origin_generation = http_token->generation;
                owner.has_handshake_origin_generation = true;
                owner.origin_generation = conn_origin->generation;
                retain_token(conn_origin);
                owner.origin_token = conn_origin;
                RequestToken* old_coupling = owner.coupling_token;
                retain_token(conn_origin);
                owner.coupling_token = conn_origin;
                if (old_coupling != NULL) {
                    release_token(old_coupling);
                }
            }
            if (tail_res == TailAdmissionResult::kPublishedWithHttp) {
                on_tail_http_terminal_committed(owner.request_id, http_token);
            }
            RequestToken* previous = current_token_;
            current_token_ = response->second.token;
            JSValue value = JS_NewUint32(ctx_, item.first);
            JSValue result = JS_Call(ctx_, owner.resolve, JS_UNDEFINED, 1, &value);
            JS_FreeValue(ctx_, value);
            JS_FreeValue(ctx_, result);
            current_token_ = previous;
            JS_FreeValue(ctx_, owner.resolve);
            owner.resolve = JS_UNDEFINED;
            JS_FreeValue(ctx_, owner.reject);
            owner.reject = JS_UNDEFINED;
            std::vector<uint8_t>().swap(owner.handshake.payload);
            erase_response(response);
            remember_terminal(owner.request_id);
        }
        if (!pump_native_proxies()) {
            enter_poison("native proxy control budget exceeded");
            return;
        }
        for (auto it = channel_controls_.begin(); it != channel_controls_.end();) {
            const uint32_t id = capsid::protocol::load_u32_at(it->payload.data());
            if (it->type == capsid::protocol::kChannelClose && channels_->has_pending_send(id)) {
                ++it;
                continue;
            }
            if (it->type == capsid::protocol::kChannelCancel && !id) {
                capsid::protocol::ChannelCancelPayload cancel;
                capsid::protocol::decode_channel_cancel(it->payload.data(), it->payload.size(),
                                                        &cancel, &error);
                auto pending = pending_connections_.find(cancel.dial_id);
                if (pending != pending_connections_.end() &&
                    !pending->second.handshake.payload.empty())
                    break;
            }
            error.clear();
            if (!channels_->transmit(*it, channel_writer, this, &error)) {
                if (!error.empty()) {
                    enter_poison("channel control sequence");
                    return;
                }
                break;
            }
            if (it->type == capsid::protocol::kChannelAck) {
                capsid::protocol::ChannelAckPayload ack;
                capsid::protocol::decode_channel_ack(it->payload.data(), it->payload.size(), &ack,
                                                     &error);
                if (ack.kind == capsid::protocol::kAckDialResult) {
                    if (ack.channel_id)
                        connections_.at(ack.channel_id).committed = true;
                    else if (pending_connections_.count(ack.dial_id))
                        pending_connections_.at(ack.dial_id).committed = true;
                }
            } else if (it->type == capsid::protocol::kChannelCancel && !id) {
                capsid::protocol::ChannelCancelPayload cancel;
                capsid::protocol::decode_channel_cancel(it->payload.data(), it->payload.size(),
                                                        &cancel, &error);
                auto pending = pending_connections_.find(cancel.dial_id);
                if (pending != pending_connections_.end() && !pending->second.close_event_queued) {
                    ConnectionEvent event;
                    event.type = "failure";
                    event.code = 1006;
                    event.clean = false;
                    event.reason = "WebSocket connection cancelled";
                    pending->second.events.push_back(std::move(event));
                    pending->second.committed = true;
                    pending->second.close_event_queued = true;
                }
            }
            it = channel_controls_.erase(it);
        }
        for (size_t quantum = 0; quantum < 32; ++quantum) {
            error.clear();
            const size_t reserve = std::min<size_t>(4096, config_.max_queued_bytes / 4);
            const size_t capacity = wire_payload_capacity();
            if (capacity < reserve + 4)
                break;
            if (!channels_->transmit_fragment(channel_writer, this, &error,
                                              capacity - reserve - 4)) {
                if (!error.empty())
                    enter_poison("channel DATA sequence");
                break;
            }
        }
        for (auto& item : connections_) {
            auto& owner = item.second;
            if (!owner.proxy_peer || owner.proxy_stopped || !owner.withheld_credit ||
                !owner.events.empty() || channels_->has_pending_send(owner.proxy_peer))
                continue;
            capsid::ChannelEntry entry;
            if (channels_->registry().find(item.first, &entry) && !entry.direction[1].close_sent &&
                !return_fetch_credit(item.first, owner.withheld_credit)) {
                enter_poison("native proxy credit control budget exceeded");
                return;
            }
            owner.withheld_credit = 0;
        }
        for (auto it = connections_.begin(); it != connections_.end();) {
            auto& owner = it->second;
            capsid::ChannelEntry entry;
            if (!channels_->registry().find(it->first, &entry) ||
                (entry.direction[0].close_sent && entry.direction[1].close_sent))
                close_connection_resources(it->first, owner);
            if (!dispatch_connection_event(it->first, owner)) {
                enter_poison("connection event allocation failed");
                return;
            }
            if (owner.committed && !owner.active_event && owner.events.empty() &&
                !(owner.transport_disconnected && owner.local_outgoing_open) &&
                !owner.lifetime_pinned && !native_proxy_peer_live(owner) &&
                !connection_http_request_active(owner) &&
                !channels_->registry().find(it->first, NULL)) {
                JS_FreeValue(ctx_, owner.callback);
                cancel_binding_calls_for_owner(owner.request_id, owner.origin_generation);
                release_coupling(owner);
                release_origin_token(owner);
                it = connections_.erase(it);
            } else
                ++it;
        }
        for (auto it = pending_connections_.begin(); it != pending_connections_.end();) {
            auto& owner = it->second;
            if (!channels_->registry().pending_dial(it->first))
                close_connection_resources(0, owner);
            if (!dispatch_connection_event(0, owner)) {
                enter_poison("dial event allocation failed");
                return;
            }
            if (owner.committed && !owner.active_event && owner.events.empty() &&
                !connection_http_request_active(owner) &&
                !channels_->registry().pending_dial(it->first)) {
                JS_FreeValue(ctx_, owner.callback);
                it = pending_connections_.erase(it);
            } else
                ++it;
        }
    }

    void expire_connection_events() {
        if (connections_.empty() && active_connection_tokens_ == 0)
            return;
        const uint64_t now = uv_hrtime();
        for (auto& item : connections_) {
            auto& owner = item.second;
            if (!owner.committed || !owner.awaiting_activation || owner.abandoned ||
                !owner.coupling_token || !owner.coupling_deadline_ns ||
                now < owner.coupling_deadline_ns)
                continue;
            owner.coupling_deadline_ns = 0;
            // Allow the pending JS cleanup jobs to run after the deadline.
            // The transport is cancelled below; its capabilities are not
            // promoted into an accepted application connection.
            owner.coupling_token->deadline_ns = 0;
            if (interrupted_request_id_ == owner.request_id)
                interrupted_request_id_ = 0;
            if (channels_->registry().find(item.first, nullptr) && !owner.cancel_requested) {
                if (!cancel_channel_resource(item.first, capsid::protocol::kCancelTimeout)) {
                    enter_poison("coupling timeout control budget exceeded");
                    return;
                }
                owner.cancel_requested = true;
            }
            // A buffered clean Close must not hide expiry. Replace it with
            // an internal failure that wakes the coupling wait; application
            // callbacks remain suppressed until a successful activation.
            owner.events.clear();
            ConnectionEvent event;
            event.type = "failure";
            event.code = 1006;
            event.clean = false;
            event.reason = "WebSocket peer acceptance deadline exceeded";
            owner.events.push_back(std::move(event));
            owner.close_event_queued = true;
        }
        if (active_connection_tokens_ == 0)
            return;
        for (auto& item : token_registry_) {
            RequestToken* token = item.second;
            if ((!token->connection_id && !token->connection_dial_id) || token->terminal ||
                !token->deadline_ns || now < token->deadline_ns)
                continue;
            token->terminal = true;
            token->deadline_ns = 0;
            token->last_reclaim_refs_ = token->refs;
            token->reclaim_grace = true;
            request_reclaim(token);
            cancel_binding_calls_for_owner(token->request_id, io_context_identity(token));
            if (token->connection_id &&
                !cancel_channel_resource(token->connection_id, capsid::protocol::kCancelTimeout))
                enter_poison("channel event timeout");
            if (interrupted_request_id_ == token->request_id)
                interrupted_request_id_ = 0;
        }
    }

    void clear_connections() {
        channel_controls_.clear();
        for (auto& item : connections_) {
            close_connection_resources(item.first, item.second);
            JS_FreeValue(ctx_, item.second.callback);
            JS_FreeValue(ctx_, item.second.resolve);
            JS_FreeValue(ctx_, item.second.reject);
            release_coupling(item.second);
            release_origin_token(item.second);
        }
        connections_.clear();
        for (auto& item : pending_connections_) {
            close_connection_resources(0, item.second);
            JS_FreeValue(ctx_, item.second.callback);
        }
        pending_connections_.clear();
        if (active_connection_tokens_ == 0)
            return;
        std::vector<uint64_t> candidates;
        candidates.reserve(active_connection_tokens_);
        for (const auto& item : token_registry_) {
            const RequestToken* token = item.second;
            if (token->connection_id || token->connection_dial_id)
                candidates.push_back(item.first);
        }
        for (uint64_t generation : candidates) {
            auto found = token_registry_.find(generation);
            if (found != token_registry_.end())
                retire_connection_token(found->second);
        }
    }

    static JSValue js_install_bridge(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        if (!g_worker || argc < 8) {
            return JS_ThrowInternalError(ctx, "invalid Capsid bridge installation");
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
                return JS_ThrowTypeError(ctx, "Capsid request bridge entries must be functions");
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
            load_field("nativeGetReader", &g_worker->native_stream_get_reader_);
            load_field("nativeRead", &g_worker->native_stream_read_);
            load_field("readableStreamProto", &g_worker->readable_stream_proto_);
            load_field("wrappedStreamGetReader", &g_worker->wrapped_stream_get_reader_);
            load_field("defaultReaderProto", &g_worker->default_reader_proto_);
            load_field("wrappedReaderRead", &g_worker->wrapped_reader_read_);
            load_field("closeEventSources", &g_worker->close_event_sources_);
            load_field("clearUserTimingScope", &g_worker->clear_user_timing_scope_);
            if (JS_IsObject(g_worker->fetch_channel_stream_state_)) {
                size_t flag_size = 0;
                uint8_t* ptr =
                    JS_GetUint8Array(ctx, &flag_size, g_worker->fetch_channel_stream_state_);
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
        JSValue symbol_species = JS_IsObject(symbol_ctor)
                                     ? JS_GetPropertyStr(ctx, symbol_ctor, "species")
                                     : JS_UNDEFINED;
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
            if (JS_GetOwnProperty(ctx, &hi_desc, function_proto,
                                  g_worker->atom_symbol_has_instance_) == 1) {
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

    static JSValue js_install_binding_bridge(JSContext* ctx, JSValueConst, int argc,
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
    static JSValue js_bridge_forbidden(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        (void)argc;
        (void)argv;
        return JS_ThrowInternalError(
            ctx, "the Capsid request bridge is unavailable in the Binding Runtime");
    }

    static JSValue js_request_credit(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        uint64_t id = 0;
        uint32_t credit = 0;
        if (!g_worker || argc < 2 || JS_ToBigUint64(ctx, &id, argv[0]) ||
            JS_ToUint32(ctx, &credit, argv[1]) || id == 0 || credit == 0) {
            return JS_EXCEPTION;
        }
        if (!g_worker->require_active_request(ctx, id, true, false, "js_request_credit")) {
            return JS_EXCEPTION;
        }
        ResponseMap::iterator state = g_worker->responses_.find(id);
        if (state == g_worker->responses_.end() ||
            state->second.request_credit > g_worker->config_.initial_window ||
            credit > g_worker->config_.initial_window - state->second.request_credit) {
            return JS_ThrowRangeError(ctx, "invalid request credit update");
        }
        state->second.request_credit += credit;
        g_worker->send_window_update(id, credit);
        return JS_UNDEFINED;
    }

    static bool encode_response_head_from_bag(JSContext* ctx, uint64_t id, uint32_t status,
                                              JSValueConst status_text_value,
                                              const capsid::HeaderBagData* bag,
                                              bool reserve_fixed_slot,
                                              capsid::protocol::Frame* frame) {
        if (!frame || !bag) {
            return false;
        }
        frame->type = capsid::protocol::kResponseHead;
        frame->flags = 0;
        frame->request_id = id;
        frame->payload.clear();
        const size_t base_max = g_worker->config_.max_header_bytes;
        const size_t max_bytes =
            reserve_fixed_slot && base_max <= std::numeric_limits<size_t>::max() - sizeof(uint32_t)
                ? base_max + sizeof(uint32_t)
                : base_max;
        const size_t fixed_prefix = sizeof(uint16_t) + (reserve_fixed_slot ? sizeof(uint32_t) : 0);
        if (fixed_prefix > max_bytes) {
            return false;
        }
        size_t status_len = 0;
        const char* status_text = JS_ToCStringLen(ctx, &status_len, status_text_value);
        if (!status_text) {
            return false;
        }
        const size_t wire_count = bag->wire_count();
        if (status_len > std::numeric_limits<uint16_t>::max() ||
            wire_count > std::numeric_limits<uint16_t>::max() ||
            status_len + sizeof(uint16_t) + sizeof(uint16_t) > max_bytes - fixed_prefix) {
            JS_FreeCString(ctx, status_text);
            return false;
        }
        size_t total_size = fixed_prefix + sizeof(uint16_t) + status_len + sizeof(uint16_t);
        const size_t overhead = sizeof(uint16_t) + sizeof(uint32_t);
        for (size_t i = 0; i < bag->entries.size(); ++i) {
            const capsid::HeaderBagData::Entry& e = bag->entries[i];
            const capsid::HeaderSlice key = bag->key_view(e);
            if (key == "set-cookie") {
                continue;
            }
            const capsid::HeaderSlice val = bag->val_view(e);
            if (key.size() > std::numeric_limits<uint16_t>::max() ||
                val.size() > std::numeric_limits<uint32_t>::max() ||
                key.size() > max_bytes - total_size ||
                overhead > max_bytes - total_size - key.size() ||
                val.size() > max_bytes - total_size - key.size() - overhead) {
                JS_FreeCString(ctx, status_text);
                return false;
            }
            total_size += overhead + key.size() + val.size();
        }
        static const size_t kSetCookieLen = 10;
        for (size_t c = 0; c < bag->cookies.size(); ++c) {
            const std::string& cookie = bag->cookies[c];
            if (cookie.size() > std::numeric_limits<uint32_t>::max() ||
                kSetCookieLen > max_bytes - total_size ||
                overhead > max_bytes - total_size - kSetCookieLen ||
                cookie.size() > max_bytes - total_size - kSetCookieLen - overhead) {
                JS_FreeCString(ctx, status_text);
                return false;
            }
            total_size += overhead + kSetCookieLen + cookie.size();
        }
        frame->payload.resize(total_size);
        uint8_t* dst = frame->payload.data();
        capsid::protocol::store_u16(dst, static_cast<uint16_t>(status));
        dst += sizeof(uint16_t);
        if (reserve_fixed_slot) {
            capsid::protocol::store_u32(dst, 0);
            dst += sizeof(uint32_t);
        }
        capsid::protocol::store_u16(dst, static_cast<uint16_t>(status_len));
        dst += sizeof(uint16_t);
        if (status_len != 0) {
            std::memcpy(dst, status_text, status_len);
            dst += status_len;
        }
        JS_FreeCString(ctx, status_text);
        capsid::protocol::store_u16(dst, static_cast<uint16_t>(wire_count));
        dst += sizeof(uint16_t);
        for (size_t i = 0; i < bag->entries.size(); ++i) {
            const capsid::HeaderBagData::Entry& e = bag->entries[i];
            const capsid::HeaderSlice key = bag->key_view(e);
            if (key == "set-cookie") {
                continue;
            }
            const capsid::HeaderSlice val = bag->val_view(e);
            capsid::protocol::store_u16(dst, static_cast<uint16_t>(key.size()));
            dst += sizeof(uint16_t);
            if (key.size() != 0) {
                std::memcpy(dst, key.data(), key.size());
                dst += key.size();
            }
            capsid::protocol::store_u32(dst, static_cast<uint32_t>(val.size()));
            dst += sizeof(uint32_t);
            if (val.size() != 0) {
                std::memcpy(dst, val.data(), val.size());
                dst += val.size();
            }
        }
        for (size_t c = 0; c < bag->cookies.size(); ++c) {
            const std::string& cookie = bag->cookies[c];
            capsid::protocol::store_u16(dst, static_cast<uint16_t>(kSetCookieLen));
            dst += sizeof(uint16_t);
            std::memcpy(dst, "set-cookie", kSetCookieLen);
            dst += kSetCookieLen;
            capsid::protocol::store_u32(dst, static_cast<uint32_t>(cookie.size()));
            dst += sizeof(uint32_t);
            if (!cookie.empty()) {
                std::memcpy(dst, cookie.data(), cookie.size());
                dst += cookie.size();
            }
        }
        return true;
    }

    // Encodes ResponseHead from either flat [k0, v0, ...] arrays (HTTP hot path)
    // or nested [[k, v], ...] pair arrays (101 upgrades) into `frame`.
    static bool encode_response_head(JSContext* ctx, uint64_t id, uint32_t status,
                                     JSValueConst status_text_value, JSValueConst headers_value,
                                     bool flat_headers, bool reserve_fixed_slot,
                                     capsid::protocol::Frame* frame) {
        if (!frame) {
            return false;
        }
        if (const capsid::HeaderBagData* bag = capsid::get_header_bag(ctx, headers_value)) {
            return encode_response_head_from_bag(ctx, id, status, status_text_value, bag,
                                                 reserve_fixed_slot, frame);
        }
        frame->type = capsid::protocol::kResponseHead;
        frame->flags = 0;
        frame->request_id = id;
        frame->payload.clear();
        const size_t base_max = g_worker->config_.max_header_bytes;
        const size_t max_bytes =
            reserve_fixed_slot && base_max <= std::numeric_limits<size_t>::max() - sizeof(uint32_t)
                ? base_max + sizeof(uint32_t)
                : base_max;
        capsid::protocol::append_u16(&frame->payload, static_cast<uint16_t>(status));
        if (reserve_fixed_slot) {
            frame->payload.resize(frame->payload.size() + sizeof(uint32_t), 0);
        }
        if (frame->payload.size() > max_bytes) {
            return false;
        }
        size_t status_len = 0;
        const char* status_text = JS_ToCStringLen(ctx, &status_len, status_text_value);
        if (!status_text) {
            return false;
        }
        if (status_len > std::numeric_limits<uint16_t>::max() ||
            status_len + sizeof(uint16_t) > max_bytes - frame->payload.size()) {
            JS_FreeCString(ctx, status_text);
            return false;
        }
        append_string16(&frame->payload, reinterpret_cast<const uint8_t*>(status_text), status_len);
        JS_FreeCString(ctx, status_text);

        uint32_t raw_len = 0;
        JSValue length_value = JS_GetPropertyStr(ctx, headers_value, "length");
        if (JS_ToUint32(ctx, &raw_len, length_value)) {
            JS_FreeValue(ctx, length_value);
            return false;
        }
        JS_FreeValue(ctx, length_value);
        if (flat_headers && (raw_len & 1u) != 0) {
            return false;
        }
        const uint32_t count = flat_headers ? (raw_len >> 1) : raw_len;
        if (count > std::numeric_limits<uint16_t>::max() ||
            sizeof(uint16_t) > max_bytes - frame->payload.size()) {
            return false;
        }
        capsid::protocol::append_u16(&frame->payload, static_cast<uint16_t>(count));
        const size_t overhead = sizeof(uint16_t) + sizeof(uint32_t);
        const uint32_t step = flat_headers ? 2u : 1u;
        for (uint32_t i = 0; i < raw_len; i += step) {
            JSValue name_value;
            JSValue value_value;
            if (flat_headers) {
                name_value = JS_GetPropertyUint32(ctx, headers_value, i);
                value_value = JS_GetPropertyUint32(ctx, headers_value, i + 1);
            } else {
                JSValue pair = JS_GetPropertyUint32(ctx, headers_value, i);
                name_value = JS_GetPropertyUint32(ctx, pair, 0);
                value_value = JS_GetPropertyUint32(ctx, pair, 1);
                JS_FreeValue(ctx, pair);
            }
            size_t name_len = 0;
            const char* name = JS_ToCStringLen(ctx, &name_len, name_value);
            size_t value_len = 0;
            const char* value = name ? JS_ToCStringLen(ctx, &value_len, value_value) : NULL;
            JS_FreeValue(ctx, value_value);
            JS_FreeValue(ctx, name_value);
            if (!name || !value || name_len > std::numeric_limits<uint16_t>::max() ||
                value_len > std::numeric_limits<uint32_t>::max() ||
                frame->payload.size() > max_bytes || name_len > max_bytes - frame->payload.size() ||
                overhead > max_bytes - frame->payload.size() - name_len ||
                value_len > max_bytes - frame->payload.size() - name_len - overhead) {
                if (value)
                    JS_FreeCString(ctx, value);
                if (name)
                    JS_FreeCString(ctx, name);
                return false;
            }
            append_string16(&frame->payload, reinterpret_cast<const uint8_t*>(name), name_len);
            append_string32(&frame->payload, reinterpret_cast<const uint8_t*>(value), value_len);
            JS_FreeCString(ctx, value);
            JS_FreeCString(ctx, name);
        }
        return frame->payload.size() <= max_bytes;
    }

    static bool decode_single_shot_body(JSContext* ctx, JSValueConst body_value,
                                        const uint8_t** body_bytes_out, size_t* body_size_out,
                                        const char** body_text_out,
                                        std::vector<uint8_t>* normalized_body) {
        *body_bytes_out = NULL;
        *body_size_out = 0;
        *body_text_out = NULL;
        if (JS_IsNull(body_value) || JS_IsUndefined(body_value)) {
            return true;
        }
        if (JS_IsString(body_value)) {
            size_t size = 0;
            const char* text = JS_ToCStringLen(ctx, &size, body_value);
            if (!text) {
                return false;
            }
            *body_text_out = text;
            *body_size_out = size;
            const uint8_t* bytes = reinterpret_cast<const uint8_t*>(text);
            // JS_ToCStringLen preserves unmatched UTF-16 surrogate code points as
            // three-byte UTF-8 encodings; Fetch requires U+FFFD replacement.
            const size_t surrogate_search_size = size > 2 ? size - 2 : 0;
            size_t search_offset = 0;
            while (search_offset < surrogate_search_size) {
                const void* found =
                    std::memchr(bytes + search_offset, 0xed, surrogate_search_size - search_offset);
                if (!found) {
                    break;
                }
                const size_t i = static_cast<const uint8_t*>(found) - bytes;
                if (bytes[i] == 0xed && bytes[i + 1] >= 0xa0 && bytes[i + 1] <= 0xbf &&
                    bytes[i + 2] >= 0x80 && bytes[i + 2] <= 0xbf) {
                    if (normalized_body->empty()) {
                        normalized_body->assign(bytes, bytes + size);
                    }
                    (*normalized_body)[i] = 0xef;
                    (*normalized_body)[i + 1] = 0xbf;
                    (*normalized_body)[i + 2] = 0xbd;
                }
                search_offset = i + 1;
            }
            *body_bytes_out = normalized_body->empty() ? bytes : &(*normalized_body)[0];
            return true;
        }
        *body_bytes_out = JS_GetUint8Array(ctx, body_size_out, body_value);
        return true;
    }

    static JSValue finish_single_shot_response(JSContext* ctx, uint64_t id, ResponseState* state,
                                               const uint8_t* body_bytes, size_t body_size,
                                               const char* body_text, bool settle) {
        if (body_bytes != NULL && body_size > 0) {
            size_t fast_sent = 0;
            const EnqueueResult result =
                g_worker->queue_response_bytes_fast(id, body_bytes, body_size, state, &fast_sent);
            if (result == EnqueueResult::kFatal) {
                if (body_text) {
                    JS_FreeCString(ctx, body_text);
                }
                return JS_ThrowInternalError(ctx, "response output is wedged");
            }
            if (result == EnqueueResult::kWouldBlock) {
                PendingWrite pending;
                pending.data.assign(body_bytes + fast_sent, body_bytes + body_size);
                pending.offset = 0;
                pending.size = pending.data.size();
                pending.resolve = JS_UNDEFINED;
                pending.reject = JS_UNDEFINED;
                state->pending.push_back(std::move(pending));
                g_worker->enqueue_pump(id);
            }
        }
        if (body_text) {
            JS_FreeCString(ctx, body_text);
        }
        TerminalPending terminal;
        terminal.kind = TerminalPending::Kind::kResponseEnd;
        terminal.error_flags = 0;
        g_worker->queue_terminal_or_defer(id, terminal);
        if (settle && !g_worker->settle_request(id)) {
            return JS_ThrowInternalError(ctx, "cannot settle unknown request");
        }
        return JS_UNDEFINED;
    }

    static JSValue finish_response_write(JSContext* ctx, uint64_t id, ResponseState* state,
                                         const uint8_t* bytes, size_t size) {
        // Contract #3: pressure must never raise RangeError. The blocked path
        // returns a promise while the bytes await credit / wire space; the
        // unblocked path returns undefined without allocating a promise (E13a).
        size_t fast_sent = 0;
        const EnqueueResult result =
            g_worker->queue_response_bytes_fast(id, bytes, size, state, &fast_sent);
        if (result == EnqueueResult::kQueued) {
            return JS_UNDEFINED;
        }
        if (result == EnqueueResult::kFatal) {
            return JS_ThrowInternalError(ctx, "response output is wedged");
        }
        JSValue resolving[2];
        JSValue promise = JS_NewPromiseCapability(ctx, resolving);
        if (JS_IsException(promise)) {
            return promise;
        }
        PendingWrite pending;
        pending.data.assign(bytes + fast_sent, bytes + size);
        pending.offset = 0;
        pending.size = pending.data.size();
        pending.resolve = resolving[0];
        pending.reject = resolving[1];
        state->pending.push_back(std::move(pending));
        g_worker->enqueue_pump(id);
        g_worker->pump_one(id);
        return promise;
    }

    static JSValue js_response_head(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        uint64_t id = 0;
        uint32_t status = 0;
        if (!g_worker || argc < 4 || JS_ToBigUint64(ctx, &id, argv[0]) ||
            JS_ToUint32(ctx, &status, argv[1]) || id == 0 || status > 999) {
            return JS_EXCEPTION;
        }
        if (!g_worker->require_active_request(ctx, id, true, false, "js_response_head")) {
            return JS_EXCEPTION;
        }
        ResponseMap::iterator head_state = g_worker->responses_.find(id);
        if (head_state == g_worker->responses_.end()) {
            return JS_UNDEFINED;
        }
        head_state->second.t_head_ns = g_worker->diag_enabled_ ? uv_hrtime() : 0;
        capsid::protocol::Frame& head = g_worker->head_frame_scratch_;
        if (!encode_response_head(ctx, id, status, argv[2], argv[3], true, false, &head) ||
            !g_worker->queue_response_head(head, &head_state->second)) {
            return JS_ThrowInternalError(ctx, "response head encoding failed");
        }
        return JS_UNDEFINED;
    }

    // Ordinary single-shot response for non-streamed bodies. This is kept
    // separate from js_response_fixed so the high-volume large-body path
    // retains its original head-first pipeline and has no fixed-body branch.
    static JSValue js_response_final(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        uint64_t id = 0;
        uint32_t status = 0;
        if (!g_worker || argc < 5 || JS_ToBigUint64(ctx, &id, argv[0]) ||
            JS_ToUint32(ctx, &status, argv[1]) || id == 0 || status > 999) {
            return JS_EXCEPTION;
        }
        bool settle = false;
        if (argc >= 6) {
            const int flag = JS_ToBool(ctx, argv[5]);
            if (flag < 0) {
                return JS_EXCEPTION;
            }
            settle = flag != 0;
        }
        if (!g_worker->require_active_request(ctx, id, true, false, "js_response_final")) {
            return JS_EXCEPTION;
        }
        ResponseMap::iterator state = g_worker->responses_.find(id);
        if (state == g_worker->responses_.end()) {
            return JS_UNDEFINED;
        }
        state->second.t_head_ns = g_worker->diag_enabled_ ? uv_hrtime() : 0;
        capsid::protocol::Frame& head = g_worker->head_frame_scratch_;
        if (!encode_response_head(ctx, id, status, argv[2], argv[3], true, false, &head) ||
            !g_worker->queue_response_head(head, &state->second)) {
            return JS_ThrowInternalError(ctx, "response head encoding failed");
        }
        size_t body_size = 0;
        const uint8_t* body_bytes = NULL;
        const char* body_text = NULL;
        std::vector<uint8_t> normalized_body;
        if (!decode_single_shot_body(ctx, argv[4], &body_bytes, &body_size, &body_text,
                                     &normalized_body)) {
            return JS_EXCEPTION;
        }
        return finish_single_shot_response(ctx, id, &state->second, body_bytes, body_size,
                                           body_text, settle);
    }

    // Bounded single-shot response. The JS bootstrap calls this entry only
    // when its representation proves the body may fit the fixed-response
    // bound; native still checks the exact encoded byte count.
    static JSValue js_response_fixed(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        uint64_t id = 0;
        uint32_t status = 0;
        if (!g_worker || argc < 5 || JS_ToBigUint64(ctx, &id, argv[0]) ||
            JS_ToUint32(ctx, &status, argv[1]) || id == 0 || status > 999) {
            return JS_EXCEPTION;
        }
        bool settle = false;
        if (argc >= 6) {
            const int flag = JS_ToBool(ctx, argv[5]);
            if (flag < 0) {
                return JS_EXCEPTION;
            }
            settle = flag != 0;
        }
        if (!g_worker->require_active_request(ctx, id, true, false, "js_response_final")) {
            return JS_EXCEPTION;
        }
        ResponseMap::iterator state = g_worker->responses_.find(id);
        if (state == g_worker->responses_.end()) {
            return JS_UNDEFINED;
        }
        state->second.t_head_ns = g_worker->diag_enabled_ ? uv_hrtime() : 0;
        capsid::protocol::Frame& head = g_worker->head_frame_scratch_;
        if (!encode_response_head(ctx, id, status, argv[2], argv[3], true, true, &head)) {
            return JS_ThrowInternalError(ctx, "response head encoding failed");
        }
        size_t body_size = 0;
        const uint8_t* body_bytes = NULL;
        const char* body_text = NULL;
        std::vector<uint8_t> normalized_body;
        if (!decode_single_shot_body(ctx, argv[4], &body_bytes, &body_size, &body_text,
                                     &normalized_body)) {
            return JS_EXCEPTION;
        }
        const bool fixed_body =
            body_size <= capsid::protocol::kMaxFixedBodySize && body_size <= state->second.credit;
        if (fixed_body) {
            if (head.payload.size() > g_worker->config_.max_header_bytes) {
                if (body_text) {
                    JS_FreeCString(ctx, body_text);
                }
                return JS_ThrowInternalError(ctx, "response head encoding failed");
            }
            head.flags = capsid::protocol::kFlagResponseFixedBody;
            const uint32_t size = static_cast<uint32_t>(body_size);
            head.payload[2] = static_cast<uint8_t>(size);
            head.payload[3] = static_cast<uint8_t>(size >> 8);
            head.payload[4] = static_cast<uint8_t>(size >> 16);
            head.payload[5] = static_cast<uint8_t>(size >> 24);
        } else {
            head.payload.erase(head.payload.begin() + 2, head.payload.begin() + 6);
            if (head.payload.size() > g_worker->config_.max_header_bytes) {
                if (body_text) {
                    JS_FreeCString(ctx, body_text);
                }
                return JS_ThrowInternalError(ctx, "response head encoding failed");
            }
        }
        if (!g_worker->queue_response_head(head, &state->second)) {
            if (body_text) {
                JS_FreeCString(ctx, body_text);
            }
            return JS_ThrowInternalError(ctx, "response head encoding failed");
        }
        return finish_single_shot_response(ctx, id, &state->second, body_bytes, body_size,
                                           body_text, settle);
    }

    static bool is_promise_then_plain_intrinsic(JSContext* ctx) {
        if (!g_worker || !JS_IsObject(g_worker->intrinsic_promise_proto_) ||
            !JS_IsFunction(ctx, g_worker->intrinsic_promise_then_)) {
            return false;
        }
        JSPropertyDescriptor desc;
        const int own =
            JS_GetOwnProperty(ctx, &desc, g_worker->intrinsic_promise_proto_, g_worker->atom_then_);
        if (own != 1) {
            if (own < 0) {
                JS_FreeValue(ctx, JS_GetException(ctx));
            }
            return false;
        }
        const bool ok =
            (desc.flags & JS_PROP_GETSET) == 0 && JS_IsObject(desc.value) &&
            JS_VALUE_GET_PTR(desc.value) == JS_VALUE_GET_PTR(g_worker->intrinsic_promise_then_);
        JS_FreeValue(ctx, desc.value);
        JS_FreeValue(ctx, desc.getter);
        JS_FreeValue(ctx, desc.setter);
        return ok;
    }

    // Single-call HTTP response fast path: extracts status/headers/body directly
    // from native ResponseData (including unpulled synthesized FastBodyStream
    // and ReadableStream bodies), encodes ResponseHead + body, and either
    // finishes synchronously (*settled_out = true) or hands off to the C++
    // stream pump (*handled_out = true, *settled_out = false).
    // Returns false if a JS exception is pending.
    static bool complete_response_fast_impl(JSContext* ctx, uint64_t id, JSValueConst id_val,
                                            JSValueConst response, JSValueConst state_obj,
                                            bool* handled_out, bool* settled_out) {
        *handled_out = false;
        *settled_out = false;
        capsid::FastResponseExtract fast;
        if (!capsid::try_extract_fast_response(ctx, response, &fast)) {
            return false;
        }
        if (fast.kind == capsid::FastResponseKind::kNone) {
            return true;
        }
        if (!g_worker->require_active_request(ctx, id, true, false, "js_complete_response_fast")) {
            JS_FreeValue(ctx, fast.body_val);
            return false;
        }
        ResponseMap::iterator state = g_worker->responses_.find(id);
        if (state == g_worker->responses_.end()) {
            JS_FreeValue(ctx, fast.body_val);
            *handled_out = true;
            *settled_out = true;
            return true;
        }
        state->second.t_head_ns = g_worker->diag_enabled_ ? uv_hrtime() : 0;
        capsid::protocol::Frame& head = g_worker->head_frame_scratch_;

        if (fast.kind == capsid::FastResponseKind::kStream) {
            if (!encode_response_head_from_bag(ctx, id, fast.status, fast.status_text, fast.headers,
                                               false, &head) ||
                !g_worker->queue_response_head(head, &state->second)) {
                JS_FreeValue(ctx, fast.body_val);
                JS_ThrowInternalError(ctx, "response head encoding failed");
                return false;
            }
            const int use_native = can_use_native_stream_reader(ctx, fast.body_val);
            if (use_native < 0) {
                JS_FreeValue(ctx, fast.body_val);
                return false;
            }
            if (use_native > 0 && is_promise_then_plain_intrinsic(ctx)) {
                capsid::FastDefaultStreamDrain drain;
                const int drain_ok =
                    capsid::inspect_fast_default_stream_for_drain(ctx, fast.body_val, &drain);
                if (drain_ok < 0) {
                    JS_FreeValue(ctx, fast.body_val);
                    return false;
                }
                if (drain_ok == 1) {
                    size_t total_bytes = 0;
                    bool all_u8 = true;
                    for (size_t i = 0; i < drain.count; ++i) {
                        size_t chunk_len = 0;
                        uint8_t* ptr = JS_GetUint8Array(ctx, &chunk_len, drain.chunks[i]);
                        if (ptr == NULL) {
                            if (JS_HasException(ctx)) {
                                JS_FreeValue(ctx, JS_GetException(ctx));
                            }
                            all_u8 = false;
                            break;
                        }
                        if (chunk_len > state->second.credit - total_bytes) {
                            all_u8 = false;
                            break;
                        }
                        total_bytes += chunk_len;
                    }
                    if (all_u8) {
                        uint8_t stack_buf[4096];
                        const uint8_t* out_ptr = NULL;
                        bool used_scratch = false;
                        if (total_bytes > 0) {
                            uint8_t* dst = stack_buf;
                            if (total_bytes > sizeof(stack_buf)) {
                                g_worker->stream_coalesce_scratch_.resize(total_bytes);
                                dst = g_worker->stream_coalesce_scratch_.data();
                                used_scratch = true;
                            }
                            size_t off = 0;
                            for (size_t i = 0; i < drain.count; ++i) {
                                size_t chunk_len = 0;
                                uint8_t* ptr = JS_GetUint8Array(ctx, &chunk_len, drain.chunks[i]);
                                if (chunk_len > 0 && ptr != NULL) {
                                    std::memcpy(dst + off, ptr, chunk_len);
                                    off += chunk_len;
                                }
                            }
                            out_ptr = dst;
                        }
                        capsid::complete_fast_default_stream_drain(ctx, fast.body_val,
                                                                   drain.opaque);
                        JSValue r = finish_single_shot_response(ctx, id, &state->second, out_ptr,
                                                                total_bytes, NULL, true);
                        if (used_scratch) {
                            g_worker->stream_coalesce_scratch_.clear();
                            if (g_worker->stream_coalesce_scratch_.capacity() > 16384u) {
                                std::vector<uint8_t>().swap(g_worker->stream_coalesce_scratch_);
                            }
                        }
                        JS_FreeValue(ctx, fast.body_val);
                        if (JS_IsException(r)) {
                            return false;
                        }
                        *handled_out = true;
                        *settled_out = true;
                        return true;
                    }
                }
            }
            JSValue reader = JS_UNDEFINED;
            JSValueConst read_fn = JS_NULL;
            if (use_native > 0) {
                reader = JS_Call(ctx, g_worker->native_stream_get_reader_, fast.body_val, 0, NULL);
                read_fn = g_worker->native_stream_read_;
            } else {
                JSValue get_reader = JS_GetProperty(ctx, fast.body_val, g_worker->atom_get_reader_);
                if (JS_IsException(get_reader)) {
                    JS_FreeValue(ctx, fast.body_val);
                    return false;
                }
                reader = JS_Call(ctx, get_reader, fast.body_val, 0, NULL);
                JS_FreeValue(ctx, get_reader);
            }
            JS_FreeValue(ctx, fast.body_val);
            if (JS_IsException(reader)) {
                return false;
            }
            JSValue local_state = JS_DupValue(ctx, state_obj);
            JSValue pump_obj = JS_UNDEFINED;
            StreamPumpState* pump = nullptr;
            stream_pump_drain(ctx, id, id_val, &local_state, reader, read_fn, &pump_obj, &pump);
            if (!JS_IsUndefined(pump_obj)) {
                JS_FreeValue(ctx, pump_obj);
            }
            JS_FreeValue(ctx, local_state);
            JS_FreeValue(ctx, reader);
            *handled_out = true;
            *settled_out = false;
            return true;
        }

        if (fast.kind == capsid::FastResponseKind::kNullBody) {
            if (!encode_response_head_from_bag(ctx, id, fast.status, fast.status_text, fast.headers,
                                               false, &head) ||
                !g_worker->queue_response_head(head, &state->second)) {
                JS_ThrowInternalError(ctx, "response head encoding failed");
                return false;
            }
            TerminalPending terminal;
            terminal.kind = TerminalPending::Kind::kResponseEnd;
            terminal.error_flags = 0;
            g_worker->queue_terminal_or_defer(id, terminal);
            if (!g_worker->settle_request(id)) {
                JS_ThrowInternalError(ctx, "cannot settle unknown request");
                return false;
            }
            *handled_out = true;
            *settled_out = true;
            return true;
        }

        size_t body_size = 0;
        const uint8_t* body_bytes = NULL;
        const char* body_text = NULL;
        std::vector<uint8_t> normalized_body;
        if (!decode_single_shot_body(ctx, fast.body_val, &body_bytes, &body_size, &body_text,
                                     &normalized_body)) {
            JS_FreeValue(ctx, fast.body_val);
            return false;
        }
        const bool want_fixed = !fast.headers->has_content_length() &&
                                body_size <= capsid::protocol::kMaxFixedBodySize &&
                                body_size <= state->second.credit;
        if (!encode_response_head_from_bag(ctx, id, fast.status, fast.status_text, fast.headers,
                                           want_fixed, &head)) {
            if (body_text) {
                JS_FreeCString(ctx, body_text);
            }
            JS_FreeValue(ctx, fast.body_val);
            JS_ThrowInternalError(ctx, "response head encoding failed");
            return false;
        }
        if (want_fixed) {
            if (head.payload.size() > g_worker->config_.max_header_bytes) {
                if (body_text) {
                    JS_FreeCString(ctx, body_text);
                }
                JS_FreeValue(ctx, fast.body_val);
                JS_ThrowInternalError(ctx, "response head encoding failed");
                return false;
            }
            head.flags = capsid::protocol::kFlagResponseFixedBody;
            const uint32_t size = static_cast<uint32_t>(body_size);
            head.payload[2] = static_cast<uint8_t>(size);
            head.payload[3] = static_cast<uint8_t>(size >> 8);
            head.payload[4] = static_cast<uint8_t>(size >> 16);
            head.payload[5] = static_cast<uint8_t>(size >> 24);
        }
        if (!g_worker->queue_response_head(head, &state->second)) {
            if (body_text) {
                JS_FreeCString(ctx, body_text);
            }
            JS_FreeValue(ctx, fast.body_val);
            JS_ThrowInternalError(ctx, "response head encoding failed");
            return false;
        }
        JSValue r = finish_single_shot_response(ctx, id, &state->second, body_bytes, body_size,
                                                body_text, true);
        JS_FreeValue(ctx, fast.body_val);
        if (JS_IsException(r)) {
            return false;
        }
        *handled_out = true;
        *settled_out = true;
        return true;
    }

    // Returns 0 (fallback to JS), 1 (single-shot settled in C++), or 2 (stream pump owns finish).
    static JSValue js_complete_response_fast(JSContext* ctx, JSValueConst, int argc,
                                             JSValueConst* argv) {
        uint64_t id = 0;
        if (!g_worker || argc < 2 || JS_ToBigUint64(ctx, &id, argv[0]) || id == 0) {
            return JS_EXCEPTION;
        }
        JSValueConst state_obj = (argc >= 3 && JS_IsObject(argv[2])) ? argv[2] : JS_UNDEFINED;
        bool handled = false;
        bool settled = false;
        if (!complete_response_fast_impl(ctx, id, argv[0], argv[1], state_obj, &handled,
                                         &settled)) {
            return JS_EXCEPTION;
        }
        return JS_NewInt32(ctx, !handled ? 0 : (settled ? 1 : 2));
    }

    enum AttachJsRequestStateStatus : int32_t {
        kJsRequestActive = 0,
        kJsRequestCancelled = 1,
        kJsRequestSettled = 2,
    };

    enum SlowResultMode : int32_t {
        kSlowResultInvoke = 0,
        kSlowResultComplete = 1,
        kSlowResultThenable = 2,
    };

    static void on_incoming_request_gc(void* owner, uint64_t id,
                                       capsid::IncomingRequestSignal* handle) {
        WorkerRuntime* self = static_cast<WorkerRuntime*>(owner);
        if (!self) {
            return;
        }
        ResponseMap::iterator it = self->responses_.find(id);
        if (it != self->responses_.end() && it->second.fast_request_signal == handle) {
            it->second.fast_request_signal = nullptr;
        }
    }

    static JSValue js_attach_js_request_state(JSContext* ctx, JSValueConst, int argc,
                                              JSValueConst* argv) {
        uint64_t id = 0;
        if (!g_worker || argc < 1 || JS_ToBigUint64(ctx, &id, argv[0]) || id == 0) {
            return JS_EXCEPTION;
        }
        ResponseMap::iterator it = g_worker->responses_.find(id);
        if (it != g_worker->responses_.end()) {
            if (it->second.cancelled) {
                return JS_NewInt32(ctx, kJsRequestCancelled);
            }
            if (it->second.settled) {
                return JS_NewInt32(ctx, kJsRequestSettled);
            }
            it->second.has_js_state = true;
            return JS_NewInt32(ctx, kJsRequestActive);
        }
        if (g_worker->is_cancelled_tombstone(id)) {
            return JS_NewInt32(ctx, kJsRequestCancelled);
        }
        return JS_NewInt32(ctx, kJsRequestSettled);
    }

    static void invoke_bridge_void(JSContext* ctx, JSValueConst fn, int argc, JSValueConst* argv) {
        JSValue r = JS_Call(ctx, fn, JS_UNDEFINED, argc, argv);
        if (JS_IsException(r)) {
            JSValue exc = JS_GetException(ctx);
            JS_FreeValue(ctx, exc);
        } else {
            JS_FreeValue(ctx, r);
        }
    }

    static void call_handle_slow_result(JSContext* ctx, JSValueConst id_val, JSValueConst value,
                                        SlowResultMode mode) {
        JSValue args[3] = {id_val, value, JS_NewInt32(ctx, static_cast<int32_t>(mode))};
        invoke_bridge_void(ctx, g_worker->handle_slow_result_, 3, args);
    }

    static void call_fail_fast_request(JSContext* ctx, JSValueConst id_val, JSValue error_owned) {
        JSValue args[2] = {id_val, error_owned};
        invoke_bridge_void(ctx, g_worker->fail_fast_request_, 2, args);
        JS_FreeValue(ctx, error_owned);
    }

    static void finish_fast_or_slow_response(JSContext* ctx, JSValueConst id_val,
                                             JSValueConst response_val, bool check_thenable) {
        if (!g_worker || g_worker->shutting_down_) {
            return;
        }
        uint64_t id = 0;
        if (JS_ToBigUint64(ctx, &id, id_val) != 0 || id == 0) {
            JS_FreeValue(ctx, JS_GetException(ctx));
            return;
        }
        if (check_thenable) {
            if (!has_unmodified_promise_has_instance(ctx) ||
                !capsid::is_plain_response_fast_candidate(ctx, response_val)) {
                call_handle_slow_result(ctx, id_val, response_val, kSlowResultInvoke);
                return;
            }
            JSValue then_val = JS_GetProperty(ctx, response_val, g_worker->atom_then_);
            if (JS_IsException(then_val)) {
                call_fail_fast_request(ctx, id_val, JS_GetException(ctx));
                return;
            }
            const bool is_thenable = JS_IsFunction(ctx, then_val);
            JS_FreeValue(ctx, then_val);
            if (is_thenable) {
                call_handle_slow_result(ctx, id_val, response_val, kSlowResultThenable);
                return;
            }
        }
        ResponseMap::iterator it = g_worker->responses_.find(id);
        if (it == g_worker->responses_.end() || it->second.cancelled || it->second.settled) {
            call_handle_slow_result(ctx, id_val, response_val, kSlowResultComplete);
            return;
        }
        const bool had_js_state = it->second.has_js_state;
        bool handled = false;
        bool settled = false;
        if (!complete_response_fast_impl(ctx, id, id_val, response_val, JS_UNDEFINED, &handled,
                                         &settled)) {
            call_fail_fast_request(ctx, id_val, JS_GetException(ctx));
            return;
        }
        if (handled) {
            if (settled && had_js_state) {
                JSValue arg = id_val;
                invoke_bridge_void(ctx, g_worker->settle_js_request_, 1, &arg);
            }
            return;
        }
        call_handle_slow_result(ctx, id_val, response_val, kSlowResultComplete);
    }

    static JSValue dispatch_fulfilled_response_job(JSContext* ctx, int argc, JSValueConst* argv) {
        if (argc >= 2) {
            finish_fast_or_slow_response(ctx, argv[0], argv[1], false);
        }
        return JS_UNDEFINED;
    }

    static JSValue js_fast_req_on_resolve(JSContext* ctx, JSValueConst, int argc,
                                          JSValueConst* argv, int, JSValue* func_data) {
        finish_fast_or_slow_response(ctx, func_data[0], argc > 0 ? argv[0] : JS_UNDEFINED, false);
        return JS_UNDEFINED;
    }

    static JSValue js_fast_req_on_reject(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv,
                                         int, JSValue* func_data) {
        if (!g_worker || g_worker->shutting_down_) {
            return JS_UNDEFINED;
        }
        JSValue err = argc > 0 ? JS_DupValue(ctx, argv[0]) : JS_UNDEFINED;
        call_fail_fast_request(ctx, func_data[0], err);
        return JS_UNDEFINED;
    }

    static bool has_unmodified_promise_has_instance(JSContext* ctx) {
        if (!g_worker || !JS_IsObject(g_worker->intrinsic_promise_ctor_) ||
            !JS_IsObject(g_worker->intrinsic_function_proto_) ||
            !JS_IsObject(g_worker->intrinsic_func_has_instance_) ||
            g_worker->atom_symbol_has_instance_ == JS_ATOM_NULL) {
            return false;
        }
        if (JS_GetOwnProperty(ctx, NULL, g_worker->intrinsic_promise_ctor_,
                              g_worker->atom_symbol_has_instance_) != 0) {
            return false;
        }
        JSValue ctor_proto = JS_GetPrototype(ctx, g_worker->intrinsic_promise_ctor_);
        const bool ctor_proto_ok =
            JS_IsObject(ctor_proto) &&
            JS_VALUE_GET_PTR(ctor_proto) == JS_VALUE_GET_PTR(g_worker->intrinsic_function_proto_);
        JS_FreeValue(ctx, ctor_proto);
        if (!ctor_proto_ok) {
            return false;
        }
        JSPropertyDescriptor hi_desc;
        if (JS_GetOwnProperty(ctx, &hi_desc, g_worker->intrinsic_function_proto_,
                              g_worker->atom_symbol_has_instance_) != 1) {
            return false;
        }
        const bool hi_ok = (hi_desc.flags & JS_PROP_GETSET) == 0 && JS_IsObject(hi_desc.value) &&
                           JS_VALUE_GET_PTR(hi_desc.value) ==
                               JS_VALUE_GET_PTR(g_worker->intrinsic_func_has_instance_);
        JS_FreeValue(ctx, hi_desc.value);
        JS_FreeValue(ctx, hi_desc.getter);
        JS_FreeValue(ctx, hi_desc.setter);
        return hi_ok;
    }

    static bool is_plain_intrinsic_promise_instance(JSContext* ctx, JSValueConst promise) {
        if (!g_worker || JS_IsProxy(promise) || !JS_IsObject(g_worker->intrinsic_promise_proto_) ||
            !has_unmodified_promise_has_instance(ctx)) {
            return false;
        }
        JSValue proto = JS_GetPrototype(ctx, promise);
        const bool proto_ok =
            JS_IsObject(proto) &&
            JS_VALUE_GET_PTR(proto) == JS_VALUE_GET_PTR(g_worker->intrinsic_promise_proto_);
        JS_FreeValue(ctx, proto);
        return proto_ok;
    }

    static bool has_default_promise_species(JSContext* ctx, JSValueConst promise) {
        if (!g_worker || !JS_IsObject(g_worker->intrinsic_promise_ctor_) ||
            !JS_IsObject(g_worker->intrinsic_promise_proto_) ||
            !JS_IsObject(g_worker->intrinsic_promise_species_getter_) ||
            g_worker->atom_constructor_ == JS_ATOM_NULL ||
            g_worker->atom_symbol_species_ == JS_ATOM_NULL) {
            return false;
        }
        if (JS_GetOwnProperty(ctx, NULL, promise, g_worker->atom_constructor_) != 0) {
            return false;
        }
        JSPropertyDescriptor ctor_desc;
        if (JS_GetOwnProperty(ctx, &ctor_desc, g_worker->intrinsic_promise_proto_,
                              g_worker->atom_constructor_) != 1) {
            return false;
        }
        const bool ctor_ok = (ctor_desc.flags & JS_PROP_GETSET) == 0 &&
                             JS_IsObject(ctor_desc.value) &&
                             JS_VALUE_GET_PTR(ctor_desc.value) ==
                                 JS_VALUE_GET_PTR(g_worker->intrinsic_promise_ctor_);
        JS_FreeValue(ctx, ctor_desc.value);
        JS_FreeValue(ctx, ctor_desc.getter);
        JS_FreeValue(ctx, ctor_desc.setter);
        if (!ctor_ok) {
            return false;
        }
        JSPropertyDescriptor species_desc;
        if (JS_GetOwnProperty(ctx, &species_desc, g_worker->intrinsic_promise_ctor_,
                              g_worker->atom_symbol_species_) != 1) {
            return false;
        }
        const bool species_ok = (species_desc.flags & JS_PROP_GETSET) != 0 &&
                                JS_IsObject(species_desc.getter) &&
                                JS_VALUE_GET_PTR(species_desc.getter) ==
                                    JS_VALUE_GET_PTR(g_worker->intrinsic_promise_species_getter_);
        JS_FreeValue(ctx, species_desc.value);
        JS_FreeValue(ctx, species_desc.getter);
        JS_FreeValue(ctx, species_desc.setter);
        return species_ok;
    }

    static JSValue dispatch_request_job(JSContext* ctx, int argc, JSValueConst* argv) {
        if (!g_worker || g_worker->shutting_down_ || argc < 2) {
            return JS_UNDEFINED;
        }
        JSValueConst id_val = argv[0];
        JSValueConst req_val = argv[1];
        JSValue result = JS_UNDEFINED;
        if (g_worker->config_.module_worker_present && argc >= 3) {
            JSValueConst call_args[3] = {req_val, g_worker->module_worker_env_, argv[2]};
            result = JS_Call(ctx, g_worker->application_handler_,
                             g_worker->application_handler_this_, 3, call_args);
        } else {
            result = JS_Call(ctx, g_worker->application_handler_,
                             g_worker->application_handler_this_, 1, &req_val);
        }
        if (JS_IsHardUnwindActive(JS_GetRuntime(ctx))) {
            JS_FreeValue(ctx, result);
            JSHardUnwindDiag diag;
            std::memset(&diag, 0, sizeof(diag));
            diag.line_num = -1;
            diag.col_num = -1;
            (void)JS_ConsumeHardUnwindException(ctx, &diag);
            (void)user_job_hard_unwind_hook(ctx, g_worker->current_token_, &diag, g_worker);
            return JS_UNDEFINED;
        }
        if (JS_IsException(result)) {
            call_fail_fast_request(ctx, id_val, JS_GetException(ctx));
            return JS_UNDEFINED;
        }
        if (JS_IsObject(result)) {
            const JSPromiseStateEnum pstate = JS_PromiseState(ctx, result);
            if (pstate == JS_PROMISE_FULFILLED || pstate == JS_PROMISE_PENDING ||
                pstate == JS_PROMISE_REJECTED) {
                if (pstate == JS_PROMISE_REJECTED ||
                    !is_plain_intrinsic_promise_instance(ctx, result)) {
                    call_handle_slow_result(ctx, id_val, result, kSlowResultInvoke);
                    JS_FreeValue(ctx, result);
                    return JS_UNDEFINED;
                }
                if (pstate == JS_PROMISE_FULFILLED && has_default_promise_species(ctx, result)) {
                    JSValue fulfilled = JS_PromiseResult(ctx, result);
                    JSValue job_args[2] = {id_val, fulfilled};
                    const int enq =
                        JS_EnqueueJob(ctx, dispatch_fulfilled_response_job, 2, job_args);
                    JS_FreeValue(ctx, fulfilled);
                    if (enq < 0) {
                        call_handle_slow_result(ctx, id_val, result, kSlowResultInvoke);
                    }
                    JS_FreeValue(ctx, result);
                    return JS_UNDEFINED;
                }
                JSValue id_copy = id_val;
                JSValue handlers[2] = {
                    JS_NewCFunctionData(ctx, js_fast_req_on_resolve, 1, 0, 1, &id_copy),
                    JS_NewCFunctionData(ctx, js_fast_req_on_reject, 1, 0, 1, &id_copy),
                };
                if (!JS_IsException(handlers[0]) && !JS_IsException(handlers[1])) {
                    JSValue derived =
                        JS_Call(ctx, g_worker->intrinsic_promise_then_, result, 2, handlers);
                    JS_FreeValue(ctx, handlers[0]);
                    JS_FreeValue(ctx, handlers[1]);
                    if (JS_IsException(derived)) {
                        call_fail_fast_request(ctx, id_val, JS_GetException(ctx));
                    } else {
                        JS_FreeValue(ctx, derived);
                    }
                    JS_FreeValue(ctx, result);
                    return JS_UNDEFINED;
                }
                JS_FreeValue(ctx, handlers[0]);
                JS_FreeValue(ctx, handlers[1]);
                JS_FreeValue(ctx, JS_GetException(ctx));
                call_handle_slow_result(ctx, id_val, result, kSlowResultInvoke);
                JS_FreeValue(ctx, result);
                return JS_UNDEFINED;
            }
        }
        finish_fast_or_slow_response(ctx, id_val, result, true);
        JS_FreeValue(ctx, result);
        return JS_UNDEFINED;
    }

    static JSValue js_response_write(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        uint64_t id = 0;
        size_t size = 0;
        if (!g_worker || argc < 2 || JS_ToBigUint64(ctx, &id, argv[0]) || id == 0) {
            return JS_EXCEPTION;
        }
        if (!g_worker->require_active_request(ctx, id, true, false, "js_response_write")) {
            return JS_EXCEPTION;
        }
        ResponseMap::iterator state = g_worker->responses_.find(id);
        if (state == g_worker->responses_.end()) {
            return JS_UNDEFINED;
        }
        uint8_t* bytes = JS_GetUint8Array(ctx, &size, argv[1]);
        if (!bytes) {
            return JS_EXCEPTION;
        }
        if (size == 0) {
            return JS_UNDEFINED;
        }
        return finish_response_write(ctx, id, &state->second, bytes, size);
    }

    static JSValue js_response_end(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        uint64_t id = 0;
        if (!g_worker || argc < 1 || JS_ToBigUint64(ctx, &id, argv[0]) || id == 0) {
            return JS_EXCEPTION;
        }
        bool settle = false;
        if (argc >= 2) {
            const int flag = JS_ToBool(ctx, argv[1]);
            if (flag < 0) {
                return JS_EXCEPTION;
            }
            settle = flag != 0;
        }
        if (!g_worker->require_active_request(ctx, id, true, false, "js_response_end")) {
            return JS_EXCEPTION;
        }
        ResponseMap::iterator state = g_worker->responses_.find(id);
        if (state == g_worker->responses_.end()) {
            return JS_UNDEFINED;
        }
        // Contract #5/#6: a terminal must never be dropped because the
        // queue is full. While body bytes are still pending, the end is
        // deferred until they drain; the pump then sends it. Never throw
        // "not ready to end" either.
        TerminalPending terminal;
        terminal.kind = TerminalPending::Kind::kResponseEnd;
        terminal.error_flags = 0;
        g_worker->queue_terminal_or_defer(id, terminal);
        if (settle && !g_worker->settle_request(id)) {
            return JS_ThrowInternalError(ctx, "cannot settle unknown request");
        }
        return JS_UNDEFINED;
    }

    static JSValue js_response_error(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        uint64_t id = 0;
        if (!g_worker || argc < 2 || JS_ToBigUint64(ctx, &id, argv[0]) || id == 0) {
            return JS_EXCEPTION;
        }
        if (!g_worker->require_active_request(ctx, id, true, false, "js_response_error")) {
            return JS_EXCEPTION;
        }
        ResponseMap::iterator state = g_worker->responses_.find(id);
        if (state == g_worker->responses_.end()) {
            return JS_UNDEFINED;
        }
        const bool timed_out = g_worker->interrupted_request_id_ == id;
        const std::string message = to_string(ctx, argv[1]);
        const uint32_t flags = timed_out ? capsid::protocol::kErrorFlagTimeout : 0;
        // Discard the unsent body, then guarantee the error terminal.
        g_worker->reject_pending(state->second,
                                 timed_out ? "request timed out" : "response failed");
        TerminalPending terminal;
        terminal.kind = TerminalPending::Kind::kResponseError;
        terminal.message = message;
        terminal.error_flags = flags;
        g_worker->queue_terminal_or_defer(id, terminal);
        if (timed_out) {
            g_worker->interrupted_request_id_ = 0;
        }
        return JS_UNDEFINED;
    }

    static std::string to_string(JSContext* ctx, JSValueConst value) {
        const char* text = JS_ToCString(ctx, value);
        if (!text) {
            return std::string();
        }
        const std::string result(text);
        JS_FreeCString(ctx, text);
        return result;
    }

    static bool to_bytes(JSContext* ctx, JSValueConst value, std::string* result) {
        size_t size = 0;
        const char* text = JS_ToCStringLen(ctx, &size, value);
        if (!text) {
            return false;
        }
        result->assign(text, size);
        JS_FreeCString(ctx, text);
        return true;
    }

    static void append_string16(std::vector<uint8_t>* output, const uint8_t* data, size_t size) {
        (void)capsid::protocol::append_string16(output, data, size);
    }

    static void append_string32(std::vector<uint8_t>* output, const uint8_t* data, size_t size) {
        (void)capsid::protocol::append_string32(output, data, size);
    }

    static capsid_audit_decision audit_decision(capsid_permission_state state) {
        switch (state) {
        case CAPSID_PERMISSION_STATE_GRANTED:
            return CAPSID_AUDIT_ALLOW;
        case CAPSID_PERMISSION_STATE_PARTIAL:
            return CAPSID_AUDIT_PARTIAL;
        case CAPSID_PERMISSION_STATE_UNAVAILABLE:
            return CAPSID_AUDIT_UNAVAILABLE;
        case CAPSID_PERMISSION_STATE_DENIED:
            return CAPSID_AUDIT_DENY;
        }
        return CAPSID_AUDIT_DENY;
    }

    void emit_audit(capsid_audit_stage stage, capsid_audit_decision decision, uint64_t request_id,
                    uint32_t rule_id, const std::string& module, const std::string& capability,
                    const std::string& resource_kind, const std::string& resource) {
        const uint64_t now = uv_hrtime();
        if (audit_window_started_ns_ == 0 ||
            now - audit_window_started_ns_ >= UINT64_C(1000000000)) {
            audit_window_started_ns_ = now;
            audit_window_count_ = 0;
            audit_repeat_key_.clear();
            audit_repeat_count_ = 0;
        }
        if (decision != CAPSID_AUDIT_ALLOW) {
            // §6.3: the dedup key must carry request identity, otherwise
            // one repeated deny across two requests collapses into one
            // audit. Worker-scope audits (id 0) still dedup per rule.
            std::string repeat_key = std::to_string(request_id) + ":" +
                                     std::to_string(static_cast<uint32_t>(stage)) + ":" +
                                     std::to_string(static_cast<uint32_t>(decision)) + ":" +
                                     std::to_string(rule_id);
            const std::string* repeat_fields[] = {&module, &capability, &resource_kind, &resource};
            for (size_t index = 0; index < sizeof(repeat_fields) / sizeof(repeat_fields[0]);
                 ++index) {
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

        capsid::protocol::Frame frame;
        frame.type = capsid::protocol::kAudit;
        frame.flags = 0;
        frame.request_id = request_id;
        capsid::protocol::append_u32(&frame.payload, 1);
        capsid::protocol::append_u32(&frame.payload, static_cast<uint32_t>(stage));
        capsid::protocol::append_u32(&frame.payload, static_cast<uint32_t>(decision));
        capsid::protocol::append_u64(&frame.payload,
#if defined(_WIN32)
                                     static_cast<uint64_t>(capsid::win32::getpid()));
#else
                                     static_cast<uint64_t>(getpid()));
#endif
        capsid::protocol::append_u32(&frame.payload, rule_id);
        capsid::protocol::append_u32(&frame.payload, config_.capability_policy.enabled()
                                                         ? config_.capability_policy.version()
                                                         : 0);
        const std::string& application = config_.capability_policy.application_identity();
        const std::string manifest(capsid::capability_manifest_hash());
        const std::string* fields[] = {&application,   &module,   &capability,
                                       &resource_kind, &resource, &manifest};
        for (size_t index = 0; index < sizeof(fields) / sizeof(fields[0]); ++index) {
            append_string16(&frame.payload, reinterpret_cast<const uint8_t*>(fields[index]->data()),
                            fields[index]->size());
        }
        queue_output(frame);
    }

    bool read_startup(bool require_bundle) {
        while (!startup_state_.hello_received() ||
               (require_bundle && !startup_state_.bundle_complete())) {
            capsid::protocol::Frame frame;
            const capsid::protocol::ParseResult result = parser_.next(&frame);
            if (result == capsid::protocol::kParseError) {
                return false;
            }
            if (result == capsid::protocol::kParseFrame) {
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
                capsid::win32::read_fd(fd_, dst, avail);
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
                capsid_pollfd descriptor = {};
                descriptor.fd = fd_;
                descriptor.events = POLLIN;
                const int polled = capsid::win32::capsid_poll(&descriptor, 1, 2000);
                if (polled > 0 && (descriptor.revents & POLLIN) != 0) {
                    continue;
                }
            }
            return false;
        }
        return true;
    }

    bool handle_startup_frame(const capsid::protocol::Frame& frame) {
        std::string error;
        if (!startup_state_.consume(frame, &error)) {
            return false;
        }
        config_ = startup_state_.config();
        std::string injected_fail_end;
        fail_request_end_bridge_ = config_.capability_policy.env_value(
                                       "CAPSID_TEST_FAIL_REQUEST_END_BRIDGE", &injected_fail_end) &&
                                   injected_fail_end == "1";
        if (frame.type == capsid::protocol::kHello) {
            capsid::ChannelRegistry::Options options;
            options.local_side = capsid::ChannelSide::Worker;
            options.max_channels = config_.channel_limits.max_channels;
            options.max_message_bytes = config_.channel_limits.max_message_bytes;
            options.reassembly_budget_bytes = config_.channel_limits.reassembly_budget_bytes;
            options.send_budget_bytes = config_.channel_limits.send_budget_bytes;
            options.per_channel_queue_bytes = config_.channel_limits.per_channel_queue_bytes;
            options.dial_timeout_ms = config_.channel_limits.dial_timeout_ms;
            options.close_timeout_ms = config_.channel_limits.close_timeout_ms;
            options.allow_tail_task_owner = config_.module_worker_present;
            channels_.reset(new capsid::ChannelIO(options));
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

    void set_nonblocking() {
#if defined(_WIN32)
        capsid::win32::set_socket_nonblocking(fd_);
#else
        const int flags = fcntl(fd_, F_GETFL, 0);
        if (flags >= 0) {
            fcntl(fd_, F_SETFL, flags | O_NONBLOCK);
        }
#endif
    }

    bool load_bridge_functions(std::string* error) {
        if (!JS_IsFunction(ctx_, begin_request_) || !JS_IsFunction(ctx_, request_chunk_) ||
            !JS_IsFunction(ctx_, request_end_) || !JS_IsFunction(ctx_, cancel_request_) ||
            !JS_IsFunction(ctx_, handle_slow_result_) || !JS_IsFunction(ctx_, fail_fast_request_) ||
            !JS_IsFunction(ctx_, settle_js_request_) ||
            !JS_IsFunction(ctx_, intrinsic_promise_then_)) {
            *error = "Capsid bootstrap did not install its request bridge";
            return false;
        }
        return true;
    }

    void free_bridge_functions() {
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

    static bool permission_from_name(const std::string& name, capsid_permission_name* permission) {
        if (!permission) {
            return false;
        }
        struct Entry {
            const char* name;
            capsid_permission_name permission;
        };
        static const Entry entries[] = {{"read", CAPSID_PERMISSION_READ},
                                        {"write", CAPSID_PERMISSION_WRITE},
                                        {"net", CAPSID_PERMISSION_NET},
                                        {"env", CAPSID_PERMISSION_ENV},
                                        {"sys", CAPSID_PERMISSION_SYS},
                                        {"ffi", CAPSID_PERMISSION_FFI},
                                        {"rawSocket", CAPSID_PERMISSION_RAW_SOCKET},
                                        {"stdio", CAPSID_PERMISSION_STDIO},
                                        {"storage", CAPSID_PERMISSION_STORAGE},
                                        {"engine", CAPSID_PERMISSION_ENGINE}};
        for (size_t index = 0; index < sizeof(entries) / sizeof(entries[0]); ++index) {
            if (name == entries[index].name) {
                *permission = entries[index].permission;
                return true;
            }
        }
        return false;
    }

    capsid::PermissionDecision effective_query(capsid_permission_name permission,
                                               const std::string& resource, uint16_t port) const {
        capsid::PermissionDecision decision =
            config_.capability_policy.query(permission, resource, port);
        if (permission != CAPSID_PERMISSION_NET || !config_.legacy_egress_configured) {
            return decision;
        }
        if (resource.empty() || port == 0) {
            const capsid_permission_state legacy = config_.egress_policy.query_state();
            if (decision.state == CAPSID_PERMISSION_STATE_DENIED ||
                legacy == CAPSID_PERMISSION_STATE_DENIED) {
                decision.state = CAPSID_PERMISSION_STATE_DENIED;
            } else if (decision.state == CAPSID_PERMISSION_STATE_GRANTED &&
                       legacy == CAPSID_PERMISSION_STATE_GRANTED) {
                decision.state = CAPSID_PERMISSION_STATE_GRANTED;
            } else {
                decision.state = CAPSID_PERMISSION_STATE_PARTIAL;
            }
            decision.rule_id = 0;
            return decision;
        }
        const capsid::EgressDecision legacy = config_.egress_policy.decide_host(resource, port);
        if (decision.state == CAPSID_PERMISSION_STATE_GRANTED && !legacy.allowed) {
            decision.state = CAPSID_PERMISSION_STATE_DENIED;
            decision.rule_id = legacy.rule_id;
        }
        return decision;
    }

    static JSValue js_permission_query(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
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

        capsid_permission_name permission = CAPSID_PERMISSION_NONE;
        if (!permission_from_name(name, &permission)) {
            g_worker->emit_audit(CAPSID_AUDIT_STAGE_QUERY, CAPSID_AUDIT_UNAVAILABLE,
                                 g_worker->active_request_id(), 0, "capsid:permissions", name,
                                 "unknown", std::string());
            return JS_ThrowRangeError(ctx, "unknown permission: %s", name.c_str());
        }

        std::string resource;
        uint16_t port = 0;
        const char* property = NULL;
        if (permission == CAPSID_PERMISSION_NET) {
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
            case CAPSID_PERMISSION_READ:
            case CAPSID_PERMISSION_WRITE:
            case CAPSID_PERMISSION_FFI:
                property = "path";
                break;
            case CAPSID_PERMISSION_ENV:
                property = "variable";
                break;
            case CAPSID_PERMISSION_SYS:
                property = "kind";
                break;
            case CAPSID_PERMISSION_STDIO:
                property = "stream";
                break;
            case CAPSID_PERMISSION_STORAGE:
                property = "namespace";
                break;
            case CAPSID_PERMISSION_ENGINE:
                property = "operation";
                break;
            case CAPSID_PERMISSION_RAW_SOCKET:
            case CAPSID_PERMISSION_NONE:
            case CAPSID_PERMISSION_NET:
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

        const capsid::PermissionDecision decision =
            g_worker->effective_query(permission, resource, port);
        const std::string audit_resource = permission == CAPSID_PERMISSION_NET && !resource.empty()
                                               ? resource + ":" + std::to_string(port)
                                               : resource;
        g_worker->emit_audit(CAPSID_AUDIT_STAGE_QUERY, audit_decision(decision.state),
                             g_worker->active_request_id(), decision.rule_id, "capsid:permissions",
                             capsid::permission_name(permission),
                             capsid::permission_resource_kind(permission), audit_resource);
        return JS_NewString(ctx, capsid::permission_state_name(decision.state));
    }

    static int permissions_module_init(JSContext* ctx, JSModuleDef* module) {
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

    static JSValue js_env_get(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        if (!g_worker || argc < 1 || !JS_IsString(argv[0])) {
            return JS_ThrowTypeError(ctx, "environment variable name must be a string");
        }
        const std::string name = to_string(ctx, argv[0]);
        const capsid::PermissionDecision decision =
            g_worker->config_.capability_policy.evaluate(CAPSID_PERMISSION_ENV, name);
        if (decision.resource != name || name.find('*') != std::string::npos) {
            return JS_ThrowRangeError(ctx, "invalid environment variable name");
        }
        if (decision.state != CAPSID_PERMISSION_STATE_GRANTED) {
            g_worker->emit_audit(CAPSID_AUDIT_STAGE_OPERATION, CAPSID_AUDIT_DENY,
                                 g_worker->active_request_id(), decision.rule_id, "capsid:env",
                                 "env", "variable", decision.resource);
            return JS_ThrowReferenceError(ctx, "environment access denied: %s", name.c_str());
        }
        std::string value;
        const bool present = g_worker->config_.capability_policy.env_value(name, &value);
        g_worker->emit_audit(CAPSID_AUDIT_STAGE_OPERATION, CAPSID_AUDIT_ALLOW,
                             g_worker->active_request_id(), decision.rule_id, "capsid:env", "env",
                             "variable", decision.resource);
        if (!present) {
            return JS_UNDEFINED;
        }
        return JS_NewStringLen(ctx, value.data(), value.size());
    }

    static int env_module_init(JSContext* ctx, JSModuleDef* module) {
        JSValue environment = JS_NewObject(ctx);
        if (JS_IsException(environment)) {
            return -1;
        }
        const int defined = JS_DefinePropertyValueStr(ctx, environment, "get",
                                                      JS_NewCFunction(ctx, js_env_get, "get", 1),
                                                      JS_PROP_ENUMERABLE);
        if (defined <= 0 || JS_FreezeObject(ctx, environment) < 0) {
            JS_FreeValue(ctx, environment);
            return -1;
        }
        return JS_SetModuleExport(ctx, module, "env", environment);
    }

    static JSValue js_system_get(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        if (!g_worker || argc < 1 || !JS_IsString(argv[0])) {
            return JS_ThrowTypeError(ctx, "system information kind must be a string");
        }
        const std::string kind = to_string(ctx, argv[0]);
        const bool supported = kind == "runtimeVersion" || kind == "featureFlags";
        if (!supported) {
            g_worker->emit_audit(CAPSID_AUDIT_STAGE_OPERATION, CAPSID_AUDIT_UNAVAILABLE,
                                 g_worker->active_request_id(), 0, "capsid:system", "sys", "kind",
                                 kind);
            return JS_ThrowRangeError(ctx, "system information is unavailable: %s", kind.c_str());
        }
        const capsid::PermissionDecision decision =
            g_worker->config_.capability_policy.query(CAPSID_PERMISSION_SYS, kind, 0);
        if (decision.state != CAPSID_PERMISSION_STATE_GRANTED) {
            g_worker->emit_audit(CAPSID_AUDIT_STAGE_OPERATION,
                                 decision.state == CAPSID_PERMISSION_STATE_UNAVAILABLE
                                     ? CAPSID_AUDIT_UNAVAILABLE
                                     : CAPSID_AUDIT_DENY,
                                 g_worker->active_request_id(), decision.rule_id, "capsid:system",
                                 "sys", "kind", kind);
            return JS_ThrowReferenceError(ctx, "system information access denied: %s",
                                          kind.c_str());
        }
        g_worker->emit_audit(CAPSID_AUDIT_STAGE_OPERATION, CAPSID_AUDIT_ALLOW,
                             g_worker->active_request_id(), decision.rule_id, "capsid:system",
                             "sys", "kind", kind);
        if (kind == "runtimeVersion") {
            return JS_NewString(ctx, CAPSID_RUNTIME_VERSION);
        }

        JSValue flags = JS_NewObject(ctx);
        if (JS_IsException(flags)) {
            return JS_EXCEPTION;
        }
        const int profile = JS_DefinePropertyValueStr(
            ctx, flags, "profile", JS_NewString(ctx, "CAPSID-MIN-2025-subset-v1"),
            JS_PROP_ENUMERABLE);
        const int bytecode = JS_DefinePropertyValueStr(ctx, flags, "trustedBytecode",
                                                       JS_NewBool(ctx, true), JS_PROP_ENUMERABLE);
        const int wasm = JS_DefinePropertyValueStr(ctx, flags, "wasm", JS_NewBool(ctx, true),
                                                   JS_PROP_ENUMERABLE);
        const int policy = JS_DefinePropertyValueStr(
            ctx, flags, "capabilityPolicyVersion",
            JS_NewUint32(ctx, CAPSID_CAPABILITY_POLICY_VERSION), JS_PROP_ENUMERABLE);
        if (profile <= 0 || bytecode <= 0 || wasm <= 0 || policy <= 0 ||
            JS_FreezeObject(ctx, flags) < 0) {
            JS_FreeValue(ctx, flags);
            return JS_EXCEPTION;
        }
        return flags;
    }

    static int system_module_init(JSContext* ctx, JSModuleDef* module) {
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

    static bool storage_arguments(JSContext* ctx, int argc, JSValueConst* argv, int required,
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
        const capsid::PermissionDecision decision = g_worker->config_.capability_policy.query(
            CAPSID_PERMISSION_STORAGE, *storage_namespace, 0);
        if (decision.resource != *storage_namespace) {
            g_worker->emit_audit(CAPSID_AUDIT_STAGE_OPERATION, CAPSID_AUDIT_DENY,
                                 g_worker->active_request_id(), 0, "capsid:storage", "storage",
                                 "namespace", "<invalid>");
            JS_ThrowRangeError(ctx, "invalid storage namespace");
            return false;
        }
        if (decision.state != CAPSID_PERMISSION_STATE_GRANTED) {
            g_worker->emit_audit(CAPSID_AUDIT_STAGE_OPERATION, CAPSID_AUDIT_DENY,
                                 g_worker->active_request_id(), decision.rule_id, "capsid:storage",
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
                g_worker->emit_audit(CAPSID_AUDIT_STAGE_OPERATION, CAPSID_AUDIT_DENY,
                                     g_worker->active_request_id(), decision.rule_id,
                                     "capsid:storage", "storage", "namespace", decision.resource);
                JS_ThrowRangeError(ctx, "invalid storage key");
                return false;
            }
        }
        if (required >= 3) {
            if (!to_bytes(ctx, argv[2], value)) {
                return false;
            }
            if (value->size() > kStorageValueLimit) {
                g_worker->emit_audit(CAPSID_AUDIT_STAGE_OPERATION, CAPSID_AUDIT_DENY,
                                     g_worker->active_request_id(), decision.rule_id,
                                     "capsid:storage", "storage", "namespace", decision.resource);
                JS_ThrowRangeError(ctx, "storage value exceeds 16384 bytes");
                return false;
            }
        }
        if (g_worker->storage_allow_audited_.insert(*storage_namespace).second) {
            g_worker->emit_audit(CAPSID_AUDIT_STAGE_OPERATION, CAPSID_AUDIT_ALLOW,
                                 g_worker->active_request_id(), decision.rule_id, "capsid:storage",
                                 "storage", "namespace", decision.resource);
        }
        return true;
    }

    static JSValue js_storage_get(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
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

    static JSValue js_storage_set(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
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
            const capsid::PermissionDecision decision = g_worker->config_.capability_policy.query(
                CAPSID_PERMISSION_STORAGE, storage_namespace, 0);
            g_worker->emit_audit(CAPSID_AUDIT_STAGE_OPERATION, CAPSID_AUDIT_DENY,
                                 g_worker->active_request_id(), decision.rule_id, "capsid:storage",
                                 "storage", "namespace", storage_namespace);
            return JS_ThrowRangeError(ctx, "storage quota exceeded");
        }
        space.bytes = space.bytes - old_size + new_size;
        space.entries[key] = value;
        return JS_UNDEFINED;
    }

    static JSValue js_storage_delete(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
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

    static JSValue js_storage_clear(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        std::string storage_namespace;
        std::string unused_key;
        std::string unused_value;
        if (!storage_arguments(ctx, argc, argv, 1, &storage_namespace, &unused_key,
                               &unused_value)) {
            return JS_EXCEPTION;
        }
        g_worker->storage_.erase(storage_namespace);
        return JS_UNDEFINED;
    }

    static JSValue js_storage_keys(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        std::string storage_namespace;
        std::string unused_key;
        std::string unused_value;
        if (!storage_arguments(ctx, argc, argv, 1, &storage_namespace, &unused_key,
                               &unused_value)) {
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

    static int storage_module_init(JSContext* ctx, JSModuleDef* module) {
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

    static JSValue js_stdio_write(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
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
        const capsid::PermissionDecision decision =
            g_worker->config_.capability_policy.query(CAPSID_PERMISSION_STDIO, stream, 0);
        if (decision.resource != stream ||
            (stream != "stdin" && stream != "stdout" && stream != "stderr")) {
            g_worker->emit_audit(CAPSID_AUDIT_STAGE_OPERATION, CAPSID_AUDIT_DENY,
                                 g_worker->active_request_id(), 0, "capsid:stdio", "stdio",
                                 "stream", "<invalid>");
            return JS_ThrowRangeError(ctx, "invalid stdio stream");
        }
        if (decision.state == CAPSID_PERMISSION_STATE_UNAVAILABLE) {
            g_worker->emit_audit(CAPSID_AUDIT_STAGE_OPERATION, CAPSID_AUDIT_UNAVAILABLE,
                                 g_worker->active_request_id(), 0, "capsid:stdio", "stdio",
                                 "stream", stream);
            return JS_ThrowReferenceError(ctx, "stdio stream is unavailable: %s", stream.c_str());
        }
        if (decision.state != CAPSID_PERMISSION_STATE_GRANTED) {
            g_worker->emit_audit(CAPSID_AUDIT_STAGE_OPERATION, CAPSID_AUDIT_DENY,
                                 g_worker->active_request_id(), decision.rule_id, "capsid:stdio",
                                 "stdio", "stream", stream);
            return JS_ThrowReferenceError(ctx, "stdio access denied: %s", stream.c_str());
        }
        if (message.size() > kStdioMessageLimit) {
            g_worker->emit_audit(CAPSID_AUDIT_STAGE_OPERATION, CAPSID_AUDIT_DENY,
                                 g_worker->active_request_id(), decision.rule_id, "capsid:stdio",
                                 "stdio", "stream", stream);
            return JS_ThrowRangeError(ctx, "stdio message exceeds 16384 bytes");
        }
        if (g_worker->stdio_allow_audited_.insert(stream).second) {
            g_worker->emit_audit(CAPSID_AUDIT_STAGE_OPERATION, CAPSID_AUDIT_ALLOW,
                                 g_worker->active_request_id(), decision.rule_id, "capsid:stdio",
                                 "stdio", "stream", stream);
        }
        capsid::protocol::Frame frame;
        frame.type = capsid::protocol::kLog;
        frame.flags = 0;
        frame.request_id = g_worker->active_request_id();
        append_string16(&frame.payload, reinterpret_cast<const uint8_t*>(stream.data()),
                        stream.size());
        frame.payload.insert(frame.payload.end(), message.begin(), message.end());
        if (!g_worker->queue_output(frame)) {
            return JS_ThrowInternalError(ctx, "stdio output queue is full");
        }
        return JS_UNDEFINED;
    }

    static int stdio_module_init(JSContext* ctx, JSModuleDef* module) {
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

    static int open_read_path(const std::string& path, int flags) {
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
            const int next = openat(dir_fd, component.c_str(),
                                    (last ? flags : O_RDONLY | O_DIRECTORY) | O_CLOEXEC |
                                        O_NOFOLLOW | O_NONBLOCK);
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

    static bool fs_path(JSContext* ctx, int argc, JSValueConst* argv, std::string* path,
                        capsid::PermissionDecision* decision) {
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
        *decision = g_worker->config_.capability_policy.query(CAPSID_PERMISSION_READ, *path, 0);
        if (decision->resource != *path) {
            g_worker->emit_audit(CAPSID_AUDIT_STAGE_OPERATION, CAPSID_AUDIT_DENY,
                                 g_worker->active_request_id(), 0, "capsid:fs", "read", "path",
                                 "<invalid>");
            JS_ThrowRangeError(ctx, "invalid filesystem path");
            return false;
        }
        if (decision->state != CAPSID_PERMISSION_STATE_GRANTED) {
            g_worker->emit_audit(CAPSID_AUDIT_STAGE_OPERATION, CAPSID_AUDIT_DENY,
                                 g_worker->active_request_id(), decision->rule_id, "capsid:fs",
                                 "read", "path", decision->resource);
            JS_ThrowReferenceError(ctx, "filesystem access denied: %s", path->c_str());
            return false;
        }
        if (g_worker->fs_allow_audited_.insert(*path).second) {
            g_worker->emit_audit(CAPSID_AUDIT_STAGE_OPERATION, CAPSID_AUDIT_ALLOW,
                                 g_worker->active_request_id(), decision->rule_id, "capsid:fs",
                                 "read", "path", decision->resource);
        }
        return true;
    }

    static JSValue fs_open_error(JSContext* ctx, const std::string& path,
                                 const capsid::PermissionDecision& decision, int error_number) {
        g_worker->emit_audit(CAPSID_AUDIT_STAGE_OPERATION, CAPSID_AUDIT_DENY,
                             g_worker->active_request_id(), decision.rule_id, "capsid:fs", "read",
                             "path", path);
        if (error_number == ELOOP) {
            return JS_ThrowReferenceError(ctx, "filesystem symlinks are disabled");
        }
        if (error_number == ENOSYS) {
            return JS_ThrowReferenceError(ctx, "secure filesystem access is unavailable");
        }
        return JS_ThrowReferenceError(ctx, "filesystem operation failed");
    }

    static JSValue js_fs_read_text(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        std::string path;
        capsid::PermissionDecision decision;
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
        if (fstat(descriptor, &info) != 0 || !CAPSID_FS_ISREG(info.st_mode)) {
            const int saved = errno == 0 ? EINVAL : errno;
            close(descriptor);
            return fs_open_error(ctx, path, decision, saved);
        }
        if (info.st_size < 0 || static_cast<uint64_t>(info.st_size) > kFsFileLimit) {
            close(descriptor);
            g_worker->emit_audit(CAPSID_AUDIT_STAGE_OPERATION, CAPSID_AUDIT_DENY,
                                 g_worker->active_request_id(), decision.rule_id, "capsid:fs",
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

    static JSValue js_fs_stat(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        std::string path;
        capsid::PermissionDecision decision;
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
            (!CAPSID_FS_ISREG(info.st_mode) && !CAPSID_FS_ISDIR(info.st_mode))) {
            const int saved = errno == 0 ? EINVAL : errno;
            close(descriptor);
            return fs_open_error(ctx, path, decision, saved);
        }
        close(descriptor);
        JSValue result = JS_NewObject(ctx);
        if (JS_IsException(result)) {
            return result;
        }
        const char* type = CAPSID_FS_ISDIR(info.st_mode) ? "directory" : "file";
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

    static JSValue js_fs_list(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
        std::string path;
        capsid::PermissionDecision decision;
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
            g_worker->emit_audit(CAPSID_AUDIT_STAGE_OPERATION, CAPSID_AUDIT_DENY,
                                 g_worker->active_request_id(), decision.rule_id, "capsid:fs",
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

    static int fs_module_init(JSContext* ctx, JSModuleDef* module) {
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

    static JSModuleDef* module_load(JSContext* ctx, const char* name, void*,
                                    JSValueConst attributes) {
        (void)attributes;
#ifdef CAPSID_BENCHMARK_SQLITE_ONLY
        if (name && std::strcmp(name, "capsid:sqlite") == 0) {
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
        if (name && std::strcmp(name, "capsid:env") == 0) {
            JSModuleDef* module = JS_NewCModule(ctx, name, env_module_init);
            if (!module || JS_AddModuleExport(ctx, module, "env") < 0) {
                return NULL;
            }
            return module;
        }
        if (name && std::strcmp(name, "capsid:system") == 0) {
            JSModuleDef* module = JS_NewCModule(ctx, name, system_module_init);
            if (!module || JS_AddModuleExport(ctx, module, "system") < 0) {
                return NULL;
            }
            return module;
        }
        if (name && std::strcmp(name, "capsid:storage") == 0) {
            JSModuleDef* module = JS_NewCModule(ctx, name, storage_module_init);
            if (!module || JS_AddModuleExport(ctx, module, "storage") < 0) {
                return NULL;
            }
            return module;
        }
        if (name && std::strcmp(name, "capsid:stdio") == 0) {
            JSModuleDef* module = JS_NewCModule(ctx, name, stdio_module_init);
            if (!module || JS_AddModuleExport(ctx, module, "stdio") < 0) {
                return NULL;
            }
            return module;
        }
        if (name && std::strcmp(name, "capsid:fs") == 0) {
            JSModuleDef* module = JS_NewCModule(ctx, name, fs_module_init);
            if (!module || JS_AddModuleExport(ctx, module, "fs") < 0) {
                return NULL;
            }
            return module;
        }
        if (name && std::strncmp(name, "capsid:binding/", 15) == 0) {
            return binding_facade_load(ctx, name, NULL, attributes);
        }
        if (!name || std::strcmp(name, "capsid:permissions") != 0) {
            JS_ThrowReferenceError(ctx, "module is unavailable: %s", name ? name : "<unknown>");
            return NULL;
        }
        JSModuleDef* module = JS_NewCModule(ctx, name, permissions_module_init);
        if (!module || JS_AddModuleExport(ctx, module, "permissions") < 0) {
            return NULL;
        }
        return module;
    }

    static JSModuleDef* binding_facade_load(JSContext* ctx, const char* name, void* opaque,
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

    static char* normalize_module(JSContext* ctx, const char* base_name, const char* name,
                                  void* opaque) {
        WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
        const std::string module = name ? name : "<unknown>";
#ifdef CAPSID_BENCHMARK_SQLITE_ONLY
        if (module == "capsid:sqlite" || module == "tjs:internal/core") {
            self->emit_audit(CAPSID_AUDIT_STAGE_MODULE, CAPSID_AUDIT_ALLOW, 0, 0, module,
                             "benchmark-only module", "specifier", module);
            return js_strdup(ctx, module.c_str());
        }
#endif
        const bool trusted_utility_import = base_name &&
                                            std::strcmp(base_name, "tjs:hashing") == 0 &&
                                            module == "tjs:internal/core";
        if (trusted_utility_import) {
            self->emit_audit(CAPSID_AUDIT_STAGE_MODULE, CAPSID_AUDIT_ALLOW, 0, 0, module,
                             "trusted utility dependency", "specifier", module);
            return js_strdup(ctx, module.c_str());
        }
        if (module.compare(0, 15, "capsid:binding/") == 0) {
            // §2.4/§7.6: Bindings are declared by LOAD_BINDING frames. A
            // declared import resolves to the synthetic facade; an
            // undeclared one fails here — it never lazily creates a
            // Binding Runtime.
            if (self->binding_table_index_.count(module.substr(15)) == 0) {
                self->denied_module_ = module;
                self->module_error_ = "binding is not declared: " + module;
                self->emit_audit(CAPSID_AUDIT_STAGE_MODULE, CAPSID_AUDIT_DENY, 0, 0, module,
                                 "binding", "specifier", module);
                JS_ThrowReferenceError(ctx, "%s", self->module_error_.c_str());
                return NULL;
            }
            self->emit_audit(CAPSID_AUDIT_STAGE_MODULE, CAPSID_AUDIT_ALLOW, 0, 0, module, "binding",
                             "specifier", module);
            return js_strdup(ctx, module.c_str());
        }
        const capsid::ModuleDecision decision =
            self->config_.capability_policy.module_decision(module);
        if (decision == capsid::kModuleGranted) {
            self->emit_audit(CAPSID_AUDIT_STAGE_MODULE, CAPSID_AUDIT_ALLOW, 0, 0, module, "module",
                             "specifier", module);
            return js_strdup(ctx, module.c_str());
        }

        self->denied_module_ = module;
        capsid_audit_stage stage = CAPSID_AUDIT_STAGE_MODULE;
        capsid_audit_decision audit = CAPSID_AUDIT_DENY;
        if (decision == capsid::kModuleUnavailable) {
            self->module_error_ = "module is unavailable: " + module;
            stage = CAPSID_AUDIT_STAGE_BUILD;
            audit = CAPSID_AUDIT_UNAVAILABLE;
        } else if (decision == capsid::kModuleForbidden) {
            self->module_error_ = "module is forbidden: " + module;
        } else {
            self->module_error_ = "module is not authorized: " + module;
        }
        self->emit_audit(stage, audit, 0, 0, module, "module", "specifier", module);
        JS_ThrowReferenceError(ctx, "%s", self->module_error_.c_str());
        return NULL;
    }

    static int deny_attributes(JSContext* ctx, void*, JSValueConst attributes) {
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

    void seal_module_loader() {
        JS_SetModuleLoaderFunc2(JS_GetRuntime(ctx_), normalize_module, module_load, deny_attributes,
                                this);
    }

    // --- Binding v1 dual runtime (§5) -----------------------------------

    static bool binding_implementation_module(const std::string& public_name,
                                              std::string* implementation_name) {
        if (!capsid::binding_module_known(public_name) ||
            public_name.compare(0, 7, "capsid:") != 0) {
            return false;
        }
        *implementation_name = "tjs:" + public_name.substr(7);
        return true;
    }

    // TJS bytecode retains its upstream internal import names. Only these
    // audited dependency edges may cross the private alias boundary; package
    // source itself can name only the public capsid:* side.
    static bool binding_internal_dependency(const char* base_name,
                                            const std::string& requested_name,
                                            std::string* public_name) {
        struct Dependency {
            const char* base;
            const char* requested;
            const char* public_alias;
        };
        static const Dependency dependencies[] = {
            {"tjs:hashing", "tjs:internal/core", "capsid:internal/core"},
            {"tjs:path", "tjs:internal/path", "capsid:internal/path"},
            {"tjs:sqlite", "tjs:internal/core", "capsid:internal/core"},
            {"tjs:wasi", "tjs:internal/core", "capsid:internal/core"},
        };
        if (base_name == nullptr) {
            return false;
        }
        for (const Dependency& dependency : dependencies) {
            if (std::strcmp(base_name, dependency.base) == 0 &&
                requested_name == dependency.requested) {
                *public_name = dependency.public_alias;
                return true;
            }
        }
        return false;
    }

    // The Binding Runtime module gate authorizes the public Capsid name, then
    // normalizes it to the private TJS implementation module. The package
    // contract and policy never contain tjs:* names.
    static char* binding_normalize_module(JSContext* ctx, const char* base_name, const char* name,
                                          void* opaque) {
        WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
        const std::string module = name ? name : "";
        // Linking needs the package identity, but that identity must never
        // become a native-operation token. Dynamic imports during a method
        // dispatch use the active immutable Binding identity instead.
        const std::string& binding_id = !self->loading_binding_id_.empty()
                                            ? self->loading_binding_id_
                                            : self->current_binding_id_;
        const capsid::BindingPolicy* policy = self->binding_policies_.policy(binding_id);
        std::string public_module = module;
        std::string implementation_module;
        const bool public_import = binding_implementation_module(module, &implementation_module);
        const bool internal_dependency =
            !public_import && binding_internal_dependency(base_name, module, &public_module);
        if (internal_dependency) {
            implementation_module = module;
        }
        if ((!public_import && !internal_dependency) || policy == NULL ||
            policy->module_decision(public_module) != capsid::kModuleGranted) {
            JS_ThrowReferenceError(ctx, "module is not authorized for this binding: %s",
                                   module.c_str());
            return NULL;
        }
        return js_strdup(ctx, implementation_module.c_str());
    }

    static JSModuleDef* binding_module_load(JSContext* ctx, const char* name, void* opaque,
                                            JSValueConst attributes) {
        (void)opaque;
        // Normalization already authorized the public alias or an audited
        // internal dependency edge. The upstream loader sees only its private
        // implementation name.
        return tjs_module_loader(ctx, name, NULL, attributes);
    }

    static WorkerRuntime* binding_worker_from_context(JSContext* ctx) {
        TJSRuntime* runtime = TJS_GetRuntime(ctx);
        return runtime != NULL ? static_cast<WorkerRuntime*>(TJS_GetBootstrapOpaque(runtime))
                               : NULL;
    }

    static std::string json_escape_fragment(const std::string& value) {
        return capsid::json_escape(value);
    }

    static bool decode_hex4(const char* p, uint16_t* out) {
        uint16_t v = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = p[i];
            int d = -1;
            if (c >= '0' && c <= '9')
                d = c - '0';
            else if (c >= 'a' && c <= 'f')
                d = 10 + (c - 'a');
            else if (c >= 'A' && c <= 'F')
                d = 10 + (c - 'A');
            else
                return false;
            v = static_cast<uint16_t>((v << 4) | static_cast<uint16_t>(d));
        }
        *out = v;
        return true;
    }

    // JS_JSONStringify preserves JS unpaired UTF-16 surrogates (either as raw
    // 3-byte WTF-8 sequences or \ud800..\udfff escapes); normalize any unpaired
    // surrogate to U+FFFD so emitted log JSON is strictly valid UTF-8.
    static void sanitize_json_lone_surrogates(std::string* json) {
        if (!json || json->empty()) {
            return;
        }
        std::string out;
        out.reserve(json->size());
        const size_t n = json->size();
        for (size_t i = 0; i < n;) {
            const unsigned char b0 = static_cast<unsigned char>((*json)[i]);
            if (b0 == '\\' && i + 1 < n) {
                if ((*json)[i + 1] == 'u' && i + 6 <= n) {
                    uint16_t cp = 0;
                    if (decode_hex4(&(*json)[i + 2], &cp) && cp >= 0xD800u && cp <= 0xDFFFu) {
                        if (cp <= 0xDBFFu && i + 12 <= n && (*json)[i + 6] == '\\' &&
                            (*json)[i + 7] == 'u') {
                            uint16_t low = 0;
                            if (decode_hex4(&(*json)[i + 8], &low) && low >= 0xDC00u &&
                                low <= 0xDFFFu) {
                                out.append(*json, i, 12);
                                i += 12;
                                continue;
                            }
                        }
                        out += "\\ufffd";
                        i += 6;
                        continue;
                    }
                }
                out.append(*json, i, 2);
                i += 2;
                continue;
            }
            if (b0 == 0xEDu && i + 2 < n) {
                const unsigned char b1 = static_cast<unsigned char>((*json)[i + 1]);
                const unsigned char b2 = static_cast<unsigned char>((*json)[i + 2]);
                if (b1 >= 0xA0u && b1 <= 0xBFu && (b2 & 0xC0u) == 0x80u) {
                    out += "\xEF\xBF\xBD";
                    i += 3;
                    continue;
                }
            }
            out.push_back((*json)[i]);
            ++i;
        }
        if (out != *json) {
            json->swap(out);
        }
    }

    static void replace_all(std::string* text, const std::string& needle, const char* replacement) {
        if (needle.empty()) {
            return;
        }
        size_t offset = 0;
        const size_t replacement_size = std::strlen(replacement);
        while ((offset = text->find(needle, offset)) != std::string::npos) {
            text->replace(offset, needle.size(), replacement);
            offset += replacement_size;
        }
    }

    void redact_binding_log(const std::string& binding_id, std::string* text) const {
        const std::map<std::string, std::vector<std::string>>::const_iterator found =
            binding_log_secret_values_.find(binding_id);
        if (found == binding_log_secret_values_.end()) {
            return;
        }
        for (const std::string& secret : found->second) {
            replace_all(text, secret, "[REDACTED]");
            const std::string escaped = json_escape_fragment(secret);
            if (escaped != secret) {
                replace_all(text, escaped, "[REDACTED]");
            }
        }
    }

    void redact_binding_log_fields(const std::string& binding_id, std::string* text) const {
        const std::map<std::string, std::vector<std::string>>::const_iterator found =
            binding_log_secret_values_.find(binding_id);
        if (found == binding_log_secret_values_.end()) {
            return;
        }
        // `text` is JSON. Replacing a raw secret such as `"` or `{` could
        // rewrite JSON syntax rather than a string value. Match the JSON
        // representation instead, then parse the redacted result below.
        // If an unescaped punctuation-only secret is ambiguous with JSON
        // syntax, the parse fails and the log call emits nothing: fail
        // closed rather than forwarding either a secret or malformed JSON.
        for (const std::string& secret : found->second) {
            replace_all(text, json_escape_fragment(secret), "[REDACTED]");
        }
    }

    static JSValue binding_log_fn(JSContext* ctx, JSValue this_val, int argc, JSValue* argv,
                                  int magic, JSValue* func_data) {
        (void)this_val;
        static const char* const levels[] = {"debug", "info", "warn", "error"};
        const char* level = levels[magic & 3];
        std::string message;
        if (argc > 0 && !JS_IsUndefined(argv[0])) {
            size_t length = 0;
            const char* text = JS_ToCStringLen(ctx, &length, argv[0]);
            if (text == NULL) {
                return JS_EXCEPTION;
            }
            message.assign(text, length);
            JS_FreeCString(ctx, text);
        }
        std::string fields = "{}";
        if (argc > 1 && !JS_IsUndefined(argv[1])) {
            const bool is_array = JS_IsArray(argv[1]);
            if (!JS_IsObject(argv[1]) || JS_IsNull(argv[1]) || is_array || JS_IsProxy(argv[1])) {
                return JS_ThrowTypeError(ctx, "binding log fields must be a non-Proxy object");
            }
            JSValue encoded = JS_JSONStringify(ctx, argv[1], JS_UNDEFINED, JS_UNDEFINED);
            if (JS_IsException(encoded)) {
                return encoded;
            }
            if (JS_IsUndefined(encoded)) {
                JS_FreeValue(ctx, encoded);
                return JS_ThrowTypeError(ctx, "binding log fields must serialize to an object");
            }
            size_t length = 0;
            const char* text = JS_ToCStringLen(ctx, &length, encoded);
            if (text == NULL) {
                JS_FreeValue(ctx, encoded);
                return JS_EXCEPTION;
            }
            fields.assign(text, length);
            JS_FreeCString(ctx, text);
            JS_FreeValue(ctx, encoded);
            sanitize_json_lone_surrogates(&fields);
        }
        if (message.size() > kStdioMessageLimit || fields.size() > kStdioMessageLimit) {
            return JS_ThrowRangeError(ctx, "binding log message or fields exceeds 16384 bytes");
        }
        WorkerRuntime* self = binding_worker_from_context(ctx);
        if (!self) {
            return JS_ThrowInternalError(ctx, "binding log runtime owner is unavailable");
        }
        size_t binding_id_size = 0;
        const char* binding_id_text = JS_ToCStringLen(ctx, &binding_id_size, func_data[0]);
        if (binding_id_text == NULL) {
            return JS_EXCEPTION;
        }
        const std::string binding_id(binding_id_text, binding_id_size);
        JS_FreeCString(ctx, binding_id_text);
        // The log object belongs to exactly one Binding. A call from another
        // Binding is rejected. During factory warm-up there is no dispatch
        // window; the loading identity is the authoritative owner there.
        const std::string& authoritative_binding = !self->current_binding_id_.empty()
                                                       ? self->current_binding_id_
                                                       : self->loading_binding_id_;
        if (authoritative_binding != binding_id) {
            return JS_ThrowTypeError(ctx,
                                     "binding log object cannot be called from another binding");
        }
        self->redact_binding_log(binding_id, &message);
        self->redact_binding_log_fields(binding_id, &fields);
        if (message.size() > kStdioMessageLimit || fields.size() > kStdioMessageLimit) {
            return JS_ThrowRangeError(ctx, "redacted binding log exceeds 16384 bytes");
        }
        JSValue validated_fields =
            JS_ParseJSON(ctx, fields.data(), fields.size(), "<binding-log-fields>");
        if (JS_IsException(validated_fields)) {
            return validated_fields;
        }
        const bool fields_is_array = JS_IsArray(validated_fields);
        const bool fields_is_object =
            JS_IsObject(validated_fields) && !JS_IsNull(validated_fields) && !fields_is_array;
        JS_FreeValue(ctx, validated_fields);
        if (!fields_is_object) {
            return JS_ThrowTypeError(ctx, "binding log fields must serialize to an object");
        }
        capsid::protocol::Frame frame;
        frame.type = capsid::protocol::kLog;
        frame.flags = capsid::protocol::kFlagBindingLog;
        frame.request_id = self->current_binding_request_id_;
        append_string16(&frame.payload, reinterpret_cast<const uint8_t*>(binding_id.data()),
                        binding_id.size());
        append_string16(&frame.payload, reinterpret_cast<const uint8_t*>(level),
                        std::strlen(level));
        append_string32(&frame.payload, reinterpret_cast<const uint8_t*>(message.data()),
                        message.size());
        append_string32(&frame.payload, reinterpret_cast<const uint8_t*>(fields.data()),
                        fields.size());
        if (!self->queue_output(frame)) {
            return JS_ThrowInternalError(ctx, "binding log output queue is full");
        }
        return JS_UNDEFINED;
    }

    JSValue build_binding_log_object(JSContext* ctx, const std::string& binding_id) {
        JSValue log = JS_NewObjectProto(ctx, JS_NULL);
        if (JS_IsException(log)) {
            return log;
        }
        static const char* const names[] = {"debug", "info", "warn", "error"};
        for (int index = 0; index < 4; ++index) {
            JSValue data[1] = {JS_NewStringLen(ctx, binding_id.data(), binding_id.size())};
            if (JS_IsException(data[0])) {
                JS_FreeValue(ctx, log);
                return JS_EXCEPTION;
            }
            JSValue function =
                JS_NewCFunctionData2(ctx, binding_log_fn, names[index], 1, index, 1, data);
            JS_FreeValue(ctx, data[0]);
            if (JS_IsException(function)) {
                JS_FreeValue(ctx, log);
                return JS_EXCEPTION;
            }
            if (JS_SetPropertyStr(ctx, log, names[index], function) < 0) {
                JS_FreeValue(ctx, log);
                return JS_EXCEPTION;
            }
        }
        if (JS_FreezeObject(ctx, log) < 0) {
            JS_FreeValue(ctx, log);
            return JS_EXCEPTION;
        }
        return log;
    }

    static JSValue binding_on_shutdown_fn(JSContext* ctx, JSValue this_val, int argc, JSValue* argv,
                                          int magic, JSValue* func_data) {
        (void)this_val;
        (void)magic;
        WorkerRuntime* self = binding_worker_from_context(ctx);
        if (!self) {
            return JS_ThrowInternalError(ctx, "binding onShutdown runtime owner is unavailable");
        }
        size_t binding_id_size = 0;
        const char* binding_id_text = JS_ToCStringLen(ctx, &binding_id_size, func_data[0]);
        if (binding_id_text == NULL) {
            return JS_EXCEPTION;
        }
        const std::string binding_id(binding_id_text, binding_id_size);
        JS_FreeCString(ctx, binding_id_text);
        const std::string& authoritative_binding = !self->current_binding_id_.empty()
                                                       ? self->current_binding_id_
                                                       : self->loading_binding_id_;
        BindingRuntimeMethodTable* table = NULL;
        if (self->loading_binding_table_ != NULL && self->loading_binding_id_ == binding_id) {
            table = self->loading_binding_table_;
        } else {
            std::map<std::string, size_t>::const_iterator found =
                self->binding_table_index_.find(binding_id);
            if (found != self->binding_table_index_.end() &&
                found->second < self->binding_tables_.size()) {
                table = &self->binding_tables_[found->second];
            }
        }
        return capsid::register_binding_shutdown_callback(
            ctx, authoritative_binding, binding_id,
            self->shutting_down_ || self->binding_shutdown_in_progress_ ||
                self->destroying_runtimes_ || self->poisoned_,
            table && table->ctx == ctx ? &table->shutdown_callbacks : nullptr,
            argc > 0 ? argv[0] : JS_UNDEFINED);
    }

    JSValue build_binding_on_shutdown_fn(JSContext* ctx, const std::string& binding_id) {
        JSValue data[1] = {JS_NewStringLen(ctx, binding_id.data(), binding_id.size())};
        if (JS_IsException(data[0])) {
            return JS_EXCEPTION;
        }
        JSValue function =
            JS_NewCFunctionData2(ctx, binding_on_shutdown_fn, "onShutdown", 1, 0, 1, data);
        JS_FreeValue(ctx, data[0]);
        return function;
    }

    // Prepares JSON-derived factory inputs without executing user-visible
    // property access. Plain objects receive null prototypes recursively;
    // arrays keep Array.prototype but are recursively frozen. JSON and the
    // Host-created secrets object cannot contain cycles, proxies, symbols or
    // accessors, nevertheless every one is rejected explicitly so this
    // helper remains safe if its callers evolve.
    static bool prepare_binding_init_value(JSContext* ctx, JSValueConst value, size_t depth,
                                           std::string* reason) {
        if (!JS_IsObject(value)) {
            return true;
        }
        if (depth > 64) {
            *reason = "factory input exceeds the nesting limit";
            return false;
        }
        if (JS_IsProxy(value)) {
            *reason = "factory input contains a Proxy";
            return false;
        }
        JSPropertyEnum* tab = NULL;
        uint32_t count = 0;
        if (JS_GetOwnPropertyNames(ctx, &tab, &count, value,
                                   JS_GPN_STRING_MASK | JS_GPN_SYMBOL_MASK | JS_GPN_SET_ENUM) < 0) {
            *reason = "factory input property enumeration failed";
            return false;
        }
        for (uint32_t index = 0; index < count; ++index) {
            JSValue atom_value = JS_AtomToValue(ctx, tab[index].atom);
            const bool is_symbol = JS_IsSymbol(atom_value);
            JS_FreeValue(ctx, atom_value);
            if (is_symbol) {
                JS_FreePropertyEnum(ctx, tab, count);
                *reason = "factory input contains a symbol property";
                return false;
            }
            JSPropertyDescriptor descriptor;
            const int present = JS_GetOwnProperty(ctx, &descriptor, value, tab[index].atom);
            if (present <= 0) {
                JS_FreePropertyEnum(ctx, tab, count);
                *reason = "factory input property is unreadable";
                return false;
            }
            const bool is_accessor =
                !JS_IsUndefined(descriptor.getter) || !JS_IsUndefined(descriptor.setter);
            if (is_accessor) {
                JS_FreeValue(ctx, descriptor.getter);
                JS_FreeValue(ctx, descriptor.setter);
                JS_FreeValue(ctx, descriptor.value);
                JS_FreePropertyEnum(ctx, tab, count);
                *reason = "factory input contains an accessor";
                return false;
            }
            const bool child_ok =
                prepare_binding_init_value(ctx, descriptor.value, depth + 1, reason);
            JS_FreeValue(ctx, descriptor.getter);
            JS_FreeValue(ctx, descriptor.setter);
            JS_FreeValue(ctx, descriptor.value);
            if (!child_ok) {
                JS_FreePropertyEnum(ctx, tab, count);
                return false;
            }
        }
        JS_FreePropertyEnum(ctx, tab, count);
        if (!JS_IsArray(value) && JS_SetPrototype(ctx, value, JS_NULL) < 0) {
            *reason = "factory input prototype could not be removed";
            return false;
        }
        if (JS_FreezeObject(ctx, value) < 0) {
            *reason = "factory input could not be frozen";
            return false;
        }
        return true;
    }

    static std::string js_error_text(JSContext* ctx) {
        JSValue exception = JS_GetException(ctx);
        const char* text = JS_ToCString(ctx, exception);
        std::string result = text ? text : "<unprintable>";
        if (text != NULL) {
            JS_FreeCString(ctx, text);
        }
        JS_FreeValue(ctx, exception);
        return result;
    }

    // Loads one binding package into the Binding Runtime: evaluate the
    // module, call the synchronous factory with (config, secrets, log),
    // and freeze the returned method table. Any violation fails the
    // worker startup (generation warmup failure, §2.4).
    bool load_binding_package(const capsid::WorkerBindingDescriptor& descriptor,
                              BindingRuntimeMethodTable* table, std::string* error) {
        JSContext* ctx = table->ctx;
        const std::string module_name = "capsid:binding/" + descriptor.name;
        // Mirror the production bundle sequence: compile only, resolve the
        // module graph, evaluate, drain the job queue, then read the
        // exports from the namespace. The lexer contract is the same as
        // load_application: end-of-input lookahead expects a readable NUL
        // sentinel, so compile from a NUL-terminated copy.
        const std::string source_nul(reinterpret_cast<const char*>(descriptor.source.data()),
                                     descriptor.source.size());
        JSValue module = JS_Eval(ctx, source_nul.c_str(), source_nul.size(), module_name.c_str(),
                                 JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
        if (JS_IsException(module)) {
            *error =
                "binding '" + descriptor.name + "' module compile failed: " + js_error_text(ctx);
            JS_FreeValue(ctx, module);
            return false;
        }
        if (JS_ResolveModule(ctx, module) < 0) {
            *error =
                "binding '" + descriptor.name + "' module resolution failed: " + js_error_text(ctx);
            JS_FreeValue(ctx, module);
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
        JSValue evaluation = JS_EvalFunction(ctx, JS_DupValue(ctx, module));
        if (JS_IsException(evaluation)) {
            JS_FreeValue(ctx, module);
            *error =
                "binding '" + descriptor.name + "' module evaluation failed: " + js_error_text(ctx);
            return false;
        }
        tjs__execute_jobs(ctx);
        if (JS_PromiseState(ctx, evaluation) == JS_PROMISE_REJECTED) {
            JSValue reason = JS_PromiseResult(ctx, evaluation);
            *error = "binding '" + descriptor.name +
                     "' module evaluation rejected: " + to_string(ctx, reason);
            JS_FreeValue(ctx, reason);
            JS_FreeValue(ctx, evaluation);
            JS_FreeValue(ctx, module);
            return false;
        }
        if (JS_PromiseState(ctx, evaluation) == JS_PROMISE_PENDING) {
            *error = "binding '" + descriptor.name +
                     "' top-level await must settle without external I/O";
            JS_FreeValue(ctx, evaluation);
            JS_FreeValue(ctx, module);
            return false;
        }
        JS_FreeValue(ctx, evaluation);
        JSValue module_namespace = JS_GetModuleNamespace(ctx, definition);
        JS_FreeValue(ctx, module);
        if (JS_IsException(module_namespace)) {
            *error = "binding '" + descriptor.name +
                     "' namespace resolution failed: " + js_error_text(ctx);
            JS_FreeValue(ctx, module_namespace);
            return false;
        }
        JSValue factory = JS_GetPropertyStr(ctx, module_namespace, "default");
        JS_FreeValue(ctx, module_namespace);
        if (!JS_IsFunction(ctx, factory)) {
            JS_FreeValue(ctx, factory);
            *error =
                "binding '" + descriptor.name + "' default export is not a synchronous factory";
            return false;
        }
        JSValue config = JS_ParseJSON(ctx, descriptor.config_json.data(),
                                      descriptor.config_json.size(), "binding-config");
        if (JS_IsException(config)) {
            *error =
                "binding '" + descriptor.name + "' config is not valid JSON: " + js_error_text(ctx);
            JS_FreeValue(ctx, config);
            JS_FreeValue(ctx, factory);
            return false;
        }
        if (!JS_IsObject(config) || JS_IsArray(config)) {
            *error = "binding '" + descriptor.name + "' config must be a JSON object";
            JS_FreeValue(ctx, config);
            JS_FreeValue(ctx, factory);
            return false;
        }
        JSValue secrets = JS_NewObjectProto(ctx, JS_NULL);
        if (JS_IsException(secrets)) {
            *error = "binding '" + descriptor.name + "' secrets object allocation failed";
            JS_FreeValue(ctx, secrets);
            JS_FreeValue(ctx, config);
            JS_FreeValue(ctx, factory);
            return false;
        }
        for (size_t index = 0; index < descriptor.secrets.size(); ++index) {
            JSValue secret_value = JS_NewStringLen(
                ctx, reinterpret_cast<const char*>(descriptor.secrets[index].value.data()),
                descriptor.secrets[index].value.size());
            if (JS_IsException(secret_value) ||
                JS_SetPropertyStr(ctx, secrets, descriptor.secrets[index].key.c_str(),
                                  secret_value) < 0) {
                *error = "binding '" + descriptor.name +
                         "' secrets object construction failed: " + js_error_text(ctx);
                JS_FreeValue(ctx, secrets);
                JS_FreeValue(ctx, config);
                JS_FreeValue(ctx, factory);
                return false;
            }
        }
        std::vector<std::string>& log_secrets = binding_log_secret_values_[descriptor.name];
        log_secrets.clear();
        for (size_t index = 0; index < descriptor.secrets.size(); ++index) {
            const std::vector<uint8_t>& bytes = descriptor.secrets[index].value;
            if (!bytes.empty()) {
                log_secrets.push_back(
                    std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
            }
        }
        std::sort(log_secrets.begin(), log_secrets.end(),
                  [](const std::string& left, const std::string& right) {
                      if (left.size() != right.size()) {
                          return left.size() > right.size();
                      }
                      return left < right;
                  });
        log_secrets.erase(std::unique(log_secrets.begin(), log_secrets.end()), log_secrets.end());
        // §2.4: every plain object in config and secrets is
        // null-prototype and every reachable object/array is frozen. The
        // descriptor walk above never performs JS_GetProperty, so getters
        // cannot execute while the trust boundary is being prepared.
        std::string preparation_error;
        if (!prepare_binding_init_value(ctx, config, 1, &preparation_error) ||
            !prepare_binding_init_value(ctx, secrets, 1, &preparation_error)) {
            if (JS_HasException(ctx)) {
                preparation_error += ": " + js_error_text(ctx);
            }
            *error =
                "binding '" + descriptor.name + "' invalid factory input: " + preparation_error;
            JS_FreeValue(ctx, secrets);
            JS_FreeValue(ctx, config);
            JS_FreeValue(ctx, factory);
            return false;
        }
        JSValue log = build_binding_log_object(ctx, descriptor.name);
        if (JS_IsException(log)) {
            *error = "binding '" + descriptor.name +
                     "' log object construction failed: " + js_error_text(ctx);
            JS_FreeValue(ctx, log);
            JS_FreeValue(ctx, secrets);
            JS_FreeValue(ctx, config);
            JS_FreeValue(ctx, factory);
            return false;
        }
        JSValue on_shutdown = build_binding_on_shutdown_fn(ctx, descriptor.name);
        if (JS_IsException(on_shutdown)) {
            *error = "binding '" + descriptor.name +
                     "' onShutdown construction failed: " + js_error_text(ctx);
            JS_FreeValue(ctx, on_shutdown);
            JS_FreeValue(ctx, log);
            JS_FreeValue(ctx, secrets);
            JS_FreeValue(ctx, config);
            JS_FreeValue(ctx, factory);
            return false;
        }
        // §2.4: the factory runs outside any binding context — factory
        // initialization is pure JavaScript, so every native gate fails
        // closed during it.
        current_binding_id_.clear();
        current_binding_request_id_ = 0;
        // §2.4: the factory receives one frozen object argument
        // { config, secrets, log, onShutdown }. Duplicates are transferred
        // into `init`; the local references are released immediately after
        // freezing it.
        JSValue init = JS_NewObjectProto(ctx, JS_NULL);
        if (JS_IsException(init) ||
            JS_SetPropertyStr(ctx, init, "config", JS_DupValue(ctx, config)) < 0 ||
            JS_SetPropertyStr(ctx, init, "secrets", JS_DupValue(ctx, secrets)) < 0 ||
            JS_SetPropertyStr(ctx, init, "log", JS_DupValue(ctx, log)) < 0 ||
            JS_SetPropertyStr(ctx, init, "onShutdown", JS_DupValue(ctx, on_shutdown)) < 0 ||
            JS_FreezeObject(ctx, init) < 0) {
            *error = "binding '" + descriptor.name +
                     "' init object construction failed: " + js_error_text(ctx);
            JS_FreeValue(ctx, init);
            JS_FreeValue(ctx, on_shutdown);
            JS_FreeValue(ctx, log);
            JS_FreeValue(ctx, secrets);
            JS_FreeValue(ctx, config);
            JS_FreeValue(ctx, factory);
            return false;
        }
        JS_FreeValue(ctx, on_shutdown);
        JS_FreeValue(ctx, log);
        JS_FreeValue(ctx, secrets);
        JS_FreeValue(ctx, config);
        JSValue args[1] = {init};
        JSValue result = JS_Call(ctx, factory, JS_UNDEFINED, 1, args);
        JS_FreeValue(ctx, init);
        JS_FreeValue(ctx, factory);
        if (JS_IsException(result)) {
            *error = "binding '" + descriptor.name + "' factory threw: " + js_error_text(ctx);
            JS_FreeValue(ctx, result);
            return false;
        }
        if (!JS_IsObject(result)) {
            JS_FreeValue(ctx, result);
            *error = "binding '" + descriptor.name + "' factory must return an object";
            return false;
        }
        // A Proxy can execute arbitrary ownKeys/getOwnPropertyDescriptor
        // traps during discovery. Reject it before making any reflective
        // call, so even a hostile trap is never invoked.
        if (JS_IsProxy(result)) {
            JS_FreeValue(ctx, result);
            *error = "binding '" + descriptor.name + "' factory returned a Proxy method table";
            return false;
        }

        JSPropertyEnum* tab = NULL;
        uint32_t count = 0;
        if (JS_GetOwnPropertyNames(ctx, &tab, &count, result,
                                   JS_GPN_STRING_MASK | JS_GPN_SYMBOL_MASK | JS_GPN_SET_ENUM) < 0) {
            JS_FreeValue(ctx, result);
            *error = "binding '" + descriptor.name + "' method enumeration failed";
            return false;
        }
        std::vector<std::string> method_names;
        for (uint32_t index = 0; index < count; ++index) {
            JSValue atom_value = JS_AtomToValue(ctx, tab[index].atom);
            const bool is_symbol = JS_IsSymbol(atom_value);
            JS_FreeValue(ctx, atom_value);
            if (is_symbol) {
                JS_FreePropertyEnum(ctx, tab, count);
                JS_FreeValue(ctx, result);
                *error =
                    "binding '" + descriptor.name + "' method table contains a symbol property";
                return false;
            }
            const char* name = JS_AtomToCString(ctx, tab[index].atom);
            if (name == NULL) {
                JS_FreePropertyEnum(ctx, tab, count);
                JS_FreeValue(ctx, result);
                *error = "binding '" + descriptor.name + "' method name is not printable";
                return false;
            }
            const std::string method_name(name);
            JS_FreeCString(ctx, name);
            JSPropertyDescriptor member_descriptor;
            if (JS_GetOwnProperty(ctx, &member_descriptor, result, tab[index].atom) != 1) {
                JS_FreePropertyEnum(ctx, tab, count);
                JS_FreeValue(ctx, result);
                *error = "binding '" + descriptor.name + "' method property is unreadable";
                return false;
            }
            const bool is_accessor = !JS_IsUndefined(member_descriptor.getter) ||
                                     !JS_IsUndefined(member_descriptor.setter);
            const bool is_function = JS_IsFunction(ctx, member_descriptor.value);
            JS_FreeValue(ctx, member_descriptor.getter);
            JS_FreeValue(ctx, member_descriptor.setter);
            JS_FreeValue(ctx, member_descriptor.value);
            if (is_accessor) {
                JS_FreePropertyEnum(ctx, tab, count);
                JS_FreeValue(ctx, result);
                *error = "binding '" + descriptor.name +
                         "' method table contains an accessor: " + method_name;
                return false;
            }
            if (!tab[index].is_enumerable) {
                continue;
            }
            if (!capsid::valid_binding_method_name(method_name)) {
                JS_FreePropertyEnum(ctx, tab, count);
                JS_FreeValue(ctx, result);
                *error = "binding '" + descriptor.name +
                         "' exposes an invalid method name: " + method_name;
                return false;
            }
            if (!is_function) {
                JS_FreePropertyEnum(ctx, tab, count);
                JS_FreeValue(ctx, result);
                *error =
                    "binding '" + descriptor.name + "' method is not a function: " + method_name;
                return false;
            }
            // Method identifiers cross the Runtime boundary only as owned
            // bytes. QuickJS atoms belong to one JSRuntime; retaining a
            // Binding atom and decoding it in the User Runtime can address
            // an unrelated or invalid atom slot.
            method_names.push_back(method_name);
        }
        JS_FreePropertyEnum(ctx, tab, count);
        if (method_names.empty() || method_names.size() > 128) {
            JS_FreeValue(ctx, result);
            *error = "binding '" + descriptor.name + "' must expose between 1 and 128 methods";
            return false;
        }
        // Freeze before any queued Promise job can run. Dispatch resolves
        // methods from this exact object, so a package cannot change the
        // audited surface after factory return.
        if (JS_FreezeObject(ctx, result) < 0) {
            *error = "binding '" + descriptor.name +
                     "' method table could not be frozen: " + js_error_text(ctx);
            JS_FreeValue(ctx, result);
            return false;
        }
        table->id = descriptor.name;
        table->policy = binding_policies_.policy(descriptor.name);
        table->factory_object = JS_DupValue(ctx, result);
        table->method_names = std::move(method_names);
        JS_FreeValue(ctx, result);
        return true;
    }

    bool init_binding_runtimes(std::string* error) {
        if (bindings_.empty()) {
            // §7.2: zero bindings keep the exact single-runtime path.
            return true;
        }
        const uint64_t heap_limit = capsid::binding_heap_limit(config_, bindings_.size());
        if (heap_limit < 2 * 1024 * 1024) {
            *error = "insufficient worker memory for Binding heaps (minimum 2 MiB per Binding)";
            return false;
        }
        if (diag_enabled_) {
            std::fprintf(stderr, "BINDING_HEAP_DIAG count=%zu limit_bytes=%llu\n", bindings_.size(),
                         static_cast<unsigned long long>(heap_limit));
        }
        if (!capsid::capture_binding_rpc_intrinsics(ctx_, &user_binding_intrinsics_)) {
            *error = "user runtime RPC intrinsics are unavailable";
            return false;
        }
        // M4D: register the User-side native RpcTarget stub class once per
        // worker runtime (never registered on zero-Binding workers).
        if (binding_handle_stub_class_id_ == 0) {
            JSRuntime* user_rt = JS_GetRuntime(ctx_);
            JS_NewClassID(user_rt, &binding_handle_stub_class_id_);
            JSClassDef def;
            std::memset(&def, 0, sizeof(def));
            def.class_name = "RpcHandleStub";
            def.finalizer = binding_handle_stub_finalizer;
            if (JS_NewClass(user_rt, binding_handle_stub_class_id_, &def) < 0) {
                *error = "failed to register RpcHandleStub class";
                return false;
            }
        }
        // §5.1: one runtime/context per Binding. Each table owns its
        // runtime, globals, module cache and job queue; nothing crosses
        // between Binding packages except the neutral C++ RPC queues.
        for (size_t index = 0; index < bindings_.size(); ++index) {
            BindingRuntimeMethodTable table;
            table.id = bindings_[index].name;
            table.policy = binding_policies_.policy(bindings_[index].name);
            TJSRunOptions options;
            TJS_DefaultOptions(&options);
            options.mem_limit = static_cast<int>(heap_limit);
            options.stack_size = config_.js_stack_size;
            options.skip_run_main = true;
            // The same bootstrap bytecode installs the profile global
            // surface; the bootstrapping_binding_runtime_ flag switches the
            // native layer to the bridge-less Binding shape.
            options.bootstrap = bootstrap;
            options.bootstrap_opaque = this;
            options.shared_loop = TJS_GetLoop(runtime_);
            pending_binding_bridge_ = BindingJsBridge();
            pending_binding_clear_user_timing_scope_ = JS_UNDEFINED;
            bootstrapping_binding_runtime_ = true;
            table.runtime = TJS_NewRuntimeOptions(&options);
            bootstrapping_binding_runtime_ = false;
            if (table.runtime == NULL) {
                pending_binding_bridge_ = BindingJsBridge();
                pending_binding_clear_user_timing_scope_ = JS_UNDEFINED;
                *error = "binding runtime creation failed for " + table.id;
                return false;
            }
            table.ctx = TJS_GetJSContext(table.runtime);
            if (table.ctx == NULL) {
                pending_binding_bridge_ = BindingJsBridge();
                pending_binding_clear_user_timing_scope_ = JS_UNDEFINED;
                release_binding_table(&table);
                *error = "binding runtime has no context: " + table.id;
                return false;
            }
            table.js_bridge = pending_binding_bridge_;
            table.clear_user_timing_scope = pending_binding_clear_user_timing_scope_;
            pending_binding_bridge_ = BindingJsBridge();
            pending_binding_clear_user_timing_scope_ = JS_UNDEFINED;
            JS_SetInterruptHandler(JS_GetRuntime(table.ctx), binding_interrupt_handler, this);
            // Capture this runtime's intrinsics before any Host package
            // evaluates. A package may mutate its own global, but RPC
            // plumbing for this package must continue to use the original
            // Promise and abort operations rather than attacker-visible
            // property lookups.
            JSValue global = JS_GetGlobalObject(table.ctx);
            table.promise_ctor = JS_GetPropertyStr(table.ctx, global, "Promise");
            table.abort_controller_ctor = JS_GetPropertyStr(table.ctx, global, "AbortController");
            // M4D: expose the frozen, unforgeable RpcTarget constructor ONLY on
            // the Binding Runtime globalThis (never in the User Runtime).
            if (JS_IsConstructor(table.ctx, table.js_bridge.rpc_target_ctor)) {
                table.rpc_target_proto =
                    JS_GetPropertyStr(table.ctx, table.js_bridge.rpc_target_ctor, "prototype");
                JS_DefinePropertyValueStr(table.ctx, global, "RpcTarget",
                                          JS_DupValue(table.ctx, table.js_bridge.rpc_target_ctor),
                                          0);
            }
            JS_FreeValue(table.ctx, global);
            if (JS_IsException(table.promise_ctor) ||
                !JS_IsConstructor(table.ctx, table.promise_ctor) ||
                JS_IsException(table.abort_controller_ctor) ||
                !JS_IsConstructor(table.ctx, table.abort_controller_ctor)) {
                release_binding_table(&table);
                *error = "binding runtime intrinsics are unavailable: " + table.id;
                return false;
            }
            table.promise_resolve = JS_GetPropertyStr(table.ctx, table.promise_ctor, "resolve");
            JSValue promise_prototype =
                JS_GetPropertyStr(table.ctx, table.promise_ctor, "prototype");
            if (!JS_IsException(promise_prototype)) {
                table.promise_then = JS_GetPropertyStr(table.ctx, promise_prototype, "then");
            }
            JS_FreeValue(table.ctx, promise_prototype);
            JSValue abort_prototype =
                JS_GetPropertyStr(table.ctx, table.abort_controller_ctor, "prototype");
            if (!JS_IsException(abort_prototype) && JS_IsObject(abort_prototype)) {
                table.abort = JS_GetPropertyStr(table.ctx, abort_prototype, "abort");
                JSAtom signal_atom = JS_NewAtom(table.ctx, "signal");
                JSPropertyDescriptor signal_desc;
                const int has_signal =
                    JS_GetOwnProperty(table.ctx, &signal_desc, abort_prototype, signal_atom);
                JS_FreeAtom(table.ctx, signal_atom);
                if (has_signal > 0) {
                    table.abort_signal_getter = signal_desc.getter;
                    JS_FreeValue(table.ctx, signal_desc.setter);
                    JS_FreeValue(table.ctx, signal_desc.value);
                }
            }
            JS_FreeValue(table.ctx, abort_prototype);
            if (!JS_IsFunction(table.ctx, table.promise_resolve) ||
                !JS_IsFunction(table.ctx, table.promise_then) ||
                !JS_IsFunction(table.ctx, table.abort) ||
                !JS_IsFunction(table.ctx, table.abort_signal_getter)) {
                release_binding_table(&table);
                *error = "binding runtime control intrinsics are unavailable: " + table.id;
                return false;
            }
            if (!capsid::capture_binding_rpc_intrinsics(table.ctx, &table.intrinsics)) {
                release_binding_table(&table);
                *error = "binding runtime RPC intrinsics are unavailable: " + table.id;
                return false;
            }
            JS_SetModuleLoaderFunc2(JS_GetRuntime(table.ctx), binding_normalize_module,
                                    binding_module_load, deny_attributes, this);
            install_binding_async_hooks(table.ctx);
            // Each Binding Runtime's job queue is pumped by the User
            // runtime's loop; it never calls TJS_Run itself.
            TJS_StartRuntimeJobs(table.runtime);
            binding_table_index_[table.id] = binding_tables_.size();
            binding_tables_.push_back(std::move(table));
        }
        return true;
    }

    bool load_binding_packages(std::string* error) {
        if (binding_tables_.empty()) {
            return true;
        }
        for (size_t index = 0; index < binding_tables_.size(); ++index) {
            BindingRuntimeMethodTable& table = binding_tables_[index];
            // Resolve imports as this package, while module evaluation,
            // factory execution and method-table inspection retain no
            // native capability/owner token.
            loading_binding_id_ = table.id;
            loading_binding_table_ = &table;
            current_binding_id_.clear();
            current_binding_request_id_ = 0;
            const bool loaded = load_binding_package(bindings_[index], &table, error);
            loading_binding_table_ = NULL;
            loading_binding_id_.clear();
            current_binding_id_.clear();
            current_binding_request_id_ = 0;
            if (table.unscoped_has_user_timing) {
                clear_binding_user_timing_scope(table, 0);
                table.unscoped_has_user_timing = false;
            }
            if (!loaded) {
                return false;
            }
        }
        binding_scheduler_.configure_bindings(binding_tables_.size());
        if (!binding_scheduler_.attach(TJS_GetLoop(runtime_), binding_scheduler_turn, this)) {
            *error = "binding scheduler failed to attach to the shared loop";
            return false;
        }
        return true;
    }

    // --- Binding v1 RPC (§5.2, §7.6) ------------------------------------

    // The synthetic user facade: capsid:binding/<id> resolves to a frozen
    // default export whose methods enqueue neutral-value calls.
    static JSValue rejected_promise(JSContext* ctx, JSValue error) {
        JSValue resolving[2];
        JSValue promise = JS_NewPromiseCapability(ctx, resolving);
        if (JS_IsException(promise)) {
            JS_FreeValue(ctx, error);
            return promise;
        }
        JSValue ignored = JS_Call(ctx, resolving[1], JS_UNDEFINED, 1, &error);
        JS_FreeValue(ctx, ignored);
        JS_FreeValue(ctx, error);
        JS_FreeValue(ctx, resolving[1]);
        JS_FreeValue(ctx, resolving[0]);
        return promise;
    }

    JSValue build_binding_facade(JSContext* ctx, size_t table_index) {
        const BindingRuntimeMethodTable& table = binding_tables_[table_index];
        JSValue facade = JS_NewObjectProto(ctx, JS_NULL);
        if (JS_IsException(facade)) {
            return facade;
        }
        for (size_t index = 0; index < table.method_names.size(); ++index) {
            JSValue data = JS_NewInt32(ctx, static_cast<int32_t>(table_index));
            JSValue function =
                JS_NewCFunctionData2(ctx, binding_facade_call, table.method_names[index].c_str(), 1,
                                     static_cast<int>(index), 1, &data);
            JS_FreeValue(ctx, data);
            if (JS_IsException(function)) {
                JS_FreeValue(ctx, facade);
                return JS_EXCEPTION;
            }
            if (JS_FreezeObject(ctx, function) < 0) {
                JS_FreeValue(ctx, function);
                JS_FreeValue(ctx, facade);
                return JS_EXCEPTION;
            }
            if (JS_SetPropertyStr(ctx, facade, table.method_names[index].c_str(), function) < 0) {
                JS_FreeValue(ctx, facade);
                return JS_EXCEPTION;
            }
        }
        if (JS_FreezeObject(ctx, facade) < 0) {
            JS_FreeValue(ctx, facade);
            return JS_EXCEPTION;
        }
        return facade;
    }

    struct ExecutionContextData {
        uint64_t request_id;
        uint64_t owner_generation;
    };

    static void execution_context_finalizer(JSRuntime* rt, JSValue val) {
        if (!g_worker || g_worker->execution_context_class_id_ == 0) {
            return;
        }
        ExecutionContextData* data = static_cast<ExecutionContextData*>(
            JS_GetOpaque(val, g_worker->execution_context_class_id_));
        if (data != nullptr) {
            js_free_rt(rt, data);
        }
    }

    static JSValue js_execution_context_ctor(JSContext* ctx, JSValueConst, int, JSValueConst*) {
        return JS_ThrowTypeError(ctx, "Illegal constructor");
    }

    static const uint32_t kMaxWaitUntilPromisesPerInvocation = 64u;

    struct TailGroup {
        RequestToken* token = nullptr;
        uint64_t owner_generation = 0;
        uint32_t pending_count = 0;
        uint64_t tail_deadline_ns = 0;
        bool awaiting_http_terminal = false;
        uint8_t pending_terminal_kind = 0;
    };

    struct PendingTailTerminal {
        uint64_t request_id = 0;
        capsid::protocol::TailLifecyclePayload payload;
    };

    enum class TailAdmissionResult {
        kEmitHttpOnly = 0,
        kDeferBackpressure,
        kStep1PublishedOnly,
        kPublishedWithHttp,
    };

    void emit_wait_until_rejection_log(uint64_t request_id, JSContext* ctx, JSValueConst reason) {
        if (poisoned_ || shutting_down_) {
            return;
        }
        const std::string level = "error";
        const std::string message = std::string("waitUntil rejected: ") + to_string(ctx, reason);
        capsid::protocol::Frame frame;
        frame.type = capsid::protocol::kLog;
        frame.flags = 0;
        frame.request_id = request_id;
        capsid::protocol::append_u16(&frame.payload, static_cast<uint16_t>(level.size()));
        frame.payload.insert(frame.payload.end(), level.begin(), level.end());
        const size_t max_msg = capsid::protocol::kMaxPayloadSize > frame.payload.size()
                                   ? capsid::protocol::kMaxPayloadSize - frame.payload.size()
                                   : 0;
        const size_t copy_len = std::min(message.size(), max_msg);
        frame.payload.insert(frame.payload.end(), message.begin(), message.begin() + copy_len);
        queue_output(frame);
    }

    bool write_tail_lifecycle_frame_now(uint64_t request_id,
                                        const capsid::protocol::TailLifecyclePayload& payload) {
        capsid::protocol::Frame frame;
        frame.version = capsid::protocol::kVersion;
        frame.type = capsid::protocol::kTailLifecycle;
        frame.flags = 0;
        frame.request_id = request_id;
        if (!capsid::protocol::encode_tail_lifecycle(payload, &frame.payload)) {
            return false;
        }
        return queue_output(frame);
    }

    void pump_pending_tail_terminals() {
        while (!pending_tail_terminals_.empty() &&
               has_output_capacity(capsid::protocol::kHeaderSize +
                                   capsid::protocol::kTailLifecyclePayloadSize)) {
            const PendingTailTerminal item = pending_tail_terminals_.front();
            if (!write_tail_lifecycle_frame_now(item.request_id, item.payload)) {
                break;
            }
            pending_tail_terminals_.pop_front();
        }
        if (!pending_tail_terminals_.empty()) {
            update_poll();
            ensure_deadline_timer_armed();
        }
    }

    void enqueue_or_buffer_tail_terminal(uint64_t request_id,
                                         const capsid::protocol::TailLifecyclePayload& payload) {
        if (shutting_down_) {
            return;
        }
        if (pending_tail_terminals_.empty() &&
            has_output_capacity(capsid::protocol::kHeaderSize +
                                capsid::protocol::kTailLifecyclePayloadSize)) {
            if (write_tail_lifecycle_frame_now(request_id, payload)) {
                return;
            }
        }
        PendingTailTerminal item;
        item.request_id = request_id;
        item.payload = payload;
        pending_tail_terminals_.push_back(item);
        update_poll();
        ensure_deadline_timer_armed();
    }

    void abandon_tail_channels(uint64_t request_id, uint64_t owner_generation) {
        (void)request_id;
        try {
            (void)abandon_origin_dials(owner_generation);
        } catch (const std::bad_alloc&) {
            enter_poison("tail channel cancellation allocation failed");
        }
    }

    // Single root invocation finalizer for negotiated Module Worker (module-worker-runtime.md §4.4).
    // Strictly isolated from conn_origin_token by token / token->generation.
    void finalize_invocation(RequestToken* token, uint64_t request_id) {
        if (!token || token->phase == capsid::InvocationPhase::kFinalized) {
            return;
        }
        token->phase = capsid::InvocationPhase::kFinalized;
        token->terminal = true;
        token->hard_terminated = true;
        token->tail_active = false;
        token->deadline_ns = 0;

        auto http_it = http_tokens_by_request_id_.find(request_id);
        if (http_it != http_tokens_by_request_id_.end() && http_it->second == token) {
            http_tokens_by_request_id_.erase(http_it);
        }

        if (ctx_ != NULL) {
            tjs_cancel_context_timers(ctx_, resource_matches_exact_token, token);
            tjs_cancel_context_httpclients(ctx_, resource_matches_exact_token, token);
            cancel_binding_calls_for_owner(request_id, token->generation);
            abandon_tail_channels(request_id, token->generation);
            (void)JS_CancelJobsMatching(JS_GetRuntime(ctx_), match_request_token_context,
                                        match_request_token_subscriber, token);
        }
        apply_gc_threshold_floor();
        if (token->refs == 1 && token->registered && !token->connection_id &&
            !token->connection_dial_id && current_token_ != token &&
            responses_.find(request_id) == responses_.end()) {
            gc_skipped_since_settle_ = true;
            release_token(token);
            return;
        }
        token->last_reclaim_refs_ = token->refs;
        token->reclaim_grace = true;
        request_reclaim(token);
    }

    void drop_candidate_tail_silent(uint64_t request_id) {
        TailGroup* group = candidate_tail_groups_.find_ptr(request_id);
        if (!group) {
            return;
        }
        RequestToken* tok = group->token;
        candidate_tail_groups_.erase(request_id);
        if (tok != NULL) {
            release_token(tok);
        }
    }

    void terminate_published_tail(uint64_t request_id, uint8_t terminal_kind) {
        TailGroup* group = published_tail_groups_.find_ptr(request_id);
        if (!group) {
            return;
        }
        RequestToken* tok = group->token;
        const uint32_t settled = tok ? tok->wait_until_settled : 0;
        const uint32_t rejected = tok ? tok->wait_until_rejected : 0;
        published_tail_groups_.erase(request_id);

        capsid::protocol::TailLifecyclePayload payload;
        payload.event_kind = terminal_kind;
        payload.active_tails_total = static_cast<uint32_t>(published_tail_groups_.size());
        payload.settled_count = settled;
        payload.rejected_count = rejected;
        enqueue_or_buffer_tail_terminal(request_id, payload);

        if (tok != NULL) {
            finalize_invocation(tok, request_id);
            release_token(tok); // Drop the TailGroup's owner ref after finalize.
        }
        flush_output();
    }

    void expire_tails() {
        if (!config_.module_worker_present || published_tail_groups_.empty() ||
            inspector_paused_count_ > 0) {
            return;
        }
        const uint64_t now = uv_hrtime();
        std::vector<uint64_t> expired;
        for (const auto& slot : published_tail_groups_.raw_slots()) {
            if (!slot.occupied) {
                continue;
            }
            const TailGroup& g = slot.second;
            if (!g.awaiting_http_terminal && g.tail_deadline_ns != 0 && now >= g.tail_deadline_ns) {
                expired.push_back(slot.first);
            }
        }
        for (size_t i = 0; i < expired.size(); ++i) {
            terminate_published_tail(expired[i], capsid::protocol::kTailTimedOut);
        }
    }

    void cancel_all_tails_local() {
        std::vector<uint64_t> cands;
        for (const auto& slot : candidate_tail_groups_.raw_slots()) {
            if (slot.occupied) {
                cands.push_back(slot.first);
            }
        }
        for (size_t i = 0; i < cands.size(); ++i) {
            TailGroup* g = candidate_tail_groups_.find_ptr(cands[i]);
            RequestToken* tok = g ? g->token : nullptr;
            candidate_tail_groups_.erase(cands[i]);
            if (tok) {
                finalize_invocation(tok, cands[i]);
                release_token(tok);
            }
        }
        std::vector<uint64_t> pubs;
        for (const auto& slot : published_tail_groups_.raw_slots()) {
            if (slot.occupied) {
                pubs.push_back(slot.first);
            }
        }
        for (size_t i = 0; i < pubs.size(); ++i) {
            TailGroup* g = published_tail_groups_.find_ptr(pubs[i]);
            RequestToken* tok = g ? g->token : nullptr;
            const uint32_t settled = tok ? tok->wait_until_settled : 0;
            const uint32_t rejected = tok ? tok->wait_until_rejected : 0;
            published_tail_groups_.erase(pubs[i]);
            if (!shutting_down_ && !poisoned_) {
                capsid::protocol::TailLifecyclePayload payload;
                payload.event_kind = capsid::protocol::kTailCancelled;
                payload.active_tails_total = static_cast<uint32_t>(published_tail_groups_.size());
                payload.settled_count = settled;
                payload.rejected_count = rejected;
                enqueue_or_buffer_tail_terminal(pubs[i], payload);
            }
            if (tok) {
                finalize_invocation(tok, pubs[i]);
                release_token(tok);
            }
        }
    }

    TailAdmissionResult admit_or_publish_tail_before_terminal(uint64_t id, ResponseState& state,
                                                              size_t http_terminal_wire_size,
                                                              bool is_upgrade,
                                                              bool eligible_terminal) {
        if (!config_.module_worker_present) {
            return TailAdmissionResult::kEmitHttpOnly;
        }
        // Check Step 2 of an already-published two-step segmented 101 first.
        if (TailGroup* pub = published_tail_groups_.find_ptr(id)) {
            if (pub->awaiting_http_terminal) {
                return has_output_capacity(http_terminal_wire_size)
                           ? TailAdmissionResult::kPublishedWithHttp
                           : TailAdmissionResult::kDeferBackpressure;
            }
            return TailAdmissionResult::kEmitHttpOnly;
        }
        TailGroup* cand = candidate_tail_groups_.find_ptr(id);
        if (!cand || cand->pending_count == 0) {
            drop_candidate_tail_silent(id);
            return TailAdmissionResult::kEmitHttpOnly;
        }
        const bool eligible =
            eligible_terminal && !state.cancelled && !poisoned_ && !shutting_down_ &&
            cand->token != NULL && !cand->token->http_failed_hard &&
            !cand->token->hard_terminated && config_.module_worker.tail_timeout_ms > 0 &&
            published_tail_groups_.size() < config_.module_worker.max_active_tails;
        if (!eligible) {
            drop_candidate_tail_silent(id);
            return TailAdmissionResult::kEmitHttpOnly;
        }
        // Strict cross-request_id FIFO barrier: flush pending_tail_terminals_ before any new
        // kTailEntered.
        if (!pending_tail_terminals_.empty()) {
            pump_pending_tail_terminals();
            if (!pending_tail_terminals_.empty()) {
                return TailAdmissionResult::kDeferBackpressure;
            }
        }
        const size_t kTailFrameWireSize =
            capsid::protocol::kHeaderSize + capsid::protocol::kTailLifecyclePayloadSize;
        const size_t max_q = config_.max_queued_bytes;
        if (kTailFrameWireSize + http_terminal_wire_size <= max_q) {
            if (!has_output_capacity(kTailFrameWireSize + http_terminal_wire_size)) {
                return TailAdmissionResult::kDeferBackpressure;
            }
            TailGroup promoted = *cand;
            promoted.awaiting_http_terminal = false;
            promoted.pending_terminal_kind = 0;
            candidate_tail_groups_.erase(id);
            published_tail_groups_.emplace(id, promoted);
            capsid::protocol::TailLifecyclePayload entered;
            entered.event_kind = capsid::protocol::kTailEntered;
            entered.active_tails_total = static_cast<uint32_t>(published_tail_groups_.size());
            entered.settled_count = 0;
            entered.rejected_count = 0;
            if (!write_tail_lifecycle_frame_now(id, entered)) {
                enter_poison("failed to write kTailEntered frame");
                return TailAdmissionResult::kDeferBackpressure;
            }
            return TailAdmissionResult::kPublishedWithHttp;
        }
        // Two-step segmented commit for large-header 101 (S <= max_q < 40 + S).
        if (is_upgrade && http_terminal_wire_size <= max_q) {
            if (!has_output_capacity(kTailFrameWireSize)) {
                return TailAdmissionResult::kDeferBackpressure;
            }
            TailGroup promoted = *cand;
            promoted.awaiting_http_terminal = true;
            promoted.pending_terminal_kind = 0;
            candidate_tail_groups_.erase(id);
            published_tail_groups_.emplace(id, promoted);
            capsid::protocol::TailLifecyclePayload entered;
            entered.event_kind = capsid::protocol::kTailEntered;
            entered.active_tails_total = static_cast<uint32_t>(published_tail_groups_.size());
            entered.settled_count = 0;
            entered.rejected_count = 0;
            if (!write_tail_lifecycle_frame_now(id, entered)) {
                enter_poison("failed to write segmented kTailEntered frame");
                return TailAdmissionResult::kDeferBackpressure;
            }
            update_poll();
            ensure_deadline_timer_armed();
            return TailAdmissionResult::kStep1PublishedOnly;
        }
        drop_candidate_tail_silent(id);
        return TailAdmissionResult::kEmitHttpOnly;
    }

    void on_tail_http_terminal_committed(uint64_t id, RequestToken* token) {
        TailGroup* pub = published_tail_groups_.find_ptr(id);
        if (!pub) {
            return;
        }
        pub->awaiting_http_terminal = false;
        if (pub->pending_count == 0 || pub->pending_terminal_kind != 0) {
            const uint8_t kind = pub->pending_terminal_kind != 0
                                     ? pub->pending_terminal_kind
                                     : static_cast<uint8_t>(capsid::protocol::kTailCompleted);
            terminate_published_tail(id, kind);
            return;
        }
        const uint64_t now = uv_hrtime();
        const uint64_t tail_ns =
            static_cast<uint64_t>(config_.module_worker.tail_timeout_ms) * UINT64_C(1000000);
        const uint64_t deadline = saturating_add_u64(now, tail_ns);
        pub->tail_deadline_ns = deadline;
        RequestToken* tail_tok = pub->token ? pub->token : token;
        if (tail_tok != NULL) {
            tail_tok->phase = capsid::InvocationPhase::kTailActive;
            tail_tok->tail_active = true;
            tail_tok->deadline_ns = deadline;
        }
        ensure_deadline_timer_armed();
    }

    static JSValue js_wait_until_on_settle(JSContext* ctx, JSValueConst, int argc,
                                           JSValueConst* argv, int magic, JSValue* func_data) {
        WorkerRuntime* self = g_worker;
        if (!self || !func_data) {
            return JS_UNDEFINED;
        }
        uint64_t request_id = 0;
        uint64_t owner_generation = 0;
        if (JS_ToBigUint64(ctx, &request_id, func_data[0]) != 0 ||
            JS_ToBigUint64(ctx, &owner_generation, func_data[1]) != 0) {
            return JS_UNDEFINED;
        }
        auto tok_it = self->token_registry_.find(owner_generation);
        if (tok_it == self->token_registry_.end()) {
            return JS_UNDEFINED;
        }
        RequestToken* token = tok_it->second;
        if (!token || token->request_id != request_id ||
            token->phase == capsid::InvocationPhase::kFinalized || token->terminal ||
            token->hard_terminated) {
            return JS_UNDEFINED;
        }
        const bool is_rejected = (magic != 0);
        token->wait_until_settled += 1;
        if (is_rejected) {
            token->wait_until_rejected += 1;
            JSValueConst reason = argc > 0 ? argv[0] : JS_UNDEFINED;
            self->emit_wait_until_rejection_log(request_id, ctx, reason);
        }
        if (TailGroup* cand = self->candidate_tail_groups_.find_ptr(request_id)) {
            if (cand->owner_generation == owner_generation && cand->pending_count > 0) {
                cand->pending_count -= 1;
                if (cand->pending_count == 0) {
                    self->drop_candidate_tail_silent(request_id);
                }
            }
            return JS_UNDEFINED;
        }
        if (TailGroup* pub = self->published_tail_groups_.find_ptr(request_id)) {
            if (pub->owner_generation == owner_generation && pub->pending_count > 0) {
                pub->pending_count -= 1;
                if (pub->pending_count == 0) {
                    if (pub->awaiting_http_terminal) {
                        pub->pending_terminal_kind = capsid::protocol::kTailCompleted;
                    } else {
                        self->terminate_published_tail(request_id,
                                                       capsid::protocol::kTailCompleted);
                    }
                }
            }
        }
        return JS_UNDEFINED;
    }

    static JSValue js_execution_context_wait_until(JSContext* ctx, JSValueConst this_val, int argc,
                                                   JSValueConst* argv) {
        if (!g_worker || g_worker->execution_context_class_id_ == 0) {
            return JS_ThrowTypeError(ctx, "ExecutionContext is not initialized");
        }
        ExecutionContextData* data = static_cast<ExecutionContextData*>(
            JS_GetOpaque2(ctx, this_val, g_worker->execution_context_class_id_));
        if (data == nullptr) {
            return JS_EXCEPTION;
        }
        RequestToken* token = g_worker->current_token_;
        if (g_worker->poisoned_ || token == nullptr ||
            token->generation != data->owner_generation || token->request_id != data->request_id ||
            token->phase == capsid::InvocationPhase::kFinalized || token->terminal ||
            token->hard_terminated || token->http_failed_hard) {
            return JS_ThrowTypeError(ctx, "ExecutionContext is no longer active");
        }
        if (argc < 1) {
            return JS_ThrowTypeError(ctx, "ctx.waitUntil requires 1 argument");
        }
        // Step (c): Pre-conversion quota check & reservation (module-worker-runtime.md §4.2).
        if (token->wait_until_registered >= kMaxWaitUntilPromisesPerInvocation) {
            return JS_ThrowRangeError(ctx, "ctx.waitUntil limit exceeded");
        }
        token->wait_until_registered += 1;

        // Step (d): Convert via startup-captured intrinsic Promise.resolve and attach eager
        // settlement callbacks via startup-captured intrinsic Promise.prototype.then.
        JSValue resolved = JS_Call(ctx, g_worker->intrinsic_promise_resolve_,
                                   g_worker->intrinsic_promise_ctor_, 1, &argv[0]);
        if (JS_IsException(resolved)) {
            token->wait_until_registered -= 1;
            return JS_EXCEPTION;
        }
        JSValue cb_data[2] = {
            JS_NewBigUint64(ctx, data->request_id),
            JS_NewBigUint64(ctx, data->owner_generation),
        };
        if (JS_IsException(cb_data[0]) || JS_IsException(cb_data[1])) {
            JS_FreeValue(ctx, cb_data[0]);
            JS_FreeValue(ctx, cb_data[1]);
            JS_FreeValue(ctx, resolved);
            token->wait_until_registered -= 1;
            return JS_EXCEPTION;
        }
        JSValue handlers[2] = {
            JS_NewCFunctionData2(ctx, js_wait_until_on_settle, "onWaitUntilFulfill", 1, 0, 2,
                                 cb_data),
            JS_NewCFunctionData2(ctx, js_wait_until_on_settle, "onWaitUntilReject", 1, 1, 2,
                                 cb_data),
        };
        JS_FreeValue(ctx, cb_data[0]);
        JS_FreeValue(ctx, cb_data[1]);
        if (JS_IsException(handlers[0]) || JS_IsException(handlers[1])) {
            JS_FreeValue(ctx, handlers[0]);
            JS_FreeValue(ctx, handlers[1]);
            JS_FreeValue(ctx, resolved);
            token->wait_until_registered -= 1;
            return JS_EXCEPTION;
        }
        JSValue derived = JS_Call(ctx, g_worker->intrinsic_promise_then_, resolved, 2, handlers);
        JS_FreeValue(ctx, handlers[0]);
        JS_FreeValue(ctx, handlers[1]);
        JS_FreeValue(ctx, resolved);
        if (JS_IsException(derived)) {
            token->wait_until_registered -= 1;
            return JS_EXCEPTION;
        }
        JS_FreeValue(ctx, derived);

        // Step (e): Commit to published_tail_groups_ (if already published) or
        // candidate_tail_groups_.
        if (TailGroup* pub = g_worker->published_tail_groups_.find_ptr(data->request_id)) {
            if (pub->owner_generation == data->owner_generation) {
                pub->pending_count += 1;
                g_worker->ensure_deadline_timer_armed();
                return JS_UNDEFINED;
            }
        }
        if (TailGroup* cand = g_worker->candidate_tail_groups_.find_ptr(data->request_id)) {
            cand->pending_count += 1;
        } else {
            TailGroup fresh;
            fresh.token = token;
            fresh.owner_generation = data->owner_generation;
            fresh.pending_count = 1;
            g_worker->retain_token(token);
            g_worker->candidate_tail_groups_.emplace(data->request_id, fresh);
        }
        g_worker->ensure_deadline_timer_armed();
        return JS_UNDEFINED;
    }

    JSValue create_execution_context(uint64_t request_id, uint64_t owner_generation) {
        JSValue obj =
            JS_NewObjectProtoClass(ctx_, execution_context_proto_, execution_context_class_id_);
        if (JS_IsException(obj)) {
            return obj;
        }
        ExecutionContextData* data =
            static_cast<ExecutionContextData*>(js_malloc(ctx_, sizeof(ExecutionContextData)));
        if (data == nullptr) {
            JS_FreeValue(ctx_, obj);
            return JS_ThrowOutOfMemory(ctx_);
        }
        data->request_id = request_id;
        data->owner_generation = owner_generation;
        JS_SetOpaque(obj, data);
        return obj;
    }

    bool init_module_worker_runtime(std::string* error) {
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
        execution_context_ctor_ = JS_NewCFunction2(ctx_, js_execution_context_ctor,
                                                   "ExecutionContext", 0, JS_CFUNC_constructor, 0);
        JSValue wait_until_fn =
            JS_NewCFunction(ctx_, js_execution_context_wait_until, "waitUntil", 1);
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
        for (const std::pair<std::string, std::string>& kv :
             config_.capability_policy.env_entries()) {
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

    static int binding_facade_init(JSContext* ctx, JSModuleDef* module) {
        WorkerRuntime* self = g_worker;
        if (self == NULL) {
            return -1;
        }
        const JSAtom name_atom = JS_GetModuleName(ctx, module);
        const char* name = JS_AtomToCString(ctx, name_atom);
        if (name == NULL) {
            return -1;
        }
        const std::string module_name(name);
        JS_FreeCString(ctx, name);
        JS_FreeAtom(ctx, name_atom);
        if (module_name.compare(0, 15, "capsid:binding/") != 0) {
            return -1;
        }
        const std::string binding_id = module_name.substr(15);
        const std::map<std::string, size_t>::const_iterator found =
            self->binding_table_index_.find(binding_id);
        if (found == self->binding_table_index_.end()) {
            return -1;
        }
        JSValue facade = self->build_binding_facade(ctx, found->second);
        if (JS_IsException(facade)) {
            return -1;
        }
        if (JS_SetModuleExport(ctx, module, "default", facade) < 0) {
            return -1;
        }
        return 0;
    }

    uint64_t allocate_binding_call_id() {
        return binding_call_id_allocator_.allocate_ordinary(
            pending_binding_calls_.size(),
            [this](uint64_t id) { return pending_binding_calls_.count(id) != 0; });
    }

    uint64_t allocate_synth_cdp_call_id() {
        return binding_call_id_allocator_.allocate_synth(
            active_synth_eval_scopes_.size(),
            [this](uint64_t id) { return active_synth_eval_scopes_.count(id) != 0; });
    }

    static JSValue binding_facade_call(JSContext* ctx, JSValueConst this_val, int argc,
                                       JSValueConst* argv, int magic, JSValueConst* func_data) {
        (void)this_val;
        WorkerRuntime* self = g_worker;
        if (self == NULL || func_data == NULL) {
            return JS_ThrowInternalError(ctx, "worker is not available");
        }
        int table_index = -1;
        if (JS_ToInt32(ctx, &table_index, func_data[0]) != 0 || table_index < 0 ||
            static_cast<size_t>(table_index) >= self->binding_tables_.size()) {
            return JS_ThrowInternalError(ctx, "binding facade is corrupt");
        }
        const size_t method_index = static_cast<size_t>(magic);
        const BindingRuntimeMethodTable& table = self->binding_tables_[table_index];
        if (method_index >= table.method_names.size()) {
            return JS_ThrowInternalError(ctx, "binding method is corrupt");
        }

        // §2.4: calls require an active request context; anything else
        // resolves to a rejected promise.
        RequestToken* token = self->require_active_request(ctx, 0, false, true);
        if (token == NULL) {
            JSValue error = JS_NewError(ctx);
            JS_DefinePropertyValueStr(ctx, error, "message",
                                      JS_NewString(ctx, "binding calls require an active request"),
                                      JS_PROP_C_W_E);
            return rejected_promise(ctx, error);
        }
        return self->enqueue_binding_rpc_call(ctx, token, static_cast<size_t>(table_index), 0, 0,
                                              table.method_names[method_index], argc, argv);
    }

    JSValue enqueue_binding_rpc_call(JSContext* ctx, RequestToken* token, size_t table_index,
                                     uint64_t handle_id, uint64_t lease_deadline_ns,
                                     const std::string& method_name, int argc, JSValueConst* argv) {
        // U1: Reject new Binding calls once an HTTP request has timed out, been
        // canceled, or finished its response (`responses_` erased or marked
        // `kFailurePending`). Otherwise a continuation resuming inside
        // `expire_requests()`/`cancel_request()` could enqueue an orphan call
        // with `deadline_ns == 0` that keeps the RequestToken alive and later
        // triggers `WORKER POISONED: detached resource after response end`.
        const bool is_http_token = (token->connection_id == 0 && token->connection_dial_id == 0);
        const ResponseMap::const_iterator active_resp = responses_.find(token->request_id);
        const bool tail_or_draining =
            !token->terminal && !token->hard_terminated &&
            (token->phase == capsid::InvocationPhase::kHttpDraining || token->tail_active);
        if (is_http_token &&
            (token->http_failed_hard || (active_resp == responses_.end() && !tail_or_draining) ||
             (active_resp != responses_.end() &&
              active_resp->second.phase == ResponsePhase::kFailurePending))) {
            JSValue error = capsid::materialize_remote_error(
                ctx,
                capsid::RemoteErrorInfo::make_dom_exception(
                    "InvalidStateError", "binding calls require an active request"),
                &user_binding_intrinsics_);
            return rejected_promise(ctx, error);
        }

        const BindingRuntimeMethodTable& table = binding_tables_[table_index];
        // Three-tier quota check precedes options parsing and payload cloning so
        // overflow fails closed before inspecting untrusted inputs.
        capsid::BindingQuotaError quota_error = capsid::BindingQuotaError::kOk;
        if (!binding_ledger_.reserve_call(token->request_id, table.id, &quota_error)) {
            JSValue error = JS_NewError(ctx);
            JS_DefinePropertyValueStr(
                ctx, error, "message",
                JS_NewString(ctx, capsid::binding_quota_error_message(quota_error)), JS_PROP_C_W_E);
            return rejected_promise(ctx, error);
        }

        // Optional second argument: `{ signal?, timeoutMs? }`.
        // F1: `call_options.signal` holds an owned strong reference in `ctx`
        // across input cloning and listener registration; RAII frees it on
        // every exit path.
        capsid::BindingCallOptions call_options;
        struct CallOptionsGuard {
            JSContext* ctx;
            capsid::BindingCallOptions* opts;
            ~CallOptionsGuard() { capsid::free_binding_call_options(ctx, opts); }
        } call_options_guard{ctx, &call_options};
        std::string options_error;
        JSValueConst options_value = argc > 1 ? argv[1] : JS_UNDEFINED;
        if (!capsid::parse_binding_call_options(ctx, options_value, &user_binding_intrinsics_,
                                                &call_options, &options_error)) {
            binding_ledger_.release_call(token->request_id, table.id);
            JSValue error = capsid::materialize_remote_error(
                ctx, capsid::RemoteErrorInfo::make_type_error(options_error),
                &user_binding_intrinsics_);
            return rejected_promise(ctx, error);
        }

        auto reject_with_aborted_signal = [&]() -> JSValue {
            JSValue reason = JS_UNDEFINED;
            capsid::binding_signal_read_reason(ctx, call_options.signal, &user_binding_intrinsics_,
                                               &reason);
            if (JS_IsUndefined(reason)) {
                reason =
                    capsid::materialize_remote_error(ctx,
                                                     capsid::RemoteErrorInfo::make_dom_exception(
                                                         "AbortError", "The operation was aborted"),
                                                     &user_binding_intrinsics_);
            }
            return rejected_promise(ctx, reason);
        };

        // Pre-aborted signal fails immediately without cloning input or
        // entering the Binding Runtime.
        if (call_options.has_signal) {
            bool already_aborted = false;
            if (capsid::binding_signal_is_aborted(ctx, call_options.signal,
                                                  &user_binding_intrinsics_, &already_aborted) &&
                already_aborted) {
                binding_ledger_.release_call(token->request_id, table.id);
                return reject_with_aborted_signal();
            }
        }

        uint64_t call_deadline_ns = token->deadline_ns;
        bool has_custom_timeout = false;
        if (lease_deadline_ns != 0 &&
            (call_deadline_ns == 0 || lease_deadline_ns < call_deadline_ns)) {
            call_deadline_ns = lease_deadline_ns;
            has_custom_timeout = true;
        }
        if (call_options.has_timeout_ms) {
            if (call_options.timeout_ms == 0) {
                binding_ledger_.release_call(token->request_id, table.id);
                JSValue error =
                    capsid::materialize_remote_error(ctx,
                                                     capsid::RemoteErrorInfo::make_dom_exception(
                                                         "TimeoutError", "binding call timed out"),
                                                     &user_binding_intrinsics_);
                return rejected_promise(ctx, error);
            }
            const uint64_t now_ns = uv_hrtime();
            const uint64_t delta_ns = call_options.timeout_ms * UINT64_C(1000000);
            const uint64_t tightened = ((std::numeric_limits<uint64_t>::max)() - now_ns >= delta_ns)
                                           ? (now_ns + delta_ns)
                                           : (std::numeric_limits<uint64_t>::max)();
            if (call_deadline_ns == 0 || tightened < call_deadline_ns) {
                call_deadline_ns = tightened;
                has_custom_timeout = true;
            }
        }

        // §5.3 + Binding RPC v2 (M4B/M4C/M4D/R2): reserve the queued RPC frame
        // slot upfront and charge payload bytes incrementally during cloning so
        // native retention never exceeds 3-tier byte caps even mid-clone.
        if (!binding_ledger_.reserve_frame(token->request_id, table.id, 0, &quota_error)) {
            binding_ledger_.release_call(token->request_id, table.id);
            JSValue error = JS_NewError(ctx);
            JS_DefinePropertyValueStr(
                ctx, error, "message",
                JS_NewString(ctx, capsid::binding_quota_error_message(quota_error)), JS_PROP_C_W_E);
            return rejected_promise(ctx, error);
        }

        capsid::NeutralValue input;
        std::string clone_error;
        JSValueConst input_value = argc > 0 ? argv[0] : JS_UNDEFINED;
        BindingCloneContext clone_ctx;
        clone_ctx.self = this;
        clone_ctx.request_id = token->request_id;
        clone_ctx.owner_generation = io_context_identity(token);
        clone_ctx.binding_id = table.id;
        clone_ctx.table_index = table_index;
        clone_ctx.side = capsid::BindingStreamSide::kUser;
        clone_ctx.reserve_ledger_bytes = true;
        capsid::BindingCloneHooks clone_hooks;
        clone_hooks.try_capture = try_capture_binding_object;
        clone_hooks.reserve_bytes = reserve_binding_clone_bytes;
        clone_hooks.opaque = &clone_ctx;
        if (!capsid::neutral_from_js_ex(ctx, input_value, &input, &clone_error, &clone_hooks)) {
            rollback_opened_proxies(clone_ctx);
            binding_ledger_.release_frame(token->request_id, table.id, 0);
            binding_ledger_.release_call(token->request_id, table.id);
            const char* invalid_prefix = "InvalidStateError: ";
            if (clone_error.compare(0, std::strlen(invalid_prefix), invalid_prefix) == 0) {
                JSValue error = capsid::materialize_remote_error(
                    ctx,
                    capsid::RemoteErrorInfo::make_dom_exception(
                        "InvalidStateError", clone_error.substr(std::strlen(invalid_prefix))),
                    &user_binding_intrinsics_);
                return rejected_promise(ctx, error);
            }
            JSValue error = JS_NewError(ctx);
            JS_DefinePropertyValueStr(ctx, error, "message", JS_NewString(ctx, clone_error.c_str()),
                                      JS_PROP_C_W_E);
            return rejected_promise(ctx, error);
        }

        // F1: Re-check abort state after input cloning (which may invoke JS
        // bridge helpers) so an abort occurring during clone is never lost.
        if (call_options.has_signal) {
            bool aborted_during_clone = false;
            if (capsid::binding_signal_is_aborted(
                    ctx, call_options.signal, &user_binding_intrinsics_, &aborted_during_clone) &&
                aborted_during_clone) {
                rollback_opened_proxies(clone_ctx);
                binding_ledger_.release_frame(token->request_id, table.id, 0);
                binding_ledger_.release_call(token->request_id, table.id);
                return reject_with_aborted_signal();
            }
        }

        // Transfer incrementally reserved clone bytes into the pending call
        // frame ownership (released on dispatch materialization or cancel).
        const size_t input_bytes = clone_ctx.reserved_bytes;
        clone_ctx.reserved_bytes = 0;

        if (!token->promise_creation_scope) {
            token->promise_creation_scope = new (std::nothrow) PromiseCreationScope(token);
            if (!token->promise_creation_scope) {
                binding_ledger_.release_frame(token->request_id, table.id, input_bytes);
                rollback_opened_proxies(clone_ctx);
                binding_ledger_.release_call(token->request_id, table.id);
                return JS_ThrowOutOfMemory(ctx);
            }
        }

        JSValue resolving[2];
        JSValue promise = JS_NewPromiseCapability(ctx, resolving);
        if (JS_IsException(promise)) {
            binding_ledger_.release_frame(token->request_id, table.id, input_bytes);
            rollback_opened_proxies(clone_ctx);
            binding_ledger_.release_call(token->request_id, table.id);
            return promise;
        }

        const uint64_t call_id = allocate_binding_call_id();
        if (call_id == 0) {
            binding_ledger_.release_frame(token->request_id, table.id, input_bytes);
            rollback_opened_proxies(clone_ctx);
            JS_FreeValue(ctx, resolving[0]);
            JS_FreeValue(ctx, resolving[1]);
            JS_FreeValue(ctx, promise);
            binding_ledger_.release_call(token->request_id, table.id);
            return JS_ThrowInternalError(ctx, "binding call id space is exhausted");
        }

        PendingBindingCall call;
        call.binding_id = table.id;
        call.table_index = table_index;
        call.handle_id = handle_id;
        call.method = method_name;
        call.input = std::move(input);
        call.input_accounted_bytes = input_bytes;
        call.input_frame_reserved = true;
        call.request_id = token->request_id;
        call.owner_generation = io_context_identity(token);
        call.deadline_ns = call_deadline_ns;
        call.has_custom_timeout = has_custom_timeout;
        call.user_resolve = resolving[0];
        call.user_reject = resolving[1];
        call.abort_controller = new_binding_abort_controller(table);
        call.owner_scope = token->promise_creation_scope;
        ++call.owner_scope->refs;
        call.call_scope = new (std::nothrow) BindingCallScope(table.id, token->request_id, call_id,
                                                              on_binding_scope_final_release, this);
#if defined(CAPSID_DEBUGGER_ENABLED) && CAPSID_DEBUGGER_ENABLED && defined(QJS_DEBUGGER)
        if (inspector_app_step_into_request_id_ != 0 &&
            inspector_app_step_into_request_id_ == token->request_id) {
            call.step_into_binding = true;
            inspector_app_step_into_request_id_ = 0;
        }
#endif

        if (call_options.has_signal) {
            JSValue call_id_js = capsid::binding_call_id_to_js(ctx, call_id);
            JSValue listener = JS_NewCFunctionData2(ctx, on_user_binding_call_abort,
                                                    "onBindingAbort", 0, 0, 1, &call_id_js);
            JS_FreeValue(ctx, call_id_js);
            if (JS_IsException(listener) ||
                !capsid::binding_signal_add_abort_listener(ctx, call_options.signal, listener,
                                                           &user_binding_intrinsics_)) {
                if (JS_IsException(listener)) {
                    JSValue exc = JS_GetException(ctx);
                    JS_FreeValue(ctx, exc);
                } else {
                    JS_FreeValue(ctx, listener);
                }
                rollback_opened_proxies(clone_ctx);
                self_finish_binding_call(call);
                JS_FreeValue(ctx, promise);
                binding_ledger_.release_call(token->request_id, table.id);
                return JS_ThrowInternalError(ctx, "failed to attach binding call abort listener");
            }
            call.user_signal = JS_DupValue(ctx, call_options.signal);
            call.user_abort_listener = listener;
            // F1: Final abort re-check after listener registration so no race
            // window exists before the call enters the scheduler queue.
            bool aborted_after_attach = false;
            if (capsid::binding_signal_is_aborted(
                    ctx, call_options.signal, &user_binding_intrinsics_, &aborted_after_attach) &&
                aborted_after_attach) {
                rollback_opened_proxies(clone_ctx);
                self_finish_binding_call(call);
                JS_FreeValue(ctx, promise);
                binding_ledger_.release_call(token->request_id, table.id);
                return reject_with_aborted_signal();
            }
        }

        // U2: Two-phase atomic HTTP inline-body commit:
        // Phase 1 prepares the shared commit token and all terminal consumed
        // streams BEFORE changing any observable source Request/Response state
        // or enqueueing.
        std::string commit_err;
        if (!prepare_opened_proxies(clone_ctx, &commit_err)) {
            rollback_opened_proxies(clone_ctx);
            self_finish_binding_call(call);
            JS_FreeValue(ctx, promise);
            binding_ledger_.release_call(token->request_id, table.id);
            JSValue err = capsid::materialize_remote_error(
                ctx,
                capsid::RemoteErrorInfo::make_error(
                    commit_err.empty() ? "failed to prepare HTTP body consumption" : commit_err),
                &user_binding_intrinsics_);
            return rejected_promise(ctx, err);
        }
        auto inserted = pending_binding_calls_.emplace(call_id, std::move(call));
        binding_scheduler_.enqueue_call(table_index, call_id);
        // Phase 2 publishes the prepared batch in a single native property store,
        // then runs best-effort retryable eager sync; only missing commit state
        // or native publication failure cancels the queued call and rejects.
        if (!commit_opened_proxies(clone_ctx, &commit_err)) {
            binding_scheduler_.cancel_call(table_index, call_id);
            rollback_opened_proxies(clone_ctx);
            finish_binding_call(inserted.first);
            JS_FreeValue(ctx, promise);
            JSValue err = capsid::materialize_remote_error(
                ctx,
                capsid::RemoteErrorInfo::make_error(
                    commit_err.empty() ? "failed to commit HTTP body consumption" : commit_err),
                &user_binding_intrinsics_);
            return rejected_promise(ctx, err);
        }
        ensure_deadline_timer_armed();
        return promise;
    }

    // --- Binding RPC v2 (M4D): RpcTarget Handles, Leases & GC Finalizer ---

    static void binding_handle_stub_finalizer(JSRuntime*, JSValue val) {
        WorkerRuntime* worker = g_worker;
        if (worker == NULL || worker->binding_handle_stub_class_id_ == 0) {
            return;
        }
        BindingHandleStubOpaque* op = static_cast<BindingHandleStubOpaque*>(
            JS_GetOpaque(val, worker->binding_handle_stub_class_id_));
        if (op == NULL) {
            return;
        }
        const uint64_t handle_id = op->handle_id;
        delete op;
        JS_SetOpaque(val, NULL);
        // Never invoke JS from a finalizer: only enqueue async disposal when
        // the worker is live and not tearing down runtimes.
        if (!worker->shutting_down_ && !worker->destroying_runtimes_) {
            worker->enqueue_handle_disposal(handle_id);
        }
    }

    void enqueue_handle_disposal(uint64_t handle_id) {
        if (handle_id == 0 || shutting_down_ || destroying_runtimes_) {
            return;
        }
        if (binding_handles_.find(handle_id) == NULL &&
            active_binding_handles_.count(handle_id) == 0) {
            return;
        }
        if (pending_handle_disposal_set_.insert(handle_id).second) {
            pending_handle_disposals_.push_back(handle_id);
        }
        binding_scheduler_.wake();
    }

    // F2: Single bounded (100 ms interrupt-enforced) entry point shared by
    // explicit handle disposal, lease expiry, GC disposal, and late-result
    // cleanup so runaway Binding cleanup can never monopolize the worker.
    void run_bounded_binding_disposal(size_t table_index, uint64_t owner_request_id,
                                      JSValueConst dispose_fn, JSValueConst arg_val,
                                      const char* poison_msg) {
        if (shutting_down_ || destroying_runtimes_ || poisoned_ ||
            table_index >= binding_tables_.size()) {
            return;
        }
        const BindingRuntimeMethodTable& table = binding_tables_[table_index];
        if (table.ctx == NULL || !JS_IsFunction(table.ctx, dispose_fn) || !JS_IsObject(arg_val)) {
            return;
        }
        BindingWindowGuard binding_window(current_binding_id_, current_binding_request_id_,
                                          table.id, owner_request_id);
        const bool prev_interrupted = binding_disposal_state_.interrupted;
        const uint64_t prev_deadline = binding_disposal_state_.enter_scope(uv_hrtime());
        JSValue arg = JS_DupValue(table.ctx, arg_val);
        JSValue ret = JS_Call(table.ctx, dispose_fn, JS_UNDEFINED, 1, &arg);
        const bool interrupted = binding_disposal_state_.leave_async(prev_deadline);
        if (prev_interrupted || interrupted) {
            binding_disposal_state_.interrupted = true;
        }
        JS_FreeValue(table.ctx, arg);
        if (JS_IsException(ret)) {
            JSValue exc = JS_GetException(table.ctx);
            JS_FreeValue(table.ctx, exc);
        } else {
            JS_FreeValue(table.ctx, ret);
        }
        flush_unscoped_binding_user_timing_by_index(table_index);
        if (interrupted) {
            enter_poison(poison_msg);
        }
    }

    void dispose_binding_handle_now(uint64_t handle_id, bool invoke_js_dispose) {
        pending_handle_disposal_set_.erase(handle_id);
        binding_handles_.close_and_erase(handle_id);
        auto it = active_binding_handles_.find(handle_id);
        if (it == active_binding_handles_.end()) {
            return;
        }
        ActiveBindingHandle handle = std::move(it->second);
        active_binding_handles_.erase(it);
        if (handle.table_index >= binding_tables_.size()) {
            return;
        }
        const BindingRuntimeMethodTable& table = binding_tables_[handle.table_index];
        if (table.ctx == NULL) {
            return;
        }
        if (invoke_js_dispose) {
            run_bounded_binding_disposal(handle.table_index, handle.owner_request_id,
                                         table.js_bridge.dispose_rpc_target, handle.target_obj,
                                         "binding handle disposal interrupted");
        }
        for (auto mit = handle.method_fns.begin(); mit != handle.method_fns.end(); ++mit) {
            JS_FreeValue(table.ctx, mit->second);
        }
        handle.method_fns.clear();
        JS_FreeValue(table.ctx, handle.target_obj);
    }

    bool expire_binding_handles(size_t* control_budget) {
        if (binding_handles_.empty() || control_budget == NULL) {
            return false;
        }
        const std::vector<uint64_t> expired = binding_handles_.collect_expired(uv_hrtime());
        size_t processed = 0;
        for (; processed < expired.size() && *control_budget > 0 && !shutting_down_; ++processed) {
            --(*control_budget);
            binding_handles_.mark_disposed(expired[processed]);
            dispose_binding_handle_now(expired[processed], true);
        }
        return processed < expired.size() && !shutting_down_;
    }

    bool pump_binding_handle_disposals(size_t* control_budget) {
        if (control_budget == NULL) {
            return false;
        }
        while (*control_budget > 0 && !pending_handle_disposals_.empty() && !shutting_down_) {
            --(*control_budget);
            const uint64_t handle_id = pending_handle_disposals_.front();
            pending_handle_disposals_.pop_front();
            pending_handle_disposal_set_.erase(handle_id);
            dispose_binding_handle_now(handle_id, true);
        }
        return !pending_handle_disposals_.empty() && !shutting_down_;
    }

    void teardown_binding_handles_for_owner(uint64_t request_id, uint64_t owner_generation) {
        const std::vector<uint64_t> ids =
            binding_handles_.collect_for_owner(request_id, owner_generation);
        for (size_t i = 0; i < ids.size(); ++i) {
            dispose_binding_handle_now(ids[i], !shutting_down_ && !poisoned_);
        }
    }

    void teardown_all_binding_handles_for_request(uint64_t request_id) {
        const std::vector<uint64_t> ids = binding_handles_.collect_for_request(request_id);
        for (size_t i = 0; i < ids.size(); ++i) {
            dispose_binding_handle_now(ids[i], !shutting_down_ && !poisoned_);
        }
    }

    void teardown_all_binding_handles(bool invoke_js_dispose) {
        const std::vector<uint64_t> ids = binding_handles_.collect_all();
        for (size_t i = 0; i < ids.size(); ++i) {
            dispose_binding_handle_now(ids[i], invoke_js_dispose);
        }
        while (!active_binding_handles_.empty()) {
            dispose_binding_handle_now(active_binding_handles_.begin()->first, false);
        }
        pending_handle_disposals_.clear();
        pending_handle_disposal_set_.clear();
    }

    static JSValue binding_handle_method_call(JSContext* ctx, JSValueConst, int argc,
                                              JSValueConst* argv, int, JSValueConst* func_data) {
        WorkerRuntime* self = g_worker;
        if (self == NULL || func_data == NULL) {
            return JS_ThrowInternalError(ctx, "worker is not available");
        }
        uint64_t handle_id = 0;
        if (!capsid::binding_call_id_from_js(ctx, func_data[0], &handle_id)) {
            return JS_ThrowInternalError(ctx, "binding handle stub is corrupt");
        }
        const char* raw_method = JS_ToCString(ctx, func_data[1]);
        if (raw_method == NULL) {
            return JS_ThrowInternalError(ctx, "binding handle method name is corrupt");
        }
        const std::string method_name(raw_method);
        JS_FreeCString(ctx, raw_method);

        RequestToken* token = self->require_active_request(ctx, 0, false, true);
        if (token == NULL) {
            JSValue err = capsid::materialize_remote_error(
                ctx,
                capsid::RemoteErrorInfo::make_dom_exception(
                    "InvalidStateError", "binding handle calls require an active request"),
                &self->user_binding_intrinsics_);
            return rejected_promise(ctx, err);
        }
        capsid::BindingHandleRecord* rec = self->binding_handles_.find(handle_id);
        if (rec == NULL) {
            JSValue err = capsid::materialize_remote_error(
                ctx,
                capsid::RemoteErrorInfo::make_dom_exception("InvalidStateError",
                                                            "binding handle is disposed"),
                &self->user_binding_intrinsics_);
            return rejected_promise(ctx, err);
        }
        if (rec->owner_request_id != token->request_id) {
            JSValue err = capsid::materialize_remote_error(
                ctx,
                capsid::RemoteErrorInfo::make_dom_exception(
                    "InvalidStateError", "Cannot use binding handle outside its owning request"),
                &self->user_binding_intrinsics_);
            return rejected_promise(ctx, err);
        }
        if (rec->state != capsid::BindingHandleState::kActive) {
            JSValue err = capsid::materialize_remote_error(
                ctx,
                capsid::RemoteErrorInfo::make_dom_exception("InvalidStateError",
                                                            "binding handle is disposed"),
                &self->user_binding_intrinsics_);
            return rejected_promise(ctx, err);
        }
        if (rec->lease_deadline_ns != 0 && uv_hrtime() >= rec->lease_deadline_ns) {
            if (self->binding_handles_.mark_disposed(handle_id)) {
                self->enqueue_handle_disposal(handle_id);
            }
            JSValue err = capsid::materialize_remote_error(
                ctx,
                capsid::RemoteErrorInfo::make_dom_exception("InvalidStateError",
                                                            "binding handle lease expired"),
                &self->user_binding_intrinsics_);
            return rejected_promise(ctx, err);
        }
        if (!self->binding_handles_.has_method(handle_id, method_name) ||
            rec->table_index >= self->binding_tables_.size()) {
            JSValue err = capsid::materialize_remote_error(
                ctx,
                capsid::RemoteErrorInfo::make_dom_exception("InvalidStateError",
                                                            "binding handle method unavailable"),
                &self->user_binding_intrinsics_);
            return rejected_promise(ctx, err);
        }
        return self->enqueue_binding_rpc_call(ctx, token, rec->table_index, handle_id,
                                              rec->lease_deadline_ns, method_name, argc, argv);
    }

    static JSValue binding_handle_dispose_call(JSContext* ctx, JSValueConst, int, JSValueConst*,
                                               int magic, JSValueConst* func_data) {
        WorkerRuntime* self = g_worker;
        if (self == NULL || func_data == NULL) {
            return magic == 1 ? resolved_undefined_promise(ctx) : JS_UNDEFINED;
        }
        uint64_t handle_id = 0;
        if (!capsid::binding_call_id_from_js(ctx, func_data[0], &handle_id)) {
            return magic == 1 ? resolved_undefined_promise(ctx) : JS_UNDEFINED;
        }
        capsid::BindingHandleRecord* rec = self->binding_handles_.find(handle_id);
        if (rec != NULL) {
            RequestToken* token = self->require_active_request(ctx, 0, false, true);
            if (token == NULL || token->request_id != rec->owner_request_id) {
                JSValue err = capsid::materialize_remote_error(
                    ctx,
                    capsid::RemoteErrorInfo::make_dom_exception(
                        "InvalidStateError",
                        "Cannot dispose binding handle outside its owning request"),
                    &self->user_binding_intrinsics_);
                if (magic == 1) {
                    return rejected_promise(ctx, err);
                }
                return JS_Throw(ctx, err);
            }
            if (self->binding_handles_.mark_disposed(handle_id)) {
                self->enqueue_handle_disposal(handle_id);
            }
        }
        return magic == 1 ? resolved_undefined_promise(ctx) : JS_UNDEFINED;
    }

    // Creates an AbortController inside the target Binding Runtime; cancel
    // and deadline abort it, and the call object exposes its signal.
    JSValue new_binding_abort_controller(const BindingRuntimeMethodTable& table) {
        if (table.ctx == NULL || !JS_IsConstructor(table.ctx, table.abort_controller_ctor)) {
            return JS_UNDEFINED;
        }
        return JS_CallConstructor(table.ctx, table.abort_controller_ctor, 0, NULL);
    }

    JSValue binding_abort_signal(const BindingRuntimeMethodTable& table, JSValueConst controller) {
        JSContext* ctx = table.ctx;
        // Invoke the intrinsic AbortController.prototype.signal getter captured
        // before any Binding package evaluates so a package cannot replace the
        // prototype getter and execute code inside the RPC setup path.
        if (ctx == NULL || !JS_IsFunction(ctx, table.abort_signal_getter)) {
            return JS_EXCEPTION;
        }
        return JS_Call(ctx, table.abort_signal_getter, controller, 0, NULL);
    }

    void abort_binding_controller(PendingBindingCall& call, bool use_custom_reason) {
        if (call.call_scope) {
            call.call_scope->cancelled = true;
        }
        if (call.table_index >= binding_tables_.size() || JS_IsUndefined(call.abort_controller)) {
            return;
        }
        const BindingRuntimeMethodTable& table = binding_tables_[call.table_index];
        if (table.ctx == NULL) {
            return;
        }
        // AbortSignal listeners run synchronously. They are Binding code and
        // may close owned sockets/files, so restore the same immutable owner
        // token and per-call timing scope used by the original dispatch.
        BindingWindowGuard binding_window(current_binding_id_, current_binding_request_id_,
                                          current_binding_call_scope_, call.binding_id,
                                          call.request_id, call.call_scope);
        JSValue ignored = JS_UNDEFINED;
        if (use_custom_reason) {
            JSValue reason =
                capsid::materialize_abort_reason(table.ctx, call.cancel_reason, &table.intrinsics);
            if (JS_IsException(reason)) {
                JSValue exc = JS_GetException(table.ctx);
                JS_FreeValue(table.ctx, exc);
                ignored = JS_Call(table.ctx, table.abort, call.abort_controller, 0, NULL);
            } else {
                ignored = JS_Call(table.ctx, table.abort, call.abort_controller, 1, &reason);
                JS_FreeValue(table.ctx, reason);
            }
        } else {
            ignored = JS_Call(table.ctx, table.abort, call.abort_controller, 0, NULL);
        }
        if (JS_IsException(ignored)) {
            JSValue exception = JS_GetException(table.ctx);
            JS_FreeValue(table.ctx, exception);
        }
        JS_FreeValue(table.ctx, ignored);
    }

    // Invoked inside the Binding Runtime when a Promise for an already
    // canceled/expired call fulfills late. Runs under the same 100 ms bounded
    // disposal interrupt window as explicit handle disposal (F2).
    void dispose_late_binding_result(JSContext* binding_ctx, JSValueConst value) {
        if (binding_ctx == NULL || !JS_IsObject(value)) {
            return;
        }
        for (size_t i = 0; i < binding_tables_.size(); ++i) {
            if (binding_tables_[i].ctx == binding_ctx) {
                run_bounded_binding_disposal(i, current_binding_request_id_,
                                             binding_tables_[i].js_bridge.dispose_late_value, value,
                                             "binding late-result disposal interrupted");
                return;
            }
        }
    }

    // --- Binding RPC v2 (M4B): Bidirectional Credit-Based Stream Proxies ---

    struct BindingCloneContext {
        BindingCloneContext() = default;
        BindingCloneContext(const BindingCloneContext&) = delete;
        BindingCloneContext& operator=(const BindingCloneContext&) = delete;

        WorkerRuntime* self = NULL;
        uint64_t request_id = 0;
        uint64_t owner_generation = 0;
        std::string binding_id;
        size_t table_index = 0;
        capsid::BindingStreamSide side = capsid::BindingStreamSide::kUser;
        bool reserve_ledger_bytes = false;
        size_t reserved_bytes = 0;
        capsid::BindingHttpConsumeBatch consume_batch;
        std::vector<uint64_t> opened_streams;
        std::vector<uint64_t> opened_signals;
        std::vector<uint64_t> opened_handles;
    };

    static bool is_pending_consume_target(const BindingCloneContext* cctx, JSValueConst value) {
        return cctx != NULL && cctx->consume_batch.contains(value);
    }

    static bool reserve_binding_clone_bytes(size_t delta, std::string* error, void* opaque) {
        BindingCloneContext* cctx = static_cast<BindingCloneContext*>(opaque);
        if (delta == 0 || cctx == NULL || cctx->self == NULL || !cctx->reserve_ledger_bytes) {
            return true;
        }
        capsid::BindingQuotaError qerr = capsid::BindingQuotaError::kOk;
        if (!cctx->self->binding_ledger_.reserve_bytes(cctx->request_id, cctx->binding_id, delta,
                                                       &qerr)) {
            if (error != NULL) {
                *error = capsid::binding_quota_error_message(qerr);
            }
            return false;
        }
        cctx->reserved_bytes += delta;
        return true;
    }

    static bool read_js_string_prop(JSContext* ctx, JSValueConst obj, const char* name,
                                    std::string* out) {
        JSValue val = JS_GetPropertyStr(ctx, obj, name);
        if (JS_IsException(val)) {
            JSValue exc = JS_GetException(ctx);
            JS_FreeValue(ctx, exc);
            return false;
        }
        if (!JS_IsString(val)) {
            JS_FreeValue(ctx, val);
            return false;
        }
        size_t len = 0;
        const char* s = JS_ToCStringLen(ctx, &len, val);
        if (s == NULL) {
            JSValue exc = JS_GetException(ctx);
            JS_FreeValue(ctx, exc);
            JS_FreeValue(ctx, val);
            return false;
        }
        out->assign(s, len);
        JS_FreeCString(ctx, s);
        JS_FreeValue(ctx, val);
        return true;
    }

    static JSValue
    make_js_flat_headers(JSContext* ctx,
                         const std::vector<std::pair<std::string, std::string>>& headers) {
        JSValue arr = JS_NewArray(ctx);
        if (JS_IsException(arr)) {
            return arr;
        }
        uint32_t idx = 0;
        for (size_t i = 0; i < headers.size(); ++i) {
            JSValue k = JS_NewStringLen(ctx, headers[i].first.data(), headers[i].first.size());
            JSValue v = JS_NewStringLen(ctx, headers[i].second.data(), headers[i].second.size());
            if (JS_IsException(k) || JS_IsException(v) ||
                JS_SetPropertyUint32(ctx, arr, idx++, k) < 0 ||
                JS_SetPropertyUint32(ctx, arr, idx++, v) < 0) {
                JS_FreeValue(ctx, arr);
                return JS_EXCEPTION;
            }
        }
        return arr;
    }

    uint64_t allocate_signal_bridge_id() {
        for (size_t probe = 0; probe <= active_signal_bridges_.size(); ++probe) {
            const uint64_t id = next_signal_bridge_id_++;
            if (next_signal_bridge_id_ == 0)
                next_signal_bridge_id_ = 1;
            if (id != 0 && active_signal_bridges_.count(id) == 0) {
                return id;
            }
        }
        return 0;
    }

    static JSValue on_binding_request_signal_abort(JSContext* ctx, JSValueConst, int, JSValueConst*,
                                                   int, JSValueConst* func_data) {
        WorkerRuntime* self = g_worker;
        uint64_t bridge_id = 0;
        if (self == NULL || func_data == NULL ||
            !capsid::binding_call_id_from_js(ctx, func_data[0], &bridge_id)) {
            return JS_UNDEFINED;
        }
        auto it = self->active_signal_bridges_.find(bridge_id);
        if (it == self->active_signal_bridges_.end() || it->second.aborted) {
            return JS_UNDEFINED;
        }
        ActiveBindingSignalBridge& sb = it->second;
        const capsid::BindingRpcIntrinsics* intr =
            (sb.source_side == capsid::BindingStreamSide::kUser)
                ? &self->user_binding_intrinsics_
                : (sb.table_index < self->binding_tables_.size()
                       ? &self->binding_tables_[sb.table_index].intrinsics
                       : NULL);
        JSValue reason_val = JS_UNDEFINED;
        capsid::binding_signal_read_reason(ctx, sb.source_signal, intr, &reason_val);
        capsid::capture_abort_reason(ctx, reason_val, intr, &sb.reason);
        JS_FreeValue(ctx, reason_val);
        sb.aborted = true;
        sb.abort_pending = true;
        self->signal_work_queue_.push_back(bridge_id);
        self->binding_scheduler_.wake();
        return JS_UNDEFINED;
    }

    void teardown_signal_bridge(uint64_t bridge_id) {
        auto it = active_signal_bridges_.find(bridge_id);
        if (it == active_signal_bridges_.end()) {
            return;
        }
        ActiveBindingSignalBridge sb = std::move(it->second);
        active_signal_bridges_.erase(it);
        JSContext* src_ctx =
            (sb.source_side == capsid::BindingStreamSide::kUser)
                ? ctx_
                : (sb.table_index < binding_tables_.size() ? binding_tables_[sb.table_index].ctx
                                                           : NULL);
        JSContext* dst_ctx =
            (sb.source_side == capsid::BindingStreamSide::kUser)
                ? (sb.table_index < binding_tables_.size() ? binding_tables_[sb.table_index].ctx
                                                           : NULL)
                : ctx_;
        const capsid::BindingRpcIntrinsics* src_intr =
            (sb.source_side == capsid::BindingStreamSide::kUser)
                ? &user_binding_intrinsics_
                : (sb.table_index < binding_tables_.size()
                       ? &binding_tables_[sb.table_index].intrinsics
                       : NULL);
        if (src_ctx != NULL) {
            if (!JS_IsUndefined(sb.source_signal) && !JS_IsUndefined(sb.source_listener)) {
                capsid::binding_signal_remove_abort_listener(src_ctx, sb.source_signal,
                                                             sb.source_listener, src_intr);
            }
            JS_FreeValue(src_ctx, sb.source_listener);
            JS_FreeValue(src_ctx, sb.source_signal);
        }
        if (dst_ctx != NULL) {
            JS_FreeValue(dst_ctx, sb.target_controller);
        }
    }

    bool pump_binding_signal_bridges(size_t* control_budget) {
        if (control_budget == NULL) {
            return false;
        }
        while (*control_budget > 0 && !signal_work_queue_.empty() && !shutting_down_) {
            --(*control_budget);
            const uint64_t bridge_id = signal_work_queue_.front();
            signal_work_queue_.pop_front();
            auto it = active_signal_bridges_.find(bridge_id);
            if (it == active_signal_bridges_.end() || !it->second.abort_pending) {
                continue;
            }
            ActiveBindingSignalBridge& sb = it->second;
            sb.abort_pending = false;
            const capsid::BindingStreamSide dst_side =
                (sb.source_side == capsid::BindingStreamSide::kUser)
                    ? capsid::BindingStreamSide::kBinding
                    : capsid::BindingStreamSide::kUser;
            JSContext* dst_ctx =
                (dst_side == capsid::BindingStreamSide::kUser)
                    ? ctx_
                    : (sb.table_index < binding_tables_.size() ? binding_tables_[sb.table_index].ctx
                                                               : NULL);
            const capsid::BindingRpcIntrinsics* dst_intr =
                (dst_side == capsid::BindingStreamSide::kUser)
                    ? &user_binding_intrinsics_
                    : (sb.table_index < binding_tables_.size()
                           ? &binding_tables_[sb.table_index].intrinsics
                           : NULL);
            if (dst_ctx != NULL && JS_IsObject(sb.target_controller)) {
                auto fire = [&]() {
                    JSValue reason = capsid::materialize_abort_reason(dst_ctx, sb.reason, dst_intr);
                    if (JS_IsException(reason)) {
                        JSValue exc = JS_GetException(dst_ctx);
                        JS_FreeValue(dst_ctx, exc);
                        call_js_method_ignore(dst_ctx, sb.target_controller, "abort", 0, NULL);
                    } else {
                        call_js_method_ignore(dst_ctx, sb.target_controller, "abort", 1, &reason);
                        JS_FreeValue(dst_ctx, reason);
                    }
                };
                run_in_stream_side(dst_side, sb.owner_binding_id, sb.owner_request_id,
                                   sb.owner_generation, fire);
                teardown_signal_bridge(bridge_id);
            } else {
                // F6: Target proxy controller has not materialized yet (call is
                // still queued). Detach source listener now, but retain
                // `sb.aborted == true` and `sb.reason` until target
                // materialization delivers the abort once (or request/call
                // teardown cleans it up).
                JSContext* src_ctx = (sb.source_side == capsid::BindingStreamSide::kUser)
                                         ? ctx_
                                         : (sb.table_index < binding_tables_.size()
                                                ? binding_tables_[sb.table_index].ctx
                                                : NULL);
                const capsid::BindingRpcIntrinsics* src_intr =
                    (sb.source_side == capsid::BindingStreamSide::kUser)
                        ? &user_binding_intrinsics_
                        : (sb.table_index < binding_tables_.size()
                               ? &binding_tables_[sb.table_index].intrinsics
                               : NULL);
                if (src_ctx != NULL) {
                    if (!JS_IsUndefined(sb.source_signal) && !JS_IsUndefined(sb.source_listener)) {
                        capsid::binding_signal_remove_abort_listener(src_ctx, sb.source_signal,
                                                                     sb.source_listener, src_intr);
                    }
                    JS_FreeValue(src_ctx, sb.source_listener);
                    sb.source_listener = JS_UNDEFINED;
                    JS_FreeValue(src_ctx, sb.source_signal);
                    sb.source_signal = JS_UNDEFINED;
                }
            }
        }
        return !signal_work_queue_.empty() && !shutting_down_;
    }

    JSContext* stream_side_ctx(const capsid::BindingStreamRecord& rec,
                               capsid::BindingStreamSide side) const {
        if (side == capsid::BindingStreamSide::kUser) {
            return ctx_;
        }
        return rec.table_index < binding_tables_.size() ? binding_tables_[rec.table_index].ctx
                                                        : NULL;
    }

    const BindingJsBridge* stream_side_bridge(const capsid::BindingStreamRecord& rec,
                                              capsid::BindingStreamSide side) const {
        if (side == capsid::BindingStreamSide::kUser) {
            return &user_binding_bridge_;
        }
        return rec.table_index < binding_tables_.size()
                   ? &binding_tables_[rec.table_index].js_bridge
                   : NULL;
    }

    const capsid::BindingRpcIntrinsics*
    stream_side_intrinsics(const capsid::BindingStreamRecord& rec,
                           capsid::BindingStreamSide side) const {
        if (side == capsid::BindingStreamSide::kUser) {
            return &user_binding_intrinsics_;
        }
        return rec.table_index < binding_tables_.size()
                   ? &binding_tables_[rec.table_index].intrinsics
                   : NULL;
    }

    void schedule_stream_work(uint64_t stream_id) {
        if (stream_id == 0 || shutting_down_) {
            return;
        }
        if (stream_work_set_.insert(stream_id).second) {
            stream_work_queue_.push_back(stream_id);
        }
        binding_scheduler_.wake();
    }

    static JSValue resolved_undefined_promise(JSContext* ctx) {
        JSValue resolving[2];
        JSValue promise = JS_NewPromiseCapability(ctx, resolving);
        if (JS_IsException(promise)) {
            return promise;
        }
        JSValue undef = JS_UNDEFINED;
        JSValue ignored = JS_Call(ctx, resolving[0], JS_UNDEFINED, 1, &undef);
        JS_FreeValue(ctx, ignored);
        JS_FreeValue(ctx, resolving[0]);
        JS_FreeValue(ctx, resolving[1]);
        return promise;
    }

    static void call_js_method_ignore(JSContext* ctx, JSValueConst obj, const char* name, int argc,
                                      JSValueConst* argv) {
        if (ctx == NULL || !JS_IsObject(obj)) {
            return;
        }
        JSValue fn = JS_GetPropertyStr(ctx, obj, name);
        if (JS_IsException(fn)) {
            JSValue exc = JS_GetException(ctx);
            JS_FreeValue(ctx, exc);
            return;
        }
        if (JS_IsFunction(ctx, fn)) {
            JSValue ret = JS_Call(ctx, fn, obj, argc, argv);
            if (JS_IsException(ret)) {
                JSValue exc = JS_GetException(ctx);
                JS_FreeValue(ctx, exc);
            } else {
                JS_FreeValue(ctx, ret);
            }
        }
        JS_FreeValue(ctx, fn);
    }

    static void settle_and_clear_promise(JSContext* ctx, JSValue* resolve_slot,
                                         JSValue* reject_slot, bool is_reject, JSValueConst arg) {
        if (ctx == NULL) {
            return;
        }
        JSValue fn = is_reject ? *reject_slot : *resolve_slot;
        JSValue other = is_reject ? *resolve_slot : *reject_slot;
        *resolve_slot = JS_UNDEFINED;
        *reject_slot = JS_UNDEFINED;
        JS_FreeValue(ctx, other);
        if (JS_IsFunction(ctx, fn)) {
            JSValue val = JS_DupValue(ctx, arg);
            JSValue ret = JS_Call(ctx, fn, JS_UNDEFINED, 1, &val);
            JS_FreeValue(ctx, val);
            if (JS_IsException(ret)) {
                JSValue exc = JS_GetException(ctx);
                JS_FreeValue(ctx, exc);
            } else {
                JS_FreeValue(ctx, ret);
            }
        }
        JS_FreeValue(ctx, fn);
    }

    // F4: Synchronous native owner predicate invoked by User-side stream proxy
    // guards BEFORE js/streams.js mutates stream, reader, writer, or controller
    // state.
    static JSValue js_binding_stream_check_owner(JSContext* ctx, JSValueConst, int, JSValueConst*,
                                                 int, JSValueConst* func_data) {
        WorkerRuntime* self = g_worker;
        uint64_t owner_request_id = 0;
        if (self == NULL || func_data == NULL ||
            !capsid::binding_call_id_from_js(ctx, func_data[0], &owner_request_id)) {
            return JS_FALSE;
        }
        if (ctx != self->ctx_) {
            return JS_TRUE;
        }
        RequestToken* token = self->require_active_request(ctx, 0, false, true);
        if (JS_HasException(ctx)) {
            JSValue exc = JS_GetException(ctx);
            JS_FreeValue(ctx, exc);
            return JS_FALSE;
        }
        return (token != NULL && token->request_id == owner_request_id) ? JS_TRUE : JS_FALSE;
    }

    bool verify_user_stream_owner(JSContext* ctx, const capsid::BindingStreamRecord& rec,
                                  JSValue* out_rejection) {
        if (ctx != ctx_) {
            return true;
        }
        RequestToken* token = require_active_request(ctx, 0, false, true);
        if (token != NULL && token->request_id == rec.owner_request_id) {
            return true;
        }
        JSValue err = capsid::materialize_remote_error(
            ctx,
            capsid::RemoteErrorInfo::make_dom_exception(
                "InvalidStateError", "Cannot use Binding stream proxy outside its owning request"),
            &user_binding_intrinsics_);
        *out_rejection = rejected_promise(ctx, err);
        return false;
    }

    struct InspectorSkipPausesGuard {
        JSRuntime* rt;
        int prev_skip;
        bool active;
        explicit InspectorSkipPausesGuard(JSContext* ctx) : rt(NULL), prev_skip(0), active(false) {
#if defined(CAPSID_DEBUGGER_ENABLED) && CAPSID_DEBUGGER_ENABLED && defined(QJS_DEBUGGER)
            if (ctx != NULL) {
                rt = JS_GetRuntime(ctx);
                if (rt != NULL && QJS_DebugIsAttached(rt)) {
                    prev_skip = QJS_DebugGetSkipAllPauses(rt);
                    if (!prev_skip) {
                        QJS_DebugSetSkipAllPauses(rt, 1);
                        active = true;
                    }
                }
            }
#else
            (void)ctx;
#endif
        }
        ~InspectorSkipPausesGuard() {
#if defined(CAPSID_DEBUGGER_ENABLED) && CAPSID_DEBUGGER_ENABLED && defined(QJS_DEBUGGER)
            if (active && rt != NULL && QJS_DebugIsAttached(rt)) {
                QJS_DebugSetSkipAllPauses(rt, prev_skip);
            }
#endif
        }
    };

    static capsid::BindingCloneHookResult
    try_capture_binding_object(JSContext* ctx, JSValueConst value, capsid::NeutralValue* out,
                               std::string* error, void* opaque) {
        BindingCloneContext* cctx = static_cast<BindingCloneContext*>(opaque);
        if (cctx == NULL || cctx->self == NULL) {
            return capsid::BindingCloneHookResult::kUnhandled;
        }
        WorkerRuntime* self = cctx->self;
        const BindingJsBridge* bridge =
            (cctx->side == capsid::BindingStreamSide::kUser)
                ? &self->user_binding_bridge_
                : (cctx->table_index < self->binding_tables_.size()
                       ? &self->binding_tables_[cctx->table_index].js_bridge
                       : NULL);
        if (bridge == NULL) {
            return capsid::BindingCloneHookResult::kUnhandled;
        }
        // Internal stream/HTTP brand checks execute precompiled bootstrap JS
        // (including intentional caught TypeErrors for non-stream objects) and
        // must never pause stepping or pause-on-caught-exceptions.
        InspectorSkipPausesGuard skip_pauses(ctx);

        // 1. ReadableStream transfer check (brand + unlocked + undisturbed).
        if (JS_IsFunction(ctx, bridge->check_readable_transferable)) {
            JSValue arg = JS_DupValue(ctx, value);
            JSValue rc = JS_Call(ctx, bridge->check_readable_transferable, JS_UNDEFINED, 1, &arg);
            JS_FreeValue(ctx, arg);
            if (JS_IsException(rc)) {
                JSValue exc = JS_GetException(ctx);
                JS_FreeValue(ctx, exc);
            } else {
                int32_t status = -1;
                JS_ToInt32(ctx, &status, rc);
                JS_FreeValue(ctx, rc);
                if (status == 1) {
                    if (error != NULL)
                        *error = "ReadableStream is locked";
                    return capsid::BindingCloneHookResult::kFailed;
                }
                if (status == 2) {
                    if (error != NULL)
                        *error = "ReadableStream is disturbed or errored";
                    return capsid::BindingCloneHookResult::kFailed;
                }
                if (status == 3) {
                    if (error != NULL)
                        *error = "InvalidStateError: Cannot transfer Binding stream proxy outside "
                                 "its owning request";
                    return capsid::BindingCloneHookResult::kFailed;
                }
                if (status == 0) {
                    if (!reserve_binding_clone_bytes(16, error, opaque)) {
                        return capsid::BindingCloneHookResult::kFailed;
                    }
                    uint64_t stream_id = 0;
                    capsid::BindingQuotaError qerr = capsid::BindingQuotaError::kOk;
                    if (!self->binding_streams_.open_stream(
                            capsid::BindingStreamKind::kReadable, cctx->side, cctx->request_id,
                            cctx->binding_id, cctx->table_index, &stream_id, &qerr,
                            capsid::kBindingStreamInitialCreditBytes, cctx->owner_generation)) {
                        if (error != NULL)
                            *error = capsid::binding_quota_error_message(qerr);
                        return capsid::BindingCloneHookResult::kFailed;
                    }
                    JSValue id_js = capsid::binding_call_id_to_js(ctx, stream_id);
                    JSValue on_chunk = JS_NewCFunctionData2(ctx, on_binding_readable_chunk,
                                                            "onStreamChunk", 1, 0, 1, &id_js);
                    JSValue on_end = JS_NewCFunctionData2(ctx, on_binding_readable_end,
                                                          "onStreamEnd", 0, 0, 1, &id_js);
                    JSValue on_err = JS_NewCFunctionData2(ctx, on_binding_readable_error,
                                                          "onStreamError", 1, 0, 1, &id_js);
                    JS_FreeValue(ctx, id_js);
                    if (JS_IsException(on_chunk) || JS_IsException(on_end) ||
                        JS_IsException(on_err)) {
                        JS_FreeValue(ctx, on_chunk);
                        JS_FreeValue(ctx, on_end);
                        JS_FreeValue(ctx, on_err);
                        self->binding_streams_.close_and_erase(stream_id);
                        if (error != NULL)
                            *error = "failed to allocate stream callbacks";
                        return capsid::BindingCloneHookResult::kFailed;
                    }
                    JSValue args[4] = {JS_DupValue(ctx, value), on_chunk, on_end, on_err};
                    JSValue src_handle =
                        JS_Call(ctx, bridge->attach_readable_source, JS_UNDEFINED, 4, args);
                    JS_FreeValue(ctx, args[0]);
                    if (JS_IsException(src_handle) || !JS_IsObject(src_handle)) {
                        if (JS_IsException(src_handle)) {
                            JSValue exc = JS_GetException(ctx);
                            JS_FreeValue(ctx, exc);
                        } else {
                            JS_FreeValue(ctx, src_handle);
                        }
                        JS_FreeValue(ctx, on_chunk);
                        JS_FreeValue(ctx, on_end);
                        JS_FreeValue(ctx, on_err);
                        self->binding_streams_.close_and_erase(stream_id);
                        if (error != NULL)
                            *error = "failed to lock ReadableStream source";
                        return capsid::BindingCloneHookResult::kFailed;
                    }
                    ActiveBindingStream ep;
                    ep.readable_source = src_handle;
                    ep.on_chunk_cb = on_chunk;
                    ep.on_end_cb = on_end;
                    ep.on_error_cb = on_err;
                    self->active_binding_streams_.emplace(stream_id, std::move(ep));
                    cctx->opened_streams.push_back(stream_id);
                    out->kind = capsid::NeutralValue::Kind::kReadableStreamProxy;
                    out->stream_id = stream_id;
                    return capsid::BindingCloneHookResult::kCaptured;
                }
            }
        }

        // 2. WritableStream transfer check (brand + unlocked + writable).
        if (JS_IsFunction(ctx, bridge->check_writable_transferable)) {
            JSValue arg = JS_DupValue(ctx, value);
            JSValue rc = JS_Call(ctx, bridge->check_writable_transferable, JS_UNDEFINED, 1, &arg);
            JS_FreeValue(ctx, arg);
            if (JS_IsException(rc)) {
                JSValue exc = JS_GetException(ctx);
                JS_FreeValue(ctx, exc);
            } else {
                int32_t status = -1;
                JS_ToInt32(ctx, &status, rc);
                JS_FreeValue(ctx, rc);
                if (status == 1) {
                    if (error != NULL)
                        *error = "WritableStream is locked";
                    return capsid::BindingCloneHookResult::kFailed;
                }
                if (status == 2) {
                    if (error != NULL)
                        *error = "WritableStream is closed or errored";
                    return capsid::BindingCloneHookResult::kFailed;
                }
                if (status == 3) {
                    if (error != NULL)
                        *error = "InvalidStateError: Cannot transfer Binding stream proxy outside "
                                 "its owning request";
                    return capsid::BindingCloneHookResult::kFailed;
                }
                if (status == 0) {
                    if (!reserve_binding_clone_bytes(16, error, opaque)) {
                        return capsid::BindingCloneHookResult::kFailed;
                    }
                    // For WritableStream, the transferring side owns the sink
                    // (consumer) while the receiving side gets the writer proxy
                    // (producer).
                    const capsid::BindingStreamSide producer_side =
                        (cctx->side == capsid::BindingStreamSide::kUser)
                            ? capsid::BindingStreamSide::kBinding
                            : capsid::BindingStreamSide::kUser;
                    uint64_t stream_id = 0;
                    capsid::BindingQuotaError qerr = capsid::BindingQuotaError::kOk;
                    if (!self->binding_streams_.open_stream(
                            capsid::BindingStreamKind::kWritable, producer_side, cctx->request_id,
                            cctx->binding_id, cctx->table_index, &stream_id, &qerr,
                            capsid::kBindingStreamInitialCreditBytes, cctx->owner_generation)) {
                        if (error != NULL)
                            *error = capsid::binding_quota_error_message(qerr);
                        return capsid::BindingCloneHookResult::kFailed;
                    }
                    JSValue id_js = capsid::binding_call_id_to_js(ctx, stream_id);
                    JSValue on_wdone = JS_NewCFunctionData2(ctx, on_binding_writable_write_done,
                                                            "onSinkWriteDone", 0, 0, 1, &id_js);
                    JSValue on_werr = JS_NewCFunctionData2(ctx, on_binding_writable_write_err,
                                                           "onSinkWriteErr", 1, 0, 1, &id_js);
                    JSValue on_cdone = JS_NewCFunctionData2(ctx, on_binding_writable_close_done,
                                                            "onSinkCloseDone", 0, 0, 1, &id_js);
                    JSValue on_cerr = JS_NewCFunctionData2(ctx, on_binding_writable_close_err,
                                                           "onSinkCloseErr", 1, 0, 1, &id_js);
                    JS_FreeValue(ctx, id_js);
                    if (JS_IsException(on_wdone) || JS_IsException(on_werr) ||
                        JS_IsException(on_cdone) || JS_IsException(on_cerr)) {
                        JS_FreeValue(ctx, on_wdone);
                        JS_FreeValue(ctx, on_werr);
                        JS_FreeValue(ctx, on_cdone);
                        JS_FreeValue(ctx, on_cerr);
                        self->binding_streams_.close_and_erase(stream_id);
                        if (error != NULL)
                            *error = "failed to allocate writable sink callbacks";
                        return capsid::BindingCloneHookResult::kFailed;
                    }
                    JSValue sink_arg = JS_DupValue(ctx, value);
                    JSValue sink_handle =
                        JS_Call(ctx, bridge->attach_writable_source, JS_UNDEFINED, 1, &sink_arg);
                    JS_FreeValue(ctx, sink_arg);
                    if (JS_IsException(sink_handle) || !JS_IsObject(sink_handle)) {
                        if (JS_IsException(sink_handle)) {
                            JSValue exc = JS_GetException(ctx);
                            JS_FreeValue(ctx, exc);
                        } else {
                            JS_FreeValue(ctx, sink_handle);
                        }
                        JS_FreeValue(ctx, on_wdone);
                        JS_FreeValue(ctx, on_werr);
                        JS_FreeValue(ctx, on_cdone);
                        JS_FreeValue(ctx, on_cerr);
                        self->binding_streams_.close_and_erase(stream_id);
                        if (error != NULL)
                            *error = "failed to lock WritableStream sink";
                        return capsid::BindingCloneHookResult::kFailed;
                    }
                    ActiveBindingStream ep;
                    ep.writable_sink = sink_handle;
                    ep.on_write_done_cb = on_wdone;
                    ep.on_write_err_cb = on_werr;
                    ep.on_close_done_cb = on_cdone;
                    ep.on_close_err_cb = on_cerr;
                    self->active_binding_streams_.emplace(stream_id, std::move(ep));
                    cctx->opened_streams.push_back(stream_id);
                    out->kind = capsid::NeutralValue::Kind::kWritableStreamProxy;
                    out->stream_id = stream_id;
                    return capsid::BindingCloneHookResult::kCaptured;
                }
            }
        }

        // 3. Controlled Request proxy (M4C).
        if (JS_IsFunction(ctx, bridge->inspect_request)) {
            JSValue arg = JS_DupValue(ctx, value);
            JSValue info = JS_Call(ctx, bridge->inspect_request, JS_UNDEFINED, 1, &arg);
            JS_FreeValue(ctx, arg);
            if (JS_IsException(info)) {
                JSValue exc = JS_GetException(ctx);
                JS_FreeValue(ctx, exc);
                if (error != NULL)
                    *error = "Request inspection failed";
                return capsid::BindingCloneHookResult::kFailed;
            }
            if (JS_IsObject(info)) {
                std::string inspect_err;
                if (read_js_string_prop(ctx, info, "error", &inspect_err)) {
                    JS_FreeValue(ctx, info);
                    if (error != NULL)
                        *error = inspect_err;
                    return capsid::BindingCloneHookResult::kFailed;
                }
                if (is_pending_consume_target(cctx, value)) {
                    JS_FreeValue(ctx, info);
                    if (error != NULL)
                        *error = "Request body is already used";
                    return capsid::BindingCloneHookResult::kFailed;
                }
                capsid::NeutralHttpRequest req;
                if (!capsid::extract_neutral_http_request_meta(
                        ctx, info, &req, reserve_binding_clone_bytes, opaque, error)) {
                    JS_FreeValue(ctx, info);
                    return capsid::BindingCloneHookResult::kFailed;
                }
                JSValue headers_val = JS_GetPropertyStr(ctx, info, "headers");
                const bool headers_ok = capsid::extract_neutral_header_pairs(
                    ctx, headers_val, &req.headers, reserve_binding_clone_bytes, opaque, error);
                JS_FreeValue(ctx, headers_val);
                if (!headers_ok) {
                    JS_FreeValue(ctx, info);
                    return capsid::BindingCloneHookResult::kFailed;
                }

                JSValue body_kind_val = JS_GetPropertyStr(ctx, info, "bodyKind");
                int32_t body_kind = 0;
                JS_ToInt32(ctx, &body_kind, body_kind_val);
                JS_FreeValue(ctx, body_kind_val);
                req.body_kind = body_kind;
                if (body_kind == 1) {
                    JSValue bytes_val = JS_GetPropertyStr(ctx, info, "inlineBytes");
                    size_t blen = 0;
                    uint8_t* bptr = JS_GetUint8Array(ctx, &blen, bytes_val);
                    if (bptr != NULL && blen > 0) {
                        if (!reserve_binding_clone_bytes(blen, error, opaque)) {
                            JS_FreeValue(ctx, bytes_val);
                            JS_FreeValue(ctx, info);
                            return capsid::BindingCloneHookResult::kFailed;
                        }
                        req.inline_bytes.assign(bptr, bptr + blen);
                    }
                    JS_FreeValue(ctx, bytes_val);
                } else if (body_kind == 2) {
                    JSValue bstream = JS_GetPropertyStr(ctx, info, "bodyStream");
                    capsid::NeutralValue stream_nv;
                    const capsid::BindingCloneHookResult sres =
                        try_capture_binding_object(ctx, bstream, &stream_nv, error, opaque);
                    JS_FreeValue(ctx, bstream);
                    if (sres != capsid::BindingCloneHookResult::kCaptured ||
                        stream_nv.kind != capsid::NeutralValue::Kind::kReadableStreamProxy) {
                        JS_FreeValue(ctx, info);
                        if (error != NULL && error->empty()) {
                            *error = "Request body stream is not transferable";
                        }
                        return capsid::BindingCloneHookResult::kFailed;
                    }
                    req.body_stream_id = stream_nv.stream_id;
                }

                JSValue sig_val = JS_GetPropertyStr(ctx, info, "signal");
                if (JS_IsObject(sig_val)) {
                    const capsid::BindingRpcIntrinsics* src_intr =
                        (cctx->side == capsid::BindingStreamSide::kUser)
                            ? &self->user_binding_intrinsics_
                            : (cctx->table_index < self->binding_tables_.size()
                                   ? &self->binding_tables_[cctx->table_index].intrinsics
                                   : NULL);
                    bool is_aborted = false;
                    if (capsid::binding_signal_is_aborted(ctx, sig_val, src_intr, &is_aborted)) {
                        const uint64_t bid = self->allocate_signal_bridge_id();
                        if (bid != 0) {
                            ActiveBindingSignalBridge sb;
                            sb.bridge_id = bid;
                            sb.owner_request_id = cctx->request_id;
                            sb.owner_generation = cctx->owner_generation;
                            sb.owner_binding_id = cctx->binding_id;
                            sb.table_index = cctx->table_index;
                            sb.source_side = cctx->side;
                            if (is_aborted) {
                                JSValue reason_val = JS_UNDEFINED;
                                capsid::binding_signal_read_reason(ctx, sig_val, src_intr,
                                                                   &reason_val);
                                capsid::capture_abort_reason(ctx, reason_val, src_intr, &sb.reason);
                                JS_FreeValue(ctx, reason_val);
                                sb.aborted = true;
                                req.signal_pre_aborted = true;
                            } else {
                                JSValue bid_js = capsid::binding_call_id_to_js(ctx, bid);
                                JSValue listener =
                                    JS_NewCFunctionData2(ctx, on_binding_request_signal_abort,
                                                         "onReqSignalAbort", 0, 0, 1, &bid_js);
                                JS_FreeValue(ctx, bid_js);
                                if (!JS_IsException(listener) &&
                                    capsid::binding_signal_add_abort_listener(ctx, sig_val,
                                                                              listener, src_intr)) {
                                    sb.source_signal = JS_DupValue(ctx, sig_val);
                                    sb.source_listener = listener;
                                } else {
                                    if (JS_IsException(listener)) {
                                        JSValue exc = JS_GetException(ctx);
                                        JS_FreeValue(ctx, exc);
                                    } else {
                                        JS_FreeValue(ctx, listener);
                                    }
                                }
                            }
                            self->active_signal_bridges_.emplace(bid, std::move(sb));
                            cctx->opened_signals.push_back(bid);
                            req.signal_bridge_id = bid;
                        }
                    }
                }
                JS_FreeValue(ctx, sig_val);
                JSValue needs_consume_val = JS_GetPropertyStr(ctx, info, "needsCommitConsume");
                const bool needs_commit_consume =
                    !JS_IsException(needs_consume_val) && JS_ToBool(ctx, needs_consume_val) != 0;
                if (JS_IsException(needs_consume_val)) {
                    JSValue exc = JS_GetException(ctx);
                    JS_FreeValue(ctx, exc);
                } else {
                    JS_FreeValue(ctx, needs_consume_val);
                }
                if (needs_commit_consume) {
                    cctx->consume_batch.add_target(ctx, value);
                }
                JS_FreeValue(ctx, info);
                out->kind = capsid::NeutralValue::Kind::kRequestProxy;
                out->request = std::move(req);
                return capsid::BindingCloneHookResult::kCaptured;
            }
            JS_FreeValue(ctx, info);
        }

        // 4. Controlled Response proxy (M4C).
        if (JS_IsFunction(ctx, bridge->inspect_response)) {
            JSValue arg = JS_DupValue(ctx, value);
            JSValue info = JS_Call(ctx, bridge->inspect_response, JS_UNDEFINED, 1, &arg);
            JS_FreeValue(ctx, arg);
            if (JS_IsException(info)) {
                JSValue exc = JS_GetException(ctx);
                JS_FreeValue(ctx, exc);
                if (error != NULL)
                    *error = "Response inspection failed";
                return capsid::BindingCloneHookResult::kFailed;
            }
            if (JS_IsObject(info)) {
                std::string inspect_err;
                if (read_js_string_prop(ctx, info, "error", &inspect_err)) {
                    JS_FreeValue(ctx, info);
                    if (error != NULL)
                        *error = inspect_err;
                    return capsid::BindingCloneHookResult::kFailed;
                }
                if (is_pending_consume_target(cctx, value)) {
                    JS_FreeValue(ctx, info);
                    if (error != NULL)
                        *error = "Response body is already used";
                    return capsid::BindingCloneHookResult::kFailed;
                }
                capsid::NeutralHttpResponse res;
                if (!capsid::extract_neutral_http_response_meta(
                        ctx, info, &res, reserve_binding_clone_bytes, opaque, error)) {
                    JS_FreeValue(ctx, info);
                    return capsid::BindingCloneHookResult::kFailed;
                }
                JSValue headers_val = JS_GetPropertyStr(ctx, info, "headers");
                const bool headers_ok = capsid::extract_neutral_header_pairs(
                    ctx, headers_val, &res.headers, reserve_binding_clone_bytes, opaque, error);
                JS_FreeValue(ctx, headers_val);
                if (!headers_ok) {
                    JS_FreeValue(ctx, info);
                    return capsid::BindingCloneHookResult::kFailed;
                }

                JSValue body_kind_val = JS_GetPropertyStr(ctx, info, "bodyKind");
                int32_t body_kind = 0;
                JS_ToInt32(ctx, &body_kind, body_kind_val);
                JS_FreeValue(ctx, body_kind_val);
                res.body_kind = body_kind;
                if (body_kind == 1) {
                    JSValue bytes_val = JS_GetPropertyStr(ctx, info, "inlineBytes");
                    size_t blen = 0;
                    uint8_t* bptr = JS_GetUint8Array(ctx, &blen, bytes_val);
                    if (bptr != NULL && blen > 0) {
                        if (!reserve_binding_clone_bytes(blen, error, opaque)) {
                            JS_FreeValue(ctx, bytes_val);
                            JS_FreeValue(ctx, info);
                            return capsid::BindingCloneHookResult::kFailed;
                        }
                        res.inline_bytes.assign(bptr, bptr + blen);
                    }
                    JS_FreeValue(ctx, bytes_val);
                } else if (body_kind == 2) {
                    JSValue bstream = JS_GetPropertyStr(ctx, info, "bodyStream");
                    capsid::NeutralValue stream_nv;
                    const capsid::BindingCloneHookResult sres =
                        try_capture_binding_object(ctx, bstream, &stream_nv, error, opaque);
                    JS_FreeValue(ctx, bstream);
                    if (sres != capsid::BindingCloneHookResult::kCaptured ||
                        stream_nv.kind != capsid::NeutralValue::Kind::kReadableStreamProxy) {
                        JS_FreeValue(ctx, info);
                        if (error != NULL && error->empty()) {
                            *error = "Response body stream is not transferable";
                        }
                        return capsid::BindingCloneHookResult::kFailed;
                    }
                    res.body_stream_id = stream_nv.stream_id;
                }
                JSValue needs_consume_val = JS_GetPropertyStr(ctx, info, "needsCommitConsume");
                const bool needs_commit_consume =
                    !JS_IsException(needs_consume_val) && JS_ToBool(ctx, needs_consume_val) != 0;
                if (JS_IsException(needs_consume_val)) {
                    JSValue exc = JS_GetException(ctx);
                    JS_FreeValue(ctx, exc);
                } else {
                    JS_FreeValue(ctx, needs_consume_val);
                }
                if (needs_commit_consume) {
                    cctx->consume_batch.add_target(ctx, value);
                }
                JS_FreeValue(ctx, info);
                out->kind = capsid::NeutralValue::Kind::kResponseProxy;
                out->response = std::move(res);
                return capsid::BindingCloneHookResult::kCaptured;
            }
            JS_FreeValue(ctx, info);
        }

        // 5. Reject passing User RpcHandleStub values across Binding calls
        // (and fence foreign-request handle misuse fail-closed).
        if (cctx->side == capsid::BindingStreamSide::kUser &&
            self->binding_handle_stub_class_id_ != 0) {
            BindingHandleStubOpaque* op = static_cast<BindingHandleStubOpaque*>(
                JS_GetOpaque(value, self->binding_handle_stub_class_id_));
            if (op != NULL) {
                if (op->owner_request_id != cctx->request_id) {
                    if (error != NULL) {
                        *error = "InvalidStateError: Cannot pass binding handle outside its "
                                 "owning request";
                    }
                } else {
                    if (error != NULL) {
                        *error = "RpcTarget handle stub cannot be passed back to Binding";
                    }
                }
                return capsid::BindingCloneHookResult::kFailed;
            }
        }

        // 6. Native-branded RpcTarget capture (M4D: Binding -> User).
        if (cctx->side == capsid::BindingStreamSide::kBinding &&
            JS_IsFunction(ctx, bridge->is_rpc_target) &&
            cctx->table_index < self->binding_tables_.size()) {
            JSValue arg = JS_DupValue(ctx, value);
            JSValue is_target = JS_Call(ctx, bridge->is_rpc_target, JS_UNDEFINED, 1, &arg);
            JS_FreeValue(ctx, arg);
            if (JS_IsException(is_target)) {
                JSValue exc = JS_GetException(ctx);
                JS_FreeValue(ctx, exc);
                if (error != NULL)
                    *error = "RpcTarget brand check failed";
                return capsid::BindingCloneHookResult::kFailed;
            }
            const bool matched = JS_ToBool(ctx, is_target) != 0;
            JS_FreeValue(ctx, is_target);
            if (matched) {
                const BindingRuntimeMethodTable& table = self->binding_tables_[cctx->table_index];
                std::vector<std::string> methods;
                std::map<std::string, JSValue> method_fns;
                if (!capsid::inspect_rpc_target_methods(
                        ctx, value, table.rpc_target_proto, table.intrinsics.object_proto,
                        capsid::kBindingHandleMaxMethods, &methods, &method_fns,
                        reserve_binding_clone_bytes, opaque, error)) {
                    return capsid::BindingCloneHookResult::kFailed;
                }
                auto free_method_fns = [&]() {
                    for (auto mit = method_fns.begin(); mit != method_fns.end(); ++mit) {
                        JS_FreeValue(ctx, mit->second);
                    }
                    method_fns.clear();
                };
                // Lease deadline is strictly clamped <= request_deadline_ns (or active tail
                // deadline_ns when responses_ is already erased).
                uint64_t lease_deadline_ns = 0;
                const auto resp_it = self->responses_.find(cctx->request_id);
                if (resp_it != self->responses_.end()) {
                    lease_deadline_ns = resp_it->second.deadline_ns;
                } else {
                    const auto tok_it = self->token_registry_.find(cctx->owner_generation);
                    if (tok_it != self->token_registry_.end() && tok_it->second != NULL) {
                        lease_deadline_ns = tok_it->second->deadline_ns;
                    }
                }
                if (JS_IsFunction(ctx, bridge->get_rpc_target_lease_ms)) {
                    JSValue larg = JS_DupValue(ctx, value);
                    JSValue lval =
                        JS_Call(ctx, bridge->get_rpc_target_lease_ms, JS_UNDEFINED, 1, &larg);
                    JS_FreeValue(ctx, larg);
                    if (!JS_IsException(lval)) {
                        double lms = 0;
                        if (JS_ToFloat64(ctx, &lms, lval) == 0 && std::isfinite(lms) && lms > 0.0) {
                            const uint64_t now_ns = uv_hrtime();
                            const uint64_t max_ms =
                                (std::numeric_limits<uint64_t>::max)() / UINT64_C(1000000);
                            const uint64_t clamped_ms = (lms >= static_cast<double>(max_ms))
                                                            ? max_ms
                                                            : static_cast<uint64_t>(lms);
                            const uint64_t delta_ns = clamped_ms * UINT64_C(1000000);
                            const uint64_t requested_deadline =
                                ((std::numeric_limits<uint64_t>::max)() - now_ns >= delta_ns)
                                    ? (now_ns + delta_ns)
                                    : (std::numeric_limits<uint64_t>::max)();
                            if (lease_deadline_ns == 0 || requested_deadline < lease_deadline_ns) {
                                lease_deadline_ns = requested_deadline;
                            }
                        }
                    } else {
                        JSValue exc = JS_GetException(ctx);
                        JS_FreeValue(ctx, exc);
                    }
                    JS_FreeValue(ctx, lval);
                }

                uint64_t handle_id = 0;
                capsid::BindingQuotaError qerr = capsid::BindingQuotaError::kOk;
                if (!self->binding_handles_.open_handle(
                        cctx->request_id, cctx->binding_id, cctx->table_index, lease_deadline_ns,
                        methods, &handle_id, &qerr, cctx->owner_generation)) {
                    free_method_fns();
                    if (error != NULL) {
                        *error = (qerr != capsid::BindingQuotaError::kOk)
                                     ? capsid::binding_quota_error_message(qerr)
                                     : "failed to open RpcTarget handle";
                    }
                    return capsid::BindingCloneHookResult::kFailed;
                }
                ActiveBindingHandle active;
                active.handle_id = handle_id;
                active.owner_request_id = cctx->request_id;
                active.owner_binding_id = cctx->binding_id;
                active.table_index = cctx->table_index;
                active.target_obj = JS_DupValue(ctx, value);
                active.method_fns = std::move(method_fns);
                self->active_binding_handles_.emplace(handle_id, std::move(active));
                cctx->opened_handles.push_back(handle_id);
                out->kind = capsid::NeutralValue::Kind::kRpcHandleProxy;
                out->handle_id = handle_id;
                out->handle_methods = std::move(methods);
                return capsid::BindingCloneHookResult::kCaptured;
            }
        }
        return capsid::BindingCloneHookResult::kUnhandled;
    }

    static JSValue materialize_binding_object(JSContext* ctx, const capsid::NeutralValue& value,
                                              void* opaque) {
        BindingCloneContext* mctx = static_cast<BindingCloneContext*>(opaque);
        if (mctx == NULL || mctx->self == NULL) {
            return JS_ThrowInternalError(ctx, "binding proxy context missing");
        }
        WorkerRuntime* self = mctx->self;
        const BindingJsBridge* bridge =
            (mctx->side == capsid::BindingStreamSide::kUser)
                ? &self->user_binding_bridge_
                : (mctx->table_index < self->binding_tables_.size()
                       ? &self->binding_tables_[mctx->table_index].js_bridge
                       : NULL);
        if (bridge == NULL) {
            return JS_ThrowInternalError(ctx, "binding js bridge missing");
        }

        if (value.kind == capsid::NeutralValue::Kind::kReadableStreamProxy) {
            capsid::BindingStreamRecord* rec = self->binding_streams_.find(value.stream_id);
            auto ep_it = self->active_binding_streams_.find(value.stream_id);
            if (rec == NULL || ep_it == self->active_binding_streams_.end()) {
                return JS_ThrowInternalError(ctx, "binding readable stream proxy expired");
            }
            JSValue id_js = capsid::binding_call_id_to_js(ctx, value.stream_id);
            JSValue on_pull =
                JS_NewCFunctionData2(ctx, js_binding_readable_pull, "onProxyPull", 0, 0, 1, &id_js);
            JSValue on_cancel = JS_NewCFunctionData2(ctx, js_binding_readable_cancel,
                                                     "onProxyCancel", 1, 0, 1, &id_js);
            JS_FreeValue(ctx, id_js);
            JSValue check_owner = JS_NULL;
            if (mctx->side == capsid::BindingStreamSide::kUser) {
                JSValue owner_js = capsid::binding_call_id_to_js(ctx, rec->owner_request_id);
                check_owner = JS_NewCFunctionData2(ctx, js_binding_stream_check_owner,
                                                   "checkStreamOwner", 0, 0, 1, &owner_js);
                JS_FreeValue(ctx, owner_js);
            }
            if (JS_IsException(on_pull) || JS_IsException(on_cancel) ||
                JS_IsException(check_owner)) {
                JS_FreeValue(ctx, on_pull);
                JS_FreeValue(ctx, on_cancel);
                JS_FreeValue(ctx, check_owner);
                return JS_EXCEPTION;
            }
            JSValue args[3] = {on_pull, on_cancel, check_owner};
            JSValue created = JS_Call(ctx, bridge->create_readable_proxy, JS_UNDEFINED, 3, args);
            JS_FreeValue(ctx, on_pull);
            JS_FreeValue(ctx, on_cancel);
            JS_FreeValue(ctx, check_owner);
            if (JS_IsException(created) || !JS_IsObject(created)) {
                JS_FreeValue(ctx, created);
                return JS_EXCEPTION;
            }
            JSValue stream = JS_GetPropertyStr(ctx, created, "stream");
            if (JS_IsException(stream)) {
                JS_FreeValue(ctx, created);
                return stream;
            }
            ep_it->second.readable_proxy_ctrl = created;
            self->schedule_stream_work(value.stream_id);
            return stream;
        }

        if (value.kind == capsid::NeutralValue::Kind::kWritableStreamProxy) {
            capsid::BindingStreamRecord* rec = self->binding_streams_.find(value.stream_id);
            auto ep_it = self->active_binding_streams_.find(value.stream_id);
            if (rec == NULL || ep_it == self->active_binding_streams_.end()) {
                return JS_ThrowInternalError(ctx, "binding writable stream proxy expired");
            }
            JSValue id_js = capsid::binding_call_id_to_js(ctx, value.stream_id);
            JSValue on_write = JS_NewCFunctionData2(ctx, js_binding_writable_write, "onProxyWrite",
                                                    1, 0, 1, &id_js);
            JSValue on_close = JS_NewCFunctionData2(ctx, js_binding_writable_close, "onProxyClose",
                                                    0, 0, 1, &id_js);
            JSValue on_abort = JS_NewCFunctionData2(ctx, js_binding_writable_abort, "onProxyAbort",
                                                    1, 0, 1, &id_js);
            JS_FreeValue(ctx, id_js);
            JSValue check_owner = JS_NULL;
            if (mctx->side == capsid::BindingStreamSide::kUser) {
                JSValue owner_js = capsid::binding_call_id_to_js(ctx, rec->owner_request_id);
                check_owner = JS_NewCFunctionData2(ctx, js_binding_stream_check_owner,
                                                   "checkStreamOwner", 0, 0, 1, &owner_js);
                JS_FreeValue(ctx, owner_js);
            }
            if (JS_IsException(on_write) || JS_IsException(on_close) || JS_IsException(on_abort) ||
                JS_IsException(check_owner)) {
                JS_FreeValue(ctx, on_write);
                JS_FreeValue(ctx, on_close);
                JS_FreeValue(ctx, on_abort);
                JS_FreeValue(ctx, check_owner);
                return JS_EXCEPTION;
            }
            JSValue args[4] = {on_write, on_close, on_abort, check_owner};
            JSValue created = JS_Call(ctx, bridge->create_writable_proxy, JS_UNDEFINED, 4, args);
            JS_FreeValue(ctx, on_write);
            JS_FreeValue(ctx, on_close);
            JS_FreeValue(ctx, on_abort);
            JS_FreeValue(ctx, check_owner);
            if (JS_IsException(created) || !JS_IsObject(created)) {
                JS_FreeValue(ctx, created);
                return JS_EXCEPTION;
            }
            JSValue stream = JS_GetPropertyStr(ctx, created, "stream");
            if (JS_IsException(stream)) {
                JS_FreeValue(ctx, created);
                return stream;
            }
            ep_it->second.writable_proxy_ctrl = created;
            return stream;
        }

        if (value.kind == capsid::NeutralValue::Kind::kRequestProxy) {
            const capsid::NeutralHttpRequest& req = value.request;
            JSValue meta = JS_NewObjectProto(ctx, JS_NULL);
            JSValue flat_headers = make_js_flat_headers(ctx, req.headers);
            if (JS_IsException(meta) || JS_IsException(flat_headers)) {
                JS_FreeValue(ctx, meta);
                JS_FreeValue(ctx, flat_headers);
                return JS_EXCEPTION;
            }
            bool ok =
                JS_SetPropertyStr(ctx, meta, "url",
                                  JS_NewStringLen(ctx, req.url.data(), req.url.size())) >= 0 &&
                JS_SetPropertyStr(ctx, meta, "method",
                                  JS_NewStringLen(ctx, req.method.data(), req.method.size())) >=
                    0 &&
                JS_SetPropertyStr(
                    ctx, meta, "credentials",
                    JS_NewStringLen(ctx, req.credentials.data(), req.credentials.size())) >= 0 &&
                JS_SetPropertyStr(ctx, meta, "redirect",
                                  JS_NewStringLen(ctx, req.redirect.data(), req.redirect.size())) >=
                    0 &&
                JS_SetPropertyStr(ctx, meta, "headers", flat_headers) >= 0;
            if (req.has_mode) {
                ok = ok &&
                     JS_SetPropertyStr(ctx, meta, "mode",
                                       JS_NewStringLen(ctx, req.mode.data(), req.mode.size())) >= 0;
            } else {
                ok = ok && JS_SetPropertyStr(ctx, meta, "mode", JS_NULL) >= 0;
            }
            ok = ok && JS_SetPropertyStr(
                           ctx, meta, "referrer",
                           JS_NewStringLen(ctx, req.referrer.data(), req.referrer.size())) >= 0;
            if (!ok) {
                JS_FreeValue(ctx, meta);
                return JS_EXCEPTION;
            }

            JSValue body = JS_NULL;
            if (req.body_kind == 1) {
                body = JS_NewUint8ArrayCopy(ctx, req.inline_bytes.data(), req.inline_bytes.size());
                if (JS_IsException(body)) {
                    JS_FreeValue(ctx, meta);
                    return body;
                }
            } else if (req.body_kind == 2 && req.body_stream_id != 0) {
                capsid::NeutralValue snv;
                snv.kind = capsid::NeutralValue::Kind::kReadableStreamProxy;
                snv.stream_id = req.body_stream_id;
                body = materialize_binding_object(ctx, snv, opaque);
                if (JS_IsException(body)) {
                    JS_FreeValue(ctx, meta);
                    return body;
                }
            }

            JSValue signal = JS_NULL;
            if (req.signal_bridge_id != 0) {
                auto sb_it = self->active_signal_bridges_.find(req.signal_bridge_id);
                if (sb_it != self->active_signal_bridges_.end() &&
                    JS_IsFunction(ctx, bridge->create_proxy_abort_controller)) {
                    JSValue ctrl =
                        JS_Call(ctx, bridge->create_proxy_abort_controller, JS_UNDEFINED, 0, NULL);
                    if (!JS_IsException(ctrl) && JS_IsObject(ctrl)) {
                        signal = JS_GetPropertyStr(ctx, ctrl, "signal");
                        if (sb_it->second.aborted) {
                            const capsid::BindingRpcIntrinsics* dst_intr =
                                (mctx->side == capsid::BindingStreamSide::kUser)
                                    ? &self->user_binding_intrinsics_
                                    : (mctx->table_index < self->binding_tables_.size()
                                           ? &self->binding_tables_[mctx->table_index].intrinsics
                                           : NULL);
                            JSValue reason = capsid::materialize_abort_reason(
                                ctx, sb_it->second.reason, dst_intr);
                            if (JS_IsException(reason)) {
                                JSValue exc = JS_GetException(ctx);
                                JS_FreeValue(ctx, exc);
                                call_js_method_ignore(ctx, ctrl, "abort", 0, NULL);
                            } else {
                                call_js_method_ignore(ctx, ctrl, "abort", 1, &reason);
                                JS_FreeValue(ctx, reason);
                            }
                            JS_FreeValue(ctx, ctrl);
                            self->teardown_signal_bridge(req.signal_bridge_id);
                        } else {
                            sb_it->second.target_controller = ctrl;
                        }
                    } else {
                        if (JS_IsException(ctrl)) {
                            JSValue exc = JS_GetException(ctx);
                            JS_FreeValue(ctx, exc);
                        } else {
                            JS_FreeValue(ctx, ctrl);
                        }
                    }
                }
            }

            JSValue args[3] = {meta, body, signal};
            JSValue req_obj = JS_Call(ctx, bridge->create_proxy_request, JS_UNDEFINED, 3, args);
            JS_FreeValue(ctx, meta);
            JS_FreeValue(ctx, body);
            JS_FreeValue(ctx, signal);
            return req_obj;
        }

        if (value.kind == capsid::NeutralValue::Kind::kResponseProxy) {
            const capsid::NeutralHttpResponse& res = value.response;
            JSValue meta = JS_NewObjectProto(ctx, JS_NULL);
            JSValue flat_headers = make_js_flat_headers(ctx, res.headers);
            if (JS_IsException(meta) || JS_IsException(flat_headers)) {
                JS_FreeValue(ctx, meta);
                JS_FreeValue(ctx, flat_headers);
                return JS_EXCEPTION;
            }
            const bool ok =
                JS_SetPropertyStr(ctx, meta, "status", JS_NewInt32(ctx, res.status)) >= 0 &&
                JS_SetPropertyStr(
                    ctx, meta, "statusText",
                    JS_NewStringLen(ctx, res.status_text.data(), res.status_text.size())) >= 0 &&
                JS_SetPropertyStr(ctx, meta, "url",
                                  JS_NewStringLen(ctx, res.url.data(), res.url.size())) >= 0 &&
                JS_SetPropertyStr(ctx, meta, "redirected", res.redirected ? JS_TRUE : JS_FALSE) >=
                    0 &&
                JS_SetPropertyStr(ctx, meta, "type",
                                  JS_NewStringLen(ctx, res.type.data(), res.type.size())) >= 0 &&
                JS_SetPropertyStr(ctx, meta, "headers", flat_headers) >= 0;
            if (!ok) {
                JS_FreeValue(ctx, meta);
                return JS_EXCEPTION;
            }

            JSValue body = JS_NULL;
            if (res.body_kind == 1) {
                body = JS_NewUint8ArrayCopy(ctx, res.inline_bytes.data(), res.inline_bytes.size());
                if (JS_IsException(body)) {
                    JS_FreeValue(ctx, meta);
                    return body;
                }
            } else if (res.body_kind == 2 && res.body_stream_id != 0) {
                capsid::NeutralValue snv;
                snv.kind = capsid::NeutralValue::Kind::kReadableStreamProxy;
                snv.stream_id = res.body_stream_id;
                body = materialize_binding_object(ctx, snv, opaque);
                if (JS_IsException(body)) {
                    JS_FreeValue(ctx, meta);
                    return body;
                }
            }

            JSValue args[2] = {meta, body};
            JSValue res_obj = JS_Call(ctx, bridge->create_proxy_response, JS_UNDEFINED, 2, args);
            JS_FreeValue(ctx, meta);
            JS_FreeValue(ctx, body);
            return res_obj;
        }

        if (value.kind == capsid::NeutralValue::Kind::kRpcHandleProxy) {
            if (mctx->side != capsid::BindingStreamSide::kUser ||
                self->binding_handle_stub_class_id_ == 0) {
                return JS_ThrowInternalError(ctx, "RpcHandleStub cannot materialize outside User");
            }
            JSValue stub =
                JS_NewObjectProtoClass(ctx, JS_NULL, self->binding_handle_stub_class_id_);
            if (JS_IsException(stub)) {
                return stub;
            }
            BindingHandleStubOpaque* op = new (std::nothrow) BindingHandleStubOpaque();
            if (op == NULL) {
                JS_FreeValue(ctx, stub);
                return JS_ThrowOutOfMemory(ctx);
            }
            op->worker = self;
            op->handle_id = value.handle_id;
            op->owner_request_id = mctx->request_id;
            op->table_index = mctx->table_index;
            JS_SetOpaque(stub, op);

            JSValue id_js = capsid::binding_call_id_to_js(ctx, value.handle_id);
            if (JS_IsException(id_js)) {
                JS_FreeValue(ctx, stub);
                return id_js;
            }

            bool ok = true;
            for (size_t i = 0; i < value.handle_methods.size(); ++i) {
                JSValue mname = JS_NewStringLen(ctx, value.handle_methods[i].data(),
                                                value.handle_methods[i].size());
                if (JS_IsException(mname)) {
                    ok = false;
                    break;
                }
                JSValue fdata[2] = {id_js, mname};
                JSValue fn = JS_NewCFunctionData2(ctx, binding_handle_method_call,
                                                  value.handle_methods[i].c_str(), 1, 0, 2, fdata);
                JS_FreeValue(ctx, mname);
                if (JS_IsException(fn) ||
                    JS_DefinePropertyValueStr(ctx, stub, value.handle_methods[i].c_str(), fn,
                                              JS_PROP_ENUMERABLE) < 0) {
                    if (JS_IsException(fn)) {
                        JSValue exc = JS_GetException(ctx);
                        JS_FreeValue(ctx, exc);
                    }
                    ok = false;
                    break;
                }
            }

            // Explicit .dispose(), [Symbol.dispose](), and [Symbol.asyncDispose]().
            if (ok) {
                JSValue sync_disp = JS_NewCFunctionData2(ctx, binding_handle_dispose_call,
                                                         "dispose", 0, 0, 1, &id_js);
                JSValue async_disp = JS_NewCFunctionData2(ctx, binding_handle_dispose_call,
                                                          "asyncDispose", 0, 1, 1, &id_js);
                if (JS_IsException(sync_disp) || JS_IsException(async_disp)) {
                    JS_FreeValue(ctx, sync_disp);
                    JS_FreeValue(ctx, async_disp);
                    ok = false;
                } else {
                    if (JS_DefinePropertyValueStr(ctx, stub, "dispose", JS_DupValue(ctx, sync_disp),
                                                  0) < 0) {
                        ok = false;
                    }
                    if (ok && JS_IsSymbol(self->user_binding_intrinsics_.symbol_dispose)) {
                        JSAtom sym_atom =
                            JS_ValueToAtom(ctx, self->user_binding_intrinsics_.symbol_dispose);
                        if (sym_atom != JS_ATOM_NULL) {
                            if (JS_DefinePropertyValue(ctx, stub, sym_atom,
                                                       JS_DupValue(ctx, sync_disp), 0) < 0) {
                                ok = false;
                            }
                            JS_FreeAtom(ctx, sym_atom);
                        }
                    }
                    if (ok && JS_IsSymbol(self->user_binding_intrinsics_.symbol_async_dispose)) {
                        JSAtom sym_atom = JS_ValueToAtom(
                            ctx, self->user_binding_intrinsics_.symbol_async_dispose);
                        if (sym_atom != JS_ATOM_NULL) {
                            if (JS_DefinePropertyValue(ctx, stub, sym_atom,
                                                       JS_DupValue(ctx, async_disp), 0) < 0) {
                                ok = false;
                            }
                            JS_FreeAtom(ctx, sym_atom);
                        }
                    }
                    JS_FreeValue(ctx, sync_disp);
                    JS_FreeValue(ctx, async_disp);
                }
            }
            JS_FreeValue(ctx, id_js);
            if (!ok || JS_FreezeObject(ctx, stub) < 0) {
                JS_FreeValue(ctx, stub);
                return JS_ThrowInternalError(ctx, "failed to build RpcHandleStub");
            }
            return stub;
        }

        return JS_ThrowInternalError(ctx, "unsupported binding proxy kind");
    }

    bool prepare_opened_proxies(BindingCloneContext& cctx, std::string* error = NULL) {
        if (cctx.consume_batch.empty()) {
            return true;
        }
        const BindingJsBridge* bridge = (cctx.side == capsid::BindingStreamSide::kUser)
                                            ? &user_binding_bridge_
                                            : (cctx.table_index < binding_tables_.size()
                                                   ? &binding_tables_[cctx.table_index].js_bridge
                                                   : NULL);
        if (bridge == NULL) {
            if (error != NULL) {
                *error = "HTTP body consumption prepare bridge missing";
            }
            return false;
        }
        return cctx.consume_batch.prepare(bridge->prepare_http_body_consume_plan, error);
    }

    bool commit_opened_proxies(BindingCloneContext& cctx, std::string* error = NULL) {
        if (cctx.consume_batch.empty()) {
            cctx.consume_batch.reset();
            return true;
        }
        const BindingJsBridge* bridge = (cctx.side == capsid::BindingStreamSide::kUser)
                                            ? &user_binding_bridge_
                                            : (cctx.table_index < binding_tables_.size()
                                                   ? &binding_tables_[cctx.table_index].js_bridge
                                                   : NULL);
        if (bridge == NULL) {
            cctx.consume_batch.reset();
            if (error != NULL) {
                *error = "HTTP body consumption commit bridge missing";
            }
            return false;
        }
        return cctx.consume_batch.commit(bridge->apply_http_body_consume_plan, error);
    }

    void rollback_opened_proxies(BindingCloneContext& cctx) {
        cctx.consume_batch.reset();
        if (cctx.reserved_bytes > 0) {
            binding_ledger_.release_bytes(cctx.request_id, cctx.binding_id, cctx.reserved_bytes);
            cctx.reserved_bytes = 0;
        }
        for (size_t i = 0; i < cctx.opened_streams.size(); ++i) {
            teardown_binding_stream(cctx.opened_streams[i], true, true);
        }
        cctx.opened_streams.clear();
        for (size_t i = 0; i < cctx.opened_signals.size(); ++i) {
            teardown_signal_bridge(cctx.opened_signals[i]);
        }
        cctx.opened_signals.clear();
        for (size_t i = 0; i < cctx.opened_handles.size(); ++i) {
            dispose_binding_handle_now(cctx.opened_handles[i], true);
        }
        cctx.opened_handles.clear();
    }

    void teardown_unmaterialized_streams_in_value(const capsid::NeutralValue& value) {
        if (value.kind == capsid::NeutralValue::Kind::kReadableStreamProxy ||
            value.kind == capsid::NeutralValue::Kind::kWritableStreamProxy) {
            teardown_binding_stream(value.stream_id, true);
            return;
        }
        if (value.kind == capsid::NeutralValue::Kind::kRpcHandleProxy) {
            dispose_binding_handle_now(value.handle_id, true);
            return;
        }
        if (value.kind == capsid::NeutralValue::Kind::kRequestProxy) {
            if (value.request.body_kind == 2 && value.request.body_stream_id != 0) {
                teardown_binding_stream(value.request.body_stream_id, true);
            }
            if (value.request.signal_bridge_id != 0) {
                teardown_signal_bridge(value.request.signal_bridge_id);
            }
            return;
        }
        if (value.kind == capsid::NeutralValue::Kind::kResponseProxy) {
            if (value.response.body_kind == 2 && value.response.body_stream_id != 0) {
                teardown_binding_stream(value.response.body_stream_id, true);
            }
            return;
        }
        if (value.kind == capsid::NeutralValue::Kind::kArray) {
            for (size_t i = 0; i < value.array.size(); ++i) {
                teardown_unmaterialized_streams_in_value(value.array[i]);
            }
        } else if (value.kind == capsid::NeutralValue::Kind::kObject) {
            for (size_t i = 0; i < value.object.size(); ++i) {
                teardown_unmaterialized_streams_in_value(value.object[i].second);
            }
        }
    }

    static size_t binding_stream_frames_for_bytes(size_t bytes) {
        if (bytes == 0) {
            return 1;
        }
        return (bytes + capsid::kBindingStreamMaxChunkBytes - 1) /
               capsid::kBindingStreamMaxChunkBytes;
    }

    static void split_staged_byte_blocks(const uint8_t* ptr, size_t len,
                                         std::deque<StagedByteBlock>* out) {
        out->clear();
        if (ptr == NULL || len == 0) {
            return;
        }
        size_t pos = 0;
        while (pos < len) {
            const size_t piece = (std::min)(len - pos, capsid::kBindingStreamMaxChunkBytes);
            StagedByteBlock blk;
            blk.data.reset(new std::vector<std::uint8_t>(ptr + pos, ptr + pos + piece));
            blk.offset = 0;
            out->push_back(std::move(blk));
            pos += piece;
        }
    }

    // ReadableStream producer callbacks
    static JSValue on_binding_readable_chunk(JSContext* ctx, JSValueConst, int argc,
                                             JSValueConst* argv, int, JSValueConst* func_data) {
        WorkerRuntime* self = g_worker;
        uint64_t stream_id = 0;
        if (self == NULL || func_data == NULL ||
            !capsid::binding_call_id_from_js(ctx, func_data[0], &stream_id)) {
            return JS_UNDEFINED;
        }
        capsid::BindingStreamRecord* rec = self->binding_streams_.find(stream_id);
        auto ep_it = self->active_binding_streams_.find(stream_id);
        if (rec == NULL || ep_it == self->active_binding_streams_.end()) {
            return JS_UNDEFINED;
        }
        rec->producer_pull_inflight = false;
        if (rec->state != capsid::BindingStreamState::kOpen) {
            self->schedule_stream_work(stream_id);
            return JS_UNDEFINED;
        }
        JSValueConst chunk = argc > 0 ? argv[0] : JS_UNDEFINED;
        const BindingJsBridge* bridge = self->stream_side_bridge(*rec, rec->producer_side);
        bool enqueued_ok = false;
        std::string err_msg;

        if (bridge != NULL && JS_IsFunction(ctx, bridge->extract_bytes)) {
            JSValue arg = JS_DupValue(ctx, chunk);
            JSValue bytes_val = JS_Call(ctx, bridge->extract_bytes, JS_UNDEFINED, 1, &arg);
            JS_FreeValue(ctx, arg);
            if (JS_IsException(bytes_val)) {
                JSValue exc = JS_GetException(ctx);
                JS_FreeValue(ctx, exc);
            } else if (!JS_IsNull(bytes_val) && !JS_IsUndefined(bytes_val)) {
                size_t len = 0;
                uint8_t* ptr = JS_GetUint8Array(ctx, &len, bytes_val);
                if (ptr != NULL || len == 0) {
                    if (len == 0) {
                        enqueued_ok =
                            self->binding_streams_.enqueue_bytes(stream_id, NULL, 0, &err_msg);
                    } else if (!ep_it->second.staged_read.active && len <= rec->credit_bytes &&
                               len <= capsid::kBindingStreamMaxChunkBytes) {
                        enqueued_ok =
                            self->binding_streams_.enqueue_bytes(stream_id, ptr, len, &err_msg);
                    } else if (!ep_it->second.staged_read.active) {
                        // F3 + F5: Stage oversized/over-credit chunks against
                        // the stream ceiling and 3-tier ledger BEFORE copying
                        // bytes natively; `advance_binding_stream` will slice
                        // strictly within `rec->credit_bytes`.
                        const size_t frames_needed = binding_stream_frames_for_bytes(len);
                        if (self->binding_streams_.stage_pending(stream_id, len, frames_needed,
                                                                 &err_msg)) {
                            PendingStreamRead& sr = ep_it->second.staged_read;
                            sr.active = true;
                            sr.staged.is_bytes = true;
                            split_staged_byte_blocks(ptr, len, &sr.staged.blocks);
                            sr.staged.accounted_bytes = len;
                            sr.staged.staged_frames_remaining = frames_needed;
                            enqueued_ok = true;
                        }
                    } else {
                        err_msg = "readable stream producer already has staged bytes";
                    }
                }
                JS_FreeValue(ctx, bytes_val);
                if (!enqueued_ok) {
                    self->binding_streams_.fail_from_producer(
                        stream_id, capsid::RemoteErrorInfo::make_error(
                                       err_msg.empty() ? "stream chunk failed" : err_msg));
                    self->schedule_stream_work(stream_id);
                    return JS_UNDEFINED;
                }
                self->schedule_stream_work(stream_id);
                return JS_UNDEFINED;
            } else {
                JS_FreeValue(ctx, bytes_val);
            }
        }

        // Non-byte chunk: structured clone as bounded NeutralValue.
        capsid::NeutralValue nv;
        if (!capsid::neutral_from_js(ctx, chunk, &nv, &err_msg)) {
            self->binding_streams_.fail_from_producer(
                stream_id, capsid::RemoteErrorInfo::make_type_error(
                               "stream chunk is not cloneable: " + err_msg));
        } else {
            const size_t raw_weight = capsid::estimate_neutral_value_bytes(nv);
            const size_t weight = raw_weight > 0 ? raw_weight : 1;
            if (weight > capsid::kBindingStreamMaxChunkBytes) {
                self->binding_streams_.fail_from_producer(
                    stream_id, capsid::RemoteErrorInfo::make_error(
                                   "binding stream chunk exceeds maximum frame size"));
            } else if (!ep_it->second.staged_read.active && weight <= rec->credit_bytes) {
                if (!self->binding_streams_.enqueue_value(stream_id, std::move(nv), weight,
                                                          &err_msg)) {
                    self->binding_streams_.fail_from_producer(
                        stream_id, capsid::RemoteErrorInfo::make_error(err_msg));
                }
            } else if (!ep_it->second.staged_read.active) {
                if (!self->binding_streams_.stage_pending(stream_id, weight, 1, &err_msg)) {
                    self->binding_streams_.fail_from_producer(
                        stream_id, capsid::RemoteErrorInfo::make_error(err_msg));
                } else {
                    PendingStreamRead& sr = ep_it->second.staged_read;
                    sr.active = true;
                    sr.staged.is_bytes = false;
                    sr.staged.value = std::move(nv);
                    sr.staged.accounted_bytes = weight;
                    sr.staged.staged_frames_remaining = 1;
                }
            } else {
                self->binding_streams_.fail_from_producer(
                    stream_id, capsid::RemoteErrorInfo::make_error(
                                   "readable stream producer already has staged chunk"));
            }
        }
        self->schedule_stream_work(stream_id);
        return JS_UNDEFINED;
    }

    static JSValue on_binding_readable_end(JSContext* ctx, JSValueConst, int, JSValueConst*, int,
                                           JSValueConst* func_data) {
        WorkerRuntime* self = g_worker;
        uint64_t stream_id = 0;
        if (self == NULL || func_data == NULL ||
            !capsid::binding_call_id_from_js(ctx, func_data[0], &stream_id)) {
            return JS_UNDEFINED;
        }
        capsid::BindingStreamRecord* rec = self->binding_streams_.find(stream_id);
        if (rec == NULL) {
            return JS_UNDEFINED;
        }
        rec->producer_pull_inflight = false;
        self->binding_streams_.enqueue_end(stream_id);
        self->schedule_stream_work(stream_id);
        return JS_UNDEFINED;
    }

    static JSValue on_binding_readable_error(JSContext* ctx, JSValueConst, int argc,
                                             JSValueConst* argv, int, JSValueConst* func_data) {
        WorkerRuntime* self = g_worker;
        uint64_t stream_id = 0;
        if (self == NULL || func_data == NULL ||
            !capsid::binding_call_id_from_js(ctx, func_data[0], &stream_id)) {
            return JS_UNDEFINED;
        }
        capsid::BindingStreamRecord* rec = self->binding_streams_.find(stream_id);
        if (rec == NULL) {
            return JS_UNDEFINED;
        }
        rec->producer_pull_inflight = false;
        capsid::RemoteErrorInfo info;
        capsid::capture_remote_error(ctx, argc > 0 ? argv[0] : JS_UNDEFINED,
                                     self->stream_side_intrinsics(*rec, rec->producer_side),
                                     "binding stream errored", &info);
        self->binding_streams_.fail_from_producer(stream_id, info);
        self->schedule_stream_work(stream_id);
        return JS_UNDEFINED;
    }

    // ReadableStream consumer proxy callbacks
    static JSValue js_binding_readable_pull(JSContext* ctx, JSValueConst, int, JSValueConst*, int,
                                            JSValueConst* func_data) {
        WorkerRuntime* self = g_worker;
        uint64_t stream_id = 0;
        if (self == NULL || func_data == NULL ||
            !capsid::binding_call_id_from_js(ctx, func_data[0], &stream_id)) {
            return resolved_undefined_promise(ctx);
        }
        capsid::BindingStreamRecord* rec = self->binding_streams_.find(stream_id);
        auto ep_it = self->active_binding_streams_.find(stream_id);
        if (rec == NULL || ep_it == self->active_binding_streams_.end()) {
            return resolved_undefined_promise(ctx);
        }
        JSValue rejection = JS_UNDEFINED;
        if (!self->verify_user_stream_owner(ctx, *rec, &rejection)) {
            return rejection;
        }
        JSValue resolving[2];
        JSValue promise = JS_NewPromiseCapability(ctx, resolving);
        if (JS_IsException(promise)) {
            return promise;
        }
        JS_FreeValue(ctx, ep_it->second.pull_resolve);
        JS_FreeValue(ctx, ep_it->second.pull_reject);
        ep_it->second.pull_resolve = resolving[0];
        ep_it->second.pull_reject = resolving[1];
        rec->consumer_waiting = true;
        self->schedule_stream_work(stream_id);
        return promise;
    }

    static JSValue js_binding_readable_cancel(JSContext* ctx, JSValueConst, int argc,
                                              JSValueConst* argv, int, JSValueConst* func_data) {
        WorkerRuntime* self = g_worker;
        uint64_t stream_id = 0;
        if (self == NULL || func_data == NULL ||
            !capsid::binding_call_id_from_js(ctx, func_data[0], &stream_id)) {
            return resolved_undefined_promise(ctx);
        }
        capsid::BindingStreamRecord* rec = self->binding_streams_.find(stream_id);
        auto ep_it = self->active_binding_streams_.find(stream_id);
        if (rec == NULL || ep_it == self->active_binding_streams_.end()) {
            return resolved_undefined_promise(ctx);
        }
        JSValue rejection = JS_UNDEFINED;
        if (!self->verify_user_stream_owner(ctx, *rec, &rejection)) {
            return rejection;
        }
        capsid::RemoteErrorInfo reason;
        capsid::capture_remote_error(ctx, argc > 0 ? argv[0] : JS_UNDEFINED,
                                     self->stream_side_intrinsics(*rec, rec->consumer_side),
                                     "stream canceled", &reason);
        self->binding_streams_.cancel_from_consumer(stream_id, reason);
        rec->consumer_waiting = false;
        settle_and_clear_promise(ctx, &ep_it->second.pull_resolve, &ep_it->second.pull_reject,
                                 false, JS_UNDEFINED);
        self->schedule_stream_work(stream_id);
        return resolved_undefined_promise(ctx);
    }

    // WritableStream producer proxy callbacks
    static JSValue js_binding_writable_write(JSContext* ctx, JSValueConst, int argc,
                                             JSValueConst* argv, int, JSValueConst* func_data) {
        WorkerRuntime* self = g_worker;
        uint64_t stream_id = 0;
        if (self == NULL || func_data == NULL ||
            !capsid::binding_call_id_from_js(ctx, func_data[0], &stream_id)) {
            return rejected_promise(ctx,
                                    capsid::materialize_remote_error(
                                        ctx,
                                        capsid::RemoteErrorInfo::make_dom_exception(
                                            "InvalidStateError", "binding writable stream closed"),
                                        NULL));
        }
        capsid::BindingStreamRecord* rec = self->binding_streams_.find(stream_id);
        auto ep_it = self->active_binding_streams_.find(stream_id);
        if (rec == NULL || ep_it == self->active_binding_streams_.end()) {
            return rejected_promise(
                ctx, capsid::materialize_remote_error(
                         ctx,
                         capsid::RemoteErrorInfo::make_dom_exception(
                             "InvalidStateError", "binding writable stream closed"),
                         ctx == self->ctx_ ? &self->user_binding_intrinsics_ : NULL));
        }
        JSValue rejection = JS_UNDEFINED;
        if (!self->verify_user_stream_owner(ctx, *rec, &rejection)) {
            return rejection;
        }
        const capsid::BindingRpcIntrinsics* intr =
            self->stream_side_intrinsics(*rec, rec->producer_side);
        if (rec->state != capsid::BindingStreamState::kOpen) {
            const capsid::RemoteErrorInfo err =
                rec->has_terminal_error
                    ? rec->terminal_error
                    : capsid::RemoteErrorInfo::make_dom_exception("InvalidStateError",
                                                                  "binding writable stream closed");
            return rejected_promise(ctx, capsid::materialize_remote_error(ctx, err, intr));
        }

        PendingStreamWrite pw;
        JSValueConst chunk = argc > 0 ? argv[0] : JS_UNDEFINED;
        const BindingJsBridge* bridge = self->stream_side_bridge(*rec, rec->producer_side);
        bool parsed_bytes = false;
        std::string stage_err;
        if (bridge != NULL && JS_IsFunction(ctx, bridge->extract_bytes)) {
            JSValue arg = JS_DupValue(ctx, chunk);
            JSValue bytes_val = JS_Call(ctx, bridge->extract_bytes, JS_UNDEFINED, 1, &arg);
            JS_FreeValue(ctx, arg);
            if (JS_IsException(bytes_val)) {
                JSValue exc = JS_GetException(ctx);
                JS_FreeValue(ctx, exc);
            } else if (!JS_IsNull(bytes_val) && !JS_IsUndefined(bytes_val)) {
                size_t len = 0;
                uint8_t* ptr = JS_GetUint8Array(ctx, &len, bytes_val);
                if (ptr != NULL || len == 0) {
                    // F3: Reserve staged bytes & frames against the 2 MiB
                    // per-stream cap and 3-tier ledger BEFORE allocating the
                    // native byte copy.
                    const size_t frames_needed = binding_stream_frames_for_bytes(len);
                    if (!self->binding_streams_.stage_pending(stream_id, len, frames_needed,
                                                              &stage_err)) {
                        JS_FreeValue(ctx, bytes_val);
                        return rejected_promise(
                            ctx, capsid::materialize_remote_error(
                                     ctx, capsid::RemoteErrorInfo::make_error(stage_err), intr));
                    }
                    pw.staged.is_bytes = true;
                    split_staged_byte_blocks(ptr, len, &pw.staged.blocks);
                    pw.staged.accounted_bytes = len;
                    pw.staged.staged_frames_remaining = frames_needed;
                    parsed_bytes = true;
                }
                JS_FreeValue(ctx, bytes_val);
            } else {
                JS_FreeValue(ctx, bytes_val);
            }
        }
        if (!parsed_bytes) {
            std::string clone_err;
            if (!capsid::neutral_from_js(ctx, chunk, &pw.staged.value, &clone_err)) {
                return rejected_promise(
                    ctx, capsid::materialize_remote_error(
                             ctx,
                             capsid::RemoteErrorInfo::make_type_error(
                                 "writable stream chunk is not cloneable: " + clone_err),
                             intr));
            }
            const size_t raw_weight = capsid::estimate_neutral_value_bytes(pw.staged.value);
            const size_t weight = raw_weight > 0 ? raw_weight : 1;
            if (weight > capsid::kBindingStreamMaxChunkBytes) {
                return rejected_promise(ctx,
                                        capsid::materialize_remote_error(
                                            ctx,
                                            capsid::RemoteErrorInfo::make_error(
                                                "binding stream chunk exceeds maximum frame size"),
                                            intr));
            }
            if (!self->binding_streams_.stage_pending(stream_id, weight, 1, &stage_err)) {
                return rejected_promise(
                    ctx, capsid::materialize_remote_error(
                             ctx, capsid::RemoteErrorInfo::make_error(stage_err), intr));
            }
            pw.staged.accounted_bytes = weight;
            pw.staged.staged_frames_remaining = 1;
        }

        JSValue resolving[2];
        JSValue promise = JS_NewPromiseCapability(ctx, resolving);
        if (JS_IsException(promise)) {
            self->binding_streams_.release_staged(stream_id, pw.staged.accounted_bytes,
                                                  pw.staged.staged_frames_remaining);
            return promise;
        }
        pw.resolve = resolving[0];
        pw.reject = resolving[1];
        ep_it->second.pending_writes.push_back(std::move(pw));
        self->schedule_stream_work(stream_id);
        return promise;
    }

    static JSValue js_binding_writable_close(JSContext* ctx, JSValueConst, int, JSValueConst*, int,
                                             JSValueConst* func_data) {
        WorkerRuntime* self = g_worker;
        uint64_t stream_id = 0;
        if (self == NULL || func_data == NULL ||
            !capsid::binding_call_id_from_js(ctx, func_data[0], &stream_id)) {
            return resolved_undefined_promise(ctx);
        }
        capsid::BindingStreamRecord* rec = self->binding_streams_.find(stream_id);
        auto ep_it = self->active_binding_streams_.find(stream_id);
        if (rec == NULL || ep_it == self->active_binding_streams_.end()) {
            return resolved_undefined_promise(ctx);
        }
        JSValue rejection = JS_UNDEFINED;
        if (!self->verify_user_stream_owner(ctx, *rec, &rejection)) {
            return rejection;
        }
        JSValue resolving[2];
        JSValue promise = JS_NewPromiseCapability(ctx, resolving);
        if (JS_IsException(promise)) {
            return promise;
        }
        JS_FreeValue(ctx, ep_it->second.close_resolve);
        JS_FreeValue(ctx, ep_it->second.close_reject);
        ep_it->second.close_resolve = resolving[0];
        ep_it->second.close_reject = resolving[1];
        ep_it->second.close_waiting = true;
        self->schedule_stream_work(stream_id);
        return promise;
    }

    static JSValue js_binding_writable_abort(JSContext* ctx, JSValueConst, int argc,
                                             JSValueConst* argv, int, JSValueConst* func_data) {
        WorkerRuntime* self = g_worker;
        uint64_t stream_id = 0;
        if (self == NULL || func_data == NULL ||
            !capsid::binding_call_id_from_js(ctx, func_data[0], &stream_id)) {
            return resolved_undefined_promise(ctx);
        }
        capsid::BindingStreamRecord* rec = self->binding_streams_.find(stream_id);
        if (rec == NULL) {
            return resolved_undefined_promise(ctx);
        }
        JSValue rejection = JS_UNDEFINED;
        if (!self->verify_user_stream_owner(ctx, *rec, &rejection)) {
            return rejection;
        }
        capsid::RemoteErrorInfo reason;
        capsid::capture_remote_error(ctx, argc > 0 ? argv[0] : JS_UNDEFINED,
                                     self->stream_side_intrinsics(*rec, rec->producer_side),
                                     "writable stream aborted", &reason);
        self->binding_streams_.fail_from_producer(stream_id, reason);
        self->schedule_stream_work(stream_id);
        return resolved_undefined_promise(ctx);
    }

    // WritableStream consumer sink callbacks
    static JSValue on_binding_writable_write_done(JSContext* ctx, JSValueConst, int, JSValueConst*,
                                                  int, JSValueConst* func_data) {
        WorkerRuntime* self = g_worker;
        uint64_t stream_id = 0;
        if (self == NULL || func_data == NULL ||
            !capsid::binding_call_id_from_js(ctx, func_data[0], &stream_id)) {
            return JS_UNDEFINED;
        }
        auto ep_it = self->active_binding_streams_.find(stream_id);
        if (ep_it == self->active_binding_streams_.end()) {
            return JS_UNDEFINED;
        }
        ep_it->second.sink_write_inflight = false;
        const size_t drained = ep_it->second.last_sink_write_bytes;
        ep_it->second.last_sink_write_bytes = 0;
        if (drained > 0) {
            self->binding_streams_.grant_credit(stream_id, drained);
        }
        self->schedule_stream_work(stream_id);
        return JS_UNDEFINED;
    }

    static JSValue on_binding_writable_write_err(JSContext* ctx, JSValueConst, int argc,
                                                 JSValueConst* argv, int, JSValueConst* func_data) {
        WorkerRuntime* self = g_worker;
        uint64_t stream_id = 0;
        if (self == NULL || func_data == NULL ||
            !capsid::binding_call_id_from_js(ctx, func_data[0], &stream_id)) {
            return JS_UNDEFINED;
        }
        capsid::BindingStreamRecord* rec = self->binding_streams_.find(stream_id);
        auto ep_it = self->active_binding_streams_.find(stream_id);
        if (rec == NULL || ep_it == self->active_binding_streams_.end()) {
            return JS_UNDEFINED;
        }
        ep_it->second.sink_write_inflight = false;
        capsid::RemoteErrorInfo err;
        capsid::capture_remote_error(ctx, argc > 0 ? argv[0] : JS_UNDEFINED,
                                     self->stream_side_intrinsics(*rec, rec->consumer_side),
                                     "writable sink write failed", &err);
        self->binding_streams_.cancel_from_consumer(stream_id, err);
        self->schedule_stream_work(stream_id);
        return JS_UNDEFINED;
    }

    static JSValue on_binding_writable_close_done(JSContext* ctx, JSValueConst, int, JSValueConst*,
                                                  int, JSValueConst* func_data) {
        WorkerRuntime* self = g_worker;
        uint64_t stream_id = 0;
        if (self == NULL || func_data == NULL ||
            !capsid::binding_call_id_from_js(ctx, func_data[0], &stream_id)) {
            return JS_UNDEFINED;
        }
        capsid::BindingStreamRecord* rec = self->binding_streams_.find(stream_id);
        auto ep_it = self->active_binding_streams_.find(stream_id);
        if (rec == NULL || ep_it == self->active_binding_streams_.end()) {
            return JS_UNDEFINED;
        }
        ep_it->second.sink_close_inflight = false;
        JSContext* producer_ctx = self->stream_side_ctx(*rec, rec->producer_side);
        if (producer_ctx != NULL) {
            self->run_in_stream_side(rec->producer_side, rec->owner_binding_id,
                                     rec->owner_request_id, rec->owner_generation, [&]() {
                                         settle_and_clear_promise(
                                             producer_ctx, &ep_it->second.close_resolve,
                                             &ep_it->second.close_reject, false, JS_UNDEFINED);
                                     });
        }
        self->teardown_binding_stream(stream_id, false);
        return JS_UNDEFINED;
    }

    static JSValue on_binding_writable_close_err(JSContext* ctx, JSValueConst, int argc,
                                                 JSValueConst* argv, int, JSValueConst* func_data) {
        WorkerRuntime* self = g_worker;
        uint64_t stream_id = 0;
        if (self == NULL || func_data == NULL ||
            !capsid::binding_call_id_from_js(ctx, func_data[0], &stream_id)) {
            return JS_UNDEFINED;
        }
        capsid::BindingStreamRecord* rec = self->binding_streams_.find(stream_id);
        auto ep_it = self->active_binding_streams_.find(stream_id);
        if (rec == NULL || ep_it == self->active_binding_streams_.end()) {
            return JS_UNDEFINED;
        }
        ep_it->second.sink_close_inflight = false;
        capsid::RemoteErrorInfo err;
        capsid::capture_remote_error(ctx, argc > 0 ? argv[0] : JS_UNDEFINED,
                                     self->stream_side_intrinsics(*rec, rec->consumer_side),
                                     "writable sink close failed", &err);
        JSContext* producer_ctx = self->stream_side_ctx(*rec, rec->producer_side);
        if (producer_ctx != NULL) {
            JSValue mat = capsid::materialize_remote_error(
                producer_ctx, err, self->stream_side_intrinsics(*rec, rec->producer_side));
            self->run_in_stream_side(rec->producer_side, rec->owner_binding_id,
                                     rec->owner_request_id, rec->owner_generation, [&]() {
                                         settle_and_clear_promise(
                                             producer_ctx, &ep_it->second.close_resolve,
                                             &ep_it->second.close_reject, true, mat);
                                     });
            JS_FreeValue(producer_ctx, mat);
        }
        self->teardown_binding_stream(stream_id, false);
        return JS_UNDEFINED;
    }

    bool pump_binding_streams(size_t* control_budget) {
        if (control_budget == NULL) {
            return false;
        }
        while (*control_budget > 0 && !stream_work_queue_.empty() && !shutting_down_) {
            --(*control_budget);
            const uint64_t stream_id = stream_work_queue_.front();
            stream_work_queue_.pop_front();
            stream_work_set_.erase(stream_id);
            advance_binding_stream(stream_id);
        }
        return !stream_work_queue_.empty() && !shutting_down_;
    }

    void advance_binding_stream(uint64_t stream_id) {
        capsid::BindingStreamRecord* rec = binding_streams_.find(stream_id);
        auto ep_it = active_binding_streams_.find(stream_id);
        if (rec == NULL || ep_it == active_binding_streams_.end()) {
            return;
        }
        ActiveBindingStream& ep = ep_it->second;
        JSContext* producer_ctx = stream_side_ctx(*rec, rec->producer_side);
        JSContext* consumer_ctx = stream_side_ctx(*rec, rec->consumer_side);
        if (producer_ctx == NULL || consumer_ctx == NULL) {
            teardown_binding_stream(stream_id, false);
            return;
        }

        if (rec->kind == capsid::BindingStreamKind::kReadable) {
            if (rec->state == capsid::BindingStreamState::kCanceled) {
                teardown_binding_stream(stream_id, true);
                return;
            }
            auto admit_staged_read = [&]() {
                if (rec == NULL || ep_it == active_binding_streams_.end()) {
                    return;
                }
                PendingStreamRead& sr = ep_it->second.staged_read;
                if (!sr.active || rec->state != capsid::BindingStreamState::kOpen) {
                    return;
                }
                std::string err_msg;
                const StagedAdmitStatus st =
                    admit_staged_chunk(stream_id, rec, &sr.staged, &err_msg);
                if (st == StagedAdmitStatus::kCompleted) {
                    sr = PendingStreamRead();
                } else if (st == StagedAdmitStatus::kError) {
                    sr = PendingStreamRead();
                    binding_streams_.fail_from_producer(
                        stream_id, capsid::RemoteErrorInfo::make_error(err_msg));
                }
            };

            // 0. Admit staged readable slices strictly within available credit.
            admit_staged_read();

            // 1. Deliver 1 frame to waiting consumer.
            if (rec->consumer_waiting && !rec->queue.empty() &&
                JS_IsObject(ep.readable_proxy_ctrl)) {
                capsid::BindingStreamFrame frame;
                if (binding_streams_.pop_frame(stream_id, &frame)) {
                    rec->consumer_waiting = false;
                    auto deliver = [&]() {
                        if (frame.type == capsid::BindingStreamFrame::Type::kBytes) {
                            JSValue chunk =
                                JS_NewUint8ArrayCopy(consumer_ctx, frame.data(), frame.size());
                            call_js_method_ignore(consumer_ctx, ep.readable_proxy_ctrl, "enqueue",
                                                  1, &chunk);
                            JS_FreeValue(consumer_ctx, chunk);
                            if (frame.credit_bytes > 0) {
                                binding_streams_.grant_credit(stream_id, frame.credit_bytes);
                            }
                            settle_and_clear_promise(consumer_ctx, &ep.pull_resolve,
                                                     &ep.pull_reject, false, JS_UNDEFINED);
                        } else if (frame.type == capsid::BindingStreamFrame::Type::kValue) {
                            JSValue chunk = capsid::neutral_to_js(consumer_ctx, frame.value);
                            if (JS_IsException(chunk)) {
                                JSValue exc = JS_GetException(consumer_ctx);
                                call_js_method_ignore(consumer_ctx, ep.readable_proxy_ctrl, "error",
                                                      1, &exc);
                                JS_FreeValue(consumer_ctx, exc);
                            } else {
                                call_js_method_ignore(consumer_ctx, ep.readable_proxy_ctrl,
                                                      "enqueue", 1, &chunk);
                                JS_FreeValue(consumer_ctx, chunk);
                            }
                            if (frame.credit_bytes > 0) {
                                binding_streams_.grant_credit(stream_id, frame.credit_bytes);
                            }
                            settle_and_clear_promise(consumer_ctx, &ep.pull_resolve,
                                                     &ep.pull_reject, false, JS_UNDEFINED);
                        } else if (frame.type == capsid::BindingStreamFrame::Type::kEnd) {
                            call_js_method_ignore(consumer_ctx, ep.readable_proxy_ctrl, "close", 0,
                                                  NULL);
                            settle_and_clear_promise(consumer_ctx, &ep.pull_resolve,
                                                     &ep.pull_reject, false, JS_UNDEFINED);
                        } else if (frame.type == capsid::BindingStreamFrame::Type::kError) {
                            JSValue err = capsid::materialize_remote_error(
                                consumer_ctx, frame.error,
                                stream_side_intrinsics(*rec, rec->consumer_side));
                            call_js_method_ignore(consumer_ctx, ep.readable_proxy_ctrl, "error", 1,
                                                  &err);
                            JS_FreeValue(consumer_ctx, err);
                            settle_and_clear_promise(consumer_ctx, &ep.pull_resolve,
                                                     &ep.pull_reject, false, JS_UNDEFINED);
                        }
                    };
                    run_in_stream_side(rec->consumer_side, rec->owner_binding_id,
                                       rec->owner_request_id, rec->owner_generation, deliver);
                    if (frame.type == capsid::BindingStreamFrame::Type::kEnd ||
                        frame.type == capsid::BindingStreamFrame::Type::kError) {
                        teardown_binding_stream(stream_id, false);
                        return;
                    }
                }
            }
            // Re-lookup in case consumer callback mutated stream state.
            rec = binding_streams_.find(stream_id);
            ep_it = active_binding_streams_.find(stream_id);
            if (rec == NULL || ep_it == active_binding_streams_.end()) {
                return;
            }
            // Admit next slice immediately if delivery replenished credit.
            admit_staged_read();
            if (rec->state == capsid::BindingStreamState::kErrored && !rec->queue.empty() &&
                rec->consumer_waiting) {
                schedule_stream_work(stream_id);
                return;
            }
            // 2. Pull next chunk from producer ONLY when no staged read remains
            // and credit > 0.
            if (rec->state == capsid::BindingStreamState::kOpen &&
                !ep_it->second.staged_read.active && rec->credit_bytes > 0 &&
                !rec->producer_pull_inflight &&
                (rec->queued_frames + rec->staged_frames) < capsid::kBindingStreamMaxQueuedFrames &&
                JS_IsObject(ep_it->second.readable_source)) {
                rec->producer_pull_inflight = true;
                run_in_stream_side(rec->producer_side, rec->owner_binding_id, rec->owner_request_id,
                                   rec->owner_generation, [&]() {
                                       call_js_method_ignore(producer_ctx,
                                                             ep_it->second.readable_source, "pull",
                                                             0, NULL);
                                   });
            }
            return;
        }

        // WritableStream state machine
        if (rec->state == capsid::BindingStreamState::kCanceled ||
            rec->state == capsid::BindingStreamState::kErrored) {
            teardown_binding_stream(stream_id, true);
            return;
        }

        // 1. Admit backpressured staged producer writes strictly within
        // `rec->credit_bytes` (F3 + F5). Large chunks slice progressively
        // across credit refills without double-charging the 3-tier ledger.
        while (!ep_it->second.pending_writes.empty() &&
               rec->state == capsid::BindingStreamState::kOpen && rec->credit_bytes > 0) {
            PendingStreamWrite& pw = ep_it->second.pending_writes.front();
            std::string err_msg;
            const StagedAdmitStatus st = admit_staged_chunk(stream_id, rec, &pw.staged, &err_msg);
            if (st == StagedAdmitStatus::kBlocked) {
                break;
            }
            const bool ok = (st == StagedAdmitStatus::kCompleted);
            PendingStreamWrite done_pw = std::move(ep_it->second.pending_writes.front());
            ep_it->second.pending_writes.pop_front();
            auto settle_pw = [&]() {
                if (ok) {
                    settle_and_clear_promise(producer_ctx, &done_pw.resolve, &done_pw.reject, false,
                                             JS_UNDEFINED);
                } else {
                    JSValue err = capsid::materialize_remote_error(
                        producer_ctx, capsid::RemoteErrorInfo::make_error(err_msg),
                        stream_side_intrinsics(*rec, rec->producer_side));
                    settle_and_clear_promise(producer_ctx, &done_pw.resolve, &done_pw.reject, true,
                                             err);
                    JS_FreeValue(producer_ctx, err);
                }
            };
            run_in_stream_side(rec->producer_side, rec->owner_binding_id, rec->owner_request_id,
                               rec->owner_generation, settle_pw);
            if (!ok) {
                binding_streams_.fail_from_producer(stream_id,
                                                    capsid::RemoteErrorInfo::make_error(err_msg));
                teardown_binding_stream(stream_id, true);
                return;
            }
            rec = binding_streams_.find(stream_id);
            ep_it = active_binding_streams_.find(stream_id);
            if (rec == NULL || ep_it == active_binding_streams_.end()) {
                return;
            }
        }

        // 2. If producer called close() and all pending writes are admitted, enqueue END.
        if (ep_it->second.close_waiting && ep_it->second.pending_writes.empty() &&
            rec->state == capsid::BindingStreamState::kOpen) {
            binding_streams_.enqueue_end(stream_id);
        }

        // 3. Drive consumer sink write/close one frame at a time.
        if (!ep_it->second.sink_write_inflight && !ep_it->second.sink_close_inflight &&
            !rec->queue.empty() && JS_IsObject(ep_it->second.writable_sink)) {
            ActiveBindingStream& writable_ep = ep_it->second;
            capsid::BindingStreamFrame frame;
            if (binding_streams_.pop_frame(stream_id, &frame)) {
                auto drive_sink = [&]() {
                    if (frame.type == capsid::BindingStreamFrame::Type::kBytes) {
                        writable_ep.sink_write_inflight = true;
                        writable_ep.last_sink_write_bytes = frame.credit_bytes;
                        JSValue chunk =
                            JS_NewUint8ArrayCopy(consumer_ctx, frame.data(), frame.size());
                        JSValue args[3] = {chunk, writable_ep.on_write_done_cb,
                                           writable_ep.on_write_err_cb};
                        call_js_method_ignore(consumer_ctx, writable_ep.writable_sink, "write", 3,
                                              args);
                        JS_FreeValue(consumer_ctx, chunk);
                    } else if (frame.type == capsid::BindingStreamFrame::Type::kValue) {
                        writable_ep.sink_write_inflight = true;
                        writable_ep.last_sink_write_bytes = frame.credit_bytes;
                        JSValue chunk = capsid::neutral_to_js(consumer_ctx, frame.value);
                        JSValue args[3] = {chunk, writable_ep.on_write_done_cb,
                                           writable_ep.on_write_err_cb};
                        call_js_method_ignore(consumer_ctx, writable_ep.writable_sink, "write", 3,
                                              args);
                        JS_FreeValue(consumer_ctx, chunk);
                    } else if (frame.type == capsid::BindingStreamFrame::Type::kEnd) {
                        writable_ep.sink_close_inflight = true;
                        JSValue args[2] = {writable_ep.on_close_done_cb,
                                           writable_ep.on_close_err_cb};
                        call_js_method_ignore(consumer_ctx, writable_ep.writable_sink, "close", 2,
                                              args);
                    }
                };
                run_in_stream_side(rec->consumer_side, rec->owner_binding_id, rec->owner_request_id,
                                   rec->owner_generation, drive_sink);
            }
        }
    }

    void teardown_binding_stream(uint64_t stream_id, bool notify_endpoints,
                                 bool release_only = false) {
        capsid::BindingStreamRecord* rec_ptr = binding_streams_.find(stream_id);
        auto ep_it = active_binding_streams_.find(stream_id);
        if (rec_ptr == NULL && ep_it == active_binding_streams_.end()) {
            return;
        }
        capsid::BindingStreamRecord rec_copy;
        bool had_rec = false;
        if (rec_ptr != NULL) {
            rec_copy = *rec_ptr;
            had_rec = true;
        }
        ActiveBindingStream ep;
        bool had_ep = false;
        if (ep_it != active_binding_streams_.end()) {
            ep = std::move(ep_it->second);
            active_binding_streams_.erase(ep_it);
            had_ep = true;
        }
        binding_streams_.close_and_erase(stream_id);

        if (!had_rec || !had_ep) {
            return;
        }
        JSContext* producer_ctx = stream_side_ctx(rec_copy, rec_copy.producer_side);
        JSContext* consumer_ctx = stream_side_ctx(rec_copy, rec_copy.consumer_side);
        const capsid::RemoteErrorInfo reason =
            rec_copy.has_terminal_error ? rec_copy.terminal_error
                                        : capsid::RemoteErrorInfo::make_dom_exception(
                                              "AbortError", "binding stream was canceled");

        if (notify_endpoints && !shutting_down_) {
            if (producer_ctx != NULL) {
                auto notify_prod = [&]() {
                    if (release_only) {
                        if (JS_IsObject(ep.readable_source)) {
                            call_js_method_ignore(producer_ctx, ep.readable_source, "detach", 0,
                                                  NULL);
                        }
                        return;
                    }
                    JSValue err = capsid::materialize_remote_error(
                        producer_ctx, reason,
                        stream_side_intrinsics(rec_copy, rec_copy.producer_side));
                    if (JS_IsObject(ep.readable_source)) {
                        call_js_method_ignore(producer_ctx, ep.readable_source, "cancel", 1, &err);
                    }
                    if (JS_IsObject(ep.writable_proxy_ctrl)) {
                        call_js_method_ignore(producer_ctx, ep.writable_proxy_ctrl, "error", 1,
                                              &err);
                    }
                    while (!ep.pending_writes.empty()) {
                        PendingStreamWrite pw = std::move(ep.pending_writes.front());
                        ep.pending_writes.pop_front();
                        settle_and_clear_promise(producer_ctx, &pw.resolve, &pw.reject, true, err);
                    }
                    if (!JS_IsUndefined(ep.close_reject) || !JS_IsUndefined(ep.close_resolve)) {
                        settle_and_clear_promise(producer_ctx, &ep.close_resolve, &ep.close_reject,
                                                 true, err);
                    }
                    JS_FreeValue(producer_ctx, err);
                };
                run_in_stream_side(rec_copy.producer_side, rec_copy.owner_binding_id,
                                   rec_copy.owner_request_id, rec_copy.owner_generation,
                                   notify_prod);
            }
            if (consumer_ctx != NULL) {
                auto notify_cons = [&]() {
                    if (release_only) {
                        if (JS_IsObject(ep.writable_sink)) {
                            call_js_method_ignore(consumer_ctx, ep.writable_sink, "detach", 0,
                                                  NULL);
                        }
                        return;
                    }
                    JSValue err = capsid::materialize_remote_error(
                        consumer_ctx, reason,
                        stream_side_intrinsics(rec_copy, rec_copy.consumer_side));
                    if (JS_IsObject(ep.readable_proxy_ctrl)) {
                        call_js_method_ignore(consumer_ctx, ep.readable_proxy_ctrl, "error", 1,
                                              &err);
                    }
                    if (!JS_IsUndefined(ep.pull_resolve) || !JS_IsUndefined(ep.pull_reject)) {
                        settle_and_clear_promise(consumer_ctx, &ep.pull_resolve, &ep.pull_reject,
                                                 false, JS_UNDEFINED);
                    }
                    if (JS_IsObject(ep.writable_sink)) {
                        call_js_method_ignore(consumer_ctx, ep.writable_sink, "abort", 1, &err);
                    }
                    JS_FreeValue(consumer_ctx, err);
                };
                run_in_stream_side(rec_copy.consumer_side, rec_copy.owner_binding_id,
                                   rec_copy.owner_request_id, rec_copy.owner_generation,
                                   notify_cons);
            }
        }

        // Unconditionally free every JSValue owned in producer_ctx and consumer_ctx.
        if (producer_ctx != NULL) {
            JS_FreeValue(producer_ctx, ep.readable_source);
            JS_FreeValue(producer_ctx, ep.writable_proxy_ctrl);
            JS_FreeValue(producer_ctx, ep.on_chunk_cb);
            JS_FreeValue(producer_ctx, ep.on_end_cb);
            JS_FreeValue(producer_ctx, ep.on_error_cb);
            while (!ep.pending_writes.empty()) {
                JS_FreeValue(producer_ctx, ep.pending_writes.front().resolve);
                JS_FreeValue(producer_ctx, ep.pending_writes.front().reject);
                ep.pending_writes.pop_front();
            }
            JS_FreeValue(producer_ctx, ep.close_resolve);
            JS_FreeValue(producer_ctx, ep.close_reject);
        }
        if (consumer_ctx != NULL) {
            JS_FreeValue(consumer_ctx, ep.readable_proxy_ctrl);
            JS_FreeValue(consumer_ctx, ep.pull_resolve);
            JS_FreeValue(consumer_ctx, ep.pull_reject);
            JS_FreeValue(consumer_ctx, ep.writable_sink);
            JS_FreeValue(consumer_ctx, ep.on_write_done_cb);
            JS_FreeValue(consumer_ctx, ep.on_write_err_cb);
            JS_FreeValue(consumer_ctx, ep.on_close_done_cb);
            JS_FreeValue(consumer_ctx, ep.on_close_err_cb);
        }
    }

    void teardown_binding_streams_for_owner(uint64_t request_id, uint64_t owner_generation) {
        const std::vector<uint64_t> ids =
            binding_streams_.collect_for_owner(request_id, owner_generation);
        for (size_t i = 0; i < ids.size(); ++i) {
            teardown_binding_stream(ids[i], true);
        }
        std::vector<uint64_t> sig_ids;
        for (auto it = active_signal_bridges_.begin(); it != active_signal_bridges_.end(); ++it) {
            if (it->second.owner_request_id == request_id &&
                it->second.owner_generation == owner_generation) {
                sig_ids.push_back(it->first);
            }
        }
        for (size_t i = 0; i < sig_ids.size(); ++i) {
            teardown_signal_bridge(sig_ids[i]);
        }
    }

    void teardown_all_binding_streams_for_request(uint64_t request_id) {
        const std::vector<uint64_t> ids = binding_streams_.collect_for_request(request_id);
        for (size_t i = 0; i < ids.size(); ++i) {
            teardown_binding_stream(ids[i], true);
        }
        std::vector<uint64_t> sig_ids;
        for (auto it = active_signal_bridges_.begin(); it != active_signal_bridges_.end(); ++it) {
            if (it->second.owner_request_id == request_id) {
                sig_ids.push_back(it->first);
            }
        }
        for (size_t i = 0; i < sig_ids.size(); ++i) {
            teardown_signal_bridge(sig_ids[i]);
        }
    }

    void teardown_all_binding_streams() {
        const std::vector<uint64_t> ids = binding_streams_.collect_all();
        for (size_t i = 0; i < ids.size(); ++i) {
            teardown_binding_stream(ids[i], false);
        }
        stream_work_queue_.clear();
        stream_work_set_.clear();
        while (!active_signal_bridges_.empty()) {
            teardown_signal_bridge(active_signal_bridges_.begin()->first);
        }
        signal_work_queue_.clear();
    }

    static JSValue on_user_binding_call_abort(JSContext* ctx, JSValueConst this_val, int argc,
                                              JSValueConst* argv, int magic,
                                              JSValueConst* func_data) {
        (void)this_val;
        (void)argc;
        (void)argv;
        (void)magic;
        WorkerRuntime* self = g_worker;
        if (self == NULL || func_data == NULL) {
            return JS_UNDEFINED;
        }
        uint64_t call_id = 0;
        if (!capsid::binding_call_id_from_js(ctx, func_data[0], &call_id)) {
            return JS_UNDEFINED;
        }
        std::map<uint64_t, PendingBindingCall>::iterator found =
            self->pending_binding_calls_.find(call_id);
        if (found == self->pending_binding_calls_.end()) {
            return JS_UNDEFINED;
        }
        PendingBindingCall& call = found->second;
        if (call.state == BindingCallState::kSettled ||
            call.state == BindingCallState::kCanceling) {
            return JS_UNDEFINED;
        }

        JSValue user_reason = JS_UNDEFINED;
        if (!JS_IsUndefined(call.user_signal)) {
            capsid::binding_signal_read_reason(ctx, call.user_signal,
                                               &self->user_binding_intrinsics_, &user_reason);
        }
        if (JS_IsUndefined(user_reason)) {
            user_reason =
                capsid::materialize_remote_error(ctx,
                                                 capsid::RemoteErrorInfo::make_dom_exception(
                                                     "AbortError", "The operation was aborted"),
                                                 &self->user_binding_intrinsics_);
        }
        capsid::capture_abort_reason(ctx, user_reason, &self->user_binding_intrinsics_,
                                     &call.cancel_reason);

        if (!JS_IsUndefined(call.user_reject)) {
            JSValue settle = JS_Call(ctx, call.user_reject, JS_UNDEFINED, 1, &user_reason);
            if (JS_IsException(settle)) {
                JSValue exc = JS_GetException(ctx);
                JS_FreeValue(ctx, exc);
            }
            JS_FreeValue(ctx, settle);
            JS_FreeValue(ctx, call.user_resolve);
            call.user_resolve = JS_UNDEFINED;
            JS_FreeValue(ctx, call.user_reject);
            call.user_reject = JS_UNDEFINED;
        }
        JS_FreeValue(ctx, user_reason);

        if (call.state == BindingCallState::kQueued) {
            self->binding_scheduler_.cancel_call(call.table_index, call_id);
            self->finish_binding_call(found);
            return JS_UNDEFINED;
        }

        if (!self->binding_scheduler_.in_turn()) {
            self->abort_binding_controller(call, true);
            self->finish_binding_call(found);
            return JS_UNDEFINED;
        }

        // Reentrancy guard active: defer Binding-side abort to the next turn.
        if (call.call_scope) {
            call.call_scope->cancelled = true;
        }
        call.state = BindingCallState::kCanceling;
        self->binding_scheduler_.enqueue_control(call_id);
        return JS_UNDEFINED;
    }

    static JSValue binding_fulfilled(JSContext* ctx, JSValueConst this_val, int argc,
                                     JSValueConst* argv, int magic, JSValueConst* func_data) {
        (void)this_val;
        (void)magic;
        WorkerRuntime* self = g_worker;
        if (self == NULL || func_data == NULL) {
            return JS_UNDEFINED;
        }
        uint64_t call_id = 0;
        if (!capsid::binding_call_id_from_js(ctx, func_data[0], &call_id)) {
            return JS_UNDEFINED;
        }
        std::map<uint64_t, PendingBindingCall>::iterator found =
            self->pending_binding_calls_.find(call_id);
        if (found == self->pending_binding_calls_.end() ||
            found->second.state != BindingCallState::kDispatched) {
            self->dispose_late_binding_result(ctx, argc > 0 ? argv[0] : JS_UNDEFINED);
            return JS_UNDEFINED;
        }
        PendingBindingCall& call = found->second;
        JS_FreeValue(ctx, call.binding_result);
        call.binding_result = argc > 0 ? JS_DupValue(ctx, argv[0]) : JS_UNDEFINED;
        call.has_binding_error = false;
        call.state = BindingCallState::kSettled;
        self->binding_scheduler_.enqueue_result(call_id);
        return JS_UNDEFINED;
    }

    static JSValue binding_rejected(JSContext* ctx, JSValueConst this_val, int argc,
                                    JSValueConst* argv, int magic, JSValueConst* func_data) {
        (void)this_val;
        (void)magic;
        WorkerRuntime* self = g_worker;
        if (self == NULL || func_data == NULL) {
            return JS_UNDEFINED;
        }
        uint64_t call_id = 0;
        if (!capsid::binding_call_id_from_js(ctx, func_data[0], &call_id)) {
            return JS_UNDEFINED;
        }
        std::map<uint64_t, PendingBindingCall>::iterator found =
            self->pending_binding_calls_.find(call_id);
        if (found == self->pending_binding_calls_.end() ||
            found->second.state != BindingCallState::kDispatched) {
            return JS_UNDEFINED;
        }
        PendingBindingCall& call = found->second;
        const capsid::BindingRpcIntrinsics* intrinsics =
            call.table_index < self->binding_tables_.size()
                ? &self->binding_tables_[call.table_index].intrinsics
                : NULL;
        capsid::capture_remote_error(ctx, argc > 0 ? argv[0] : JS_UNDEFINED, intrinsics,
                                     "binding call failed", &call.binding_error);
        call.has_binding_error = true;
        JS_FreeValue(ctx, call.binding_result);
        call.binding_result = JS_UNDEFINED;
        call.state = BindingCallState::kSettled;
        self->binding_scheduler_.enqueue_result(call_id);
        return JS_UNDEFINED;
    }

    // Takes ownership of `error`. Only a live dispatched call may enter the
    // result queue; cancellation erases the table entry, so a late Promise
    // reaction is an idempotent no-op.
    void settle_binding_call_error(uint64_t call_id, const BindingRuntimeMethodTable& table,
                                   JSValue error) {
        JSContext* ctx = table.ctx;
        std::map<uint64_t, PendingBindingCall>::iterator found =
            pending_binding_calls_.find(call_id);
        if (found == pending_binding_calls_.end() ||
            found->second.state != BindingCallState::kDispatched) {
            JS_FreeValue(ctx, error);
            return;
        }
        PendingBindingCall& call = found->second;
        capsid::capture_remote_error(ctx, error, &table.intrinsics, "binding call failed",
                                     &call.binding_error);
        JS_FreeValue(ctx, error);
        call.has_binding_error = true;
        JS_FreeValue(ctx, call.binding_result);
        call.binding_result = JS_UNDEFINED;
        call.state = BindingCallState::kSettled;
        binding_scheduler_.enqueue_result(call_id);
    }

    JSValue take_binding_exception(const BindingRuntimeMethodTable& table, const char* fallback) {
        JSContext* ctx = table.ctx;
        JSValue exception = JS_GetException(ctx);
        if (!JS_IsUndefined(exception) && !JS_IsNull(exception)) {
            return exception;
        }
        JS_FreeValue(ctx, exception);
        JSValue error = JS_NewError(ctx);
        JS_DefinePropertyValueStr(ctx, error, "message", JS_NewString(ctx, fallback),
                                  JS_PROP_C_W_E);
        return error;
    }

    // Binding RPC v2 (M4A/F10/R5): fair single-turn scheduler entry point
    // invoked by BindingScheduler::on_check (immediate wake) or
    // deadline_timer_callback. ALL six control-plane stages (including per-call
    // timeout expirations and stale-entry dequeues) share one bounded per-turn
    // `control_budget` (32) via `BindingScheduler::run_control_stages` with a
    // rotating start cursor so control backlogs defer cleanly across turns
    // while ordinary RPC dispatch/results proceed in the current turn.
    static bool stage_expire_binding_calls(size_t* budget, void* opaque) {
        return static_cast<WorkerRuntime*>(opaque)->expire_binding_calls(budget);
    }
    static bool stage_expire_binding_handles(size_t* budget, void* opaque) {
        return static_cast<WorkerRuntime*>(opaque)->expire_binding_handles(budget);
    }
    static bool stage_pump_binding_control_frames(size_t* budget, void* opaque) {
        return static_cast<WorkerRuntime*>(opaque)->pump_binding_control_frames(budget);
    }
    static bool stage_pump_binding_signal_bridges(size_t* budget, void* opaque) {
        return static_cast<WorkerRuntime*>(opaque)->pump_binding_signal_bridges(budget);
    }
    static bool stage_pump_binding_handle_disposals(size_t* budget, void* opaque) {
        return static_cast<WorkerRuntime*>(opaque)->pump_binding_handle_disposals(budget);
    }
    static bool stage_pump_binding_streams(size_t* budget, void* opaque) {
        return static_cast<WorkerRuntime*>(opaque)->pump_binding_streams(budget);
    }

    static void binding_scheduler_turn(void* opaque) {
        WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
        if (self == NULL || self->shutting_down_ || self->binding_tables_.empty()) {
            return;
        }
        static const capsid::BindingScheduler::ControlStageCallback kStages[6] = {
            stage_expire_binding_calls,          stage_expire_binding_handles,
            stage_pump_binding_control_frames,   stage_pump_binding_signal_bridges,
            stage_pump_binding_handle_disposals, stage_pump_binding_streams,
        };
        self->binding_scheduler_.run_control_stages(kStages, 6, self);
        if (!self->shutting_down_) {
            self->pump_binding_calls();
            self->pump_binding_results();
        }
        self->flush_all_unscoped_binding_user_timing();
    }

    bool has_expired_binding_call(uint64_t now) const {
        for (std::map<uint64_t, PendingBindingCall>::const_iterator it =
                 pending_binding_calls_.begin();
             it != pending_binding_calls_.end(); ++it) {
            const PendingBindingCall& call = it->second;
            if (call.has_custom_timeout && call.deadline_ns != 0 && now >= call.deadline_ns &&
                call.state != BindingCallState::kCanceling &&
                call.state != BindingCallState::kSettled) {
                return true;
            }
        }
        return false;
    }

    void expire_single_binding_call(std::map<uint64_t, PendingBindingCall>::iterator found,
                                    bool cancel_from_scheduler) {
        if (found == pending_binding_calls_.end()) {
            return;
        }
        PendingBindingCall& call = found->second;
        if (cancel_from_scheduler && call.state == BindingCallState::kQueued) {
            binding_scheduler_.cancel_call(call.table_index, found->first);
        }
        call.cancel_reason.kind = capsid::BindingAbortReason::Kind::kRemoteError;
        call.cancel_reason.error =
            capsid::RemoteErrorInfo::make_dom_exception("TimeoutError", "binding call timed out");
        if (call.state == BindingCallState::kDispatched) {
            abort_binding_controller(call, true);
        }
        if (!JS_IsUndefined(call.user_reject)) {
            UserRequestTokenGuard token_guard(this, call.request_id, call.owner_generation);
            JSValue error = capsid::materialize_remote_error(ctx_, call.cancel_reason.error,
                                                             &user_binding_intrinsics_);
            JSValue settle = JS_Call(ctx_, call.user_reject, JS_UNDEFINED, 1, &error);
            if (JS_IsException(settle)) {
                JSValue exc = JS_GetException(ctx_);
                JS_FreeValue(ctx_, exc);
            }
            JS_FreeValue(ctx_, settle);
            JS_FreeValue(ctx_, error);
        }
        finish_binding_call(found);
    }

    // Cancels up to `*control_budget` calls whose per-call `timeoutMs` deadline
    // has elapsed with a structured TimeoutError DOMException without aborting
    // the parent request. Returns true if additional expired calls remain for
    // the next scheduler turn.
    bool expire_binding_calls(size_t* control_budget) {
        if (pending_binding_calls_.empty() || control_budget == NULL) {
            return false;
        }
        const uint64_t now = uv_hrtime();
        bool more_expired = false;
        for (std::map<uint64_t, PendingBindingCall>::iterator it = pending_binding_calls_.begin();
             it != pending_binding_calls_.end() && !shutting_down_;) {
            PendingBindingCall& call = it->second;
            if (!call.has_custom_timeout ||
                !capsid::is_binding_call_expired(now, call.deadline_ns) ||
                call.state == BindingCallState::kCanceling ||
                call.state == BindingCallState::kSettled) {
                ++it;
                continue;
            }
            if (*control_budget == 0) {
                more_expired = true;
                break;
            }
            --(*control_budget);
            std::map<uint64_t, PendingBindingCall>::iterator doomed = it++;
            expire_single_binding_call(doomed, true);
        }
        return more_expired && !shutting_down_;
    }

    bool pump_binding_control_frames(size_t* control_budget) {
        if (control_budget == NULL) {
            return false;
        }
        while (*control_budget > 0 && !shutting_down_) {
            uint64_t item_id = 0;
            if (!binding_scheduler_.pop_next_control(&item_id)) {
                break;
            }
            --(*control_budget);
            std::map<uint64_t, PendingBindingCall>::iterator found =
                pending_binding_calls_.find(item_id);
            if (found == pending_binding_calls_.end() ||
                found->second.state != BindingCallState::kCanceling) {
                continue;
            }
            abort_binding_controller(found->second, true);
            finish_binding_call(found);
        }
        return binding_scheduler_.pending_controls() > 0 && !shutting_down_;
    }

    // Dispatches up to `max_dispatches_per_turn` queued calls round-robin
    // across Binding runtimes on the worker's single thread.
    void pump_binding_calls() {
        if (binding_tables_.empty() || binding_scheduler_.pending_calls() == 0) {
            return;
        }
        const size_t budget = binding_scheduler_.config().max_dispatches_per_turn;
        for (size_t dispatched = 0; dispatched < budget && !poisoned_ && !shutting_down_;
             ++dispatched) {
            uint64_t call_id = 0;
            if (!binding_scheduler_.pop_next_call(&call_id)) {
                break;
            }
            std::map<uint64_t, PendingBindingCall>::iterator found =
                pending_binding_calls_.find(call_id);
            if (found == pending_binding_calls_.end()) {
                continue;
            }
            PendingBindingCall& call = found->second;
            if (call.state != BindingCallState::kQueued) {
                continue;
            }
            // T2/R5: Re-check the effective call deadline at dequeue time so a
            // queued call deferred by a saturated control budget never enters
            // its Binding provider method after expiry.
            if (capsid::is_binding_call_expired(uv_hrtime(), call.deadline_ns)) {
                expire_single_binding_call(found, false);
                continue;
            }
            call.state = BindingCallState::kDispatched;
            BindingDispatchScope dispatch_scope(this);
            BindingWindowGuard binding_window(current_binding_id_, current_binding_request_id_,
                                              current_binding_call_scope_, call.binding_id,
                                              call.request_id, call.call_scope);
            const BindingRuntimeMethodTable& table = binding_tables_[call.table_index];
            JSContext* ctx = table.ctx;
            JSValueConst receiver = table.factory_object;
            JSValue method = JS_UNDEFINED;
            if (call.handle_id != 0) {
                const capsid::BindingHandleRecord* hrec = binding_handles_.find(call.handle_id);
                auto hit = active_binding_handles_.find(call.handle_id);
                if (hrec == NULL || hrec->state != capsid::BindingHandleState::kActive ||
                    (hrec->lease_deadline_ns != 0 && uv_hrtime() >= hrec->lease_deadline_ns) ||
                    hit == active_binding_handles_.end() || !JS_IsObject(hit->second.target_obj)) {
                    JSValue err = capsid::materialize_remote_error(
                        ctx,
                        capsid::RemoteErrorInfo::make_dom_exception(
                            "InvalidStateError", "binding handle is disposed or expired"),
                        &table.intrinsics);
                    settle_binding_call_error(call_id, table, err);
                    continue;
                }
                receiver = hit->second.target_obj;
                // F7: Dispatch strictly through the callable snapshotted at
                // export time without touching mutable properties/getters.
                auto mit = hit->second.method_fns.find(call.method);
                if (mit == hit->second.method_fns.end() || !JS_IsFunction(ctx, mit->second)) {
                    JSValue error = JS_NewError(ctx);
                    JS_DefinePropertyValueStr(ctx, error, "message",
                                              JS_NewString(ctx, "binding method is unavailable"),
                                              JS_PROP_C_W_E);
                    settle_binding_call_error(call_id, table, error);
                    continue;
                }
                method = JS_DupValue(ctx, mit->second);
            } else {
                method = JS_GetPropertyStr(ctx, receiver, call.method.c_str());
                if (JS_IsException(method)) {
                    JS_FreeValue(ctx, method);
                    settle_binding_call_error(
                        call_id, table,
                        take_binding_exception(table, "binding method lookup failed"));
                    continue;
                }
                if (!JS_IsFunction(ctx, method)) {
                    JS_FreeValue(ctx, method);
                    JSValue error = JS_NewError(ctx);
                    JS_DefinePropertyValueStr(ctx, error, "message",
                                              JS_NewString(ctx, "binding method is unavailable"),
                                              JS_PROP_C_W_E);
                    settle_binding_call_error(call_id, table, error);
                    continue;
                }
            }
            BindingCloneContext mat_ctx;
            mat_ctx.self = this;
            mat_ctx.request_id = call.request_id;
            mat_ctx.owner_generation = call.owner_generation;
            mat_ctx.binding_id = call.binding_id;
            mat_ctx.table_index = call.table_index;
            mat_ctx.side = capsid::BindingStreamSide::kBinding;
            capsid::BindingCloneHooks mat_hooks;
            mat_hooks.materialize = materialize_binding_object;
            mat_hooks.opaque = &mat_ctx;
            JSValue input = capsid::neutral_to_js_ex(ctx, call.input, &mat_hooks);
            if (JS_IsException(input)) {
                teardown_unmaterialized_streams_in_value(call.input);
            }
            // F3: Release the queued input neutral payload and its 3-tier
            // ledger reservation immediately upon materialization.
            call.input = capsid::NeutralValue();
            if (call.input_frame_reserved) {
                binding_ledger_.release_frame(call.request_id, call.binding_id,
                                              call.input_accounted_bytes);
                call.input_frame_reserved = false;
                call.input_accounted_bytes = 0;
            }
            JSValue call_object = JS_NewObjectProto(ctx, JS_NULL);
            if (JS_IsException(input) || JS_IsException(call_object)) {
                JS_FreeValue(ctx, input);
                JS_FreeValue(ctx, call_object);
                JS_FreeValue(ctx, method);
                settle_binding_call_error(
                    call_id, table, take_binding_exception(table, "binding call setup failed"));
                continue;
            }
            bool call_object_ok = JS_SetPropertyStr(ctx, call_object, "requestId",
                                                    JS_NewBigUint64(ctx, call.request_id)) >= 0 &&
                                  JS_SetPropertyStr(ctx, call_object, "deadline",
                                                    JS_NewBigUint64(ctx, call.deadline_ns)) >= 0;
            if (!JS_IsUndefined(call.abort_controller)) {
                JSValue signal = binding_abort_signal(table, call.abort_controller);
                if (JS_IsException(signal)) {
                    JS_FreeValue(ctx, signal);
                    call_object_ok = false;
                } else if (JS_SetPropertyStr(ctx, call_object, "signal", signal) < 0) {
                    call_object_ok = false;
                }
            } else {
                call_object_ok = JS_SetPropertyStr(ctx, call_object, "signal", JS_UNDEFINED) >= 0 &&
                                 call_object_ok;
            }
            call_object_ok = call_object_ok && JS_FreezeObject(ctx, call_object) >= 0;
            if (!call_object_ok) {
                JS_FreeValue(ctx, input);
                JS_FreeValue(ctx, call_object);
                JS_FreeValue(ctx, method);
                settle_binding_call_error(
                    call_id, table, take_binding_exception(table, "binding call metadata failed"));
                continue;
            }
            JSValue args[2] = {input, call_object};
#if defined(CAPSID_DEBUGGER_ENABLED) && CAPSID_DEBUGGER_ENABLED && defined(QJS_DEBUGGER)
            if (call.step_into_binding) {
                call.step_into_binding = false;
                for (size_t ti = 0; ti < inspector_targets_.size(); ++ti) {
                    InspectorTarget* btarget = inspector_targets_[ti];
                    if (btarget && btarget->kind == capsid::protocol::kInspectorTargetBinding &&
                        btarget->binding_table_index == call.table_index && btarget->session &&
                        btarget->client_connected && btarget->saw_debugger_enable &&
                        !btarget->paused) {
                        (void)QJS_CdpRequestFastPause(btarget->session);
                        break;
                    }
                }
            }
#endif
            JSValue result = JS_Call(ctx, method, receiver, 2, args);
            JS_FreeValue(ctx, input);
            JS_FreeValue(ctx, call_object);
            JS_FreeValue(ctx, method);
            if (JS_IsException(result)) {
                const bool interrupted = binding_interrupted_call_id_ == call_id;
                JS_FreeValue(ctx, result);
                settle_binding_call_error(call_id, table,
                                          take_binding_exception(table, "binding call threw"));
                if (interrupted) {
                    enter_poison("binding call interrupted");
                    break;
                }
                continue;
            }
            // §5.2: Promise.resolve() unifies sync and async returns.
            JSValue resolved = JS_Call(ctx, table.promise_resolve, table.promise_ctor, 1, &result);
            JS_FreeValue(ctx, result);
            if (JS_IsException(resolved)) {
                JS_FreeValue(ctx, resolved);
                settle_binding_call_error(
                    call_id, table,
                    take_binding_exception(table, "binding result normalization failed"));
                continue;
            }
            JSValue data = capsid::binding_call_id_to_js(ctx, call_id);
            JSValue on_fulfilled =
                JS_NewCFunctionData2(ctx, binding_fulfilled, "onFulfilled", 1, 0, 1, &data);
            JSValue on_rejected =
                JS_NewCFunctionData2(ctx, binding_rejected, "onRejected", 1, 0, 1, &data);
            JS_FreeValue(ctx, data);
            if (JS_IsException(on_fulfilled) || JS_IsException(on_rejected)) {
                JS_FreeValue(ctx, on_fulfilled);
                JS_FreeValue(ctx, on_rejected);
                JS_FreeValue(ctx, resolved);
                settle_binding_call_error(
                    call_id, table,
                    take_binding_exception(table, "binding settlement setup failed"));
                continue;
            }
            JSValue handlers[2] = {on_fulfilled, on_rejected};
            JSValue then_result = JS_Call(ctx, table.promise_then, resolved, 2, handlers);
            JS_FreeValue(ctx, on_fulfilled);
            JS_FreeValue(ctx, on_rejected);
            JS_FreeValue(ctx, resolved);
            if (JS_IsException(then_result)) {
                JS_FreeValue(ctx, then_result);
                settle_binding_call_error(
                    call_id, table, take_binding_exception(table, "binding settlement failed"));
                continue;
            }
            JS_FreeValue(ctx, then_result);
        }
    }

    // Resolves/rejects up to `max_results_per_turn` User-side promises from
    // settled Binding calls (runs in the User phase; values & structured
    // errors cross cleanly without sharing JSValues).
    void pump_binding_results() {
        const size_t budget = binding_scheduler_.config().max_results_per_turn;
        for (size_t delivered = 0; delivered < budget; ++delivered) {
            uint64_t call_id = 0;
            if (!binding_scheduler_.pop_next_result(&call_id)) {
                break;
            }
            std::map<uint64_t, PendingBindingCall>::iterator found =
                pending_binding_calls_.find(call_id);
            if (found == pending_binding_calls_.end()) {
                continue;
            }
            PendingBindingCall& call = found->second;
            if (call.state != BindingCallState::kSettled) {
                continue;
            }
            const BindingRuntimeMethodTable& table = binding_tables_[call.table_index];
            JSContext* binding_ctx = table.ctx;
            // A native method can finish between timer ticks. Check before
            // transferring any result or exposing a late native error.
            if (call.has_custom_timeout && !inspector_paused_count_ &&
                capsid::is_binding_call_expired(uv_hrtime(), call.deadline_ns)) {
                if (!call.has_binding_error) {
                    dispose_late_binding_result(binding_ctx, call.binding_result);
                }
                expire_single_binding_call(found, false);
                continue;
            }
            JSValue handler = call.has_binding_error ? call.user_reject : call.user_resolve;
            JSValue payload = JS_UNDEFINED;
            if (!call.has_binding_error) {
                // Clone the Binding value (including stream proxies) into User.
                capsid::NeutralValue neutral;
                std::string clone_error;
                BindingCloneContext cap_ctx;
                cap_ctx.self = this;
                cap_ctx.request_id = call.request_id;
                cap_ctx.owner_generation = call.owner_generation;
                cap_ctx.binding_id = call.binding_id;
                cap_ctx.table_index = call.table_index;
                cap_ctx.side = capsid::BindingStreamSide::kBinding;
                cap_ctx.reserve_ledger_bytes = true;
                capsid::BindingCloneHooks cap_hooks;
                cap_hooks.try_capture = try_capture_binding_object;
                cap_hooks.reserve_bytes = reserve_binding_clone_bytes;
                cap_hooks.opaque = &cap_ctx;
                if (!capsid::neutral_from_js_ex(binding_ctx, call.binding_result, &neutral,
                                                &clone_error, &cap_hooks)) {
                    rollback_opened_proxies(cap_ctx);
                    payload = JS_NewError(ctx_);
                    JS_DefinePropertyValueStr(
                        ctx_, payload, "message",
                        JS_NewString(ctx_,
                                     ("binding result is not cloneable: " + clone_error).c_str()),
                        JS_PROP_C_W_E);
                    handler = call.user_reject;
                } else {
                    std::string commit_err;
                    if (!prepare_opened_proxies(cap_ctx, &commit_err)) {
                        rollback_opened_proxies(cap_ctx);
                        payload = JS_NewError(ctx_);
                        JS_DefinePropertyValueStr(
                            ctx_, payload, "message",
                            JS_NewString(ctx_, commit_err.empty()
                                                   ? "binding result commit preparation failed"
                                                   : commit_err.c_str()),
                            JS_PROP_C_W_E);
                        handler = call.user_reject;
                    } else {
                        UserRequestTokenGuard token_guard(this, call.request_id,
                                                          call.owner_generation);
                        BindingCloneContext mat_ctx;
                        mat_ctx.self = this;
                        mat_ctx.request_id = call.request_id;
                        mat_ctx.owner_generation = call.owner_generation;
                        mat_ctx.binding_id = call.binding_id;
                        mat_ctx.table_index = call.table_index;
                        mat_ctx.side = capsid::BindingStreamSide::kUser;
                        capsid::BindingCloneHooks mat_hooks;
                        mat_hooks.materialize = materialize_binding_object;
                        mat_hooks.opaque = &mat_ctx;
                        payload = capsid::neutral_to_js_ex(ctx_, neutral, &mat_hooks);
                        neutral = capsid::NeutralValue();
                        if (cap_ctx.reserved_bytes > 0) {
                            binding_ledger_.release_bytes(call.request_id, call.binding_id,
                                                          cap_ctx.reserved_bytes);
                            cap_ctx.reserved_bytes = 0;
                        }
                        if (JS_IsException(payload)) {
                            JSValue exc = JS_GetException(ctx_);
                            JS_FreeValue(ctx_, exc);
                            rollback_opened_proxies(cap_ctx);
                            payload = JS_NewError(ctx_);
                            JS_DefinePropertyValueStr(
                                ctx_, payload, "message",
                                JS_NewString(ctx_, "binding result materialization failed"),
                                JS_PROP_C_W_E);
                            handler = call.user_reject;
                        } else if (!commit_opened_proxies(cap_ctx, &commit_err)) {
                            JS_FreeValue(ctx_, payload);
                            rollback_opened_proxies(cap_ctx);
                            payload = JS_NewError(ctx_);
                            JS_DefinePropertyValueStr(
                                ctx_, payload, "message",
                                JS_NewString(ctx_, commit_err.empty()
                                                       ? "binding result commit failed"
                                                       : commit_err.c_str()),
                                JS_PROP_C_W_E);
                            handler = call.user_reject;
                        }
                    }
                }
            } else {
                payload = capsid::materialize_remote_error(ctx_, call.binding_error,
                                                           &user_binding_intrinsics_);
            }
            if (!JS_IsUndefined(handler)) {
                UserRequestTokenGuard settle_guard(this, call.request_id, call.owner_generation);
                JSValue settle = JS_Call(ctx_, handler, JS_UNDEFINED, 1, &payload);
                if (JS_IsException(settle)) {
                    JSValue exc = JS_GetException(ctx_);
                    JS_FreeValue(ctx_, exc);
                }
                JS_FreeValue(ctx_, settle);
            }
            JS_FreeValue(ctx_, payload);
            finish_binding_call(found);
        }
    }

    // Frees every cross-runtime JSValue a pending call owns and detaches any
    // User AbortSignal listener so long-lived signals never retain settled calls.
    void self_finish_binding_call(PendingBindingCall& call) {
        teardown_unmaterialized_streams_in_value(call.input);
        call.input = capsid::NeutralValue();
        if (call.input_frame_reserved) {
            binding_ledger_.release_frame(call.request_id, call.binding_id,
                                          call.input_accounted_bytes);
            call.input_frame_reserved = false;
            call.input_accounted_bytes = 0;
        }
        if (call.table_index < binding_tables_.size()) {
            JSContext* ctx = binding_tables_[call.table_index].ctx;
            if (ctx != NULL) {
                if (!JS_IsUndefined(call.abort_controller)) {
                    JS_FreeValue(ctx, call.abort_controller);
                    call.abort_controller = JS_UNDEFINED;
                }
                JS_FreeValue(ctx, call.binding_result);
                call.binding_result = JS_UNDEFINED;
            }
        }
        if (ctx_ != NULL) {
            if (!JS_IsUndefined(call.user_signal) && !JS_IsUndefined(call.user_abort_listener)) {
                capsid::binding_signal_remove_abort_listener(
                    ctx_, call.user_signal, call.user_abort_listener, &user_binding_intrinsics_);
            }
            JS_FreeValue(ctx_, call.user_abort_listener);
            call.user_abort_listener = JS_UNDEFINED;
            JS_FreeValue(ctx_, call.user_signal);
            call.user_signal = JS_UNDEFINED;
            JS_FreeValue(ctx_, call.user_resolve);
            call.user_resolve = JS_UNDEFINED;
            JS_FreeValue(ctx_, call.user_reject);
            call.user_reject = JS_UNDEFINED;
        }
        if (call.call_scope != NULL) {
            if (call.call_scope->has_user_timing && call.table_index < binding_tables_.size()) {
                call.call_scope->has_user_timing = false;
                clear_binding_user_timing_scope(binding_tables_[call.table_index],
                                                call.call_scope->call_id);
            }
            release_binding_call_scope(call.call_scope);
            call.call_scope = NULL;
        }
        if (call.owner_scope != NULL) {
            if (--call.owner_scope->refs == 0) {
                delete call.owner_scope;
            }
            call.owner_scope = NULL;
        }
    }

    void finish_binding_call(std::map<uint64_t, PendingBindingCall>::iterator found) {
        if (found == pending_binding_calls_.end()) {
            return;
        }
        const uint64_t request_id = found->second.request_id;
        const std::string binding_id = found->second.binding_id;
        self_finish_binding_call(found->second);
        pending_binding_calls_.erase(found);
        binding_ledger_.release_call(request_id, binding_id);
    }

    // Exact-owner Binding teardown family (module-worker-runtime.md §4.3):
    // unconditionally matches (request_id, owner_generation), treating
    // owner_generation == 0 as an ordinary exact generation (never a wildcard).
    void cancel_binding_calls_for_owner(uint64_t request_id, uint64_t owner_generation) {
        for (std::map<uint64_t, PendingBindingCall>::iterator it = pending_binding_calls_.begin();
             it != pending_binding_calls_.end();) {
            PendingBindingCall& call = it->second;
            if (call.request_id != request_id || call.owner_generation != owner_generation) {
                ++it;
                continue;
            }
            if (call.state == BindingCallState::kQueued) {
                binding_scheduler_.cancel_call(call.table_index, it->first);
            }
            if (call.state == BindingCallState::kDispatched ||
                call.state == BindingCallState::kCanceling) {
                abort_binding_controller(call, call.state == BindingCallState::kCanceling);
            }
            if (!JS_IsUndefined(call.user_reject)) {
                UserRequestTokenGuard cancel_guard(this, call.request_id, call.owner_generation);
                JSValue error = JS_NewError(ctx_);
                JS_DefinePropertyValueStr(ctx_, error, "message",
                                          JS_NewString(ctx_, "binding call was canceled"),
                                          JS_PROP_C_W_E);
                JSValue settle = JS_Call(ctx_, call.user_reject, JS_UNDEFINED, 1, &error);
                if (JS_IsException(settle)) {
                    JSValue exc = JS_GetException(ctx_);
                    JS_FreeValue(ctx_, exc);
                }
                JS_FreeValue(ctx_, settle);
                JS_FreeValue(ctx_, error);
            }
            std::map<uint64_t, PendingBindingCall>::iterator doomed = it++;
            finish_binding_call(doomed);
        }
        teardown_binding_streams_for_owner(request_id, owner_generation);
        teardown_binding_handles_for_owner(request_id, owner_generation);
    }

    // Full-request Binding teardown family: allowed ONLY from enter_poison()
    // and begin_graceful_shutdown() (and fallback when token is already NULL).
    void cancel_all_binding_calls_for_request(uint64_t request_id) {
        for (std::map<uint64_t, PendingBindingCall>::iterator it = pending_binding_calls_.begin();
             it != pending_binding_calls_.end();) {
            PendingBindingCall& call = it->second;
            if (call.request_id != request_id) {
                ++it;
                continue;
            }
            if (call.state == BindingCallState::kQueued) {
                binding_scheduler_.cancel_call(call.table_index, it->first);
            }
            if (call.state == BindingCallState::kDispatched ||
                call.state == BindingCallState::kCanceling) {
                abort_binding_controller(call, call.state == BindingCallState::kCanceling);
            }
            if (!JS_IsUndefined(call.user_reject)) {
                UserRequestTokenGuard cancel_guard(this, call.request_id, call.owner_generation);
                JSValue error = JS_NewError(ctx_);
                JS_DefinePropertyValueStr(ctx_, error, "message",
                                          JS_NewString(ctx_, "binding call was canceled"),
                                          JS_PROP_C_W_E);
                JSValue settle = JS_Call(ctx_, call.user_reject, JS_UNDEFINED, 1, &error);
                if (JS_IsException(settle)) {
                    JSValue exc = JS_GetException(ctx_);
                    JS_FreeValue(ctx_, exc);
                }
                JS_FreeValue(ctx_, settle);
                JS_FreeValue(ctx_, error);
            }
            std::map<uint64_t, PendingBindingCall>::iterator doomed = it++;
            finish_binding_call(doomed);
        }
        teardown_all_binding_streams_for_request(request_id);
        teardown_all_binding_handles_for_request(request_id);
    }

    bool load_application(std::string* error) {
        if (bundle_.empty()) {
            *error = "application bundle is empty";
            return false;
        }
        denied_module_.clear();
        module_error_.clear();
        JSValue module = JS_UNDEFINED;
        if (bundle_is_trusted_bytecode_) {
            module = JS_ReadObject(ctx_, &bundle_[0], bundle_.size(), JS_READ_OBJ_BYTECODE);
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

    void drain_jobs() {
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
                    std::fprintf(stderr, "DRAIN STOP result=%d jobs-pending=%d retained=%llu\n",
                                 result, JS_IsJobPending(JS_GetRuntime(ctx_)) ? 1 : 0,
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

    std::string exception_string() {
        JSValue exception = JS_GetException(ctx_);
        const std::string description = to_string(ctx_, exception);
        JSValue stack = JS_GetPropertyStr(ctx_, exception, "stack");
        const std::string stack_text =
            JS_IsUndefined(stack) ? std::string() : to_string(ctx_, stack);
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

    static void poll_callback(uv_poll_t* handle, int status, int events) {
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

    struct PhaseGuard {
        WorkerRuntime* self;
        WorkerPhase phase;
        explicit PhaseGuard(WorkerRuntime* s, WorkerPhase p) : self(s), phase(p) {
            self->current_phase_ = phase;
        }
        ~PhaseGuard() { self->current_phase_ = WorkerPhase::kIdle; }
    };

    enum class IpcReadMode {
        kEventLoop,
        kInspectorPausePump,
        kInterruptPoll,
    };

    bool read_and_parse_ipc_nonblocking(size_t max_read_chunk, IpcReadMode mode) {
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
                capsid::win32::read_fd(fd_, dst, avail);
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
                    capsid::protocol::Frame frame;
                    for (;;) {
                        const capsid::protocol::ParseResult pr = parser_.next(&frame);
                        if (pr == capsid::protocol::kParseNeedMore) {
                            if (mode == IpcReadMode::kInspectorPausePump) {
                                maybe_flush_runtime_consumption_ack(true);
                            }
                            break;
                        }
                        if (pr == capsid::protocol::kParseError) {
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

    void read_input() {
        PhaseGuard guard(this, WorkerPhase::kRead);
        (void)read_and_parse_ipc_nonblocking(64 * 1024, IpcReadMode::kEventLoop);
    }

    void process_frames() {
        PhaseGuard guard(this, WorkerPhase::kProcess);
        for (;;) {
            const capsid::protocol::ParseResult result = parser_.next(&incoming_frame_scratch_);
            if (result == capsid::protocol::kParseNeedMore) {
                maybe_flush_runtime_consumption_ack(true);
                return;
            }
            if (result == capsid::protocol::kParseError || !handle_frame(incoming_frame_scratch_)) {
                send_error(incoming_frame_scratch_.request_id, "invalid IPC frame");
                flush_output();
                shutdown();
                return;
            }
        }
    }

    bool handle_frame(const capsid::protocol::Frame& frame) {
        if (frame.type >= capsid::protocol::kInspectorConfig &&
            frame.type <= capsid::protocol::kInspectorMessage) {
            if (!inspector_enabled_) {
                return false;
            }
            if (frame.type == capsid::protocol::kInspectorConfig) {
                // kInspectorConfig (29) is valid only once during startup before READY.
                return false;
            }
            if (frame.type == capsid::protocol::kInspectorControl) {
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
        if (ok && inspector_enabled_ && ready_sent_ && frame.type != capsid::protocol::kShutdown) {
            account_runtime_frame_consumed(frame);
        }
        return ok;
    }

    bool dispatch_runtime_frame(const capsid::protocol::Frame& frame) {
        // The worker now shares the endpoint state and native queue core.
        // READY remains carriage-only until the JS connection owner and
        // network adapters are complete; an unnegotiated channel/Upgrade
        // frame is rejected here before it can create an HTTP request.
        capsid::ChannelRegistry::ApplyResult channel_result;
        if (channels_) {
            channel_result = channels_->receive(frame, true);
            if (!channel_result.accepted)
                return false;
            if (frame.type >= capsid::protocol::kChannelOpen &&
                frame.type <= capsid::protocol::kConnectionLifetime) {
                const bool ok = handle_channel_frame(frame, channel_result);
                if (ok && !shutting_down_ && (!is_timer_idle() || diag_enabled_)) {
                    ensure_deadline_timer_armed();
                }
                return ok;
            }
        }
        bool ok = false;
        switch (frame.type) {
        case capsid::protocol::kRequestHead:
            if (inspector_shutdown_prepared_) {
                // Deferred or late kRequestHead after op = 5: record terminal
                // without dispatching new fetch().
                remember_terminal(frame.request_id);
                return true;
            }
            ok = begin_request(frame);
            break;
        case capsid::protocol::kRequestBody:
            ok = inspector_shutdown_prepared_ ? true : request_body(frame);
            break;
        case capsid::protocol::kRequestEnd:
            ok = inspector_shutdown_prepared_ ? true : end_request(frame.request_id);
            break;
        case capsid::protocol::kWindowUpdate:
            ok = inspector_shutdown_prepared_ ? true : add_response_credit(frame);
            break;
        case capsid::protocol::kCancel:
            ok = cancel_request(frame.request_id);
            break;
        case capsid::protocol::kMemoryMetricsRequest:
            ok = send_memory_metrics(frame);
            break;
        case capsid::protocol::kShutdown:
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

    static uint64_t nonnegative_metric(int64_t value) {
        return value < 0 ? 0 : static_cast<uint64_t>(value);
    }

    bool send_memory_metrics(const capsid::protocol::Frame& request) {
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

    bool write_memory_metrics() {
        if (gc_skipped_since_settle_) {
            gc_skipped_since_settle_ = false;
            JS_RunGC(JS_GetRuntime(ctx_));
        }
        JSMemoryUsage usage;
        std::memset(&usage, 0, sizeof(usage));
        JS_ComputeMemoryUsage(JS_GetRuntime(ctx_), &usage);

        capsid::protocol::Frame response;
        response.type = capsid::protocol::kMemoryMetricsResponse;
        response.flags = 0;
        response.request_id = 0;
        capsid::protocol::append_u32(&response.payload, CAPSID_MEMORY_METRICS_VERSION);
        const int64_t fields[] = {
            usage.malloc_size,       usage.malloc_limit,        usage.memory_used_size,
            usage.atom_count,        usage.atom_size,           usage.str_count,
            usage.str_size,          usage.obj_count,           usage.obj_size,
            usage.prop_count,        usage.prop_size,           usage.shape_count,
            usage.shape_size,        usage.js_func_count,       usage.js_func_size,
            usage.js_func_code_size, usage.binary_object_count, usage.binary_object_size};
        for (size_t index = 0; index < sizeof(fields) / sizeof(fields[0]); ++index) {
            capsid::protocol::append_u64(&response.payload, nonnegative_metric(fields[index]));
        }
        return queue_output(response);
    }

    // 0 = invalid token byte, 1 = lowercase/non-alpha token byte, 2 = uppercase 'A'..'Z'.
    static uint8_t canonical_header_token_class(unsigned char c) {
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

    static bool
    populate_canonical_request_headers(const std::vector<capsid::WorkerRequestHeaderView>& views,
                                       capsid::HeaderBagData* bag) {
        if (views.empty()) {
            return true;
        }
        bag->entries.reserve(views.size());
        char lower_stack[128];
        std::string lower_heap;
        for (size_t i = 0; i < views.size(); ++i) {
            const capsid::WorkerSlice raw_name = views[i].name;
            const capsid::WorkerSlice raw_value = views[i].value;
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
            capsid::HeaderSlice name_view(raw_name.data(), raw_name.size());
            if ((name_class_or & 2u) != 0) {
                if (raw_name.size() <= sizeof(lower_stack)) {
                    for (size_t k = 0; k < raw_name.size(); ++k) {
                        const char ch = raw_name[k];
                        lower_stack[k] =
                            (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
                    }
                    name_view = capsid::HeaderSlice(lower_stack, raw_name.size());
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
                name_view, capsid::HeaderSlice(raw_value.data() + begin, end - begin), false);
        }
        return true;
    }

    bool begin_request(const capsid::protocol::Frame& frame) {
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
        capsid::WorkerRequestHeadView decoded;
        std::string decode_error;
        if (!capsid::decode_worker_request_head_views(frame, config_.max_header_bytes, &decoded,
                                                      &request_header_views_scratch_,
                                                      &decode_error)) {
            return false;
        }

        const bool is_get =
            decoded.method.size() == 3 && std::memcmp(decoded.method.data(), "GET", 3) == 0;
        const bool is_head =
            decoded.method.size() == 4 && std::memcmp(decoded.method.data(), "HEAD", 4) == 0;

        capsid::HeaderBagData* bag = capsid::HeaderBagData::create();
        const bool canonical_ascii =
            populate_canonical_request_headers(request_header_views_scratch_, bag);
        const bool fast_bodyless_dispatch = canonical_ascii && (is_get || is_head);

        capsid::HeaderBagData* fast_bag = nullptr;
        JSValue headers = JS_UNDEFINED;
        if (canonical_ascii) {
            if (fast_bodyless_dispatch) {
                fast_bag = bag;
            } else {
                headers = capsid::wrap_header_bag(ctx_, bag);
            }
        } else {
            bag->release();
            headers = JS_NewArray(ctx_);
            for (size_t i = 0; i < request_header_views_scratch_.size(); ++i) {
                const capsid::WorkerSlice raw_name = request_header_views_scratch_[i].name;
                const capsid::WorkerSlice raw_value = request_header_views_scratch_[i].value;
                JSValue name_val = JS_NewStringLen(ctx_, raw_name.data(), raw_name.size());
                JSValue val_val = JS_NewStringLen(ctx_, raw_value.data(), raw_value.size());
                JS_SetPropertyUint32(ctx_, headers, static_cast<uint32_t>(i * 2), name_val);
                JS_SetPropertyUint32(ctx_, headers, static_cast<uint32_t>(i * 2 + 1), val_val);
            }
        }

        const uint64_t now = uv_hrtime();
        const uint64_t timeout_ns =
            config_.timeout_ms > std::numeric_limits<uint64_t>::max() / 1000000u
                ? std::numeric_limits<uint64_t>::max()
                : config_.timeout_ms * 1000000u;
        const uint64_t deadline_ns = timeout_ns > std::numeric_limits<uint64_t>::max() - now
                                         ? std::numeric_limits<uint64_t>::max()
                                         : now + timeout_ns;
        // WP-02 §6.2: the token is created here, before the bridge runs,
        // and the bridge executes inside the token scope — the handler's
        // first Promise reaction is enqueued by the bridge call itself and
        // must capture the token. Never defer this to a JS-side enter.
        RequestToken* token =
            acquire_token(next_token_generation_++, frame.request_id, deadline_ns);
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
            capsid::IncomingRequestSignal* signal_handle = nullptr;
            JSValue req_val = capsid::create_incoming_bodyless_request(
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
                    called = call_bridge(begin_request_, 9, arguments);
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
                called = call_bridge(begin_request_, 7, arguments);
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

    bool request_body(const capsid::protocol::Frame& frame) {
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

    bool end_request(uint64_t id) {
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

    // A request whose response has ended keeps a bounded terminal tombstone:
    // the Host may still deliver request-direction frames (body, end) that
    // were queued before RESPONSE_END was processed — the IPC is a
    // SOCK_STREAM, so no ordering is guaranteed between the Host's writes
    // and the Runtime's reads. Frames for a tombstoned id are idempotent
    // no-ops; frames for an id that never existed still fail closed.
    void notify_event_sources_final(uint64_t id) {
        if (destroying_runtimes_ || ctx_ == NULL || !JS_IsFunction(ctx_, close_event_sources_)) {
            return;
        }
        RequestToken* saved_token = current_token_;
        current_token_ = NULL;
        JSValue arg = JS_NewInt64(ctx_, static_cast<int64_t>(id));
        JSValue res = JS_Call(ctx_, close_event_sources_, JS_UNDEFINED, 1, &arg);
        JS_FreeValue(ctx_, arg);
        if (JS_IsException(res)) {
            JSValue exc = JS_GetException(ctx_);
            JS_FreeValue(ctx_, exc);
        } else {
            JS_FreeValue(ctx_, res);
        }
        current_token_ = saved_token;
    }

    void clear_user_timing_scope(uint64_t scope_id) {
        if (destroying_runtimes_ || ctx_ == NULL ||
            !JS_IsFunction(ctx_, clear_user_timing_scope_)) {
            return;
        }
        RequestToken* saved_token = current_token_;
        current_token_ = NULL;
        JSValue arg = JS_NewFloat64(ctx_, static_cast<double>(scope_id));
        JSValue res = JS_Call(ctx_, clear_user_timing_scope_, JS_UNDEFINED, 1, &arg);
        JS_FreeValue(ctx_, arg);
        if (JS_IsException(res)) {
            JSValue exc = JS_GetException(ctx_);
            JS_FreeValue(ctx_, exc);
        } else {
            JS_FreeValue(ctx_, res);
        }
        current_token_ = saved_token;
    }

    void clear_binding_user_timing_scope(BindingRuntimeMethodTable& table, uint64_t scope_id) {
        if (destroying_runtimes_ || table.ctx == NULL ||
            !JS_IsFunction(table.ctx, table.clear_user_timing_scope)) {
            return;
        }
        BindingCallScope* saved_scope = current_binding_call_scope_;
        const uint64_t saved_disposal_deadline = binding_disposal_state_.deadline_ns;
        const uint64_t saved_shutdown_deadline = binding_shutdown_deadline_ns_;
        current_binding_call_scope_ = NULL;
        binding_disposal_state_.deadline_ns = 0;
        binding_shutdown_deadline_ns_ = 0;
        JSValue arg = JS_NewFloat64(table.ctx, static_cast<double>(scope_id));
        JSValue res = JS_Call(table.ctx, table.clear_user_timing_scope, JS_UNDEFINED, 1, &arg);
        JS_FreeValue(table.ctx, arg);
        if (JS_IsException(res)) {
            JSValue exc = JS_GetException(table.ctx);
            JS_FreeValue(table.ctx, exc);
        } else {
            JS_FreeValue(table.ctx, res);
        }
        binding_shutdown_deadline_ns_ = saved_shutdown_deadline;
        binding_disposal_state_.deadline_ns = saved_disposal_deadline;
        current_binding_call_scope_ = saved_scope;
    }

    void flush_unscoped_binding_user_timing_by_index(size_t table_index) {
        if (current_binding_call_scope_ != NULL || table_index >= binding_tables_.size()) {
            return;
        }
        BindingRuntimeMethodTable& table = binding_tables_[table_index];
        if (table.unscoped_has_user_timing) {
            table.unscoped_has_user_timing = false;
            clear_binding_user_timing_scope(table, 0);
        }
    }

    void flush_unscoped_binding_user_timing_by_id(const std::string& binding_id) {
        auto it = binding_table_index_.find(binding_id);
        if (it != binding_table_index_.end()) {
            flush_unscoped_binding_user_timing_by_index(it->second);
        }
    }

    void flush_all_unscoped_binding_user_timing() {
        if (current_binding_call_scope_ != NULL) {
            return;
        }
        for (size_t i = 0; i < binding_tables_.size(); ++i) {
            if (binding_tables_[i].unscoped_has_user_timing) {
                binding_tables_[i].unscoped_has_user_timing = false;
                clear_binding_user_timing_scope(binding_tables_[i], 0);
            }
        }
    }

    static void on_binding_scope_final_release(const std::string& binding_id, uint64_t call_id,
                                               void* opaque) {
        WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
        if (self == NULL || self->destroying_runtimes_) {
            return;
        }
        auto it = self->binding_table_index_.find(binding_id);
        if (it != self->binding_table_index_.end() && it->second < self->binding_tables_.size()) {
            self->clear_binding_user_timing_scope(self->binding_tables_[it->second], call_id);
        }
    }

    void remember_terminal(uint64_t id) {
        terminal_requests_.insert(id);
        notify_event_sources_final(id);
    }

    bool is_terminal(uint64_t id) const { return terminal_requests_.contains(id); }

    void remember_cancelled(uint64_t id) { cancelled_requests_.insert(id); }

    bool is_cancelled_tombstone(uint64_t id) const { return cancelled_requests_.contains(id); }

    bool cancel_request(uint64_t id, bool from_channel_cancel = false) {
        if (id == 0) {
            return false;
        }
        ResponseMap::iterator state = responses_.find(id);
        if (state == responses_.end()) {
            // Under negotiated Module Worker (capsid/app-v3), a late kCancel(id)
            // after HTTP terminal commit is an idempotent no-op that never
            // disturbs an already-published tail or an active connection owner.
            if (!config_.module_worker_present) {
                cancel_all_binding_calls_for_request(id);
            }
            return true;
        }
        RequestToken* cancelled_token = state->second.token;
        if (cancelled_token != NULL) {
            cancelled_token->http_failed_hard = true;
            cancel_binding_calls_for_owner(id, io_context_identity(cancelled_token));
        } else {
            cancel_all_binding_calls_for_request(id);
        }
        if (config_.module_worker_present) {
            if (TailGroup* pub = published_tail_groups_.find_ptr(id)) {
                if (pub->awaiting_http_terminal) {
                    // Aborted in the segmented 101 Step 1 -> Step 2 gap:
                    // emit paired kTailCancelled FIRST, erase published group.
                    terminate_published_tail(id, capsid::protocol::kTailCancelled);
                }
            } else {
                drop_candidate_tail_silent(id);
            }
        }
        const bool was_settled = state->second.settled;
        state->second.cancelled = true;
        if (!was_settled) {
            remember_cancelled(id);
            if (state->second.fast_request_signal != nullptr) {
                state->second.fast_request_signal->mark_cancelled();
                state->second.fast_request_signal = nullptr;
            }
        } else if (state->second.fast_request_signal != nullptr) {
            state->second.fast_request_signal->mark_settled();
            state->second.fast_request_signal = nullptr;
        }
        reject_pending(state->second, "request canceled");
        bool called = true;
        if (!was_settled && state->second.has_js_state) {
            RequestToken* saved_token = current_token_;
            current_token_ = state->second.token;
            called = call_id_bridge(cancel_request_, id);
            current_token_ = saved_token;
        }
        if (config_.module_worker_present && !from_channel_cancel) {
            // Module Worker §4.1 Path B1: every wire-transmitted ordinary HTTP
            // request emits exactly one deterministic HTTP terminal frame.
            send_error(id, "request canceled", 0);
            if (cancelled_token != NULL) {
                finalize_invocation(cancelled_token, id);
            }
            pump_response_output();
            if (interrupted_request_id_ == id) {
                interrupted_request_id_ = 0;
            }
            drain_jobs();
            return called;
        }
        erase_response(state);
        remember_terminal(id);
        if (config_.module_worker_present && cancelled_token != NULL) {
            finalize_invocation(cancelled_token, id);
        }
        pump_response_output();
        if (interrupted_request_id_ == id) {
            interrupted_request_id_ = 0;
        }
        /*
         * cancelRequest aborts the JavaScript Request synchronously, but its
         * Promise reactions (framework error conversion, finally blocks and
         * disposal hooks) are QuickJS jobs. This bridge is driven by our own
         * libuv handle, outside txiki's normal JS-callback job drain.
         */
        drain_jobs();
        if (!config_.module_worker_present && cancelled_token != NULL) {
            cancelled_token->last_reclaim_refs_ = cancelled_token->refs;
            cancelled_token->reclaim_grace = true;
            request_reclaim(cancelled_token);
        }
        return called;
    }

    bool add_response_credit(const capsid::protocol::Frame& frame) {
        ResponseMap::iterator state_it = responses_.find(frame.request_id);
        if (frame.payload.size() != sizeof(uint32_t)) {
            return false;
        }
        if (state_it == responses_.end()) {
            /*
             * A final body frame and RESPONSE_END can already be queued before
             * the host's credit replenishment arrives. Treat that late update
             * as an idempotent no-op.
             */
            return frame.request_id != 0;
        }
        const uint8_t* cursor = &frame.payload[0];
        const uint8_t* end = cursor + frame.payload.size();
        uint32_t credit = 0;
        if (!capsid::protocol::read_u32(&cursor, end, &credit) || cursor != end || credit == 0) {
            return false;
        }
        ResponseState& state = state_it->second;
        if (state.credit > std::numeric_limits<uint64_t>::max() - credit) {
            return false;
        }
        state.credit += credit;
        pump_one(frame.request_id);
        return true;
    }

    bool call_id_bridge(JSValue function, uint64_t id) {
        if (id == 0) {
            return false;
        }
        JSValue argument = JS_NewBigUint64(ctx_, id);
        const bool result = call_bridge(function, 1, &argument);
        JS_FreeValue(ctx_, argument);
        return result;
    }

    bool call_bridge(JSValue function, int argc, JSValue* argv) {
        const uint64_t t0 = diag_enabled_ ? uv_hrtime() : 0;
        JSValue result = JS_Call(ctx_, function, JS_UNDEFINED, argc, argv);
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

    void expire_requests() {
        const uint64_t now = uv_hrtime();
        std::vector<uint64_t> expired;
        for (ResponseMap::const_iterator it = responses_.begin(); it != responses_.end(); ++it) {
            // kOpen and kEndPending both keep a live deadline: deferring
            // a ResponseEnd must not silently cancel the timeout. Once a
            // timeout or error moved the request to kFailurePending the
            // deadline is disarmed and later ticks must not re-run the
            // cancel path (design §3.5).
            if ((it->second.phase == ResponsePhase::kOpen ||
                 it->second.phase == ResponsePhase::kEndPending) &&
                it->second.deadline_ns != 0 && now >= it->second.deadline_ns) {
                expired.push_back(it->first);
            }
        }
        for (size_t index = 0; index < expired.size(); ++index) {
            const uint64_t id = expired[index];
            ResponseMap::iterator state = responses_.find(id);
            if (state == responses_.end()) {
                continue;
            }
            RequestToken* expired_token = state->second.token;
            // Timeout fires exactly once: disarm the deadline and move
            // to TerminalPending before the cancel bridge runs, so a
            // saturated queue cannot re-trigger it on the next tick.
            state->second.deadline_ns = 0;
            if (state->second.token != NULL) {
                state->second.token->deadline_ns = 0;
                state->second.token->http_failed_hard = true;
            }
            if (config_.module_worker_present) {
                if (TailGroup* pub = published_tail_groups_.find_ptr(id)) {
                    if (pub->awaiting_http_terminal) {
                        terminate_published_tail(id, capsid::protocol::kTailCancelled);
                    }
                } else {
                    drop_candidate_tail_silent(id);
                }
            }
            const bool was_settled = state->second.settled;
            state->second.phase = ResponsePhase::kFailurePending;
            state->second.cancelled = true;
            if (!was_settled) {
                remember_cancelled(id);
                if (state->second.fast_request_signal != nullptr) {
                    state->second.fast_request_signal->mark_cancelled();
                    state->second.fast_request_signal = nullptr;
                }
            } else if (state->second.fast_request_signal != nullptr) {
                state->second.fast_request_signal->mark_settled();
                state->second.fast_request_signal = nullptr;
            }
            reject_pending(state->second, "request timed out");
            if (expired_token != NULL) {
                cancel_binding_calls_for_owner(id, io_context_identity(expired_token));
            } else {
                cancel_all_binding_calls_for_request(id);
            }
            interrupted_request_id_ = id;
            if (!was_settled && state->second.has_js_state) {
                RequestToken* saved_token = current_token_;
                current_token_ = expired_token;
                call_id_bridge(cancel_request_, id);
                current_token_ = saved_token;
            }
            send_error(id, "request deadline exceeded", capsid::protocol::kErrorFlagTimeout);
            interrupted_request_id_ = 0;
            if (config_.module_worker_present && expired_token != NULL) {
                finalize_invocation(expired_token, id);
            } else {
                request_reclaim(expired_token);
            }
            drain_jobs();
        }
    }

    // Resolves and frees the front pending write (fully accepted by the
    // wire queue). Single release point for the JS values.
    //
    // WP-02 §6.2: the credit-driven pump runs in the native read/poll
    // callback, outside any QuickJS job, so a bare resolve here would
    // enqueue the awaiting continuation with no captured token and the
    // strict response gates would throw "no active request" inside it —
    // the chain dies and the terminal is never queued. Resume inside the
    // request's token scope (the same wrapping the bridges use) so the
    // continuation captures the token at enqueue time. A NULL token
    // (post-settle) resumes worker-scope, which is the fail-closed case.
    void resolve_pending(ResponseState& state) {
        state.t_write_done_ns = diag_enabled_ ? uv_hrtime() : 0;
        PendingWrite& pending = state.front_pending();
        // Snapshot writes have no JS promise callbacks. Only streaming
        // writes resume a continuation in the owning request context.
        if (!JS_IsUndefined(pending.resolve)) {
            RequestToken* saved_token = current_token_;
            current_token_ = state.token;
            JSValue result = JS_Call(ctx_, pending.resolve, JS_UNDEFINED, 0, NULL);
            current_token_ = saved_token;
            if (JS_IsException(result)) {
                JS_FreeValue(ctx_, JS_GetException(ctx_));
            }
            JS_FreeValue(ctx_, result);
        }
        JS_FreeValue(ctx_, pending.resolve);
        JS_FreeValue(ctx_, pending.reject);
        state.pop_pending();
    }

    void reject_pending(ResponseState& state, const char* message) {
        while (state.has_pending()) {
            PendingWrite& pending = state.front_pending();
            if (!JS_IsUndefined(pending.reject)) {
                JSValue argument = JS_NewString(ctx_, message);
                // Native callbacks preserve the request context for the
                // promise rejection just as resolve_pending does.
                RequestToken* saved_token = current_token_;
                current_token_ = state.token;
                JSValue result = JS_Call(ctx_, pending.reject, JS_UNDEFINED, 1, &argument);
                current_token_ = saved_token;
                JS_FreeValue(ctx_, result);
                JS_FreeValue(ctx_, argument);
            }
            JS_FreeValue(ctx_, pending.resolve);
            JS_FreeValue(ctx_, pending.reject);
            state.pop_pending();
        }
    }

    // Advances the front pending chunk by up to `quantum` bytes: reads
    // from the held JS view, writes frames into the wire queue, resolves
    // the promise once the chunk is fully accepted. Single-request byte
    // order is preserved. Returns true when any progress was made.
    bool advance_pending(ResponseState& state, uint64_t id, size_t quantum) {
        bool progressed = false;
        if (state.head_pending) {
            if (!has_output_capacity(capsid::protocol::kHeaderSize +
                                     state.pending_head.payload.size()))
                return false;
            // The frame was validated before deferral. A failed write here
            // is fatal rather than an indefinitely retried invalid frame.
            if (!queue_output(state.pending_head)) {
                shutdown();
                return false;
            }
            state.head_pending = false;
            state.pending_head = capsid::protocol::Frame();
            progressed = true;
        }
        while (state.has_pending() && state.credit > 0 && quantum > 0) {
            PendingWrite& pending = state.front_pending();
            if (pending.offset == pending.size) {
                resolve_pending(state);
                progressed = true;
                continue;
            }
            const size_t remaining = pending.size - pending.offset;
            size_t chunk_size = static_cast<size_t>(
                std::min<uint64_t>(std::min<uint64_t>(remaining, capsid::protocol::kMaxPayloadSize),
                                   std::min<uint64_t>(state.credit, quantum)));
            const size_t cap = wire_payload_capacity();
            if (chunk_size > cap) {
                chunk_size = cap;
            }
            if (chunk_size == 0) {
                break;
            }
            const size_t wire = chunk_size + capsid::protocol::kHeaderSize;
            if (!has_output_capacity(wire)) {
                break;
            }
            if (!outbound_.append(capsid::protocol::kResponseBody, 0, id,
                                  &pending.data[pending.offset], chunk_size,
                                  capsid::protocol::kVersion)) {
                return false;
            }
            pending.offset += chunk_size;
            state.credit -= chunk_size;
            quantum -= chunk_size;
            account_response_body_bytes(&state, chunk_size);
            progressed = true;
            if (pending.offset == pending.size) {
                resolve_pending(state);
            }
        }
        return progressed;
    }

    // Returns true when the terminal frame entered the wire queue (the
    // caller erases the response); false defers the terminal (bounded
    // metadata) for a later pump. Never drops it.
    bool try_send_terminal(uint64_t id, ResponseState& state, const TerminalPending& terminal) {
        if (terminal.kind == TerminalPending::Kind::kResponseEnd) {
            // The end waits until every body byte is on the wire.
            if (state.head_pending || state.has_pending()) {
                state.terminal = terminal;
                state.terminal_pending = true;
                state.phase = ResponsePhase::kEndPending;
                return false;
            }
            const TailAdmissionResult tail_res = admit_or_publish_tail_before_terminal(
                id, state, capsid::protocol::kHeaderSize, false, true);
            if (tail_res == TailAdmissionResult::kDeferBackpressure) {
                state.terminal = terminal;
                state.terminal_pending = true;
                state.phase = ResponsePhase::kEndPending;
                return false;
            }
            capsid::protocol::Frame frame;
            frame.type = capsid::protocol::kResponseEnd;
            frame.flags = 0;
            frame.request_id = id;
            if (!queue_output(frame)) {
                state.terminal = terminal;
                state.terminal_pending = true;
                state.phase = ResponsePhase::kEndPending;
                return false;
            }
            if (tail_res == TailAdmissionResult::kPublishedWithHttp) {
                on_tail_http_terminal_committed(id, state.token);
            }
            return true;
        }
        capsid::protocol::Frame frame;
        frame.type = capsid::protocol::kError;
        state.head_pending = false;
        state.pending_head = capsid::protocol::Frame();
        frame.flags = terminal.error_flags;
        frame.request_id = id;
        const bool error_tail_eligible =
            config_.module_worker_present && terminal.error_flags == 0 && !state.cancelled &&
            state.token != NULL && !state.token->http_failed_hard &&
            !state.token->hard_terminated && candidate_tail_groups_.contains(id);
        size_t max_err_payload = error_payload_capacity();
        if (error_tail_eligible) {
            const size_t reserved_overhead = capsid::protocol::kHeaderSize +
                                             capsid::protocol::kHeaderSize +
                                             capsid::protocol::kTailLifecyclePayloadSize;
            const size_t tail_err_cap = config_.max_queued_bytes > reserved_overhead
                                            ? config_.max_queued_bytes - reserved_overhead
                                            : 0;
            max_err_payload = std::min(max_err_payload, tail_err_cap);
        }
        const size_t size = std::min<size_t>(terminal.message.size(), max_err_payload);
        const TailAdmissionResult tail_res = admit_or_publish_tail_before_terminal(
            id, state, capsid::protocol::kHeaderSize + size, false, error_tail_eligible);
        if (tail_res == TailAdmissionResult::kDeferBackpressure) {
            state.terminal = terminal;
            state.terminal_pending = true;
            state.phase = ResponsePhase::kFailurePending;
            return false;
        }
        frame.payload.assign(terminal.message.begin(), terminal.message.begin() + size);
        const bool emit_inspector_terminated = terminal.debugger_terminated && inspector_enabled_ &&
                                               ready_sent_ && !shutting_down_ &&
                                               !inspector_shutdown_prepared_;
        std::vector<uint8_t> inspector_terminated_payload;
        if (emit_inspector_terminated) {
            capsid::protocol::InspectorControlPayload ctrl;
            ctrl.op = capsid::protocol::kInspectorOpRequestTerminated;
            ctrl.terminated_request_id = id;
            if (!capsid::protocol::encode_inspector_control(ctrl, &inspector_terminated_payload)) {
                state.terminal = terminal;
                state.terminal_pending = true;
                state.phase = ResponsePhase::kFailurePending;
                return false;
            }
            const size_t total_wire =
                (capsid::protocol::kHeaderSize + inspector_terminated_payload.size()) +
                (capsid::protocol::kHeaderSize + frame.payload.size());
            if (!has_output_capacity(total_wire)) {
                state.terminal = terminal;
                state.terminal_pending = true;
                state.phase = ResponsePhase::kFailurePending;
                return false;
            }
            capsid::protocol::Frame ctrl_frame;
            ctrl_frame.type = capsid::protocol::kInspectorControl;
            ctrl_frame.flags = 0;
            ctrl_frame.request_id = 0;
            ctrl_frame.payload = std::move(inspector_terminated_payload);
            if (!queue_output(ctrl_frame)) {
                state.terminal = terminal;
                state.terminal_pending = true;
                state.phase = ResponsePhase::kFailurePending;
                return false;
            }
        }
        const bool accepted = queue_output(frame);
        if (io_ && io_->observe_http_terminal) {
            io_->observe_http_terminal(frame, outbound_.logical_size(), config_.max_queued_bytes,
                                       accepted, io_->opaque);
        }
        if (!accepted) {
            state.terminal = terminal;
            state.terminal_pending = true;
            state.phase = ResponsePhase::kFailurePending;
            return false;
        }
        if (tail_res == TailAdmissionResult::kPublishedWithHttp) {
            on_tail_http_terminal_committed(id, state.token);
        }
        return true;
    }

    // Diagnostic sampling: every 256 completed responses, print the
    // per-request breakdown (handler / write / tail) to stderr.
    void diag_sample(uint64_t id, const ResponseState& state) {
        (void)id;
        if (!diag_enabled_) {
            return;
        }
        diag_samples_ += 1;
        if (diag_samples_ % 256 != 0) {
            return;
        }
        const uint64_t now = uv_hrtime();
        const uint64_t total = state.t_begin_ns != 0 ? now - state.t_begin_ns : 0;
        const uint64_t handler = state.t_head_ns != 0 ? state.t_head_ns - state.t_begin_ns : 0;
        const uint64_t write =
            state.t_write_done_ns != 0 ? state.t_write_done_ns - state.t_head_ns : 0;
        const uint64_t tail = now - state.t_write_done_ns;
        std::fprintf(stderr, "DIAG total=%.3fms handler=%.3fms write=%.3fms tail=%.3fms\n",
                     total / 1000000.0, handler / 1000000.0, write / 1000000.0, tail / 1000000.0);
    }

    // Terminal entry point from JS (responseEnd / responseError). Sends
    // immediately when possible; otherwise the terminal is deferred and
    // the pump completes it (contract #5/#6).
    void queue_terminal_or_defer(uint64_t id, const TerminalPending& terminal) {
        ResponseMap::iterator state_it = responses_.find(id);
        if (state_it == responses_.end()) {
            return;
        }
        ResponseState& state = state_it->second;
        if (try_send_terminal(id, state, terminal)) {
            if (terminal.kind == TerminalPending::Kind::kResponseEnd) {
                g_worker->diag_sample(id, state);
            }
            erase_response(state_it);
            remember_terminal(id);
        } else {
            enqueue_pump(id);
            pump_one(id);
        }
    }

    // Adds a request to the global rotation if not already present
    // (requests with pending bytes or a deferred head/terminal). O(1) via
    // per-ResponseState membership flag.
    void enqueue_pump(uint64_t id) {
        ResponseMap::iterator it = responses_.find(id);
        if (it != responses_.end() && !it->second.in_pump_order) {
            it->second.in_pump_order = true;
            pump_order_.push_back(id);
        }
    }

    // Advances one request's pending/terminal state; erases the
    // response when the terminal entered the wire queue. Used for
    // credit-driven progress, which is per-request O(1) — a global pass
    // per credit frame would multiply the cost by the concurrency.
    void pump_one(uint64_t id) {
        ResponseMap::iterator it = responses_.find(id);
        if (it == responses_.end()) {
            return;
        }
        ResponseState& state = it->second;
        const bool progressed = advance_pending(state, id, capsid::protocol::kMaxPayloadSize);
        if (!state.has_pending() && state.terminal_pending) {
            TerminalPending terminal = state.terminal;
            state.terminal_pending = false;
            if (try_send_terminal(id, state, terminal)) {
                erase_response(it);
                remember_terminal(id);
                return;
            }
        }
        if ((state.head_pending || state.has_pending() || state.terminal_pending) &&
            (state.credit > 0 || state.head_pending || state.terminal_pending) &&
            !state.in_pump_order) {
            state.in_pump_order = true;
            pump_order_.push_back(id);
        }
        if (progressed) {
            update_poll();
        }
    }

    // One unified advance pass (contract #7): each response moves at
    // most one quantum (kMaxPayloadSize) per pass, so a large response
    // cannot starve a small one. Triggered on socket space release and
    // after new writes / terminal deferrals; credit arrival uses the
    // cheaper pump_one instead.
    void pump_response_output() {
        pump_pending_tail_terminals();
        if (pump_in_progress_ || pump_order_.empty()) {
            return;
        }
        pump_in_progress_ = true;
        std::vector<uint64_t> done;
        // True round-robin (design §3.4): the rotation cursor survives
        // across pump passes. Each pass walks the requests currently in
        // pump_order_ front-to-back, advances one quantum each, and
        // re-queues them at the back; the next pass starts where this
        // one ended, so a low-id large response can never claim every
        // pass's first slot.
        const size_t rounds = pump_order_.size();
        for (size_t i = 0; i < rounds; ++i) {
            if (pump_order_.empty()) {
                break;
            }
            const uint64_t id = pump_order_.front();
            pump_order_.pop_front();
            ResponseMap::iterator it = responses_.find(id);
            if (it == responses_.end()) {
                // Completed/erased since enqueue: drop from the rotation.
                continue;
            }
            ResponseState& state = it->second;
            state.in_pump_order = false;
            if (state.credit == 0 && !state.terminal_pending && !state.head_pending) {
                // No credit and no deferred terminal: this request can
                // make no progress on wire space alone; its credit
                // arrival drives pump_one directly. Drop it from the
                // rotation so the global pass does not re-examine it
                // every frame.
                continue;
            }
            const bool progressed = advance_pending(state, id, capsid::protocol::kMaxPayloadSize);
            if (!state.has_pending() && state.terminal_pending) {
                TerminalPending terminal = state.terminal;
                state.terminal_pending = false;
                if (try_send_terminal(id, state, terminal)) {
                    done.push_back(id);
                    continue; // erased below; not requeued
                }
            }
            if (progressed) {
                update_poll();
            }
            if (state.head_pending || state.has_pending() || state.terminal_pending) {
                state.in_pump_order = true;
                pump_order_.push_back(id);
            }
        }
        for (std::vector<uint64_t>::const_iterator id = done.begin(); id != done.end(); ++id) {
            ResponseMap::iterator it = responses_.find(*id);
            if (it != responses_.end()) {
                erase_response(it);
                remember_terminal(*id);
            }
        }
        pump_in_progress_ = false;
    }

    void send_window_update(uint64_t id, uint32_t credit) {
        capsid::protocol::Frame frame;
        frame.type = capsid::protocol::kWindowUpdate;
        frame.flags = 0;
        frame.request_id = id;
        capsid::protocol::append_u32(&frame.payload, credit);
        queue_output(frame);
    }

    void send_error(uint64_t id, const std::string& message, uint32_t flags = 0,
                    bool debugger_terminated = false) {
        if (id != 0) {
            ResponseMap::iterator state_it = responses_.find(id);
            if (state_it != responses_.end()) {
                // Discard the unsent body, then guarantee the error
                // terminal (defer when the queue is full).
                reject_pending(state_it->second, "request failed");
                state_it->second.phase = ResponsePhase::kFailurePending;
                TerminalPending terminal;
                terminal.kind = TerminalPending::Kind::kResponseError;
                terminal.message = message;
                terminal.error_flags = flags;
                terminal.debugger_terminated = debugger_terminated;
                queue_terminal_or_defer(id, terminal);
                return;
            }
        }
        // Startup / broadcast errors (id == 0) or already-erased
        // requests: no response state is waiting. The queue cannot be
        // saturated at startup; send directly.
        capsid::protocol::Frame frame;
        frame.type = capsid::protocol::kError;
        frame.flags = flags;
        frame.request_id = id;
        const size_t size = std::min<size_t>(message.size(), error_payload_capacity());
        frame.payload.assign(message.begin(), message.begin() + size);
        queue_output(frame);
    }

    void send_simple(uint16_t type, uint64_t id, uint32_t flags = 0) {
        capsid::protocol::Frame frame;
        frame.type = type;
        frame.flags = flags;
        frame.request_id = id;
        queue_output(frame);
    }

    void send_payload(uint16_t type, uint64_t id, uint32_t flags, const std::uint8_t* payload,
                      std::size_t payload_size) {
        capsid::protocol::Frame frame;
        frame.type = type;
        frame.flags = flags;
        frame.request_id = id;
        frame.payload.assign(payload, payload + payload_size);
        queue_output(frame);
    }

    bool queue_response_head(const capsid::protocol::Frame& frame,
                             ResponseState* direct_state = NULL) {
        ResponseState* target_state = direct_state;
        if (!target_state) {
            const auto found = responses_.find(frame.request_id);
            if (found == responses_.end()) {
                return false;
            }
            target_state = &found->second;
        }
        if (target_state->head_pending || frame.payload.size() > config_.max_queued_bytes ||
            capsid::protocol::kHeaderSize > config_.max_queued_bytes - frame.payload.size()) {
            return false;
        }
        if (has_output_capacity(capsid::protocol::kHeaderSize + frame.payload.size()))
            return queue_output(frame);
        if (channels_) {
            std::string error;
            // ChannelIO commits only after its writer succeeds. Validate a
            // deferred head without changing channel ownership or emitting it.
            channels_->transmit(
                frame, [](const capsid::protocol::Frame&, void*) { return false; }, nullptr,
                &error);
            if (!error.empty())
                return false;
        }
        target_state->pending_head = frame;
        target_state->head_pending = true;
        enqueue_pump(frame.request_id);
        return true;
    }

    bool queue_output(const capsid::protocol::Frame& frame) {
        if (channels_ && frame.type == capsid::protocol::kResponseHead &&
            !(frame.flags & capsid::protocol::kFlagResponseUpgrade)) {
            std::string error;
            return channels_->transmit(frame, raw_output_writer, this, &error);
        }
        return queue_output_bytes(frame.type, frame.flags, frame.request_id,
                                  frame.payload.empty() ? NULL : &frame.payload[0],
                                  frame.payload.size(), frame.version);
    }

    static bool raw_output_writer(const capsid::protocol::Frame& frame, void* opaque) {
        WorkerRuntime* self = static_cast<WorkerRuntime*>(opaque);
        return self->queue_output_bytes(frame.type, frame.flags, frame.request_id,
                                        frame.payload.empty() ? NULL : frame.payload.data(),
                                        frame.payload.size(), frame.version);
    }

    // Fast path: writes as many bytes as credit and wire capacity allow,
    // segmented to kMaxPayloadSize. The caller turns kWouldBlock into a
    // pending entry (JS view held, no native copy) and the pump advances
    // the remainder. Never raises RangeError on pressure (contract #3).
    EnqueueResult queue_response_bytes_fast(uint64_t request_id, const uint8_t* payload,
                                            size_t payload_size, ResponseState* state,
                                            size_t* sent_out = NULL) {
        if (!payload || payload_size == 0 || !state) {
            return EnqueueResult::kFatal;
        }
        if (state->head_pending) {
            if (sent_out)
                *sent_out = 0;
            return EnqueueResult::kWouldBlock;
        }
        size_t sent = 0;
        while (sent < payload_size && state->credit > 0) {
            const size_t remaining = payload_size - sent;
            size_t chunk_size = static_cast<size_t>(std::min<uint64_t>(
                std::min<uint64_t>(remaining, capsid::protocol::kMaxPayloadSize), state->credit));
            const size_t cap = wire_payload_capacity();
            if (chunk_size > cap) {
                chunk_size = cap;
            }
            if (chunk_size == 0) {
                break;
            }
            const size_t wire = chunk_size + capsid::protocol::kHeaderSize;
            if (!has_output_capacity(wire)) {
                break;
            }
            if (!outbound_.append(capsid::protocol::kResponseBody, 0, request_id, payload + sent,
                                  chunk_size, capsid::protocol::kVersion)) {
                return EnqueueResult::kFatal;
            }
            sent += chunk_size;
            state->credit -= chunk_size;
            account_response_body_bytes(state, chunk_size);
        }
        if (sent > 0) {
            update_poll();
        }
        if (sent_out != NULL) {
            *sent_out = sent;
        }
        return sent == payload_size ? EnqueueResult::kQueued : EnqueueResult::kWouldBlock;
    }

    static void account_response_body_bytes(ResponseState* state, size_t size) {
        if (!state || size == 0) {
            return;
        }
        const uint64_t amount = static_cast<uint64_t>(size);
        if (state->response_body_bytes_accepted > std::numeric_limits<uint64_t>::max() - amount) {
            state->response_body_bytes_accepted = std::numeric_limits<uint64_t>::max();
            return;
        }
        state->response_body_bytes_accepted += amount;
    }

    bool queue_output_bytes(uint16_t type, uint32_t flags, uint64_t request_id,
                            const uint8_t* payload, size_t payload_size,
                            uint16_t version = capsid::protocol::kVersion) {
        if (payload_size > capsid::protocol::kMaxPayloadSize) {
            return false;
        }
        const size_t wire_size = capsid::protocol::kHeaderSize + payload_size;
        if (!has_output_capacity(wire_size)) {
            return false;
        }
        if (!outbound_.append(type, flags, request_id, payload, payload_size, version)) {
            return false;
        }
        update_poll();
        return true;
    }

    bool has_output_capacity(size_t additional) const {
        // Contract #8: the encoded outbound wire queue never exceeds
        // max_queued_bytes. Unsent PendingWrite native snapshots live
        // outside outbound_ and enter this budget frame-by-frame as wire
        // space and response credit become available.
        const size_t limit = config_.max_queued_bytes;
        const size_t queued = outbound_.logical_size();
        return queued <= limit && additional <= limit - queued;
    }

    // Largest payload that fits the wire queue right now, after the
    // frame header. A queue smaller than one frame still accepts
    // payloads up to limit - header (segmented), never zero-sized
    // frames.
    size_t wire_payload_capacity() const {
        const size_t limit = config_.max_queued_bytes;
        const size_t queued = outbound_.logical_size();
        if (queued > limit || limit - queued < capsid::protocol::kHeaderSize) {
            return 0;
        }
        return limit - queued - capsid::protocol::kHeaderSize;
    }

    // Largest error payload that fits a single frame in this queue:
    // never exceed the wire budget, so a long error message cannot
    // wedge the terminal forever (design §3.5).
    size_t error_payload_capacity() const {
        const size_t limit = config_.max_queued_bytes;
        const size_t max_by_queue =
            limit > capsid::protocol::kHeaderSize ? limit - capsid::protocol::kHeaderSize : 0;
        return std::min<size_t>(capsid::protocol::kMaxPayloadSize, max_by_queue);
    }

    // Production writer for OutboundBuffer: the IPC socket, with
    // EINTR retried and EAGAIN mapped to a stall.
    struct WriterOpaque {
        int fd;
        uint64_t calls;
        // Diag-only: write syscalls per frame type. Indexed by the
        // frame type from the frame header at the write cursor; a
        // resume after EAGAIN points mid-frame and is skipped.
        bool diag;
        const CapsidWorkerIo* io;
        std::array<uint64_t, 32> frame_types{};
    };

    static ssize_t socket_writer(const uint8_t* data, size_t size, void* opaque) {
        WriterOpaque* state = static_cast<WriterOpaque*>(opaque);
        state->calls += 1;
        if (state->diag && size >= capsid::protocol::kHeaderSize) {
            const uint16_t type =
                static_cast<uint16_t>(data[6]) | static_cast<uint16_t>(data[7] << 8);
            if (type < state->frame_types.size()) {
                state->frame_types[type] += 1;
            }
        }
        for (;;) {
            const ssize_t count = write_socket(state->fd, data, size);
            if (count >= 0) {
                return count;
            }
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return 0; // stall
            }
            return -1;
        }
    }

    static ssize_t runtime_writer(const uint8_t* data, size_t size, void* opaque) {
        auto* state = static_cast<WriterOpaque*>(opaque);
        if (state->io && state->io->write)
            return state->io->write(data, size, socket_writer, opaque, state->io->opaque);
        return socket_writer(data, size, opaque);
    }

    void flush_output() {
        PhaseGuard guard(this, WorkerPhase::kFlush);
        writer_opaque_.fd = fd_;
        writer_opaque_.calls = 0;
        writer_opaque_.diag = diag_enabled_;
        writer_opaque_.io = io_;
        writer_opaque_.frame_types.fill(0);
        if (!outbound_.flush(runtime_writer, &writer_opaque_)) {
            shutdown();
            return;
        }
        if (diag_enabled_ && writer_opaque_.calls > 0) {
            flush_syscall_samples_ += 1;
            flush_syscall_total_ += writer_opaque_.calls;
            for (size_t i = 0; i < writer_opaque_.frame_types.size(); ++i) {
                flush_type_total_[i] += writer_opaque_.frame_types[i];
            }
            if (flush_syscall_samples_ % 200 == 0) {
                const uint64_t named = flush_type_total_[capsid::protocol::kResponseHead] +
                                       flush_type_total_[capsid::protocol::kResponseBody] +
                                       flush_type_total_[capsid::protocol::kResponseEnd] +
                                       flush_type_total_[capsid::protocol::kWindowUpdate];
                std::fprintf(stderr,
                             "FLUSH syscalls=%llu samples=%llu avg=%.2f"
                             " types(head=%llu body=%llu end=%llu"
                             " win=%llu other=%llu)\n",
                             static_cast<unsigned long long>(flush_syscall_total_),
                             static_cast<unsigned long long>(flush_syscall_samples_),
                             static_cast<double>(flush_syscall_total_) / flush_syscall_samples_,
                             static_cast<unsigned long long>(
                                 flush_type_total_[capsid::protocol::kResponseHead]),
                             static_cast<unsigned long long>(
                                 flush_type_total_[capsid::protocol::kResponseBody]),
                             static_cast<unsigned long long>(
                                 flush_type_total_[capsid::protocol::kResponseEnd]),
                             static_cast<unsigned long long>(
                                 flush_type_total_[capsid::protocol::kWindowUpdate]),
                             static_cast<unsigned long long>(flush_syscall_total_ - named));
            }
        }
        pump_pending_tail_terminals();
        pump_channels();
        if (outbound_.drained()) {
            pump_response_output();
        }
        update_poll();
    }

    void flush_blocking() {
        // Startup path: the descriptor is still in blocking mode, so
        // the writer's single call sends everything buffered. The writer
        // reads the full WriterOpaque — handing it the bare fd pointer
        // aliases past an int and trips UBSan's invalid-bool load on the
        // diag flag.
        WriterOpaque opaque;
        opaque.fd = fd_;
        opaque.calls = 0;
        opaque.diag = false;
        opaque.io = io_;
        outbound_.flush(runtime_writer, &opaque);
    }

    void update_poll() {
        if (shutting_down_ || !poll_started_ ||
            uv_is_closing(reinterpret_cast<uv_handle_t*>(&poll_))) {
            return;
        }
        int events = UV_READABLE;
        if (!outbound_.drained()) {
            events |= UV_WRITABLE;
        }
        // Re-arming an unchanged uv_poll_t invalidates pending kqueue events
        // for this fd. A writable callback must not erase a same-batch read.
        if (events == poll_events_)
            return;
        poll_events_ = events;
        uv_poll_start(&poll_, poll_events_, poll_callback);
    }

    bool has_binding_shutdown_callbacks() const {
        for (size_t i = 0; i < binding_tables_.size(); ++i) {
            if (!binding_tables_[i].shutdown_callbacks.empty()) {
                return true;
            }
        }
        return false;
    }

    static void binding_shutdown_timer_callback(uv_timer_t* timer) {
        WorkerRuntime* self = static_cast<WorkerRuntime*>(timer->data);
        if (!self || self->shutting_down_) {
            return;
        }
        self->binding_shutdown_timed_out_ = true;
        std::fprintf(stderr, "BINDING SHUTDOWN TIMEOUT: %llu ms exceeded (%zu pending)\n",
                     static_cast<unsigned long long>(kBindingShutdownTimeoutMs),
                     self->binding_shutdown_pending_ids_.size());
        std::fflush(stderr);
        self->flush_blocking();
        self->shutdown();
    }

    static JSValue on_binding_shutdown_settled(JSContext* ctx, JSValueConst, int argc,
                                               JSValueConst* argv, int magic, JSValue* func_data) {
        WorkerRuntime* self = binding_worker_from_context(ctx);
        if (!self || self->shutting_down_ || self->destroying_runtimes_ ||
            !self->binding_shutdown_in_progress_) {
            return JS_UNDEFINED;
        }
        const bool rejected = magic != 0;
        if (rejected && argc > 0 && !self->binding_shutdown_timed_out_) {
            std::string binding_id;
            if (!JS_IsUndefined(func_data[1])) {
                size_t len = 0;
                const char* text = JS_ToCStringLen(ctx, &len, func_data[1]);
                if (text != NULL) {
                    binding_id.assign(text, len);
                    JS_FreeCString(ctx, text);
                }
            }
            std::string detail = to_string(ctx, argv[0]);
            if (!binding_id.empty()) {
                self->redact_binding_log(binding_id, &detail);
            }
            std::fprintf(stderr, "BINDING SHUTDOWN ERROR (%s): %s\n",
                         binding_id.empty() ? "unknown" : binding_id.c_str(), detail.c_str());
            std::fflush(stderr);
        }
        uint64_t shutdown_id = 0;
        if (capsid::binding_call_id_from_js(ctx, func_data[0], &shutdown_id)) {
            self->binding_shutdown_pending_ids_.erase(shutdown_id);
        }
        if (!self->binding_shutdown_dispatching_ &&
            (self->binding_shutdown_timed_out_ || self->binding_shutdown_pending_ids_.empty())) {
            self->flush_blocking();
            self->shutdown();
        }
        return JS_UNDEFINED;
    }

    void begin_graceful_shutdown() {
        if (shutting_down_ || binding_shutdown_in_progress_) {
            return;
        }
        cancel_all_tails_local();
        if (poisoned_ || destroying_runtimes_ || runtime_ == NULL ||
            !has_binding_shutdown_callbacks()) {
            shutdown();
            return;
        }
        binding_shutdown_in_progress_ = true;
        binding_shutdown_dispatching_ = true;
        binding_shutdown_timed_out_ = false;
        binding_shutdown_pending_ids_.clear();

        // Quiesce User/RPC queues and Host channels while keeping the shared
        // libuv loop and Binding runtimes alive for bounded onShutdown I/O.
        while (!pending_binding_calls_.empty()) {
            cancel_all_binding_calls_for_request(pending_binding_calls_.begin()->second.request_id);
        }
        teardown_all_binding_handles(false);
        teardown_all_binding_streams();
        binding_scheduler_.detach();
        binding_scheduler_.clear_queues();
        clear_connections();
        if (channels_) {
            channels_->teardown_all(capsid::protocol::kCancelShutdown);
        }
        if (deadline_timer_initialized_) {
            if (deadline_timer_started_) {
                uv_timer_stop(&deadline_timer_);
                deadline_timer_started_ = false;
            }
            if (!uv_is_closing(reinterpret_cast<uv_handle_t*>(&deadline_timer_))) {
                uv_close(reinterpret_cast<uv_handle_t*>(&deadline_timer_), NULL);
            }
            deadline_timer_initialized_ = false;
        }

        // Single absolute monotonic deadline shared across Layer 1 (QuickJS
        // interrupt handler) and Layer 2 (libuv hard timer); never refreshed.
        binding_shutdown_deadline_ns_ = uv_hrtime() + kBindingShutdownTimeoutNs;
        if (uv_timer_init(TJS_GetLoop(runtime_), &binding_shutdown_timer_) != 0) {
            binding_shutdown_dispatching_ = false;
            shutdown();
            return;
        }
        binding_shutdown_timer_.data = this;
        binding_shutdown_timer_initialized_ = true;
        if (uv_timer_start(&binding_shutdown_timer_, binding_shutdown_timer_callback,
                           kBindingShutdownTimeoutMs, 0) != 0) {
            binding_shutdown_dispatching_ = false;
            shutdown();
            return;
        }
        binding_shutdown_timer_started_ = true;

        // Run registered onShutdown callbacks in reverse Binding creation order
        // and LIFO within each Binding, under each Binding's own capability gate.
        for (size_t idx = binding_tables_.size(); idx > 0; --idx) {
            if (binding_shutdown_timed_out_ || shutting_down_) {
                break;
            }
            BindingRuntimeMethodTable& table = binding_tables_[idx - 1];
            if (table.ctx == NULL || table.shutdown_callbacks.empty()) {
                continue;
            }
            std::vector<JSValue> callbacks;
            callbacks.swap(table.shutdown_callbacks);
            BindingWindowGuard binding_window(current_binding_id_, current_binding_request_id_,
                                              table.id, 0);
            for (size_t cb_idx = callbacks.size(); cb_idx > 0; --cb_idx) {
                JSValue cb = callbacks[cb_idx - 1];
                callbacks[cb_idx - 1] = JS_UNDEFINED;
                if (binding_shutdown_timed_out_ || shutting_down_) {
                    JS_FreeValue(table.ctx, cb);
                    continue;
                }
                JSValue ret = JS_Call(table.ctx, cb, JS_UNDEFINED, 0, NULL);
                JS_FreeValue(table.ctx, cb);
                if (JS_IsException(ret)) {
                    JSValue exc = JS_GetException(table.ctx);
                    if (!binding_shutdown_timed_out_) {
                        std::string detail = to_string(table.ctx, exc);
                        redact_binding_log(table.id, &detail);
                        std::fprintf(stderr, "BINDING SHUTDOWN ERROR (%s): %s\n", table.id.c_str(),
                                     detail.c_str());
                        std::fflush(stderr);
                    }
                    JS_FreeValue(table.ctx, exc);
                    continue;
                }
                if (JS_IsObject(ret) || JS_IsFunction(table.ctx, ret)) {
                    JSValue resolved =
                        JS_Call(table.ctx, table.promise_resolve, table.promise_ctor, 1, &ret);
                    JS_FreeValue(table.ctx, ret);
                    if (JS_IsException(resolved)) {
                        JSValue exc = JS_GetException(table.ctx);
                        if (!binding_shutdown_timed_out_) {
                            std::string detail = to_string(table.ctx, exc);
                            redact_binding_log(table.id, &detail);
                            std::fprintf(stderr, "BINDING SHUTDOWN ERROR (%s): %s\n",
                                         table.id.c_str(), detail.c_str());
                            std::fflush(stderr);
                        }
                        JS_FreeValue(table.ctx, exc);
                        continue;
                    }
                    const uint64_t shutdown_id = next_binding_shutdown_id_++;
                    JSValue fn_data[2] = {
                        capsid::binding_call_id_to_js(table.ctx, shutdown_id),
                        JS_NewStringLen(table.ctx, table.id.data(), table.id.size()),
                    };
                    if (JS_IsException(fn_data[0]) || JS_IsException(fn_data[1])) {
                        JS_FreeValue(table.ctx, fn_data[0]);
                        JS_FreeValue(table.ctx, fn_data[1]);
                        JS_FreeValue(table.ctx, resolved);
                        continue;
                    }
                    JSValue on_ok = JS_NewCFunctionData2(table.ctx, on_binding_shutdown_settled,
                                                         "onShutdownFulfilled", 1, 0, 2, fn_data);
                    JSValue on_err = JS_NewCFunctionData2(table.ctx, on_binding_shutdown_settled,
                                                          "onShutdownRejected", 1, 1, 2, fn_data);
                    JS_FreeValue(table.ctx, fn_data[0]);
                    JS_FreeValue(table.ctx, fn_data[1]);
                    if (JS_IsException(on_ok) || JS_IsException(on_err)) {
                        JS_FreeValue(table.ctx, on_ok);
                        JS_FreeValue(table.ctx, on_err);
                        JS_FreeValue(table.ctx, resolved);
                        continue;
                    }
                    binding_shutdown_pending_ids_.insert(shutdown_id);
                    JSValue then_args[2] = {on_ok, on_err};
                    JSValue chained =
                        JS_Call(table.ctx, table.promise_then, resolved, 2, then_args);
                    JS_FreeValue(table.ctx, on_ok);
                    JS_FreeValue(table.ctx, on_err);
                    JS_FreeValue(table.ctx, resolved);
                    if (JS_IsException(chained)) {
                        binding_shutdown_pending_ids_.erase(shutdown_id);
                        JSValue exc = JS_GetException(table.ctx);
                        JS_FreeValue(table.ctx, exc);
                    } else {
                        JS_FreeValue(table.ctx, chained);
                    }
                } else {
                    JS_FreeValue(table.ctx, ret);
                }
            }
            for (size_t i = 0; i < callbacks.size(); ++i) {
                JS_FreeValue(table.ctx, callbacks[i]);
            }
        }

        binding_shutdown_dispatching_ = false;
        if (binding_shutdown_timed_out_) {
            std::fprintf(stderr, "BINDING SHUTDOWN TIMEOUT: %llu ms exceeded\n",
                         static_cast<unsigned long long>(kBindingShutdownTimeoutMs));
            std::fflush(stderr);
            flush_blocking();
            shutdown();
            return;
        }
        if (binding_shutdown_pending_ids_.empty()) {
            flush_blocking();
            shutdown();
            return;
        }
        flush_output();
    }

    void shutdown() {
        if (shutting_down_) {
            return;
        }
        shutting_down_ = true;
        stop_inspector_timers_and_abort();
        notify_event_sources_final(0);
        if (diag_enabled_ && !destroying_runtimes_ && ctx_ != NULL &&
            JS_IsFunction(ctx_, binding_init_stats_fn_)) {
            JSValue arr = JS_Call(ctx_, binding_init_stats_fn_, JS_UNDEFINED, 0, NULL);
            if (!JS_IsException(arr) && JS_IsArray(arr)) {
                int32_t vals[5] = {0, 0, 0, 0, 0};
                for (uint32_t i = 0; i < 5; ++i) {
                    JSValue el = JS_GetPropertyUint32(ctx_, arr, i);
                    JS_ToInt32(ctx_, &vals[i], el);
                    JS_FreeValue(ctx_, el);
                }
                std::fprintf(stderr,
                             "BINDING_INIT_DIAG bridge_init=%d http_tracking=%d req_brands=%d "
                             "res_brands=%d active_js_requests=%d\n",
                             vals[0], vals[1], vals[2], vals[3], vals[4]);
                std::fflush(stderr);
            } else if (JS_IsException(arr)) {
                JSValue exc = JS_GetException(ctx_);
                JS_FreeValue(ctx_, exc);
            }
            JS_FreeValue(ctx_, arr);
        }
        teardown_all_binding_handles(false);
        teardown_all_binding_streams();
        binding_scheduler_.detach();
        binding_scheduler_.clear_queues();
        clear_connections();
        if (channels_)
            channels_->teardown_all(capsid::protocol::kCancelShutdown);
        if (poll_started_) {
            uv_poll_stop(&poll_);
            if (!uv_is_closing(reinterpret_cast<uv_handle_t*>(&poll_))) {
                uv_close(reinterpret_cast<uv_handle_t*>(&poll_), NULL);
            }
            poll_started_ = false;
        }
        if (deadline_timer_initialized_) {
            if (deadline_timer_started_) {
                uv_timer_stop(&deadline_timer_);
                deadline_timer_started_ = false;
            }
            if (!uv_is_closing(reinterpret_cast<uv_handle_t*>(&deadline_timer_))) {
                uv_close(reinterpret_cast<uv_handle_t*>(&deadline_timer_), NULL);
            }
            deadline_timer_initialized_ = false;
        }
        if (binding_shutdown_timer_initialized_) {
            if (binding_shutdown_timer_started_) {
                uv_timer_stop(&binding_shutdown_timer_);
                binding_shutdown_timer_started_ = false;
            }
            if (!uv_is_closing(reinterpret_cast<uv_handle_t*>(&binding_shutdown_timer_))) {
                uv_close(reinterpret_cast<uv_handle_t*>(&binding_shutdown_timer_), NULL);
            }
            binding_shutdown_timer_initialized_ = false;
        }
        if (runtime_) {
            TJS_Stop(runtime_);
        }
    }

    int fd_;
    int network_namespace_fd_;
    const CapsidWorkerIo* io_;
    TJSRuntime* runtime_;
    JSContext* ctx_;
    uv_poll_t poll_;
    bool poll_started_;
    uv_timer_t deadline_timer_;
    bool deadline_timer_initialized_;
    bool deadline_timer_started_;
    int poll_events_;
    capsid::OutboundBuffer outbound_;
    WriterOpaque writer_opaque_;
    bool pump_in_progress_;
    uint64_t diag_samples_;
    uint64_t flush_syscall_samples_;
    uint64_t flush_syscall_total_;
    std::array<uint64_t, 32> flush_type_total_{};
    uint64_t bridge_calls_;
    uint64_t bridge_us_;
    bool diag_enabled_;
    volatile WorkerPhase current_phase_;
    uint64_t phase_counts_[5];
    uint64_t phase_samples_;
    bool shutting_down_;
    capsid::protocol::Parser parser_;
    capsid::WorkerStartupState startup_state_;
    std::unique_ptr<capsid::ChannelIO> channels_;
    uint64_t channel_clock_ms_ = 0;
    std::map<uint32_t, ConnectionOwner> connections_;
    std::map<uint64_t, ConnectionOwner> pending_connections_;
    uint64_t next_dial_id_ = 1;
    std::deque<capsid::protocol::Frame> channel_controls_;
    bool channel_pump_active_ = false;
    WorkerConfig config_;
    std::vector<uint8_t> bundle_;
    bool bundle_is_trusted_bytecode_;
    std::string bundle_name_;
    // Binding v1 descriptors in arrival order; empty for zero-binding
    // workers. No Binding Runtime is created when this stays empty.
    std::vector<capsid::WorkerBindingDescriptor> bindings_;
    // §7.3: per-Binding policies, compiled from the descriptors above and
    // fully separate from the User policy in config_.
    capsid::BindingPolicySet binding_policies_;
    std::vector<BindingRuntimeMethodTable> binding_tables_;
    // Native capability identity. Non-empty only inside method dispatch or
    // an async continuation captured from that dispatch.
    std::string current_binding_id_;
    uint64_t current_binding_request_id_ = 0;
    // Plaintext exists only in the worker's Binding startup snapshot and is
    // used here solely to redact Binding log message/fields before IPC.
    std::map<std::string, std::vector<std::string>> binding_log_secret_values_;
    // Import authorization identity used only while a package graph is
    // linked/evaluated. Native resource and operation gates never consult it.
    std::string loading_binding_id_;
    BindingRuntimeMethodTable* loading_binding_table_ = NULL;
    // Bounded graceful Binding onShutdown state (Layer 1 interrupt + Layer 2 timer).
    bool binding_shutdown_in_progress_ = false;
    bool binding_shutdown_dispatching_ = false;
    bool binding_shutdown_timed_out_ = false;
    uint64_t binding_shutdown_deadline_ns_ = 0;
    uint64_t next_binding_shutdown_id_ = 1;
    std::set<uint64_t> binding_shutdown_pending_ids_;
    uv_timer_t binding_shutdown_timer_;
    bool binding_shutdown_timer_initialized_ = false;
    bool binding_shutdown_timer_started_ = false;
    // True while TJS_NewRuntimeOptions bootstraps the Binding Runtime, so
    // the shared bootstrap() switches to the bridge-less native shape.
    bool bootstrapping_binding_runtime_;
    bool fail_request_end_bridge_ = false;
    ResponseMap responses_;
    capsid::protocol::Frame head_frame_scratch_;
    capsid::protocol::Frame incoming_frame_scratch_;
    std::vector<uint8_t> stream_coalesce_scratch_;
    std::vector<capsid::WorkerRequestHeaderView> request_header_views_scratch_;
    capsid::RequestTokenPool token_pool_;
    // Round-robin rotation order for pump_response_output (design §3.4):
    // a request is enqueued on begin and rotated to the back after each
    // pass, so the pump cursor persists across passes.
    std::deque<uint64_t> pump_order_;
    // Bounded tombstone of ids whose response has ended (see
    // remember_terminal).
    BoundedIdSet terminal_requests_;
    BoundedIdSet cancelled_requests_;
    std::map<std::string, StorageNamespace> storage_;
    std::set<std::string> storage_allow_audited_;
    std::set<std::string> stdio_allow_audited_;
    std::set<std::string> fs_allow_audited_;
    JSValue application_handler_;
    JSValue application_handler_this_;
    bool in_user_top_level_eval_ = false;
    JSValue begin_request_;
    JSValue request_chunk_;
    JSValue request_end_;
    JSValue cancel_request_;
    JSValue handle_slow_result_;
    JSValue fail_fast_request_;
    JSValue settle_js_request_;
    JSValue intrinsic_promise_then_;
    JSValue intrinsic_promise_resolve_;
    JSValue intrinsic_promise_ctor_;
    JSValue intrinsic_promise_proto_;
    JSValue intrinsic_promise_species_getter_;
    JSValue intrinsic_function_proto_;
    JSValue intrinsic_func_has_instance_;
    JSValue attach_stream_reader_;
    JSValue is_fetch_channel_stream_;
    JSValue fetch_channel_stream_state_;
    const uint8_t* fetch_channel_stream_flag_;
    JSValue native_stream_get_reader_;
    JSValue native_stream_read_;
    JSValue readable_stream_proto_;
    JSValue wrapped_stream_get_reader_;
    JSValue default_reader_proto_;
    JSValue wrapped_reader_read_;
    JSValue close_event_sources_;
    JSValue clear_user_timing_scope_;
    bool top_level_has_user_timing_ = false;
    JSAtom atom_then_;
    JSAtom atom_constructor_;
    JSAtom atom_symbol_species_;
    JSAtom atom_symbol_has_instance_;
    JSAtom atom_done_;
    JSAtom atom_value_;
    JSAtom atom_read_;
    JSAtom atom_get_reader_;
    JSAtom atom_cancelled_;
    JSAtom atom_response_reader_;
    JSClassID stream_pump_class_id_;
    JSClassID execution_context_class_id_;
    JSValue execution_context_proto_;
    JSValue execution_context_ctor_;
    JSValue module_worker_env_;
    FlatU64Map<TailGroup> candidate_tail_groups_;
    FlatU64Map<TailGroup> published_tail_groups_;
    std::deque<PendingTailTerminal> pending_tail_terminals_;
    JSValue microtask_error_reporter_;
    uint64_t next_token_generation_;
    FlatU64Map<RequestToken*> token_registry_;
    FlatU64Map<RequestToken*> http_tokens_by_request_id_;
    size_t active_connection_tokens_ = 0;
    RequestToken* retired_connection_tokens_ = nullptr;
    RequestToken* current_token_;
    // §7.4 poison state machine. Idempotent: the first reason wins
    // (poison_reason_), later triggers only increment poison_triggers_;
    // poison_deadline_ns_ is an independent monotonic deadline checked by
    // the interrupt handler and the deadline tick.
    bool poisoned_;
    const char* poison_reason_;
    uint64_t poison_started_ns_;
    uint64_t poison_deadline_ns_;
    uint64_t poison_triggers_;
    bool poison_exit_started_;
    // Set by settle_request (the normal completion path runs no drain);
    // the deadline tick performs the post-settle reclaim. Reclaim also
    // re-arms itself while a token's completion chain is still actively
    // unwinding. Each RequestToken owns its non-extendable retry budget.
    bool reclaim_pending_;
    bool gc_skipped_since_settle_;
    // Host diagnostic requests must cross an already-scheduled reclaim tick.
    // Count replies without retaining frames or changing the wire protocol.
    uint64_t pending_memory_metrics_;
    // Sum of refs over live tokens (registry owner + captured jobs and
    // native resources). Must reach zero before exit; printed in diag.
    uint64_t retained_refs_;
    uint64_t interrupted_request_id_;
    uint64_t audit_window_started_ns_;
    uint32_t audit_window_count_;
    std::string audit_repeat_key_;
    uint32_t audit_repeat_count_;
    // ---- Single-Worker Developer CDP Debugger (single-worker-cdp.md §7.3–7.5) ----

#if defined(CAPSID_DEBUGGER_ENABLED) && CAPSID_DEBUGGER_ENABLED && defined(QJS_DEBUGGER)
    static const size_t kInspectorActiveInboxCapBytes = 16u * 1024u * 1024u;
    static const size_t kInspectorPendingInboxCapBytes = 16u * 1024u * 1024u;
    static const size_t kInspectorPendingInboxCapMsgs = 2048u;
#endif
    static const size_t kInspectorDeferredFramesCapBytes = 16u * 1024u * 1024u;
    static const size_t kInspectorDeferredFramesCapCount = 2048u;
#if defined(CAPSID_DEBUGGER_ENABLED) && CAPSID_DEBUGGER_ENABLED && defined(QJS_DEBUGGER)
    static const size_t kInspectorCrossTargetReassemblyCapBytes = 32u * 1024u * 1024u;
    static const size_t kInspectorAppSnapshotCapBytes = 128u * 1024u * 1024u;
    static const size_t kInspectorBindingSnapshotCapBytes = 64u * 1024u * 1024u;
#endif
    static const uint64_t kInspectorAckCoalesceBytes = 256u * 1024u;
    static const uint64_t kInspectorAckCoalesceFrames = 64u;

    struct PendingCdpMessage {
        uint32_t conn_seq = 0;
        std::string json;
    };

    struct InspectorTarget {
        BindingCallScope* eval_scope = NULL;
        WorkerRuntime* owner = NULL;
        uint64_t target_id = 0;
        uint8_t kind = capsid::protocol::kInspectorTargetApp;
        std::string name;
        std::string uuid;
        size_t binding_table_index = 0;
        TJSRuntime* tjs_rt = NULL;
        JSContext* ctx = NULL;
#if defined(CAPSID_DEBUGGER_ENABLED) && CAPSID_DEBUGGER_ENABLED && defined(QJS_DEBUGGER)
        QJSCdpSession* session = NULL;
        QJSDebugSignal* signal = NULL;
#endif
        uint32_t active_conn_seq = 0;
        uint32_t max_seen_conn_seq = 0;
        bool client_connected = false;
        bool paused = false;
        bool waiting_for_debugger = false;
        bool break_on_start = false;
        bool wait_on_start = false;
        bool saw_debugger_enable = false;
        bool saw_run_if_waiting = false;
        bool terminate_requested = false;
        bool abort_snapshot_flag = false;
        uint64_t pause_started_ns = 0;
        uv_timer_t profiler_timer;
        bool profiler_timer_init = false;
        bool profiler_active = false;
        uint64_t profiler_interval_ns = 1000000ULL;
        uint64_t profiler_next_sample_ns = 0;
        bool reassembling = false;
        uint32_t reassembly_conn_seq = 0;
        std::string reassembly_buf;
        std::deque<PendingCdpMessage> active_inbox;
        size_t active_inbox_bytes = 0;
        std::deque<PendingCdpMessage> pending_inbox;
        size_t pending_inbox_bytes = 0;
    };

    uint32_t compute_confirmed_capabilities() const {
        uint32_t caps =
            (config_.host_capabilities & capsid::protocol::kCapChannelConfirm)
                ? capsid::protocol::kCapDuplexChannel | capsid::protocol::kCapUpgrade |
                      capsid::protocol::kCapChannelLayoutA2 | capsid::protocol::kCapChannelConfirm |
                      (config_.host_capabilities & (capsid::protocol::kCapChannelCloseFinal |
                                                    capsid::protocol::kCapFetchUpgrade |
                                                    capsid::protocol::kCapConnectionLifetime))
                : 0;
        if (inspector_enabled_) {
            caps |= capsid::protocol::kCapInspector;
        }
        if (config_.worker_memory_budget != UINT64_MAX) {
            caps |= capsid::protocol::kCapWorkerMemory;
        }
        if (config_.module_worker_present) {
            caps |= capsid::protocol::kCapModuleWorker;
        }
        return caps;
    }

    TJSRuntime* find_binding_tjs_runtime_by_ctx(JSContext* ctx) const {
        for (size_t i = 0; i < binding_tables_.size(); ++i) {
            if (binding_tables_[i].ctx == ctx) {
                return binding_tables_[i].runtime;
            }
        }
        return NULL;
    }

    bool check_and_consume_binding_terminate(JSContext* ctx) {
        for (size_t i = 0; i < inspector_targets_.size(); ++i) {
            InspectorTarget* t = inspector_targets_[i];
            if (t && t->kind == capsid::protocol::kInspectorTargetBinding && t->ctx == ctx &&
                t->terminate_requested) {
                t->terminate_requested = false;
                return true;
            }
        }
        return false;
    }

    void fail_request_hard_terminated(uint64_t request_id, const std::string& reason,
                                      uint32_t error_flags = 0) {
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
                        terminate_published_tail(request_id, capsid::protocol::kTailCancelled);
                    }
                } else {
                    drop_candidate_tail_silent(request_id);
                }
            }
            if (!it->second.settled) {
                const bool debugger_terminated =
                    inspector_enabled_ && ready_sent_ && !shutting_down_ &&
                    !inspector_shutdown_prepared_ &&
                    (error_flags & capsid::protocol::kErrorFlagTimeout) == 0 &&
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

    InspectorTarget* find_inspector_target(uint64_t target_id) {
        for (size_t i = 0; i < inspector_targets_.size(); ++i) {
            if (inspector_targets_[i] && inspector_targets_[i]->target_id == target_id) {
                return inspector_targets_[i];
            }
        }
        return NULL;
    }

    bool binding_selected_for_inspector(const std::string& binding_id) const {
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

    bool send_inspector_control_frame(uint64_t target_id,
                                      const capsid::protocol::InspectorControlPayload& ctrl) {
        capsid::protocol::Frame frame;
        frame.type = capsid::protocol::kInspectorControl;
        frame.flags = 0;
        frame.request_id = target_id;
        if (!capsid::protocol::encode_inspector_control(ctrl, &frame.payload)) {
            return false;
        }
        return queue_output(frame);
    }

    void send_inspector_disconnect_request(uint64_t target_id, uint32_t conn_seq,
                                           uint16_t ws_close_code, const std::string& reason) {
        capsid::protocol::InspectorControlPayload ctrl;
        ctrl.op = capsid::protocol::kInspectorOpRequestTargetDisconnect;
        ctrl.conn_seq = conn_seq;
        ctrl.ws_close_code = ws_close_code;
        ctrl.disconnect_reason = reason;
        (void)send_inspector_control_frame(target_id, ctrl);
        flush_output();
    }

    void send_inspector_pause_state(uint64_t target_id, uint8_t state) {
        capsid::protocol::InspectorControlPayload ctrl;
        ctrl.op = capsid::protocol::kInspectorOpPauseStateChanged;
        ctrl.pause_state = state;
        (void)send_inspector_control_frame(target_id, ctrl);
        flush_output();
    }

    void emit_runtime_consumption_ack() {
        if (!inspector_enabled_ || !ready_sent_ || shutting_down_) {
            return;
        }
        if (runtime_consumed_bytes_ == last_acked_runtime_bytes_ &&
            runtime_consumed_frames_ == last_acked_runtime_frames_) {
            return;
        }
        capsid::protocol::InspectorControlPayload ctrl;
        ctrl.op = capsid::protocol::kInspectorOpRuntimeConsumptionAck;
        ctrl.cumulative_consumed_bytes = runtime_consumed_bytes_;
        ctrl.cumulative_consumed_frames = runtime_consumed_frames_;
        if (send_inspector_control_frame(0, ctrl)) {
            last_acked_runtime_bytes_ = runtime_consumed_bytes_;
            last_acked_runtime_frames_ = runtime_consumed_frames_;
            flush_output();
        }
    }

    void maybe_flush_runtime_consumption_ack(bool end_of_batch) {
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

    void account_runtime_frame_consumed(const capsid::protocol::Frame& frame) {
        runtime_consumed_bytes_ +=
            static_cast<uint64_t>(capsid::protocol::kHeaderSize) + frame.payload.size();
        runtime_consumed_frames_ += 1;
        maybe_flush_runtime_consumption_ack(false);
    }

    bool defer_runtime_frame(const capsid::protocol::Frame& frame) {
        const size_t wire_bytes = capsid::protocol::kHeaderSize + frame.payload.size();
        if (deferred_runtime_frames_.size() >= kInspectorDeferredFramesCapCount ||
            wire_bytes > kInspectorDeferredFramesCapBytes ||
            deferred_runtime_bytes_ > kInspectorDeferredFramesCapBytes - wire_bytes) {
            return false;
        }
        deferred_runtime_frames_.push_back(frame);
        deferred_runtime_bytes_ += wire_bytes;
        return true;
    }

    void drain_deferred_runtime_frames() {
        while (!deferred_runtime_frames_.empty() &&
               (inspector_paused_count_ == 0 || inspector_shutdown_prepared_) && !shutting_down_) {
            capsid::protocol::Frame frame = std::move(deferred_runtime_frames_.front());
            deferred_runtime_frames_.pop_front();
            const size_t wire_bytes = capsid::protocol::kHeaderSize + frame.payload.size();
            deferred_runtime_bytes_ =
                deferred_runtime_bytes_ >= wire_bytes ? deferred_runtime_bytes_ - wire_bytes : 0;
            if (!dispatch_runtime_frame(frame)) {
                send_error(frame.request_id, "invalid deferred IPC frame");
                flush_output();
                shutdown();
                return;
            }
            if (inspector_enabled_ && ready_sent_ && frame.type != capsid::protocol::kShutdown) {
                account_runtime_frame_consumed(frame);
            }
        }
        maybe_flush_runtime_consumption_ack(true);
    }

    static uint64_t saturating_add_u64(uint64_t base, uint64_t delta) {
        const uint64_t max_u64 = (std::numeric_limits<uint64_t>::max)();
        return (delta > max_u64 - base) ? max_u64 : (base + delta);
    }

    void shift_worker_clocks_for_pause(uint64_t delta_ns) {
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
                token->reclaim_deadline_ns =
                    saturating_add_u64(token->reclaim_deadline_ns, delta_ns);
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

    void refresh_inspector_loop_clocks(const InspectorTarget* target) {
        uv_loop_t* target_loop = (target && target->tjs_rt) ? TJS_GetLoop(target->tjs_rt) : NULL;
        if (target_loop) {
            uv_update_time(target_loop);
        }
        uv_loop_t* app_loop = runtime_ ? TJS_GetLoop(runtime_) : NULL;
        if (app_loop && app_loop != target_loop) {
            uv_update_time(app_loop);
        }
    }

    void clear_target_reassembly(InspectorTarget* target) {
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

    void clear_inspector_connection(InspectorTarget* target) {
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

#if defined(CAPSID_DEBUGGER_ENABLED) && CAPSID_DEBUGGER_ENABLED && defined(QJS_DEBUGGER)
    void maybe_signal_profiler_sample(InspectorTarget* target, uint64_t now_ns) {
        if (!target || !target->profiler_active || !target->signal) {
            return;
        }
        if (now_ns >= target->profiler_next_sample_ns) {
            target->profiler_next_sample_ns = now_ns + target->profiler_interval_ns;
            (void)QJS_DebugSignalSample(target->signal);
        }
    }

    static void inspector_profiler_timer_cb(uv_timer_t* handle) {
        InspectorTarget* target = static_cast<InspectorTarget*>(handle->data);
        if (target && target->signal && target->profiler_active) {
            target->profiler_next_sample_ns = uv_hrtime() + target->profiler_interval_ns;
            (void)QJS_DebugSignalSample(target->signal);
        }
    }

    static void inspector_cdp_send_cb(const char* json, size_t len, void* opaque) {
        InspectorTarget* target = static_cast<InspectorTarget*>(opaque);
        if (!target || !target->owner || !target->client_connected ||
            target->active_conn_seq == 0 || !json || len == 0 || target->abort_snapshot_flag ||
            target->owner->inspector_shutdown_prepared_ ||
            target->owner->snapshot_saw_shutdown_prepare_ || target->owner->pending_deferred_eof_) {
            return;
        }
        const size_t max_slice = capsid::protocol::kInspectorMaxMessageSliceBytes;
        size_t offset = 0;
        while (offset < len) {
            const size_t slice_len = std::min(len - offset, max_slice);
            capsid::protocol::Frame frame;
            frame.type = capsid::protocol::kInspectorMessage;
            frame.request_id = target->target_id;
            frame.flags = 0;
            if (offset == 0) {
                frame.flags |= capsid::protocol::kFlagStart;
            }
            if (offset + slice_len == len) {
                frame.flags |= capsid::protocol::kFlagEnd;
            }
            if (!capsid::protocol::encode_inspector_message(
                    target->active_conn_seq, reinterpret_cast<const uint8_t*>(json + offset),
                    slice_len, &frame.payload)) {
                return;
            }
            if (!target->owner->queue_output(frame)) {
                return;
            }
            offset += slice_len;
        }
        target->owner->flush_output();
    }

    static void inspector_on_signal_update_cb(QJSDebugSignal* sig, void* opaque) {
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

    static void inspector_on_sampling_change_cb(int active, uint32_t interval_us, void* opaque) {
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

    static void inspector_on_pause_state_change_cb(QJSCdpSession*, int is_paused, void* opaque) {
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
                                                 capsid::protocol::kInspectorStatePaused);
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
                                                 capsid::protocol::kInspectorStateRunning);
            }
        }
    }

    static int inspector_should_abort_snapshot_cb(void* opaque) {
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

    static std::string extract_cdp_method_fast(const std::string& json) {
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

    void poll_ipc_nonblocking_from_interrupt() {
        if (fd_ < 0 || in_interrupt_ipc_poll_ || shutting_down_) {
            return;
        }
        in_interrupt_ipc_poll_ = true;
        (void)read_and_parse_ipc_nonblocking(16 * 1024, IpcReadMode::kInterruptPoll);
        in_interrupt_ipc_poll_ = false;
    }

    void mark_all_targets_abort_snapshot() {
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
    bool drain_buffered_parser_frames_for_snapshot_abort(InspectorTarget* active_target,
                                                         size_t* frames_processed,
                                                         size_t max_frames) {
        capsid::protocol::Frame frame;
        while (*frames_processed < max_frames) {
            const capsid::protocol::ParseResult pr = parser_.next(&frame);
            if (pr == capsid::protocol::kParseNeedMore) {
                return true;
            }
            if (pr == capsid::protocol::kParseError) {
                pending_deferred_eof_ = true;
                mark_all_targets_abort_snapshot();
                return false;
            }
            ++(*frames_processed);
            if (frame.type == capsid::protocol::kInspectorControl) {
                capsid::protocol::InspectorControlPayload ctrl;
                std::string err;
                const bool decoded =
                    frame.flags == 0 && capsid::protocol::decode_inspector_control(
                                            frame.payload.empty() ? NULL : frame.payload.data(),
                                            frame.payload.size(), &ctrl, &err);
                if (decoded) {
                    if (ctrl.op == capsid::protocol::kInspectorOpShutdownPrepare &&
                        frame.request_id == 0) {
                        snapshot_saw_shutdown_prepare_ = true;
                        mark_all_targets_abort_snapshot();
                    } else if (ctrl.op == capsid::protocol::kInspectorOpClientDisconnected) {
                        InspectorTarget* t = find_inspector_target(frame.request_id);
                        if (t && t->client_connected && ctrl.conn_seq == t->active_conn_seq) {
                            t->abort_snapshot_flag = true;
                        }
                    }
                }
                if (frame.request_id == 0 || find_inspector_target(frame.request_id) != NULL) {
                    const auto res = snapshot_deferred_queue_.push_control(
                        std::move(frame), decoded ? &ctrl : nullptr);
                    if (res == capsid::InspectorSnapshotDeferredQueue::AdmitResult::
                                   kOverflowedTarget &&
                        active_target &&
                        snapshot_deferred_queue_.is_target_overflowed(
                            active_target->target_id, active_target->active_conn_seq)) {
                        active_target->abort_snapshot_flag = true;
                    }
                }
            } else if (frame.type == capsid::protocol::kInspectorMessage) {
                if (find_inspector_target(frame.request_id) != NULL) {
                    const auto res = snapshot_deferred_queue_.push_message(std::move(frame));
                    if (res == capsid::InspectorSnapshotDeferredQueue::AdmitResult::
                                   kOverflowedTarget &&
                        active_target &&
                        snapshot_deferred_queue_.is_target_overflowed(
                            active_target->target_id, active_target->active_conn_seq)) {
                        active_target->abort_snapshot_flag = true;
                    }
                }
            } else if (frame.type == capsid::protocol::kShutdown) {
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
    void poll_ipc_nonblocking_for_snapshot_abort(InspectorTarget* active_target) {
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
                    capsid::win32::read_fd(fd_, buffer, sizeof(buffer));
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

    void drain_post_dispatch_deferred_events() {
        if (draining_post_dispatch_) {
            return;
        }
        draining_post_dispatch_ = true;
        capsid::protocol::Frame shutdown_prep;
        if (snapshot_deferred_queue_.take_shutdown_prepare(&shutdown_prep)) {
            snapshot_deferred_queue_.clear();
            (void)handle_inspector_control(shutdown_prep);
        } else {
            capsid::InspectorSnapshotDeferredQueue::Entry entry;
            while (snapshot_deferred_queue_.pop_front(&entry)) {
                if (entry.kind == capsid::InspectorSnapshotDeferredQueue::EntryKind::kControl) {
                    (void)handle_inspector_control(entry.frame);
                } else if (entry.kind ==
                           capsid::InspectorSnapshotDeferredQueue::EntryKind::kMessage) {
                    if (!shutting_down_ && !inspector_shutdown_prepared_) {
                        (void)handle_inspector_message(entry.frame);
                    }
                }
            }
            const std::vector<capsid::InspectorSnapshotDeferredQueue::OverflowDisconnect>
                overflows = snapshot_deferred_queue_.take_overflow_disconnects();
            for (size_t i = 0; i < overflows.size(); ++i) {
                InspectorTarget* t = find_inspector_target(overflows[i].target_id);
                if (!t) {
                    continue;
                }
                (void)capsid::apply_snapshot_overflow_disconnect(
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

    void dispatch_cdp_json_to_target(InspectorTarget* target, const std::string& json) {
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
        if (target->kind == capsid::protocol::kInspectorTargetBinding &&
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
                                     current_binding_call_scope_, target->name, 0,
                                     target->eval_scope);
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
    bool pump_ipc_once_for_inspector(int wait_ms) {
        flush_output();
        capsid_pollfd descriptor = {};
        descriptor.fd = fd_;
        descriptor.events = POLLIN | (!outbound_.drained() ? POLLOUT : 0);
        const int polled = capsid::win32::capsid_poll(&descriptor, 1, wait_ms);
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

    static int inspector_cdp_pump_cb(QJSCdpSession*, int wait_ms, void* opaque) {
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

    void drain_pending_cdp_inboxes() {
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

    bool setup_inspector_before_eval(std::string* error) {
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

            capsid::protocol::InspectorControlPayload reg;
            reg.op = capsid::protocol::kInspectorOpTargetRegistered;
            reg.target_kind = kind;
            reg.target_name = name;
            reg.target_uuid = t->uuid;
            if (!send_inspector_control_frame(tid, reg)) {
                *error = "failed to emit kTargetRegistered for " + name;
                return false;
            }
            return true;
        };

        const bool app_brk = inspector_config_.app_mode == capsid::protocol::kInspectorAppBrk;
        const bool app_wait = inspector_config_.app_mode == capsid::protocol::kInspectorAppWait;
        const std::string app_name =
            bundle_name_.empty() ? std::string("capsid:app/main") : bundle_name_;
        if (!register_target(0, capsid::protocol::kInspectorTargetApp, app_name, 0, runtime_, ctx_,
                             kInspectorAppSnapshotCapBytes, app_brk, app_wait)) {
            return false;
        }
        uint64_t next_tid = 1;
        for (size_t i = 0; i < binding_tables_.size(); ++i) {
            const BindingRuntimeMethodTable& tbl = binding_tables_[i];
            if (!binding_selected_for_inspector(tbl.id)) {
                continue;
            }
            const bool brk_binding = !inspector_config_.brk_binding_id.empty() &&
                                     inspector_config_.brk_binding_id == tbl.id;
            if (!register_target(next_tid++, capsid::protocol::kInspectorTargetBinding, tbl.id, i,
                                 tbl.runtime, tbl.ctx, kInspectorBindingSnapshotCapBytes,
                                 brk_binding, false)) {
                return false;
            }
        }

        capsid::protocol::InspectorControlPayload ready_ctrl;
        ready_ctrl.op = capsid::protocol::kInspectorOpInspectorReady;
        ready_ctrl.confirmed_capabilities = compute_confirmed_capabilities();
        if (!send_inspector_control_frame(0, ready_ctrl)) {
            *error = "failed to emit kInspectorReady";
            return false;
        }
        flush_output();
        return true;
    }

    bool run_inspector_startup_barrier(std::string* error) {
        (void)error;
        bool any_barrier = false;
        for (size_t i = 0; i < inspector_targets_.size(); ++i) {
            InspectorTarget* t = inspector_targets_[i];
            if (t && (t->break_on_start || t->wait_on_start)) {
                any_barrier = true;
                t->waiting_for_debugger = true;
                send_inspector_pause_state(t->target_id, capsid::protocol::kInspectorStateWaiting);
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
                                               capsid::protocol::kInspectorStateRunning);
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

    bool handle_inspector_control(const capsid::protocol::Frame& frame) {
        if (frame.flags != 0) {
            return false;
        }
        capsid::protocol::InspectorControlPayload ctrl;
        std::string err;
        if (!capsid::protocol::decode_inspector_control(
                frame.payload.empty() ? NULL : frame.payload.data(), frame.payload.size(), &ctrl,
                &err)) {
            return false;
        }
        switch (ctrl.op) {
        case capsid::protocol::kInspectorOpClientConnected: {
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
        case capsid::protocol::kInspectorOpClientDisconnected: {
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
        case capsid::protocol::kInspectorOpPauseInterrupt: {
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
        case capsid::protocol::kInspectorOpTerminateInterrupt: {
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
        case capsid::protocol::kInspectorOpShutdownPrepare: {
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
                                               capsid::protocol::kInspectorStateRunning);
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
                        inspector_targets_[i]->kind == capsid::protocol::kInspectorTargetBinding) {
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

    bool handle_inspector_message(const capsid::protocol::Frame& frame) {
        InspectorTarget* target = find_inspector_target(frame.request_id);
        if (!target) {
            return false;
        }
        uint32_t conn_seq = 0;
        const uint8_t* slice_data = NULL;
        size_t slice_size = 0;
        std::string err;
        if (!capsid::protocol::decode_inspector_message_view(
                frame.payload.empty() ? NULL : frame.payload.data(), frame.payload.size(),
                &conn_seq, &slice_data, &slice_size, &err)) {
            return false;
        }
        if (inspector_shutdown_prepared_ || !target->client_connected ||
            conn_seq != target->active_conn_seq) {
            // Silently drop stale generation or post-shutdown-prepare messages.
            return true;
        }
        const bool is_start = (frame.flags & capsid::protocol::kFlagStart) != 0;
        const bool is_end = (frame.flags & capsid::protocol::kFlagEnd) != 0;
        if (is_start) {
            clear_target_reassembly(target);
            target->reassembling = true;
            target->reassembly_conn_seq = conn_seq;
        } else if (!target->reassembling || target->reassembly_conn_seq != conn_seq) {
            return true;
        }
        if (slice_size > kInspectorCrossTargetReassemblyCapBytes ||
            inspector_reassembly_total_bytes_ >
                kInspectorCrossTargetReassemblyCapBytes - slice_size) {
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
        if (!capsid::protocol::is_valid_utf8(reinterpret_cast<const uint8_t*>(complete_msg.data()),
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
                target->pending_inbox_bytes >
                    kInspectorPendingInboxCapBytes - complete_msg.size()) {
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

    void stop_inspector_timers_and_abort() {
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

    void teardown_inspector_sessions() {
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
#else
    void maybe_signal_profiler_sample(InspectorTarget*, uint64_t) {}
    bool setup_inspector_before_eval(std::string* error) {
        *error = "debugger is disabled in this worker build";
        return false;
    }
    bool run_inspector_startup_barrier(std::string* error) {
        *error = "debugger is disabled in this worker build";
        return false;
    }
    bool handle_inspector_control(const capsid::protocol::Frame&) { return false; }
    bool handle_inspector_message(const capsid::protocol::Frame&) { return false; }
    void poll_ipc_nonblocking_from_interrupt() {}
    void drain_pending_cdp_inboxes() {}
    void stop_inspector_timers_and_abort() {}
    void teardown_inspector_sessions() {}
#endif

    bool inspector_enabled_ = false;
    bool ready_sent_ = false;
    bool startup_hard_terminated_ = false;
    bool inspector_shutdown_prepared_ = false;
#if defined(CAPSID_DEBUGGER_ENABLED) && CAPSID_DEBUGGER_ENABLED && defined(QJS_DEBUGGER)
    bool snapshot_saw_shutdown_prepare_ = false;
    bool pending_deferred_eof_ = false;
    bool in_cdp_dispatch_ = false;
    bool draining_post_dispatch_ = false;
#endif
    bool inspector_user_terminate_requested_ = false;
    bool in_interrupt_ipc_poll_ = false;
    uint64_t inspector_last_interrupt_poll_ns_ = 0;
#if defined(CAPSID_DEBUGGER_ENABLED) && CAPSID_DEBUGGER_ENABLED && defined(QJS_DEBUGGER)
    uint64_t inspector_last_snapshot_poll_ns_ = 0;
#endif
    capsid::protocol::InspectorConfigPayload inspector_config_;
    std::vector<InspectorTarget*> inspector_targets_;
    size_t inspector_paused_count_ = 0;
#if defined(CAPSID_DEBUGGER_ENABLED) && CAPSID_DEBUGGER_ENABLED && defined(QJS_DEBUGGER)
    uint64_t inspector_app_step_into_request_id_ = 0;
#endif
    size_t inspector_reassembly_total_bytes_ = 0;
    std::deque<capsid::protocol::Frame> deferred_runtime_frames_;
    capsid::InspectorSnapshotDeferredQueue snapshot_deferred_queue_;
    size_t deferred_runtime_bytes_ = 0;
    uint64_t runtime_consumed_bytes_ = 0;
    uint64_t runtime_consumed_frames_ = 0;
    uint64_t last_acked_runtime_bytes_ = 0;
    uint64_t last_acked_runtime_frames_ = 0;
    BindingCallScope* current_binding_call_scope_ = NULL;
    std::set<uint64_t> active_synth_eval_scopes_;

    bool map_borrowed_source(std::string* error) {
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
        void* mapped = mmap(nullptr, static_cast<size_t>(borrowed_source_size_), PROT_READ,
                            MAP_SHARED, source_fd, 0);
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

    void release_borrowed_source() {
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

    void close_tls_ca_handle() {
        if (tls_ca_handle_ >= 0) {
#if defined(_WIN32)
            CloseHandle(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(tls_ca_handle_)));
#else
            close(static_cast<int>(tls_ca_handle_));
#endif
            tls_ca_handle_ = -1;
        }
    }

    bool preload_tls_ca_bundle(std::string* error) {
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
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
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

    void enforce_darwin_memory_limit() const {
#if defined(__APPLE__)
        if (config_.process_memory_limit != 0 &&
            capsid::darwin_phys_footprint_bytes() > config_.process_memory_limit) {
            _exit(137);
        }
#endif
    }

#if defined(_WIN32)
    static constexpr uint32_t kWin32InternalHandleReserve = 16u;
    uint32_t win32_handle_budget() const {
        return config_.file_descriptor_limit > kWin32InternalHandleReserve
                   ? (config_.file_descriptor_limit - kWin32InternalHandleReserve)
                   : 0u;
    }
    void snapshot_win32_baseline_handles() {
        DWORD count = 0;
        if (GetProcessHandleCount(GetCurrentProcess(), &count)) {
            win32_baseline_os_handles_ = count;
        }
    }
    bool win32_handle_quota_allows(uint32_t additional) const {
        DWORD current_os_handles = 0;
        uint64_t os_delta = 0;
        if (win32_baseline_os_handles_ > 0 &&
            GetProcessHandleCount(GetCurrentProcess(), &current_os_handles) &&
            current_os_handles > win32_baseline_os_handles_) {
            os_delta = static_cast<uint64_t>(current_os_handles - win32_baseline_os_handles_);
        }
        const size_t active_channels = channels_ ? channels_->registry().live_count() : 0u;
        const size_t active_binding_objs =
            binding_handles_.size() + binding_streams_.active_streams();
        const uint64_t tracked =
            static_cast<uint64_t>(active_channels) + static_cast<uint64_t>(active_binding_objs);
        const uint64_t live =
            std::max<uint64_t>(os_delta, tracked) + static_cast<uint64_t>(additional);
        return live <= static_cast<uint64_t>(win32_handle_budget());
    }
#endif

    int64_t borrowed_source_handle_;
    uint64_t borrowed_source_size_;
    int64_t tls_ca_handle_;
#if defined(__APPLE__)
    uint32_t darwin_mem_check_ticks_;
#endif
#if defined(_WIN32)
    DWORD win32_baseline_os_handles_ = 0;
#endif
    std::vector<uint8_t> tls_ca_pem_blob_;
    const char* ro_source_base_;
    size_t ro_source_len_;
    std::string denied_module_;
    std::string module_error_;
};

WorkerRuntime* WorkerRuntime::g_worker = NULL;

} // namespace

int capsid_run_worker(int ipc_fd, int network_namespace_fd) {
    return capsid_run_worker(ipc_fd, network_namespace_fd, -1, 0, -1, nullptr);
}

int capsid_run_worker(int ipc_fd, int network_namespace_fd, const CapsidWorkerIo* io) {
    return capsid_run_worker(ipc_fd, network_namespace_fd, -1, 0, -1, io);
}

int capsid_run_worker(int ipc_fd, int network_namespace_fd, int64_t borrowed_source_handle,
                      uint64_t borrowed_source_size, const CapsidWorkerIo* io) {
    return capsid_run_worker(ipc_fd, network_namespace_fd, borrowed_source_handle,
                             borrowed_source_size, -1, io);
}

int capsid_run_worker(int ipc_fd, int network_namespace_fd, int64_t borrowed_source_handle,
                      uint64_t borrowed_source_size, int64_t tls_ca_handle,
                      const CapsidWorkerIo* io) {
    WorkerRuntime runtime(ipc_fd, network_namespace_fd, borrowed_source_handle,
                          borrowed_source_size, tls_ca_handle, io);
    return runtime.run();
}
