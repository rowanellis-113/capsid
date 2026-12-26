#include "host/local_bytecode_cache.h"

#include "workerlet/runtime.h"
#include "runtime/sandboxed_compile.h"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <utility>

#include "common/win32_compat.h"
#if defined(_WIN32)
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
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

namespace workerlet::host {

namespace {

constexpr char kSidecarMagic[8] = {'W', 'L', 'B', 'C', 'A', 'C', '0', '2'};
constexpr std::size_t kCompatibilityIdLen = 71U;
constexpr std::size_t kSidecarAuthPrefixBytes = 152U;
constexpr std::size_t kSidecarHmacBytes = 32U;
constexpr std::size_t kSidecarFixedHeaderBytes = kSidecarAuthPrefixBytes + kSidecarHmacBytes;
constexpr std::size_t kMaxSourceNameBytes = 4096U;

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

std::mutex& temp_dir_mutex() {
    static std::mutex m;
    return m;
}

std::string& configured_temp_dir() {
    static std::string dir;
    return dir;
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

bool create_unlinked_ro_temp_file(std::span<const std::uint8_t> source,
                                  ImmutableRoSourceHandle* out, std::string* error) {
    std::string tmpl;
    {
        std::lock_guard<std::mutex> lock(temp_dir_mutex());
        tmpl = configured_temp_dir();
    }
    if (tmpl.empty()) {
        const char* tmpdir = std::getenv("TMPDIR");
        tmpl = (tmpdir != nullptr && tmpdir[0] != '\0') ? std::string(tmpdir) : "/tmp";
    }
    if (!tmpl.empty() && tmpl.back() != '/') {
        tmpl.push_back('/');
    }
    tmpl += "workerlet-src-XXXXXX";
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

} // namespace

void set_local_bytecode_cache_temp_dir(std::string dir) {
    std::lock_guard<std::mutex> lock(temp_dir_mutex());
    configured_temp_dir() = std::move(dir);
}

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

bool create_local_cache_mapping(std::span<const std::uint8_t> source,
                                std::span<const std::uint8_t> image, ImmutableRoSourceHandle* out,
                                std::string* error) {
    const auto size = local_cache_mapping_size(source.size(), image.size());
    if (size == source.size() || source.empty()) {
        return create_immutable_ro_source_handle(source, out, error);
    }
    std::vector<std::uint8_t> bytes;
    bytes.reserve(size);
    bytes.insert(bytes.end(), image.begin(), image.end());
    bytes.insert(bytes.end(), source.begin(), source.end());
    return create_immutable_ro_source_handle(bytes, out, error);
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
        syscall(SYS_memfd_create, "workerlet-source", MFD_CLOEXEC | MFD_ALLOW_SEALING));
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
            *error = "null output key pointer for WLBCAC02 HMAC key";
        }
        return false;
    }
    if (RAND_bytes(out_key->data(), static_cast<int>(out_key->size())) != 1) {
        OPENSSL_cleanse(out_key->data(), out_key->size());
        if (error != nullptr) {
            *error = "CSPRNG failure generating WLBCAC02 HMAC key";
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
            *error = "invalid arguments for WLBCAC02 sidecar encode";
        }
        return false;
    }
    std::array<std::uint8_t, 32> source_digest{};
    std::array<std::uint8_t, 32> bytecode_digest{};
    if (!sha256_raw(source, &source_digest) || !sha256_raw(bytecode_payload, &bytecode_digest)) {
        if (error != nullptr) {
            *error = "SHA-256 computation failed for WLBCAC02 sidecar";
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
            *error = "HMAC-SHA256 computation failed for WLBCAC02 sidecar";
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
            *error = "invalid expected parameters for WLBCAC02 verify";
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
            *error = "WLBCAC02 sidecar truncated";
        }
        return false;
    }
    const std::uint8_t* p = sidecar.data();
    if (std::memcmp(p, kSidecarMagic, 8U) != 0) {
        if (error != nullptr) {
            *error = "WLBCAC02 magic mismatch";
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
            *error = "WLBCAC02 HMAC authentication failed";
        }
        return false;
    }
    if (p[8U + kCompatibilityIdLen] != 0 ||
        std::memcmp(p + 8U, expected_compatibility_id.data(), kCompatibilityIdLen) != 0) {
        if (error != nullptr) {
            *error = "WLBCAC02 compatibility ID mismatch";
        }
        return false;
    }
    if (std::memcmp(p + 80U, expected_source_raw.data(), 32U) != 0) {
        if (error != nullptr) {
            *error = "WLBCAC02 source digest mismatch";
        }
        return false;
    }
    const std::uint32_t name_len = read_u32_le(p + 144U);
    const std::uint32_t payload_len = read_u32_le(p + 148U);
    if (name_len == 0 || name_len > kMaxSourceNameBytes || payload_len == 0 ||
        payload_len > kMaxLocalBytecodeCacheBytes ||
        sidecar.size() != kSidecarFixedHeaderBytes + name_len + payload_len) {
        if (error != nullptr) {
            *error = "WLBCAC02 length fields invalid";
        }
        return false;
    }
    const std::string_view stored_name(reinterpret_cast<const char*>(p + kSidecarFixedHeaderBytes),
                                       name_len);
    if (stored_name != expected_source_name) {
        if (error != nullptr) {
            *error = "WLBCAC02 source name mismatch";
        }
        return false;
    }
    const std::span<const std::uint8_t> payload_span(p + kSidecarFixedHeaderBytes + name_len,
                                                     payload_len);
    std::array<std::uint8_t, 32> actual_bc_digest{};
    if (!sha256_raw(payload_span, &actual_bc_digest) ||
        CRYPTO_memcmp(p + 112U, actual_bc_digest.data(), 32U) != 0) {
        if (error != nullptr) {
            *error = "WLBCAC02 bytecode digest mismatch";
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

    workerlet_compile_options opts{};
    if (workerlet_compile_options_init(&opts, sizeof(opts)) != WORKERLET_OK) {
        if (error != nullptr) {
            *error = "workerlet_compile_options_init failed";
        }
        return false;
    }
    opts.worker_path = worker_path.c_str();
    opts.source_name = source_name.c_str();
    opts.strict_sandbox = strict_sandbox ? 1u : 0u;
    opts.timeout_ms = effective_timeout_ms;

    workerlet_compile_result res{};
    const workerlet_result rc = workerlet::compile_module_bytecode(
        &opts, source.data(), source.size(), &res, stop_requested);
    if (rc != WORKERLET_OK) {
        if (error != nullptr) {
            const char* detail = workerlet_last_error();
            *error = (detail != nullptr && detail[0] != '\0')
                         ? std::string(detail)
                         : std::string(workerlet_result_string(rc));
        }
        return false;
    }
    if (stop_requested != nullptr && stop_requested->load(std::memory_order_acquire)) {
        workerlet_compile_result_free(&res);
        if (error != nullptr) {
            *error = "compile-module cancelled by shutdown";
        }
        return false;
    }
    out_bytecode->assign(res.data, res.data + res.size);
    workerlet_compile_result_free(&res);
    return true;
}

} // namespace workerlet::host
