// M1D Unix Admin API. See admin_api.h.

#include "host/admin_api.h"

#include "host/config.h"
#include "host/managed_fs.h"
#include "host/metrics.h"
#include "host/safe_fd_read.h"
#include "host/structured_log.h"
#include "common/json_escape.h"

#include <jansson.h>

#include "common/win32_compat.h"
#if defined(_WIN32)
#include <afunix.h>
#include <sddl.h>
#ifndef SIO_AF_UNIX_GETPEERPID
#define SIO_AF_UNIX_GETPEERPID _WSAIOR(IOC_VENDOR, 256)
#endif
#ifndef IO_REPARSE_TAG_AF_UNIX
#define IO_REPARSE_TAG_AF_UNIX (0x80000023L)
#endif
#else
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

#include <cerrno>
#include <cctype>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <sstream>

namespace workerlet::host {
namespace {

// Creates an AF_UNIX stream without allowing the descriptor to leak into a
// spawned worker. Linux can apply CLOEXEC atomically at socket creation;
// other POSIX platforms (including macOS) require a separate fcntl pass.
// Every failure path closes the descriptor before returning.
int create_cloexec_unix_socket() {
#if defined(_WIN32)
    // Winsock AF_UNIX (Windows 10 1803+) replaces the POSIX AF_UNIX
    // listener; the handle becomes a CRT fd. Winsock sockets are
    // non-inheritable by default, so the CLOEXEC pass is unnecessary.
    if (!workerlet::win32::ensure_winsock()) {
        errno = EIO;
        return -1;
    }
    const SOCKET handle = socket(AF_UNIX, SOCK_STREAM, 0);
    if (handle == INVALID_SOCKET) {
        return -1;
    }
    return _open_osfhandle(static_cast<intptr_t>(handle), _O_RDWR | _O_BINARY);
#elif defined(__linux__) && defined(SOCK_CLOEXEC)
    return socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
#else
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    const int flags = fcntl(fd, F_GETFD, 0);
    if (flags < 0 || fcntl(fd, F_SETFD, flags | FD_CLOEXEC) != 0) {
        const int saved_errno = errno;
        close(fd);
        errno = saved_errno;
        return -1;
    }
    return fd;
#endif
}

#if defined(_WIN32)
// Winsock takes the raw SOCKET handle; these wrappers translate CRT fds
// and winsock errno so the shared bind/connect/listen call sites below
// stay source-identical with POSIX.
int bind_unix_fd(int fd, const struct sockaddr* address, socklen_t address_size) {
    const SOCKET socket_handle = static_cast<SOCKET>(_get_osfhandle(fd));
    if (socket_handle == INVALID_SOCKET) {
        errno = EBADF;
        return -1;
    }
    const int result = bind(socket_handle, address, address_size);
    if (result != 0) {
        workerlet::win32::map_winsock_errno();
    }
    return result;
}

int listen_unix_fd(int fd, int backlog) {
    const SOCKET socket_handle = static_cast<SOCKET>(_get_osfhandle(fd));
    if (socket_handle == INVALID_SOCKET) {
        errno = EBADF;
        return -1;
    }
    const int result = listen(socket_handle, backlog);
    if (result != 0) {
        workerlet::win32::map_winsock_errno();
    }
    return result;
}

int connect_unix_fd(int fd, const struct sockaddr* address, socklen_t address_size) {
    const SOCKET socket_handle = static_cast<SOCKET>(_get_osfhandle(fd));
    if (socket_handle == INVALID_SOCKET) {
        errno = EBADF;
        return -1;
    }
    const int result = connect(socket_handle, address, address_size);
    if (result != 0) {
        workerlet::win32::map_winsock_errno();
    }
    return result;
}
#endif

// Static redacted diagnostics only; never a path, errno text or backend
// material.
AdminResponse json_response(unsigned status, const std::string& body) {
    AdminResponse response;
    response.status = status;
    response.body = body;
    return response;
}

AdminResponse error_response(unsigned status, const char* message) {
    std::string body = "{\"error\":\"";
    body += workerlet::json_escape(message ? message : "");
    body += "\"}";
    return json_response(status, body);
}

using workerlet::json_escape;

bool ascii_alnum(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

// Frozen identifier grammars. App/Tenant ID validation reuses
// host/config.h valid_tenant_id ([a-z0-9][a-z0-9._-]{0,62}); a Version ID
// starts alphanumeric and stays within [A-Za-z0-9._-]; an operation ID starts
// alphanumeric and stays within [A-Za-z0-9_-] (no dot). A malformed ID on a
// known route is a 400 and never reaches the coordinator.
bool valid_version_id(const std::string& value) {
    if (value.empty() || value.size() > 128) {
        return false;
    }
    if (!ascii_alnum(value[0])) {
        return false;
    }
    for (const char c : value) {
        if (!ascii_alnum(c) && c != '.' && c != '_' && c != '-') {
            return false;
        }
    }
    return true;
}

bool valid_operation_id(const std::string& value) {
    if (value.empty() || value.size() > 64) {
        return false;
    }
    if (!ascii_alnum(value[0])) {
        return false;
    }
    for (const char c : value) {
        if (!ascii_alnum(c) && c != '_' && c != '-') {
            return false;
        }
    }
    return true;
}

std::string operation_state_text(OperationState state) {
    switch (state) {
    case OperationState::kValidating:
        return "validating";
    case OperationState::kStaging:
        return "staging";
    case OperationState::kWarming:
        return "warming";
    case OperationState::kActivating:
        return "activating";
    case OperationState::kActive:
        return "active";
    case OperationState::kFailed:
        return "failed";
    }
    return "unknown";
}

// The deploy route is the only body-carrying endpoint. Strict parse:
// {"app": "...", "version": "..."} with optional {"tenant": "..."} and no
// duplicates, unknown fields, trailing content or wrong types. String values
// are constructed through json_string_length so an embedded NUL cannot be
// silently truncated by json_string_value; the NUL then fails the identifier
// grammar.
bool parse_deploy_body(const std::string& body, std::string* application, std::string* version,
                       std::string* tenant) {
    json_error_t parse_error;
    json_t* root = json_loadb(body.data(), body.size(), JSON_REJECT_DUPLICATES, &parse_error);
    if (root == nullptr || !json_is_object(root) ||
        (json_object_size(root) != 2 && json_object_size(root) != 3)) {
        if (root) {
            json_decref(root);
        }
        return false;
    }
    json_t* app_json = json_object_get(root, "app");
    json_t* version_json = json_object_get(root, "version");
    json_t* tenant_json = json_object_get(root, "tenant");
    if (!json_is_string(app_json) || !json_is_string(version_json)) {
        json_decref(root);
        return false;
    }
    if (json_object_size(root) == 3 && !json_is_string(tenant_json)) {
        json_decref(root);
        return false;
    }
    application->assign(json_string_value(app_json), json_string_length(app_json));
    version->assign(json_string_value(version_json), json_string_length(version_json));
    if (tenant_json != nullptr) {
        tenant->assign(json_string_value(tenant_json), json_string_length(tenant_json));
    } else {
        *tenant = *application;
    }
    json_decref(root);
    return valid_tenant_id(*application) && valid_version_id(*version) && valid_tenant_id(*tenant);
}

// Validates every field of the strongly-typed in-process AppStatus and encodes
// the canonical JSON response in a single pass. Malformed identifiers, digests,
// diagnostic reasons, or a status for another App fail closed without echoing
// backend strings.
bool encode_validated_app_status(const AppStatus& status, const std::string& expected_app,
                                 std::string* canonical) {
    if (status.app != expected_app) {
        return false;
    }
    if (!status.tenant.empty() && !valid_tenant_id(status.tenant)) {
        return false;
    }
    if (!status.version.empty() && !valid_version_id(status.version)) {
        return false;
    }
    if (!status.generation.empty()) {
        if (status.generation.size() != 71 || status.generation.compare(0, 7, "sha256:") != 0) {
            return false;
        }
        for (std::size_t index = 7; index < status.generation.size(); ++index) {
            const char c = status.generation[index];
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
                return false;
            }
        }
    }
    for (const auto& [reason_key, count_val] : status.evictions) {
        if (!is_valid_pool_eviction_reason(reason_key) || count_val == 0) {
            return false;
        }
    }
    if (!status.last_eviction_reason.empty() &&
        !is_valid_pool_eviction_reason(status.last_eviction_reason)) {
        return false;
    }
    for (const auto& [reason_key, count_val] : status.rejections) {
        if (!is_valid_pool_rejection_reason(reason_key) || count_val == 0) {
            return false;
        }
    }
    if (!status.last_rejection_reason.empty() &&
        !is_valid_pool_rejection_reason(status.last_rejection_reason)) {
        return false;
    }

    std::ostringstream out;
    out << "{\"active\":" << (status.active ? "true" : "false") << ",\"app\":\""
        << json_escape(status.app) << '"';
    if (!status.tenant.empty()) {
        out << ",\"tenant\":\"" << json_escape(status.tenant) << '"';
    }
    if (!status.version.empty()) {
        out << ",\"version\":\"" << json_escape(status.version) << '"';
    }
    if (!status.generation.empty()) {
        out << ",\"generation\":\"" << json_escape(status.generation) << '"';
    }
    if (!status.evictions.empty()) {
        out << ",\"evictions\":{";
        bool first = true;
        for (const auto& [reason_key, count_val] : status.evictions) {
            if (!first) {
                out << ',';
            }
            first = false;
            out << '"' << json_escape(reason_key) << "\":" << count_val;
        }
        out << '}';
    }
    if (!status.last_eviction_reason.empty()) {
        out << ",\"lastEvictionReason\":\"" << json_escape(status.last_eviction_reason) << '"';
    }
    if (!status.rejections.empty()) {
        out << ",\"rejections\":{";
        bool first = true;
        for (const auto& [reason_key, count_val] : status.rejections) {
            if (!first) {
                out << ',';
            }
            first = false;
            out << '"' << json_escape(reason_key) << "\":" << count_val;
        }
        out << '}';
    }
    if (!status.last_rejection_reason.empty()) {
        out << ",\"lastRejectionReason\":\"" << json_escape(status.last_rejection_reason) << '"';
    }
    out << '}';
    *canonical = out.str();
    return true;
}

// Runs a coordinator call and converts any backend exception (std or
// unknown) into the static redacted failure response. Backend messages
// never cross the boundary.
template <typename F> AdminResponse guarded_call(F&& call, const char* failure_text) {
    try {
        return call();
    } catch (const std::exception&) {
        return error_response(500, failure_text);
    } catch (...) {
        return error_response(500, failure_text);
    }
}

} // namespace

bool query_admin_peer_credentials(int fd, AdminPeerCredentials* peer, std::string* error) {
    if (peer == nullptr) {
        if (error != nullptr) {
            *error = "invalid credential argument";
        }
        return false;
    }
#if defined(_WIN32)
    // Capture wall time immediately so the PID-reuse fence rejects any
    // process created after this connection was accepted.
    FILETIME accept_time = {};
    GetSystemTimeAsFileTime(&accept_time);

    const intptr_t os_handle = _get_osfhandle(fd);
    if (os_handle == -1) {
        if (error != nullptr) {
            *error = "cannot query peer credentials";
        }
        return false;
    }
    const SOCKET sock = static_cast<SOCKET>(os_handle);
    ULONG peer_pid = 0;
    DWORD bytes_returned = 0;
    if (WSAIoctl(sock, SIO_AF_UNIX_GETPEERPID, nullptr, 0, &peer_pid, sizeof(peer_pid),
                 &bytes_returned, nullptr, nullptr) != 0 ||
        (bytes_returned != 0 && bytes_returned != sizeof(peer_pid)) || peer_pid == 0) {
        if (error != nullptr) {
            *error = "cannot query peer credentials";
        }
        return false;
    }

    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, peer_pid);
    if (proc == nullptr) {
        if (error != nullptr) {
            *error = "cannot query peer credentials";
        }
        return false;
    }
    FILETIME create_time = {};
    FILETIME exit_time = {};
    FILETIME kernel_time = {};
    FILETIME user_time = {};
    if (!GetProcessTimes(proc, &create_time, &exit_time, &kernel_time, &user_time) ||
        CompareFileTime(&create_time, &accept_time) > 0) {
        CloseHandle(proc);
        if (error != nullptr) {
            *error = "peer process identity changed";
        }
        return false;
    }

    HANDLE token = nullptr;
    if (!OpenProcessToken(proc, TOKEN_QUERY, &token)) {
        CloseHandle(proc);
        if (error != nullptr) {
            *error = "cannot query peer credentials";
        }
        return false;
    }
    CloseHandle(proc);

    DWORD needed = 0;
    (void)GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (needed == 0 || GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
        CloseHandle(token);
        if (error != nullptr) {
            *error = "cannot query peer credentials";
        }
        return false;
    }
    std::vector<std::uint8_t> buf(needed);
    if (!GetTokenInformation(token, TokenUser, buf.data(), needed, &needed)) {
        CloseHandle(token);
        if (error != nullptr) {
            *error = "cannot query peer credentials";
        }
        return false;
    }
    CloseHandle(token);

    const TOKEN_USER* tu = reinterpret_cast<const TOKEN_USER*>(buf.data());
    LPSTR sid_str = nullptr;
    if (tu->User.Sid == nullptr || !IsValidSid(tu->User.Sid) ||
        !ConvertSidToStringSidA(tu->User.Sid, &sid_str) || sid_str == nullptr ||
        sid_str[0] == '\0') {
        if (sid_str != nullptr) {
            LocalFree(sid_str);
        }
        if (error != nullptr) {
            *error = "cannot query peer credentials";
        }
        return false;
    }
    peer->uid = 0;
    peer->gid = 0;
    peer->user_sid.assign(sid_str);
    LocalFree(sid_str);
    return true;
#elif defined(__APPLE__)
    uid_t uid = 0;
    gid_t gid = 0;
    if (getpeereid(fd, &uid, &gid) != 0) {
        if (error != nullptr) {
            *error = "cannot query peer credentials";
        }
        return false;
    }
    peer->uid = static_cast<std::uint64_t>(uid);
    peer->gid = static_cast<std::uint64_t>(gid);
    return true;
#else
    struct ucred credential = {};
    socklen_t length = sizeof(credential);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &credential, &length) != 0) {
        if (error != nullptr) {
            *error = "cannot query peer credentials";
        }
        return false;
    }
    peer->uid = static_cast<std::uint64_t>(credential.uid);
    peer->gid = static_cast<std::uint64_t>(credential.gid);
    return true;
#endif
}

bool admin_peer_authorized(const AdminAuthorization& authorization,
                           const AdminPeerCredentials& peer) {
#if defined(_WIN32)
    if (!authorization.allowed_user_sid.empty() || !peer.user_sid.empty()) {
        return !authorization.allowed_user_sid.empty() &&
               peer.user_sid == authorization.allowed_user_sid;
    }
#endif
    if (peer.uid == authorization.allowed_uid) {
        return true;
    }
    return authorization.allowed_gid.has_value() && peer.gid == *authorization.allowed_gid;
}

// Verifies the socket's parent directory before anything is created:
// Host-owned, a real directory (no symlink/reparse point), and without
// group/world/non-owner permissions.
bool verify_socket_parent(const std::string& path) {
#if defined(_WIN32)
    const std::string::size_type sep = path.find_last_of("/\\");
    std::string parent;
    if (sep == std::string::npos) {
        parent = ".";
    } else if (sep == 2 && path.size() >= 3 && path[1] == ':') {
        parent = path.substr(0, 3);
    } else if (sep == 0) {
        parent = path.substr(0, 1);
    } else {
        parent = path.substr(0, sep);
    }
    ManagedDir verified_parent;
    return ManagedDir::open_verified_root(parent, &verified_parent);
#else
    const std::string::size_type slash = path.rfind('/');
    const std::string parent = slash == std::string::npos
                                   ? std::string(".")
                                   : (slash == 0 ? std::string("/") : path.substr(0, slash));
    struct stat st = {};
    if (lstat(parent.c_str(), &st) != 0) {
        return false;
    }
    return S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode) && st.st_uid == geteuid() &&
           (st.st_mode & 0022) == 0;
#endif
}

// Removes a crash-residue socket ONLY when all three pieces of evidence
// hold at the same time: the pathname is a Host-owned socket, a connect
// probe is refused (no live listener), and the identity matches before
// removal. An active socket, a regular file or a symlink is left untouched.
bool remove_stale_socket(const std::string& path) {
#if defined(_WIN32)
    std::wstring wide_path;
    if (!utf8_to_wide(path, &wide_path)) {
        return false;
    }
    // Verify the existing path is genuinely a Host-owned AF_UNIX socket
    // reparse point (IO_REPARSE_TAG_AF_UNIX) before ever considering deletion,
    // so a misconfigured admin.unix path can NEVER delete a regular file.
    HANDLE h_before = CreateFileW(wide_path.c_str(), FILE_READ_ATTRIBUTES | READ_CONTROL,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                  OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h_before == INVALID_HANDLE_VALUE) {
        return false;
    }
    FILE_ATTRIBUTE_TAG_INFO tag_before = {};
    BY_HANDLE_FILE_INFORMATION id_before = {};
    const bool is_af_unix = GetFileInformationByHandleEx(h_before, FileAttributeTagInfo,
                                                         &tag_before, sizeof(tag_before)) != 0 &&
                            (tag_before.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 &&
                            tag_before.ReparseTag == static_cast<DWORD>(IO_REPARSE_TAG_AF_UNIX) &&
                            GetFileInformationByHandle(h_before, &id_before) != 0 &&
                            validate_win32_owner_only_dacl(h_before, "stale admin socket", nullptr);
    CloseHandle(h_before);
    if (!is_af_unix) {
        return false;
    }

    const int probe = create_cloexec_unix_socket();
    if (probe < 0) {
        return false;
    }
    struct sockaddr_un address = {};
    address.sun_family = AF_UNIX;
    std::strncpy(address.sun_path, path.c_str(), sizeof(address.sun_path) - 1);
    const bool refused = connect_unix_fd(probe, reinterpret_cast<const struct sockaddr*>(&address),
                                         sizeof(address)) != 0 &&
                         errno == ECONNREFUSED;
    close(probe);
    if (!refused) {
        return false;
    }

    // Re-verify the exact file identity and reparse tag before DeleteFileW.
    HANDLE h_after = CreateFileW(wide_path.c_str(), FILE_READ_ATTRIBUTES | READ_CONTROL,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                 OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h_after == INVALID_HANDLE_VALUE) {
        return false;
    }
    FILE_ATTRIBUTE_TAG_INFO tag_after = {};
    BY_HANDLE_FILE_INFORMATION id_after = {};
    const bool same_af_unix = GetFileInformationByHandleEx(h_after, FileAttributeTagInfo,
                                                           &tag_after, sizeof(tag_after)) != 0 &&
                              (tag_after.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 &&
                              tag_after.ReparseTag == static_cast<DWORD>(IO_REPARSE_TAG_AF_UNIX) &&
                              GetFileInformationByHandle(h_after, &id_after) != 0 &&
                              id_after.dwVolumeSerialNumber == id_before.dwVolumeSerialNumber &&
                              id_after.nFileIndexHigh == id_before.nFileIndexHigh &&
                              id_after.nFileIndexLow == id_before.nFileIndexLow;
    CloseHandle(h_after);
    return same_af_unix && DeleteFileW(wide_path.c_str()) != 0;
#else
    struct stat before = {};
    if (lstat(path.c_str(), &before) != 0 || !S_ISSOCK(before.st_mode) ||
        before.st_uid != geteuid()) {
        return false;
    }
    const int probe = create_cloexec_unix_socket();
    if (probe < 0) {
        return false;
    }
    struct sockaddr_un address = {};
    address.sun_family = AF_UNIX;
    std::strncpy(address.sun_path, path.c_str(), sizeof(address.sun_path) - 1);
    const bool refused =
        connect(probe, reinterpret_cast<const struct sockaddr*>(&address), sizeof(address)) != 0 &&
        errno == ECONNREFUSED;
    close(probe);
    if (!refused) {
        return false;
    }
    struct stat after = {};
    if (lstat(path.c_str(), &after) != 0 || after.st_dev != before.st_dev ||
        after.st_ino != before.st_ino) {
        return false;
    }
    return unlink(path.c_str()) == 0;
#endif
}

bool open_admin_listener(const AdminSocketOptions& options, int* listener, std::string* error) {
    if (listener == nullptr || options.path.empty()) {
        if (error != nullptr) {
            *error = "invalid admin listener arguments";
        }
        return false;
    }
    if (options.path.size() >= sizeof(sockaddr_un::sun_path)) {
        if (error != nullptr) {
            *error = "admin socket path exceeds platform sun_path limit (" +
                     std::to_string(sizeof(sockaddr_un::sun_path) - 1) + " bytes)";
        }
        return false;
    }
    // Fail closed on an insecure or foreign parent directory.
    if (!verify_socket_parent(options.path)) {
        if (error != nullptr) {
            *error = "admin listener parent is not secure";
        }
        return false;
    }
    const int fd = create_cloexec_unix_socket();
    if (fd < 0) {
        if (error != nullptr) {
            *error = "cannot create admin listener";
        }
        return false;
    }
    struct sockaddr_un address = {};
    address.sun_family = AF_UNIX;
    std::strncpy(address.sun_path, options.path.c_str(), sizeof(address.sun_path) - 1);
#if defined(_WIN32)
    int bind_result =
        bind_unix_fd(fd, reinterpret_cast<const struct sockaddr*>(&address), sizeof(address));
    if (bind_result != 0 && errno == EADDRINUSE && remove_stale_socket(options.path)) {
        bind_result =
            bind_unix_fd(fd, reinterpret_cast<const struct sockaddr*>(&address), sizeof(address));
    }
    if (bind_result != 0) {
        close(fd);
        if (error != nullptr) {
            *error = "cannot bind admin listener";
        }
        return false;
    }
    // Stamp and re-verify a protected owner-only DACL on the bound AF_UNIX
    // socket file before listen() exposes it.
    std::wstring wide_sock_path;
    bool verified_af_unix = false;
    bool sock_acl_ok = false;
    if (utf8_to_wide(options.path, &wide_sock_path)) {
        HANDLE h_sock =
            CreateFileW(wide_sock_path.c_str(), FILE_READ_ATTRIBUTES | READ_CONTROL | WRITE_DAC,
                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                        OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (h_sock != INVALID_HANDLE_VALUE) {
            FILE_ATTRIBUTE_TAG_INFO tag = {};
            verified_af_unix = GetFileInformationByHandleEx(h_sock, FileAttributeTagInfo, &tag,
                                                            sizeof(tag)) != 0 &&
                               (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 &&
                               tag.ReparseTag == static_cast<DWORD>(IO_REPARSE_TAG_AF_UNIX);
            if (verified_af_unix && apply_win32_protected_owner_only_dacl(h_sock, nullptr) &&
                validate_win32_owner_only_dacl(h_sock, "admin socket", nullptr)) {
                sock_acl_ok = true;
            }
            CloseHandle(h_sock);
        }
    }
    if (!sock_acl_ok || listen_unix_fd(fd, options.backlog) != 0) {
        // Close the bound socket handle first so Winsock releases the AF_UNIX
        // file entry before deleting it, and delete only if verified AF_UNIX.
        close(fd);
        if (verified_af_unix && !wide_sock_path.empty()) {
            (void)DeleteFileW(wide_sock_path.c_str());
        }
        if (error != nullptr) {
            *error = sock_acl_ok ? "cannot prepare admin listener"
                                 : "cannot secure admin listener socket ACL";
        }
        return false;
    }
#else
    const std::string::size_type final_slash = options.path.rfind('/');
    const std::string parent_path =
        final_slash == std::string::npos
            ? std::string(".")
            : (final_slash == 0 ? std::string("/") : options.path.substr(0, final_slash));
    const std::string socket_name =
        final_slash == std::string::npos ? options.path : options.path.substr(final_slash + 1);
    // Open and verify the parent directory before bind() so every subsequent
    // inode check, permission change, and failure-path unlinkat() stays pinned
    // to this dirfd without touching the process-global umask (which would race
    // concurrent Host/worker threads). Exact socket permissions are applied via
    // fchmodat() and re-verified before listen() exposes the socket.
    const int parent_fd =
        openat(AT_FDCWD, parent_path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    struct stat parent_st = {};
    if (parent_fd < 0 || fstat(parent_fd, &parent_st) != 0 || !S_ISDIR(parent_st.st_mode) ||
        parent_st.st_uid != geteuid() || (parent_st.st_mode & 0022) != 0) {
        if (parent_fd >= 0) {
            close(parent_fd);
        }
        close(fd);
        if (error != nullptr) {
            *error = "admin listener parent is not secure";
        }
        return false;
    }
    int bind_result = bind(fd, reinterpret_cast<const struct sockaddr*>(&address), sizeof(address));
    if (bind_result != 0 && errno == EADDRINUSE && remove_stale_socket(options.path)) {
        // A crash left its socket behind; the stale pathname was removed
        // under the three-evidence rule, so bind may be retried once.
        bind_result = bind(fd, reinterpret_cast<const struct sockaddr*>(&address), sizeof(address));
    }
    if (bind_result != 0) {
        close(parent_fd);
        close(fd);
        if (error != nullptr) {
            *error = "cannot bind admin listener";
        }
        return false;
    }
    struct stat bound = {};
    const bool bound_ok =
        fstatat(parent_fd, socket_name.c_str(), &bound, AT_SYMLINK_NOFOLLOW) == 0 &&
        S_ISSOCK(bound.st_mode) && bound.st_uid == geteuid();
    // The exact mode and the optional management group are applied to the
    // PATHNAME inode: fchown/fchmod on a Linux socket fd are silent
    // no-ops, so the modifications go through fchownat/fchmodat from the
    // verified parent dirfd with AT_SYMLINK_NOFOLLOW, then the result is
    // re-verified with fstatat (still no symlink follow): same device/inode,
    // socket type, Host owner, configured management group and exact mode.
    const bool group_ok =
        bound_ok && (!options.group_gid.has_value() ||
                     fchownat(parent_fd, socket_name.c_str(), static_cast<uid_t>(-1),
                              *options.group_gid, AT_SYMLINK_NOFOLLOW) == 0);
    // The exact-mode pass. On virtiofs (Lima/Docker Desktop on macOS)
    // every chmod variant fails a socket inode with EINVAL (the inode is
    // created 0755 by the host-side daemon). The socket's connect gate is
    // the write bit, so when the mode is unenforceable the recheck below
    // accepts a mode that grants group/other no write access — the verified
    // owner-only parent directory keeps the socket reachable only by the
    // Host owner, and the Admin API additionally authenticates peers by
    // credential.
    const bool mode_exact = bound_ok && fchmodat(parent_fd, socket_name.c_str(), options.mode,
                                                 AT_SYMLINK_NOFOLLOW) == 0;
    const bool mode_unenforceable = bound_ok && !mode_exact && errno == EINVAL;
    struct stat recheck = {};
    const bool recheck_ok =
        bound_ok && fstatat(parent_fd, socket_name.c_str(), &recheck, AT_SYMLINK_NOFOLLOW) == 0 &&
        recheck.st_dev == bound.st_dev && recheck.st_ino == bound.st_ino &&
        S_ISSOCK(recheck.st_mode) && recheck.st_uid == geteuid() &&
        (!options.group_gid.has_value() || recheck.st_gid == *options.group_gid) &&
        (mode_exact ? (recheck.st_mode & 0777) == options.mode
                    : (mode_unenforceable && (recheck.st_mode & (S_IWGRP | S_IWOTH)) == 0));
    if (mode_unenforceable) {
        std::fprintf(stderr,
                     "admin: filesystem cannot chmod socket inodes; "
                     "relying on the owner-only parent directory "
                     "(effective mode %03o)\n",
                     recheck_ok ? (recheck.st_mode & 0777) : 0);
    }
    if (!group_ok || (!mode_exact && !mode_unenforceable) || !recheck_ok ||
        listen(fd, options.backlog) != 0) {
        // Remove the half-created socket ONLY when the entry under parent_fd
        // still resolves to the exact socket device/inode recorded at bind().
        struct stat current = {};
        if (bound_ok &&
            fstatat(parent_fd, socket_name.c_str(), &current, AT_SYMLINK_NOFOLLOW) == 0 &&
            S_ISSOCK(current.st_mode) && current.st_uid == geteuid() &&
            current.st_dev == bound.st_dev && current.st_ino == bound.st_ino) {
            (void)unlinkat(parent_fd, socket_name.c_str(), 0);
        }
        close(parent_fd);
        close(fd);
        if (error != nullptr) {
            *error = "cannot prepare admin listener";
        }
        return false;
    }
    close(parent_fd);
#endif
    *listener = fd;
    if (error != nullptr) {
        error->clear();
    }
    return true;
}

namespace {

std::string_view trim_ows(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) {
        text.remove_suffix(1);
    }
    return text;
}

bool ascii_iequal(std::string_view left, std::string_view right) {
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t index = 0; index < left.size(); ++index) {
        const unsigned char a = static_cast<unsigned char>(left[index]);
        const unsigned char b = static_cast<unsigned char>(right[index]);
        const unsigned char la =
            (a >= 'A' && a <= 'Z') ? static_cast<unsigned char>(a - 'A' + 'a') : a;
        const unsigned char lb =
            (b >= 'A' && b <= 'Z') ? static_cast<unsigned char>(b - 'A' + 'a') : b;
        if (la != lb) {
            return false;
        }
    }
    return true;
}

// RFC 9110 §8.3.1 media-type check for application/json: matches the type/subtype
// essence case-insensitively and parses optional `;`-delimited parameters
// (including quoted-string values), requiring any `charset` parameter to be UTF-8.
bool is_json_content_type(std::string_view raw) {
    const std::size_t first_semi = raw.find(';');
    const std::string_view essence =
        trim_ows(first_semi == std::string_view::npos ? raw : raw.substr(0, first_semi));
    if (!ascii_iequal(essence, "application/json")) {
        return false;
    }
    if (first_semi == std::string_view::npos) {
        return true;
    }
    bool saw_charset = false;
    std::size_t pos = first_semi + 1;
    while (pos <= raw.size()) {
        while (pos < raw.size() && (raw[pos] == ' ' || raw[pos] == '\t')) {
            ++pos;
        }
        const std::size_t eq = raw.find('=', pos);
        const std::size_t semi_before_eq = raw.find(';', pos);
        if (eq == std::string_view::npos ||
            (semi_before_eq != std::string_view::npos && semi_before_eq < eq)) {
            return false;
        }
        const std::string_view name = trim_ows(raw.substr(pos, eq - pos));
        if (name.empty()) {
            return false;
        }
        for (const char ch : name) {
            const unsigned char byte = static_cast<unsigned char>(ch);
            if (byte <= 0x20 || byte >= 0x7f || ch == '"' || ch == ';' || ch == '=') {
                return false;
            }
        }
        std::size_t val_pos = eq + 1;
        while (val_pos < raw.size() && (raw[val_pos] == ' ' || raw[val_pos] == '\t')) {
            ++val_pos;
        }
        if (val_pos >= raw.size()) {
            return false;
        }
        std::string unquoted;
        std::string_view value;
        if (raw[val_pos] == '"') {
            ++val_pos;
            bool closed = false;
            while (val_pos < raw.size()) {
                const char ch = raw[val_pos++];
                if (ch == '"') {
                    closed = true;
                    break;
                }
                if (ch == '\\') {
                    if (val_pos >= raw.size()) {
                        return false;
                    }
                    const unsigned char escaped = static_cast<unsigned char>(raw[val_pos++]);
                    if ((escaped < 0x20 && escaped != '\t') || escaped == 0x7f) {
                        return false;
                    }
                    unquoted.push_back(static_cast<char>(escaped));
                    continue;
                }
                const unsigned char byte = static_cast<unsigned char>(ch);
                if ((byte < 0x20 && byte != '\t') || byte == 0x7f) {
                    return false;
                }
                unquoted.push_back(ch);
            }
            if (!closed || unquoted.empty()) {
                return false;
            }
            while (val_pos < raw.size() && (raw[val_pos] == ' ' || raw[val_pos] == '\t')) {
                ++val_pos;
            }
            if (val_pos < raw.size() && raw[val_pos] != ';') {
                return false;
            }
            value = unquoted;
            pos = val_pos;
        } else {
            const std::size_t next_semi = raw.find(';', val_pos);
            const std::size_t val_end =
                next_semi == std::string_view::npos ? raw.size() : next_semi;
            value = trim_ows(raw.substr(val_pos, val_end - val_pos));
            if (value.empty()) {
                return false;
            }
            for (const char ch : value) {
                const unsigned char byte = static_cast<unsigned char>(ch);
                if (byte <= 0x20 || byte >= 0x7f || ch == '"') {
                    return false;
                }
            }
            pos = val_end;
        }
        if (ascii_iequal(name, "charset")) {
            if (saw_charset || !ascii_iequal(value, "utf-8")) {
                return false;
            }
            saw_charset = true;
        }
        if (pos >= raw.size()) {
            break;
        }
        ++pos; // consume ';'
        if (pos == raw.size()) {
            return false; // trailing empty parameter
        }
    }
    return true;
}

} // namespace

AdminResponse handle_admin_request(const AdminApiOptions& options, const AdminPeerCredentials& peer,
                                   const AdminRequest& request, AdminBackend* backend) {
    // 1. Global authorization from kernel credentials, before anything
    // else: an unauthorized peer never reaches the coordinator.
    if (!admin_peer_authorized(options.authorization, peer)) {
        // M2 item 7: §12.2 — an admin authorization failure is a
        // control-plane event, never dropped, no request content in the
        // line.
        if (options.log != nullptr) {
            options.log->log(LogLane::kControl,
                             {.event = log_events::kAdminAuth, .result = "forbidden"});
        }
        return error_response(403, "forbidden");
    }
    // 2. Bounded request: header ceiling and body ceiling.
    if (request.header_bytes > options.max_header_bytes) {
        return error_response(431, "request header too large");
    }
    if (request.body.size() > options.max_body_bytes) {
        return error_response(413, "request body too large");
    }

    // 3. Exact routes. Route shape is matched first, then the identifier
    // grammar: a malformed ID on a known route is a 400 that never reaches
    // the coordinator; a known route with a mismatched method is a 405;
    // an unknown target is a 404. Every route except deploy rejects a
    // non-empty body.
    if (request.target == "/v1/deploy") {
        if (request.method != "POST") {
            return error_response(405, "method not allowed");
        }
        if (!is_json_content_type(request.content_type)) {
            return error_response(415, "unsupported content type");
        }
        std::string application;
        std::string version;
        std::string tenant;
        if (!parse_deploy_body(request.body, &application, &version, &tenant)) {
            return error_response(400, "invalid request");
        }
        if (backend == nullptr) {
            return error_response(500, "deployment failed");
        }
        return guarded_call(
            [&]() -> AdminResponse {
                OperationStatus status;
                const DeployOutcome outcome =
                    backend->deploy(application, version, tenant, &status);
                if (!outcome.ok || !valid_operation_id(outcome.operation_id)) {
                    // Static redaction: coordinator internals (paths,
                    // secrets, bundle or environment content) and
                    // malformed backend output never enter the response.
                    return error_response(500, "deployment failed");
                }
                std::string body = "{\"operationId\":\"";
                body += json_escape(outcome.operation_id);
                body += "\",\"application\":\"";
                body += json_escape(application);
                body += "\",\"version\":\"";
                body += json_escape(version);
                body += "\",\"status\":\"";
                body += operation_state_text(status.state);
                body += "\"}";
                return json_response(202, body);
            },
            "deployment failed");
    }
    if (request.target.size() > std::string("/v1/apps/").size() &&
        request.target.compare(0, std::string("/v1/apps/").size(), "/v1/apps/") == 0) {
        std::string rest = request.target.substr(std::string("/v1/apps/").size());
        bool retire = false;
        if (rest.size() > std::string("/retire").size() &&
            rest.compare(rest.size() - std::string("/retire").size(), std::string("/retire").size(),
                         "/retire") == 0) {
            retire = true;
            rest = rest.substr(0, rest.size() - std::string("/retire").size());
        }
        if (rest.find('/') != std::string::npos) {
            // A deeper path is not one of the known App routes.
            return error_response(404, "not found");
        }
        if (!valid_tenant_id(rest)) {
            return error_response(400, "invalid request");
        }
        const std::string application = rest;
        if (retire) {
            if (request.method != "POST") {
                return error_response(405, "method not allowed");
            }
            if (!request.body.empty()) {
                return error_response(400, "invalid request");
            }
            if (backend == nullptr) {
                return error_response(500, "operation failed");
            }
            return guarded_call(
                [&]() -> AdminResponse {
                    OperationStatus status;
                    const DeployOutcome outcome = backend->retire(application, &status);
                    if (!outcome.ok || !valid_operation_id(outcome.operation_id)) {
                        return error_response(500, "operation failed");
                    }
                    std::string body = "{\"operationId\":\"";
                    body += json_escape(outcome.operation_id);
                    body += "\",\"status\":\"";
                    body += operation_state_text(status.state);
                    body += "\"}";
                    return json_response(202, body);
                },
                "operation failed");
        }
        if (request.method != "GET") {
            return error_response(405, "method not allowed");
        }
        if (!request.body.empty()) {
            return error_response(400, "invalid request");
        }
        if (backend == nullptr) {
            return error_response(500, "operation failed");
        }
        return guarded_call(
            [&]() -> AdminResponse {
                const AppStatus status = backend->app_status(application);
                std::string canonical;
                if (!encode_validated_app_status(status, application, &canonical)) {
                    // A malformed field, invalid digest, or status for
                    // another App is redacted.
                    return error_response(500, "operation failed");
                }
                return json_response(200, canonical);
            },
            "operation failed");
    }
    if (request.target.size() > std::string("/v1/operations/").size() &&
        request.target.compare(0, std::string("/v1/operations/").size(), "/v1/operations/") == 0) {
        const std::string id = request.target.substr(std::string("/v1/operations/").size());
        if (id.find('/') != std::string::npos) {
            return error_response(404, "not found");
        }
        if (!valid_operation_id(id)) {
            return error_response(400, "invalid request");
        }
        if (request.method != "GET") {
            return error_response(405, "method not allowed");
        }
        if (!request.body.empty()) {
            return error_response(400, "invalid request");
        }
        if (backend == nullptr) {
            return error_response(500, "operation failed");
        }
        return guarded_call(
            [&]() -> AdminResponse {
                const OperationStatus status = backend->operation_status(id);
                if (status.operation_id != id ||
                    (!status.version.empty() && !valid_version_id(status.version))) {
                    // The query result must echo the requested operation
                    // and carry a well-formed version; malformed backend
                    // output is redacted.
                    return error_response(500, "operation failed");
                }
                std::string body = "{\"operationId\":\"";
                body += json_escape(status.operation_id);
                body += "\",\"state\":\"";
                body += operation_state_text(status.state);
                body += "\"";
                if (!status.version.empty()) {
                    body += ",\"version\":\"";
                    body += json_escape(status.version);
                    body += "\"";
                }
                body += "}";
                return json_response(200, body);
            },
            "operation failed");
    }
    // 4. /metrics: the fixed registry (§12.1), rendered on demand. Only a
    // GET with no body; a missing registry is a static 500, never a
    // fabricated empty scrape.
    if (request.target == "/metrics") {
        if (request.method != "GET") {
            return error_response(405, "method not allowed");
        }
        if (!request.body.empty()) {
            return error_response(400, "invalid request");
        }
        if (options.metrics == nullptr) {
            return error_response(500, "metrics unavailable");
        }
        AdminResponse response;
        response.status = 200;
        response.content_type = "text/plain; version=0.0.4; charset=utf-8";
        response.body = options.metrics->render_prometheus_text();
        return response;
    }
    return error_response(404, "not found");
}

} // namespace workerlet::host
