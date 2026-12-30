#!/usr/bin/env bash
# A pre_stop hook waits for a cancelled post_start hook to end. When quorum is
# lost then, the VIP is removed at once and the waiting hook does not run later.
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

"${CC:-cc}" -shared -fPIC -Wall -Wextra "$ROOT_DIR/tests/integration/helpers/redirect.c" -o "$TEST_TMP/redirect.so" -ldl
printf '#!/bin/sh\necho started >"%s/post-start"\nexec sleep 20\n' "$TEST_TMP" >"$TEST_TMP/post-start.sh"
printf '#!/bin/sh\necho started >"%s/pre-stop"\n' "$TEST_TMP" >"$TEST_TMP/pre-stop.sh"
chmod +x "$TEST_TMP"/*.sh
require_binaries
mkdir -p "$TEST_TMP/logs"
for node in node1 node2; do
    write_bare_config "$node"
    sed -i 's/^hook_timeout_ms = .*/hook_timeout_ms = 30000/' "$(node_config "$node")"
done
LD_PRELOAD="$TEST_TMP/redirect.so" LCS_TEST_SLOW_KILL=3000 start_host node1
start_host node2
wait_until_waiting node1; wait_until_waiting node2
on node1 cluster init >/dev/null
add_host node1 node2 >/dev/null
on node1 resource create vip1 vip address=127.0.0.200/32 interface=lo home_node=node1 \
    post_start="$TEST_TMP/post-start.sh" pre_stop="$TEST_TMP/pre-stop.sh" >/dev/null
wait_until 15 'the post_start hook' test -e "$TEST_TMP/post-start"
sleep 1

on node1 resource stop vip1 >/dev/null
[[ ! -e "$TEST_TMP/pre-stop" ]] || die 'the cancelled hook ended too early for this test'
kill_host node2
removed() { grep -Fq 'VIP del 127.0.0.200/32' "$TEST_TMP/logs/node1.log"; }
wait_until 3 'the removal of the VIP' removed
wait_until 6 'the end of the cancelled hook' grep -Fq 'post-start hook for resource vip1 completed' "$TEST_TMP/logs/node1.log"
sleep 1
[[ ! -e "$TEST_TMP/pre-stop" ]] || die 'the pre_stop hook ran after the VIP was removed'
log 'a queued hook does not run after an immediate stop'
