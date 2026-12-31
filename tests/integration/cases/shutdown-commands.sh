#!/usr/bin/env bash
# While lcsd stops, which can take long, it still answers status commands, refuses
# changes, and connections which nobody serves do not keep the CPU busy. Hooks
# start with the usual reaction to a closed pipe.
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap 'kill "${idle:-}" 2>/dev/null || true; cleanup_cluster' EXIT

cat >"$TEST_TMP/pre-stop.sh" <<HOOK
#!/usr/bin/env bash
grep '^Sig[BI]' /proc/self/status >"$TEST_TMP/signals"
yes | head -n 1 >/dev/null
echo "\${PIPESTATUS[0]}" >"$TEST_TMP/pipe"
sleep 6
HOOK
chmod +x "$TEST_TMP/pre-stop.sh"
require_binaries
mkdir -p "$TEST_TMP/logs"
write_bare_config node1
sed -i 's/^hook_timeout_ms = .*/hook_timeout_ms = 9000/' "$(node_config node1)"
start_host node1
wait_until_waiting node1
on node1 cluster init >/dev/null
create_vip1 node1
on node1 resource update vip1 pre_stop="$TEST_TMP/pre-stop.sh" >/dev/null
wait_for_owner node1 node1

# One connection never sends anything, and one is closed during the shutdown.
python3 - "$(node_socket node1)" "$TEST_TMP/idle" <<'PY' & idle=$!
import os,socket,sys,time
def connect():
    s=socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); return s
while not os.path.exists(sys.argv[2]): time.sleep(.05)
silent=connect(); talking=connect(); talking.sendall(b'LCS1'); connect().close()
time.sleep(30)
PY
cpu_ticks() { awk '{print $14+$15}' "/proc/${LCS_PIDS[0]}/stat"; }
kill "${LCS_PIDS[0]}"
wait_until 5 'the pre_stop hook' test -s "$TEST_TMP/pipe"
touch "$TEST_TMP/idle"
sleep 0.5
before="$(cpu_ticks)"
sleep 2
used="$(( $(cpu_ticks) - before ))"
log "CPU ticks used in 2 seconds: $used of 200"
timeout 3 "$LCS" -s "$(node_socket node1)" status >"$TEST_TMP/status" || die 'no status during the shutdown'
grep -Fq 'vip1 127.0.0.200/32' "$TEST_TMP/status" || die 'incomplete status during the shutdown'
for command in 'resource stop vip1' 'resource move vip1 node1' 'resource disable vip1' 'host remove node1' 'reload'; do
    result=0
    # shellcheck disable=SC2086
    timeout 3 "$LCS" -s "$(node_socket node1)" --json $command >"$TEST_TMP/refused" || result=$?
    [[ "$result" == 1 ]] && grep -Fq '"daemon-stopping"' "$TEST_TMP/refused" || die "'$command' was not refused: $result $(cat "$TEST_TMP/refused")"
done
(( used < 40 )) || die "lcsd used $used CPU ticks of 200 while it waited"
kill -0 "${LCS_PIDS[0]}" || die 'lcsd did not wait for the hook'
wait_until 15 'the end of lcsd' bash -c "! kill -0 ${LCS_PIDS[0]} 2>/dev/null"

[[ "$(cat "$TEST_TMP/pipe")" == 141 ]] || die "a hook command was not ended by a closed pipe: $(cat "$TEST_TMP/pipe")"
grep -Eq '^SigBlk:\s*0+$' "$TEST_TMP/signals" || die "a hook starts with blocked signals: $(cat "$TEST_TMP/signals")"
log 'commands during the shutdown, idle connections and signals of hooks passed'
