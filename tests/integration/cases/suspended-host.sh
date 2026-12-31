#!/usr/bin/env bash
# The monotonic clock stands still while a system is suspended, but the leases
# of a host run out for the others. After waking up it must not trust its own.
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

"${CC:-cc}" -shared -fPIC -Wall -Wextra "$ROOT_DIR/tests/integration/helpers/redirect.c" -o "$TEST_TMP/redirect.so" -ldl
require_binaries
mkdir -p "$TEST_TMP/logs"
# Alone, so that no closed connection tells the host what happened.
write_bare_config node1
LD_PRELOAD="$TEST_TMP/redirect.so" LCS_TEST_SUSPENDED="$TEST_TMP/suspended" start_host node1
wait_until_waiting node1
on node1 cluster init >/dev/null
create_vip1 node1
sleep 1
! grep -Fq 'dropping resource' "$TEST_TMP/logs/node1.log" || die 'the VIP was interrupted before the test'

kill -STOP "${LCS_PIDS[0]}"
sleep 4
echo 4 >"$TEST_TMP/suspended"
kill -CONT "${LCS_PIDS[0]}"
wait_until 2 'the host to notice that its lease ended' \
    grep -Fq 'dropping resource vip1 because local lease expired' "$TEST_TMP/logs/node1.log"
wait_for_owner node1 node1
log 'a resumed host does not trust its old leases'
