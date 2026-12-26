#ifndef WORKERLET_IPC_VALIDATION_H
#define WORKERLET_IPC_VALIDATION_H

#include "common/capability_policy.h"
#include "common/protocol.h"

#include <stddef.h>
#include <stdint.h>

#include <string>
#include <vector>

namespace workerlet {

constexpr size_t kMaxStartupBundleBytes = 16U * 1024U * 1024U;
constexpr size_t kMaxBindingDescriptorBytes = 1024U * 1024U;   // config + lists
constexpr size_t kMaxBindingSourceBytes = 16U * 1024U * 1024U; // index.js
constexpr size_t kMaxStartupBindingBytes =
    sizeof(uint32_t) + kMaxBindingDescriptorBytes + kMaxBindingSourceBytes;
constexpr size_t kMaxBindingConfigBytes = 256U * 1024U;
constexpr size_t kMaxBindingSecrets = 64;
constexpr size_t kMaxBindingSecretValueBytes = 256U * 1024U;
constexpr size_t kMaxBindingModules = 64;
constexpr size_t kMaxBindingRules = 1024;
constexpr size_t kMaxBindingEnvEntries = 256;
constexpr size_t kMaxBindingStdioEntries = 3;
constexpr size_t kMaxBindingPathBytes = 4096;

bool valid_binding_name(const std::string& value);
bool valid_binding_secret_key(const std::string& value);

struct WorkerStartupConfig {
    WorkerStartupConfig();

    uint32_t host_capabilities = 0;
    // A2 amendment (v4.1): parsed limits extension, present only when
    // the Hello announced CAP_CHANNEL_LAYOUT_A2.
    bool channel_limits_present = false;
    workerlet::protocol::ChannelLimits channel_limits;
    // Native Module Worker (v0.5.0): parsed extension, present only when
    // the Hello announced kCapModuleWorker.
    bool module_worker_present = false;
    workerlet::protocol::ModuleWorkerHelloExtension module_worker;
    // v0.7.0 compatibility flags (User Runtime only).
    bool nodejs_compat_enabled = false;
    bool service_worker_syntax_enabled = false;
    uint32_t js_stack_size;
    uint32_t max_inflight;
    uint32_t initial_window;
    uint32_t max_header_bytes;
    uint32_t max_queued_bytes;
    uint32_t file_descriptor_limit;
    uint64_t timeout_ms;
    bool strict_sandbox;
    uint32_t sandbox_required_features;
    uint32_t preinstalled_sandbox_features;
    uint64_t js_heap_limit;
    uint64_t process_memory_limit;
    uint64_t worker_memory_budget = UINT64_MAX;
    uint64_t max_fetch_request_body_bytes;
    uint64_t max_fetch_response_body_bytes;
    std::string tls_ca_bundle_path;
    bool legacy_egress_configured;
    EgressPolicy egress_policy;
    CapabilityPolicy capability_policy;
};

// Binding v1 §6: one LOAD_BINDING descriptor, decoded and validated when
// the binding's final chunk arrives. Source is the raw index.js bytes; the
// policy fields carry the effective (Manifest ∩ App) resource permissions.
struct WorkerBindingSecret {
    std::string key;
    std::vector<uint8_t> value;
};

struct WorkerBindingDescriptor {
    std::string name;
    std::vector<uint8_t> source;
    std::string config_json;
    std::vector<WorkerBindingSecret> secrets;
    std::vector<std::string> profiles;  // sandbox.requires (fixed set)
    std::vector<std::string> modules;   // manifest permission modules
    std::vector<std::string> net_rules; // effective allow targets
    std::vector<std::string> fs_read;
    std::vector<std::string> fs_write;
    std::vector<std::string> env;
    std::vector<std::string> stdio;
};

// Securely overwrites every secret buffer in a binding descriptor vector with
// volatile zero bytes before releasing all backing allocations.
void clear_binding_descriptors(std::vector<WorkerBindingDescriptor>* bindings);

// Decodes and validates a HELLO frame (FetchRPC v4, A2 extension
// included) into a startup config. Exported for the conformance
// harness; the worker runtime reaches it through
// WorkerStartupState::consume.
bool decode_hello(const protocol::Frame& frame, WorkerStartupConfig* output, std::string* error);

class WorkerStartupState {
  public:
    WorkerStartupState();
    ~WorkerStartupState();

    WorkerStartupState(const WorkerStartupState&) = delete;
    WorkerStartupState& operator=(const WorkerStartupState&) = delete;
    WorkerStartupState(WorkerStartupState&&) = delete;
    WorkerStartupState& operator=(WorkerStartupState&&) = delete;

    bool consume(const protocol::Frame& frame, std::string* error);

    bool hello_received() const { return hello_received_; }
    bool inspector_config_received() const { return inspector_config_received_; }
    const protocol::InspectorConfigPayload& inspector_config() const { return inspector_config_; }
    bool bundle_started() const { return bundle_started_; }
    bool bundle_complete() const { return bundle_complete_; }
    const WorkerStartupConfig& config() const { return config_; }
    WorkerStartupConfig& config() { return config_; }
    const std::vector<uint8_t>& bundle() const { return bundle_; }
    std::vector<uint8_t>& bundle() { return bundle_; }
    const std::string& bundle_name() const { return bundle_name_; }
    bool bundle_is_trusted_bytecode() const { return bundle_is_trusted_bytecode_; }
    // Binding descriptors in arrival order; empty for zero-binding workers.
    const std::vector<WorkerBindingDescriptor>& bindings() const { return bindings_; }
    std::vector<WorkerBindingDescriptor> take_bindings();
    void clear_sensitive_and_release();

  private:
    bool consume_load_binding(const protocol::Frame& frame, std::string* error);

    WorkerStartupConfig config_;
    bool hello_received_;
    bool inspector_config_received_ = false;
    protocol::InspectorConfigPayload inspector_config_;
    bool bundle_started_;
    bool bundle_complete_;
    bool bundle_is_trusted_bytecode_;
    std::vector<uint8_t> bundle_;
    std::string bundle_name_;
    std::vector<WorkerBindingDescriptor> bindings_;
    // In-flight LOAD_BINDING blob accumulation (descriptor + source).
    std::vector<uint8_t> binding_blob_;
    bool binding_inflight_ = false;
};

// Lightweight non-owning slice for C++11 headers shared between Worker and Host.
struct WorkerSlice {
    const char* ptr;
    size_t len;

    WorkerSlice() : ptr(""), len(0) {}
    WorkerSlice(const char* data_ptr, size_t size_len)
        : ptr(data_ptr ? data_ptr : ""), len(size_len) {}

    const char* data() const { return ptr; }
    size_t size() const { return len; }
    bool empty() const { return len == 0; }
    char operator[](size_t index) const { return ptr[index]; }
    const char* begin() const { return ptr; }
    const char* end() const { return ptr + len; }
};

struct WorkerRequestHeaderView {
    WorkerSlice name;
    WorkerSlice value;
};

struct WorkerRequestHeadView {
    WorkerSlice method;
    WorkerSlice url;
    bool bodyless = false;
    uint32_t upgrade_channel_id = 0;
    uint64_t upgrade_max_message_bytes = 0;
};

struct WorkerRequestHeader {
    std::string name;
    std::string value;
};

struct WorkerRequestHead {
    std::string method;
    std::string url;
    std::vector<WorkerRequestHeader> headers;
    // True when the RequestHead carried kFlagRequestEnd: the request has no
    // body, so no request-direction credit is granted and the request
    // direction ends immediately.
    bool bodyless = false;
    uint32_t upgrade_channel_id = 0;
    uint64_t upgrade_max_message_bytes = 0;
};

// Decodes zero-copy views pointing directly into `frame.payload`. Caller must
// consume before modifying or destroying `frame`.
bool decode_worker_request_head_views(const protocol::Frame& frame, uint32_t max_header_bytes,
                                      WorkerRequestHeadView* output,
                                      std::vector<WorkerRequestHeaderView>* headers_out,
                                      std::string* error);
bool decode_worker_request_head(const protocol::Frame& frame, uint32_t max_header_bytes,
                                WorkerRequestHead* output, std::string* error);

// --- Binding v1 READY proof (docs/design/bindings-v1.md §4.3) ------

// Binding v1 §7.9: the kernel's SECCOMP_MODE_FILTER state value (the
// userspace headers only ship the SET_MODE_FILTER operation constant).
// Reported in the READY proof; both libworkerlet_runtime and Host compare it
// against the installed filter mode.
static constexpr uint32_t kSeccompModeFilter = 2u;

// Per-platform valid sandbox feature bits accepted in spawn/HELLO validation
// and allowed in preinstalled_sandbox_features.
uint32_t platform_valid_sandbox_feature_mask();
uint32_t platform_preinstalled_sandbox_feature_mask();
uint32_t platform_strict_base_features(bool inspector_enabled);

// Read-only Host/runtime/worker proof helpers. They never install or relax a
// sandbox. The namespace identity is stable for the lifetime of the namespace
// and is empty when no descriptor is configured.
uint32_t query_landlock_abi();
std::string network_namespace_identity(int descriptor);

// The READY identity starts with the 71-byte compatibility id. Workers
// with Bindings append the sandbox proof before the capability tail.
struct WorkerReadyProof {
    bool extended = false;
    uint32_t applied_feature_bits = 0;
    uint32_t seccomp_mode = 0;
    uint32_t landlock_abi = 0;
    std::string network_namespace_identity; // empty when no namespace fd
    std::string sandbox_profile_digest;     // "sha256:" + 64 hex
};

// Computes the expected applied sandbox feature mask for a worker started with
// the given spawn configuration (shared by libworkerlet_runtime READY validation
// and first-party Host proof helpers).
uint32_t compute_expected_sandbox_features(bool strict_sandbox, uint32_t required_features,
                                           uint64_t process_memory_limit, bool has_cgroup_path,
                                           bool inspector_enabled);

// Computes the expected READY proof for a worker. When has_bindings is false,
// returns an unextended proof (extended == false).
WorkerReadyProof compute_expected_ready_proof(const std::vector<std::string>& binding_profiles,
                                              bool has_bindings, bool strict_sandbox,
                                              uint32_t required_features,
                                              uint64_t process_memory_limit, bool has_cgroup_path,
                                              bool inspector_enabled,
                                              const std::string& netns_identity);

// Verifies a decoded READY payload (with the 8-byte v4 capability tail already
// stripped) against the expected compatibility id and sandbox proof.
bool verify_worker_ready_proof(const std::vector<uint8_t>& payload,
                               const std::string& expected_compatibility_id,
                               const WorkerReadyProof& expected, std::string* error);

// Appends the proof sections to a READY payload (after the caller's
// compatibility id). With an empty profile digest this is a no-op — the
// baseline payload stays byte-identical.
bool append_ready_proof(std::vector<uint8_t>* payload, uint32_t applied_feature_bits,
                        uint32_t seccomp_mode, uint32_t landlock_abi,
                        const std::string& network_namespace_identity,
                        const std::string& sandbox_profile_digest);

// Parses a READY payload: the first 71 bytes are the compatibility id; a
// longer payload must decode the full proof. Any malformed extension
// fails closed with a static diagnostic.
bool parse_ready_proof(const std::vector<uint8_t>& payload, std::string* compatibility_id,
                       WorkerReadyProof* proof, std::string* error);

} // namespace workerlet

#endif
