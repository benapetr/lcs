#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"

# An isolated host whose service stops slowly: systemd decides, unless the
# resource sets force_kill. Planned stops are never killed.
FAKE="$TEST_TMP/fake_systemd"
if ! "${CC:-cc}" -D_GNU_SOURCE -Wall -Wextra "$ROOT_DIR/tests/integration/helpers/fake_systemd.c" -o "$FAKE" -lsystemd 2>"$TEST_TMP/build.log"; then
    log 'skipped: libsystemd development files are missing'; exit 0
fi
if grep -Fq 'built without systemd' "$LCSD"; then log 'skipped: lcsd was built without systemd'; exit 0; fi

declare -a HELPER_PIDS=()
trap 'kill -CONT "${LCS_PIDS[@]}" 2>/dev/null || true; cleanup_cluster; kill "${HELPER_PIDS[@]}" 2>/dev/null || true' EXIT
unit_is() { [[ "$(cut -d' ' -f1 "$TEST_TMP/node1.unit")" == "$1" ]]; }
calls() { grep -c "$1" "$TEST_TMP/node1.calls" || true; }
app_is() { node_status_has node1 "app type=service unit=app.service state=$1"; }
others() { kill "-$1" "${LCS_PIDS[1]}" "${LCS_PIDS[2]}"; }

prepare_cluster
for node in node1 node2 node3; do
    printf '\n[service app]\nsystemd_unit = app.service\nhome_node = node1\n' >>"$(node_config "$node")"
    "$FAKE" "$TEST_TMP/$node.bus" "$TEST_TMP/$node.unit" "$TEST_TMP/$node.calls" & HELPER_PIDS+=("$!")
done
for node in node1 node2 node3; do
    wait_until 5 "$node fake systemd" test -S "$TEST_TMP/$node.bus"
    env LCS_VIP_DRY_RUN=1 DBUS_SYSTEM_BUS_ADDRESS="unix:path=$TEST_TMP/$node.bus" "$LCSD" -c "$(node_config "$node")" \
        --no-syslog --no-timestamp -vv >"$TEST_TMP/logs/$node.log" 2>&1 & LCS_PIDS+=("$!")
done
wait_for_admission node1 node2 node3
wait_until 20 'the service to run' app_is 'active owner=node1'
echo 5 >"$TEST_TMP/node1.unit.StopUnit"

log 'by default systemd alone stops the service'
others STOP
wait_until 5 'the stop to begin' unit_is deactivating
sleep 3
unit_is deactivating && [[ "$(calls KillUnit)" == 0 ]] || die 'the service was killed without force_kill'
wait_until 5 'the stop to end' unit_is inactive
others CONT
wait_until 25 'the service to run again' app_is 'active owner=node1'

log 'force_kill is changed without a restart of the service'
refused 'invalid' on node1 resource update app force_kill=maybe
refused 'invalid' on node1 resource update vip1 force_kill=true
starts="$(calls StartUnit)" stops="$(calls StopUnit)"
on node1 resource update app force_kill=true >/dev/null
on node2 config export | grep -Eq '"force_kill": *true' || die 'the attribute was not stored'
sleep 1
[[ "$(calls StartUnit) $(calls StopUnit)" == "$starts $stops" ]] || die 'changing force_kill restarted the service'

log 'planned stops are left to systemd'
on node1 resource disable app >/dev/null
wait_until 10 'the slow stop' unit_is inactive
on node1 resource enable app >/dev/null
wait_until 15 'the service to run again' app_is 'active owner=node1'
on node1 resource stop app >/dev/null
wait_until 10 'the slow stop' unit_is inactive
on node1 resource start app >/dev/null
wait_until 15 'the service to run again' app_is 'active owner=node1'
[[ "$(calls KillUnit)" == 0 ]] || die 'a planned stop was killed'

log 'without a lease the service is killed'
others STOP
wait_until 4 'the service to be killed' unit_is failed
others CONT
wait_until 25 'the service to run again' app_is active
on node1 resource update app force_kill= >/dev/null
! on node1 config export | grep -Fq force_kill || die 'the attribute was not removed'
log 'forced kill passed'
