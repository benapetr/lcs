#!/usr/bin/env bash
# What lcs reports when the daemon is not running, is too old, or answers with
# an unknown outcome or unusual text. No daemon is started.
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/../lib.sh"
require_binaries
mkdir -p "$TEST_TMP"
python3 - "$LCS" "$TEST_TMP" <<'PY'
import json,os,socket,struct,subprocess,sys,threading
cli,tmp=sys.argv[1:]; path=tmp+'/fake.sock'
document=tmp+'/empty.json'; open(document,'w').write('{"schema_version":1,"cluster":"integration","revision":0,"groups":{},"resources":{}}')
def run(*args,socket_path=path):
    return subprocess.run([cli,'-s',socket_path,*args],capture_output=True,timeout=10)
changes=['resource disable vip1','config import '+document]
host_changes=['host remove node2','cluster set lease_ms=5000']
others=['status','resource list','reload','resource stop vip1','resource start vip1','resource move vip1 node1','resource clear-conflict vip1',
        'config status','config export','config request-status a','host list','host add 127.0.0.1','cluster init']

# Not running: every command says so, as JSON on request, and nothing can have changed.
absent=tmp+'/absent.sock'
for command in others+host_changes+changes:
    p=run('--json',*command.split(),socket_path=absent); s=json.loads(p.stdout)
    assert p.returncode==1 and not p.stderr and s['code']=='daemon-unreachable' and absent in s['context']['value'],(command,p)
    assert s.get('result','rejected')=='rejected',(command,s)
    p=run(*command.split(),socket_path=absent)
    assert p.returncode==1 and (p.stdout+p.stderr).count(b'cannot reach lcsd')==1 and b'No such file' in p.stdout+p.stderr,(command,p)
p=run('--json','nrpe',socket_path=absent)
assert p.returncode==3 and json.loads(p.stdout)['state']=='UNKNOWN',p
# An earlier attempt with this ID may have made the change.
p=run('--json','--request-id','mine','resource','disable','vip1',socket_path=absent); s=json.loads(p.stdout)
assert p.returncode==3 and s['result']=='unknown' and s['request_id']=='mine' and s['code']=='daemon-unreachable',p
for arguments in (['--request-id','a/b','resource','disable','vip1'],['config','request-status','a/b']):
    p=run('--json',*arguments); assert p.returncode==2 and not json.loads(p.stdout)['ok'],p

def receive(s,n):
    out=b''
    while len(out)<n:
        chunk=s.recv(n-len(out))
        if not chunk: raise AssertionError('truncated request')
        out+=chunk
    return out
def answered(reply,*args):
    """Runs lcs against a daemon which answers with reply(type, body)."""
    if os.path.exists(path): os.unlink(path)
    errors=[]; ids=[]
    with socket.socket(socket.AF_UNIX) as server:
        server.bind(path); server.listen(1)
        def serve():
            try:
                with server.accept()[0] as s:
                    magic,kind,_,n,seq=struct.unpack('!IHHII',receive(s,16)); body=receive(s,n)
                    if kind==43: ids.append(body[2:66].rstrip(b'\0').decode())
                    answer,data=reply(kind,body)
                    s.sendall(struct.pack('!IHHII',magic,answer,0,len(data),seq)+data)
            except Exception as e: errors.append(e)
        thread=threading.Thread(target=serve); thread.start()
        result=run(*args); thread.join(10)
        assert not thread.is_alive() and not errors,errors
    return result,ids

# Version 1.1 refuses commands which it does not know.
old=lambda kind,body:(5,struct.pack('!i',-1)+b'unsupported local CLI message'.ljust(128,b'\0'))
for command in ['config status','config export','config request-status a','host list','host add 127.0.0.1','cluster init']+host_changes+changes:
    p,_=answered(old,'--json',*command.split()); s=json.loads(p.stdout)
    assert p.returncode==1 and s['code']=='daemon-too-old' and s.get('result','rejected')=='rejected',(command,p)
# Its other answers are texts.
p,_=answered(lambda kind,body:(5,struct.pack('!i',-1)+b'unknown resource'.ljust(128,b'\0')),'resource','stop','vip1')
assert p.returncode==1 and p.stderr==b'lcs: unknown resource\n',p

def mutation(result,code,value=b''):
    def reply(kind,body):
        state=2 if result==2 else 0
        view=struct.pack('!HBB64sQ65s65s',1,1,state,body[2:66],7 if state else 0,b'a'*64 if state else b'',b'b'*64 if state else b'')
        return 44,struct.pack('!HB',3,result)+view+struct.pack('!HI65s33s257s',code,0,b'',b'',value)+struct.pack('!Q65s',0,b'')
    return reply
# An open outcome can be looked up, and has its own exit status.
for command in host_changes:
    for result,name,code in ((2,'pending',45),(3,'unknown',47)):
        p,ids=answered(mutation(result,code),*command.split())
        assert p.returncode==result and not p.stdout and f'{name} [request_id={ids[0]}]'.encode() in p.stderr and b'usage' not in p.stderr,(command,p)
        p,ids=answered(mutation(result,code),'--json',*command.split()); s=json.loads(p.stdout)
        assert p.returncode==result and not s['ok'] and s['result']==name and s['request_id']==ids[0],(command,p)
# Values which are cut within a character, or are no valid text.
for value in (('x'+'é'*200).encode()[:256],b'/x\xe9y',b'\xed\xa0\x80\xc0\xaf\xf5"\\\n\x01','/č/漢/😀'.encode()):
    p,_=answered(mutation(1,9,value),'--json','resource','update','vip1','pre_start=x')
    assert json.loads(p.stdout.decode())['context']['value'].replace('\ufffd','')==value.decode(errors='ignore'),p
PY
log 'errors without a usable daemon passed'
