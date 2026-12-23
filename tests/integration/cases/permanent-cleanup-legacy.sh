#!/usr/bin/env bash
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT
prepare_cluster
marker="$TEST_TMP/permanent-delete"
touch "$marker"
LCS_VIP_FAIL_DEL_PERMANENT_FILE="$marker" start_node node1
wait_for_socket node1
blocked() {
    "$LCS" -s "$(node_socket node1)" --json status | python3 -c '
import json,sys
r=json.load(sys.stdin)["resources"][0]
assert r["state"]=="stop_failed" and not r["cleanup_retryable"]
' 2>/dev/null
}
wait_until 10 'legacy permanent startup cleanup failure' blocked
count_before="$(grep -c 'forced permanent VIP delete failure' "$TEST_TMP/logs/node1.log")"
sleep 3
[[ "$(grep -c 'forced permanent VIP delete failure' "$TEST_TMP/logs/node1.log")" == "$count_before" ]] || die 'legacy permanent cleanup retried automatically'
rm "$marker"
"$LCS" -s "$(node_socket node1)" resource stop vip1
stopped() {
    "$LCS" -s "$(node_socket node1)" --json status | python3 -c '
import json,sys
r=json.load(sys.stdin)["resources"][0]
assert r["state"]=="stopped" and r["runtime_stopped"] and r["owner"] is None
' 2>/dev/null
}
wait_until 10 'manual legacy stop retries actual startup cleanup' stopped
grep -Fq 'startup cleanup recovered' "$TEST_TMP/logs/node1.log" || die 'startup recovery flag was not cleared'
log 'legacy startup cleanup latch and manual stop without quorum passed'
