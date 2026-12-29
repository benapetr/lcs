#!/usr/bin/env bash
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
: "${LCS_WIRE5_DAEMON:?Set LCS_WIRE5_DAEMON to a pre-wire-6 lcsd accepting the integration config (for example dd78016).}"
[[ -x "$LCS_WIRE5_DAEMON" ]] || die "wire-5 daemon is not executable"
LCS_WIRE5_HAS_ALLOW_FROM="${LCS_WIRE5_HAS_ALLOW_FROM:-1}"
[[ "$LCS_WIRE5_HAS_ALLOW_FROM" == 0 || "$LCS_WIRE5_HAS_ALLOW_FROM" == 1 ]] || die "LCS_WIRE5_HAS_ALLOW_FROM must be 0 or 1"
trap cleanup_cluster EXIT

check_members()
{
    local expected="$1" protocol="$2"
    "$LCS" -s "$(node_socket node1)" --json config status 2>/dev/null | python3 -c '
import json,sys
s=json.load(sys.stdin)
assert s["matching_members"] == int(sys.argv[1])
assert s["dynamic_commands"] is False and s["activation_ready"] is False
assert s["authority"] == "ini" and s["configured_members"] == 3 and s["cluster_uuid"] is None
' "$expected" 2>/dev/null || return 1
    "$LCS" -s "$(node_socket node1)" --json status | python3 -c '
import json,sys
s=json.load(sys.stdin)
assert s["cluster"]["effective_protocol"] == int(sys.argv[1])
assert s["resources"][0]["owner"] == "node1"
' "$protocol" 2>/dev/null
}

prepare_cluster
# JSON holds only valid UTF-8, the configuration file of a release any path.
hook="$TEST_TMP/"$'caf\xe9'
printf '#!/bin/sh\necho >>"%s"\n' "$TEST_TMP/hook-ran" >"$hook"
chmod +x "$hook"
for node in node1 node2 node3; do printf 'pre_start = %s\n' "$hook" >>"$(node_config "$node")"; done
if [[ "$LCS_WIRE5_HAS_ALLOW_FROM" == 0 ]]; then
    for node in node2 node3; do
        sed -i '/^allow_from = /d' "$(node_config "$node")"
    done
fi
start_node node1
LCSD="$LCS_WIRE5_DAEMON" start_node node2
LCSD="$LCS_WIRE5_DAEMON" start_node node3
for node in node1 node2 node3; do
    wait_for_socket "$node"
    wait_for_quorum "$node"
done
wait_for_owner node1 node1
if [[ "$LCS_WIRE5_HAS_ALLOW_FROM" == 0 ]]; then
    for node in node2 node3; do
        [[ ! -d "$(node_config "$node").state" ]] ||
            die "released legacy member unexpectedly prepared dynamic state"
    done
fi
wait_until 10 "legacy peers remain usable without new metadata" check_members 1 5
"$LCS" -s "$(node_socket node1)" --json config status | python3 -c '
import json,sys
s=json.load(sys.stdin)
for n in s["nodes"]:
    if not n["self"]:
        assert n["protocol"] == 5 and n["connected"] is True
        assert n["metadata_known"] is False and n["prepared"] is None
'
if "$LCS" -s "$(node_socket node2)" config status >"$TEST_TMP/old-command.log" 2>&1; then
    die "old daemon unexpectedly accepted the new local command"
fi
grep -Fq 'unsupported local CLI message' "$TEST_TMP/old-command.log" || die "new CLI did not explain old-daemon rejection"
# Released ordinary replies retain their legacy text codec. This is separate
# from the unreleased dynamic formats, which have no compatibility decoder.
legacy_result=0
"$LCS" -s "$(node_socket node2)" --json resource move missing node1 >"$TEST_TMP/legacy-error.json" || legacy_result=$?
(( legacy_result == 1 )) || die 'old daemon did not reject the unknown resource'
python3 - "$TEST_TMP/legacy-error.json" <<'PYTHON'
import json,sys
s=json.load(open(sys.argv[1]))
assert s['ok'] is False and s['code']=='operation-failed' and 'unknown VIP' in s['message'],s
PYTHON

initial_epoch="$("$LCS" -s "$(node_socket node1)" --json status | python3 -c 'import json,sys;print(json.load(sys.stdin)["resources"][0]["epoch"])')"

log "upgrading the other full member while retaining wire-5 quorum-only peering"
stop_node node2
if [[ "$LCS_WIRE5_HAS_ALLOW_FROM" == 0 ]]; then
    sed -i '/^\[cluster\]$/a allow_from = 127.0.0.0/8' "$(node_config node2)"
fi
start_node node2
wait_for_socket node2
wait_for_quorum node2
wait_until 10 "two matching new members with effective wire 5" check_members 2 5
# Prepared metadata is not restart-recovery/lease-voting readiness. Keep the
# old quorum-only voter online until the upgraded full member can actually vote.
wait_until 10 "upgraded full member is eligible to vote" node_status_has node1 "node2 role=full-member state=online"

# Until the final member upgrades, the active INI lease is unchanged and no
# durable freeze may be created.
"$LCS" -s "$(node_socket node1)" --json status | python3 -c '
import json,sys
r=json.load(sys.stdin)["resources"][0]
assert r["owner"]=="node1" and r["epoch"]==int(sys.argv[1])
' "$initial_epoch"
for node in node1 node2; do
    [[ ! -e "$(node_config "$node").state/activation.json" ]] || die 'mixed cluster froze before witness upgrade'
done
log "upgrading the quorum-only member and negotiating wire 6"
stop_node node3
if [[ "$LCS_WIRE5_HAS_ALLOW_FROM" == 0 ]]; then
    sed -i '/^\[cluster\]$/a allow_from = 127.0.0.0/8' "$(node_config node3)"
fi
start_node node3
wait_for_socket node3
activated_status()
{
    "$LCS" -s "$(node_socket "$1")" --json config status 2>/dev/null | python3 -c '
import json,sys
s=json.load(sys.stdin)
assert s["authority"]=="json" and s["admitted"]
assert s["dynamic_commands"] == (next(n for n in s["nodes"] if n["self"])["role"] != "quorum-only")
assert s["committed_revision"]==s["applied_revision"]==1
assert all(n["connected"] and n["protocol"]==6 for n in s["nodes"])
' 2>/dev/null
}
for node in node1 node2 node3; do
    wait_until 45 "$node automatic migration after final upgrade" activated_status "$node"
    wait_for_quorum "$node"
done
uuids="$(for node in node1 node2 node3; do
    "$LCS" -s "$(node_socket "$node")" --json config status | python3 -c 'import json,sys,uuid; u=json.load(sys.stdin)["cluster_uuid"]; assert uuid.UUID(u).version==4; print(u)'
done | sort -u)"
[[ "$(wc -l <<<"$uuids")" == 1 ]] || die "members disagree about the cluster UUID: $uuids"
# Either full member may start it after the conversion.
wait_until 15 'vip1 to run after the conversion' node_status_has node1 'vip1 127.0.0.200/32 dev=lo state=active'
"$LCS" -s "$(node_socket node1)" config export | python3 -c '
import json,os,sys
assert bytes.fromhex(json.load(sys.stdin)["resources"]["vip1"]["pre_start"]["hex"])==os.fsencode(sys.argv[1])
' "$hook" || die 'the upgrade changed the path of the hook'
rm -f "$TEST_TMP/hook-ran"
on node1 resource stop vip1 >/dev/null
on node1 resource start vip1 >/dev/null
wait_until 15 'the hook to run after the upgrade' test -s "$TEST_TMP/hook-ran"
wait_until 15 'vip1 to run again' node_status_has node1 'vip1 127.0.0.200/32 dev=lo state=active'
for node in node1 node2 node3; do wait_for_hosts "$node" '1:node1:online 2:node2:online 3:node3:online'; done
assert_no_vip_ops_in_log node3
if grep -Eq 'unsupported peer message|message requires a newer negotiated protocol|protocol error' "$TEST_TMP"/logs/*.log; then
    die "a new message escaped onto a legacy session or a legacy HELLO was broken"
fi
log "changing the hosts of the upgraded cluster"
write_bare_config node4; start_node node4; wait_until_waiting node4
starts="$(vip1_starts)"
add_host node1 node4 >/dev/null
on node1 host remove node3 >/dev/null
for node in node1 node2 node4; do wait_for_hosts "$node" '1:node1:online 2:node2:online 4:node4:online'; done
vip1_started_times "$starts"

log "going back to the previous release, as described in docs/manual.md"
new_daemon="$LCSD"
for pid in "${LCS_PIDS[@]}"; do kill "$pid" 2>/dev/null || true; done
for pid in "${LCS_PIDS[@]}"; do wait "$pid" 2>/dev/null || true; done
LCS_PIDS=()
runs_ini() { "$LCS" -s "$(node_socket "$1")" status 2>/dev/null | grep -Fq 'vip1 127.0.0.200/32 dev=lo state=active owner=node1'; }
LCSD="$LCS_WIRE5_DAEMON"
if [[ "$LCS_WIRE5_HAS_ALLOW_FROM" == 0 ]]; then
    for node in node1 node2 node3; do sed -i '/^allow_from = /d' "$(node_config "$node")"; done
fi
for node in node1 node2 node3; do start_node "$node"; done
for node in node1 node2 node3; do wait_until 25 "the previous release on $node" runs_ini "$node"; done
log "and upgrading once more"
for pid in "${LCS_PIDS[@]}"; do kill "$pid"; wait "$pid" 2>/dev/null || true; done
LCS_PIDS=(); LCSD="$new_daemon"
for node in node1 node2 node3; do
    rm -rf "$(node_config "$node").state"
    grep -q '^allow_from' "$(node_config "$node")" || sed -i '/^\[cluster\]$/a allow_from = 127.0.0.0/8' "$(node_config "$node")"
    start_node "$node"
done
for node in node1 node2 node3; do wait_until 45 "$node after the second upgrade" activated_status "$node"; done
log "wire-5 to wire-6 rolling compatibility regression passed"
