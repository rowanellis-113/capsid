#ifndef CAPSID_HOST_LOCAL_BYTECODE_CACHE_H
#define CAPSID_HOST_LOCAL_BYTECODE_CACHE_H

#include <atomic>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace capsid::host {

constexpr std::size_t kMaxLocalBytecodeCacheBytes = 16U * 1024U * 1024U;
// Below one OS page (4 KiB), a dedicated read-only mmap + VMA + compile
// subprocess cannot reduce resident memory compared to loading source directly.
constexpr std::size_t kMinLocalBytecodeCacheSourceBytes = 4096U;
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

// Creates an immutable, strictly read-only OS source handle containing `source`
// (Linux: sealed memfd reopened O_RDONLY with unlinked-file fallback;
//  macOS: mkstemp + pre-unlink verified O_RDONLY open + unlink;
//  Windows: anonymous CreateFileMapping duplicated with FILE_MAP_READ).
// Immune to on-disk source edits/truncations while workers run.
bool create_immutable_ro_source_handle(std::span<const std::uint8_t> source,
                                       ImmutableRoSourceHandle* out, std::string* error);

// Encodes the CPBCAC01 binary sidecar file (`bundle.cache.qjsb`) binding
// `bytecode_payload` to `compatibility_id`, `source_name`, and raw `source`.
bool encode_local_bytecode_cache_sidecar(std::string_view compatibility_id,
                                         std::string_view source_name,
                                         std::span<const std::uint8_t> source,
                                         std::span<const std::uint8_t> bytecode_payload,
                                         std::vector<std::uint8_t>* out_sidecar,
                                         std::string* error);

// Decodes and cryptographically verifies a CPBCAC01 sidecar against the
// expected runtime compatibility ID, expected source SHA-256 (64-char lowercase
// hex), and expected module source name. Extracts raw `.qjsb` payload on success.
bool decode_and_verify_local_bytecode_cache_sidecar(std::span<const std::uint8_t> sidecar,
                                                    std::string_view expected_compatibility_id,
                                                    std::string_view expected_source_sha256_hex,
                                                    std::string_view expected_source_name,
                                                    std::vector<std::uint8_t>* out_payload,
                                                    std::string* error);

// Compiles `source` into `.qjsb` with JS_WRITE_OBJ_SOURCE_OFFSETS using an
// isolated `capsid-worker --compile-module --source-name <source_name>` child
// process (zero QuickJS linkage in capsid-host). Enforces `timeout_ms` wall-clock
// deadline and 16 MiB output cap.
bool compile_local_bytecode_cache(const std::string& worker_path, const std::string& source_name,
                                  std::span<const std::uint8_t> source, bool strict_sandbox,
                                  std::uint32_t timeout_ms, std::vector<std::uint8_t>* out_bytecode,
                                  std::string* error,
                                  const std::atomic<bool>* stop_requested = nullptr);

} // namespace capsid::host

#endif
