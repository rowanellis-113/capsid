// Secret file provider (M1D). See secret_file_provider.h.

#include "host/secret_file_provider.h"

#include "host/config.h"
#include "host/safe_fd_read.h"
#include "common/protocol.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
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
    return key_id.size() <= kMaxSecretKeyIdBytes && valid_secret_key_id_ascii(key_id);
}

std::vector<SecretFileOutcome> read_secret_files(int secret_dir_fd,
                                                 const std::vector<std::string>& key_ids) {
    std::vector<SecretFileOutcome> outcomes;
    outcomes.reserve(key_ids.size());
    if (secret_dir_fd < 0 || key_ids.size() > kMaxSecretsPerSnapshot) {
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

        // O_NONBLOCK: opening a FIFO returns immediately instead of
        // blocking the Host; the regular-file check below rejects it.
        const int fd =
            openat(secret_dir_fd, key_id.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0) {
            if (errno == ENOENT || errno == ENOTDIR) {
                outcome.error = "secret file does not exist";
            } else if (errno == ELOOP) {
                outcome.error = "secret path contains a symlink";
            } else if (errno == ENXIO) {
                outcome.error = "secret path is not a regular file";
            } else {
                outcome.error = "cannot open secret file";
            }
            outcomes.push_back(std::move(outcome));
            continue;
        }

        FileStatIdentity identity;
        const ReadFdStatus read_status =
            read_regular_fd_bounded(fd, kMaxSecretFileBytes, &outcome.value, &identity);
        close(fd);
        if (read_status != ReadFdStatus::kOk) {
            outcome.value.clear();
            switch (read_status) {
            case ReadFdStatus::kStatFailed:
                outcome.error = "cannot stat secret file";
                break;
            case ReadFdStatus::kNotRegular:
                outcome.error = "secret path is not a regular file";
                break;
            case ReadFdStatus::kTooLarge:
                outcome.error = "secret file exceeds the size limit";
                break;
            case ReadFdStatus::kReadFailed:
                outcome.error = "secret file read failed";
                break;
            case ReadFdStatus::kChangedDuringRead:
                outcome.error = "secret file changed while reading";
                break;
            case ReadFdStatus::kOk:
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

} // namespace workerlet::host
