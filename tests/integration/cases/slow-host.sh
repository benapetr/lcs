#!/usr/bin/env bash
# A host which reads nothing for a while keeps its connections, and running
# resources their leases, also when a long configuration is sent meanwhile.
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap 'kill -CONT "${LCS_PIDS[@]}" 2>/dev/null || true; cleanup_cluster' EXIT

"${CC:-cc}" -shared -fPIC -Wall -Wextra "$ROOT_DIR/tests/integration/helpers/redirect.c" -o "$TEST_TMP/redirect.so" -ldl
PEER_TIMEOUT_MS=9000
committed() { on "$1" --json config status 2>/dev/null | python3 -c 'import json,sys; print(json.load(sys.stdin)["committed_revision"])' 2>/dev/null; }
same_revision() { [[ -n "$(committed "$1")" && "$(committed "$1")" == "$(committed "$2")" ]]; }
LD_PRELOAD="$TEST_TMP/redirect.so" LCS_TEST_BUFFERS=16384 start_waiting_hosts node1 node2 node3
on node1 cluster init address=127.0.0.1 >/dev/null
create_vip1 node1
add_host node1 node2 >/dev/null
add_host node1 node3 role=quorum-only >/dev/null
for node in node1 node2 node3; do wait_for_hosts "$node" '1:node1:online 2:node2:online 3:node3:online'; done

on node1 config export | python3 -c '
import json,sys
s=json.load(sys.stdin); path="/"+chr(1)*254
for i in range(31):
    s["resources"]["long%d"%i]={"type":"service","systemd_unit":"long%d.service"%i,"depends_on":[],"enabled":False,
        "birth_revision":s["revision"],"pre_start":path,"post_start":path,"pre_stop":path,"post_stop":path}
json.dump(s,open(sys.argv[1],"w"))
' "$TEST_TMP/long.json"
(( $(stat -c %s "$TEST_TMP/long.json") > 180000 )) || die 'the configuration is too short'
wait_for_admission node1 node2 node3
wait_until 10 'all hosts to agree' same_revision node3 node1
wait_for_owner node1 node1
for node in node1 node2 node3; do : >"$TEST_TMP/logs/$node.log"; done
log 'node3 reads nothing for 5 seconds while a long configuration is sent'
kill -STOP "${LCS_PIDS[2]}"
on node1 config import "$TEST_TMP/long.json" >/dev/null & import=$!
sleep 5
kill -CONT "${LCS_PIDS[2]}"
wait "$import" || die 'the import failed'
wait_until 20 'node3 to have the configuration' same_revision node3 node1
for node in node1 node2; do
    if grep -E 'closed.*node3|node3.*(closed|offline)|(heartbeat|queue/write|state sync) failed|protocol error' "$TEST_TMP/logs/$node.log"; then
        die "$node closed the connection to node3"
    fi
done
for node in node1 node2 node3; do wait_for_hosts "$node" '1:node1:online 2:node2:online 3:node3:online'; done
[[ "$(vip1_starts)" == 0 ]] || die 'vip1 was interrupted'
log 'a slow host keeps its connections'
