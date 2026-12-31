#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

# The others may need the vote of the removed host until they changed the list.
start_waiting_hosts node1 node2 node3 node4
on node1 cluster init >/dev/null
create_vip1 node1
for i in 1 2 3; do
    add_host node1 node2 >/dev/null
    log "removing one of two hosts, round $i"
    on node1 host remove node2 >/dev/null
    wait_until_waiting node2
done
for node in node2 node3 node4; do add_host node1 "$node" >/dev/null; done
kill_host node4; sleep 2
log 'removing one of four hosts while another one is down'
on node1 host remove node2 >/dev/null
wait_until_waiting node2
on node1 resource create one vip address=127.0.1.1/32 interface=lo >/dev/null
vip1_started_times 1
! grep -Fq 'quorum lost' "$TEST_TMP/logs/node1.log" || die 'the removal took the majority away'
log 'host removal at quorum passed'
