#include "host/safe_fd_read.h"
#include "common/win32_compat.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

namespace fs = std::filesystem;
using workerlet::host::FileStatIdentity;
using workerlet::host::ReadFdStatus;

#if defined(_WIN32)
std::string path_to_utf8(const fs::path& p) {
    const auto u8 = p.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}
#endif

void require(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "test_host_safe_fd_read FAILED: %s\n", msg);
        std::abort();
    }
}

int open_ro(const fs::path& p) {
#if defined(_WIN32)
    return _wopen(p.c_str(), _O_RDONLY | _O_BINARY);
#else
    return ::open(p.c_str(), O_RDONLY | O_CLOEXEC);
#endif
}

int open_rw_create(const fs::path& p) {
#if defined(_WIN32)
    return _wopen(p.c_str(), _O_RDWR | _O_CREAT | _O_TRUNC | _O_BINARY, _S_IREAD | _S_IWRITE);
#else
    return ::open(p.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
#endif
}

void close_fd(int fd) {
    if (fd >= 0) {
#if defined(_WIN32)
        (void)_close(fd);
#else
        (void)::close(fd);
#endif
    }
}

fs::path make_temp_dir() {
    const fs::path base = fs::temp_directory_path();
    for (int i = 0; i < 64; ++i) {
        fs::path cand = base / ("workerlet-safe-fd-test-" + std::to_string(std::rand()) + "-" +
                                std::to_string(i));
        std::error_code ec;
        if (fs::create_directory(cand, ec)) {
            return cand;
        }
    }
    require(false, "failed to create temp dir");
    return {};
}

void write_bytes(const fs::path& p, const std::string& data) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    require(static_cast<bool>(out), "open file for writing");
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    out.flush();
    require(static_cast<bool>(out), "write file bytes");
}

void test_invalid_and_empty_and_bounds(const fs::path& dir) {
    std::vector<std::uint8_t> out;
    FileStatIdentity id;
    require(workerlet::host::read_regular_fd_bounded(-1, 64, &out, &id) ==
                ReadFdStatus::kStatFailed,
            "invalid fd returns kStatFailed");

    // Empty file succeeds with 0 bytes.
    const fs::path empty_path = dir / "empty.bin";
    write_bytes(empty_path, "");
    int fd = open_ro(empty_path);
    require(fd >= 0, "open empty file");
    require(workerlet::host::read_regular_fd_bounded(fd, 0, &out, &id) == ReadFdStatus::kOk,
            "empty file within 0-byte cap succeeds");
    require(out.empty() && id.size == 0, "empty file produces empty vector and size 0");
    close_fd(fd);

    // Exact max_bytes boundary passes; max_bytes - 1 fails with kTooLarge.
    const fs::path exact_path = dir / "exact.bin";
    const std::string payload = "0123456789abcdef";
    write_bytes(exact_path, payload);
    fd = open_ro(exact_path);
    require(fd >= 0, "open exact file");
    require(workerlet::host::read_regular_fd_bounded(fd, payload.size(), &out, &id) ==
                ReadFdStatus::kOk,
            "exact max_bytes succeeds");
    require(out.size() == payload.size() &&
                std::memcmp(out.data(), payload.data(), out.size()) == 0,
            "exact payload matches");
    close_fd(fd);

    fd = open_ro(exact_path);
    require(fd >= 0, "reopen exact file");
    require(workerlet::host::read_regular_fd_bounded(fd, payload.size() - 1, &out, &id) ==
                ReadFdStatus::kTooLarge,
            "payload exceeding max_bytes by 1 returns kTooLarge");
    close_fd(fd);
}

void test_from_stat_change_detection(const fs::path& dir) {
    // 1. Growth after initial fstat snapshot -> kChangedDuringRead.
    const fs::path grow_path = dir / "grow.bin";
    int fd = open_rw_create(grow_path);
    require(fd >= 0, "create grow file");
    require(workerlet::host::write_all_fd(fd, "hello"), "write initial bytes via write_all_fd");
    FileStatIdentity initial;
    bool is_regular = false;
    require(workerlet::host::fstat_identity(fd, &initial, &is_regular) && is_regular,
            "initial fstat succeeds");
    // Append additional bytes so post-read fstat differs from `initial`.
    require(workerlet::host::write_all_fd(fd, "-grown"), "append bytes after initial stat");
#if defined(_WIN32)
    require(_lseek(fd, 0, SEEK_SET) == 0, "rewind fd on Windows");
#else
    require(::lseek(fd, 0, SEEK_SET) == 0, "rewind fd on POSIX");
#endif
    std::vector<std::uint8_t> out;
    require(workerlet::host::read_regular_fd_bounded_from_stat(fd, initial, 64, &out) ==
                ReadFdStatus::kChangedDuringRead,
            "size growth between stat and read returns kChangedDuringRead");
    close_fd(fd);

    // 2. Truncation after initial fstat snapshot -> kChangedDuringRead.
    const fs::path trunc_path = dir / "trunc.bin";
    fd = open_rw_create(trunc_path);
    require(fd >= 0, "create trunc file");
    require(workerlet::host::write_all_fd(fd, "abcdefghij"), "write initial trunc bytes");
    require(workerlet::host::fstat_identity(fd, &initial, &is_regular) && is_regular,
            "initial trunc fstat");
#if defined(_WIN32)
    require(_chsize_s(fd, 3) == 0, "truncate file on Windows");
    require(_lseek(fd, 0, SEEK_SET) == 0, "rewind trunc fd on Windows");
#else
    require(::ftruncate(fd, 3) == 0, "truncate file on POSIX");
    require(::lseek(fd, 0, SEEK_SET) == 0, "rewind trunc fd on POSIX");
#endif
    require(workerlet::host::read_regular_fd_bounded_from_stat(fd, initial, 64, &out) ==
                ReadFdStatus::kChangedDuringRead,
            "truncation between stat and read returns kChangedDuringRead");
    close_fd(fd);

#if !defined(_WIN32)
    // 3. POSIX mode change (fchmod) after initial fstat snapshot -> kChangedDuringRead.
    const fs::path mode_path = dir / "mode.bin";
    write_bytes(mode_path, "stable-body");
    require(::chmod(mode_path.c_str(), 0600) == 0, "chmod 0600");
    fd = open_ro(mode_path);
    require(fd >= 0, "open mode file");
    require(workerlet::host::fstat_identity(fd, &initial, &is_regular) && is_regular,
            "initial mode fstat");
    require(::fchmod(fd, 0644) == 0, "fchmod 0644");
    require(workerlet::host::read_regular_fd_bounded_from_stat(fd, initial, 64, &out) ==
                ReadFdStatus::kChangedDuringRead,
            "POSIX fchmod between stat and read returns kChangedDuringRead");
    close_fd(fd);

    // 4. Non-regular descriptor (pipe) -> kNotRegular.
    int pipe_fds[2] = {-1, -1};
    require(::pipe(pipe_fds) == 0, "create pipe");
    require(workerlet::host::read_regular_fd_bounded(pipe_fds[0], 64, &out) ==
                ReadFdStatus::kNotRegular,
            "pipe read end returns kNotRegular");
    close_fd(pipe_fds[0]);
    close_fd(pipe_fds[1]);

    // 5. Trailing extra-byte probe I/O error (0-byte O_WRONLY regular fd skips main read loop and
    //    hits pread(fd, &extra, 1, 0) -> EBADF) must fail closed with kReadFailed, never kOk.
    const fs::path wronly_zero_path = dir / "wronly-zero.bin";
    int wronly_fd =
        ::open(wronly_zero_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    require(wronly_fd >= 0, "open 0-byte O_WRONLY file");
    require(workerlet::host::fstat_identity(wronly_fd, &initial, &is_regular) && is_regular &&
                initial.size == 0,
            "0-byte O_WRONLY file fstat succeeds");
    out.assign({0xAA});
    require(workerlet::host::read_regular_fd_bounded_from_stat(wronly_fd, initial, 64, &out) ==
                ReadFdStatus::kReadFailed,
            "trailing pread error must fail closed with kReadFailed");
    require(out.empty(), "kReadFailed clears output buffer");
    close_fd(wronly_fd);
#else
    // Windows-specific UTF-8 conversion and no-reparse open checks.
    std::wstring wide;
    require(workerlet::host::utf8_to_wide("hello-world.txt", &wide) && !wide.empty(),
            "valid UTF-8 converts to wide");
    require(!workerlet::host::utf8_to_wide(std::string_view("\xff\xfe", 2), &wide),
            "invalid UTF-8 rejected");

    int win_fd = -1;
    require(workerlet::host::open_regular_file_no_reparse(path_to_utf8(dir / "does-not-exist.bin"),
                                                          false, &win_fd) ==
                workerlet::host::Win32OpenStatus::kMissing,
            "missing file returns kMissing");
    const fs::path reg_path = dir / "win-reg.bin";
    write_bytes(reg_path, "win-ok");
    require(workerlet::host::open_regular_file_no_reparse(path_to_utf8(reg_path), false, &win_fd) ==
                    workerlet::host::Win32OpenStatus::kOk &&
                win_fd >= 0,
            "regular file opens via open_regular_file_no_reparse");
    require(workerlet::host::read_regular_fd_bounded(win_fd, 64, &out) == ReadFdStatus::kOk &&
                out.size() == 6,
            "read regular file opened via open_regular_file_no_reparse");
    close_fd(win_fd);

    // Non-ASCII UTF-8 path coverage (U+96EA) so English CI accounts also verify wide conversion.
    const fs::path unicode_dir = dir / fs::path(L"unicode-\u96ea");
    std::error_code unicode_ec;
    require(fs::create_directory(unicode_dir, unicode_ec) && !unicode_ec,
            "create non-ASCII subdirectory");
    const fs::path unicode_missing = unicode_dir / fs::path(L"missing-\u96ea.bin");
    require(workerlet::host::open_regular_file_no_reparse(path_to_utf8(unicode_missing), false,
                                                          &win_fd) ==
                workerlet::host::Win32OpenStatus::kMissing,
            "missing non-ASCII UTF-8 file returns kMissing");
    const fs::path unicode_reg = unicode_dir / fs::path(L"win-reg-\u96ea.bin");
    write_bytes(unicode_reg, "utf8-win-ok");
    require(
        workerlet::host::open_regular_file_no_reparse(path_to_utf8(unicode_reg), false, &win_fd) ==
                workerlet::host::Win32OpenStatus::kOk &&
            win_fd >= 0,
        "non-ASCII UTF-8 regular file opens via open_regular_file_no_reparse");
    require(workerlet::host::read_regular_fd_bounded(win_fd, 64, &out) == ReadFdStatus::kOk &&
                out.size() == 11 && std::memcmp(out.data(), "utf8-win-ok", 11) == 0,
            "read non-ASCII UTF-8 regular file opened via open_regular_file_no_reparse");
    close_fd(win_fd);
#endif
}

} // namespace

int main() {
    const fs::path dir = make_temp_dir();
    test_invalid_and_empty_and_bounds(dir);
    test_from_stat_change_detection(dir);
    std::error_code ec;
    fs::remove_all(dir, ec);
    std::printf("test_host_safe_fd_read: PASS\n");
    return 0;
}
