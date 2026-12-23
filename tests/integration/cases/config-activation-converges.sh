#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

# Every member closes its sessions when it installs the new generation. Members
# reach that point at different times, so ordinary conversion must tolerate
# those reconnects without discarding the round and entering retry backoff.
start_cluster
wait_for_admission node1 node2 node3
wait_for_quorum node1
for node in node1 node2 node3; do
    ! grep -F 'distributed resource recovery blocked' "$TEST_TMP/logs/$node.log" >&2 ||
        die "$node needed a recovery retry during an undisturbed conversion"
    ! grep -F 'protocol error' "$TEST_TMP/logs/$node.log" >&2 ||
        die "$node dropped a healthy peer during an undisturbed conversion"
done
log 'automatic conversion converged without recovery retries'
