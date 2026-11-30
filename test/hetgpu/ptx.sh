#!/usr/bin/env bash
# Regenerates the checked-in PTX from the CUDA sources (needs nvcc; the
# guests are built from the .ptx files, so CI does not). hgc/compositor.ptx
# also gets its embedded header, hgc/compositor_ptx.h, because hgc is built
# outside this directory too (e.g. by the Chromium WASIX port).
#   test/hetgpu/ptx.sh [NAME...]   (default: every *.cu here and in hgc/)
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
NVCC=${NVCC:-nvcc}
names=("$@")
if [[ ${#names[@]} -eq 0 ]]; then
  for cu in "$here"/*.cu "$here"/hgc/*.cu; do names+=("$(realpath --relative-to="$here" "${cu%.cu}")"); done
fi
for n in "${names[@]}"; do
  "$NVCC" -arch=compute_90 -code=sm_90 -ptx -O3 -o "$here/$n.ptx" "$here/$n.cu"
  if [[ $n == hgc/* ]]; then
    stem=$(basename "$n")
    python3 "$here/embed_ptx.py" "${stem}_ptx" "$here/$n.ptx" > "$here/$n"_ptx.h
  fi
done
