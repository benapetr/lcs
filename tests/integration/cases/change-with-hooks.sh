#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

# A change waits for a running hook in the old configuration, where leases are renewed.
hook="$TEST_TMP/slow.sh"
printf '#!/bin/sh\nsleep 6\n' >"$hook"; chmod +x "$hook"
prepare_cluster
for node in node1 node2 node3; do sed -i 's/^hook_timeout_ms.*/hook_timeout_ms = 10000/' "$(node_config "$node")"; start_host "$node"; done
wait_for_admission node1 node2 node3
wait_for_owner node1 node1; sleep 1
starts="$(vip1_starts)"
on node1 resource create slow vip address=127.0.1.1/32 interface=lo post_start="$hook" >/dev/null
wait_until 10 'the slow hook' grep -Fq 'started post-start hook for resource slow' "$TEST_TMP/logs/node1.log"
timeout 30 "$LCS" -s "$(node_socket node2)" resource create other vip address=127.0.1.2/32 interface=lo >/dev/null || die 'the change failed'
sleep 2
[[ "$(vip1_starts)" == "$starts" ]] || die 'an unrelated resource was interrupted'
! grep -Fq 'dropping resource' "$TEST_TMP/logs/node1.log" || die 'a lease was lost while the change waited'

log 'a missing hook of a deleted resource does not block a restart'
on node1 resource delete slow >/dev/null
rm "$hook"
kill_host node1; start_host node1
wait_for_admission node1
timeout 30 "$LCS" -s "$(node_socket node2)" resource update other priority=5 >/dev/null || die 'a later change was blocked'
log 'changes with hooks passed'
