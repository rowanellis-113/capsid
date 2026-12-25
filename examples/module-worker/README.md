# Run a Module Worker

Try `fetch(request, env, ctx)` with environment values, two Bindings,
a background task and a WebSocket. The app needs no npm dependencies.

## Run locally

From the repository root, start a matching [Host and worker](../../docs/guides/build-from-source.md).
On Linux and WSL use a directory you own. The Binding registry must
exclude group and world writes. Keep the example secrets in regular files.

```sh
workerlet \
  --app-dir ./examples/module-worker/app \
  --bindings-dir ./examples/module-worker/bindings \
  --secrets-dir ./examples/module-worker/secrets \
  --listen 127.0.0.1:8080 \
  --ready-fd 1
```

In a second terminal, run the end-to-end verifier (which starts a local loopback
webhook receiver on `127.0.0.1:18109`, matching `workerlet.json`'s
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

## What to check

| Route | Expected behavior |
| --- | --- |
| `GET /` | Lists routes and the `workerlet-runtime` user agent. |
| `GET /env` and `POST /env` | Requests share a frozen `env`. Bindings are available as `env.AUDIT` and `env["kv-store"]`. |
| `GET /ctx` | Each request gets a new context. A stale context cannot register work. |
| `POST /wait-until` | Returns 202 before the audit and webhook tasks finish. |
| `GET /wait-until/status` | Reports the in-memory audit result. |
| `WS /ws-tail` | Echo continues while the separate background task finishes. |

The sample keeps audit records in memory. Restarting the worker clears
them. Its demonstration digest only checks that the Binding keeps its
secret private. In managed mode, the Host operator installs the Bindings
and secrets separately.

[Runtime design](../../docs/design/runtime/module-worker-runtime.md) ·
[Configuration](../../docs/guides/configure-application.md)
