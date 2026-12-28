#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

# "resource move" answers when the resource runs or could not start, not before.
hook="$TEST_TMP/start.sh"
printf '#!/bin/bash\nread -r seconds status 2>/dev/null <"%s/$LCS_NODE.start" || exit 0\nsleep "$seconds"; exit "$status"\n' "$TEST_TMP" >"$hook"; chmod +x "$hook"
start_takes() { echo "$2 $3" >"$TEST_TMP/$1.start"; }
code() { python3 -c 'import json,sys; s=json.load(sys.stdin); print(s["code"], s["context"]["value"])' <<<"$1"; }
starting() { node_status_has node1 "state=starting owner=$1"; }
returns_home() { ! node_status_has node1 'home_blocked=yes'; }
prepare_cluster
for node in node1 node2 node3; do
    sed -i 's/^hook_timeout_ms.*/hook_timeout_ms = 8000/' "$(node_config "$node")"
    printf 'pre_start = %s\nhome_node = node1\n' "$hook" >>"$(node_config "$node")"; start_host "$node"
done
wait_for_admission node1 node2 node3
wait_for_owner node1 node1

log 'a failed start is reported with its reason, and the resource still belongs at home'
start_takes node2 1 1
output="$(on node1 --json resource move vip1 node2)" && die "a failed move was reported as completed: $output"
[[ "$(code "$output")" == 'move-failed the pre_start hook failed' ]] || die "unexpected answer: $output"
wait_for_owner node1 node1
wait_until 5 'the resource to belong at home again' returns_home
on node2 resource start vip1 >/dev/null
refused 'the move failed: the pre_start hook failed' on node2 resource move vip1 node2
wait_for_owner node1 node1
on node2 resource start vip1 >/dev/null

log 'a slow start is awaited, from both hosts, and the resource stays there'
start_takes node2 2 0
[[ "$(on node1 resource move vip1 node2)" == 'move completed' ]] || die 'the move did not complete'
node_status_has node2 'state=active owner=node2' || die 'the move was reported before the resource ran'
start_takes node1 2 0
[[ "$(on node2 resource move vip1 node1)" == 'move completed' ]] || die 'the move back did not complete'
node_status_has node1 'state=active owner=node1' || die 'the move back was reported before the resource ran'
start_takes node2 4 0
timeout 0.7 "$LCS" -s "$(node_socket node1)" resource move vip1 node2 && die 'the start was not awaited'
wait_until 5 'the start on node2' starting node2
sleep 1 # Longer than a renewal, which must not make it look active.
starting node2 || die 'another host reports a starting resource as running'
starts="$(grep -c 'started pre-start hook' "$TEST_TMP/logs/node2.log")"
[[ "$(on node2 resource move vip1 node2)" == 'move completed' ]] || die 'a repeated move did not join the first one'
[[ "$(grep -c 'started pre-start hook' "$TEST_TMP/logs/node2.log")" == "$starts" ]] || die 'a repeated move started the resource again'
sleep 2
wait_for_owner node1 node2

log 'a stop and a configuration change end the wait'
start_takes node1 5 0
on node2 resource move vip1 node1 >"$TEST_TMP/move.out" 2>&1 & move=$!
wait_until 5 'the start on node1' starting node1
on node2 resource create other vip address=127.0.0.201/32 interface=lo >/dev/null
wait "$move" || die "a move was reported as failed because of a change: $(cat "$TEST_TMP/move.out")"
grep -Fq 'still starting' "$TEST_TMP/move.out" || die "unexpected answer: $(cat "$TEST_TMP/move.out")"
wait_for_owner node2 node1
start_takes node2 5 0
on node1 resource move vip1 node2 >"$TEST_TMP/move.out" 2>&1 & move=$!
wait_until 5 'the start on node2' starting node2
on node1 resource stop vip1 >/dev/null
wait "$move" && die 'the move of a stopped resource was reported as completed'
grep -Fq 'administratively stopped' "$TEST_TMP/move.out" || die "unexpected answer: $(cat "$TEST_TMP/move.out")"
log 'move results passed'
