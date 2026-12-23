#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

# A log service which waits for a dead disk stops reading. The daemon must drop
# messages instead of waiting, or it would stop renewing leases.
prepare_cluster
start_with_unread_log()
{
    env LCS_VIP_DRY_RUN=1 python3 - "$LCSD" "$(node_config node1)" "$TEST_TMP/read" "$TEST_TMP/logs/node1.log" <<'PY' &
import fcntl, os, signal, subprocess, sys, time
daemon, config, go, log = sys.argv[1:]
r, w = os.pipe(); fcntl.fcntl(w, fcntl.F_SETPIPE_SZ, 4096)
p = subprocess.Popen([daemon, '-c', config, '--no-syslog', '-vvv'], stderr=w); os.close(w)
signal.signal(signal.SIGTERM, lambda *_: p.terminate())
while not os.path.exists(go): time.sleep(0.05)
with open(log, 'wb') as out:
    while data := os.read(r, 65536): out.write(data); out.flush()
sys.exit(p.wait())
PY
    LCS_PIDS+=("$!")
}
start_with_unread_log
start_node node2
start_node node3
wait_for_admission node1 node2 node3
wait_for_owner node2 node1
epoch="$(status_text node2 | sed -n 's/.*vip1 .* epoch=\([0-9]*\).*/\1/p')"
sleep 8
wait_for_owner node2 node1
[[ "$(status_text node2 | sed -n 's/.*vip1 .* epoch=\([0-9]*\).*/\1/p')" == "$epoch" ]] || die 'node1 lost its resource'
touch "$TEST_TMP/read"
wait_until 5 'the report about lost messages' grep -q 'log messages were lost' "$TEST_TMP/logs/node1.log"
log 'a stalled log does not stop the daemon'
