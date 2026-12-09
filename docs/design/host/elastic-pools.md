# Multi-Tenant Elastic Worker Pools and Memory Budgets

> **Status**: Shipped in `v0.4.x`–`v0.5.0` (introduced in `v0.3.2-beta.1`; `active_tails`-aware idle protection added in `v0.5.0`). This document defines on-demand worker scaling, idle scale-to-zero, machine-wide memory budgets, and two-stage tenant-fair eviction.
> **Companion docs**: [Config v2 schema and local CLI](config-v2-schema.md) · [Host architecture](host-architecture.md) · [Platform resource limits](platform-resource-limits.md) · [Benchmark methodology](../../reference/benchmarks.md).

---

## Contents

- [6. Architecture comparison with workerd](#section-6)
- [7. Tenant fairness and two-stage eviction](#section-7)
- [8. Engineering constraints](#section-8)
- [9. Application and Host settings for elastic pools](#section-9)
- [10. Configuration retirement and delivery milestones](#section-10)

---

## 6. Architecture comparison with workerd <a id="section-6"></a>

| Dimension | Cloudflare `workerd` | Capsid elastic worker pool |
| --- | --- | --- |
| Isolation unit | Multiple threads and V8 isolates share a process and its platform. | Each worker uses a separate sandboxed OS process (namespaces, Landlock, seccomp and cgroups) running the zero-JIT `quickjs-turbo` engine. |
| Startup and resident memory | Recreating an isolate takes a few milliseconds. The shared V8 service tree occupied hundreds of MiB in the idle and loaded measurements (`495.4 MiB` loaded PSS on `62ed82b`). | In the verified `0.4.3` `capsid-perf-lane-v4` baseline (`62ed82b`, 2026-12-05), 10 / 100 / 1024 KiB bytecode cold start measured **8.54 / 10.44 / 17.00 ms** at **7.3 / 7.8 / 12.2 MiB** PSS, loaded serving PSS was **25.9 MiB** (`15.9 MiB` trickle), and the 2048 MiB density lane measured **730 / 517 / 136** warm workers (`740 / 521 / 137` cold). [Benchmark methodology](../../reference/benchmarks.md) |
| Eviction unit | Evict a cold isolate context within the engine, relying on V8 heap isolation. | Reclaim an idle worker process. The OS releases its private physical pages, and tenants do not share a fragmented JS heap or residual heap state. |
| Accounting and scheduling | Read V8 heap statistics in process. | The Host must queue cold requests, throttle concurrent forks, reap processes asynchronously and enforce tenant fairness. |

---

## 7. Tenant fairness and two-stage eviction <a id="section-7"></a>

### 7.1 Why global LRU alone can penalize a small tenant

Consider one list of idle workers shared by all tenants:
- A traffic burst starts 100 workers for tenant A. After the burst, all 100 are idle but recently used.
- Tenant B receives one request every 30 seconds. Its only warm worker is the least recently used.
- At the memory ceiling, global LRU would evict B's only worker before any of A's 100 idle workers. Repeated bursts could force every request from B through cold start.

### 7.2 Two-stage fair eviction (`GlobalEvictionCoordinator`)

A worker is eligible only when all three conditions hold:
1. **Idle.** `inflight_requests == 0`, `active_channels == 0`, and `active_tails == 0` (plus zero in-flight health-probe or probe-tail occupancy). Active HTTP requests, SSE streams, WebSocket connections, and `capsid/app-v3` `ctx.waitUntil()` tails protect the worker and contribute to `load_score()`.
2. **Above the floor.** The pool has more live workers than its guarantee: `live > pool.minReady`.
3. **Resident long enough.** The worker has completed startup and passed `minResidency` (default `5s`), preventing immediate eviction and respawn.

When working-set memory reaches `highWatermark` (default `85%`) or the budget blocks scale-up, evict eligible workers toward `lowWatermark` (default `75%`). The ten-percentage-point gap supplies hysteresis.

- **Stage 1. Reclaim excess tenant usage.**
  Compute the share using every active tenant with resident workers:

  $$\text{FairShare} = \frac{\text{MemoryBudget}}{N_{\text{active-tenants}}}$$

  For tenants with a configured soft minimum, use $\max(\text{FairShare}, \text{minSoftMemory})$.
  Among tenants above their soft share, start with the tenant furthest above its share by ratio. Evict its oldest eligible worker by `lastActiveAt`. This reclaims spare replicas before taking a smaller tenant's only warm worker.
- **Stage 2. Use global LRU when every tenant is within its share.**
  If all tenants are within their shares and memory is still above the target, evict the oldest eligible worker across the Host. If an over-share tenant has only guaranteed or busy workers, keep the workers of tenants within their shares. Memory can temporarily stay above the target, and a scale-up request can be rejected for lack of capacity.

---

## 8. Engineering constraints <a id="section-8"></a>

A review of `generation_pool.h`, `worker_capacity_ledger.h` and `worker_supervisor.h` yielded six implementation requirements.

1. **Keep soft watermarks in userspace.**
   - Exceeding Linux `memory.high` can throttle an active event loop in direct reclaim and increase P99 latency for requests already in flight.
   - Read `memory.current` for O(1) accounting and set `memory.max = hardMemory` as the kernel-enforced OOM boundary. The userspace coordinator enforces soft watermarks asynchronously by selecting idle workers.
   - In Linux managed mode, `isolation.cgroupRoot` identifies a cgroup v2 root with the memory controller delegated. All applications, generations and additional workers for a tenant with `hardMemory` share a parent cgroup. Per-worker leaf limits still apply. If a configured root cannot enforce the tenant ceiling, worker startup fails. When the root is omitted, sampled memory informs deployment and scale-up admission only.
2. **Measure memory with and without a delegated controller.**
   - Unprivileged Docker containers, rootless containers and development environments may lack permission to create child cgroups or delegate `+memory`.
   - Read `memory.current` when delegated. Otherwise, sample and cache process PSS/RSS (for example from `/proc/<pid>/smaps_rollup`) when a worker returns to idle and during low-frequency background scans (default `5s`). Keep system calls off the request path.
3. **Reap asynchronously during scale-up.**
   - Waiting synchronously for graceful exit via `waitpid` before spawning the replacement could add hundreds of milliseconds to a roughly 9 ms bytecode cold start.
   - Atomically remove the idle victim from READY, confirm zero in-flight requests and issue an irreversible `shutdown`. Transfer its steady-state slot to the replacement immediately so it can spawn in parallel. Put the old worker in a bounded `reaping` set for asynchronous cleanup.
4. **Keep active health checks separate from application activity.**
   - The Host sends `submit_probe` every `30s` by default. Refreshing `lastActiveAt` would prevent a worker with `idleTimeout = 60s` from scaling to `0` and distort LRU ordering.
   - Health probes leave `lastActiveAt` unchanged. When `live == 0 && minReady == 0`, `WorkerSupervisor` skips the probe without recording a failure or waking a worker.
5. **Track guaranteed and elastic capacity separately in `WorkerCapacityLedger`.**
   - Fixed-size reservations charged against `maxWorkers` would prevent elastic overcommit and compete with blue-green rollout.
   - Charge `committed = Σ minReady` at deployment and enforce `committed <= workersTotal`. The remaining `elastic = workersTotal - committed` slots are allocated on demand and reclaimed by LRU. Warm `max(1, new.minReady)` workers for rollout. With `minReady == 0`, the new pool can return to zero after its health check. Existing work drains on the old generation in `draining`.
6. **Protect WebSocket, SSE, and `waitUntil` tail work.**
   - A worker with an active connection or an active `capsid/app-v3` `ctx.waitUntil()` tail (`active_tails > 0`) is ineligible for idle eviction. Once `streamIdleTimeout`, `channelIdleTimeout`, or `request.tailTimeout` retires the work, the worker may become eligible again. While alive, it counts against its own tenant's `hardMemory`.

---

## 9. Application and Host settings for elastic pools <a id="section-9"></a>

The elastic pool and tenancy settings build on the existing `defaults` inheritance chain.

### 9.1 Assign tenants in the Host control plane

- `capsid.json` has no `tenant` field. An untrusted application cannot claim another tenant's identity, and developers can use the same application package across deployments.
- The platform may supply `{"app": "orders", "version": "v2", "tenant": "acme"}` in the Admin API call `POST /v1/deploy`. Omitting the tenant defaults to `tenant = app`, enabling per-application fair shares without additional configuration.

### 9.2 Additional configuration

1. **Application pool and Host `defaults.pool` / `maximums.pool`**
   Keep `pool.workers: N` as shorthand for `minReady = maxWorkers = N`. An elastic application can declare:
   ```json
   "pool": {
     "minReady": 0,
     "maxWorkers": 8,
     "idleTimeout": "60s"
   }
   ```
   > Built-in `defaults.pool` are conditional on pool shape: `idleTimeout: "60s"` applies only to elastic pools (`minReady < maxWorkers`; fixed pools default to `0`/disabled), and `queueRequests: 64` / `queueTimeout: "5s"` apply only when `minReady == 0` (`minReady >= 1` defaults queueing to `0`/disabled unless configured). An app that specifies only `"minReady": 0, "maxWorkers": 8` can therefore queue concurrent cold requests during the roughly 9 ms startup without failing with `503`.

2. **Host memory budget under `host.json#capacity`**
   Set `memory` to `"2GiB"` for default watermarks of `85% / 75%` and a `5s` residency and inspection interval. The object form is `{ limit, highWatermarkPercent=85, lowWatermarkPercent=75, minResidency="5s", checkInterval="5s" }`.
   ```json
   "capacity": {
     "workersTotal": 512,
     "memory": "2GiB"
   }
   ```
   Multi-tenant deployments can also configure the optional top-level `tenancy` block:
   ```json
   "tenancy": {
     "defaultQuota": {
       "maxWorkers": 16,
       "hardMemory": "512MiB"
     },
     "overrides": {
       "vip-acme": {
         "maxWorkers": 64,
         "minSoftMemory": "256MiB",
         "hardMemory": "2GiB"
       }
     }
   }
   ```

### 9.3 Explain each eviction and rejection

Admin status, structured logs and `/metrics` must expose the specific reason for every eviction and rejection:
- **`capsid_pool_evictions_total{app, tenant, reason}`** — `idle_timeout`, `tenant_overshare`, `global_lru`, `tenant_quota_swap`.
- **`capsid_pool_rejections_total{app, tenant, reason}`** — `queue_disabled`, `queue_full`, `queue_timeout`, `app_max_workers`, `tenant_max_workers`, `tenant_hard_memory`, `host_capacity_exhausted`.

---

## 10. Configuration retirement and delivery milestones <a id="section-10"></a>

1. **Target configuration contract.** Capsid uses `capsid/host-v2` with `capsid/app-v2` or `capsid/app-v3` (`capsid/host-v1` and `capsid/app-v1` are retired). `capsid/binding-v1` and C ABI v8 are independent contracts.
2. **Deliver each milestone with its own tests.**
   - **A. Config v2 and local CLI.** Implement the Phase 1 Host/app model, wire all shared `defaults`/`maximums` fields (11 in `app-v2`, 12 with `request.tailTimeout` in `app-v3`), and replace local `single-worker`/`static-pool` modes with one CLI that uses managed packages. Test that every accepted schema field is consumed.
   - **B. Single-pool elasticity.** Implement `0 <= minReady <= maxWorkers`, `idleTimeout`, the cold-request queue, bounded asynchronous `reaping`, and health probes isolated from idle accounting.
   - **C. Memory budget and tenant fairness.** Implement `capacity.memory`, cgroup v2 and sampled PSS accounting, tenant assignment by the Admin deployment API, `tenancy` quotas, two-stage LRU and operational metrics.
