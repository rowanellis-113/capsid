// Frozen RED: host_policy_compiler (M1D + M2 static-pool boundary).
//
// Covers the Host/App effective-config compiler:
//   - a legal App request compiles to the effective intersection;
//   - modules, env, fs read, fetch, storage/stdio and worker/resource
//     overreach each reject;
//   - a fixed N/N static pool compiles within the Host worker ceiling, while
//     elastic/mismatched or over-ceiling pools reject;
//   - rule ids are stable and unique;
//   - effective.json records names, sources, key ids and opaque revisions
//     only — a canary value never appears;
//   - digests are deterministic.

#include "common/capability_policy.h"
#include "host/config.h"
#include "host/host_config_model.h"
#include "host/policy_compiler.h"

#include <cstdlib>
#include <cstdint>
#include <iostream>
#include <limits>
#include <string>

namespace {

void fail(const std::string& message) {
    std::cerr << "FAIL: " << message << std::endl;
    std::exit(1);
}

void require(bool condition, const std::string& message) {
    if (!condition) {
        fail(message);
    }
}

workerlet::host::HostPolicy default_host() {
    workerlet::host::HostPolicy host;
    host.module_allowlist = {"workerlet:env", "workerlet:fs", "workerlet:utils"};
    host.env_patterns = {"APP_*"};
    host.env_deny_patterns = {"APP_SECRET"};
    host.fs_read_roots = {"/srv/app"};
    host.fetch_targets = {{"api.example", {443}}};
    host.storage_allowed = true;
    host.stdio_allowed = false;
    host.max_workers = 1;
    host.max_requests_per_worker = 10000;
    host.max_worker_memory_bytes = 256U * 1024U * 1024U;
    host.strict_sandbox = true;
    return host;
}

workerlet::host::AppRequest legal_app() {
    workerlet::host::AppRequest app;
    app.modules = {"workerlet:env", "workerlet:utils"};
    workerlet::host::AppRequest::EnvRequest token;
    token.name = "APP_TOKEN";
    token.from_secret = true;
    token.secret_key_id = "api-token";
    app.env.push_back(token);
    app.fs_read = {"/srv/app/public"};
    app.fetch = {{"api.example", {443}}};
    app.storage = true;
    app.stdio = false;
    app.requests_per_worker = 1000;
    app.memory_bytes = 64U * 1024U * 1024U;

    return app;
}

} // namespace

int main() {
    using workerlet::host::compile_policy;
    using workerlet::host::EffectiveEnvEntry;
    using workerlet::host::PolicyCompileResult;

    const std::string canary = "canary-7d2f9c4e-11ab-4cde-9f01-23456789abcd";

    // 1. Legal request compiles to the effective intersection.
    {
        EffectiveEnvEntry resolved;
        resolved.name = "APP_TOKEN";
        resolved.from_secret = true;
        resolved.secret_key_id = "api-token";
        resolved.secret_revision = "file-v1:1:2:3:4:5";
        const PolicyCompileResult result = compile_policy(default_host(), legal_app(), {resolved});
        require(result.ok, "legal app rejected: " + result.error);
        require(result.effective.modules.size() == 2, "module intersection wrong");
        require(result.effective.env.size() == 1 &&
                    result.effective.env[0].secret_key_id == "api-token" &&
                    result.effective.env[0].secret_revision == "file-v1:1:2:3:4:5",
                "env entry wrong");
        require(result.effective.fs_read.size() == 1 &&
                    result.effective.fs_read[0] == "/srv/app/public",
                "fs intersection wrong");
        require(result.effective.effective_json.find(canary) == std::string::npos,
                "effective.json leaked a value");
    }

    // 2. Module overreach rejects.
    {
        workerlet::host::AppRequest app = legal_app();
        app.modules.push_back("workerlet:process"); // not in the allowlist
        const PolicyCompileResult result = compile_policy(default_host(), app, {});
        require(!result.ok && result.error.find("module") != std::string::npos,
                "module overreach accepted");
    }

    // 3. Env overreach rejects (pattern + denial).
    {
        workerlet::host::AppRequest app = legal_app();
        workerlet::host::AppRequest::EnvRequest uncovered;
        uncovered.name = "OTHER_VAR";
        app.env.push_back(uncovered);
        require(!compile_policy(default_host(), app, {}).ok, "uncovered env accepted");

        workerlet::host::AppRequest denied = legal_app();
        workerlet::host::AppRequest::EnvRequest blocked;
        blocked.name = "APP_SECRET"; // host deny pattern
        denied.env.push_back(blocked);
        require(!compile_policy(default_host(), denied, {}).ok, "denied env accepted");
    }

    // 4. fs overreach rejects (outside roots + traversal).
    {
        workerlet::host::AppRequest app = legal_app();
        app.fs_read = {"/etc/passwd"};
        require(!compile_policy(default_host(), app, {}).ok, "fs path outside roots accepted");
        workerlet::host::AppRequest traversal = legal_app();
        traversal.fs_read = {"/srv/app/../../etc"};
        require(!compile_policy(default_host(), traversal, {}).ok, "fs traversal accepted");
    }

    // 4b. fs deny compiles to a DENY rule inside the allow roots; deny
    // paths outside the roots, traversal and duplicates all reject.
    {
        workerlet::host::AppRequest app = legal_app();
        app.fs_read = {"/srv/app"};
        app.fs_read_deny = {"/srv/app/private"};
        EffectiveEnvEntry resolved;
        resolved.name = "APP_TOKEN";
        resolved.from_secret = true;
        resolved.secret_key_id = "api-token";
        resolved.secret_revision = "file-v1:1:2:3:4:5";
        const PolicyCompileResult result = compile_policy(default_host(), app, {resolved});
        require(result.ok, "legal fs deny rejected: " + result.error);
        require(result.effective.fs_read_deny.size() == 1 &&
                    result.effective.fs_read_deny[0] == "/srv/app/private",
                "fs deny path wrong");
        require(result.effective.fs_deny_rule_ids.size() == 1 &&
                    result.effective.fs_deny_rule_ids[0] != 0,
                "fs deny rule id missing");
        require(result.effective.effective_json.find("\"fsDeny\"") != std::string::npos &&
                    result.effective.effective_json.find("/srv/app/private") != std::string::npos,
                "effective.json lost the fs deny rule");

        workerlet::host::RuntimePolicy runtime_policy;
        std::string build_error;
        require(workerlet::host::build_runtime_policy(result.effective,
                                                      {{"APP_TOKEN", "value-not-persisted"}},
                                                      &runtime_policy, &build_error),
                "fs deny descriptor build failed: " + build_error);
        bool found_deny = false;
        for (const workerlet_permission_rule& rule : runtime_policy.rules) {
            if (rule.permission == WORKERLET_PERMISSION_READ &&
                rule.action == WORKERLET_PERMISSION_DENY &&
                rule.resource == std::string("/srv/app/private")) {
                found_deny = true;
            }
        }
        require(found_deny, "fs deny did not become a DENY rule");

        workerlet::host::AppRequest outside = legal_app();
        outside.fs_read = {"/srv/app"};
        outside.fs_read_deny = {"/etc/passwd"};
        require(!compile_policy(default_host(), outside, {}).ok, "fs deny outside roots accepted");
        workerlet::host::AppRequest traversal = legal_app();
        traversal.fs_read = {"/srv/app"};
        traversal.fs_read_deny = {"/srv/app/../../etc"};
        require(!compile_policy(default_host(), traversal, {}).ok, "fs deny traversal accepted");
        workerlet::host::AppRequest duplicate = legal_app();
        duplicate.fs_read = {"/srv/app"};
        duplicate.fs_read_deny = {"/srv/app/private", "/srv/app/private"};
        require(!compile_policy(default_host(), duplicate, {}).ok, "duplicate fs deny accepted");
    }

    // 5. Fetch overreach rejects.
    {
        workerlet::host::AppRequest app = legal_app();
        app.fetch = {{"evil.example", {443}}};
        require(!compile_policy(default_host(), app, {}).ok, "fetch host outside targets accepted");
        workerlet::host::AppRequest port = legal_app();
        port.fetch = {{"api.example", {8443}}};
        require(!compile_policy(default_host(), port, {}).ok,
                "fetch port outside targets accepted");
    }

    // Separate fetch entries on one host form one canonical port union.
    {
        auto host = default_host();
        host.fetch_targets = {
            {"api.example", {443}}, {"api.example", {8443}}, {"api.example", {443}}};
        auto app = legal_app();
        app.env.clear();
        app.fetch = {{"api.example", {8443}}, {"api.example", {443, 443}}, {"api.example", {8443}}};
        const auto first = compile_policy(host, app, {});
        require(first.ok, "separate ports on one fetch host must compile");
        require(first.effective.fetch.size() == 1 &&
                    first.effective.fetch[0].ports == std::vector<std::uint16_t>({443, 8443}) &&
                    first.effective.fetch_rule_ids.size() == 1,
                "one stable fetch rule must contain the exact merged ports");
        host.fetch_targets = {{"api.example", {8443, 443}}};
        app.fetch = {{"api.example", {443, 8443}}};
        const auto second = compile_policy(host, app, {});
        require(
            second.ok && first.effective.effective_json == second.effective.effective_json &&
                first.effective.effective_digest == second.effective.effective_digest &&
                first.effective.app_config_digest == second.effective.app_config_digest &&
                first.effective.rule_ids == second.effective.rule_ids,
            "equivalent fetch port unions must retain canonical configuration, digests and ids");
        app.fetch.push_back({"api.example", {9443}});
        require(!compile_policy(host, app, {}).ok,
                "merging fetch entries must not allow an unlisted port");
        app.fetch = {{"api.example", {}}, {"api.example", {443}}};
        require(!compile_policy(host, app, {}).ok,
                "a finite Host port set cannot cover an any-port App entry");
        host.fetch_targets.push_back({"api.example", {}});
        const auto any = compile_policy(host, app, {});
        require(any.ok && any.effective.fetch.size() == 1 && any.effective.fetch[0].ports.empty(),
                "an explicit any-port entry must survive normalization without being narrowed");
    }

    // 6. storage/stdio overreach rejects.
    {
        workerlet::host::AppRequest app = legal_app();
        app.stdio = true; // host disallows stdio
        require(!compile_policy(default_host(), app, {}).ok, "stdio overreach accepted");
    }

    // 7. Worker/resource overreach rejects.
    {
        workerlet::host::AppRequest app = legal_app();
        app.requests_per_worker = 100000; // > host maximum
        require(!compile_policy(default_host(), app, {}).ok, "request rate overreach accepted");
        workerlet::host::AppRequest memory = legal_app();
        memory.memory_bytes = 512U * 1024U * 1024U;
        require(!compile_policy(default_host(), memory, {}).ok, "memory overreach accepted");
        workerlet::host::AppRequest oversized_window = legal_app();
        oversized_window.requests_per_worker =
            static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max()) + 1;
        oversized_window.env.clear();
        workerlet::host::HostPolicy unlimited_request_host = default_host();
        unlimited_request_host.max_requests_per_worker = 0;
        const PolicyCompileResult oversized_result =
            compile_policy(unlimited_request_host, oversized_window, {});
        require(!oversized_result.ok && oversized_result.error.find("worker") != std::string::npos,
                "request window above the Runtime limit accepted");
    }

    // 7b. E-1 admission queue (pool.queue*, §10.3): the App queue must not
    // exceed the Host maximums; a Host maximum of 0 leaves the App free.
    // The effective config carries the compiled queue into the data plane.
    {
        workerlet::host::AppRequest queued = legal_app();
        queued.has_queue_requests = true;
        queued.queue_requests = 16;
        queued.queue_timeout_ms = 5000;
        // legal_app() requests one secret; the resolved set must match.
        EffectiveEnvEntry resolved;
        resolved.name = "APP_TOKEN";
        resolved.from_secret = true;
        resolved.secret_key_id = "api-token";
        resolved.secret_revision = "file-v1:1:2:3:4:5";
        {
            const PolicyCompileResult result = compile_policy(default_host(), queued, {resolved});
            require(result.ok, "legal queue rejected: " + result.error);
            require(result.effective.queue_requests == 16 &&
                        result.effective.queue_timeout_ms == 5000,
                    "effective config lost the queue fields");
            require(result.effective.effective_json.find("\"queueRequests\":16") !=
                            std::string::npos &&
                        result.effective.effective_json.find("\"queueTimeoutMs\":5000") !=
                            std::string::npos,
                    "effective.json lost the queue fields");
            for (const char* key :
                 {"queueHeaderBytes", "maxStreamingInflightPerWorker", "streamIdleTimeoutMs",
                  "writeTimeoutMs", "processAddressBytes"}) {
                require(result.effective.effective_json.find(key) == std::string::npos,
                        std::string("retired application setting in effective.json: ") + key);
            }
        }

        workerlet::host::HostPolicy capped = default_host();
        capped.max_queue_requests = 8;
        workerlet::host::AppRequest deep = queued;
        deep.has_queue_requests = true;
        deep.queue_requests = 16;
        const PolicyCompileResult deep_result = compile_policy(capped, deep, {resolved});
        require(!deep_result.ok && deep_result.error.find("queue") != std::string::npos,
                "queue depth above the Host maximum accepted");

        workerlet::host::HostPolicy timeout_capped = default_host();
        timeout_capped.max_queue_timeout_ms = 1000;
        const PolicyCompileResult timeout_result =
            compile_policy(timeout_capped, queued, {resolved});
        require(!timeout_result.ok && timeout_result.error.find("queue") != std::string::npos,
                "queue timeout above the Host maximum accepted");
    }

    // 8. M2 static pools accept fixed N/N within the Host ceiling. The
    // compiler enforces pool field exclusivity and Host ceilings for direct callers.
    {
        workerlet::host::HostPolicy host = default_host();
        host.max_workers = 4;
        workerlet::host::AppRequest fixed = legal_app();
        fixed.env.clear();
        fixed.workers = 3;
        fixed.has_workers = true;
        const PolicyCompileResult compiled = compile_policy(host, fixed, {});
        require(compiled.ok,
                "fixed 3/3 static pool below Host ceiling rejected: " + compiled.error);
        require(compiled.effective.workers == 3 && compiled.effective.min_ready == 3,
                "effective config lost the fixed pool size");
        require(compiled.effective.effective_json.find("\"workers\":3,\"minReady\":3") !=
                    std::string::npos,
                "effective.json lost the fixed pool contract or broke the "
                "M1D canonical layout");

        workerlet::host::AppRequest elastic = fixed;
        elastic.has_min_ready = true;
        elastic.min_ready = 2;
        const PolicyCompileResult elastic_result = compile_policy(host, elastic, {});
        require(!elastic_result.ok && elastic_result.error.find("pool") != std::string::npos,
                "pool.workers combined with minReady was accepted");

        workerlet::host::AppRequest over_ceiling = fixed;
        over_ceiling.workers = 5;
        over_ceiling.min_ready = 5;
        const PolicyCompileResult ceiling_result = compile_policy(host, over_ceiling, {});
        require(!ceiling_result.ok && ceiling_result.error.find("worker") != std::string::npos,
                "App pool above the Host worker ceiling was accepted");

        workerlet::host::HostPolicy unbounded = host;
        unbounded.max_workers = 0;
        const PolicyCompileResult unbounded_result = compile_policy(unbounded, fixed, {});
        require(!unbounded_result.ok && unbounded_result.error.find("worker") != std::string::npos,
                "unbounded Host worker capacity was accepted");
        // Isolation is host-decided only: AppRequest has no isolation
        // field by construction.
    }

    // 8b. Any-port App vs finite Host ports rejects; Host maximum = 0
    // means unlimited; a suffix wildcard pattern rejects.
    {
        workerlet::host::AppRequest app = legal_app();
        app.fetch = {{"api.example", {}}}; // any port
        require(!compile_policy(default_host(), app, {}).ok,
                "any-port request against finite Host ports accepted");

        workerlet::host::HostPolicy unlimited = default_host();
        unlimited.max_requests_per_worker = 0;
        unlimited.max_worker_memory_bytes = 0;
        EffectiveEnvEntry resolved;
        resolved.name = "APP_TOKEN";
        resolved.from_secret = true;
        resolved.secret_key_id = "api-token";
        resolved.secret_revision = "file-v1:1:2:3:4:5";
        const PolicyCompileResult unlimited_result =
            compile_policy(unlimited, legal_app(), {resolved});
        require(unlimited_result.ok, "finite app values rejected against unlimited Host");

        workerlet::host::HostPolicy bad_pattern = default_host();
        bad_pattern.env_patterns = {"*SUFFIX"}; // not part of the grammar
        require(!compile_policy(bad_pattern, legal_app(), {resolved}).ok,
                "suffix wildcard pattern accepted");
    }

    // 8c. Inexact resolved secret sets reject: missing, duplicate, extra.
    {
        EffectiveEnvEntry resolved;
        resolved.name = "APP_TOKEN";
        resolved.from_secret = true;
        resolved.secret_key_id = "api-token";
        resolved.secret_revision = "file-v1:1:2:3:4:5";
        // Missing: the request has one env entry, none resolved.
        require(!compile_policy(default_host(), legal_app(), {}).ok,
                "missing resolved secret accepted");
        // Extra: a resolved entry not requested.
        EffectiveEnvEntry extra;
        extra.name = "APP_OTHER";
        extra.from_secret = true;
        extra.secret_key_id = "other";
        extra.secret_revision = "file-v1:9:9:9:9:9";
        require(!compile_policy(default_host(), legal_app(), {resolved, extra}).ok,
                "extra resolved secret accepted");
        // Duplicate resolved names.
        require(!compile_policy(default_host(), legal_app(), {resolved, resolved}).ok,
                "duplicate resolved secret accepted");
    }

    // 8d. Input permutation: the same semantics in a different order
    // produce the same effective JSON and digests.
    {
        EffectiveEnvEntry resolved;
        resolved.name = "APP_TOKEN";
        resolved.from_secret = true;
        resolved.secret_key_id = "api-token";
        resolved.secret_revision = "file-v1:1:2:3:4:5";

        workerlet::host::AppRequest order_a = legal_app();
        workerlet::host::AppRequest order_b = legal_app();
        // Reorder modules and env requests.
        order_b.modules = {"workerlet:utils", "workerlet:env"};
        workerlet::host::AppRequest::EnvRequest second;
        second.name = "APP_REGION";
        second.literal = "eu";
        order_a.env.push_back(second);
        order_b.env.insert(order_b.env.begin(), second);
        EffectiveEnvEntry resolved_region;
        resolved_region.name = "APP_REGION";
        resolved_region.from_secret = false;
        resolved_region.literal = "eu";
        const PolicyCompileResult result_a =
            compile_policy(default_host(), order_a, {resolved, resolved_region});
        const PolicyCompileResult result_b =
            compile_policy(default_host(), order_b, {resolved, resolved_region});
        require(result_a.ok && result_b.ok, "permutation compile failed");
        require(result_a.effective.effective_json == result_b.effective.effective_json,
                "permutation changed effective.json");
        require(result_a.effective.effective_digest == result_b.effective.effective_digest,
                "permutation changed the effective digest");
        require(result_a.effective.rule_ids == result_b.effective.rule_ids,
                "permutation changed rule ids");
    }

    // 9. Rule ids stable and unique.
    {
        EffectiveEnvEntry resolved;
        resolved.name = "APP_TOKEN";
        resolved.from_secret = true;
        resolved.secret_key_id = "api-token";
        resolved.secret_revision = "file-v1:1:2:3:4:5";
        const PolicyCompileResult first = compile_policy(default_host(), legal_app(), {resolved});
        const PolicyCompileResult second = compile_policy(default_host(), legal_app(), {resolved});
        require(first.ok && second.ok, "legal app failed on second compile");
        require(first.effective.rule_ids.size() == second.effective.rule_ids.size(),
                "rule id count changed");
        for (std::size_t index = 0; index < first.effective.rule_ids.size(); ++index) {
            require(first.effective.rule_ids[index].first ==
                            second.effective.rule_ids[index].first &&
                        first.effective.rule_ids[index].second ==
                            second.effective.rule_ids[index].second,
                    "rule ids not stable");
        }
        for (std::size_t a = 0; a < first.effective.rule_ids.size(); ++a) {
            for (std::size_t b = a + 1; b < first.effective.rule_ids.size(); ++b) {
                require(first.effective.rule_ids[a].first != first.effective.rule_ids[b].first,
                        "rule id collision");
            }
        }
        for (const auto& entry : first.effective.rule_ids) {
            require(entry.first != 0, "zero rule id");
        }
    }

    // 10. Deterministic digests + no secret values in any output.
    {
        EffectiveEnvEntry resolved;
        resolved.name = "APP_TOKEN";
        resolved.from_secret = true;
        resolved.secret_key_id = "api-token";
        resolved.secret_revision = "file-v1:1:2:3:4:5";
        const PolicyCompileResult first = compile_policy(default_host(), legal_app(), {resolved});
        const PolicyCompileResult second = compile_policy(default_host(), legal_app(), {resolved});
        require(first.effective.app_config_digest == second.effective.app_config_digest &&
                    first.effective.effective_digest == second.effective.effective_digest,
                "digests not deterministic");
        require(first.effective.effective_json.find("file-v1") != std::string::npos,
                "revision missing from effective.json");
        require(first.effective.effective_json.find(canary) == std::string::npos &&
                    first.effective.effective_json.find("sk-live") == std::string::npos,
                "secret value leaked into effective.json");
    }

    // Request deadlines must survive policy compilation, honor tier
    // precedence/ceilings, and participate in both configuration identities.
    {
        workerlet::host::HostPolicy host;
        host.strict_sandbox = false;
        workerlet::host::AppRequest app;
        const auto defaults = compile_policy(host, app, {});
        require(defaults.ok && defaults.effective.request_timeout_ms == 30000 &&
                    defaults.effective.requests_per_worker == 64,
                "omitted fields must select the Config v2 builtins");
        app.request_timeout_ms = 120;
        const auto first = compile_policy(host, app, {});
        require(first.ok && first.effective.request_timeout_ms == 120,
                "explicit timeout lost in effective policy");
        require(first.effective.effective_json.find("\"requestTimeoutMs\":120") !=
                    std::string::npos,
                "effective policy omits the selected timeout");
        app.request_timeout_ms = 121;
        const auto second = compile_policy(host, app, {});
        require(second.ok &&
                    first.effective.app_config_digest != second.effective.app_config_digest &&
                    first.effective.effective_digest != second.effective.effective_digest,
                "different request deadlines share a configuration identity");
        host.default_request_timeout_ms = 100;
        host.max_request_timeout_ms = 120;
        require(!compile_policy(host, app, {}).ok, "App deadline exceeded Host ceiling");
        app.request_timeout_ms = 120;
        require(compile_policy(host, app, {}).effective.request_timeout_ms == 120,
                "App deadline did not override the Host default");
        app.request_timeout_ms = 0;
        require(compile_policy(host, app, {}).effective.request_timeout_ms == 100,
                "Host default deadline ignored");
        host.default_request_timeout_ms = 0;
        require(compile_policy(host, app, {}).effective.request_timeout_ms == 120,
                "Runtime fallback escaped a smaller Host ceiling");
        host.default_request_timeout_ms = 200;
        require(!compile_policy(host, app, {}).ok, "inconsistent Host timeout tiers accepted");
        host = {};
        app.request_timeout_ms = std::numeric_limits<std::uint64_t>::max();
        require(!compile_policy(host, app, {}).ok, "unsupported worker timeout width accepted");
    }

    // Equivalent IPv6 spellings have one authority identity; a neighboring
    // literal or a wider port request must still fail the Host intersection.
    {
        workerlet::host::FetchTarget host_target, app_target;
        require(
            workerlet::host::parse_outbound_target_text("[::1]:443", &host_target) &&
                workerlet::host::parse_outbound_target_text("[0:0:0:0:0:0:0:1]:443", &app_target),
            "equivalent numeric IPv6 authorities did not parse");
        workerlet::host::HostPolicy host;
        host.strict_sandbox = false;
        host.fetch_targets = {host_target};
        workerlet::host::AppRequest app;
        app.fetch = {app_target};
        const auto first = compile_policy(host, app, {});
        require(first.ok && first.effective.fetch.size() == 1 &&
                    first.effective.fetch[0].host == "::1" &&
                    first.effective.fetch[0].ports == std::vector<std::uint16_t>({443}),
                "IPv6 authority did not survive the effective intersection");
        app.fetch = {host_target};
        require(compile_policy(host, app, {}).effective.effective_digest ==
                    first.effective.effective_digest,
                "equivalent IPv6 spellings changed the effective identity");
        app.fetch[0].ports.push_back(8443);
        require(!compile_policy(host, app, {}).ok, "IPv6 App widened the Host port set");
        app.fetch[0].ports.clear();
        require(!compile_policy(host, app, {}).ok,
                "IPv6 App widened a finite Host grant to every port");
        app.fetch[0] = {"::2", {443}};
        require(!compile_policy(host, app, {}).ok,
                "neighboring IPv6 literal inherited another address grant");
    }

    // Config v2 symmetric 8-leaf inheritance: app ?? host.defaults ?? builtin,
    // clamped/rejected against host.maximums.
    {
        workerlet::host::HostPolicy host;
        host.max_workers = 16;
        host.max_pool_workers = 8;
        host.default_workers = 3;
        host.default_request_timeout_ms = 5000;
        host.max_request_timeout_ms = 10000;
        host.default_requests_per_worker = 32;
        host.max_requests_per_worker = 100;
        host.default_worker_memory_bytes = 256ULL * 1024 * 1024;
        host.max_worker_memory_bytes = 512ULL * 1024 * 1024;
        host.default_js_heap_bytes = 64ULL * 1024 * 1024;
        host.max_js_heap_bytes = 128ULL * 1024 * 1024;
        host.default_file_descriptors = 64;
        host.max_file_descriptors = 128;
        host.has_default_queue_requests = true;
        host.default_queue_requests = 48;
        host.max_queue_requests = 64;
        host.default_queue_timeout_ms = 4000;
        host.max_queue_timeout_ms = 8000;

        workerlet::host::AppRequest app;
        app.workers = 0;
        app.min_ready = 0;
        const auto inherited = compile_policy(host, app, {});
        require(inherited.ok, "v2 inheritance compile failed: " + inherited.error);
        require(inherited.effective.workers == 3 && inherited.effective.min_ready == 3 &&
                    inherited.effective.request_timeout_ms == 5000 &&
                    inherited.effective.requests_per_worker == 32 &&
                    inherited.effective.memory_bytes == 256ULL * 1024 * 1024 &&
                    inherited.effective.js_heap_bytes == 64ULL * 1024 * 1024 &&
                    inherited.effective.file_descriptors == 64 &&
                    inherited.effective.queue_requests == 48 &&
                    inherited.effective.queue_timeout_ms == 4000,
                "v2 symmetric defaults did not propagate");

        // Explicit app queueRequests: 0 overrides non-zero host default.
        app.has_queue_requests = true;
        app.queue_requests = 0;
        const auto zero_override = compile_policy(host, app, {});
        require(zero_override.ok && zero_override.effective.queue_requests == 0,
                "explicit app-v2 queueRequests=0 did not override host default");

        // Builtin clamping when neither app nor host.defaults sets timeout/maxInflight.
        workerlet::host::HostPolicy small_max;
        small_max.max_workers = 4;
        small_max.max_request_timeout_ms = 2000;
        small_max.max_requests_per_worker = 16;
        workerlet::host::AppRequest minimal_app;
        minimal_app.workers = 0;
        minimal_app.min_ready = 0;
        const auto clamped = compile_policy(small_max, minimal_app, {});
        require(clamped.ok && clamped.effective.workers == 1 &&
                    clamped.effective.request_timeout_ms == 2000 &&
                    clamped.effective.requests_per_worker == 16,
                "v2 builtins did not clamp to host.maximums");

        // Overreach above host.maximums.pool.workers rejects.
        app.has_workers = true;
        app.workers = 9;
        app.min_ready = 9;
        require(!compile_policy(host, app, {}).ok,
                "app-v2 pool.workers over maximums.pool.workers accepted");
        require(workerlet::host::effective_max_request_body_bytes(64ULL * 1024 * 1024) ==
                        16ULL * 1024 * 1024 &&
                    workerlet::host::effective_max_request_body_bytes(256ULL * 1024 * 1024) ==
                        64ULL * 1024 * 1024,
                "effective_max_request_body_bytes formula mismatch");
    }

    // Config v2 elastic pools & scale-to-zero builtin queue defaults (64 / 5s).
    {
        workerlet::host::HostPolicy host;
        host.max_workers = 16;
        host.max_pool_workers = 8;

        workerlet::host::AppRequest s2z;
        s2z.workers = 0;
        s2z.min_ready = 0;
        s2z.has_min_ready = true;
        s2z.has_max_workers = true;
        s2z.max_workers = 6;
        const auto compiled_s2z = compile_policy(host, s2z, {});
        require(compiled_s2z.ok, "scale-to-zero v2 pool rejected: " + compiled_s2z.error);
        require(compiled_s2z.effective.min_ready == 0 && compiled_s2z.effective.workers == 6 &&
                    compiled_s2z.effective.idle_timeout_ms == 60000 &&
                    compiled_s2z.effective.queue_requests == 64 &&
                    compiled_s2z.effective.queue_timeout_ms == 5000,
                "scale-to-zero defaults (60s idle, 64 queue, 5s queueTimeout) mismatch");

        // Explicit queueRequests=0 disables queuing even on scale-to-zero.
        workerlet::host::AppRequest no_queue = s2z;
        no_queue.has_queue_requests = true;
        no_queue.queue_requests = 0;
        const auto compiled_nq = compile_policy(host, no_queue, {});
        require(compiled_nq.ok && compiled_nq.effective.queue_requests == 0,
                "explicit queueRequests=0 on scale-to-zero did not override builtin 64");

        // minReady > maxWorkers rejects in compiler defense-in-depth.
        workerlet::host::AppRequest invalid_bounds = s2z;
        invalid_bounds.min_ready = 5;
        invalid_bounds.max_workers = 3;
        require(!compile_policy(host, invalid_bounds, {}).ok,
                "elastic minReady > maxWorkers accepted");
    }

    // v0.4.2 worker resource limits: Host-only maximums, inherited-heap conflict,
    // spawn ABI bounds, 512/384 MiB budget, and all-omitted golden identity.
    {
        constexpr std::uint64_t kMiB = 1024ULL * 1024ULL;
        constexpr std::uint64_t kGiB = 1024ULL * kMiB;

        workerlet::host::HostPolicy empty_host;
        empty_host.max_workers = 1;
        empty_host.strict_sandbox = true;
        workerlet::host::AppRequest empty_app;
        const auto golden = compile_policy(empty_host, empty_app, {});
        require(golden.ok, "all-omitted v2 baseline rejected: " + golden.error);
        require(golden.effective.memory_bytes == 0 && golden.effective.js_heap_bytes == 0 &&
                    golden.effective.file_descriptors == 0,
                "all-omitted v2 baseline must preserve zero sentinels");
        require(golden.effective.effective_digest ==
                    "2ceb89142d45878c2921b04133e2889f8253b87617dd3041fa136cd13dd500bd",
                "all-omitted v2 golden effective_digest changed: " +
                    golden.effective.effective_digest);

        // 1. Host-only maximums (96MiB / 32MiB / 16), app and defaults omitted.
        workerlet::host::HostPolicy host_max_only = empty_host;
        host_max_only.max_worker_memory_bytes = 96ULL * kMiB;
        host_max_only.max_js_heap_bytes = 32ULL * kMiB;
        host_max_only.max_file_descriptors = 16;
        const auto max_only = compile_policy(host_max_only, empty_app, {});
        require(max_only.ok, "Host-only maximums rejected: " + max_only.error);
        require(max_only.effective.memory_bytes == 96ULL * kMiB &&
                    max_only.effective.js_heap_bytes == 32ULL * kMiB &&
                    max_only.effective.file_descriptors == 16,
                "Host-only maximums did not resolve to 96MiB / 32MiB / 16");
        require(max_only.effective.effective_digest != golden.effective.effective_digest,
                "Host-only maximums must produce a distinct effective_digest");
        require(max_only.effective.app_config_digest == golden.effective.app_config_digest,
                "identical App input must keep stable app_config_digest");

        // 1b. Host-only maximums.worker.jsHeap=32MiB (no memoryMax anywhere):
        //     jsHeap resolves to 32MiB while whole-worker memory_bytes stays unconfigured (0).
        workerlet::host::HostPolicy heap_only_host = empty_host;
        heap_only_host.max_js_heap_bytes = 32ULL * kMiB;
        const auto heap_only = compile_policy(heap_only_host, empty_app, {});
        require(heap_only.ok, "Host-only jsHeap maximum rejected: " + heap_only.error);
        require(heap_only.effective.js_heap_bytes == 32ULL * kMiB &&
                    heap_only.effective.memory_bytes == 0 &&
                    heap_only.effective.file_descriptors == 0,
                "Host-only jsHeap maximum must keep memory_bytes unconfigured (0)");
        require(
            heap_only.effective.effective_json.find("\"memoryBytes\":0") != std::string::npos &&
                heap_only.effective.effective_json.find("\"jsHeapBytes\":33554432") !=
                    std::string::npos,
            "Host-only jsHeap effective_json must serialize memoryBytes=0 and jsHeapBytes=32MiB: " +
                heap_only.effective.effective_json);

        // 1c. Explicit App jsHeap=32MiB with memoryMax omitted also keeps memory_bytes=0.
        workerlet::host::AppRequest app_heap_only = empty_app;
        app_heap_only.js_heap_bytes = 32ULL * kMiB;
        const auto app_heap_only_res = compile_policy(empty_host, app_heap_only, {});
        require(app_heap_only_res.ok && app_heap_only_res.effective.js_heap_bytes == 32ULL * kMiB &&
                    app_heap_only_res.effective.memory_bytes == 0,
                "App-only jsHeap must keep whole-worker memory_bytes unconfigured (0)");

        // 2. App memoryMax=32MiB with omitted heap (inherited 64MiB) rejects.
        workerlet::host::AppRequest mem32 = empty_app;
        mem32.memory_bytes = 32ULL * kMiB;
        const auto mem32_res = compile_policy(empty_host, mem32, {});
        require(!mem32_res.ok && mem32_res.error.find("memoryMax") != std::string::npos &&
                    mem32_res.error.find("jsHeap") != std::string::npos,
                "App memoryMax=32MiB with inherited 64MiB heap should reject: " + mem32_res.error);

        // 2b. Host-only maximums.worker.memoryMax=32MiB with everything else omitted rejects.
        workerlet::host::HostPolicy host_mem32 = empty_host;
        host_mem32.max_worker_memory_bytes = 32ULL * kMiB;
        const auto host_mem32_res = compile_policy(host_mem32, empty_app, {});
        require(!host_mem32_res.ok && host_mem32_res.error.find("memoryMax") != std::string::npos &&
                    host_mem32_res.error.find("jsHeap") != std::string::npos,
                "Host-only memoryMax=32MiB with inherited 64MiB heap should reject");

        // 3. App memoryMax=512MiB, jsHeap=384MiB compiles cleanly.
        workerlet::host::AppRequest large = empty_app;
        large.memory_bytes = 512ULL * kMiB;
        large.js_heap_bytes = 384ULL * kMiB;
        const auto large_res = compile_policy(empty_host, large, {});
        require(large_res.ok && large_res.effective.memory_bytes == 512ULL * kMiB &&
                    large_res.effective.js_heap_bytes == 384ULL * kMiB,
                "512MiB / 384MiB config rejected: " + large_res.error);

        // 4. Spawn ABI invalid bounds: fileDescriptors=3 and jsHeap=2GiB (> INT_MAX).
        workerlet::host::AppRequest bad_fds = empty_app;
        bad_fds.file_descriptors = 3;
        const auto bad_fds_res = compile_policy(empty_host, bad_fds, {});
        require(!bad_fds_res.ok && bad_fds_res.error.find("fileDescriptors") != std::string::npos,
                "fileDescriptors=3 should reject at policy validation");

        workerlet::host::AppRequest bad_heap = empty_app;
        bad_heap.memory_bytes = 4ULL * kGiB;
        bad_heap.js_heap_bytes = 2ULL * kGiB;
        const auto bad_heap_res = compile_policy(empty_host, bad_heap, {});
        require(!bad_heap_res.ok && bad_heap_res.error.find("jsHeap") != std::string::npos,
                "jsHeap=2GiB (> INT_MAX) should reject at policy validation");

        // 5. Valid boundary values: fileDescriptors=4 and jsHeap=INT_MAX.
        workerlet::host::AppRequest ok_bounds = empty_app;
        ok_bounds.file_descriptors = 4;
        ok_bounds.js_heap_bytes = static_cast<std::uint64_t>(std::numeric_limits<int>::max());
        ok_bounds.memory_bytes = 2ULL * kGiB;
        const auto ok_bounds_res = compile_policy(empty_host, ok_bounds, {});
        require(ok_bounds_res.ok, "valid boundary limits rejected: " + ok_bounds_res.error);

        // 6. Explicit App above Host ceiling and Host default above Host ceiling.
        workerlet::host::AppRequest over_fd = empty_app;
        over_fd.file_descriptors = 32;
        require(!compile_policy(host_max_only, over_fd, {}).ok,
                "App fileDescriptors above Host ceiling accepted");

        workerlet::host::HostPolicy bad_default = host_max_only;
        bad_default.default_js_heap_bytes = 64ULL * kMiB;
        require(!compile_policy(bad_default, empty_app, {}).ok,
                "Host default jsHeap above Host ceiling accepted");
    }

    // [G-MW-ConfigAndIdentity] Stage M0: workerlet/app-v3 schema, host-v2 tailTimeout,
    // unified env/binding namespace, CapabilityPolicy allow_injected_env,
    // golden dual-digest fixtures A and B, and 8192 B / 8193 B kHello ext boundary.
    {
        using workerlet::host::AppRequest;
        using workerlet::host::ConfigDocument;
        using workerlet::host::ConfigErrorCode;
        using workerlet::host::ConfigValidationResult;
        using workerlet::host::ParsedHostConfig;
        using workerlet::host::parse_app_request;
        using workerlet::host::parse_host_config;
        using workerlet::host::validate_config_json;

        const auto parse_host_or_fail = [](const std::string& json, const char* label) {
            ParsedHostConfig out;
            std::string err;
            require(parse_host_config(json, &out, &err),
                    std::string(label) + " host parse failed: " + err);
            return out;
        };

        const auto to_bytes = [](const std::string& text) {
            return std::vector<std::uint8_t>(text.begin(), text.end());
        };
        const auto with_prefix = [](const std::string& raw_hex) { return "sha256:" + raw_hex; };

        const std::string kHostEnvelopePrefix =
            R"json({"apiVersion":"workerlet/host-v2","paths":{"applications":"/srv/apps","state":"/var/lib/workerlet","secrets":"/srv/secrets/{application}","bindings":"/srv/bindings"},"admin":{"unix":"/run/workerlet/admin.sock"},"listeners":[{"name":"public","tcp":"127.0.0.1:8080","routing":{"mode":"path"}}],"isolation":{"mode":"strict"},"maximums":{"pool":{"maxWorkers":1}})json";

        // Golden Fixture A (explicit resources + explicit Binding alias sqlite -> DB).
        const std::string host_a_v3_json =
            kHostEnvelopePrefix +
            R"json(,"defaults":{"worker":{"memoryMax":"256MiB","jsHeap":"64MiB","fileDescriptors":64},"request":{"timeout":"10s","maxInflight":64,"tailTimeout":"30s"},"pool":{"maxWorkers":1,"minReady":1}}})json";
        const std::string host_a_v2_json =
            kHostEnvelopePrefix +
            R"json(,"defaults":{"worker":{"memoryMax":"256MiB","jsHeap":"64MiB","fileDescriptors":64},"request":{"timeout":"10s","maxInflight":64},"pool":{"maxWorkers":1,"minReady":1}}})json";
        const std::string app_a_v3_json =
            R"json({"apiVersion":"workerlet/app-v3","entry":"worker.js","bindings":{"sqlite":{"envName":"DB","config":{"database":"app"}}},"worker":{"memoryMax":"256MiB","jsHeap":"64MiB","fileDescriptors":64},"request":{"timeout":"10s","maxInflight":64},"pool":{"maxWorkers":1,"minReady":1}})json";
        const std::string app_a_v2_json =
            R"json({"apiVersion":"workerlet/app-v2","entry":"worker.js","bindings":{"sqlite":{"config":{"database":"app"}}},"worker":{"memoryMax":"256MiB","jsHeap":"64MiB","fileDescriptors":64},"request":{"timeout":"10s","maxInflight":64},"pool":{"maxWorkers":1,"minReady":1}})json";

        require(validate_config_json(ConfigDocument::kHost, host_a_v3_json).ok,
                "G-MW Fixture A host-v2 with tailTimeout rejected");
        require(validate_config_json(ConfigDocument::kApplication, app_a_v3_json).ok,
                "G-MW Fixture A app-v3 rejected");
        require(validate_config_json(ConfigDocument::kApplication, app_a_v2_json).ok,
                "G-MW Fixture A app-v2 projection rejected");

        const ParsedHostConfig host_a_v3 = parse_host_or_fail(host_a_v3_json, "G-MW Fixture A v3");
        const ParsedHostConfig host_a_v2 = parse_host_or_fail(host_a_v2_json, "G-MW Fixture A v2");

        AppRequest app_a_v3;
        AppRequest app_a_v2;
        std::string parse_err;
        require(parse_app_request(to_bytes(app_a_v3_json), &app_a_v3, &parse_err),
                "G-MW Fixture A app-v3 parse failed: " + parse_err);
        require(parse_app_request(to_bytes(app_a_v2_json), &app_a_v2, &parse_err),
                "G-MW Fixture A app-v2 parse failed: " + parse_err);

        const PolicyCompileResult comp_a_v3 = compile_policy(host_a_v3.policy, app_a_v3, {});
        const PolicyCompileResult comp_a_v2 = compile_policy(host_a_v2.policy, app_a_v2, {});
        require(comp_a_v3.ok, "G-MW Fixture A app-v3 compile failed: " + comp_a_v3.error);
        require(comp_a_v2.ok, "G-MW Fixture A app-v2 compile failed: " + comp_a_v2.error);
        require(comp_a_v2.effective.effective_json.size() == 328U,
                "G-MW Fixture A v2 effective.json size mismatch: " +
                    std::to_string(comp_a_v2.effective.effective_json.size()));
        require(with_prefix(comp_a_v2.effective.effective_digest) ==
                    "sha256:309d16079fe2ceef2ac6e61fbd286d2cf1e54ea5b3adf3f096751ef376f1e4e8",
                "G-MW Fixture A v2 effective_digest mismatch: " +
                    with_prefix(comp_a_v2.effective.effective_digest));
        require(comp_a_v3.effective.effective_json.size() == 385U,
                "G-MW Fixture A v3 effective.json size mismatch: " +
                    std::to_string(comp_a_v3.effective.effective_json.size()));
        require(comp_a_v3.effective.effective_json.substr(0, 327) ==
                    comp_a_v2.effective.effective_json.substr(0, 327),
                "G-MW Fixture A v3 effective.json prefix diverges from v2");
        require(with_prefix(comp_a_v3.effective.effective_digest) ==
                    "sha256:4fd61492707442b3ae28fe7879444fc6b11afeb2bd5a950b661e094f55ab3d6a",
                "G-MW Fixture A v3 effective_digest mismatch: " +
                    with_prefix(comp_a_v3.effective.effective_digest));

        // Golden Fixture B (all-omitted zero sentinels).
        const std::string host_b_json = kHostEnvelopePrefix + "}";
        const std::string app_b_v3_json =
            R"json({"apiVersion":"workerlet/app-v3","entry":"worker.js"})json";
        const std::string app_b_v2_json =
            R"json({"apiVersion":"workerlet/app-v2","entry":"worker.js"})json";
        const ParsedHostConfig host_b = parse_host_or_fail(host_b_json, "G-MW Fixture B");
        AppRequest app_b_v3;
        AppRequest app_b_v2;
        require(parse_app_request(to_bytes(app_b_v3_json), &app_b_v3, &parse_err),
                "G-MW Fixture B app-v3 parse failed");
        require(parse_app_request(to_bytes(app_b_v2_json), &app_b_v2, &parse_err),
                "G-MW Fixture B app-v2 parse failed");
        const PolicyCompileResult comp_b_v3 = compile_policy(host_b.policy, app_b_v3, {});
        const PolicyCompileResult comp_b_v2 = compile_policy(host_b.policy, app_b_v2, {});
        require(comp_b_v3.ok && comp_b_v2.ok, "G-MW Fixture B compile failed");
        require(comp_b_v2.effective.effective_json.size() == 312U,
                "G-MW Fixture B v2 effective.json size mismatch: " +
                    std::to_string(comp_b_v2.effective.effective_json.size()));
        require(with_prefix(comp_b_v2.effective.effective_digest) ==
                    "sha256:2ceb89142d45878c2921b04133e2889f8253b87617dd3041fa136cd13dd500bd",
                "G-MW Fixture B v2 effective_digest mismatch: " +
                    with_prefix(comp_b_v2.effective.effective_digest));
        require(comp_b_v3.effective.effective_json.size() == 356U,
                "G-MW Fixture B v3 effective.json size mismatch: " +
                    std::to_string(comp_b_v3.effective.effective_json.size()));
        require(comp_b_v3.effective.effective_json.substr(0, 311) ==
                    comp_b_v2.effective.effective_json.substr(0, 311),
                "G-MW Fixture B v3 effective.json prefix diverges from v2");
        require(with_prefix(comp_b_v3.effective.effective_digest) ==
                    "sha256:1cd6d31921be1b7fb80a5ec979c660413c5aa1098959fd6bbca794bc6e9a5649",
                "G-MW Fixture B v3 effective_digest mismatch: " +
                    with_prefix(comp_b_v3.effective.effective_digest));

        // Explicit vs inherited equal tailTimeout yields identical effective_digest and distinct
        // app_config_digest.
        const std::string app_b_v3_explicit_tail =
            R"json({"apiVersion":"workerlet/app-v3","entry":"worker.js","request":{"tailTimeout":"30s"}})json";
        AppRequest app_b_v3_explicit;
        require(parse_app_request(to_bytes(app_b_v3_explicit_tail), &app_b_v3_explicit, &parse_err),
                "G-MW explicit tailTimeout parse failed");
        const PolicyCompileResult comp_b_v3_explicit =
            compile_policy(host_b.policy, app_b_v3_explicit, {});
        require(comp_b_v3_explicit.ok, "G-MW explicit tailTimeout compile failed");
        require(comp_b_v3_explicit.effective.effective_digest ==
                    comp_b_v3.effective.effective_digest,
                "G-MW explicit vs inherited equal tailTimeout must share effective_digest");
        require(comp_b_v3_explicit.effective.app_config_digest !=
                    comp_b_v3.effective.app_config_digest,
                "G-MW explicit vs inherited tailTimeout must produce distinct app_config_digest");

        // Frozen app-v2 rejects v3-only fields as unknown.
        const ConfigValidationResult v2_tail = validate_config_json(
            ConfigDocument::kApplication,
            R"json({"apiVersion":"workerlet/app-v2","request":{"tailTimeout":"5s"}})json");
        require(!v2_tail.ok && v2_tail.error.code == ConfigErrorCode::kUnknownField &&
                    v2_tail.error.path == "/request/tailTimeout",
                "G-MW app-v2 must reject request.tailTimeout as unknown field");
        const ConfigValidationResult v2_envname = validate_config_json(
            ConfigDocument::kApplication,
            R"json({"apiVersion":"workerlet/app-v2","bindings":{"sqlite":{"envName":"DB"}}})json");
        require(!v2_envname.ok && v2_envname.error.code == ConfigErrorCode::kUnknownField &&
                    v2_envname.error.path == "/bindings/sqlite/envName",
                "G-MW app-v2 must reject bindings.<id>.envName as unknown field");

        // app-v3 rejects >30s tailTimeout, __proto__, and unified env/binding collisions.
        require(!validate_config_json(
                     ConfigDocument::kApplication,
                     R"json({"apiVersion":"workerlet/app-v3","request":{"tailTimeout":"31s"}})json")
                     .ok,
                "G-MW app-v3 must reject tailTimeout > 30s");
        require(
            !validate_config_json(
                 ConfigDocument::kApplication,
                 R"json({"apiVersion":"workerlet/app-v3","permissions":{"env":{"__proto__":{"value":"x"}}}})json")
                 .ok,
            "G-MW app-v3 must reject __proto__ env key");
        require(
            !validate_config_json(
                 ConfigDocument::kApplication,
                 R"json({"apiVersion":"workerlet/app-v3","bindings":{"sqlite":{"envName":"__proto__"}}})json")
                 .ok,
            "G-MW app-v3 must reject __proto__ binding envName");
        const ConfigValidationResult collision = validate_config_json(
            ConfigDocument::kApplication,
            R"json({"apiVersion":"workerlet/app-v3","permissions":{"env":{"DB":{"value":"1"}}},"bindings":{"sqlite":{"envName":"DB"}}})json");
        require(!collision.ok && collision.error.message == "env/binding name collision: DB",
                "G-MW app-v3 env/binding collision message mismatch: " + collision.error.message);

        // Host defaults.request.tailTimeout > maximums.request.tailTimeout fails closed;
        // maximums.request.tailTimeout: "0s" disables tail extension Host-wide.
        const std::string kHostNoMaxPrefix =
            R"json({"apiVersion":"workerlet/host-v2","paths":{"applications":"/srv/apps","state":"/var/lib/workerlet","secrets":"/srv/secrets/{application}","bindings":"/srv/bindings"},"admin":{"unix":"/run/workerlet/admin.sock"},"listeners":[{"name":"public","tcp":"127.0.0.1:8080","routing":{"mode":"path"}}],"isolation":{"mode":"strict"})json";
        const std::string bad_host_tail =
            kHostNoMaxPrefix +
            R"json(,"defaults":{"request":{"tailTimeout":"10s"}},"maximums":{"pool":{"maxWorkers":1},"request":{"tailTimeout":"5s"}}})json";
        require(!validate_config_json(ConfigDocument::kHost, bad_host_tail).ok,
                "G-MW host defaults.request.tailTimeout > maximums must fail");
        const std::string zero_host_tail =
            kHostNoMaxPrefix +
            R"json(,"maximums":{"pool":{"maxWorkers":1},"request":{"tailTimeout":"0s"}}})json";
        const ParsedHostConfig zero_host =
            parse_host_or_fail(zero_host_tail, "G-MW zero tailTimeout host");
        require(zero_host.policy.has_max_tail_timeout && zero_host.policy.max_tail_timeout_ms == 0,
                "G-MW host maximums.request.tailTimeout=0s parse failed");
        const PolicyCompileResult comp_zero = compile_policy(zero_host.policy, app_b_v3, {});
        require(comp_zero.ok && comp_zero.effective.tail_timeout_ms == 0,
                "G-MW host max tailTimeout=0s must clamp omitted app-v3 tailTimeout to 0");
        require(!compile_policy(zero_host.policy, app_b_v3_explicit, {}).ok,
                "G-MW app-v3 tailTimeout > host max 0s must fail");

        // Exact ext_body_size == 8192 B passes; 8193 B fails.
        // Header is 14 B; 26 entries of 2 + 60 + 2 + 250 = 314 B gives 14 + 26*314 = 8178 B,
        // and bumping entry 0 envName by +14 B (250 -> 264? max 256!) -> use 27 entries:
        // 14 + 26 * (2 + 57 + 2 + 250) + (2 + 6 + 2 + 82) = 14 + 8086 + 92 = 8192 B.
        auto build_ext_app = [&](std::size_t last_env_len) {
            AppRequest req;
            req.module_worker = true;
            for (int i = 0; i < 26; ++i) {
                const std::string suffix = (i < 10 ? "0" : "") + std::to_string(i);
                AppRequest::BindingEnvRequest b;
                b.binding_id = "b" + suffix + std::string(54, 'a'); // 57 B
                b.has_env_name = true;
                b.env_name = "E" + suffix + std::string(247, 'A'); // 250 B
                req.bindings.push_back(std::move(b));
            }
            AppRequest::BindingEnvRequest last;
            last.binding_id = "zfinal"; // 6 B
            last.has_env_name = true;
            last.env_name = "Z" + std::string(last_env_len - 1, 'Z');
            req.bindings.push_back(std::move(last));
            return req;
        };
        const AppRequest app_8192 = build_ext_app(82);
        const AppRequest app_8193 = build_ext_app(83);
        const PolicyCompileResult comp_8192 = compile_policy(host_b.policy, app_8192, {});
        require(comp_8192.ok && workerlet::host::module_worker_hello_ext_body_size(
                                    comp_8192.effective.explicit_binding_env_names) == 8192U,
                "G-MW ext_body_size == 8192 B must pass: " + comp_8192.error);
        const PolicyCompileResult comp_8193 = compile_policy(host_b.policy, app_8193, {});
        require(!comp_8193.ok, "G-MW ext_body_size == 8193 B must fail");

        // CapabilityPolicy::configure(..., allow_injected_env=true) decouples workerlet:env module
        // while keeping WORKERLET_PERMISSION_ENV grant and module_decision("workerlet:env") intact.
        workerlet_permission_rule env_rule;
        workerlet_permission_rule_init(&env_rule);
        env_rule.permission = WORKERLET_PERMISSION_ENV;
        env_rule.action = WORKERLET_PERMISSION_ALLOW;
        env_rule.resource = "PUBLIC_ORIGIN";
        env_rule.rule_id = 1;

        workerlet_env_entry env_entry;
        workerlet_env_entry_init(&env_entry);
        env_entry.name = "PUBLIC_ORIGIN";
        env_entry.value = "https://api.example.com";

        workerlet_capability_policy cap;
        workerlet_capability_policy_init(&cap);
        cap.rules = &env_rule;
        cap.rule_count = 1;
        cap.env_entries = &env_entry;
        cap.env_entry_count = 1;

        workerlet::CapabilityPolicy pol_v2;
        std::string cap_err;
        require(!pol_v2.configure(&cap, &cap_err, /*allow_injected_env=*/false),
                "G-MW allow_injected_env=false must require workerlet:env module");
        workerlet::CapabilityPolicy pol_v3;
        require(pol_v3.configure(&cap, &cap_err, /*allow_injected_env=*/true),
                "G-MW allow_injected_env=true must allow authorized env without workerlet:env: " +
                    cap_err);
        require(pol_v3.module_decision("workerlet:env") == workerlet::kModuleDenied,
                "G-MW import workerlet:env must remain denied unless explicitly granted");
        std::string resolved_val;
        require(pol_v3.env_value("PUBLIC_ORIGIN", &resolved_val) &&
                    resolved_val == "https://api.example.com",
                "G-MW injected env value must be readable in policy");

        // v0.6.0 permissions.engine.deny: rejected in app-v2, accepted in app-v3 and host-v2,
        // intersected via De Morgan union, and emitted as WORKERLET_PERMISSION_ENGINE DENY rules.
        const ConfigValidationResult v2_engine = validate_config_json(
            ConfigDocument::kApplication,
            R"json({"apiVersion":"workerlet/app-v2","permissions":{"engine":{"deny":["eval"]}}})json");
        require(!v2_engine.ok && v2_engine.error.code == ConfigErrorCode::kUnknownField &&
                    v2_engine.error.path == "/permissions/engine",
                "app-v2 must reject permissions.engine as unknown field");

        require(
            !validate_config_json(
                 ConfigDocument::kApplication,
                 R"json({"apiVersion":"workerlet/app-v3","permissions":{"engine":{"deny":["jit"]}}})json")
                 .ok,
            "app-v3 must reject unknown engine deny operation");

        const std::string host_engine_json =
            kHostNoMaxPrefix +
            R"json(,"permissions":{"engine":{"deny":["eval"]}},"maximums":{"pool":{"maxWorkers":1}}})json";
        const ParsedHostConfig host_engine =
            parse_host_or_fail(host_engine_json, "host permissions.engine.deny");
        require(host_engine.policy.engine_deny == std::vector<std::string>{"eval"},
                "host permissions.engine.deny parse mismatch");

        const std::string app_engine_json =
            R"json({"apiVersion":"workerlet/app-v3","entry":"worker.js","permissions":{"engine":{"deny":["wasm","eval"]}}})json";
        require(validate_config_json(ConfigDocument::kApplication, app_engine_json).ok,
                "app-v3 permissions.engine.deny validation failed");
        AppRequest app_engine;
        require(parse_app_request(to_bytes(app_engine_json), &app_engine, &parse_err),
                "app-v3 permissions.engine.deny parse failed: " + parse_err);
        const PolicyCompileResult comp_engine = compile_policy(host_engine.policy, app_engine, {});
        require(comp_engine.ok, "compile_policy with engine.deny failed: " + comp_engine.error);
        require((comp_engine.effective.engine_deny == std::vector<std::string>{"eval", "wasm"}),
                "effective engine_deny canonical union mismatch");
        require(comp_engine.effective.effective_json.find(
                    "\"engineDeny\":[{\"operation\":\"eval\"") != std::string::npos,
                "effective.json missing engineDeny section");

        // Host-only engine.deny applies even when app-v3 omits permissions.engine.
        const PolicyCompileResult comp_host_only_engine =
            compile_policy(host_engine.policy, app_b_v3, {});
        require(comp_host_only_engine.ok &&
                    comp_host_only_engine.effective.engine_deny == std::vector<std::string>{"eval"},
                "host-only permissions.engine.deny must apply to app-v3");

        workerlet::host::RuntimePolicy rt_engine;
        std::string rt_err;
        require(
            workerlet::host::build_runtime_policy(comp_engine.effective, {}, &rt_engine, &rt_err),
            "build_runtime_policy with engine_deny failed: " + rt_err);
        workerlet::CapabilityPolicy worker_engine_pol;
        require(worker_engine_pol.configure(&rt_engine.capability, &cap_err,
                                            /*allow_injected_env=*/true),
                "worker CapabilityPolicy rejected runtime policy with engine_deny: " + cap_err);
        require(!worker_engine_pol.engine_operation_allowed("eval") &&
                    !worker_engine_pol.engine_operation_allowed("wasm"),
                "worker CapabilityPolicy did not enforce compiled engine_deny rules");
        require(worker_engine_pol.engine_operation_allowed("binding-wasm"),
                "app-only Wasm deny must leave a trusted Binding independent");
        workerlet::host::HostPolicy restrict_host = host_engine.policy;
        restrict_host.engine_deny = {"wasm"};
        const auto both = compile_policy(restrict_host, app_b_v3, {});
        require(both.ok && build_runtime_policy(both.effective, {}, &rt_engine, &rt_err) &&
                    worker_engine_pol.configure(&rt_engine.capability, &cap_err, true) &&
                    !worker_engine_pol.engine_operation_allowed("wasm") &&
                    !worker_engine_pol.engine_operation_allowed("binding-wasm"),
                "Host Wasm deny must cover application and Binding runtimes");
    }

    std::cout << "PASS" << std::endl;
    return 0;
}
