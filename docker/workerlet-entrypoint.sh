#!/usr/bin/env bash
# Container entrypoint for ghcr.io/rowanellis-113/workerlet (WORKERLET_ENABLE_DEBUGGER=ON).
#
# By default, workerlet runs loopback-only with zero network relay (safe for
# Linux --network=host and ordinary bridge runs without exposed inspector ports).
#
# Opt-in bridge relay (for macOS / Windows Docker Desktop or an isolated Linux
# bridge container using `-p 127.0.0.1:9229:9229`):
#   Set `-e WORKERLET_CONTAINER_INSPECT_BRIDGE=1`.
#   The entrypoint verifies an isolated container veth interface (refusing host
#   networking), binds socat strictly to that container bridge IPv4 address,
#   forwards to workerlet's strict loopback listener (127.0.0.1 or [::1]),
#   and preserves Host/Origin anti-DNS-rebinding and anti-CSWSH checks.

set -euo pipefail

HOST_BIN="${WORKERLET_HOST_BIN:-/usr/local/bin/workerlet}"
SYS_NET_DIR="${WORKERLET_SYS_NET_DIR:-/sys/class/net}"

# Allow direct invocation of auxiliary binaries (`docker run ... workerlet-compile ...`),
# while keeping explicit `docker run ... workerlet ...` on the normal entrypoint path
# so WORKERLET_CONTAINER_INSPECT_BRIDGE validation and WORKERLET_HOST_BIN still apply.
if [[ $# -gt 0 ]]; then
    case "$1" in
        workerlet)
            shift
            ;;
        workerlet-core|workerlet-compile|sh|bash)
            exec "$@"
            ;;
    esac
fi

inspect_spec=""
args=("$@")
for ((i = 0; i < ${#args[@]}; i++)); do
    case "${args[$i]}" in
        --)
            break
            ;;
        --inspect|--inspect-brk|--inspect-wait)
            if ((i + 1 < ${#args[@]})); then
                inspect_spec="${args[$((i + 1))]}"
                i=$((i + 1))
            fi
            ;;
        --inspect=*|--inspect-brk=*|--inspect-wait=*)
            inspect_spec="${args[$i]#*=}"
            ;;
    esac
done

bridge_mode="${WORKERLET_CONTAINER_INSPECT_BRIDGE:-0}"
case "${bridge_mode}" in
    0|1) ;;
    *)
        echo "[workerlet-container] invalid WORKERLET_CONTAINER_INSPECT_BRIDGE=${bridge_mode} (expected 0 or 1)" >&2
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
    # Let workerlet itself emit the canonical validation error for malformed specs.
    exec "${HOST_BIN}" "$@"
fi

if [[ "${inspect_port}" == "0" ]]; then
    echo "[workerlet-container] WORKERLET_CONTAINER_INSPECT_BRIDGE=1 requires an explicit non-zero inspector port (port 0 is ephemeral and cannot be pre-published)" >&2
    exit 2
fi

# Verify an isolated single-interface container veth network namespace:
#   1. Exactly one non-loopback global IPv4 interface exists (rejecting
#      multi-homed / host network namespaces).
#   2. Netlink link details (`ip -o -d link show dev <iface>`) report kernel
#      kind `veth` (rejecting physical NICs, 802.1Q VLANs, macvlan, bond,
#      bridge, and tunnel devices).
#   3. Sysfs confirms `ifindex != iflink`, no stacked `lower_*` parent
#      interface, and no `DEVTYPE=vlan` / `/proc/net/vlan/<iface>`.
select_container_veth_ip() {
    if ! command -v ip >/dev/null 2>&1; then
        return 1
    fi
    local line iface cidr ip_addr ifindex iflink link_detail
    local global_count=0
    local candidate_iface=""
    local candidate_ip=""
    while IFS= read -r line; do
        # Expected `ip -4 -o addr show scope global` columns:
        #   2: eth0    inet 172.17.0.2/16 ...
        iface="$(printf '%s\n' "${line}" | awk '{print $2}')"
        cidr="$(printf '%s\n' "${line}" | awk '{print $4}')"
        ip_addr="${cidr%%/*}"
        if [[ -z "${iface}" || -z "${ip_addr}" || "${ip_addr}" == "127.0.0.1" ]]; then
            continue
        fi
        global_count=$((global_count + 1))
        candidate_iface="${iface}"
        candidate_ip="${ip_addr}"
    done < <(ip -4 -o addr show scope global 2>/dev/null || true)

    # Refuse multi-interface namespaces where isolation cannot be proven.
    if [[ "${global_count}" -ne 1 ]]; then
        return 1
    fi

    # Kernel Netlink kind must be `veth` (rejects physical NICs, VLANs, macvlan, etc.).
    link_detail="$(ip -o -d link show dev "${candidate_iface}" 2>/dev/null || true)"
    if [[ ! "${link_detail}" =~ (^|[[:space:]])veth([[:space:]]|$) ]]; then
        return 1
    fi

    # Sysfs cross-check: veth peer lives in another namespace (ifindex != iflink),
    # has no in-namespace stacked lower_* device, and is not a VLAN device.
    if [[ ! -r "${SYS_NET_DIR}/${candidate_iface}/ifindex" || ! -r "${SYS_NET_DIR}/${candidate_iface}/iflink" ]]; then
        return 1
    fi
    ifindex="$(cat "${SYS_NET_DIR}/${candidate_iface}/ifindex" 2>/dev/null || true)"
    iflink="$(cat "${SYS_NET_DIR}/${candidate_iface}/iflink" 2>/dev/null || true)"
    if [[ -z "${ifindex}" || -z "${iflink}" || "${ifindex}" == "${iflink}" ]]; then
        return 1
    fi
    if compgen -G "${SYS_NET_DIR}/${candidate_iface}/lower_*" >/dev/null 2>&1; then
        return 1
    fi
    if [[ -r "${SYS_NET_DIR}/${candidate_iface}/uevent" ]] && grep -q '^DEVTYPE=vlan$' "${SYS_NET_DIR}/${candidate_iface}/uevent"; then
        return 1
    fi
    if [[ -e "/proc/net/vlan/${candidate_iface}" ]]; then
        return 1
    fi

    printf '%s\n' "${candidate_ip}"
    return 0
}

bridge_ip="$(select_container_veth_ip || true)"
if [[ -z "${bridge_ip}" ]]; then
    echo "[workerlet-container] WORKERLET_CONTAINER_INSPECT_BRIDGE=1 refused: no isolated container bridge (veth) interface detected (host networking or unsupported network namespace). Under --network=host, omit WORKERLET_CONTAINER_INSPECT_BRIDGE and connect directly to loopback 127.0.0.1:${inspect_port}." >&2
    exit 2
fi

if ! command -v socat >/dev/null 2>&1; then
    echo "[workerlet-container] WORKERLET_CONTAINER_INSPECT_BRIDGE=1 requires socat inside the container" >&2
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
      "${socat_dest}" >/dev/null &
relay_pid="$!"
sleep 0.05
if ! kill -0 "${relay_pid}" 2>/dev/null; then
    relay_rc=0
    wait "${relay_pid}" 2>/dev/null || relay_rc=$?
    relay_pid=""
    echo "[workerlet-container] failed to start socat CDP bridge relay on ${bridge_ip}:${inspect_port} -> ${socat_dest} (exit ${relay_rc:-1})" >&2
    exit 2
fi
echo "[workerlet-container] opt-in CDP bridge relay active: ${bridge_ip}:${inspect_port} -> ${socat_dest} (isolate this container on its own bridge and publish host port on loopback only: -p 127.0.0.1:${inspect_port}:${inspect_port})" >&2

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
