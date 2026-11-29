#!/usr/bin/env python3
"""Randomized blocks of persistent process-pair experiments; no pseudoreplication.

One fresh pair/extent per configuration per block; warm-up generation 0 is
excluded. Analyze a pair's median first, then distributions over eight blocks.
"""
import csv, hashlib, io, json, os, random, subprocess, time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'artifact/result/ipdps_cxl_extended/runs'
BIN = OUT.parent / 'cxl_pool_experiments'

def main():
    OUT.mkdir(exist_ok=False)
    configs = []
    for size in (16, 64, 256):
        for node in (0, 1):
            for mode in ('view', 'copy', 'precopy'):
                configs.append(dict(family='reuse', mib=size, node=node, mode=mode, touch=100, passes=0))
    for touch in (0, 1, 10):
        for mode in ('view', 'precopy'):
            configs.append(dict(family='touch', mib=256, node=1, mode=mode, touch=touch, passes=0))
    for passes in (1, 4, 16):
        for node in (0, 1):
            for mode in ('view', 'precopy'):
                configs.append(dict(family='kernel', mib=64, node=node, mode=mode, touch=0, passes=passes))
    manifest = dict(seed=20260930, blocks=8, cycles=5, configs=configs,
                    clock='steady_clock', unit='fresh process-pair median',
                    binary_sha256=hashlib.sha256(BIN.read_bytes()).hexdigest(),
                    source_sha256=hashlib.sha256((ROOT/'test/cxl_pool_experiments.cpp').read_bytes()).hexdigest())
    (OUT/'manifest.json').write_text(json.dumps(manifest, indent=2)+'\n')
    rng=random.Random(manifest['seed'])
    writer=None
    with (OUT/'raw.jsonl').open('w') as raw, (OUT/'measurements.csv').open('w') as csvout:
        for block in range(8):
            order=list(range(len(configs))); rng.shuffle(order)
            for order_id, config_id in enumerate(order):
                cfg=configs[config_id]
                cmd=['numactl','--membind=0',str(BIN),'--cycles','5']
                for key,value in cfg.items():
                    if key!='family': cmd += ['--'+key,str(value)]
                start=time.time()
                p=subprocess.run(cmd, capture_output=True, text=True, timeout=120)
                rec=dict(block=block, config_id=config_id, order=order_id, config=cfg,
                         command=cmd, unix_start=start, elapsed=time.time()-start,
                         load=os.getloadavg(), returncode=p.returncode, stdout=p.stdout, stderr=p.stderr)
                raw.write(json.dumps(rec)+'\n');raw.flush()
                if p.returncode or 'PASS:' not in p.stderr: raise RuntimeError(rec)
                rows=list(csv.DictReader(io.StringIO(p.stdout)))
                assert len(rows)==6 and [int(r['cycle']) for r in rows]==list(range(6))
                for row in rows:
                    row.update(block=block, config_id=config_id, family=cfg['family'])
                    if writer is None: writer=csv.DictWriter(csvout,fieldnames=list(row));writer.writeheader()
                    writer.writerow(row)
                csvout.flush()
            print(f'completed block {block+1}/8: {(block+1)*36*5} measured generations',flush=True)

if __name__=='__main__':main()
