#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

# Broken storage may delay configuration changes, never the running cluster.
# Usage: storage-outage.sh [fail|hang]; both kinds run by default.
kinds=("${1:-fail}"); [[ -n "${1:-}" ]] || kinds=(fail hang)
"${CC:-cc}" -shared -fPIC -Wall -Wextra "$ROOT_DIR/tests/integration/helpers/bad_storage.c" -o "$TEST_TMP/bad_storage.so" -ldl

start_bad() { LD_PRELOAD="$TEST_TMP/bad_storage.so" LCS_BAD_STORAGE="$TEST_TMP/$1" start_host "$1"; }
break_storage() { local kind="$1" node; shift; for node in "$@"; do touch "$TEST_TMP/$node.$kind"; done; }
repair_storage() { rm -f "$TEST_TMP"/node?.{fail,hang}; }
sessions() { grep -c 'offline' "$TEST_TMP/logs/$1.log" || true; }
daemon_runs() { kill -0 "${LCS_PIDS[${1#node}-1]}" 2>/dev/null || die "$1 exited"; }
storage_reported() { on "$1" config status 2>/dev/null | grep -Fq 'configuration cannot be saved'; }
healthy()
{
    local node
    for node in node1 node2 node3; do daemon_runs "$node"; hosts_are "$node" '1:node1:online 2:node2:online 3:node3:online' || return 1; done
}

require_binaries; mkdir -p "$TEST_TMP/logs"
for node in node1 node2 node3; do write_bare_config "$node"; start_bad "$node"; done
for node in node1 node2 node3; do wait_until_waiting "$node"; done
on node1 cluster init >/dev/null
create_vip1 node1
add_host node1 node2 >/dev/null
add_host node1 node3 >/dev/null
wait_until 20 'a healthy cluster' healthy

n=0
for kind in "${kinds[@]}"; do
    for bad in 'node2' 'node1' 'node1 node2 node3'; do
        # Unquoted on purpose: a list of nodes.
        n=$((n + 1)); starts="$(vip1_starts)"; owner="$(status_text node2 | sed -n 's/.*vip1 .* owner=\(node[0-9]\).*/\1/p')"
        lost="$(sessions node1) $(sessions node2) $(sessions node3)"
        other=node2; [[ "$owner" == node2 ]] && other=node1
        log "storage of $bad: $kind, during a change made on node3"
        break_storage "$kind" $bad
        (timeout 60 "$LCS" -s "$(node_socket node3)" resource create "extra$n" vip address="127.0.1.$n/32" interface=lo >"$TEST_TMP/change" 2>&1 || true) &
        change=$!
        # With no working storage at all, the change does not get beyond node3.
        affected="$bad"; [[ "$bad" == *node3* ]] && affected=node3
        wait_until 25 "$affected to report its storage" storage_reported "$affected"
        healthy || die 'hosts lost each other'
        [[ "$lost" == "$(sessions node1) $(sessions node2) $(sessions node3)" ]] || die 'hosts disconnected'
        vip1_started_times "$starts"
        refused 'cannot be saved' on "$affected" resource create refused vip address=127.0.1.99/32 interface=lo
        on "$owner" resource move vip1 "$other" >/dev/null || die 'cannot move a resource without storage'
        wait_for_owner node3 "$other"
        repair_storage
        wait "$change" || true
        wait_until 25 "extra$n everywhere" bash -c "for i in 1 2 3; do '$LCS' -s '$TEST_TMP/node'\$i.sock status | grep -Eq 'extra$n .* state=active' || exit 1; done"
        wait_until 20 'a healthy cluster' healthy
        [[ "$(grep -c "VIP add 127.0.0.200/32" <(cat "$TEST_TMP"/logs/node*.log))" == $((starts + 1)) ]] || die 'vip1 was interrupted by the change'
    done
    log "failover without any storage: $kind"
    owner="$(status_text node3 | sed -n 's/.*vip1 .* owner=\(node[0-9]\).*/\1/p')"
    break_storage "$kind" node1 node2 node3
    kill_host "$owner"
    wait_until 15 'vip1 on another host' bash -c "'$LCS' -s '$(node_socket node3)' status | grep -E 'vip1 .* state=active' | grep -vq 'owner=$owner '"
    repair_storage; start_bad "$owner"
    wait_until 25 'a healthy cluster' healthy
done
log 'storage outages passed'
