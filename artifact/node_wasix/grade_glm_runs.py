#!/usr/bin/env python3
"""Grade completed model attempts with the installed official SWE-bench harness.
The evaluator's reference/test data never enter the inference checkout/mount.
"""
import concurrent.futures,json,shutil,subprocess,time
from pathlib import Path
R=Path(__file__).resolve().parents[2];B=R/'artifact/result/ipdps_glm53';E=B/'evaluation';PY=R/'artifact/tools/swebench-venv/bin/python'
def grade(runtime,record):
 iid=record['instance_id'];out=E/runtime/iid;out.mkdir(parents=True,exist_ok=False)
 pred=B/(runtime+'_10')/iid/'prediction.jsonl';result={'runtime':runtime,'instance_id':iid,'prediction_written':pred.exists(),'official_evaluation':False}
 if not pred.exists():result['status']='no_prediction'
 elif shutil.disk_usage(R).free<12*1024**3:result['status']='insufficient_disk_for_evaluation'
 else:
  cmd=[str(PY),'-m','swebench.harness.run_evaluation','--dataset_name',str(B/'evaluation_tasks.json'),'--predictions_path',str(pred),'--instance_ids',iid,'--max_workers','1','--timeout','900','--run_id','mvvm-glm53-'+runtime+'-'+iid+'-20260930','--report_dir',str(out)]
  result['command']=cmd;t=time.monotonic()
  with (out/'harness.log').open('w') as log:
   try:p=subprocess.run(cmd,cwd=out,stdout=log,stderr=log,timeout=1500);result['returncode']=p.returncode
   except subprocess.TimeoutExpired:result['returncode']='timeout'
  result['wall_s']=time.monotonic()-t
  reports=list(out.glob('logs/**/report.json'));result['reports']=[str(p.relative_to(B)) for p in reports];result['official_evaluation']=bool(reports)
  result['status']='report_available' if reports else 'evaluation_error'
  if reports:
   j=json.loads(reports[0].read_text());result['resolved']=j.get(iid,{}).get('resolved');result['report']=j
 (out/'evaluation_record.json').write_text(json.dumps(result,indent=2)+'\n');return result

def main():
 E.mkdir(exist_ok=False);seen=set();futures=[];summaries=[]
 with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
  while True:
   done=0
   for runtime in ['native','wasix']:
    file=B/(runtime+'_10')/'manifest.json'
    try:j=json.loads(file.read_text())
    except (FileNotFoundError,json.JSONDecodeError):continue
    done+=j['status']=='inference_attempts_complete_ungraded'
    for r in j['runs']:
     key=(runtime,r['instance_id'])
     if key not in seen:seen.add(key);futures.append(pool.submit(grade,runtime,r))
   complete=[f for f in futures if f.done()]
   for f in complete:
    result=f.result();summaries.append(result);print(json.dumps({k:result.get(k) for k in ['runtime','instance_id','status','resolved']}),flush=True);futures.remove(f)
    (E/'summary.json').write_text(json.dumps(summaries,indent=2)+'\n')
   if done==2 and not futures:break
   time.sleep(2)
 print('Graded/recorded '+str(len(summaries))+' attempts.',flush=True)
if __name__=='__main__':main()
