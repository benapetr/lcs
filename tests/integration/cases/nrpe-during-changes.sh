#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

# Monitoring stays quiet while a healthy cluster changes its configuration, and
# reports a host which is really gone.
start_waiting_hosts node1 node2 node3
on node1 cluster init >/dev/null
create_vip1 node1
add_host node1 node2 >/dev/null
add_host node1 node3 role=quorum-only >/dev/null
for node in node1 node2 node3; do wait_until 20 "$node to be healthy" on "$node" nrpe >/dev/null; done

watch() { while [[ ! -e "$TEST_TMP/enough" ]]; do on "$1" nrpe >>"$TEST_TMP/nrpe-$1" 2>&1 || true; done; }
watchers=()
for node in node1 node2 node3; do watch "$node" & watchers+=("$!"); done
for priority in 1 2 3 4 5 6 7 8; do on "node$((priority % 2 + 1))" resource update vip1 "priority=$priority" >/dev/null; done
sleep 1; touch "$TEST_TMP/enough"; wait "${watchers[@]}"
for node in node1 node2 node3; do
    ! grep -v '^OK' "$TEST_TMP/nrpe-$node" || die "$node reported a problem during a change"
    (( $(wc -l <"$TEST_TMP/nrpe-$node") > 50 )) || die "$node was hardly asked"
done

kill_host node3
wait_until 10 'a warning' bash -c "'$LCS' -s '$(node_socket node1)' nrpe | grep -q '^WARNING.*nodes=2/3'"
kill_host node2
wait_until 10 'an alarm' bash -c "'$LCS' -s '$(node_socket node1)' nrpe | grep -q '^CRITICAL - quorum=no votes=1/3'"
log 'monitoring during changes passed'
