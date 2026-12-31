#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

# Storage of one host stops in the middle of a change, at the worst moments.
# Resources which the change does not touch keep running.
"${CC:-cc}" -shared -fPIC -Wall -Wextra "$ROOT_DIR/tests/integration/helpers/bad_storage.c" -o "$TEST_TMP/bad_storage.so" -ldl
start_bad() { LD_PRELOAD="$TEST_TMP/bad_storage.so" LCS_BAD_STORAGE="$TEST_TMP/$1" start_host "$1"; }
stall() { touch "$TEST_TMP/$1.hang-application"; }
repair() { rm "$TEST_TMP/$1.hang-application"; }
revision() { on "$1" --json config status | python3 -c 'import json,sys; print(json.load(sys.stdin)[sys.argv[1]])' "$2" 2>/dev/null; }
pending() { [[ "$(revision "$1" pending_revision)" == [0-9]* ]]; }
recorded() { [[ "$(revision "$1" applied_revision)" == "$(revision "$1" committed_revision)" ]] && ! pending "$1"; }
undisturbed()
{
    vip1_started_times 1
    ! grep -hE 'dropping|VIP del 127.0.0.200/32' "$TEST_TMP"/logs/node*.log || die 'vip1 was stopped'
    node_status_has "$1" 'state=active owner=node1' || die 'vip1 does not run'
}
in_background() { timeout 90 "$LCS" -s "$(node_socket "$1")" "${@:2}" >"$TEST_TMP/change" 2>&1 & change=$!; }
lease_s=$(( LEASE_MS / 1000 + 1 ))

require_binaries; mkdir -p "$TEST_TMP/logs"
slow="$TEST_TMP/slow.sh"; stop_takes() { printf '#!/bin/sh\nsleep %s\n' "$1" >"$slow"; }
stop_takes 4; chmod +x "$slow"
for node in node1 node2 node3; do write_bare_config "$node"; sed -i 's/^hook_timeout_ms.*/hook_timeout_ms = 10000/' "$(node_config "$node")"; start_bad "$node"; done
for node in node1 node2 node3; do wait_until_waiting "$node"; done
on node1 cluster init >/dev/null
create_vip1 node1
add_host node1 node2 >/dev/null
add_host node1 node3 role=quorum-only >/dev/null
on node1 resource create leaving vip address=127.0.1.1/32 interface=lo home_node=node2 post_stop="$slow" >/dev/null
wait_until 20 'the second resource on node2' node_status_has node1 'leaving 127.0.1.1/32 dev=lo state=active owner=node2'
rm "$TEST_TMP"/logs/node2.log; touch "$TEST_TMP/logs/node2.log"

log 'the owner of vip1 cannot record a switch which it promised'
in_background node2 resource disable leaving
wait_until 10 'node1 to wait for node2' pending node1
sleep 1; pending node1 || die 'the change was too fast for this test'
stall node1
wait_until 15 'node2 to finish' recorded node2
sleep $(( 2 * lease_s ))
undisturbed node2
pending node1 || die 'the storage of node1 was not broken'
on node1 nrpe >/dev/null || die 'node1 reports a problem'
repair node1
wait "$change" || die 'the change failed'
wait_until 15 'node1 to record it' recorded node1

log 'the only other voter cannot store the change'
kill_host node2
wait_until 10 'node2 offline' bash -c "'$LCS' -s '$(node_socket node1)' status | grep -q 'node2 .*state=offline'"
stall node3
in_background node1 resource create later vip address=127.0.1.2/32 interface=lo
wait_until 10 'the change to wait' pending node1
sleep $(( 2 * lease_s ))
undisturbed node1
pending node1 || die 'node1 did not wait for the vote of node3'
repair node3
wait "$change" || die 'the change failed'
wait_until 15 'the new resource' node_status_has node1 'later 127.0.1.2/32 dev=lo state=active owner=node1'
undisturbed node1

log 'a crash before the record: resources of the new configuration are cleaned up too'
stop_takes 0; start_bad node2
wait_until 25 'node2 back' node_status_has node1 'node2 role=full-member state=online'
on node2 resource enable leaving >/dev/null
wait_until 20 'the second resource on node2' node_status_has node1 'leaving 127.0.1.1/32 dev=lo state=active owner=node2'
stop_takes 4
in_background node2 resource update leaving address=127.0.1.3/32 interface=lo home_node=node1
wait_until 10 'node1 to wait for node2' pending node1
sleep 1; stall node1
wait_until 25 'the new definition on node1' node_status_has node1 'leaving 127.0.1.3/32 dev=lo state=active owner=node1'
pending node1 || die 'the change was recorded'
kill_host node1; repair node1; mv "$TEST_TMP/logs/node1.log" "$TEST_TMP/before.log"
wait "$change" || true
stop_takes 0; start_bad node1
wait_until 25 'node1 back' node_status_has node2 'node1 role=full-member state=online'
line() { grep -n "$1" "$TEST_TMP/logs/node1.log" | head -n1 | cut -d: -f1; }
[[ -n "$(line 'VIP del 127.0.1.3/32')" ]] || die 'the new address was not cleaned up'
wait_until 25 'both resources' bash -c "[[ \$('$LCS' -s '$(node_socket node2)' status | grep -Ec '(vip1|leaving) .*state=active') == 2 ]]"
log 'storage stalls during a switch passed'
