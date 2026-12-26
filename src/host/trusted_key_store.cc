// TrustedKeyStore implementation — see trusted_key_store.h. The §9.5 file
// contract is enforced here and nowhere else: every key file is opened with
// the frozen flags, verified to be a root/euid-owned regular 32-byte file
// with no group/other write bits, and its identity (dev/ino/size/mtime/ctime)
// is compared before and after the read so a mid-read swap fails closed.

#include "host/trusted_key_store.h"

#include "host/managed_fs.h"
#include "host/safe_fd_read.h"

#if defined(_WIN32)
#include "common/win32_compat.h"
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cerrno>
#include <cstdio>

namespace workerlet::host {

namespace {

// Stable operator-facing failure: never includes the path, the key id or
// any key bytes.
void set_key_error(std::string* error, const char* stable_message) {
    if (error != nullptr) {
        *error = stable_message;
    }
}

} // namespace

TrustedKeyStore TrustedKeyStore::load(std::span<const TrustedKeyDescriptor> descriptors,
                                      std::string* error) {
    TrustedKeyStore store;
    if (descriptors.size() > kMaxTrustedKeys) {
        set_key_error(error, "too many trusted bytecode keys");
        return store;
    }
    store.ids_.reserve(descriptors.size());
    store.raw_keys_.reserve(descriptors.size());
    store.keys_.reserve(descriptors.size());

    for (const TrustedKeyDescriptor& descriptor : descriptors) {
        if (descriptor.key_id.empty() || descriptor.key_id.size() > kMaxTrustedKeyIdBytes) {
            set_key_error(error, "trusted key id is empty or too long");
            return TrustedKeyStore();
        }
        // v1: no rotation — a duplicate id cannot mean "the second load".
        for (const std::string& existing : store.ids_) {
            if (existing == descriptor.key_id) {
                set_key_error(error, "duplicate trusted key id");
                return TrustedKeyStore();
            }
        }
        // Canonical absolute path only: rejects relative paths, "..", UNC,
        // \\?\ / \\.\ prefixes, NUL bytes, and Windows NTFS Alternate Data
        // Streams (colons after drive letter).
        if (!is_valid_host_absolute_path(descriptor.key_path)) {
            set_key_error(error, "trusted key path must be a canonical absolute path");
            return TrustedKeyStore();
        }
        // O_NOFOLLOW: a symlink anywhere in the final component is
        // rejected outright (the file is the key, not a pointer to it).
        // O_NONBLOCK: a FIFO or device cannot be the key. On Windows the
        // reparse-point rejection below is the O_NOFOLLOW equivalent.
#if defined(_WIN32)
        int fd = -1;
        const Win32OpenStatus open_status =
            open_regular_file_no_reparse(descriptor.key_path, /*allow_shared_write=*/false, &fd);
        if (open_status == Win32OpenStatus::kInvalidEncoding) {
            set_key_error(error, "trusted key path encoding rejected");
            return TrustedKeyStore();
        }
        if (open_status != Win32OpenStatus::kOk) {
            set_key_error(error, "trusted key file cannot be opened");
            return TrustedKeyStore();
        }
#else
        const int fd =
            open(descriptor.key_path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0) {
            set_key_error(error, "trusted key file cannot be opened");
            return TrustedKeyStore();
        }
#endif
        std::array<std::uint8_t, kEd25519PublicKeyBytes> raw_key{};
        const bool ok = load_verified_key_fd(fd, &raw_key, error);
        close(fd);
        if (!ok) {
            return TrustedKeyStore();
        }

        // Own the memory BEFORE creating the views: the views point into
        // ids_ / raw_keys_, and vector reallocation must not invalidate
        // them. Both are reserved to the final size up front, so the
        // push_backs below cannot reallocate.
        store.ids_.push_back(descriptor.key_id);
        store.raw_keys_.push_back(raw_key);
        store.keys_.push_back(
            TrustedBytecodeKey{std::string_view(store.ids_.back()),
                               std::span<const std::uint8_t>(store.raw_keys_.back())});
    }
    return store;
}

bool TrustedKeyStore::load_verified_key_fd(int fd,
                                           std::array<std::uint8_t, kEd25519PublicKeyBytes>* out,
                                           std::string* error, void (*after_authorize_hook)(int)) {
    if (out == nullptr || fd < 0) {
        set_key_error(error, "trusted key file cannot be verified");
        return false;
    }
    FileStatIdentity initial;
    bool regular = false;
    if (!fstat_identity(fd, &initial, &regular)) {
        set_key_error(error, "trusted key file cannot be verified");
        return false;
    }
    if (!regular) {
        set_key_error(error, "trusted key file is not a regular file");
        return false;
    }
#if defined(_WIN32)
    // Verify Host/privileged owner and allowlist write-DACL (rejecting
    // Everyone, Users, Authenticated Users, and unknown/conditional ACEs).
    const intptr_t os_handle = _get_osfhandle(fd);
    if (os_handle == -1) {
        set_key_error(error, "trusted key file cannot be verified");
        return false;
    }
    std::string dacl_error;
    if (!validate_win32_no_non_owner_write_dacl(reinterpret_cast<HANDLE>(os_handle),
                                                "trusted key file", &dacl_error)) {
        set_key_error(error, "trusted key file owner or permissions rejected");
        return false;
    }
#else
    // Owner is root or the Host euid; group/other have no write bits.
    // Checked on the EXACT `initial` fstat snapshot passed to the reader below.
    const uid_t euid = geteuid();
    if (!(initial.uid == 0 || initial.uid == static_cast<std::uint32_t>(euid)) ||
        (initial.mode & 0022u) != 0) {
        set_key_error(error, "trusted key file owner or permissions rejected");
        return false;
    }
#endif
    if (after_authorize_hook != nullptr) {
        after_authorize_hook(fd);
    }
    std::vector<std::uint8_t> raw_bytes;
    const ReadFdStatus read_status =
        read_regular_fd_bounded_from_stat(fd, initial, kEd25519PublicKeyBytes, &raw_bytes);
    if (read_status != ReadFdStatus::kOk) {
        switch (read_status) {
        case ReadFdStatus::kStatFailed:
            set_key_error(error, "trusted key file cannot be verified");
            break;
        case ReadFdStatus::kNotRegular:
            set_key_error(error, "trusted key file is not a regular file");
            break;
        case ReadFdStatus::kTooLarge:
            set_key_error(error, "trusted key file is not 32 bytes");
            break;
        case ReadFdStatus::kReadFailed:
            set_key_error(error, "trusted key file unreadable");
            break;
        case ReadFdStatus::kChangedDuringRead:
            set_key_error(error, "trusted key file changed during verification");
            break;
        case ReadFdStatus::kOk:
            break;
        }
        return false;
    }
    if (raw_bytes.size() != kEd25519PublicKeyBytes) {
        set_key_error(error, "trusted key file is not 32 bytes");
        return false;
    }
    std::copy(raw_bytes.begin(), raw_bytes.end(), out->begin());
    return true;
}

} // namespace workerlet::host
