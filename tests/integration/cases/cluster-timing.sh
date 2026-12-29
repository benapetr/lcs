#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

# Lease timing is agreed by the cluster and can be changed while it runs.
timing() { on "$1" config export | python3 -c 'import json,sys; t=json.load(sys.stdin)["timing"]; print(t["lease_ms"], t["renew_ms"], t["peer_timeout_ms"])'; }
timing_is() { local node; for node in $1; do [[ "$(timing "$node" 2>/dev/null)" == "$2" ]] || return 1; done; }
owner() { status_text "$1" 2>/dev/null | sed -nE 's/^ *vip1 .* state=active owner=(\S+).*/\1/p'; }
moved_from() { local now; now="$(owner "$1")"; [[ -n "$now" && "$now" != "$2" ]]; }
other_than() { [[ "$1" == node1 ]] && echo node2 || echo node1; }
failover_ms()
{
    local old other start; old="$(owner node3)"; other="$(other_than "$old")"; start="$(date +%s%3N)"
    kill_host "$old"
    wait_until 25 'the failover' moved_from "$other" "$old"
    took=$(($(date +%s%3N) - start)); stopped="$old"
}
unharmed()
{
    vip1_started_times "$starts"
    ! grep -hE 'rejecting state snapshot|because lease|because renewed|lease expired' "$TEST_TMP"/logs/node*.log || die 'the change disturbed a lease'
}
prepare_cluster
for node in node1 node2 node3; do start_host "$node"; done
wait_for_admission node1 node2 node3
wait_until 20 'vip1' eval '[[ -n "$(owner node3)" ]]'
starts="$(vip1_starts)"
timing_is 'node1 node2 node3' "$LEASE_MS $RENEW_MS $PEER_TIMEOUT_MS" || die 'the conversion changed the timing'

log 'impossible values are refused, and equal ones change nothing'
refused 'lower than lease_ms' on node1 cluster set lease_ms=1000 renew_ms=1000
refused '500 to 300000' on node1 cluster set peer_timeout_ms=1
refused 'full member' on node3 cluster set lease_ms=9000
[[ "$(on node1 cluster set lease_ms="$LEASE_MS")" == 'cluster timing unchanged' ]] || die 'an equal value was a change'

log 'a longer lease delays the failover'
on node1 cluster set lease_ms=9000 renew_ms=1000 >/dev/null
wait_until 10 'the new timing everywhere' timing_is 'node1 node2 node3' "9000 1000 $PEER_TIMEOUT_MS"
sleep 2; unharmed
failover_ms
(( took > 6500 )) || die "the resource moved after $took ms although its lease was longer"

log 'a host which was away takes over the new timing, also a much longer timeout'
on node3 config export >/dev/null
on "$(other_than "$stopped")" cluster set peer_timeout_ms=30000 >/dev/null
start_host "$stopped"
wait_until 30 'the returned host' timing_is 'node1 node2 node3' '9000 1000 30000'
wait_for_admission node1 node2 node3
grep -Fq 'change them with lcs cluster set' "$TEST_TMP/logs/$stopped.log" || die 'no hint about the values in the file'

log 'a shorter lease does not interrupt the resource, and the failover is faster'
starts="$(vip1_starts)"; for node in node1 node2 node3; do : >"$TEST_TMP/logs/$node.log"; done; starts=0
on node1 cluster set lease_ms=1200 renew_ms=300 peer_timeout_ms=1200 >/dev/null
wait_until 10 'the short timing everywhere' timing_is 'node1 node2 node3' '1200 300 1200'
sleep 3; unharmed
failover_ms
(( took < 6500 )) || die "the resource needed $took ms with a short lease"

log 'a new host takes the timing of the cluster'
start_host "$stopped"
# It waits as long as leases under its previous timings could last, 9 + 30 seconds.
for node in node1 node2 node3; do wait_until 60 "$node admission" node_admitted "$node"; done
write_bare_config node4; start_host node4; wait_until_waiting node4
add_host node1 node4 >/dev/null
wait_until 15 'the new host' timing_is node4 '1200 300 1200'
log 'cluster timing passed'
