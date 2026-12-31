#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

# A failed stop keeps the resource down everywhere, but only until it is repaired.
fail_file="$TEST_TMP/fail-vip-del"
vip1_is() { node_status_has "$1" "vip1 127.0.0.200/32 dev=lo state=$2"; }
fail_stop()
{
    touch "$fail_file"
    on node1 resource move vip1 node2 >/dev/null 2>&1 || true
    wait_until 10 'the failed stop to be known' vip1_is node2 'stop_failed owner=node1'
}
export LCS_VIP_FAIL_DEL_FILE="$fail_file"
prepare_cluster
for node in node1 node2 node3; do echo 'home_node = node1' >>"$(node_config "$node")"; done
for node in node1 node2 node3; do start_host "$node"; done
wait_for_admission node1 node2 node3
wait_for_owner node2 node1

log 'the repaired host stops it by itself, and it runs again'
fail_stop
rm -f "$fail_file"
wait_until 20 'the resource to run again' vip1_is node2 active

log 'a restart of the host also repairs it'
wait_for_owner node2 node1; sleep 1
fail_stop
kill_host node1; rm -f "$fail_file"; sleep 2
vip1_is node2 'stop_failed owner=node1' || die 'a stop failure was forgotten while its host was away'
start_host node1
wait_until 25 'the resource to run again' vip1_is node2 active

log 'an administrator confirms that a dead host is really off'
wait_for_owner node2 node1; sleep 1
fail_stop
refused 'stop' on node2 resource clear-conflict vip1
kill_host node1; wait_for_node_offline node2 node1
on node2 resource clear-conflict vip1 >/dev/null
wait_until 15 'the resource to run on node2' vip1_is node2 'active owner=node2'
log 'stop failure recovery passed'
