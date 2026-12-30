#!/usr/bin/env bash
# A stop which takes long is logged once, not in every pass of the event loop.
# Texts which come from the network cannot forge lines or control a terminal.
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

require_binaries
mkdir -p "$TEST_TMP/logs"
write_bare_config node1
LCS_SYSTEMD_DELAY_MS=1500 start_host node1
wait_until_waiting node1
on node1 cluster init >/dev/null
create_vip1 node1
on node1 resource create app service systemd_unit=app.service depends_on=vip1 >/dev/null
app_is() { grep -Eq "^app .*state=$1 " <<<"$(on node1 resource list)"; }
count() { grep -c -- "$1" "$TEST_TMP/logs/node1.log" || true; }

wait_until 10 'the service' app_is active
log 'a VIP waits for a service which depends on it'
on node1 resource stop vip1 >/dev/null
wait_until 15 'the stop of the VIP' node_status_has node1 'vip1 127.0.0.200/32 dev=lo state=stopped'
[[ "$(count 'releasing administratively stopped resource vip1')" == 1 ]] || die "logged $(count 'releasing administratively stopped resource vip1') times"

log 'the same when lcsd stops'
on node1 resource start vip1 >/dev/null
wait_until 15 'the service' app_is active
kill "${LCS_PIDS[0]}"; wait "${LCS_PIDS[0]}" || true
for resource in vip1 app; do
    (( $(count "releasing resource $resource before shutdown") <= 1 )) || die "logged $(count "releasing resource $resource before shutdown") times for $resource"
done

log 'a host with an unusual name'
start_host node1
wait_for_quorum node1
python3 - "$(node_port node1)" <<'PY'
import socket,struct,sys
name=b'x\n00:00:00: error: forged\x1b[2J\r\x07\xc2\x9b1m\xff\xc3\xa9'
text=lambda s: s.ljust(64,b'\0')
hello=struct.pack('!7HBB3Q4B2Q',5,6,1,2,0,0,1,1,1,7,1,1,0,0,0,0,0,0)+text(name)+text(b'integration')+text(b'')
s=socket.create_connection(('127.0.0.1',int(sys.argv[1])))
s.sendall(struct.pack('!IHHII',0x4c435331,16,0,len(hello),1)+hello); s.settimeout(3); s.recv(100)
PY
wait_until 5 'the refused host' grep -Fq "is not in the local cluster membership" "$TEST_TMP/logs/node1.log"
python3 - "$TEST_TMP/logs/node1.log" <<'PY'
import sys
data=open(sys.argv[1],'rb').read()
assert b'\nerror: forged' not in data and b'\n00:00:00' not in data,'a line was forged'
assert not set(data)&set(range(32))-{10},'control characters in the log'
line=next(l for l in data.split(b'\n') if b'forged' in l).decode()
assert "node 'x\\x0a00:00:00: error: forged\\x1b[2J\\x0d\\x07\\xc2\\x9b1m\\xffé'" in line,line
PY
log 'the log stays short and readable'
