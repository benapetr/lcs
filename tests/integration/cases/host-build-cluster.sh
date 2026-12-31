#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

start_waiting_hosts node1 node2 node3
refused 'not part of a cluster' on node2 resource create vip1 vip address=127.0.0.200/32 interface=lo
refused 'not part of a cluster' on node1 host list

[[ "$(on node1 cluster init)" == 'cluster integration created' ]] || die 'cluster init failed'
refused 'already belongs to a cluster' on node1 cluster init
wait_for_hosts node1 '1:node1:online'
create_vip1 node1

log 'growing from one to three hosts under a running VIP'
add_host node1 node2 >/dev/null
add_host node2 node3 role=quorum-only >/dev/null
for node in node1 node2 node3; do wait_for_hosts "$node" '1:node1:online 2:node2:online 3:node3:online'; done
status_text node1 | grep -Fq 'need 2' || die 'three hosts must need two votes'
on node1 host list | grep -Eq '^3 +node3 +quorum-only +online' || die 'host list lacks the quorum-only host'
vip1_started_times 1

log 'removing and adding a host again gives it a new number'
refused 'a host cannot remove itself' on node1 host remove node1
refused 'does not exist' on node1 host remove node9
on node1 host remove node3 >/dev/null
wait_for_hosts node1 '1:node1:online 2:node2:online'
wait_until_waiting node3
add_host node1 node3 >/dev/null
wait_for_hosts node2 '1:node1:online 2:node2:online 4:node3:online'
vip1_started_times 1

log 'removing the owner moves its VIP'
on node2 host remove node1 >/dev/null
wait_until_waiting node1
wait_until 15 'vip1 on a remaining host' bash -c "'$LCS' -s '$(node_socket node2)' status | grep -Eq 'vip1 .* state=active owner=node[23] '"
vip1_started_times 2

log 'the list survives restarts of every host'
for node in node2 node3; do kill_host "$node"; done
for node in node2 node3; do start_host "$node"; done
wait_for_admission node2 node3
wait_for_hosts node3 '2:node2:online 4:node3:online'
log 'back-to-back commands do not fail because members exchange state'
for i in 1 2 3 4; do
    on node2 resource create "extra$i" vip address="127.0.1.$i/32" interface=lo >/dev/null
    on node2 resource delete "extra$i" >/dev/null
done
log 'building, shrinking and restarting a cluster passed'
