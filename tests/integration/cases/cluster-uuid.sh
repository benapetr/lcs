#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

cluster_uuid()
{
    "$LCS" -s "$(node_socket "$1")" --json config status |
        python3 -c 'import json, sys, uuid; u = json.load(sys.stdin)["cluster_uuid"]; assert uuid.UUID(u).version == 4; print(u)'
}

convert()
{
    start_cluster
    wait_for_admission node1 node2 node3
    first="$(cluster_uuid node1)"
    [[ "$(cluster_uuid node2)" == "$first" && "$(cluster_uuid node3)" == "$first" ]] ||
        die 'members disagree about the cluster UUID'
}

convert
ours="$first"
"$LCS" -s "$(node_socket node1)" config status | grep -Fq "Cluster UUID: $ours" || die 'text status lacks the UUID'
"$LCS" -s "$(node_socket node1)" config export | grep -Fq "\"cluster_uuid\": \"$ours\"" || die 'export lacks the UUID'

log 'editing and restarting must keep the identity'
"$LCS" -s "$(node_socket node1)" resource update vip1 priority=7 >/dev/null
stop_node node2
start_node node2
LCS_PIDS[1]="${LCS_PIDS[-1]}"
wait_for_socket node2
wait_for_admission node2
[[ "$(cluster_uuid node2)" == "$ours" ]] || die 'restart changed the cluster UUID'

log 'a second cluster with the same name and nodes gets its own identity'
for node in node1 node2 node3; do stop_node "$node"; done
mkdir "$TEST_TMP/first"
for node in node1 node2 node3; do mv "$(node_config "$node")".{state,resources.json} "$TEST_TMP/first/"; done
LCS_PIDS=()
convert
[[ "$first" != "$ours" ]] || die 'two clusters share one UUID'

log 'a member of the first cluster must not join the second'
stop_node node2
rm -r "$(node_config node2)".{state,resources.json}
cp -r "$TEST_TMP/first/node2.conf.state" "$TEST_TMP/first/node2.conf.resources.json" "$TEST_TMP/"
start_node node2
LCS_PIDS[1]="${LCS_PIDS[-1]}"
wait_for_socket node2
wait_until 20 'foreign member refusal' grep -Fq 'belongs to a different cluster' "$TEST_TMP/logs/node1.log" "$TEST_TMP/logs/node2.log"
sleep 3
! node_admitted node2 || die 'foreign member was admitted'
node_status_has node2 'quorum: no' || die 'foreign member obtained quorum'
[[ "$(cluster_uuid node2)" == "$ours" && "$(cluster_uuid node1)" == "$first" ]] || die 'a refused member changed identity'
wait_for_quorum node1
log 'cluster UUID regression passed'
