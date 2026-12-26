# Run H3 2.1.2

The build produces seven bundles. Use the default entry below to run the
app. The other entries cover export forms, malformed URLs and debugging.

## Build and serve

Run these shell commands from the repository root. The root lockfile
provides esbuild. The example has its own framework lockfile.

```sh
npm ci --ignore-scripts
cd examples/h3-v2-reference
npm ci --ignore-scripts

app=$(mktemp -d)
npm run build
cp "dist/default-app.mjs" "$app/bundle.mjs"

cat > "$app/workerlet.json" <<'JSON'
{
  "apiVersion": "workerlet/app-v4",
  "entry": "bundle.mjs"
}
JSON

workerlet --app-dir "$app" --listen 127.0.0.1:8080 --ready-fd 1
```

In another terminal, run `curl -fsS http://127.0.0.1:8080/entry`.
Expect `h3-entry-ok`. Stop the Host with Ctrl+C.

[H3 test coverage](../../docs/reference/frameworks/h3-v2.md) ·
[Build workerlet](../../docs/guides/build-from-source.md)
