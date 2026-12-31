#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

# systemd limits how long a unit may take, not lcsd. Leases are renewed meanwhile,
# and stopping lcsd waits for the service. Workers also write to syslog here.
FAKE="$TEST_TMP/fake_systemd"
if ! "${CC:-cc}" -D_GNU_SOURCE -Wall -Wextra "$ROOT_DIR/tests/integration/helpers/fake_systemd.c" -o "$FAKE" -lsystemd 2>"$TEST_TMP/build.log"; then
    log 'skipped: libsystemd development files are missing'; exit 0
fi
if grep -Fq 'built without systemd' "$LCSD"; then log 'skipped: lcsd was built without systemd'; exit 0; fi
"${CC:-cc}" -shared -fPIC -Wall -Wextra "$ROOT_DIR/tests/integration/helpers/redirect.c" -o "$TEST_TMP/redirect.so" -ldl

declare -a HELPER_PIDS=()
trap 'cleanup_cluster; kill "${HELPER_PIDS[@]}" 2>/dev/null || true' EXIT
unit() { cut -d' ' -f1 "$TEST_TMP/$1.unit" 2>/dev/null || echo inactive; }
app_is() { node_status_has "$1" "app type=service unit=app.service state=$2"; }
unit_is() { [[ "$(unit "$1")" == "$2" ]]; }

python3 -c '
import socket,sys
s=socket.socket(socket.AF_UNIX,socket.SOCK_DGRAM); s.bind(sys.argv[1]); f=open(sys.argv[2],"wb",0)
while True: f.write(s.recv(65536)+b"\n")' "$TEST_TMP/syslog" "$TEST_TMP/syslog.out" & HELPER_PIDS+=("$!")
wait_until 5 'syslog receiver' test -S "$TEST_TMP/syslog"
prepare_cluster
for node in node1 node2 node3; do
    printf '\n[service app]\nsystemd_unit = app.service\nhome_node = node1\n' >>"$(node_config "$node")"
    sed -i 's/^syslog = false/syslog = true/' "$(node_config "$node")"
    "$FAKE" "$TEST_TMP/$node.bus" "$TEST_TMP/$node.unit" "$TEST_TMP/$node.calls" & HELPER_PIDS+=("$!")
done
for node in node1 node2 node3; do
    wait_until 5 "$node fake systemd" test -S "$TEST_TMP/$node.bus"
    env LCS_VIP_DRY_RUN=1 DBUS_SYSTEM_BUS_ADDRESS="unix:path=$TEST_TMP/$node.bus" LCS_FAKE_SYSLOG="$TEST_TMP/syslog" \
        LD_PRELOAD="$TEST_TMP/redirect.so" "$LCSD" -c "$(node_config "$node")" --no-timestamp -vv \
        >"$TEST_TMP/logs/$node.log" 2>&1 & LCS_PIDS+=("$!")
done
wait_for_admission node1 node2 node3
wait_until 20 'the service to run on node1' app_is node1 'active owner=node1'
grep -Fq 'systemd StartUnit requested' "$TEST_TMP/syslog.out" || die 'a worker did not reach syslog'

log 'a slow start and a slow stop succeed'
on node1 resource stop app >/dev/null
wait_until 10 'the service to stop' app_is node1 'stopped'
echo 7 >"$TEST_TMP/node1.unit.StartUnit"; echo 7 >"$TEST_TMP/node1.unit.StopUnit"
on node1 resource start app >/dev/null
wait_until 15 'the slow start' app_is node1 'starting owner=node1'
wait_until 15 'the slow service to run' app_is node1 'active owner=node1'

log 'stopping lcsd waits for the service'
stop_node node1
unit_is node1 inactive || die "lcsd ended while the unit was $(unit node1)"
wait_until 15 'the service to run on node2' app_is node2 'active owner=node2'
! grep -Eq 'stop_failed|start failed' "$TEST_TMP/logs/node1.log" || die 'a slow operation was treated as failed'
log 'slow services passed'
