#!/usr/bin/env bash
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT
marker="$TEST_TMP/permanent-delete"
export LCS_EXTRA_ENV_node1="LCS_VIP_FAIL_DEL_PERMANENT_FILE=$marker"
start_cluster
admitted() {
    "$LCS" -s "$(node_socket "$1")" --json config status 2>/dev/null | python3 -c '
import json,sys
s=json.load(sys.stdin); assert s["admitted"] and s["applied_revision"]==s["committed_revision"]==int(sys.argv[1])
' "$2" 2>/dev/null
}
for node in node1 node2 node3; do wait_until 45 "$node activated" admitted "$node" 1; done
mutate() {
    local revision="$1"; shift
    local result=1
    for attempt in {1..30}; do
        result=0
        "$LCS" -s "$(node_socket node1)" --json --request-id "policy-$revision" "$@" >"$TEST_TMP/result.json" || result=$?
        (( result != 1 )) && break
        grep -Eq 'busy|not admitted' "$TEST_TMP/result.json" || die "policy rejected: $(cat "$TEST_TMP/result.json")"
        sleep .2
    done
    (( result == 0 || result == 2 )) || die "policy mutation failed: $result"
    for node in node1 node2 node3; do wait_until 45 "$node policy $revision" admitted "$node" "$revision"; done
}
state_is() {
    "$LCS" -s "$(node_socket "$1")" --json status | python3 -c '
import json,sys
r=json.load(sys.stdin)["resources"][0]
if sys.argv[1]=="disabled": assert not r["enabled"] and r["disabled"] and r["owner"] is None
elif sys.argv[1]=="active": assert r["enabled"] and r["state"]=="active" and r["owner"] is not None
elif sys.argv[1]=="failed": assert r["enabled"] and r["start_failed"] and r["state"]=="start_failed" and r["owner"] is None
' "$2" 2>/dev/null
}
mutate 2 resource disable vip1
for node in node1 node2 node3; do wait_until 15 "$node disabled" state_is "$node" disabled; done
result=0
"$LCS" -s "$(node_socket node1)" --json resource start vip1 >"$TEST_TMP/start-disabled.json" || result=$?
(( result == 1 )) || die 'runtime start overrode persistent disable'
grep -Fq 'resource-disabled' "$TEST_TMP/start-disabled.json" || die 'missing disabled diagnostic'
mutate 3 resource enable vip1
wait_until 15 'enabled VIP starts' state_is node1 active
"$LCS" -s "$(node_socket node1)" resource stop vip1
"$LCS" -s "$(node_socket node1)" --json resource enable vip1 | python3 -c 'import json,sys; r=json.load(sys.stdin); assert r["result"]=="unchanged" and r["applied_revision"]==3'
"$LCS" -s "$(node_socket node1)" --json status | python3 -c 'import json,sys; assert json.load(sys.stdin)["resources"][0]["runtime_stopped"]'
"$LCS" -s "$(node_socket node1)" resource start vip1
wait_until 15 'runtime start clears runtime stop' state_is node1 active
mutate 4 resource disable vip1
for node in node1 node2 node3; do stop_node "$node"; done
for node in node1 node2 node3; do start_node "$node"; done
for node in node1 node2 node3; do
    wait_until 45 "$node restart admitted" admitted "$node" 4
    wait_until 15 "$node remains disabled" state_is "$node" disabled
done
mutate 5 resource enable vip1
wait_until 15 'enabled after restart' state_is node1 active
mutate 6 resource disable vip1
mutate 7 resource update vip1 interface=lcs-no-if
mutate 8 resource enable vip1
for node in node1 node2; do wait_until 15 "$node permanent start failure" state_is "$node" failed; done
count_before="$(grep -c 'start failed permanently' "$TEST_TMP/logs/node1.log")"
sleep 3
[[ "$(grep -c 'start failed permanently' "$TEST_TMP/logs/node1.log")" == "$count_before" ]] || die 'permanent error retried automatically'
"$LCS" -s "$(node_socket node1)" resource start vip1
wait_until 15 'manual retry fails clearly' state_is node1 failed
[[ "$(grep -c 'start failed permanently' "$TEST_TMP/logs/node1.log")" -gt "$count_before" ]] || die 'manual start did not retry'
mutate 9 resource disable vip1
mutate 10 resource update vip1 interface=lo
mutate 11 resource enable vip1
wait_until 15 'repaired VIP starts' state_is node1 active
touch "$marker"
"$LCS" -s "$(node_socket node1)" resource stop vip1
cleanup_failed() {
    "$LCS" -s "$(node_socket node1)" --json status | python3 -c '
import json,sys
r=json.load(sys.stdin)["resources"][0]
assert r["state"]=="stop_failed" and r["owner"]=="node1" and not r["cleanup_retryable"]
' 2>/dev/null
}
wait_until 15 'permanent runtime cleanup retains ownership' cleanup_failed
count_before="$(grep -c 'forced permanent VIP delete failure' "$TEST_TMP/logs/node1.log")"
sleep 3
[[ "$(grep -c 'forced permanent VIP delete failure' "$TEST_TMP/logs/node1.log")" == "$count_before" ]] || die 'permanent runtime cleanup retried automatically'
rm "$marker"
"$LCS" -s "$(node_socket node1)" resource stop vip1
stopped() {
    "$LCS" -s "$(node_socket node1)" --json status | python3 -c 'import json,sys; r=json.load(sys.stdin)["resources"][0]; assert r["state"]=="stopped" and r["owner"] is None' 2>/dev/null
}
wait_until 15 'manual stop repairs permanent runtime cleanup' stopped
"$LCS" -s "$(node_socket node1)" resource start vip1
wait_until 15 'started after repaired cleanup' state_is node1 active
log 'persistent policy, restart, permanent start/stop latches and manual retries passed'
