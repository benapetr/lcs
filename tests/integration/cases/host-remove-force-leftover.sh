#!/usr/bin/env bash
# When the majority is lost during a change, one remaining host may have accepted
# it while the other never heard of it. It must still follow a forced removal.
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

for helper in redirect bad_storage; do
    "${CC:-cc}" -shared -fPIC -Wall -Wextra "$ROOT_DIR/tests/integration/helpers/$helper.c" -o "$TEST_TMP/$helper.so" -ldl
done
CUT="$TEST_TMP/cut"
start() { LD_PRELOAD="$TEST_TMP/redirect.so $TEST_TMP/bad_storage.so" LCS_BAD_STORAGE="$TEST_TMP/$1" LCS_TEST_SOURCE="127.0.0.1${1#node}" start_host "$1"; }
proxy_port() { echo "$((PORT_BASE + 50 + ${1#node}))"; }
journal() { python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))'"$2"')' "$(node_config "$1").state/agreement.json" 2>/dev/null; }
newer() { (( $(journal "$1" '["committed"]["snapshot"]["revision"]') > $2 )); }
accepted() { [[ "$(journal "$1" '["accepted"] is not None')" == True ]]; }

require_binaries; mkdir -p "$TEST_TMP/logs"
# node1 reaches node3, node4 and node5 only until the file exists, node2 always.
python3 - "$CUT" "$TEST_TMP/proxy-ready" "$PORT_BASE" <<'PY' & proxy=$!
import os,socket,sys,threading,time
cut,ready,base=sys.argv[1],sys.argv[2],int(sys.argv[3])
def copy(a,b,first):
    try:
        while data:=a.recv(65536):
            while first and os.path.exists(cut): time.sleep(.02)
            b.sendall(data)
    except OSError: pass
    for s in (a,b):
        try: s.shutdown(socket.SHUT_RDWR)
        except OSError: pass
def serve(i):
    listener=socket.socket(); listener.setsockopt(socket.SOL_SOCKET,socket.SO_REUSEADDR,1)
    listener.bind(('127.0.0.1',base+50+i)); listener.listen()
    while True:
        client,source=listener.accept(); server=socket.socket()
        try: server.connect(('127.0.0.1',base+i))
        except OSError: client.close(); continue
        first=source[0]=='127.0.0.11'
        for pair in ((client,server),(server,client)): threading.Thread(target=copy,args=(*pair,first),daemon=True).start()
threads=[threading.Thread(target=serve,args=(i,),daemon=True) for i in (3,4,5)]
for t in threads: t.start()
time.sleep(.3); open(ready,'w').close()
threads[0].join()
PY
trap 'kill "$proxy" 2>/dev/null || true; cleanup_cluster' EXIT
wait_until 10 'the proxy' test -e "$TEST_TMP/proxy-ready"
for node in node1 node2 node3 node4 node5; do write_bare_config "$node"; start "$node"; done
for node in node1 node2 node3 node4 node5; do wait_until_waiting "$node"; done
on node1 cluster init address=127.0.0.1 >/dev/null
create_vip1 node1
add_host node1 node2 >/dev/null
on node1 host add 127.0.0.1 port="$(proxy_port node3)" >/dev/null
for node in node4 node5; do on node1 host add 127.0.0.1 port="$(proxy_port "$node")" role=quorum-only >/dev/null; done
all='1:node1:online 2:node2:online 3:node3:online 4:node4:online 5:node5:online'
for node in node1 node2 node3 node4 node5; do wait_for_hosts "$node" "$all"; done
wait_for_admission node1 node2 node3 node4 node5

log 'node1 loses contact, and node2 accepts a change which it cannot finish'
before="$(journal node1 '["committed"]["snapshot"]["revision"]')"
touch "$CUT"
wait_until 15 'node1 without quorum' node_status_has node1 'quorum: no'
touch "$TEST_TMP/node2.hang-accept"
(on node3 resource update vip1 priority=5 >/dev/null 2>&1 || true) & change=$!
wait_until 20 'the decision' newer node3 "$before"
for node in node3 node4 node5; do kill_host "$node"; done
rm "$TEST_TMP/node2.hang-accept"; wait "$change"
wait_until 10 'node2 to accept the change' accepted node2
wait_until 10 'node2 without quorum' node_status_has node2 'quorum: no'
newer node2 "$before" && die 'node2 knows the decision, nothing is tested'
newer node1 "$before" && die 'node1 knows the decision, nothing is tested'

log 'the lost hosts are removed by force'
on node1 host remove node3 node4 node5 --force >/dev/null
for node in node1 node2; do wait_for_hosts "$node" '1:node1:online 2:node2:online'; done
wait_for_admission node1 node2
on node2 resource update vip1 priority=6 >/dev/null || die 'the remaining hosts cannot make changes'
log 'a forced removal is followed by all remaining hosts'
