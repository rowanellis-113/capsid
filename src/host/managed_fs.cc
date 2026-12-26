// Cross-platform safe directory & durable state storage (ManagedDir).
// See managed_fs.h.

#include "host/managed_fs.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <limits>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace workerlet::host {
namespace {

void set_error(std::string* out, std::string_view msg) {
    if (out != nullptr) {
        out->assign(msg.data(), msg.size());
    }
}

void set_code(ManagedFsError* out, ManagedFsError code) {
    if (out != nullptr) {
        *out = code;
    }
}

bool is_ascii_hex_lower(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }

bool is_windows_dos_reserved_name(std::string_view name) {
    // Strip extension (before the first '.'), because Windows treats CON.txt,
    // NUL.json, COM1.log, etc. as reserved device names.
    const std::size_t dot = name.find('.');
    const std::string_view stem = dot == std::string_view::npos ? name : name.substr(0, dot);
    if (stem.size() < 3 || stem.size() > 4) {
        return false;
    }
    char upper[5] = {};
    for (std::size_t i = 0; i < stem.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(stem[i]);
        upper[i] = static_cast<char>(std::toupper(ch));
    }
    const std::string_view u(upper, stem.size());
    if (u == "CON" || u == "PRN" || u == "AUX" || u == "NUL") {
        return true;
    }
    if (u.size() == 4 && (u.substr(0, 3) == "COM" || u.substr(0, 3) == "LPT") && u[3] >= '1' &&
        u[3] <= '9') {
        return true;
    }
    return false;
}

bool has_dotdot_component(std::string_view path, bool allow_backslash) {
    std::size_t pos = 0;
    while (pos < path.size()) {
        while (pos < path.size() && (path[pos] == '/' || (allow_backslash && path[pos] == '\\'))) {
            ++pos;
        }
        if (pos >= path.size()) {
            break;
        }
        std::size_t end = pos;
        while (end < path.size() && path[end] != '/' && !(allow_backslash && path[end] == '\\')) {
            ++end;
        }
        const std::string_view seg = path.substr(pos, end - pos);
        if (seg == "..") {
            return true;
        }
        pos = end;
    }
    return false;
}

#if !defined(_WIN32)

bool sync_fd_durable(int fd, bool barrier_sync) {
#if defined(__APPLE__)
    if (barrier_sync) {
        if (fcntl(fd, F_FULLFSYNC) == 0) {
            return true;
        }
        if (errno != ENOTSUP && errno != EINVAL && errno != ENOTTY) {
            return false;
        }
    }
#else
    (void)barrier_sync;
#endif
    for (;;) {
        if (fsync(fd) == 0) {
            return true;
        }
        if (errno != EINTR) {
            return false;
        }
    }
}

bool posix_case_exact_leaf_matches(int fd, std::string_view expected_leaf) {
#if defined(__APPLE__)
    char resolved[PATH_MAX] = {};
    if (fcntl(fd, F_GETPATH, resolved) != 0) {
        return false;
    }
    const std::string_view full(resolved);
    const std::size_t slash = full.rfind('/');
    const std::string_view leaf = slash == std::string_view::npos ? full : full.substr(slash + 1);
    return leaf == expected_leaf;
#else
    (void)fd;
    (void)expected_leaf;
    return true;
#endif
}

bool posix_verify_dir_fd(int fd) {
    struct stat st = {};
    return fstat(fd, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == geteuid() &&
           (st.st_mode & 0077) == 0;
}

bool posix_write_all(int fd, std::string_view data) {
    std::size_t written = 0;
    while (written < data.size()) {
        const ssize_t n = write(fd, data.data() + written, data.size() - written);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return false;
        }
        written += static_cast<std::size_t>(n);
    }
    return true;
}

void posix_remove_tree_at(int dir_fd, const char* name) {
    struct stat st = {};
    if (fstatat(dir_fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
        return;
    }
    if (!S_ISDIR(st.st_mode)) {
        (void)unlinkat(dir_fd, name, 0);
        return;
    }
    const int fd = openat(dir_fd, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        return;
    }
    DIR* dir = fdopendir(fd);
    if (dir == nullptr) {
        close(fd);
        return;
    }
    for (;;) {
        errno = 0;
        struct dirent* entry = readdir(dir);
        if (entry == nullptr) {
            break;
        }
        if (std::strcmp(entry->d_name, ".") == 0 || std::strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        posix_remove_tree_at(dirfd(dir), entry->d_name);
    }
    closedir(dir);
    (void)unlinkat(dir_fd, name, AT_REMOVEDIR);
}

#else // _WIN32

struct ScopedWinHandle {
    HANDLE handle = INVALID_HANDLE_VALUE;
    explicit ScopedWinHandle(HANDLE h = INVALID_HANDLE_VALUE) : handle(h) {}
    ~ScopedWinHandle() { reset(); }
    ScopedWinHandle(const ScopedWinHandle&) = delete;
    ScopedWinHandle& operator=(const ScopedWinHandle&) = delete;
    ScopedWinHandle(ScopedWinHandle&& other) noexcept : handle(other.handle) {
        other.handle = INVALID_HANDLE_VALUE;
    }
    ScopedWinHandle& operator=(ScopedWinHandle&& other) noexcept {
        if (this != &other) {
            reset();
            handle = other.handle;
            other.handle = INVALID_HANDLE_VALUE;
        }
        return *this;
    }
    bool valid() const noexcept { return handle != INVALID_HANDLE_VALUE && handle != nullptr; }
    HANDLE release() noexcept {
        HANDLE h = handle;
        handle = INVALID_HANDLE_VALUE;
        return h;
    }
    void reset() noexcept {
        if (valid()) {
            CloseHandle(handle);
        }
        handle = INVALID_HANDLE_VALUE;
    }
};

constexpr DWORD kWinPublicWriteMask = FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA |
                                      FILE_WRITE_ATTRIBUTES | FILE_ADD_FILE |
                                      FILE_ADD_SUBDIRECTORY | WRITE_DAC | WRITE_OWNER | DELETE;

// Converts a Windows FILETIME (100-ns ticks since 1601-01-01) to Unix seconds + nsec.
void filetime_to_unix(const FILETIME& ft, std::int64_t* sec, std::int64_t* nsec) {
    constexpr std::uint64_t kTicksPerSec = 10000000ULL;
    constexpr std::uint64_t kEpochDiffSec = 11644473600ULL;
    const std::uint64_t ticks =
        (static_cast<std::uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    const std::uint64_t total_sec = ticks / kTicksPerSec;
    const std::uint64_t rem_ticks = ticks % kTicksPerSec;
    *sec = static_cast<std::int64_t>(total_sec) - static_cast<std::int64_t>(kEpochDiffSec);
    *nsec = static_cast<std::int64_t>(rem_ticks * 100ULL);
}

bool win32_handle_stat_identity(HANDLE handle, FileStatIdentity* out, bool* is_regular = nullptr,
                                bool* is_dir = nullptr, bool* is_reparse = nullptr) {
    BY_HANDLE_FILE_INFORMATION info = {};
    if (!GetFileInformationByHandle(handle, &info)) {
        return false;
    }
    const bool reparse = (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    const bool directory = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (is_reparse != nullptr) {
        *is_reparse = reparse;
    }
    if (is_dir != nullptr) {
        *is_dir = directory;
    }
    if (is_regular != nullptr) {
        const DWORD file_type = GetFileType(handle);
        *is_regular = !reparse && !directory && file_type == FILE_TYPE_DISK;
    }
    if (out != nullptr) {
        out->dev = static_cast<std::uint64_t>(info.dwVolumeSerialNumber);
        out->inode = (static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
        out->size = (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
        filetime_to_unix(info.ftLastWriteTime, &out->mtime_sec, &out->mtime_nsec);
        FILE_BASIC_INFO basic = {};
        if (GetFileInformationByHandleEx(handle, FileBasicInfo, &basic, sizeof(basic)) != 0 &&
            basic.ChangeTime.QuadPart > 0) {
            FILETIME change_ft = {};
            change_ft.dwLowDateTime = static_cast<DWORD>(basic.ChangeTime.LowPart);
            change_ft.dwHighDateTime = static_cast<DWORD>(basic.ChangeTime.HighPart);
            filetime_to_unix(change_ft, &out->ctime_sec, &out->ctime_nsec);
        } else {
            filetime_to_unix(info.ftLastWriteTime, &out->ctime_sec, &out->ctime_nsec);
        }
    }
    return true;
}

bool win32_get_final_dos_path(HANDLE handle, std::wstring* out) {
    const DWORD needed =
        GetFinalPathNameByHandleW(handle, nullptr, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (needed == 0) {
        return false;
    }
    std::wstring buf(needed, L'\0');
    const DWORD written = GetFinalPathNameByHandleW(handle, buf.data(), needed,
                                                    FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (written == 0 || written >= needed) {
        return false;
    }
    buf.resize(written);
    while (buf.size() > 7 && buf.back() == L'\\') {
        // Keep root drive slash like "\\?\C:\" intact, strip trailing slash on subdirs.
        buf.pop_back();
    }
    *out = std::move(buf);
    return true;
}

bool win32_case_exact_leaf_matches(HANDLE handle, std::string_view expected_utf8) {
    std::wstring expected_wide;
    if (!utf8_to_wide(expected_utf8, &expected_wide)) {
        return false;
    }
    std::wstring final_path;
    if (!win32_get_final_dos_path(handle, &final_path)) {
        return false;
    }
    const std::size_t slash = final_path.rfind(L'\\');
    const std::wstring_view leaf = slash == std::wstring::npos
                                       ? std::wstring_view(final_path)
                                       : std::wstring_view(final_path).substr(slash + 1);
    return leaf == expected_wide;
}

std::wstring win32_join_child(const std::wstring& parent_dos_path,
                              const std::wstring& child_component) {
    if (!parent_dos_path.empty() && parent_dos_path.back() == L'\\') {
        return parent_dos_path + child_component;
    }
    return parent_dos_path + L"\\" + child_component;
}

bool win32_query_current_user_sid_bytes(std::vector<std::uint8_t>* out_sid, std::string* error) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        set_error(error, "cannot open current process token");
        return false;
    }
    DWORD needed = 0;
    (void)GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (needed == 0 || GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
        CloseHandle(token);
        set_error(error, "cannot query current process token user size");
        return false;
    }
    std::vector<std::uint8_t> buf(needed);
    if (!GetTokenInformation(token, TokenUser, buf.data(), needed, &needed)) {
        CloseHandle(token);
        set_error(error, "cannot query current process token user");
        return false;
    }
    CloseHandle(token);
    const TOKEN_USER* tu = reinterpret_cast<const TOKEN_USER*>(buf.data());
    if (tu->User.Sid == nullptr || !IsValidSid(tu->User.Sid)) {
        set_error(error, "current process token has invalid user SID");
        return false;
    }
    const DWORD sid_len = GetLengthSid(tu->User.Sid);
    out_sid->resize(sid_len);
    std::memcpy(out_sid->data(), tu->User.Sid, sid_len);
    return true;
}

bool win32_token_contains_sid(PSID target_sid) {
    BOOL is_member = FALSE;
    return CheckTokenMembership(nullptr, target_sid, &is_member) && is_member == TRUE;
}

struct WellKnownSids {
    PSID system = nullptr;
    PSID admins = nullptr;
    bool init() {
        return ConvertStringSidToSidW(L"S-1-5-18", &system) == TRUE &&
               ConvertStringSidToSidW(L"S-1-5-32-544", &admins) == TRUE;
    }
    ~WellKnownSids() {
        if (system != nullptr) {
            LocalFree(system);
        }
        if (admins != nullptr) {
            LocalFree(admins);
        }
    }
};

bool win32_sid_in_trusted_set(PSID sid, PSID current_user, const WellKnownSids& wk) {
    if (sid == nullptr || !IsValidSid(sid)) {
        return false;
    }
    return EqualSid(sid, current_user) == TRUE || EqualSid(sid, wk.system) == TRUE ||
           EqualSid(sid, wk.admins) == TRUE;
}

bool win32_validate_dacl_impl(HANDLE handle, const std::string& label, bool strict_owner_only,
                              std::string* error) {
    std::vector<std::uint8_t> current_user_bytes;
    if (!win32_query_current_user_sid_bytes(&current_user_bytes, error)) {
        return false;
    }
    PSID current_user = reinterpret_cast<PSID>(current_user_bytes.data());
    WellKnownSids wk;
    if (!wk.init()) {
        set_error(error, label + " cannot resolve well-known privileged SIDs");
        return false;
    }

    PSID owner = nullptr;
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    const DWORD sec_res = GetSecurityInfo(handle, SE_FILE_OBJECT,
                                          OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                                          &owner, nullptr, &dacl, nullptr, &sd);
    if (sec_res != ERROR_SUCCESS) {
        set_error(error, label + " security descriptor is unreadable");
        return false;
    }
    struct SdGuard {
        PSECURITY_DESCRIPTOR ptr;
        ~SdGuard() {
            if (ptr != nullptr) {
                LocalFree(ptr);
            }
        }
    } sd_guard{sd};

    if (owner == nullptr || !IsValidSid(owner)) {
        set_error(error, label + " has no valid owner");
        return false;
    }
    const bool owner_ok =
        EqualSid(owner, current_user) == TRUE ||
        ((EqualSid(owner, wk.admins) == TRUE || EqualSid(owner, wk.system) == TRUE) &&
         win32_token_contains_sid(owner));
    if (!owner_ok) {
        set_error(error, label + " has a disallowed owner");
        return false;
    }
    if (dacl == nullptr) {
        set_error(error, label + " has a null DACL (world-accessible)");
        return false;
    }

    ACL_SIZE_INFORMATION acl_info = {};
    if (!GetAclInformation(dacl, &acl_info, sizeof(acl_info), AclSizeInformation)) {
        set_error(error, label + " DACL size inspection failed");
        return false;
    }
    for (DWORD i = 0; i < acl_info.AceCount; ++i) {
        LPVOID ace_ptr = nullptr;
        if (!GetAce(dacl, i, &ace_ptr) || ace_ptr == nullptr) {
            set_error(error, label + " DACL ACE read failed");
            return false;
        }
        const ACE_HEADER* hdr = static_cast<const ACE_HEADER*>(ace_ptr);
        if (hdr->AceType == ACCESS_DENIED_ACE_TYPE) {
            continue;
        }
        if (hdr->AceType != ACCESS_ALLOWED_ACE_TYPE) {
            // Fail closed on unknown, conditional, or callback ACE types so an
            // uninspected grant can never slip past the allowlist.
            set_error(error, label + " DACL contains an unsupported ACE type");
            return false;
        }
        const ACCESS_ALLOWED_ACE* allow = static_cast<const ACCESS_ALLOWED_ACE*>(ace_ptr);
        PSID trustee = reinterpret_cast<PSID>(const_cast<DWORD*>(&allow->SidStart));
        if (win32_sid_in_trusted_set(trustee, current_user, wk)) {
            continue;
        }
        if (strict_owner_only) {
            if (allow->Mask != 0) {
                set_error(error, label + " DACL grants access to a non-owner principal (requires "
                                         "owner/SYSTEM/Administrators only)");
                return false;
            }
        } else {
            if ((allow->Mask & kWinPublicWriteMask) != 0) {
                set_error(error, label + " DACL grants write access to a non-owner principal");
                return false;
            }
        }
    }
    return true;
}

struct ProtectedOwnerSd {
    PSECURITY_DESCRIPTOR sd = nullptr;
    SECURITY_ATTRIBUTES sa = {};
    bool init(std::string* error) {
        std::string sid_str;
        if (!query_current_process_user_sid(&sid_str, error)) {
            return false;
        }
        std::wstring wide_sid;
        if (!utf8_to_wide(sid_str, &wide_sid)) {
            set_error(error, "invalid user SID encoding");
            return false;
        }
        const std::wstring sddl =
            L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;" + wide_sid + L")";
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1,
                                                                  &sd, nullptr)) {
            set_error(error, "cannot build protected owner-only security descriptor");
            return false;
        }
        sa.nLength = sizeof(SECURITY_ATTRIBUTES);
        sa.lpSecurityDescriptor = sd;
        sa.bInheritHandle = FALSE;
        return true;
    }
    ~ProtectedOwnerSd() {
        if (sd != nullptr) {
            LocalFree(sd);
        }
    }
};

void win32_remove_tree_wide(const std::wstring& path) {
    const DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        return;
    }
    if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        // Delete symlink/junction directly without ever recursing into its target.
        if ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            (void)RemoveDirectoryW(path.c_str());
        } else {
            (void)DeleteFileW(path.c_str());
        }
        return;
    }
    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        if ((attrs & FILE_ATTRIBUTE_READONLY) != 0) {
            (void)SetFileAttributesW(path.c_str(), attrs & ~FILE_ATTRIBUTE_READONLY);
        }
        (void)DeleteFileW(path.c_str());
        return;
    }
    // Pin the directory open with FILE_FLAG_OPEN_REPARSE_POINT and verify it is
    // still a real non-reparse directory across child enumeration, then close
    // the handle immediately before RemoveDirectoryW.
    ScopedWinHandle dir_pin(
        CreateFileW(path.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!dir_pin.valid()) {
        return;
    }
    bool pin_is_dir = false;
    bool pin_is_reparse = false;
    if (!win32_handle_stat_identity(dir_pin.handle, nullptr, nullptr, &pin_is_dir,
                                    &pin_is_reparse) ||
        pin_is_reparse || !pin_is_dir) {
        return;
    }
    const std::wstring pattern = win32_join_child(path, L"*");
    WIN32_FIND_DATAW fd = {};
    HANDLE find =
        FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) {
                continue;
            }
            win32_remove_tree_wide(win32_join_child(path, fd.cFileName));
        } while (FindNextFileW(find, &fd));
        FindClose(find);
    }
    dir_pin.reset();
    (void)RemoveDirectoryW(path.c_str());
}

#endif // _WIN32

} // namespace

std::string generation_storage_dir_name(std::string_view logical_digest) {
    if (logical_digest.size() != 71 || logical_digest.compare(0, 7, "sha256:") != 0) {
        return {};
    }
    for (std::size_t i = 7; i < logical_digest.size(); ++i) {
        if (!is_ascii_hex_lower(logical_digest[i])) {
            return {};
        }
    }
    std::string storage;
    storage.reserve(71);
    storage.append("sha256-");
    storage.append(logical_digest.substr(7));
    return storage;
}

bool is_valid_managed_component(std::string_view name) {
    if (name.empty() || name.size() > 255 || name == "." || name == "..") {
        return false;
    }
    if (name.back() == '.' || name.back() == ' ') {
        return false;
    }
    for (const char c : name) {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (uc < 0x20 || c == '/' || c == '\\' || c == ':') {
            return false;
        }
    }
    if (is_windows_dos_reserved_name(name)) {
        return false;
    }
    return true;
}

bool is_valid_host_absolute_path(std::string_view path) {
    if (path.empty() || path.find('\0') != std::string_view::npos) {
        return false;
    }
#if defined(_WIN32)
    // Reject extended prefixes (\\?\, \\.\) and UNC shares (\\server\share) at
    // the user-facing config boundary; ManagedDir resolves \\?\ internally.
    if (path.size() < 3) {
        return false;
    }
    const unsigned char drive = static_cast<unsigned char>(path[0]);
    if (!((drive >= 'A' && drive <= 'Z') || (drive >= 'a' && drive <= 'z'))) {
        return false;
    }
    if (path[1] != ':' || (path[2] != '\\' && path[2] != '/')) {
        return false;
    }
    // Reject any second colon after drive letter (NTFS ADS protection).
    if (path.find(':', 2) != std::string_view::npos) {
        return false;
    }
    return !has_dotdot_component(path.substr(3), /*allow_backslash=*/true);
#else
    if (path.front() != '/') {
        return false;
    }
    return !has_dotdot_component(path, /*allow_backslash=*/false);
#endif
}

bool split_application_template_parent(std::string_view tmpl, std::string* parent_out) {
    if (parent_out == nullptr) {
        return false;
    }
    constexpr std::string_view kSuffixSlash = "/{application}";
#if defined(_WIN32)
    constexpr std::string_view kSuffixBackslash = "\\{application}";
    std::size_t suffix_len = 0;
    if (tmpl.size() > kSuffixSlash.size() &&
        tmpl.compare(tmpl.size() - kSuffixSlash.size(), kSuffixSlash.size(), kSuffixSlash) == 0) {
        suffix_len = kSuffixSlash.size();
    } else if (tmpl.size() > kSuffixBackslash.size() &&
               tmpl.compare(tmpl.size() - kSuffixBackslash.size(), kSuffixBackslash.size(),
                            kSuffixBackslash) == 0) {
        suffix_len = kSuffixBackslash.size();
    } else {
        return false;
    }
    const std::string_view parent = tmpl.substr(0, tmpl.size() - suffix_len);
    if (parent.empty() || !is_valid_host_absolute_path(parent)) {
        return false;
    }
    parent_out->assign(parent.data(), parent.size());
    return true;
#else
    if (tmpl.size() <= kSuffixSlash.size() ||
        tmpl.compare(tmpl.size() - kSuffixSlash.size(), kSuffixSlash.size(), kSuffixSlash) != 0) {
        return false;
    }
    const std::string_view parent = tmpl.substr(0, tmpl.size() - kSuffixSlash.size());
    if (parent.empty() || !is_valid_host_absolute_path(parent)) {
        return false;
    }
    parent_out->assign(parent.data(), parent.size());
    return true;
#endif
}

// ---- ManagedDir ----

ManagedDir::~ManagedDir() { reset(); }

ManagedDir::ManagedDir(ManagedDir&& other) noexcept
#if !defined(_WIN32)
    : fd_(other.fd_) {
    other.fd_ = -1;
}
#else
    : handle_(other.handle_), dos_path_(std::move(other.dos_path_)) {
    other.handle_ = nullptr;
}
#endif

ManagedDir& ManagedDir::operator=(ManagedDir&& other) noexcept {
    if (this != &other) {
        reset();
#if !defined(_WIN32)
        fd_ = other.fd_;
        other.fd_ = -1;
#else
        handle_ = other.handle_;
        dos_path_ = std::move(other.dos_path_);
        other.handle_ = nullptr;
#endif
    }
    return *this;
}

bool ManagedDir::is_open() const noexcept {
#if !defined(_WIN32)
    return fd_ >= 0;
#else
    return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE;
#endif
}

void ManagedDir::reset() noexcept {
#if !defined(_WIN32)
    if (fd_ >= 0) {
        close(fd_);
    }
    fd_ = -1;
#else
    if (handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE) {
        CloseHandle(static_cast<HANDLE>(handle_));
    }
    handle_ = nullptr;
    dos_path_.clear();
#endif
}

#if !defined(_WIN32)

bool ManagedDir::open_verified_root(const std::string& path, ManagedDir* out, std::string* error,
                                    ManagedFsError* err_code) {
    if (out == nullptr || path.empty()) {
        set_code(err_code, ManagedFsError::kInvalidName);
        set_error(error, "invalid directory path");
        return false;
    }

    const int fd = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        const int err = errno;
        if (err == ENOENT) {
            set_code(err_code, ManagedFsError::kNotFound);
            set_error(error, "directory does not exist");
        } else if (err == ELOOP) {
            set_code(err_code, ManagedFsError::kSymlinkOrReparse);
            set_error(
                error,
                "directory path is a symbolic link (on macOS, use canonical /private/... paths)");
        } else if (err == ENOTDIR) {
            set_code(err_code, ManagedFsError::kNotRegularOrDir);
            set_error(error, "path is not a directory");
        } else {
            set_code(err_code, ManagedFsError::kIoError);
            set_error(error, "cannot open directory");
        }
        return false;
    }
    if (!posix_verify_dir_fd(fd)) {
        close(fd);
        set_code(err_code, ManagedFsError::kPermissionOrOwner);
        set_error(error,
                  "directory must be Host-owned with mode 0700 (no group/other permissions)");
        return false;
    }
    out->reset();
    out->fd_ = fd;
    set_code(err_code, ManagedFsError::kOk);
    return true;
}

bool ManagedDir::open_verified_subdir(std::string_view name, ManagedDir* out, std::string* error,
                                      ManagedFsError* err_code) const {
    if (!is_open() || out == nullptr || !is_valid_managed_component(name)) {
        set_code(err_code, ManagedFsError::kInvalidName);
        set_error(error, "invalid subdirectory name");
        return false;
    }
    const std::string cname(name);

    const int fd = openat(fd_, cname.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        const int err = errno;
        if (err == ENOENT) {
            set_code(err_code, ManagedFsError::kNotFound);
            set_error(error, "subdirectory does not exist");
        } else if (err == ELOOP) {
            set_code(err_code, ManagedFsError::kSymlinkOrReparse);
            set_error(error, "subdirectory is a symbolic link");
        } else if (err == ENOTDIR) {
            set_code(err_code, ManagedFsError::kNotRegularOrDir);
            set_error(error, "entry is not a directory");
        } else {
            set_code(err_code, ManagedFsError::kIoError);
            set_error(error, "cannot open subdirectory");
        }
        return false;
    }
    if (!posix_verify_dir_fd(fd) || !posix_case_exact_leaf_matches(fd, name)) {
        close(fd);
        set_code(err_code, ManagedFsError::kPermissionOrOwner);
        set_error(error, "unverified subdirectory");
        return false;
    }
    out->reset();
    out->fd_ = fd;
    set_code(err_code, ManagedFsError::kOk);
    return true;
}

bool ManagedDir::ensure_verified_subdir(std::string_view name, ManagedDir* out, std::string* error,
                                        ManagedFsError* err_code) const {
    if (!is_open() || out == nullptr || !is_valid_managed_component(name)) {
        set_code(err_code, ManagedFsError::kInvalidName);
        set_error(error, "invalid subdirectory name");
        return false;
    }
    const std::string cname(name);

    if (mkdirat(fd_, cname.c_str(), 0700) != 0 && errno != EEXIST) {
        set_code(err_code, ManagedFsError::kIoError);
        set_error(error, "cannot create subdirectory");
        return false;
    }
    const int fd = openat(fd_, cname.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        set_code(err_code,
                 errno == ELOOP ? ManagedFsError::kSymlinkOrReparse : ManagedFsError::kIoError);
        set_error(error, "cannot open subdirectory");
        return false;
    }
    if (!posix_verify_dir_fd(fd) || !posix_case_exact_leaf_matches(fd, name)) {
        close(fd);
        set_code(err_code, ManagedFsError::kPermissionOrOwner);
        set_error(error, "unverified subdirectory");
        return false;
    }
    out->reset();
    out->fd_ = fd;
    set_code(err_code, ManagedFsError::kOk);
    return true;
}

bool ManagedDir::create_exclusive_subdir(std::string_view name, ManagedDir* out, std::string* error,
                                         ManagedFsError* err_code) const {
    if (!is_open() || out == nullptr || !is_valid_managed_component(name)) {
        set_code(err_code, ManagedFsError::kInvalidName);
        set_error(error, "invalid subdirectory name");
        return false;
    }
    const std::string cname(name);

    if (mkdirat(fd_, cname.c_str(), 0700) != 0) {
        set_code(err_code,
                 errno == EEXIST ? ManagedFsError::kAlreadyExists : ManagedFsError::kIoError);
        set_error(error, "cannot create exclusive subdirectory");
        return false;
    }
    const int fd = openat(fd_, cname.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0 || !posix_verify_dir_fd(fd) || !posix_case_exact_leaf_matches(fd, name)) {
        if (fd >= 0) {
            close(fd);
        }
        set_code(err_code, ManagedFsError::kPermissionOrOwner);
        set_error(error, "unverified subdirectory");
        return false;
    }
    out->reset();
    out->fd_ = fd;
    set_code(err_code, ManagedFsError::kOk);
    return true;
}

bool ManagedDir::list_entries(std::vector<ManagedDirEntry>* out, std::string* error) const {
    if (!is_open() || out == nullptr) {
        set_error(error, "directory is not open");
        return false;
    }
    out->clear();
    const int scan_fd = dup(fd_);
    if (scan_fd < 0) {
        set_error(error, "cannot duplicate directory descriptor");
        return false;
    }
    DIR* dir = fdopendir(scan_fd);
    if (dir == nullptr) {
        close(scan_fd);
        set_error(error, "cannot enumerate directory");
        return false;
    }
    for (;;) {
        errno = 0;
        struct dirent* entry = readdir(dir);
        if (entry == nullptr) {
            if (errno != 0 && errno != EINTR) {
                closedir(dir);
                set_error(error, "cannot enumerate directory");
                return false;
            }
            break;
        }
        if (std::strcmp(entry->d_name, ".") == 0 || std::strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        struct stat st = {};
        if (fstatat(fd_, entry->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            continue;
        }
        out->push_back(ManagedDirEntry{entry->d_name, S_ISDIR(st.st_mode)});
    }
    closedir(dir);
    return true;
}

ManagedFsError ManagedDir::read_regular_file(std::string_view name, std::size_t max_bytes,
                                             std::vector<std::uint8_t>* out,
                                             FileStatIdentity* out_stat) const {
    if (!is_open() || out == nullptr || !is_valid_managed_component(name)) {
        return ManagedFsError::kInvalidName;
    }
    const std::string cname(name);

    const int fd = openat(fd_, cname.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        if (errno == ENOENT || errno == ENOTDIR) {
            return ManagedFsError::kNotFound;
        }
        if (errno == ELOOP) {
            return ManagedFsError::kSymlinkOrReparse;
        }
        if (errno == ENXIO) {
            return ManagedFsError::kNotRegularOrDir;
        }
        return ManagedFsError::kIoError;
    }
    FileStatIdentity before;
    bool is_reg = false;
    if (!fstat_identity(fd, &before, &is_reg)) {
        close(fd);
        return ManagedFsError::kIoError;
    }
    if (!is_reg) {
        close(fd);
        return ManagedFsError::kNotRegularOrDir;
    }
    if (before.uid != static_cast<std::uint32_t>(geteuid()) ||
        !posix_case_exact_leaf_matches(fd, name)) {
        close(fd);
        return ManagedFsError::kPermissionOrOwner;
    }
    FileStatIdentity after;
    const ReadFdStatus st = read_regular_fd_bounded_from_stat(fd, before, max_bytes, out, &after);
    close(fd);
    switch (st) {
    case ReadFdStatus::kOk:
        if (out_stat != nullptr) {
            *out_stat = after;
        }
        return ManagedFsError::kOk;
    case ReadFdStatus::kNotRegular:
        return ManagedFsError::kNotRegularOrDir;
    case ReadFdStatus::kTooLarge:
        return ManagedFsError::kTooLarge;
    case ReadFdStatus::kChangedDuringRead:
        return ManagedFsError::kChangedDuringRead;
    case ReadFdStatus::kStatFailed:
    case ReadFdStatus::kReadFailed:
        return ManagedFsError::kIoError;
    }
    return ManagedFsError::kIoError;
}

ManagedFsError ManagedDir::stat_regular_file(std::string_view name,
                                             FileStatIdentity* out_stat) const {
    if (!is_open() || !is_valid_managed_component(name)) {
        return ManagedFsError::kInvalidName;
    }
    const std::string cname(name);

    const int fd = openat(fd_, cname.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        if (errno == ENOENT || errno == ENOTDIR) {
            return ManagedFsError::kNotFound;
        }
        if (errno == ELOOP) {
            return ManagedFsError::kSymlinkOrReparse;
        }
        return ManagedFsError::kIoError;
    }
    FileStatIdentity id;
    bool is_reg = false;
    const bool ok = fstat_identity(fd, &id, &is_reg) && is_reg &&
                    id.uid == static_cast<std::uint32_t>(geteuid()) &&
                    posix_case_exact_leaf_matches(fd, name);
    close(fd);
    if (!ok) {
        return is_reg ? ManagedFsError::kPermissionOrOwner : ManagedFsError::kNotRegularOrDir;
    }
    if (out_stat != nullptr) {
        *out_stat = id;
    }
    return ManagedFsError::kOk;
}

bool ManagedDir::create_exclusive_empty_file(std::string_view name,
                                             ManagedFsError* err_code) const {
    if (!is_open() || !is_valid_managed_component(name)) {
        set_code(err_code, ManagedFsError::kInvalidName);
        return false;
    }
    const std::string cname(name);
    const int fd =
        openat(fd_, cname.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) {
        set_code(err_code,
                 errno == EEXIST ? ManagedFsError::kAlreadyExists : ManagedFsError::kIoError);
        return false;
    }
    close(fd);
    set_code(err_code, ManagedFsError::kOk);
    return true;
}

bool ManagedDir::write_existing_regular_file(std::string_view name, std::string_view bytes,
                                             std::string* error) const {
    if (!is_open() || !is_valid_managed_component(name)) {
        set_error(error, "invalid file name");
        return false;
    }
    const std::string cname(name);
    const int fd = openat(fd_, cname.c_str(), O_WRONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        set_error(error, "cannot open state file for write");
        return false;
    }
    struct stat st = {};
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
        !posix_case_exact_leaf_matches(fd, name)) {
        close(fd);
        set_error(error, "unverified state file");
        return false;
    }
    const bool ok = posix_write_all(fd, bytes);
    close(fd);
    if (!ok) {
        set_error(error, "cannot write state file");
    }
    return ok;
}

bool ManagedDir::sync_existing_regular_file(std::string_view name, bool barrier_sync,
                                            std::string* error) const {
    if (!is_open() || !is_valid_managed_component(name)) {
        set_error(error, "invalid file name");
        return false;
    }
    const std::string cname(name);
    const int fd = openat(fd_, cname.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        set_error(error, "cannot open state file for sync");
        return false;
    }
    struct stat st = {};
    const bool ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
                    posix_case_exact_leaf_matches(fd, name) && sync_fd_durable(fd, barrier_sync);
    close(fd);
    if (!ok) {
        set_error(error, "cannot sync state file");
    }
    return ok;
}

bool ManagedDir::write_exclusive_file(std::string_view name, std::string_view bytes,
                                      bool barrier_sync, std::string* error,
                                      ManagedFsError* err_code) const {
    if (!is_open() || !is_valid_managed_component(name)) {
        set_code(err_code, ManagedFsError::kInvalidName);
        set_error(error, "invalid file name");
        return false;
    }
    const std::string cname(name);
    const int fd =
        openat(fd_, cname.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) {
        set_code(err_code,
                 errno == EEXIST ? ManagedFsError::kAlreadyExists : ManagedFsError::kIoError);
        set_error(error, "cannot create state file");
        return false;
    }
    if (!posix_write_all(fd, bytes)) {
        close(fd);
        set_code(err_code, ManagedFsError::kIoError);
        set_error(error, "cannot write state file");
        return false;
    }
    if (!sync_fd_durable(fd, barrier_sync)) {
        close(fd);
        set_code(err_code, ManagedFsError::kIoError);
        set_error(error, "cannot sync state file");
        return false;
    }
    close(fd);
    set_code(err_code, ManagedFsError::kOk);
    return true;
}

bool ManagedDir::atomic_replace_file(std::string_view temp_name, std::string_view target_name,
                                     std::string* error) const {
    if (!is_open() || !is_valid_managed_component(temp_name) ||
        !is_valid_managed_component(target_name)) {
        set_error(error, "invalid file name for atomic replace");
        return false;
    }
    const std::string ctemp(temp_name);
    const std::string ctarget(target_name);
    if (renameat(fd_, ctemp.c_str(), fd_, ctarget.c_str()) != 0) {
        set_error(error, "cannot atomically replace state file");
        return false;
    }
    return true;
}

CommitSubdirStatus ManagedDir::commit_staged_subdir(const ManagedDir& staging_root,
                                                    std::string_view temp_dir,
                                                    const ManagedDir& generations_root,
                                                    std::string_view target_dir,
                                                    std::string* error) {
    if (!staging_root.is_open() || !generations_root.is_open() ||
        !is_valid_managed_component(temp_dir) || !is_valid_managed_component(target_dir)) {
        set_error(error, "invalid staged directory arguments");
        return CommitSubdirStatus::kError;
    }
    const std::string ctemp(temp_dir);
    const std::string ctarget(target_dir);
    errno = 0;
    if (renameat(staging_root.fd_, ctemp.c_str(), generations_root.fd_, ctarget.c_str()) == 0) {
        return CommitSubdirStatus::kCommitted;
    }
    if (errno == EEXIST || errno == ENOTEMPTY) {
        return CommitSubdirStatus::kAlreadyExists;
    }
    set_error(error, "cannot publish the generation");
    return CommitSubdirStatus::kError;
}

bool ManagedDir::unlink_file(std::string_view name, bool ignore_missing) const {
    if (!is_open() || !is_valid_managed_component(name)) {
        return false;
    }
    const std::string cname(name);
    if (unlinkat(fd_, cname.c_str(), 0) == 0) {
        return true;
    }
    return ignore_missing && errno == ENOENT;
}

bool ManagedDir::remove_subdir_tree(std::string_view name) const {
    if (!is_open() || !is_valid_managed_component(name)) {
        return false;
    }
    const std::string cname(name);
    posix_remove_tree_at(fd_, cname.c_str());
    return true;
}

bool ManagedDir::sync_dir_barrier(std::string* error) const {
    if (!is_open()) {
        set_error(error, "directory is not open");
        return false;
    }
    if (!sync_fd_durable(fd_, /*barrier_sync=*/true)) {
        set_error(error, "cannot sync directory");
        return false;
    }
    return true;
}

bool read_verified_host_config_file(const std::string& path, std::string* out, std::string* error) {
    if (out == nullptr || path.empty()) {
        set_error(error, "invalid --host-config path");
        return false;
    }
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        set_error(error, "cannot open --host-config: " + path);
        return false;
    }
    FileStatIdentity before;
    bool is_reg = false;
    if (!fstat_identity(fd, &before, &is_reg) || !is_reg ||
        before.uid != static_cast<std::uint32_t>(geteuid()) || before.size > 1024U * 1024U) {
        close(fd);
        set_error(error, "--host-config is not a Host-owned regular file under 1 MiB");
        return false;
    }
    std::vector<std::uint8_t> bytes;
    const ReadFdStatus st = read_regular_fd_bounded_from_stat(fd, before, 1024U * 1024U, &bytes);
    close(fd);
    if (st == ReadFdStatus::kTooLarge) {
        set_error(error, "--host-config exceeds 1 MiB");
        return false;
    }
    if (st == ReadFdStatus::kChangedDuringRead) {
        set_error(error, "--host-config changed while it was read");
        return false;
    }
    if (st != ReadFdStatus::kOk) {
        set_error(error, "cannot read --host-config");
        return false;
    }
    out->assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    return true;
}

void write_stderr_atomic(std::string_view line) noexcept {
    if (line.empty()) {
        return;
    }
    const ssize_t written = ::write(STDERR_FILENO, line.data(), line.size());
    (void)written;
}

#else // _WIN32

bool validate_win32_owner_only_dacl(void* handle, const std::string& label, std::string* error) {
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE) {
        set_error(error, label + " handle is invalid");
        return false;
    }
    return win32_validate_dacl_impl(static_cast<HANDLE>(handle), label, /*strict_owner_only=*/true,
                                    error);
}

bool validate_win32_no_non_owner_write_dacl(void* handle, const std::string& label,
                                            std::string* error) {
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE) {
        set_error(error, label + " handle is invalid");
        return false;
    }
    return win32_validate_dacl_impl(static_cast<HANDLE>(handle), label, /*strict_owner_only=*/false,
                                    error);
}

bool apply_win32_protected_owner_only_dacl(void* handle, std::string* error) {
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE) {
        set_error(error, "invalid handle for DACL update");
        return false;
    }
    ProtectedOwnerSd owner_sd;
    if (!owner_sd.init(error)) {
        return false;
    }
    BOOL dacl_present = FALSE;
    BOOL dacl_defaulted = FALSE;
    PACL dacl = nullptr;
    if (!GetSecurityDescriptorDacl(owner_sd.sd, &dacl_present, &dacl, &dacl_defaulted) ||
        !dacl_present || dacl == nullptr) {
        set_error(error, "cannot extract protected owner-only DACL");
        return false;
    }
    const DWORD res =
        SetSecurityInfo(static_cast<HANDLE>(handle), SE_FILE_OBJECT,
                        DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr,
                        nullptr, dacl, nullptr);
    if (res != ERROR_SUCCESS) {
        set_error(error, "cannot apply protected owner-only DACL");
        return false;
    }
    return true;
}

bool query_current_process_user_sid(std::string* out_sid, std::string* error) {
    if (out_sid == nullptr) {
        return false;
    }
    std::vector<std::uint8_t> sid_bytes;
    if (!win32_query_current_user_sid_bytes(&sid_bytes, error)) {
        return false;
    }
    LPSTR sid_cstr = nullptr;
    if (!ConvertSidToStringSidA(reinterpret_cast<PSID>(sid_bytes.data()), &sid_cstr) ||
        sid_cstr == nullptr) {
        set_error(error, "cannot format current process user SID");
        return false;
    }
    out_sid->assign(sid_cstr);
    LocalFree(sid_cstr);
    return true;
}

bool ManagedDir::open_verified_root(const std::string& path, ManagedDir* out, std::string* error,
                                    ManagedFsError* err_code) {
    if (out == nullptr || path.empty()) {
        set_code(err_code, ManagedFsError::kInvalidName);
        set_error(error, "invalid directory path");
        return false;
    }
    std::wstring wide_path;
    if (!utf8_to_wide(path, &wide_path)) {
        set_code(err_code, ManagedFsError::kInvalidName);
        set_error(error, "invalid UTF-8 directory path");
        return false;
    }

    ScopedWinHandle handle(
        CreateFileW(wide_path.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | READ_CONTROL,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!handle.valid()) {
        const DWORD last = GetLastError();
        if (last == ERROR_FILE_NOT_FOUND || last == ERROR_PATH_NOT_FOUND) {
            set_code(err_code, ManagedFsError::kNotFound);
            set_error(error, "directory does not exist");
        } else {
            set_code(err_code, ManagedFsError::kIoError);
            set_error(error, "cannot open directory");
        }
        return false;
    }
    bool is_dir = false;
    bool is_reparse = false;
    if (!win32_handle_stat_identity(handle.handle, nullptr, nullptr, &is_dir, &is_reparse)) {
        set_code(err_code, ManagedFsError::kIoError);
        set_error(error, "cannot inspect directory");
        return false;
    }
    if (is_reparse) {
        set_code(err_code, ManagedFsError::kSymlinkOrReparse);
        set_error(error, "directory path is a symbolic link or junction");
        return false;
    }
    if (!is_dir) {
        set_code(err_code, ManagedFsError::kNotRegularOrDir);
        set_error(error, "path is not a directory");
        return false;
    }
    if (!win32_validate_dacl_impl(handle.handle, path, /*strict_owner_only=*/true, error)) {
        set_code(err_code, ManagedFsError::kPermissionOrOwner);
        return false;
    }
    std::wstring dos_path;
    if (!win32_get_final_dos_path(handle.handle, &dos_path)) {
        set_code(err_code, ManagedFsError::kIoError);
        set_error(error, "cannot resolve canonical directory path");
        return false;
    }
    out->reset();
    out->handle_ = handle.release();
    out->dos_path_ = std::move(dos_path);
    set_code(err_code, ManagedFsError::kOk);
    return true;
}

bool ManagedDir::open_verified_subdir(std::string_view name, ManagedDir* out, std::string* error,
                                      ManagedFsError* err_code) const {
    if (!is_open() || out == nullptr || !is_valid_managed_component(name)) {
        set_code(err_code, ManagedFsError::kInvalidName);
        set_error(error, "invalid subdirectory name");
        return false;
    }
    std::wstring child_wide;
    if (!utf8_to_wide(name, &child_wide)) {
        set_code(err_code, ManagedFsError::kInvalidName);
        set_error(error, "invalid subdirectory name encoding");
        return false;
    }
    const std::wstring child_path = win32_join_child(dos_path_, child_wide);

    ScopedWinHandle handle(
        CreateFileW(child_path.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | READ_CONTROL,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!handle.valid()) {
        const DWORD last = GetLastError();
        if (last == ERROR_FILE_NOT_FOUND || last == ERROR_PATH_NOT_FOUND) {
            set_code(err_code, ManagedFsError::kNotFound);
            set_error(error, "subdirectory does not exist");
        } else {
            set_code(err_code, ManagedFsError::kIoError);
            set_error(error, "cannot open subdirectory");
        }
        return false;
    }
    bool is_dir = false;
    bool is_reparse = false;
    if (!win32_handle_stat_identity(handle.handle, nullptr, nullptr, &is_dir, &is_reparse)) {
        set_code(err_code, ManagedFsError::kIoError);
        set_error(error, "cannot inspect subdirectory");
        return false;
    }
    if (is_reparse) {
        set_code(err_code, ManagedFsError::kSymlinkOrReparse);
        set_error(error, "subdirectory is a symbolic link or junction");
        return false;
    }
    if (!is_dir) {
        set_code(err_code, ManagedFsError::kNotRegularOrDir);
        set_error(error, "entry is not a directory");
        return false;
    }
    if (!win32_case_exact_leaf_matches(handle.handle, name)) {
        set_code(err_code, ManagedFsError::kPermissionOrOwner);
        set_error(error, "subdirectory name case mismatch");
        return false;
    }
    if (!win32_validate_dacl_impl(handle.handle, std::string(name), /*strict_owner_only=*/true,
                                  error)) {
        set_code(err_code, ManagedFsError::kPermissionOrOwner);
        return false;
    }
    std::wstring dos_path;
    if (!win32_get_final_dos_path(handle.handle, &dos_path)) {
        set_code(err_code, ManagedFsError::kIoError);
        set_error(error, "cannot resolve canonical subdirectory path");
        return false;
    }
    out->reset();
    out->handle_ = handle.release();
    out->dos_path_ = std::move(dos_path);
    set_code(err_code, ManagedFsError::kOk);
    return true;
}

bool ManagedDir::ensure_verified_subdir(std::string_view name, ManagedDir* out, std::string* error,
                                        ManagedFsError* err_code) const {
    if (!is_open() || out == nullptr || !is_valid_managed_component(name)) {
        set_code(err_code, ManagedFsError::kInvalidName);
        set_error(error, "invalid subdirectory name");
        return false;
    }
    std::wstring child_wide;
    if (!utf8_to_wide(name, &child_wide)) {
        set_code(err_code, ManagedFsError::kInvalidName);
        return false;
    }
    ProtectedOwnerSd owner_sd;
    if (!owner_sd.init(error)) {
        set_code(err_code, ManagedFsError::kPermissionOrOwner);
        return false;
    }
    const std::wstring child_path = win32_join_child(dos_path_, child_wide);
    {

        if (!CreateDirectoryW(child_path.c_str(), &owner_sd.sa)) {
            const DWORD last = GetLastError();
            if (last != ERROR_ALREADY_EXISTS) {
                set_code(err_code, ManagedFsError::kIoError);
                set_error(error, "cannot create subdirectory");
                return false;
            }
        }
    }
    return open_verified_subdir(name, out, error, err_code);
}

bool ManagedDir::create_exclusive_subdir(std::string_view name, ManagedDir* out, std::string* error,
                                         ManagedFsError* err_code) const {
    if (!is_open() || out == nullptr || !is_valid_managed_component(name)) {
        set_code(err_code, ManagedFsError::kInvalidName);
        set_error(error, "invalid subdirectory name");
        return false;
    }
    std::wstring child_wide;
    if (!utf8_to_wide(name, &child_wide)) {
        set_code(err_code, ManagedFsError::kInvalidName);
        return false;
    }
    ProtectedOwnerSd owner_sd;
    if (!owner_sd.init(error)) {
        set_code(err_code, ManagedFsError::kPermissionOrOwner);
        return false;
    }
    const std::wstring child_path = win32_join_child(dos_path_, child_wide);
    {

        if (!CreateDirectoryW(child_path.c_str(), &owner_sd.sa)) {
            const DWORD last = GetLastError();
            set_code(err_code, last == ERROR_ALREADY_EXISTS ? ManagedFsError::kAlreadyExists
                                                            : ManagedFsError::kIoError);
            set_error(error, "cannot create exclusive subdirectory");
            return false;
        }
    }
    return open_verified_subdir(name, out, error, err_code);
}

bool ManagedDir::list_entries(std::vector<ManagedDirEntry>* out, std::string* error) const {
    if (!is_open() || out == nullptr) {
        set_error(error, "directory is not open");
        return false;
    }
    out->clear();
    const std::wstring pattern = win32_join_child(dos_path_, L"*");
    WIN32_FIND_DATAW fd = {};
    HANDLE find =
        FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
    if (find == INVALID_HANDLE_VALUE) {
        const DWORD last = GetLastError();
        if (last == ERROR_FILE_NOT_FOUND) {
            return true;
        }
        set_error(error, "cannot enumerate directory");
        return false;
    }
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) {
            continue;
        }
        const int utf8_len = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, fd.cFileName, -1,
                                                 nullptr, 0, nullptr, nullptr);
        if (utf8_len <= 1) {
            continue;
        }
        std::string name(static_cast<std::size_t>(utf8_len - 1), '\0');
        if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, fd.cFileName, -1, name.data(),
                                utf8_len, nullptr, nullptr) <= 0) {
            continue;
        }
        const bool is_reparse = (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
        const bool is_dir = !is_reparse && (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        out->push_back(ManagedDirEntry{std::move(name), is_dir});
    } while (FindNextFileW(find, &fd));
    FindClose(find);
    return true;
}

ManagedFsError ManagedDir::read_regular_file(std::string_view name, std::size_t max_bytes,
                                             std::vector<std::uint8_t>* out,
                                             FileStatIdentity* out_stat) const {
    if (!is_open() || out == nullptr || !is_valid_managed_component(name)) {
        return ManagedFsError::kInvalidName;
    }
    std::wstring child_wide;
    if (!utf8_to_wide(name, &child_wide)) {
        return ManagedFsError::kInvalidName;
    }
    const std::wstring child_path = win32_join_child(dos_path_, child_wide);

    ScopedWinHandle handle(
        CreateFileW(child_path.c_str(), FILE_READ_DATA | FILE_READ_ATTRIBUTES | READ_CONTROL,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                    FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    if (!handle.valid()) {
        const DWORD last = GetLastError();
        if (last == ERROR_FILE_NOT_FOUND || last == ERROR_PATH_NOT_FOUND) {
            return ManagedFsError::kNotFound;
        }
        return ManagedFsError::kIoError;
    }
    FileStatIdentity before;
    bool is_reg = false;
    bool is_reparse = false;
    if (!win32_handle_stat_identity(handle.handle, &before, &is_reg, nullptr, &is_reparse)) {
        return ManagedFsError::kIoError;
    }
    if (is_reparse) {
        return ManagedFsError::kSymlinkOrReparse;
    }
    if (!is_reg) {
        return ManagedFsError::kNotRegularOrDir;
    }
    if (!win32_case_exact_leaf_matches(handle.handle, name)) {
        return ManagedFsError::kPermissionOrOwner;
    }
    if (!win32_validate_dacl_impl(handle.handle, std::string(name), /*strict_owner_only=*/true,
                                  nullptr)) {
        return ManagedFsError::kPermissionOrOwner;
    }
    if (before.size > max_bytes) {
        return ManagedFsError::kTooLarge;
    }
    std::vector<std::uint8_t> bytes;
    bytes.reserve(static_cast<std::size_t>(before.size));
    std::uint8_t chunk[8192];
    for (;;) {
        DWORD read_now = 0;
        if (!ReadFile(handle.handle, chunk, sizeof(chunk), &read_now, nullptr)) {
            return ManagedFsError::kIoError;
        }
        if (read_now == 0) {
            break;
        }
        if (bytes.size() + read_now > max_bytes) {
            return ManagedFsError::kTooLarge;
        }
        bytes.insert(bytes.end(), chunk, chunk + read_now);
    }
    FileStatIdentity after;
    bool after_reg = false;
    bool after_reparse = false;
    if (!win32_handle_stat_identity(handle.handle, &after, &after_reg, nullptr, &after_reparse) ||
        !after_reg || after_reparse || !same_file_identity(before, after) ||
        bytes.size() != after.size) {
        return ManagedFsError::kChangedDuringRead;
    }
    if (out_stat != nullptr) {
        *out_stat = after;
    }
    *out = std::move(bytes);
    return ManagedFsError::kOk;
}

ManagedFsError ManagedDir::stat_regular_file(std::string_view name,
                                             FileStatIdentity* out_stat) const {
    if (!is_open() || !is_valid_managed_component(name)) {
        return ManagedFsError::kInvalidName;
    }
    std::wstring child_wide;
    if (!utf8_to_wide(name, &child_wide)) {
        return ManagedFsError::kInvalidName;
    }
    const std::wstring child_path = win32_join_child(dos_path_, child_wide);

    ScopedWinHandle handle(CreateFileW(child_path.c_str(), FILE_READ_ATTRIBUTES | READ_CONTROL,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                       nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT,
                                       nullptr));
    if (!handle.valid()) {
        const DWORD last = GetLastError();
        if (last == ERROR_FILE_NOT_FOUND || last == ERROR_PATH_NOT_FOUND) {
            return ManagedFsError::kNotFound;
        }
        return ManagedFsError::kIoError;
    }
    FileStatIdentity id;
    bool is_reg = false;
    bool is_reparse = false;
    if (!win32_handle_stat_identity(handle.handle, &id, &is_reg, nullptr, &is_reparse)) {
        return ManagedFsError::kIoError;
    }
    if (is_reparse) {
        return ManagedFsError::kSymlinkOrReparse;
    }
    if (!is_reg) {
        return ManagedFsError::kNotRegularOrDir;
    }
    if (!win32_case_exact_leaf_matches(handle.handle, name) ||
        !win32_validate_dacl_impl(handle.handle, std::string(name), /*strict_owner_only=*/true,
                                  nullptr)) {
        return ManagedFsError::kPermissionOrOwner;
    }
    if (out_stat != nullptr) {
        *out_stat = id;
    }
    return ManagedFsError::kOk;
}

bool ManagedDir::create_exclusive_empty_file(std::string_view name,
                                             ManagedFsError* err_code) const {
    if (!is_open() || !is_valid_managed_component(name)) {
        set_code(err_code, ManagedFsError::kInvalidName);
        return false;
    }
    std::wstring child_wide;
    if (!utf8_to_wide(name, &child_wide)) {
        set_code(err_code, ManagedFsError::kInvalidName);
        return false;
    }
    ProtectedOwnerSd owner_sd;
    if (!owner_sd.init(nullptr)) {
        set_code(err_code, ManagedFsError::kPermissionOrOwner);
        return false;
    }
    const std::wstring child_path = win32_join_child(dos_path_, child_wide);
    ScopedWinHandle handle(
        CreateFileW(child_path.c_str(), FILE_WRITE_DATA | FILE_READ_ATTRIBUTES,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &owner_sd.sa,
                    CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!handle.valid()) {
        const DWORD last = GetLastError();
        set_code(err_code, (last == ERROR_FILE_EXISTS || last == ERROR_ALREADY_EXISTS)
                               ? ManagedFsError::kAlreadyExists
                               : ManagedFsError::kIoError);
        return false;
    }
    set_code(err_code, ManagedFsError::kOk);
    return true;
}

bool ManagedDir::write_existing_regular_file(std::string_view name, std::string_view bytes,
                                             std::string* error) const {
    if (!is_open() || !is_valid_managed_component(name)) {
        set_error(error, "invalid file name");
        return false;
    }
    std::wstring child_wide;
    if (!utf8_to_wide(name, &child_wide)) {
        set_error(error, "invalid file name encoding");
        return false;
    }
    const std::wstring child_path = win32_join_child(dos_path_, child_wide);
    ScopedWinHandle handle(
        CreateFileW(child_path.c_str(), FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | READ_CONTROL,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                    FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!handle.valid()) {
        set_error(error, "cannot open state file for write");
        return false;
    }
    bool is_reg = false;
    bool is_reparse = false;
    if (!win32_handle_stat_identity(handle.handle, nullptr, &is_reg, nullptr, &is_reparse) ||
        !is_reg || is_reparse || !win32_case_exact_leaf_matches(handle.handle, name) ||
        !win32_validate_dacl_impl(handle.handle, std::string(name), /*strict_owner_only=*/true,
                                  error)) {
        set_error(error, "unverified state file");
        return false;
    }
    std::size_t written = 0;
    while (written < bytes.size()) {
        const DWORD chunk =
            static_cast<DWORD>(std::min<std::size_t>(bytes.size() - written, 1024U * 1024U));
        DWORD wrote_now = 0;
        if (!WriteFile(handle.handle, bytes.data() + written, chunk, &wrote_now, nullptr) ||
            wrote_now == 0) {
            set_error(error, "cannot write state file");
            return false;
        }
        written += wrote_now;
    }
    return true;
}

bool ManagedDir::sync_existing_regular_file(std::string_view name, bool /*barrier_sync*/,
                                            std::string* error) const {
    if (!is_open() || !is_valid_managed_component(name)) {
        set_error(error, "invalid file name");
        return false;
    }
    std::wstring child_wide;
    if (!utf8_to_wide(name, &child_wide)) {
        set_error(error, "invalid file name encoding");
        return false;
    }
    const std::wstring child_path = win32_join_child(dos_path_, child_wide);
    // FlushFileBuffers on Windows requires GENERIC_WRITE / FILE_WRITE_DATA.
    ScopedWinHandle handle(
        CreateFileW(child_path.c_str(), FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | READ_CONTROL,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                    FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!handle.valid()) {
        set_error(error, "cannot open state file for sync");
        return false;
    }
    bool is_reg = false;
    bool is_reparse = false;
    if (!win32_handle_stat_identity(handle.handle, nullptr, &is_reg, nullptr, &is_reparse) ||
        !is_reg || is_reparse || !win32_case_exact_leaf_matches(handle.handle, name) ||
        !win32_validate_dacl_impl(handle.handle, std::string(name), /*strict_owner_only=*/true,
                                  error)) {
        set_error(error, "unverified state file");
        return false;
    }
    if (!FlushFileBuffers(handle.handle)) {
        set_error(error, "cannot sync state file");
        return false;
    }
    return true;
}

bool ManagedDir::write_exclusive_file(std::string_view name, std::string_view bytes,
                                      bool /*barrier_sync*/, std::string* error,
                                      ManagedFsError* err_code) const {
    if (!is_open() || !is_valid_managed_component(name)) {
        set_code(err_code, ManagedFsError::kInvalidName);
        set_error(error, "invalid file name");
        return false;
    }
    std::wstring child_wide;
    if (!utf8_to_wide(name, &child_wide)) {
        set_code(err_code, ManagedFsError::kInvalidName);
        set_error(error, "invalid file name encoding");
        return false;
    }
    ProtectedOwnerSd owner_sd;
    if (!owner_sd.init(error)) {
        set_code(err_code, ManagedFsError::kPermissionOrOwner);
        return false;
    }
    const std::wstring child_path = win32_join_child(dos_path_, child_wide);
    ScopedWinHandle handle(
        CreateFileW(child_path.c_str(), FILE_WRITE_DATA | FILE_READ_ATTRIBUTES,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &owner_sd.sa,
                    CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!handle.valid()) {
        const DWORD last = GetLastError();
        set_code(err_code, (last == ERROR_FILE_EXISTS || last == ERROR_ALREADY_EXISTS)
                               ? ManagedFsError::kAlreadyExists
                               : ManagedFsError::kIoError);
        set_error(error, "cannot create state file");
        return false;
    }
    std::size_t written = 0;
    while (written < bytes.size()) {
        const DWORD chunk =
            static_cast<DWORD>(std::min<std::size_t>(bytes.size() - written, 1024U * 1024U));
        DWORD wrote_now = 0;
        if (!WriteFile(handle.handle, bytes.data() + written, chunk, &wrote_now, nullptr) ||
            wrote_now == 0) {
            set_code(err_code, ManagedFsError::kIoError);
            set_error(error, "cannot write state file");
            return false;
        }
        written += wrote_now;
    }
    if (!FlushFileBuffers(handle.handle)) {
        set_code(err_code, ManagedFsError::kIoError);
        set_error(error, "cannot sync state file");
        return false;
    }
    set_code(err_code, ManagedFsError::kOk);
    return true;
}

bool ManagedDir::atomic_replace_file(std::string_view temp_name, std::string_view target_name,
                                     std::string* error) const {
    if (!is_open() || !is_valid_managed_component(temp_name) ||
        !is_valid_managed_component(target_name)) {
        set_error(error, "invalid file name for atomic replace");
        return false;
    }
    std::wstring temp_wide;
    std::wstring target_wide;
    if (!utf8_to_wide(temp_name, &temp_wide) || !utf8_to_wide(target_name, &target_wide)) {
        set_error(error, "invalid file name encoding");
        return false;
    }
    const std::wstring src_path = win32_join_child(dos_path_, temp_wide);
    const std::wstring dst_path = win32_join_child(dos_path_, target_wide);

    // Prefer NTFS POSIX-semantics atomic rename (Windows 10 1809+ / Server
    // 2019+), which succeeds even when concurrent readers hold FILE_SHARE_DELETE
    // handles to target_name.
    {
        ScopedWinHandle h(CreateFileW(src_path.c_str(), DELETE | SYNCHRONIZE | FILE_READ_ATTRIBUTES,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT,
                                      nullptr));
        if (h.valid()) {
            const std::size_t name_bytes = dst_path.size() * sizeof(wchar_t);
            const std::size_t total_bytes =
                offsetof(FILE_RENAME_INFO, FileName) + name_bytes + sizeof(wchar_t);
            std::vector<std::uint8_t> buf(total_bytes, 0);
            auto* info = reinterpret_cast<FILE_RENAME_INFO*>(buf.data());
            info->Flags = FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
            info->RootDirectory = nullptr;
            info->FileNameLength = static_cast<DWORD>(name_bytes);
            std::memcpy(info->FileName, dst_path.data(), name_bytes);
            if (SetFileInformationByHandle(h.handle, FileRenameInfoEx, info,
                                           static_cast<DWORD>(total_bytes))) {
                return true;
            }
            const DWORD last = GetLastError();
            if (last != ERROR_INVALID_PARAMETER && last != ERROR_NOT_SUPPORTED &&
                last != ERROR_INVALID_FUNCTION) {
                set_error(error, "cannot atomically replace state file");
                return false;
            }
        }
    }
    // Fallback for volumes without FileRenameInfoEx support.
    if (!MoveFileExW(src_path.c_str(), dst_path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        set_error(error, "cannot atomically replace state file");
        return false;
    }
    return true;
}

CommitSubdirStatus ManagedDir::commit_staged_subdir(const ManagedDir& staging_root,
                                                    std::string_view temp_dir,
                                                    const ManagedDir& generations_root,
                                                    std::string_view target_dir,
                                                    std::string* error) {
    if (!staging_root.is_open() || !generations_root.is_open() ||
        !is_valid_managed_component(temp_dir) || !is_valid_managed_component(target_dir)) {
        set_error(error, "invalid staged directory arguments");
        return CommitSubdirStatus::kError;
    }
    std::wstring temp_wide;
    std::wstring target_wide;
    if (!utf8_to_wide(temp_dir, &temp_wide) || !utf8_to_wide(target_dir, &target_wide)) {
        set_error(error, "invalid directory name encoding");
        return CommitSubdirStatus::kError;
    }
    const std::wstring src_path = win32_join_child(staging_root.dos_path_, temp_wide);
    const std::wstring dst_path = win32_join_child(generations_root.dos_path_, target_wide);
    if (MoveFileExW(src_path.c_str(), dst_path.c_str(), 0)) {
        return CommitSubdirStatus::kCommitted;
    }
    const DWORD last = GetLastError();
    if (last == ERROR_ALREADY_EXISTS || last == ERROR_ACCESS_DENIED) {
        // Distinguish a genuine target-already-exists collision from an open
        // handle or permission error by verifying target_dir exists as a
        // non-reparse directory.
        ManagedDir existing;
        if (generations_root.open_verified_subdir(target_dir, &existing)) {
            return CommitSubdirStatus::kAlreadyExists;
        }
    }
    set_error(error, "cannot publish the generation");
    return CommitSubdirStatus::kError;
}

bool ManagedDir::unlink_file(std::string_view name, bool ignore_missing) const {
    if (!is_open() || !is_valid_managed_component(name)) {
        return false;
    }
    std::wstring child_wide;
    if (!utf8_to_wide(name, &child_wide)) {
        return false;
    }
    const std::wstring child_path = win32_join_child(dos_path_, child_wide);
    if (DeleteFileW(child_path.c_str())) {
        return true;
    }
    const DWORD last = GetLastError();
    return ignore_missing && (last == ERROR_FILE_NOT_FOUND || last == ERROR_PATH_NOT_FOUND);
}

bool ManagedDir::remove_subdir_tree(std::string_view name) const {
    if (!is_open() || !is_valid_managed_component(name)) {
        return false;
    }
    std::wstring child_wide;
    if (!utf8_to_wide(name, &child_wide)) {
        return false;
    }
    win32_remove_tree_wide(win32_join_child(dos_path_, child_wide));
    return true;
}

bool ManagedDir::sync_dir_barrier(std::string* /*error*/) const {
    // On Windows NTFS, FlushFileBuffers on a read-only directory handle fails
    // with ERROR_ACCESS_DENIED; durability relies on per-file FlushFileBuffers
    // prior to close plus atomic NTFS rename.
    return is_open();
}

bool read_verified_host_config_file(const std::string& path, std::string* out, std::string* error) {
    if (out == nullptr || path.empty()) {
        set_error(error, "invalid --host-config path");
        return false;
    }
    std::wstring wide_path;
    if (!utf8_to_wide(path, &wide_path)) {
        set_error(error, "invalid --host-config path encoding");
        return false;
    }
    ScopedWinHandle handle(
        CreateFileW(wide_path.c_str(), FILE_READ_DATA | FILE_READ_ATTRIBUTES | READ_CONTROL,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                    FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    if (!handle.valid()) {
        set_error(error, "cannot open --host-config: " + path);
        return false;
    }
    FileStatIdentity before;
    bool is_reg = false;
    bool is_reparse = false;
    if (!win32_handle_stat_identity(handle.handle, &before, &is_reg, nullptr, &is_reparse) ||
        !is_reg || is_reparse || before.size > 1024U * 1024U) {
        set_error(error, "--host-config is not a Host-owned regular file under 1 MiB");
        return false;
    }
    if (!win32_validate_dacl_impl(handle.handle, "--host-config", /*strict_owner_only=*/false,
                                  error)) {
        return false;
    }
    std::vector<std::uint8_t> bytes;
    bytes.reserve(static_cast<std::size_t>(before.size));
    std::uint8_t chunk[8192];
    for (;;) {
        DWORD read_now = 0;
        if (!ReadFile(handle.handle, chunk, sizeof(chunk), &read_now, nullptr)) {
            set_error(error, "cannot read --host-config");
            return false;
        }
        if (read_now == 0) {
            break;
        }
        if (bytes.size() + read_now > 1024U * 1024U) {
            set_error(error, "--host-config exceeds 1 MiB");
            return false;
        }
        bytes.insert(bytes.end(), chunk, chunk + read_now);
    }
    FileStatIdentity after;
    bool after_reg = false;
    bool after_reparse = false;
    if (!win32_handle_stat_identity(handle.handle, &after, &after_reg, nullptr, &after_reparse) ||
        !after_reg || after_reparse || !same_file_identity(before, after) ||
        bytes.size() != after.size) {
        set_error(error, "--host-config changed while it was read");
        return false;
    }
    out->assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    return true;
}

void write_stderr_atomic(std::string_view line) noexcept {
    if (line.empty()) {
        return;
    }
    HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
    if (h == nullptr || h == INVALID_HANDLE_VALUE) {
        return;
    }
    DWORD written = 0;
    (void)WriteFile(h, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
}

#endif // _WIN32

} // namespace workerlet::host
