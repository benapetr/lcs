#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

# Slow connections must not block a host which waits for a cluster.
start_waiting_hosts node1 node2
python3 - "$(node_port node2)" "$TEST_TMP/closed" <<'PY' & slow=$!
import socket,struct,sys,time
started=time.time(); open_=[]
for i in range(6):
    s=socket.create_connection(('127.0.0.1',int(sys.argv[1])))
    s.sendall(struct.pack('!IHHII',0x4c435331,50,0,65000,1) if i else b'LC'); open_.append(s)
while open_ and time.time()-started<20:
    time.sleep(.2)
    for s in open_[:]:
        try: s.sendall(b'x')
        except OSError: open_.remove(s)
open(sys.argv[2],'w').write('%d left after %.0f s'%(len(open_),time.time()-started))
PY
sleep 0.5
started=$SECONDS
host_waits node2 || die 'lcs status failed on the waiting host'
on node1 cluster init >/dev/null
add_host node1 node2 >/dev/null || die 'the waiting host could not be added'
(( SECONDS - started < 15 )) || die "slow connections delayed adding the host by $((SECONDS - started)) seconds"
wait_for_hosts node1 '1:node1:online 2:node2:online'
wait "$slow"

log 'a slow connection ends, whatever it sends'
start_waiting_hosts node3
python3 - "$(node_port node3)" <<'PY' || die 'the slow connection was kept'
import socket,struct,sys,time
s=socket.create_connection(('127.0.0.1',int(sys.argv[1]))); started=time.time()
s.sendall(struct.pack('!IHHII',0x4c435331,50,0,65000,1))
while time.time()-started<9:
    time.sleep(.2)
    try: s.sendall(b'x')
    except OSError: sys.exit(0)
sys.exit(1)
PY
wait_until_waiting node3
log 'slow connections passed'
