#ifndef WORKERLET_COMMON_NODE_BUILTIN_MODULES_H
#define WORKERLET_COMMON_NODE_BUILTIN_MODULES_H

#include <cstddef>
#include <cstring>
#include <string>
#if __cplusplus >= 201703L || (defined(_MSVC_LANG) && _MSVC_LANG >= 201703L)
#include <string_view>
#endif

namespace workerlet {

enum class NodeBuiltinKind {
    kNotNodeBuiltin = 0,
    kSupported = 1,
    kUnsupported = 2,
};

// Supported v0.7.0 node:* modules (canonical "node:<name>" form, sorted).
static const char* const kSupportedNodeBuiltinModules[] = {
    "node:assert",
    "node:assert/strict",
    "node:async_hooks",
    "node:buffer",
    "node:console",
    "node:constants",
    "node:crypto",
    "node:diagnostics_channel",
    "node:events",
    "node:module",
    "node:net",
    "node:os",
    "node:path",
    "node:path/posix",
    "node:path/win32",
    "node:perf_hooks",
    "node:process",
    "node:querystring",
    "node:stream",
    "node:stream/consumers",
    "node:stream/promises",
    "node:stream/web",
    "node:string_decoder",
    "node:timers",
    "node:timers/promises",
    "node:tty",
    "node:url",
    "node:util",
    "node:util/types",
    "node:zlib",
};

// Standard Node.js built-in modules recognized for module.isBuiltin() and
// bare-specifier normalization, but fail-closed in workerlet v0.7.0 with
// ERR_UNSUPPORTED_NODE_MODULE (or returning undefined in process.getBuiltinModule).
static const char* const kUnsupportedNodeBuiltinModules[] = {
    "node:_http_agent",
    "node:_http_client",
    "node:_http_common",
    "node:_http_incoming",
    "node:_http_outgoing",
    "node:_http_server",
    "node:_stream_duplex",
    "node:_stream_passthrough",
    "node:_stream_readable",
    "node:_stream_transform",
    "node:_stream_wrap",
    "node:_stream_writable",
    "node:_tls_common",
    "node:_tls_wrap",
    "node:child_process",
    "node:cluster",
    "node:dgram",
    "node:dns",
    "node:dns/promises",
    "node:domain",
    "node:fs",
    "node:fs/promises",
    "node:http",
    "node:http2",
    "node:https",
    "node:inspector",
    "node:inspector/promises",
    "node:punycode",
    "node:readline",
    "node:readline/promises",
    "node:repl",
    "node:sea",
    "node:sqlite",
    "node:sys",
    "node:test",
    "node:tls",
    "node:trace_events",
    "node:v8",
    "node:vm",
    "node:wasi",
    "node:worker_threads",
};

inline bool is_supported_node_canonical(const std::string& canonical) {
    for (const char* item : kSupportedNodeBuiltinModules) {
        if (canonical == item) {
            return true;
        }
    }
    return false;
}

inline bool is_unsupported_node_canonical(const std::string& canonical) {
    for (const char* item : kUnsupportedNodeBuiltinModules) {
        if (canonical == item) {
            return true;
        }
    }
    return false;
}

// Canonicalizes a Node.js built-in module specifier ("crypto" or "node:crypto")
// to its canonical "node:<name>" form. Unknown "node:*" specifiers also classify
// as kUnsupported so callers can reject them deterministically when nodejs_compat
// is enabled.
inline NodeBuiltinKind classify_node_builtin_specifier(const std::string& specifier,
                                                       std::string* canonical_out = nullptr) {
    if (specifier.empty()) {
        return NodeBuiltinKind::kNotNodeBuiltin;
    }
    const bool has_prefix = specifier.size() > 5 && specifier.compare(0, 5, "node:") == 0;
    std::string candidate;
    if (has_prefix) {
        candidate = specifier;
    } else {
        candidate.reserve(5 + specifier.size());
        candidate.append("node:");
        candidate.append(specifier);
    }
    if (is_supported_node_canonical(candidate)) {
        if (canonical_out) {
            *canonical_out = std::move(candidate);
        }
        return NodeBuiltinKind::kSupported;
    }
    if (is_unsupported_node_canonical(candidate) || has_prefix) {
        if (canonical_out) {
            *canonical_out = std::move(candidate);
        }
        return NodeBuiltinKind::kUnsupported;
    }
    return NodeBuiltinKind::kNotNodeBuiltin;
}

inline bool is_standard_node_builtin(const std::string& specifier) {
    if (specifier.empty()) {
        return false;
    }
    std::string candidate;
    if (specifier.size() > 5 && specifier.compare(0, 5, "node:") == 0) {
        candidate = specifier;
    } else {
        candidate.reserve(5 + specifier.size());
        candidate.append("node:");
        candidate.append(specifier);
    }
    return is_supported_node_canonical(candidate) || is_unsupported_node_canonical(candidate);
}

// Supported compatibility flags in workerlet/app-v3 & workerlet/host-v2.
static const char kCompatFlagNodejsCompat[] = "nodejs_compat";
static const char kCompatFlagServiceWorkerSyntax[] = "service_worker_syntax";
// Maximum supported compatibility.date for workerlet v0.7.0.
static const char kMaxCompatibilityDate[] = "2030-12-31";

inline bool is_valid_compatibility_flag(const char* data, std::size_t len) {
    if (!data)
        return false;
    const std::size_t n1 = sizeof(kCompatFlagNodejsCompat) - 1;
    const std::size_t n2 = sizeof(kCompatFlagServiceWorkerSyntax) - 1;
    return (len == n1 && std::memcmp(data, kCompatFlagNodejsCompat, n1) == 0) ||
           (len == n2 && std::memcmp(data, kCompatFlagServiceWorkerSyntax, n2) == 0);
}

inline bool is_valid_compatibility_flag(const std::string& flag) {
    return is_valid_compatibility_flag(flag.data(), flag.size());
}

inline bool is_valid_compatibility_date(const char* data, std::size_t len) {
    if (!data || len != 10 || data[4] != '-' || data[7] != '-') {
        return false;
    }
    for (std::size_t i = 0; i < 10; ++i) {
        if (i == 4 || i == 7) {
            continue;
        }
        if (data[i] < '0' || data[i] > '9') {
            return false;
        }
    }
    const int year =
        (data[0] - '0') * 1000 + (data[1] - '0') * 100 + (data[2] - '0') * 10 + (data[3] - '0');
    const int month = (data[5] - '0') * 10 + (data[6] - '0');
    const int day = (data[8] - '0') * 10 + (data[9] - '0');
    if (year < 2020 || month < 1 || month > 12 || day < 1) {
        return false;
    }
    static const int kDaysInMonth[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int max_day = kDaysInMonth[month - 1];
    if (month == 2 && ((year % 4 == 0 && year % 100 != 0) || (year % 400 == 0))) {
        max_day = 29;
    }
    if (day > max_day) {
        return false;
    }
    return std::memcmp(data, kMaxCompatibilityDate, 10) <= 0;
}

inline bool is_valid_compatibility_date(const std::string& date) {
    return is_valid_compatibility_date(date.data(), date.size());
}

#if __cplusplus >= 201703L || (defined(_MSVC_LANG) && _MSVC_LANG >= 201703L)
inline bool is_valid_compatibility_flag(std::string_view flag) {
    return is_valid_compatibility_flag(flag.data(), flag.size());
}

inline bool is_valid_compatibility_date(std::string_view date) {
    return is_valid_compatibility_date(date.data(), date.size());
}
#endif

} // namespace workerlet

#endif // WORKERLET_COMMON_NODE_BUILTIN_MODULES_H
