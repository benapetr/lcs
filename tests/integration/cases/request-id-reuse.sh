#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap 'kill -CONT "${LCS_PIDS[@]}" 2>/dev/null || true; cleanup_cluster' EXIT

# Each host remembers request IDs for itself. That must never stand in the way
# of a change which was submitted on another host with an ID used before.
priority() { on "$1" config export 2>/dev/null | python3 -c 'import json,sys; print(json.load(sys.stdin)["resources"][sys.argv[1]].get("priority"))' "$2"; }
has_priority() { [[ "$(priority "$1" "$2")" == "$3" ]]; }
all_run() { local pid; for pid in "${LCS_PIDS[@]}"; do kill -0 "$pid" 2>/dev/null || die 'a daemon exited'; done; }
change() { timeout 40 "$LCS" -s "$(node_socket "$1")" "${@:2}" >/dev/null || die "change failed on $1: ${*:2}"; }

start_waiting_hosts node1 node2 node3
on node1 cluster init >/dev/null
create_vip1 node1
log 'an ID of an old change is used again on a host which joined later'
change node1 --request-id deploy-1 resource create one vip address=127.0.1.1/32 interface=lo
add_host node1 node2 >/dev/null
change node2 --request-id deploy-1 resource update one priority=5
change node1 resource update one priority=6
add_host node1 node3 >/dev/null
for node in node1 node2 node3; do wait_for_hosts "$node" '1:node1:online 2:node2:online 3:node3:online'; done

log 'an unsuccessful change is submitted again on another host'
reserved() { on node1 --json config request-status deploy-2 2>/dev/null | grep -Eq '"state": *"reserved"'; }
for attempt in 1 2 3; do
    kill -STOP "${LCS_PIDS[1]}" "${LCS_PIDS[2]}"
    # Silent until node1 gives up; otherwise the change would still be made.
    answer=0; timeout 40 "$LCS" -s "$(node_socket node1)" --request-id deploy-2 resource update one priority=7 >"$TEST_TMP/lost" 2>&1 || answer=$?
    kill -CONT "${LCS_PIDS[1]}" "${LCS_PIDS[2]}"
    (( answer )) || die 'a change was made without the other hosts'
    if reserved; then break; fi
    # node1 was busy until it noticed the silence, and refused at once.
    grep -Fq 'no quorum' "$TEST_TMP/lost" || die "unexpected answer: $(cat "$TEST_TMP/lost")"
    for node in node1 node2 node3; do wait_for_hosts "$node" '1:node1:online 2:node2:online 3:node3:online'; done
    sleep 2
done
reserved || die 'node1 does not remember the unsuccessful change'
for node in node1 node2 node3; do wait_for_hosts "$node" '1:node1:online 2:node2:online 3:node3:online'; done
change node2 resource update one priority=8
timeout 40 "$LCS" -s "$(node_socket node2)" --request-id deploy-2 resource update one priority=9 >"$TEST_TMP/again" 2>&1 || true
for node in node1 node2 node3; do change "$node" resource update one "priority=1${node#node}"; done
for node in node1 node2 node3; do wait_until 10 "$node to have the last change" has_priority "$node" one 13; done
all_run

log 'all hosts start again'
for node in node1 node2 node3; do kill_host "$node"; done
for node in node1 node2 node3; do start_host "$node"; done
for node in node1 node2 node3; do wait_for_hosts "$node" '1:node1:online 2:node2:online 3:node3:online'; done
wait_for_admission node1 node2 node3
change node2 resource update one priority=20
all_run
log 'request ID reuse passed'
