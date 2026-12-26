#include "host/metrics.h"
#include "host/channel_ledger.h"
#include "common/json_escape.h"
#include <stdexcept>

namespace workerlet::host {

namespace {

const char* label_escape(const std::string& value) {
    // Prometheus label values may not contain '"', '\\' or '\n'. All
    // label values here are controlled (app ids, digest hex, fixed
    // enums), but escape defensively: an app id cannot hold those
    // characters anyway, and a digest is pure hex.
    static thread_local std::string escaped;
    escaped.clear();
    for (const char c : value) {
        if (c == '\n') {
            escaped += "\\n";
            continue;
        }
        if (c == '"' || c == '\\') {
            escaped.push_back('\\');
        }
        escaped.push_back(c);
    }
    return escaped.c_str();
}

} // namespace

void MetricsRegistry::set_process_snapshot_provider(ProcessSnapshotProvider provider) {
    std::lock_guard<std::mutex> lock(mutex_);
    process_snapshot_ = std::move(provider);
}
void MetricsRegistry::observe_channel_budget(std::shared_ptr<ServiceChannelBudget> budget,
                                             const std::string& listener) {
    if (!budget)
        return;
    std::string labels =
        "scope=\"" + std::string(listener.empty() ? "service" : "listener") + "\",listener=\"";
    labels += label_escape(listener);
    labels += "\"";
    std::lock_guard<std::mutex> lock(mutex_);
    auto& slot = channel_budgets_[labels];
    if (auto old = slot.lock(); old && old != budget)
        throw std::invalid_argument("duplicate live channel metrics scope");
    slot = std::move(budget);
}

void MetricsRegistry::count_worker_event(const std::string& event, const std::string& app,
                                         const std::string& generation) {
    std::string key = "worker_events_total{event=\"";
    key += label_escape(event);
    key += "\",app=\"";
    key += label_escape(app);
    key += "\",generation=\"";
    key += label_escape(generation);
    key += "\"}";
    std::lock_guard<std::mutex> lock(mutex_);
    ++counters_[std::move(key)];
}

void MetricsRegistry::set_recovery_instability_budget_remaining(const std::string& app,
                                                                std::uint64_t value) {
    std::string key = "recovery_instability_budget_remaining{app=\"";
    key += label_escape(app);
    key += "\"}";
    std::lock_guard<std::mutex> lock(mutex_);
    gauges_[std::move(key)] = value;
}

void MetricsRegistry::set_recovery_backoff_ms(const std::string& app, std::uint64_t value) {
    std::string key = "recovery_backoff_ms{app=\"";
    key += label_escape(app);
    key += "\"}";
    std::lock_guard<std::mutex> lock(mutex_);
    gauges_[std::move(key)] = value;
}

void MetricsRegistry::count_recovery_startup_permit_grant(const std::string& app) {
    std::string key = "recovery_startup_permits_total{app=\"";
    key += label_escape(app);
    key += "\"}";
    std::lock_guard<std::mutex> lock(mutex_);
    ++counters_[std::move(key)];
}

void MetricsRegistry::count_recovery_quarantine(const std::string& app) {
    std::string key = "recovery_quarantines_total{app=\"";
    key += label_escape(app);
    key += "\"}";
    std::lock_guard<std::mutex> lock(mutex_);
    ++counters_[std::move(key)];
}

void MetricsRegistry::count_recovery_retire(const std::string& app) {
    std::string key = "recovery_retires_total{app=\"";
    key += label_escape(app);
    key += "\"}";
    std::lock_guard<std::mutex> lock(mutex_);
    ++counters_[std::move(key)];
}

void MetricsRegistry::count_deploy_stage(const std::string& stage, const std::string& result,
                                         const std::string& app) {
    std::string key = "deploy_stages_total{stage=\"";
    key += label_escape(stage);
    key += "\",result=\"";
    key += label_escape(result);
    key += "\",app=\"";
    key += label_escape(app);
    key += "\"}";
    std::lock_guard<std::mutex> lock(mutex_);
    ++counters_[std::move(key)];
}

void MetricsRegistry::count_deploy_operation(const std::string& result, const std::string& app) {
    std::string key = "deploy_operations_total{result=\"";
    key += label_escape(result);
    key += "\",app=\"";
    key += label_escape(app);
    key += "\"}";
    std::lock_guard<std::mutex> lock(mutex_);
    ++counters_[std::move(key)];
}

void MetricsRegistry::set_isolation_required_features(const std::string& app, std::uint64_t value) {
    std::string key = "isolation_required_features{app=\"";
    key += label_escape(app);
    key += "\"}";
    std::lock_guard<std::mutex> lock(mutex_);
    gauges_[std::move(key)] = value;
}

void MetricsRegistry::set_isolation_applied_features(const std::string& app, std::uint64_t value) {
    std::string key = "isolation_applied_features{app=\"";
    key += label_escape(app);
    key += "\"}";
    std::lock_guard<std::mutex> lock(mutex_);
    gauges_[std::move(key)] = value;
}

void MetricsRegistry::count_isolation_failure(const std::string& kind, const std::string& app) {
    std::string key = "isolation_failures_total{kind=\"";
    key += label_escape(kind);
    key += "\",app=\"";
    key += label_escape(app);
    key += "\"}";
    std::lock_guard<std::mutex> lock(mutex_);
    ++counters_[std::move(key)];
}

void MetricsRegistry::set_log_dropped(const std::string& app, std::uint64_t value) {
    std::string key = "log_dropped_total{app=\"";
    key += label_escape(app);
    key += "\"}";
    std::lock_guard<std::mutex> lock(mutex_);
    gauges_[std::move(key)] = value;
}

bool is_valid_pool_eviction_reason(std::string_view reason) noexcept {
    return reason == "idle_timeout" || reason == "tenant_overshare" || reason == "global_lru" ||
           reason == "tenant_quota_swap";
}

bool is_valid_pool_rejection_reason(std::string_view reason) noexcept {
    return reason == "queue_disabled" || reason == "queue_full" || reason == "queue_timeout" ||
           reason == "app_max_workers" || reason == "tenant_max_workers" ||
           reason == "tenant_hard_memory" || reason == "host_capacity_exhausted";
}

void MetricsRegistry::count_pool_eviction(const std::string& app, const std::string& tenant,
                                          const std::string& reason) {
    std::string key = "pool_evictions_total{app=\"";
    key += label_escape(app);
    key += "\",tenant=\"";
    key += label_escape(tenant.empty() ? app : tenant);
    key += "\",reason=\"";
    key += label_escape(reason);
    key += "\"}";
    std::lock_guard<std::mutex> lock(mutex_);
    ++counters_[std::move(key)];
    if (is_valid_pool_eviction_reason(reason)) {
        AppPoolDiagnostics& diag = app_pool_diagnostics_[app];
        ++diag.evictions[reason];
        diag.last_eviction_reason = reason;
    }
}

void MetricsRegistry::count_pool_rejection(const std::string& app, const std::string& tenant,
                                           const std::string& reason) {
    std::string key = "pool_rejections_total{app=\"";
    key += label_escape(app);
    key += "\",tenant=\"";
    key += label_escape(tenant.empty() ? app : tenant);
    key += "\",reason=\"";
    key += label_escape(reason);
    key += "\"}";
    std::lock_guard<std::mutex> lock(mutex_);
    ++counters_[std::move(key)];
    if (is_valid_pool_rejection_reason(reason)) {
        AppPoolDiagnostics& diag = app_pool_diagnostics_[app];
        ++diag.rejections[reason];
        diag.last_rejection_reason = reason;
    }
}

AppPoolDiagnostics MetricsRegistry::app_pool_diagnostics(const std::string& app) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = app_pool_diagnostics_.find(app);
    return found == app_pool_diagnostics_.end() ? AppPoolDiagnostics{} : found->second;
}

void record_pool_eviction(MetricsRegistry* metrics, StructuredLog* log, const std::string& app,
                          const std::string& tenant, const std::string& generation,
                          const std::string& reason) {
    const std::string effective_tenant = tenant.empty() ? app : tenant;
    if (metrics != nullptr) {
        metrics->count_pool_eviction(app, effective_tenant, reason);
    }
    if (log != nullptr) {
        LogFields fields;
        fields.level = "info";
        fields.event = log_events::kPoolEviction;
        fields.app = app;
        fields.generation = generation;
        fields.result = reason;
        fields.fields = "{\"tenant\":\"" + workerlet::json_escape(effective_tenant) +
                        "\",\"reason\":\"" + workerlet::json_escape(reason) + "\"}";
        fields.message = "pool worker evicted";
        log->log(LogLane::kControl, std::move(fields));
    }
}

void record_pool_rejection(MetricsRegistry* metrics, StructuredLog* log, const std::string& app,
                           const std::string& tenant, const std::string& generation,
                           const std::string& reason, LogLane lane) {
    const std::string effective_tenant = tenant.empty() ? app : tenant;
    if (metrics != nullptr) {
        metrics->count_pool_rejection(app, effective_tenant, reason);
    }
    if (log != nullptr) {
        LogFields fields;
        fields.level = "warn";
        fields.event = log_events::kPoolRejection;
        fields.app = app;
        fields.generation = generation;
        fields.result = reason;
        fields.fields = "{\"tenant\":\"" + workerlet::json_escape(effective_tenant) +
                        "\",\"reason\":\"" + workerlet::json_escape(reason) + "\"}";
        fields.message = "pool capacity rejected";
        log->log(lane, std::move(fields));
    }
}

std::string
MetricsRegistry::render_counters(const std::map<std::string, std::uint64_t>& series) const {
    // series keys are "name{labels}" — the name is the text before '{'.
    // A "_total" suffix marks a counter; everything else is a gauge.
    std::string out;
    std::string current_name;
    for (const auto& [key, value] : series) {
        const std::string::size_type brace = key.find('{');
        const std::string name = brace == std::string::npos ? key : key.substr(0, brace);
        if (name != current_name) {
            current_name = name;
            const bool is_counter = name.find("_total") != std::string::npos;
            // The TYPE line must carry the same workerlet_ prefix as the
            // series lines below, or the family name diverges.
            out += "# TYPE workerlet_" + name + " " + (is_counter ? "counter" : "gauge") + "\n";
        }
        out += "workerlet_" + key + " " + std::to_string(value) + "\n";
    }
    return out;
}

std::string MetricsRegistry::render_prometheus_text() const {
    std::map<std::string, std::uint64_t> counters;
    std::map<std::string, std::uint64_t> gauges;
    std::map<std::string, std::weak_ptr<ServiceChannelBudget>> budgets;
    ProcessSnapshotProvider process;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        counters = counters_;
        gauges = gauges_;
        budgets = channel_budgets_;
        process = process_snapshot_;
    }
    // Process family: host and worker RSS/PSS/CPU sampled at render time.
    if (process) {
        const ProcessMetricsSnapshot snapshot = process();
        counters["process_rss_bytes{}"] = snapshot.rss_bytes;
        counters["process_pss_bytes{}"] = snapshot.pss_bytes;
        counters["process_cpu_seconds_total{}"] = snapshot.cpu_seconds_total;
        gauges["worker_rss_bytes{app=\"\",pid=\"" + std::to_string(snapshot.worker_pid) + "\"}"] =
            snapshot.worker_rss_bytes;
    }
    for (const auto& [labels, weak] : budgets) {
        const auto budget = weak.lock();
        if (!budget)
            continue;
        const auto snapshot = budget->snapshot();
        gauges["channel_active{" + labels + "}"] = snapshot.active;
        gauges["channel_http_inflight{" + labels + "}"] = snapshot.http_inflight;
        gauges["channel_reservations{" + labels + "}"] = snapshot.channels.used;
        gauges["channel_pending_dials{" + labels + "}"] = snapshot.dials.used;
        gauges["channel_queue_bytes{" + labels + "}"] = snapshot.queue.used;
        const auto resource = [&](const char* name, const ChannelBudgetSnapshot::Resource& value) {
            const auto key = "resource=\"" + std::string(name) + "\"," + labels + "}";
            gauges["channel_budget_limit{" + key] = value.limit;
            gauges["channel_budget_high_water{" + key] = value.high_water;
            counters["channel_budget_rejections_total{" + key] = value.rejected;
        };
        resource("channels", snapshot.channels);
        resource("dials", snapshot.dials);
        resource("queue_bytes", snapshot.queue);
    }
    // Deterministic render: counters first (fixed family order via the
    // sorted maps), then gauges.
    std::string out = render_counters(counters);
    out += render_counters(gauges);
    return out;
}

} // namespace workerlet::host
