#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

# Nothing may be stopped for a host which cannot run it.
hook="$TEST_TMP/start.sh"
printf '#!/bin/sh\n[ "$LCS_NODE" != node1 ] || [ ! -e "%s/broken" ]\n' "$TEST_TMP" >"$hook"; chmod +x "$hook"
started() { cat "$TEST_TMP"/logs/node*.log | grep -c "activated .* $1 on" || true; }
runs() { node_status_has node2 "$1 type=service unit=$1.service state=active owner=$2"; }
touch "$TEST_TMP/broken"
prepare_cluster
for node in node1 node2 node3; do
    printf 'home_node = node1\npre_start = %s\n\n[vip base]\naddress = 127.0.1.1/32\ninterface = lo\nhome_node = node1\n' "$hook" >>"$(node_config "$node")"
    printf '\n[service app]\nsystemd_unit = app.service\ndepends_on = base\nhome_node = node2\n' >>"$(node_config "$node")"
done
for node in node1 node2 node3; do start_host "$node"; done
wait_for_admission node1 node2 node3

log 'a resource which fails at home stays where it works'
wait_for_owner node2 node2
vips="$(vip1_starts)"
wait_until 15 'the dependent service' runs app node1
apps="$(started app)"
sleep 8
[[ "$(vip1_starts)" == "$vips" ]] || die 'the resource was moved to the home host where it fails'
[[ "$(started app)" == "$apps" ]] || die 'a dependent was moved away from the resource it needs'
refused 'depends on' on node2 resource move app node2
[[ "$(started app)" == "$apps" ]] || die 'a refused move interrupted the service'

log 'it returns home after the repair'
rm "$TEST_TMP/broken"
on node1 resource start vip1 >/dev/null
wait_for_owner node2 node1

log 'a host which does not finish its recovery does not keep resources stopped'
kill_host node1
wait_for_owner node2 node2
touch "$TEST_TMP/undeletable"
LCS_VIP_FAIL_DEL_FILE="$TEST_TMP/undeletable" start_host node1
wait_until 10 'node1 to recover' node_status_has node2 'node1 role=full-member state=recovering'
on node2 resource stop vip1 >/dev/null; sleep 1; on node2 resource start vip1 >/dev/null
wait_for_owner node2 node2
log 'placement targets passed'
