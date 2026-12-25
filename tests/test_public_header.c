#include "workerlet/runtime.h"

int main(void) {
    workerlet_worker_config invalid = {0};
    invalid.max_inflight_requests = 123;
    if (workerlet_worker_config_init_sized(&invalid, sizeof(invalid), 7) !=
            WORKERLET_INVALID_ARGUMENT ||
        workerlet_worker_config_init_sized(&invalid, sizeof(invalid) - 1, WORKERLET_ABI_VERSION) !=
            WORKERLET_INVALID_ARGUMENT ||
        invalid.max_inflight_requests != 123) {
        return 20;
    }
    workerlet_build_info build_info;
    workerlet_build_info_init(&build_info);
    if (build_info.struct_size != sizeof(build_info) ||
        build_info.version != WORKERLET_BUILD_INFO_VERSION ||
        workerlet_runtime_build_info(NULL) != WORKERLET_INVALID_ARGUMENT) {
        return 16;
    }

    build_info.version = 1;
    if (workerlet_runtime_build_info(&build_info) != WORKERLET_INVALID_ARGUMENT) {
        return 17;
    }
    workerlet_build_info_init(&build_info);
    build_info.struct_size = offsetof(workerlet_build_info, build_id);
    if (workerlet_runtime_build_info(&build_info) != WORKERLET_INVALID_ARGUMENT) {
        return 18;
    }
    workerlet_build_info_init(&build_info);
    if (workerlet_runtime_build_info(&build_info) != WORKERLET_OK || build_info.abi_version != 8 ||
        build_info.fetchrpc_version != 4) {
        return 19;
    }

    if (sizeof(workerlet_egress_action) != sizeof(uint32_t) ||
        sizeof(workerlet_permission_action) != sizeof(uint32_t) ||
        sizeof(workerlet_permission_name) != sizeof(uint32_t) ||
        sizeof(workerlet_permission_state) != sizeof(uint32_t)) {
        return 1;
    }
    workerlet_egress_rule egress_rule;
    workerlet_egress_rule_init(&egress_rule);
    if (egress_rule.struct_size != sizeof(egress_rule) ||
        egress_rule.action != WORKERLET_EGRESS_DENY || egress_rule.target != NULL ||
        egress_rule.port_start != 0 || egress_rule.port_end != 0 || egress_rule.rule_id != 0 ||
        egress_rule.reserved != 0) {
        return 8;
    }

    workerlet_egress_policy egress_policy;
    workerlet_egress_policy_init(&egress_policy);
    if (egress_policy.struct_size != sizeof(egress_policy) ||
        egress_policy.default_action != WORKERLET_EGRESS_DENY || egress_policy.rules != NULL ||
        egress_policy.rule_count != 0 || egress_policy.reserved != 0) {
        return 9;
    }

    workerlet_resource_limits limits;
    workerlet_resource_limits_init(&limits);
    if (limits.struct_size != sizeof(limits) || limits.enabled_fields != 0 ||
        limits.reserved != 0) {
        return 5;
    }

    workerlet_permission_rule permission_rule;
    workerlet_permission_rule_init(&permission_rule);
    if (permission_rule.struct_size != sizeof(permission_rule) ||
        permission_rule.permission != WORKERLET_PERMISSION_NONE ||
        permission_rule.action != WORKERLET_PERMISSION_DENY || permission_rule.resource != NULL ||
        permission_rule.rule_id != 0 || permission_rule.reserved != 0) {
        return 10;
    }

    workerlet_env_entry environment;
    workerlet_env_entry_init(&environment);
    if (environment.struct_size != sizeof(environment) || environment.name != NULL ||
        environment.value != NULL || environment.reserved != 0) {
        return 11;
    }

    workerlet_capability_policy capability_policy;
    workerlet_capability_policy_init(&capability_policy);
    if (capability_policy.struct_size != sizeof(capability_policy) ||
        capability_policy.version != WORKERLET_CAPABILITY_POLICY_VERSION ||
        capability_policy.application_identity != NULL ||
        capability_policy.allowed_modules != NULL || capability_policy.allowed_module_count != 0 ||
        capability_policy.rules != NULL || capability_policy.rule_count != 0 ||
        capability_policy.net_policy != NULL || capability_policy.reserved != 0 ||
        capability_policy.env_entries != NULL || capability_policy.env_entry_count != 0 ||
        capability_policy.env_reserved != 0) {
        return 12;
    }

    workerlet_audit_record audit;
    workerlet_audit_record_init(&audit);
    if (audit.struct_size != sizeof(audit) || audit.version != 0 || audit.worker_id != 0 ||
        audit.request_id != 0 || audit.application_identity.data != NULL ||
        audit.manifest_hash.size != 0) {
        return 13;
    }
    if (workerlet_audit_record_decode(NULL, &audit) != WORKERLET_INVALID_ARGUMENT ||
        WORKERLET_EVENT_AUDIT <= WORKERLET_EVENT_REQUEST_TIMEOUT) {
        return 14;
    }
    {
        workerlet_memory_metrics metrics;
        uint8_t payload[4 + 18 * 8] = {0};
        workerlet_event event = {0};
        size_t index;
        payload[0] = WORKERLET_MEMORY_METRICS_VERSION;
        for (index = 0; index < 18; ++index) {
            payload[4 + index * 8] = (uint8_t)(index + 1);
        }
        event.struct_size = sizeof(event);
        event.type = WORKERLET_EVENT_MEMORY_METRICS;
        event.payload.data = payload;
        event.payload.size = sizeof(payload);
        workerlet_memory_metrics_init(&metrics);
        if (metrics.struct_size != sizeof(metrics) ||
            workerlet_memory_metrics_decode(&event, &metrics) != WORKERLET_OK ||
            metrics.version != WORKERLET_MEMORY_METRICS_VERSION || metrics.malloc_size != 1 ||
            metrics.binary_object_size != 18 ||
            WORKERLET_EVENT_MEMORY_METRICS <= WORKERLET_EVENT_AUDIT ||
            workerlet_worker_request_memory_metrics(NULL) != WORKERLET_INVALID_ARGUMENT) {
            return 17;
        }
        event.payload.size--;
        workerlet_memory_metrics_init(&metrics);
        if (workerlet_memory_metrics_decode(&event, &metrics) != WORKERLET_PROTOCOL_ERROR) {
            return 18;
        }
    }

    workerlet_worker_config config;
    workerlet_worker_config_init(&config);
    if (config.abi_version != WORKERLET_ABI_VERSION || WORKERLET_ABI_VERSION != 8u) {
        return 1;
    }
    if (config.tls_ca_bundle_path != NULL || config.max_fetch_request_body_bytes != 0 ||
        config.max_fetch_response_body_bytes != 0 || config.sandbox_required_features != 0 ||
        config.sandbox_cgroup_path != NULL || config.resource_limits != NULL ||
        config.egress_policy != NULL || config.capability_policy != NULL ||
        config.sandbox_network_namespace_fd != -1 || config.egress_reserved != 0) {
        return 2;
    }
    if (WORKERLET_RESOURCE_LIMIT_ALL !=
        (WORKERLET_RESOURCE_LIMIT_FILE_DESCRIPTORS | WORKERLET_RESOURCE_LIMIT_CGROUP_CPU_MAX |
         WORKERLET_RESOURCE_LIMIT_CGROUP_CPU_WEIGHT | WORKERLET_RESOURCE_LIMIT_CGROUP_MEMORY_HIGH |
         WORKERLET_RESOURCE_LIMIT_CGROUP_MEMORY_MAX |
         WORKERLET_RESOURCE_LIMIT_CGROUP_MEMORY_SWAP_MAX |
         WORKERLET_RESOURCE_LIMIT_CGROUP_PIDS_MAX)) {
        return 6;
    }
    if (WORKERLET_RESOURCE_UNLIMITED != UINT64_MAX ||
        WORKERLET_RESOURCE_PIDS_UNLIMITED != UINT32_MAX) {
        return 7;
    }
    if ((WORKERLET_SANDBOX_FEATURE_STRICT_BASE &
         (WORKERLET_SANDBOX_FEATURE_RLIMITS | WORKERLET_SANDBOX_FEATURE_NO_NEW_PRIVS |
          WORKERLET_SANDBOX_FEATURE_SECCOMP | WORKERLET_SANDBOX_FEATURE_LANDLOCK)) !=
        WORKERLET_SANDBOX_FEATURE_STRICT_BASE) {
        return 4;
    }
    if (workerlet_worker_load_bundle_named(NULL, NULL, 0, NULL) != WORKERLET_INVALID_ARGUMENT) {
        return 3;
    }
    if (workerlet_worker_load_trusted_bytecode_named(NULL, NULL, 0, NULL) !=
        WORKERLET_INVALID_ARGUMENT) {
        return 15;
    }
    if (workerlet_response_status_text(NULL, NULL) != WORKERLET_INVALID_ARGUMENT) {
        return 14;
    }
    {
        const uint32_t workers = workerlet_recommended_worker_count();
        const uint32_t cpus = workerlet_available_cpu_count();
        uint32_t cpu = UINT32_MAX;
        if (workers == 0 ||
            (cpus != 0 && (workers > cpus || workerlet_available_cpu_at(0, &cpu) != WORKERLET_OK ||
                           cpu == UINT32_MAX)) ||
            workerlet_available_cpu_at(cpus, &cpu) != WORKERLET_INVALID_ARGUMENT ||
            workerlet_worker_set_cpu_affinity(NULL, 0) != WORKERLET_INVALID_ARGUMENT) {
            return 15;
        }
    }
    {
        workerlet_bytes status_text;
        workerlet_event event = {0};
        const uint8_t valid_payload[] = {3, 0, 'O', 'K', '!', 0, 0};
        event.struct_size = sizeof(event);
        event.type = WORKERLET_EVENT_RESPONSE_HEAD;
        event.payload.data = valid_payload;
        event.payload.size = sizeof(valid_payload);
        if (workerlet_response_status_text(&event, &status_text) != WORKERLET_OK ||
            status_text.size != 3 || status_text.data[0] != 'O' || status_text.data[1] != 'K' ||
            status_text.data[2] != '!') {
            return 15;
        }
    }
    {
        workerlet_bytes status_text;
        workerlet_event event = {0};
        const uint8_t truncated_payload[] = {4, 0, 'B', 'a'};
        event.struct_size = sizeof(event);
        event.type = WORKERLET_EVENT_RESPONSE_HEAD;
        event.payload.data = truncated_payload;
        event.payload.size = sizeof(truncated_payload);
        if (workerlet_response_status_text(&event, &status_text) != WORKERLET_PROTOCOL_ERROR ||
            status_text.data != NULL || status_text.size != 0) {
            return 16;
        }
    }
    return 0;
}
