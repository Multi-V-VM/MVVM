AMD Fig. 7 rerun, 2026-09-30

Scope: upstream WAMR 2.4.5 AOT execution with and without Segue.
This experiment does not measure MVVM equivalence-point instrumentation,
checkpoint/restore, CXL memory, or accelerator migration.

Native: Ubuntu clang 18.1.8, -O3 -march=native -ffp-contract=off.
Wasm: WASI SDK 24 clang 18.1.2, -O3 -msimd128 -ffp-contract=off.
Both use the same prepared C sources. AOT: --target=x86_64 --cpu=znver4
--opt-level=3 --size-level=3; the Segue variant additionally uses
--enable-segue (all load/store types). Default hardware-trap bounds protection
is retained. No --disable-bounds-checks, PGO, wasm-opt, or fast-math is used.
This is optimized source compilation, not a comparison against tuned BLAS or
another hand-optimized native library. Front-end patch versions differ.

All six NPB kernels use generated Class W parameters, with OpenMP disabled.
Linpack uses a fixed array size 2000, solving n=1000, and two repetitions each
of rolled/unrolled factorization/solve. The original adaptive 10-second loop
is replaced identically in both builds; final max solution error must <=1e-8.
Llama uses stories110M.bin, greedy decoding, seed 1, a 32-token cap. Every
output byte must equal the native warmup output. NPB's built-in verification
must report SUCCESSFUL on every run. Raw stdout/stderr are retained.

One warmup per workload/variant, then 10 randomized blocks with seed 347.
Each block contains all eight workloads and three variants once. A task is
pinned to CPU 16 with memory bound to DRAM NUMA node 0. Compilation is excluded;
process launch, runtime loading, input loading and application execution are
included. Ratios are AOT/native wall times paired by workload and block.
Graph points are medians of 10 paired ratios, bars are 25th/75th percentiles.
The geometric mean is over the eight per-workload median ratios, not pooled
time or a confidence interval. The host is shared with unrelated jobs;
measurements are not an exclusive-host controlled microarchitectural study.

Redis omitted: original wrapper uses uninitialized data as a C string and
unbounded sprintf into a 256-byte buffer; reproducing its time is unsafe and
not a meaningful application result. hdastar omitted: maze-6404.txt is absent.
Neither missing workload is filled with a historical value. Existing policy
and migration experiments are not rerun by these scripts.

Files:
  build_commands.json: complete successful final compiler command lines
  tool_versions.json: compiler and runtime versions
  source_manifest.json, binary_hashes.json: prepared-source and binary hashes
  segue_activation.json: GS memory operands extracted from the actual measured AOT
    code sections, plus runtime wrgsbase instructions
  runs/manifest.json: complete protocol and executable/input hashes
  runs/raw.jsonl: all warmup and timed rows; stdout/stderr alongside
  summary.csv, summary.json: derived paired ratios

Reproduce from repository root, with matching tools installed:
  python artifact/prepare_amd_segue.py
  python artifact/build_amd_segue.py
  python artifact/verify_amd_segue.py
  python artifact/run_amd_segue.py
  python 640d115edebc8133b9e44cfc/scripts/plot_amd_segue.py
The collector refuses to overwrite an existing runs/raw.jsonl; archive the
entire runs directory before a new independent repetition.

Tool downloads:
https://github.com/WebAssembly/wasi-sdk/releases/tag/wasi-sdk-24
https://github.com/wasm-micro-runtime/wasm-micro-runtime/releases/tag/WAMR-2.4.5
Model: https://huggingface.co/karpathy/tinyllamas/resolve/main/stories110M.bin
Tuning reference: https://github.com/wasm-micro-runtime/wasm-micro-runtime/blob/main/doc/perf_tune.md

Exploratory pilots and failed vendored-compiler builds are excluded. The
vendored compiler crashed in LLVM while compiling CG. Final plotted binaries
all use the same official WAMR 2.4.5 release, with no source modifications.
