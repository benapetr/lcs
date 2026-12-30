#!/usr/bin/env bash
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
trap cleanup_cluster EXIT
prepare_cluster
# Pure CLI syntax failures must not connect, allocate a request ID, or submit.
python3 - "$LCS" "$TEST_TMP" <<'PY'
import json,subprocess,sys
cli,directory=sys.argv[1:]
for args in (['create'], ['create','test'], ['update'], ['delete'],
             ['delete','a','b'], ['enable'], ['disable'], ['enable','a','b'], ['group'], ['group','update','g'], ['group','add','g']):
    p=subprocess.run([cli,'-s',directory+'/absent.sock','--json','resource']+args,capture_output=True,text=True)
    assert p.returncode==2 and not p.stderr,(args,p)
    result=json.loads(p.stdout)
    assert result['code']=='invalid-argument-count' and result['example'],result
PY
start_cluster
admitted() {
    "$LCS" -s "$(node_socket node1)" --json config status | python3 -c '
import json,sys
s=json.load(sys.stdin); assert s["admitted"] and s["dynamic_commands"]
' 2>/dev/null
}
wait_until 45 'automatic definition admission' admitted
python3 - "$LCS" "$(node_socket node1)" "$(node_config node1)" <<'PY'
import json,socket as net,subprocess,sys
cli,socket,config=sys.argv[1:]
def rejected(arguments,code,field=None,value=None):
    p=subprocess.run([cli,'-s',socket,'--json']+arguments,capture_output=True,text=True,timeout=40)
    assert p.returncode==1,(arguments,p)
    s=json.loads(p.stdout); assert s['result']=='rejected' and s['code']==code,s
    assert isinstance(s['error_code'],int),s
    if field is not None: assert s['context']['field']==field,s
    if value is not None: assert s['context']['value']==value,s
    return s
s=rejected(['resource','create','test','vip'],'invalid-address','address','')
assert s['context']['subject']=='test' and 'address=' in s['example'],s
s=rejected(['resource','create','test','vip','address=192.0.2.10'],'invalid-address','address','192.0.2.10')
assert 'CIDR' in s['reason'],s
rejected(['resource','create','test','vip','address=192.0.2.10/32'],'invalid-interface','interface','')
missing = 'lcs-no-if'
try:
    net.if_nametoindex(missing)
    raise AssertionError('test interface unexpectedly exists')
except OSError:
    pass
s=rejected(['--request-id','missing-link','resource','create','test','vip','address=192.0.2.10/32','interface='+missing],
           'interface-not-found','interface',missing)
assert s['context']['subject']=='test' and s['example']=='ip -br link',s
rejected(['resource','update','vip1','interface='+missing],'interface-not-found','interface',missing)
p=subprocess.run([cli,'-s',socket,'--json','config','request-status','missing-link'],capture_output=True,text=True)
assert p.returncode==0 and json.loads(p.stdout)['state']=='unknown',p
rejected(['resource','create','test','service','systemd_unit=bad'],'invalid-service-unit','systemd_unit','bad')
rejected(['resource','create','vip1','vip'],'resource-exists')
rejected(['resource','update','vip1','priority=0'],'invalid-priority','priority','0')
rejected(['resource','update','vip1','priority=3','priority=4'],'duplicate-option','priority','4')
rejected(['resource','update','vip1','group=missing'],'unknown-group','group','missing')
# Ordinary operation errors use the typed reply too.
p=subprocess.run([cli,'-s',socket,'--json','resource','move','missing','node2'],capture_output=True,text=True)
s=json.loads(p.stdout); assert p.returncode==1 and s['code']=='unknown-resource',s
def ordinary(arguments,status,code,text):
    p=subprocess.run([cli,'-s',socket,'--json']+arguments,capture_output=True,text=True,timeout=40)
    s=json.loads(p.stdout); assert p.returncode==status and s['ok']==(not status) and s['code']==code and text in s['message'],(arguments,p)
ordinary(['resource','move','vip1','node3'],1,'target-quorum-only','quorum-only')
rejected(['resource','update','vip1','home_node=node3'],'target-quorum-only','home_node','node3')
ordinary(['resource','clear-conflict','vip1'],0,'no-conflict','nothing was changed')
ordinary(['resource','stop','vip1'],0,'stop-requested','being stopped')
ordinary(['resource','start','vip1'],0,'start-requested','may run again')
rejected(['resource','create','test','vip','address=0.0.0.0/0','interface=lo'],'invalid-address','address','0.0.0.0/0')
rejected(['resource','create','test','service','systemd_unit=x@.service'],'invalid-service-unit','systemd_unit','x@.service')
for port in ('99999','0','-1','+5','ssh','1x'):
    ordinary(['host','add','127.0.0.1','port='+port],2,'operation-failed','1 to 65535')
for options in (['--expected-revision','1','--expected-revision','1'],['--expected-revision',''],['--expected-digest','a','--expected-digest','a']):
    p=subprocess.run([cli,'-s',socket]+options+['resource','disable','vip1'],capture_output=True,text=True)
    assert p.returncode==2 and 'repeated' in p.stderr and not p.stdout,p
# Offline parser and server import share the same validation classification.
base={'schema_version':1,'revision':0,'cluster':'integration','groups':{},
      'resources':{'test':{'type':'vip','address':'bad','interface':'lo'}}}
source=json.dumps(base)
p=subprocess.run([cli,'-c',config,'--json','config','validate','-'],input=source,capture_output=True,text=True)
s=json.loads(p.stdout); assert p.returncode==1 and s['code']=='invalid-address' and s['context']['value']=='bad',s
# Bulk imports use the same local link check after schema validation.
base['resources']['test']['address']='192.0.2.10/32'
base['resources']['test']['interface']=missing
p=subprocess.run([cli,'-s',socket,'--json','config','import','-'],input=json.dumps(base),capture_output=True,text=True,timeout=40)
s=json.loads(p.stdout); assert p.returncode==1 and s['code']=='interface-not-found' and s['context']['value']==missing,s
p=subprocess.run([cli,'-s',socket,'--json','config','import','-'],input=source,capture_output=True,text=True,timeout=40)
s=json.loads(p.stdout); assert p.returncode==1 and s['code']=='invalid-address' and s['context']['value']=='bad',s
# Hints are rendered by the client in plain mode as well.
p=subprocess.run([cli,'-s',socket,'resource','create','test','vip'],capture_output=True,text=True,timeout=40)
assert p.returncode==1 and 'Example:' in p.stdout and 'address=' in p.stdout,p
PY
log 'typed validation, import, ordinary operations, CLI examples and syntax checks passed'
