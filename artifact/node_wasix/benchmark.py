#!/usr/bin/env python3
"""Warm compiler-cache, fresh-process Node/WASIX versus host Node controls."""
import hashlib,json,os,random,subprocess,time,statistics
from pathlib import Path
R=Path(__file__).resolve().parents[2];O=R/'artifact/result/ipdps_node_wasix'
W=R/'artifact/tools/wasmer-7.4.2/bin/wasmer';S=R/'artifact/node_wasix/workloads.cjs';D=O/'swebench_lite_10.json'
def main():
 out=O/'benchmark.jsonl';f=out.open('x');rng=random.Random(20260930)
 configs=[(runtime,mode) for runtime in ['native','wasix'] for mode in ['json','compute','files']];expected={}
 for trial in range(11):
  order=list(configs);rng.shuffle(order)
  for runtime,mode in order:
   if runtime=='native':cmd=['node',str(S),mode,str(D)]
   else:cmd=[str(W),'run','--cranelift','--compiler-threads','2','--cache-dir',str(O/'cache'),'--no-tty','--volume',str(R/'artifact')+':/work',str(O/'node.wasm'),'--','/work/node_wasix/workloads.cjs',mode,'/work/result/ipdps_node_wasix/swebench_lite_10.json']
   cmd=['taskset','-c','6,8']+cmd;start=time.monotonic();p=subprocess.run(cmd,capture_output=True,text=True,timeout=90)
   row=dict(runtime=runtime,mode=mode,trial=trial,warmup=trial==0,command=cmd,returncode=p.returncode,wall_ms=(time.monotonic()-start)*1000,stdout=p.stdout,stderr=p.stderr,load=os.getloadavg())
   f.write(json.dumps(row)+'\n');f.flush()
   if p.returncode:raise RuntimeError(row)
   value=json.loads(p.stdout);assert value['mode']==mode
   if mode not in expected:expected[mode]=value['checksum']
   assert value['checksum']==expected[mode],row
  print(f'block {trial}/10 complete',flush=True)
 f.close();rows=[json.loads(l) for l in out.read_text().splitlines()];summary=[]
 for runtime,mode in configs:
  g=[r for r in rows if not r['warmup'] and r['runtime']==runtime and r['mode']==mode]
  vals={m:[r['wall_ms'] if m=='wall_ms' else json.loads(r['stdout'])['internal_ms'] for r in g] for m in ['wall_ms','internal_ms']}
  summary.append(dict(runtime=runtime,mode=mode,n=len(g),checksum=expected[mode],**{m:dict(median=statistics.median(v),min=min(v),max=max(v)) for m,v in vals.items()}))
 (O/'benchmark_summary.json').write_text(json.dumps(summary,indent=2)+'\n');print(json.dumps(summary,indent=2))
if __name__=='__main__':main()
