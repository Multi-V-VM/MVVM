#!/usr/bin/env python3
"""Inspect the actual measured AOT text, not just the option string."""
from pathlib import Path
import struct,subprocess,json,hashlib
ROOT=Path(__file__).resolve().parents[1];R=ROOT/'artifact/result/amd_segue_20260930'
result={'runtime':'WAMR 2.4.5','aot_format_version':5,'samples':{}}
for name in ['linpack','llama','bt','cg','ft','lu','mg','sp']:
    for variant in ['plain','segue']:
        p=R/'bin'/(name+'.'+variant+'.aot');data=p.read_bytes();assert data[:8]==b'\x00aot\x05\x00\x00\x00'
        pos=8;code=None
        while pos<len(data):
            sid,size=struct.unpack_from('<II',data,pos);section=data[pos+8:pos+8+size];assert len(section)==size
            if sid==2:
                literal_size=struct.unpack_from('<I',section)[0];code=section[4+literal_size:]
            pos=(pos+8+size+3)&~3
        assert code is not None
        raw=R/'bin'/(name+'.'+variant+'.text');raw.write_bytes(code)
        output=subprocess.check_output(['objdump','-D','-b','binary','-m','i386:x86-64',str(raw)],text=True)
        gs=[line for line in output.splitlines() if '%gs:' in line]
        assert bool(gs)==(variant=='segue'),(name,variant,len(gs))
        result['samples'][name+'.'+variant]={'actual_aot_sha256':hashlib.sha256(data).hexdigest(),'text_sha256':hashlib.sha256(code).hexdigest(),'gs_instruction_count':len(gs),'examples':gs[:4]}
runtime=ROOT/'artifact/tools/wamr-2.4.5/iwasm'
dis=subprocess.check_output(['objdump','-d',str(runtime)],text=True)
result['runtime_wrgsbase']=[line for line in dis.splitlines() if 'wrgsbase' in line];assert result['runtime_wrgsbase']
result['runtime_sha256']=hashlib.sha256(runtime.read_bytes()).hexdigest()
(R/'segue_activation.json').write_text(json.dumps(result,indent=2)+'\n')
print('Actual AOT text verified: GS addressing in all eight Segue files, absent from all eight plain files.')
