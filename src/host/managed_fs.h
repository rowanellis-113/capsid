#ifndef WORKERLET_HOST_MANAGED_FS_H
#define WORKERLET_HOST_MANAGED_FS_H

#include "host/safe_fd_read.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace workerlet::host {

enum class ManagedFsError {
    kOk,
    kNotFound,
    kAlreadyExists,
    kSymlinkOrReparse,
    kNotRegularOrDir,
    kPermissionOrOwner,
    kTooLarge,
    kChangedDuringRead,
    kInvalidName,
    kIoError,
};

enum class CommitSubdirStatus {
    kCommitted,
    kAlreadyExists,
    kError,
};

struct ManagedDirEntry {
    std::string name;
    bool is_directory = false;
};

// Maps a frozen logical generation digest ("sha256:<64-hex>") to a colon-free
// cross-platform on-disk directory component ("sha256-<64-hex>"). Returns empty
// string if logical_digest is malformed.
std::string generation_storage_dir_name(std::string_view logical_digest);

// Validates a single filesystem entry name beneath a ManagedDir: rejects empty
// names, ".", "..", '/', '\\', ':', NUL, control characters, trailing '.' or
// space, and Windows DOS reserved device names (CON, PRN, AUX, NUL, COM1-9,
// LPT1-9).
bool is_valid_managed_component(std::string_view name);

// Validates a Host-configured absolute path from host.json:
//   - POSIX: starts with '/', no NUL, no ".." component.
//   - Windows: drive-letter absolute path (C:\... or C:/...), rejecting
//     drive-relative paths (C:foo), \\?\, \\.\, UNC shares (\\server\share),
//     NUL, and ".." components.
bool is_valid_host_absolute_path(std::string_view path);

// Splits "<parent>/{application}" (and "<parent>\{application}" on Windows)
// into its parent directory path. Rejects any trailing suffix after
// "{application}" or an empty parent.
bool split_application_template_parent(std::string_view tmpl, std::string* parent_out);

// Safe, anchored directory handle for Managed Host state, secrets, and
// applications trees across Linux, macOS, and Windows:
//   - POSIX: pinned O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW dirfd
//     verified as Host-owned mode 0700 (no group/other bits), using openat /
//     mkdirat / renameat / unlinkat / fstatat / fsync (and barrier-only
//     F_FULLFSYNC on macOS) plus APFS case-exact leaf verification.
//   - Windows: pinned HANDLE opened with FILE_FLAG_BACKUP_SEMANTICS |
//     FILE_FLAG_OPEN_REPARSE_POINT, internal \\?\ canonical DOS path anchor
//     (lifting MAX_PATH), strict allowlist NTFS DACL verification ({OwnerSID,
//     SYSTEM, Administrators} only — blocking Authenticated Users and all
//     non-owner reads/writes), protected DACL on creation, FILE_SHARE_DELETE on
//     all reads, FileRenameInfoEx POSIX-semantics atomic file replace, native
//     HANDLE reads (zero CRT fd pressure), and NTFS case-exact leaf checks.
class ManagedDir {
  public:
    ManagedDir() = default;
    ~ManagedDir();

    ManagedDir(ManagedDir&& other) noexcept;
    ManagedDir& operator=(ManagedDir&& other) noexcept;
    ManagedDir(const ManagedDir&) = delete;
    ManagedDir& operator=(const ManagedDir&) = delete;

    bool is_open() const noexcept;
    void reset() noexcept;

    // Opens and verifies an existing Host-owned root directory.
    static bool open_verified_root(const std::string& path, ManagedDir* out,
                                   std::string* error = nullptr,
                                   ManagedFsError* err_code = nullptr);

#if !defined(_WIN32)
    // Non-owning wrapper around a caller-verified POSIX dirfd (for unit tests
    // and incremental migration).
    static ManagedDir borrow_posix_fd(int fd) noexcept;
    int posix_fd() const noexcept { return fd_; }
#else
    // Raw Win32 directory HANDLE (INVALID_HANDLE_VALUE when closed).
    void* native_handle() const noexcept { return handle_; }
#endif

    // Opens an existing verified subdirectory (single validated component).
    bool open_verified_subdir(std::string_view name, ManagedDir* out, std::string* error = nullptr,
                              ManagedFsError* err_code = nullptr) const;

    // Creates the subdirectory with owner-only permissions if missing, then
    // opens and verifies it.
    bool ensure_verified_subdir(std::string_view name, ManagedDir* out,
                                std::string* error = nullptr,
                                ManagedFsError* err_code = nullptr) const;

    // Exclusively creates a fresh subdirectory (fails if it already exists)
    // with owner-only permissions, then opens and verifies it.
    bool create_exclusive_subdir(std::string_view name, ManagedDir* out,
                                 std::string* error = nullptr,
                                 ManagedFsError* err_code = nullptr) const;

    // Enumerates immediate child entries without following symlinks/reparse points.
    bool list_entries(std::vector<ManagedDirEntry>* out, std::string* error = nullptr) const;

    // Bounded TOCTOU-protected regular file read with case-exact leaf check.
    ManagedFsError read_regular_file(std::string_view name, std::size_t max_bytes,
                                     std::vector<std::uint8_t>* out,
                                     FileStatIdentity* out_stat = nullptr) const;

    // Verified regular-file stat (rejecting symlinks/reparse points and foreign owners).
    ManagedFsError stat_regular_file(std::string_view name,
                                     FileStatIdentity* out_stat = nullptr) const;

    // Creates an empty file exclusively (O_CREAT|O_EXCL / CREATE_NEW) with
    // owner-only permissions.
    bool create_exclusive_empty_file(std::string_view name,
                                     ManagedFsError* err_code = nullptr) const;

    // Writes bytes to an already-created Host-owned regular temp file.
    bool write_existing_regular_file(std::string_view name, std::string_view bytes,
                                     std::string* error = nullptr) const;

    // Durably flushes an already-created Host-owned regular file.
    bool sync_existing_regular_file(std::string_view name, bool barrier_sync = false,
                                    std::string* error = nullptr) const;

    // Exclusively creates, writes, and syncs a fresh owner-only regular file.
    bool write_exclusive_file(std::string_view name, std::string_view bytes,
                              bool barrier_sync = false, std::string* error = nullptr,
                              ManagedFsError* err_code = nullptr) const;

    // Atomically replaces target_name with temp_name inside this directory.
    bool atomic_replace_file(std::string_view temp_name, std::string_view target_name,
                             std::string* error = nullptr) const;

    // Atomically publishes staging_root/<temp_dir> to generations_root/<target_dir>
    // without replacing an existing target. Callers MUST close any ManagedDir
    // handle open on <temp_dir> (and all child handles inside it) before calling.
    static CommitSubdirStatus commit_staged_subdir(const ManagedDir& staging_root,
                                                   std::string_view temp_dir,
                                                   const ManagedDir& generations_root,
                                                   std::string_view target_dir,
                                                   std::string* error = nullptr);

    // Removes a single non-directory entry (or symlink/reparse file).
    bool unlink_file(std::string_view name, bool ignore_missing = true) const;

    // Recursively removes a staged subdirectory without following symlinks or
    // Windows junctions/reparse points. Callers MUST close any open handle on
    // <name> before calling.
    bool remove_subdir_tree(std::string_view name) const;

    // Flushes directory metadata at a commit barrier (Linux fsync, macOS
    // F_FULLFSYNC with fsync fallback, Windows documented NTFS no-op).
    bool sync_dir_barrier(std::string* error = nullptr) const;

  private:
#if !defined(_WIN32)
    int fd_ = -1;
    bool owned_ = false;
#else
    void* handle_ = nullptr; // HANDLE (INVALID_HANDLE_VALUE stored as nullptr)
    std::wstring dos_path_;  // canonical \\?\C:\... anchor without trailing slash
#endif
};

// Bounded verified read of --host-config (regular non-symlink/non-reparse file
// <= 1 MiB, Host-owned, TOCTOU FileStatIdentity re-checked).
bool read_verified_host_config_file(const std::string& path, std::string* out, std::string* error);

// Cross-platform single-write stderr emitter for StructuredLog JSON lines.
void write_stderr_atomic(std::string_view line) noexcept;

#if defined(_WIN32)
// Strict Windows allowlist NTFS security validators shared with admin_api.cc
// and binding_registry.cc:
//   - validate_win32_owner_only_dacl: POSIX 0700/0600 equivalent — every
//     non-zero ACCESS_ALLOWED_ACE must be strictly in {CurrentUser, SYSTEM,
//     Administrators}; unknown/conditional ACE types fail closed.
//   - validate_win32_no_non_owner_write_dacl: POSIX 0755 equivalent — no
//     non-owner write/modify/DAC ACE (blocking Everyone, Users, Authenticated
//     Users S-1-5-11, etc.); unknown/conditional ACE types fail closed.
bool validate_win32_owner_only_dacl(void* handle, const std::string& label, std::string* error);
bool validate_win32_no_non_owner_write_dacl(void* handle, const std::string& label,
                                            std::string* error);
// Stamps a protected owner-only DACL (SE_DACL_PROTECTED) onto an already-open
// file/directory/AF_UNIX socket handle.
bool apply_win32_protected_owner_only_dacl(void* handle, std::string* error);
// Returns the canonical SID string (e.g. "S-1-5-21-...") of the current
// process's primary user token.
bool query_current_process_user_sid(std::string* out_sid, std::string* error);
#endif

} // namespace workerlet::host

#endif // WORKERLET_HOST_MANAGED_FS_H
