#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

start_waiting_hosts node1 node2
# This host accepts only sources which are members of the cluster.
write_bare_config node3 'peers_only = true'; start_host node3; wait_until_waiting node3
on node1 cluster init address=127.0.0.1 >/dev/null
create_vip1 node1
add_host node1 node2 >/dev/null
add_host node1 node3 >/dev/null
wait_for_hosts node2 '1:node1:online 2:node2:online 3:node3:online'

log 'removing a dead owner'
kill_host node1
wait_until 15 'node1 offline' hosts_are node2 '1:node1:offline 2:node2:online 3:node3:online'
on node2 host remove node1 >/dev/null
wait_for_hosts node3 '2:node2:online 3:node3:online'
wait_until 15 'vip1 on a remaining host' bash -c "'$LCS' -s '$(node_socket node2)' status | grep -Eq 'vip1 .* state=active owner=node[23] '"
starts="$(vip1_starts)"

log 'the removed host returns, hosts nothing and starts waiting'
start_host node1
wait_until_waiting node1
grep -Fq 'this host was removed' "$TEST_TMP/logs/node1.log" || die 'node1 did not report its removal'
vip1_started_times "$starts"
add_host node2 node1 >/dev/null
wait_for_hosts node3 '2:node2:online 3:node3:online 4:node1:online'

log 'two of three hosts are lost for good'
kill_host node1; kill_host node3
wait_until 15 'quorum loss' node_status_has node2 'quorum: no'
refused 'no quorum' on node2 host remove node1
refused 'a host cannot remove itself' on node2 host remove node2 --force
on node2 host remove node1 node3 --force >/dev/null
wait_for_hosts node2 '2:node2:online'
wait_for_owner node2 node2
start_host node3
wait_until_waiting node3
wait_for_owner node2 node2
log 'dead and forcibly removed hosts passed'
