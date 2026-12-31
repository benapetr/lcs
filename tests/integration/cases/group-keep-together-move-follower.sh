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
type = keep-together
mode = strict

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

log_has()
{
    local node="$1"
    local pattern="$2"
    grep -Fq "$pattern" "$TEST_TMP/logs/$node.log"
}

trap cleanup_cluster EXIT

start_cluster
wait_for_socket node1
wait_for_socket node2
wait_for_socket node3
wait_for_quorum node1
wait_for_quorum node2
wait_for_quorum node3
wait_for_admission node1 node2 node3

wait_until 15 "vip1 owner node1" vip_owner_has node1 vip1 node1
wait_until 15 "vip2 owner node1" vip_owner_has node1 vip2 node1
wait_until 15 "vip1 owner node1 as seen by node2" vip_owner_has node2 vip1 node1
wait_until 15 "vip2 owner node1 as seen by node2" vip_owner_has node2 vip2 node1
wait_until 15 "vip1 owner node1 as seen by node3" vip_owner_has node3 vip1 node1
wait_until 15 "vip2 owner node1 as seen by node3" vip_owner_has node3 vip2 node1

log "moving follower vip2 to node2 through node1 CLI"
"$LCS" -s "$(node_socket node1)" resource move vip2 node2

wait_until 15 "vip1 owner node2" vip_owner_has node1 vip1 node2
wait_until 15 "vip2 owner node2" vip_owner_has node1 vip2 node2
wait_until 10 "follower move redirected log" log_has node1 "move request for resource vip2 redirected to keep-together anchor resource vip1"

log "group keep-together follower move regression passed"
