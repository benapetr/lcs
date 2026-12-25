#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

start_waiting_hosts node1 node2
write_bare_config node3 'name = other'; start_host node3; wait_until_waiting node3
on node1 cluster init >/dev/null
create_vip1 node1

log 'cluster name and secret must match on both sides'
refused 'cluster with another name' add_host node1 node3
kill_host node3; write_bare_config node3 'secret = x'; start_host node3; wait_until_waiting node3
refused 'secret differs' add_host node1 node3
kill_host node3; write_bare_config node3 'node = localhost'; start_host node3; wait_until_waiting node3
refused "set 'node = NAME'" add_host node1 node3
wait_for_hosts node1 '1:node1:online'

log 'an interrupted add costs no quorum and can be completed'
kill_host node3; write_bare_config node3; start_host node3; wait_until_waiting node3
timeout 1.1 "$LCS" -s "$(node_socket node1)" host add 127.0.0.1 port="$(node_port node3)" >/dev/null 2>&1 || true
kill_host node3
wait_until 10 'quorum with an unfinished host' node_status_has node1 'quorum: yes (1 votes, need 1'
start_host node3
add_host node1 node3 >/dev/null
wait_for_hosts node3 '1:node1:online 2:node3:online'
refused 'already in the cluster' add_host node1 node3
vip1_started_times 1

log 'a reinstalled host must be removed first'
add_host node1 node2 >/dev/null
wait_for_hosts node1 '1:node1:online 2:node3:online 3:node2:online'
kill_host node2
rm -r "$(node_config node2).state" "$(node_config node2).resources.json"
start_host node2; wait_until_waiting node2
refused 'if it was reinstalled' add_host node1 node2
on node1 host remove node2 >/dev/null
add_host node1 node2 >/dev/null
wait_for_hosts node2 '1:node1:online 2:node3:online 4:node2:online'

log 'a member of another cluster is refused'
write_bare_config node4; start_host node4; wait_until_waiting node4
on node4 cluster init >/dev/null
refused 'belongs to another cluster' add_host node4 node2
refused 'belongs to another cluster' add_host node2 node4
wait_for_hosts node4 '1:node4:online'
vip1_started_times 1
log 'refused, interrupted and repeated host additions passed'
