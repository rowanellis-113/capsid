// Cross-platform managed production coordinator (--mode managed).
// Reads host.json, recovers durable state, and runs the Unix-socket Admin
// service and ManagedListener data plane on Linux, macOS, and Windows.

#include "host/managed_runtime.h"

#include "build_identity.h"
#include "workerlet/runtime.h"
#include "host/active_state.h"
#include "host/admin_service.h"
#include "host/bytecode_attestation.h"
#include "host/config.h"
#include "host/eviction_coordinator.h"
#include "host/generation_pool.h"
#include "host/generation_reclaimer.h"
#include "host/local_bytecode_cache.h"
#include "host/host_config_model.h"
#include "host/managed_admin_backend.h"
#include "host/managed_fs.h"
#include "host/managed_listener.h"
#include "host/managed_registry.h"
#include "host/memory_sampler.h"
#include "host/metrics.h"
#include "host/parent_stop_monitor.h"
#include "host/process_snapshot.h"
#include "host/quarantine_dispatcher.h"
#include "host/request_normalization.h"
#include "host/routing_snapshot.h"
#include "host/safe_fd_read.h"
#include "host/structured_log.h"
#include "host/trusted_key_store.h"
#include "host/worker_cgroup.h"
#include "host/worker_supervisor.h"

#if defined(_WIN32)
#include "common/win32_compat.h"
#else
#include <signal.h>
#include <unistd.h>
#endif

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace workerlet::host {

namespace {

[[noreturn]] void fail(const std::string& message) { startup_fail(message); }

// Process-level stop signal. On POSIX, SIGTERM and SIGINT are blocked
// process-wide and waited for with sigwait on the main thread; on Windows,
// SetConsoleCtrlHandler signals g_win32_stop_event.
std::atomic<bool> g_stop{false};

#if defined(_WIN32)
HANDLE g_win32_stop_event = nullptr;
HANDLE g_win32_shutdown_done_event = nullptr;

BOOL WINAPI win32_console_ctrl_handler(DWORD ctrl_type) {
    if (ctrl_type != CTRL_C_EVENT && ctrl_type != CTRL_BREAK_EVENT &&
        ctrl_type != CTRL_CLOSE_EVENT && ctrl_type != CTRL_SHUTDOWN_EVENT) {
        return FALSE;
    }
    g_stop.store(true);
    if (g_win32_stop_event != nullptr) {
        SetEvent(g_win32_stop_event);
    }
    // Windows terminates the process as soon as HandlerRoutine returns TRUE on
    // CTRL_CLOSE_EVENT / CTRL_SHUTDOWN_EVENT; wait briefly for graceful drain.
    if ((ctrl_type == CTRL_CLOSE_EVENT || ctrl_type == CTRL_SHUTDOWN_EVENT) &&
        g_win32_shutdown_done_event != nullptr) {
        (void)WaitForSingleObject(g_win32_shutdown_done_event, 4500);
    }
    return TRUE;
}
#endif

ManagedDir open_verified_root_or_fail(const std::string& path, const char* what) {
    ManagedDir dir;
    std::string error;
    if (!ManagedDir::open_verified_root(path, &dir, &error)) {
        fail(std::string("cannot verify ") + what + ": " + error);
    }
    return dir;
}

// Valid App ID (frozen lowercase grammar).
bool valid_managed_app_id(const std::string& value) {
    return workerlet::host::valid_tenant_id(value);
}

// Discovers configured Apps beneath the verified applications root.
std::vector<std::string> discover_applications(const ManagedDir& apps_dir) {
    std::vector<ManagedDirEntry> entries;
    std::string error;
    if (!apps_dir.list_entries(&entries, &error)) {
        fail("cannot enumerate applications root");
    }
    std::vector<std::string> applications;
    for (const ManagedDirEntry& entry : entries) {
        if (entry.is_directory && valid_managed_app_id(entry.name)) {
            applications.push_back(entry.name);
        }
    }
    return applications;
}

std::string strip_trailing_separators(std::string path) {
    while (path.size() > 1) {
        const char back = path.back();
        if (back != '/' && back != '\\') {
            break;
        }
#if defined(_WIN32)
        // Preserve bare drive root "C:\" or "C:/".
        if (path.size() == 3 && path[1] == ':') {
            break;
        }
#endif
        path.pop_back();
    }
    return path;
}

std::string join_host_path(std::string_view base, std::string_view child) {
    std::string out(base);
    if (!out.empty() && out.back() != '/' && out.back() != '\\') {
#if defined(_WIN32)
        out.push_back('\\');
#else
        out.push_back('/');
#endif
    }
    out.append(child);
    return out;
}

void resolve_and_validate_platform_isolation(ParsedHostConfig* config) {
    ResolvedIsolationPolicy resolved;
    std::string error;
    if (!resolve_isolation_policy(config->isolation, /*inspector_enabled=*/false, &resolved,
                                  &error)) {
        fail(error);
    }
    config->policy.effective_isolation_required_mask = resolved.required_mask;
    config->policy.effective_isolation_cgroup_root = std::move(resolved.cgroup_root);
}

} // namespace

int run_managed(const ManagedRuntimeOptions& runtime_options) {
    const std::string& host_config_path = runtime_options.host_config_path;
    const std::string& worker_path = runtime_options.worker_path;
    g_stop.store(false);

#if !defined(_WIN32)
    // SIGTERM and SIGINT are blocked FIRST, before any thread exists: every
    // thread inherits the mask, and the main thread waits with sigwait below.
    sigset_t term_set;
    sigemptyset(&term_set);
    sigaddset(&term_set, SIGTERM);
    sigaddset(&term_set, SIGINT);
    if (pthread_sigmask(SIG_BLOCK, &term_set, nullptr) != 0) {
        fail("cannot block SIGTERM/SIGINT");
    }
#else
    HANDLE stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE shutdown_done_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (stop_event == nullptr || shutdown_done_event == nullptr) {
        if (stop_event != nullptr) {
            CloseHandle(stop_event);
        }
        if (shutdown_done_event != nullptr) {
            CloseHandle(shutdown_done_event);
        }
        fail("cannot create Windows stop event");
    }
    g_win32_stop_event = stop_event;
    g_win32_shutdown_done_event = shutdown_done_event;
    if (!SetConsoleCtrlHandler(win32_console_ctrl_handler, TRUE)) {
        g_win32_stop_event = nullptr;
        g_win32_shutdown_done_event = nullptr;
        CloseHandle(stop_event);
        CloseHandle(shutdown_done_event);
        fail("cannot install Windows console control handler");
    }
    struct Win32EventGuard {
        HANDLE stop;
        HANDLE done;
        ~Win32EventGuard() {
            SetEvent(done);
            (void)SetConsoleCtrlHandler(win32_console_ctrl_handler, FALSE);
            g_win32_stop_event = nullptr;
            g_win32_shutdown_done_event = nullptr;
            CloseHandle(stop);
            CloseHandle(done);
        }
    } win32_event_guard{stop_event, shutdown_done_event};
#endif

    std::string host_json;
    std::string config_read_error;
    if (!read_verified_host_config_file(host_config_path, &host_json, &config_read_error)) {
        fail(config_read_error);
    }
    // The authoritative schema boundary runs first; no second lax parser.
    const workerlet::host::ConfigValidationResult validated =
        workerlet::host::validate_config_json(workerlet::host::ConfigDocument::kHost, host_json);
    if (!validated.ok) {
        fail("host.json rejected at " + validated.error.path + ": " + validated.error.message);
    }
    workerlet::host::ParsedHostConfig config;
    std::string config_error;
    if (!parse_host_config(host_json, &config, &config_error)) {
        fail(config_error);
    }
    resolve_and_validate_platform_isolation(&config);

    // Optional --data-dir topology derivation (D2/D3): explicit host.json
    // fields win over derived defaults; paths.bindings stays strictly opt-in.
    ManagedDir data_dir_handle;
    std::string normalized_data_dir;
    const bool has_data_dir = !runtime_options.data_dir.empty();
    if (has_data_dir) {
        normalized_data_dir = strip_trailing_separators(runtime_options.data_dir);
        if (!is_valid_host_absolute_path(normalized_data_dir)) {
            fail("--data-dir must be a canonical absolute path for this OS");
        }
        data_dir_handle = open_verified_root_or_fail(normalized_data_dir, "--data-dir");
        if (config.applications_root.empty()) {
            config.applications_root = join_host_path(normalized_data_dir, "applications");
        }
        if (config.state_root.empty()) {
            ManagedDir ensured_state;
            std::string ensure_err;
            if (!data_dir_handle.ensure_verified_subdir("state", &ensured_state, &ensure_err)) {
                fail("cannot prepare --data-dir state directory: " + ensure_err);
            }
            config.state_root = join_host_path(normalized_data_dir, "state");
        }
        if (config.secret_root_template.empty()) {
            ManagedDir ensured_secrets;
            std::string ensure_err;
            if (!data_dir_handle.ensure_verified_subdir("secrets", &ensured_secrets, &ensure_err)) {
                fail("cannot prepare --data-dir secrets directory: " + ensure_err);
            }
            config.secret_root_template =
                join_host_path(join_host_path(normalized_data_dir, "secrets"), "{application}");
        }
        if (config.admin_unix_path.empty()) {
            ManagedDir ensured_run;
            std::string ensure_err;
            if (!data_dir_handle.ensure_verified_subdir("run", &ensured_run, &ensure_err)) {
                fail("cannot prepare --data-dir run directory: " + ensure_err);
            }
            config.admin_unix_path =
                join_host_path(join_host_path(normalized_data_dir, "run"), "admin.sock");
        }
    }

    if (config.applications_root.empty() || config.state_root.empty() ||
        config.secret_root_template.empty() || config.admin_unix_path.empty()) {
        fail("host.json is missing a required path (paths.applications, paths.state, "
             "paths.secrets, or admin.unix); specify it in host.json or pass --data-dir");
    }

    if (!is_valid_host_absolute_path(config.applications_root) ||
        !is_valid_host_absolute_path(config.state_root) ||
        !is_valid_host_absolute_path(config.admin_unix_path) ||
        (!config.bindings_root.empty() && !is_valid_host_absolute_path(config.bindings_root)) ||
        (!config.policy.effective_isolation_cgroup_root.empty() &&
         !is_valid_host_absolute_path(config.policy.effective_isolation_cgroup_root))) {
        fail("host.json paths and admin.unix must be canonical absolute paths for this OS");
    }
#if defined(__APPLE__)
    constexpr std::size_t kMaxAdminUnixPathBytes = 103U;
#else
    constexpr std::size_t kMaxAdminUnixPathBytes = 107U;
#endif
    if (config.admin_unix_path.size() > kMaxAdminUnixPathBytes) {
        fail("admin.unix path exceeds AF_UNIX sun_path limit (" +
             std::to_string(kMaxAdminUnixPathBytes) +
             " bytes); use a shorter admin.unix or --data-dir");
    }
    std::string secret_parent;
    if (!split_application_template_parent(config.secret_root_template, &secret_parent)) {
        fail("paths.secrets must be exactly <absolute-root>/{application}");
    }

    // Resolve trustedBytecodeKeys (D3): canonical absolute paths work anywhere;
    // bare single-component filenames resolve strictly inside <data-dir>/keys/
    // via ManagedDir::open_verified_subdir("keys") when --data-dir is set.
    if (!config.trusted_keys.empty()) {
        bool verified_keys_dir = false;
        ManagedDir keys_dir;
        for (workerlet::host::TrustedKeyDescriptor& desc : config.trusted_keys) {
            if (is_valid_host_absolute_path(desc.key_path)) {
                continue;
            }
            if (!is_valid_managed_component(desc.key_path)) {
                fail("trustedBytecodeKeys entry \"" + desc.key_id +
                     "\" must be a canonical absolute path or a single-segment filename");
            }
            if (!has_data_dir) {
                fail("trustedBytecodeKeys entry \"" + desc.key_id +
                     "\" uses a relative filename, which requires --data-dir");
            }
            if (!verified_keys_dir) {
                std::string keys_err;
                if (!data_dir_handle.open_verified_subdir("keys", &keys_dir, &keys_err)) {
                    fail("cannot verify --data-dir keys directory: " + keys_err);
                }
                verified_keys_dir = true;
            }
            desc.key_path =
                join_host_path(join_host_path(normalized_data_dir, "keys"), desc.key_path);
        }
    }

    // Load the trusted bytecode keys BEFORE any worker spawns: attestation
    // verification is fail-closed, and an empty key set means every
    // trusted-bytecode deployment is rejected (never silently accepted).
    workerlet::host::TrustedKeyStore trusted_keys =
        workerlet::host::TrustedKeyStore::load(config.trusted_keys, &config_error);
    if (trusted_keys.size() != config.trusted_keys.size()) {
        fail(config_error);
    }
    const std::vector<workerlet::host::TrustedBytecodeKey> trusted_key_views(
        trusted_keys.keys().begin(), trusted_keys.keys().end());

    // Safe-open and verify every Host-owned root directory.
    ManagedDir apps_dir = open_verified_root_or_fail(config.applications_root, "applications root");
    ManagedDir secrets_dir = open_verified_root_or_fail(secret_parent, "secret root template");
    ManagedDir state_dir = open_verified_root_or_fail(config.state_root, "state root");
#if !defined(_WIN32)
    // Stage transient unlinked RO source files (e.g. macOS launchd without
    // TMPDIR) inside a Host-owned 0700 <stateRoot>/.tmp directory rather than
    // falling back to world-writable /tmp.
    {
        ManagedDir tmp_dir;
        std::string tmp_error;
        if (state_dir.ensure_verified_subdir(".tmp", &tmp_dir, &tmp_error)) {
            std::string tmp_path = config.state_root;
            if (!tmp_path.empty() && tmp_path.back() != '/') {
                tmp_path.push_back('/');
            }
            tmp_path += ".tmp";
            workerlet::host::set_local_bytecode_cache_temp_dir(std::move(tmp_path));
        }
    }
#endif
    const std::vector<std::string> applications = discover_applications(apps_dir);
    if (applications.empty()) {
        fail("applications root contains no configured Apps");
    }

    std::unique_ptr<workerlet::host::ParentStopMonitor> parent_stop;
    if (runtime_options.stop_fd >= 0) {
        std::string stop_error;
        parent_stop =
            workerlet::host::ParentStopMonitor::create(runtime_options.stop_fd, &stop_error);
        if (!parent_stop) {
            fail("--stop-fd: " + stop_error);
        }
        if (!parent_stop->start(
                [] {
                    g_stop.store(true);
#if defined(_WIN32)
                    if (g_win32_stop_event != nullptr) {
                        SetEvent(g_win32_stop_event);
                    }
#else
                    (void)kill(getpid(), SIGTERM);
#endif
                },
                &stop_error)) {
            fail("--stop-fd: " + stop_error);
        }
    }

    // M2 item 7 (design §12): the process-wide structured log and metrics
    // registry. Created after the config is validated so their lifetime
    // covers every option object below; injected into the coordinator,
    // supervisors and the Admin API.
    auto structured_log = std::make_unique<workerlet::host::StructuredLog>(
        [](const std::string& line) { write_stderr_atomic(line); });
    auto metrics = std::make_unique<workerlet::host::MetricsRegistry>();
    auto channel_budget =
        std::make_shared<workerlet::host::ServiceChannelBudget>(config.capacity.channels);
    metrics->observe_channel_budget(channel_budget);
    const workerlet::host::ResolvedRecoveryPolicy recovery_resolved =
        workerlet::host::resolve_recovery_policy(config.recovery);
    if (!recovery_resolved.ok) {
        fail("invalid host.json recovery policy: " + recovery_resolved.error);
    }
    // Scan bindingsRoot once before building per-App options so all Apps share a
    // consistent startup snapshot without O(N_apps * N_bindings) disk I/O.
    workerlet::host::BindingRegistrySnapshot shared_binding_registry;
    bool shared_binding_registry_loaded = false;
    if (!config.bindings_root.empty()) {
        std::string scan_error;
#if defined(_WIN32)
        const std::vector<workerlet::host::BindingOwnerId> binding_owners = {0};
#else
        const std::vector<workerlet::host::BindingOwnerId> binding_owners = {0, geteuid()};
#endif
        if (!workerlet::host::scan_bindings_root(config.bindings_root, binding_owners,
                                                 &shared_binding_registry, &scan_error)) {
            std::cerr << "workerlet: bindingsRoot rejected: " << scan_error << std::endl;
            return EXIT_FAILURE;
        }
        shared_binding_registry_loaded = true;
    }

    // Stable ownership for every App's options (the coordinator stores
    // pointers to them).
    std::vector<std::unique_ptr<workerlet::host::ManagedHostOptions>> owned;
    std::vector<workerlet::host::ManagedHostOptions*> app_options;
    for (const std::string& application : applications) {
        auto options = std::make_unique<workerlet::host::ManagedHostOptions>();
        options->channels = config.channels;
        options->applications_root_dir = &apps_dir;
        options->secret_root_template_dir = &secrets_dir;
        options->state_root = config.state_root;
        options->bindings_root = config.bindings_root;
        if (shared_binding_registry_loaded) {
            options->binding_registry = shared_binding_registry;
            options->binding_registry_loaded = true;
        }
        options->application = application;
        options->worker_path = worker_path;
        options->host_policy = config.policy;
        options->recovery_policy = recovery_resolved.policy;
        options->trusted_keys = trusted_key_views;
        options->runtime_compatibility_id = WORKERLET_BUILD_COMPATIBILITY_ID;
        options->stop_requested = &g_stop;
        options->log = structured_log.get();
        options->metrics = metrics.get();
        app_options.push_back(options.get());
        owned.push_back(std::move(options));
    }
    // ---- PR-09c §9.3: the Managed data plane ----
    auto routing = std::make_shared<workerlet::host::RoutingTable>();
    metrics->set_process_snapshot_provider(workerlet::host::process_snapshot_provider(
        [routing] { return static_cast<pid_t>(routing->worker_process_id()); }));
    // App -> ACTIVE pool (the only pool a new request may route to).
    std::map<std::string, std::shared_ptr<workerlet::host::GenerationPool>> active_pools;
    // Retired/replaced pools stay pinned until their completion callback hands
    // them to the reclaimer. Joining never runs on their own pump thread.
    std::vector<std::shared_ptr<workerlet::host::GenerationPool>> draining_pools;
    // §9.6-6 retired Apps: the name keeps a route-level tombstone (no
    // pool) so the router answers 404 after retire — the durable retire
    // tombstone of the coordinator is mirrored here, and a redeploy
    // revives the route. Never-deployed Apps stay unrouted (503).
    std::set<std::string> retired_apps;
    std::mutex pools_mutex;
    // The listener is created AFTER startup recovery (see below); pools
    // activated during recovery are wired by its start(), which wires every
    // pool in the current snapshot. Pools activated later are wired by the
    // §9.3 prepare callback (adopt_generation) before any commit publishes
    // a snapshot.
    std::unique_ptr<workerlet::host::ManagedListener> data_plane;
    // Builds a fresh snapshot over the current view (live pools +
    // tombstones). Caller holds pools_mutex. Allocation allowed —
    // prepare-time only, never inside a commit.
    const auto build_snapshot = [&]() {
        std::vector<std::pair<std::string, std::shared_ptr<workerlet::host::GenerationPool>>>
            routes;
        routes.reserve(active_pools.size() + retired_apps.size());
        for (const auto& entry : active_pools) {
            routes.emplace_back(entry.first, entry.second);
        }
        for (const std::string& application : retired_apps) {
            // Tombstone: routed name, no pool — the router's 404.
            routes.emplace_back(application, nullptr);
        }
        return workerlet::host::RoutingSnapshot::build(std::move(routes));
    };
    // Publishes a fresh snapshot over the current view (the routing table
    // itself is lock-free; the lock makes the active_pools view atomic for
    // its writers). Allocation-free — also used by the commit callbacks.
    const auto publish_snapshot = [&]() { routing->publish(build_snapshot()); };
    // The process-global weighted capacity ledger (§9.4): workersTotal is
    // the steady-state budget, activationSurgeWorkers the overlapping
    // replacement budget. Every reserve happens BEFORE any spawn, inside
    // the coordinator; the ledger is wired into every App's options below
    // and into every adopted pool's drain-complete hook.
    workerlet::host::WorkerCapacityLedger ledger(config.capacity.workers_total,
                                                 config.capacity.activation_surge_workers);
    // Ownership handoff for a warmed generation: adopt the fleet into a
    // GenerationPool (create_adopted destroys everything on failure — no
    // worker escapes) and install the event sink. A generation without its
    // replacement factory is rejected (factory null) — §8.3 replacement is
    // not optional. The pool is not yet routed, so it has no in-flight
    // requests when the sink is installed.
    // M2 item 5b: the process-global fair startup-permit queue (design
    // §10.5.6). Both startup paths (deploy via the Admin backend,
    // replacement via the generation pools) share this single instance;
    // the queue decides order and fairness, capacity still decides
    // concurrency. The bound matches the Admin pending-queue bound.
    workerlet::host::StartupPermitCoordinator startup_permits(&g_stop, 8);
    workerlet::host::GenerationReclaimer generation_reclaimer;
    workerlet::host::QuarantineDispatcher quarantine_dispatcher;
    workerlet::host::MemorySampler memory_sampler;
    workerlet::host::GlobalEvictionCoordinator eviction_coordinator(
        config.capacity.memory, config.tenancy, &ledger, &memory_sampler, metrics.get(),
        structured_log.get());
    const auto adopt_generation = [&](const std::string& application, const std::string& tenant,
                                      const std::vector<workerlet_worker*>& workers,
                                      const workerlet::host::WorkerExecutor::WorkerFactory& factory,
                                      const std::string& version,
                                      const std::string& generation_digest,
                                      const workerlet::host::EffectiveConfig& effective,
                                      std::uint32_t pre_acquired_elastic = 0,
                                      std::function<void()> release_idle_resources = {})
        -> std::shared_ptr<workerlet::host::GenerationPool> {
        if (!factory) {
            for (workerlet_worker* worker : workers) {
                workerlet_worker_destroy(worker);
                workerlet::host::release_worker_cgroup(worker);
            }
            return nullptr;
        }
        workerlet::host::GenerationPoolOptions pool_options;
        pool_options.application_id = application;
        pool_options.tenant_id = tenant.empty() ? application : tenant;
        pool_options.version = version;
        pool_options.generation_digest = generation_digest;
        pool_options.workers = effective.workers;
        pool_options.has_min_ready = true;
        pool_options.min_ready = effective.min_ready;
        pool_options.idle_timeout_ms = effective.idle_timeout_ms;
        pool_options.acquire_worker_slot =
            [&eviction_coordinator](const workerlet::host::GenerationPool* requester,
                                    std::string* rejection_reason) {
                return eviction_coordinator.acquire_worker_slot(requester, rejection_reason);
            };
        pool_options.release_elastic_slot = [&ledger, application] {
            ledger.release_elastic(application, 1);
        };
        pool_options.handoff_elastic_to_reaping = [&ledger, application] {
            return ledger.handoff_elastic_to_reaping(application);
        };
        pool_options.try_acquire_reaping_slot = [&ledger, application] {
            return ledger.try_acquire_reaping(application);
        };
        pool_options.release_reaping_slot = [&ledger, application] {
            ledger.finish_reaping(application, 1);
        };
        pool_options.max_inflight_per_worker = effective.requests_per_worker;
        pool_options.max_queued_requests = effective.queue_requests;
        pool_options.queue_timeout_ms = effective.queue_timeout_ms;
        pool_options.max_request_body_bytes =
            workerlet::host::effective_max_request_body_bytes(effective.memory_bytes);
        pool_options.factory = factory;
        pool_options.channel_budget = channel_budget;
        pool_options.recovery = recovery_resolved.policy;
        // Direction A: the pool is the only recovery engine, so it
        // owns the shared fair startup-permit queue for its
        // replacement spawns. Process metrics read the published
        // routing snapshot and never borrow a worker handle.
        pool_options.startup_permits = &startup_permits;
        pool_options.log = structured_log.get();
        pool_options.metrics = metrics.get();
        pool_options.on_worker_exited =
            [&memory_sampler](const workerlet::host::WorkerExecutor* executor) {
                if (executor != nullptr) {
                    memory_sampler.erase_pid(executor->process_id());
                }
            };
        pool_options.on_pool_idle = std::move(release_idle_resources);
        const std::uint32_t pool_size = effective.min_ready;
        const auto capacity = std::make_shared<workerlet::host::WorkerPoolCapacityLease>(
            &ledger, application, pool_size);
        pool_options.capacity_lease = capacity;
        std::vector<workerlet_worker*> adopted_workers;
        adopted_workers.reserve(workers.size());
        std::size_t consumed_pre_acquired = 0;
        std::size_t extra_elastic_acquired = 0;
        for (std::size_t index = 0; index < workers.size(); ++index) {
            if (index < effective.min_ready) {
                adopted_workers.push_back(workers[index]);
            } else if (consumed_pre_acquired < pre_acquired_elastic) {
                adopted_workers.push_back(workers[index]);
                ++consumed_pre_acquired;
            } else if (ledger.try_acquire_elastic(application)) {
                adopted_workers.push_back(workers[index]);
                ++extra_elastic_acquired;
            } else {
                workerlet_worker_destroy(workers[index]);
                workerlet::host::release_worker_cgroup(workers[index]);
            }
        }
        // Links this drain hook to the pool created from the same
        // prepare call (filled right after create_adopted). WEAK by
        // design: create_adopted requires no self-held strong
        // reference (see the pump-thread note there) — an aborted
        // activation must be able to destroy its never-published
        // pool through plain refcount, and a pool already under
        // destruction must not re-arm itself.
        const auto pool_box = std::make_shared<std::weak_ptr<workerlet::host::GenerationPool>>();
        workerlet::host::ManagedHostOptions* target = nullptr;
        for (auto* options : app_options) {
            if (options->application == application) {
                target = options;
                break;
            }
        }
        const std::weak_ptr<workerlet::host::RoutingTable> observed_routes = routing;
        const auto quarantine = std::make_shared<workerlet::host::QuarantineRequest>(
            target, generation_digest,
            [observed_routes, pool_box, application, &pools_mutex, capacity] {
                bool current_instance = false;
                {
                    std::lock_guard<std::mutex> lock(pools_mutex);
                    const auto table = observed_routes.lock();
                    const auto snapshot = table ? table->load() : nullptr;
                    const auto current = snapshot ? snapshot->find(application) : nullptr;
                    // Ownership comparison does not pin an obsolete
                    // pool whose destructor could join a waiting pump.
                    current_instance = current && !pool_box->owner_before(current) &&
                                       !current.owner_before(*pool_box);
                }
                // Still inside the App operation lock, before the
                // barrier releases quarantine shutdowns. Never hold
                // pools_mutex while settling capacity.
                if (current_instance)
                    capacity->begin_drain();
                return current_instance;
            });
        pool_options.quarantine_completion =
            std::shared_ptr<const std::atomic<bool>>(quarantine, &quarantine->completed);
        pool_options.on_quarantine = [&quarantine_dispatcher, quarantine] {
            (void)quarantine_dispatcher.enqueue(quarantine);
        };
        // §9.4: the reaper-finished instant releases the pool's
        // capacity count and (P1, review §12.2) hands the Host's
        // parked reference from draining_pools to the reclaimer.
        // Locking FIRST: if the weak box is gone the pool is under
        // destruction on the abort path, where abort_reserve already
        // settled the ledger — no release, no parking. The hook
        // touches the ledger and pools_mutex only, never the pool
        // itself (its destructor joins this very thread).
        pool_options.on_drain_complete = [&draining_pools, &generation_reclaimer, &pools_mutex,
                                          &eviction_coordinator, pool_box] {
            std::shared_ptr<workerlet::host::GenerationPool> pool;
            {
                std::lock_guard<std::mutex> lock(pools_mutex);
                pool = pool_box->lock();
            }
            if (pool == nullptr) {
                return;
            }
            eviction_coordinator.unregister_pool(pool.get());
            std::lock_guard<std::mutex> lock(pools_mutex);
            for (auto it = draining_pools.begin(); it != draining_pools.end();) {
                if (*it == pool) {
                    it = draining_pools.erase(it);
                } else {
                    ++it;
                }
            }
            generation_reclaimer.enqueue(pool);
        };
        std::string pool_error;
        std::shared_ptr<workerlet::host::GenerationPool> pool =
            workerlet::host::GenerationPool::create_adopted(
                std::move(pool_options), std::move(adopted_workers), &pool_error);
        {
            std::lock_guard<std::mutex> lock(pools_mutex);
            *pool_box = pool;
        }
        if (pool == nullptr) {
            if (extra_elastic_acquired > 0) {
                ledger.release_elastic(application, extra_elastic_acquired);
            }
            return nullptr;
        }
        if (consumed_pre_acquired < pre_acquired_elastic) {
            ledger.release_elastic(application, pre_acquired_elastic - consumed_pre_acquired);
        }
        // The sink must be installed before the pool starts serving:
        // a request pinned before wiring would lose its response
        // events (wire_pool precondition: no in-flight requests).
        if (data_plane != nullptr) {
            data_plane->wire_pool(pool);
        }
        return pool;
    };
    // ---- §9.3 activation transaction callbacks ----
    // The coordinator runs these around the durable active.json write
    // (persist). prepare builds the ENTIRE new world (pool + view +
    // snapshot); commit is a single atomic publication (no allocation, no
    // I/O, no lock waiting); abort rolls the view back. The Async Admin
    // worker is single-threaded, so a whole transaction is never observed
    // mid-flight by another transaction.
    const auto prepare_activation =
        [&](const std::string& application, const workerlet::host::DeployOutcome& prepared,
            std::string* error) -> std::unique_ptr<workerlet::host::ActivationPlan> {
        std::unique_ptr<workerlet::host::ActivationPlan> plan(
            new workerlet::host::ActivationPlan());
        plan->application = application;
        plan->version = prepared.version;
        plan->generation_digest = prepared.generation_digest;
        plan->new_workers = prepared.effective.min_ready;
        std::shared_ptr<workerlet::host::GenerationPool> pool = adopt_generation(
            application, prepared.tenant, prepared.workers, prepared.generation_factory,
            prepared.version, prepared.generation_digest, prepared.effective,
            prepared.pre_acquired_elastic, prepared.release_idle_resources);
        if (pool == nullptr) {
            *error = "cannot activate the new generation";
            return nullptr;
        }
        plan->new_pool = pool;
        {
            std::lock_guard<std::mutex> lock(pools_mutex);
            const auto existing = active_pools.find(application);
            if (existing != active_pools.end()) {
                plan->old_pool = existing->second;
                plan->old_workers = existing->second->min_ready();
                // The replaced generation stops serving only at
                // COMMIT; the reference is parked here so commit
                // needs no allocation.
                draining_pools.push_back(existing->second);
            }
            // View pre-insert: commit's find+assign never allocates,
            // and the snapshot below already reflects the new
            // generation. A redeploy revives a retired App: the live
            // route wins over the tombstone, so the publish must not
            // emit both.
            active_pools[application] = pool;
            retired_apps.erase(application);
            // The COMPLETE new route map is built at prepare time so
            // commit is a single atomic snapshot swap.
            plan->new_snapshot = build_snapshot();
        }
        return plan;
    };
    const auto commit_activation = [&](workerlet::host::ActivationPlan* plan) {
        std::lock_guard<std::mutex> lock(pools_mutex);
        // The new pool is already in the view (prepared): commit only
        // publishes and signals the drain. No allocation, no file I/O.
        if (plan->old_pool != nullptr) {
            // Drain signal only: new requests route to the new pool,
            // in-flight requests finish on the old one, and a drained
            // generation never starts a replacement. Keep registered in
            // eviction_coordinator until on_drain_complete so live draining
            // workers continue to count toward host and tenant memory budgets.
            plan->old_pool->request_drain();
        }
        eviction_coordinator.register_pool(plan->new_pool);
        const auto entry = active_pools.find(plan->application);
        if (entry != active_pools.end()) {
            entry->second = plan->new_pool;
        }
        retired_apps.erase(plan->application);
        routing->publish(plan->new_snapshot);
    };
    const auto abort_activation = [&](workerlet::host::ActivationPlan* plan) {
        std::lock_guard<std::mutex> lock(pools_mutex);
        // The persist failed: the disk still points at the old generation,
        // so the memory must too. The node check is defensive — the
        // single-threaded Async worker guarantees no other transaction
        // touched the view since prepare.
        const auto entry = active_pools.find(plan->application);
        if (entry != active_pools.end() && entry->second == plan->new_pool) {
            if (plan->old_pool != nullptr) {
                entry->second = plan->old_pool;
            } else {
                active_pools.erase(entry);
            }
        }
        // Prepare parked the still-serving old pool in draining_pools for
        // the commit that never came: undo that reference or repeated
        // failed activations accumulate parked copies (review §2).
        if (plan->old_pool != nullptr) {
            for (auto it = draining_pools.begin(); it != draining_pools.end();) {
                if (*it == plan->old_pool) {
                    it = draining_pools.erase(it);
                } else {
                    ++it;
                }
            }
        }
        // The plan (and with it the never-published pool) dies on return:
        // no strong self-hold exists (the drain hook's box is weak), so
        // the plain refcount drop runs ~GenerationPool on THIS
        // coordinator thread — request_drain + wait reap the fleet and
        // join the pump without any parking. Its ledger count was
        // already returned by abort_reserve, and the weak box makes the
        // late drain hook a no-op instead of a second release.
    };
    // ---- §9.3 retire transaction callbacks ----
    const auto prepare_retire =
        [&](const std::string& application,
            std::string* error) -> std::unique_ptr<workerlet::host::RetirePlan> {
        (void)error;
        std::unique_ptr<workerlet::host::RetirePlan> plan(new workerlet::host::RetirePlan());
        plan->application = application;
        {
            std::lock_guard<std::mutex> lock(pools_mutex);
            const auto existing = active_pools.find(application);
            if (existing != active_pools.end()) {
                plan->pool = existing->second;
                plan->workers = existing->second->min_ready();
                // The route becomes a TOMBSTONE at prepare; commit
                // only publishes. New requests get 404 (§9.6-6) while
                // old in-flight requests finish on their pinned pool.
                active_pools.erase(existing);
                retired_apps.insert(application);
                draining_pools.push_back(plan->pool);
                plan->view_mutated = true;
            } else if (retired_apps.find(application) == retired_apps.end()) {
                // Idempotent retire of a never-deployed App: the
                // durable tombstone is (re)persisted; the route keeps
                // its current shape (tombstone pre-inserted so commit
                // has nothing to allocate).
                retired_apps.insert(application);
                plan->view_mutated = true;
            }
            plan->new_snapshot = build_snapshot();
        }
        return plan;
    };
    const auto commit_retire = [&](workerlet::host::RetirePlan* plan) {
        std::lock_guard<std::mutex> lock(pools_mutex);
        if (plan->pool != nullptr) {
            // Drain signal only; keep registered in eviction_coordinator until
            // on_drain_complete so in-flight draining workers stay metered.
            plan->pool->request_drain();
        }
        routing->publish(plan->new_snapshot);
    };
    const auto abort_retire = [&](workerlet::host::RetirePlan* plan) {
        std::lock_guard<std::mutex> lock(pools_mutex);
        if (!plan->view_mutated) {
            return;
        }
        const auto entry = active_pools.find(plan->application);
        if (plan->pool != nullptr) {
            // Restore the still-serving generation (may allocate — abort
            // runs only in the already-failed path).
            if (entry != active_pools.end()) {
                entry->second = plan->pool;
            } else {
                active_pools[plan->application] = plan->pool;
            }
            retired_apps.erase(plan->application);
            // And undo prepare's parking reference for the same reason
            // as the activation abort.
            for (auto it = draining_pools.begin(); it != draining_pools.end();) {
                if (*it == plan->pool) {
                    it = draining_pools.erase(it);
                } else {
                    ++it;
                }
            }
        } else {
            retired_apps.erase(plan->application);
        }
    };
    const auto reclaim_workers = [&]() {
        std::vector<std::shared_ptr<workerlet::host::GenerationPool>> all;
        {
            std::lock_guard<std::mutex> lock(pools_mutex);
            for (const auto& entry : active_pools) {
                all.push_back(entry.second);
            }
            active_pools.clear();
            all.insert(all.end(), draining_pools.begin(), draining_pools.end());
            draining_pools.clear();
        }
        for (const auto& pool : all) {
            pool->stop_and_join();
        }
        // Every producer has left its completion hook. Drain queued joins
        // before the ledger, observer maps, listener and log can disappear.
        generation_reclaimer.stop_and_join();
    };
    // Wire the §9.3 transaction callbacks and the §9.4 ledger into every
    // App's coordinator options.
    for (workerlet::host::ManagedHostOptions* options : app_options) {
        options->ledger = &ledger;
        options->tenancy = &config.tenancy;
        options->reclaim_elastic_slot = [&eviction_coordinator] {
            return eviction_coordinator.reclaim_one_idle_elastic();
        };
        options->prepare_activation = prepare_activation;
        options->commit_activation = commit_activation;
        options->abort_activation = abort_activation;
        options->prepare_retire = prepare_retire;
        options->commit_retire = commit_retire;
        options->abort_retire = abort_retire;
        options->check_tenant_deploy = [&eviction_coordinator, application = options->application](
                                           const std::string& tenant, std::uint32_t min_ready,
                                           std::string* error) {
            return eviction_coordinator.check_deploy_quota(application, tenant, min_ready, error);
        };
        options->reserve_tenant_deploy =
            [&eviction_coordinator,
             application = options->application](const std::string& tenant, std::uint32_t min_ready,
                                                 std::uint32_t warm_workers, std::string* error) {
                return eviction_coordinator.reserve_deploy_quota(application, tenant, min_ready,
                                                                 warm_workers, error);
            };
        options->release_tenant_deploy = [&eviction_coordinator,
                                          application = options->application] {
            eviction_coordinator.release_deploy_quota(application);
        };
    }
    // Startup recovery: a durable active App is revalidated and its
    // replacement worker reaches READY before Admin readiness is
    // published. The §9.4 reserve for the recovered fleet happens INSIDE
    // run_recover_operation — the coordinator learns the pool size only
    // after re-compiling the effective policy — and before any spawn: an
    // active-generation count beyond capacity fails closed at startup
    // instead of overspawning first.
    for (workerlet::host::ManagedHostOptions* options : app_options) {
        workerlet::host::OperationStatus status;
        const workerlet::host::DeployOutcome recovered =
            workerlet::host::managed_recover(options, &status);
        if (!recovered.ok) {
            fail("cannot recover active application " + options->application);
        }
        if (!recovered.workers.empty() ||
            recovered.recovery_action == workerlet::host::ActiveStateRecoveryAction::kActivate) {
            // Keep a recovered pool's publication in the same App lock
            // domain as queued quarantine identity checks.
            workerlet::host::AppOperationLock recovery_activation(options->application);
            // The reserve was committed inside run_recover_operation
            // (reserve_fresh before any spawn); a fresh adoption has
            // nothing further to settle.
            const std::shared_ptr<workerlet::host::GenerationPool> pool = adopt_generation(
                options->application, recovered.tenant, recovered.workers,
                recovered.generation_factory, recovered.version, recovered.generation_digest,
                recovered.effective, 0U, recovered.release_idle_resources);
            if (pool == nullptr) {
                fail("cannot activate the recovered pool for application " + options->application);
            }
            pool->capacity_lease()->activate_fresh();
            {
                std::lock_guard<std::mutex> lock(pools_mutex);
                active_pools[options->application] = pool;
                eviction_coordinator.register_pool(pool);
                publish_snapshot();
            }
        } else if (recovered.recovery_action ==
                   workerlet::host::ActiveStateRecoveryAction::kKeepRetired) {
            // Durable retired tombstone: mirror the coordinator's tombstone in
            // the route so requests continue answering 404 after restart
            // (§9.6-6), with no capacity occupancy. Quarantined or never-
            // deployed Apps stay unrouted (503).
            {
                std::lock_guard<std::mutex> lock(pools_mutex);
                retired_apps.insert(options->application);
                publish_snapshot();
            }
        }
    }
    // §9.2 data plane: 0..1 public listeners, bound all-or-fail BEFORE
    // Admin readiness is published (a configured listener that cannot bind
    // must fail the Host, never serve a degraded control plane). The v1
    // event sink is single-consumer — exactly one listener may own the
    // pools' fan-out — so more than one configured listener fails closed at
    // startup instead of serving with a broken response fan-out.
    if (config.listeners.size() > 1) {
        fail("host.json configures multiple listeners; the v1 data plane "
             "supports exactly one");
    }
    if (config.listeners.size() == 1) {
        workerlet::host::ManagedListenerOptions listener_options;
        listener_options.config = config.listeners[0];
        listener_options.routing = routing;
        listener_options.log = structured_log.get();
        listener_options.metrics = metrics.get();
        listener_options.channel_service_budget = channel_budget;
        listener_options.max_request_body_bytes = workerlet::host::effective_max_request_body_bytes(
            config.policy.default_worker_memory_bytes);
        data_plane =
            std::make_unique<workerlet::host::ManagedListener>(std::move(listener_options));
        std::string listener_error;
        if (!data_plane->start(&listener_error)) {
            fail("cannot bind the data plane listener: " + listener_error);
        }
    }
    // M2 item 5a (direction A): one supervisor thread per App schedules
    // the active-health probes against the App's generation pool. The
    // pool is the only recovery engine; the supervisor only decides when
    // to probe and when consecutive failures recycle the worker. Created
    // after startup recovery so recovered pools exist; joined on shutdown
    // after the worker reclaim.
    std::vector<std::unique_ptr<workerlet::host::WorkerSupervisor>> supervisors;
    for (workerlet::host::ManagedHostOptions* options : app_options) {
        workerlet::host::WorkerSupervisorOptions supervisor_options;
        supervisor_options.managed_options = options;
        supervisor_options.policy = recovery_resolved.policy;
        supervisor_options.current_pool =
            [&, application =
                    options->application]() -> std::shared_ptr<workerlet::host::GenerationPool> {
            std::lock_guard<std::mutex> lock(pools_mutex);
            const auto existing = active_pools.find(application);
            return existing != active_pools.end() ? existing->second : nullptr;
        };
        supervisor_options.stop_requested = &g_stop;
        // M2 item 7: the process-wide log/metrics (probe events are
        // app-lane; the recycle verdicts feed §12.1).
        supervisor_options.log = structured_log.get();
        supervisor_options.metrics = metrics.get();
        // M2 item 6 (design §7.4): the active health probe schedule.
        // Individual Apps opt in with workerlet.json healthCheck; the host
        // interval/failures apply to every configured App.
        supervisor_options.active_health_interval_ms = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(config.recovery.active_health_interval_ms,
                                    std::numeric_limits<std::uint32_t>::max()));
        supervisor_options.active_health_failures =
            static_cast<std::uint32_t>(std::min<std::uint64_t>(
                config.recovery.active_health_failures, std::numeric_limits<std::uint32_t>::max()));
        supervisors.push_back(
            std::make_unique<workerlet::host::WorkerSupervisor>(std::move(supervisor_options)));
    }
    workerlet::host::ManagedAdminBackend managed(app_options);
    // M2 item 5b: the shared fair startup-permit queue. Capacity itself is
    // gated by the §9.4 ledger inside the coordinator (see run_deploy_operation);
    // the queue only decides ORDER and fairness across Apps.
    managed.startup_permits = &startup_permits;
    managed.metrics = metrics.get();
    workerlet::host::AsyncAdminBackendOptions async_options;
    // Fixed bounded queue; startupsConcurrent is not the Admin ceiling.
    async_options.max_pending_operations = 8;
    async_options.external_stop = &g_stop;
    auto async = std::make_unique<workerlet::host::AsyncAdminBackend>(&managed, async_options);
    workerlet::host::AdminServiceOptions service_options;
    service_options.socket.path = config.admin_unix_path;
    service_options.socket.mode = config.admin_mode;
#if defined(_WIN32)
    std::string host_user_sid;
    if (!query_current_process_user_sid(&host_user_sid, &config_error)) {
        fail("cannot determine Host user SID: " + config_error);
    }
    service_options.http.api.authorization.allowed_user_sid = std::move(host_user_sid);
#else
    service_options.http.api.authorization.allowed_uid = static_cast<std::uint64_t>(geteuid());
#endif
    service_options.http.api.max_header_bytes = 64U * 1024U;
    service_options.http.api.max_body_bytes = 64U * 1024U;
    // M2 item 7: the Admin API renders /metrics from the process-wide
    // registry and logs authorization failures as control-plane events.
    service_options.http.api.log = structured_log.get();
    service_options.http.api.metrics = metrics.get();
    service_options.http.header_timeout_ms = 5000;
    service_options.http.body_timeout_ms = 5000;
    service_options.http.write_timeout_ms = 5000;
    workerlet::host::AdminService service(service_options, async.get());
    std::string service_error;
    if (!service.start(&service_error)) {
        fail("cannot start admin service: " + service_error);
    }
    eviction_coordinator.start();
    if (runtime_options.ready_fd >= 0) {
        if (!workerlet::host::write_all_fd(runtime_options.ready_fd, "1\n")) {
            fail("cannot write --ready-fd readiness record");
        }
    }
    // Shutdown order: wait for stop signal (--stop-fd, SIGTERM/SIGINT, or
    // Windows console control event), stop the Admin control plane, cancel
    // queued/running deploys, drain the data plane, reclaim active workers,
    // then exit. The service's wait removes the socket inode it created.
#if !defined(_WIN32)
    int signal_number = 0;
    if (sigwait(&term_set, &signal_number) != 0) {
        fail("cannot wait for shutdown signal");
    }
#else
    while (!g_stop.load()) {
        if (WaitForSingleObject(stop_event, INFINITE) == WAIT_OBJECT_0) {
            break;
        }
    }
#endif
    g_stop.store(true);
    if (parent_stop) {
        parent_stop->cancel();
    }
    eviction_coordinator.stop_and_join();
    service.request_stop();
    if (!service.wait(&service_error)) {
        fail("admin service failed: " + service_error);
    }
    // Explicitly wait for the async executor to settle (queued work
    // cancelled, running deploys interrupted) BEFORE reclaiming workers;
    // shutdown never depends on destructor ordering at function return.
    async.reset();
    // The data plane stops accepting and closes its sessions BEFORE the
    // pools drain: no new request can pin a dying pool, and the mailbox
    // (owned by the listener) outlives every pool's sink.
    if (data_plane != nullptr) {
        data_plane->request_stop();
        if (!data_plane->wait(&service_error)) {
            fail("data plane failed: " + service_error);
        }
    }
    reclaim_workers();
    // The reclaim destroyed every observed worker, which closes its IPC fd;
    // the supervisor threads see the channel die and exit. Joined after the
    // reclaim so their stop is a no-op observation, never a counted event.
    for (const auto& supervisor : supervisors) {
        supervisor->join();
    }
    quarantine_dispatcher.stop_and_join();
    state_dir.reset();
    secrets_dir.reset();
    apps_dir.reset();
    // M2 item 7 (§12.2): the shutdown event lands, then both lanes drain
    // (the supervisor join above already closed every observed channel).
    structured_log->log(workerlet::host::LogLane::kControl,
                        {.event = workerlet::host::log_events::kShutdown});
    structured_log->flush();
    return 0;
}

} // namespace workerlet::host
