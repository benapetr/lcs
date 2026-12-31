#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"

write_config()
{
    local self="$1"
    local metrics_port="$((PORT_BASE + 100 + ${self#node}))"
    cat >"$(node_config "$self")" <<EOF
[cluster]
allow_from = 127.0.0.0/8
name = integration
node = $self
bind = 127.0.0.1
port = $(node_port "$self")
socket = $(node_socket "$self")
syslog = false
metrics = true
metrics_bind = 127.0.0.1
metrics_port = $metrics_port
vip_backend = netlink
lease_ms = $LEASE_MS
renew_ms = $RENEW_MS
peer_timeout_ms = $PEER_TIMEOUT_MS
probe_count = 1
probe_timeout_ms = 50
hook_timeout_ms = 1000

[node node1]
role = full-member
address = 127.0.0.1
port = $(node_port node1)

[node node2]
role = full-member
address = 127.0.0.1
port = $(node_port node2)

[node node3]
role = quorum-only
address = 127.0.0.1
port = $(node_port node3)

[vip vip1]
address = 127.0.0.200/32
interface = lo

[service app]
systemd_unit = app.service
EOF
}

fetch_metrics()
{
    local node="$1"
    local port="$((PORT_BASE + 100 + ${node#node}))"
    python3 - "$port" <<'PY'
import sys
import urllib.request

port = sys.argv[1]
with urllib.request.urlopen(f"http://127.0.0.1:{port}/metrics", timeout=1) as response:
    sys.stdout.write(response.read().decode())
PY
}

metrics_has()
{
    local node="$1"
    local pattern="$2"
    fetch_metrics "$node" 2>/dev/null | grep -Fq "$pattern"
}

trap cleanup_cluster EXIT

prepare_cluster
start_node node1
wait_for_socket node1

wait_until 10 "vip resource metrics" \
    metrics_has node1 'lcs_resource_state{cluster="integration",resource="vip1",type="vip",state='
wait_until 10 "service resource metrics" \
    metrics_has node1 'lcs_resource_state{cluster="integration",resource="app",type="service",state='

metrics_out="$TEST_TMP/metrics.out"
fetch_metrics node1 >"$metrics_out"
grep -Fq 'lcs_resource_owner{cluster="integration",resource="app",type="service",node="node1"}' "$metrics_out" ||
    die "metrics missing service owner series"
grep -Fq 'lcs_node_voting_ready{cluster="integration",node="node1",role="full-member"} 0' "$metrics_out" ||
    die "metrics missing recovering node voting-readiness series"
if grep -Fq 'lcs_vip_' "$metrics_out"; then
    die "metrics still contains old lcs_vip_* series"
fi

log "late, long, split and unfinished requests, and many idle connections"
python3 - "$((PORT_BASE + 101))" <<'PY' || die "a metrics request failed"
import socket,sys,time
address=('127.0.0.1',int(sys.argv[1]))
def answer(s):
    s.settimeout(5); data=b''
    while part:=s.recv(65536): data+=part      # A reset raises an exception.
    head,body=data.split(b'\r\n\r\n',1)
    assert head.startswith(b'HTTP/1.0 200 OK') and b'Content-Length: %d\r\n'%len(body) in head, head
    return body.decode()
late=socket.create_connection(address); time.sleep(1); late.sendall(b'GET /metrics HTTP/1.1\r\nHost: a\r\n\r\n'); answer(late)
long=socket.create_connection(address); long.sendall(b'GET /metrics HTTP/1.1\r\nX-Long: '+b'a'*20000+b'\r\n\r\n'); answer(long)
split=socket.create_connection(address)
for part in (b'GET /met',b'rics HTTP/1.1\r',b'\nHost: a\r\n\r',b'\n'): split.sendall(part); time.sleep(.1)
body=answer(split)
old=socket.create_connection(address); old.sendall(b'GET /metrics\n'); old.shutdown(socket.SHUT_WR); answer(old)
idle=[socket.create_connection(address) for _ in range(40)]
s=socket.create_connection(address); s.sendall(b'GET / HTTP/1.0\r\n\r\n'); answer(s)
# All samples of a metric follow its type.
current=None; seen=set()
for line in body.splitlines():
    if line.startswith('# TYPE '):
        current=line.split()[2]; assert current not in seen, line; seen.add(current)
    elif not line.startswith('#'): assert line.split('{')[0]==current, line
assert len(seen)==14, seen
PY
stop_node node1

log "the largest cluster, and a client which reads slowly"
python3 - "$(node_config node1)" <<'PY'
import sys
path=sys.argv[1]; text=open(path).read().split('[node node1]')[0].replace('node = node1','node = '+'n'*61+'00')
for i in range(32): text+='[node %s%02d]\nrole = full-member\naddress = 127.0.0.1\nport = %d\n'%('n'*61,i,9+i)
for i in range(32): text+='[vip %s%02d]\naddress = 127.0.2.%d/32\ninterface = lo\n'%('v'*61,i,i+1)
open(path,'w').write(text)
PY
start_node node1
wait_for_socket node1
python3 - "$((PORT_BASE + 101))" <<'PY' || die "the metrics are incomplete"
import socket,sys,time
s=socket.socket(); s.setsockopt(socket.SOL_SOCKET,socket.SO_RCVBUF,4096); s.connect(('127.0.0.1',int(sys.argv[1])))
s.sendall(b'GET /metrics HTTP/1.1\r\n\r\n'); time.sleep(1); data=b''
while part:=s.recv(8192): data+=part
body=data.split(b'\r\n\r\n',1)[1].decode()
assert len(body)>128*1024, len(body)
assert body.count('\nlcs_resource_owner{')==1024 and body.count('\nlcs_resource_failovers_total{')==32 and body.endswith(' 0\n')
PY

log "metrics regression passed"
