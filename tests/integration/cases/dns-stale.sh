#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

# node3 takes the place of node2 while the name of node2 is still looked up.
"${CC:-cc}" -shared -fPIC -Wall -Wextra "$ROOT_DIR/tests/integration/helpers/redirect.c" -o "$TEST_TMP/redirect.so" -ldl
export LCS_DNS_SLOW="$TEST_TMP/dns-slow"
LD_PRELOAD="$TEST_TMP/redirect.so" start_waiting_hosts node1 node2 node3
on node1 cluster init address=127.0.0.1 >/dev/null
LD_PRELOAD="$TEST_TMP/redirect.so" "$LCS" -s "$(node_socket node1)" host add node2.test port="$(node_port node2)" >/dev/null
wait_for_hosts node1 '1:node1:online 2:node2:online'
touch "$LCS_DNS_SLOW"
kill -HUP "${LCS_PIDS[0]}"; sleep 0.2
on node1 host remove node2 >/dev/null
add_host node1 node3 >"$TEST_TMP/add.out" 2>&1 & add=$!
wait_until 10 'node3 in use' node_status_has node1 'node3 role='
rm "$LCS_DNS_SLOW"
wait "$add" || die "the new host could not join: $(cat "$TEST_TMP/add.out")"
! grep -Fq 'peer node3 address 127.0.0.1: installed' "$TEST_TMP/logs/node1.log" || die 'node3 got the address of node2'
kill_host node3; start_host node3
wait_for_hosts node1 '1:node1:online 3:node3:online'
log 'late answer for a removed host passed'
