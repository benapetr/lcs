#!/usr/bin/env bash
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT
start_cluster
admitted() {
    "$LCS" -s "$(node_socket "$1")" --json config status | python3 -c '
import json,sys
s=json.load(sys.stdin); assert s["admitted"] and s["applied_revision"]==s["committed_revision"]==int(sys.argv[1])
' "$2" 2>/dev/null
}
all_admitted() {
    for node in node1 node2 node3; do wait_until 45 "$node revision $1 admitted" admitted "$node" "$1"; done
}
connections() {
    python3 - "${LCS_PIDS[@]}" <<'PY'
import json,os,sys
result={}
for pid in sys.argv[1:]:
    owned=set()
    for fd in os.scandir('/proc/'+pid+'/fd'):
        try: target=os.readlink(fd.path)
        except FileNotFoundError: continue
        if target.startswith('socket:['): owned.add(target[8:-1])
    established=[]
    with open('/proc/'+pid+'/net/tcp') as f:
        for line in list(f)[1:]:
            fields=line.split()
            if fields[3]=='01' and fields[9] in owned: established.append(fields[9])
    assert len(established)==2,(pid,established)
    result[pid]=sorted(established)
print(json.dumps(result,sort_keys=True))
PY
}
unchanged() {
    local revision="$1"; shift
    "$LCS" -s "$(node_socket node1)" --json "$@" >"$TEST_TMP/noop.json"
    python3 - "$TEST_TMP/noop.json" "$revision" <<'PY'
import json,sys
s=json.load(open(sys.argv[1])); revision=int(sys.argv[2])
assert s['result']=='unchanged' and s['applied_revision']==s['committed_revision']==revision,s
PY
}
all_admitted 1
before="$(connections)"
"$LCS" -s "$(node_socket node1)" --json --request-id disable-first resource disable vip1 >"$TEST_TMP/changed.json"
all_admitted 2
unchanged 2 --request-id disable-repeat resource disable vip1
unchanged 2 --request-id disable-repeat resource disable vip1
"$LCS" -s "$(node_socket node1)" --json config request-status disable-repeat | python3 -c '
import json,sys
s=json.load(sys.stdin); assert s["state"]=="unknown",s
'
python3 - "$(node_config node1).state/requests.json" <<'PY'
import json,sys
records=json.load(open(sys.argv[1]))['requests']
assert not any(r['request_id']=='disable-repeat' for r in records)
PY
for arguments in \
    '--expected-revision 1 resource disable vip1' \
    '--request-id disable-first resource enable vip1'; do
    read -r -a words <<<"$arguments"
    result=0
    "$LCS" -s "$(node_socket node1)" --json "${words[@]}" >"$TEST_TMP/rejected.json" || result=$?
    [[ "$result" == 1 ]] || die 'no-op bypassed a revision or request-ID conflict'
done
"$LCS" -s "$(node_socket node1)" --json --request-id enable-first resource enable vip1 >"$TEST_TMP/changed.json"
all_admitted 3
unchanged 3 resource enable vip1
"$LCS" -s "$(node_socket node1)" --json --request-id group-first resource group add web vip1 >"$TEST_TMP/changed.json"
all_admitted 4
"$LCS" -s "$(node_socket node1)" config export >"$TEST_TMP/export.json"
unchanged 4 resource group add web vip1
unchanged 4 resource group update web mode=best-effort type=keep-together
unchanged 4 resource update vip1 address=127.0.0.200/32 interface=lo
unchanged 4 resource update vip1 home_node=
unchanged 4 config import "$TEST_TMP/export.json"
result=0
"$LCS" -s "$(node_socket node1)" --json resource update vip1 home_node=missing >"$TEST_TMP/rejected.json" || result=$?
[[ "$result" == 1 ]] || die 'an invalid change was accepted'
all_admitted 4
[[ "$(connections)" == "$before" ]] || die 'definition policy changes replaced peer TCP connections'
for node in node1 node2 node3; do
    [[ "$(grep -c 'persistent connection established' "$TEST_TMP/logs/$node.log")" == 2 ]] || die "$node reconnected while applying policy"
done
result=0
"$LCS" -s "$(node_socket node3)" --json resource enable vip1 >"$TEST_TMP/witness.json" || result=$?
[[ "$result" == 1 ]] || die 'quorum-only member accepted a definition command'
stop_node node2
stop_node node3
no_quorum() { node_status_has node1 'quorum: no'; }
wait_until 15 'remaining member loses quorum' no_quorum
result=0
"$LCS" -s "$(node_socket node1)" --json resource enable vip1 >"$TEST_TMP/no-quorum.json" || result=$?
[[ "$result" == 1 ]] || die 'no-op bypassed quorum fencing'
grep -Fq 'no-quorum' "$TEST_TMP/no-quorum.json" || die 'missing no-quorum diagnostic'
log 'idempotent policy, unchanged revision/history, preserved TCP sessions and admission guards passed'
