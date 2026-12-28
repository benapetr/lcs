#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

log 'a reload during the start does not end the daemon'
prepare_cluster
python3 - "$LCSD" "$(node_config node1)" <<'PY' || die 'SIGHUP ended a starting daemon'
import os,shutil,signal,subprocess,sys,time
for i in range(15):
    p=subprocess.Popen([sys.argv[1],'-c',sys.argv[2],'--no-syslog'],stderr=subprocess.PIPE,stdout=subprocess.DEVNULL,env=dict(os.environ,LCS_VIP_DRY_RUN='1'))
    p.stderr.readline() # The first message, long before the daemon runs.
    end=time.time()+.3
    while time.time()<end and p.poll() is None: p.send_signal(signal.SIGHUP); time.sleep(.001)
    if p.poll() is not None: print('attempt',i,'ended with',p.returncode,p.stderr.read().decode()); sys.exit(1)
    p.kill(); p.wait(); shutil.rmtree(sys.argv[2]+'.state',ignore_errors=True)
    if os.path.exists(sys.argv[2]+'.resources.json'): os.remove(sys.argv[2]+'.resources.json')
PY

log 'a host which leaves the cluster can be stopped'
rm -rf "$TEST_TMP"/node?.conf.*
start_waiting_hosts node1 node2 node3
on node1 cluster init >/dev/null
for node in node2 node3; do add_host node1 "$node" >/dev/null; done
wait_for_hosts node2 '1:node1:online 2:node2:online 3:node3:online'
on node1 host remove node2 >/dev/null &
wait_until 10 'node2 to leave' grep -Fq 'waits to be added again' "$TEST_TMP/logs/node2.log"
kill -TERM "${LCS_PIDS[1]}"
stopped() { ! kill -0 "${LCS_PIDS[1]}" 2>/dev/null; }
wait_until 12 'node2 to stop' stopped
wait "${LCS_PIDS[1]}" || die "node2 stopped with status $?"
start_host node2; wait_until_waiting node2
kill -TERM "${LCS_PIDS[1]}"; wait_until 3 'the waiting host to stop' stopped
log 'signals passed'
