// Secret file provider (M1D). See secret_file_provider.h.

#include "host/secret_file_provider.h"

#include "common/protocol.h"
#include "host/config.h"
#include "host/managed_fs.h"
#include "host/safe_fd_read.h"

#include <set>
#include <sstream>

namespace workerlet::host {
namespace {

constexpr const char* kSecretFileRevisionPrefix = "file-v1:";

std::string build_revision(const FileStatIdentity& st) {
    std::ostringstream out;
    out << kSecretFileRevisionPrefix << st.dev << ':' << st.inode << ':' << st.size << ':'
        << st.ctime_sec << ':' << st.ctime_nsec;
    return out.str();
}

} // namespace

bool valid_secret_key_id(const std::string& key_id) {
    return key_id.size() <= kMaxSecretKeyIdBytes && valid_secret_key_id_ascii(key_id) &&
           is_valid_managed_component(key_id);
}

std::vector<SecretFileOutcome> read_secret_files(const ManagedDir& secret_dir,
                                                 const std::vector<std::string>& key_ids) {
    std::vector<SecretFileOutcome> outcomes;
    outcomes.reserve(key_ids.size());
    if (!secret_dir.is_open() || key_ids.size() > kMaxSecretsPerSnapshot) {
        SecretFileOutcome failure;
        failure.error = "invalid secret provider arguments";
        outcomes.push_back(failure);
        return outcomes;
    }

    std::set<std::string> seen;
    for (const std::string& key_id : key_ids) {
        SecretFileOutcome outcome;
        if (!valid_secret_key_id(key_id)) {
            outcome.error = "invalid secret key id";
            outcomes.push_back(std::move(outcome));
            continue;
        }
        if (!seen.insert(key_id).second) {
            outcome.error = "duplicate secret key id";
            outcomes.push_back(std::move(outcome));
            continue;
        }

        FileStatIdentity identity;
        const ManagedFsError status =
            secret_dir.read_regular_file(key_id, kMaxSecretFileBytes, &outcome.value, &identity);
        if (status != ManagedFsError::kOk) {
            outcome.value.clear();
            switch (status) {
            case ManagedFsError::kNotFound:
                outcome.error = "secret file does not exist";
                break;
            case ManagedFsError::kSymlinkOrReparse:
                outcome.error = "secret path contains a symlink";
                break;
            case ManagedFsError::kNotRegularOrDir:
                outcome.error = "secret path is not a regular file";
                break;
            case ManagedFsError::kTooLarge:
                outcome.error = "secret file exceeds the size limit";
                break;
            case ManagedFsError::kChangedDuringRead:
                outcome.error = "secret file changed while reading";
                break;
            case ManagedFsError::kPermissionOrOwner:
                outcome.error = "secret file has disallowed ownership or permissions";
                break;
            case ManagedFsError::kInvalidName:
                outcome.error = "invalid secret key id";
                break;
            case ManagedFsError::kAlreadyExists:
            case ManagedFsError::kIoError:
            case ManagedFsError::kOk:
                outcome.error = "cannot read secret file";
                break;
            }
            outcomes.push_back(std::move(outcome));
            continue;
        }

        // Value validation: no NUL bytes, valid UTF-8. On rejection the
        // value is cleared before it can leave this function.
        bool invalid = false;
        for (const std::uint8_t byte : outcome.value) {
            if (byte == 0) {
                invalid = true;
                break;
            }
        }
        if (!invalid &&
            !workerlet::protocol::is_valid_utf8(outcome.value.data(), outcome.value.size())) {
            invalid = true;
        }
        if (invalid) {
            outcome.value.clear();
            outcome.error = "secret file is not valid UTF-8";
            outcomes.push_back(std::move(outcome));
            continue;
        }

        outcome.revision = build_revision(identity);
        outcomes.push_back(std::move(outcome));
    }
    return outcomes;
}

#if !defined(_WIN32)
std::vector<SecretFileOutcome> read_secret_files(int secret_dir_fd,
                                                 const std::vector<std::string>& key_ids) {
    if (secret_dir_fd < 0) {
        std::vector<SecretFileOutcome> outcomes;
        SecretFileOutcome failure;
        failure.error = "invalid secret provider arguments";
        outcomes.push_back(failure);
        return outcomes;
    }
    const ManagedDir borrowed = ManagedDir::borrow_posix_fd(secret_dir_fd);
    return read_secret_files(borrowed, key_ids);
}
#endif

} // namespace workerlet::host
