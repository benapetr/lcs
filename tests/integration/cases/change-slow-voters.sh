#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

# Changes and catching up need a majority of working hosts, whichever these are.
"${CC:-cc}" -shared -fPIC -Wall -Wextra "$ROOT_DIR/tests/integration/helpers/bad_storage.c" -o "$TEST_TMP/bad_storage.so" -ldl
start_bad() { LD_PRELOAD="$TEST_TMP/bad_storage.so" LCS_BAD_STORAGE="$TEST_TMP/$1" start_host "$1"; }
committed() { on "$1" --json config status 2>/dev/null | python3 -c 'import json,sys; print(json.load(sys.stdin)["committed_revision"])' 2>/dev/null; }
active() { on "$1" --json config status 2>/dev/null | grep -Fq '"application_state":"active"'; }
same_revision() { [[ -n "$(committed "$1")" && "$(committed "$1")" == "$(committed "$2")" ]]; }
healthy() { local node; for node in node1 node2 node3; do hosts_are "$node" '1:node1:online 2:node2:online 3:node3:online' && active "$node" && same_revision node1 "$node" || return 1; done; }

require_binaries; mkdir -p "$TEST_TMP/logs"
for node in node1 node2 node3; do write_bare_config "$node"; start_bad "$node"; done
for node in node1 node2 node3; do wait_until_waiting "$node"; done
on node1 cluster init >/dev/null
create_vip1 node1
add_host node1 node2 >/dev/null
add_host node1 node3 role=quorum-only >/dev/null
wait_until 20 'a healthy cluster' healthy

log 'the first voter stalls, the slower one does not'
touch "$TEST_TMP/node3.hang-accept" "$TEST_TMP/node1.lag"
timeout 40 "$LCS" -s "$(node_socket node2)" resource update vip1 priority=2 >/dev/null || die 'the change failed'
rm "$TEST_TMP/node3.hang-accept" "$TEST_TMP/node1.lag"
wait_until 20 'a healthy cluster' healthy

log 'the only working voter returns while the change waits'
kill_host node1
wait_until 10 'node1 offline' node_status_has node2 'node1 role=full-member state=offline'
touch "$TEST_TMP/node3.hang"
(timeout 40 "$LCS" -s "$(node_socket node2)" resource update vip1 priority=3 >"$TEST_TMP/change" 2>&1) & change=$!
sleep 2; start_bad node1
wait "$change" || die "the change failed: $(cat "$TEST_TMP/change")"
rm "$TEST_TMP/node3.hang"
wait_until 25 'a healthy cluster' healthy

for bad in node1 node2; do
    other=node2; [[ "$bad" == node2 ]] && other=node1
    log "a host returns while the storage of $bad hangs"
    kill_host node3
    wait_until 10 'node3 offline' node_status_has "$other" 'node3 role=quorum-only state=offline'
    on "$other" resource update vip1 "priority=1${bad#node}" >/dev/null
    wait_until 10 "$bad to know the change" same_revision "$bad" "$other"
    before="$(committed "$other")"; touch "$TEST_TMP/$bad.hang"
    # Another change keeps the hanging writer and the proposing host busy.
    (timeout 40 "$LCS" -s "$(node_socket "$other")" resource update vip1 "priority=2${bad#node}" >/dev/null 2>&1 || true) & change=$!
    sleep 1; start_bad node3
    wait_until 12 'node3 to catch up' bash -c "(( \$('$LCS' -s '$(node_socket node3)' --json config status 2>/dev/null | python3 -c 'import json,sys; print(json.load(sys.stdin)[\"committed_revision\"])' 2>/dev/null || echo 0) >= $before ))"
    rm "$TEST_TMP/$bad.hang"; wait "$change"
    wait_until 25 'a healthy cluster' healthy
done
log 'changes with slow voters passed'
