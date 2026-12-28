#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

# Removing the host in the last slot shortens the list. A connection to it which
# stayed open would later close every connection to the next host in that slot.
half_closed() {
    python3 - "${LCS_PIDS[@]:0:2}" <<'PY'
import os,sys
for pid in sys.argv[1:]:
    own=set()
    for fd in os.scandir(f'/proc/{pid}/fd'):
        try: own.add(os.readlink(fd.path)[8:-1])
        except FileNotFoundError: pass
    for line in list(open('/proc/net/tcp'))[1:]:
        fields=line.split()
        if fields[3]=='08' and fields[9] in own: print(pid,line.strip())
PY
}

start_waiting_hosts node1 node2 node3
on node1 cluster init >/dev/null
create_vip1 node1
add_host node1 node2 >/dev/null
add_host node1 node3 >/dev/null
for id in 4 5 6 7; do
    log "removing node3 and adding it as host $id"
    on node1 host remove node3 >/dev/null
    sleep 0.3
    add_host node1 node3 >/dev/null || die 'the host could not be added again'
    wait_for_hosts node2 "1:node1:online 2:node2:online $id:node3:online"
    [[ -z "$(half_closed)" ]] || die "a connection to the removed host stayed open: $(half_closed)"
done
log 'adding a host which was removed while it was down, before it noticed'
kill_host node3
on node1 host remove node3 >/dev/null
start_host node3; wait_for_socket node3
started=$SECONDS
add_host node1 node3 >/dev/null || die 'the host could not be added again'
(( SECONDS - started < 30 )) || die "adding it took $((SECONDS - started)) seconds"
wait_for_hosts node2 '1:node1:online 2:node2:online 8:node3:online'
vip1_started_times 1
log 'removing and adding the last host repeatedly passed'
