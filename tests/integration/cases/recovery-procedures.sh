#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

# The steps of "Recovery" in docs/manual.md. Keep both in step.
clear_state() { rm -rf "$(node_config "$1").state" "$(node_config "$1").resources.json"; }
has_vip() { status_text "$1" | grep -Eq "^ *$2 .* state=active"; }

start_waiting_hosts node1 node2 node3
on node1 cluster init >/dev/null
add_host node1 node2 >/dev/null
add_host node1 node3 >/dev/null
on node1 resource create vip1 vip address=127.0.0.200/32 interface=lo home_node=node2 >/dev/null
wait_until 20 'vip1 on its home node' node_status_has node1 'state=active owner=node2'

log 'one host has damaged state'
kill_host node3
printf 'damaged' >"$(node_config node3).state/agreement.json"
start_host node3
wait_until 5 'the refusal' grep -Eq 'error: cannot recover distributed resource configuration' "$TEST_TMP/logs/node3.log"
on node1 host remove node3 >/dev/null
clear_state node3; start_host node3; wait_until_waiting node3
add_host node1 node3 >/dev/null
wait_for_hosts node2 '1:node1:online 2:node2:online 4:node3:online'
has_vip node1 vip1 || die 'repairing node3 disturbed vip1'

log 'the whole cluster is lost, the exported configuration is not'
on node1 config export >"$TEST_TMP/backup.json"
for node in node1 node2 node3; do kill_host "$node"; clear_state "$node"; start_host "$node"; done
for node in node1 node2 node3; do wait_until_waiting "$node"; done
on node1 cluster init >/dev/null
refused 'node' on node1 config import "$TEST_TMP/backup.json" # Its home node is not there yet.
add_host node1 node2 >/dev/null
add_host node1 node3 >/dev/null
on node1 config import "$TEST_TMP/backup.json" >/dev/null
wait_until 20 'vip1 on its home node again' node_status_has node3 'state=active owner=node2'
wait_for_hosts node3 '1:node1:online 2:node2:online 3:node3:online'
log 'recovery procedures passed'
