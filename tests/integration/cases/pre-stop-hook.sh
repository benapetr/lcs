#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

# The resource runs until its pre_stop hook ended.
hook="$TEST_TMP/pre.sh"
printf '#!/bin/sh\nsleep 2\necho "$LCS_EPOCH" >>"%s/hooks"\n' "$TEST_TMP" >"$hook"; chmod +x "$hook"
removed() { grep -c 'VIP del 127.0.0.200/32' "$TEST_TMP/logs/node1.log" || true; }
hook_ended() { [[ -s "$TEST_TMP/hooks" ]]; }
prepare_cluster
for node in node1 node2 node3; do sed -i 's/^hook_timeout_ms.*/hook_timeout_ms = 5000/' "$(node_config "$node")"; done
for node in node1 node2 node3; do printf 'pre_stop = %s\nhome_node = node1\n' "$hook" >>"$(node_config "$node")"; start_host "$node"; done
wait_for_admission node1 node2 node3
wait_for_owner node1 node1
rm -f "$TEST_TMP/hooks"

log 'a stop waits for the hook, longer than a lease'
before="$(removed)"
on node1 resource stop vip1 >/dev/null
sleep 1.5
[[ "$(removed)" == "$before" ]] && ! hook_ended || die 'the VIP was removed before the hook ended'
wait_until 5 'the hook to end' hook_ended
wait_until 5 'the VIP to stop' node_status_has node2 'state=stopped owner=-'

log 'a start during the hook gives one clean restart'
on node1 resource start vip1 >/dev/null; wait_for_owner node2 node1
before="$(removed)" starts="$(vip1_starts)"
on node1 resource stop vip1 >/dev/null; sleep 0.3; on node1 resource start vip1 >/dev/null
sleep 5
wait_for_owner node2 node1
[[ "$(removed)" == "$((before + 1))" && "$(vip1_starts)" == "$((starts + 1))" ]] || die 'the old hook stopped the new activation'
log 'a move waits for the hook, also of a dependent resource'
on node1 resource create child vip address=127.0.0.201/32 interface=lo depends_on=vip1 pre_stop="$hook" >/dev/null
wait_until 10 'the child to run' node_status_has node1 'child 127.0.0.201/32 dev=lo state=active owner=node1'
rm -f "$TEST_TMP/hooks"; before="$(removed)"; started=$SECONDS
[[ "$(on node1 resource move vip1 node2)" == 'move completed' ]] || die 'the move failed'
[[ "$(grep -c . "$TEST_TMP/hooks")" == 2 ]] || die "$(cat "$TEST_TMP/hooks" 2>/dev/null | wc -l) of 2 hooks ran"
(( SECONDS - started >= 4 )) || die 'the move did not wait for the hooks'
[[ "$(removed)" == "$((before + 1))" ]] || die 'the VIP was not removed exactly once'
wait_until 10 'the child to follow' node_status_has node1 'child 127.0.0.201/32 dev=lo state=active owner=node2'

log 'without quorum, the hook of a move does not delay the stop'
on node2 resource move vip1 node1 >/dev/null 2>&1 & move=$!
wait_until 5 'the stop on node2' node_status_has node2 'dev=lo state=stopping'
dels() { grep -c 'VIP del 127.0.0.200/32' "$TEST_TMP/logs/node2.log"; }
before="$(dels)"; gone() { (( $(dels) > before )); }
kill_host node1; kill_host node3
wait_until 3 'the VIP to be removed at once' gone
grep -Fq 'cancelling pre-stop hook' "$TEST_TMP/logs/node2.log" || die 'the hook was not cancelled'
wait "$move" 2>/dev/null || true
log 'pre-stop hook passed'
