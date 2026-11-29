#!/usr/bin/env python3
"""Offline HTTP protocol fixture, NOT Claude inference or SWE-bench grading."""
import http.server,json,os,subprocess,tempfile,threading,time
from pathlib import Path
R=Path(__file__).resolve().parents[2];O=R/'artifact/result/ipdps_node_wasix'
PATCH='diff --git a/example.py b/example.py\n--- a/example.py\n+++ b/example.py\n@@ -1 +1 @@\n-value = 1\n+value = 2\n'
class Handler(http.server.BaseHTTPRequestHandler):
 def log_message(self,*a):pass
 def do_POST(self):
  j=json.loads(self.rfile.read(int(self.headers['Content-Length'])))
  assert j['tools'][0]['name']=='list_files'
  if len(j['messages'])==1:
   content=[dict(type='tool_use',id='fixture_call_1',name='read_file',input={'path':'example.py'})];stop='tool_use'
  else:
   assert j['messages'][-1]['content'][0]['tool_use_id']=='fixture_call_1'
   assert 'value = 1' in j['messages'][-1]['content'][0]['content']
   content=[dict(type='text',text='```diff\n'+PATCH+'```')];stop='end_turn'
  b=json.dumps(dict(content=content,stop_reason=stop,usage={'input_tokens':0,'output_tokens':0})).encode();self.send_response(200);self.send_header('Content-Type','application/json');self.send_header('Content-Length',str(len(b)));self.end_headers();self.wfile.write(b)
def main():
 server=http.server.ThreadingHTTPServer(('127.0.0.1',0),Handler);threading.Thread(target=server.serve_forever,daemon=True).start();records=[]
 with tempfile.TemporaryDirectory(prefix='node-protocol-',dir=O) as tmp:
  t=Path(tmp);(t/'repo').mkdir();(t/'repo/example.py').write_text('value = 1\n');(t/'task.json').write_text(json.dumps(dict(instance_id='fixture__only-1',repo='fixture/only',problem_statement='Change value to 2.')))
  env=dict(os.environ,ANTHROPIC_API_KEY='offline-fixture',ANTHROPIC_MODEL='offline-fixture',ANTHROPIC_ENDPOINT=f'http://127.0.0.1:{server.server_port}/v1/messages')
  ef=t/'env';ef.write_text('\n'.join(f'{k}={env[k]}' for k in ['ANTHROPIC_API_KEY','ANTHROPIC_MODEL','ANTHROPIC_ENDPOINT'])+'\n');ef.chmod(0o600)
  for runtime in ['native','wasix']:
   out=t/(runtime+'.jsonl')
   if runtime=='native':cmd=['node',str(R/'artifact/node_wasix/agent.cjs'),str(t/'task.json'),str(t/'repo'),str(out)]
   else:cmd=[str(R/'artifact/tools/wasmer-7.4.2/bin/wasmer'),'run','--cranelift','--compiler-threads','2','--cache-dir',str(O/'cache'),'--no-tty','--net','--volume',str(t)+':/fixture','--volume',str(R/'artifact/node_wasix')+':/code','--env-file',str(ef),str(O/'node.wasm'),'--','/code/agent.cjs','/fixture/task.json','/fixture/repo','/fixture/'+out.name]
   start=time.monotonic();p=subprocess.run(cmd,env=env,capture_output=True,text=True,timeout=90)
   record=dict(runtime=runtime,returncode=p.returncode,stdout=p.stdout,stderr=p.stderr,seconds=time.monotonic()-start,valid=False)
   if out.exists():prediction=json.loads(out.read_text());record['valid']=prediction['model_patch']==PATCH;record['metrics']=json.loads(Path(str(out)+'.metrics.json').read_text())
   records.append(record)
 server.shutdown();(O/'protocol_fixture.json').write_text(json.dumps(records,indent=2)+'\n');print(json.dumps(records,indent=2));assert all(r['valid'] and r['returncode']==0 for r in records)
if __name__=='__main__':main()
