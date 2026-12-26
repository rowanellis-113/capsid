// Deployment-input safe-read boundary (M1D). See artifact_safe_read.h.

#include "host/artifact_safe_read.h"

#include "host/managed_fs.h"
#include "host/safe_fd_read.h"

#include <jansson.h>

#include <cerrno>
#include <cstring>

#if defined(_WIN32)
#include "common/win32_compat.h"
#elif defined(__linux__)
#include "common/linux_uapi_compat.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#elif defined(__APPLE__)
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace workerlet::host {
namespace {

SafeReadResult fail_result(SafeReadErrorCode code, const char* message) {
    SafeReadResult result;
    result.code = code;
    result.message = message;
    return result;
}

// Path syntax: relative, non-empty components, no ".", "..", NUL or
// leading slash. The kernel flags additionally forbid traversal, but the
// syntax check keeps error semantics uniform and rejects hostile paths
// before any descriptor work.
bool valid_relative_path(std::string_view path) {
    if (path.empty() || path.front() == '/' || path.find('\0') != std::string_view::npos) {
        return false;
    }
    std::size_t begin = 0;
    while (begin <= path.size()) {
        const std::size_t end = path.find('/', begin);
        const std::size_t component_end = end == std::string_view::npos ? path.size() : end;
        const std::size_t length = component_end - begin;
        if (length == 0) {
            return false; // empty component (double slash or trailing)
        }
        if (length == 1 && path[begin] == '.') {
            return false;
        }
        if (length == 2 && path[begin] == '.' && path[begin + 1] == '.') {
            return false;
        }
        if (end == std::string_view::npos) {
            break;
        }
        begin = end + 1;
    }
    return true;
}

#if defined(__linux__)

int open_beneath(int root_fd, const char* path) {
    struct open_how how = {};
    how.flags = O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
    how.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS;
    const int fd = static_cast<int>(syscall(SYS_openat2, root_fd, path, &how, sizeof(how)));
    if (fd < 0 && errno == ENOSYS) {
        // Linux requires openat2 for deployment reads; an old kernel fails
        // closed rather than falling back to a less strict open.
        errno = ENOSYS;
    }
    return fd;
}

#elif defined(__APPLE__)

// Component-by-component dirfd walk with O_NOFOLLOW and APFS case-exact leaf
// verification at every step.
int open_beneath(int root_fd, const char* path) {
    const std::string relative(path);
    int dir_fd = root_fd;
    std::size_t begin = 0;
    while (begin < relative.size()) {
        const std::size_t end = relative.find('/', begin);
        const std::string component =
            relative.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
        const bool last = end == std::string::npos;
        const int next = openat(dir_fd, component.c_str(),
                                (last ? O_RDONLY : O_RDONLY | O_DIRECTORY) | O_CLOEXEC |
                                    O_NOFOLLOW | O_NONBLOCK);
        if (next < 0) {
            if (dir_fd != root_fd) {
                close(dir_fd);
            }
            return -1;
        }
        char resolved[PATH_MAX] = {};
        if (fcntl(next, F_GETPATH, resolved) != 0) {
            close(next);
            if (dir_fd != root_fd) {
                close(dir_fd);
            }
            errno = EIO;
            return -1;
        }
        const std::string_view full(resolved);
        const std::size_t slash = full.rfind('/');
        const std::string_view leaf =
            slash == std::string_view::npos ? full : full.substr(slash + 1);
        if (leaf != component) {
            close(next);
            if (dir_fd != root_fd) {
                close(dir_fd);
            }
            errno = ENOENT;
            return -1;
        }
        if (dir_fd != root_fd) {
            close(dir_fd);
        }
        if (last) {
            return next;
        }
        dir_fd = next;
        begin = end + 1;
    }
    // Unreachable for validated non-empty relative paths; fail closed.
    return -1;
}

#elif defined(_WIN32)

// Component-wise walk with reparse-point rejection: every intermediate
// directory is opened with FILE_FLAG_OPEN_REPARSE_POINT so a
// symlink/junction is detected (via its reparse attribute) instead of
// being followed; the final component is opened with the same flag, so a
// symlinked file is rejected too. Deployment reads never traverse out of
// the verified root.
int open_beneath_handle(HANDLE root_handle, const char* path) {
    if (root_handle == INVALID_HANDLE_VALUE || root_handle == nullptr) {
        errno = EBADF;
        return -1;
    }
    DWORD needed = GetFinalPathNameByHandleW(root_handle, nullptr, 0, FILE_NAME_NORMALIZED);
    if (needed == 0) {
        errno = EIO;
        return -1;
    }
    std::wstring root_path(needed, L'\0');
    const DWORD written =
        GetFinalPathNameByHandleW(root_handle, &root_path[0], needed, FILE_NAME_NORMALIZED);
    if (written == 0 || written >= needed) {
        errno = EIO;
        return -1;
    }
    root_path.resize(written);
    // The relative path is validated UTF-8 text (valid_relative_path
    // rejects NULs and traversals); convert it to wide for the Win32 APIs.
    const int wide_size = MultiByteToWideChar(CP_UTF8, 0, path, -1, nullptr, 0);
    if (wide_size <= 0) {
        errno = EINVAL;
        return -1;
    }
    std::wstring wide_path(static_cast<std::size_t>(wide_size - 1), L'\0');
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, &wide_path[0], wide_size) <= 0) {
        errno = EINVAL;
        return -1;
    }
    for (wchar_t& character : wide_path) {
        if (character == L'/') {
            character = L'\\';
        }
    }
    std::wstring current = root_path;
    if (!current.empty() && current.back() != L'\\') {
        current.push_back(L'\\');
    }
    std::size_t begin = 0;
    HANDLE final_handle = INVALID_HANDLE_VALUE;
    while (begin < wide_path.size()) {
        const std::size_t end = wide_path.find(L'\\', begin);
        const std::wstring component =
            wide_path.substr(begin, end == std::wstring::npos ? std::wstring::npos : end - begin);
        const bool last = end == std::wstring::npos;
        if (!current.empty() && current.back() != L'\\') {
            current.push_back(L'\\');
        }
        current += component;
        const HANDLE handle = CreateFileW(
            current.c_str(), last ? GENERIC_READ : FILE_LIST_DIRECTORY,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            (last ? FILE_ATTRIBUTE_NORMAL : FILE_FLAG_BACKUP_SEMANTICS) |
                FILE_FLAG_OPEN_REPARSE_POINT,
            nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            errno = GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND
                        ? ENOENT
                        : EIO;
            return -1;
        }
        FILE_ATTRIBUTE_TAG_INFO attributes = {};
        const bool reparse = GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &attributes,
                                                          sizeof(attributes)) != 0 &&
                             (attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
        if (reparse) {
            CloseHandle(handle);
            errno = ELOOP;
            return -1;
        }
        if (last) {
            final_handle = handle;
            break;
        }
        CloseHandle(handle);
        begin = end + 1;
    }
    if (final_handle == INVALID_HANDLE_VALUE) {
        errno = ENOENT;
        return -1;
    }
    const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(final_handle), _O_RDONLY | _O_BINARY);
    if (fd < 0) {
        CloseHandle(final_handle);
    }
    return fd;
}

void win32_filetime_to_unix(const FILETIME& ft, std::int64_t* sec, std::int64_t* nsec) {
    constexpr std::uint64_t kTicksPerSec = 10000000ULL;
    constexpr std::uint64_t kEpochDiffSec = 11644473600ULL;
    const std::uint64_t ticks =
        (static_cast<std::uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    const std::uint64_t total_sec = ticks / kTicksPerSec;
    const std::uint64_t rem_ticks = ticks % kTicksPerSec;
    *sec = static_cast<std::int64_t>(total_sec) - static_cast<std::int64_t>(kEpochDiffSec);
    *nsec = static_cast<std::int64_t>(rem_ticks * 100ULL);
}

bool win32_stat_identity_from_handle(HANDLE handle, FileStatIdentity* out, bool* is_regular) {
    BY_HANDLE_FILE_INFORMATION info = {};
    if (!GetFileInformationByHandle(handle, &info)) {
        return false;
    }
    const bool reparse = (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    const bool directory = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (is_regular != nullptr) {
        *is_regular = !reparse && !directory && GetFileType(handle) == FILE_TYPE_DISK;
    }
    if (out != nullptr) {
        out->dev = static_cast<std::uint64_t>(info.dwVolumeSerialNumber);
        out->inode = (static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
        out->size = (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
        win32_filetime_to_unix(info.ftLastWriteTime, &out->mtime_sec, &out->mtime_nsec);
        FILE_BASIC_INFO basic = {};
        if (GetFileInformationByHandleEx(handle, FileBasicInfo, &basic, sizeof(basic)) != 0 &&
            basic.ChangeTime.QuadPart > 0) {
            FILETIME change_ft = {};
            change_ft.dwLowDateTime = static_cast<DWORD>(basic.ChangeTime.LowPart);
            change_ft.dwHighDateTime = static_cast<DWORD>(basic.ChangeTime.HighPart);
            win32_filetime_to_unix(change_ft, &out->ctime_sec, &out->ctime_nsec);
        } else {
            win32_filetime_to_unix(info.ftLastWriteTime, &out->ctime_sec, &out->ctime_nsec);
        }
    }
    return true;
}

bool win32_leaf_matches_exact(HANDLE handle, const std::wstring& expected_component) {
    const DWORD needed =
        GetFinalPathNameByHandleW(handle, nullptr, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (needed == 0) {
        return false;
    }
    std::wstring resolved(needed, L'\0');
    const DWORD written = GetFinalPathNameByHandleW(handle, resolved.data(), needed,
                                                    FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (written == 0 || written >= needed) {
        return false;
    }
    resolved.resize(written);
    while (resolved.size() > 7 && resolved.back() == L'\\') {
        resolved.pop_back();
    }
    const std::size_t slash = resolved.rfind(L'\\');
    const std::wstring_view leaf = slash == std::wstring::npos
                                       ? std::wstring_view(resolved)
                                       : std::wstring_view(resolved).substr(slash + 1);
    return leaf == expected_component;
}

// Native HANDLE component-wise safe read beneath root_handle: enforces
// FILE_FLAG_OPEN_REPARSE_POINT, NTFS case-exact leaf verification, allowlist
// non-owner write-DACL validation, bounded native ReadFile, and real 64-bit
// FileIndex + NTFS ChangeTime TOCTOU verification (zero CRT _open_osfhandle
// fd pressure and zero _fstat64 st_ino == 0 blindness).
SafeReadResult safe_read_regular_file_win32_handle(HANDLE root_handle,
                                                   std::string_view relative_path,
                                                   std::size_t max_bytes) {
    if (root_handle == INVALID_HANDLE_VALUE || root_handle == nullptr) {
        return fail_result(SafeReadErrorCode::kIoError, "cannot open deployment file");
    }
    const DWORD needed =
        GetFinalPathNameByHandleW(root_handle, nullptr, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (needed == 0) {
        return fail_result(SafeReadErrorCode::kIoError, "cannot resolve deployment root");
    }
    std::wstring current(needed, L'\0');
    const DWORD written = GetFinalPathNameByHandleW(root_handle, current.data(), needed,
                                                    FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (written == 0 || written >= needed) {
        return fail_result(SafeReadErrorCode::kIoError, "cannot resolve deployment root");
    }
    current.resize(written);

    const std::string path_str(relative_path);
    const int wide_size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path_str.data(),
                                              static_cast<int>(path_str.size()), nullptr, 0);
    if (wide_size <= 0) {
        return fail_result(SafeReadErrorCode::kInvalidPath, "invalid deployment relative path");
    }
    std::wstring wide_path(static_cast<std::size_t>(wide_size), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path_str.data(),
                            static_cast<int>(path_str.size()), wide_path.data(),
                            wide_size) != wide_size) {
        return fail_result(SafeReadErrorCode::kInvalidPath, "invalid deployment relative path");
    }
    for (wchar_t& character : wide_path) {
        if (character == L'/') {
            character = L'\\';
        }
    }

    std::size_t begin = 0;
    HANDLE final_handle = INVALID_HANDLE_VALUE;
    while (begin < wide_path.size()) {
        const std::size_t end = wide_path.find(L'\\', begin);
        const std::wstring component =
            wide_path.substr(begin, end == std::wstring::npos ? std::wstring::npos : end - begin);
        const bool last = end == std::wstring::npos;
        if (!current.empty() && current.back() != L'\\') {
            current.push_back(L'\\');
        }
        current += component;
        const DWORD access =
            READ_CONTROL | FILE_READ_ATTRIBUTES | (last ? FILE_READ_DATA : FILE_LIST_DIRECTORY);
        const DWORD flags = FILE_FLAG_OPEN_REPARSE_POINT |
                            (last ? FILE_FLAG_SEQUENTIAL_SCAN : FILE_FLAG_BACKUP_SEMANTICS);
        const HANDLE handle = CreateFileW(current.c_str(), access,
                                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                          nullptr, OPEN_EXISTING, flags, nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            const DWORD last_err = GetLastError();
            if (last_err == ERROR_FILE_NOT_FOUND || last_err == ERROR_PATH_NOT_FOUND) {
                return fail_result(SafeReadErrorCode::kMissingFile,
                                   "deployment file does not exist");
            }
            return fail_result(SafeReadErrorCode::kIoError, "cannot open deployment file");
        }
        FILE_ATTRIBUTE_TAG_INFO attributes = {};
        const bool got_tag = GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &attributes,
                                                          sizeof(attributes)) != 0;
        if (!got_tag || (attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
            CloseHandle(handle);
            return fail_result(SafeReadErrorCode::kNotRegularFile,
                               "deployment path contains a symlink");
        }
        if (!win32_leaf_matches_exact(handle, component)) {
            CloseHandle(handle);
            return fail_result(SafeReadErrorCode::kMissingFile,
                               "deployment path case does not match on disk");
        }
        if (!validate_win32_no_non_owner_write_dacl(handle, "deployment path", nullptr)) {
            CloseHandle(handle);
            return fail_result(SafeReadErrorCode::kIoError,
                               "deployment path owner or permissions rejected");
        }
        if (last) {
            final_handle = handle;
            break;
        }
        if ((attributes.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            CloseHandle(handle);
            return fail_result(SafeReadErrorCode::kMissingFile,
                               "deployment parent is not a directory");
        }
        CloseHandle(handle);
        begin = end + 1;
    }
    if (final_handle == INVALID_HANDLE_VALUE) {
        return fail_result(SafeReadErrorCode::kMissingFile, "deployment file does not exist");
    }

    FileStatIdentity before;
    bool before_regular = false;
    if (!win32_stat_identity_from_handle(final_handle, &before, &before_regular)) {
        CloseHandle(final_handle);
        return fail_result(SafeReadErrorCode::kIoError, "cannot stat deployment file");
    }
    if (!before_regular) {
        CloseHandle(final_handle);
        return fail_result(SafeReadErrorCode::kNotRegularFile,
                           "deployment path is not a regular file");
    }
    if (before.size > max_bytes) {
        CloseHandle(final_handle);
        return fail_result(SafeReadErrorCode::kOverLimit, "deployment file exceeds the size limit");
    }

    SafeFile file;
    file.bytes.reserve(static_cast<std::size_t>(before.size));
    std::uint8_t chunk[8192];
    for (;;) {
        DWORD read_now = 0;
        if (!ReadFile(final_handle, chunk, sizeof(chunk), &read_now, nullptr)) {
            CloseHandle(final_handle);
            return fail_result(SafeReadErrorCode::kIoError, "deployment file read failed");
        }
        if (read_now == 0) {
            break;
        }
        if (file.bytes.size() + read_now > max_bytes) {
            CloseHandle(final_handle);
            return fail_result(SafeReadErrorCode::kOverLimit,
                               "deployment file exceeds the size limit");
        }
        file.bytes.insert(file.bytes.end(), chunk, chunk + read_now);
    }

    FileStatIdentity after;
    bool after_regular = false;
    const bool stat_after_ok =
        win32_stat_identity_from_handle(final_handle, &after, &after_regular);
    CloseHandle(final_handle);
    if (!stat_after_ok || !after_regular || !same_file_identity(before, after) ||
        file.bytes.size() != after.size) {
        return fail_result(SafeReadErrorCode::kIdentityChanged,
                           "deployment file changed while reading");
    }

    file.identity.dev = after.dev;
    file.identity.inode = after.inode;
    file.identity.size = after.size;
    file.identity.mtime_sec = after.mtime_sec;
    file.identity.mtime_nsec = after.mtime_nsec;
    file.identity.ctime_sec = after.ctime_sec;
    file.identity.ctime_nsec = after.ctime_nsec;
    SafeReadResult result;
    result.code = SafeReadErrorCode::kNone;
    result.file = std::move(file);
    return result;
}

int open_beneath(int root_fd, const char* path) {
    const HANDLE root_handle = reinterpret_cast<HANDLE>(_get_osfhandle(root_fd));
    return open_beneath_handle(root_handle, path);
}

#else
#error "workerlet host safe-read requires Linux, macOS or Windows"
#endif

SafeReadResult read_regular_file_at(int fd, std::size_t max_bytes) {
    SafeFile file;
    FileStatIdentity st;
    const ReadFdStatus status = read_regular_fd_bounded(fd, max_bytes, &file.bytes, &st);
    switch (status) {
    case ReadFdStatus::kOk:
        file.identity.dev = st.dev;
        file.identity.inode = st.inode;
        file.identity.size = st.size;
        file.identity.mtime_sec = st.mtime_sec;
        file.identity.mtime_nsec = st.mtime_nsec;
        file.identity.ctime_sec = st.ctime_sec;
        file.identity.ctime_nsec = st.ctime_nsec;
        {
            SafeReadResult result;
            result.code = SafeReadErrorCode::kNone;
            result.file = std::move(file);
            return result;
        }
    case ReadFdStatus::kStatFailed:
        return fail_result(SafeReadErrorCode::kIoError, "cannot stat deployment file");
    case ReadFdStatus::kNotRegular:
        return fail_result(SafeReadErrorCode::kNotRegularFile,
                           "deployment path is not a regular file");
    case ReadFdStatus::kTooLarge:
        return fail_result(SafeReadErrorCode::kOverLimit, "deployment file exceeds the size limit");
    case ReadFdStatus::kReadFailed:
        return fail_result(SafeReadErrorCode::kIoError, "deployment file read failed");
    case ReadFdStatus::kChangedDuringRead:
        return fail_result(SafeReadErrorCode::kIdentityChanged,
                           "deployment file changed while reading");
    }
    return fail_result(SafeReadErrorCode::kIoError, "deployment file read failed");
}

} // namespace

bool valid_app_version_id(std::string_view value, std::size_t max_length) {
    if (value.empty() || value.size() > max_length) {
        return false;
    }
    for (std::size_t index = 0; index < value.size(); ++index) {
        const char c = value[index];
        const bool alnum =
            (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        const bool extra = c == '.' || c == '_' || c == '-';
        if (!alnum && !extra) {
            return false;
        }
        // No empty or ".." component: the first char cannot be a
        // separator, and a '.' must not be followed by '.'.
        if (index == 0 && (c == '.' || c == '_' || c == '-')) {
            return false;
        }
        if (c == '.' && index + 1 < value.size() && value[index + 1] == '.') {
            return false;
        }
    }
    return true;
}

SafeReadResult safe_read_regular_file(int root_fd, std::string_view relative_path,
                                      std::size_t max_bytes) {
    if (root_fd < 0 || !valid_relative_path(relative_path)) {
        return fail_result(SafeReadErrorCode::kInvalidPath, "invalid deployment relative path");
    }
    const std::string path(relative_path);
    const int fd = open_beneath(root_fd, path.c_str());
    if (fd < 0) {
        if (errno == ENOSYS) {
            return fail_result(SafeReadErrorCode::kIoError, "openat2 is required on Linux");
        }
        if (errno == ENOENT || errno == ENOTDIR) {
            return fail_result(SafeReadErrorCode::kMissingFile, "deployment file does not exist");
        }
        if (errno == ELOOP) {
            return fail_result(SafeReadErrorCode::kNotRegularFile,
                               "deployment path contains a symlink");
        }
        // Socket nodes: Linux open(2) refuses them with ENXIO, but macOS
        // (BSD) reports a different errno for the same node type. Classify
        // by probing the node type instead of trusting either errno, so
        // the mapping is platform-independent (§13.5). The probe is
        // diagnostic only: open already failed, so either way the deploy
        // is rejected fail-closed. (Windows has no fstatat; the open
        // failure itself is the verdict there.)
#if !defined(_WIN32)
        struct stat node = {};
        if (fstatat(root_fd, path.c_str(), &node, AT_SYMLINK_NOFOLLOW) == 0 &&
            S_ISSOCK(node.st_mode)) {
            return fail_result(SafeReadErrorCode::kNotRegularFile,
                               "deployment path is not a regular file");
        }
#endif
        return fail_result(SafeReadErrorCode::kIoError, "cannot open deployment file");
    }
    SafeReadResult result = read_regular_file_at(fd, max_bytes);
    close(fd);
    return result;
}

SafeReadResult safe_read_regular_file_dir(const ManagedDir& root_dir,
                                          std::string_view relative_path, std::size_t max_bytes) {
    if (!root_dir.is_open() || !valid_relative_path(relative_path)) {
        return fail_result(SafeReadErrorCode::kInvalidPath, "invalid deployment relative path");
    }
#if !defined(_WIN32)
    return safe_read_regular_file(root_dir.posix_fd(), relative_path, max_bytes);
#else
    return safe_read_regular_file_win32_handle(static_cast<HANDLE>(root_dir.native_handle()),
                                               relative_path, max_bytes);
#endif
}

template <typename ReadOneFn>
SafeReadResult safe_read_version_artifacts_impl(ReadOneFn&& read_one, std::string_view app,
                                                std::string_view version,
                                                std::size_t max_total_bytes) {
    if (!valid_app_version_id(app, 64) || !valid_app_version_id(version, 128)) {
        return fail_result(SafeReadErrorCode::kInvalidPath, "invalid app or version identifier");
    }
    const std::string prefix = std::string(app) + "/" + std::string(version) + "/";

    SafeReadResult result;
    std::size_t total = 0;
    SafeFile workerlet_json;
    SafeFile bundle;
    SafeFile bytecode;
    SafeFile attestation;
    SafeFile signature;
    const auto collect = [&](const char* name, SafeFile* target, std::size_t limit) -> bool {
        SafeReadResult one = read_one(prefix + name, limit);
        if (one.code != SafeReadErrorCode::kNone) {
            result = std::move(one);
            return false;
        }
        total += one.file.bytes.size();
        if (total > max_total_bytes) {
            result = fail_result(SafeReadErrorCode::kOverLimit,
                                 "version artifacts exceed the total limit");
            return false;
        }
        *target = std::move(one.file);
        return true;
    };

    // Required files with per-file limits. Read workerlet.json first so a custom
    // "entry" path is collected instead of hardcoding "bundle.mjs".
    if (!collect("workerlet.json", &workerlet_json, kMaxConfigFileBytes)) {
        return result;
    }
    std::string entry_name = "bundle.mjs";
    {
        json_error_t parse_error;
        json_t* root = json_loadb(reinterpret_cast<const char*>(workerlet_json.bytes.data()),
                                  workerlet_json.bytes.size(), 0, &parse_error);
        if (root != nullptr) {
            if (json_is_object(root)) {
                json_t* entry = json_object_get(root, "entry");
                if (entry != nullptr) {
                    if (!json_is_string(entry) || json_string_value(entry)[0] == '\0' ||
                        !valid_relative_path(json_string_value(entry))) {
                        json_decref(root);
                        return fail_result(SafeReadErrorCode::kInvalidPath, "invalid entry path");
                    }
                    entry_name = json_string_value(entry);
                }
            }
            json_decref(root);
        }
    }
    if (!collect(entry_name.c_str(), &bundle, kMaxBundleFileBytes)) {
        return result;
    }

    // Bytecode triple: strictly 0 or 3. Each of the three files is probed
    // independently; a partial set (any one or two present) is an
    // all-or-none violation, not a source-only version.
    const char* const bytecode_names[] = {
        "bundle.qjsb",
        "bytecode.json",
        "bytecode.sig",
    };
    const std::size_t bytecode_limits[] = {
        kMaxBundleFileBytes,
        kMaxAttestationFileBytes,
        kBytecodeSignatureBytes,
    };
    SafeReadResult probes[3];
    bool present[3] = {};
    for (std::size_t index = 0; index < 3; ++index) {
        probes[index] = read_one(prefix + bytecode_names[index], bytecode_limits[index]);
        present[index] = probes[index].code != SafeReadErrorCode::kMissingFile;
        if (present[index] && probes[index].code != SafeReadErrorCode::kNone) {
            return probes[index];
        }
    }
    const int present_count = (present[0] ? 1 : 0) + (present[1] ? 1 : 0) + (present[2] ? 1 : 0);
    if (present_count != 0 && present_count != 3) {
        // Partial set: any one or two of the three files is an
        // all-or-none violation, not a source-only version.
        return fail_result(SafeReadErrorCode::kMissingFile,
                           "bytecode artifacts must be all-or-none");
    }
    const bool bytecode_present = present_count == 3;
    if (bytecode_present) {
        bytecode = std::move(probes[0].file);
        attestation = std::move(probes[1].file);
        signature = std::move(probes[2].file);
        total += bytecode.bytes.size() + attestation.bytes.size() + signature.bytes.size();
        if (total > max_total_bytes) {
            return fail_result(SafeReadErrorCode::kOverLimit,
                               "version artifacts exceed the total limit");
        }
    }

    SafeReadResult snapshot;
    snapshot.code = SafeReadErrorCode::kNone;
    snapshot.file = SafeFile{};
    VersionArtifacts artifacts;
    artifacts.workerlet_json = std::move(workerlet_json);
    artifacts.bundle = std::move(bundle);
    artifacts.has_bytecode = bytecode_present;
    artifacts.bytecode = std::move(bytecode);
    artifacts.attestation = std::move(attestation);
    artifacts.signature = std::move(signature);
    // The snapshot file carries the whole version's byte total so the
    // caller can bound staging without re-reading.
    snapshot.file.bytes.resize(0);
    snapshot.file.identity.size = static_cast<std::uint64_t>(total);
    snapshot.artifacts = std::move(artifacts);
    return snapshot;
}

SafeReadResult safe_read_version_artifacts(int root_fd, std::string_view app,
                                           std::string_view version, std::size_t max_total_bytes) {
    return safe_read_version_artifacts_impl(
        [root_fd](const std::string& rel, std::size_t limit) {
            return safe_read_regular_file(root_fd, rel, limit);
        },
        app, version, max_total_bytes);
}

SafeReadResult safe_read_version_artifacts_dir(const ManagedDir& root_dir, std::string_view app,
                                               std::string_view version,
                                               std::size_t max_total_bytes) {
    return safe_read_version_artifacts_impl(
        [&root_dir](const std::string& rel, std::size_t limit) {
            return safe_read_regular_file_dir(root_dir, rel, limit);
        },
        app, version, max_total_bytes);
}

} // namespace workerlet::host
