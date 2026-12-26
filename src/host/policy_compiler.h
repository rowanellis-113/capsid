#ifndef WORKERLET_HOST_POLICY_COMPILER_H
#define WORKERLET_HOST_POLICY_COMPILER_H

#include "workerlet/runtime.h"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace workerlet::host {

// Host/App effective-config compiler (M1D). The App request is the
// intersection of what the App asks for and what the Host allows; any
// overreach rejects the deployment. Rule IDs are stable hashes of the
// normalized rule (deterministic, non-zero, unique). effective.json
// records env names, literal/secret sources, secret key IDs and opaque
// revisions — never secret values.

struct FetchTarget {
    std::string host;
    std::vector<std::uint16_t> ports; // empty = any port on the host
};

struct HostPolicy {
    std::vector<std::string> module_allowlist;
    // Env patterns in the frozen Host grammar: "NAME", "PREFIX*", "*SUFFIX"
    // or "*" (any). Longest-prefix matching wins for denials.
    std::vector<std::string> env_patterns;
    std::vector<std::string> env_deny_patterns;
    std::vector<std::string> fs_read_roots; // normalized, no trailing '/'
    std::vector<FetchTarget> fetch_targets;
    bool storage_allowed = false;
    // Exact resource allow sets. Every App-requested namespace/stream must
    // be contained in the Host set; the bool flags are only the coarse
    // gate and can never widen a request beyond the sets. A Host that
    // allows storage with an empty set allows no namespace at all.
    std::vector<std::string> storage_namespaces;
    std::vector<std::string> stdio_streams;
    bool stdio_allowed = false;
    std::vector<std::string> engine_deny;
    // The single worker-count ceiling (capacity.workersTotal). Unlike the
    // other Host maximums, 0 is NOT unlimited: a bounded pool is required,
    // so 0 means no worker capacity at all and rejects every App.
    std::uint32_t max_workers = 1;
    std::uint32_t max_pool_workers = 0; // 0 = no per-app cap beyond max_workers
    bool has_max_min_ready = false;     // true when maximums.pool caps minReady
    std::uint32_t max_min_ready = 0;
    std::uint64_t max_requests_per_worker = 0; // 0 = unlimited
    // request.timeout is finite. Zero here means no Host override/ceiling;
    // an omitted App value uses the Host default, then the Runtime default.
    std::uint64_t default_request_timeout_ms = 0;
    std::uint64_t max_request_timeout_ms = 0;
    // request.tailTimeout (workerlet/app-v3): 0ms ("0s") is a valid explicit
    // value that disables tail extension, so presence is tracked explicitly.
    bool has_default_tail_timeout = false;
    std::uint64_t default_tail_timeout_ms = 0;
    bool has_max_tail_timeout = false;
    std::uint64_t max_tail_timeout_ms = 0;
    std::uint64_t max_worker_memory_bytes = 0;
    // Host-side admission-queue maximums (host.json maximums.pool.*, E-1
    // §10.3). 0 = not set: unlike the worker-count ceiling, queueing is
    // App-decided and the Host only caps it, so 0 is the natural
    // "no cap" sentinel.
    std::uint64_t max_queue_requests = 0;   // 0 = no depth cap
    std::uint64_t max_queue_timeout_ms = 0; // 0 = no deadline cap
    std::uint64_t max_js_heap_bytes = 0;
    std::uint64_t max_file_descriptors = 0;
    std::uint64_t default_worker_memory_bytes = 0;
    std::uint64_t default_js_heap_bytes = 0;
    std::uint64_t default_file_descriptors = 0;
    std::uint64_t default_requests_per_worker = 0;
    std::uint32_t default_workers = 0;
    bool has_default_min_ready = false;
    std::uint32_t default_min_ready = 0;
    std::uint32_t default_max_workers = 0;
    std::uint64_t default_idle_timeout_ms = 0;
    std::uint64_t max_idle_timeout_ms = 0;
    bool has_default_queue_requests = false;
    std::uint64_t default_queue_requests = 0;
    std::uint64_t default_queue_timeout_ms = 0;
    bool strict_sandbox = true; // isolation is host-decided only
    // Active-OS canonicalized isolation state (host.json isolation.required U
    // isolation.<current_os>.required, plus Linux-only isolation.linux.cgroupRoot).
    // Inactive OS sub-blocks never enter HostPolicy or host_policy_identity().
    std::uint32_t effective_isolation_required_mask = 0;
    std::string effective_isolation_cgroup_root;
    // Host-side compatibility defaults and allowed flags (workerlet/host-v3).
    std::string default_compatibility_date;
    std::vector<std::string> default_compatibility_flags;
    bool has_allowed_compatibility_flags = false;
    std::vector<std::string> allowed_compatibility_flags;
};

// M2 item 6 (design §7.4): the App's active health probe configuration.
// The supervisor re-reads it from the committed generation's workerlet.json
// on every re-anchor, so a redeployed healthCheck takes effect with the
// new generation.
struct HealthCheckConfig {
    bool configured = false;
    std::string path; // probe target, passed verbatim as the GET URL
    // Probe deadline (healthCheck.timeout; default 5s when unset). The
    // probe verdict is pending until the response completes or this
    // deadline elapses, whichever comes first.
    std::uint64_t timeout_ms = 5000;
};

struct AppRequest {
    std::vector<std::string> modules;
    struct EnvRequest {
        std::string name;
        bool from_secret = false; // valueFrom.secretKeyId
        std::string secret_key_id;
        std::string literal; // when !from_secret
    };
    std::vector<EnvRequest> env;
    std::vector<std::string> fs_read;      // requested allow paths
    std::vector<std::string> fs_read_deny; // requested deny paths (win over allow)
    std::vector<FetchTarget> fetch;
    bool storage = false;
    // Exact storage namespace allow list (permissions.storage.namespaces).
    std::vector<std::string> storage_namespaces;
    bool stdio = false;
    // Exact stdio stream allow list (permissions.stdio); each entry is one
    // of "stdin"/"stdout"/"stderr".
    std::vector<std::string> stdio_streams;
    // Explicit engine operations denied by workerlet/app-v3 ("eval" | "wasm").
    std::vector<std::string> engine_deny;
    std::uint64_t requests_per_worker = 0;
    std::uint64_t request_timeout_ms = 0; // request.timeout; 0 = omitted
    // Native Module Worker (workerlet/app-v4) fields: unconditional across the
    // Host JSON & policy pipeline.
    bool has_tail_timeout = false;
    std::uint64_t tail_timeout_ms = 0;
    std::string compatibility_date;
    bool has_compatibility_flags = false;
    std::vector<std::string> compatibility_flags;
    struct BindingEnvRequest {
        std::string binding_id;
        bool has_env_name = false;
        std::string env_name;
    };
    std::vector<BindingEnvRequest> bindings;
    // pool.queue* (E-1 §10.3): the bounded per-shard admission queue.
    // 0 = queueing disabled (inflight-full rejects with 429 directly).
    bool has_queue_requests = false;
    std::uint64_t queue_requests = 0;   // queue depth; 0 = disabled
    std::uint64_t queue_timeout_ms = 0; // 0 = no queue deadline
    // M2 item 6 (design §7.4): the App's active health probe. A
    // healthCheck object with a path arms the probe; configured=false
    // (no healthCheck, or no usable path) means the App keeps passive
    // signals only and nothing is probed — the read never fabricates a
    // probe for an unconfigured App.
    HealthCheckConfig health_check;
    // worker.* resource fields. memory_bytes is worker.memoryMax (the
    // process memory ceiling); the three sub-resources keep their own
    // slots so none of them impersonates another at the Runtime boundary.
    std::uint64_t memory_bytes = 0;     // worker.memoryMax
    std::uint64_t js_heap_bytes = 0;    // worker.jsHeap
    std::uint64_t file_descriptors = 0; // worker.fileDescriptors, 0 = unset
    bool has_workers = false;
    bool has_min_ready = false;
    bool has_max_workers = false;
    bool has_idle_timeout = false;
    std::uint32_t workers = 0;
    std::uint32_t min_ready = 0;
    std::uint32_t max_workers = 0;
    std::uint64_t idle_timeout_ms = 0;
};

struct EffectiveEnvEntry {
    std::string name;
    bool from_secret = false;
    std::string secret_key_id;   // opaque reference only
    std::string secret_revision; // opaque revision, never the value
    std::string literal;         // literal value when !from_secret
    std::uint32_t rule_id = 0;
};

struct EffectiveConfig {
    std::vector<std::string> modules;      // sorted intersection
    std::vector<EffectiveEnvEntry> env;    // in app request order
    std::vector<std::string> fs_read;      // normalized allow list
    std::vector<std::string> fs_read_deny; // normalized deny list (win over allow)
    // Parallel stable rule ids from the policy compiler. The Runtime
    // capability policy requires every rule id to be non-zero and unique
    // within the policy, so these travel with the effective config instead
    // of being re-derived (or hard-coded) at descriptor build time.
    std::vector<std::uint32_t> fs_rule_ids;
    std::vector<std::uint32_t> fs_deny_rule_ids;
    std::vector<FetchTarget> fetch;
    std::vector<std::uint32_t> fetch_rule_ids;
    bool storage = false;
    std::vector<std::string> storage_namespaces; // canonical order
    std::vector<std::uint32_t> storage_rule_ids; // parallel to namespaces
    bool stdio = false;
    std::vector<std::string> stdio_streams;    // canonical order
    std::vector<std::uint32_t> stdio_rule_ids; // parallel to streams
    std::vector<std::string> engine_deny;      // canonical order, including Host-only binding-wasm
    std::vector<std::uint32_t> engine_deny_rule_ids;
    std::uint64_t requests_per_worker = 0;
    std::uint64_t request_timeout_ms = 0; // -> Runtime request_timeout_ms
    std::uint64_t queue_requests = 0;     // pool.queueRequests
    std::uint64_t queue_timeout_ms = 0;   // pool.queueTimeout
    // Effective memory budget for worker admission and cgroup enforcement.
    std::uint64_t memory_bytes = 0;
    std::uint64_t js_heap_bytes = 0;    // -> Runtime js_heap_limit
    std::uint64_t file_descriptors = 0; // -> Runtime resource_limits
    std::uint32_t workers = 1;
    std::uint32_t min_ready = 1;
    std::uint64_t idle_timeout_ms = 0;
    HealthCheckConfig health_check;
    bool strict_sandbox = true;
    // Native Module Worker (workerlet/app-v4) compiled fields.
    std::uint32_t tail_timeout_ms = 0;
    std::uint32_t max_active_tails = 0;
    std::string compatibility_date;
    std::vector<std::string> compatibility_flags;
    bool nodejs_compat = false;
    bool service_worker_syntax = false;
    // Sorted by binding_id: full effective map (binding_id -> envName or binding_id).
    std::vector<std::pair<std::string, std::string>> bindings_env_names;
    // Sorted by binding_id: sparse wire list containing only bindings with explicit envName.
    std::vector<std::pair<std::string, std::string>> explicit_binding_env_names;

    // Canonical single-line effective.json (no secret values).
    std::string effective_json;
    // sha256 of the normalized App request (what the operator approved).
    std::string app_config_digest;
    // sha256 of the effective policy + resource section.
    std::string effective_digest;
    // Reverse lookup: rule id -> human-readable rule label.
    std::vector<std::pair<std::uint32_t, std::string>> rule_ids;
};

struct PolicyCompileResult {
    bool ok = false;
    // Static diagnostic; never contains secret values.
    std::string error;
    EffectiveConfig effective;
};

inline std::uint64_t effective_max_request_body_bytes(std::uint64_t memory_bytes) {
    constexpr std::uint64_t kMinBodyBytes = 16ULL * 1024ULL * 1024ULL;
    const std::uint64_t derived = memory_bytes / 4ULL;
    return derived > kMinBodyBytes ? derived : kMinBodyBytes;
}

inline std::size_t module_worker_hello_ext_body_size(
    const std::vector<std::pair<std::string, std::string>>& explicit_binding_env_names) {
    // Fixed body: ext_version(2) + reserved16(2) + tail_timeout_ms(4) +
    // max_active_tails(4) + binding_env_count(2) = 14 bytes.
    std::size_t bytes = 14U;
    for (const std::pair<std::string, std::string>& entry : explicit_binding_env_names) {
        bytes += 2U + entry.first.size() + 2U + entry.second.size();
    }
    return bytes;
}

PolicyCompileResult compile_policy(const HostPolicy& host, const AppRequest& app,
                                   const std::vector<EffectiveEnvEntry>& resolved_secrets);

// Runtime descriptor set for one worker spawn: the effective config turned
// into the workerlet_capability_policy / workerlet_egress_policy structs a
// workerlet_worker_config consumes. Every owning vector is fully populated
// before any pointer into it is taken, so the structs stay valid as long
// as the set lives; apply() wires them into a worker config at the last
// moment. Shared by the managed coordinator (spawn_loaded_worker) and
// LocalDevHost.
struct RuntimePolicy {
    std::vector<std::string> module_names;
    // Pointer table into module_names for the capability descriptor
    // (const char* const*). Owned here, not on the builder's stack: the
    // policy outlives the builder's caller on the local-workerlet.json path,
    // so no descriptor pointer may reference a caller-owned vector.
    std::vector<const char*> module_pointers;
    // Parallel owned storage for every rule resource (env names, fs paths,
    // storage namespaces, stdio streams), in the same order as rules_.
    std::vector<std::string> rule_resources;
    std::vector<workerlet_permission_rule> rules;
    std::vector<std::string> egress_targets;
    std::vector<workerlet_egress_rule> egress_rules;
    // Resolved env values (name -> literal value), in env-request order.
    std::vector<std::pair<std::string, std::string>> env_values;
    std::vector<workerlet_env_entry> env_entries;
    workerlet_capability_policy capability;
    workerlet_egress_policy egress;
    // False when the effective config grants no fetch targets; the worker
    // keeps its deny-all egress default (config.egress_policy stays null).
    bool has_egress = false;

    // Wires the owned policy structs into config. Must be called only after
    // build_runtime_policy succeeded (all vectors stable).
    void apply(workerlet_worker_config* config) const;
};

// Two-phase descriptor build. env_values holds the resolved literal values
// in app-request order (managed mode: secret resolution output; local mode:
// the literal entries only — valueFrom has no store there). Returns false
// with *error set when an effective entry is missing its compiler rule id.
bool build_runtime_policy(const EffectiveConfig& effective,
                          const std::vector<std::pair<std::string, std::string>>& env_values,
                          RuntimePolicy* out, std::string* error);

} // namespace workerlet::host

#endif
