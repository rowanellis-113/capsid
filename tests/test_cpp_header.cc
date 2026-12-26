#include "workerlet/runtime.hpp"

#include <type_traits>

static_assert(!std::is_copy_constructible<workerlet::Worker>::value, "Worker must be move-only");
static_assert(std::is_move_constructible<workerlet::Worker>::value, "Worker must be movable");
static_assert(!std::is_copy_constructible<workerlet::CapabilityPolicyBuilder>::value,
              "CapabilityPolicyBuilder must not expose stale copied pointers");
static_assert(std::is_same<decltype(workerlet::recommended_worker_count()), uint32_t>::value,
              "recommended worker count type drifted");

int main() {
    workerlet::CapabilityPolicyBuilder builder;
    builder.application_identity("cpp-test")
        .allow_module("workerlet:permissions")
        .allow_module("workerlet:env")
        .allow(WORKERLET_PERMISSION_RAW_SOCKET, 1)
        .allow(WORKERLET_PERMISSION_ENV, "APP_*", 2)
        .deny(WORKERLET_PERMISSION_ENV, "APP_SECRET", 3)
        .environment("APP_MODE", "test")
        .net(WORKERLET_EGRESS_ALLOW, "api.example.com", 443, 443, 4);
    const workerlet_capability_policy& policy = builder.descriptor();
    if (!policy.application_identity || std::string(policy.application_identity) != "cpp-test" ||
        policy.allowed_module_count != 2 || policy.rule_count != 3 || policy.env_entry_count != 1 ||
        std::string(policy.env_entries[0].name) != "APP_MODE" ||
        std::string(policy.env_entries[0].value) != "test" || !policy.net_policy ||
        policy.net_policy->rule_count != 1 || policy.net_policy->rules[0].rule_id != 4) {
        return 1;
    }
    return 0;
}
