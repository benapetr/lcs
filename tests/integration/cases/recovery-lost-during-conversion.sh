#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

# A host is lost for good while its cluster is converted from INI. Conversion
# needs every listed host. The way out is described in docs/manual.md.
prepare_cluster
for node in node1 node2 node3; do start_host "$node"; done
frozen() { [[ -e "$(node_config "$1").state/activation.json" ]]; }
wait_until 25 'the start of the conversion' frozen node3
kill_host node3
if node_admitted node1; then log 'conversion was already decided; nothing to repair'; exit 0; fi
sleep 5
# Depending on the moment, vip1 was stopped, runs without failover, or the others
# had not begun and simply go on with their files.
if node_admitted node1; then die 'the conversion finished without a listed host'; fi

log 'starting again without the lost host'
for node in node1 node2; do kill_host "$node"; done
for node in node1 node2; do
    rm -rf "$(node_config "$node").state" "$(node_config "$node").resources.json"
    sed -i '/^\[node node3\]/,/^$/d' "$(node_config "$node")"
    start_host "$node"
done
wait_for_admission node1 node2
wait_for_owner node2 node1
wait_for_hosts node1 '1:node1:online 2:node2:online'
log 'a host lost during conversion passed'
