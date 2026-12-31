#!/usr/bin/env bash
# Repeating an interrupted "host add": other values than the first time are
# refused, and a host whose name changed meanwhile is not added twice.
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

"${CC:-cc}" -shared -fPIC -Wall -Wextra "$ROOT_DIR/tests/integration/helpers/redirect.c" -o "$TEST_TMP/redirect.so" -ldl
OTHER_PORT="$((PORT_BASE + 60))"
export LCS_TEST_HOSTNAME="$TEST_TMP/hostname"
add() { timeout 70 "$LCS" -s "$(node_socket node1)" host add "$@"; }
start_unnamed()
{
    write_bare_config node2 "${@}"
    [[ $# -gt 0 ]] || sed -i '/^node = /d' "$(node_config node2)"
    LD_PRELOAD="$TEST_TMP/redirect.so" start_host node2
    wait_until_waiting node2
}
# Lets the given number of connections through to node2, or all with -1. The host
# has another name as soon as it told the first one its name.
start_proxy()
{
    rm -f "$TEST_TMP/proxy-ready"
    python3 - "$OTHER_PORT" "$(node_port node2)" "$1" "$LCS_TEST_HOSTNAME" "$2" "$TEST_TMP/proxy-ready" <<'PY' &
import socket,sys,threading
port,target,count,path,name,ready=int(sys.argv[1]),int(sys.argv[2]),int(sys.argv[3]),*sys.argv[4:7]
listener=socket.socket(); listener.setsockopt(socket.SOL_SOCKET,socket.SO_REUSEADDR,1)
listener.bind(('127.0.0.1',port)); listener.listen(); open(ready,'w').close()
def copy(a,b,rename):
    try:
        while data:=a.recv(65536):
            if rename: open(path,'w').write(name+'\n'); rename=False
            b.sendall(data)
        b.shutdown(socket.SHUT_WR)
    except OSError: pass
i=0
while True:
    client,_=listener.accept()
    if i==count: client.close(); break
    server=socket.create_connection(('127.0.0.1',target))
    threading.Thread(target=copy,args=(client,server,False),daemon=True).start()
    threading.Thread(target=copy,args=(server,client,not i),daemon=True).start()
    i+=1
PY
    proxy=$!
    wait_until 10 'the proxy' test -e "$TEST_TMP/proxy-ready"
}

stop_proxy() { kill "$proxy" 2>/dev/null || true; wait "$proxy" 2>/dev/null || true; }
# Remove it once it is a member, and let it wait again under another name.
remove_and_rename()
{
    local node
    for node in node1 node2; do wait_until 20 "$1 to be a member" node_status_has "$node" "$1 role=full-member state=online"; done
    on node1 host remove "$1" >/dev/null
    wait_until_waiting node2
    stop_proxy
    kill_host node2
    echo "$2" >"$LCS_TEST_HOSTNAME"
    start_unnamed
}

start_waiting_hosts node1
on node1 cluster init address=127.0.0.1 >/dev/null
create_vip1 node1

log 'the join data does not arrive, and the host gets another name'
echo first.test >"$LCS_TEST_HOSTNAME"
start_unnamed
start_proxy 1 second.test
refused 'first.test did not join' add 127.0.0.1 port="$OTHER_PORT" role=quorum-only
wait "$proxy" || true
wait_for_hosts node1 '1:node1:online 2:first.test:joining'

log 'a different role, address or port is refused'
recorded="host first.test is already being added as quorum-only at 127.0.0.1 port $OTHER_PORT"
refused "$recorded" add 127.0.0.1 port="$(node_port node2)" role=quorum-only
start_proxy 1 second.test
refused "$recorded" add 127.0.0.1 port="$OTHER_PORT"
stop_proxy
start_proxy 1 second.test
refused "$recorded" add localhost port="$OTHER_PORT" role=quorum-only
stop_proxy
wait_for_hosts node1 '1:node1:online 2:first.test:joining'

log 'the values can be changed after removing it'
on node1 host remove first.test >/dev/null
add 127.0.0.1 port="$(node_port node2)" role=quorum-only >/dev/null
wait_for_hosts node2 '1:node1:online 3:second.test:online'
on node1 --json host list | grep -Fq '"role":"quorum-only"' || die 'the role was ignored'

log 'the same command completes an attempt although the name changed'
on node1 host remove second.test >/dev/null
wait_until_waiting node2
kill_host node2
start_unnamed
start_proxy 1 third.test
refused 'second.test did not join' add 127.0.0.1 port="$OTHER_PORT"
wait "$proxy" || true
start_proxy -1 third.test
[[ "$(add 127.0.0.1 port="$OTHER_PORT")" == 'host second.test added' ]] || die 'the attempt was not completed'
hosts node1 | grep -Fq third.test && die 'the host was added twice'

log 'the name changes between the question and joining'
remove_and_rename second.test fourth.test
start_proxy -1 fifth.test
[[ "$(add 127.0.0.1 port="$OTHER_PORT")" == 'host fourth.test added' ]] || die 'a changed name prevented joining'

log 'a configured name must fit'
remove_and_rename fourth.test sixth.test
start_proxy 1 sixth.test
refused 'sixth.test did not join' add 127.0.0.1 port="$OTHER_PORT"
wait "$proxy" || true
kill_host node2; start_unnamed 'node = node2'
start_proxy -1 sixth.test
refused 'node = node2; run lcs host remove sixth.test' add 127.0.0.1 port="$OTHER_PORT"
stop_proxy
on node1 host remove sixth.test >/dev/null
add_host node1 node2 >/dev/null
wait_until 20 'node2 to be a member' node_status_has node1 'node2 role=full-member state=online'
vip1_started_times 1
log 'repeated host additions passed'
