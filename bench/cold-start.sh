#!/usr/bin/env bash
# Owned cold-start controller; observation runs cannot qualify publication.
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
exec "${WORKERLET_BENCH_PYTHON:-python3}" -B "$SCRIPT_DIR/cold-start.py" "$@"
