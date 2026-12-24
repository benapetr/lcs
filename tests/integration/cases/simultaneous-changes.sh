#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

# together ROUND ARGUMENTS1 -- ARGUMENTS2: run lcs on node1 and node2 at the same moment.
together() {
    local round="$1" first=() second=() pid; shift
    while [[ "$1" != -- ]]; do first+=("$1"); shift; done
    shift; second=("$@"); rc1=0 rc2=0
    timeout 40 "$LCS" -s "$(node_socket node1)" --json "${first[@]}" >"$TEST_TMP/$round.1" 2>&1 & pid=$!
    timeout 40 "$LCS" -s "$(node_socket node2)" --json "${second[@]}" >"$TEST_TMP/$round.2" 2>&1 || rc2=$?
    wait "$pid" || rc1=$?
}
results() { cat "$TEST_TMP/$1.1" "$TEST_TMP/$1.2"; }
field() { python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))[sys.argv[2]])' "$TEST_TMP/$1" "$2"; }
priority() { on node1 config export | python3 -c 'import json,sys; print(json.load(sys.stdin)["resources"][sys.argv[1]].get("priority"))' "$1"; }
revision() { on node1 config export | python3 -c 'import json,sys; print(json.load(sys.stdin)["revision"])'; }

start_waiting_hosts node1 node2 node3
on node1 cluster init >/dev/null
create_vip1 node1
on node1 resource create one vip address=127.0.1.1/32 interface=lo >/dev/null
on node1 resource create two vip address=127.0.1.2/32 interface=lo >/dev/null
add_host node1 node2 >/dev/null
add_host node1 node3 >/dev/null
for node in node1 node2 node3; do wait_for_hosts "$node" '1:node1:online 2:node2:online 3:node3:online'; done

log 'two different changes at the same moment are both made'
for round in 1 2 3; do
    before="$(revision)" started="$(date +%s%N)"
    together "both$round" resource update one "priority=1$round" -- resource update two "priority=2$round"
    [[ "$rc1$rc2" == 00 ]] || die "a simultaneous change failed: $(results "both$round")"
    (( ($(date +%s%N) - started) / 1000000 < 9000 )) || die 'the second change waited for a time limit'
    [[ "$(priority one) $(priority two)" == "1$round 2$round" ]] || die 'a change reported as done was not made'
    [[ "$(revision)" == "$((before + 2))" ]] || die 'a change was made more than once'
done

log 'the same setting ends with the value of the later change'
together same resource update one priority=31 -- resource update one priority=32
[[ "$rc1$rc2" == 00 ]] || die "a simultaneous change failed: $(results same)"
later=1; (( $(field same.2 applied_revision) > $(field same.1 applied_revision) )) && later=2
[[ "$(priority one)" == "3$later" ]] || die 'the later change did not win'

log 'an expected revision still protects from overwriting the other change'
base="$(revision)"
together guard --expected-revision "$base" resource update one priority=41 -- --expected-revision "$base" resource update two priority=42
[[ "$rc1$rc2" == 01 || "$rc1$rc2" == 10 ]] || die "exactly one guarded change must be made: $(results guard)"
results guard | grep -Fq revision-conflict || die "missing revision conflict: $(results guard)"
[[ "$(revision)" == "$((base + 1))" ]] || die 'a guarded change was repeated on another revision'

log 'a chosen request ID is never replaced'
base="$(revision)"
together chosen --request-id mine-1 resource update one priority=51 -- --request-id mine-2 resource update two priority=52
[[ "$rc1$rc2" == 01 || "$rc1$rc2" == 10 ]] || die "exactly one change must be made: $(results chosen)"
loser=1; [[ "$rc1" == 1 ]] || loser=2
[[ "$(field "chosen.$loser" code)" == overtaken && "$(field "chosen.$loser" request_id)" == "mine-$loser" ]] || die "wrong answer: $(results chosen)"
[[ "$(revision)" == "$((base + 1))" ]] || die 'a change reported as not made was made'

vip1_started_times 1
log 'simultaneous changes passed'
