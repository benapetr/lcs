#!/usr/bin/env bash
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT
umask 077
prepare_cluster
# This case intentionally starts no daemon. Validate the actual CLI against the
# same static membership/context and strict JSON parser used by the daemon.
python3 - "$LCS" "$(node_config node1)" "$TEST_TMP" <<'PY'
import copy, hashlib, json, subprocess, sys
from pathlib import Path
cli, config, directory = sys.argv[1:]
root = Path(directory)
base = {'schema_version': 1, 'revision': 0, 'cluster': 'integration',
        'groups': {'web': {'type': 'keep-together', 'mode': 'strict'}},
        'resources': {
            'public': {'type': 'vip', 'address': '192.0.2.10/24', 'interface': 'lo',
                       'group': 'web', 'home_node': 'node2'},
            'app': {'type': 'service', 'systemd_unit': 'app.service', 'group': 'web', 'depends_on': ['public']}}}
good = root/'resources.json'; good.write_text(json.dumps(base))
dynamic = copy.deepcopy(base); dynamic['schema_version'] = 2; dynamic['revision'] = 7
dynamic['cluster_uuid'] = '3f2b8c1e-5d47-4a90-9c6e-0b1d2e3f4a5b'
dynamic['timing'] = {'lease_ms': 5000, 'renew_ms': 1000, 'peer_timeout_ms': 5000}
dynamic['hosts'] = {f'node{i}': {'id': i, 'slot': i - 1, 'role': 'full-member', 'port': 3322} for i in (1, 2, 3)}
dynamic['next_host_id'] = 4
for resource in dynamic['resources'].values(): resource['birth_revision'] = 3
active = root/'dynamic.json'; active.write_text(json.dumps(dynamic))
def run(path, valid, data=None, context=config):
    p = subprocess.run([cli, '--config', context, '--json', 'config', 'validate', str(path)],
                       input=data, capture_output=True, timeout=5)
    assert p.returncode == (0 if valid else 1), (path, p)
    value = json.loads(p.stdout)
    assert value['valid'] is valid and not p.stderr, (path, p)
    if not valid: assert value['error']
    return value
def snapshot():
    return {p.name: (p.stat().st_mtime_ns, hashlib.sha256(p.read_bytes()).hexdigest())
            for p in root.iterdir() if p.is_file()}
before = snapshot()
assert run(good, True) == {'valid': True, 'schema_version': 1, 'revision': 0, 'resource_count': 2, 'group_count': 1}
assert run(active, True)['revision'] == 7
assert run('-', True, active.read_bytes())['schema_version'] == 2
plain = subprocess.run([cli, '-c', config, 'config', 'validate', str(good)], capture_output=True, timeout=5)
assert plain.returncode == 0 and b'Resource configuration is valid' in plain.stdout and not plain.stderr
invalid = []
for key, value in [('schema_version', 3), ('cluster', 'foreign'), ('revision', -1)]:
    candidate = copy.deepcopy(base); candidate[key] = value; invalid.append(json.dumps(candidate).encode())
candidate = copy.deepcopy(base); candidate['resources']['public']['home_node'] = 'node3'; invalid.append(json.dumps(candidate).encode())
candidate = copy.deepcopy(base); candidate['resources']['app']['depends_on'] = ['missing']; invalid.append(json.dumps(candidate).encode())
candidate = copy.deepcopy(base); candidate['resources']['public']['depends_on'] = ['app']; invalid.append(json.dumps(candidate).encode())
candidate = copy.deepcopy(base); candidate['groups'] = {}; invalid.append(json.dumps(candidate).encode())
candidate = copy.deepcopy(dynamic); candidate['resources']['app']['birth_revision'] = 8; invalid.append(json.dumps(candidate).encode())
candidate = copy.deepcopy(dynamic); del candidate['cluster_uuid']; invalid.append(json.dumps(candidate).encode())
candidate = copy.deepcopy(base); candidate['timing'] = dynamic['timing']; invalid.append(json.dumps(candidate).encode())
candidate = copy.deepcopy(dynamic); candidate['cluster_uuid'] = candidate['cluster_uuid'].upper(); invalid.append(json.dumps(candidate).encode())
candidate = copy.deepcopy(base); candidate['resources']['copy'] = dict(base['resources']['public'], home_node='node1'); invalid.append(json.dumps(candidate).encode())
candidate = copy.deepcopy(dynamic); candidate['resources']['public']['home_node'] = 'typo'; invalid.append(json.dumps(candidate).encode())
# An import takes hosts and timing from the cluster, so those of the document do not matter.
candidate = copy.deepcopy(dynamic); candidate['timing']['renew_ms'] = 5000; run('-', True, json.dumps(candidate).encode())
for key in ('timing', 'hosts', 'next_host_id'):
    candidate = copy.deepcopy(dynamic); del candidate[key]; run('-', True, json.dumps(candidate).encode())
candidate = copy.deepcopy(base); candidate['hosts'] = dynamic['hosts']; invalid.append(json.dumps(candidate).encode())
candidate = copy.deepcopy(base); candidate['cluster_uuid'] = dynamic['cluster_uuid']; invalid.append(json.dumps(candidate).encode())
candidate = copy.deepcopy(base); candidate['resources']['public']['secret'] = 'unknown'; invalid.append(json.dumps(candidate).encode())
invalid += [b'', b'{', good.read_bytes().replace(b'"revision": 0', b'"revision": 0, "revision": 1'),
            good.read_bytes()+b' trailing', good.read_bytes()+b'\0', b'\xff']
for document in invalid: run('-', False, document)
boundary = good.read_bytes().ljust(512*1024, b' ')
assert run('-', True, boundary)['revision'] == 0
run('-', False, boundary+b' ')
run(root/'missing.json', False)
# With the short configuration file of "cluster init", home nodes are checked against
# the hosts in the document. Other sections may be outdated after the conversion.
bare = root/'bare.conf'; bare.write_text('[cluster]\nname = integration\n')
leftover = root/'leftover.conf'; leftover.write_text(Path(config).read_text().replace('quorum-only', 'nonsense'))
before = snapshot()
for context in (str(bare), str(leftover)):
    run(good, True, context=context); run(active, True, context=context)
    for document in invalid[1:]:
        if b'"home_node": "node3"' not in document: run('-', False, document, context=context)
plain = subprocess.run([cli, '-c', str(leftover), 'config', 'validate', str(good)], capture_output=True, timeout=5)
assert plain.returncode == 0 and b'only the [cluster] section' in plain.stderr and b'line ' in plain.stderr, plain
run(good, False, context=str(root/'missing.conf'))
plain = subprocess.run([cli, '-c', config, 'config', 'validate', str(root/'missing.json')], capture_output=True, timeout=5)
assert plain.returncode == 1 and not plain.stdout and b'cannot open resource JSON' in plain.stderr
for arguments in (['-c', config, 'status'], ['-c', config, 'config', 'validate'],
                  ['-c', config, 'config', 'validate', str(good), 'extra'],
                  ['-s', str(root/'absent.sock'), '-c', config, 'config', 'validate', str(good)]):
    p = subprocess.run([cli]+arguments, capture_output=True, timeout=5)
    assert p.returncode == 2 and not p.stdout, (arguments, p)
assert snapshot() == before, 'offline validation rewrote an input file'
assert not list(root.glob('*.state')) and not list(root.glob('*.sock'))
PY
# The annotated template in the documentation must load.
awk '/^## Full template/ { found = 1 } found && /^```ini/ { copy = 1; next } copy && /^```/ { exit } copy' "$ROOT_DIR/docs/config.md" >"$TEST_TMP/template.conf"
echo '{"schema_version":1,"cluster":"example","revision":0,"groups":{},"resources":{}}' >"$TEST_TMP/template.json"
"$LCS" -c "$TEST_TMP/template.conf" config validate "$TEST_TMP/template.json" >/dev/null 2>"$TEST_TMP/template.log" || die 'the documented template does not load'
[[ ! -s "$TEST_TMP/template.log" ]] || die "the documented template does not load: $(cat "$TEST_TMP/template.log")"

log 'long lines and names in the configuration file'
long() { printf "%0*d" "$1" 0; }
check_ini()
{
    printf '[cluster]\nname = example\nnode = a\n%s\n[node a]\nrole = full-member\n%s\n' "$1" "$2" >"$TEST_TMP/long.conf"
    "$LCS" -c "$TEST_TMP/long.conf" config validate "$TEST_TMP/template.json" 2>&1 >/dev/null
}
# The rest of a long comment is no setting: these would be refused.
for length in 500 509 510 511 5000; do
    output="$(check_ini "# $(long "$length")lease_ms = 1" "# $(long "$length") some words")"
    [[ -z "$output" ]] || die "a comment of $length characters: $output"
done
# The port of the cluster applies to all nodes without one, also when it follows them.
printf '[node a]\nrole = full-member\n[node b]\nrole = full-member\nport = 0\n[cluster]\nname = example\nnode = a\nport = 4000\n' >"$TEST_TMP/order.conf"
grep -Fq 'line 5: invalid value' <<<"$("$LCS" -c "$TEST_TMP/order.conf" config validate "$TEST_TMP/template.json" 2>&1)" || die 'node port 0 was accepted'
names=''; sections=''
for i in 1 2 3 4 5 6 7 8; do names+="$i$(long 62), "; sections+="[vip $i$(long 62)]"$'\n'"address = 10.0.0.$i/24"$'\n''interface = eth0'$'\n'; done
output="$(check_ini '' "$sections[service all]"$'\n''systemd_unit = all.service'$'\n'"depends_on = ${names%, }")"
[[ -z "$output" ]] || die "eight long dependencies: $output"
for section in vip service group node; do
    output="$(check_ini '' "[$section $(long 64)]")"
    grep -Fq "too long $section name" <<<"$output" || die "a $section name of 64 characters was accepted"
done

log 'offline JSON validation, schema checks, bounds and no-write regression passed'
