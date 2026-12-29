#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

# Leftovers of a crash are removed at once, whatever the name service does. This
# also applies to a cluster which still uses its configuration files.
"${CC:-cc}" -shared -fPIC -Wall -Wextra "$ROOT_DIR/tests/integration/helpers/redirect.c" -o "$TEST_TMP/redirect.so" -ldl
export LCS_DNS_SLOW="$TEST_TMP/dns-slow" LCS_DNS_DOWN="$TEST_TMP/dns-down"
start_with_names() { LD_PRELOAD="$TEST_TMP/redirect.so" start_host "$1"; }
cleaned() { grep -Fq 'startup cleanup verified VIP vip1 inactive' "$TEST_TMP/logs/$1.log"; }
prepare_cluster
for node in node1 node2 node3; do
    for other in node1 node2 node3; do sed -i "/^\[node $other\]/,/^port/s/^address = .*/address = $other.test/" "$(node_config "$node")"; done
done

log 'the name service does not answer'
touch "$LCS_DNS_SLOW"
start_with_names node1
wait_until 3 'the cleanup of node1' cleaned node1
node_status_has node1 'node1 role=full-member' || die 'the daemon does not serve commands'

log 'a crash during a lookup does not occupy the port'
lookups() { (( $(grep -c 'started asynchronous DNS cache refresh' "$TEST_TMP/logs/node1.log") >= 2 )); }
wait_until 20 'a lookup by the running daemon' lookups
kill_host node1; rm "$TEST_TMP/logs/node1.log"; start_with_names node1
wait_until 3 'node1 to run again' node_status_has node1 'node1 role=full-member'
kill_host node1; rm "$LCS_DNS_SLOW" "$TEST_TMP/logs/node1.log"

log 'the name service fails, and works later'
touch "$LCS_DNS_DOWN"
for node in node1 node2 node3; do start_with_names "$node"; done
for node in node1 node2; do wait_until 3 "the cleanup of $node" cleaned "$node"; done
sleep 2
rm "$LCS_DNS_DOWN"
wait_for_admission node1 node2 node3
wait_until 15 'vip1 to run' node_status_has node1 'vip1 127.0.0.200/32 dev=lo state=active'

log 'every host converted; the same holds now'
for node in node1 node2 node3; do kill_host "$node"; rm "$TEST_TMP/logs/$node.log"; done
touch "$LCS_DNS_SLOW"
for node in node1 node2 node3; do start_with_names "$node"; done
wait_until 5 'the cleanup' grep -Fq 'dry-run netlink VIP del 127.0.0.200/32' "$TEST_TMP/logs/node1.log"
log 'startup without a name service passed'
