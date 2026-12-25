#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

# Losing the process which writes the configuration only delays a change.
"${CC:-cc}" -shared -fPIC -Wall -Wextra "$ROOT_DIR/tests/integration/helpers/bad_storage.c" -o "$TEST_TMP/bad_storage.so" -ldl
start_bad() { LD_PRELOAD="$TEST_TMP/bad_storage.so" LCS_BAD_STORAGE="$TEST_TMP/$1" start_host "$1"; }
runs() { kill -0 "${LCS_PIDS[$1]}" 2>/dev/null || die "node$(($1 + 1)) exited"; }
writer() { pgrep -P "${LCS_PIDS[0]}" | head -n 1; }
has_writer() { [[ -n "$(writer)" ]]; }

require_binaries; mkdir -p "$TEST_TMP/logs"
for node in node1 node2; do write_bare_config "$node"; start_bad "$node"; done
for node in node1 node2; do wait_until_waiting "$node"; done
on node1 cluster init >/dev/null
create_vip1 node1
add_host node1 node2 >/dev/null

log 'the writer is killed three times during a change'
touch "$TEST_TMP/node1.hang"
timeout 40 "$LCS" -s "$(node_socket node1)" resource create one vip address=127.0.1.1/32 interface=lo >"$TEST_TMP/change" 2>&1 & change=$!
for i in 1 2 3; do wait_until 10 'a writer' has_writer; kill -9 "$(writer)"; sleep 0.5; done
rm "$TEST_TMP/node1.hang"
wait "$change" || die "the change failed: $(cat "$TEST_TMP/change")"

log 'no process can be started for a while'
limit="$(prlimit --pid "${LCS_PIDS[0]}" --nproc --output SOFT --noheadings | tr -d ' ')"
prlimit --pid "${LCS_PIDS[0]}" --nproc=1:
timeout 40 "$LCS" -s "$(node_socket node1)" resource update one priority=5 >"$TEST_TMP/change" 2>&1 & change=$!
sleep 3; runs 0
prlimit --pid "${LCS_PIDS[0]}" --nproc="$limit":
wait "$change" || die "the change failed: $(cat "$TEST_TMP/change")"
runs 0; runs 1
wait_for_owner node2 node1
vip1_started_times 1
log 'storage writer passed'
