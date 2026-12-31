#!/usr/bin/env bash
# The name of a host has several addresses, and something else accepts
# connections on the first ones. Only an address of an LCS host counts.
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap 'kill "${others:-}" 2>/dev/null || true; cleanup_cluster' EXIT

PEER_TIMEOUT_MS=2000 LEASE_MS=2500 RENEW_MS=500
"${CC:-cc}" -shared -fPIC -Wall -Wextra "$ROOT_DIR/tests/integration/helpers/redirect.c" -o "$TEST_TMP/redirect.so" -ldl
# 127.0.0.2 closes every connection, 127.0.0.3 never answers.
python3 - "$(node_port node2)" "$TEST_TMP/seen" <<'PY' & others=$!
import socket,sys,threading
def serve(address,close):
    s=socket.socket(); s.setsockopt(socket.SOL_SOCKET,socket.SO_REUSEADDR,1); s.bind((address,int(sys.argv[1]))); s.listen(64); kept=[]
    while True:
        c,_=s.accept(); open(sys.argv[2],'a').write(address+'\n')
        if close: c.close()
        else: kept.append(c)
threading.Thread(target=serve,args=('127.0.0.3',False),daemon=True).start()
serve('127.0.0.2',True)
PY
export LCS_TEST_ADDRESSES='127.0.0.2 127.0.0.3 127.0.0.1'
preloaded() { LD_PRELOAD="$TEST_TMP/redirect.so" "$@"; }
online() { hosts_are node1 '1:node1:online 2:node2:online'; }

require_binaries; mkdir -p "$TEST_TMP/logs"
for node in node1 node2; do write_bare_config "$node"; preloaded start_host "$node"; done
for node in node1 node2; do wait_until_waiting "$node"; done
on node1 cluster init address=127.0.0.1 >/dev/null

log 'adding the host'
preloaded timeout 65 "$LCS" -s "$(node_socket node1)" host add node2.test port="$(node_port node2)" >"$TEST_TMP/added" 2>&1 || die "$(cat "$TEST_TMP/added")"
wait_until 10 'node2 online' online
grep -Fxq 127.0.0.2 "$TEST_TMP/seen" && grep -Fxq 127.0.0.3 "$TEST_TMP/seen" || die 'the other addresses were not tried'

log 'the working address is used again'
: >"$TEST_TMP/seen"
kill_host node2
wait_until 10 'node2 offline' node_status_has node1 'node2 role=full-member state=offline'
start_host node2
wait_until 30 'node2 online again' online

log 'a restarted host finds it as well'
kill_host node1; preloaded start_host node1
wait_until 40 'node2 online' online
log 'several addresses of a host passed'
