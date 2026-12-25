#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

# A removed host which cannot stop its VIP must never report that it did, not
# even after a restart. Otherwise the VIP would start on a second host.
start_waiting_hosts node1 node2 node3
kill_host node1
LCS_VIP_FAIL_DEL=1 start_host node1; wait_until_waiting node1
on node1 cluster init >/dev/null
create_vip1 node1
add_host node1 node2 >/dev/null
add_host node1 node3 role=quorum-only >/dev/null
wait_for_hosts node2 '1:node1:online 2:node2:online 3:node3:online'

timeout 12 "$LCS" -s "$(node_socket node2)" host remove node1 >/dev/null 2>&1 && die 'the removal completed although the VIP still runs'
vip1_started_times 1
log 'restarting the stuck host, whose clean-up still fails'
kill_host node1
LCS_VIP_FAIL_DEL=1 start_host node1
sleep 6
vip1_started_times 1
if host_waits node1; then die 'node1 left although its VIP was not removed'; fi

log 'after the repair the removal completes'
kill_host node1; start_host node1
wait_until_waiting node1
wait_for_owner node2 node2
wait_for_hosts node2 '2:node2:online 3:node3:online'
vip1_started_times 2
log 'removal of a host with a stuck VIP passed'
