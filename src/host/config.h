#ifndef WORKERLET_HOST_CONFIG_H
#define WORKERLET_HOST_CONFIG_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace workerlet::host {

// Defined in policy_compiler.h; declared here so the parse boundary below
// can reference it without pulling the policy compiler into the schema.
struct AppRequest;
struct FetchTarget;

// Config v2 unified outbound target grammar: <host>[:<p1>[,<p2>...]] where
// <host> is "*", a DNS hostname, a leading-*. wildcard DNS hostname, an IPv4
// address or IPv4/CIDR, or a bracketed IPv6 literal with optional /prefix.
bool parse_outbound_target_text(std::string_view text, FetchTarget* out);

// Config v2 listener publicOrigin parser: "http://<authority>" or
// "https://<authority>" where authority is validated by is_valid_public_authority.
bool parse_public_origin(std::string_view text, std::string* scheme_out,
                         std::string* authority_out);

// Raw host.json / workerlet.json resource limits. The byte limit is inclusive
// and applies before parsing. JSON nesting counts the root value as depth 1.
inline constexpr std::size_t kMaxConfigBytes = 1024U * 1024U;
inline constexpr std::size_t kMaxConfigNesting = 64U;
// Fixed pools create one process and one reactor per member. Keep out-of-range
// or impractical configurations from reaching allocation/spawn loops while
// retaining a wide range for large benchmark and deployment hosts.
inline constexpr std::uint32_t kMaxStaticPoolWorkers = 4096U;

// Binding v1 artifact limits (docs/design/bindings-v1.md §2.1/§2.3):
// manifest.json, index.js and one binding's opaque config member.
inline constexpr std::size_t kMaxBindingManifestBytes = 1024U * 1024U;
inline constexpr std::size_t kMaxBindingSourceBytes = 16U * 1024U * 1024U;
inline constexpr std::size_t kMaxBindingGenerationSourceBytes = 64U * 1024U * 1024U;
inline constexpr std::size_t kMaxBindingConfigBytes = 256U * 1024U;

// Native Module Worker (workerlet/app-v3) limits (docs/design/runtime/module-worker-runtime.md §2.1/§5.2):
inline constexpr std::uint64_t kMaxTailTimeoutMs = 30000ULL;
inline constexpr std::size_t kMaxModuleWorkerHelloExtBytes = 8192U;
inline constexpr std::size_t kMaxModuleWorkerBindingEnvEntries = 64U;

enum class ConfigDocument {
    kHost,
    kApplication,
};

enum class ConfigErrorCode {
    kNone,
    kInvalidJson,
    kDuplicateKey,
    kUnknownField,
    kInvalidValue,
    kResourceLimit,
};

struct ConfigError {
    ConfigErrorCode code = ConfigErrorCode::kNone;
    std::string path;
    std::string message;
};

struct ConfigValidationResult {
    bool ok = false;
    ConfigError error;
};

// Pure, fail-closed validation boundary. On success, error must be empty and
// carry kNone. On failure, path is an RFC 6901 JSON Pointer to the rejected
// value and message is safe for an operator-facing diagnostic.
ConfigValidationResult validate_config_json(ConfigDocument document, std::string_view json);

// Binding manifest validation (docs/design/bindings-v1.md §2.2/§4.1):
// the workerlet/binding-v1 document with fixed sandbox profiles, the build's
// grantable module set, typed net/fs/env/stdio permissions and the
// profile-permission consistency rule. The byte limit (kMaxBindingManifest
// bytes) applies before parsing, matching the registry scan limit.
ConfigValidationResult validate_binding_manifest(std::string_view json);

// Binding ID grammar: exactly [a-z][a-z0-9-]{0,62}, 1..63 bytes (§2.1).
// Shared by the configuration schema (bindings map keys) and the
// bindingsRoot scanner (package directory names).
bool valid_binding_id(std::string_view value);
bool valid_binding_env_name(std::string_view value);

// Tenant ID grammar: [a-z0-9][a-z0-9._-]{0,62} (matching application IDs).
inline bool valid_tenant_id(std::string_view value) {
    if (value.empty() || value.size() > 63) {
        return false;
    }
    const unsigned char first = static_cast<unsigned char>(value.front());
    if (!((first >= 'a' && first <= 'z') || (first >= '0' && first <= '9'))) {
        return false;
    }
    for (const char c : value) {
        const unsigned char ch = static_cast<unsigned char>(c);
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' ||
              ch == '-')) {
            return false;
        }
    }
    return true;
}

// Secret key ID grammar: [A-Za-z0-9._-], no empty component, 1..256 bytes (pure ASCII).
inline bool valid_secret_key_id_ascii(std::string_view value) {
    if (value.empty() || value.size() > 256 || value.front() == '.' || value.back() == '.' ||
        value.find("..") != std::string_view::npos) {
        return false;
    }
    for (const char c : value) {
        const bool alnum =
            (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        if (!alnum && c != '.' && c != '_' && c != '-') {
            return false;
        }
    }
    return true;
}

// Generation/SHA-256 digest grammar: "sha256:" + 64 lowercase hex digits.
inline bool valid_sha256_id(std::string_view value) {
    if (value.size() != 71 || value.substr(0, 7) != "sha256:") {
        return false;
    }
    for (const char c : value.substr(7)) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
    }
    return true;
}

// Parses workerlet.json (workerlet/app-v2 or workerlet/app-v3) into AppRequest.
// The schema boundary (validate_config_json) runs first in the deploy
// pipeline; this parse maps the schema's fields onto the request and stays
// fail-closed on any shape it cannot map. Shared with LocalDevHost so local
// and managed modes enforce one document grammar.
bool parse_app_request(const std::vector<std::uint8_t>& bytes, AppRequest* app, std::string* error);

// Shared byte-size and duration grammars (worker.memoryMax, request
// timeouts, pool.queueTimeout). Exported for the local-workerlet.json data
// planes so both modes reject the same malformed values.
bool parse_size_bytes(const std::string& text, std::uint64_t* out);
bool parse_duration_ms(const std::string& text, std::uint64_t* out);

} // namespace workerlet::host

#endif
