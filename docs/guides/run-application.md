# Getting started

Run a Fetch handler on loopback with Capsid v0.7. Choose a local setup.

- [Build the Host and worker](build-from-source.md) from the same checkout.
- [Install on Linux or macOS](install-packages.md#install-on-linux-or-macos) or
  [install on Windows](install-packages.md#install-on-windows).
- Use the [Docker image](install-packages.md#official-container-images-ghcr-ubuntu-2204-amd64--arm64)
  for Chrome DevTools on `linux/amd64` or `linux/arm64`.

Run `capsid-host --version` to check the installation. For untrusted
workloads, see the [Linux strict sandbox](../reference/security/linux-sandbox.md)
and [security policy](../../SECURITY.md).

## Create the handler

Create a working directory owned by the account that will run the Host, then
save this as UTF-8 `bundle.mjs`. The Host checks configuration ownership and permissions. In WSL, use your Linux home or another
private native-Linux directory: a Windows-mounted file can have a different
reported owner. Do not disable the checks or change unrelated files' ownership.

```js
export default {
  fetch(request, env, ctx) {
    ctx?.waitUntil?.(Promise.resolve());
    return Response.json({
      message: 'hello from Capsid',
      path: new URL(request.url).pathname,
      env: env?.APP_ENV ?? 'local',
    });
  },
};
```

This is already a self-contained ESM: it needs no package installation or
bundling step. Applications with dependencies must be bundled ahead of time;
see the [framework guides](../reference/frameworks/README.md).

## Run the local Host

Put `bundle.mjs` and this UTF-8 `capsid.json` in the same directory (`capsid/app-v3` native Module Worker; legacy `capsid/app-v2` single-argument manifests also remain supported):

```json
{
  "apiVersion": "capsid/app-v3"
}
```

Ensure `capsid-host` and `capsid-worker` from the same install/build are on your PATH (for example `$HOME/.local/bin` after running `install.sh`). From the directory containing the two application files, start the local Host on Linux, macOS or Windows:

```sh
capsid-host --app-dir . --listen 127.0.0.1:8080 --ready-fd 1
```

After the Host prints a `capsid-host-ready-v1` record, request the application root in a second terminal:

```sh
curl http://127.0.0.1:8080/
```

Use `curl.exe` in Windows PowerShell. Expect `{"message":"hello from Capsid","path":"/","env":"local"}`. Stop the Host with Ctrl+C.

## Configure the app and Host

Keep `capsid.json` beside the bundle. For a local timeout, add
`"request": {"timeout": "5s"}` to that manifest. To restrict what an app can
request, supply a separate Host policy with `--host-config`.

[Run the two-file configuration example](configure-application.md#run-the-example)
or [deploy a versioned app on Linux](../reference/host-configuration.md#startup-and-operations).

## Enable the strict sandbox

Stop the previous Host, then run this command from the application directory on Linux, macOS or Windows.

```sh
capsid-host --app-dir . --listen 127.0.0.1:8080 --strict-sandbox on --ready-fd 1
```

The local Host defaults to strict mode off. With strict mode on, startup
requires the [sandbox features for your OS](../reference/platform-support.md#strict-sandbox).
Once the Host reports ready, repeat the request above. If startup fails,
check the platform prerequisites and the Host and worker versions.

You can add `--compat-flag nodejs_compat` to run a
[Node.js-compatible application](use-nodejs-compat.md). The flag changes
the JavaScript APIs available to the application. The same sandbox and
permission rules still apply.

For multi-tenant production hosting, use the Linux managed Host. The Docker
debugging example below deliberately disables strict mode for trusted code.

## Debug with Chrome DevTools (`ghcr.io/rowanellis-113/capsid`)

Official release archives compile with `CAPSID_ENABLE_DEBUGGER=OFF` for
production safety. To attach Chrome DevTools (`chrome://inspect`) or VS Code
without compiling Capsid from source, run the official Ubuntu 22.04 multi-arch
(`linux/amd64`, `linux/arm64`) GHCR image built with `CAPSID_ENABLE_DEBUGGER=ON`:

```sh
# Dedicated bridge (Linux or macOS/Windows Docker Desktop; omit -u on Windows PowerShell/CMD)
docker network create capsid-dev 2>/dev/null || true
docker run --rm -it --network capsid-dev -u "$(id -u):$(id -g)" \
  -e CAPSID_CONTAINER_INSPECT_BRIDGE=1 \
  -p 127.0.0.1:8080:8080 -p 127.0.0.1:9229:9229 \
  -v "$PWD:/app:ro" \
  ghcr.io/rowanellis-113/capsid:latest \
  --app-dir /app --listen 0.0.0.0:8080 --strict-sandbox off --inspect-brk on
```

Then open `chrome://inspect` in Chrome/Edge and attach to `127.0.0.1:9229`.
On Linux with `--network=host`, omit `CAPSID_CONTAINER_INSPECT_BRIDGE` so
`capsid-host` stays strictly loopback-only with no relay. When opting in to
`CAPSID_CONTAINER_INSPECT_BRIDGE=1`, isolate the container on a dedicated bridge
without untrusted peer containers and bind port `9229` strictly to `127.0.0.1`
on the host; see
[Single-Worker Developer CDP Debugger](../design/debugger/single-worker-cdp.md)
for all `--inspect*` flags and Binding target options.

## Troubleshooting

| Symptom | Check |
| --- | --- |
| `missing --...` | In managed mode, supply both `--host-config` and `--worker`. |
| `--ready-fd is not an open descriptor` | The chosen descriptor must be inherited and open. The interactive example uses stdout, descriptor 1. |
| Listener bind failure | Confirm the address is loopback and the port is free; stop only processes you own. |
| Import or outbound Fetch denied | Add the narrow request to `capsid.json`; do not broaden policy or disable security checks to hide a failure. |
| Symbolic link or reparse point | Pass the real directory to `--app-dir`. Place regular files directly in it for `capsid.json` and the bundle. Use regular files for Host configuration and local secrets as well. |
| Must be owned by the current user or root | On Linux and macOS, check the owner of the application directory and files. For a container bind mount, match the container user to the file owner on the host. |
| Strict sandbox unavailable | Check [native controls](../reference/platform-support.md#strict-sandbox) and use a matching Host and worker. Keep strict mode enabled for any deployment that requires isolation. |
| Bytecode compatibility rejection | Use artifacts and compiler from the matching build; do not bypass identity checks. |

## Next Steps

- [Application configuration](configure-application.md): modules, egress, bindings, resources and
  entry points.
- [Module Worker showcase (`capsid/app-v3`)](../../examples/module-worker/README.md):
  native three-argument `fetch(request, env, ctx)`, frozen `env`
  injection (`value`, `valueFrom` secrets, `bindings.<id>.envName`),
  `ctx.waitUntil()` background tails, and dual-branch `101 WebSocket + waitUntil`.
- [Use Binding RPC v2](use-binding-rpc-v2.md) and the runnable
  [Binding RPC v2 showcase](../../examples/binding-rpc-v2/README.md): isolated
  dual-runtime RPC via `env.VAULT`/`env.TELEMETRY`, credit-based stream proxies,
  `Request`/`Response` proxies, and `RpcTarget` handles.
- [Use WebSockets (`FetchRPC v4`)](use-websockets.md) and the runnable
  [WebSocket showcase](../../examples/websocket-showcase/README.md): inbound
  `WebSocketPair`, `allowHalfOpen`, outbound `ws`/`wss`, and Upgrade fallback.
- [All examples](../../examples/README.md): index of runnable showcases, snippets,
  framework reference apps, and C11 SDK embedding.
- [Host modes and options](../reference/host-configuration.md) for local packages and Linux managed deployment.
- [Framework guides](../reference/frameworks/README.md): bundling TypeScript or
  npm dependencies (e.g. with `esbuild`) into a self-contained ESM.
- [Host integration](../reference/embedding-api.md): embedding the C/C++ runtime.
- [Testing guide](run-tests.md): what a local smoke test does—and does not—prove.
