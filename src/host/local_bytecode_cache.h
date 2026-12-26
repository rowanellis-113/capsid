#ifndef WORKERLET_HOST_LOCAL_BYTECODE_CACHE_H
#define WORKERLET_HOST_LOCAL_BYTECODE_CACHE_H

#include <array>
#include <atomic>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace workerlet::host {

constexpr std::size_t kMaxLocalBytecodeCacheBytes = 16U * 1024U * 1024U;
// Below one OS page (4 KiB), a dedicated read-only mmap + VMA + compile
// subprocess cannot reduce resident memory compared to loading source directly.
constexpr std::size_t kMinLocalBytecodeCacheSourceBytes = 4096U;
constexpr std::size_t kLocalBytecodeCacheHmacKeyBytes = 32U;
constexpr std::uint32_t kDefaultLocalCompileTimeoutMs = 10000U;

// Move-only RAII wrapper around a read-only OS descriptor backing zero-copy
// borrowed source slices (POSIX O_RDONLY fd for immutable file / sealed memfd,
// or Windows FILE_MAP_READ section HANDLE).
class ImmutableRoSourceHandle {
  public:
    ImmutableRoSourceHandle() = default;
    ~ImmutableRoSourceHandle();

    ImmutableRoSourceHandle(const ImmutableRoSourceHandle&) = delete;
    ImmutableRoSourceHandle& operator=(const ImmutableRoSourceHandle&) = delete;

    ImmutableRoSourceHandle(ImmutableRoSourceHandle&& other) noexcept;
    ImmutableRoSourceHandle& operator=(ImmutableRoSourceHandle&& other) noexcept;

    void reset();
    bool valid() const noexcept { return handle_ >= 0 && size_ > 0; }
    std::int64_t handle() const noexcept { return handle_; }
    std::uint64_t size() const noexcept { return size_; }

    static ImmutableRoSourceHandle adopt(std::int64_t handle, std::uint64_t size) noexcept;

  private:
    std::int64_t handle_ = -1;
    std::uint64_t size_ = 0;
};

// Configures an optional Host-owned 0700 temp directory (e.g. <stateRoot>/.tmp
// in Managed mode) for transient unlinked read-only source files on POSIX
// platforms where memfd is unavailable (such as macOS under launchd without
// TMPDIR). Pass an empty string to restore the default TMPDIR / /tmp fallback.
void set_local_bytecode_cache_temp_dir(std::string dir);

// Creates an immutable, strictly read-only OS source handle containing `source`
// (Linux: sealed memfd reopened O_RDONLY with unlinked-file fallback;
//  macOS: mkstemp + pre-unlink verified O_RDONLY open + unlink;
//  Windows: anonymous CreateFileMapping duplicated with FILE_MAP_READ).
// Immune to on-disk source edits/truncations while workers run.
bool create_immutable_ro_source_handle(std::span<const std::uint8_t> source,
                                       ImmutableRoSourceHandle* out, std::string* error);

// The local cache packs [QBC v2][source] into one immutable mapping when
// both fit the descriptor limit. Larger pairs share only the source.
constexpr std::size_t local_cache_mapping_size(std::size_t source, std::size_t image) {
    return source <= kMaxLocalBytecodeCacheBytes && image <= kMaxLocalBytecodeCacheBytes - source
               ? source + image
               : source;
}
bool create_local_cache_mapping(std::span<const std::uint8_t> source,
                                std::span<const std::uint8_t> image, ImmutableRoSourceHandle* out,
                                std::string* error);

// Generates a 256-bit cryptographically random key for authenticating WLBCAC02
// local bytecode cache sidecars.
bool generate_local_bytecode_cache_hmac_key(std::array<std::uint8_t, 32>* out_key,
                                            std::string* error);

// Returns the process-ephemeral 256-bit RAM-only HMAC-SHA256 key used to
// authenticate local bytecode cache sidecars (`bundle.cache.qjsb`). The key is
// generated lazily via CSPRNG, never written to disk, and cleansed at exit;
// restarts invalidate prior-process sidecars and recompile them from verified
// `bundle.bin` inside the pure-compute compile sandbox.
std::span<const std::uint8_t> process_local_bytecode_cache_hmac_key();

// Encodes the WLBCAC02 authenticated binary sidecar file (`bundle.cache.qjsb`)
// binding `bytecode_payload` to `compatibility_id`, `source_name`, and raw
// `source`, authenticated with a 32-byte `hmac_key` via HMAC-SHA256.
bool encode_local_bytecode_cache_sidecar(std::string_view compatibility_id,
                                         std::string_view source_name,
                                         std::span<const std::uint8_t> source,
                                         std::span<const std::uint8_t> bytecode_payload,
                                         std::span<const std::uint8_t> hmac_key,
                                         std::vector<std::uint8_t>* out_sidecar,
                                         std::string* error);

// Decodes and cryptographically verifies a WLBCAC02 sidecar against the
// 32-byte `hmac_key` (constant-time HMAC-SHA256 verification first), expected
// runtime compatibility ID, expected source SHA-256 (64-char lowercase hex),
// and expected module source name. Extracts raw `.qjsb` payload on success.
bool decode_and_verify_local_bytecode_cache_sidecar(std::span<const std::uint8_t> sidecar,
                                                    std::string_view expected_compatibility_id,
                                                    std::string_view expected_source_sha256_hex,
                                                    std::string_view expected_source_name,
                                                    std::span<const std::uint8_t> hmac_key,
                                                    std::vector<std::uint8_t>* out_payload,
                                                    std::string* error);

// Compiles `source` into `.qjsb` with JS_WRITE_OBJ_SOURCE_OFFSETS using an
// isolated `workerlet-core --compile-module --source-name <source_name>` child
// process (zero QuickJS linkage in workerlet). Enforces `timeout_ms` wall-clock
// deadline and 16 MiB output cap.
bool compile_local_bytecode_cache(const std::string& worker_path, const std::string& source_name,
                                  std::span<const std::uint8_t> source, bool strict_sandbox,
                                  std::uint32_t timeout_ms, std::vector<std::uint8_t>* out_bytecode,
                                  std::string* error,
                                  const std::atomic<bool>* stop_requested = nullptr);

} // namespace workerlet::host

#endif
