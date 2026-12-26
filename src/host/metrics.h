#ifndef WORKERLET_HOST_METRICS_H
#define WORKERLET_HOST_METRICS_H

#include "host/structured_log.h"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace workerlet::host {
class ServiceChannelBudget;

// Fixed, low-cardinality metric registry behind the Admin /metrics endpoint.
// Families:
//
//   workerlet_worker_events_total{event,app,generation}          counter
//   workerlet_recovery_instability_budget_remaining{app}         gauge
//   workerlet_recovery_backoff_ms{app}                           gauge
//   workerlet_recovery_startup_permits_total{app}                counter
//   workerlet_recovery_quarantines_total{app}                    counter
//   workerlet_recovery_retires_total{app}                        counter
//   workerlet_deploy_stages_total{stage,result,app}              counter
//   workerlet_deploy_operations_total{result,app}                counter
//   workerlet_isolation_required_features{app}                   gauge
//   workerlet_isolation_applied_features{app}                    gauge
//   workerlet_isolation_failures_total{kind,app}                 counter
//   workerlet_log_dropped_total{app}                             counter
//   workerlet_pool_evictions_total{app,tenant,reason}            counter
//   workerlet_pool_rejections_total{app,tenant,reason}           counter
//   workerlet_channel_active{scope}                              gauge
//   workerlet_channel_http_inflight{scope}                       gauge
//   workerlet_channel_reservations{scope}                        gauge
//   workerlet_channel_pending_dials{scope}                       gauge
//   workerlet_channel_queue_bytes{scope}                         gauge
//   workerlet_channel_budget_limit{scope,resource}               gauge
//   workerlet_channel_budget_high_water{scope,resource}          gauge
//   workerlet_channel_budget_rejections_total{scope,reason}      counter
//   workerlet_process_rss_bytes / workerlet_process_pss_bytes /     gauge
//   workerlet_process_cpu_seconds_total                          counter
//   workerlet_worker_rss_bytes{app,pid}                          gauge
//
// Labels are controlled: app, tenant, generation (a digest), scope, resource,
// reason, result, and event enums only. Request IDs, URLs, version free text,
// hostnames, and error messages never become labels. A process snapshot is
// injected by the Host at startup (render-time /proc reads, never blocking
// callers of the count methods).
struct ProcessMetricsSnapshot {
    std::uint64_t rss_bytes = 0;
    std::uint64_t pss_bytes = 0;
    std::uint64_t cpu_seconds_total = 0;
    std::uint64_t worker_rss_bytes = 0;
    std::uint64_t worker_pid = 0;
};

struct AppPoolDiagnostics {
    std::map<std::string, std::uint64_t> evictions;
    std::map<std::string, std::uint64_t> rejections;
    std::string last_eviction_reason;
    std::string last_rejection_reason;
};

bool is_valid_pool_eviction_reason(std::string_view reason) noexcept;
bool is_valid_pool_rejection_reason(std::string_view reason) noexcept;

class MetricsRegistry {
  public:
    using ProcessSnapshotProvider = std::function<ProcessMetricsSnapshot()>;

    void set_process_snapshot_provider(ProcessSnapshotProvider provider);
    // One service provider plus configured listener providers. Weak
    // ownership keeps metrics from extending a retired service's lifetime.
    // Re-registering the same shared budget is allowed for pool shards.
    void observe_channel_budget(std::shared_ptr<ServiceChannelBudget> budget,
                                const std::string& listener = {});

    void count_worker_event(const std::string& event, const std::string& app,
                            const std::string& generation);
    void set_recovery_instability_budget_remaining(const std::string& app, std::uint64_t value);
    void set_recovery_backoff_ms(const std::string& app, std::uint64_t value);
    void count_recovery_startup_permit_grant(const std::string& app);
    void count_recovery_quarantine(const std::string& app);
    void count_recovery_retire(const std::string& app);
    void count_deploy_stage(const std::string& stage, const std::string& result,
                            const std::string& app);
    void count_deploy_operation(const std::string& result, const std::string& app);
    void set_isolation_required_features(const std::string& app, std::uint64_t value);
    void set_isolation_applied_features(const std::string& app, std::uint64_t value);
    void count_isolation_failure(const std::string& kind, const std::string& app);
    void set_log_dropped(const std::string& app, std::uint64_t value);
    void count_pool_eviction(const std::string& app, const std::string& tenant,
                             const std::string& reason);
    void count_pool_rejection(const std::string& app, const std::string& tenant,
                              const std::string& reason);
    AppPoolDiagnostics app_pool_diagnostics(const std::string& app) const;

    // Prometheus text format, families in a fixed order, series sorted
    // within a family (deterministic output for scrapers and tests).
    std::string render_prometheus_text() const;

  private:
    std::string render_counters(const std::map<std::string, std::uint64_t>& series) const;

    ProcessSnapshotProvider process_snapshot_;
    mutable std::mutex mutex_;
    std::map<std::string, std::uint64_t> counters_;
    std::map<std::string, std::uint64_t> gauges_;
    std::map<std::string, AppPoolDiagnostics> app_pool_diagnostics_;
    std::map<std::string, std::weak_ptr<ServiceChannelBudget>> channel_budgets_;
};

// Single-source-of-truth three-surface recorders: record the same canonical
// reason simultaneously into /metrics, Admin app status diagnostics (backed by
// MetricsRegistry), and StructuredLog.
void record_pool_eviction(MetricsRegistry* metrics, StructuredLog* log, const std::string& app,
                          const std::string& tenant, const std::string& generation,
                          const std::string& reason);
void record_pool_rejection(MetricsRegistry* metrics, StructuredLog* log, const std::string& app,
                           const std::string& tenant, const std::string& generation,
                           const std::string& reason, LogLane lane = LogLane::kControl);

} // namespace workerlet::host

#endif
