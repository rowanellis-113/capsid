#ifndef WORKERLET_HOST_SAFE_FD_READ_H
#define WORKERLET_HOST_SAFE_FD_READ_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace workerlet::host {

struct FileStatIdentity {
    std::uint64_t dev = 0;
    std::uint64_t inode = 0;
    std::uint64_t size = 0;
    std::int64_t mtime_sec = 0;
    std::int64_t mtime_nsec = 0;
    std::int64_t ctime_sec = 0;
    std::int64_t ctime_nsec = 0;
#if !defined(_WIN32)
    std::uint32_t uid = 0;
    std::uint32_t mode = 0;
#endif
};

enum class ReadFdStatus {
    kOk,
    kStatFailed,
    kNotRegular,
    kTooLarge,
    kReadFailed,
    kChangedDuringRead,
};

// Queries fstat identity on an already-open descriptor. When is_regular is
// non-null, reports whether the descriptor refers to a regular file.
bool fstat_identity(int fd, FileStatIdentity* out, bool* is_regular = nullptr);

// Compares two fstat identities across dev/inode/size/mtime/ctime.
bool same_file_identity(const FileStatIdentity& a, const FileStatIdentity& b) noexcept;

// Reads an already-open regular file descriptor up to max_bytes while
// verifying before/after fstat identity (TOCTOU protection). Does not close fd.
ReadFdStatus read_regular_fd_bounded(int fd, std::size_t max_bytes, std::vector<std::uint8_t>* out,
                                     FileStatIdentity* identity_out = nullptr);

// Reads an already-open regular file descriptor using a caller-supplied initial
// fstat snapshot (`before`) so authorization checks (e.g. uid/mode) and
// post-read identity verification bind to the exact same fstat observation.
ReadFdStatus read_regular_fd_bounded_from_stat(int fd, const FileStatIdentity& before,
                                               std::size_t max_bytes,
                                               std::vector<std::uint8_t>* out,
                                               FileStatIdentity* identity_out = nullptr);

// Cross-platform full-buffer write to a POSIX fd or Windows CRT/socket fd.
bool write_all_fd(int fd, std::string_view data);

#if defined(_WIN32)
bool utf8_to_wide(std::string_view utf8, std::wstring* out);

enum class Win32OpenStatus {
    kOk,
    kInvalidEncoding,
    kMissing,
    kReparsePoint,
    kOpenFailed,
    kInspectFailed,
};

// Opens a regular file on Windows with FILE_FLAG_OPEN_REPARSE_POINT and rejects
// symlinks/junctions (O_NOFOLLOW equivalent).
Win32OpenStatus open_regular_file_no_reparse(const std::string& path, bool allow_shared_write,
                                             int* out_fd);
#endif

} // namespace workerlet::host

#endif
