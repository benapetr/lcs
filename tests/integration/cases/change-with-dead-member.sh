#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

# Use a lease long enough for running resources to outlive a planned reconnect.
LEASE_MS=4000 RENEW_MS=500 PEER_TIMEOUT_MS=1500

epoch()
{
    status_text "$1" | sed -n "s/^ *$2 .* state=active owner=$3 epoch=\([0-9]*\).*/\1/p"
}

change()
{
    timeout 30 "$LCS" -s "$(node_socket node1)" resource "$@" >/dev/null || die "resource $1 failed without node2"
    [[ "$(epoch node1 vip1 node1)" == "$vip1_epoch" ]] || die "resource $1 interrupted the unrelated vip1"
}

# Never may two daemons believe that they run the same resource.
single_owner()
{
    local node owners
    owners="$(for node in "$@"; do status_text "$node" | sed -n "s/.*vip2 .* state=active owner=\(node[0-9]\).*/\1/p"; done | sort -u | wc -l)"
    (( owners <= 1 )) || die 'members disagree about the vip2 owner'
}

start_cluster
wait_for_admission node1 node2 node3
wait_for_owner node1 node1
before="$(epoch node1 vip1 node1)"
"$LCS" -s "$(node_socket node1)" resource create vip2 vip address=127.0.0.204/32 interface=lo home_node=node2 >/dev/null
wait_until 20 'vip2 on its home node' node_status_has node1 'vip2 127.0.0.204/32 dev=lo state=active owner=node2'
wait_until 20 'all members healthy' "$LCS" -s "$(node_socket node1)" nrpe >/dev/null
vip1_epoch="$(epoch node1 vip1 node1)"
[[ "$vip1_epoch" == "$before" ]] || die 'an ordinary change interrupted the unrelated vip1'

log 'killing the owner of vip2 without a clean shutdown'
kill -9 "${LCS_PIDS[1]}"
started=$SECONDS
change update vip2 address=127.0.0.205/32
# node2 may have held a lease for the old address until it expired. Its
# replacement must not start any earlier.
wait_until 30 'replaced vip2 on the surviving member' node_status_has node1 'vip2 127.0.0.205/32 dev=lo state=active owner=node1'
(( SECONDS - started >= 4 )) || die 'replacement started before the dead owner lost its lease'
change create vip3 vip address=127.0.0.206/32 interface=lo
change delete vip3
wait_for_quorum node1

log 'a surviving full member restarts while the other one is still down'
stop_node node1
start_node node1
LCS_PIDS[0]="${LCS_PIDS[-1]}"
wait_for_socket node1
wait_for_admission node1
wait_until 20 'vip1 after restart' node_status_has node1 'vip1 127.0.0.200/32 dev=lo state=active owner=node1'

log 'the dead member returns with old definitions and must catch up first'
start_node node2
LCS_PIDS[1]="${LCS_PIDS[-1]}"
wait_for_socket node2
wait_for_admission node2
"$LCS" -s "$(node_socket node2)" --json config status | python3 -c '
import json, sys
s = json.load(sys.stdin)
assert s["committed_revision"] == s["applied_revision"] == 5, s'
awk '/recovery admitted/ { exit } /activated VIP/ { bad = 1; exit } END { exit bad }' "$TEST_TMP/logs/node2.log" ||
    die 'returning member hosted a resource before catching up'
for attempt in 1 2 3 4 5; do single_owner node1 node2; sleep 0.5; done
for node in node1 node2 node3; do
    ! grep -Fq 'distributed resource manager failed:' "$TEST_TMP/logs/$node.log" || die "$node manager failed"
done
log 'changes with a dead full member passed'
