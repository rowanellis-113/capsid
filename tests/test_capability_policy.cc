#include "common/capability_policy.h"
#include "workerlet/runtime.h"
#include "common/ipc_validation.h"

#include <cstdlib>
#include <cstddef>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

void fail(const std::string& message) {
    std::cerr << "test-capability-policy: " << message << std::endl;
    std::exit(1);
}

void require(bool condition, const std::string& message) {
    if (!condition) {
        fail(message);
    }
}

bool manifest_array_contains(const std::string& document, const char* array_name,
                             const char* value) {
    const std::string marker = std::string("\"") + array_name + "\"";
    const size_t marker_at = document.find(marker);
    const size_t begin = marker_at == std::string::npos
                             ? std::string::npos
                             : document.find('[', marker_at + marker.size());
    const size_t end =
        begin == std::string::npos ? std::string::npos : document.find(']', begin + 1);
    const std::string wanted = std::string("\"") + value + "\"";
    const size_t found =
        begin == std::string::npos ? std::string::npos : document.find(wanted, begin + 1);
    return end != std::string::npos && found != std::string::npos && found < end;
}

workerlet_permission_rule rule(workerlet_permission_name permission,
                               workerlet_permission_action action, const char* resource,
                               uint32_t id) {
    workerlet_permission_rule value;
    workerlet_permission_rule_init(&value);
    value.permission = permission;
    value.action = action;
    value.resource = resource;
    value.rule_id = id;
    return value;
}

workerlet_env_entry env_entry(const char* name, const char* value) {
    workerlet_env_entry entry;
    workerlet_env_entry_init(&entry);
    entry.name = name;
    entry.value = value;
    return entry;
}

workerlet_egress_rule net_rule(workerlet_egress_action action, const char* target, uint16_t port,
                               uint32_t id) {
    workerlet_egress_rule value;
    workerlet_egress_rule_init(&value);
    value.action = action;
    value.target = target;
    value.port_start = port;
    value.port_end = port;
    value.rule_id = id;
    return value;
}

bool configure(workerlet::CapabilityPolicy* compiled, const std::vector<const char*>& modules,
               const std::vector<workerlet_permission_rule>& rules,
               const workerlet_egress_policy* net_policy, std::string* error) {
    workerlet_capability_policy policy;
    workerlet_capability_policy_init(&policy);
    policy.application_identity = "capability-test";
    policy.allowed_modules = modules.empty() ? NULL : &modules[0];
    policy.allowed_module_count = static_cast<uint32_t>(modules.size());
    policy.rules = rules.empty() ? NULL : &rules[0];
    policy.rule_count = static_cast<uint32_t>(rules.size());
    policy.net_policy = net_policy;
    return compiled->configure(&policy, error);
}

void test_initializers_and_default_deny() {
    workerlet_permission_rule permission;
    workerlet_permission_rule_init(&permission);
    require(permission.struct_size == sizeof(permission),
            "permission rule struct_size was not initialized");
    require(permission.action == WORKERLET_PERMISSION_DENY,
            "permission rule did not default to deny");
    require(permission.permission == WORKERLET_PERMISSION_NONE,
            "permission rule did not default to NONE");
    require(permission.resource == NULL && permission.rule_id == 0 && permission.reserved == 0,
            "permission rule reserved state was not zeroed");

    workerlet_env_entry environment;
    workerlet_env_entry_init(&environment);
    require(environment.struct_size == sizeof(environment) && environment.name == NULL &&
                environment.value == NULL && environment.reserved == 0,
            "environment entry did not initialize to an empty descriptor");

    workerlet_capability_policy descriptor;
    workerlet_capability_policy_init(&descriptor);
    require(descriptor.struct_size == sizeof(descriptor),
            "capability policy struct_size was not initialized");
    require(descriptor.version == WORKERLET_CAPABILITY_POLICY_VERSION,
            "capability policy version was not initialized");
    require(descriptor.application_identity == NULL && descriptor.allowed_modules == NULL &&
                descriptor.allowed_module_count == 0 && descriptor.rules == NULL &&
                descriptor.rule_count == 0 && descriptor.net_policy == NULL &&
                descriptor.reserved == 0 && descriptor.env_entries == NULL &&
                descriptor.env_entry_count == 0 && descriptor.env_reserved == 0,
            "capability policy did not default to deny-all");

    workerlet::CapabilityPolicy compiled;
    std::string error;
    require(compiled.configure(NULL, &error), error);
    require(!compiled.enabled(), "NULL policy unexpectedly enabled");
    require(compiled.module_decision("workerlet:permissions") == workerlet::kModuleDenied,
            "default policy exposed workerlet:permissions");
    const workerlet::PermissionDecision net =
        compiled.query(WORKERLET_PERMISSION_NET, "example.com", 443);
    require(net.state == WORKERLET_PERMISSION_STATE_DENIED && net.rule_id == 0,
            "default policy granted net");

    const std::string manifest_hash(workerlet::capability_manifest_hash());
    require(manifest_hash.size() == 64, "capability manifest hash is not SHA-256 sized");
    require(manifest_hash.find_first_not_of("0123456789abcdef") == std::string::npos,
            "capability manifest hash is not lowercase hexadecimal");
}

void test_module_build_and_visibility_gates() {
    workerlet::CapabilityPolicy compiled;
    std::string error;
    std::vector<const char*> modules;
    modules.push_back("workerlet:permissions");
    modules.push_back("workerlet:fs");
    modules.push_back("workerlet:storage");
    modules.push_back("workerlet:stdio");
    require(configure(&compiled, modules, std::vector<workerlet_permission_rule>(), NULL, &error),
            error);
    require(compiled.module_decision("workerlet:permissions") == workerlet::kModuleGranted,
            "compiled and allowed module was not granted");
    require(compiled.module_decision("workerlet:fs") == workerlet::kModuleGranted,
            "built fs module was not granted");
    require(compiled.module_decision("workerlet:storage") == workerlet::kModuleGranted,
            "built storage module was not granted");
    require(compiled.module_decision("workerlet:stdio") == workerlet::kModuleGranted,
            "built stdio module was not granted");
    require(compiled.module_decision("workerlet:env") == workerlet::kModuleDenied,
            "known but unlisted module did not report denied");
    require(compiled.module_decision("tjs:internal/core") == workerlet::kModuleForbidden,
            "internal module did not report forbidden");
    require(compiled.module_decision("https://example.com/app.js") == workerlet::kModuleForbidden,
            "remote module did not report forbidden");
    require(compiled.module_decision("not:a-known-module") == workerlet::kModuleUnavailable,
            "unknown import did not fail closed as unavailable");

    modules.clear();
    modules.push_back("not:a-known-module");
    require(!configure(&compiled, modules, std::vector<workerlet_permission_rule>(), NULL, &error),
            "unknown allowed module was accepted");
    modules[0] = "tjs:internal/core";
    require(!configure(&compiled, modules, std::vector<workerlet_permission_rule>(), NULL, &error),
            "internal module was accepted in allowed_modules");
}

void test_manifest_matches_module_gates() {
    std::ifstream input(WORKERLET_CAPABILITY_MANIFEST_PATH, std::ios::in | std::ios::binary);
    require(input.good(), "capability manifest could not be read");
    std::ostringstream contents;
    contents << input.rdbuf();
    const std::string manifest = contents.str();
    require(manifest.find("\"profile\": \"WORKERLET-MIN-2025-subset-v1\"") != std::string::npos &&
                manifest.find("\"policy_version\": 2") != std::string::npos,
            "capability manifest profile/version drifted");

    const char* const built[] = {"workerlet:assert",  "workerlet:getopts",     "workerlet:hashing",
                                 "workerlet:ipaddr",  "workerlet:utils",       "workerlet:uuid",
                                 "workerlet:env",     "workerlet:permissions", "workerlet:system",
                                 "workerlet:storage", "workerlet:stdio",       "workerlet:fs"};
    const char* const optional[] = {
        "workerlet:ffi",    "workerlet:path", "workerlet:raw-socket", "workerlet:readline",
        "workerlet:sqlite", "workerlet:net",  "workerlet:websocket"};
    for (size_t index = 0; index < sizeof(built) / sizeof(built[0]); ++index) {
        require(manifest_array_contains(manifest, "built_and_available", built[index]),
                std::string("built module missing from manifest: ") + built[index]);
        workerlet::CapabilityPolicy compiled;
        std::vector<const char*> modules(1, built[index]);
        std::string error;
        require(
            configure(&compiled, modules, std::vector<workerlet_permission_rule>(), NULL, &error),
            error);
        require(compiled.module_decision(built[index]) == workerlet::kModuleGranted,
                std::string("manifest built module is unavailable: ") + built[index]);
    }
    const char* const utility_modules[] = {"workerlet:assert",  "workerlet:getopts",
                                           "workerlet:hashing", "workerlet:ipaddr",
                                           "workerlet:utils",   "workerlet:uuid"};
    for (size_t index = 0; index < sizeof(utility_modules) / sizeof(utility_modules[0]); ++index) {
        const std::string contract = std::string("\"") + utility_modules[index] + "\":";
        const size_t contract_at = manifest.find(contract);
        require(contract_at != std::string::npos,
                std::string("utility module contract missing: ") + utility_modules[index]);
        const size_t next_contract = manifest.find("\n    \"", contract_at + contract.size());
        const std::string entry = manifest.substr(contract_at, next_contract == std::string::npos
                                                                   ? std::string::npos
                                                                   : next_contract - contract_at);
        require(entry.find("\"exports\": [") != std::string::npos &&
                    entry.find("\"runtime_imports\": [") != std::string::npos &&
                    entry.find("\"ambient_authority\": []") != std::string::npos,
                std::string("utility module import/export/authority contract "
                            "is incomplete: ") +
                    utility_modules[index]);
    }
    for (size_t index = 0; index < sizeof(optional) / sizeof(optional[0]); ++index) {
        require(manifest_array_contains(manifest, "known_but_not_built", optional[index]),
                std::string("optional module missing from manifest: ") + optional[index]);
        workerlet::CapabilityPolicy compiled;
        std::vector<const char*> modules(1, optional[index]);
        std::string error;
        require(
            configure(&compiled, modules, std::vector<workerlet_permission_rule>(), NULL, &error),
            error);
        require(compiled.module_decision(optional[index]) == workerlet::kModuleUnavailable,
                std::string("optional module unexpectedly built: ") + optional[index]);
    }

    struct ForbiddenCase {
        const char* manifest_name;
        const char* specifier;
    };
    const ForbiddenCase forbidden[] = {{"data:", "data:text/javascript,export default 1"},
                                       {"file:", "file:///tmp/app.js"},
                                       {"http:", "http:opaque-module"},
                                       {"https:", "https:opaque-module"},
                                       {"node:", "node:fs"},
                                       {"relative-or-absolute-path-import", "./app.js"},
                                       {"tjs:child-process", "tjs:child-process"},
                                       {"tjs:http-server", "tjs:http-server"},
                                       {"tjs:internal/*", "tjs:internal/core"},
                                       {"tjs:process", "tjs:process"},
                                       {"tjs:signals", "tjs:signals"},
                                       {"tjs:wasi", "tjs:wasi"},
                                       {"tjs:*", "tjs:assert"},
                                       {"tjs:websocket-server", "tjs:websocket-server"},
                                       {"tjs:worker", "tjs:worker"},
                                       {"workerlet:http-server", "workerlet:http-server"},
                                       {"workerlet:internal/*", "workerlet:internal/core"},
                                       {"workerlet:ipc", "workerlet:ipc"},
                                       {"workerlet:process", "workerlet:process"},
                                       {"workerlet:wasi", "workerlet:wasi"},
                                       {"workerlet:worker", "workerlet:worker"}};
    workerlet::CapabilityPolicy denied;
    std::string error;
    require(denied.configure(NULL, &error), error);
    for (size_t index = 0; index < sizeof(forbidden) / sizeof(forbidden[0]); ++index) {
        require(manifest_array_contains(manifest, "permanently_forbidden",
                                        forbidden[index].manifest_name),
                std::string("forbidden category missing from manifest: ") +
                    forbidden[index].manifest_name);
        require(denied.module_decision(forbidden[index].specifier) == workerlet::kModuleForbidden,
                std::string("manifest forbidden module was not blocked: ") +
                    forbidden[index].specifier);
    }
}

void test_scope_matching_and_deny_precedence() {
    std::vector<workerlet_permission_rule> rules;
    rules.push_back(rule(WORKERLET_PERMISSION_ENV, WORKERLET_PERMISSION_ALLOW, "APP_*", 10));
    rules.push_back(rule(WORKERLET_PERMISSION_ENV, WORKERLET_PERMISSION_DENY, "APP_SECRET", 11));
    rules.push_back(
        rule(WORKERLET_PERMISSION_READ, WORKERLET_PERMISSION_ALLOW, "/srv/app/data", 20));
    rules.push_back(
        rule(WORKERLET_PERMISSION_READ, WORKERLET_PERMISSION_DENY, "/srv/app/data/secrets", 21));
    rules.push_back(
        rule(WORKERLET_PERMISSION_SYS, WORKERLET_PERMISSION_ALLOW, "networkInterfaces", 30));
    rules.push_back(
        rule(WORKERLET_PERMISSION_SYS, WORKERLET_PERMISSION_ALLOW, "runtimeVersion", 31));
    rules.push_back(rule(WORKERLET_PERMISSION_RAW_SOCKET, WORKERLET_PERMISSION_ALLOW, NULL, 40));
    rules.push_back(rule(WORKERLET_PERMISSION_STORAGE, WORKERLET_PERMISSION_ALLOW, "tenant-a", 50));
    rules.push_back(rule(WORKERLET_PERMISSION_STORAGE, WORKERLET_PERMISSION_DENY, "blocked", 51));
    rules.push_back(rule(WORKERLET_PERMISSION_STDIO, WORKERLET_PERMISSION_ALLOW, "stdout", 60));
    rules.push_back(rule(WORKERLET_PERMISSION_STDIO, WORKERLET_PERMISSION_ALLOW, "stdin", 61));

    workerlet::CapabilityPolicy compiled;
    std::string error;
    require(configure(&compiled, std::vector<const char*>(), rules, NULL, &error), error);

    workerlet::PermissionDecision decision =
        compiled.evaluate(WORKERLET_PERMISSION_ENV, "APP_MODE");
    require(decision.state == WORKERLET_PERMISSION_STATE_GRANTED && decision.rule_id == 10,
            "env suffix wildcard did not grant");
    decision = compiled.evaluate(WORKERLET_PERMISSION_ENV, "APP_SECRET");
    require(decision.state == WORKERLET_PERMISSION_STATE_DENIED && decision.rule_id == 11,
            "env deny did not override allow");
    decision = compiled.evaluate(WORKERLET_PERMISSION_ENV, "DATABASE_URL");
    require(decision.state == WORKERLET_PERMISSION_STATE_DENIED, "unmatched env was granted");

    decision = compiled.evaluate(WORKERLET_PERMISSION_READ, "/srv/app/data/public/file.txt");
    require(decision.state == WORKERLET_PERMISSION_STATE_GRANTED && decision.rule_id == 20,
            "path descendant was not granted");
    decision = compiled.evaluate(WORKERLET_PERMISSION_READ, "/srv/app/data/secrets/key");
    require(decision.state == WORKERLET_PERMISSION_STATE_DENIED && decision.rule_id == 21,
            "nested path deny did not override allow");
    decision = compiled.evaluate(WORKERLET_PERMISSION_READ, "/srv/app/data/Secrets/key");
#if defined(_WIN32) || defined(__APPLE__)
    require(decision.state == WORKERLET_PERMISSION_STATE_DENIED && decision.rule_id == 21,
            "case alias lost the deny rule");
#else
    require(decision.state == WORKERLET_PERMISSION_STATE_GRANTED, "distinct Linux path was denied");
#endif
    decision = compiled.evaluate(WORKERLET_PERMISSION_READ, "/srv/app/data/secrets2/key");
    require(decision.state == WORKERLET_PERMISSION_STATE_GRANTED, "deny lost component boundary");
    decision = compiled.evaluate(WORKERLET_PERMISSION_READ, "/srv/app/database");
    require(decision.state == WORKERLET_PERMISSION_STATE_DENIED,
            "path prefix ignored component boundary");
    decision = compiled.evaluate(WORKERLET_PERMISSION_SYS, "networkInterfaces");
    require(decision.state == WORKERLET_PERMISSION_STATE_GRANTED, "fixed sys kind was not granted");
    require(compiled.query(WORKERLET_PERMISSION_SYS, "runtimeVersion", 0).state ==
                WORKERLET_PERMISSION_STATE_GRANTED,
            "safe built system information queried as unavailable");
    require(compiled.query(WORKERLET_PERMISSION_SYS, "networkInterfaces", 0).state ==
                WORKERLET_PERMISSION_STATE_UNAVAILABLE,
            "ambient system information was exposed by the partial module");
    decision = compiled.evaluate(WORKERLET_PERMISSION_RAW_SOCKET, "");
    require(decision.state == WORKERLET_PERMISSION_STATE_GRANTED,
            "boolean capability was not granted");
    decision = compiled.query(WORKERLET_PERMISSION_STORAGE, "tenant-a", 0);
    require(decision.state == WORKERLET_PERMISSION_STATE_GRANTED && decision.rule_id == 50,
            "built storage namespace did not preserve its allow rule");
    decision = compiled.query(WORKERLET_PERMISSION_STORAGE, "blocked", 0);
    require(decision.state == WORKERLET_PERMISSION_STATE_DENIED && decision.rule_id == 51,
            "storage namespace deny did not win");
    decision = compiled.query(WORKERLET_PERMISSION_STDIO, "stdout", 0);
    require(decision.state == WORKERLET_PERMISSION_STATE_GRANTED && decision.rule_id == 60,
            "built stdout operation did not preserve its allow rule");
    require(compiled.query(WORKERLET_PERMISSION_STDIO, "stdin", 0).state ==
                WORKERLET_PERMISSION_STATE_UNAVAILABLE,
            "stdin was exposed by the output-only stdio module");
    decision = compiled.query(WORKERLET_PERMISSION_READ, "/srv/app/data/public/file.txt", 0);
    require(decision.state == WORKERLET_PERMISSION_STATE_GRANTED && decision.rule_id == 20,
            "built fs read operation did not preserve its allow rule");
    require(compiled.query(WORKERLET_PERMISSION_WRITE, "/srv/app/data/public/file.txt", 0).state ==
                WORKERLET_PERMISSION_STATE_UNAVAILABLE,
            "write access was exposed by the read-only fs module");

    require(compiled.query(WORKERLET_PERMISSION_ENV, "APP_MODE", 0).state ==
                WORKERLET_PERMISSION_STATE_GRANTED,
            "built env operation did not preserve its allow rule");
    require(compiled.query(WORKERLET_PERMISSION_NET, "", 0).state ==
                WORKERLET_PERMISSION_STATE_DENIED,
            "missing net policy did not query as denied");
}

void test_net_policy_and_rule_ids() {
    std::vector<workerlet_egress_rule> rules;
    rules.push_back(net_rule(WORKERLET_EGRESS_ALLOW, "*.example.com", 443, 101));
    rules.push_back(net_rule(WORKERLET_EGRESS_DENY, "blocked.example.com", 443, 102));
    workerlet_egress_policy net;
    workerlet_egress_policy_init(&net);
    net.rules = &rules[0];
    net.rule_count = static_cast<uint32_t>(rules.size());

    workerlet::CapabilityPolicy compiled;
    std::string error;
    require(configure(&compiled, std::vector<const char*>(),
                      std::vector<workerlet_permission_rule>(), &net, &error),
            error);

    workerlet::PermissionDecision decision =
        compiled.query(WORKERLET_PERMISSION_NET, "api.example.com", 443);
    require(decision.state == WORKERLET_PERMISSION_STATE_GRANTED && decision.rule_id == 101,
            "net allow decision lost rule id");
    decision = compiled.query(WORKERLET_PERMISSION_NET, "blocked.example.com", 443);
    require(decision.state == WORKERLET_PERMISSION_STATE_DENIED && decision.rule_id == 102,
            "net deny did not override allow or lost rule id");
    decision = compiled.query(WORKERLET_PERMISSION_NET, "", 0);
    require(decision.state == WORKERLET_PERMISSION_STATE_PARTIAL,
            "scoped net policy did not query as partial");
}

void test_copy_lifetime_and_atomic_failure() {
    std::string identity("before");
    std::string module("workerlet:permissions");
    std::string resource("APP_*");
    std::vector<const char*> modules(1, module.c_str());
    std::vector<workerlet_permission_rule> rules;
    rules.push_back(
        rule(WORKERLET_PERMISSION_ENV, WORKERLET_PERMISSION_ALLOW, resource.c_str(), 7));
    workerlet_capability_policy descriptor;
    workerlet_capability_policy_init(&descriptor);
    descriptor.application_identity = identity.c_str();
    descriptor.allowed_modules = &modules[0];
    descriptor.allowed_module_count = 1;
    descriptor.rules = &rules[0];
    descriptor.rule_count = 1;

    workerlet::CapabilityPolicy compiled;
    std::string error;
    require(compiled.configure(&descriptor, &error), error);
    identity.assign("after");
    module.assign("workerlet:fs");
    resource.assign("NOPE");
    require(compiled.application_identity() == "before",
            "policy retained application identity pointer");
    require(compiled.module_decision("workerlet:permissions") == workerlet::kModuleGranted,
            "policy retained module pointer");
    require(compiled.evaluate(WORKERLET_PERMISSION_ENV, "APP_MODE").state ==
                WORKERLET_PERMISSION_STATE_GRANTED,
            "policy retained resource pointer");

    workerlet_capability_policy invalid = descriptor;
    invalid.version = WORKERLET_CAPABILITY_POLICY_VERSION + 1;
    require(!compiled.configure(&invalid, &error), "unknown policy version was accepted");
    require(compiled.application_identity() == "before" &&
                compiled.module_decision("workerlet:permissions") == workerlet::kModuleGranted,
            "failed configure partially mutated policy");
}

void test_explicit_environment_snapshot() {
    std::string name("APP_MODE");
    std::string value("production");
    const char* module = "workerlet:env";
    workerlet_permission_rule rules[2] = {
        rule(WORKERLET_PERMISSION_ENV, WORKERLET_PERMISSION_ALLOW, "APP_*", 401),
        rule(WORKERLET_PERMISSION_ENV, WORKERLET_PERMISSION_DENY, "APP_SECRET", 402)};
    workerlet_env_entry entries[2] = {env_entry(name.c_str(), value.c_str()),
                                      env_entry("APP_EMPTY", "")};
    workerlet_capability_policy descriptor;
    workerlet_capability_policy_init(&descriptor);
    descriptor.allowed_modules = &module;
    descriptor.allowed_module_count = 1;
    descriptor.rules = rules;
    descriptor.rule_count = 2;
    descriptor.env_entries = entries;
    descriptor.env_entry_count = 2;

    workerlet::CapabilityPolicy compiled;
    std::string error;
    require(compiled.configure(&descriptor, &error), error);
    std::string copied;
    require(compiled.env_value("APP_MODE", &copied) && copied == "production",
            "explicit environment value was not copied");
    require(compiled.env_value("APP_EMPTY", &copied) && copied.empty(),
            "empty environment value was confused with absence");
    require(!compiled.env_value("APP_MISSING", &copied),
            "absent environment value was synthesized");
    require(compiled.query(WORKERLET_PERMISSION_ENV, "APP_MODE", 0).state ==
                WORKERLET_PERMISSION_STATE_GRANTED,
            "built environment operation still queried as unavailable");

    name.assign("MUTATED");
    value.assign("mutated");
    entries[0].name = "MUTATED";
    entries[0].value = "mutated";
    require(compiled.env_value("APP_MODE", &copied) && copied == "production",
            "environment snapshot retained caller-owned storage");

    workerlet_env_entry invalid = env_entry("APP_SECRET", "forbidden");
    descriptor.env_entries = &invalid;
    descriptor.env_entry_count = 1;
    require(!compiled.configure(&descriptor, &error),
            "explicitly denied environment entry was accepted");

    invalid = env_entry("UNSCOPED", "forbidden");
    require(!compiled.configure(&descriptor, &error),
            "environment entry without an allow rule was accepted");

    invalid = env_entry("APP_MODE", "one");
    workerlet_env_entry duplicate[2] = {invalid, env_entry("APP_MODE", "two")};
    descriptor.env_entries = duplicate;
    descriptor.env_entry_count = 2;
    require(!compiled.configure(&descriptor, &error), "duplicate environment entry was accepted");

    descriptor.allowed_modules = NULL;
    descriptor.allowed_module_count = 0;
    descriptor.env_entries = &invalid;
    descriptor.env_entry_count = 1;
    require(!compiled.configure(&descriptor, &error),
            "environment snapshot without workerlet:env was accepted");

    descriptor.allowed_modules = &module;
    descriptor.allowed_module_count = 1;
    invalid = env_entry("APP_*", "forbidden");
    descriptor.env_entries = &invalid;
    require(!compiled.configure(&descriptor, &error),
            "wildcard environment entry name was accepted");

    invalid = env_entry("APP_MODE", NULL);
    require(!compiled.configure(&descriptor, &error), "NULL environment value was accepted");

    invalid = env_entry("APP_MODE", "value");
    invalid.struct_size--;
    require(!compiled.configure(&descriptor, &error),
            "short environment entry descriptor was accepted");

    invalid = env_entry("APP_MODE", "value");
    invalid.reserved = 1;
    require(!compiled.configure(&descriptor, &error),
            "environment entry reserved field was accepted");

    std::string oversized(16385, 'x');
    invalid = env_entry("APP_MODE", oversized.c_str());
    require(!compiled.configure(&descriptor, &error), "oversized environment value was accepted");

    descriptor.env_entries = NULL;
    descriptor.env_entry_count = 1;
    require(!compiled.configure(&descriptor, &error), "NULL environment entry array was accepted");

    descriptor.env_entries = &invalid;
    descriptor.env_entry_count = 257;
    require(!compiled.configure(&descriptor, &error),
            "oversized environment entry count was accepted");

    require(compiled.env_value("APP_MODE", &copied) && copied == "production",
            "failed environment configure partially mutated snapshot");
}

void test_rejects_retired_policy() {
    workerlet_capability_policy policy;
    workerlet_capability_policy_init(&policy);
    workerlet::CapabilityPolicy compiled;
    std::string error;
    policy.version = 1;
    require(!compiled.configure(&policy, &error), "retired policy version accepted");
    policy.struct_size = offsetof(workerlet_capability_policy, env_entries);
    require(!compiled.configure(&policy, &error), "retired policy layout accepted");
}

void expect_invalid_rule(const workerlet_permission_rule& invalid, const char* label) {
    workerlet::CapabilityPolicy compiled;
    std::vector<workerlet_permission_rule> rules(1);
    std::memcpy(&rules[0], &invalid, sizeof(invalid));
    std::string error;
    require(!configure(&compiled, std::vector<const char*>(), rules, NULL, &error),
            std::string(label) + " was accepted");
    require(!error.empty(), std::string(label) + " returned no error");
}

void test_malformed_rules() {
    workerlet_permission_rule invalid =
        rule(WORKERLET_PERMISSION_ENV, WORKERLET_PERMISSION_ALLOW, "x", 1);
    uint32_t invalid_value = 999;
    std::memcpy(&invalid.permission, &invalid_value, sizeof(invalid_value));
    expect_invalid_rule(invalid, "unknown permission");

    invalid = rule(WORKERLET_PERMISSION_ENV, WORKERLET_PERMISSION_ALLOW, "APP_*", 1);
    std::memcpy(&invalid.action, &invalid_value, sizeof(invalid_value));
    expect_invalid_rule(invalid, "unknown action");

    invalid = rule(WORKERLET_PERMISSION_ENV, WORKERLET_PERMISSION_ALLOW, "APP_*_BAD", 1);
    expect_invalid_rule(invalid, "non-suffix env wildcard");

    invalid = rule(WORKERLET_PERMISSION_READ, WORKERLET_PERMISSION_ALLOW, "/srv/app/../secret", 1);
    expect_invalid_rule(invalid, "non-canonical path");

    invalid = rule(WORKERLET_PERMISSION_SYS, WORKERLET_PERMISSION_ALLOW, "arbitraryNativeCall", 1);
    expect_invalid_rule(invalid, "unknown sys kind");

    invalid = rule(WORKERLET_PERMISSION_ENGINE, WORKERLET_PERMISSION_DENY, "arbitraryEngineOp", 1);
    expect_invalid_rule(invalid, "unknown engine operation");

    invalid = rule(WORKERLET_PERMISSION_RAW_SOCKET, WORKERLET_PERMISSION_ALLOW, "tcp", 1);
    expect_invalid_rule(invalid, "scoped boolean permission");

    invalid = rule(WORKERLET_PERMISSION_ENV, WORKERLET_PERMISSION_ALLOW, "APP_*", 0);
    expect_invalid_rule(invalid, "zero rule id");

    invalid = rule(WORKERLET_PERMISSION_ENV, WORKERLET_PERMISSION_ALLOW, "APP_*", 1);
    invalid.reserved = 1;
    expect_invalid_rule(invalid, "nonzero reserved field");

    std::vector<workerlet_permission_rule> duplicate;
    duplicate.push_back(rule(WORKERLET_PERMISSION_ENV, WORKERLET_PERMISSION_ALLOW, "APP_*", 1));
    duplicate.push_back(rule(WORKERLET_PERMISSION_ENV, WORKERLET_PERMISSION_DENY, "APP_SECRET", 1));
    workerlet::CapabilityPolicy compiled;
    std::string error;
    require(!configure(&compiled, std::vector<const char*>(), duplicate, NULL, &error),
            "duplicate rule id was accepted");
}

// Binding v1 §7.3: per-binding policies and origin isolation
// (docs/design/bindings-v1.md §3.1-§3.3). The binding policy set is
// compiled from wire descriptors and is fully separate from the User
// policy: a Binding grant can never widen what the User can do, an
// unknown Binding ID fails closed, and Native Handles carry an
// unforgeable owner that only their origin may touch.

workerlet::WorkerBindingDescriptor binding_descriptor(const std::string& name,
                                                      const std::vector<std::string>& modules,
                                                      const std::vector<std::string>& profiles,
                                                      const std::vector<std::string>& net_rules,
                                                      const std::vector<std::string>& fs_write) {
    workerlet::WorkerBindingDescriptor descriptor;
    descriptor.name = name;
    descriptor.source.assign(3, 0x5a);
    descriptor.config_json = "{}";
    descriptor.modules = modules;
    descriptor.profiles = profiles;
    descriptor.net_rules = net_rules;
    descriptor.fs_read.clear();
    descriptor.fs_write = fs_write;
    descriptor.env.push_back("APP_MODE");
    descriptor.stdio.push_back("stdout");
    return descriptor;
}

void test_binding_policy_origin_isolation() {
    const workerlet::WorkerBindingDescriptor mongo = binding_descriptor(
        "mongo", {"workerlet:internal/core", "workerlet:utils"},
        {"network-client", "filesystem-write"}, {"127.0.0.1:27017"}, {"/var/lib/workerlet/mongo"});

    workerlet::BindingPolicySet set;
    std::string error;
    require(set.configure(std::vector<workerlet::WorkerBindingDescriptor>{mongo}, &error),
            "valid binding policy set was rejected: " + error);
    require(set.has("mongo") && !set.has("redis"), "binding set lookup failed");
    require(set.ids() == std::vector<std::string>{"mongo"}, "binding set ids are wrong");

    const workerlet::BindingPolicy* policy = set.policy("mongo");
    require(policy != NULL, "mongo binding policy missing");

    // §3.1: the Binding gate only consults the named Binding policy.
    require(policy->egress.allows_host("127.0.0.1", 27017),
            "authorized binding net target was denied");
    require(!policy->egress.allows_host("127.0.0.1", 9999),
            "wrong port was allowed by the binding net policy");
    require(!policy->egress.allows_host("evil.example.com", 27017),
            "unknown host was allowed by the binding net policy");

    require(policy->module_decision("workerlet:internal/core") == workerlet::kModuleGranted,
            "granted binding module was denied");
    require(policy->module_decision("workerlet:utils") == workerlet::kModuleGranted,
            "granted binding module was denied");
    require(policy->module_decision("workerlet:posix-socket") == workerlet::kModuleForbidden,
            "raw Posix Socket was not permanently forbidden");
    require(policy->module_decision("workerlet:fs") == workerlet::kModuleDenied,
            "user facade was granted to the binding policy");
    require(policy->module_decision("workerlet:ffi") == workerlet::kModuleForbidden,
            "permanently forbidden module was not forbidden");
    require(policy->module_decision("workerlet:uuid") == workerlet::kModuleDenied,
            "ungranted module was allowed");

    require(
        policy->capability.evaluate(WORKERLET_PERMISSION_WRITE, "/var/lib/workerlet/mongo").state ==
            WORKERLET_PERMISSION_STATE_GRANTED,
        "binding fs write path was denied");
    require(
        policy->capability.evaluate(WORKERLET_PERMISSION_WRITE, "/var/lib/workerlet/mongo/journal")
                .state == WORKERLET_PERMISSION_STATE_GRANTED,
        "binding fs write child path was denied");
    require(
        policy->capability.evaluate(WORKERLET_PERMISSION_READ, "/var/lib/workerlet/mongo").state ==
            WORKERLET_PERMISSION_STATE_DENIED,
        "binding fs read on a write-only path was granted");
    require(
        policy->capability.evaluate(WORKERLET_PERMISSION_WRITE, "/var/lib/workerlet/other").state ==
            WORKERLET_PERMISSION_STATE_DENIED,
        "binding fs write escaped the authorized directory");
    require(policy->env.size() == 1 && policy->env[0] == "APP_MODE", "binding env names are wrong");
    require(policy->stdio.size() == 1 && policy->stdio[0] == "stdout",
            "binding stdio streams are wrong");
    require(policy->profiles.size() == 2 && policy->profiles[0] == "network-client" &&
                policy->profiles[1] == "filesystem-write",
            "binding sandbox profiles are wrong");

    // Unknown Binding ID: fail closed at the set level, never a default
    // allow or an exception.
    require(set.policy("redis") == NULL, "unknown binding id resolved to a policy");
    require(set.evaluate("redis", WORKERLET_PERMISSION_READ, "/x").state ==
                WORKERLET_PERMISSION_STATE_DENIED,
            "unknown binding id evaluated as granted");

    // §3.2: the User policy is never widened by any Binding grant. The
    // user gate below holds a user-only policy and must still deny the
    // Binding's write path and Binding-only workerlet modules.
    workerlet::CapabilityPolicy user_policy;
    std::vector<workerlet_permission_rule> user_rules;
    user_rules.push_back(
        rule(WORKERLET_PERMISSION_READ, WORKERLET_PERMISSION_ALLOW, "/srv/apps/orders/public", 7));
    require(
        configure(&user_policy, std::vector<const char*>{"workerlet:fs"}, user_rules, NULL, &error),
        "user policy fixture rejected: " + error);
    require(user_policy.evaluate(WORKERLET_PERMISSION_WRITE, "/var/lib/workerlet/mongo").state ==
                WORKERLET_PERMISSION_STATE_DENIED,
            "binding fs write widened the user policy");
    require(user_policy.evaluate(WORKERLET_PERMISSION_READ, "/var/lib/workerlet/mongo").state ==
                WORKERLET_PERMISSION_STATE_DENIED,
            "binding fs read widened the user policy");
    require(user_policy.module_decision("workerlet:internal/core") != workerlet::kModuleGranted,
            "binding module grant widened the user module policy");

    // Atomic configure: any invalid descriptor rejects the whole set and
    // leaves no partial state behind.
    const workerlet::WorkerBindingDescriptor forbidden_module =
        binding_descriptor("bad-module", {"workerlet:ffi"}, {}, {}, {});
    workerlet::BindingPolicySet partial;
    require(!partial.configure(
                std::vector<workerlet::WorkerBindingDescriptor>{mongo, forbidden_module}, &error) &&
                !error.empty(),
            "forbidden binding module was accepted");
    require(!partial.has("mongo") && partial.ids().empty(),
            "failed configure left partial binding state");

    const workerlet::WorkerBindingDescriptor bad_target =
        binding_descriptor("bad-target", {"workerlet:utils"}, {}, {"noport"}, {});
    workerlet::BindingPolicySet target_set;
    require(!target_set.configure(std::vector<workerlet::WorkerBindingDescriptor>{bad_target},
                                  &error) &&
                !error.empty(),
            "invalid binding net target was accepted");

    const workerlet::WorkerBindingDescriptor bad_profile =
        binding_descriptor("bad-profile", {"workerlet:utils"}, {"network-server"}, {}, {});
    workerlet::BindingPolicySet profile_set;
    require(!profile_set.configure(std::vector<workerlet::WorkerBindingDescriptor>{bad_profile},
                                   &error) &&
                !error.empty(),
            "unknown binding sandbox profile was accepted");

    const workerlet::WorkerBindingDescriptor same_id =
        binding_descriptor("mongo", {"workerlet:utils"}, {}, {}, {});
    workerlet::BindingPolicySet duplicate_set;
    require(!duplicate_set.configure(
                std::vector<workerlet::WorkerBindingDescriptor>{mongo, same_id}, &error) &&
                !error.empty(),
            "duplicate binding ids were accepted");

    // §3.1: Native Handle ownership. A handle without a recorded owner is
    // invalid; only its own origin may touch it.
    workerlet::NativeHandleOwner handle;
    require(!handle.valid(), "ownerless handle is valid");

    workerlet::RuntimeOrigin user_origin;
    require(user_origin.valid(), "default user origin is invalid");
    workerlet::RuntimeOrigin mongo_origin;
    mongo_origin.domain = workerlet::RuntimeDomain::kBinding;
    require(!mongo_origin.valid(), "binding origin without an id is valid");
    mongo_origin.binding_id = "mongo";
    require(mongo_origin.valid(), "binding origin with an id is invalid");
    workerlet::RuntimeOrigin redis_origin;
    redis_origin.domain = workerlet::RuntimeDomain::kBinding;
    redis_origin.binding_id = "redis";

    handle.origin = mongo_origin;
    handle.open_mode = 2; // O_WRONLY creation mode
    handle.recorded = true;
    require(handle.valid(), "owned handle is invalid");
    require(workerlet::handle_owner_matches(handle, mongo_origin), "the owning origin was denied");
    require(!workerlet::handle_owner_matches(handle, user_origin),
            "the user origin touched a binding handle");
    require(!workerlet::handle_owner_matches(handle, redis_origin),
            "a different binding touched the handle");
    workerlet::RuntimeOrigin no_id;
    no_id.domain = workerlet::RuntimeDomain::kBinding;
    require(!workerlet::handle_owner_matches(handle, no_id),
            "an invalid caller origin touched the handle");
}

// Binding v1 §7.4: the READY sandbox profile digest is computed over the
// canonical union of the worker's binding profiles — sorted, de-duplicated,
// and independent of the descriptor arrival order.

void test_binding_profile_digest_and_consistency() {
    const workerlet::WorkerBindingDescriptor mongo = binding_descriptor(
        "mongo", {"workerlet:internal/core"}, {"network-client", "filesystem-write"},
        {"127.0.0.1:27017"}, {"/var/lib/workerlet/mongo"});
    const workerlet::WorkerBindingDescriptor redis =
        binding_descriptor("redis", {"workerlet:utils"}, {"network-client", "filesystem-read"},
                           {"127.0.0.1:6379"}, {});

    require(
        workerlet::compute_binding_profile_digest(std::vector<workerlet::WorkerBindingDescriptor>())
            .empty(),
        "zero-binding profile digest is not empty");

    const std::string mongo_digest = workerlet::compute_binding_profile_digest(
        std::vector<workerlet::WorkerBindingDescriptor>{mongo});
    require(mongo_digest.size() == 71 && mongo_digest.rfind("sha256:", 0) == 0,
            "binding profile digest is not a sha256 hex digest");
    require(mongo_digest == workerlet::compute_binding_profile_digest(
                                std::vector<workerlet::WorkerBindingDescriptor>{mongo}),
            "binding profile digest is not deterministic");

    const std::string union_digest = workerlet::compute_binding_profile_digest(
        std::vector<workerlet::WorkerBindingDescriptor>{mongo, redis});
    require(union_digest == workerlet::compute_binding_profile_digest(
                                std::vector<workerlet::WorkerBindingDescriptor>{redis, mongo}),
            "binding profile digest depends on descriptor order");
    require(union_digest != mongo_digest, "profile union digest equals a single-binding digest");

    // A second binding that shares every profile adds nothing to the union.
    const workerlet::WorkerBindingDescriptor mongo_tls = binding_descriptor(
        "mongo-tls", {"workerlet:internal/core"}, {"network-client", "filesystem-write"},
        {"db.example.com:27017"}, {"/var/lib/workerlet/mongo"});
    require(mongo_digest == workerlet::compute_binding_profile_digest(
                                std::vector<workerlet::WorkerBindingDescriptor>{mongo, mongo_tls}),
            "duplicate profiles changed the union digest");

    // §4.1: resource permissions require their sandbox profiles; the
    // policy set rejects an inconsistent descriptor atomically.
    const workerlet::WorkerBindingDescriptor net_without_profile =
        binding_descriptor("net-bad", {"workerlet:utils"}, {}, {"127.0.0.1:27017"}, {});
    workerlet::BindingPolicySet net_set;
    std::string error;
    require(!net_set.configure(std::vector<workerlet::WorkerBindingDescriptor>{net_without_profile},
                               &error) &&
                !error.empty(),
            "net rules without the network-client profile were accepted");

    const workerlet::WorkerBindingDescriptor write_without_profile =
        binding_descriptor("fs-bad", {"workerlet:utils"}, {}, {}, {"/var/lib/workerlet/mongo"});
    workerlet::BindingPolicySet fs_set;
    require(!fs_set.configure(
                std::vector<workerlet::WorkerBindingDescriptor>{write_without_profile}, &error) &&
                !error.empty(),
            "fs write without the filesystem-write profile was accepted");

    workerlet::WorkerBindingDescriptor read_without_profile =
        binding_descriptor("fs-read-bad", {"workerlet:utils"}, {}, {}, {});
    read_without_profile.fs_read.push_back("/etc/workerlet/mongo");
    workerlet::BindingPolicySet read_set;
    require(!read_set.configure(
                std::vector<workerlet::WorkerBindingDescriptor>{read_without_profile}, &error) &&
                !error.empty(),
            "fs read without the filesystem-read profile was accepted");

    const workerlet::WorkerBindingDescriptor sqlite_without_profile =
        binding_descriptor("sqlite-bad", {"workerlet:sqlite"}, {}, {}, {});
    workerlet::BindingPolicySet sqlite_set;
    require(!sqlite_set.configure(
                std::vector<workerlet::WorkerBindingDescriptor>{sqlite_without_profile}, &error) &&
                error.find("sqlite") != std::string::npos,
            "workerlet:sqlite without the sqlite profile was accepted");

    const workerlet::WorkerBindingDescriptor wasi_without_profile =
        binding_descriptor("wasi-bad", {"workerlet:wasi"}, {}, {}, {});
    workerlet::BindingPolicySet wasi_set;
    require(!wasi_set.configure(
                std::vector<workerlet::WorkerBindingDescriptor>{wasi_without_profile}, &error) &&
                error.find("wasi") != std::string::npos,
            "workerlet:wasi without the wasi profile was accepted");

    // An empty allow list needs no profile.
    const workerlet::WorkerBindingDescriptor empty_net =
        binding_descriptor("empty-net", {"workerlet:utils"}, {}, {}, {});
    workerlet::BindingPolicySet empty_set;
    require(empty_set.configure(std::vector<workerlet::WorkerBindingDescriptor>{empty_net}, &error),
            "empty net allow list without a profile was rejected");
}

void test_d5_net_target_overflow_and_control_char_paths() {
    std::string error;

    // D5-SEC-3: split_net_target must reject 32-bit wraparound ports, >65535 ports, 0, and
    // leading-zero ports for both hostname/IPv4 and bracketed IPv6 targets.
    const char* bad_net_targets[] = {
        "example.com:4294967739", // 2^32 + 443 wraparound
        "[::1]:4294967739",       "example.com:65536", "example.com:100000",
        "example.com:0",          "example.com:00443", "[::1]:0443",
    };
    for (size_t i = 0; i < sizeof(bad_net_targets) / sizeof(bad_net_targets[0]); ++i) {
        const workerlet::WorkerBindingDescriptor desc = binding_descriptor(
            "bad-port", {"workerlet:utils"}, {"network-client"}, {bad_net_targets[i]}, {});
        workerlet::BindingPolicySet set;
        require(!set.configure(std::vector<workerlet::WorkerBindingDescriptor>{desc}, &error) &&
                    !error.empty(),
                std::string("BindingPolicySet accepted malformed port target: ") +
                    bad_net_targets[i]);
    }

    // D5-SEC-4: normalize_path must reject embedded NUL and ASCII control characters (<0x20, 0x7f)
    // during rule compilation, binding policy compilation, and runtime path evaluation.
    const char* bad_cstr_paths[] = {
        "/srv/app\n/secret.txt",
        "/srv/app\r/secret.txt",
        "/srv/app\t/secret.txt",
        "/srv/app\x7f/secret.txt",
    };
    for (size_t i = 0; i < sizeof(bad_cstr_paths) / sizeof(bad_cstr_paths[0]); ++i) {
        std::vector<workerlet_permission_rule> rules(
            1, rule(WORKERLET_PERMISSION_READ, WORKERLET_PERMISSION_ALLOW, bad_cstr_paths[i], 91));
        workerlet::CapabilityPolicy rejected;
        require(!configure(&rejected, std::vector<const char*>(), rules, NULL, &error),
                "CapabilityPolicy accepted control-character filesystem rule");
    }

    const std::string bad_paths[] = {
        std::string("/srv/app\0/secret.txt", 20),
        "/srv/app\n/secret.txt",
        "/srv/app\r/secret.txt",
        "/srv/app\t/secret.txt",
        "/srv/app\x7f/secret.txt",
    };
    for (size_t i = 0; i < sizeof(bad_paths) / sizeof(bad_paths[0]); ++i) {
        workerlet::WorkerBindingDescriptor desc =
            binding_descriptor("bad-fs", {"workerlet:utils"}, {"filesystem-read"}, {}, {});
        desc.fs_read.push_back(bad_paths[i]);
        workerlet::BindingPolicySet fs_set;
        require(!fs_set.configure(std::vector<workerlet::WorkerBindingDescriptor>{desc}, &error),
                "BindingPolicySet accepted embedded-NUL or control-character fs path");
    }

    std::vector<workerlet_permission_rule> allow_rules;
    allow_rules.push_back(
        rule(WORKERLET_PERMISSION_READ, WORKERLET_PERMISSION_ALLOW, "/srv/app", 92));
    workerlet::CapabilityPolicy compiled;
    require(configure(&compiled, std::vector<const char*>(), allow_rules, NULL, &error), error);
    for (size_t i = 0; i < sizeof(bad_paths) / sizeof(bad_paths[0]); ++i) {
        require(compiled.evaluate(WORKERLET_PERMISSION_READ, bad_paths[i]).state ==
                    WORKERLET_PERMISSION_STATE_DENIED,
                "CapabilityPolicy granted control-character filesystem evaluation path");
    }
}

#if defined(_WIN32)
void test_windows_drive_path_normalization() {
    std::vector<workerlet_permission_rule> rules;
    rules.push_back(
        rule(WORKERLET_PERMISSION_READ, WORKERLET_PERMISSION_ALLOW, "C:/srv/app/data", 70));
    workerlet::CapabilityPolicy compiled;
    std::string error;
    require(configure(&compiled, std::vector<const char*>(), rules, NULL, &error), error);
    require(compiled.evaluate(WORKERLET_PERMISSION_READ, "C:/srv/app/data/public/file.txt").state ==
                WORKERLET_PERMISSION_STATE_GRANTED,
            "Windows forward-slash path was not normalized");
    require(compiled.evaluate(WORKERLET_PERMISSION_READ, "C:\\srv\\app\\data\\public\\file.txt")
                    .state == WORKERLET_PERMISSION_STATE_GRANTED,
            "Windows backslash path was not normalized");
    require(compiled.evaluate(WORKERLET_PERMISSION_READ, "D:/srv/app/data/file.txt").state ==
                WORKERLET_PERMISSION_STATE_DENIED,
            "Windows path escaped to another drive");
    require(compiled.evaluate(WORKERLET_PERMISSION_READ, "C:/srv/app/../../etc").state ==
                WORKERLET_PERMISSION_STATE_DENIED,
            "Windows path traversal escaped the root");
}
#endif

void test_engine_permission_gates() {
    workerlet::CapabilityPolicy disabled;
    std::string error;
    require(disabled.configure(NULL, &error), error);
    require(disabled.engine_operation_allowed("eval") && disabled.engine_operation_allowed("wasm"),
            "default disabled policy did not allow ambient eval and wasm");
    require(disabled.query(WORKERLET_PERMISSION_ENGINE, "gc", 0).state ==
                WORKERLET_PERMISSION_STATE_UNAVAILABLE,
            "gc engine operation queried as available");

    workerlet::CapabilityPolicy default_enabled;
    require(configure(&default_enabled, std::vector<const char*>(),
                      std::vector<workerlet_permission_rule>(), NULL, &error),
            error);
    workerlet::PermissionDecision eval_decision =
        default_enabled.query(WORKERLET_PERMISSION_ENGINE, "eval", 0);
    workerlet::PermissionDecision wasm_decision =
        default_enabled.query(WORKERLET_PERMISSION_ENGINE, "wasm", 0);
    require(eval_decision.state == WORKERLET_PERMISSION_STATE_GRANTED &&
                eval_decision.rule_id == 0 && default_enabled.engine_operation_allowed("eval"),
            "enabled policy without engine rules did not grant eval by default");
    require(wasm_decision.state == WORKERLET_PERMISSION_STATE_GRANTED &&
                wasm_decision.rule_id == 0 && default_enabled.engine_operation_allowed("wasm"),
            "enabled policy without engine rules did not grant wasm by default");
    require(default_enabled.query(WORKERLET_PERMISSION_ENGINE, "snapshot", 0).state ==
                    WORKERLET_PERMISSION_STATE_UNAVAILABLE &&
                default_enabled.query(WORKERLET_PERMISSION_ENGINE, "profiler", 0).state ==
                    WORKERLET_PERMISSION_STATE_UNAVAILABLE,
            "unbuilt engine operations queried as available");

    std::vector<workerlet_permission_rule> rules;
    rules.push_back(rule(WORKERLET_PERMISSION_ENGINE, WORKERLET_PERMISSION_ALLOW, "eval", 70));
    rules.push_back(rule(WORKERLET_PERMISSION_ENGINE, WORKERLET_PERMISSION_DENY, "eval", 71));
    rules.push_back(rule(WORKERLET_PERMISSION_ENGINE, WORKERLET_PERMISSION_DENY, "wasm", 72));
    workerlet::CapabilityPolicy denied;
    require(configure(&denied, std::vector<const char*>(), rules, NULL, &error), error);
    eval_decision = denied.query(WORKERLET_PERMISSION_ENGINE, "eval", 0);
    wasm_decision = denied.query(WORKERLET_PERMISSION_ENGINE, "wasm", 0);
    require(eval_decision.state == WORKERLET_PERMISSION_STATE_DENIED &&
                eval_decision.rule_id == 71 && !denied.engine_operation_allowed("eval"),
            "explicit engine eval deny did not win with rule id");
    require(wasm_decision.state == WORKERLET_PERMISSION_STATE_DENIED &&
                wasm_decision.rule_id == 72 && !denied.engine_operation_allowed("wasm"),
            "explicit engine wasm deny did not report rule id");
}

} // namespace

int main() {
    test_initializers_and_default_deny();
    test_module_build_and_visibility_gates();
    test_manifest_matches_module_gates();
    test_scope_matching_and_deny_precedence();
    test_net_policy_and_rule_ids();
    test_copy_lifetime_and_atomic_failure();
    test_explicit_environment_snapshot();
    test_rejects_retired_policy();
    test_malformed_rules();
    test_engine_permission_gates();
    test_binding_policy_origin_isolation();
    test_binding_profile_digest_and_consistency();
    test_d5_net_target_overflow_and_control_char_paths();
#if defined(_WIN32)
    test_windows_drive_path_normalization();
#endif
    return 0;
}
