#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap 'kill -CONT "${LCS_PIDS[@]}" 2>/dev/null || true; cleanup_cluster' EXIT

# A host which was removed while it was away is told so, whatever its revision and
# whichever addresses are accepted. The secret is not valid UTF-8 on purpose.
"${CC:-cc}" -shared -fPIC -Wall -Wextra "$ROOT_DIR/tests/integration/helpers/redirect.c" -o "$TEST_TMP/redirect.so" -ldl
start_at() { LD_PRELOAD="$TEST_TMP/redirect.so" LCS_TEST_SOURCE="$(at "${1#node}")" start_host "$1"; }
at() { echo "127.0.0.$1"; }
add_at() { timeout 70 "$LCS" -s "$(node_socket "$1")" host add "$(at "$2")" port="$(node_port "node$2")" "${@:3}"; }
revision() { on "$1" config export | python3 -c 'import json,sys; print(json.load(sys.stdin)["revision"])'; }
restart() { kill_host "$1"; start_at "$1"; }

require_binaries; mkdir -p "$TEST_TMP/logs"
for i in 1 2 3 4; do
    write_bare_config "node$i" 'peers_only = true' $'secret = h\xe9llo'
    sed -i "s/^bind = .*/bind = $(at "$i")/" "$(node_config "node$i")"; start_at "node$i"
done
for i in 1 2 3 4; do wait_until_waiting "node$i"; done
on node1 cluster init address="$(at 1)" >/dev/null || die 'cannot create a cluster with this secret'
create_vip1 node1
add_at node1 2 >/dev/null; add_at node1 3 >/dev/null
wait_for_hosts node2 '1:node1:online 2:node2:online 3:node3:online'

log 'a host with an older list does not remove one which was added since'
kill_host node1
wait_for_hosts node2 '1:node1:offline 2:node2:online 3:node3:online'
add_at node2 4 >/dev/null
wait_for_hosts node3 '1:node1:offline 2:node2:online 3:node3:online 4:node4:online'
kill_host node2; kill_host node3
# With peers_only it would not even listen to node4, which it never knew.
sed -i 's/^peers_only = true/peers_only = false/' "$(node_config node1)"; start_at node1
wait_until 20 'node1 to answer node4' grep -Fq 'telling a removed host to leave' "$TEST_TMP/logs/node1.log"
sleep 1; ! host_waits node4 || die 'node4 left because of an older list'
sed -i 's/^peers_only = false/peers_only = true/' "$(node_config node1)"; restart node1
start_at node2; start_at node3
for node in node1 node4; do wait_for_hosts "$node" '1:node1:online 2:node2:online 3:node3:online 4:node4:online'; done

log 'removed while away'
kill_host node4
wait_for_hosts node1 '1:node1:online 2:node2:online 3:node3:online 4:node4:offline'
on node1 host remove node4 >/dev/null
start_at node4; wait_until_waiting node4

log 'removed while away, and all others restarted since: host add tells it'
add_at node1 4 >/dev/null; kill_host node4
wait_for_hosts node1 '1:node1:online 2:node2:online 3:node3:online 5:node4:offline'
on node1 host remove node4 >/dev/null
for node in node1 node2 node3; do restart "$node"; done
for node in node1 node2 node3; do wait_for_hosts "$node" '1:node1:online 2:node2:online 3:node3:online'; done
start_at node4; wait_until 10 'node4 to run' node_status_has node4 'quorum: no'
add_at node1 4 >/dev/null || die 'node4 cannot be added again'
wait_for_hosts node4 '1:node1:online 2:node2:online 3:node3:online 6:node4:online'
on node1 host remove node4 >/dev/null; wait_until_waiting node4; kill_host node4
for node in node1 node2 node3; do wait_for_hosts "$node" '1:node1:online 2:node2:online 3:node3:online'; done

log 'a forced removal by a host which missed the latest changes'
kill -STOP "${LCS_PIDS[2]}"
wait_until 10 'node3 offline' hosts_are node1 '1:node1:online 2:node2:online 3:node3:offline'
for priority in 5 6 7; do timeout 40 "$LCS" -s "$(node_socket node1)" resource update vip1 "priority=$priority" >/dev/null || die 'a change failed'; done
newer="$(revision node1)"
kill_host node1; kill_host node2; kill -CONT "${LCS_PIDS[2]}"
wait_until 20 'node3 without quorum' node_status_has node3 'quorum: no'
on node3 host remove node1 node2 --force >/dev/null
wait_for_owner node3 node3
(( $(revision node3) < newer )) || die 'node3 is not behind; this test shows nothing'
starts="$(vip1_starts)"
for node in node1 node2; do start_at "$node"; wait_until_waiting "$node"; done
vip1_started_times "$starts"
add_at node3 1 >/dev/null
wait_for_hosts node1 '3:node3:online 7:node1:online'
log 'removal notices passed'
