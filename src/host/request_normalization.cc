// Request normalization: builds the complete worker-observable request
// identity from an already parsed HTTP/1 request.
//
// This boundary validates URL/header semantics, routes the App, and strips
// unsafe fields. It deliberately does not decide HTTP framing or
// reinterpret Content-Length/Transfer-Encoding: Beast is the sole framing
// authority before this function, so Transfer-Encoding is removed only
// because it is hop-by-hop, and duplicate Content-Length fields pass
// through untouched.
//
// v1 accepts only origin-form ASCII targets and ASCII DNS/IPv4-style
// authorities with an optional decimal port in [1, 65535]. Query bytes are
// validated and copied without decode/re-encode. On failure the request is
// empty; on success every returned string is owned.

#include "host/request_normalization.h"

#include "host/ws_codec.h"
#include "net_target.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace capsid::host {
namespace {

using ErrorCode = RequestNormalizationErrorCode;

void set_error(RequestNormalizationError& error, ErrorCode code, std::string path,
               std::string message) {
    error.code = code;
    error.path = std::move(path);
    error.message = std::move(message);
}

// Hand-written ASCII checks: locale-independent.
bool ascii_digit(char c) { return c >= '0' && c <= '9'; }
bool ascii_hex(char c) {
    return ascii_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}
bool ascii_lower(char c) { return c >= 'a' && c <= 'z'; }
char ascii_lower_char(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}
// RFC 7230 token characters (256-byte LUT for hot header validation).
bool token_char(char c) {
    static constexpr std::uint8_t kTokenTable[256] = {
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 1, 0, 1, 1, 1, 1, 1, 0, 0, 1, 1, 0, 1, 1, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
        0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
        1, 1, 1, 1, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
        1, 1, 1, 1, 1, 1, 1, 0, 1, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    };
    return kTokenTable[static_cast<unsigned char>(c)] != 0;
}

// App IDs: [a-z0-9][a-z0-9._-]{0,62}.
bool valid_application_id(std::string_view value) {
    if (value.empty() || value.size() > 63) {
        return false;
    }
    if (!(ascii_lower(value[0]) || ascii_digit(value[0]))) {
        return false;
    }
    for (const char c : value) {
        if (!(ascii_lower(c) || ascii_digit(c) || c == '.' || c == '_' || c == '-')) {
            return false;
        }
    }
    return true;
}

// DNS label: [a-z0-9-]+, no leading or trailing hyphen.
// DNS label: [a-z0-9-]+, at most 63 bytes, no leading or trailing hyphen.
bool valid_label(std::string_view label) {
    if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-') {
        return false;
    }
    for (const char c : label) {
        if (!(ascii_lower(c) || ascii_digit(c) || c == '-')) {
            return false;
        }
    }
    return true;
}

struct ParsedAuthority {
    std::string host; // lowercase
    std::optional<std::uint16_t> port;
};

bool parse_authority_port(std::string_view port_part, std::optional<std::uint16_t>* out) {
    // A colon demands a non-empty decimal port in [1, 65535].
    if (port_part.empty() || port_part.size() > 5 || out == nullptr) {
        return false;
    }
    std::uint32_t port = 0;
    for (const char c : port_part) {
        if (!ascii_digit(c)) {
            return false;
        }
        port = port * 10 + static_cast<std::uint32_t>(c - '0');
    }
    if (port == 0 || port > 65535) {
        return false;
    }
    *out = static_cast<std::uint16_t>(port);
    return true;
}

// Validates `host[:port]` without allocating when `out == nullptr`, or when
// `canonical_view_out != nullptr` and `value` is already canonical lowercase
// DNS/IPv4 with no leading-zero port.
bool validate_or_parse_authority(std::string_view value, bool allow_ipv6,
                                 std::string_view* canonical_view_out, ParsedAuthority* out) {
    if (value.empty() || value.size() > kMaxPublicAuthorityBytes) {
        return false;
    }
    if (value.front() == '[') {
        if (!allow_ipv6) {
            return false;
        }
        const std::size_t close = value.find(']');
        if (close == std::string_view::npos || close <= 1) {
            return false;
        }
        const std::string_view ip_part = value.substr(1, close - 1);
        if (ip_part.find('/') != std::string_view::npos ||
            ip_part.find('%') != std::string_view::npos) {
            return false;
        }
        capsid::CanonicalNetHost net_host;
        if (!capsid::parse_net_host(std::string(ip_part), &net_host) ||
            net_host.kind != capsid::CanonicalNetHost::kIpv6Cidr || net_host.prefix_len != 128) {
            return false;
        }
        std::optional<std::uint16_t> port;
        if (close + 1 < value.size()) {
            if (value[close + 1] != ':') {
                return false;
            }
            if (!parse_authority_port(value.substr(close + 2), &port)) {
                return false;
            }
        }
        if (out != nullptr) {
            out->host = "[" + net_host.canonical + "]";
            out->port = port;
        }
        return true;
    }

    const std::size_t colon = value.find(':');
    const std::string_view host_part = value.substr(0, colon);
    const bool has_port = colon != std::string_view::npos;
    const std::string_view port_part = has_port ? value.substr(colon + 1) : std::string_view();

    // DNS total-length limit applies to the hostname only.
    if (host_part.empty() || host_part.size() > 253) {
        return false;
    }
    bool has_upper = false;
    std::size_t label_len = 0;
    char label_first = 0;
    char label_last = 0;
    for (const char c : host_part) {
        if (c == '.') {
            if (label_len == 0 || label_len > 63 || label_first == '-' || label_last == '-') {
                return false;
            }
            label_len = 0;
            continue;
        }
        if (c >= 'A' && c <= 'Z') {
            has_upper = true;
        } else if (!(ascii_lower(c) || ascii_digit(c) || c == '-')) {
            return false;
        }
        if (label_len == 0) {
            label_first = c;
        }
        label_last = c;
        ++label_len;
    }
    if (label_len == 0 || label_len > 63 || label_first == '-' || label_last == '-') {
        return false;
    }

    std::optional<std::uint16_t> port;
    if (has_port && !parse_authority_port(port_part, &port)) {
        return false;
    }
    if (canonical_view_out != nullptr && !has_upper && (!has_port || port_part[0] != '0')) {
        *canonical_view_out = value;
        return true;
    }
    if (out != nullptr) {
        out->host.resize(host_part.size());
        for (std::size_t i = 0; i < host_part.size(); ++i) {
            out->host[i] = ascii_lower_char(host_part[i]);
        }
        out->port = port;
    }
    return true;
}

bool parse_authority(std::string_view value, ParsedAuthority* out, bool allow_ipv6 = false) {
    return validate_or_parse_authority(value, allow_ipv6, nullptr, out);
}

static bool validate_policy(const RequestRoutingPolicy& policy, RequestNormalizationError& error) {
    if (policy.public_scheme != "http" && policy.public_scheme != "https") {
        set_error(error, ErrorCode::kInvalidListenerPolicy, "/listener/publicScheme",
                  "public scheme must be exactly http or https");
        return false;
    }
    // An explicit switch keeps an invalid routing-mode enum from falling
    // into a routing branch (which would also bypass the trust check).
    switch (policy.mode) {
    case RequestRoutingMode::kSubdomain: {
        if (policy.subdomain_suffix.empty() || policy.subdomain_suffix.front() != '.') {
            set_error(error, ErrorCode::kInvalidListenerPolicy, "/listener/routing/suffix",
                      "subdomain suffix must start with a dot");
            return false;
        }
        if (policy.subdomain_suffix.find(':') != std::string_view::npos) {
            set_error(error, ErrorCode::kInvalidListenerPolicy, "/listener/routing/suffix",
                      "subdomain suffix must not contain a port");
            return false;
        }
        std::string suffix;
        suffix.reserve(policy.subdomain_suffix.size() - 1);
        for (const char c : policy.subdomain_suffix.substr(1)) {
            suffix.push_back(ascii_lower_char(c));
        }
        std::size_t start = 0;
        while (start <= suffix.size()) {
            const std::size_t dot = suffix.find('.', start);
            const std::size_t end = dot == std::string::npos ? suffix.size() : dot;
            if (!valid_label(std::string_view(suffix).substr(start, end - start))) {
                set_error(error, ErrorCode::kInvalidListenerPolicy, "/listener/routing/suffix",
                          "subdomain suffix is not a valid domain");
                return false;
            }
            if (dot == std::string::npos) {
                break;
            }
            start = dot + 1;
        }
        return true;
    }
    case RequestRoutingMode::kPath:
    case RequestRoutingMode::kHeader: {
        ParsedAuthority parsed;
        if (policy.public_authority.empty() ||
            !parse_authority(policy.public_authority, &parsed, /*allow_ipv6=*/true)) {
            set_error(error, ErrorCode::kInvalidListenerPolicy, "/listener/publicAuthority",
                      "public authority must be host[:port]");
            return false;
        }
        if (policy.mode == RequestRoutingMode::kHeader) {
            if (!policy.trusted_header_routing) {
                set_error(error, ErrorCode::kUntrustedHeaderRouting, "/listener/routing/mode",
                          "header routing requires a trusted listener");
                return false;
            }
            if (policy.routing_header.empty()) {
                set_error(error, ErrorCode::kInvalidListenerPolicy, "/listener/routing/header",
                          "header routing requires a non-empty header name");
                return false;
            }
            for (const char c : policy.routing_header) {
                if (!token_char(c)) {
                    set_error(error, ErrorCode::kInvalidListenerPolicy, "/listener/routing/header",
                              "routing header name is not a valid HTTP token");
                    return false;
                }
            }
        }
        return true;
    }
    case RequestRoutingMode::kSingle: {
        if (!valid_application_id(policy.single_application)) {
            set_error(error, ErrorCode::kInvalidListenerPolicy,
                      "/listener/routing/singleApplication",
                      "single routing mode requires a valid application id");
            return false;
        }
        if (!policy.public_authority.empty()) {
            ParsedAuthority parsed;
            if (!parse_authority(policy.public_authority, &parsed, /*allow_ipv6=*/true)) {
                set_error(error, ErrorCode::kInvalidListenerPolicy, "/listener/publicAuthority",
                          "public authority must be host[:port]");
                return false;
            }
        }
        return true;
    }
    }
    set_error(error, ErrorCode::kInvalidListenerPolicy, "/listener/routing/mode",
              "unknown routing mode");
    return false;
}

// Origin-form target validation. The query is opaque: percent escapes must
// be well-formed, but encoded slashes and dot segments are only rejected in
// the path.
bool validate_target(std::string_view target, RequestNormalizationError& error) {
    if (target.size() > kMaxPublicRequestTargetBytes) {
        set_error(error, ErrorCode::kResourceLimit, "/target",
                  "request target exceeds the size limit");
        return false;
    }
    if (target.empty() || target.front() != '/') {
        set_error(error, ErrorCode::kInvalidTarget, "/target",
                  "only origin-form request targets are accepted");
        return false;
    }
    std::size_t query_pos = std::string_view::npos;
    bool has_percent = false;
    bool path_has_percent = false;
    bool path_has_dot = false;
    for (std::size_t index = 0; index < target.size(); ++index) {
        const char c = target[index];
        const unsigned char ch = static_cast<unsigned char>(c);
        if (ch >= 0x80 || ch < 0x21 || ch == 0x7f) {
            set_error(error, ErrorCode::kInvalidTarget, "/target",
                      "request target contains a space, control or "
                      "non-ASCII byte");
            return false;
        }
        if (c == '\\' || c == '#') {
            set_error(error, ErrorCode::kInvalidTarget, "/target",
                      "request target contains a forbidden byte");
            return false;
        }
        if (c == '?' && query_pos == std::string_view::npos) {
            query_pos = index;
        } else if (c == '%') {
            has_percent = true;
            if (query_pos == std::string_view::npos) {
                path_has_percent = true;
            }
        } else if (c == '.' && query_pos == std::string_view::npos) {
            path_has_dot = true;
        }
    }

    auto hex_value = [](char c) noexcept -> int {
        if (c >= '0' && c <= '9') {
            return c - '0';
        }
        if (c >= 'a' && c <= 'f') {
            return c - 'a' + 10;
        }
        return c - 'A' + 10;
    };

    const std::string_view path = target.substr(0, query_pos);
    if (has_percent) {
        for (std::size_t index = 0; index < target.size(); ++index) {
            if (target[index] == '%') {
                if (index + 2 >= target.size() || !ascii_hex(target[index + 1]) ||
                    !ascii_hex(target[index + 2])) {
                    set_error(error, ErrorCode::kInvalidTarget, "/target",
                              "request target has a malformed percent escape");
                    return false;
                }
            }
        }
        if (path_has_percent) {
            for (std::size_t index = 0; index + 2 < path.size(); ++index) {
                if (path[index] != '%') {
                    continue;
                }
                const unsigned char byte = static_cast<unsigned char>(
                    (hex_value(path[index + 1]) << 4) | hex_value(path[index + 2]));
                if (byte == '/' || byte == '\\') {
                    set_error(error, ErrorCode::kInvalidTarget, "/target",
                              "request path contains an encoded slash");
                    return false;
                }
            }
        }
    }

    if (!path_has_dot && !path_has_percent) {
        return true;
    }

    // Dot segments: raw or percent-encoded "." / ".." in the path.
    // Any percent-encoded segment decoding to "." (1 byte) or ".." (2 bytes)
    // has encoded length at most 6 ("%2e%2e"), so decoding never needs a heap
    // allocation.
    std::size_t start = 0;
    while (start <= path.size()) {
        const std::size_t slash = path.find('/', start);
        const std::size_t end = slash == std::string_view::npos ? path.size() : slash;
        const std::string_view segment = path.substr(start, end - start);
        if (segment == "." || segment == "..") {
            set_error(error, ErrorCode::kInvalidTarget, "/target",
                      "request path contains a dot segment");
            return false;
        }
        if (path_has_percent && segment.size() <= 6) {
            char decoded[6];
            std::size_t decoded_len = 0;
            for (std::size_t index = 0; index < segment.size(); ++index) {
                if (segment[index] == '%' && index + 2 < segment.size()) {
                    decoded[decoded_len++] = static_cast<char>(
                        (hex_value(segment[index + 1]) << 4) | hex_value(segment[index + 2]));
                    index += 2;
                } else {
                    decoded[decoded_len++] = segment[index];
                }
            }
            const std::string_view decoded_sv(decoded, decoded_len);
            if (decoded_sv == "." || decoded_sv == "..") {
                set_error(error, ErrorCode::kInvalidTarget, "/target",
                          "request path contains an encoded dot segment");
                return false;
            }
        }
        if (slash == std::string_view::npos) {
            break;
        }
        start = slash + 1;
    }
    return true;
}

// Fixed hop-by-hop and forwarding field names (lowercase).
bool name_iequals(std::string_view name, std::string_view lower);
bool name_iequals_anycase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (ascii_lower_char(a[i]) != ascii_lower_char(b[i])) {
            return false;
        }
    }
    return true;
}
bool name_iprefix(std::string_view name, std::string_view lower_prefix) {
    if (name.size() < lower_prefix.size()) {
        return false;
    }
    for (size_t i = 0; i < lower_prefix.size(); ++i) {
        if (ascii_lower_char(name[i]) != lower_prefix[i]) {
            return false;
        }
    }
    return true;
}
bool is_stripped_hop_or_forwarding_icase(char first_lower, std::string_view name) {
    switch (first_lower) {
    case 'f':
        return name_iequals(name, "forwarded");
    case 'k':
        return name_iequals(name, "keep-alive");
    case 'p':
        return name_iequals(name, "proxy-connection");
    case 't':
        return name_iequals(name, "te") || name_iequals(name, "trailer") ||
               name_iequals(name, "transfer-encoding");
    case 'u':
        return name_iequals(name, "upgrade");
    case 'x':
        return name_iequals(name, "x-real-ip") || name_iprefix(name, "x-forwarded-");
    default:
        return false;
    }
}
std::string to_ascii_lower_string(std::string_view value) {
    std::string out(value);
    for (char& ch : out) {
        ch = ascii_lower_char(ch);
    }
    return out;
}
bool is_canonical_prevalidated_authority(std::string_view authority) {
    if (authority.empty() || authority.front() == '[') {
        return false;
    }
    const std::size_t colon = authority.find(':');
    if (colon != std::string_view::npos &&
        (colon + 1 >= authority.size() || authority[colon + 1] == '0')) {
        return false;
    }
    for (const char ch : authority) {
        if (ch >= 'A' && ch <= 'Z') {
            return false;
        }
    }
    return true;
}

} // namespace

bool is_valid_public_authority(std::string_view value) {
    ParsedAuthority parsed;
    return parse_authority(value, &parsed, /*allow_ipv6=*/true);
}

// Exported policy validation with an optional error slot. The listener
// adapter (PR-09b) uses this before binding so startup fails closed on a
// malformed policy; callers that only want the boolean may pass null.
bool is_valid_routing_policy(const RequestRoutingPolicy& policy, RequestNormalizationError* error) {
    RequestNormalizationError local;
    if (error == nullptr) {
        error = &local;
    }
    return validate_policy(policy, *error);
}

namespace {

bool name_iequals(std::string_view name, std::string_view lower) {
    if (name.size() != lower.size()) {
        return false;
    }
    for (size_t i = 0; i < name.size(); ++i) {
        if (ascii_lower_char(name[i]) != lower[i]) {
            return false;
        }
    }
    return true;
}

bool header_value_has_token(std::string_view value, std::string_view token) {
    // RFC 9110 token list semantics: comma-separated, OWS-tolerant.
    size_t pos = 0;
    while (pos <= value.size()) {
        const size_t comma = value.find(',', pos);
        const std::string_view item = value.substr(
            pos, comma == std::string_view::npos ? std::string_view::npos : comma - pos);
        size_t b = 0;
        size_t e = item.size();
        while (b < e && (item[b] == ' ' || item[b] == '\t')) {
            ++b;
        }
        while (e > b && (item[e - 1] == ' ' || item[e - 1] == '\t')) {
            --e;
        }
        if (e - b == token.size()) {
            bool equal = true;
            for (size_t i = 0; i < token.size(); ++i) {
                if (ascii_lower_char(item[b + i]) != ascii_lower_char(token[i])) {
                    equal = false;
                    break;
                }
            }
            if (equal) {
                return true;
            }
        }
        if (comma == std::string_view::npos) {
            break;
        }
        pos = comma + 1;
    }
    return false;
}

bool header_equals_token(std::string_view value, std::string_view token) {
    if (value.size() != token.size()) {
        return false;
    }
    for (size_t i = 0; i < value.size(); ++i) {
        if (ascii_lower_char(value[i]) != ascii_lower_char(token[i])) {
            return false;
        }
    }
    return true;
}

} // namespace

WebSocketUpgradeCheck check_websocket_upgrade(const std::vector<PublicRequestHeaderView>& views,
                                              std::string_view method, unsigned http_version) {
    bool websocket = false;
    for (const auto& view : views) {
        if (name_iequals(view.name, "upgrade") && header_value_has_token(view.value, "websocket"))
            websocket = true;
    }
    if (!websocket)
        return WebSocketUpgradeCheck::kNone;
    if (method != "GET" || http_version < 11)
        return WebSocketUpgradeCheck::kBadHandshake;

    const auto trim = [](std::string_view value) {
        while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
            value.remove_prefix(1);
        while (!value.empty() && (value.back() == ' ' || value.back() == '\t'))
            value.remove_suffix(1);
        return value;
    };
    const auto tokens = [&](std::string_view value, std::set<std::string_view>* unique,
                            bool allow_version) {
        for (;;) {
            const size_t comma = value.find(',');
            const std::string_view item = trim(value.substr(0, comma));
            if (item.empty())
                return false;
            size_t slash = std::string_view::npos;
            for (size_t i = 0; i < item.size(); ++i) {
                if (token_char(item[i]))
                    continue;
                if (!allow_version || item[i] != '/' || slash != std::string_view::npos || i == 0 ||
                    i + 1 == item.size())
                    return false;
                slash = i;
            }
            if (unique && !unique->insert(item).second)
                return false;
            if (comma == std::string_view::npos)
                return true;
            value.remove_prefix(comma + 1);
        }
    };
    bool connection_upgrade = false;
    const PublicRequestHeaderView* key = nullptr;
    const PublicRequestHeaderView* version = nullptr;
    std::set<std::string_view> protocols;
    for (const PublicRequestHeaderView& view : views) {
        if (name_iequals(view.name, "connection")) {
            if (!tokens(view.value, nullptr, false))
                return WebSocketUpgradeCheck::kBadHandshake;
            connection_upgrade |= header_value_has_token(view.value, "upgrade");
        } else if (name_iequals(view.name, "upgrade")) {
            if (!tokens(view.value, nullptr, true))
                return WebSocketUpgradeCheck::kBadHandshake;
        } else if (name_iequals(view.name, "sec-websocket-key")) {
            if (key != nullptr) {
                return WebSocketUpgradeCheck::kBadKey; // duplicated
            }
            key = &view;
        } else if (name_iequals(view.name, "sec-websocket-version")) {
            if (version != nullptr) {
                return WebSocketUpgradeCheck::kUnsupportedVersion;
            }
            version = &view;
        } else if (name_iequals(view.name, "sec-websocket-protocol")) {
            if (!tokens(view.value, &protocols, false))
                return WebSocketUpgradeCheck::kBadHandshake;
        }
    }
    if (!connection_upgrade)
        return WebSocketUpgradeCheck::kBadHandshake;
    if (version == nullptr || !header_equals_token(trim(version->value), "13")) {
        return WebSocketUpgradeCheck::kUnsupportedVersion;
    }
    if (key == nullptr || !capsid::host::ws::validate_client_key(std::string(trim(key->value)))) {
        return WebSocketUpgradeCheck::kBadKey;
    }
    return WebSocketUpgradeCheck::kValid;
}

WebSocketUpgradeRejection websocket_upgrade_rejection(WebSocketUpgradeCheck check) {
    switch (check) {
    case WebSocketUpgradeCheck::kBadKey:
        return {400, "invalid Sec-WebSocket-Key"};
    case WebSocketUpgradeCheck::kBadHandshake:
        return {400, "invalid WebSocket handshake"};
    case WebSocketUpgradeCheck::kUnsupportedVersion:
        return {426, "unsupported Sec-WebSocket-Version"};
    case WebSocketUpgradeCheck::kValid:
    case WebSocketUpgradeCheck::kNone:
        return {};
    }
    return {400, "invalid WebSocket handshake"};
}

template <typename ReserveHeadersFn, typename EmitHeaderFn>
static bool
normalize_public_request_core(const RequestRoutingPolicy& policy, std::string_view target,
                              std::span<const PublicRequestHeaderView> headers,
                              bool policy_prevalidated, std::string* application_out,
                              std::string* url_out, ReserveHeadersFn&& reserve_headers,
                              EmitHeaderFn&& emit_header, RequestNormalizationError* error_out) {
    application_out->clear();
    url_out->clear();
    *error_out = {};

    // Resource limits first: header count and total header bytes.
    if (headers.size() > kMaxPublicRequestHeaderFields) {
        set_error(*error_out, ErrorCode::kResourceLimit, "/headers",
                  "too many request header fields");
        return false;
    }
    std::size_t total_bytes = 0;
    for (const PublicRequestHeaderView& header : headers) {
        total_bytes += header.name.size() + header.value.size();
    }
    if (total_bytes > kMaxPublicRequestHeaderBytes) {
        set_error(*error_out, ErrorCode::kResourceLimit, "/headers",
                  "request header bytes exceed the limit");
        return false;
    }

    if (!policy_prevalidated && !validate_policy(policy, *error_out)) {
        return false;
    }
    if (!validate_target(target, *error_out)) {
        return false;
    }

    const std::string_view routing_header = (policy.mode == RequestRoutingMode::kHeader)
                                                ? policy.routing_header
                                                : std::string_view("capsid-app");

    // Header syntax validation and collection. Header-value errors point at
    // the header index; missing/duplicate control fields point at their name.
    std::optional<std::size_t> host_index;
    std::optional<std::size_t> capsid_app_index;
    std::size_t capsid_app_count = 0;
    std::size_t known_removed = 0;
    std::size_t removed_bytes = 0;
    std::uint64_t removed_mask[2] = {0, 0};
    auto mark_removed = [&removed_mask, &known_removed, &removed_bytes, &headers](std::size_t idx) {
        removed_mask[idx >> 6] |= (std::uint64_t{1} << (idx & 63));
        ++known_removed;
        removed_bytes += headers[idx].name.size() + headers[idx].value.size();
    };
    const bool check_custom_routing = policy.mode == RequestRoutingMode::kHeader;
    const char routing_header_first =
        routing_header.empty() ? '\0' : ascii_lower_char(routing_header[0]);
    constexpr std::size_t kInlineNominatedCap = 16;
    std::string_view inline_nominated[kInlineNominatedCap];
    std::size_t inline_nominated_count = 0;
    std::vector<std::string_view> overflow_nominated;
    for (std::size_t index = 0; index < headers.size(); ++index) {
        const PublicRequestHeaderView& header = headers[index];
        if (header.name.empty()) {
            set_error(*error_out, ErrorCode::kInvalidHeader, "/headers/" + std::to_string(index),
                      "header name must not be empty");
            return false;
        }
        for (const char c : header.name) {
            if (!token_char(c)) {
                set_error(*error_out, ErrorCode::kInvalidHeader,
                          "/headers/" + std::to_string(index), "header name is not a valid token");
                return false;
            }
        }
        for (const unsigned char c : header.value) {
            if (static_cast<unsigned char>(c - 0x20u) > 0x5eu && c != '\t') {
                set_error(*error_out, ErrorCode::kInvalidHeader,
                          "/headers/" + std::to_string(index),
                          "header value contains a forbidden byte");
                return false;
            }
        }
        const char first_lower = ascii_lower_char(header.name[0]);
        if (first_lower == 'h' && name_iequals(header.name, "host")) {
            if (host_index.has_value()) {
                set_error(*error_out, ErrorCode::kInvalidHeader, "/headers/host",
                          "duplicate Host header");
                return false;
            }
            host_index = index;
            mark_removed(index);
        } else if (first_lower == routing_header_first &&
                   (check_custom_routing ? name_iequals_anycase(header.name, routing_header)
                                         : name_iequals(header.name, "capsid-app"))) {
            // Cardinality is enforced only by header routing; path and
            // subdomain routes strip every Capsid-App field unconditionally.
            if (!capsid_app_index.has_value()) {
                capsid_app_index = index;
            }
            ++capsid_app_count;
            mark_removed(index);
        } else if (first_lower == 'c' && name_iequals(header.name, "connection")) {
            mark_removed(index);
            // Parse Connection tokens: comma-separated, non-empty tokens.
            std::size_t start = 0;
            while (start <= header.value.size()) {
                while (start < header.value.size() &&
                       (header.value[start] == ' ' || header.value[start] == '\t')) {
                    ++start;
                }
                std::size_t end = header.value.find(',', start);
                if (end == std::string_view::npos) {
                    end = header.value.size();
                }
                std::size_t token_end = end;
                while (token_end > start && (header.value[token_end - 1] == ' ' ||
                                             header.value[token_end - 1] == '\t')) {
                    --token_end;
                }
                const std::string_view token = header.value.substr(start, token_end - start);
                if (token.empty()) {
                    set_error(*error_out, ErrorCode::kInvalidHeader,
                              "/headers/" + std::to_string(index),
                              "Connection header contains an empty token");
                    return false;
                }
                for (const char c : token) {
                    if (!token_char(c)) {
                        set_error(*error_out, ErrorCode::kInvalidHeader,
                                  "/headers/" + std::to_string(index),
                                  "Connection header contains an invalid token");
                        return false;
                    }
                }
                if (inline_nominated_count < kInlineNominatedCap) {
                    inline_nominated[inline_nominated_count++] = token;
                } else {
                    overflow_nominated.push_back(token);
                }
                if (end == header.value.size()) {
                    break;
                }
                start = end + 1;
            }
        } else if ((check_custom_routing && first_lower == 'c' &&
                    name_iequals(header.name, "capsid-app")) ||
                   is_stripped_hop_or_forwarding_icase(first_lower, header.name)) {
            mark_removed(index);
        }
    }

    // Exactly one Host is required for every routing mode.
    if (!host_index.has_value()) {
        set_error(*error_out, ErrorCode::kInvalidHeader, "/headers/host",
                  "Host header is required");
        return false;
    }
    const std::string_view raw_host_header = headers[*host_index].value;
    const bool allow_ipv6_host = policy.mode != RequestRoutingMode::kSubdomain;
    const bool need_parsed_host = policy.mode == RequestRoutingMode::kSubdomain;
    const bool need_host_authority_view =
        policy.mode == RequestRoutingMode::kSingle && policy.public_authority.empty();
    ParsedAuthority host_authority;
    std::string_view canonical_host_view;
    bool host_ok = false;
    if (need_parsed_host) {
        host_ok = parse_authority(raw_host_header, &host_authority, allow_ipv6_host);
    } else if (need_host_authority_view) {
        host_ok = validate_or_parse_authority(raw_host_header, allow_ipv6_host,
                                              &canonical_host_view, &host_authority);
    } else {
        host_ok = validate_or_parse_authority(raw_host_header, allow_ipv6_host, nullptr, nullptr);
    }
    if (!host_ok) {
        set_error(*error_out, ErrorCode::kInvalidAuthority,
                  "/headers/" + std::to_string(*host_index),
                  "Host header is not a valid authority");
        return false;
    }

    if (policy.mode == RequestRoutingMode::kSubdomain) {
        // The hostname must end with the (dot-prefixed) suffix and carry
        // exactly one App label before it.
        std::string suffix;
        suffix.reserve(policy.subdomain_suffix.size());
        for (const char c : policy.subdomain_suffix) {
            suffix.push_back(ascii_lower_char(c));
        }
        const std::string_view suffix_domain = std::string_view(suffix).substr(1);
        const std::string& host = host_authority.host;
        if (host.size() <= suffix_domain.size() ||
            host.substr(host.size() - suffix_domain.size()) != suffix_domain ||
            host[host.size() - suffix_domain.size() - 1] != '.') {
            set_error(*error_out, ErrorCode::kInvalidAuthority,
                      "/headers/" + std::to_string(*host_index),
                      "Host does not match the subdomain suffix");
            return false;
        }
        const std::string_view prefix =
            std::string_view(host).substr(0, host.size() - suffix_domain.size() - 1);
        if (prefix.empty() || prefix.find('.') != std::string_view::npos) {
            set_error(*error_out, ErrorCode::kInvalidAuthority,
                      "/headers/" + std::to_string(*host_index),
                      "Host carries an ambiguous App label");
            return false;
        }
        // The extracted App must also satisfy the App ID contract (length
        // and character set); the DNS label grammar is a strict subset.
        if (!valid_application_id(prefix)) {
            set_error(*error_out, ErrorCode::kInvalidAuthority,
                      "/headers/" + std::to_string(*host_index),
                      "Host App label exceeds the App ID limits");
            return false;
        }
        application_out->assign(prefix.data(), prefix.size());
        char port_buf[16];
        std::string_view port_str;
        if (host_authority.port.has_value()) {
            const auto res_len =
                std::snprintf(port_buf, sizeof(port_buf), ":%u", unsigned(*host_authority.port));
            if (res_len > 0) {
                port_str = std::string_view(port_buf, static_cast<std::size_t>(res_len));
            }
        }
        url_out->reserve(policy.public_scheme.size() + 3 + application_out->size() + suffix.size() +
                         port_str.size() + target.size());
        url_out->append(policy.public_scheme);
        url_out->append("://");
        url_out->append(*application_out);
        url_out->append(suffix);
        url_out->append(port_str);
        url_out->append(target);
    } else if (policy.mode == RequestRoutingMode::kSingle) {
        std::string authority_storage;
        std::string_view authority_view;
        if (!policy.public_authority.empty()) {
            if (policy_prevalidated &&
                is_canonical_prevalidated_authority(policy.public_authority)) {
                authority_view = policy.public_authority;
            } else {
                ParsedAuthority parsed;
                if (!parse_authority(policy.public_authority, &parsed, /*allow_ipv6=*/true)) {
                    set_error(*error_out, ErrorCode::kInvalidListenerPolicy,
                              "/listener/publicAuthority", "public authority must be host[:port]");
                    return false;
                }
                authority_storage = std::move(parsed.host);
                if (parsed.port.has_value()) {
                    authority_storage += ":" + std::to_string(*parsed.port);
                }
                authority_view = authority_storage;
            }
        } else if (!canonical_host_view.empty()) {
            authority_view = canonical_host_view;
        } else {
            authority_storage = std::move(host_authority.host);
            if (host_authority.port.has_value()) {
                authority_storage += ":" + std::to_string(*host_authority.port);
            }
            authority_view = authority_storage;
        }
        application_out->assign(policy.single_application.data(), policy.single_application.size());
        url_out->reserve(policy.public_scheme.size() + 3 + authority_view.size() + target.size());
        url_out->append(policy.public_scheme);
        url_out->append("://");
        url_out->append(authority_view);
        url_out->append(target);
    } else {
        // Path and header modes construct the public origin only from the
        // listener policy, never from the request Host.
        std::string authority_storage;
        std::string_view authority_view;
        if (policy_prevalidated && is_canonical_prevalidated_authority(policy.public_authority)) {
            authority_view = policy.public_authority;
        } else {
            ParsedAuthority parsed;
            if (!parse_authority(policy.public_authority, &parsed, /*allow_ipv6=*/true)) {
                set_error(*error_out, ErrorCode::kInvalidListenerPolicy,
                          "/listener/publicAuthority", "public authority must be host[:port]");
                return false;
            }
            authority_storage = parsed.host;
            if (parsed.port.has_value()) {
                authority_storage += ":" + std::to_string(*parsed.port);
            }
            authority_view = authority_storage;
        }
        if (policy.mode == RequestRoutingMode::kPath) {
            static constexpr std::string_view kPathPrefix = "/@capsid/";
            if (target.substr(0, kPathPrefix.size()) != kPathPrefix) {
                set_error(*error_out, ErrorCode::kRouteNotFound, "/target",
                          "path routing requires the /@capsid/{app} prefix");
                return false;
            }
            const std::size_t app_start = kPathPrefix.size();
            const std::size_t app_end = target.find_first_of("/?", app_start);
            const std::size_t end = app_end == std::string_view::npos ? target.size() : app_end;
            const std::string_view app = target.substr(app_start, end - app_start);
            if (app.empty() || !valid_application_id(app)) {
                set_error(*error_out, ErrorCode::kRouteNotFound, "/target",
                          "path routing requires a valid App segment");
                return false;
            }
            application_out->assign(app.data(), app.size());
            const bool need_slash = end == target.size() || target[end] != '/';
            const std::string_view tail =
                end == target.size() ? std::string_view() : target.substr(end);
            url_out->reserve(policy.public_scheme.size() + 3 + authority_view.size() +
                             (need_slash ? 1 : 0) + tail.size());
            url_out->append(policy.public_scheme);
            url_out->append("://");
            url_out->append(authority_view);
            if (need_slash) {
                url_out->push_back('/');
            }
            url_out->append(tail);
        } else {
            // Header routing: trusted listener, exactly one configured header.
            if (capsid_app_count == 0) {
                set_error(*error_out, ErrorCode::kRouteNotFound,
                          "/headers/" + to_ascii_lower_string(routing_header),
                          "header routing requires the routing header");
                return false;
            }
            if (capsid_app_count > 1) {
                set_error(*error_out, ErrorCode::kInvalidHeader,
                          "/headers/" + to_ascii_lower_string(routing_header),
                          "duplicate routing header");
                return false;
            }
            const std::string_view app_value = headers[*capsid_app_index].value;
            if (!valid_application_id(app_value)) {
                set_error(*error_out, ErrorCode::kRouteNotFound,
                          "/headers/" + std::to_string(*capsid_app_index),
                          "routing header is not a valid App ID");
                return false;
            }
            application_out->assign(app_value.data(), app_value.size());
            url_out->reserve(policy.public_scheme.size() + 3 + authority_view.size() +
                             target.size());
            url_out->append(policy.public_scheme);
            url_out->append("://");
            url_out->append(authority_view);
            url_out->append(target);
        }
    }

    // Output headers: input order, lowercase names, unsafe fields removed.
    const std::size_t max_kept = headers.size() - known_removed;
    if (max_kept > 0) {
        const std::size_t max_kept_bytes =
            total_bytes >= removed_bytes ? (total_bytes - removed_bytes) : 0;
        reserve_headers(max_kept, max_kept_bytes);
        for (std::size_t index = 0; index < headers.size(); ++index) {
            if ((removed_mask[index >> 6] & (std::uint64_t{1} << (index & 63))) != 0) {
                continue;
            }
            const PublicRequestHeaderView& header = headers[index];
            bool removed = false;
            if (inline_nominated_count != 0) {
                for (std::size_t j = 0; j < inline_nominated_count; ++j) {
                    if (name_iequals_anycase(header.name, inline_nominated[j])) {
                        removed = true;
                        break;
                    }
                }
                if (!removed) {
                    for (const std::string_view nominated : overflow_nominated) {
                        if (name_iequals_anycase(header.name, nominated)) {
                            removed = true;
                            break;
                        }
                    }
                }
            }
            if (removed) {
                continue;
            }
            emit_header(header.name, header.value);
        }
    }

    return true;
}

static RequestNormalizationResult
normalize_public_request_impl(const RequestRoutingPolicy& policy, std::string_view target,
                              std::span<const PublicRequestHeaderView> headers,
                              bool policy_prevalidated) {
    RequestNormalizationResult result;
    result.ok = normalize_public_request_core(
        policy, target, headers, policy_prevalidated, &result.request.application,
        &result.request.url,
        [&result](std::size_t count, std::size_t) { result.request.headers.reserve(count); },
        [&result](std::string_view raw_name, std::string_view value) {
            NormalizedPublicRequestHeader output;
            output.name.resize(raw_name.size());
            for (std::size_t k = 0; k < raw_name.size(); ++k) {
                output.name[k] = ascii_lower_char(raw_name[k]);
            }
            output.value.assign(value.data(), value.size());
            result.request.headers.push_back(std::move(output));
        },
        &result.error);
    return result;
}

RequestNormalizationResult
normalize_public_request(const RequestRoutingPolicy& policy, std::string_view target,
                         std::span<const PublicRequestHeaderView> headers) {
    return normalize_public_request_impl(policy, target, headers, /*policy_prevalidated=*/false);
}

RequestNormalizationResult
normalize_validated_public_request(const RequestRoutingPolicy& policy, std::string_view target,
                                   std::span<const PublicRequestHeaderView> headers) {
    return normalize_public_request_impl(policy, target, headers, /*policy_prevalidated=*/true);
}

bool normalize_validated_public_request_into(const RequestRoutingPolicy& policy,
                                             std::string_view target,
                                             std::span<const PublicRequestHeaderView> headers,
                                             std::string* application_out, std::string* url_out,
                                             FlatHeaderList* headers_out,
                                             RequestNormalizationError* error_out) {
    headers_out->clear();
    return normalize_public_request_core(
        policy, target, headers, /*policy_prevalidated=*/true, application_out, url_out,
        [headers_out](std::size_t count, std::size_t bytes) { headers_out->reserve(count, bytes); },
        [headers_out](std::string_view raw_name, std::string_view value) {
            headers_out->append_lower_name(raw_name, value);
        },
        error_out);
}

} // namespace capsid::host
