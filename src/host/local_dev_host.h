// Cross-platform local development Host shell (docs/design/config-v2.md §5).
// Mounts an isomorphic application directory (workerlet.json + bundle) onto
// GenerationPool + ManagedListener + RoutingTable on Linux, macOS, and Windows.

#ifndef WORKERLET_HOST_LOCAL_DEV_HOST_H
#define WORKERLET_HOST_LOCAL_DEV_HOST_H

#include "host/host_config_model.h"
#include "host/protocol_launch.h"
#include "common/protocol.h"
#include "common/worker_exit_status.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace workerlet::host {

class LocalDevHostImpl;
class MetricsRegistry;
class StructuredLog;
struct BindingRegistrySnapshot;

enum class LocalArtifactMode {
    kSource = 0,
    kAuto,
    kBytecode,
};

struct LocalInspectorOptions {
    bool enabled = false;
    std::string listen = "127.0.0.1:9229";
    std::uint8_t app_mode = workerlet::protocol::kInspectorAppRun;
    bool all_bindings = false;
    std::vector<std::string> binding_filter;
    std::string brk_binding_id;
    int ready_fd = -1;
    std::uint64_t attach_timeout_ms = 0;
    bool print_banner = true;
};

struct LocalDevHostOptions {
    std::string app_dir = ".";
    std::string application = "local";
    std::string host_config_path;
    std::string listen = "127.0.0.1:8080";
    bool listen_explicit = false;
    // Empty = auto-discover sibling workerlet-core executable next to workerlet.
    std::string worker_path;
    // 0 = honor compiled policy pool.workers; >0 overrides worker count for local runs.
    std::uint32_t workers_override = 0;
    std::string secrets_dir;
    std::string bindings_dir;
    std::shared_ptr<const BindingRegistrySnapshot> binding_registry;
    // An omitted switch leaves local workers permissive and the compiler strict.
    std::optional<bool> strict_sandbox;
    int ready_fd = -1;
    bool write_ready_record = true;
    bool replace_exited_workers = true;
    std::chrono::milliseconds drain_deadline = std::chrono::seconds(5);
    workerlet::host::ProtocolLaunch protocol;
    bool protocol_explicit = false;
    ChannelBudgetLimits channel_service_limits{1024, 128, 16ULL * 1024ULL * 1024ULL};
    ChannelBudgetLimits channel_listener_limits{128, 0, 16ULL * 1024ULL * 1024ULL};
    std::shared_ptr<ServiceChannelBudget> channel_service_budget;
    std::uint32_t initial_stream_window = 65536U;
    StructuredLog* log = nullptr;
    MetricsRegistry* metrics = nullptr;

    // Single-worker CDP debugger and attested artifact options
    // (docs/design/debugger/single-worker-cdp.md §7.1).
    LocalArtifactMode artifact_mode = LocalArtifactMode::kSource;
    bool explicit_artifact_mode = false;
    std::string bytecode_version = "local";
    LocalInspectorOptions inspector;

    // Optional CLI compatibility flags (--compat-flag nodejs_compat / service_worker_syntax).
    std::vector<std::string> compat_flags;

    // Optional overrides used by C++ integration/contract tests while still
    // validating documents through validate_config_json + compile_policy.
    std::string workerlet_json_path;
    std::optional<std::string> workerlet_json_text;
    std::string source_name;
    std::optional<ListenerConfig> listener_override;
    std::optional<std::uint64_t> max_request_body_bytes_override;
};

class LocalDevHost {
  public:
    struct DrainMetrics {
        bool draining = false;
        bool finished = false;
        std::uint64_t forced_cancellations = 0;
        std::uint64_t total_ms = 0;
    };

    explicit LocalDevHost(LocalDevHostOptions options);
    ~LocalDevHost();

    LocalDevHost(const LocalDevHost&) = delete;
    LocalDevHost& operator=(const LocalDevHost&) = delete;

    bool start(std::string* error);
    bool start(const std::vector<std::uint8_t>& bundle, std::string* error);
    void request_stop();
    void begin_drain(std::uint64_t deadline_ms);
    bool wait(std::string* error);
    int run();
    int run(const std::vector<std::uint8_t>& bundle);

    std::uint16_t bound_port() const;
    std::uint16_t inspector_bound_port() const;
    std::string inspector_http_base_url() const;
    std::string selected_artifact() const;
    std::string fallback_reason() const;
    std::size_t active_workers() const;
    std::vector<workerlet::WorkerExitStatus> worker_exit_statuses() const;
    DrainMetrics drain_metrics() const;

  private:
    std::shared_ptr<LocalDevHostImpl> impl_;
};

// Discovers a sibling workerlet-core executable next to the running process.
bool discover_sibling_worker_path(std::string* out_path);

} // namespace workerlet::host

#endif
