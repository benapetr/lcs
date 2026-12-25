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
# All four must have switched to the new list before one of them may fail.
wait_for_admission node1 node2 node3 node4

log 'members restart without their [node] sections'
kill_host node2; write_bare_config node2; start_host node2
wait_for_hosts node2 '1:node1:online 2:node2:online 3:node3:online 4:node4:online'

log 'leftovers in the file cannot prevent a restart'
restart_with()
{
    kill_host node2; write_bare_config node2; cat >>"$(node_config node2)"; start_host node2
    wait_until 15 "node2 with $1" hosts_are node2 '1:node1:online 2:node2:online 3:node3:online 4:node4:online'
}
restart_with 'a VIP but no nodes' <<<$'[vip vip1]\naddress = 127.0.0.250/32\ninterface = lo'
status_text node2 | grep -Fq '127.0.0.200/32' || die 'the file changed an agreed resource'
grep -Fq '1 other sections in' "$TEST_TMP/logs/node2.log" || die 'unused sections were not mentioned'
restart_with 'nonsense' <<EOF
[node node1]
address = 127.0.0.1
port = $(node_port node1)
role = nobody
[node gone]
address = not an address
[vip broken]
home_node = missing
whatever
[service]
[something new]
key =
EOF
if grep -q '^lease_ms' "$(node_config node2)"; then sed -i 's/^lease_ms = .*/lease_ms = 9999/' "$(node_config node2)"; fi
kill_host node2; start_host node2
wait_until 15 'node2 with other timing' hosts_are node2 '1:node1:online 2:node2:online 3:node3:online 4:node4:online'
grep -Fq "differs from the cluster's and is not used: lease_ms=$LEASE_MS" "$TEST_TMP/logs/node2.log" || die 'ignored timing was not mentioned'
# The cluster section still has to be right.
kill_host node2; sed -i 's/^port = .*/port = 0x/' "$(node_config node2)"; start_host node2
wait_until 5 'a refused cluster section' grep -Fq 'config error' "$TEST_TMP/logs/node2.log"
write_bare_config node2; start_host node2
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
