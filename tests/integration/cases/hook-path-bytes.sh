#!/usr/bin/env bash
# Hook paths may hold any bytes, but JSON only valid UTF-8. Such paths must
# survive the conversion, commands, a restart, and an export with its import.
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

HOOKS="$TEST_TMP/"$'caf\xe9'
write_hook()
{
    printf '#!/bin/sh\necho "$LCS_NODE" >>"%s"\n' "$TEST_TMP/$2" >"$1"
    chmod +x "$1"
}
start_all() { LCS_PIDS=(); for node in node1 node2 node3; do start_node "$node"; done; }
runs() { node_status_has "$1" 'vip1 127.0.0.200/32 dev=lo state=active'; }
hook_is()
{
    on "$1" config export 2>/dev/null | python3 -c '
import json,os,sys
value=json.load(sys.stdin)["resources"]["vip1"][sys.argv[1]]
assert bytes.fromhex(value["hex"])==os.fsencode(sys.argv[2])
' "$2" "$3" 2>/dev/null
}

prepare_cluster
mkdir "$HOOKS"
write_hook "$HOOKS/start" started
write_hook "$HOOKS/stop" stopped
for node in node1 node2 node3; do printf 'pre_start = %s\n' "$HOOKS/start" >>"$(node_config "$node")"; done
start_all
for node in node1 node2 node3; do wait_for_admission "$node"; done
wait_until 15 'vip1 to run after the conversion' runs node1
[[ -s "$TEST_TMP/started" ]] || die 'pre_start did not run'
for node in node1 node2 node3; do hook_is "$node" pre_start "$HOOKS/start" || die "$node has another pre_start"; done

log 'setting another hook, and repeating the same request'
for attempt in 1 2; do
    on node1 --request-id set-hook resource update vip1 "pre_stop=$HOOKS/stop" >/dev/null || die "attempt $attempt failed"
done
wait_until 15 'node2 to use the new hook' hook_is node2 pre_stop "$HOOKS/stop"
on node1 resource stop vip1 >/dev/null
wait_until 10 'pre_stop to run' test -s "$TEST_TMP/stopped"
on node1 resource start vip1 >/dev/null

log 'restarting all hosts'
for pid in "${LCS_PIDS[@]}"; do kill "$pid"; done
for pid in "${LCS_PIDS[@]}"; do wait "$pid" || true; done
start_all
for node in node1 node2 node3; do wait_for_admission "$node"; done
wait_until 15 'vip1 to run after the restart' runs node1
hook_is node1 pre_stop "$HOOKS/stop" || die 'the hook was lost by the restart'

log 'importing an export'
on node1 config export >"$TEST_TMP/export.json"
"$LCS" -c "$(node_config node1)" config validate "$TEST_TMP/export.json" >/dev/null
on node1 resource update vip1 pre_start= pre_stop= >/dev/null
on node1 config import "$TEST_TMP/export.json" >/dev/null
wait_until 15 'node2 to use the imported hooks' hook_is node2 pre_start "$HOOKS/start"
hook_is node2 pre_stop "$HOOKS/stop" || die 'the import lost pre_stop'
log 'hook paths which are not valid UTF-8 work everywhere'
