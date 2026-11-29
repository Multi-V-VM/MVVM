#!/usr/bin/env python3
"""Verify emitted SIMD opcodes and actual Segue AOT text in the O4 cohort."""
from pathlib import Path
import subprocess,json,struct,hashlib,re
ROOT=Path(__file__).resolve().parents[1];R=ROOT/'artifact/result/amd_segue_wasmopt_20260930';BASE=ROOT/'artifact/result/amd_segue_20260930'
result={'simd128':{},'segue':{},'runtime':'WAMR 2.4.5','wasm_opt':'Binaryen 133 -O4'}
for name in ['linpack','llama','bt','cg','ft','lu','mg','sp']:
    for suffix in ['.wasm','.o4.wasm']:
        p=R/'bin'/(name+suffix);s=subprocess.check_output(['wasm-objdump','-d',str(p)],text=True);ops={}
        for line in s.splitlines():
            if '|' not in line:continue
            words=line.split('|',1)[1].split()
            if words and re.match(r'(v128|[if](8x16|16x8|32x4|64x2))\.',words[0]):ops[words[0]]=ops.get(words[0],0)+1
        assert ops,(name,suffix)
        result['simd128'][name+suffix]={'sha256':hashlib.sha256(p.read_bytes()).hexdigest(),'static_simd_instructions':sum(ops.values()),'opcodes':ops}
    for variant in ['plain','segue','optsegue']:
        p=R/'bin'/(name+'.'+variant+'.aot');data=p.read_bytes();assert data[:8]==b'\x00aot\x05\x00\x00\x00';pos=8;code=None
        while pos<len(data):
            sid,size=struct.unpack_from('<II',data,pos);section=data[pos+8:pos+8+size];assert len(section)==size
            if sid==2:code=section[4+struct.unpack_from('<I',section)[0]:]
            pos=(pos+8+size+3)&~3
        assert code is not None;raw=R/'bin'/(name+'.'+variant+'.text');raw.write_bytes(code)
        s=subprocess.check_output(['objdump','-D','-b','binary','-m','i386:x86-64',str(raw)],text=True);gs=[l for l in s.splitlines() if '%gs:' in l];assert bool(gs)==(variant!='plain')
        result['segue'][name+'.'+variant]={'sha256':hashlib.sha256(data).hexdigest(),'gs_instructions':len(gs),'examples':gs[:3]}
old=json.loads((BASE/'segue_activation.json').read_text());runtime=ROOT/'artifact/tools/wamr-2.4.5/iwasm'
assert hashlib.sha256(runtime.read_bytes()).hexdigest()==old['runtime_sha256']
result['runtime_sha256']=old['runtime_sha256'];result['runtime_wrgsbase']=old['runtime_wrgsbase']
(R/'optimization_verification.json').write_text(json.dumps(result,indent=2)+'\n')
print('All 16 Wasm modules contain SIMD128; all 16 Segue AOT files contain GS addressing; plain AOT does not.')
