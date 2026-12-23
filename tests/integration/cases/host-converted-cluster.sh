#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

start_cluster
wait_for_admission node1 node2 node3
wait_for_owner node1 node1
starts="$(vip1_starts)"
wait_for_hosts node2 '1:node1:online 2:node2:online 3:node3:online'

log 'adding a host to a cluster which was converted from INI'
write_bare_config node4; start_host node4; wait_until_waiting node4
add_host node1 node4 >/dev/null
wait_for_hosts node3 '1:node1:online 2:node2:online 3:node3:online 4:node4:online'
vip1_started_times "$starts"

log 'members restart without their [node] sections'
kill_host node2; write_bare_config node2; start_host node2
wait_for_hosts node2 '1:node1:online 2:node2:online 3:node3:online 4:node4:online'

log 'a removed host waits even though its file still lists the old cluster'
grep -Fq '[node node1]' "$(node_config node3)" || die 'node3 must keep its sections for this check'
on node1 host remove node3 >/dev/null
wait_until_waiting node3
kill_host node3; start_host node3; wait_until_waiting node3
add_host node4 node3 >/dev/null
wait_for_hosts node1 '1:node1:online 2:node2:online 4:node4:online 5:node3:online'
vip1_started_times "$starts"
log 'changing the hosts of a converted cluster passed'
