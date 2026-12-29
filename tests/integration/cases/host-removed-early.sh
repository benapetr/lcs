#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT

# A host which crashed before it finished the conversion, and was removed then,
# learns about it when it returns. Normally the lower host connects, so the last
# one has to ask by itself.
"${CC:-cc}" -shared -fPIC -Wall -Wextra "$ROOT_DIR/tests/integration/helpers/bad_storage.c" -o "$TEST_TMP/bad_storage.so" -ldl
for victim in node2 node3; do
    log "$victim crashes during the conversion and is removed"
    rm -rf "$TEST_TMP"/node?.conf*
    prepare_cluster
    for node in node1 node2 node3; do sed -i 's/quorum-only/full-member/' "$(node_config "$node")"; done
    others=(node1 node3); [[ "$victim" == node2 ]] || others=(node1 node2)
    state="$(node_config "$victim").state"
    for node in "${others[@]}"; do start_host "$node"; done
    LD_PRELOAD="$TEST_TMP/bad_storage.so" LCS_BAD_STORAGE="$TEST_TMP/victim" start_host "$victim"
    # It is ready, but cannot save the decision. The others need it until they are ready, too.
    for _ in {1..3000}; do [[ ! -e "$state/barrier.json" ]] || break; sleep 0.01; done
    touch "$TEST_TMP/victim.hang"
    for node in "${others[@]}"; do wait_until 20 "$node to be ready" test -e "$(node_config "$node").state/barrier.json"; done
    kill_host "$victim"; rm "$TEST_TMP/victim.hang"
    revision="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["committed"]["snapshot"]["revision"])' "$state/agreement.json")"
    [[ "$revision" == 0 ]] || die 'too late: the conversion is finished'
    wait_for_admission "${others[@]}"
    on node1 host remove "$victim" >/dev/null
    start_host "$victim"
    wait_until_waiting "$victim"
    grep -Fq 'this host was removed' "$TEST_TMP/logs/$victim.log" || die "$victim did not report its removal"
    add_host node1 "$victim" >/dev/null
    wait_until 20 "$victim to be a member again" node_status_has node1 "$victim role=full-member state=online"
    for node in node1 node2 node3; do kill_host "$node"; done
done
log 'hosts removed before the end of the conversion passed'
