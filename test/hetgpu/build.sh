#!/usr/bin/env bash
# Builds the hetGPU guests listed in guests.txt: C -> wasm32 (clang,
# freestanding) -> Asyncify (binaryen wasm-opt) -> optional AOT (wamrc, when
# WAMRC is set). Every X.ptx here is embedded as X_ptx in X_ptx.h; the .ptx
# files are checked in (regenerate them from the .cu files with ptx.sh).
#   test/hetgpu/build.sh OUT_DIR
# Reactor guests (hgcdemo: init + render_frame, composited by hgc/) need
# wasi-libc and are built with wasi-sdk when WASI_SDK points at one.
# Environment: CLANG (clang with the wasm32 target), WASM_OPT, WAMRC,
# WASI_SDK (default /opt/wasi-sdk).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=${1:?usage: build.sh OUT_DIR}
mkdir -p "$out"
CLANG=${CLANG:-clang}
WASM_OPT=${WASM_OPT:-wasm-opt}

for ptx in "$here"/*.ptx; do
  stem=$(basename "$ptx" .ptx)
  python3 "$here/embed_ptx.py" "${stem}_ptx" "$ptx" > "$out/${stem}_ptx.h"
done

# Memory is fixed (no memory.grow) so a snapshot always matches the
# instance it is restored into.
while read -r name mem; do
  "$CLANG" --target=wasm32 -O2 -nostdlib -ffreestanding -fno-builtin -I"$out" -I"$here" \
    -Wl,--no-entry -Wl,--export=__stack_pointer -Wl,-z,stack-size=1048576 \
    -Wl,--initial-memory=$mem -Wl,--max-memory=$mem \
    -o "$out/$name.plain.wasm" "$here/$name.c"
  "$WASM_OPT" -O2 --asyncify \
    --pass-arg=asyncify-imports@hetgpu.*,mvvm.frame \
    "$out/$name.plain.wasm" -o "$out/$name.wasm"
  if [[ -n ${WAMRC:-} ]]; then
    "$WAMRC" --bounds-checks=1 -o "$out/$name.aot" "$out/$name.wasm" >/dev/null
  fi
done < <(sed -e 's/#.*//' -e '/^[[:space:]]*$/d' "$here/guests.txt")

WASI_SDK=${WASI_SDK:-/opt/wasi-sdk}
if [[ -x $WASI_SDK/bin/clang ]]; then
  "$WASI_SDK/bin/clang" --target=wasm32-wasip1 -O2 -mexec-model=reactor -Wall -Wextra -Wno-unused-function \
    -I"$here" -I"$here/hgc" -o "$out/hgcdemo.wasm" "$here/hgcdemo.c" "$here/hgc/hgc.c"
else
  echo "build.sh: no wasi-sdk at $WASI_SDK (set WASI_SDK); skipping hgcdemo" >&2
fi
ls -l "$out"
