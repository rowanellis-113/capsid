#include "host/safe_fd_read.h"

#include "common/win32_compat.h"

#include <algorithm>
#include <cerrno>
#if !defined(_WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace workerlet::host {

namespace {

#if defined(__APPLE__)
#define WORKERLET_SAFE_FD_MTIME_SEC(st) ((st).st_mtimespec.tv_sec)
#define WORKERLET_SAFE_FD_MTIME_NSEC(st) ((st).st_mtimespec.tv_nsec)
#define WORKERLET_SAFE_FD_CTIME_SEC(st) ((st).st_ctimespec.tv_sec)
#define WORKERLET_SAFE_FD_CTIME_NSEC(st) ((st).st_ctimespec.tv_nsec)
#elif defined(_WIN32)
#define WORKERLET_SAFE_FD_MTIME_SEC(st) ((st).st_mtime)
#define WORKERLET_SAFE_FD_MTIME_NSEC(st) 0
#define WORKERLET_SAFE_FD_CTIME_SEC(st) ((st).st_ctime)
#define WORKERLET_SAFE_FD_CTIME_NSEC(st) 0
#else
#define WORKERLET_SAFE_FD_MTIME_SEC(st) ((st).st_mtim.tv_sec)
#define WORKERLET_SAFE_FD_MTIME_NSEC(st) ((st).st_mtim.tv_nsec)
#define WORKERLET_SAFE_FD_CTIME_SEC(st) ((st).st_ctim.tv_sec)
#define WORKERLET_SAFE_FD_CTIME_NSEC(st) ((st).st_ctim.tv_nsec)
#endif

} // namespace

bool fstat_identity(int fd, FileStatIdentity* out, bool* is_regular) {
    if (fd < 0 || out == nullptr) {
        return false;
    }
#if defined(_WIN32)
    struct _stat64 st = {};
    if (_fstat64(fd, &st) != 0) {
        return false;
    }
    if (is_regular != nullptr) {
        *is_regular = (st.st_mode & _S_IFREG) != 0;
    }
#else
    struct stat st = {};
    if (fstat(fd, &st) != 0) {
        return false;
    }
    if (is_regular != nullptr) {
        *is_regular = S_ISREG(st.st_mode);
    }
#endif
    if (st.st_size < 0) {
        return false;
    }
    out->dev = static_cast<std::uint64_t>(st.st_dev);
    out->inode = static_cast<std::uint64_t>(st.st_ino);
    out->size = static_cast<std::uint64_t>(st.st_size);
    out->mtime_sec = static_cast<std::int64_t>(WORKERLET_SAFE_FD_MTIME_SEC(st));
    out->mtime_nsec = static_cast<std::int64_t>(WORKERLET_SAFE_FD_MTIME_NSEC(st));
    out->ctime_sec = static_cast<std::int64_t>(WORKERLET_SAFE_FD_CTIME_SEC(st));
    out->ctime_nsec = static_cast<std::int64_t>(WORKERLET_SAFE_FD_CTIME_NSEC(st));
#if !defined(_WIN32)
    out->uid = static_cast<std::uint32_t>(st.st_uid);
    out->mode = static_cast<std::uint32_t>(st.st_mode);
#endif
    return true;
}

bool same_file_identity(const FileStatIdentity& a, const FileStatIdentity& b) noexcept {
    return a.dev == b.dev && a.inode == b.inode && a.size == b.size && a.mtime_sec == b.mtime_sec &&
           a.mtime_nsec == b.mtime_nsec && a.ctime_sec == b.ctime_sec &&
           a.ctime_nsec == b.ctime_nsec
#if !defined(_WIN32)
           && a.uid == b.uid && a.mode == b.mode
#endif
        ;
}

ReadFdStatus read_regular_fd_bounded_from_stat(int fd, const FileStatIdentity& before,
                                               std::size_t max_bytes,
                                               std::vector<std::uint8_t>* out,
                                               FileStatIdentity* identity_out) {
    if (out == nullptr || fd < 0) {
        return ReadFdStatus::kStatFailed;
    }
    out->clear();
    if (before.size > max_bytes) {
        return ReadFdStatus::kTooLarge;
    }

    const std::size_t expected = static_cast<std::size_t>(before.size);
    out->resize(expected);
    std::size_t offset = 0;
    while (offset < expected) {
#if defined(_WIN32)
        const std::size_t chunk = std::min<std::size_t>(expected - offset, 16U * 1024U * 1024U);
        const ssize_t count = read(fd, out->data() + offset, static_cast<unsigned int>(chunk));
#else
        const ssize_t count =
            pread(fd, out->data() + offset, expected - offset, static_cast<off_t>(offset));
#endif
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            out->clear();
            return ReadFdStatus::kReadFailed;
        }
        if (count == 0) {
            out->clear();
            return ReadFdStatus::kChangedDuringRead;
        }
        offset += static_cast<std::size_t>(count);
    }

    // Verify no extra byte exists past the stated size (catches concurrent growth).
    std::uint8_t extra = 0;
    ssize_t extra_count = 0;
    do {
#if defined(_WIN32)
        extra_count = read(fd, &extra, 1);
#else
        extra_count = pread(fd, &extra, 1, static_cast<off_t>(expected));
#endif
    } while (extra_count < 0 && errno == EINTR);
    if (extra_count < 0) {
        out->clear();
        return ReadFdStatus::kReadFailed;
    }
    if (extra_count > 0) {
        out->clear();
        return ReadFdStatus::kChangedDuringRead;
    }

    FileStatIdentity after;
    bool after_regular = false;
    if (!fstat_identity(fd, &after, &after_regular) || !after_regular ||
        !same_file_identity(before, after)) {
        out->clear();
        return ReadFdStatus::kChangedDuringRead;
    }
    if (identity_out != nullptr) {
        *identity_out = before;
    }
    return ReadFdStatus::kOk;
}

ReadFdStatus read_regular_fd_bounded(int fd, std::size_t max_bytes, std::vector<std::uint8_t>* out,
                                     FileStatIdentity* identity_out) {
    if (out == nullptr || fd < 0) {
        return ReadFdStatus::kStatFailed;
    }
    out->clear();
    FileStatIdentity before;
    bool regular = false;
    if (!fstat_identity(fd, &before, &regular)) {
        return ReadFdStatus::kStatFailed;
    }
    if (!regular) {
        return ReadFdStatus::kNotRegular;
    }
    return read_regular_fd_bounded_from_stat(fd, before, max_bytes, out, identity_out);
}

bool write_all_fd(int fd, std::string_view data) {
    std::size_t written = 0;
    while (written < data.size()) {
#if defined(_WIN32)
        const ssize_t n =
            workerlet::win32::write_any_fd(fd, data.data() + written, data.size() - written);
#else
        const ssize_t n = ::write(fd, data.data() + written, data.size() - written);
#endif
        if (n > 0) {
            written += static_cast<std::size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        return false;
    }
    return true;
}

#if defined(_WIN32)
bool utf8_to_wide(std::string_view utf8, std::wstring* out) {
    if (out == nullptr) {
        return false;
    }
    out->clear();
    if (utf8.empty()) {
        return true;
    }
    const int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
                                           static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return false;
    }
    out->assign(static_cast<std::size_t>(needed), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
                            static_cast<int>(utf8.size()), &(*out)[0], needed) <= 0) {
        out->clear();
        return false;
    }
    return true;
}

Win32OpenStatus open_regular_file_no_reparse(const std::string& path, bool allow_shared_write,
                                             int* out_fd) {
    if (out_fd == nullptr) {
        return Win32OpenStatus::kOpenFailed;
    }
    *out_fd = -1;
    std::wstring wide_path;
    if (!utf8_to_wide(path, &wide_path)) {
        return Win32OpenStatus::kInvalidEncoding;
    }
    const DWORD share = allow_shared_write
                            ? (FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE)
                            : FILE_SHARE_READ;
    const HANDLE handle =
        CreateFileW(wide_path.c_str(), GENERIC_READ, share, nullptr, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const DWORD saved = GetLastError();
        if (saved == ERROR_FILE_NOT_FOUND || saved == ERROR_PATH_NOT_FOUND) {
            return Win32OpenStatus::kMissing;
        }
        return Win32OpenStatus::kOpenFailed;
    }
    FILE_ATTRIBUTE_TAG_INFO attributes = {};
    if (!GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &attributes,
                                      sizeof(attributes))) {
        CloseHandle(handle);
        return Win32OpenStatus::kInspectFailed;
    }
    if ((attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        CloseHandle(handle);
        return Win32OpenStatus::kReparsePoint;
    }
    const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(handle), _O_RDONLY | _O_BINARY);
    if (fd < 0) {
        CloseHandle(handle);
        return Win32OpenStatus::kOpenFailed;
    }
    *out_fd = fd;
    return Win32OpenStatus::kOk;
}
#endif

} // namespace workerlet::host
