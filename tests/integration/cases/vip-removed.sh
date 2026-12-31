#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"

# Hosts without "bind" accept IPv6 and IPv4. An address which something else
# removes is added again; if that is impossible, another host takes over.
# This uses real addresses, with node2 in a network namespace of its own.
if [[ -z "${LCS_IN_NAMESPACE:-}" ]]; then
    if ! unshare -Urn ip link add lcs0 type veth peer name lcs1 2>/dev/null; then log 'skipped: no network namespaces'; exit 0; fi
    LCS_IN_NAMESPACE=1 exec unshare -Urn bash "$0"
fi
unshare -n sleep 300 & OTHER=$!
trap 'cleanup_cluster; kill "$OTHER" 2>/dev/null || true' EXIT
there() { nsenter -t "$OTHER" -n "$@"; }
wait_until 5 'the other namespace' bash -c "[[ \$(readlink /proc/$OTHER/ns/net) != \$(readlink /proc/self/ns/net) ]]"
ip link add lcs0 type veth peer name lcs1; ip link set lcs1 netns "$OTHER"
ip link set lo up; there ip link set lo up
ip link add vips type veth peer name unused; there ip link add vips type veth peer name unused
for name in vips unused; do ip link set "$name" up; there ip link set "$name" up; done
ip link set lcs0 up; there ip link set lcs1 up
ip addr add fd00:39::1/64 dev lcs0 nodad; there ip addr add fd00:39::2/64 dev lcs1 nodad
ip addr add 10.39.0.1/24 dev lcs0; there ip addr add 10.39.0.2/24 dev lcs1

require_binaries; mkdir -p "$TEST_TMP/logs"
for node in node1 node2 node3; do
    write_bare_config "$node"
    sed -i '/^bind = /d; s#^allow_from = .*#allow_from = fd00:39::/64, 10.39.0.0/24#' "$(node_config "$node")"
    run=(); [[ "$node" != node2 ]] || run=(nsenter -t "$OTHER" -n)
    "${run[@]}" "$LCSD" -c "$(node_config "$node")" --no-syslog --no-timestamp -vv >"$TEST_TMP/logs/$node.log" 2>&1 & LCS_PIDS+=("$!")
done
for node in node1 node2 node3; do wait_until_waiting "$node"; done
on node1 cluster init address=fd00:39::1 >/dev/null
on node1 host add fd00:39::2 port="$(node_port node2)" >/dev/null || die 'cannot add a host by its IPv6 address'
there "$LCS" -s "$(node_socket node2)" host add 10.39.0.1 port="$(node_port node3)" role=quorum-only >/dev/null || die 'cannot add a host by its IPv4 address'
for node in node1 node2 node3; do wait_for_hosts "$node" '1:node1:online 2:node2:online 3:node3:online'; done

has() { ip addr show dev vips | grep -Fq "inet${2:-} $1"; }
active() { node_status_has node2 "$1 dev=vips state=active owner=$2 epoch=${3:-}"; }
epoch() { status_text node1 | sed -nE "s/^ *$1 .* epoch=([0-9]+).*/\\1/p"; }
on node1 resource create four vip address=10.40.0.1/24 interface=vips home_node=node1 >/dev/null
on node1 resource create four2 vip address=10.40.0.2/24 interface=vips home_node=node1 >/dev/null
on node1 resource create six vip address=fd00:40::1/64 interface=vips home_node=node1 >/dev/null
all_active() { active 'four 10.40.0.1/24' "$1" && active 'four2 10.40.0.2/24' "$1" && active 'six fd00:40::1/64' "$1"; }
all_there() { has 10.40.0.1/24 && has 10.40.0.2/24 && has fd00:40::1/64 6; }
wait_until 20 'the VIPs on node1' all_active node1
all_there || die 'an active address is missing'
before="$(epoch four) $(epoch four2) $(epoch six)"

log 'removed addresses return without a restart'
ip -4 addr flush dev vips; ip -6 addr flush dev vips
! has 10.40.0.1/24 || die 'the address was not removed'
wait_until 5 'the addresses to return' all_there
sysctl -q -w net.ipv4.conf.all.promote_secondaries=0 net.ipv4.conf.vips.promote_secondaries=0
on node1 resource stop four >/dev/null # The kernel then removes four2 as well.
wait_until 5 'four to stop' node_status_has node1 'four 10.40.0.1/24 dev=vips state=stopped'
wait_until 5 'four2 to return' has 10.40.0.2/24
sleep 2
! has 10.40.0.1/24 || die 'a stopped address was added again'
[[ "$(epoch four2) $(epoch six)" == "${before#* }" ]] || die 'a resource was restarted'
on node1 resource start four >/dev/null
wait_until 10 'the VIPs on node1' all_active node1

log 'without the interface, another host takes over'
ip link del vips
wait_until 15 'the VIPs on node2' all_active node2
log 'removed addresses passed'
