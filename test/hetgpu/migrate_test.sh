#!/usr/bin/env bash
# Checkpoint/restore checks for mvvm_hetgpu_runner with the Life guest:
#   test/hetgpu/migrate_test.sh RUNNER GUEST_DIR [SECOND_ADAPTER]
# SECOND_ADAPTER (a WGPU_ADAPTER_NAME substring, e.g. llvmpipe) adds a
# restore on a different GPU. Every resumed run must print the final board
# hash of an uninterrupted run, which must equal the CPU reference. If
# GUEST_DIR has hgcdemo.wasm, the reactor guest's last frame must likewise
# survive a checkpoint between frames (and match across adapters).
set -euo pipefail
runner=${1:?runner}
guests=${2:?guest dir}
other=${3:-}
here=$(cd "$(dirname "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
args=(256 192 300 25 11)

hash_of() { grep -o 'fnv1a=0x[0-9a-f]*' "$1" | tail -1; }
pass() { echo "PASS $*"; }

want=$(node "$here/life_ref.mjs" 256 192 300 11 | grep -o 'fnv1a=0x[0-9a-f]*')
"$runner" "$guests/life.wasm" "${args[@]}" > "$tmp/base.txt"
[[ $(hash_of "$tmp/base.txt") == "$want" ]] || { echo "FAIL baseline $(hash_of "$tmp/base.txt") != $want"; exit 1; }
pass "uninterrupted run matches the CPU reference ($want)"

"$runner" --checkpoint-at 150 --snapshot "$tmp/s.bin" --continue "$guests/life.wasm" "${args[@]}" > "$tmp/same.txt"
[[ $(hash_of "$tmp/same.txt") == "$want" ]] || { echo "FAIL in-process resume"; exit 1; }
pass "checkpoint + resume in the same process"

"$runner" --checkpoint-at 150 --snapshot "$tmp/s.bin" "$guests/life.wasm" "${args[@]}" > "$tmp/stop.txt"
grep -q '"status":"checkpointed"' "$tmp/stop.txt"
! grep -q fnv1a "$tmp/stop.txt"
"$runner" --restore "$tmp/s.bin" "$guests/life.wasm" > "$tmp/restore.txt"
[[ $(hash_of "$tmp/restore.txt") == "$want" ]] || { echo "FAIL cross-process restore"; exit 1; }
pass "checkpoint, exit, restore in a new process ($(stat -c %s "$tmp/s.bin") bytes)"

if [[ -f $guests/life.aot ]]; then
  "$runner" --aot "$guests/life.aot" --restore "$tmp/s.bin" "$guests/life.wasm" > "$tmp/aot.txt"
  [[ $(hash_of "$tmp/aot.txt") == "$want" ]] || { echo "FAIL interpreter -> AOT restore"; exit 1; }
  pass "interpreter snapshot restored under AOT"
fi

"$runner" --restore "$tmp/s.bin" --checkpoint-at 260 --snapshot "$tmp/s2.bin" "$guests/life.wasm" > /dev/null
"$runner" --restore "$tmp/s2.bin" "$guests/life.wasm" > "$tmp/chain.txt"
[[ $(hash_of "$tmp/chain.txt") == "$want" ]] || { echo "FAIL chained migration"; exit 1; }
pass "restored run checkpointed again and restored (chained migration)"

if [[ -n $other ]]; then
  WGPU_ADAPTER_NAME=$other "$runner" --restore "$tmp/s.bin" "$guests/life.wasm" > "$tmp/other.txt"
  [[ $(hash_of "$tmp/other.txt") == "$want" ]] || { echo "FAIL restore on $other"; exit 1; }
  pass "restored on another adapter: $(grep -o '"device":"[^"]*"' "$tmp/other.txt")"
fi

cp "$tmp/s.bin" "$tmp/bad.bin"
printf '\x01' | dd of="$tmp/bad.bin" bs=1 seek=4096 conv=notrunc status=none
if "$runner" --restore "$tmp/bad.bin" "$guests/life.wasm" > /dev/null 2> "$tmp/bad.err"; then
  echo "FAIL corrupt snapshot accepted"; exit 1
fi
grep -q 'checksum mismatch' "$tmp/bad.err"
pass "corrupt snapshot rejected: $(cat "$tmp/bad.err")"

if "$runner" --restore "$tmp/s.bin" "$guests/ptxbench.wasm" > /dev/null 2> "$tmp/wrong.err"; then
  echo "FAIL snapshot accepted by another guest"; exit 1
fi
pass "snapshot rejected by a different guest: $(cat "$tmp/wrong.err")"

if [[ -f $guests/hgcdemo.wasm ]]; then
  frame_of() { grep -o '"frame_sha256":"[0-9a-f]*"' "$1" | cut -d'"' -f4; }
  react=(--reactor --frames 120)
  "$runner" "${react[@]}" "$guests/hgcdemo.wasm" 1024 640 > "$tmp/r.txt"
  fwant=$(frame_of "$tmp/r.txt")
  [[ -n $fwant ]] || { echo "FAIL hgcdemo presented no frame"; exit 1; }
  "$runner" "${react[@]}" --checkpoint-at 60 --snapshot "$tmp/r.bin" "$guests/hgcdemo.wasm" 1024 640 > /dev/null
  "$runner" "${react[@]}" --restore "$tmp/r.bin" "$guests/hgcdemo.wasm" > "$tmp/r2.txt"
  [[ $(frame_of "$tmp/r2.txt") == "$fwant" ]] || { echo "FAIL hgcdemo restore: $(frame_of "$tmp/r2.txt") != $fwant"; exit 1; }
  pass "hgcdemo checkpointed between frames 59 and 60, restored: frame 119 identical (${fwant:0:16})"
  if [[ -n $other ]]; then
    WGPU_ADAPTER_NAME=$other "$runner" "${react[@]}" --restore "$tmp/r.bin" "$guests/hgcdemo.wasm" > "$tmp/r3.txt"
    [[ $(frame_of "$tmp/r3.txt") == "$fwant" ]] || { echo "FAIL hgcdemo restore on $other"; exit 1; }
    pass "hgcdemo restored on another adapter, frame 119 identical: $(grep -o '"device":"[^"]*"' "$tmp/r3.txt")"
  fi
fi
