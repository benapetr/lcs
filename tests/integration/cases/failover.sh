#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"

trap cleanup_cluster EXIT

start_cluster
wait_for_socket node1
wait_for_socket node2
wait_for_socket node3
wait_for_quorum node1
wait_for_quorum node2
wait_for_quorum node3
# Conversion to dynamic definitions needs every member; let it finish first.
for node in node1 node2 node3; do wait_for_admission "$node"; done
wait_for_owner node2 node1

stop_node node1
grep -Fq "shutdown release quorum confirmed for resource vip1" "$TEST_TMP/logs/node1.log" ||
    die "graceful owner shutdown did not confirm release quorum"
wait_for_node_offline node2 node1
wait_for_owner node2 node2
wait_for_owner node3 node2

log "failover regression passed"
