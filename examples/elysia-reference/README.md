# Run Elysia 1.4.34

The reference uses AOT, so the app needs dynamic JavaScript evaluation.
The tested routes use the browser build of nanoid and leave the conditional
`file-type` import unused.

## Build and serve

Run these shell commands from the repository root. The root lockfile
provides esbuild. The example has its own framework lockfile.

```sh
npm ci --ignore-scripts
cd examples/elysia-reference
npm ci --ignore-scripts

app=$(mktemp -d)
../../node_modules/.bin/esbuild src/entry-default.js \
  --bundle --format=esm --platform=neutral --target=esnext \
  --minify --keep-names --tree-shaking=true \
  --main-fields=main,module --external:file-type \
  --alias:nanoid=./node_modules/nanoid/index.browser.js \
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
Expect `elysia-entry-ok`. Stop the Host with Ctrl+C.

[Elysia test coverage](../../docs/reference/frameworks/elysia.md) ·
[Build workerlet](../../docs/guides/build-from-source.md)
