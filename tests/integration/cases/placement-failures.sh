#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

# A resource which cannot start on one host runs on another one, and does not
# hold up the other members of its group. A file RESOURCE.NODE makes a start fail
# with the status which it holds; 75 means that it may work later.
hook="$TEST_TMP/start.sh"
printf '#!/bin/bash\nread -r status 2>/dev/null <"%s/$LCS_RESOURCE.$LCS_NODE" || exit 0\nexit "$status"\n' "$TEST_TMP" >"$hook"; chmod +x "$hook"
fails() { local node; for node in "${@:3}"; do echo "$2" >"$TEST_TMP/$1.$node"; done; }
vip() { printf '\n[vip %s]\naddress = 127.0.0.%s/32\ninterface = lo\npre_start = %s\n' "$1" "$2" "$hook"; printf '%s\n' "${@:3}"; }
prepare_cluster
for node in node1 node2 node3; do
    {
        vip single 210; vip home 211 'home_node = node1'; vip nowhere 212
        printf '\n[group strict]\ntype = keep-together\nmode = strict\n[group loose]\ntype = keep-together\nmode = best-effort\n[group apart]\ntype = anti-affinity\nmode = strict\n'
        vip broken1 220 'group = strict' 'priority = 9'; vip below1 221 'group = strict' 'priority = 1'
        vip broken2 222 'group = apart' 'priority = 9'; vip below2 223 'group = apart' 'priority = 1'
        vip main 224 'group = loose' 'priority = 9' 'home_node = node1'; vip partner 225 'group = loose' 'priority = 1'
        vip off 226; vip needs 227 'group = other' 'priority = 9' 'depends_on = off'; vip below3 228 'group = other' 'priority = 1'
        printf '\n[group other]\ntype = keep-together\nmode = strict\n'
    } >>"$(node_config "$node")"
    start_host "$node"
done
fails single 75 node1; fails home 75 node1; fails partner 75 node1; fails nowhere 75 node1 node2
fails broken1 1 node1 node2; fails broken2 75 node1 node2; fails off 1 node1 node2
runs() { status_text node2 2>/dev/null | grep -Eq "^ *$1 .* state=active owner=${2:-node[12]} "; }
wait_for_admission node1 node2 node3
wait_until 20 'main on node1' runs main node1
wait_until 20 'a resource which fails on node1 to run on node2' runs single node2
wait_until 10 'the same with a home node' runs home node2
wait_until 10 'a best-effort group to split' runs partner node2
wait_until 10 'the member below a permanently broken one' runs below1
wait_until 10 'the member below one which fails for now' runs below2
wait_until 10 'the member below one with a stopped dependency' runs below3
! runs nowhere || die 'the hook does not work'

for name in single home; do on node1 resource stop "$name" >/dev/null; done
sleep 1
for name in single home; do on node1 resource start "$name" >/dev/null; done # node1 is the first choice again.
wait_until 15 'both to leave node1 again' eval 'runs single node2 && runs home node2'

log 'after a repair on any host, the resource starts there'
rm "$TEST_TMP/nowhere.node2"
wait_until 60 'the repaired resource' runs nowhere node2
log 'placement after failures passed'
