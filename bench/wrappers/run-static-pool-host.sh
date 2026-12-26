#!/usr/bin/env bash
# Benchmarks-only static-pool wrapper (NOT a managed production path). Same
# WORKERLET_BENCH_* contract as run-host.sh, plus WORKERLET_BENCH_WORKERS for the
# fixed pool size (1/2/4/6/8): materializes an isomorphic local app dir +
# host-v2 config and execs workerlet with --workers "$workers".
set -euo pipefail

identity_out="${WORKERLET_BENCH_IDENTITY_OUT:-}"
if [ -n "$identity_out" ]; then
    bundle_sha="$(sha256sum "${WORKERLET_BENCH_BUNDLE:?}" | cut -d' ' -f1)"
    worker_sha="$(sha256sum "${WORKERLET_BENCH_WORKER:?}" | cut -d' ' -f1)"
    printf '{"bundle_sha256":"%s","worker_sha256":"%s"}\n' \
        "$bundle_sha" "$worker_sha" >"$identity_out"
fi

workers="${WORKERLET_BENCH_WORKERS:-1}"
case "$workers" in
1|2|4|6|8) ;;
*) echo "run-static-pool-host: WORKERLET_BENCH_WORKERS must be 1, 2, 4, 6 or 8 (got $workers)" >&2; exit 2 ;;
esac

workdir="$(mktemp -d "${TMPDIR:-/tmp}/workerlet-bench-pool.XXXXXX")"
mkdir -p "$workdir/apps" "$workdir/state" "$workdir/secrets"
chmod 700 "$workdir" "$workdir/apps" "$workdir/state" "$workdir/secrets"
cp "${WORKERLET_BENCH_BUNDLE:?}" "$workdir/bundle.mjs"

timeout_ms="${WORKERLET_BENCH_TIMEOUT_MS:-10000}"
authority="${WORKERLET_BENCH_PUBLIC_AUTHORITY:-public.example}"
listen="${WORKERLET_BENCH_LISTEN:-127.0.0.1:0}"

cat >"$workdir/workerlet.json" <<EOF
{
  "apiVersion": "workerlet/app-v2",
  "entry": "bundle.mjs",
  "pool": { "workers": $workers },
  "request": { "timeout": "${timeout_ms}ms" }
}
EOF

cat >"$workdir/host.json" <<EOF
{
  "apiVersion": "workerlet/host-v2",
  "paths": {
    "applications": "$workdir/apps",
    "state": "$workdir/state",
    "secrets": "$workdir/secrets/{application}"
  },
  "admin": { "unix": "$workdir/admin.sock" },
  "capacity": { "workersTotal": $workers },
  "maximums": { "request": { "timeout": "3600s" }, "pool": { "workers": $workers } },
  "listeners": [
    {
      "name": "public",
      "tcp": "$listen",
      "publicOrigin": "http://$authority",
      "routing": { "mode": "path" }
    }
  ]
}
EOF

export WORKERLET_INITIAL_STREAM_WINDOW="${WORKERLET_BENCH_WINDOW:-1024}"

exec "${WORKERLET_BENCH_HOST_BIN:?}" \
    --app-dir "$workdir" \
    --app "${WORKERLET_BENCH_APPLICATION:-orders}" \
    --host-config "$workdir/host.json" \
    --listen "$listen" \
    --worker "${WORKERLET_BENCH_WORKER:?}" \
    --workers "$workers" \
    --strict-sandbox off \
    --ready-fd "${WORKERLET_BENCH_READY_FD:-3}"
