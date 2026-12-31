#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap 'kill "${WATCHER:-}" 2>/dev/null || true; cleanup_cluster' EXIT

# Two members of a strict anti-affinity group never run on one host, whatever
# their home nodes and manual moves ask for, and they still get home if possible.
prepare_cluster
for node in node1 node2 node3; do
    sed -i "s/quorum-only/full-member/" "$(node_config "$node")"
    {
        printf '\n[group same]\ntype = anti-affinity\nmode = strict\n[group own]\ntype = anti-affinity\nmode = strict\n'
        printf '\n[vip %s]\naddress = 127.0.0.%s/32\ninterface = lo\ngroup = %s\npriority = %s\nhome_node = %s\n' \
            same1 211 same 9 node1  same2 212 same 5 node1  own1 221 own 9 node1  own2 222 own 5 node2  own3 223 own 1 node3
    } >>"$(node_config "$node")"
    start_host "$node"
done
owner() { status_text "$1" 2>/dev/null | sed -nE "s/^ *$2 .* owner=(\S+).*/\1/p"; }
runs() { status_text "${3:-node2}" 2>/dev/null | grep -Eq "^ *$1 .* state=active owner=$2 "; }
own_homes() { runs own1 node1 && runs own2 node2 && runs own3 node3; }
# Every host logs its own starts and stops, so look at the addresses there.
watch_groups()
{
    local node group
    while sleep 0.1; do
        for node in node1 node2 node3; do
            for group in same own; do
                (( $(status_text "$node" 2>/dev/null | grep -Ec "^ *$group[0-9] .* owner=$node " || true) < 2 )) ||
                    { status_text "$node" | grep "$group" >>"$TEST_TMP/together"; }
            done
        done
    done
}
wait_for_admission node1 node2 node3
wait_until 20 'the first member at home' runs same1 node1
wait_until 20 'the second one elsewhere' runs same2 'node[23]'
wait_until 20 'members with different homes at home' own_homes
watch_groups & WATCHER=$!

log 'a move to the host of another member is refused and interrupts nothing'
place="$(owner node2 same2)"; other=node2; [[ "$place" == node3 ]] || other=node3
starts() { cat "$TEST_TMP"/logs/node*.log | grep -c 'activated .* same2 on' || true; }
before="$(starts)"
for node in node1 node2 node3; do refused 'strict anti-affinity' on "$node" resource move same2 node1; done
[[ "$(starts)" == "$before" && "$(owner node2 same2)" == "$place" ]] || die 'a refused move interrupted the resource'
on node1 resource move same2 "$other" >/dev/null
runs same2 "$other" node1 || die 'the move to a free host did not work'
on node1 resource move same2 "$place" >/dev/null

log 'the other member goes home when the first one leaves, and is not joined there'
on node1 resource move same1 "$other" >/dev/null
on node1 resource move same2 node1 >/dev/null
runs same2 node1 node1 || die 'the home is not free'
on node1 resource stop same1 >/dev/null; sleep 1; on node1 resource start same1 >/dev/null
wait_until 15 'the first member beside its occupied home' runs same1 'node[23]'
sleep 3
runs same2 node1 || die 'the second member was pushed away'

log 'after a late host, all are at home again'
for node in node1 node2 node3; do kill_host "$node"; done
start_host node2; start_host node3
wait_until 25 'the two important members' eval 'runs own1 "node[23]" && runs own2 "node[23]"'
start_host node1
wait_until 40 'members with different homes at home again' own_homes
kill "$WATCHER"; wait "$WATCHER" 2>/dev/null || true
[[ ! -s "$TEST_TMP/together" ]] || { sort "$TEST_TMP/together" | uniq -c >&2; die 'two members ran on one host'; }
log 'strict group with home nodes passed'
