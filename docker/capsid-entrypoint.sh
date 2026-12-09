#!/usr/bin/env bash
# Container entrypoint for ghcr.io/rowanellis-113/capsid (CAPSID_ENABLE_DEBUGGER=ON).
#
# Preserves capsid-host's strict loopback-only CDP binding (127.0.0.1:<port>)
# and Host/Origin anti-DNS-rebinding/anti-CSWSH checks while allowing host
# Chrome DevTools or VS Code to connect over Docker bridge port publishing
# (`-p 127.0.0.1:9229:9229`) on Linux, macOS, and Windows Docker Desktop.

set -euo pipefail

# Allow direct invocation of auxiliary binaries (`docker run ... capsid-bytecode-compile ...`).
if [[ $# -gt 0 ]]; then
    case "$1" in
        capsid-host|capsid-worker|capsid-bytecode-compile|sh|bash)
            exec "$@"
            ;;
    esac
fi

inspect_spec=""
args=("$@")
for ((i = 0; i < ${#args[@]}; i++)); do
    case "${args[$i]}" in
        --inspect|--inspect-brk|--inspect-wait)
            if ((i + 1 < ${#args[@]})); then
                inspect_spec="${args[$((i + 1))]}"
            fi
            ;;
    esac
done

relay_pid=""
cleanup() {
    if [[ -n "${relay_pid}" ]]; then
        kill "${relay_pid}" 2>/dev/null || true
        wait "${relay_pid}" 2>/dev/null || true
    fi
}
trap cleanup EXIT INT TERM

if [[ -n "${inspect_spec}" && "${CAPSID_CONTAINER_INSPECT_BRIDGE:-1}" != "0" ]]; then
    inspect_port=""
    if [[ "${inspect_spec}" == "on" ]]; then
        inspect_port="9229"
    elif [[ "${inspect_spec}" =~ :([0-9]+)$ ]]; then
        inspect_port="${BASH_REMATCH[1]}"
    fi

    # Detect container bridge IPv4 address (non-loopback) so socat binds only
    # the bridge interface and never collides with capsid-host on 127.0.0.1:<port>.
    bridge_ip=""
    if command -v ip >/dev/null 2>&1; then
        bridge_ip="$(ip -4 -o addr show scope global 2>/dev/null | awk '{print $4}' | cut -d/ -f1 | head -n 1 || true)"
    fi
    if [[ -n "${inspect_port}" && "${inspect_port}" != "0" && -n "${bridge_ip}" && "${bridge_ip}" != "127.0.0.1" ]]; then
        if command -v socat >/dev/null 2>&1; then
            socat "TCP-LISTEN:${inspect_port},bind=${bridge_ip},reuseaddr,fork" \
                  "TCP:127.0.0.1:${inspect_port}" >/dev/null 2>&1 &
            relay_pid="$!"
            echo "[capsid-container] CDP bridge relay active: ${bridge_ip}:${inspect_port} -> 127.0.0.1:${inspect_port} (publish host port on loopback only: -p 127.0.0.1:${inspect_port}:${inspect_port})" >&2
        fi
    fi
fi

if [[ -n "${relay_pid}" ]]; then
    /usr/local/bin/capsid-host "$@" &
    host_pid="$!"
    set +e
    wait "${host_pid}"
    rc=$?
    set -e
    exit "${rc}"
fi

exec /usr/local/bin/capsid-host "$@"
