#include "host/request_normalization.h"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using workerlet::host::FlatHeaderList;
using workerlet::host::PublicRequestHeaderView;
using workerlet::host::RequestNormalizationError;
using workerlet::host::RequestNormalizationErrorCode;
using workerlet::host::RequestNormalizationResult;
using workerlet::host::RequestRoutingMode;
using workerlet::host::RequestRoutingPolicy;
using workerlet::host::kMaxPublicRequestHeaderBytes;
using workerlet::host::kMaxPublicRequestHeaderFields;
using workerlet::host::kMaxPublicRequestTargetBytes;
using workerlet::host::normalize_public_request;
using workerlet::host::normalize_validated_public_request;
using workerlet::host::normalize_validated_public_request_into;

[[noreturn]] void fail(const std::string& message) {
    std::cerr << "test-host-request-normalization: " << message << std::endl;
    std::exit(1);
}

void require(bool condition, const std::string& message) {
    if (!condition) {
        fail(message);
    }
}

RequestRoutingPolicy path_policy() {
    RequestRoutingPolicy policy;
    policy.mode = RequestRoutingMode::kPath;
    policy.public_scheme = "https";
    policy.public_authority = "Public.Example.Com:00443";
    policy.trusted_header_routing = false;
    return policy;
}

RequestRoutingPolicy header_policy(bool trusted = true) {
    RequestRoutingPolicy policy;
    policy.mode = RequestRoutingMode::kHeader;
    policy.public_scheme = "https";
    policy.public_authority = "Api.Example.Com:00443";
    policy.trusted_header_routing = trusted;
    return policy;
}

RequestRoutingPolicy subdomain_policy() {
    RequestRoutingPolicy policy;
    policy.mode = RequestRoutingMode::kSubdomain;
    policy.public_scheme = "https";
    policy.subdomain_suffix = ".Apps.Example.Com";
    policy.trusted_header_routing = false;
    return policy;
}

RequestNormalizationResult normalize(const RequestRoutingPolicy& policy, std::string_view target,
                                     const std::vector<PublicRequestHeaderView>& headers) {
    return normalize_public_request(policy, target, headers);
}

void require_success(const RequestNormalizationResult& result, std::string_view application,
                     std::string_view url, std::string_view label) {
    require(result.ok, std::string(label) + " was rejected at '" + result.error.path +
                           "': " + result.error.message);
    require(result.request.application == application,
            std::string(label) + " selected App '" + result.request.application + "'");
    require(result.request.url == url,
            std::string(label) + " produced URL '" + result.request.url + "'");
    require(result.error.code == RequestNormalizationErrorCode::kNone &&
                result.error.path.empty() && result.error.message.empty(),
            std::string(label) + " succeeded with a stale error");
}

void require_error(const RequestNormalizationResult& result, RequestNormalizationErrorCode code,
                   std::string_view path, std::string_view label) {
    require(!result.ok, std::string(label) + " was accepted");
    require(result.error.code == code, std::string(label) + " returned the wrong error code");
    require(result.error.path == path, std::string(label) + " reported path '" + result.error.path +
                                           "' instead of '" + std::string(path) + "'");
    require(!result.error.message.empty(), std::string(label) + " returned no diagnostic");
    require(result.request.application.empty() && result.request.url.empty() &&
                result.request.headers.empty(),
            std::string(label) + " partially published a failed request");
}

void test_forwarded_headers_never_change_subdomain_url() {
    const std::vector<PublicRequestHeaderView> headers{
        {"Host", "Orders.Apps.Example.Com:08443"},
        {"Forwarded", "proto=http;host=attacker.invalid"},
        {"X-Forwarded-Proto", "http"},
        {"x-forwarded-host", "attacker.invalid"},
        {"X-Real-IP", "203.0.113.8"},
        {"X-Forwardedness", "end-to-end"},
        {"X-Trace", "keep-exactly"},
    };
    const RequestNormalizationResult result =
        normalize(subdomain_policy(), "/api/orders?next=%2Fcart", headers);
    require_success(result, "orders",
                    "https://orders.apps.example.com:8443/api/orders?next=%2Fcart",
                    "subdomain route with forged forwarding headers");
    require(result.request.headers.size() == 2,
            "forwarding cleanup retained or removed the wrong fields");
    require(result.request.headers[0].name == "x-forwardedness" &&
                result.request.headers[0].value == "end-to-end" &&
                result.request.headers[1].name == "x-trace" &&
                result.request.headers[1].value == "keep-exactly",
            "forwarding cleanup changed order, names, or values");
}

void test_path_rewrite_table_and_fixed_origin() {
    const std::vector<PublicRequestHeaderView> headers{
        {"Host", "attacker.invalid:1234"},
        {"workerlet-App", "must-not-route"},
    };
    const std::pair<std::string_view, std::string_view> cases[] = {
        {"/@workerlet/orders", "/"},
        {"/@workerlet/orders/", "/"},
        {"/@workerlet/orders?x=1", "/?x=1"},
        {"/@workerlet/orders/api?x=1", "/api?x=1"},
    };
    for (const auto& [target, rewritten] : cases) {
        const RequestNormalizationResult result = normalize(path_policy(), target, headers);
        require_success(result, "orders", "https://public.example.com:443" + std::string(rewritten),
                        std::string("path rewrite ") + std::string(target));
        require(result.request.headers.empty(),
                "path route exposed Host or workerlet-App to the worker");
    }
}

void test_trusted_header_route_uses_only_workerlet_app() {
    const std::vector<PublicRequestHeaderView> headers{
        {"Host", "attacker.invalid"},
        {"X-Forwarded-Host", "other.invalid"},
        {"workerlet-App", "orders.eu"},
        {"Accept", "application/json"},
    };
    const RequestNormalizationResult result =
        normalize(header_policy(), "/api/orders?x=1", headers);
    require_success(result, "orders.eu", "https://api.example.com:443/api/orders?x=1",
                    "trusted header route");
    require(result.request.headers.size() == 1 && result.request.headers[0].name == "accept" &&
                result.request.headers[0].value == "application/json",
            "header route exposed a control header or changed end-to-end data");
}

void test_target_syntax_fails_closed() {
    const std::vector<PublicRequestHeaderView> headers{{"Host", "client.example"},
                                                       {"workerlet-App", "orders"}};
    const std::pair<std::string_view, std::string_view> cases[] = {
        {"https://example.com/a", "absolute-form"},
        {"example.com:443", "authority-form"},
        {"*", "asterisk-form"},
        {"/bad%", "short percent escape"},
        {"/bad%2x", "non-hex percent escape"},
        {"/bad\\path", "raw backslash"},
        {"/safe/%2fadmin", "encoded slash"},
        {"/safe/%5Cadmin", "encoded backslash"},
        {"/safe/./admin", "raw dot segment"},
        {"/safe/%2e/admin", "encoded dot segment"},
        {"/safe/.%2e/admin", "mixed leading-dot encoded double-dot segment"},
        {"/safe/%2e./admin", "mixed trailing-dot encoded double-dot segment"},
        {"/safe/%2E%2e/admin", "encoded double-dot segment"},
        {"/safe#fragment", "fragment"},
        {"/bad path", "raw space"},
        {"/safe\npath", "control byte"},
        {"/caf\xC3\xA9", "non-ASCII target"},
    };
    for (const auto& [target, label] : cases) {
        require_error(normalize(header_policy(), target, headers),
                      RequestNormalizationErrorCode::kInvalidTarget, "/target", label);
    }

    std::string at_limit(kMaxPublicRequestTargetBytes, 'a');
    at_limit.front() = '/';
    require_success(normalize(header_policy(), at_limit, headers), "orders",
                    "https://api.example.com:443" + at_limit, "target at byte limit");
    at_limit.push_back('a');
    require_error(normalize(header_policy(), at_limit, headers),
                  RequestNormalizationErrorCode::kResourceLimit, "/target",
                  "target over byte limit");
}

void test_path_route_rejects_ambiguous_or_missing_app_segment() {
    const std::vector<PublicRequestHeaderView> headers{{"Host", "public.example"}};
    struct Case {
        std::string_view target;
        RequestNormalizationErrorCode code;
        std::string_view label;
    };
    const Case cases[] = {
        {"/", RequestNormalizationErrorCode::kRouteNotFound, "missing route prefix"},
        {"/@workerlet", RequestNormalizationErrorCode::kRouteNotFound, "missing route slash"},
        {"/@workerlet/", RequestNormalizationErrorCode::kRouteNotFound, "empty App segment"},
        {"/@workerlet/Orders/api", RequestNormalizationErrorCode::kRouteNotFound, "uppercase App"},
        {"/@workerlet/orders%2fadmin/api", RequestNormalizationErrorCode::kInvalidTarget,
         "encoded App separator"},
        {"/@workerlet/../api", RequestNormalizationErrorCode::kInvalidTarget, "dot App segment"},
    };
    for (const Case& test_case : cases) {
        require_error(normalize(path_policy(), test_case.target, headers), test_case.code,
                      "/target", test_case.label);
    }
}

void test_authority_and_suffix_validation() {
    const std::pair<std::string_view, std::string_view> bad_hosts[] = {
        {"apps.example.com", "suffix without App label"},
        {"blue.orders.apps.example.com", "more than one App label"},
        {"orders.apps.example.com.evil", "suffix boundary bypass"},
        {"user@orders.apps.example.com", "userinfo"},
        {"orders.apps.example.com:0", "zero port"},
        {"orders.apps.example.com:65536", "oversized port"},
        {"orders.apps.example.com:", "empty port"},
        {"orders.apps.example.com.", "trailing dot"},
        {"[::1]", "bracketed IPv6 literal"},
        {"-orders.apps.example.com", "leading label hyphen"},
    };
    for (const auto& [host, label] : bad_hosts) {
        const std::vector<PublicRequestHeaderView> headers{{"Host", host}};
        require_error(normalize(subdomain_policy(), "/api", headers),
                      RequestNormalizationErrorCode::kInvalidAuthority, "/headers/0", label);
    }

    require_error(normalize(subdomain_policy(), "/api", {}),
                  RequestNormalizationErrorCode::kInvalidHeader, "/headers/host", "missing Host");
    const std::vector<PublicRequestHeaderView> duplicate_host{
        {"Host", "orders.apps.example.com"},
        {"host", "orders.apps.example.com"},
    };
    require_error(normalize(subdomain_policy(), "/api", duplicate_host),
                  RequestNormalizationErrorCode::kInvalidHeader, "/headers/host", "duplicate Host");

    RequestRoutingPolicy bad_suffix = subdomain_policy();
    bad_suffix.subdomain_suffix = "apps.example.com";
    const std::vector<PublicRequestHeaderView> valid_host{{"Host", "orders.apps.example.com"}};
    require_error(normalize(bad_suffix, "/api", valid_host),
                  RequestNormalizationErrorCode::kInvalidListenerPolicy, "/listener/routing/suffix",
                  "suffix without leading dot");

    const std::string long_label(64, 'a');
    RequestRoutingPolicy long_suffix = subdomain_policy();
    const std::string long_suffix_storage = "." + long_label + ".example.com";
    long_suffix.subdomain_suffix = long_suffix_storage;
    require_error(normalize(long_suffix, "/api", valid_host),
                  RequestNormalizationErrorCode::kInvalidListenerPolicy, "/listener/routing/suffix",
                  "oversized DNS suffix label");

    const std::string long_app_host = long_label + ".apps.example.com";
    const std::vector<PublicRequestHeaderView> long_app_headers{{"Host", long_app_host}};
    require_error(normalize(subdomain_policy(), "/api", long_app_headers),
                  RequestNormalizationErrorCode::kInvalidAuthority, "/headers/0",
                  "oversized subdomain App label");

    RequestRoutingPolicy bad_fixed = path_policy();
    bad_fixed.public_authority = "https://public.example.com";
    require_error(normalize(bad_fixed, "/@workerlet/orders", valid_host),
                  RequestNormalizationErrorCode::kInvalidListenerPolicy,
                  "/listener/publicAuthority", "absolute fixed authority");

    RequestRoutingPolicy empty_fixed_port = path_policy();
    empty_fixed_port.public_authority = "public.example.com:";
    require_error(normalize(empty_fixed_port, "/@workerlet/orders", valid_host),
                  RequestNormalizationErrorCode::kInvalidListenerPolicy,
                  "/listener/publicAuthority", "fixed authority with empty port");

    RequestRoutingPolicy long_fixed_label = path_policy();
    const std::string long_fixed_storage = long_label + ".example.com";
    long_fixed_label.public_authority = long_fixed_storage;
    require_error(normalize(long_fixed_label, "/@workerlet/orders", valid_host),
                  RequestNormalizationErrorCode::kInvalidListenerPolicy,
                  "/listener/publicAuthority", "fixed authority with oversized DNS label");

    const std::string label63(63, 'b');
    const std::string label61(61, 'c');
    const std::string label62(62, 'c');
    const std::string host253 = label63 + "." + label63 + "." + label63 + "." + label61;
    const std::string host254 = label63 + "." + label63 + "." + label63 + "." + label62;
    require(host253.size() == 253 && host254.size() == 254,
            "DNS total-length fixtures are malformed");
    RequestRoutingPolicy max_fixed = path_policy();
    const std::string max_fixed_storage = host253 + ":65535";
    max_fixed.public_authority = max_fixed_storage;
    require_success(normalize(max_fixed, "/@workerlet/orders", valid_host), "orders",
                    "https://" + max_fixed_storage + "/", "fixed authority at DNS and port limit");
    RequestRoutingPolicy overlong_fixed = path_policy();
    overlong_fixed.public_authority = host254;
    require_error(normalize(overlong_fixed, "/@workerlet/orders", valid_host),
                  RequestNormalizationErrorCode::kInvalidListenerPolicy,
                  "/listener/publicAuthority", "fixed authority over DNS host limit");

    RequestRoutingPolicy bad_scheme = path_policy();
    bad_scheme.public_scheme = "HTTPS";
    require_error(normalize(bad_scheme, "/@workerlet/orders", valid_host),
                  RequestNormalizationErrorCode::kInvalidListenerPolicy, "/listener/publicScheme",
                  "non-contract scheme");

    RequestRoutingPolicy bad_mode = path_policy();
    bad_mode.mode = static_cast<RequestRoutingMode>(99);
    require_error(normalize(bad_mode, "/@workerlet/orders", valid_host),
                  RequestNormalizationErrorCode::kInvalidListenerPolicy, "/listener/routing/mode",
                  "unknown routing mode enum");
}

void test_non_header_routes_ignore_and_strip_workerlet_app() {
    const std::vector<PublicRequestHeaderView> headers{
        {"Host", "client.example"},
        {"workerlet-App", "attacker"},
        {"workerlet-app", "other"},
        {"X-Trace", "keep"},
    };
    const RequestNormalizationResult result =
        normalize(path_policy(), "/@workerlet/orders/api", headers);
    require_success(result, "orders", "https://public.example.com:443/api",
                    "path route with spoofed control headers");
    require(result.request.headers.size() == 1 && result.request.headers[0].name == "x-trace" &&
                result.request.headers[0].value == "keep",
            "non-header route exposed or interpreted workerlet-App");
}

void test_hop_by_hop_and_connection_nominated_headers_are_removed() {
    const std::vector<PublicRequestHeaderView> headers{
        {"Host", "client.example"},
        {"workerlet-App", "orders"},
        {"Connection", " X-Remove, x-second "},
        {"X-Remove", "one"},
        {"x-second", "two"},
        {"Keep-Alive", "timeout=5"},
        {"Proxy-Connection", "keep-alive"},
        {"TE", "trailers"},
        {"Trailer", "Digest"},
        {"Transfer-Encoding", "chunked"},
        {"Upgrade", "websocket"},
        {"Forwarded", "for=unknown"},
        {"X-Forwarded-For", "203.0.113.2"},
        {"X-Real-IP", "203.0.113.2"},
        {"Accept", "text/plain"},
        {"X-Forwardedness", "retain"},
    };
    const RequestNormalizationResult result = normalize(header_policy(), "/api", headers);
    require_success(result, "orders", "https://api.example.com:443/api", "hop-by-hop cleaning");
    require(result.request.headers.size() == 2 && result.request.headers[0].name == "accept" &&
                result.request.headers[0].value == "text/plain" &&
                result.request.headers[1].name == "x-forwardedness" &&
                result.request.headers[1].value == "retain",
            "hop-by-hop cleaning did not preserve exact end-to-end order");
}

void test_framing_is_not_reinterpreted_by_normalization() {
    // Beast is the sole framing authority before this pure boundary. This
    // deliberately synthetic input proves the normalizer does not grow a
    // competing CL/TE decision table: end-to-end Content-Length fields remain
    // in order, while Transfer-Encoding is removed only because it is
    // hop-by-hop.
    const std::vector<PublicRequestHeaderView> headers{
        {"Host", "client.example"}, {"workerlet-App", "orders"},      {"Content-Length", "7"},
        {"content-length", "9"},    {"Transfer-Encoding", "chunked"},
    };
    const RequestNormalizationResult result = normalize(header_policy(), "/api", headers);
    require_success(result, "orders", "https://api.example.com:443/api",
                    "already-framed header snapshot");
    require(result.request.headers.size() == 2 &&
                result.request.headers[0].name == "content-length" &&
                result.request.headers[0].value == "7" &&
                result.request.headers[1].name == "content-length" &&
                result.request.headers[1].value == "9",
            "normalizer reinterpreted framing instead of only cleaning headers");
}

void test_header_routing_trust_and_cardinality() {
    const std::vector<PublicRequestHeaderView> valid{{"Host", "client.example"},
                                                     {"workerlet-App", "orders"}};
    require_error(normalize(header_policy(false), "/api", valid),
                  RequestNormalizationErrorCode::kUntrustedHeaderRouting, "/listener/routing/mode",
                  "untrusted header route");

    const std::vector<PublicRequestHeaderView> missing{{"Host", "client.example"}};
    require_error(normalize(header_policy(), "/api", missing),
                  RequestNormalizationErrorCode::kRouteNotFound, "/headers/workerlet-app",
                  "missing workerlet-App");
    const std::vector<PublicRequestHeaderView> duplicate{
        {"Host", "client.example"},
        {"workerlet-App", "orders"},
        {"workerlet-app", "billing"},
    };
    require_error(normalize(header_policy(), "/api", duplicate),
                  RequestNormalizationErrorCode::kInvalidHeader, "/headers/workerlet-app",
                  "duplicate workerlet-App");
    const std::vector<PublicRequestHeaderView> invalid_app{{"Host", "client.example"},
                                                           {"workerlet-App", "Orders"}};
    require_error(normalize(header_policy(), "/api", invalid_app),
                  RequestNormalizationErrorCode::kRouteNotFound, "/headers/1",
                  "invalid workerlet-App");
}

void test_header_syntax_and_resource_limits() {
    const std::vector<PublicRequestHeaderView> empty_name{
        {"Host", "client.example"},
        {"workerlet-App", "orders"},
        {"", "x"},
    };
    require_error(normalize(header_policy(), "/api", empty_name),
                  RequestNormalizationErrorCode::kInvalidHeader, "/headers/2", "empty header name");
    const std::vector<PublicRequestHeaderView> bad_name{
        {"Host", "client.example"},
        {"workerlet-App", "orders"},
        {"Bad Name", "x"},
    };
    require_error(normalize(header_policy(), "/api", bad_name),
                  RequestNormalizationErrorCode::kInvalidHeader, "/headers/2",
                  "header name with a space");
    const std::vector<PublicRequestHeaderView> bad_value{
        {"Host", "client.example"},
        {"workerlet-App", "orders"},
        {"X-Test", "one\r\ntwo"},
    };
    require_error(normalize(header_policy(), "/api", bad_value),
                  RequestNormalizationErrorCode::kInvalidHeader, "/headers/2",
                  "header value with CRLF");
    const std::string nul_value("one\0two", 7);
    const std::vector<PublicRequestHeaderView> bad_nul_value{
        {"Host", "client.example"},
        {"workerlet-App", "orders"},
        {"X-Test", nul_value},
    };
    require_error(normalize(header_policy(), "/api", bad_nul_value),
                  RequestNormalizationErrorCode::kInvalidHeader, "/headers/2",
                  "header value with NUL");
    const std::string obs_text(1, static_cast<char>(0x80));
    const std::vector<PublicRequestHeaderView> bad_obs_text{
        {"Host", "client.example"},
        {"workerlet-App", "orders"},
        {"X-Test", obs_text},
    };
    require_error(normalize(header_policy(), "/api", bad_obs_text),
                  RequestNormalizationErrorCode::kInvalidHeader, "/headers/2",
                  "header value with obs-text");
    const std::vector<PublicRequestHeaderView> bad_connection{
        {"Host", "client.example"},
        {"workerlet-App", "orders"},
        {"Connection", "x-one,,x-two"},
    };
    require_error(normalize(header_policy(), "/api", bad_connection),
                  RequestNormalizationErrorCode::kInvalidHeader, "/headers/2",
                  "empty Connection token");

    std::vector<std::string> names(kMaxPublicRequestHeaderFields - 2U);
    std::vector<PublicRequestHeaderView> at_count{{"Host", "client.example"},
                                                  {"workerlet-App", "orders"}};
    for (std::size_t i = 0; i < names.size(); ++i) {
        names[i] = "x-" + std::to_string(i);
        at_count.push_back({names[i], "v"});
    }
    const RequestNormalizationResult count_ok = normalize(header_policy(), "/api", at_count);
    require(count_ok.ok, "exact header-count limit was rejected");
    names.push_back("x-over");
    at_count.push_back({names.back(), "v"});
    require_error(normalize(header_policy(), "/api", at_count),
                  RequestNormalizationErrorCode::kResourceLimit, "/headers",
                  "header count over limit");

    constexpr std::size_t kControlBytes =
        std::string_view("Host").size() + std::string_view("client.example").size() +
        std::string_view("workerlet-App").size() + std::string_view("orders").size() +
        std::string_view("X-Pad").size();
    std::string padding(kMaxPublicRequestHeaderBytes - kControlBytes, 'a');
    std::vector<PublicRequestHeaderView> at_bytes{
        {"Host", "client.example"},
        {"workerlet-App", "orders"},
        {"X-Pad", padding},
    };
    const RequestNormalizationResult bytes_ok = normalize(header_policy(), "/api", at_bytes);
    require(bytes_ok.ok, "exact header-byte limit was rejected");
    padding.push_back('a');
    at_bytes[2].value = padding;
    require_error(normalize(header_policy(), "/api", at_bytes),
                  RequestNormalizationErrorCode::kResourceLimit, "/headers",
                  "header bytes over limit");
}

void test_successful_result_owns_all_strings() {
    std::string target = "/api?x=1";
    std::string host = "client.example";
    std::string app = "orders";
    std::string name = "X-Trace";
    std::string value = "original";
    const std::vector<PublicRequestHeaderView> headers{
        {"Host", host}, {"workerlet-App", app}, {name, value}};
    const RequestNormalizationResult result = normalize(header_policy(), target, headers);
    require_success(result, "orders", "https://api.example.com:443/api?x=1",
                    "owning normalized request");

    target.assign(target.size(), 'z');
    host.assign(host.size(), 'z');
    app.assign(app.size(), 'z');
    name.assign(name.size(), 'z');
    value.assign(value.size(), 'z');
    require(result.request.application == "orders" &&
                result.request.url == "https://api.example.com:443/api?x=1" &&
                result.request.headers.size() == 1 && result.request.headers[0].name == "x-trace" &&
                result.request.headers[0].value == "original",
            "normalized request retained caller-owned storage");
}

void test_websocket_handshake_fields() {
    using Check = workerlet::host::WebSocketUpgradeCheck;
    const auto check = [](const std::vector<PublicRequestHeaderView>& views,
                          std::string_view method = "GET", unsigned version = 11) {
        return workerlet::host::check_websocket_upgrade(views, method, version);
    };
    std::vector<PublicRequestHeaderView> fields = {
        {"Connection", "keep-alive, Upgrade"},
        {"Upgrade", "other/2, WebSocket"},
        {"Sec-WebSocket-Key", " dGhlIHNhbXBsZSBub25jZQ==\t"},
        {"Sec-WebSocket-Version", " 13 "},
        {"Sec-WebSocket-Protocol", "chat, other"},
    };
    require(check(fields) == Check::kValid, "WebSocket tokens and OWS validate");
    require(check(fields, "POST") == Check::kBadHandshake, "upgrade requires GET");
    require(check(fields, "GET", 10) == Check::kBadHandshake, "upgrade requires HTTP/1.1+");
    fields.push_back({"Sec-WebSocket-Key", "dGhlIHNhbXBsZSBub25jZQ=="});
    require(check(fields) == Check::kBadKey, "duplicate key rejected after upgrade detection");
    require(check({{"Sec-WebSocket-Key", "one"}, {"Sec-WebSocket-Key", "two"}}) == Check::kNone,
            "ordinary HTTP with duplicate WS fields bypasses no required gate");
    fields.pop_back();
    fields[4].value = "chat, chat";
    require(check(fields) == Check::kBadHandshake, "duplicate subprotocol rejected");
    fields[4].value = R"(chat, "other")";
    require(check(fields) == Check::kBadHandshake, "quoted subprotocol rejected");
    fields[4].value = "chat";
    fields[0].value = "keep-alive";
    require(check(fields) == Check::kBadHandshake, "missing Connection Upgrade rejected");
}

void test_single_and_custom_header_routing() {
    RequestRoutingPolicy single;
    single.mode = RequestRoutingMode::kSingle;
    single.public_scheme = "http";
    single.single_application = "local";
    const RequestNormalizationResult single_res =
        normalize(single, "/hello?a=1", {{"Host", "localhost:8080"}});
    require_success(single_res, "local", "http://localhost:8080/hello?a=1",
                    "single routing uses validated Host");
    require(single_res.request.headers.empty(), "single routing strips Host");

    const RequestNormalizationResult single_ipv6_res =
        normalize(single, "/v6", {{"Host", "[0:0:0:0:0:0:0:1]:8080"}});
    require_success(single_ipv6_res, "local", "http://[::1]:8080/v6",
                    "single routing canonicalizes bracketed IPv6 Host");

    RequestRoutingPolicy custom_hdr = header_policy();
    custom_hdr.routing_header = "X-Tenant-App";
    const RequestNormalizationResult custom_res =
        normalize(custom_hdr, "/orders",
                  {{"Host", "ignored"}, {"X-Tenant-App", "billing"}, {"workerlet-App", "wrong"}});
    require_success(custom_res, "billing", "https://api.example.com:443/orders",
                    "custom routing header takes precedence");
    require(custom_res.request.headers.empty(),
            "custom routing header strips both custom header and workerlet-app");
}

void test_normalize_into_reusable_flat_headers() {
    const RequestRoutingPolicy policy = path_policy();
    std::string app;
    std::string url;
    FlatHeaderList flat_headers;
    RequestNormalizationError err;

    const std::vector<PublicRequestHeaderView> req1 = {
        {"Host", "ignored.example.com"}, {"Connection", "X-Hop-Secret, keep-alive"},
        {"X-Hop-Secret", "drop-me"},     {"X-Trace-Id", "req-1"},
        {"Accept", "application/json"},
    };
    const RequestNormalizationResult ref1 =
        normalize_validated_public_request(policy, "/@workerlet/alpha/items?limit=10", req1);
    require(ref1.ok, "reference normalization #1 failed");
    require(normalize_validated_public_request_into(policy, "/@workerlet/alpha/items?limit=10",
                                                    req1, &app, &url, &flat_headers, &err),
            "into normalization #1 failed");
    require(app == ref1.request.application && url == ref1.request.url,
            "into normalization #1 app/url mismatch");
    require(flat_headers.size() == ref1.request.headers.size() && flat_headers.size() == 2,
            "into normalization #1 header count mismatch");
    for (std::size_t i = 0; i < flat_headers.size(); ++i) {
        require(flat_headers.name_at(i) == ref1.request.headers[i].name &&
                    flat_headers.value_at(i) == ref1.request.headers[i].value,
                "into normalization #1 header mismatch");
    }

    // Reuse the same buffers for a second request with different headers,
    // including mixed-case header names, empty value, stripped hop-by-hop/
    // forwarding fields, and a query string containing dots (allowed in query).
    const std::vector<PublicRequestHeaderView> req2 = {
        {"Host", "ignored.example.com"}, {"X-Forwarded-For", "10.0.0.1"},
        {"Keep-Alive", "timeout=5"},     {"X-Empty-Val", ""},
        {"X-Custom", "second"},
    };
    require(normalize_validated_public_request_into(policy, "/@workerlet/beta/ping?v=1.2.3", req2,
                                                    &app, &url, &flat_headers, &err),
            "into normalization #2 failed");
    require(app == "beta" && url == "https://public.example.com:443/ping?v=1.2.3",
            "into normalization #2 app/url mismatch");
    require(flat_headers.size() == 2 && flat_headers.name_at(0) == "x-empty-val" &&
                flat_headers.value_at(0).empty() && flat_headers.name_at(1) == "x-custom" &&
                flat_headers.value_at(1) == "second",
            "into normalization #2 reused flat headers mismatch");

    // Failed normalization clears all outputs while reporting the error.
    const std::vector<PublicRequestHeaderView> bad_req = {
        {"X-Custom", "missing-host"},
    };
    require(!normalize_validated_public_request_into(policy, "/@workerlet/beta/ping", bad_req, &app,
                                                     &url, &flat_headers, &err),
            "into normalization should fail when Host is missing");
    require(app.empty() && url.empty() && flat_headers.empty(),
            "into normalization must clear outputs on error");
    require(err.code == RequestNormalizationErrorCode::kInvalidHeader,
            "into normalization error code mismatch");
}

void test_first_char_header_dispatch_and_target_dot_fast_path() {
    // 1) Exhaustively test every first-letter branch in stripped hop-by-hop /
    // forwarding dispatch alongside same-initial end-to-end headers that MUST
    // survive intact (zero false positives, zero false negatives).
    const RequestRoutingPolicy policy = path_policy();
    const std::vector<PublicRequestHeaderView> headers = {
        {"Host", "ignored.example.com"},
        // Stripped: f, k, p, t, u, x, c
        {"Forwarded", "for=192.0.2.1"},
        {"Keep-Alive", "timeout=5"},
        {"Proxy-Connection", "keep-alive"},
        {"TE", "trailers"},
        {"Trailer", "Expires"},
        {"Transfer-Encoding", "chunked"},
        {"Upgrade", "h2c"},
        {"X-Real-IP", "203.0.113.1"},
        {"X-Forwarded-For", "203.0.113.1"},
        {"X-Forwarded-Proto", "https"},
        {"workerlet-App", "spoofed"},
        // Preserved same-initial headers: f, k, p, t, u, x, c, h
        {"From", "ops@example.com"},
        {"Key", "abc"},
        {"Pragma", "no-cache"},
        {"Traceparent", "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01"},
        {"User-Agent", "workerlet-test/1.0"},
        {"X-Request-Id", "req-99"},
        {"Content-Type", "application/json"},
        {"Host-Extra", "keep-me"},
    };
    std::string app;
    std::string url;
    FlatHeaderList out;
    RequestNormalizationError err;
    require(normalize_validated_public_request_into(policy,
                                                    "/@workerlet/alpha/v1.2/item.json?q=..&p=%2e",
                                                    headers, &app, &url, &out, &err),
            "target with safe path dots and query dot segments must succeed");
    require(app == "alpha" && url == "https://public.example.com:443/v1.2/item.json?q=..&p=%2e",
            "safe dot target rewrite mismatch");
    const std::vector<std::pair<std::string_view, std::string_view>> expected = {
        {"from", "ops@example.com"},
        {"key", "abc"},
        {"pragma", "no-cache"},
        {"traceparent", "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01"},
        {"user-agent", "workerlet-test/1.0"},
        {"x-request-id", "req-99"},
        {"content-type", "application/json"},
        {"host-extra", "keep-me"},
    };
    require(out.size() == expected.size(),
            "first-letter dispatch preserved/stripped header count mismatch");
    for (std::size_t i = 0; i < expected.size(); ++i) {
        require(out.name_at(i) == expected[i].first && out.value_at(i) == expected[i].second,
                "first-letter dispatch header mismatch");
    }

    // 2) Dot-segment fast-path edge cases: encoded dot segments with no raw '.'
    // in path must STILL be rejected; raw dot segments must STILL be rejected;
    // clean paths with no '.' and no '%' pass via fast path.
    const std::vector<PublicRequestHeaderView> minimal = {{"Host", "example.com"}};
    for (const std::string_view bad_target : {
             std::string_view("/@workerlet/alpha/./secret"),
             std::string_view("/@workerlet/alpha/a/../b"),
             std::string_view("/@workerlet/alpha/%2e/secret"),
             std::string_view("/@workerlet/alpha/%2E%2e/secret"),
             std::string_view("/@workerlet/alpha/.."),
             std::string_view("/@workerlet/alpha/%2e%2e"),
         }) {
        require(!normalize_validated_public_request_into(policy, bad_target, minimal, &app, &url,
                                                         &out, &err),
                "dot or percent-encoded dot segment must be rejected");
        require(err.code == RequestNormalizationErrorCode::kInvalidTarget,
                "dot segment rejection must report kInvalidTarget");
    }
    require(normalize_validated_public_request_into(policy, "/@workerlet/alpha/clean/path?x=1",
                                                    minimal, &app, &url, &out, &err),
            "clean target without dot or percent must succeed");
    require(url == "https://public.example.com:443/clean/path?x=1", "clean target URL mismatch");
}

} // namespace

int main() {
    test_websocket_handshake_fields();
    test_single_and_custom_header_routing();
    test_normalize_into_reusable_flat_headers();
    test_first_char_header_dispatch_and_target_dot_fast_path();
    test_forwarded_headers_never_change_subdomain_url();
    test_path_rewrite_table_and_fixed_origin();
    test_trusted_header_route_uses_only_workerlet_app();
    test_target_syntax_fails_closed();
    test_path_route_rejects_ambiguous_or_missing_app_segment();
    test_authority_and_suffix_validation();
    test_non_header_routes_ignore_and_strip_workerlet_app();
    test_hop_by_hop_and_connection_nominated_headers_are_removed();
    test_framing_is_not_reinterpreted_by_normalization();
    test_header_routing_trust_and_cardinality();
    test_header_syntax_and_resource_limits();
    test_successful_result_owns_all_strings();
    return 0;
}
