#include "worker/sandbox.h"

#if defined(__APPLE__)

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits.h>
#include <mach/mach.h>
#include <mach/task_info.h>
#include <set>
#include <string>
#include <sys/ptrace.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <utility>
#include <vector>

extern "C" {
int sandbox_init_with_parameters(const char* profile, uint64_t flags,
                                 const char* const parameters[], char** errorbuf);
void sandbox_free_error(char* errorbuf);
}

namespace capsid {
namespace {

bool fail_errno(const char* operation, std::string* error) {
    if (error) {
        *error = std::string(operation) + ": " + std::strerror(errno);
    }
    return false;
}

bool has_profile(const std::vector<std::string>& profiles, const char* name) {
    for (size_t i = 0; i < profiles.size(); ++i) {
        if (profiles[i] == name) {
            return true;
        }
    }
    return false;
}

struct CanonicalDarwinPath {
    std::string path;
    bool is_dir = false;
};

bool resolve_darwin_path(const std::string& raw, bool allow_missing_leaf, CanonicalDarwinPath* out,
                         std::string* error) {
    if (raw.empty() || raw[0] != '/') {
        if (error) {
            *error = "sandbox path must be absolute: " + raw;
        }
        return false;
    }
    char resolved[PATH_MAX];
    if (realpath(raw.c_str(), resolved) != NULL) {
        struct stat st;
        std::memset(&st, 0, sizeof(st));
        if (stat(resolved, &st) != 0) {
            return fail_errno("stat(sandbox path)", error);
        }
        out->path = resolved;
        out->is_dir = S_ISDIR(st.st_mode);
        return true;
    }
    if (!allow_missing_leaf || errno != ENOENT) {
        return fail_errno("realpath(sandbox path)", error);
    }
    const size_t slash = raw.rfind('/');
    if (slash == std::string::npos) {
        return fail_errno("realpath(sandbox path)", error);
    }
    const std::string parent = (slash == 0) ? std::string("/") : raw.substr(0, slash);
    const std::string leaf = raw.substr(slash + 1);
    if (leaf.empty() || leaf == "." || leaf == "..") {
        if (error) {
            *error = "invalid sandbox leaf path: " + raw;
        }
        return false;
    }
    if (realpath(parent.c_str(), resolved) == NULL) {
        return fail_errno("realpath(sandbox parent)", error);
    }
    std::string base(resolved);
    if (base.size() > 1 && base[base.size() - 1] == '/') {
        base.pop_back();
    }
    out->path = (base == "/") ? ("/" + leaf) : (base + "/" + leaf);
    out->is_dir = false;
    return true;
}

void collect_ancestors(const std::string& path, std::set<std::string>* ancestors) {
    if (path.empty() || path[0] != '/') {
        return;
    }
    ancestors->insert("/");
    size_t pos = 1;
    while (pos < path.size()) {
        const size_t slash = path.find('/', pos);
        if (slash == std::string::npos) {
            break;
        }
        ancestors->insert(path.substr(0, slash));
        pos = slash + 1;
    }
}

bool install_seatbelt_profile(const std::string& profile,
                              const std::vector<std::pair<std::string, std::string>>& kv_params,
                              std::string* error) {
    std::vector<const char*> c_params;
    c_params.reserve(kv_params.size() * 2 + 1);
    for (size_t i = 0; i < kv_params.size(); ++i) {
        c_params.push_back(kv_params[i].first.c_str());
        c_params.push_back(kv_params[i].second.c_str());
    }
    c_params.push_back(NULL);

    char* errbuf = NULL;
    const int rc = sandbox_init_with_parameters(profile.c_str(), 0, &c_params[0], &errbuf);
    if (rc != 0) {
        if (error) {
            *error = std::string("sandbox_init_with_parameters failed: ") +
                     (errbuf != NULL ? errbuf : "unknown error");
        }
        if (errbuf != NULL) {
            sandbox_free_error(errbuf);
        }
        return false;
    }
    if (errbuf != NULL) {
        sandbox_free_error(errbuf);
    }
    return true;
}

} // namespace

uint64_t darwin_phys_footprint_bytes() {
    task_vm_info_data_t vm_info;
    std::memset(&vm_info, 0, sizeof(vm_info));
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&vm_info),
                  &count) == KERN_SUCCESS) {
        return static_cast<uint64_t>(vm_info.phys_footprint);
    }
    return 0;
}

bool darwin_apply_compile_sandbox(bool strict, std::string* error) {
    if (!strict) {
        return true;
    }
#if defined(CAPSID_SANITIZER_SANDBOX) || defined(CAPSID_ASAN_BUILD) || defined(CAPSID_TSAN_BUILD)
    (void)error;
    return true;
#else
    (void)ptrace(PT_DENY_ATTACH, 0, 0, 0);
    // Pure-compute Seatbelt profile: zero filesystem reads/writes, zero
    // network, zero Mach service lookups, zero IOKit, zero dynamic code
    // generation, zero fork/exec.
    static const char kCompileProfile[] = "(version 1)\n"
                                          "(deny default)\n"
                                          "(deny dynamic-code-generation)\n"
                                          "(deny process-fork)\n"
                                          "(deny process-exec*)\n"
                                          "(deny network-inbound)\n"
                                          "(deny network-bind)\n"
                                          "(allow signal (target self))\n"
                                          "(allow sysctl-read)\n"
                                          "(allow process-info-pidinfo (target self))\n";
    return install_seatbelt_profile(kCompileProfile, {}, error);
#endif
}

bool darwin_apply_worker_sandbox(const SandboxConfig& config, uint32_t* features,
                                 std::string* error) {
    if (!features) {
        return false;
    }
#if !defined(CAPSID_SANITIZER_SANDBOX) && !defined(CAPSID_ASAN_BUILD) && !defined(CAPSID_TSAN_BUILD)
    if (!config.inspector_enabled) {
        if (ptrace(PT_DENY_ATTACH, 0, 0, 0) != 0) {
            return fail_errno("ptrace(PT_DENY_ATTACH)", error);
        }
        *features |= CAPSID_SANDBOX_FEATURE_NO_NEW_PRIVS;
    }
#endif

    std::vector<CanonicalDarwinPath> ro_paths;
    std::vector<CanonicalDarwinPath> rw_paths;
    std::set<std::string> ancestors;

    std::vector<std::string> raw_ro = config.read_only_paths;
    raw_ro.insert(raw_ro.end(), config.binding_read_paths.begin(), config.binding_read_paths.end());
    for (size_t i = 0; i < raw_ro.size(); ++i) {
        CanonicalDarwinPath resolved;
        if (!resolve_darwin_path(raw_ro[i], false, &resolved, error)) {
            return false;
        }
        collect_ancestors(resolved.path, &ancestors);
        ro_paths.push_back(resolved);
    }

    const bool has_sqlite_profile = has_profile(config.binding_profiles, "sqlite");
    for (size_t i = 0; i < config.binding_write_paths.size(); ++i) {
        CanonicalDarwinPath resolved;
        if (!resolve_darwin_path(config.binding_write_paths[i], true, &resolved, error)) {
            return false;
        }
        collect_ancestors(resolved.path, &ancestors);
        rw_paths.push_back(resolved);
    }

    std::string profile =
        "(version 1)\n"
        "(deny default)\n"
        "(deny dynamic-code-generation)\n"
        "(deny process-fork)\n"
        "(deny process-exec*)\n"
        "(deny network-inbound)\n"
        "(deny network-bind)\n"
        "(allow signal (target self))\n"
        "(allow sysctl-read)\n"
        "(allow process-info-pidinfo (target self))\n"
        "(allow file-read-data (literal \"/\") (literal \"/dev/urandom\") (literal \"/dev/random\") (literal \"/dev/null\"))\n"
        "(allow file-read-metadata (literal \"/\") (literal \"/private\") (literal \"/var\") (literal \"/etc\") (literal \"/tmp\") (literal \"/dev\"))\n"
        "(allow file-read* (subpath \"/usr/share/zoneinfo\") (subpath \"/private/var/db/timezone\"))\n";

    const bool allow_net =
        config.allow_network_client || has_profile(config.binding_profiles, "network-client");
    if (allow_net) {
        profile +=
            "(allow file-read* (literal \"/private/etc/resolv.conf\") (literal \"/private/etc/hosts\") (literal \"/private/etc/services\") (literal \"/private/etc/protocols\"))\n"
            "(allow network-outbound (remote ip))\n"
            "(allow network-outbound (remote unix-socket (path-literal \"/private/var/run/mDNSResponder\")))\n"
            "(allow mach-lookup (global-name \"com.apple.SystemConfiguration.DNSConfiguration\"))\n";
    }

    std::vector<std::pair<std::string, std::string>> kv_params;
    size_t meta_idx = 0;
    for (std::set<std::string>::const_iterator it = ancestors.begin(); it != ancestors.end();
         ++it) {
        const std::string key = "META_" + std::to_string(meta_idx++);
        kv_params.push_back(std::make_pair(key, *it));
        profile += "(allow file-read-metadata (literal (param \"" + key + "\")))\n";
    }

    for (size_t i = 0; i < ro_paths.size(); ++i) {
        const std::string key = "RO_" + std::to_string(i);
        kv_params.push_back(std::make_pair(key, ro_paths[i].path));
        if (ro_paths[i].is_dir) {
            profile += "(allow file-read* (subpath (param \"" + key + "\")))\n";
        } else {
            profile += "(allow file-read* (literal (param \"" + key + "\")))\n";
        }
    }

    size_t rw_idx = 0;
    for (size_t i = 0; i < rw_paths.size(); ++i) {
        const std::string key = "RW_" + std::to_string(rw_idx++);
        kv_params.push_back(std::make_pair(key, rw_paths[i].path));
        if (rw_paths[i].is_dir) {
            profile += "(allow file-read* file-write* (subpath (param \"" + key + "\")))\n";
        } else {
            profile += "(allow file-read* file-write* (literal (param \"" + key + "\")))\n";
            if (has_sqlite_profile) {
                static const char* const kSqliteSuffixes[] = {"-wal", "-shm", "-journal"};
                for (size_t s = 0; s < 3; ++s) {
                    const std::string skey = "RW_" + std::to_string(rw_idx++);
                    kv_params.push_back(
                        std::make_pair(skey, rw_paths[i].path + kSqliteSuffixes[s]));
                    profile +=
                        "(allow file-read* file-write* (literal (param \"" + skey + "\")))\n";
                }
            }
        }
    }

    if (!install_seatbelt_profile(profile, kv_params, error)) {
        return false;
    }
    *features |= CAPSID_SANDBOX_FEATURE_SEATBELT;

    const uint32_t missing = config.required_features & ~(*features);
    if (missing != 0) {
        if (error) {
            char value[11];
            std::snprintf(value, sizeof(value), "0x%08x", missing);
            *error = std::string("required sandbox features unavailable: ") + value;
        }
        return false;
    }
    return true;
}

} // namespace capsid

#endif // defined(__APPLE__)
