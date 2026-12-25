#ifndef WORKERLET_RUNTIME_H
#define WORKERLET_RUNTIME_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WORKERLET_ABI_VERSION 8u
#define WORKERLET_CAPABILITY_POLICY_VERSION 2u
#define WORKERLET_MEMORY_METRICS_VERSION 1u
#define WORKERLET_BUILD_INFO_VERSION 2u

#define WORKERLET_RESOURCE_UNLIMITED UINT64_MAX
#define WORKERLET_RESOURCE_PIDS_UNLIMITED UINT32_MAX

/*
 * Host-only sandbox policy/status bits. They are never exposed to application
 * JavaScript. WORKERLET_EVENT_READY reports the features actually applied in
 * workerlet_event.flags.
 */
typedef enum workerlet_sandbox_feature {
    WORKERLET_SANDBOX_FEATURE_RLIMITS = 1u << 0,
    WORKERLET_SANDBOX_FEATURE_NO_NEW_PRIVS = 1u << 1,
    WORKERLET_SANDBOX_FEATURE_SECCOMP = 1u << 2,
    WORKERLET_SANDBOX_FEATURE_LANDLOCK = 1u << 3,
    WORKERLET_SANDBOX_FEATURE_USER_NAMESPACE = 1u << 4,
    WORKERLET_SANDBOX_FEATURE_MOUNT_NAMESPACE = 1u << 5,
    WORKERLET_SANDBOX_FEATURE_IPC_NAMESPACE = 1u << 6,
    WORKERLET_SANDBOX_FEATURE_UTS_NAMESPACE = 1u << 7,
    WORKERLET_SANDBOX_FEATURE_CGROUP_V2 = 1u << 8,
    WORKERLET_SANDBOX_FEATURE_NETWORK_NAMESPACE = 1u << 9,
    /* Cross-platform strict sandbox additions (ABI v8 additive): */
    WORKERLET_SANDBOX_FEATURE_SEATBELT = 1u << 10,
    WORKERLET_SANDBOX_FEATURE_JOB_OBJECT = 1u << 11,
    WORKERLET_SANDBOX_FEATURE_RESTRICTED_TOKEN = 1u << 12,
    WORKERLET_SANDBOX_FEATURE_MITIGATIONS = 1u << 13,
    WORKERLET_SANDBOX_FEATURE_STRICT_BASE = WORKERLET_SANDBOX_FEATURE_RLIMITS |
        WORKERLET_SANDBOX_FEATURE_NO_NEW_PRIVS | WORKERLET_SANDBOX_FEATURE_SECCOMP |
        WORKERLET_SANDBOX_FEATURE_LANDLOCK,
    WORKERLET_SANDBOX_FEATURE_DARWIN_STRICT_BASE = WORKERLET_SANDBOX_FEATURE_RLIMITS |
        WORKERLET_SANDBOX_FEATURE_NO_NEW_PRIVS | WORKERLET_SANDBOX_FEATURE_SEATBELT,
    WORKERLET_SANDBOX_FEATURE_WINDOWS_STRICT_BASE = WORKERLET_SANDBOX_FEATURE_JOB_OBJECT |
        WORKERLET_SANDBOX_FEATURE_RESTRICTED_TOKEN | WORKERLET_SANDBOX_FEATURE_MITIGATIONS,
#if defined(__APPLE__)
    WORKERLET_SANDBOX_FEATURE_PLATFORM_STRICT_BASE = WORKERLET_SANDBOX_FEATURE_DARWIN_STRICT_BASE,
#elif defined(_WIN32)
    WORKERLET_SANDBOX_FEATURE_PLATFORM_STRICT_BASE = WORKERLET_SANDBOX_FEATURE_WINDOWS_STRICT_BASE,
#else
    WORKERLET_SANDBOX_FEATURE_PLATFORM_STRICT_BASE = WORKERLET_SANDBOX_FEATURE_STRICT_BASE,
#endif
    WORKERLET_SANDBOX_FEATURE_ALL = WORKERLET_SANDBOX_FEATURE_STRICT_BASE |
        WORKERLET_SANDBOX_FEATURE_USER_NAMESPACE | WORKERLET_SANDBOX_FEATURE_MOUNT_NAMESPACE |
        WORKERLET_SANDBOX_FEATURE_IPC_NAMESPACE | WORKERLET_SANDBOX_FEATURE_UTS_NAMESPACE |
        WORKERLET_SANDBOX_FEATURE_CGROUP_V2 | WORKERLET_SANDBOX_FEATURE_NETWORK_NAMESPACE |
        WORKERLET_SANDBOX_FEATURE_SEATBELT | WORKERLET_SANDBOX_FEATURE_JOB_OBJECT |
        WORKERLET_SANDBOX_FEATURE_RESTRICTED_TOKEN | WORKERLET_SANDBOX_FEATURE_MITIGATIONS
} workerlet_sandbox_feature;

typedef struct workerlet_worker workerlet_worker;

typedef enum workerlet_result {
    WORKERLET_OK = 0,
    WORKERLET_WOULD_BLOCK = 1,
    WORKERLET_CLOSED = 2,
    WORKERLET_INVALID_ARGUMENT = 3,
    WORKERLET_PROTOCOL_ERROR = 4,
    WORKERLET_SYSTEM_ERROR = 5,
    WORKERLET_CHILD_ERROR = 6,
    /* WP-06 additions to ABI v8: no exception may cross an extern "C"
     * boundary. WORKERLET_OUT_OF_MEMORY is a std::bad_alloc caught by the
     * ABI guard; WORKERLET_INTERNAL_ERROR is any other C++ exception. */
    WORKERLET_OUT_OF_MEMORY = 7,
    WORKERLET_INTERNAL_ERROR = 8
} workerlet_result;

/*
 * Thread-local error detail for the last workerlet API call on this thread.
 * Points into a fixed-size buffer owned by the Runtime: never free it, and
 * treat it as valid only until the next workerlet API call on the same
 * thread. Returns NULL when the last call succeeded (or never ran), and
 * on OOM paths only static text is stored — the mechanism never allocates.
 */
const char* workerlet_last_error(void);

/*
 * Immutable identity of the Runtime/QuickJS bytecode toolchain plus the
 * provenance of the exact build being linked. String pointers returned by
 * workerlet_runtime_build_info() have process lifetime and must not be freed.
 * compatibility_id is "sha256:" followed by 64 lowercase hexadecimal
 * digits and covers the bytecode-compatibility record v2 below in the
 * documented order. build_id is "sha256:" plus 64 lowercase hexadecimal
 * digits and covers the build-provenance record v1 minus its buildId line.
 *
 * Initialize the complete version 2 descriptor with workerlet_build_info_init().
 */
typedef struct workerlet_build_info {
    uint32_t struct_size;
    uint32_t version;
    const char* runtime_version;
    uint32_t abi_version;
    uint32_t fetchrpc_version;
    const char* quickjs_commit;
    const char* txiki_overlay_key;
    const char* txiki_overlay_manifest;
    const char* bytecode_compile_flags;
    const char* target_architecture;
    const char* endianness;
    uint32_t pointer_width_bits;
    const char* bytecode_format_identity;
    const char* capability_manifest_sha256;
    const char* compatibility_id;
    /* Build-info v2 (WP-07, spec §11.3/§11.4): provenance of the exact
     * linked build. workerlet_commit is 40 lowercase hex on a git checkout,
     * "unknown" when the commit could not be resolved; workerlet_tree_clean
     * is 1 when git status --porcelain was empty at configure time;
     * provenance_dirty is 1 whenever release packaging must reject this
     * build (non-Release configure, unresolved commit, or dirty tree).
     * build_feature_flags is one canonical ASCII string:
     *   "lto=ON|OFF asan=... ubsan=... tsan=... mimalloc=... host=...
     *    worker=... sandbox_profile=..." */
    const char* build_id;
    const char* workerlet_commit;
    uint32_t workerlet_tree_clean;
    uint32_t provenance_dirty;
    const char* compiler_id;
    const char* compiler_version;
    const char* target_triple;
    const char* cmake_build_type;
    const char* build_feature_flags;
} workerlet_build_info;

/*
 * Host-only resource controls. enabled_fields distinguishes an omitted value
 * from an explicit zero (for example, memory.swap.max = 0).
 */
typedef enum workerlet_resource_limit_field {
    WORKERLET_RESOURCE_LIMIT_FILE_DESCRIPTORS = 1u << 0,
    WORKERLET_RESOURCE_LIMIT_CGROUP_CPU_MAX = 1u << 1,
    WORKERLET_RESOURCE_LIMIT_CGROUP_CPU_WEIGHT = 1u << 2,
    WORKERLET_RESOURCE_LIMIT_CGROUP_MEMORY_HIGH = 1u << 3,
    WORKERLET_RESOURCE_LIMIT_CGROUP_MEMORY_MAX = 1u << 4,
    WORKERLET_RESOURCE_LIMIT_CGROUP_MEMORY_SWAP_MAX = 1u << 5,
    WORKERLET_RESOURCE_LIMIT_CGROUP_PIDS_MAX = 1u << 6,
    WORKERLET_RESOURCE_LIMIT_ALL = WORKERLET_RESOURCE_LIMIT_FILE_DESCRIPTORS |
        WORKERLET_RESOURCE_LIMIT_CGROUP_CPU_MAX | WORKERLET_RESOURCE_LIMIT_CGROUP_CPU_WEIGHT |
        WORKERLET_RESOURCE_LIMIT_CGROUP_MEMORY_HIGH | WORKERLET_RESOURCE_LIMIT_CGROUP_MEMORY_MAX |
        WORKERLET_RESOURCE_LIMIT_CGROUP_MEMORY_SWAP_MAX | WORKERLET_RESOURCE_LIMIT_CGROUP_PIDS_MAX
} workerlet_resource_limit_field;

typedef struct workerlet_resource_limits {
    uint32_t struct_size;
    uint32_t enabled_fields;
    uint32_t file_descriptors;
    /* Linux cgroup v2 cpu.weight: 1..10000. */
    uint32_t cgroup_cpu_weight;
    /*
     * Linux cgroup v2 cpu.max, in microseconds. quota may be
     * WORKERLET_RESOURCE_UNLIMITED; period must be 1000..1000000.
     */
    uint64_t cgroup_cpu_quota_us;
    uint64_t cgroup_cpu_period_us;
    /*
     * Linux cgroup v2 byte limits. WORKERLET_RESOURCE_UNLIMITED writes "max".
     * An explicit zero is valid when the corresponding bit is enabled.
     */
    uint64_t cgroup_memory_high_bytes;
    uint64_t cgroup_memory_max_bytes;
    uint64_t cgroup_memory_swap_max_bytes;
    /* WORKERLET_RESOURCE_PIDS_UNLIMITED writes "max". */
    uint32_t cgroup_pids_max;
    uint32_t reserved;
} workerlet_resource_limits;

/*
 * Host-only direct-egress policy. A NULL policy is deny-all. The descriptor
 * and every rule are copied synchronously by workerlet_worker_spawn_ex().
 *
 * Targets are exact ASCII hostnames, "*.example.com" DNS-label wildcards,
 * numeric IP addresses, or canonical IPv4/IPv6 CIDRs. A 0/0 port pair means
 * any port. Explicit deny rules always win. Resolved loopback, link-local,
 * private, unique-local, multicast, unspecified, and other protected
 * addresses require an explicit matching CIDR allow even when the policy's
 * default action is allow.
 */
typedef enum workerlet_egress_action {
    WORKERLET_EGRESS_DENY = 0,
    WORKERLET_EGRESS_ALLOW = 1
} workerlet_egress_action;

typedef struct workerlet_egress_rule {
    uint32_t struct_size;
    workerlet_egress_action action;
    const char* target;
    uint16_t port_start;
    uint16_t port_end;
    /* Stable host-provided audit identifier. Zero assigns index + 1. */
    uint32_t rule_id;
    uint32_t reserved;
} workerlet_egress_rule;

typedef struct workerlet_egress_policy {
    uint32_t struct_size;
    workerlet_egress_action default_action;
    const workerlet_egress_rule* rules;
    uint32_t rule_count;
    uint32_t reserved;
} workerlet_egress_policy;

/*
 * Host-only capability policy. This is an immutable worker-startup snapshot:
 * workerlet_worker_spawn_ex() validates and synchronously copies every descriptor,
 * module name, rule, identity, and nested network policy.
 *
 * Build availability, module visibility, and operation permission are
 * independent gates. A policy can name a known optional module that was not
 * compiled; importing it then reports unavailable rather than granting it.
 */
typedef enum workerlet_permission_name {
    WORKERLET_PERMISSION_NONE = 0,
    WORKERLET_PERMISSION_READ = 1,
    WORKERLET_PERMISSION_WRITE = 2,
    WORKERLET_PERMISSION_NET = 3,
    WORKERLET_PERMISSION_ENV = 4,
    WORKERLET_PERMISSION_SYS = 5,
    WORKERLET_PERMISSION_FFI = 6,
    WORKERLET_PERMISSION_RAW_SOCKET = 7,
    WORKERLET_PERMISSION_STDIO = 8,
    WORKERLET_PERMISSION_STORAGE = 9,
    WORKERLET_PERMISSION_ENGINE = 10
} workerlet_permission_name;

typedef enum workerlet_permission_action {
    WORKERLET_PERMISSION_DENY = 0,
    WORKERLET_PERMISSION_ALLOW = 1
} workerlet_permission_action;

typedef enum workerlet_permission_state {
    WORKERLET_PERMISSION_STATE_DENIED = 0,
    WORKERLET_PERMISSION_STATE_GRANTED = 1,
    WORKERLET_PERMISSION_STATE_PARTIAL = 2,
    WORKERLET_PERMISSION_STATE_UNAVAILABLE = 3
} workerlet_permission_state;

typedef struct workerlet_permission_rule {
    uint32_t struct_size;
    workerlet_permission_action action;
    workerlet_permission_name permission;
    /*
     * NULL means the entire boolean capability. Path permissions use an
     * absolute lexical scope, env supports exact names and one trailing '*',
     * and sys/stdio/storage/engine use fixed resource names.
     * WORKERLET_PERMISSION_NET must use workerlet_capability_policy.net_policy.
     */
    const char* resource;
    /* Nonzero and unique within the capability policy. */
    uint32_t rule_id;
    uint32_t reserved;
} workerlet_permission_rule;

/*
 * Explicit host-provided environment snapshot entry. Values are never read
 * from the worker process environment. The descriptor and both strings are
 * copied synchronously by workerlet_worker_spawn_ex().
 */
typedef struct workerlet_env_entry {
    uint32_t struct_size;
    const char* name;
    const char* value;
    uint32_t reserved;
} workerlet_env_entry;

typedef struct workerlet_capability_policy {
    uint32_t struct_size;
    uint32_t version;
    const char* application_identity;
    const char* const* allowed_modules;
    uint32_t allowed_module_count;
    const workerlet_permission_rule* rules;
    uint32_t rule_count;
    /*
     * The operation-level policy for standard fetch and future client
     * transports. If both this and workerlet_worker_config.egress_policy are
     * provided, both must allow the operation.
     */
    const workerlet_egress_policy* net_policy;
    uint32_t reserved;
    /*
     * Version 2. Each entry requires an effective WORKERLET_PERMISSION_ENV
     * allow rule. Module Workers receive a frozen env object. Node.js
     * compatibility exposes a request-local process.env. Without either
     * capability, nonempty entries require workerlet:env in allowed_modules.
     * Importing workerlet:env always requires that module grant.
     */
    const workerlet_env_entry* env_entries;
    uint32_t env_entry_count;
    uint32_t env_reserved;
} workerlet_capability_policy;

typedef struct workerlet_worker_config {
    uint32_t struct_size;
    uint32_t abi_version;
    const char* worker_path;
    uint64_t js_heap_limit;
    uint64_t process_memory_limit;
    uint64_t request_timeout_ms;
    uint32_t js_stack_size;
    uint32_t max_inflight_requests;
    uint32_t max_header_bytes;
    uint32_t max_queued_bytes;
    uint32_t initial_stream_window;
    /*
     * Strict mode requires the platform-specific base feature set reported in
     * workerlet_event.flags. Linux uses STRICT_BASE, macOS uses DARWIN_STRICT_BASE,
     * and Windows uses WINDOWS_STRICT_BASE. Unsupported platforms fail closed.
     */
    uint8_t strict_sandbox;
    uint8_t reserved[7];
    const char* tls_ca_bundle_path;
    uint64_t max_fetch_request_body_bytes;
    uint64_t max_fetch_response_body_bytes;
    /*
     * Additional fail-closed Linux requirements. This field must be zero when
     * strict_sandbox is zero. Namespaces are installed inside the worker.
     */
    uint32_t sandbox_required_features;
    uint32_t sandbox_reserved;
    /*
     * Absolute path to a delegated cgroup v2 directory. The host library
     * applies enabled controller limits, verifies them, and attaches the
     * child before HELLO. Non-NULL implies WORKERLET_SANDBOX_FEATURE_CGROUP_V2.
     */
    const char* sandbox_cgroup_path;
    /*
     * Optional typed resource controls. The descriptor is read synchronously
     * by workerlet_worker_spawn_ex() and is never exposed to JavaScript.
     */
    const workerlet_resource_limits* resource_limits;
    /*
     * Immutable direct-fetch network policy. NULL denies every outbound
     * Fetch. The native HTTP client remains internal to the worker.
     */
    const workerlet_egress_policy* egress_policy;
    /*
     * Optional immutable module/capability policy. NULL denies module access and leaves direct fetch governed only by
     * egress_policy. When non-NULL, its net policy is an additional gate.
     */
    const workerlet_capability_policy* capability_policy;
    /*
     * Linux network namespace descriptor prepared by the host. The namespace
     * must already contain the intended routing and firewall policy. -1
     * disables it. A nonnegative descriptor requires strict_sandbox and adds
     * WORKERLET_SANDBOX_FEATURE_NETWORK_NAMESPACE to the required feature set.
     */
    int32_t sandbox_network_namespace_fd;
    uint32_t egress_reserved;
} workerlet_worker_config;

/*
 * FetchRPC v4 capability bits (docs/reference/fetchrpc-v4.md §1.2). Effective
 * capabilities are the conjunction with the worker's READY reply.
 * Requested through workerlet_protocol_options (spawn_ex); the published
 * workerlet_worker_config layout is frozen at the ABI v8 shape.
 */
#define WORKERLET_PROTOCOL_CAP_DUPLEX_CHANNEL (1u << 0)
#define WORKERLET_PROTOCOL_CAP_UPGRADE (1u << 1)
#define WORKERLET_PROTOCOL_CAP_HALF_CLOSE (1u << 2)
#define WORKERLET_PROTOCOL_CAP_CHANNEL_LAYOUT_A2 (1u << 3)
#define WORKERLET_PROTOCOL_CAP_CHANNEL_CONFIRM (1u << 4)
/* Atomic final WebSocket Close; requires CHANNEL_CONFIRM. */
#define WORKERLET_PROTOCOL_CAP_CHANNEL_CLOSE_FINAL (1u << 5)
/* Optional outbound Upgrade fetch metadata; requires UPGRADE, CHANNEL_CONFIRM
 * and CHANNEL_CLOSE_FINAL. A peer must announce actual metadata/body support. */
#define WORKERLET_PROTOCOL_CAP_FETCH_UPGRADE (1u << 6)
/* Retained incoming I/O ownership after transport EOF. Requires UPGRADE
 * and CHANNEL_CONFIRM. Produces CONNECTION_LIFETIME events only when
 * explicitly negotiated; existing descriptors and event layout are unchanged. */
#define WORKERLET_PROTOCOL_CAP_CONNECTION_LIFETIME (1u << 7)
/* Native Module Worker runtime (workerlet/app-v3): three-argument fetch(request, env, ctx),
 * ctx.waitUntil() tail lifecycle (kTailLifecycle = 32), and compact kHello extension.
 * Requires descriptor_version >= WORKERLET_PROTOCOL_DESCRIPTOR_VERSION_2 (2u or 3u). */
#define WORKERLET_PROTOCOL_CAP_MODULE_WORKER (1u << 9)
/* Node.js compatibility layer (v0.7.0, workerlet/app-v3 compatibility.flags: "nodejs_compat"):
 * User-runtime-only Buffer, process, setImmediate, global, and supported node:* / bare
 * built-in modules. Requires descriptor_version >= WORKERLET_PROTOCOL_DESCRIPTOR_VERSION_2. */
#define WORKERLET_PROTOCOL_CAP_NODEJS_COMPAT (1u << 11)
/* Explicit legacy Service Worker syntax (v0.7.0, "service_worker_syntax"):
 * addEventListener("fetch", ...), strict FetchEvent state machine, and non-enumerable
 * read-only global Binding facades. Requires WORKERLET_PROTOCOL_CAP_MODULE_WORKER (1u << 9)
 * (for FetchEvent.waitUntil tail lifecycle) and descriptor_version >= WORKERLET_PROTOCOL_DESCRIPTOR_VERSION_2. */
#define WORKERLET_PROTOCOL_CAP_SERVICE_WORKER (1u << 12)

#define WORKERLET_MODULE_WORKER_OPTIONS_VERSION 1u

typedef struct workerlet_binding_env_entry {
    const char* binding_id;
    const char* env_name;
} workerlet_binding_env_entry;

typedef struct workerlet_module_worker_options {
    uint32_t struct_size;
    uint32_t version;
    uint32_t tail_timeout_ms;
    uint32_t max_active_tails;
    const workerlet_binding_env_entry* binding_env_entries;
    uint32_t binding_env_count;
    uint32_t reserved;
} workerlet_module_worker_options;

/*
 * Protocol options descriptor for workerlet_worker_spawn_ex. This is a
 * new, separately versioned descriptor: it never extends the frozen
 * workerlet_worker_config layout. Two-way size negotiation: the caller
 * states its buffer size to ..._init and again at spawn; the library
 * reads only fields the caller's size covers, and unknown descriptor
 * versions are rejected instead of guessed.
 */
typedef struct workerlet_protocol_options {
    uint32_t struct_size;
    /* Descriptor layout version, independent of WORKERLET_ABI_VERSION. */
    uint32_t descriptor_version;
    /* Wire version: 4. */
    uint16_t wire_version;
    /*
     * Non-wire spawn-time options (WORKERLET_SPAWN_FLAG_*); unknown bits are
     * rejected with WORKERLET_INVALID_ARGUMENT. Never serialized onto FetchRPC v4.
     */
    uint16_t spawn_flags;
    /* WORKERLET_PROTOCOL_CAP_* bitset; unknown bits are rejected. */
    uint32_t capabilities;
    /*
     * Optional channel limits (zero selects the deployment default).
     * Enforced from v4 connections that announce the A2 layout; ignored
     * (must be zero-validated only for sanity) on pure v4 carriage.
     */
    uint32_t max_channels;
    uint32_t reserved32;
    uint64_t max_message_bytes;
    uint64_t reassembly_budget_bytes;
    uint64_t send_budget_bytes;
    uint32_t close_timeout_ms;
    uint32_t dial_timeout_ms;
    uint32_t idle_timeout_ms;
    uint32_t per_channel_queue_bytes;
    /*
     * Descriptor version 2+ (copied synchronously by spawn_ex; ignored
     * under descriptor_version == 1). Valid only when WORKERLET_PROTOCOL_CAP_MODULE_WORKER
     * is requested.
     */
    const workerlet_module_worker_options* module_worker;
    /*
     * Descriptor version 3+ (Linux, macOS, Windows): optional read-only OS
     * descriptor (POSIX O_RDONLY fd for an immutable file / sealed memfd, or
     * Windows FILE_MAP_READ section HANDLE) backing zero-copy
     * Function.prototype.toString() source slices for bytecode loaded via
     * workerlet_worker_load_trusted_bytecode_named(). -1 disables it (with
     * borrowed_source_size == 0). Ignored under descriptor_version < 3.
     */
    int64_t borrowed_source_handle;
    uint64_t borrowed_source_size;
} workerlet_protocol_options;

/* Descriptor layout versions. */
#define WORKERLET_PROTOCOL_DESCRIPTOR_VERSION 1u
#define WORKERLET_PROTOCOL_DESCRIPTOR_VERSION_2 2u
#define WORKERLET_PROTOCOL_DESCRIPTOR_VERSION_3 3u

/*
 * Negotiated protocol state of a spawned worker, via
 * workerlet_worker_get_protocol_info. Same two-way size rules.
 */
typedef struct workerlet_protocol_info {
    uint32_t struct_size;
    uint32_t descriptor_version;
    uint16_t wire_version;
    uint16_t reserved16;
    uint32_t host_capabilities;
    uint32_t worker_capabilities;
    uint32_t effective_capabilities;
} workerlet_protocol_info;

typedef struct workerlet_bytes {
    const uint8_t* data;
    size_t size;
} workerlet_bytes;

typedef struct workerlet_header {
    workerlet_bytes name;
    workerlet_bytes value;
} workerlet_header;

typedef enum workerlet_audit_stage {
    WORKERLET_AUDIT_STAGE_BUILD = 1,
    WORKERLET_AUDIT_STAGE_MODULE = 2,
    WORKERLET_AUDIT_STAGE_OPERATION = 3,
    WORKERLET_AUDIT_STAGE_QUERY = 4
} workerlet_audit_stage;

typedef enum workerlet_audit_decision {
    WORKERLET_AUDIT_DENY = 0,
    WORKERLET_AUDIT_ALLOW = 1,
    WORKERLET_AUDIT_UNAVAILABLE = 2,
    WORKERLET_AUDIT_PARTIAL = 3
} workerlet_audit_decision;

typedef struct workerlet_audit_record {
    uint32_t struct_size;
    uint32_t version;
    workerlet_audit_stage stage;
    workerlet_audit_decision decision;
    uint64_t worker_id;
    uint64_t request_id;
    uint32_t rule_id;
    uint32_t policy_version;
    workerlet_bytes application_identity;
    workerlet_bytes module;
    workerlet_bytes capability;
    workerlet_bytes resource_kind;
    workerlet_bytes resource;
    workerlet_bytes manifest_hash;
} workerlet_audit_record;

/*
 * Host-only snapshot returned on explicit request. Computing it walks the
 * QuickJS heap, so it is intended for diagnostics and regression gates, not
 * per-request telemetry. It is never exposed to application JavaScript.
 */
typedef struct workerlet_memory_metrics {
    uint32_t struct_size;
    uint32_t version;
    uint64_t malloc_size;
    uint64_t malloc_limit;
    uint64_t memory_used_size;
    uint64_t atom_count;
    uint64_t atom_size;
    uint64_t string_count;
    uint64_t string_size;
    uint64_t object_count;
    uint64_t object_size;
    uint64_t property_count;
    uint64_t property_size;
    uint64_t shape_count;
    uint64_t shape_size;
    uint64_t js_function_count;
    uint64_t js_function_size;
    uint64_t js_function_code_size;
    uint64_t binary_object_count;
    uint64_t binary_object_size;
} workerlet_memory_metrics;

typedef enum workerlet_event_type {
    WORKERLET_EVENT_NONE = 0,
    WORKERLET_EVENT_READY = 1,
    WORKERLET_EVENT_REQUEST_CREDIT = 2,
    WORKERLET_EVENT_RESPONSE_HEAD = 3,
    WORKERLET_EVENT_RESPONSE_BODY = 4,
    WORKERLET_EVENT_RESPONSE_END = 5,
    WORKERLET_EVENT_LOG = 6,
    WORKERLET_EVENT_ERROR = 7,
    /* IPC peer closed. Unused fields, including status, are zero; this
     * event does not carry the operating system process exit status. */
    WORKERLET_EVENT_EXIT = 8,
    WORKERLET_EVENT_REQUEST_TIMEOUT = 9,
    WORKERLET_EVENT_AUDIT = 10,
    WORKERLET_EVENT_MEMORY_METRICS = 11,
    /*
     * FetchRPC v4 A2 channel events (T07). Delivered only on workers
     * spawned with workerlet_worker_spawn_ex at wire version 4 and the
     * A2/DUPLEX capabilities.
     * event.payload carries the raw A2 frame payload; decode it with
     * workerlet_channel_event_decode. workerlet_event itself is NOT extended.
     */
    WORKERLET_EVENT_CHANNEL_DIAL = 12,       /* worker requests an outbound dial */
    WORKERLET_EVENT_CHANNEL_DATA = 13,       /* worker->host message fragment */
    WORKERLET_EVENT_CHANNEL_CREDIT = 14,     /* worker granted host credit */
    WORKERLET_EVENT_CHANNEL_HALF_CLOSE = 15, /* worker closed its send side */
    WORKERLET_EVENT_CHANNEL_CLOSE = 16,      /* worker closed the channel */
    WORKERLET_EVENT_CHANNEL_CANCEL = 17,     /* worker cancelled the channel */
    WORKERLET_EVENT_CHANNEL_ACK = 18,        /* result committed or terminal confirmed */
    /* credit is the validated total number of retained local incoming I/O
     * owners. payload is the 8-byte v4 lifetime record. Network reservations
     * are accounted separately; request_id and flags are zero. */
    WORKERLET_EVENT_CONNECTION_LIFETIME = 19,
    /* Native Module Worker tail lifecycle (v0.5.0, kTailLifecycle = 32).
     * request_id is the root request_id (> 0), status is WORKERLET_TAIL_EVENT_*,
     * flags is 0, credit is active_tails_total, payload is the 16-byte raw
     * little-endian record decoded by workerlet_tail_lifecycle_decode(). */
    WORKERLET_EVENT_TAIL_LIFECYCLE = 20
} workerlet_event_type;

/*
 * WORKERLET_EVENT_RESPONSE_HEAD flag: `credit` carries the exact byte length
 * of a small complete non-streamed response body. The body/end events still
 * obey ordinary response credit; this is a representation hint, not a bypass
 * of flow control. Larger bodies use the pipelined representation and leave
 * the flag clear.
 */
#define WORKERLET_RESPONSE_HEAD_FLAG_FIXED_BODY 1u
/* A 101 Upgrade is an implicit HTTP terminal. credit carries the assigned
 * channel id; payload remains the original borrowed header block. No
 * RESPONSE_END follows. The channel lives independently of request_id. */
#define WORKERLET_RESPONSE_HEAD_FLAG_UPGRADE 32u

typedef struct workerlet_event {
    uint32_t struct_size;
    workerlet_event_type type;
    uint64_t request_id;
    /*
     * WORKERLET_EVENT_READY uses workerlet_sandbox_feature bits and carries the
     * worker compatibility ID as non-NUL-terminated ASCII in payload.
     */
    uint32_t flags;
    uint32_t status;
    uint32_t credit;
    workerlet_bytes payload;
} workerlet_event;

/* ------------------------------------------------------------------ */
/* FetchRPC v4 A2 channel ABI (frozen 2026-10-12, GLM plan T07).       */
/* All channel entry points: require workerlet_worker_spawn_ex with wire  */
/* version 4 and the negotiated WORKERLET_PROTOCOL_CAP_DUPLEX_CHANNEL |   */
/* ..._CHANNEL_LAYOUT_A2 bits; return WORKERLET_PROTOCOL_ERROR when the   */
/* connection did not negotiate them, and WORKERLET_WOULD_BLOCK only      */
/* where documented. Inputs are copied synchronously: no entry point   */
/* borrows caller memory past its return.                              */

/* workerlet_worker_channel_send flags (frame flags on the wire). */
#define WORKERLET_CHANNEL_FLAG_START 1u
#define WORKERLET_CHANNEL_FLAG_END 2u
#define WORKERLET_CHANNEL_FLAG_TEXT 4u

/* workerlet_worker_channel_cancel reasons (contract 3.2 cancel table). */
#define WORKERLET_CANCEL_REASON_LOCAL 0u
#define WORKERLET_CANCEL_REASON_DISCONNECT 1u
#define WORKERLET_CANCEL_REASON_TIMEOUT 2u
#define WORKERLET_CANCEL_REASON_SHUTDOWN 3u
#define WORKERLET_CANCEL_REASON_RESOURCE_LIMITS 4u
#define WORKERLET_CANCEL_REASON_PROTOCOL_VIOLATION 5u

#define WORKERLET_CHANNEL_ACK_DIAL_RESULT 0u
#define WORKERLET_CHANNEL_ACK_CANCEL 1u
#define WORKERLET_CHANNEL_ACK_TRANSPORT_CLOSE 2u

/* First workerlet_channel_event layout version. */
#define WORKERLET_CHANNEL_EVENT_VERSION 1u

/*
 * Typed view over a WORKERLET_EVENT_CHANNEL_* event. `message`, `url`,
 * and `diagnostic` point INTO the workerlet_event payload: they are
 * borrowed and valid until the next workerlet_worker_next_event call on
 * the same worker. channel_id/dial_id/credit/close_kind/code are
 * decoded copies. Initialize with workerlet_channel_event_init; decode
 * with workerlet_channel_event_decode. The caller passes its buffer size;
 * the decoder writes only that prefix and stamps the output version.
 */
typedef struct workerlet_channel_event {
    uint32_t struct_size;
    uint32_t version;
    /* One of WORKERLET_EVENT_CHANNEL_DIAL..ACK (mirrors the event). */
    uint32_t kind;
    uint32_t channel_id;
    uint64_t dial_id;
    /* workerlet_protocol owner kind (open/dial events; else 0). */
    uint32_t owner_kind;
    /* Close events: contract close kind + code (0 when absent). */
    uint32_t close_kind;
    uint16_t code;
    uint16_t reserved16;
    /* Credit events: the granted amount. */
    uint64_t credit;
    /* DATA events: borrowed fragment bytes (after the id prefix). */
    workerlet_bytes message;
    /* DIAL events: borrowed target URL. */
    workerlet_bytes url;
    /* CLOSE events: borrowed reason bytes. */
    workerlet_bytes diagnostic;
} workerlet_channel_event;

workerlet_result workerlet_channel_event_init_sized(workerlet_channel_event* event,
                                                    uint32_t caller_size);
/* The initializer's size is evaluated in the caller's translation unit. */
static inline void workerlet_channel_event_init(workerlet_channel_event* event) {
    (void)workerlet_channel_event_init_sized(event, (uint32_t)sizeof(*event));
}
workerlet_result workerlet_channel_event_decode(const workerlet_event* event,
                                                workerlet_channel_event* out, uint32_t caller_size);
/* CANCEL reason is a scalar getter; the v1 typed view keeps its layout. */
workerlet_result workerlet_channel_cancel_reason(const workerlet_event* event,
                                                 uint32_t* out_reason);
workerlet_result workerlet_channel_ack_kind(const workerlet_event* event, uint32_t* out_kind);
/* CONFIRM capability: stop the channel's producer and drain/cancel its IO
 * before acknowledging CANCEL/transport close. Use channel_id=0 and a
 * nonzero dial_id for pending-dial cancellation; assigned identities use
 * a nonzero channel_id and dial_id=0. WOULD_BLOCK consumes no state; retry
 * with control priority. A dial ACCEPT remains provisional until the pump
 * delivers ACK_DIAL_RESULT, so no channel DATA may be sent before it.
 * The event and typed-view layouts remain unchanged. */
workerlet_result workerlet_worker_channel_confirm(workerlet_worker* worker, uint32_t channel_id,
                                                  uint64_t dial_id, uint32_t kind);

/*
 * Sends one DATA fragment (flags: WORKERLET_CHANNEL_FLAG_*). The message
 * must fit the negotiated per-message cap; fragments are credit-bound
 * per direction. The bytes are copied before returning.
 */
workerlet_result workerlet_worker_channel_send(workerlet_worker* worker, uint32_t channel_id,
                                               const uint8_t* data, size_t size, uint32_t flags);
/* Grants the worker `credit` additional send bytes on the channel. */
workerlet_result workerlet_worker_channel_grant(workerlet_worker* worker, uint32_t channel_id,
                                                uint64_t credit);
/* Half-closes the host's send side (requires the HALF_CLOSE bit). */
workerlet_result workerlet_worker_channel_half_close(workerlet_worker* worker, uint32_t channel_id);
/* Close handshake; code/reason follow the contract close matrix.
 * code == 0 with an empty reason encodes an empty Close body. */
workerlet_result workerlet_worker_channel_close(workerlet_worker* worker, uint32_t channel_id,
                                                uint16_t code, const char* reason);
/* Explicit close kind: 0 initiated, 1 observed network Close, 2 transport,
 * 3 final (send Close then stop transport, requires CHANNEL_CLOSE_FINAL).
 * Transport codes are synthetic diagnostics and must not go on the network. */
workerlet_result workerlet_worker_channel_close_ex(workerlet_worker* worker, uint32_t channel_id,
                                                   uint32_t kind, uint16_t code,
                                                   const char* reason);
/* Counted UTF-8 reason; preserves embedded NUL bytes permitted by RFC 6455.
 * Input is copied synchronously. The original C-string APIs remain valid. */
workerlet_result workerlet_worker_channel_close_bytes(workerlet_worker* worker, uint32_t channel_id,
                                                      uint32_t kind, uint16_t code,
                                                      const uint8_t* reason, size_t reason_size);
/* Terminal cancel (reason: WORKERLET_CANCEL_REASON_*). */
workerlet_result workerlet_worker_channel_cancel(workerlet_worker* worker, uint32_t channel_id,
                                                 uint32_t reason);
/*
 * Reserves an inbound Upgrade for the next begin_request (or
 * begin_bodyless_request) using request_id. That call sends its normal
 * head with the upgrade flag and A2 tail. A queue refusal preserves the
 * reservation for retry. The worker's 101 commits an independent channel;
 * a non-101 response releases it. Both begin variants mark an upgrade
 * bodyless and ended; callers must not write a request body or issue
 * end_request again for this handshake. Cancel channel_id to abort a reservation.
 * Host-assigned ids must be announced in increasing order on the IPC stream.
 */
workerlet_result workerlet_worker_upgrade_begin(workerlet_worker* worker, uint64_t request_id,
                                                uint32_t channel_id, uint64_t max_message_bytes);
/* Accepts a worker dial: assigns channel_id at the accepted cap. */
workerlet_result workerlet_worker_dial_accept(workerlet_worker* worker, uint64_t dial_id,
                                              uint32_t channel_id, uint64_t max_message_bytes,
                                              const char* selected_protocol);
/* Additive ABI-v8 descriptor for a negotiated FETCH_UPGRADE result.
 * Initialize every field (including struct_size and version) before use.
 * Names/values are counted HTTP ByteString octets, with duplicate headers
 * preserved in order. All input bytes are copied before the call returns.
 * A non-101 response uses the channel for Host-to-Worker binary body chunks;
 * end its body with CLOSE_FINAL without a WebSocket code or reason. */
#define WORKERLET_FETCH_UPGRADE_RESPONSE_VERSION 1u
typedef struct workerlet_fetch_upgrade_response {
    uint32_t struct_size;
    uint32_t version;
    uint32_t status;
    uint32_t redirected; /* 0 or 1 */
    workerlet_bytes status_text;
    workerlet_bytes url;
    const workerlet_header* headers;
    size_t header_count;
} workerlet_fetch_upgrade_response;

/* Requires the negotiated FETCH_UPGRADE capability and matching fetch OPEN.
 * Ordinary dial_accept remains the constructor-WebSocket operation.
 * Queue refusal preserves the pending dial and assigned id for retry. */
workerlet_result
workerlet_worker_dial_accept_http(workerlet_worker* worker, uint64_t dial_id, uint32_t channel_id,
                                  uint64_t max_message_bytes,
                                  const workerlet_fetch_upgrade_response* response);
/* Rejects a worker dial (contract REJECT reason codes 0..9). */
workerlet_result workerlet_worker_dial_reject(workerlet_worker* worker, uint64_t dial_id,
                                              uint32_t reason_code, const char* diagnostic);

void workerlet_resource_limits_init(workerlet_resource_limits* limits);
void workerlet_egress_rule_init(workerlet_egress_rule* rule);
void workerlet_egress_policy_init(workerlet_egress_policy* policy);
void workerlet_permission_rule_init(workerlet_permission_rule* rule);
void workerlet_env_entry_init(workerlet_env_entry* entry);
void workerlet_capability_policy_init(workerlet_capability_policy* policy);
void workerlet_audit_record_init(workerlet_audit_record* record);
void workerlet_memory_metrics_init(workerlet_memory_metrics* metrics);
/* Initialize the build identity descriptor before querying the runtime. */
static inline void workerlet_build_info_init(workerlet_build_info* info) {
    if (info == NULL) {
        return;
    }
    info->struct_size = (uint32_t)sizeof(*info);
    info->version = WORKERLET_BUILD_INFO_VERSION;
}
/* The header supplies its layout and ABI before the library writes any defaults. */
workerlet_result workerlet_worker_config_init_sized(workerlet_worker_config* config, uint32_t size,
                                                    uint32_t abi_version);
static inline workerlet_result workerlet_worker_config_init(workerlet_worker_config* config) {
    return workerlet_worker_config_init_sized(config, (uint32_t)sizeof(*config),
                                              WORKERLET_ABI_VERSION);
}
const char* workerlet_result_string(workerlet_result result);

/*
 * Returns build identity and provenance for a full, initialized descriptor.
 * An unsupported version or size returns WORKERLET_INVALID_ARGUMENT.
 *
 * The compatibility ID is computed from this exact canonical UTF-8 record
 * (compatibility record v2, spec §11.2), including the final newline:
 *
 * schema=workerlet-bytecode-compatibility-v2
 * quickjsCommit=<quickjs_commit>
 * txikiOverlayManifest=<txiki_overlay_manifest>
 * bytecodeCompileFlags=<bytecode_compile_flags>
 * targetArchitecture=<target_architecture>
 * endianness=<endianness>
 * pointerWidthBits=<pointer_width_bits decimal>
 * bytecodeFormatIdentity=<bytecode_format_identity>
 *
 * Hash the record with SHA-256 and prefix its lowercase hexadecimal digest
 * with "sha256:". No locale-dependent formatting or JSON canonicalization is
 * involved.
 *
 * The build ID (build_id) is computed from the provenance record v1
 * (spec §11.3) minus its final buildId line, in this order:
 *
 * schema=workerlet-build-provenance-v1
 * workerletCommit=<workerlet_commit>
 * workerletTreeClean=<true|false>
 * runtimeVersion=<runtime_version>
 * abiVersion=<abi_version decimal>
 * fetchRpcVersion=<fetchrpc_version decimal>
 * compatibilityId=<compatibility_id>
 * capabilityManifestSha256=<capability_manifest_sha256>
 * compilerId=<compiler_id>
 * compilerVersion=<compiler_version>
 * targetTriple=<target_triple>
 * cmakeBuildType=<cmake_build_type>
 * featureFlags=<build_feature_flags>
 * dependencyOverlayKey=<txiki_overlay_key>
 */
workerlet_result workerlet_runtime_build_info(workerlet_build_info* out_info);

/*
 * FetchRPC v4 spawn. NULL options select HTTP carriage with zero channel capabilities.
 * With options the wire version,
 * requested capabilities, and (for the A2 layout) channel limits are
 * negotiated: every option field is validated BEFORE any process,
 * socketpair, cgroup, or handle is created, so a rejected spawn leaves
 * no resources behind and sets *out_worker to NULL.
 *
 * The options descriptor is copied synchronously; callers may free it
 * immediately. Two-way size negotiation: workerlet_protocol_options_init
 * records the caller's buffer size, and this entry point reads only the
 * fields that size covers. Unknown descriptor versions, nonzero
 * reserved fields, unknown capability bits, and unsatisfiable
 * dependency combinations are WORKERLET_INVALID_ARGUMENT.
 */
workerlet_result workerlet_worker_spawn_ex(const workerlet_worker_config* config,
                                           const workerlet_protocol_options* options,
                                           workerlet_worker** out_worker);

/*
 * Initializes a protocol options descriptor in the caller's buffer.
 * caller_size is the size of the caller's allocation; the function
 * writes at most min(caller_size, library-known size) bytes and
 * records caller_size in struct_size. A caller_size smaller than the
 * fixed prefix (through capabilities) is WORKERLET_INVALID_ARGUMENT and
 * writes nothing. Defaults: descriptor version 1, wire version 4, no
 * capabilities, zero limits (deployment defaults).
 */
workerlet_result workerlet_protocol_options_init(workerlet_protocol_options* options,
                                                 uint32_t caller_size);

/*
 * Negotiated protocol state after the worker's READY. Fills the
 * caller's workerlet_protocol_info buffer (same two-way size rules;
 * caller_size is the caller's allocation size). Returns
 * WORKERLET_WOULD_BLOCK until READY has been observed on this worker.
 */
workerlet_result workerlet_worker_get_protocol_info(const workerlet_worker* worker,
                                                    workerlet_protocol_info* out_info,
                                                    uint32_t caller_size);
/*
 * Abortive cleanup (spec §13.3): closes the IPC channel and terminates the
 * worker process immediately — in-flight requests are dropped without
 * warning and the worker gets no chance to flush application state. The
 * child is always reaped before destroy returns; it allocates nothing and
 * never throws. A host that wants a graceful stop must run the explicit
 * sequence workerlet_worker_shutdown → workerlet_worker_flush → poll
 * workerlet_worker_next_event until WORKERLET_EVENT_EXIT / WORKERLET_CLOSED →
 * workerlet_worker_destroy. Terminate-on-deadline is the only abortive escape
 * from a graceful stop: the Host's normal stop is graceful, and only a
 * shutdown deadline turns into workerlet_worker_terminate.
 */
void workerlet_worker_destroy(workerlet_worker* worker);
int workerlet_worker_fd(const workerlet_worker* worker);
int64_t workerlet_worker_pid(const workerlet_worker* worker);

/*
 * Host execution topology. The recommended count is bounded by the calling
 * process CPU affinity and, on Linux cgroup v2, cpu.max. Available CPU
 * indices reflect the calling process affinity. Affinity is host-only and
 * never observable by application JavaScript.
 *
 * Frozen conservative fallbacks (WP-06, spec §10.2): if querying the host
 * topology raises an internal error, workerlet_recommended_worker_count()
 * and workerlet_available_cpu_count() return 1 and workerlet_available_cpu_at()
 * returns WORKERLET_INTERNAL_ERROR; in all three cases workerlet_last_error()
 * is set on the calling thread.
 */
uint32_t workerlet_recommended_worker_count(void);
uint32_t workerlet_available_cpu_count(void);
workerlet_result workerlet_available_cpu_at(uint32_t index, uint32_t* out_cpu);
workerlet_result workerlet_worker_set_cpu_affinity(workerlet_worker* worker, uint32_t cpu);

workerlet_result workerlet_worker_load_bundle(workerlet_worker* worker, const uint8_t* bundle,
                                              size_t bundle_size);
workerlet_result workerlet_worker_load_bundle_named(workerlet_worker* worker, const uint8_t* bundle,
                                                    size_t bundle_size, const char* source_name);

/*
 * Binding v1 (docs/design/bindings-v1.md §6): additive, versioned
 * descriptor API. Every field is copied before the call returns; the
 * descriptor may only be loaded before workerlet_worker_load_bundle* — after
 * the bundle call the sequence is sealed and further loads fail with
 * WORKERLET_INVALID_ARGUMENT. Secret values never appear in logs, digests or
 * audit output.
 */
#define WORKERLET_BINDING_DESCRIPTOR_VERSION 1u

typedef struct workerlet_binding_secret {
    const char* key;
    workerlet_bytes value;
} workerlet_binding_secret;

typedef struct workerlet_binding_policy {
    // Manifest permission modules (the Binding Runtime's module grants;
    // the App never repeats them).
    const char* const* modules;
    uint32_t module_count;
    const char* const* net_rules;
    uint32_t net_rule_count;
    const char* const* fs_read;
    uint32_t fs_read_count;
    const char* const* fs_write;
    uint32_t fs_write_count;
    const char* const* env;
    uint32_t env_count;
    const char* const* stdio;
    uint32_t stdio_count;
} workerlet_binding_policy;

typedef struct workerlet_sandbox_requirements {
    const char* const* profiles;
    uint32_t profile_count;
} workerlet_sandbox_requirements;

typedef struct workerlet_binding_descriptor {
    uint32_t struct_size;
    uint32_t version;
    const char* binding_name;
    workerlet_bytes source;
    workerlet_bytes config_json;
    const workerlet_binding_secret* secrets;
    uint32_t secret_count;
    const workerlet_binding_policy* policy;
    const workerlet_sandbox_requirements* sandbox;
} workerlet_binding_descriptor;

workerlet_result workerlet_worker_load_binding(workerlet_worker* worker,
                                               const workerlet_binding_descriptor* binding);

/*
 * Loads QuickJS bytecode produced by the exact same trusted workerlet/QuickJS
 * build. QuickJS bytecode is not a portable or hardened input format:
 * corrupted, incompatible, or attacker-controlled bytes may cause memory
 * corruption. Hosts must never pass tenant-provided or otherwise untrusted
 * data to this function. source_name must exactly match the module name
 * embedded when the bytecode was compiled.
 */
workerlet_result workerlet_worker_load_trusted_bytecode_named(workerlet_worker* worker,
                                                              const uint8_t* bytecode,
                                                              size_t bytecode_size,
                                                              const char* source_name);
workerlet_result workerlet_worker_begin_request(workerlet_worker* worker, uint64_t request_id,
                                                const char* method, const char* url,
                                                const workerlet_header* headers,
                                                size_t header_count);
// Optimized begin for GET/HEAD requests: sets the END_REQUEST flag on the
// RequestHead frame so the worker skips the initial request-direction credit
// and marks request_ended immediately. Saves one frame per bodyless request.
workerlet_result workerlet_worker_begin_bodyless_request(workerlet_worker* worker,
                                                         uint64_t request_id, const char* method,
                                                         const char* url,
                                                         const workerlet_header* headers,
                                                         size_t header_count);
workerlet_result workerlet_worker_write_request(workerlet_worker* worker, uint64_t request_id,
                                                const uint8_t* data, size_t size);
workerlet_result workerlet_worker_end_request(workerlet_worker* worker, uint64_t request_id);
workerlet_result workerlet_worker_grant_response_credit(workerlet_worker* worker,
                                                        uint64_t request_id, uint32_t credit);
workerlet_result workerlet_worker_cancel(workerlet_worker* worker, uint64_t request_id);
/*
 * Queues one host-only heap snapshot request. If token reclamation is already
 * scheduled, sampling follows its next ordinary tick; this does not force extra
 * GC or await live work. The response is delivered as WORKERLET_EVENT_MEMORY_METRICS
 * and decoded with workerlet_memory_metrics_decode().
 */
workerlet_result workerlet_worker_request_memory_metrics(workerlet_worker* worker);
workerlet_result workerlet_worker_flush(workerlet_worker* worker);
workerlet_result workerlet_worker_next_event(workerlet_worker* worker, workerlet_event* event);
/*
 * Graceful stop (spec §13.3), used only as part of the explicit sequence
 * shutdown → flush → drain EXIT → destroy: queues the worker-side shutdown
 * frame; the worker flushes its state and exits, after which next_event
 * reports WORKERLET_EVENT_EXIT and the channel closes. A caller that abandons
 * the drain must still run workerlet_worker_destroy (abortive) to reap the
 * child.
 */
workerlet_result workerlet_worker_shutdown(workerlet_worker* worker);
/*
 * Abortive signal: SIGKILLs the worker process (TerminateProcess on Windows)
 * without a graceful frame. Use only when a shutdown deadline expired; the
 * worker must still be reaped with workerlet_worker_destroy afterwards.
 */
workerlet_result workerlet_worker_terminate(workerlet_worker* worker);

/*
 * Response header views point into event->payload and remain valid only until
 * the next workerlet_worker_next_event call for the same worker.
 */
workerlet_result workerlet_response_header_count(const workerlet_event* event, size_t* out_count);
workerlet_result workerlet_response_header_at(const workerlet_event* event, size_t index,
                                              workerlet_header* out_header);
workerlet_result workerlet_response_status_text(const workerlet_event* event,
                                                workerlet_bytes* out_status_text);

workerlet_result workerlet_audit_record_decode(const workerlet_event* event,
                                               workerlet_audit_record* out_record);
workerlet_result workerlet_memory_metrics_decode(const workerlet_event* event,
                                                 workerlet_memory_metrics* out_metrics);

#define WORKERLET_TAIL_LIFECYCLE_VERSION 1u
#define WORKERLET_TAIL_EVENT_ENTERED 1u
#define WORKERLET_TAIL_EVENT_COMPLETED 2u
#define WORKERLET_TAIL_EVENT_TIMED_OUT 3u
#define WORKERLET_TAIL_EVENT_CANCELLED 4u

typedef struct workerlet_tail_lifecycle {
    uint32_t struct_size;
    uint32_t version;
    uint32_t event_kind;
    uint32_t active_tails_total;
    uint32_t settled_count;
    uint32_t rejected_count;
} workerlet_tail_lifecycle;

workerlet_result workerlet_tail_lifecycle_decode(const workerlet_event* event,
                                                 workerlet_tail_lifecycle* out,
                                                 uint32_t caller_size);

/*
 * Non-wire spawn flags for workerlet_protocol_options.spawn_flags.
 * WORKERLET_SPAWN_FLAG_WIN32_USER_FS requests retaining CurrentUser SID under
 * Low Integrity (S-1-16-4096) on Windows so explicitly granted private
 * %USERPROFILE% read paths (e.g. Trusted Binding fs_read/fs_write) remain
 * readable while writes stay kernel-blocked outside Low-IL labeled dirs.
 */
#define WORKERLET_SPAWN_FLAG_WIN32_USER_FS (1u << 0)
#define WORKERLET_SPAWN_FLAGS_KNOWN_MASK WORKERLET_SPAWN_FLAG_WIN32_USER_FS

/*
 * Sandboxed pure-compute module bytecode compilation & cross-platform
 * immutable read-only shared source handles (ABI v8 additive).
 */
#define WORKERLET_COMPILE_OPTIONS_VERSION 1u

typedef struct workerlet_compile_options {
    uint32_t struct_size;
    uint32_t version;
    const char* worker_path;
    const char* source_name;
    uint32_t strict_sandbox;
    /* Wall-clock budget for compiler I/O and process exit. Zero selects
     * 10 seconds. A timeout returns WORKERLET_CHILD_ERROR with no bytecode. */
    uint32_t timeout_ms;
    uint32_t reserved;
} workerlet_compile_options;

typedef struct workerlet_compile_result {
    uint8_t* data;
    size_t size;
} workerlet_compile_result;

workerlet_result workerlet_compile_options_init(workerlet_compile_options* options,
                                                uint32_t caller_size);
workerlet_result workerlet_compile_module_bytecode(const workerlet_compile_options* options,
                                                   const uint8_t* source, size_t source_size,
                                                   workerlet_compile_result* out_result);
void workerlet_compile_result_free(workerlet_compile_result* result);

workerlet_result workerlet_immutable_source_create(const uint8_t* source, size_t source_size,
                                                   int64_t* out_handle);
void workerlet_immutable_source_close(int64_t handle);

#ifdef __cplusplus
}
#endif

#endif
