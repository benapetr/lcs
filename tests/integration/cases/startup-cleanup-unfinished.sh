#!/usr/bin/env bash
# A host which starts removes what an earlier lcsd left behind. Until that is
# confirmed it must not vote, also when it loses quorum meanwhile. This applies
# to clusters which still use their configuration files.
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

use_wire5_daemon
prepare_cluster
for node in node1 node2 node3; do printf '\n[service app]\nsystemd_unit = app.service\n' >>"$(node_config "$node")"; done
export LCS_EXTRA_ENV_node1="LCS_VIP_OP_DELAY_MS=4000 LCS_SYSTEMD_DELAY_MS=10"
line() { grep -nF "$1" "$TEST_TMP/logs/node1.log" | head -n 1 | cut -d: -f1; }
votes() { grep -Fq 'node is now eligible to vote' "$TEST_TMP/logs/node1.log"; }
verified_before_voting()
{
    wait_until 25 'node1 to vote' votes
    local what
    for what in 'VIP vip1' 'service app'; do
        [[ -n "$(line "startup cleanup verified $what")" ]] || die "node1 votes, but the clean-up of $what was not finished"
        (( $(line "startup cleanup verified $what") < $(line 'node is now eligible to vote') )) || die "node1 voted before the clean-up of $what"
    done
}

start_node node2
start_node node3
wait_for_quorum node2

if [[ "${PART:-1}" == 1 ]]; then # PART=2 skips this
    log 'removing a VIP takes longer than the other hosts need'
    start_node node1
    verified_before_voting
    kill "${LCS_PIDS[2]}"; wait "${LCS_PIDS[2]}" 2>/dev/null || true
fi

log 'quorum is lost during the clean-up'
export LCS_EXTRA_ENV_node1='LCS_VIP_OP_DELAY_MS=4000 LCS_SYSTEMD_DELAY_MS=8000'
start_node node1
wait_until 3 'node1 to see the others' node_status_has node1 'quorum: yes'
kill -9 "${LCS_PIDS[0]}"; wait "${LCS_PIDS[0]}" 2>/dev/null || true
wait_until 3 'node1 to lose quorum' grep -Fq 'quorum lost; dropping local resources' "$TEST_TMP/logs/node1.log"
start_node node2
verified_before_voting
log 'no vote before the clean-up is confirmed'
