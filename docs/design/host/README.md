# Host and Scheduling Design

Architecture and engineering specifications for `capsid-host`, configuration schemas, elastic process pools, tenant fairness, and platform resource enforcement.

| Document | Status | Scope |
| --- | --- | --- |
| [Host architecture](host-architecture.md) | Delivered (`v0.4.x`–`v0.5.0`) | Managed/local Host topology, supervisor lifecycle, routing, admin plane, and preserved architectural review anchors |
| [Config v2 schema and local CLI](config-v2-schema.md) | Delivered (`v0.4.x`–`v0.5.0`) | Orthogonal `capsid/host-v2`, `capsid/app-v2`, and `capsid/app-v3` schemas, units, inheritance, and managed-isomorphic local CLI |
| [Elastic pools and tenant memory budgets](elastic-pools.md) | Delivered (`v0.4.x`–`v0.5.0`) | Scale-to-zero elastic pools (`active_tails`-aware idle protection), delegated `cgroup v2` limits, and two-stage tenant-fair eviction (`GlobalEvictionCoordinator`) |
| [Platform resource limits](platform-resource-limits.md) | Delivered (`v0.4.2`) | Cross-platform worker memory/JS heap/FD limit precedence, delegated Linux cgroup v2 `memory.max`, Windows Job Object commit limit, and macOS `RLIMIT_NOFILE` enforcement |

Back to [Design index](../README.md) · [Documentation index](../../README.md).
