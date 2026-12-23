# Call a trusted Binding

This app calls `env.VAULT` and `env.TELEMETRY` in separate Binding runtimes.
It exercises ordinary method calls, cancellation, streams and remote objects.

## Run locally

From the repository root, start a matching [Host and worker](../../docs/guides/build-from-source.md)
with the sample app, packages and test secrets.

```sh
capsid-host \
  --app-dir ./examples/binding-rpc-v2/app \
  --bindings-dir ./examples/binding-rpc-v2/bindings \
  --secrets-dir ./examples/binding-rpc-v2/secrets \
  --listen 127.0.0.1:8080 \
  --ready-fd 1
```

In a second terminal, run the end-to-end verifier against every route:

```sh
python3 ./examples/binding-rpc-v2/verify.py --url http://127.0.0.1:8080
```

Or probe individual routes with `curl`:

```sh
curl -sS http://127.0.0.1:8080/m4a/fair-scheduling
curl -sS http://127.0.0.1:8080/m4b/stream-passthrough
curl -sS http://127.0.0.1:8080/m4c/http-proxies
curl -sS http://127.0.0.1:8080/m4d/rpc-target
```

On Linux and WSL use a directory you own. Keep the packages free of group
and world write permissions. Use regular files for the example secrets.
In managed mode the operator installs packages and secrets separately.
Only the application directory is deployed through the Admin API.

## Routes

| GET endpoint | What to check |
| --- | --- |
| `/` | List the routes. |
| `/m4a/fair-scheduling` | Both Bindings make progress. |
| `/m4a/errors` and `/m4a/options` | Remote error types, abort reasons and per-call deadlines |
| `/m4a/quotas` | Release queued bytes and remote handle capacity. |
| `/m4b/readable-stream` and `/m4b/writable-stream` | Transfer bytes in both directions with backpressure. |
| `/m4b/stream-passthrough` | Stream NDJSON to the client. |
| `/m4c/http-proxies` and `/m4c/proxy-response` | Transfer HTTP bodies, headers and abort signals. |
| `/m4d/rpc-target` | Call a stateful object and dispose of its handle. |
| `/m4d/fencing-hold` and `/m4d/fencing-steal` | Reject cross-request access to streams and handles. |
| `/m4d/request-end-leak` and `/m4d/request-end-verify` | Release handles when the owner request ends. |

[Write a Binding](../../docs/guides/use-binding-rpc-v2.md) ·
[RPC design](../../docs/design/bindings/rpc-v2.md)
