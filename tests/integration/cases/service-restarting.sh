#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"

# systemd may restart a unit by itself. It must not run on two hosts then.
FAKE="$TEST_TMP/fake_systemd"
if ! "${CC:-cc}" -D_GNU_SOURCE -Wall -Wextra "$ROOT_DIR/tests/integration/helpers/fake_systemd.c" -o "$FAKE" -lsystemd 2>"$TEST_TMP/build.log"; then
    log 'skipped: libsystemd development files are missing'; exit 0
fi
if grep -Fq 'built without systemd' "$LCSD"; then log 'skipped: lcsd was built without systemd'; exit 0; fi

declare -a FAKE_PIDS=()
trap 'cleanup_cluster; kill "${FAKE_PIDS[@]}" 2>/dev/null || true' EXIT
unit() { cat "$TEST_TMP/$1.unit" 2>/dev/null || echo inactive; }
set_unit() { echo "$2" >"$TEST_TMP/$1.unit.set"; mv "$TEST_TMP/$1.unit.set" "$TEST_TMP/$1.unit"; }
stops() { grep -c StopUnit "$TEST_TMP/$1.calls" 2>/dev/null || true; }
app_on() { [[ "$(unit "$1")" == active ]] && node_status_has node1 "app type=service unit=app.service state=active owner=$1"; }
stopped_since() { (( $(stops "$1") > $2 )); }

prepare_cluster
for node in node1 node2 node3; do
    printf '\n[service app]\nsystemd_unit = app.service\n' >>"$(node_config "$node")"
    "$FAKE" "$TEST_TMP/$node.bus" "$TEST_TMP/$node.unit" "$TEST_TMP/$node.calls" & FAKE_PIDS+=("$!")
done
for node in node1 node2 node3; do
    wait_until 5 "$node fake systemd" test -S "$TEST_TMP/$node.bus"
    env LCS_VIP_DRY_RUN=1 DBUS_SYSTEM_BUS_ADDRESS="unix:path=$TEST_TMP/$node.bus" "$LCSD" -c "$(node_config "$node")" \
        --no-syslog --no-timestamp -vv >"$TEST_TMP/logs/$node.log" 2>&1 & LCS_PIDS+=("$!")
done
wait_for_admission node1 node2 node3

owner=node1 other=node2
wait_until 20 'the service to run' eval 'app_on node1 || app_on node2'
app_on node1 || { owner=node2; other=node1; }

log 'a reloading unit keeps running'
before="$(stops "$owner")"
set_unit "$owner" reloading; sleep 3
[[ "$(unit "$owner")" == reloading && "$(stops "$owner")" == "$before" ]] || die 'a reloading unit was not left alone'
node_status_has node1 "state=active owner=$owner" || die 'a reloading unit was released'
set_unit "$owner" active

for state in activating 'inactive 7'; do
    log "a unit in state '$state' is stopped before it starts elsewhere"
    before="$(stops "$owner")"
    set_unit "$owner" "$state"
    wait_until 10 'StopUnit' stopped_since "$owner" "$before"
    [[ "$(unit "$other")" == inactive ]] || die 'the unit was started elsewhere before it was stopped'
    wait_until 20 'the service to run again' eval 'app_on node1 || app_on node2'
    [[ "$(unit node1) $(unit node2)" == 'active inactive' || "$(unit node1) $(unit node2)" == 'inactive active' ]] ||
        die "the unit runs on two hosts: $(unit node1) $(unit node2)"
    app_on "$owner" || { previous="$owner"; owner="$other"; other="$previous"; }
done
log 'restarting services passed'
