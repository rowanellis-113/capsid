# Module Worker Showcase (`capsid/app-v3`, `v0.5.1`)

A zero-dependency, directly runnable **native Module Worker** (`capsid/app-v3`)
application exercising Capsid `v0.5.1`'s three-argument `fetch(request, env, ctx)`
runtime contract:

- Generation-stable, recursively frozen `env` combining plain `permissions.env`
  literals (`value`), secret-backed `valueFrom` entries (injected without
  authorizing the `capsid:env` module), explicit Binding `envName` aliases
  (`audit-log` → `env.AUDIT`), and raw hyphenated Binding IDs (`env["kv-store"]`).
- Per-request `ExecutionContext` (`ctx.waitUntil(promise)`) bounded by
  `request.tailTimeout`, keeping background Binding RPC and outbound `fetch()`
  work alive after the HTTP response has been sent, while isolating rejected
  tail promises from already-settled responses.
- Dual-branch `101 WebSocketPair + ctx.waitUntil(...)` owner split so an
  upgraded WebSocket stays open and interactive while an independent background
  tail task finishes and cleans up cleanly.

Read the normative specification in
[Native Module Worker Runtime](../../docs/design/runtime/module-worker-runtime.md)
and configuration details in
[Configure an application](../../docs/guides/configure-application.md).

> **Host-managed boundary vs local showcase:** Putting `bindings/`, `secrets/`,
> and `app/` side by side in this example folder is strictly for zero-friction
> local testing with `capsid-host --bindings-dir ... --secrets-dir ...`. In
> managed production (`capsid/host-v2`), `bindings/` and `secrets/` are
> installed and governed exclusively by the Host under `paths.bindings` and
> `paths.secrets`.
>
> **Showcase scope note:** `audit-log` computes a demonstration secret-prefixed
> SHA-256 digest (not RFC 2104 HMAC) strictly to prove that the Binding secret
> never leaks into User `env`, and stores entries in an in-memory `Map` scoped
> to the current Worker process (entries are cleared when the Worker or Host
> restarts).

## Directory layout

```text
examples/module-worker/
├── app/
│   ├── capsid.json          # capsid/app-v3 manifest (env, bindings envName, request.tailTimeout)
│   └── bundle.mjs           # export default { async fetch(request, env, ctx) { ... } }
├── bindings/
│   ├── audit-log/           # Trusted Binding mounted as env.AUDIT via bindings.audit-log.envName
│   │   ├── manifest.json    # capsid/binding-v1 (capsid:hashing, capsid:internal/core, capsid:utils)
│   │   └── index.js
│   └── kv-store/            # Trusted Binding mounted under its raw hyphenated ID: env["kv-store"]
│       ├── manifest.json    # capsid/binding-v1 (capsid:utils)
│       └── index.js
├── secrets/
│   ├── api-token            # Injected into env.API_TOKEN via permissions.env (no capsid:env module)
│   └── audit-secret         # Isolated inside audit-log Binding only (never exposed to User JS)
└── verify.py                # Zero-dependency Python 3 end-to-end verifier
```

## Run locally

Install Capsid `v0.5.1` (or build from source) so `capsid-host` and
`capsid-worker` are on your `PATH`.

> **Ownership note (Linux / WSL):** In local `--app-dir` mode, `capsid-host`
> verifies that `app/` and `app/capsid.json` are owned by your user (or `root`),
> `bindings/` is owned by your user (or `root`) and not group/world writable
> (`0022`), and `secrets/` contains regular UTF-8 files without symlinks (full
> `0022` mode checks across all paths apply in `--mode managed`). In WSL, copy
> `examples/module-worker` to a native Linux directory (for example
> `~/capsid-module-worker`) with `chmod -R go-w` before running.

```sh
capsid-host \
  --app-dir ./examples/module-worker/app \
  --bindings-dir ./examples/module-worker/bindings \
  --secrets-dir ./examples/module-worker/secrets \
  --listen 127.0.0.1:8080 \
  --ready-fd 1
```

In a second terminal, run the end-to-end verifier (which starts a local loopback
webhook receiver on `127.0.0.1:18109`, matching `capsid.json`'s
`permissions.fetch.allow`):

```sh
python3 ./examples/module-worker/verify.py --url http://127.0.0.1:8080
```

Or probe individual endpoints with `curl`:

```sh
curl -sS http://127.0.0.1:8080/
curl -sS http://127.0.0.1:8080/env
curl -sS http://127.0.0.1:8080/ctx
curl -sS -X POST http://127.0.0.1:8080/wait-until \
  -H 'Content-Type: application/json' \
  -d '{"id":"manual-1"}'
```

## Scenarios covered

| Route | Capabilities verified |
| --- | --- |
| `GET /` | Route overview and `navigator.userAgent` (`capsid-runtime`) |
| `GET /env` & `POST /env` | C++ bodyless fast path (`GET`), JS bodied slow path (`POST`), and concurrent overlapping `POST /env` isolation: `this === defaultExport`, generation-stable `env` identity (`env_1 === env_2`), recursive `Object.isFrozen` on `env` and mounted Bindings, plain `value` + secret `valueFrom` without `capsid:env` module grant, explicit `envName` (`env.AUDIT`) with exact demonstration SHA-256 verification, and raw hyphenated ID (`env["kv-store"]`) |
| `GET /ctx` | Per-request `ExecutionContext` (`ctx_1 !== ctx_2`), no global `ExecutionContext` constructor, frozen prototype with extensible instance, and fail-closed `TypeError` checks for missing argument, invalid receiver brand, and stale cross-request `ctx.waitUntil()` |
| `POST /wait-until` & `GET /wait-until/status` | Immediate `202 Accepted` response while `ctx.waitUntil(...)` completes delayed background `env.AUDIT.record(...)` (in-memory per-Worker record with exact demonstration SHA-256 digest) + outbound `fetch()` webhook within `request.tailTimeout`, plus isolation of a rejected background tail promise |
| `WS /ws-tail` | Dual-branch `101 WebSocketPair + ctx.waitUntil(...)` owner split: WebSocket echoes before and after an independent background tail task writes its in-memory `env.AUDIT` record with a unique per-run event ID and exact demonstration digest |
