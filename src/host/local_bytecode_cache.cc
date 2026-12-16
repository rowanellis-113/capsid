#include "host/local_bytecode_cache.h"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <thread>
#include <utility>

#include "win32_compat.h"
#if defined(_WIN32)
#include <windows.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#if defined(__linux__)
#include <sys/mman.h>
#include <sys/syscall.h>
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif
#ifndef MFD_ALLOW_SEALING
#define MFD_ALLOW_SEALING 0x0002U
#endif
#ifndef F_ADD_SEALS
#define F_ADD_SEALS 1033
#endif
#ifndef F_SEAL_SEAL
#define F_SEAL_SEAL 0x0001
#endif
#ifndef F_SEAL_SHRINK
#define F_SEAL_SHRINK 0x0002
#endif
#ifndef F_SEAL_GROW
#define F_SEAL_GROW 0x0004
#endif
#ifndef F_SEAL_WRITE
#define F_SEAL_WRITE 0x0008
#endif
#endif

namespace capsid::host {

namespace {

constexpr char kSidecarMagic[8] = {'C', 'P', 'B', 'C', 'A', 'C', '0', '2'};
constexpr std::size_t kCompatibilityIdLen = 71U;
constexpr std::size_t kSidecarAuthPrefixBytes = 152U;
constexpr std::size_t kSidecarHmacBytes = 32U;
constexpr std::size_t kSidecarFixedHeaderBytes = kSidecarAuthPrefixBytes + kSidecarHmacBytes;
constexpr std::size_t kMaxSourceNameBytes = 4096U;
constexpr std::size_t kMaxStderrDiagBytes = 4096U;

bool sha256_raw(std::span<const std::uint8_t> data, std::array<std::uint8_t, 32>* out) {
    unsigned int len = 0;
    return EVP_Digest(data.data(), data.size(), out->data(), &len, EVP_sha256(), nullptr) == 1 &&
           len == 32U;
}

bool hmac_sha256_sidecar(std::span<const std::uint8_t> key,
                         std::span<const std::uint8_t> header_prefix,
                         std::span<const std::uint8_t> body, std::array<std::uint8_t, 32>* out) {
    if (key.size() != kLocalBytecodeCacheHmacKeyBytes || out == nullptr) {
        return false;
    }
    EVP_PKEY* pkey = EVP_PKEY_new_raw_private_key(EVP_PKEY_HMAC, nullptr, key.data(), key.size());
    if (pkey == nullptr) {
        return false;
    }
    EVP_MD_CTX* md_ctx = EVP_MD_CTX_new();
    if (md_ctx == nullptr) {
        EVP_PKEY_free(pkey);
        return false;
    }
    std::size_t mac_len = out->size();
    const bool ok = EVP_DigestSignInit(md_ctx, nullptr, EVP_sha256(), nullptr, pkey) == 1 &&
                    EVP_DigestSignUpdate(md_ctx, header_prefix.data(), header_prefix.size()) == 1 &&
                    EVP_DigestSignUpdate(md_ctx, body.data(), body.size()) == 1 &&
                    EVP_DigestSignFinal(md_ctx, out->data(), &mac_len) == 1 &&
                    mac_len == kSidecarHmacBytes;
    EVP_MD_CTX_free(md_ctx);
    EVP_PKEY_free(pkey);
    return ok;
}

bool hex_to_sha256_raw(std::string_view hex, std::array<std::uint8_t, 32>* out) {
    if (hex.size() != 64U) {
        return false;
    }
    const auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') {
            return c - '0';
        }
        if (c >= 'a' && c <= 'f') {
            return 10 + (c - 'a');
        }
        return -1;
    };
    for (std::size_t i = 0; i < 32U; ++i) {
        const int hi = nibble(hex[i * 2U]);
        const int lo = nibble(hex[i * 2U + 1U]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        (*out)[i] = static_cast<std::uint8_t>((hi << 4) | lo);
    }
    return true;
}

void write_u32_le(std::uint8_t* dst, std::uint32_t value) {
    dst[0] = static_cast<std::uint8_t>(value & 0xffU);
    dst[1] = static_cast<std::uint8_t>((value >> 8) & 0xffU);
    dst[2] = static_cast<std::uint8_t>((value >> 16) & 0xffU);
    dst[3] = static_cast<std::uint8_t>((value >> 24) & 0xffU);
}

std::uint32_t read_u32_le(const std::uint8_t* src) {
    return static_cast<std::uint32_t>(src[0]) | (static_cast<std::uint32_t>(src[1]) << 8) |
           (static_cast<std::uint32_t>(src[2]) << 16) | (static_cast<std::uint32_t>(src[3]) << 24);
}

#if !defined(_WIN32)
bool write_all_fd(int fd, const std::uint8_t* data, std::size_t size) {
    std::size_t off = 0;
    while (off < size) {
        const ssize_t n = write(fd, data + off, size - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }
        off += static_cast<std::size_t>(n);
    }
    return true;
}

bool create_pipe_cloexec(int fds[2]) {
#if defined(__linux__)
    return pipe2(fds, O_CLOEXEC) == 0;
#else
    if (pipe(fds) != 0) {
        return false;
    }
    if (fcntl(fds[0], F_SETFD, FD_CLOEXEC) != 0 || fcntl(fds[1], F_SETFD, FD_CLOEXEC) != 0) {
        close(fds[0]);
        close(fds[1]);
        return false;
    }
    return true;
#endif
}

bool set_nonblocking(int fd) {
    const int flags = fcntl(fd, F_GETFL);
    if (flags < 0) {
        return false;
    }
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

bool create_unlinked_ro_temp_file(std::span<const std::uint8_t> source,
                                  ImmutableRoSourceHandle* out, std::string* error) {
    const char* tmpdir = std::getenv("TMPDIR");
    std::string tmpl = (tmpdir != nullptr && tmpdir[0] != '\0') ? std::string(tmpdir) : "/tmp";
    if (!tmpl.empty() && tmpl.back() != '/') {
        tmpl.push_back('/');
    }
    tmpl += "capsid-src-XXXXXX";
    std::vector<char> path_buf(tmpl.begin(), tmpl.end());
    path_buf.push_back('\0');
    const int rw_fd = mkstemp(path_buf.data());
    if (rw_fd < 0) {
        if (error != nullptr) {
            *error = std::string("mkstemp failed: ") + std::strerror(errno);
        }
        return false;
    }
    (void)fcntl(rw_fd, F_SETFD, FD_CLOEXEC);
    if (!write_all_fd(rw_fd, source.data(), source.size())) {
        const int saved = errno;
        unlink(path_buf.data());
        close(rw_fd);
        if (error != nullptr) {
            *error = std::string("write temp source failed: ") + std::strerror(saved);
        }
        return false;
    }
    // P1-1: open O_RDONLY BEFORE unlink() and verify (st_dev, st_ino, st_size)
    // match the written descriptor so macOS/POSIX pass O_ACCMODE == O_RDONLY.
    const int ro_fd = open(path_buf.data(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    const int open_errno = errno;
    unlink(path_buf.data());
    if (ro_fd < 0) {
        close(rw_fd);
        if (error != nullptr) {
            *error = std::string("open O_RDONLY temp source failed: ") + std::strerror(open_errno);
        }
        return false;
    }
    struct stat st_rw = {};
    struct stat st_ro = {};
    const bool ok = fstat(rw_fd, &st_rw) == 0 && fstat(ro_fd, &st_ro) == 0 &&
                    S_ISREG(st_ro.st_mode) && st_rw.st_dev == st_ro.st_dev &&
                    st_rw.st_ino == st_ro.st_ino &&
                    static_cast<std::uint64_t>(st_ro.st_size) == source.size();
    close(rw_fd);
    if (!ok) {
        close(ro_fd);
        if (error != nullptr) {
            *error = "temp source inode verification failed";
        }
        return false;
    }
    *out = ImmutableRoSourceHandle::adopt(static_cast<std::int64_t>(ro_fd),
                                          static_cast<std::uint64_t>(source.size()));
    return true;
}
#endif

#if !defined(_WIN32)
// Thread-local SIGPIPE guard for POSIX pipe writes: blocks SIGPIPE on the
// calling thread only (zero process-wide sigaction mutation) and drains any
// thread-directed pending SIGPIPE before restoring the caller's signal mask.
class ScopedThreadSigpipeGuard {
  public:
    ScopedThreadSigpipeGuard() {
        sigemptyset(&pipe_set_);
        sigaddset(&pipe_set_, SIGPIPE);
        if (pthread_sigmask(SIG_BLOCK, &pipe_set_, &old_set_) == 0) {
            active_ = true;
            was_blocked_ = (sigismember(&old_set_, SIGPIPE) == 1);
        }
    }
    ~ScopedThreadSigpipeGuard() {
        if (!active_) {
            return;
        }
        if (!was_blocked_) {
#if defined(__linux__)
            struct timespec ts{};
            while (sigtimedwait(&pipe_set_, nullptr, &ts) < 0 && errno == EINTR) {
            }
#else
            sigset_t pending;
            sigemptyset(&pending);
            if (sigpending(&pending) == 0 && sigismember(&pending, SIGPIPE) == 1) {
                int sig = 0;
                while (sigwait(&pipe_set_, &sig) == EINTR) {
                }
            }
#endif
        }
        (void)pthread_sigmask(SIG_SETMASK, &old_set_, nullptr);
    }
    ScopedThreadSigpipeGuard(const ScopedThreadSigpipeGuard&) = delete;
    ScopedThreadSigpipeGuard& operator=(const ScopedThreadSigpipeGuard&) = delete;

  private:
    sigset_t pipe_set_{};
    sigset_t old_set_{};
    bool active_ = false;
    bool was_blocked_ = false;
};
#endif

} // namespace

ImmutableRoSourceHandle::~ImmutableRoSourceHandle() { reset(); }

ImmutableRoSourceHandle::ImmutableRoSourceHandle(ImmutableRoSourceHandle&& other) noexcept
    : handle_(other.handle_), size_(other.size_) {
    other.handle_ = -1;
    other.size_ = 0;
}

ImmutableRoSourceHandle&
ImmutableRoSourceHandle::operator=(ImmutableRoSourceHandle&& other) noexcept {
    if (this != &other) {
        reset();
        handle_ = other.handle_;
        size_ = other.size_;
        other.handle_ = -1;
        other.size_ = 0;
    }
    return *this;
}

void ImmutableRoSourceHandle::reset() {
    if (handle_ >= 0) {
#if defined(_WIN32)
        CloseHandle(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(handle_)));
#else
        close(static_cast<int>(handle_));
#endif
        handle_ = -1;
    }
    size_ = 0;
}

ImmutableRoSourceHandle ImmutableRoSourceHandle::adopt(std::int64_t handle,
                                                       std::uint64_t size) noexcept {
    ImmutableRoSourceHandle wrapped;
    wrapped.handle_ = handle;
    wrapped.size_ = size;
    return wrapped;
}

bool create_immutable_ro_source_handle(std::span<const std::uint8_t> source,
                                       ImmutableRoSourceHandle* out, std::string* error) {
    if (out == nullptr || source.empty() || source.size() > kMaxLocalBytecodeCacheBytes) {
        if (error != nullptr) {
            *error = "invalid source size for immutable ro source handle";
        }
        return false;
    }
    out->reset();
#if defined(_WIN32)
    const DWORD size_hi =
        static_cast<DWORD>((static_cast<std::uint64_t>(source.size()) >> 32) & 0xffffffffULL);
    const DWORD size_lo = static_cast<DWORD>(source.size() & 0xffffffffULL);
    HANDLE rw_map = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, size_hi,
                                       size_lo, nullptr);
    if (rw_map == NULL) {
        if (error != nullptr) {
            *error = "CreateFileMappingA failed";
        }
        return false;
    }
    void* view = MapViewOfFile(rw_map, FILE_MAP_WRITE, 0, 0, source.size());
    if (view == nullptr) {
        CloseHandle(rw_map);
        if (error != nullptr) {
            *error = "MapViewOfFile(FILE_MAP_WRITE) failed";
        }
        return false;
    }
    std::memcpy(view, source.data(), source.size());
    UnmapViewOfFile(view);
    HANDLE ro_map = NULL;
    const BOOL dup_ok = DuplicateHandle(GetCurrentProcess(), rw_map, GetCurrentProcess(), &ro_map,
                                        FILE_MAP_READ, FALSE, 0);
    CloseHandle(rw_map);
    if (!dup_ok || ro_map == NULL) {
        if (error != nullptr) {
            *error = "DuplicateHandle(FILE_MAP_READ) failed";
        }
        return false;
    }
    *out = ImmutableRoSourceHandle::adopt(
        static_cast<std::int64_t>(reinterpret_cast<uintptr_t>(ro_map)),
        static_cast<std::uint64_t>(source.size()));
    return true;
#elif defined(__linux__)
#if defined(SYS_memfd_create)
    const int rw_fd = static_cast<int>(
        syscall(SYS_memfd_create, "capsid-source", MFD_CLOEXEC | MFD_ALLOW_SEALING));
    if (rw_fd >= 0) {
        if (write_all_fd(rw_fd, source.data(), source.size()) && lseek(rw_fd, 0, SEEK_SET) == 0 &&
            fcntl(rw_fd, F_ADD_SEALS, F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE) ==
                0) {
            char proc_path[64];
            std::snprintf(proc_path, sizeof(proc_path), "/proc/self/fd/%d", rw_fd);
            const int ro_fd = open(proc_path, O_RDONLY | O_CLOEXEC);
            if (ro_fd >= 0) {
                struct stat st = {};
                if (fstat(ro_fd, &st) == 0 && S_ISREG(st.st_mode) &&
                    static_cast<std::uint64_t>(st.st_size) == source.size()) {
                    close(rw_fd);
                    *out =
                        ImmutableRoSourceHandle::adopt(static_cast<std::int64_t>(ro_fd),
                                                       static_cast<std::uint64_t>(source.size()));
                    return true;
                }
                close(ro_fd);
            }
        }
        close(rw_fd);
    }
#endif
    return create_unlinked_ro_temp_file(source, out, error);
#else
    return create_unlinked_ro_temp_file(source, out, error);
#endif
}

bool generate_local_bytecode_cache_hmac_key(std::array<std::uint8_t, 32>* out_key,
                                            std::string* error) {
    if (out_key == nullptr) {
        if (error != nullptr) {
            *error = "null output key pointer for CPBCAC02 HMAC key";
        }
        return false;
    }
    if (RAND_bytes(out_key->data(), static_cast<int>(out_key->size())) != 1) {
        OPENSSL_cleanse(out_key->data(), out_key->size());
        if (error != nullptr) {
            *error = "CSPRNG failure generating CPBCAC02 HMAC key";
        }
        return false;
    }
    return true;
}

std::span<const std::uint8_t> process_local_bytecode_cache_hmac_key() {
    struct ProcessKeyHolder {
        std::array<std::uint8_t, 32> key{};
        bool ready = false;
        ~ProcessKeyHolder() { OPENSSL_cleanse(key.data(), key.size()); }
    };
    static ProcessKeyHolder holder;
    static std::once_flag init_once;
    std::call_once(init_once, [] {
        std::string err;
        holder.ready = generate_local_bytecode_cache_hmac_key(&holder.key, &err);
    });
    if (!holder.ready) {
        return {};
    }
    return std::span<const std::uint8_t>(holder.key.data(), holder.key.size());
}

bool encode_local_bytecode_cache_sidecar(std::string_view compatibility_id,
                                         std::string_view source_name,
                                         std::span<const std::uint8_t> source,
                                         std::span<const std::uint8_t> bytecode_payload,
                                         std::span<const std::uint8_t> hmac_key,
                                         std::vector<std::uint8_t>* out_sidecar,
                                         std::string* error) {
    if (out_sidecar == nullptr || compatibility_id.size() != kCompatibilityIdLen ||
        source_name.empty() || source_name.size() > kMaxSourceNameBytes || source.empty() ||
        source.size() > kMaxLocalBytecodeCacheBytes || bytecode_payload.empty() ||
        bytecode_payload.size() > kMaxLocalBytecodeCacheBytes ||
        hmac_key.size() != kLocalBytecodeCacheHmacKeyBytes) {
        if (error != nullptr) {
            *error = "invalid arguments for CPBCAC02 sidecar encode";
        }
        return false;
    }
    std::array<std::uint8_t, 32> source_digest{};
    std::array<std::uint8_t, 32> bytecode_digest{};
    if (!sha256_raw(source, &source_digest) || !sha256_raw(bytecode_payload, &bytecode_digest)) {
        if (error != nullptr) {
            *error = "SHA-256 computation failed for CPBCAC02 sidecar";
        }
        return false;
    }
    const std::size_t total =
        kSidecarFixedHeaderBytes + source_name.size() + bytecode_payload.size();
    out_sidecar->assign(total, 0);
    std::uint8_t* p = out_sidecar->data();
    std::memcpy(p, kSidecarMagic, 8U);
    std::memcpy(p + 8U, compatibility_id.data(), kCompatibilityIdLen);
    p[8U + kCompatibilityIdLen] = 0;
    std::memcpy(p + 80U, source_digest.data(), 32U);
    std::memcpy(p + 112U, bytecode_digest.data(), 32U);
    write_u32_le(p + 144U, static_cast<std::uint32_t>(source_name.size()));
    write_u32_le(p + 148U, static_cast<std::uint32_t>(bytecode_payload.size()));
    std::memcpy(p + kSidecarFixedHeaderBytes, source_name.data(), source_name.size());
    std::memcpy(p + kSidecarFixedHeaderBytes + source_name.size(), bytecode_payload.data(),
                bytecode_payload.size());
    std::array<std::uint8_t, 32> mac{};
    const std::span<const std::uint8_t> header_prefix(p, kSidecarAuthPrefixBytes);
    const std::span<const std::uint8_t> body(p + kSidecarFixedHeaderBytes,
                                             source_name.size() + bytecode_payload.size());
    if (!hmac_sha256_sidecar(hmac_key, header_prefix, body, &mac)) {
        out_sidecar->clear();
        if (error != nullptr) {
            *error = "HMAC-SHA256 computation failed for CPBCAC02 sidecar";
        }
        return false;
    }
    std::memcpy(p + kSidecarAuthPrefixBytes, mac.data(), kSidecarHmacBytes);
    return true;
}

bool decode_and_verify_local_bytecode_cache_sidecar(std::span<const std::uint8_t> sidecar,
                                                    std::string_view expected_compatibility_id,
                                                    std::string_view expected_source_sha256_hex,
                                                    std::string_view expected_source_name,
                                                    std::span<const std::uint8_t> hmac_key,
                                                    std::vector<std::uint8_t>* out_payload,
                                                    std::string* error) {
    if (out_payload == nullptr || expected_compatibility_id.size() != kCompatibilityIdLen ||
        expected_source_name.empty() || expected_source_name.size() > kMaxSourceNameBytes ||
        hmac_key.size() != kLocalBytecodeCacheHmacKeyBytes) {
        if (error != nullptr) {
            *error = "invalid expected parameters for CPBCAC02 verify";
        }
        return false;
    }
    std::array<std::uint8_t, 32> expected_source_raw{};
    if (!hex_to_sha256_raw(expected_source_sha256_hex, &expected_source_raw)) {
        if (error != nullptr) {
            *error = "malformed expected source SHA-256 hex";
        }
        return false;
    }
    if (sidecar.size() < kSidecarFixedHeaderBytes) {
        if (error != nullptr) {
            *error = "CPBCAC02 sidecar truncated";
        }
        return false;
    }
    const std::uint8_t* p = sidecar.data();
    if (std::memcmp(p, kSidecarMagic, 8U) != 0) {
        if (error != nullptr) {
            *error = "CPBCAC02 magic mismatch";
        }
        return false;
    }
    // Authenticate-then-trust: verify HMAC-SHA256 over the fixed header prefix
    // and full body in constant time before trusting length or payload fields.
    std::array<std::uint8_t, 32> expected_mac{};
    const std::span<const std::uint8_t> header_prefix(p, kSidecarAuthPrefixBytes);
    const std::span<const std::uint8_t> body(p + kSidecarFixedHeaderBytes,
                                             sidecar.size() - kSidecarFixedHeaderBytes);
    if (!hmac_sha256_sidecar(hmac_key, header_prefix, body, &expected_mac) ||
        CRYPTO_memcmp(p + kSidecarAuthPrefixBytes, expected_mac.data(), kSidecarHmacBytes) != 0) {
        if (error != nullptr) {
            *error = "CPBCAC02 HMAC authentication failed";
        }
        return false;
    }
    if (p[8U + kCompatibilityIdLen] != 0 ||
        std::memcmp(p + 8U, expected_compatibility_id.data(), kCompatibilityIdLen) != 0) {
        if (error != nullptr) {
            *error = "CPBCAC02 compatibility ID mismatch";
        }
        return false;
    }
    if (std::memcmp(p + 80U, expected_source_raw.data(), 32U) != 0) {
        if (error != nullptr) {
            *error = "CPBCAC02 source digest mismatch";
        }
        return false;
    }
    const std::uint32_t name_len = read_u32_le(p + 144U);
    const std::uint32_t payload_len = read_u32_le(p + 148U);
    if (name_len == 0 || name_len > kMaxSourceNameBytes || payload_len == 0 ||
        payload_len > kMaxLocalBytecodeCacheBytes ||
        sidecar.size() != kSidecarFixedHeaderBytes + name_len + payload_len) {
        if (error != nullptr) {
            *error = "CPBCAC02 length fields invalid";
        }
        return false;
    }
    const std::string_view stored_name(reinterpret_cast<const char*>(p + kSidecarFixedHeaderBytes),
                                       name_len);
    if (stored_name != expected_source_name) {
        if (error != nullptr) {
            *error = "CPBCAC02 source name mismatch";
        }
        return false;
    }
    const std::span<const std::uint8_t> payload_span(p + kSidecarFixedHeaderBytes + name_len,
                                                     payload_len);
    std::array<std::uint8_t, 32> actual_bc_digest{};
    if (!sha256_raw(payload_span, &actual_bc_digest) ||
        CRYPTO_memcmp(p + 112U, actual_bc_digest.data(), 32U) != 0) {
        if (error != nullptr) {
            *error = "CPBCAC02 bytecode digest mismatch";
        }
        return false;
    }
    out_payload->assign(payload_span.begin(), payload_span.end());
    return true;
}

bool compile_local_bytecode_cache(const std::string& worker_path, const std::string& source_name,
                                  std::span<const std::uint8_t> source, bool strict_sandbox,
                                  std::uint32_t timeout_ms, std::vector<std::uint8_t>* out_bytecode,
                                  std::string* error, const std::atomic<bool>* stop_requested) {
    if (out_bytecode == nullptr || worker_path.empty() || source_name.empty() ||
        source_name.size() > kMaxSourceNameBytes || source.empty() ||
        source.size() > kMaxLocalBytecodeCacheBytes) {
        if (error != nullptr) {
            *error = "invalid arguments for compile_local_bytecode_cache";
        }
        return false;
    }
    if (stop_requested != nullptr && stop_requested->load(std::memory_order_acquire)) {
        if (error != nullptr) {
            *error = "compile-module cancelled by shutdown";
        }
        return false;
    }
    out_bytecode->clear();
    const std::uint32_t effective_timeout_ms =
        timeout_ms > 0 ? timeout_ms : kDefaultLocalCompileTimeoutMs;

#if defined(_WIN32)
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE stdin_read = NULL, stdin_write = NULL;
    HANDLE stdout_read = NULL, stdout_write = NULL;
    HANDLE stderr_read = NULL, stderr_write = NULL;
    const auto cleanup_pipes = [&]() {
        if (stdin_read)
            CloseHandle(stdin_read);
        if (stdin_write)
            CloseHandle(stdin_write);
        if (stdout_read)
            CloseHandle(stdout_read);
        if (stdout_write)
            CloseHandle(stdout_write);
        if (stderr_read)
            CloseHandle(stderr_read);
        if (stderr_write)
            CloseHandle(stderr_write);
    };
    if (!CreatePipe(&stdin_read, &stdin_write, &sa, 0) ||
        !CreatePipe(&stdout_read, &stdout_write, &sa, 0) ||
        !CreatePipe(&stderr_read, &stderr_write, &sa, 0) ||
        !SetHandleInformation(stdin_write, HANDLE_FLAG_INHERIT, 0) ||
        !SetHandleInformation(stdout_read, HANDLE_FLAG_INHERIT, 0) ||
        !SetHandleInformation(stderr_read, HANDLE_FLAG_INHERIT, 0)) {
        cleanup_pipes();
        if (error != nullptr) {
            *error = "CreatePipe failed for compile-module subprocess";
        }
        return false;
    }

    // Standard Windows UCRT / CommandLineToArgvW argument escaping:
    // consecutive backslashes before '"' become 2*N + 1 backslashes + '"',
    // and trailing backslashes before the closing '"' become 2*N backslashes.
    const auto append_quoted = [](std::string* dst, const std::string& arg) {
        dst->push_back('"');
        std::size_t backslashes = 0;
        for (const char c : arg) {
            if (c == '\\') {
                ++backslashes;
                continue;
            }
            if (c == '"') {
                dst->append(backslashes * 2U + 1U, '\\');
                dst->push_back('"');
                backslashes = 0;
            } else {
                if (backslashes > 0) {
                    dst->append(backslashes, '\\');
                    backslashes = 0;
                }
                dst->push_back(c);
            }
        }
        if (backslashes > 0) {
            dst->append(backslashes * 2U, '\\');
        }
        dst->push_back('"');
    };
    std::string cmd;
    append_quoted(&cmd, worker_path);
    cmd += " --compile-module --source-name ";
    append_quoted(&cmd, source_name);
    if (strict_sandbox) {
        cmd += " --strict-sandbox";
    }

    static const std::size_t system_root_prefix = sizeof("SystemRoot=") - 1;
    char worker_env[MAX_PATH + sizeof("SystemRoot=") + 1] = "SystemRoot=";
    const UINT sr_len = GetWindowsDirectoryA(worker_env + system_root_prefix, MAX_PATH + 1);
    if (sr_len == 0 || sr_len > MAX_PATH) {
        cleanup_pipes();
        if (error != nullptr) {
            *error = "GetWindowsDirectoryA failed";
        }
        return false;
    }
    worker_env[system_root_prefix + sr_len + 1] = '\0';

    STARTUPINFOEXA si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = stdin_read;
    si.StartupInfo.hStdOutput = stdout_write;
    si.StartupInfo.hStdError = stderr_write;
    HANDLE inherited[3] = {stdin_read, stdout_write, stderr_write};
    SIZE_T attr_size = 0;
    (void)InitializeProcThreadAttributeList(NULL, 1, 0, &attr_size);
    si.lpAttributeList =
        reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(HeapAlloc(GetProcessHeap(), 0, attr_size));
    if (si.lpAttributeList == nullptr ||
        !InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &attr_size) ||
        !UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                   inherited, sizeof(inherited), NULL, NULL)) {
        if (si.lpAttributeList != nullptr) {
            DeleteProcThreadAttributeList(si.lpAttributeList);
            HeapFree(GetProcessHeap(), 0, si.lpAttributeList);
        }
        cleanup_pipes();
        if (error != nullptr) {
            *error = "InitializeProcThreadAttributeList failed";
        }
        return false;
    }
    PROCESS_INFORMATION pi{};
    const BOOL created = CreateProcessA(worker_path.c_str(), &cmd[0], NULL, NULL, TRUE,
                                        EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW, worker_env,
                                        NULL, &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(si.lpAttributeList);
    HeapFree(GetProcessHeap(), 0, si.lpAttributeList);
    CloseHandle(stdin_read);
    stdin_read = NULL;
    CloseHandle(stdout_write);
    stdout_write = NULL;
    CloseHandle(stderr_write);
    stderr_write = NULL;
    if (!created) {
        cleanup_pipes();
        if (error != nullptr) {
            *error = "CreateProcessA failed for compile-module subprocess";
        }
        return false;
    }
    CloseHandle(pi.hThread);

    std::vector<std::uint8_t> compiled;
    std::string stderr_buf;
    bool overflowed = false;
    std::thread writer([stdin_write, source]() {
        std::size_t off = 0;
        while (off < source.size()) {
            const DWORD chunk =
                static_cast<DWORD>(std::min<std::size_t>(source.size() - off, 64U * 1024U));
            DWORD written = 0;
            if (!WriteFile(stdin_write, source.data() + off, chunk, &written, nullptr) ||
                written == 0) {
                break;
            }
            off += written;
        }
        CloseHandle(stdin_write);
    });
    stdin_write = NULL;
    std::thread stderr_reader([stderr_read, &stderr_buf]() {
        char buf[1024];
        DWORD n = 0;
        while (ReadFile(stderr_read, buf, sizeof(buf), &n, nullptr) && n > 0) {
            if (stderr_buf.size() < kMaxStderrDiagBytes) {
                const std::size_t take =
                    std::min<std::size_t>(n, kMaxStderrDiagBytes - stderr_buf.size());
                stderr_buf.append(buf, take);
            }
        }
        CloseHandle(stderr_read);
    });
    stderr_read = NULL;
    std::thread stdout_reader([stdout_read, &compiled, &overflowed]() {
        std::uint8_t buf[64 * 1024];
        DWORD n = 0;
        while (ReadFile(stdout_read, buf, sizeof(buf), &n, nullptr) && n > 0) {
            if (compiled.size() + n > kMaxLocalBytecodeCacheBytes) {
                overflowed = true;
                break;
            }
            compiled.insert(compiled.end(), buf, buf + n);
        }
        CloseHandle(stdout_read);
    });
    stdout_read = NULL;

    bool timed_out = false;
    bool cancelled = false;
    const auto win_deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(effective_timeout_ms);
    for (;;) {
        if (stop_requested != nullptr && stop_requested->load(std::memory_order_acquire)) {
            cancelled = true;
            break;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= win_deadline) {
            timed_out = true;
            break;
        }
        const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(win_deadline - now).count();
        const DWORD step_ms =
            static_cast<DWORD>(std::min<long long>(std::max<long long>(remaining, 1), 50));
        const DWORD wait_rc = WaitForSingleObject(pi.hProcess, step_ms);
        if (wait_rc == WAIT_OBJECT_0) {
            break;
        }
    }
    if (timed_out || cancelled) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 5000);
    }
    DWORD exit_code = 1;
    (void)GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hProcess);
    writer.join();
    stdout_reader.join();
    stderr_reader.join();

    if (cancelled) {
        if (error != nullptr) {
            *error = "compile-module cancelled by shutdown";
        }
        return false;
    }
    if (timed_out) {
        if (error != nullptr) {
            *error = "compile-module subprocess timed out";
        }
        return false;
    }
    if (overflowed) {
        if (error != nullptr) {
            *error = "compile-module output exceeded 16 MiB cap";
        }
        return false;
    }
    if (exit_code != 0 || compiled.empty()) {
        if (error != nullptr) {
            *error = stderr_buf.empty() ? "compile-module subprocess failed" : stderr_buf;
        }
        return false;
    }
    *out_bytecode = std::move(compiled);
    return true;
#else
    int stdin_pipe[2] = {-1, -1};
    int stdout_pipe[2] = {-1, -1};
    int stderr_pipe[2] = {-1, -1};
    const auto close_if = [](int& fd) {
        if (fd >= 0) {
            close(fd);
            fd = -1;
        }
    };
    if (!create_pipe_cloexec(stdin_pipe) || !create_pipe_cloexec(stdout_pipe) ||
        !create_pipe_cloexec(stderr_pipe)) {
        close_if(stdin_pipe[0]);
        close_if(stdin_pipe[1]);
        close_if(stdout_pipe[0]);
        close_if(stdout_pipe[1]);
        close_if(stderr_pipe[0]);
        close_if(stderr_pipe[1]);
        if (error != nullptr) {
            *error = std::string("pipe failed: ") + std::strerror(errno);
        }
        return false;
    }
#ifdef F_SETNOSIGPIPE
    (void)fcntl(stdin_pipe[1], F_SETNOSIGPIPE, 1);
#endif

    const pid_t pid = fork();
    if (pid < 0) {
        const int saved = errno;
        close_if(stdin_pipe[0]);
        close_if(stdin_pipe[1]);
        close_if(stdout_pipe[0]);
        close_if(stdout_pipe[1]);
        close_if(stderr_pipe[0]);
        close_if(stderr_pipe[1]);
        if (error != nullptr) {
            *error = std::string("fork failed: ") + std::strerror(saved);
        }
        return false;
    }
    if (pid == 0) {
        // Close parent-only ends first so relocating any child end >= 3 never
        // collides with them, even when the parent was launched with 0/1/2 closed.
        close_if(stdin_pipe[1]);
        close_if(stdout_pipe[0]);
        close_if(stderr_pipe[0]);
        const auto lift_above_stdio = [](int& fd) -> bool {
            if (fd >= 0 && fd <= STDERR_FILENO) {
                const int moved = fcntl(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
                if (moved < 0) {
                    return false;
                }
                close(fd);
                fd = moved;
            }
            return fd > STDERR_FILENO;
        };
        if (!lift_above_stdio(stdin_pipe[0]) || !lift_above_stdio(stdout_pipe[1]) ||
            !lift_above_stdio(stderr_pipe[1])) {
            _exit(127);
        }
        if (dup2(stdin_pipe[0], STDIN_FILENO) < 0 || dup2(stdout_pipe[1], STDOUT_FILENO) < 0 ||
            dup2(stderr_pipe[1], STDERR_FILENO) < 0) {
            _exit(127);
        }
        close_if(stdin_pipe[0]);
        close_if(stdout_pipe[1]);
        close_if(stderr_pipe[1]);

        char* argv_buf[8];
        std::size_t argc_n = 0;
        argv_buf[argc_n++] = const_cast<char*>(worker_path.c_str());
        argv_buf[argc_n++] = const_cast<char*>("--compile-module");
        argv_buf[argc_n++] = const_cast<char*>("--source-name");
        argv_buf[argc_n++] = const_cast<char*>(source_name.c_str());
        if (strict_sandbox) {
            argv_buf[argc_n++] = const_cast<char*>("--strict-sandbox");
        }
        argv_buf[argc_n] = nullptr;
        char* empty_env[] = {nullptr};
        execve(worker_path.c_str(), argv_buf, empty_env);
        _exit(127);
    }

    close_if(stdin_pipe[0]);
    close_if(stdout_pipe[1]);
    close_if(stderr_pipe[1]);
    (void)set_nonblocking(stdin_pipe[1]);
    (void)set_nonblocking(stdout_pipe[0]);
    (void)set_nonblocking(stderr_pipe[0]);

    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(effective_timeout_ms);
    std::size_t written = 0;
    std::vector<std::uint8_t> compiled;
    std::string stderr_buf;
    bool timed_out = false;
    bool cancelled = false;
    bool overflowed = false;
    std::uint8_t read_chunk[64 * 1024];

    while (stdin_pipe[1] >= 0 || stdout_pipe[0] >= 0 || stderr_pipe[0] >= 0) {
        if (stop_requested != nullptr && stop_requested->load(std::memory_order_acquire)) {
            cancelled = true;
            break;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            timed_out = true;
            break;
        }
        const auto remaining_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        const int poll_ms =
            static_cast<int>(std::min<long long>(std::max<long long>(remaining_ms, 1), 50));

        struct pollfd pfds[3];
        nfds_t nfds = 0;
        int idx_in = -1, idx_out = -1, idx_err = -1;
        if (stdin_pipe[1] >= 0) {
            idx_in = static_cast<int>(nfds);
            pfds[nfds++] = {stdin_pipe[1], POLLOUT, 0};
        }
        if (stdout_pipe[0] >= 0) {
            idx_out = static_cast<int>(nfds);
            pfds[nfds++] = {stdout_pipe[0], POLLIN, 0};
        }
        if (stderr_pipe[0] >= 0) {
            idx_err = static_cast<int>(nfds);
            pfds[nfds++] = {stderr_pipe[0], POLLIN, 0};
        }

        const int prc = poll(pfds, nfds, poll_ms);
        if (prc < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (prc == 0) {
            continue;
        }

        if (idx_in >= 0 && (pfds[idx_in].revents & (POLLOUT | POLLERR | POLLHUP)) != 0) {
            if ((pfds[idx_in].revents & (POLLERR | POLLHUP)) != 0 &&
                (pfds[idx_in].revents & POLLOUT) == 0) {
                close_if(stdin_pipe[1]);
            } else {
                ssize_t n = -1;
                int write_errno = 0;
                {
                    ScopedThreadSigpipeGuard sigpipe_guard;
                    n = write(stdin_pipe[1], source.data() + written, source.size() - written);
                    write_errno = (n < 0) ? errno : 0;
                }
                if (n > 0) {
                    written += static_cast<std::size_t>(n);
                    if (written >= source.size()) {
                        close_if(stdin_pipe[1]);
                    }
                } else if (n < 0 && write_errno != EAGAIN && write_errno != EWOULDBLOCK &&
                           write_errno != EINTR) {
                    close_if(stdin_pipe[1]);
                }
            }
        }
        if (idx_out >= 0 && (pfds[idx_out].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
            const ssize_t n = read(stdout_pipe[0], read_chunk, sizeof(read_chunk));
            if (n > 0) {
                if (compiled.size() + static_cast<std::size_t>(n) > kMaxLocalBytecodeCacheBytes) {
                    overflowed = true;
                    break;
                }
                compiled.insert(compiled.end(), read_chunk, read_chunk + n);
            } else if (n == 0 ||
                       (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                close_if(stdout_pipe[0]);
            }
        }
        if (idx_err >= 0 && (pfds[idx_err].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
            const ssize_t n = read(stderr_pipe[0], read_chunk, sizeof(read_chunk));
            if (n > 0) {
                if (stderr_buf.size() < kMaxStderrDiagBytes) {
                    const std::size_t take = std::min<std::size_t>(
                        static_cast<std::size_t>(n), kMaxStderrDiagBytes - stderr_buf.size());
                    stderr_buf.append(reinterpret_cast<const char*>(read_chunk), take);
                }
            } else if (n == 0 ||
                       (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                close_if(stderr_pipe[0]);
            }
        }
    }

    close_if(stdin_pipe[1]);
    close_if(stdout_pipe[0]);
    close_if(stderr_pipe[0]);

    int wstatus = 0;
    bool reaped = false;
    if (timed_out || cancelled || overflowed) {
        (void)kill(pid, SIGKILL);
        while (waitpid(pid, &wstatus, 0) < 0 && errno == EINTR) {
        }
        reaped = true;
    } else {
        while (std::chrono::steady_clock::now() < deadline) {
            if (stop_requested != nullptr && stop_requested->load(std::memory_order_acquire)) {
                cancelled = true;
                break;
            }
            const pid_t wr = waitpid(pid, &wstatus, WNOHANG);
            if (wr == pid) {
                reaped = true;
                break;
            }
            if (wr < 0 && errno != EINTR) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        if (!reaped) {
            if (!cancelled) {
                timed_out = true;
            }
            (void)kill(pid, SIGKILL);
            while (waitpid(pid, &wstatus, 0) < 0 && errno == EINTR) {
            }
        }
    }

    if (cancelled) {
        if (error != nullptr) {
            *error = "compile-module cancelled by shutdown";
        }
        return false;
    }
    if (timed_out) {
        if (error != nullptr) {
            *error = "compile-module subprocess timed out";
        }
        return false;
    }
    if (overflowed) {
        if (error != nullptr) {
            *error = "compile-module output exceeded 16 MiB cap";
        }
        return false;
    }
    if (!WIFEXITED(wstatus) || WEXITSTATUS(wstatus) != 0 || compiled.empty()) {
        if (error != nullptr) {
            *error = stderr_buf.empty() ? "compile-module subprocess failed" : stderr_buf;
        }
        return false;
    }
    *out_bytecode = std::move(compiled);
    return true;
#endif
}

} // namespace capsid::host
