#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap 'kill -CONT "${LCS_PIDS[@]}" 2>/dev/null || true; cleanup_cluster' EXIT

# With default timing a silent host is noticed only when leases end. That must
# not stop resources of the others, however many there are.
LEASE_MS=2500 RENEW_MS=500 PEER_TIMEOUT_MS=2500
COUNT=32
prepare_cluster
for node in node1 node2 node3; do
    for ((i = 2; i <= COUNT; i++)); do
        printf '\n[vip vip%d]\naddress = 127.0.1.%d/32\ninterface = lo\n' "$i" "$i" >>"$(node_config "$node")"
    done
done
start_node node1; start_node node2; start_node node3
for node in node1 node2 node3; do wait_for_socket "$node"; done
wait_for_admission node1 node2 node3
all_active() { [[ "$(status_text node2 2>/dev/null | grep -c ' state=active ')" == "$COUNT" ]]; }
all_on() { [[ "$(status_text "$1" 2>/dev/null | grep -c "state=active owner=$1")" == "$COUNT" ]]; }
removed() { cat "$TEST_TMP"/logs/node[12].log | grep -c 'dry-run netlink VIP del' || true; }

wait_until 30 "all $COUNT VIPs to be active" all_active
log 'the third host falls silent'
before="$(removed)"
kill -STOP "${LCS_PIDS[2]}"
sleep 6
[[ "$(removed)" == "$before" ]] || die "a silent host stopped $(( $(removed) - before )) VIPs on healthy hosts"
all_active || die 'not all VIPs are active while a host is silent'
kill -CONT "${LCS_PIDS[2]}"
wait_until 15 'node3 to be back' node_status_has node1 'node3 role=quorum-only state=online'

log 'all VIPs move together when a host stops'
stop_node node1
wait_until 20 "all $COUNT VIPs on node2" all_on node2
log 'silent host passed'
