#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"

write_config()
{
    local self="$1"
    local metrics_port="$((PORT_BASE + 100 + ${self#node}))"
    cat >"$(node_config "$self")" <<EOF
[cluster]
allow_from = 127.0.0.0/8
name = integration
node = $self
bind = 127.0.0.1
port = $(node_port "$self")
socket = $(node_socket "$self")
syslog = false
metrics = false
metrics_bind = 127.0.0.1
metrics_port = $metrics_port
vip_backend = netlink
lease_ms = $LEASE_MS
renew_ms = $RENEW_MS
peer_timeout_ms = $PEER_TIMEOUT_MS
probe_count = 1
probe_timeout_ms = 50
hook_timeout_ms = 1000

[node node1]
role = full-member
address = 127.0.0.1
port = $(node_port node1)

[node node2]
role = full-member
address = 127.0.0.1
port = $(node_port node2)

[node node3]
role = quorum-only
address = 127.0.0.1
port = $(node_port node3)

[group service]
type = anti-affinity
mode = best-effort

[vip vip1]
group = service
priority = 2
address = 127.0.0.201/32
interface = lo

[vip vip2]
group = service
priority = 1
address = 127.0.0.202/32
interface = lo
EOF
}

vip_owner_has()
{
    local node="$1"
    local vip="$2"
    local owner="$3"
    status_text "$node" 2>/dev/null | grep -F "$vip " |
        grep -F "state=active" | grep -Fq "owner=$owner"
}

trap cleanup_cluster EXIT

vip1_starts() { grep -c 'VIP add 127.0.0.201/32' "$TEST_TMP/logs/node1.log" || true; }

# The first start of all nodes converts the configuration, which restarts every
# VIP. Finish that first, so that only the rebalance moves anything below.
start_cluster
wait_for_admission node1 node2 node3
stop_node node2
wait_until 15 "vip1 on node1 without node2" vip_owner_has node1 vip1 node1
wait_until 15 "vip2 on node1 without node2" vip_owner_has node1 vip2 node1
before="$(vip1_starts)"

start_node node2
wait_until 20 "vip2 rebalanced to node2" vip_owner_has node1 vip2 node2
grep -Fq "internal move of resource vip2 to node2: group anti-affinity rebalance" "$TEST_TMP/logs/node1.log" || die "vip2 was not moved by the rebalance"
vip_owner_has node1 vip1 node1 || die "vip1 not active on node1 after rebalance"
[[ "$(vip1_starts)" == "$before" ]] || die "vip1 was interrupted by the rebalance"

log "group anti-affinity rebalance regression passed"
