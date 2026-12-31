#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

# While a member still has to be upgraded, resources come from the INI files and
# can be reloaded. The conversion takes over the latest ones.
prepare_cluster
start_host node1; start_host node2
LCSD="$(python3 "$ROOT_DIR/tests/integration/helpers/wire5_daemon.py")" start_host node3
for node in node1 node2 node3; do wait_for_socket "$node"; wait_for_quorum "$node"; done
wait_for_owner node1 node1
for node in node1 node2; do
    [[ "$(ls -A "$(node_config "$node").state")" == lock ]] || die 'state was stored before the conversion'
done
for node in node1 node2 node3; do sed -i 's|127.0.0.200/32|127.0.0.201/32|' "$(node_config "$node")"; done
on node1 reload >/dev/null
wait_until 15 'the reloaded resource' node_status_has node1 'vip1 127.0.0.201/32 dev=lo state=active owner=node1'

log 'a restart before the conversion reads the file again'
kill_host node2; start_host node2
wait_for_quorum node2
on node2 config export | grep -Fq '127.0.0.201/32' || die 'wrong definitions after a restart'

log 'the last member is upgraded'
kill_host node3; start_host node3
wait_for_admission node1 node2 node3
wait_until 20 'the reloaded resource after the conversion' node_status_has node3 'vip1 127.0.0.201/32 dev=lo state=active owner=node'
[[ -z "$(find "$TEST_TMP" -name '*resources.json')" ]] || die 'the daemon wrote a copy of the resources'
log 'INI reload before the conversion passed'
