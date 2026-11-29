#!/bin/sh
# Builds the wamrc that AOT-compiles modules for mvvm_wasix.
#
# wamrc lowers calls to imports whose native signature it knows (the WAMR
# libc-wasi, pthread and wasi-threads libraries it is built with) into calls
# that pass host pointers instead of wasm offsets. mvvm_wasix replaces those
# libraries with its own shim, which takes offsets, so a stock wamrc produces
# AOT files whose WASI calls silently see garbage. This wamrc knows none of
# them. (libc-builtin stays: it only names "env" functions, and WASIX
# modules import nothing but the memory from "env".)
#
# usage: build-wamrc.sh BUILD_DIR [extra cmake args...]
#   e.g. build-wamrc.sh build-wamrc -DWAMR_BUILD_WITH_CUSTOM_LLVM=1 \
#            -DLLVM_DIR=/usr/lib/llvm-21/lib/cmake/llvm
# CMAKE overrides the cmake binary.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
build=${1:?usage: build-wamrc.sh BUILD_DIR [cmake args...]}
shift
cmake=${CMAKE:-cmake}

"$cmake" -S "$here/../lib/wasm-micro-runtime/wamr-compiler" -B "$build" \
    -DCMAKE_BUILD_TYPE=Release \
    -DWAMR_BUILD_LIBC_WASI=0 -DWAMR_BUILD_LIBC_UVWASI=0 \
    -DWAMR_BUILD_LIB_PTHREAD=0 -DWAMR_BUILD_LIB_WASI_THREADS=0 "$@"
"$cmake" --build "$build" -j"$(nproc)"
echo "$build/wamrc"
