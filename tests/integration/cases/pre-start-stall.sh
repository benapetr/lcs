#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap 'kill -CONT "${LCS_PIDS[@]}" 2>/dev/null || true; cleanup_cluster' EXIT

# A host which stalls while pre_start runs does not start the service afterwards:
# its lease ended, and another host runs it.
hook="$TEST_TMP/start.sh"
printf '#!/bin/sh\necho "$LCS_NODE" >>"%s/hooks"\nsleep 0.8\n' "$TEST_TMP" >"$hook"; chmod +x "$hook"
prepare_cluster
for node in node1 node2 node3; do
    printf '\n[service app]\nsystemd_unit = app.service\npre_start = %s\n' "$hook" >>"$(node_config "$node")"
    start_host "$node"
done
runs() { node_status_has node2 "app type=service unit=app.service state=active owner=$1"; }
wait_for_admission node1 node2 node3
wait_until 20 'the service' runs node
on node2 resource move app node2 >/dev/null
units() { grep -c 'dry-run systemd.*app\.service' "$TEST_TMP/logs/node1.log" || true; }
before="$(units)"; : >"$TEST_TMP/hooks"
on node1 resource move app node1 >/dev/null 2>&1 & client=$!
wait_until 10 'the hook on node1' grep -q node1 "$TEST_TMP/hooks"
kill -STOP "${LCS_PIDS[0]}"
wait_until 20 'node2 to take over' runs node2
kill -CONT "${LCS_PIDS[0]}"
wait "$client" 2>/dev/null || true
sleep 3
[[ "$(units)" == "$before" ]] || die 'node1 touched the service although its lease had ended'
runs node2 || die 'the service was interrupted'
log 'stall during pre_start passed'
