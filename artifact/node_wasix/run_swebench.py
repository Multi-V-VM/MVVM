#!/usr/bin/env python3
"""Node retrieval-and-patch runs; credentials never enter logs or artifacts.
Zhipu uses the user's existing Claude settings when environment credentials are
absent. Model identity is explicit; the Claude '[1m]' client suffix is not sent.
"""
import argparse,hashlib,json,os,subprocess,tempfile,time
from pathlib import Path
from urllib.parse import urlparse
R=Path(__file__).resolve().parents[2];A=R/'artifact';D=A/'result/ipdps_node_wasix'
def config(args):
 settings={}
 if args.provider=='zhipu' and args.settings.is_file():settings=json.loads(args.settings.read_text()).get('env',{})
 hosts={'zhipu':{'api.z.ai','open.bigmodel.cn'},'anthropic':{'api.anthropic.com'}}
 base=args.api_base or os.getenv('ANTHROPIC_BASE_URL') or settings.get('ANTHROPIC_BASE_URL') or ('https://api.z.ai/api/anthropic' if args.provider=='zhipu' else 'https://api.anthropic.com')
 parsed=urlparse(base)
 if parsed.scheme!='https' or parsed.hostname not in hosts[args.provider] or parsed.username or parsed.password or parsed.query:raise ValueError('API base must be the selected provider HTTPS endpoint')
 values={'ANTHROPIC_BASE_URL':base.rstrip('/'),'ANTHROPIC_MODEL':args.model,'AGENT_MAX_TURNS':str(args.max_turns),'AGENT_MAX_TOKENS':str(args.max_tokens),'GLM_REASONING_EFFORT':args.effort}
 key=(os.getenv('ZHIPUAI_API_KEY') or os.getenv('ZAI_API_KEY')) if args.provider=='zhipu' else None
 key=key or os.getenv('ANTHROPIC_AUTH_TOKEN') or os.getenv('ANTHROPIC_API_KEY') or settings.get('ANTHROPIC_AUTH_TOKEN') or settings.get('ANTHROPIC_API_KEY')
 if key:values['ANTHROPIC_AUTH_TOKEN']=key
 if args.infer and not key:raise ValueError('No API credential configured for selected provider')
 if any('\n' in v or '\r' in v for v in values.values()):raise ValueError('Invalid configuration value')
 return values

def main():
 p=argparse.ArgumentParser();p.add_argument('--runtime',choices=['native','wasix'],default='native');p.add_argument('--limit',type=int,default=1);p.add_argument('--infer',action='store_true');p.add_argument('--output',type=Path,required=True)
 p.add_argument('--provider',choices=['zhipu','anthropic'],default='zhipu');p.add_argument('--model',default='glm-5.3');p.add_argument('--api-base');p.add_argument('--settings',type=Path,default=Path.home()/'.claude/settings.json');p.add_argument('--max-turns',type=int,default=12);p.add_argument('--max-tokens',type=int,default=8192);p.add_argument('--effort',choices=['low','high','max'],default='high');p.add_argument('--instance-ids',nargs='+');p.add_argument('--checkout-cache',type=Path)
 args=p.parse_args();tasks=json.loads((D/'swebench_lite_10.json').read_text())
 if args.instance_ids:
  ids=set(args.instance_ids);tasks=[t for t in tasks if t['instance_id'] in ids]
  if len(tasks)!=len(ids):p.error('Unknown task ID')
 else:
  if not 1<=args.limit<=len(tasks):p.error('Invalid task limit')
  tasks=tasks[:args.limit]
 try:cfg=config(args)
 except ValueError as e:p.error(str(e))
 out=args.output.resolve();out.mkdir(parents=True,exist_ok=False)
 manifest=dict(runtime=args.runtime,provider=args.provider,endpoint=cfg['ANTHROPIC_BASE_URL']+'/v1/messages',selected=[t['instance_id'] for t in tasks],max_turns=args.max_turns,max_output_tokens_per_turn=args.max_tokens,reasoning_effort=args.effort,model=args.model,agent_sha256=hashlib.sha256((A/'node_wasix/agent.cjs').read_bytes()).hexdigest(),status='prepared_only',predictions_ungraded=True,runs=[])
 def save(): (out/'manifest.json').write_text(json.dumps(manifest,indent=2)+'\n')
 save();predictions=[]
 for task in tasks:
  dest=out/task['instance_id'];dest.mkdir();taskfile=dest/'task.json';taskfile.write_text(json.dumps(task)+'\n')
  checkout=(args.checkout_cache.resolve()/task['instance_id']/'repo') if args.checkout_cache else dest/'repo'
  if not checkout.exists():
   checkout.mkdir(parents=True)
   with (dest/'prepare.log').open('w') as log:
    for cmd in [['git','init','-q',str(checkout)],['git','-C',str(checkout),'remote','add','origin','https://github.com/'+task['repo']+'.git'],['git','-C',str(checkout),'fetch','--depth=1','origin',task['base_commit']],['git','-C',str(checkout),'checkout','-q','--detach','FETCH_HEAD']]:subprocess.run(cmd,check=True,stdout=log,stderr=log)
  head=subprocess.check_output(['git','-C',str(checkout),'rev-parse','HEAD'],text=True).strip()
  if head!=task['base_commit']:raise RuntimeError('Checkout does not match task base commit')
  if not args.infer:continue
  pred=dest/'prediction.jsonl';env=dict(os.environ);env.pop('ANTHROPIC_ENDPOINT',None);env.update(cfg)
  cmd=['node',str(A/'node_wasix/agent.cjs'),str(taskfile),str(checkout),str(pred)]
  with tempfile.NamedTemporaryFile(mode='w',prefix='glm-node-',delete=True) as ef:
   os.chmod(ef.name,0o600)
   for k,v in cfg.items():ef.write(k+'='+v+'\n')
   ef.flush()
   if args.runtime=='wasix':cmd=[str(A/'tools/wasmer-7.4.2/bin/wasmer'),'run','--cranelift','--compiler-threads','2','--cache-dir',str(D/'cache'),'--no-tty','--net','--env-file',ef.name,'--volume',str(A/'node_wasix')+':/code','--volume',str(dest)+':/task','--volume',str(checkout)+':/repo',str(D/'node.wasm'),'--','/code/agent.cjs','/task/task.json','/repo','/task/prediction.jsonl']
   start=time.monotonic()
   with (dest/'stdout.log').open('w') as stdout,(dest/'stderr.log').open('w') as stderr:
    try:r=subprocess.run(cmd,env=env,stdout=stdout,stderr=stderr,timeout=2400);code=r.returncode
    except subprocess.TimeoutExpired:code='timeout'
   rec=dict(instance_id=task['instance_id'],returncode=code,wall_ms=(time.monotonic()-start)*1000,prediction_written=pred.exists())
  if pred.exists():
   data=json.loads(pred.read_text());assert data['instance_id']==task['instance_id'] and data['model_name_or_path']==args.model
   predictions.append(data)
   check=subprocess.run(['git','-C',str(checkout),'apply','--check','-'],input=data['model_patch'],capture_output=True,text=True)
   rec['patch_applies']=check.returncode==0;(dest/'patch_check.log').write_text(check.stdout+check.stderr)
  manifest['runs'].append(rec);save();print(json.dumps(rec),flush=True)
 if args.infer:
  (out/'predictions.jsonl').write_text(''.join(json.dumps(x)+'\n' for x in predictions));manifest['status']='inference_attempts_complete_ungraded';save()
 print(json.dumps({k:manifest[k] for k in ['provider','model','status','selected']},indent=2))
if __name__=='__main__':main()
