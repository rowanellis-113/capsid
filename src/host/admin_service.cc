// Long-lived M1D Admin service. See admin_service.h.

#include "host/admin_service.h"

#include "common/win32_compat.h"

#if defined(_WIN32)
#include <afunix.h>
#ifndef IO_REPARSE_TAG_AF_UNIX
#define IO_REPARSE_TAG_AF_UNIX 0x80000023L
#endif
#else
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <cerrno>
#include <condition_variable>
#include <cstring>

namespace workerlet::host {
namespace {

// Cross-platform stop pipe: BOTH ends get FD_CLOEXEC and O_NONBLOCK.
// Linux uses pipe2 for the atomic flags; other POSIX systems (macOS) use
// pipe + fcntl; Windows uses a loopback socket pair (WSAPoll cannot watch
// pipe handles), and any failure closes every fd created so far.
bool create_stop_pipe(int pipe_fds[2]) {
    pipe_fds[0] = -1;
    pipe_fds[1] = -1;
#if defined(_WIN32)
    if (workerlet::win32::create_socket_pair(pipe_fds)) {
        return true;
    }
    pipe_fds[0] = -1;
    pipe_fds[1] = -1;
    return false;
#elif defined(__linux__)
    if (pipe2(pipe_fds, O_CLOEXEC | O_NONBLOCK) == 0) {
        return true;
    }
    pipe_fds[0] = -1;
    pipe_fds[1] = -1;
    return false;
#else
    if (pipe(pipe_fds) != 0) {
        return false;
    }
    for (int index = 0; index < 2; ++index) {
        const int fd_flags = fcntl(pipe_fds[index], F_GETFD);
        const int file_flags = fcntl(pipe_fds[index], F_GETFL);
        if (fd_flags < 0 || file_flags < 0 ||
            fcntl(pipe_fds[index], F_SETFD, fd_flags | FD_CLOEXEC) != 0 ||
            fcntl(pipe_fds[index], F_SETFL, file_flags | O_NONBLOCK) != 0) {
            if (pipe_fds[0] >= 0) {
                close(pipe_fds[0]);
            }
            if (pipe_fds[1] >= 0) {
                close(pipe_fds[1]);
            }
            pipe_fds[0] = -1;
            pipe_fds[1] = -1;
            return false;
        }
    }
    return true;
#endif
}

#if defined(_WIN32)
bool utf8_to_wide_socket_path(const std::string& utf8, std::wstring* out) {
    if (utf8.empty()) {
        return false;
    }
    const int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
                                           static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return false;
    }
    out->assign(static_cast<std::size_t>(needed), L'\0');
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
                               static_cast<int>(utf8.size()), out->data(), needed) == needed;
}

bool query_win32_af_unix_identity(const std::string& utf8_path, std::uint32_t* volume_serial,
                                  std::uint64_t* file_index) {
    std::wstring wide_path;
    if (!utf8_to_wide_socket_path(utf8_path, &wide_path)) {
        return false;
    }
    const HANDLE handle =
        CreateFileW(wide_path.c_str(), FILE_READ_ATTRIBUTES,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                    FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return false;
    }
    BY_HANDLE_FILE_INFORMATION info = {};
    FILE_ATTRIBUTE_TAG_INFO tag_info = {};
    const bool ok = GetFileInformationByHandle(handle, &info) != 0 &&
                    GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &tag_info,
                                                 sizeof(tag_info)) != 0 &&
                    (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 &&
                    tag_info.ReparseTag == IO_REPARSE_TAG_AF_UNIX;
    CloseHandle(handle);
    if (!ok) {
        return false;
    }
    *volume_serial = static_cast<std::uint32_t>(info.dwVolumeSerialNumber);
    *file_index = (static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) |
                  static_cast<std::uint64_t>(info.nFileIndexLow);
    return true;
}
#endif

} // namespace

AdminService::AdminService(AdminServiceOptions options, AdminBackend* backend)
    : options_(std::move(options)), backend_(backend) {}

AdminService::~AdminService() {
    request_stop();
    std::string ignored;
    (void)wait(&ignored);
}

bool AdminService::start(std::string* error) {
    if (start_gate_.exchange(true)) {
        if (error != nullptr) {
            *error = "admin service already started";
        }
        return false;
    }
    struct StartCompletion {
        AdminService* service;
        ~StartCompletion() { service->finish_start(); }
    } completion{this};
    if (stopping_.load()) {
        if (error != nullptr) {
            *error = "admin service stop was requested before start";
        }
        return false;
    }
    // Bind and listen BEFORE start returns (the caller must be able to
    // connect immediately).
    if (!open_admin_listener(options_.socket, &listener_, error)) {
        return false;
    }
    // Record the exact socket file identity this service created; cleanup
    // removes ONLY that socket (a replaced pathname is left untouched).
#if defined(_WIN32)
    has_socket_identity_ = query_win32_af_unix_identity(
        options_.socket.path, &socket_volume_serial_, &socket_file_index_);
#else
    struct stat st = {};
    if (lstat(options_.socket.path.c_str(), &st) == 0) {
        socket_dev_ = st.st_dev;
        socket_ino_ = st.st_ino;
    }
#endif
    int created_stop_pipe[2] = {-1, -1};
    if (!create_stop_pipe(created_stop_pipe)) {
        close(listener_);
        listener_ = -1;
        if (error != nullptr) {
            *error = "cannot create admin stop pipe";
        }
        return false;
    }
    // A concurrent stop can race the pipe creation. Publish the wake after
    // the pipe exists so the accept loop cannot sleep forever on a stop that
    // arrived during startup.
    {
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        stop_pipe_[0] = created_stop_pipe[0];
        stop_pipe_[1] = created_stop_pipe[1];
        if (stopping_.load() && !stop_written_.exchange(true)) {
            const ssize_t wake_bytes = workerlet::win32::write_any_fd(stop_pipe_[1], "x", 1);
            (void)wake_bytes;
        }
    }
    if (stopping_.load(std::memory_order_acquire)) {
        close(listener_);
        listener_ = -1;
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        close(stop_pipe_[0]);
        close(stop_pipe_[1]);
        stop_pipe_[0] = -1;
        stop_pipe_[1] = -1;
        if (error != nullptr) {
            *error = "admin service stop was requested during start";
        }
        return false;
    }
    try {
        thread_ = std::thread(&AdminService::accept_loop, this);
    } catch (...) {
        close(listener_);
        listener_ = -1;
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        close(stop_pipe_[0]);
        close(stop_pipe_[1]);
        stop_pipe_[0] = -1;
        stop_pipe_[1] = -1;
        if (error != nullptr) {
            *error = "cannot start admin service thread";
        }
        return false;
    }
    if (stopping_.load(std::memory_order_acquire)) {
        {
            std::lock_guard<std::mutex> lock(lifecycle_mutex_);
            if (stop_pipe_[1] >= 0 && !stop_written_.exchange(true)) {
                const ssize_t wake_bytes = workerlet::win32::write_any_fd(stop_pipe_[1], "x", 1);
                (void)wake_bytes;
            }
        }
        thread_.join();
        close(listener_);
        listener_ = -1;
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        close(stop_pipe_[0]);
        close(stop_pipe_[1]);
        stop_pipe_[0] = -1;
        stop_pipe_[1] = -1;
        if (error != nullptr) {
            *error = "admin service stop was requested during start";
        }
        return false;
    }
    if (error != nullptr) {
        error->clear();
    }
    return true;
}

void AdminService::request_stop() {
    stopping_.store(true);
    // Wake the idle accept loop exactly once: the nonblocking pipe and the
    // one-shot gate make repeated stops idempotent and never blocking.
    {
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        if (stop_pipe_[1] >= 0 && !stop_written_.exchange(true)) {
            // GCC's warn_unused_result ignores the (void) cast; assign and
            // ignore explicitly. The wake byte is best-effort by design.
            const ssize_t wake_bytes = workerlet::win32::write_any_fd(stop_pipe_[1], "x", 1);
            (void)wake_bytes;
        }
    }
    // Wake an accepted connection mid-header: shutdown makes its read
    // return promptly instead of waiting out the HTTP deadline. The fd
    // lifecycle is mutex-protected, so this can never hit a descriptor
    // number that was closed and reused by the system.
    std::lock_guard<std::mutex> lock(active_mutex_);
    if (active_fd_ >= 0) {
#if defined(_WIN32)
        (void)workerlet::win32::shutdown_fd(active_fd_);
#else
        (void)shutdown(active_fd_, SHUT_RDWR);
#endif
    }
}

void AdminService::accept_loop() {
    for (;;) {
        workerlet_pollfd descriptors[2];
        descriptors[0].fd = listener_;
        descriptors[0].events = POLLIN;
        descriptors[0].revents = 0;
        descriptors[1].fd = stop_pipe_[0];
        descriptors[1].events = POLLIN;
        descriptors[1].revents = 0;
        int result = workerlet::win32::workerlet_poll(descriptors, 2, -1);
        if (result < 0 && errno == EINTR) {
            continue;
        }
        if (stopping_.load()) {
            break;
        }
        if (result < 0) {
            continue;
        }
        if ((descriptors[1].revents & POLLIN) != 0) {
            // Stop requested; drain and exit.
            break;
        }
        if ((descriptors[0].revents & POLLIN) == 0) {
            continue;
        }
        const int fd = accept_admin_connection(listener_);
        if (fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (stopping_.load()) {
                break;
            }
            continue;
        }
        {
            std::lock_guard<std::mutex> lock(active_mutex_);
            active_fd_ = fd;
        }
        std::string ignored;
        (void)serve_accepted_admin_http_connection(fd, options_.http, backend_, &ignored);
        {
            // Clear the active fd under the same lock request_stop uses,
            // THEN close: a concurrent stop either sees the live fd (and
            // shuts it down before this clear) or the cleared slot.
            std::lock_guard<std::mutex> lock(active_mutex_);
            active_fd_ = -1;
            close(fd);
        }
        if (stopping_.load()) {
            break;
        }
    }
}

bool AdminService::wait(std::string* error) {
    {
        std::unique_lock<std::mutex> lock(lifecycle_mutex_);
        if (!start_gate_.load(std::memory_order_acquire)) {
            if (error != nullptr) {
                *error = "admin service was not started";
            }
            return false;
        }
        lifecycle_cv_.wait(lock, [this] { return start_finished_; });
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    // Remove ONLY the socket file this service created: a pathname that
    // was unlinked and replaced meanwhile is left untouched. On Windows,
    // close the listener socket first so the AF_UNIX file entry is no longer
    // held open before verifying its reparse tag + file ID and deleting it.
#if defined(_WIN32)
    if (listener_ >= 0) {
        close(listener_);
        listener_ = -1;
    }
    if (has_socket_identity_) {
        std::uint32_t current_volume = 0;
        std::uint64_t current_index = 0;
        if (query_win32_af_unix_identity(options_.socket.path, &current_volume, &current_index) &&
            current_volume == socket_volume_serial_ && current_index == socket_file_index_) {
            std::wstring wide_path;
            if (utf8_to_wide_socket_path(options_.socket.path, &wide_path)) {
                (void)DeleteFileW(wide_path.c_str());
            }
        }
    }
#else
    if (socket_dev_ != 0 && socket_ino_ != 0) {
        struct stat st = {};
        if (lstat(options_.socket.path.c_str(), &st) == 0 && st.st_dev == socket_dev_ &&
            st.st_ino == socket_ino_) {
            (void)unlink(options_.socket.path.c_str());
        }
    }
    if (listener_ >= 0) {
        close(listener_);
        listener_ = -1;
    }
#endif
    {
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        if (stop_pipe_[0] >= 0) {
            close(stop_pipe_[0]);
            close(stop_pipe_[1]);
            stop_pipe_[0] = -1;
            stop_pipe_[1] = -1;
        }
    }
    if (error != nullptr) {
        error->clear();
    }
    return true;
}

} // namespace workerlet::host
