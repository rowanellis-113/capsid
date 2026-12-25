#ifndef WORKERLET_HOST_REQUEST_NORMALIZATION_H
#define WORKERLET_HOST_REQUEST_NORMALIZATION_H

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace workerlet::host {

inline constexpr std::size_t kMaxPublicRequestTargetBytes = 16U * 1024U;
inline constexpr std::size_t kMaxPublicRequestHeaderFields = 128U;
// Sum of the original header-name and header-value byte lengths. HTTP framing
// bytes are accounted by the listener/Beast buffer limit, not a second parser.
inline constexpr std::size_t kMaxPublicRequestHeaderBytes = 64U * 1024U;
inline constexpr std::size_t kMaxPublicAuthorityBytes = 259U;

enum class RequestRoutingMode {
    kSubdomain,
    kPath,
    kHeader,
    kSingle,
};

struct RequestRoutingPolicy {
    RequestRoutingMode mode = RequestRoutingMode::kPath;
    std::string_view public_scheme;
    // Required only by kSubdomain. It has a leading dot, contains no port,
    // and names the exact DNS suffix (for example, ".apps.example.com").
    std::string_view subdomain_suffix;
    // Required by kPath/kHeader; optional on kSingle (empty falls back to
    // the validated request Host header).
    std::string_view public_authority;
    // Required only by kSingle.
    std::string_view single_application;
    // Header routing field name (case-insensitive, default "workerlet-app").
    std::string_view routing_header = "workerlet-app";
    // The listener adapter sets this only after its Unix/mTLS/source trust
    // boundary succeeds. kHeader fails closed when it is false.
    bool trusted_header_routing = false;
};

struct PublicRequestHeaderView {
    std::string_view name;
    std::string_view value;
};

// RFC 6455 §4.2.1 / docs/reference/fetchrpc-v4.md §2: the host owns the WebSocket
// handshake gates. A request presents itself as a WebSocket upgrade when
// an Upgrade field includes the `websocket` token (case-insensitive).
// Every required handshake field is then checked, including Connection.
// Ordinary HTTP requests ignore incidental WebSocket key/version fields.
enum class WebSocketUpgradeCheck {
    kNone,               // not a websocket upgrade request
    kValid,              // handshake headers validate
    kBadKey,             // key missing, malformed, or duplicated -> 400
    kBadHandshake,       // method, HTTP version or token syntax -> 400
    kUnsupportedVersion, // version != 13 (or duplicated)      -> 426
};
WebSocketUpgradeCheck check_websocket_upgrade(const std::vector<PublicRequestHeaderView>& views,
                                              std::string_view method, unsigned http_version);

struct WebSocketUpgradeRejection {
    unsigned status = 0; // zero means ordinary HTTP or a valid upgrade
    std::string_view body;
};
WebSocketUpgradeRejection websocket_upgrade_rejection(WebSocketUpgradeCheck check);

struct FlatHeaderSpan {
    std::uint32_t name_off = 0;
    std::uint32_t name_len = 0;
    std::uint32_t value_off = 0;
    std::uint32_t value_len = 0;
};

// Flat single-arena header storage used on hot cross-thread Host IPC paths
// (WorkerEvent response headers and Command request headers). Reusing one
// FlatHeaderList eliminates per-header std::string heap allocations and frees.
struct FlatHeaderList {
    std::vector<FlatHeaderSpan> spans;
    std::string arena;

    void clear() noexcept {
        spans.clear();
        arena.clear();
    }
    bool empty() const noexcept { return spans.empty(); }
    std::size_t size() const noexcept { return spans.size(); }
    void reserve(std::size_t count, std::size_t bytes = 0) {
        spans.reserve(count);
        if (bytes > 0) {
            arena.reserve(bytes);
        }
    }
    void append(std::string_view name, std::string_view value) {
        const std::uint32_t noff = static_cast<std::uint32_t>(arena.size());
        arena.append(name.data(), name.size());
        const std::uint32_t voff = static_cast<std::uint32_t>(arena.size());
        arena.append(value.data(), value.size());
        spans.push_back(FlatHeaderSpan{noff, static_cast<std::uint32_t>(name.size()), voff,
                                       static_cast<std::uint32_t>(value.size())});
    }
    void append_lower_name(std::string_view raw_name, std::string_view value) {
        const std::size_t nlen = raw_name.size();
        const std::size_t vlen = value.size();
        const std::uint32_t noff = static_cast<std::uint32_t>(arena.size());
        const std::uint32_t voff = noff + static_cast<std::uint32_t>(nlen);
        arena.resize(static_cast<std::size_t>(voff) + vlen);
        char* dst = &arena[noff];
        const char* src = raw_name.data();
        for (std::size_t i = 0; i < nlen; ++i) {
            const unsigned char c = static_cast<unsigned char>(src[i]);
            dst[i] = static_cast<char>(c + ((c >= 'A' && c <= 'Z') ? ('a' - 'A') : 0));
        }
        if (vlen != 0) {
            std::memcpy(dst + nlen, value.data(), vlen);
        }
        spans.push_back(FlatHeaderSpan{noff, static_cast<std::uint32_t>(nlen), voff,
                                       static_cast<std::uint32_t>(vlen)});
    }
    std::string_view name_at(std::size_t i) const noexcept {
        const FlatHeaderSpan& s = spans[i];
        return std::string_view(arena.data() + s.name_off, s.name_len);
    }
    std::string_view value_at(std::size_t i) const noexcept {
        const FlatHeaderSpan& s = spans[i];
        return std::string_view(arena.data() + s.value_off, s.value_len);
    }
    void trim_for_pool() noexcept {
        spans.clear();
        arena.clear();
        if (spans.capacity() > 32u) {
            std::vector<FlatHeaderSpan>().swap(spans);
        }
        if (arena.capacity() > 4096u) {
            std::string().swap(arena);
        }
    }
    std::vector<std::pair<std::string, std::string>> to_pairs() const {
        std::vector<std::pair<std::string, std::string>> out;
        out.reserve(spans.size());
        for (std::size_t i = 0; i < spans.size(); ++i) {
            const std::string_view k = name_at(i);
            const std::string_view v = value_at(i);
            out.emplace_back(std::string(k), std::string(v));
        }
        return out;
    }
    void from_pairs(const std::vector<std::pair<std::string, std::string>>& pairs) {
        clear();
        std::size_t bytes = 0;
        for (const auto& [k, v] : pairs) {
            bytes += k.size() + v.size();
        }
        reserve(pairs.size(), bytes);
        for (const auto& [k, v] : pairs) {
            append(k, v);
        }
    }
};

struct NormalizedPublicRequestHeader {
    std::string name;
    std::string value;
};

struct NormalizedPublicRequest {
    std::string application;
    std::string url;
    // End-to-end headers in input order. Names are lowercase and values are
    // unchanged. Host, route-control, forwarding, hop-by-hop, and
    // Connection-nominated fields are absent.
    std::vector<NormalizedPublicRequestHeader> headers;
};

enum class RequestNormalizationErrorCode {
    kNone,
    kInvalidListenerPolicy,
    kInvalidTarget,
    kInvalidAuthority,
    kInvalidHeader,
    kResourceLimit,
    kRouteNotFound,
    kUntrustedHeaderRouting,
};

struct RequestNormalizationError {
    RequestNormalizationErrorCode code = RequestNormalizationErrorCode::kNone;
    std::string path;
    std::string message;
};

struct RequestNormalizationResult {
    bool ok = false;
    NormalizedPublicRequest request;
    RequestNormalizationError error;
};

// Validates a public authority (host[:port]) against the M0 grammar used by
// normalize_public_request: lowercase DNS labels with an optional decimal
// port in [1, 65535]; userinfo, bracketed literals, empty/trailing labels,
// oversized labels or hostnames, and empty or non-numeric ports are rejected.
// The CLI calls this before anything is spawned so a malformed
// --public-authority fails the argument phase, not the post-spawn bind phase.
bool is_valid_public_authority(std::string_view value);

// Validates the policy the listener adapter would route with, without doing
// any normalization. error is optional (null is allowed when only the boolean
// is wanted). The adapter calls this before binding so a malformed policy
// fails startup closed.
bool is_valid_routing_policy(const RequestRoutingPolicy& policy, RequestNormalizationError* error);

// Builds the complete worker-observable request identity from an already
// parsed HTTP/1 request. This function validates URL/header semantics, routes
// the App, and strips unsafe fields; it deliberately does not decide HTTP
// framing or reinterpret Content-Length/Transfer-Encoding. Beast is the sole
// framing authority before this boundary.
//
// v1 accepts only origin-form ASCII targets and ASCII DNS/IPv4-style
// authorities with an optional decimal port in [1, 65535]. It rejects
// userinfo, bracketed IP literals, empty/trailing DNS labels, raw or encoded
// slash/backslash in routed path segments, and raw/encoded dot segments.
// Query bytes are validated and copied without decode/re-encode.
//
// Exactly one Host header is required for every routing mode. Header routing
// additionally requires exactly one workerlet-App header and a trusted listener.
// On failure request is empty; on success all returned strings are owned.
RequestNormalizationResult
normalize_public_request(const RequestRoutingPolicy& policy, std::string_view target,
                         std::span<const PublicRequestHeaderView> headers);

// Variant for callers that already validated `policy` with
// is_valid_routing_policy() (for example ManagedListenerImpl after start()).
RequestNormalizationResult
normalize_validated_public_request(const RequestRoutingPolicy& policy, std::string_view target,
                                   std::span<const PublicRequestHeaderView> headers);

// Zero-allocation hot-path variant for callers that already validated `policy`
// with is_valid_routing_policy() and own reusable output storage (for example
// ManagedListenerImpl normalizing directly into a pooled Command).
// On failure, `*application_out`, `*url_out`, and `*headers_out` are empty and
// `*error_out` is populated.
bool normalize_validated_public_request_into(const RequestRoutingPolicy& policy,
                                             std::string_view target,
                                             std::span<const PublicRequestHeaderView> headers,
                                             std::string* application_out, std::string* url_out,
                                             FlatHeaderList* headers_out,
                                             RequestNormalizationError* error_out);

} // namespace workerlet::host

#endif
