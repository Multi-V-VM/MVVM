#!/usr/bin/env python3
"""Add Binaryen -O4 + Segue, preserving all previous binaries and measurements."""
from pathlib import Path
import shutil,subprocess,json,hashlib,os,time
ROOT=Path(__file__).resolve().parents[1];BASE=ROOT/'artifact/result/amd_segue_20260930';OUT=ROOT/'artifact/result/amd_segue_wasmopt_20260930'
BIN=OUT/'bin';BIN.mkdir(parents=True,exist_ok=True)
if not (OUT/'inputs').exists():(OUT/'inputs').symlink_to(BASE/'inputs',target_is_directory=True)
WOPT=ROOT/'artifact/tools/binaryen-version_133/bin/wasm-opt';WAMRC=ROOT/'artifact/tools/wamr-2.4.5/wamrc';records=[]
for name in ['linpack','llama','bt','cg','ft','lu','mg','sp']:
    for suffix in ['.native','.wasm','.plain.aot','.segue.aot']:shutil.copy2(BASE/'bin'/(name+suffix),BIN/(name+suffix))
    cmds=[('wasm_opt',[WOPT,'-O4',BIN/(name+'.wasm'),'-o',BIN/(name+'.o4.wasm')]),('optsegue_aot',[WAMRC,'--target=x86_64','--cpu=znver4','--opt-level=3','--size-level=3','--enable-segue','-o',BIN/(name+'.optsegue.aot'),BIN/(name+'.o4.wasm')])]
    for phase,cmd in cmds:
        cmd=list(map(str,cmd));start=time.perf_counter();p=subprocess.run(cmd,capture_output=True,text=True,env={**os.environ,'BINARYEN_CORES':'2'})
        (OUT/(name+'_'+phase+'.log')).write_text(p.stdout+p.stderr)
        records.append({'workload':name,'phase':phase,'command':cmd,'returncode':p.returncode,'build_wall_s':time.perf_counter()-start,'BINARYEN_CORES':2})
        (OUT/'build_commands.json').write_text(json.dumps(records,indent=2)+'\n')
        if p.returncode:raise RuntimeError(name+' '+phase+': '+p.stderr[-1000:])
    print(name+' optimized and AOT compiled',flush=True)
(OUT/'binary_hashes.json').write_text(json.dumps({p.name:hashlib.sha256(p.read_bytes()).hexdigest() for p in BIN.iterdir() if p.is_file()},indent=2)+'\n')
(OUT/'wasm_opt_version.txt').write_bytes(subprocess.check_output([str(WOPT),'--version']))
