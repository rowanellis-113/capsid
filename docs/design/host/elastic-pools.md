# Elastic pools and tenant budgets

An elastic pool keeps `minReady` workers warm and starts more as demand
rises. With `minReady: 0`, the first request after idle waits for startup.
A fixed pool uses `workers` instead of the elastic settings.

[Configure a pool](#section-9) · [Host fields](config-v2-schema.md#section-4) · [OS limits](platform-resource-limits.md)

## When the Host evicts a worker <a id="section-7"></a>

A burst can leave one tenant with 100 recently used idle workers while a
quiet tenant has one older worker. Evicting the oldest worker first would
penalize the quiet tenant on every burst.

A worker must meet three conditions before eviction.

1. It has no active HTTP request, channel, background task or probe.
2. The pool has more than `minReady` live workers.
3. The worker has passed `minResidency` (5s by default).

When memory reaches 85% or a budget blocks startup, the Host tries to
reduce usage to 75%. It divides the memory budget among tenants with
resident workers, honoring each tenant's `minSoftMemory` as a floor.

First, pick the tenant furthest above its share by ratio. Reclaim its
oldest eligible worker. If the tenant has only busy or guaranteed workers,
the Host may reject new work to protect tenants within their shares.

Once all tenants are within their shares, the Host can reclaim the oldest
eligible worker across the whole machine.
  If all tenants are within their shares and memory is still above the target, evict the oldest eligible worker across the Host. If an over-share tenant has only guaranteed or busy workers, keep the workers of tenants within their shares. Memory can temporarily stay above the target, and a scale-up request can be rejected for lack of capacity.

## Capacity accounting <a id="section-8"></a>

- **Reservation.** Charge the sum of `minReady` against
  `capacity.workersTotal`. Allocate spare slots on demand. A rollout warms
  at least one worker while the old generation drains.
- **Reclamation.** Remove an idle worker from READY before issuing shutdown.
  The replacement can start while the old process exits. Bound the number
  of workers waiting to be reaped.
- **Memory.** Use `memory.current` for delegated Linux cgroups. Enforce
  `hardMemory` on the tenant parent and worker limits on individual leaves.
  A configured delegation that cannot enforce the ceiling fails startup.
  Without delegation, PSS or RSS samples inform admission only.
- **Health checks.** Probes leave `lastActiveAt` unchanged. A pool at
  zero with no warm reservation stays asleep. Active channels, streams,
  probes and background work protect the worker from eviction.

## Size a pool

For replicas of one app, check [memory after warmup](../../reference/benchmarks.md#copies-of-one-application-in-2-gib).
For different apps, start with [service PSS during traffic](../../reference/benchmarks.md#independent-application-density).
The latter test runs one worker per app and projects beyond 256 apps.

Measure your own traffic with the Host and all live workers, including
both generations during a rollout. For a delegated cgroup, check
`memory.current` against the enforced limit. Neither benchmark measures
how many apps survive a 2 GiB hard limit.

## Configure a pool <a id="section-9"></a>

Add this block to `capsid.json`. An elastic pool defaults to 60s idle
timeout. Fixed pools disable it. A zero minimum enables a queue of 64
requests with a 5s timeout by default. Other pools require explicit queue
settings.

```json
{
  "pool": {
    "minReady": 0,
    "maxWorkers": 8,
    "idleTimeout": "60s"
  }
}
```

### Set a Host budget

The Host assigns the tenant in `POST /v1/deploy`. The default tenant is
the app ID. Only the operator can override it.

Merge these sections into `host.json`. The short memory form uses 85% and
75% watermarks, a 5s minimum residency and a 5s check interval. The object
form accepts `limit`, `highWatermarkPercent`, `lowWatermarkPercent`,
`minResidency` and `checkInterval`.

```json
{
  "capacity": {
    "workersTotal": 512,
    "memory": "2GiB"
  },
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
}
```

### Diagnose eviction and rejection

Admin status, structured logs and `/metrics` show why the Host evicted a worker or rejected a request.

- **`capsid_pool_evictions_total{app, tenant, reason}`** — `idle_timeout`, `tenant_overshare`, `global_lru`, `tenant_quota_swap`.
- **`capsid_pool_rejections_total{app, tenant, reason}`** — `queue_disabled`, `queue_full`, `queue_timeout`, `app_max_workers`, `tenant_max_workers`, `tenant_hard_memory`, `host_capacity_exhausted`.
