#!/usr/bin/env python3
"""Prepare explicit fixed-work inputs without editing the benchmark checkout."""
from pathlib import Path
import shutil,subprocess,urllib.request,hashlib,json
ROOT=Path(__file__).resolve().parents[1];OUT=ROOT/'artifact/result/amd_segue_20260930';S=OUT/'source';I=OUT/'inputs'
S.mkdir(parents=True,exist_ok=True);I.mkdir(exist_ok=True)
shutil.copytree(ROOT/'bench/nas',S/'nas',dirs_exist_ok=True)
subprocess.run(['/usr/bin/clang-18','-O2','-Wno-implicit-int',str(S/'nas/sys/setparams.c'),'-o',str(S/'setparams')],check=True)
for n in ['BT','CG','FT','LU','MG','SP']:
    (S/'nas'/n/'npbparams.h').unlink(missing_ok=True)
    subprocess.run([str(S/'setparams'),n.lower(),'W'],cwd=S/'nas'/n,check=True)
for n in ['llama','linpack']:shutil.copytree(ROOT/'bench'/n,S/n,dirs_exist_ok=True)
p=S/'linpack/linpack.c';t=p.read_text().replace('arsize = 200;','arsize = 2000;')
old='nreps=1;\n        while (linpack(nreps,arsize)<10.)\n            nreps*=2;'
assert old in t;t=t.replace(old,'nreps=2;\n        linpack(nreps,arsize);')
needle='    totalt=second()-totalt;';assert t.count(needle)==1
t=t.replace(needle,needle+'\n    double max_error=0.;\n    for (int k=0;k<n;k++) if (fabs(b[k]-1.)>max_error) max_error=fabs(b[k]-1.);\n    printf("VALIDATE max_error=%.12g\\n",max_error);\n    if (!isfinite(max_error) || max_error>1.e-8) exit(3);');p.write_text(t)
model=I/'stories110M.bin';url='https://huggingface.co/karpathy/tinyllamas/resolve/main/stories110M.bin'
if not model.exists():urllib.request.urlretrieve(url,model)
shutil.copy2(S/'llama/tokenizer.bin',I/'tokenizer.bin')
manifest={'model_url':url,'model_sha256':hashlib.sha256(model.read_bytes()).hexdigest(),'source_sha256':{str(p.relative_to(OUT)):hashlib.sha256(p.read_bytes()).hexdigest() for p in S.rglob('*') if p.is_file() and p.suffix in ['.c','.h','.bin']}}
(OUT/'source_manifest.json').write_text(json.dumps(manifest,indent=2)+'\n')
