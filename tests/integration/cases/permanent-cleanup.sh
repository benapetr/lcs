#!/usr/bin/env bash
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT
prepare_cluster
read -r -a fixture_flags <<<"$(pkg-config --cflags --libs jansson libcrypto)"
"${CC:-cc}" -D_GNU_SOURCE -I"$ROOT_DIR/src" -std=c11 -Wall -Wextra -Wpedantic \
    "$SCRIPT_DIR/../helpers/config_recovery_fixture.c" \
    "$ROOT_DIR/src/"{config_requests,config_activation,cluster_record,json_record,config_barrier,config_agreement,config_application,config_store,config_candidate,resource_config,config,util,source_allowlist}.c \
    "${fixture_flags[@]}" -o "$TEST_TMP/fixture"
for node in node1 node2 node3; do
    "$TEST_TMP/fixture" "$(node_config "$node")"
    "$TEST_TMP/fixture" "$(node_config "$node")" history
done
marker="$TEST_TMP/permanent-delete"
touch "$marker"
LCS_VIP_FAIL_DEL_PERMANENT_FILE="$marker" start_node node1
start_node node2
start_node node3
blocked() {
    "$LCS" -s "$(node_socket node1)" --json status | python3 -c '
import json,sys
r=json.load(sys.stdin)["resources"][0]
assert r["state"]=="stop_failed" and r["code"]=="stop-failed" and not r["cleanup_retryable"]
' 2>/dev/null
}
wait_until 30 'permanent cleanup latched' blocked
count_before="$(grep -c 'forced permanent VIP delete failure' "$TEST_TMP/logs/node1.log")"
sleep 3
[[ "$(grep -c 'forced permanent VIP delete failure' "$TEST_TMP/logs/node1.log")" == "$count_before" ]] || die 'permanent cleanup retried automatically'
"$LCS" -s "$(node_socket node1)" resource stop vip1
wait_until 15 'manual retry remains blocked' blocked
[[ "$(grep -c 'forced permanent VIP delete failure' "$TEST_TMP/logs/node1.log")" -gt "$count_before" ]] || die 'manual stop did not retry cleanup'
rm "$marker"
"$LCS" -s "$(node_socket node1)" resource stop vip1
admitted() {
    "$LCS" -s "$(node_socket node1)" --json config status | python3 -c 'import json,sys; assert json.load(sys.stdin)["admitted"]' 2>/dev/null
}
wait_until 45 'manual repair restores recovery admission' admitted
"$LCS" -s "$(node_socket node1)" --json status | python3 -c 'import json,sys; assert json.load(sys.stdin)["resources"][0]["runtime_stopped"]'
log 'permanent cleanup latch, no log loop and manual stop repair passed'
