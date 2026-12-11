# Capsid Binding v1 Implementation Gates and Acceptance Evidence

> **Status**: Shipped and audited. Companion TDD contract, requirement-to-test matrix, and dated audit evidence for [Capsid Binding v1 Architecture and Sandbox](architecture-and-sandbox.md). Dated results in §8.2 preserve their original 2026-08-16 scope. [Release status](../../reference/release-status.md) links current release acceptance.

## 7. TDD implementation contract

Every change follows Red → Green → Refactor: add the smallest failing test,
confirm the intended failure, implement the minimum production behavior, then
run the focused suite, full `ctest`, and applicable sanitizers.

### 7.1 Schema and registry

Tests cover the one-to-one directory/config/import ID, rejection of
`provider/alias/instance`, Config v2 schemas (`capsid/host-v2`, `capsid/app-v2`, and `capsid/app-v3`; v1 schemas retired), secure file ownership and
FD-relative scanning, size limits, profile/module consistency, and
deterministic digests.

### 7.2 Zero-Binding regression

Tests prove no second runtime, heap, scheduler, profile, or Landlock path is
created; undeclared imports do not lazy-load Bindings; the single-runtime ABI
and performance path remain intact; local pools skip the
registry when no Binding is declared and use the production registry and READY
proof when one is declared.

### 7.3 Origin and permission isolation

Tests prove a Binding filesystem write grant does not widen User access,
Landlock union paths do not bypass native gates, User `capsid:fs` does not
unlock Binding-only modules, forged origins fail, native owners cannot cross runtime or
Binding IDs, and native handles cannot be returned through structured clone.

### 7.4 Sandbox profiles

Tests cover unknown/missing/inconsistent profiles, working database TCP/TLS,
permanent server/socket denies, filesystem path boundaries, SQLite I/O,
complete READY proof comparison, and an unchanged zero-Binding baseline.

### 7.5 Dual runtime

Tests cover heap/global/module/job isolation, fair shared-loop scheduling, no
cross-runtime `JSValue`, async Binding/call token propagation, repeated
cancellation/destruction, and sanitizer checks for leaks and races.

### 7.6 RPC and clone

Tests round-trip every allowed type and reject getters, proxies, cycles,
functions, promises, classes, and handles. They cover concurrency,
backpressure, cancellation, deadline, late result, ordinary error, quotas, and
runtime poison.

### 7.7 Egress and native modules

DNS, TCP, TLS, UDP, fetch redirects, WebSocket clients, forbidden POSIX
sockets, and connection-pool reconnects each require positive authorized-target
and negative pre-syscall denial tests. Untested client entry points cannot join
the grantable surface.

### 7.8 Generation and recovery

Tests prove changes to manifest, source, config, policy, profile, runtime
compatibility, or secret revision change identity; secret values never persist;
replacement uses the committed snapshot; and fatal Binding errors enter the
existing crash budget.

### 7.9 Privileged Linux gate

Real profile workloads run in an environment supporting namespaces, cgroup,
seccomp, and Landlock. A sandbox Skip 77 fails Hosted Validity. Every profile
has positive and permanent-deny probes. TJS vendor upgrades rerun syscall
tracing for audit, profile tests, and sandbox digest golden tests; traces never
become allowlists.

## 8. Acceptance criteria and evidence

- `capsid:binding/<binding-id>` provides asynchronous calls to a Host
  Binding.
- Directory, App configuration, and import use the same Binding ID, with no
  provider alias.
- Zero-Binding workers allocate no Binding Runtimes and add no Binding sandbox
  cost.
- The User Runtime and each Binding Runtime, and any two Binding Runtimes,
  share no heap, global, module cache, JavaScript object, or native handle.
- The manifest is the Host maximum; an App only narrows resources.
- Packages select built-in profiles rather than syscalls.
- Process sandbox rules are unioned, while native gates always use runtime
  origin and Binding ID.
- Binding filesystem write authority never widens User filesystem APIs or
  paths.
- Every client egress path is policy-gated; servers, raw sockets, FFI, process,
  and worker capabilities are unconditionally denied.
- READY contains a Host-verifiable sandbox proof.
- package, policy, profile, config, and secret revision enter immutable
  Generation identity; secret values never persist.
- The ABI v8 Worker supports applications with zero Bindings.

### 8.1 Requirement-to-test matrix

The tests below exercise real native or Host boundaries; parser-only or mock
tests are not sufficient evidence by themselves.

| Acceptance boundary | Primary automated evidence |
| --- | --- |
| Directory, App, and import IDs match; provider aliases are rejected | `host_binding_config`, `host_binding_manifest`, `host_binding_registry`, `host_binding_compile` |
| Local pools use the production registry/compiler/READY path and shards share immutable compilation | `host_local_capsid_policy`, `host_static_pool_server_binding_local_policy` |
| FD-relative registry scanning, replacement races, owner/mode/link/size checks, immutable recovery | `host_binding_registry`, `host_binding_compile`, `host_secret_snapshot` |
| Zero Bindings preserve the single-runtime and sandbox baseline | `worker_zero_binding_regression` |
| Runtime heap/global/module/job isolation and asynchronous queues | `worker_zero_binding_regression` (32 MiB per-Binding allocation smoke + global/module visibility), `binding_rpc` |
| Structured clone types, getter/proxy/cycle/handle rejection, and quotas | `worker_zero_binding_regression`, `binding_rpc` |
| Factory token absence, deep-frozen config/secrets, safe method discovery | `worker_zero_binding_regression`, `host_binding_compile` |
| User/Binding visibility isolation, same-Binding native-handle reuse, and indirect module denial | `capability_policy`, `worker_zero_binding_regression`, `worker_sandbox_enforcement` |
| DNS/TCP/TLS/UDP/redirect/WS/FS/SQLite/WASI gates; POSIX socket denial | `egress_policy`, `worker_fetch_direct_egress`, `worker_zero_binding_regression`, `txiki_vendor_patch_integrity` |
| 64-bit RPC IDs, deadlines, abort, late results, quotas, and poison | `binding_rpc`, `worker_zero_binding_regression` |
| READY profile digest, feature bits, seccomp, Landlock, namespace proof | `host_binding_compile`, `host_worker_executor_contract`, `worker_sandbox_network_namespace`, `worker_zero_binding_regression` |
| Secret revision/runtime compatibility enter identity; values do not persist | `host_binding_compile`, `host_secret_snapshot`, `worker_zero_binding_regression` |
| Authenticated logs, Host-owned metadata, JSON fields, secret redaction | `structured_log_emits_single_line_json`, `host_worker_executor_contract`, `worker_zero_binding_regression` |
| Linux profile positive operations and permanent fork/AF_UNIX/raw/bind/executable-mmap denies | `worker_binding_sandbox_{read,write,watch,sqlite,network,wasi,union}`, `worker_sandbox_namespaces` |
| TJS overlay version, patch order, audit anchors, and upgrade baseline | `txiki_async_context_inventory_audit`, `txiki_vendor_patch_integrity`, `txiki_overlay_audit_negative_controls` |

With per-Binding runtimes, a Binding cannot obtain another Binding's native
handle or `log` object through JavaScript, so the old direct
cross-Binding-owner-mismatch assertion is replaced by the visibility test;
the native owner-tag and log-identity checks remain in the worker as
defense-in-depth.

### 8.2 Audit evidence recorded on 2026-08-16

- macOS Debug: ten core registry, compile, secret snapshot, IPC, capability,
  Host log/executor, RPC, sandbox, and zero-Binding groups passed.
- macOS ASan with `detect_leaks=0` because Darwin LeakSanitizer is unavailable:
  eight Host/RPC/dual-runtime groups passed with `halt_on_error=1`.
- Linux 6.8/GCC 13 TSan with ASLR disabled: eight
  Host/IPC/policy/RPC/sandbox/dual-runtime groups passed. This is sanitizer
  evidence, not a substitute for real seccomp/Landlock probes.
- Privileged Linux 6.8/GCC 13: Host compile/registry, IPC, capability, RPC,
  zero-Binding, namespace, and seven real profile probes passed 16/16 with no
  skips. After the final WebSocket patch, sandbox enforcement, all seven
  profiles, and zero-Binding regression passed 9/9 with no skips.
- WebSocket coverage used a real `101 Switching Protocols` endpoint and
  proved pre-connect denial, authorized handshake, async Binding-ID
  restoration, and cross-Binding handle rejection.
- The then-current macOS serial regression passed 235/235 after excluding the
  explicitly external WPT configuration and two clean-worktree-only gates;
  package reproducibility passed separately.
- Hosted Validity runs full Release `ctest`, root `ctest -L sandbox` with
  skips forbidden, delegated cgroup/netns checks, and ASan/UBSan/TSan matrices.

This record is historical evidence, not a substitute for current CI. Any TJS,
profile, schema, protocol, or native-entry-point change requires rerunning the
privileged gate and this matrix.
