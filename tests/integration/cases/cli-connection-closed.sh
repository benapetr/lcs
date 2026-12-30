#!/usr/bin/env bash
# The daemon closes the connection without an answer, for example because too
# many others are open. Commands say so instead of ending without a message.
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap 'kill "$server" 2>/dev/null || true; cleanup_cluster' EXIT

require_binaries
python3 - "$TEST_TMP/closing.sock" <<'PY' & server=$!
import socket,sys
s=socket.socket(socket.AF_UNIX); s.bind(sys.argv[1]); s.listen(64)
while True: s.accept()[0].close()
PY
wait_until 5 'the socket' test -S "$TEST_TMP/closing.sock"
# Whether the command still can send depends on timing, so try repeatedly.
for attempt in {1..25}; do
    for command in 'status' 'nrpe' 'config status' 'config export' 'host list' 'reload' 'resource stop vip1' 'resource move vip1 node1' 'config request-status a'; do
        result=0
        # shellcheck disable=SC2086
        timeout 5 "$LCS" -s "$TEST_TMP/closing.sock" $command >"$TEST_TMP/out" 2>&1 || result=$?
        (( result >= 1 && result <= 3 )) || die "'$command' ended with $result"
        [[ -s "$TEST_TMP/out" ]] || die "'$command' printed nothing"
    done
done
log 'closed connections are reported'
