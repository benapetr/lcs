#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

# peer_timeout_ms = 0 never worked. renew_ms = 0 did in 1.1, although it renews
# without a pause, so listed nodes keep it, but no new cluster may use it.
set_timing() { sed -i "s/^$2 = .*/$2 = 0/" "$(node_config "$1")"; }
prepare_cluster
set_timing node1 peer_timeout_ms
refused 'peer_timeout_ms cannot be zero' timeout 5 "$LCSD" -c "$(node_config node1)" --no-syslog

write_bare_config node4; set_timing node4 renew_ms
start_host node4; wait_until_waiting node4
refused 'renew_ms cannot be zero' on node4 cluster init
kill_host node4

log 'listed nodes keep renew_ms = 0 over the conversion and a restart'
for node in node1 node2 node3; do write_config "$node"; set_timing "$node" renew_ms; start_host "$node"; done
wait_for_admission node1 node2 node3
wait_until 15 'vip1 to run' node_status_has node2 'state=active owner=node'
for node in node1 node2 node3; do kill_host "$node"; done
for node in node1 node2 node3; do start_host "$node"; done
wait_for_admission node1 node2 node3
wait_until 20 'vip1 after the restart' node_status_has node1 'state=active owner=node'
log 'zero timing passed'
