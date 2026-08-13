#!/usr/bin/env bash

set -euo pipefail

TapName="${1:-tinyvmm0}"
HostCidr="${HOST_CIDR:-192.168.100.1/24}"
GuestCidr="${GUEST_CIDR:-192.168.100.2/24}"
IperfPort="${IPERF_PORT:-5201}"
TestSeconds="${TEST_SECONDS:-300}"
ParallelStreams="${PARALLEL_STREAMS:-4}"
HostIp="${HostCidr%/*}"

if [[ "$TapName" == "-h" || "$TapName" == "--help" ]]; then
    printf 'usage: %s [tap-name]\n' "$0"
    printf 'environment: HOST_CIDR GUEST_CIDR IPERF_PORT TEST_SECONDS PARALLEL_STREAMS\n'
    exit 0
fi

if [[ ! "$TapName" =~ ^[a-zA-Z0-9_.-]+$ ]] || (( ${#TapName} > 15 )); then
    printf 'invalid TAP name: %s\n' "$TapName" >&2
    exit 1
fi

for command in ip iperf3 tcpdump; do
    if ! command -v "$command" >/dev/null 2>&1; then
        printf 'missing required command: %s\n' "$command" >&2
        exit 1
    fi
done

if (( EUID == 0 )); then
    Sudo=()
    TapOwner="${SUDO_USER:-root}"
else
    if ! command -v sudo >/dev/null 2>&1; then
        printf 'sudo is required when not running as root\n' >&2
        exit 1
    fi
    Sudo=(sudo)
    TapOwner="$(id -un)"
fi

if ip link show dev "$TapName" >/dev/null 2>&1; then
    printf 'network interface already exists: %s\n' "$TapName" >&2
    exit 1
fi

ServerPid=""
TapCreated=false

cleanup()
{
    if [[ -n "$ServerPid" ]] && kill -0 "$ServerPid" >/dev/null 2>&1; then
        kill "$ServerPid" >/dev/null 2>&1 || true
        wait "$ServerPid" 2>/dev/null || true
    fi
    if [[ "$TapCreated" == true ]]; then
        "${Sudo[@]}" ip link delete dev "$TapName" >/dev/null 2>&1 || true
    fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

"${Sudo[@]}" ip tuntap add dev "$TapName" mode tap user "$TapOwner" multi_queue
TapCreated=true
"${Sudo[@]}" ip addr add "$HostCidr" dev "$TapName"
"${Sudo[@]}" ip link set dev "$TapName" up

iperf3 -s -B "$HostIp" -p "$IperfPort" >/dev/null 2>&1 &
ServerPid=$!
sleep 0.2
if ! kill -0 "$ServerPid" >/dev/null 2>&1; then
    printf 'iperf3 server failed to start on %s:%s\n' "$HostIp" "$IperfPort" >&2
    exit 1
fi

cat <<EOF
TAP device: $TapName

Use this tinyvmm network configuration:

[net]
mode = "tap"
tap-device = "$TapName"
vhost-offload = true

Run these commands inside the Linux guest:

apk add --no-cache iperf3 iproute2
GuestInterface=\$(ip -o link show | awk -F': ' '/link\/ether/ { sub(/@.*/, "", \$2); print \$2; exit }')
test -n "\$GuestInterface"
ip link set lo up
ip link set "\$GuestInterface" up
ip addr flush dev "\$GuestInterface"
ip addr add "$GuestCidr" dev "\$GuestInterface"
ip neigh flush dev "\$GuestInterface"
ping -c 3 "$HostIp"
iperf3 -c "$HostIp" -p "$IperfPort" -t "$TestSeconds" -P "$ParallelStreams"

The iperf3 server is running in the background as PID $ServerPid.
Starting packet capture on $TapName; press Ctrl-C to stop and clean up.

EOF

"${Sudo[@]}" tcpdump -i "$TapName" -nn -e -l -vv
