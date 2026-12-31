#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

# Each host remembers a limited number of changes. Reaching the limit must never
# matter, also when hosts remember different numbers of them. A daemon which
# remembers only 8 keeps this short.
limit=8
mkdir -p "$TEST_TMP/build" "$TEST_TMP/logs"
cp -r "$ROOT_DIR/src" "$ROOT_DIR/Makefile" "$TEST_TMP/build/"
rm -f "$TEST_TMP"/build/src/*.o
sed -i "s/^#define LCS_CONFIG_REQUEST_HISTORY_MAX .*/#define LCS_CONFIG_REQUEST_HISTORY_MAX ${limit}u/" "$TEST_TMP/build/src/config_requests.h"
grep -q "HISTORY_MAX ${limit}u" "$TEST_TMP/build/src/config_requests.h" || die 'cannot shorten the history'
make -C "$TEST_TMP/build" -j4 CFLAGS="-O0 -std=c11" lcsd >"$TEST_TMP/logs/build.log" 2>&1 || die 'cannot build the test daemon'
LCSD="$TEST_TMP/build/lcsd"

remembered() { python3 -c 'import json,sys; print(len(json.load(open(sys.argv[1]))["requests"]))' "$(node_config "$1").state/requests.json"; }
state_of() { on "$1" --json config request-status "$2" | python3 -c 'import json,sys; print(json.load(sys.stdin)["state"])'; }
change() { on "$1" --request-id "$2" resource "${@:3}" >"$TEST_TMP/logs/change" || die "change $2 failed: $(cat "$TEST_TMP/logs/change")"; }

start_waiting_hosts node1 node2 node3
on node1 cluster init >/dev/null
create_vip1 node1
change node1 first create extra vip address=127.0.1.1/32 interface=lo
add_host node1 node2 >/dev/null
[[ "$(state_of node1 first)" == applied ]] || die 'a recent change is not remembered'

log "making more changes than the limit of $limit"
for i in $(seq 1 "$limit"); do change "node$((i % 2 + 1))" "edit-$i" update extra "address=127.0.1.$((i + 1))/32"; done
for node in node1 node2; do [[ "$(remembered "$node")" == "$limit" ]] || die "$node remembers $(remembered "$node") changes"; done
[[ "$(state_of node1 first)" == unknown ]] || die 'the oldest change was not forgotten'
[[ "$(state_of node1 "edit-$limit")" == applied ]] || die 'the newest change is not remembered'

log 'a new host with a short history leads changes for hosts with a full one'
add_host node1 node3 >/dev/null
for i in 1 2 3; do change node3 "late-$i" update extra "address=127.0.2.$i/32"; done
for node in node1 node2 node3; do wait_until 10 "$node to apply the last change" bash -c "'$LCS' -s '$(node_socket "$node")' status | grep -Fq '127.0.2.3/32'"; done
wait_for_hosts node2 '1:node1:online 2:node2:online 3:node3:online'

log 'full histories survive a restart, and a repeated request is still recognized'
for node in node1 node2 node3; do kill_host "$node"; start_host "$node"; done
wait_for_admission node1 node2 node3
change node3 late-3 update extra address=127.0.2.3/32
[[ "$(on node3 --json config export | python3 -c 'import json,sys; print(json.load(sys.stdin)["revision"])')" == "$((1 + 1 + 1 + 2 + limit + 2 + 3))" ]] || die 'a repeated request was applied twice'
change node1 after-restart update extra address=127.0.3.1/32
log 'an unlimited number of changes passed'
