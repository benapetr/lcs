#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
LCSD="${LCSD:-$ROOT_DIR/lcsd}"
LCS="${LCS:-$ROOT_DIR/lcs}"
TEST_TMP="${TEST_TMP:-$(mktemp -d "${TMPDIR:-/tmp}/lcs-it.XXXXXX")}"
PORT_BASE="${PORT_BASE:-$((20000 + (RANDOM % 20000)))}"
LEASE_MS="${LEASE_MS:-1200}"
RENEW_MS="${RENEW_MS:-250}"
PEER_TIMEOUT_MS="${PEER_TIMEOUT_MS:-900}"

declare -a LCS_PIDS=()

log()
{
    printf '[%s] %s\n' "$(date +%H:%M:%S)" "$*" >&2
}

die()
{
    log "ERROR: $*"
    dump_logs
    exit 1
}

cleanup_cluster()
{
    local pid
    for pid in "${LCS_PIDS[@]:-}"; do
        if kill -0 "$pid" 2>/dev/null; then
            kill "$pid" 2>/dev/null || true
        fi
    done
    sleep 0.2
    for pid in "${LCS_PIDS[@]:-}"; do
        if kill -0 "$pid" 2>/dev/null; then
            kill -9 "$pid" 2>/dev/null || true
        fi
    done
}

dump_logs()
{
    local file
    if [[ -d "$TEST_TMP/logs" ]]; then
        for file in "$TEST_TMP"/logs/*.log; do
            [[ -e "$file" ]] || continue
            printf '\n===== %s =====\n' "$file" >&2
            tail -n 120 "$file" >&2 || true
        done
    fi
}

require_binaries()
{
    [[ -x "$LCSD" ]] || die "missing lcsd binary at $LCSD; run make first"
    [[ -x "$LCS" ]] || die "missing lcs binary at $LCS; run make first"
}

# Tests specifically exercising pre-upgrade INI reloads retain a wire-5
# cluster. Normal integration cases continue to use the production wire-6 daemon.
use_wire5_daemon()
{
    LCSD="$(python3 "$ROOT_DIR/tests/integration/helpers/wire5_daemon.py")"
    require_binaries
}

node_port()
{
    if [[ "$1" =~ ^node([0-9]+)$ ]]; then
        printf '%s\n' "$((PORT_BASE + BASH_REMATCH[1]))"
        return 0
    fi
    die "unknown node $1"
}

node_socket()
{
    printf '%s/%s.sock\n' "$TEST_TMP" "$1"
}

node_config()
{
    printf '%s/%s.conf\n' "$TEST_TMP" "$1"
}

write_config()
{
    local self="$1"
    local metrics_port="$((PORT_BASE + 100 + ${self#node}))"
    cat >"$(node_config "$self")" <<EOF
[cluster]
allow_from = 127.0.0.0/8
name = integration
node = $self
bind = 127.0.0.1
port = $(node_port "$self")
socket = $(node_socket "$self")
syslog = false
metrics = false
metrics_bind = 127.0.0.1
metrics_port = $metrics_port
vip_backend = netlink
lease_ms = $LEASE_MS
renew_ms = $RENEW_MS
peer_timeout_ms = $PEER_TIMEOUT_MS
probe_count = 1
probe_timeout_ms = 50
hook_timeout_ms = 1000

[node node1]
role = full-member
address = 127.0.0.1
port = $(node_port node1)

[node node2]
role = full-member
address = 127.0.0.1
port = $(node_port node2)

[node node3]
role = quorum-only
address = 127.0.0.1
port = $(node_port node3)

[vip vip1]
address = 127.0.0.200/32
interface = lo
EOF
}

prepare_cluster()
{
    require_binaries
    mkdir -p "$TEST_TMP/logs"
    write_config node1
    write_config node2
    write_config node3
}

start_node()
{
    local node="$1"
    local extra_env_var="LCS_EXTRA_ENV_${node}"
    log "starting $node"
    env LCS_VIP_DRY_RUN=1 LCS_SYSTEMD_DRY_RUN=1 ${!extra_env_var:-} "$LCSD" -c "$(node_config "$node")" --no-syslog --no-timestamp -vv \
        >"$TEST_TMP/logs/$node.log" 2>&1 &
    LCS_PIDS+=("$!")
}

start_cluster()
{
    prepare_cluster
    start_node node1
    start_node node2
    start_node node3
}

stop_node()
{
    local node="$1"
    local idx="${node#node}"
    local arr_idx=$((idx - 1))
    local pid="${LCS_PIDS[$arr_idx]:-}"
    [[ -n "$pid" ]] || return 0
    log "stopping $node pid=$pid"
    kill "$pid" 2>/dev/null || true
    wait "$pid" 2>/dev/null || true
}

status_text()
{
    "$LCS" -s "$(node_socket "$1")" status
}

wait_until()
{
    local timeout="$1"
    local desc="$2"
    shift 2
    local end=$((SECONDS + timeout))
    while (( SECONDS < end )); do
        if "$@"; then
            return 0
        fi
        sleep 0.1
    done
    die "timeout waiting for $desc"
}

node_status_has()
{
    local node="$1"
    local pattern="$2"
    status_text "$node" 2>/dev/null | grep -Fq "$pattern"
}

node_socket_ready()
{
    local node="$1"
    # SIGKILL leaves the previous socket inode behind. Wait for the new daemon
    # to serve requests, not merely for an old pathname to exist.
    test -S "$(node_socket "$node")" && status_text "$node" >/dev/null 2>&1
}

wait_for_socket()
{
    local node="$1"
    wait_until 8 "$node responsive socket" node_socket_ready "$node"
}

wait_for_quorum()
{
    local node="$1"
    # A fresh cluster converts to JSON authority first. Verified cleanup scales
    # with its resources; config-activation-converges.sh guards against retries.
    wait_until 25 "$node quorum" node_status_has "$node" "quorum: yes"
}

node_admitted()
{
    "$LCS" -s "$(node_socket "$1")" --json config status 2>/dev/null | python3 -c '
import json, sys
s = json.load(sys.stdin)
assert s["authority"] == "json" and s["admitted"] and s["application_state"] == "active"
' 2>/dev/null
}

# Quorum is visible before automatic conversion starts, and members finish it at
# slightly different times. Runtime commands are refused until the queried node
# and the resource owner are admitted, so wait before issuing them.
wait_for_admission()
{
    local node
    for node in "$@"; do
        wait_until 40 "$node admission" node_admitted "$node"
    done
}

wait_for_owner()
{
    local node="$1"
    local owner="$2"
    wait_until 15 "vip1 owner $owner as seen by $node" \
        node_status_has "$node" "vip1 127.0.0.200/32 dev=lo state=active owner=$owner"
}

wait_for_node_offline()
{
    local observer="$1"
    local node="$2"
    wait_until 12 "$node offline as seen by $observer" \
        node_status_has "$observer" "$node role=full-member state=offline"
}

assert_no_vip_ops_in_log()
{
    local node="$1"
    if grep -Eq 'VIP (add|del)|dry-run VIP' "$TEST_TMP/logs/$node.log"; then
        die "$node performed VIP manipulation"
    fi
}

# --- Hosts which learn their cluster from "cluster init" and "host add" ---

write_bare_config()
{
    local self="$1"
    sed '/^\[node /,$d' < <(write_config "$self"; cat "$(node_config "$self")") >"$TEST_TMP/$self.bare"
    printf '%s\n' "${@:2}" >>"$TEST_TMP/$self.bare"
    mv "$TEST_TMP/$self.bare" "$(node_config "$self")"
}

start_host()
{
    local node="$1"
    env LCS_VIP_DRY_RUN=1 LCS_SYSTEMD_DRY_RUN=1 "$LCSD" -c "$(node_config "$node")" --no-syslog --no-timestamp -vv \
        >>"$TEST_TMP/logs/$node.log" 2>&1 &
    LCS_PIDS[${node#node}-1]="$!"
}

kill_host()
{
    local pid="${LCS_PIDS[${1#node}-1]}"
    kill -9 "$pid"; wait "$pid" 2>/dev/null || true
}

on() { "$LCS" -s "$(node_socket "$1")" "${@:2}"; }
add_host() { timeout 70 "$LCS" -s "$(node_socket "$1")" host add 127.0.0.1 port="$(node_port "$2")" "${@:3}"; }
hosts() { on "$1" --json host list 2>/dev/null | python3 -c 'import json,sys; print(" ".join("%(id)s:%(name)s:%(state)s" % h for h in json.load(sys.stdin)))' 2>/dev/null; }
hosts_are() { [[ "$(hosts "$1")" == "$2" ]]; }
wait_for_hosts() { wait_until 20 "$1 to list hosts $2" hosts_are "$1" "$2"; }
host_waits() { grep -Fq 'this host is not part of a cluster' <<<"$(on "$1" status 2>&1 || true)"; }
wait_until_waiting() { wait_until 20 "$1 waiting for a cluster" host_waits "$1"; }

# Usage: refused "message part" command...
refused()
{
    local expected="$1" output
    shift
    if output="$("$@" 2>&1)"; then die "accepted although it must be refused: $*"; fi
    grep -Fq -- "$expected" <<<"$output" || die "expected '$expected', got: $output"
}

start_waiting_hosts()
{
    local node
    require_binaries
    mkdir -p "$TEST_TMP/logs"
    for node in "$@"; do write_bare_config "$node"; start_host "$node"; done
    for node in "$@"; do wait_until_waiting "$node"; done
}

create_vip1() { on "$1" resource create vip1 vip address=127.0.0.200/32 interface=lo >/dev/null; wait_for_owner "$1" "$1"; }
vip1_starts() { cat "$TEST_TMP"/logs/node*.log | grep -c 'VIP add 127.0.0.200/32' || true; }
vip1_started_times() { [[ "$(vip1_starts)" == "$1" ]] || die "vip1 was started $(vip1_starts) times instead of $1"; }
