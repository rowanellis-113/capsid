Save `capsid.json` beside `bundle.mjs`.# Getting started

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

Save the following as UTF-8 `bundle.mjs` in a directory you own. In WSL,
prefer your Linux home directory. A Windows mount may report a different owner.

```js
export default {
  fetch(request, env) {
    return Response.json({
      message: 'hello from Capsid',
      path: new URL(request.url).pathname,
      env: env.APP_ENV ?? 'local',
    });
  },
};
```

This module runs as written. If your app imports npm packages,
[bundle them first](../reference/frameworks/README.md).

## Run the local Host

Save `capsid.json` beside `bundle.mjs`.

```json
{
  "apiVersion": "capsid/app-v3"
}
```

Put the matching `capsid-host` and `capsid-worker` binaries on `PATH`.
Start the Host from the directory containing both files.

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

The SDK archives ship with the inspector disabled. For a local debugging
session, stop the previous Host and start the Docker image from your app
directory. Keep the bridge private and publish both ports on loopback.

```sh
# Dedicated bridge (Linux or macOS/Windows Docker Desktop; omit -u on Windows PowerShell/CMD)
docker network create capsid-dev 2>/dev/null || true
docker run --rm -it --network capsid-dev -u "$(id -u):$(id -g)" \
  -e CAPSID_CONTAINER_INSPECT_BRIDGE=1 \
  -p 127.0.0.1:8080:8080 -p 127.0.0.1:9229:9229 \
  -v "$PWD:/app:ro" ghcr.io/rowanellis-113/capsid:latest \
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

- [Set permissions and timeouts](configure-application.md) or [deploy on Linux](../reference/host-configuration.md#startup-and-operations).
- [Use Node.js modules](use-nodejs-compat.md) or [bundle a framework app](../reference/frameworks/README.md).
- Try [background tasks](../../examples/module-worker/README.md), [Bindings](use-binding-rpc-v2.md) or [WebSockets](use-websockets.md).
- [Embed the runtime in C/C++](../reference/embedding-api.md).
