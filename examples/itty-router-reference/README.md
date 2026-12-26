# Run itty-router 5.0.24

The build produces AutoRouter, Router and IttyRouter bundles. This example
runs AutoRouter. The other two use the same request handlers.

## Build and serve

Run these shell commands from the repository root. The root lockfile
provides esbuild. The example has its own framework lockfile.

```sh
npm ci --ignore-scripts
cd examples/itty-router-reference
npm ci --ignore-scripts

app=$(mktemp -d)
npm run build
cp "dist/autorouter.mjs" "$app/bundle.mjs"

cat > "$app/workerlet.json" <<'JSON'
{
  "apiVersion": "workerlet/app-v4",
  "entry": "bundle.mjs"
}
JSON

workerlet --app-dir "$app" --listen 127.0.0.1:8080 --ready-fd 1
```

In another terminal, run `curl -fsS http://127.0.0.1:8080/entry`.
Expect `itty-entry-ok`. Stop the Host with Ctrl+C.

[itty-router test coverage](../../docs/reference/frameworks/itty-router.md) ·
[Build workerlet](../../docs/guides/build-from-source.md)
