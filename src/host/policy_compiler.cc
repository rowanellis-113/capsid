// Host/App effective-config compiler (M1D). See policy_compiler.h.

#include "host/policy_compiler.h"

#include "host/config.h"
#include "host/json_codec.h"
#include "common/json_escape.h"
#include "common/node_builtin_modules.h"
#include "host/net_target.h"

#include <algorithm>
#include <cctype>
#include <limits>
#include <map>
#include <set>
#include <sstream>

namespace workerlet::host {
namespace {

std::vector<FetchTarget> canonical_fetch_targets(const std::vector<FetchTarget>& targets) {
    std::map<std::string, FetchTarget> merged;
    for (const FetchTarget& target : targets) {
        const auto inserted = merged.emplace(target.host, target);
        FetchTarget& entry = inserted.first->second;
        if (!inserted.second) {
            if (entry.ports.empty() || target.ports.empty()) {
                entry.ports.clear();
            } else {
                entry.ports.reserve(entry.ports.size() + target.ports.size());
                for (const std::uint16_t port : target.ports) {
                    entry.ports.push_back(port);
                }
            }
        }
    }
    std::vector<FetchTarget> result;
    for (auto& item : merged) {
        auto& ports = item.second.ports;
        std::sort(ports.begin(), ports.end());
        ports.erase(std::unique(ports.begin(), ports.end()), ports.end());
        result.push_back(std::move(item.second));
    }
    return result;
}

// Stable non-zero rule id: FNV-1a 32-bit of the normalized rule label, with
// 0 mapped to 1.
std::uint32_t rule_id(const std::string& label) {
    std::uint32_t hash = 2166136261u;
    for (const char c : label) {
        hash ^= static_cast<std::uint8_t>(c);
        hash *= 16777619u;
    }
    return hash == 0 ? 1 : hash;
}

// Lexical path normalization: resolve "." and ".." without touching the
// filesystem; rejects escapes above the root. POSIX paths keep the "/"
// root; on Windows drive-letter absolute paths (C:/..., C:\...) normalize
// to the canonical C:/... form shared with the capability policy.
bool normalize_path(const std::string& path, std::string* out) {
    if (path.empty() || path.size() > 4096) {
        return false;
    }
    std::string root = "/";
    std::size_t begin = 1;
    bool windows_drive = false;
#if defined(_WIN32)
    if (path.size() >= 3 && std::isalpha(static_cast<unsigned char>(path[0])) && path[1] == ':' &&
        (path[2] == '/' || path[2] == '\\')) {
        root.clear();
        root.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(path[0]))));
        root += ":/";
        begin = 3;
        windows_drive = true;
    }
#endif
    if (!windows_drive && path[0] != '/') {
        return false;
    }
    std::vector<std::string> components;
    while (begin <= path.size()) {
        const std::size_t end =
            windows_drive ? path.find_first_of("/\\", begin) : path.find('/', begin);
        const std::size_t component_end = end == std::string::npos ? path.size() : end;
        const std::string component = path.substr(begin, component_end - begin);
        if (component == "..") {
            if (components.empty()) {
                return false; // escapes the root
            }
            components.pop_back();
        } else if (!component.empty() && component != ".") {
            components.push_back(component);
        }
        if (component_end == path.size()) {
            break;
        }
        begin = component_end + 1;
    }
    *out = root;
    for (const std::string& component : components) {
        if (!out->empty() && out->back() != '/') {
            out->push_back('/');
        }
        *out += component;
    }
    if (out->size() > root.size() && out->back() == '/') {
        out->pop_back();
    }
    return true;
}

bool path_within(const std::string& path, const std::string& root) {
    if (path == root) {
        return true;
    }
    return path.size() > root.size() && path.compare(0, root.size(), root) == 0 &&
           path[root.size()] == '/';
}

// Frozen env-pattern grammar: "*", an exact name, or a single trailing
// wildcard ("PREFIX*"). A leading wildcard ("*SUFFIX") is not part of the
// grammar and must be rejected, not interpreted.
bool env_pattern_matches(const std::string& pattern, const std::string& name) {
    if (pattern == "*") {
        return true;
    }
    const std::string::size_type star = pattern.find('*');
    if (star != std::string::npos) {
        if (star != pattern.size() - 1 || pattern.find('*', star + 1) != std::string::npos) {
            return false; // only a single trailing wildcard is valid
        }
        return name.compare(0, pattern.size() - 1, pattern, 0, pattern.size() - 1) == 0;
    }
    return name == pattern;
}

bool valid_env_pattern(const std::string& pattern) {
    if (pattern == "*") {
        return true;
    }
    const std::string::size_type star = pattern.find('*');
    if (star == std::string::npos) {
        return !pattern.empty();
    }
    return star == pattern.size() - 1 && pattern.find('*', star + 1) == std::string::npos;
}

using workerlet::json_escape;

} // namespace

PolicyCompileResult compile_policy(const HostPolicy& host, const AppRequest& app,
                                   const std::vector<EffectiveEnvEntry>& resolved_secrets) {
    PolicyCompileResult result;

    const std::uint32_t default_pool_max =
        host.default_max_workers != 0 ? host.default_max_workers : host.default_workers;
    if (host.max_pool_workers != 0 && default_pool_max > host.max_pool_workers) {
        result.error = "default pool workers exceeds the Host maximum";
        return result;
    }
    if (host.has_default_min_ready && host.max_pool_workers != 0 &&
        host.default_min_ready > host.max_pool_workers) {
        result.error = "default pool minReady exceeds the Host maximum";
        return result;
    }
    if (host.max_idle_timeout_ms != 0 && host.default_idle_timeout_ms > host.max_idle_timeout_ms) {
        result.error = "default pool idleTimeout exceeds the Host maximum";
        return result;
    }
    if (host.has_default_min_ready && default_pool_max != 0 &&
        host.default_min_ready > default_pool_max) {
        result.error = "default pool minReady exceeds maxWorkers";
        return result;
    }
    if (host.has_max_min_ready && host.has_default_min_ready &&
        host.default_min_ready > host.max_min_ready) {
        result.error = "default pool minReady exceeds the Host maximum";
        return result;
    }
    if (host.has_max_min_ready && !host.has_default_min_ready && host.default_workers != 0 &&
        host.default_workers > host.max_min_ready) {
        result.error = "default pool minReady exceeds the Host maximum";
        return result;
    }

    const bool has_app_elastic = app.has_min_ready || app.has_max_workers || app.has_idle_timeout;
    const bool has_host_elastic = host.has_default_min_ready || host.default_max_workers != 0 ||
                                  host.default_idle_timeout_ms != 0;
    if (app.has_workers && has_app_elastic) {
        result.error = "pool.workers cannot be combined with elastic pool fields";
        return result;
    }
    if (app.has_workers) {
        if (app.workers == 0) {
            result.error = "pool must be positive";
            return result;
        }
        if (host.max_pool_workers != 0 && app.workers > host.max_pool_workers) {
            result.error = "pool exceeds the Host maximum";
            return result;
        }
        if (host.has_max_min_ready && app.workers > host.max_min_ready) {
            result.error = "pool minReady exceeds the Host maximum";
            return result;
        }
        if (host.max_workers == 0 || app.workers > host.max_workers) {
            result.error = "pool exceeds the Host worker ceiling";
            return result;
        }
        result.effective.workers = app.workers;
        result.effective.min_ready = app.workers;
        result.effective.idle_timeout_ms = 0;
    } else if (has_app_elastic || has_host_elastic || host.has_max_min_ready) {
        std::uint32_t effective_max = 1;
        if (app.has_max_workers) {
            effective_max = app.max_workers;
        } else if (default_pool_max != 0) {
            effective_max = default_pool_max;
        } else {
            effective_max = app.has_min_ready ? std::max<std::uint32_t>(1U, app.min_ready) : 1U;
            if (host.max_pool_workers != 0 && effective_max > host.max_pool_workers) {
                effective_max = host.max_pool_workers;
            }
        }
        if (effective_max == 0) {
            result.error = "pool must be positive";
            return result;
        }
        if (host.max_pool_workers != 0 && effective_max > host.max_pool_workers) {
            result.error = "pool exceeds the Host maximum";
            return result;
        }
        if (host.max_workers == 0 || effective_max > host.max_workers) {
            result.error = "pool exceeds the Host worker ceiling";
            return result;
        }
        std::uint32_t effective_min = 1;
        if (app.has_min_ready) {
            effective_min = app.min_ready;
        } else if (host.has_default_min_ready) {
            effective_min = host.default_min_ready;
        } else {
            const std::uint32_t fallback_min =
                host.default_workers != 0 ? host.default_workers : 1U;
            effective_min = std::min<std::uint32_t>(fallback_min, effective_max);
            if (host.has_max_min_ready) {
                effective_min = std::min<std::uint32_t>(effective_min, host.max_min_ready);
            }
        }
        if (host.has_max_min_ready && effective_min > host.max_min_ready) {
            result.error = "pool minReady exceeds the Host maximum";
            return result;
        }
        if (effective_min > effective_max) {
            result.error = "pool minReady exceeds maxWorkers";
            return result;
        }
        std::uint64_t effective_idle = 0;
        if (app.has_idle_timeout) {
            effective_idle = app.idle_timeout_ms;
        } else if (effective_min < effective_max) {
            if (host.default_idle_timeout_ms != 0) {
                effective_idle = host.default_idle_timeout_ms;
            } else {
                effective_idle = host.max_idle_timeout_ms != 0
                                     ? std::min<std::uint64_t>(60000ULL, host.max_idle_timeout_ms)
                                     : 60000ULL;
            }
        }
        if (host.max_idle_timeout_ms != 0 && effective_idle > host.max_idle_timeout_ms) {
            result.error = "pool idleTimeout exceeds the Host maximum";
            return result;
        }
        result.effective.workers = effective_max;
        result.effective.min_ready = effective_min;
        result.effective.idle_timeout_ms = effective_idle;
    } else {
        std::uint32_t effective_workers = 1;
        if (host.default_workers != 0) {
            effective_workers = host.default_workers;
        } else if (host.max_pool_workers != 0 && effective_workers > host.max_pool_workers) {
            effective_workers = host.max_pool_workers;
        }
        if (host.has_max_min_ready && effective_workers > host.max_min_ready) {
            result.error = "pool minReady exceeds the Host maximum";
            return result;
        }
        if (host.max_workers == 0 || effective_workers > host.max_workers) {
            result.error = "pool exceeds the Host worker ceiling";
            return result;
        }
        result.effective.workers = effective_workers;
        result.effective.min_ready = effective_workers;
        result.effective.idle_timeout_ms = 0;
    }
    result.effective.strict_sandbox = host.strict_sandbox;

    // Modules: app request must be inside the host allowlist; duplicates
    // in the request reject.
    {
        std::set<std::string> allowed(host.module_allowlist.begin(), host.module_allowlist.end());
        std::set<std::string> requested;
        for (const std::string& module : app.modules) {
            if (!requested.insert(module).second) {
                result.error = "duplicate module request";
                return result;
            }
            if (allowed.find(module) == allowed.end()) {
                result.error = "module not allowed by the Host: " + module;
                return result;
            }
        }
        result.effective.modules.assign(requested.begin(), requested.end());
    }

    // Host env patterns must themselves follow the frozen grammar.
    for (const std::string& pattern : host.env_patterns) {
        if (!valid_env_pattern(pattern)) {
            result.error = "invalid Host env pattern";
            return result;
        }
    }

    std::set<std::string> requested_env_names;
    for (const AppRequest::EnvRequest& request : app.env) {
        if (!requested_env_names.insert(request.name).second) {
            result.error = "duplicate environment request";
            return result;
        }
    }
    if (app.env.size() != resolved_secrets.size()) {
        result.error = "resolved secret set does not match the request";
        return result;
    }
    {
        std::set<std::string> resolved_names;
        for (const EffectiveEnvEntry& entry : resolved_secrets) {
            if (!resolved_names.insert(entry.name).second) {
                result.error = "duplicate resolved secret";
                return result;
            }
            if (requested_env_names.find(entry.name) == requested_env_names.end()) {
                result.error = "resolved secret not requested";
                return result;
            }
        }
        if (resolved_names != requested_env_names) {
            result.error = "resolved secret set is incomplete";
            return result;
        }
    }

    // Env: host pattern must cover each request; denials win.
    for (const AppRequest::EnvRequest& request : app.env) {
        bool covered = false;
        for (const std::string& pattern : host.env_patterns) {
            if (env_pattern_matches(pattern, request.name)) {
                covered = true;
                break;
            }
        }
        for (const std::string& pattern : host.env_deny_patterns) {
            if (env_pattern_matches(pattern, request.name)) {
                covered = false;
                break;
            }
        }
        if (!covered) {
            result.error = "environment variable not covered by the Host";
            return result;
        }
    }

    // fs read: normalized app paths must stay within normalized host
    // roots.
    std::vector<std::string> normalized_roots;
    for (const std::string& root : host.fs_read_roots) {
        std::string normalized_root;
        if (!normalize_path(root, &normalized_root)) {
            result.error = "invalid Host filesystem root";
            return result;
        }
        normalized_roots.push_back(normalized_root);
    }
    std::set<std::string> requested_fs;
    for (const std::string& raw : app.fs_read) {
        if (!requested_fs.insert(raw).second) {
            result.error = "duplicate filesystem request";
            return result;
        }
        std::string normalized;
        if (!normalize_path(raw, &normalized)) {
            result.error = "invalid filesystem read path";
            return result;
        }
        bool within = false;
        for (const std::string& root : normalized_roots) {
            if (path_within(normalized, root)) {
                within = true;
                break;
            }
        }
        if (!within) {
            result.error = "filesystem path outside the Host roots";
            return result;
        }
        result.effective.fs_read.push_back(normalized);
    }
    // fs read denials: normalized deny paths must also stay within the
    // Host roots (a deny outside every root is a no-op and therefore an
    // operator error, not a silent rule), and deny always wins over allow
    // in the Runtime's capability evaluation.
    std::set<std::string> requested_fs_deny;
    for (const std::string& raw : app.fs_read_deny) {
        if (!requested_fs_deny.insert(raw).second) {
            result.error = "duplicate filesystem denial";
            return result;
        }
        std::string normalized;
        if (!normalize_path(raw, &normalized)) {
            result.error = "invalid filesystem deny path";
            return result;
        }
        bool within = false;
        for (const std::string& root : normalized_roots) {
            if (path_within(normalized, root)) {
                within = true;
                break;
            }
        }
        if (!within) {
            result.error = "filesystem deny path outside the Host roots";
            return result;
        }
        result.effective.fs_read_deny.push_back(normalized);
    }

    // Fetch: app host:port must be covered by a host target.
    // Rules are identified by host. Merge the complete port set first, both
    // for coverage and stable ids, so separate host:port entries are equivalent
    // to one entry listing the same ports. An empty port list means any port.
    const std::vector<FetchTarget> requested_fetch = canonical_fetch_targets(app.fetch);
    const std::vector<FetchTarget> allowed_fetch = canonical_fetch_targets(host.fetch_targets);
    for (const FetchTarget& target : requested_fetch) {
        bool covered = false;
        for (const FetchTarget& allowed : allowed_fetch) {
            if (!workerlet::net_host_contained(target.host, allowed.host)) {
                continue;
            }
            if (allowed.ports.empty()) {
                covered = true;
                break;
            }
            // The App's empty port list means ANY port; a Host with a
            // finite port list cannot cover that.
            if (target.ports.empty()) {
                break;
            }
            bool all_covered = true;
            for (const std::uint16_t port : target.ports) {
                if (std::find(allowed.ports.begin(), allowed.ports.end(), port) ==
                    allowed.ports.end()) {
                    all_covered = false;
                    break;
                }
            }
            if (all_covered) {
                covered = true;
                break;
            }
        }
        if (!covered) {
            result.error = "fetch target not covered by the Host";
            return result;
        }
        result.effective.fetch.push_back(target);
    }

    // storage/stdio: exact subset of the Host allowance. The Host's
    // precise namespace/stream sets are the authoritative intersection:
    // every App-requested resource must be contained in the Host set, and
    // the coarse bool flags can never widen a request beyond the sets (a
    // Host with storage_allowed but an empty namespace set allows none).
    if (app.storage && !host.storage_allowed) {
        result.error = "storage not allowed by the Host";
        return result;
    }
    if (app.stdio && !host.stdio_allowed) {
        result.error = "stdio not allowed by the Host";
        return result;
    }
    result.effective.storage = app.storage;
    result.effective.stdio = app.stdio;
    if (app.storage) {
        std::set<std::string> requested_namespaces(app.storage_namespaces.begin(),
                                                   app.storage_namespaces.end());
        if (requested_namespaces.size() != app.storage_namespaces.size()) {
            result.error = "duplicate storage namespace";
            return result;
        }
        const std::set<std::string> allowed(host.storage_namespaces.begin(),
                                            host.storage_namespaces.end());
        for (const std::string& namespace_name : requested_namespaces) {
            if (allowed.find(namespace_name) == allowed.end()) {
                result.error = "storage namespace not allowed by the Host";
                return result;
            }
        }
        result.effective.storage_namespaces.assign(requested_namespaces.begin(),
                                                   requested_namespaces.end());
    }
    if (app.stdio) {
        std::set<std::string> requested_streams(app.stdio_streams.begin(), app.stdio_streams.end());
        if (requested_streams.size() != app.stdio_streams.size()) {
            result.error = "duplicate stdio stream";
            return result;
        }
        const std::set<std::string> allowed(host.stdio_streams.begin(), host.stdio_streams.end());
        for (const std::string& stream : requested_streams) {
            if (allowed.find(stream) == allowed.end()) {
                result.error = "stdio stream not allowed by the Host";
                return result;
            }
        }
        result.effective.stdio_streams.assign(requested_streams.begin(), requested_streams.end());
    }
    if (!app.engine_deny.empty() && !app.module_worker) {
        result.error = "permissions.engine requires workerlet/app-v3";
        return result;
    }
    if (!host.engine_deny.empty() || !app.engine_deny.empty()) {
        std::set<std::string> app_denied;
        for (const std::string& op : app.engine_deny) {
            if (op != "eval" && op != "wasm") {
                result.error = "unsupported engine deny operation";
                return result;
            }
            if (!app_denied.insert(op).second) {
                result.error = "duplicate engine deny operation";
                return result;
            }
        }
        std::set<std::string> effective_denied = app_denied;
        for (const std::string& op : host.engine_deny) {
            if (op != "eval" && op != "wasm") {
                result.error = "unsupported Host engine deny operation";
                return result;
            }
            effective_denied.insert(op);
            // The Host controls both runtimes. An application may restrict
            // itself without changing a trusted Binding's engine policy.
            if (op == "wasm") {
                effective_denied.insert("binding-wasm");
            }
        }
        result.effective.engine_deny.assign(effective_denied.begin(), effective_denied.end());
    }

    // worker/request/resource: app must not exceed host maximums; a Host
    // maximum of 0 means unlimited. Omitted App values (0 or !has_*) inherit
    // Host defaults when configured, else v2 builtin clamped to Host maximums.
    const auto resolve_u64_tier_ex =
        [&](bool app_present, std::uint64_t app_value, bool host_default_present,
            std::uint64_t host_default, std::uint64_t host_max, std::uint64_t builtin_value,
            const char* default_error, const char* max_error, std::uint64_t* out_value) -> bool {
        if (host_max != 0 && host_default > host_max) {
            result.error = default_error;
            return false;
        }
        std::uint64_t effective = 0;
        if (app_present) {
            if (host_max != 0 && app_value > host_max) {
                result.error = max_error;
                return false;
            }
            effective = app_value;
        } else if (host_default_present) {
            effective = host_default;
        } else {
            effective = (host_max != 0 && builtin_value > host_max) ? host_max : builtin_value;
        }
        *out_value = effective;
        return true;
    };
    if (!resolve_u64_tier_ex(
            app.requests_per_worker != 0, app.requests_per_worker,
            host.default_requests_per_worker != 0, host.default_requests_per_worker,
            host.max_requests_per_worker, 64ULL, "default request rate exceeds the Host maximum",
            "request rate exceeds the Host maximum", &result.effective.requests_per_worker)) {
        return result;
    }
    if (result.effective.requests_per_worker >
        static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max())) {
        result.error = "request rate exceeds the worker limit";
        return result;
    }
    if (host.max_request_timeout_ms != 0 &&
        host.default_request_timeout_ms > host.max_request_timeout_ms) {
        result.error = "default request timeout exceeds the Host maximum";
        return result;
    }
    std::uint64_t request_timeout =
        app.request_timeout_ms != 0 ? app.request_timeout_ms : host.default_request_timeout_ms;
    if (request_timeout == 0) {
        // Clamp the 30-second built-in deadline to the Host maximum.
        request_timeout = host.max_request_timeout_ms != 0
                              ? std::min<std::uint64_t>(30000, host.max_request_timeout_ms)
                              : 30000;
    }
    if (request_timeout > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        result.error = "request timeout exceeds the worker limit";
        return result;
    }
    if (host.max_request_timeout_ms != 0 && request_timeout > host.max_request_timeout_ms) {
        result.error = "request timeout exceeds the Host maximum";
        return result;
    }
    result.effective.request_timeout_ms = request_timeout;
    result.effective.module_worker = app.module_worker;
    if (app.module_worker) {
        if (host.has_default_tail_timeout && host.default_tail_timeout_ms > kMaxTailTimeoutMs) {
            result.error = "default request tailTimeout exceeds 30s limit";
            return result;
        }
        if (host.has_max_tail_timeout && host.max_tail_timeout_ms > kMaxTailTimeoutMs) {
            result.error = "maximum request tailTimeout exceeds 30s limit";
            return result;
        }
        if (host.has_max_tail_timeout && host.has_default_tail_timeout &&
            host.default_tail_timeout_ms > host.max_tail_timeout_ms) {
            result.error = "default request tailTimeout exceeds the Host maximum";
            return result;
        }
        const std::uint64_t tail_cap =
            host.has_max_tail_timeout ? host.max_tail_timeout_ms : kMaxTailTimeoutMs;
        std::uint64_t effective_tail = 0;
        if (app.has_tail_timeout) {
            if (app.tail_timeout_ms > kMaxTailTimeoutMs) {
                result.error = "request tailTimeout exceeds 30s limit";
                return result;
            }
            if (app.tail_timeout_ms > tail_cap) {
                result.error = "request tailTimeout exceeds the Host maximum";
                return result;
            }
            effective_tail = app.tail_timeout_ms;
        } else if (host.has_default_tail_timeout) {
            effective_tail = host.default_tail_timeout_ms;
        } else {
            effective_tail = std::min<std::uint64_t>(kMaxTailTimeoutMs, tail_cap);
        }
        result.effective.tail_timeout_ms = static_cast<std::uint32_t>(effective_tail);
        result.effective.max_active_tails = static_cast<std::uint32_t>(std::min<std::uint64_t>(
            std::max<std::uint64_t>(result.effective.requests_per_worker * 2ULL, 16ULL), 1024ULL));

        // Unified env / Binding namespace check (module-worker-runtime.md §2.2).
        std::set<std::string> used_env_names;
        for (const AppRequest::EnvRequest& req : app.env) {
            if (req.name == "__proto__") {
                result.error = "__proto__ is forbidden as an env name";
                return result;
            }
            if (!used_env_names.insert(req.name).second) {
                result.error = "env/binding name collision: " + req.name;
                return result;
            }
        }
        std::vector<AppRequest::BindingEnvRequest> ordered_bindings = app.bindings;
        std::sort(
            ordered_bindings.begin(), ordered_bindings.end(),
            [](const AppRequest::BindingEnvRequest& a, const AppRequest::BindingEnvRequest& b) {
                return a.binding_id < b.binding_id;
            });
        std::set<std::string> seen_binding_ids;
        for (const AppRequest::BindingEnvRequest& binding : ordered_bindings) {
            if (!valid_binding_id(binding.binding_id) ||
                !seen_binding_ids.insert(binding.binding_id).second) {
                result.error = "invalid or duplicate binding id";
                return result;
            }
            std::string effective_name = binding.binding_id;
            if (binding.has_env_name) {
                if (!valid_binding_env_name(binding.env_name)) {
                    result.error = "invalid binding envName";
                    return result;
                }
                effective_name = binding.env_name;
                result.effective.explicit_binding_env_names.emplace_back(binding.binding_id,
                                                                         binding.env_name);
            }
            if (!used_env_names.insert(effective_name).second) {
                result.error = "env/binding name collision: " + effective_name;
                return result;
            }
            result.effective.bindings_env_names.emplace_back(binding.binding_id, effective_name);
        }
        if (result.effective.explicit_binding_env_names.size() >
                kMaxModuleWorkerBindingEnvEntries ||
            module_worker_hello_ext_body_size(result.effective.explicit_binding_env_names) >
                kMaxModuleWorkerHelloExtBytes) {
            result.error = "module worker kHello extension exceeds size limit";
            return result;
        }
    }
    // E-1 admission-queue maximums (§10.3): explicit 0 in app-v2 overrides a
    // non-zero host default. Scale-to-zero v2 pools get builtin cold-start
    // queuing defaults (queueRequests=64, queueTimeout=5s) unless overridden.
    const bool scale_to_zero_queue = result.effective.min_ready == 0;
    if (!resolve_u64_tier_ex(
            app.has_queue_requests, app.queue_requests, host.has_default_queue_requests,
            host.default_queue_requests, host.max_queue_requests,
            scale_to_zero_queue ? 64ULL : 0ULL, "default queue depth exceeds the Host maximum",
            "queue depth exceeds the Host maximum", &result.effective.queue_requests) ||
        !resolve_u64_tier_ex(
            app.queue_timeout_ms != 0, app.queue_timeout_ms, host.default_queue_timeout_ms != 0,
            host.default_queue_timeout_ms, host.max_queue_timeout_ms,
            scale_to_zero_queue ? 5000ULL : 0ULL, "default queue timeout exceeds the Host maximum",
            "queue timeout exceeds the Host maximum", &result.effective.queue_timeout_ms)) {
        return result;
    }
    constexpr std::uint64_t kBuiltinJsHeapBytes = 64ULL * 1024ULL * 1024ULL;
    constexpr std::uint64_t kBuiltinFileDescriptors = 64ULL;
    constexpr std::uint64_t kMinFileDescriptors = 4ULL;
    constexpr std::uint64_t kMaxSpawnJsHeapBytes =
        static_cast<std::uint64_t>(std::numeric_limits<int>::max());
    constexpr std::uint64_t kMaxSpawnFileDescriptors =
        static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max());

    if (host.max_js_heap_bytes != 0 && host.default_js_heap_bytes > host.max_js_heap_bytes) {
        result.error = "default worker jsHeap exceeds the Host maximum";
        return result;
    }
    if (host.max_file_descriptors != 0 &&
        host.default_file_descriptors > host.max_file_descriptors) {
        result.error = "default worker fileDescriptors exceeds the Host maximum";
        return result;
    }
    if (host.max_worker_memory_bytes != 0 &&
        host.default_worker_memory_bytes > host.max_worker_memory_bytes) {
        result.error = "default worker memory exceeds the Host maximum";
        return result;
    }
    if (app.js_heap_bytes != 0 && host.max_js_heap_bytes != 0 &&
        app.js_heap_bytes > host.max_js_heap_bytes) {
        result.error = "worker jsHeap exceeds the Host maximum";
        return result;
    }
    if (app.file_descriptors != 0 && host.max_file_descriptors != 0 &&
        app.file_descriptors > host.max_file_descriptors) {
        result.error = "worker fileDescriptors exceeds the Host maximum";
        return result;
    }
    if (app.memory_bytes != 0 && host.max_worker_memory_bytes != 0 &&
        app.memory_bytes > host.max_worker_memory_bytes) {
        result.error = "worker memory exceeds the Host maximum";
        return result;
    }

    // Resolve jsHeap and fileDescriptors once before launch. Preserve the v2
    // zero sentinel in serialized policy when omitted and the built-in default
    // is unchanged, while validating the resolved numeric value.
    std::uint64_t effective_js_heap = 0;
    std::uint64_t resolved_js_heap = kBuiltinJsHeapBytes;
    if (app.js_heap_bytes != 0) {
        effective_js_heap = app.js_heap_bytes;
        resolved_js_heap = app.js_heap_bytes;
    } else if (host.default_js_heap_bytes != 0) {
        effective_js_heap = host.default_js_heap_bytes;
        resolved_js_heap = host.default_js_heap_bytes;
    } else if (host.max_js_heap_bytes != 0 && host.max_js_heap_bytes < kBuiltinJsHeapBytes) {
        effective_js_heap = host.max_js_heap_bytes;
        resolved_js_heap = host.max_js_heap_bytes;
    }
    if (resolved_js_heap > kMaxSpawnJsHeapBytes) {
        result.error = "worker jsHeap exceeds the spawn ABI limit (INT_MAX)";
        return result;
    }
    result.effective.js_heap_bytes = effective_js_heap;

    std::uint64_t effective_fds = 0;
    std::uint64_t resolved_fds = kBuiltinFileDescriptors;
    if (app.file_descriptors != 0) {
        effective_fds = app.file_descriptors;
        resolved_fds = app.file_descriptors;
    } else if (host.default_file_descriptors != 0) {
        effective_fds = host.default_file_descriptors;
        resolved_fds = host.default_file_descriptors;
    } else if (host.max_file_descriptors != 0 &&
               host.max_file_descriptors < kBuiltinFileDescriptors) {
        effective_fds = host.max_file_descriptors;
        resolved_fds = host.max_file_descriptors;
    }
    if (resolved_fds < kMinFileDescriptors || resolved_fds > kMaxSpawnFileDescriptors) {
        result.error = "worker fileDescriptors must be between 4 and 4294967295";
        return result;
    }
    result.effective.file_descriptors = effective_fds;

    const std::uint64_t base_memory =
        app.memory_bytes != 0
            ? app.memory_bytes
            : (host.default_worker_memory_bytes != 0 ? host.default_worker_memory_bytes
                                                     : host.max_worker_memory_bytes);
    // Keep the whole-worker memory budget independent of jsHeap: when memoryMax
    // is omitted across App, Host defaults, and Host maximums, preserve the
    // unconfigured zero sentinel so cgroup memory.max and Windows Job Object
    // limits do not silently inherit a JS heap ceiling.
    result.effective.memory_bytes = base_memory;
    if (host.max_worker_memory_bytes != 0 &&
        result.effective.memory_bytes > host.max_worker_memory_bytes) {
        result.error = "worker memory exceeds the Host maximum";
        return result;
    }
    result.effective.health_check = app.health_check;
    if (result.effective.memory_bytes != 0 && resolved_js_heap > result.effective.memory_bytes) {
        result.error = "worker memoryMax (" + std::to_string(result.effective.memory_bytes) +
                       " bytes) is below resolved worker jsHeap (" +
                       std::to_string(resolved_js_heap) + " bytes)";
        return result;
    }
    // Canonical fetch ordering.
    std::sort(result.effective.fetch.begin(), result.effective.fetch.end(),
              [](const FetchTarget& a, const FetchTarget& b) { return a.host < b.host; });
    // Canonical fs ordering.
    std::sort(result.effective.fs_read.begin(), result.effective.fs_read.end());
    std::sort(result.effective.fs_read_deny.begin(), result.effective.fs_read_deny.end());

    // Canonical ordering: semantically identical inputs in any order must
    // produce the same effective config, JSON and digests.
    std::vector<AppRequest::EnvRequest> ordered_env = app.env;
    std::sort(ordered_env.begin(), ordered_env.end(),
              [](const AppRequest::EnvRequest& a, const AppRequest::EnvRequest& b) {
                  return a.name < b.name;
              });

    // Env entries with secret resolution: name + source + key id + opaque
    // revision only. The literal/secret values never enter effective.json.
    for (const AppRequest::EnvRequest& request : ordered_env) {
        EffectiveEnvEntry entry;
        entry.name = request.name;
        entry.from_secret = request.from_secret;
        if (request.from_secret) {
            entry.secret_key_id = request.secret_key_id;
            bool found = false;
            for (const EffectiveEnvEntry& resolved : resolved_secrets) {
                if (resolved.name == request.name) {
                    entry.secret_revision = resolved.secret_revision;
                    found = true;
                    break;
                }
            }
            if (!found) {
                result.error = "secret not resolved for the requested name";
                return result;
            }
        } else {
            entry.literal = request.literal;
        }
        result.effective.env.push_back(entry);
    }

    // Compatibility (workerlet/app-v3 ONLY): frozen workerlet/app-v2 never inherits
    // Host defaults.compatibility.* and rejects explicit compatibility fields
    // so app-v2 effective.json and runtime behavior remain strictly unchanged.
    if (!app.module_worker) {
        if (!app.compatibility_date.empty() || app.has_compatibility_flags ||
            !app.compatibility_flags.empty()) {
            result.error =
                "compatibility configuration requires apiVersion \"workerlet/app-v3\" (workerlet/app-v2 "
                "is frozen)";
            return result;
        }
        result.effective.compatibility_date.clear();
        result.effective.compatibility_flags.clear();
        result.effective.nodejs_compat = false;
        result.effective.service_worker_syntax = false;
    } else {
        if (!host.default_compatibility_date.empty() &&
            !workerlet::is_valid_compatibility_date(host.default_compatibility_date)) {
            result.error = "invalid Host default compatibility date";
            return result;
        }
        for (const std::string& flag : host.default_compatibility_flags) {
            if (!workerlet::is_valid_compatibility_flag(flag)) {
                result.error = "invalid Host default compatibility flag";
                return result;
            }
        }
        const std::string effective_date = !app.compatibility_date.empty()
                                               ? app.compatibility_date
                                               : host.default_compatibility_date;
        if (!effective_date.empty() && !workerlet::is_valid_compatibility_date(effective_date)) {
            result.error = "invalid compatibility date";
            return result;
        }
        std::set<std::string> effective_flags;
        // Inherit Host defaults.compatibility.flags ONLY when the App did not
        // declare compatibility.flags (explicit "flags": [] opts out).
        if (!app.has_compatibility_flags) {
            for (const std::string& flag : host.default_compatibility_flags) {
                effective_flags.insert(flag);
            }
        }
        std::set<std::string> seen_app_flags;
        for (const std::string& flag : app.compatibility_flags) {
            if (!workerlet::is_valid_compatibility_flag(flag)) {
                result.error = "unknown compatibility flag";
                return result;
            }
            if (!seen_app_flags.insert(flag).second) {
                result.error = "duplicate compatibility flag";
                return result;
            }
            effective_flags.insert(flag);
        }
        if (host.has_allowed_compatibility_flags) {
            for (const std::string& flag : effective_flags) {
                if (std::find(host.allowed_compatibility_flags.begin(),
                              host.allowed_compatibility_flags.end(),
                              flag) == host.allowed_compatibility_flags.end()) {
                    result.error = "compatibility flag denied by Host policy";
                    return result;
                }
            }
        }
        result.effective.compatibility_date = effective_date;
        result.effective.compatibility_flags.assign(effective_flags.begin(), effective_flags.end());
        result.effective.nodejs_compat =
            effective_flags.count(std::string(workerlet::kCompatFlagNodejsCompat)) != 0;
        result.effective.service_worker_syntax =
            effective_flags.count(std::string(workerlet::kCompatFlagServiceWorkerSyntax)) != 0;
    }

    // Rule ids: stable per normalized rule, unique, for every category.
    std::set<std::uint32_t> seen;
    const auto add_rule = [&](const std::string& label) -> bool {
        const std::uint32_t id = rule_id(label);
        if (!seen.insert(id).second) {
            result.error = "rule id collision";
            return false;
        }
        result.effective.rule_ids.push_back({id, label});
        return true;
    };
    for (const std::string& module : result.effective.modules) {
        if (!add_rule("module:" + module)) {
            return result;
        }
    }
    for (EffectiveEnvEntry& entry : result.effective.env) {
        const std::string label = std::string("env:") + entry.name + ":" +
                                  (entry.from_secret ? "secret:" + entry.secret_key_id : "literal");
        const std::uint32_t id = rule_id(label);
        if (!seen.insert(id).second) {
            result.error = "rule id collision";
            return result;
        }
        entry.rule_id = id;
        result.effective.rule_ids.push_back({id, label});
    }
    for (const std::string& path : result.effective.fs_read) {
        if (!add_rule("fs:" + path)) {
            return result;
        }
        result.effective.fs_rule_ids.push_back(rule_id("fs:" + path));
    }
    for (const std::string& path : result.effective.fs_read_deny) {
        // Distinct label namespace from allow rules: an allow and a deny on
        // the same path must each keep a unique id, and the Runtime applies
        // the deny before the allow regardless of path specificity.
        if (!add_rule("fs-deny:" + path)) {
            return result;
        }
        result.effective.fs_deny_rule_ids.push_back(rule_id("fs-deny:" + path));
    }
    for (const FetchTarget& target : result.effective.fetch) {
        if (!add_rule("fetch:" + target.host)) {
            return result;
        }
        result.effective.fetch_rule_ids.push_back(rule_id("fetch:" + target.host));
    }
    for (const std::string& namespace_name : result.effective.storage_namespaces) {
        if (!add_rule("storage:" + namespace_name)) {
            return result;
        }
        result.effective.storage_rule_ids.push_back(rule_id("storage:" + namespace_name));
    }
    for (const std::string& stream : result.effective.stdio_streams) {
        if (!add_rule("stdio:" + stream)) {
            return result;
        }
        result.effective.stdio_rule_ids.push_back(rule_id("stdio:" + stream));
    }
    for (const std::string& op : result.effective.engine_deny) {
        if (!add_rule("engine-deny:" + op)) {
            return result;
        }
        result.effective.engine_deny_rule_ids.push_back(rule_id("engine-deny:" + op));
    }
    if (!add_rule("worker")) {
        return result;
    }
    if (!add_rule("isolation")) {
        return result;
    }

    // Canonical effective.json (no secret values) + digests. rule_ids are
    // sorted by id so the reverse lookup is order-independent.
    std::sort(result.effective.rule_ids.begin(), result.effective.rule_ids.end(),
              [](const std::pair<std::uint32_t, std::string>& a,
                 const std::pair<std::uint32_t, std::string>& b) { return a.first < b.first; });
    std::ostringstream json;
    json << "{\"modules\":[";
    for (std::size_t index = 0; index < result.effective.modules.size(); ++index) {
        if (index > 0) {
            json << ',';
        }
        json << '"' << json_escape(result.effective.modules[index]) << '"';
    }
    json << "],\"env\":[";
    for (std::size_t index = 0; index < result.effective.env.size(); ++index) {
        const EffectiveEnvEntry& entry = result.effective.env[index];
        if (index > 0) {
            json << ',';
        }
        json << "{\"name\":\"" << json_escape(entry.name) << "\",\"source\":\"";
        if (entry.from_secret) {
            json << "secret\",\"secretKeyId\":\"" << json_escape(entry.secret_key_id)
                 << "\",\"revision\":\"" << json_escape(entry.secret_revision) << '"';
        } else {
            json << "literal\"";
        }
        json << ",\"ruleId\":" << entry.rule_id << '}';
    }
    std::map<std::string, std::uint32_t> id_by_label;
    for (const std::pair<std::uint32_t, std::string>& pair : result.effective.rule_ids) {
        id_by_label[pair.second] = pair.first;
    }
    json << "],\"fsRead\":[";
    for (std::size_t index = 0; index < result.effective.fs_read.size(); ++index) {
        if (index > 0) {
            json << ',';
        }
        const std::map<std::string, std::uint32_t>::const_iterator id =
            id_by_label.find("fs:" + result.effective.fs_read[index]);
        if (id == id_by_label.end()) {
            result.error = "missing fs rule id";
            return result;
        }
        json << "{\"path\":\"" << json_escape(result.effective.fs_read[index])
             << "\",\"ruleId\":" << id->second << '}';
    }
    json << "],\"fsDeny\":[";
    for (std::size_t index = 0; index < result.effective.fs_read_deny.size(); ++index) {
        if (index > 0) {
            json << ',';
        }
        const std::map<std::string, std::uint32_t>::const_iterator id =
            id_by_label.find("fs-deny:" + result.effective.fs_read_deny[index]);
        if (id == id_by_label.end()) {
            result.error = "missing fs deny rule id";
            return result;
        }
        json << "{\"path\":\"" << json_escape(result.effective.fs_read_deny[index])
             << "\",\"ruleId\":" << id->second << '}';
    }
    json << "],\"fetch\":[";
    for (std::size_t index = 0; index < result.effective.fetch.size(); ++index) {
        if (index > 0) {
            json << ',';
        }
        const std::map<std::string, std::uint32_t>::const_iterator id =
            id_by_label.find("fetch:" + result.effective.fetch[index].host);
        if (id == id_by_label.end()) {
            result.error = "missing fetch rule id";
            return result;
        }
        json << "{\"host\":\"" << json_escape(result.effective.fetch[index].host)
             << "\",\"ports\":[";
        const std::vector<std::uint16_t>& ports = result.effective.fetch[index].ports;
        for (std::size_t port_index = 0; port_index < ports.size(); ++port_index) {
            if (port_index > 0) {
                json << ',';
            }
            json << ports[port_index];
        }
        json << "],\"ruleId\":" << id->second << "}";
    }
    json << "],\"storage\":" << (result.effective.storage ? "true" : "false")
         << ",\"storageNamespaces\":[";
    for (std::size_t index = 0; index < result.effective.storage_namespaces.size(); ++index) {
        if (index > 0) {
            json << ',';
        }
        json << '"' << json_escape(result.effective.storage_namespaces[index]) << '"';
    }
    json << "],\"stdio\":" << (result.effective.stdio ? "true" : "false") << ",\"stdioStreams\":[";
    for (std::size_t index = 0; index < result.effective.stdio_streams.size(); ++index) {
        if (index > 0) {
            json << ',';
        }
        json << '"' << json_escape(result.effective.stdio_streams[index]) << '"';
    }
    json << "],\"requestsPerWorker\":" << result.effective.requests_per_worker;
    if (result.effective.request_timeout_ms != 0) {
        json << ",\"requestTimeoutMs\":" << result.effective.request_timeout_ms;
    }
    json << ",\"queueRequests\":" << result.effective.queue_requests
         << ",\"queueTimeoutMs\":" << result.effective.queue_timeout_ms
         << ",\"memoryBytes\":" << result.effective.memory_bytes
         << ",\"jsHeapBytes\":" << result.effective.js_heap_bytes
         << ",\"fileDescriptors\":" << result.effective.file_descriptors
         << ",\"workers\":" << result.effective.workers
         << ",\"minReady\":" << result.effective.min_ready;
    if (result.effective.idle_timeout_ms != 0) {
        json << ",\"idleTimeoutMs\":" << result.effective.idle_timeout_ms;
    }
    json << ",\"strictSandbox\":" << (result.effective.strict_sandbox ? "true" : "false");
    if (result.effective.health_check.configured) {
        json << ",\"healthCheck\":{\"path\":\"" << json_escape(result.effective.health_check.path)
             << "\",\"timeoutMs\":" << result.effective.health_check.timeout_ms << '}';
    }
    if (result.effective.module_worker) {
        json << ",\"tailTimeoutMs\":" << result.effective.tail_timeout_ms
             << ",\"bindingsEnvNames\":{";
        for (std::size_t index = 0; index < result.effective.bindings_env_names.size(); ++index) {
            if (index > 0) {
                json << ',';
            }
            json << '"' << json_escape(result.effective.bindings_env_names[index].first) << "\":\""
                 << json_escape(result.effective.bindings_env_names[index].second) << '"';
        }
        json << '}';
    }
    if (!result.effective.engine_deny.empty()) {
        json << ",\"engineDeny\":[";
        for (std::size_t index = 0; index < result.effective.engine_deny.size(); ++index) {
            if (index > 0) {
                json << ',';
            }
            const std::map<std::string, std::uint32_t>::const_iterator id =
                id_by_label.find("engine-deny:" + result.effective.engine_deny[index]);
            if (id == id_by_label.end()) {
                result.error = "missing engine deny rule id";
                return result;
            }
            json << "{\"operation\":\"" << json_escape(result.effective.engine_deny[index])
                 << "\",\"ruleId\":" << id->second << '}';
        }
        json << ']';
    }
    if (!result.effective.compatibility_date.empty() ||
        !result.effective.compatibility_flags.empty()) {
        json << ",\"compatibility\":{";
        bool need_comma = false;
        if (!result.effective.compatibility_date.empty()) {
            json << "\"date\":\"" << json_escape(result.effective.compatibility_date) << '"';
            need_comma = true;
        }
        if (!result.effective.compatibility_flags.empty()) {
            if (need_comma) {
                json << ',';
            }
            json << "\"flags\":[";
            for (std::size_t index = 0; index < result.effective.compatibility_flags.size();
                 ++index) {
                if (index > 0) {
                    json << ',';
                }
                json << '"' << json_escape(result.effective.compatibility_flags[index]) << '"';
            }
            json << ']';
        }
        json << '}';
    }
    json << "}";
    result.effective.effective_json = json.str();

    // App digest: the normalized request the operator approved.
    std::ostringstream app_stream;
    for (const std::string& module : app.modules) {
        app_stream << "m:" << module << ';';
    }
    for (const AppRequest::EnvRequest& entry : app.env) {
        app_stream << "e:" << entry.name << ':'
                   << (entry.from_secret ? "s:" + entry.secret_key_id : "l:" + entry.literal)
                   << ';';
    }
    for (const std::string& path : app.fs_read) {
        app_stream << "f:" << path << ';';
    }
    for (const std::string& path : app.fs_read_deny) {
        app_stream << "fd:" << path << ';';
    }
    for (const FetchTarget& target : requested_fetch) {
        app_stream << "t:" << target.host << ':';
        for (const std::uint16_t port : target.ports) {
            app_stream << port << ',';
        }
        app_stream << ';';
    }
    app_stream << "storage:" << (app.storage ? 1 : 0) << ':';
    for (const std::string& namespace_name : app.storage_namespaces) {
        app_stream << namespace_name << ',';
    }
    app_stream << ";stdio:" << (app.stdio ? 1 : 0) << ':';
    for (const std::string& stream : app.stdio_streams) {
        app_stream << stream << ',';
    }
    app_stream << ";rps:" << app.requests_per_worker;
    if (app.request_timeout_ms != 0) {
        app_stream << ";timeout:" << app.request_timeout_ms;
    }
    app_stream << ";v2:1;workers:" << (app.has_workers ? app.workers : 0)
               << ";hasMin:" << (app.has_min_ready ? 1 : 0) << ";min:" << app.min_ready
               << ";hasMax:" << (app.has_max_workers ? 1 : 0) << ";max:" << app.max_workers
               << ";hasIdle:" << (app.has_idle_timeout ? 1 : 0) << ";idleMs:" << app.idle_timeout_ms
               << ";hasQreq:" << (app.has_queue_requests ? 1 : 0);
    app_stream << ";qreq:" << app.queue_requests << ";qtimeout:" << app.queue_timeout_ms
               << ";mem:" << app.memory_bytes << ";heap:" << app.js_heap_bytes
               << ";fds:" << app.file_descriptors;
    if (app.health_check.configured) {
        app_stream << ";hc:" << app.health_check.path << ':' << app.health_check.timeout_ms;
    }
    if (app.module_worker) {
        app_stream << ";v3:1;hasTailTimeout:" << (app.has_tail_timeout ? 1 : 0)
                   << ";tailTimeoutMs:" << (app.has_tail_timeout ? app.tail_timeout_ms : 0)
                   << ";bindingEnvNames:";
        for (const std::pair<std::string, std::string>& entry :
             result.effective.explicit_binding_env_names) {
            app_stream << entry.first << '=' << entry.second << ',';
        }
        if (!app.engine_deny.empty()) {
            std::vector<std::string> sorted_engine_deny = app.engine_deny;
            std::sort(sorted_engine_deny.begin(), sorted_engine_deny.end());
            app_stream << ";engineDeny:";
            for (const std::string& op : sorted_engine_deny) {
                app_stream << op << ',';
            }
        }
        if (!app.compatibility_date.empty() || !app.compatibility_flags.empty() ||
            app.has_compatibility_flags) {
            app_stream << ";compatDate:" << app.compatibility_date
                       << ";hasCompatFlags:" << (app.has_compatibility_flags ? 1 : 0)
                       << ";compatFlags:";
            std::vector<std::string> sorted_flags = app.compatibility_flags;
            std::sort(sorted_flags.begin(), sorted_flags.end());
            for (const std::string& flag : sorted_flags) {
                app_stream << flag << ',';
            }
        }
    }
    result.effective.app_config_digest = sha256_raw_hex(app_stream.str());
    result.effective.effective_digest = sha256_raw_hex(result.effective.effective_json);

    result.ok = true;
    return result;
}

void RuntimePolicy::apply(workerlet_worker_config* config) const {
    config->capability_policy = &capability;
    // A null egress policy keeps the Runtime's deny-all default for empty
    // fetch sets; an empty-but-present policy must never be confused with
    // "no policy" (see the managed builder's net_policy note).
    config->egress_policy = has_egress ? &egress : nullptr;
}

bool build_runtime_policy(const EffectiveConfig& effective,
                          const std::vector<std::pair<std::string, std::string>>& env_values,
                          RuntimePolicy* out, std::string* error) {
    // Two-phase descriptor build: every owning vector is fully populated
    // before any pointer into it is taken. A c_str() taken after one
    // push_back and read after a later push_back dangles when the vector
    // reallocates (the double-env RED test caught exactly this
    // heap-use-after-free under ASan).
    out->module_names.clear();
    out->module_names.reserve(effective.modules.size());
    for (const std::string& module : effective.modules) {
        out->module_names.push_back(module);
    }
    out->rule_resources.clear();
    out->rule_resources.reserve(effective.env.size() + effective.fs_read.size() +
                                effective.fs_read_deny.size() +
                                effective.storage_namespaces.size() +
                                effective.stdio_streams.size() + effective.engine_deny.size());
    for (const EffectiveEnvEntry& entry : effective.env) {
        out->rule_resources.push_back(entry.name);
    }
    for (const std::string& path : effective.fs_read) {
        out->rule_resources.push_back(path);
    }
    for (const std::string& path : effective.fs_read_deny) {
        out->rule_resources.push_back(path);
    }
    for (const std::string& namespace_name : effective.storage_namespaces) {
        out->rule_resources.push_back(namespace_name);
    }
    for (const std::string& stream : effective.stdio_streams) {
        out->rule_resources.push_back(stream);
    }
    for (const std::string& op : effective.engine_deny) {
        out->rule_resources.push_back(op);
    }
    out->rules.clear();
    out->rules.reserve(out->rule_resources.size());
    std::size_t resource_index = 0;
    for (const EffectiveEnvEntry& entry : effective.env) {
        // The policy compiler assigns a stable non-zero rule id per entry;
        // the Runtime rejects a zero or duplicate id across the policy.
        if (entry.rule_id == 0) {
            *error = "missing env rule id";
            return false;
        }
        workerlet_permission_rule rule;
        workerlet_permission_rule_init(&rule);
        rule.permission = WORKERLET_PERMISSION_ENV;
        rule.action = WORKERLET_PERMISSION_ALLOW;
        rule.resource = out->rule_resources[resource_index].c_str();
        rule.rule_id = entry.rule_id;
        ++resource_index;
        out->rules.push_back(rule);
    }
    for (std::size_t index = 0; index < effective.fs_read.size(); ++index) {
        const std::uint32_t rule_id =
            index < effective.fs_rule_ids.size() ? effective.fs_rule_ids[index] : 0;
        if (rule_id == 0) {
            *error = "missing fs rule id";
            return false;
        }
        workerlet_permission_rule rule;
        workerlet_permission_rule_init(&rule);
        rule.permission = WORKERLET_PERMISSION_READ;
        rule.action = WORKERLET_PERMISSION_ALLOW;
        rule.resource = out->rule_resources[resource_index].c_str();
        rule.rule_id = rule_id;
        ++resource_index;
        out->rules.push_back(rule);
    }
    for (std::size_t index = 0; index < effective.fs_read_deny.size(); ++index) {
        const std::uint32_t rule_id =
            index < effective.fs_deny_rule_ids.size() ? effective.fs_deny_rule_ids[index] : 0;
        if (rule_id == 0) {
            *error = "missing fs deny rule id";
            return false;
        }
        workerlet_permission_rule rule;
        workerlet_permission_rule_init(&rule);
        rule.permission = WORKERLET_PERMISSION_READ;
        rule.action = WORKERLET_PERMISSION_DENY;
        rule.resource = out->rule_resources[resource_index].c_str();
        rule.rule_id = rule_id;
        ++resource_index;
        out->rules.push_back(rule);
    }
    // Storage namespaces and stdio streams are exact-match resources: the
    // Runtime module gates on WORKERLET_PERMISSION_STORAGE/STDIO with the
    // verbatim namespace/stream name. Each rule carries the compiler's
    // stable unique id, exactly like env/fs/fetch.
    for (std::size_t index = 0; index < effective.storage_namespaces.size(); ++index) {
        const std::uint32_t rule_id =
            index < effective.storage_rule_ids.size() ? effective.storage_rule_ids[index] : 0;
        if (rule_id == 0) {
            *error = "missing storage rule id";
            return false;
        }
        workerlet_permission_rule rule;
        workerlet_permission_rule_init(&rule);
        rule.permission = WORKERLET_PERMISSION_STORAGE;
        rule.action = WORKERLET_PERMISSION_ALLOW;
        rule.resource = out->rule_resources[resource_index].c_str();
        rule.rule_id = rule_id;
        ++resource_index;
        out->rules.push_back(rule);
    }
    for (std::size_t index = 0; index < effective.stdio_streams.size(); ++index) {
        const std::uint32_t rule_id =
            index < effective.stdio_rule_ids.size() ? effective.stdio_rule_ids[index] : 0;
        if (rule_id == 0) {
            *error = "missing stdio rule id";
            return false;
        }
        workerlet_permission_rule rule;
        workerlet_permission_rule_init(&rule);
        rule.permission = WORKERLET_PERMISSION_STDIO;
        rule.action = WORKERLET_PERMISSION_ALLOW;
        rule.resource = out->rule_resources[resource_index].c_str();
        rule.rule_id = rule_id;
        ++resource_index;
        out->rules.push_back(rule);
    }
    for (std::size_t index = 0; index < effective.engine_deny.size(); ++index) {
        const std::uint32_t rule_id = index < effective.engine_deny_rule_ids.size()
                                          ? effective.engine_deny_rule_ids[index]
                                          : 0;
        if (rule_id == 0) {
            *error = "missing engine deny rule id";
            return false;
        }
        workerlet_permission_rule rule;
        workerlet_permission_rule_init(&rule);
        rule.permission = WORKERLET_PERMISSION_ENGINE;
        rule.action = WORKERLET_PERMISSION_DENY;
        rule.resource = out->rule_resources[resource_index].c_str();
        rule.rule_id = rule_id;
        ++resource_index;
        out->rules.push_back(rule);
    }
    // Fetch is NOT a WORKERLET_PERMISSION_NET rule: the Runtime rejects
    // resource-carrying NET rules and requires the network policy to live
    // in the egress policy (config.egress_policy). Targets and rules are
    // again populated in two phases. Explicit rule ids are left zero so
    // the ABI assigns index + 1: a host, expanded to several port rules,
    // must not repeat one explicit id (the Runtime rejects duplicates).
    out->egress_targets.clear();
    out->egress_rules.clear();
    out->has_egress = !effective.fetch.empty();
    std::size_t egress_rule_count = 0;
    for (const FetchTarget& target : effective.fetch) {
        egress_rule_count += target.ports.empty() ? 1 : target.ports.size();
    }
    out->egress_targets.reserve(effective.fetch.size());
    out->egress_rules.reserve(egress_rule_count);
    for (const FetchTarget& target : effective.fetch) {
        out->egress_targets.push_back(target.host);
    }
    for (std::size_t index = 0; index < effective.fetch.size(); ++index) {
        const FetchTarget& target = effective.fetch[index];
        if (target.ports.empty()) {
            workerlet_egress_rule rule;
            workerlet_egress_rule_init(&rule);
            rule.action = WORKERLET_EGRESS_ALLOW;
            rule.target = out->egress_targets[index].c_str();
            rule.port_start = 0; // any port
            rule.port_end = 0;
            rule.rule_id = 0;
            out->egress_rules.push_back(rule);
        } else {
            for (const std::uint16_t port : target.ports) {
                workerlet_egress_rule rule;
                workerlet_egress_rule_init(&rule);
                rule.action = WORKERLET_EGRESS_ALLOW;
                rule.target = out->egress_targets[index].c_str();
                rule.port_start = port;
                rule.port_end = port;
                rule.rule_id = 0;
                out->egress_rules.push_back(rule);
            }
        }
    }
    workerlet_egress_policy_init(&out->egress);
    out->egress.default_action = WORKERLET_EGRESS_DENY;
    out->egress.rules = out->egress_rules.empty() ? nullptr : out->egress_rules.data();
    out->egress.rule_count = static_cast<std::uint32_t>(out->egress_rules.size());

    out->env_values = env_values;
    out->env_entries.clear();
    out->env_entries.reserve(out->env_values.size());
    // Entry pointers reference the policy's own copy, not the caller's
    // vector: on the local-workerlet.json path the caller's env_values dies
    // when load_local_workerlet_policy returns, long before the spawn.
    for (const std::pair<std::string, std::string>& entry : out->env_values) {
        workerlet_env_entry env_entry;
        workerlet_env_entry_init(&env_entry);
        env_entry.name = entry.first.c_str();
        env_entry.value = entry.second.c_str();
        out->env_entries.push_back(env_entry);
    }
    // The capability table wants const char* pointers, which must point
    // into this policy's own storage; module_names is stable here (the
    // two-phase build never touches it after this point).
    out->module_pointers.clear();
    out->module_pointers.reserve(out->module_names.size());
    for (const std::string& module : out->module_names) {
        out->module_pointers.push_back(module.c_str());
    }
    workerlet_capability_policy_init(&out->capability);
    out->capability.allowed_modules =
        out->module_pointers.empty() ? nullptr : out->module_pointers.data();
    out->capability.allowed_module_count = static_cast<std::uint32_t>(out->module_names.size());
    out->capability.rules = out->rules.empty() ? nullptr : out->rules.data();
    out->capability.rule_count = static_cast<std::uint32_t>(out->rules.size());
    out->capability.env_entries = out->env_entries.empty() ? nullptr : out->env_entries.data();
    out->capability.env_entry_count = static_cast<std::uint32_t>(out->env_entries.size());
    // Without this the worker's egress check consults a default-constructed
    // (deny-all) net policy whenever a capability policy is present — which
    // is always the case in managed mode — so every fetch was rejected.
    // nullptr keeps the deny-all fail-closed default for empty fetch sets.
    out->capability.net_policy = out->has_egress ? &out->egress : nullptr;
    return true;
}

} // namespace workerlet::host
