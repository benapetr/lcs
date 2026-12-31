#!/usr/bin/env bash
# A host uses a new configuration already, one of the others not yet. When the
# third one fails now, running resources wait for the slow one instead of being
# stopped, but only as long as their leases are valid.
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

LEASE_MS=5000 RENEW_MS=1000 PEER_TIMEOUT_MS=2000
"${CC:-cc}" -shared -fPIC -Wall -Wextra "$ROOT_DIR/tests/integration/helpers/bad_storage.c" -o "$TEST_TMP/bad_storage.so" -ldl
start_bad() { LD_PRELOAD="$TEST_TMP/bad_storage.so" LCS_BAD_STORAGE="$TEST_TMP/$1" start_host "$1"; }
applied() { on "$1" --json config status 2>/dev/null | python3 -c 'import json,sys; s=json.load(sys.stdin); print(s["applied_revision"], s["application_state"])' 2>/dev/null; }
is_applied() { [[ "$(applied "$1")" == "$2 active" ]]; }
removals() { grep -c 'VIP del 127.0.0.200/32' "$TEST_TMP/logs/node1.log" || true; }

require_binaries; mkdir -p "$TEST_TMP/logs"
for node in node1 node2 node3; do write_bare_config "$node"; start_bad "$node"; done
for node in node1 node2 node3; do wait_until_waiting "$node"; done
on node1 cluster init >/dev/null
add_host node1 node2 role=quorum-only >/dev/null
add_host node1 node3 >/dev/null
create_vip1 node1
on node1 resource update vip1 home_node=node1 >/dev/null
for node in node1 node2 node3; do wait_for_hosts "$node" '1:node1:online 2:node2:online 3:node3:online'; done
all_applied() { local node; for node in node1 node2 node3; do is_applied "$node" "$1" || return 1; done; }

# Leaves node1 with the new configuration and node3, but without node2.
change_without_node2()
{
    local revision="$(applied node1)"; revision="${revision% *}"
    wait_until 15 'all hosts to use the configuration' all_applied "$revision"
    wait_until 10 'the VIP' node_status_has node1 'vip1 127.0.0.200/32 dev=lo state=active owner=node1'
    before="$(removals)"
    touch "$TEST_TMP/node2.hang"
    on node1 resource update vip1 "priority=$1" >/dev/null
    is_applied node1 "$((revision + 1))" || die 'node1 does not use the change'
    ! is_applied node2 "$((revision + 1))" || die 'node2 uses the change already'
}

log 'node2 follows in time'
change_without_node2 2
kill_host node3
sleep 1
rm "$TEST_TMP/node2.hang"
wait_until 6 'quorum with node2' node_status_has node1 'quorum: yes (2 votes'
sleep 6
[[ "$(removals)" == "$before" ]] || die 'vip1 was interrupted'
wait_for_owner node1 node1
start_bad node3
for node in node1 node2 node3; do wait_for_hosts "$node" '1:node1:online 2:node2:online 3:node3:online'; done

log 'node2 does not follow: the VIP stops when its lease ends'
change_without_node2 3
kill_host node3; killed="$(date +%s%3N)"
stopped() { [[ "$(removals)" != "$before" ]]; }
wait_until 8 'the end of the lease' stopped
(( $(date +%s%3N) - killed <= LEASE_MS + 700 )) || die 'the VIP ran longer than its lease'
log 'losing a voter during a change passed'
