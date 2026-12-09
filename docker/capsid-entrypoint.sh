#!/usr/bin/env bash
# Container entrypoint for ghcr.io/rowanellis-113/capsid (CAPSID_ENABLE_DEBUGGER=ON).
#
# By default, capsid-host runs loopback-only with zero network relay (safe for
# Linux --network=host and ordinary bridge runs without exposed inspector ports).
#
# Opt-in bridge relay (for macOS / Windows Docker Desktop or an isolated Linux
# bridge container using `-p 127.0.0.1:9229:9229`):
#   Set `-e CAPSID_CONTAINER_INSPECT_BRIDGE=1`.
#   The entrypoint verifies an isolated container veth interface (refusing host
#   networking), binds socat strictly to that container bridge IPv4 address,
#   forwards to capsid-host's strict loopback listener (127.0.0.1 or [::1]),
#   and preserves Host/Origin anti-DNS-rebinding and anti-CSWSH checks.

set -euo pipefail

HOST_BIN="${CAPSID_HOST_BIN:-/usr/local/bin/capsid-host}"
SYS_NET_DIR="${CAPSID_SYS_NET_DIR:-/sys/class/net}"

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

bridge_mode="${CAPSID_CONTAINER_INSPECT_BRIDGE:-0}"
case "${bridge_mode}" in
    0|1) ;;
    *)
        echo "[capsid-container] invalid CAPSID_CONTAINER_INSPECT_BRIDGE=${bridge_mode} (expected 0 or 1)" >&2
        exit 2
        ;;
esac

if [[ -z "${inspect_spec}" || "${bridge_mode}" == "0" ]]; then
    exec "${HOST_BIN}" "$@"
fi

# Parse loopback endpoint (matching src/host/inspector_service.cc).
target_family=""
inspect_port=""
inspect_lower="$(printf '%s' "${inspect_spec}" | tr '[:upper:]' '[:lower:]')"
if [[ "${inspect_lower}" == "on" ]]; then
    target_family="4"
    inspect_port="9229"
elif [[ "${inspect_spec}" =~ ^\[::1\]:([0-9]+)$ ]]; then
    target_family="6"
    inspect_port="${BASH_REMATCH[1]}"
elif [[ "${inspect_lower}" =~ ^(127\.0\.0\.1|localhost):([0-9]+)$ ]]; then
    target_family="4"
    inspect_port="${BASH_REMATCH[2]}"
else
    # Let capsid-host itself emit the canonical validation error for malformed specs.
    exec "${HOST_BIN}" "$@"
fi

if [[ "${inspect_port}" == "0" ]]; then
    echo "[capsid-container] CAPSID_CONTAINER_INSPECT_BRIDGE=1 requires an explicit non-zero inspector port (port 0 is ephemeral and cannot be pre-published)" >&2
    exit 2
fi

# Verify isolated container veth networking (iflink != ifindex on Linux veth
# pairs; physical host NICs in --network=host have iflink == ifindex).
select_container_veth_ip() {
    if ! command -v ip >/dev/null 2>&1; then
        return 1
    fi
    local line iface cidr ip_addr ifindex iflink
    while IFS= read -r line; do
        # Expected `ip -4 -o addr show scope global` columns:
        #   2: eth0    inet 172.17.0.2/16 ...
        iface="$(printf '%s\n' "${line}" | awk '{print $2}')"
        cidr="$(printf '%s\n' "${line}" | awk '{print $4}')"
        ip_addr="${cidr%%/*}"
        if [[ -z "${iface}" || -z "${ip_addr}" || "${ip_addr}" == "127.0.0.1" ]]; then
            continue
        fi
        if [[ -r "${SYS_NET_DIR}/${iface}/ifindex" && -r "${SYS_NET_DIR}/${iface}/iflink" ]]; then
            ifindex="$(cat "${SYS_NET_DIR}/${iface}/ifindex" 2>/dev/null || true)"
            iflink="$(cat "${SYS_NET_DIR}/${iface}/iflink" 2>/dev/null || true)"
            if [[ -n "${ifindex}" && -n "${iflink}" && "${ifindex}" != "${iflink}" ]]; then
                printf '%s\n' "${ip_addr}"
                return 0
            fi
        fi
    done < <(ip -4 -o addr show scope global 2>/dev/null || true)
    return 1
}

bridge_ip="$(select_container_veth_ip || true)"
if [[ -z "${bridge_ip}" ]]; then
    echo "[capsid-container] CAPSID_CONTAINER_INSPECT_BRIDGE=1 refused: no isolated container bridge (veth) interface detected (host networking or unsupported network namespace). Under --network=host, omit CAPSID_CONTAINER_INSPECT_BRIDGE and connect directly to loopback 127.0.0.1:${inspect_port}." >&2
    exit 2
fi

if ! command -v socat >/dev/null 2>&1; then
    echo "[capsid-container] CAPSID_CONTAINER_INSPECT_BRIDGE=1 requires socat inside the container" >&2
    exit 2
fi

if [[ "${target_family}" == "6" ]]; then
    socat_dest="TCP6:[::1]:${inspect_port}"
else
    socat_dest="TCP4:127.0.0.1:${inspect_port}"
fi

relay_pid=""
host_pid=""

cleanup() {
    if [[ -n "${relay_pid}" ]]; then
        kill "${relay_pid}" 2>/dev/null || true
        wait "${relay_pid}" 2>/dev/null || true
    fi
}

forward_signal() {
    local sig="$1"
    if [[ -n "${host_pid}" ]]; then
        kill "-${sig}" "${host_pid}" 2>/dev/null || true
    fi
}

trap cleanup EXIT
trap 'forward_signal TERM' TERM
trap 'forward_signal INT' INT

socat "TCP4-LISTEN:${inspect_port},bind=${bridge_ip},reuseaddr,fork" \
      "${socat_dest}" >/dev/null 2>&1 &
relay_pid="$!"
echo "[capsid-container] opt-in CDP bridge relay active: ${bridge_ip}:${inspect_port} -> ${socat_dest} (isolate this container on its own bridge and publish host port on loopback only: -p 127.0.0.1:${inspect_port}:${inspect_port})" >&2

"${HOST_BIN}" "$@" &
host_pid="$!"

rc=0
while true; do
    set +e
    wait "${host_pid}"
    rc=$?
    set -e
    if kill -0 "${host_pid}" 2>/dev/null; then
        continue
    fi
    break
done
exit "${rc}"
