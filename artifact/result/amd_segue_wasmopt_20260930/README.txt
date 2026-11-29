AMD SIMD128 + Segue + wasm-opt experiment, 2026-09-30

This is a separate cohort. Do not combine ratios with the earlier 240-run
cohort under amd_segue_20260930. It uses 10 newly randomized paired blocks,
eight workloads, native plus three AOT variants: 320 timed + 32 warmup runs.

All AOT inputs already use clang -O3 -msimd128 -ffp-contract=off.
plain: WAMR 2.4.5 AOT, --target=x86_64 --cpu=znver4 --opt-level=3 --size-level=3.
segue: same, adding --enable-segue.
optsegue: Binaryen 133 wasm-opt -O4 applied to the identical Wasm input before
AOT compilation with the Segue settings. No fast-math or relaxed-SIMD option
is added. Baseline native/Wasm/AOT binaries are byte-identical copies of the
preceding cohort. Native retains -O3 -march=native -ffp-contract=off.

The original protocol README (../amd_segue_20260930/README.txt) specifies
fixed inputs, NPB Class W, timing boundaries, CPU 16 / DRAM node 0 binding,
semantic checks, and Redis/hdastar exclusions. The same protocol applies.
Whole-process times include startup/input loading; compilation is excluded.
All ratios are paired within THIS cohort. Shared-host variation remains.
O4 effects here are conditional on SIMD128 and Segue; no scalar/SIMD ablation
is claimed. These are upstream WAMR costs, not MVVM checkpoint overhead.

optimization_verification.json counts SIMD128 in the actual pre/post-O4
Wasm files and GS addressing in the measured AOT code sections. Executable
and input hashes in runs/manifest.json identify the timed binaries.

Reproduce after preparing/building the first cohort:
  python artifact/build_amd_wasmopt.py
  python artifact/verify_amd_wasmopt.py
  python artifact/run_amd_segue.py --with-wasm-opt
  python paper/scripts/plot_amd_segue.py --with-wasm-opt
The collector rejects existing measurement files. Archive the entire runs
folder before another repetition. The checkout paper folder is
640d115edebc8133b9e44cfc; it is named paper inside the full artifact bundle.

Binaryen release and verified download checksum are recorded in
artifact/tools/binaryen-version_133/download_manifest.json.
