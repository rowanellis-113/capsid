# Run Hono 5.0.5

This example bundles the default export. The suite also covers a named
handler and an object with a `fetch` method.

## Build and serve

Run these shell commands from the repository root. The root lockfile
provides esbuild. The example has its own framework lockfile.

```sh
npm ci --ignore-scripts
cd examples/hono-reference
npm ci --ignore-scripts

app=$(mktemp -d)
../../node_modules/.bin/esbuild src/entry-default.js \
  --bundle --format=esm --platform=neutral --target=esnext \
  --outfile="$app/bundle.mjs"

cat > "$app/workerlet.json" <<'JSON'
{
  "apiVersion": "workerlet/app-v4",
  "entry": "bundle.mjs"
}
JSON

workerlet --app-dir "$app" --listen 127.0.0.1:8080 --ready-fd 1
```

In another terminal, run `curl -fsS http://127.0.0.1:8080/entry`.
Expect `hono-entry-ok`. Stop the Host with Ctrl+C.

[Hono test coverage](../../docs/reference/frameworks/hono.md) ·
[Build workerlet](../../docs/guides/build-from-source.md)
