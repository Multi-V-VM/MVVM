#!/usr/bin/env python3
"""Fixed-work, paired-block AOT/native measurement with semantic checks.

Chart contract: eight reproducible workload sources; no missing-value imputation.
Ten randomized blocks, ratios paired within workload/block, median and IQR.
Pure WAMR AOT execution, without MVVM checkpoint instrumentation.
"""
from pathlib import Path
import argparse,subprocess,json,random,time,os,hashlib,resource,re,platform
ROOT=Path(__file__).resolve().parents[1];OUT=ROOT/'artifact/result/amd_segue_20260930'
WORKLOADS=['linpack','llama','bt','cg','ft','lu','mg','sp'];VARIANTS=['native','plain','segue']
def digest(p):return hashlib.sha256(p.read_bytes()).hexdigest()
def main():
    global OUT,VARIANTS
    ap=argparse.ArgumentParser();ap.add_argument('--blocks',type=int,default=10);ap.add_argument('--pilot',action='store_true');ap.add_argument('--with-wasm-opt',action='store_true');args=ap.parse_args()
    if args.with_wasm_opt:
        OUT=ROOT/'artifact/result/amd_segue_wasmopt_20260930';VARIANTS=['native','plain','segue','optsegue']
    dest=OUT/('pilot' if args.pilot else 'runs');dest.mkdir(exist_ok=True)
    if (dest/'raw.jsonl').exists():raise SystemExit('Refusing to overwrite existing measurements')
    env=os.environ.copy();env['OMP_NUM_THREADS']='1';env['LC_ALL']='C';env['LINPACK_ARRAY_SIZE']='2000'
    manifest=dict(cpu=16,memory_node=0,blocks=args.blocks,warmup_blocks=1,seed=347,cpu_model=next(l.split(':',1)[1].strip() for l in Path('/proc/cpuinfo').read_text().splitlines() if l.startswith('model name')),kernel=platform.release(),metric='fresh-process wall time including runtime startup; compilation excluded',native_flags='clang-18 -O3 -march=native -ffp-contract=off',wasm_flags='WASI SDK 24 clang-18 -O3 -msimd128 -ffp-contract=off',aot_flags='official WAMR 2.4.5 wamrc --target=x86_64 --cpu=znver4 --opt-level=3 --size-level=3; Segue adds --enable-segue',checkpoint_instrumentation=False,npb_class='W',linpack='array size 2000, 2 repetitions each rolled/unrolled, solve n=1000',llama='stories110M.bin, 32-token cap, greedy, seed 1',shared_host=True,excluded={'redis':'Original wrapper uses uninitialized string data and a 256-byte request buffer with unbounded sprintf; no safe equivalent input retained.','hdastar':'Original maze-6404.txt input unavailable.'})
    manifest['variants']=VARIANTS;manifest['wasm_opt']='Binaryen 133 -O4 before AOT, optsegue only' if args.with_wasm_opt else None
    manifest['hashes']={str(p.relative_to(ROOT)):digest(p) for p in [ROOT/'artifact/tools/wamr-2.4.5/wamrc',ROOT/'artifact/tools/wamr-2.4.5/iwasm',OUT/'inputs/stories110M.bin',OUT/'inputs/tokenizer.bin',*sorted((OUT/'bin').glob('*.native')),*[OUT/'bin'/(n+'.'+v+'.aot') for n in WORKLOADS for v in VARIANTS if v!='native']]}
    if args.with_wasm_opt:manifest['hashes']['artifact/tools/binaryen-version_133/bin/wasm-opt']=digest(ROOT/'artifact/tools/binaryen-version_133/bin/wasm-opt')
    (dest/'manifest.json').write_text(json.dumps(manifest,indent=2)+'\n')
    (dest/'lscpu.txt').write_bytes(subprocess.check_output(['lscpu']))
    rng=random.Random(347);oracle=None
    for block in range(-1,1 if args.pilot else args.blocks):
        names=WORKLOADS.copy()
        if block>=0:rng.shuffle(names)
        for name in names:
            variants=VARIANTS.copy()
            if block>=0:rng.shuffle(variants)
            for variant in variants:
                exe=OUT/'bin'/(name+'.native' if variant=='native' else name+'.'+variant+'.aot')
                cmd=[str(exe)] if variant=='native' else [str(ROOT/'artifact/tools/wamr-2.4.5/iwasm'),'--stack-size=8388608','--dir=.','--env=LINPACK_ARRAY_SIZE=2000',str(exe)]
                if name=='llama':cmd+=['stories110M.bin','-z','tokenizer.bin','-t','0.0','-s','1','-n','32']
                cmd=['numactl','--physcpubind=16','--membind=0',*cmd]
                label=f'{block:02d}_{name}_{variant}';before=resource.getrusage(resource.RUSAGE_CHILDREN);start=time.perf_counter_ns()
                p=subprocess.run(cmd,cwd=OUT/'inputs',env=env,capture_output=True,timeout=180)
                wall=(time.perf_counter_ns()-start)/1e9;after=resource.getrusage(resource.RUSAGE_CHILDREN)
                (dest/(label+'.stdout')).write_bytes(p.stdout);(dest/(label+'.stderr')).write_bytes(p.stderr)
                txt=p.stdout.decode(errors='replace');passed=p.returncode==0
                if name=='llama':
                    if oracle is None and variant=='native':oracle=hashlib.sha256(p.stdout).hexdigest()
                    passed=passed and bool(txt.strip()) and hashlib.sha256(p.stdout).hexdigest()==oracle
                elif name=='linpack':
                    found=re.search(r'VALIDATE max_error=([0-9.eE+-]+)',txt);passed=passed and found is not None and float(found[1])<=1e-8
                else:passed=passed and bool(re.search(r'Verification\s*=\s*SUCCESSFUL',txt))
                row=dict(block=block,warmup=block<0,workload=name,variant=variant,wall_s=wall,user_s=after.ru_utime-before.ru_utime,system_s=after.ru_stime-before.ru_stime,minor_faults=after.ru_minflt-before.ru_minflt,major_faults=after.ru_majflt-before.ru_majflt,involuntary_switches=after.ru_nivcsw-before.ru_nivcsw,returncode=p.returncode,semantic_check=bool(passed),stdout_sha256=hashlib.sha256(p.stdout).hexdigest(),command=cmd,loadavg=os.getloadavg(),unix_time=time.time())
                with (dest/'raw.jsonl').open('a') as f:f.write(json.dumps(row)+'\n')
                print(label,f'{wall:.4f}s',bool(passed),flush=True)
                if not passed:raise RuntimeError('Semantic check failed: '+label)
    manifest['status']='complete';(dest/'manifest.json').write_text(json.dumps(manifest,indent=2)+'\n')
if __name__=='__main__':main()
