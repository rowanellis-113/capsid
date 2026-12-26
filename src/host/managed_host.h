#ifndef WORKERLET_HOST_MANAGED_HOST_H
#define WORKERLET_HOST_MANAGED_HOST_H

struct workerlet_worker;

#include "host/activation_transaction.h"
#include "host/bytecode_attestation.h"
#include "host/host_config_model.h"
#include "host/binding_compile.h"
#include "host/policy_compiler.h"
#include "host/service_lifecycle.h"
#include "host/worker_capacity_ledger.h"
#include "host/worker_executor.h"
#include "host/worker_recovery.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace workerlet::host {

class ManagedDir;
class StructuredLog;
class MetricsRegistry;

// Managed host coordinator for one App's deployment, recovery, and rollout
// pipeline (supporting multi-worker elastic GenerationPools behind managed
// listeners). The deploy pipeline follows the commit sequence: safe-read the
// version, select the artifact (source / trusted bytecode / compatibility
// fallback / fail closed), compile the policy and secrets, stage, fdatasync,
// COMPLETE, rename to the generation, fsync, write the immutable version
// mapping, spawn and warm workers, wait for READY, persist active.json,
// fsync, publish routing, and drain the old generation.

// Declared BEFORE ManagedHostOptions: the §9.3 transaction callback fields
// use it in their std::function signatures, and std::function instantiated
// with an incomplete parameter type cannot be called once the type is
// completed (GCC 13).
struct DeployOutcome {
    bool ok = false;
    std::string operation_id;
    std::string error; // static text
    // Prepare adopts the entire warmed fleet. Recovery returns it to the caller for adoption.
    std::vector<workerlet_worker*> workers;
    // PR-09c (§8.3/§9.3) generation handoff: the §8.3 replacement factory
    // plus the generation identity. A data-plane pool adopted over
    // `workers` spawns replacements through this factory — same artifact,
    // same effective config, no re-read of the upload directory — and the
    // pool's application/version/digest identity comes from these fields.
    // Set on every successful warm (deploy, idempotent redeploy, recovery);
    // always null on failure.
    WorkerExecutor::WorkerFactory generation_factory;
    std::string version;
    std::string generation_digest;
    std::string tenant;
    ActiveStateRecoveryAction recovery_action = ActiveStateRecoveryAction::kNone;
    EffectiveConfig effective;
    // Elastic slots pre-acquired for a minReady=0 warm worker prior to adoption.
    std::uint32_t pre_acquired_elastic = 0;
    // Binding v1 §6: the committed immutable Binding snapshot; worker
    // replacement reloads from this, never from a re-read of bindingsRoot.
    std::vector<workerlet::host::EffectiveBinding> bindings;
    // Generation-scoped idle-resource releaser (wired to GenerationPool::
    // on_pool_idle so the sealed RO source memfd is closed on scale-to-zero and
    // drain, keeping idle tenants at zero persistent Host FDs).
    std::function<void()> release_idle_resources;
};

struct ManagedHostOptions {
    // Channel limits from host.json (compiled into the generation identity
    // by the coordinator; when configured, adds HALF_CLOSE and forwards limits).
    host::ChannelsConfig channels;
    // Cross-platform verified root handles (preferred on all platforms; on POSIX
    // falls back to applications_root_fd / secret_root_template_fd when null).
    const ManagedDir* applications_root_dir = nullptr;
    const ManagedDir* secret_root_template_dir = nullptr;
    // Pre-opened directory descriptors (POSIX legacy test convenience).
    int applications_root_fd = -1;
    int secret_root_template_fd = -1;
    std::string state_root;  // absolute path, created by the Host
    std::string application; // the single active App
    std::string worker_path; // absolute workerlet-core path
    // Binding v1 §2.1: the scanned bindingsRoot snapshot root. Empty
    // disables bindings for this Host.
    std::string bindings_root;
    // The Host-startup snapshot (immutable, per design §2.1); populated
    // once by main() when bindings_root is set. prepare_deployment falls
    // back to a fresh scan only when this is absent (unit tests).
    workerlet::host::BindingRegistrySnapshot binding_registry;
    bool binding_registry_loaded = false;
    HostPolicy host_policy;
    // Immutable Host tenancy policy shared by deploy, recovery and worker factories.
    const TenancyConfig* tenancy = nullptr;
    // Trusted Ed25519 keys for bytecode attestation verification.
    std::vector<workerlet::host::TrustedBytecodeKey> trusted_keys;
    // The runtime compatibility ID the worker must report at READY.
    std::string runtime_compatibility_id;
    // Optional 256-bit HMAC-SHA256 key authenticating `bundle.cache.qjsb`
    // sidecars. When null, ManagedHost uses `process_local_bytecode_cache_hmac_key()`
    // (a process-ephemeral RAM-only CSPRNG key).
    const std::array<std::uint8_t, 32>* local_cache_hmac_key = nullptr;
    // Optional process-level stop signal. When set and fired, the worker
    // READY handshake aborts promptly (spawned worker destroyed, operation
    // fails) instead of waiting out its 15-second deadline, so a SIGTERM
    // shutdown can cancel a genuinely running deploy.
    const std::atomic<bool>* stop_requested = nullptr;
    // M2 item 5a: the crash-budget/backoff policy the worker supervisor
    // decides against. Populated by the Host from recovery.*; the pure
    // decision functions fail closed on an invalid policy.
    WorkerRecoveryPolicy recovery_policy;
    // §9.3 activation transaction (PR-10). The three activation callbacks
    // are required for deployment: the coordinator runs prepare
    // BEFORE the active-state persist (may fail — a failed prepare must
    // already have destroyed the warmed workers it was handed), commit
    // after a successful persist (must never fail: atomic publication +
    // drain signal only, see activation_transaction.h), and abort when
    // the persist failed. After prepare the coordinator owns
    // no workers after prepare: the plan does.
    std::function<std::unique_ptr<ActivationPlan>(
        const std::string& application, const DeployOutcome& prepared, std::string* error)>
        prepare_activation;
    std::function<void(ActivationPlan* plan)> commit_activation; // noexcept
    std::function<void(ActivationPlan* plan)> abort_activation;  // noexcept
    // All three callbacks are required to retire. Prepare runs before the tombstone
    // persist (may fail), commit_retire after it (noexcept — drain
    // signal + ledger category switch), abort_retire when it failed.
    std::function<std::unique_ptr<RetirePlan>(const std::string& application, std::string* error)>
        prepare_retire;
    std::function<void(RetirePlan* plan)> commit_retire; // noexcept
    std::function<void(RetirePlan* plan)> abort_retire;  // noexcept
    // §9.4 process-global weighted capacity ledger (one object shared by
    // every App's options). The coordinator reserves the target pool
    // count before ANY spawn and settles the reserve on the transaction
    // commit; null disables the gate.
    WorkerCapacityLedger* ledger = nullptr;
    // Optional synchronous elastic reclamation hook invoked when the ledger
    // cannot immediately fit a deploy or its minReady=0 probe worker.
    std::function<bool()> reclaim_elastic_slot;
    // M2 item 7: the process-wide structured log and metrics registry
    // (design §12). Null disables event logging/metrics on this path.
    StructuredLog* log = nullptr;
    MetricsRegistry* metrics = nullptr;
    // Stage 3: optional tenant quota pre-deploy check/reservation (runs before
    // ledger reserve in both deploy and recovery). Return false to reject the
    // deploy/recover; release_tenant_deploy clears any held pending reservation.
    std::function<bool(const std::string& tenant, std::uint32_t min_ready, std::string* error)>
        check_tenant_deploy;
    std::function<bool(const std::string& tenant, std::uint32_t min_ready,
                       std::uint32_t warm_workers, std::string* error)>
        reserve_tenant_deploy;
    std::function<void()> release_tenant_deploy;
};

enum class OperationState {
    kValidating,
    kStaging,
    kWarming,
    kActivating,
    kActive,
    kFailed,
};

struct OperationStatus {
    std::string operation_id;
    OperationState state = OperationState::kValidating;
    std::string version;
    std::string error; // static text; never secret values or paths
};

enum class DeployErrorCode {
    kNone,
    kInvalidRequest,
    kArtifactSelectionFailed,
    kPolicyCompileFailed,
    kSecretFailed,
    kStagingFailed,
    kWorkerFailed,
    kVersionConflict,
    kConcurrentMutation,
};

// Runs the deploy pipeline for app/version. On success the active
// generation is persisted and the activation transaction publishes the new route.
DeployOutcome managed_deploy(ManagedHostOptions* options, const std::string& version,
                             OperationStatus* status);
DeployOutcome managed_deploy(ManagedHostOptions* options, const std::string& version,
                             const std::string& tenant, OperationStatus* status);

// Retire the active App: persist the retired tombstone (no worker
// restart). Returns the operation id.
DeployOutcome managed_retire(ManagedHostOptions* options, OperationStatus* status);

// M2 item 5a: persist the crash-budget quarantine tombstone (state
// quarantined + CRASH_BUDGET_EXCEEDED) for the expected active generation.
// still_current runs under the App operation lock, without a pool lock;
// the Host uses it to reject old pool instances even on an idempotent
// redeploy of the same generation. Idempotent: an already-quarantined
// or retired App is a successful no-op (the App is already not serving).
// The caller (the worker supervisor) stops automatic replacement and
// removes the dead worker from the routing map after this returns.
DeployOutcome managed_quarantine(ManagedHostOptions* options,
                                 const std::string& expected_generation, OperationStatus* status,
                                 const std::function<bool()>& still_current = {});

// M2 item 5a: reads the current App lifecycle (active-state document +
// phase) for the supervisor's decision input, through the same verified
// dirfd walk and strict recovery rules as boot recovery. ok=false when
// the state cannot be read at all.
struct ManagedLifecycleSnapshot {
    bool ok = false;
    ServiceLifecycleState state;
};
ManagedLifecycleSnapshot managed_read_lifecycle(ManagedHostOptions* options);

// M2 item 6 (design §7.4): read the active health probe config from the
// committed generation's workerlet.json (re-read on every re-anchor, so a
// redeployed healthCheck takes effect with the new generation). Fails
// closed: any read/parse failure yields configured=false and the App
// keeps passive signals only.
HealthCheckConfig managed_read_health_check(ManagedHostOptions* options,
                                            const std::string& generation);

// Startup recovery: load active.json if present; validate the COMPLETE
// generation (artifacts, policy, trusted keys, identity); spawn and warm
// the worker; publish routing. Missing active.json means no active App.
DeployOutcome managed_recover(ManagedHostOptions* options, OperationStatus* status);

// Reads the current operation status by id.
OperationStatus managed_operation_status(const ManagedHostOptions& options,
                                         const std::string& operation_id);

// Strongly-typed App status returned across the in-process Host Admin boundary
// (avoids redundant JSON serialize/parse/re-serialize round-trips).
struct AppStatus {
    bool active = false;
    std::string app = {};
    std::string tenant = {};
    std::string version = {};
    std::string generation = {};
    std::map<std::string, std::uint64_t> evictions = {};
    std::string last_eviction_reason = {};
    std::map<std::string, std::uint64_t> rejections = {};
    std::string last_rejection_reason = {};

    bool operator==(const AppStatus&) const = default;
};

// Reads the App status (active state, version, generation digest, pool diagnostics).
AppStatus managed_app_status(const ManagedHostOptions& options);

} // namespace workerlet::host

#endif
