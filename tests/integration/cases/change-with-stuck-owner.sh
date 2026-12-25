#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

LEASE_MS=4000 RENEW_MS=500 PEER_TIMEOUT_MS=1500

epoch()
{
    status_text node1 | sed -n "s/^ *$1 .* state=active owner=$2 epoch=\([0-9]*\).*/\1/p"
}

begin()
{
    LCS_PIDS=()
    start_cluster
    wait_for_admission node1 node2 node3
    wait_for_owner node1 node1
    local before
    before="$(epoch vip1 node1)"
    "$LCS" -s "$(node_socket node1)" resource create vip2 vip address=127.0.0.204/32 interface=lo home_node=node2 >/dev/null
    wait_until 20 'vip2 on node2' node_status_has node1 'vip2 127.0.0.204/32 dev=lo state=active owner=node2'
    wait_until 20 'all members healthy' "$LCS" -s "$(node_socket node1)" nrpe >/dev/null
    vip1_epoch="$(epoch vip1 node1)"
    [[ "$vip1_epoch" == "$before" ]] || die 'an ordinary change interrupted the unrelated vip1'
}

vip1_untouched()
{
    [[ "$(epoch vip1 node1)" == "$vip1_epoch" ]] || die "$1 interrupted the unrelated vip1"
}

begin
log 'a hung owner is excused, and must not resume its old lease when it wakes up'
kill -STOP "${LCS_PIDS[1]}"
timeout 30 "$LCS" -s "$(node_socket node1)" resource update vip2 address=127.0.0.205/32 >/dev/null || die 'change failed with a hung owner'
wait_until 30 'replaced vip2' node_status_has node1 'vip2 127.0.0.205/32 dev=lo state=active owner=node1'
vip1_untouched 'the hung owner'
kill -CONT "${LCS_PIDS[1]}"
wait_until 40 'node2 catch-up' bash -c '"$1" -s "$2" status 2>/dev/null | grep -q "vip2 127.0.0.205/32 dev=lo state=active owner=node"' _ "$LCS" "$(node_socket node2)"
grep -Eq 'dry-run (netlink )?VIP del 127\.0\.0\.204/32' "$TEST_TMP/logs/node2.log" || die 'the resumed owner kept its old address'
kill -0 "${LCS_PIDS[1]}" || die 'the resumed owner stopped'
vip1_untouched 'the resumed owner'
cleanup_cluster

log 'a reachable owner which cannot stop its resource blocks only that change'
TEST_TMP="$(mktemp -d "${TMPDIR:-/tmp}/lcs-it-stuck.XXXXXX")"
PORT_BASE=$((PORT_BASE + 20))
export LCS_EXTRA_ENV_node2="LCS_VIP_FAIL_DEL_FILE=$TEST_TMP/fail"
begin
touch "$TEST_TMP/fail"
result=0
timeout 40 "$LCS" -s "$(node_socket node1)" --json resource update vip2 address=127.0.0.205/32 >"$TEST_TMP/update.json" || result=$?
(( result == 2 )) || die "a blocked change reported $result instead of pending"
"$LCS" -s "$(node_socket node1)" status | grep -Fq 'quorum: yes' || die 'a blocked change cost the cluster its quorum'
vip1_untouched 'a blocked change'
! node_status_has node1 '127.0.0.205/32 dev=lo state=active' || die 'the replacement started beside the old address'
log 'repairing the owner completes the change'
rm "$TEST_TMP/fail"
wait_until 60 'replaced vip2 after repair' node_status_has node1 'vip2 127.0.0.205/32 dev=lo state=active owner='
vip1_untouched 'the repaired change'
log 'changes with a stuck owner passed'
