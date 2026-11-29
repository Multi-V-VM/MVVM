#!/usr/bin/env python3
"""Compile isolated, explicitly configured workloads for the AMD Fig. 7 rerun."""
from pathlib import Path
import subprocess,json,hashlib,sys
ROOT=Path(__file__).resolve().parents[1]
OUT=ROOT/'artifact/result/amd_segue_20260930'
SRC=OUT/'source';BIN=OUT/'bin';BIN.mkdir(exist_ok=True)
SDK=ROOT/'artifact/tools/wasi-sdk-24.0-x86_64-linux'
WAMRC=ROOT/'artifact/tools/wamr-2.4.5/wamrc'
records=[]
def run(cmd,name):
    p=subprocess.run(list(map(str,cmd)),stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True)
    (OUT/(name+'.log')).write_text(p.stdout)
    records.append({'name':name,'command':list(map(str,cmd)),'returncode':p.returncode})
    (OUT/'build_commands.json').write_text(json.dumps(records,indent=2)+'\n')
    if p.returncode: raise RuntimeError(name+': '+p.stdout[-1800:])
for name in ['linpack','llama','bt','cg','ft','lu','mg','sp']:
    if name in ['linpack','llama']:
        files=[SRC/name/('run.c' if name=='llama' else 'linpack.c')];inc=[]
    else:
        files=[SRC/'nas'/name.upper()/(name+'.c')]+sorted((SRC/'nas/common').glob('*.c'))
        inc=['-I'+str(SRC/'nas/common')]
    shared=['-O3','-ffp-contract=off','-Wno-unknown-pragmas','-Wno-implicit-int',*inc]
    run(['/usr/bin/clang-18',*shared,'-march=native',*files,'-lm','-o',BIN/(name+'.native')],name+'_native_build')
    extra=[]
    if name=='llama':extra=['-D_WASI_EMULATED_MMAN','-lwasi-emulated-mman']
    if name=='linpack':extra=['-D_WASI_EMULATED_PROCESS_CLOCKS','-lwasi-emulated-process-clocks']
    run([SDK/'bin/clang',*shared,'-msimd128','-Wl,-z,stack-size=8388608',*files,*extra,'-lm','-o',BIN/(name+'.wasm')],name+'_wasm_build')
    if '--frontend-only' in sys.argv:continue
    for variant,flags in [('plain',[]),('segue',['--enable-segue'])]:
        run([WAMRC,'--target=x86_64','--cpu=znver4','--opt-level=3','--size-level=3',*flags,'-o',BIN/(name+'.'+variant+'.aot'),BIN/(name+'.wasm')],name+'_'+variant+'_aot_build')
    print(name+' compiled',flush=True)
hashes={str(p.relative_to(OUT)):hashlib.sha256(p.read_bytes()).hexdigest() for name in ['linpack','llama','bt','cg','ft','lu','mg','sp'] for suffix in ['.native','.wasm','.plain.aot','.segue.aot'] for p in [BIN/(name+suffix)]}
(OUT/'binary_hashes.json').write_text(json.dumps(hashes,indent=2)+'\n')
