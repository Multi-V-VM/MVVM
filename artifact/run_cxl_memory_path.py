#!/usr/bin/env python3
"""Collect single-host MVVM memory-path measurements; never infer cross-host support.

Build the CMake target mvvm_cxl_fork_stream_test first. Pass that binary using
--binary. This runner binds private allocations to node 0; the benchmark binds
the checkpoint mapping separately. Raw stdout and failed runs are retained.
"""
import argparse
import csv
import hashlib
import itertools
import json
import os
from pathlib import Path
import random
import re
import subprocess
import time


def capture(command):
    p = subprocess.run(command, text=True, capture_output=True)
    return {"command": command, "returncode": p.returncode, "stdout": p.stdout, "stderr": p.stderr}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--binary", type=Path, required=True)
    p.add_argument("--output", type=Path, required=True)
    p.add_argument("--repeats", type=int, default=30)
    p.add_argument("--sizes-mib", type=int, nargs="+", default=[1, 16, 64, 256])
    p.add_argument("--nodes", type=int, nargs="+", default=[0, 1])
    p.add_argument("--producer-cpu", type=int, default=2)
    p.add_argument("--consumer-cpu", type=int, default=4)
    p.add_argument("--seed", type=int, default=20260930)
    args = p.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    raw_path = args.output / "raw.jsonl"
    if raw_path.exists():
        raise SystemExit("Refusing to overwrite raw.jsonl; use a new output directory")
    metadata = {"date_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
                "parameters": {k: str(v) if isinstance(v, Path) else v for k, v in vars(args).items()},
                "binary_sha256": hashlib.sha256(args.binary.read_bytes()).hexdigest(),
                "scope": "Single-host stream microbenchmark; no AOT execution, cross-host fabric, or device state",
                "environment": [capture(cmd) for cmd in [
                    ["uname", "-a"], ["lscpu"], ["numactl", "--hardware"],
                    ["lspci", "-s", "bf:00.0", "-nn", "-vv"],
                    ["git", "rev-parse", "HEAD"], ["/usr/bin/c++", "--version"]]],
                "meminfo_start": Path("/proc/meminfo").read_text(),
                "iomem": Path("/proc/iomem").read_text(),
                "cxl_devices": sorted(os.listdir("/sys/bus/cxl/devices"))}
    root = Path(__file__).resolve().parents[1]
    source_paths = ["test/cxl_fork_stream_test.cpp", "src/wamr_cxl_stream.cpp",
                    "src/wamr_memory_instance.cpp", "include/wamr_memory_instance.h",
                    "include/wamr_cxl_stream.h", "artifact/run_cxl_memory_path.py"]
    metadata["source_sha256"] = {name: hashlib.sha256((root/name).read_bytes()).hexdigest() for name in source_paths}
    topology_paths = ["/sys/bus/cxl/devices/decoder0.0/start", "/sys/bus/cxl/devices/decoder0.0/size",
                      "/sys/bus/cxl/devices/mem0/ram/size", "/sys/devices/system/memory/block_size_bytes"]
    metadata["cxl_topology"] = {name: Path(name).read_text().strip() for name in topology_paths if Path(name).exists()}
    (args.output / "environment.json").write_text(json.dumps(metadata, indent=2) + "\n")
    configs = list(itertools.product(args.sizes_mib, args.nodes, ["view", "copy"], [True]))
    # A matched first-allocation ablation for CXL view restore.
    if 1 in args.nodes:
        configs += [(size, 1, "view", False) for size in args.sizes_mib]
    rng = random.Random(args.seed)
    fields = ["trial", "warmup", "size_mib", "node", "mode", "prefault", "returncode",
              "serialize_ms", "bandwidth_gib_s", "region_setup_ms", "commit_ms", "restore_ms",
              "first_touch_ms", "scan_ms", "handoff_ms", "checksum", "restore_copy_bytes", "verified_numa_node"]
    failures = 0
    with raw_path.open("w") as raw, (args.output / "measurements.csv").open("w", newline="") as out:
        writer = csv.DictWriter(out, fieldnames=fields)
        writer.writeheader()
        for trial in range(args.repeats + 1):
            batch = configs.copy()
            rng.shuffle(batch)
            for size, node, mode, prefault in batch:
                cmd = ["numactl", "--membind=0", str(args.binary.resolve()), "--numa-node", str(node),
                       "--memory-bytes", str(size * 1024**2), "--producer-cpu", str(args.producer_cpu),
                       "--consumer-cpu", str(args.consumer_cpu)]
                if mode == "copy":
                    cmd.append("--copy-restore")
                if not prefault:
                    cmd.append("--no-prefault")
                load = Path("/proc/loadavg").read_text().strip()
                start = time.time()
                try:
                    result = capture_with_timeout(cmd)
                except subprocess.TimeoutExpired as exc:
                    result = {"command": cmd, "returncode": 124, "stdout": str(exc.stdout), "stderr": "timeout"}
                row = {"trial": trial, "warmup": int(trial == 0), "size_mib": size, "node": node,
                       "mode": mode, "prefault": int(prefault), "returncode": result["returncode"]}
                metrics = dict(re.findall(r"(\w+)=([\w.+-]+)", result["stdout"]))
                row.update({key: metrics[key] for key in fields[7:] if key in metrics})
                valid = (result["returncode"] == 0 and "PASS:" in result["stdout"]
                         and metrics.get("verified_numa_node") == str(node)
                         and metrics.get("restore_mode") == mode
                         and metrics.get("restore_copy_bytes") == str(size * 1024**2 if mode == "copy" else 0))
                if not valid:
                    failures += 1
                    row["returncode"] = result["returncode"] or 125
                raw.write(json.dumps({**row, **result, "valid": valid, "loadavg": load, "start_unix": start}) + "\n")
                raw.flush()
                writer.writerow(row)
                out.flush()
                if not valid:
                    raise SystemExit("Measurement failed; raw evidence saved; stopping without dropping the failure")
            print(f"block {trial}/{args.repeats}: {len(batch)} configurations passed", flush=True)
    metadata["meminfo_end"] = Path("/proc/meminfo").read_text()
    metadata["failures"] = failures
    (args.output / "environment.json").write_text(json.dumps(metadata, indent=2) + "\n")


def capture_with_timeout(command):
    p = subprocess.run(command, text=True, capture_output=True, timeout=120)
    return {"command": command, "returncode": p.returncode, "stdout": p.stdout, "stderr": p.stderr}


if __name__ == "__main__":
    main()
