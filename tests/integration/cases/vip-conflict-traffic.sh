#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"

# The conflict check must wait for a slow owner although other traffic arrives.
# A new address can be used at once. This uses real packets on a virtual link in a separate network namespace.
if [[ -z "${LCS_IN_NAMESPACE:-}" ]]; then
    if ! unshare -Urn ip link add lcs0 type veth peer name lcs1 2>/dev/null; then log 'skipped: no network namespaces'; exit 0; fi
    LCS_IN_NAMESPACE=1 exec unshare -Urn bash "$0"
fi
trap 'cleanup_cluster; kill "$PEER_PID" 2>/dev/null || true' EXIT
ip link set lo up
ip link add lcs0 type veth peer name lcs1
ip link set lcs0 up; ip link set lcs1 up
wait_until 10 'the link-local address' bash -c '! ip -6 addr show dev lcs0 | grep -q tentative && ip -6 addr show dev lcs0 | grep -q fe80'
python3 - "$TEST_TMP/peer" <<'PY' & PEER_PID=$!
import socket,struct,sys,threading,time
raw=socket.socket(socket.AF_PACKET,socket.SOCK_RAW,socket.htons(3)); raw.bind(('lcs1',0)); mac=raw.getsockname()[4]
def arp(op,ip,target): return struct.pack('!HHHBBH',0x806,1,0x800,6,4,op)+mac+socket.inet_aton(ip)+b'\0'*6+socket.inet_aton(target)
def advert(ip):
    source,to=socket.inet_pton(socket.AF_INET6,'fe80::99'),socket.inet_pton(socket.AF_INET6,'ff02::1')
    body=struct.pack('!BBHI',136,0,0,0x20000000)+socket.inet_pton(socket.AF_INET6,ip)+b'\2\1'+mac
    data=source+to+struct.pack('!II',len(body),58)+body; total=sum(struct.unpack('!%dH'%(len(data)//2),data))
    while total>>16: total=(total&0xffff)+(total>>16)
    return struct.pack('!HIHBB',0x86dd,6<<28,len(body),58,255)+source+to+body[:2]+struct.pack('!H',0xffff-total)+body[4:]
def noise():
    while True:
        raw.send(b'\xff'*6+mac+arp(1,'10.9.0.77','10.9.0.78')); raw.send(b'\x33\x33\0\0\0\1'+mac+advert('fd00:9::77')); time.sleep(.005)
def later(frame): threading.Timer(.15,raw.send,(frame,)).start()
threading.Thread(target=noise,daemon=True).start()
open(sys.argv[1],'w').close()
while True:
    d=raw.recv(2048)
    if d[6:12]==mac: continue
    if d[12:14]==b'\x08\x06' and d[38:42]==socket.inet_aton('10.9.0.2'): later(d[6:12]+mac+arp(2,'10.9.0.2','0.0.0.0'))
    if d[12:14]==b'\x86\xdd' and d[20]==58 and d[54]==135 and d[62:78]==socket.inet_pton(socket.AF_INET6,'fd00:9::2'): later(b'\x33\x33\0\0\0\1'+mac+advert('fd00:9::2'))
PY
wait_until 5 'the other host' test -e "$TEST_TMP/peer"

mkdir -p "$TEST_TMP/logs"; require_binaries
write_bare_config node1; sed -i 's/^probe_timeout_ms.*/probe_timeout_ms = 400/' "$(node_config node1)"
"$LCSD" -c "$(node_config node1)" --no-syslog --no-timestamp -vv >"$TEST_TMP/logs/node1.log" 2>&1 & LCS_PIDS+=("$!")
wait_until_waiting node1
on node1 cluster init >/dev/null
count=0
for address in 10.9.0.2/24 10.9.0.3/24 fd00:9::2/64 fd00:9::3/64; do
    name="vip$((++count))"
    on node1 resource create "$name" vip address="$address" interface=lcs0 >/dev/null
    expected='state=active'; [[ "$address" != *2/* ]] || expected='state=conflict'
    wait_until 10 "$address to be $expected" node_status_has node1 "$name $address dev=lcs0 $expected"
done

log 'a new address can be used at once, with both backends'
cat >"$TEST_TMP/bind.py" <<'PY'
#!/usr/bin/env python3
import os,socket,sys
address=os.environ['LCS_ADDRESS'].split('/')[0]
try: socket.socket(socket.AF_INET6 if ':' in address else socket.AF_INET).bind((address,8080)); result='usable'
except OSError as error: result=str(error)
open(os.path.dirname(sys.argv[0])+'/bound','a').write(address+' '+result+'\n')
PY
chmod +x "$TEST_TMP/bind.py"
bound() { [[ "$(grep -c . "$TEST_TMP/bound" 2>/dev/null)" == 2 ]]; }
for name in vip2 vip4; do on node1 resource update "$name" post_start="$TEST_TMP/bind.py" >/dev/null; done
for backend in netlink ip; do
    for name in vip2 vip4; do on node1 resource stop "$name" >/dev/null; done
    wait_until 10 'the addresses to be removed' bash -c '! ip addr show dev lcs0 | grep -Eq "10.9.0.3|fd00:9::3"'
    stop_node node1; sed -i "s/^vip_backend.*/vip_backend = $backend/" "$(node_config node1)"; rm -f "$TEST_TMP/bound"
    "$LCSD" -c "$(node_config node1)" --no-syslog --no-timestamp -vv >"$TEST_TMP/logs/node1.log" 2>&1 & LCS_PIDS[0]="$!"
    wait_until 20 "both addresses with the $backend backend" bound
    [[ "$(grep -c usable "$TEST_TMP/bound")" == 2 ]] || die "$backend: $(cat "$TEST_TMP/bound")"
done
log 'conflict check with other traffic passed'
