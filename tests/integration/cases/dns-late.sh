#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

# All hosts restart before the name service. They find each other when it works.
"${CC:-cc}" -shared -fPIC -Wall -Wextra "$ROOT_DIR/tests/integration/helpers/redirect.c" -o "$TEST_TMP/redirect.so" -ldl
export LD_PRELOAD="$TEST_TMP/redirect.so" LCS_DNS_DOWN="$TEST_TMP/dns-down"
start_waiting_hosts node1 node2 node3
on node1 cluster init address=node1.test >/dev/null
create_vip1 node1
for node in node2 node3; do on node1 host add "$node.test" port="$(node_port "$node")" >/dev/null; done
for node in node1 node2 node3; do kill_host "$node"; done
touch "$LCS_DNS_DOWN"
for node in node1 node2 node3; do start_host "$node"; done
sleep 3
rm "$LCS_DNS_DOWN"
for node in node1 node2 node3; do wait_for_hosts "$node" '1:node1:online 2:node2:online 3:node3:online'; done
wait_until 25 'vip1 to run again' node_status_has node1 'vip1 127.0.0.200/32 dev=lo state=active'
log 'late name service passed'
