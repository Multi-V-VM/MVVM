#!/usr/bin/env bash
# Assembles the MVVM x hetGPU web demo into OUT_DIR:
#   web/build.sh OUT_DIR GUEST_DIR HETGPU_WEB_DIST [RUNNER]
# GUEST_DIR is the output of test/hetgpu/build.sh, HETGPU_WEB_DIST is
# hetGPU's hetgpu_web/dist (hetgpu.js + ptx_wgsl_web.wasm). With RUNNER
# (mvvm_hetgpu_runner) it also adds a Life snapshot taken by native MVVM
# and native benchmark results; NATIVE_ADAPTERS lists extra
# WGPU_ADAPTER_NAME values to benchmark (default: llvmpipe). chromium/ shows
# the reactor guests GUEST_DIR has: hgcdemo.wasm (test/hetgpu) and
# chromium_wasix_paint.wasm (Chromium's Skia built for wasm32-wasix, from
# github.com/Multi-V-VM/chromium-wasix32). For each, RUNNER also renders its
# reference frame on the default adapter and on each NATIVE_ADAPTERS one
# (they must agree bit for bit) plus a snapshot between frames 59 and 60.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=${1:?usage: build.sh OUT_DIR GUEST_DIR HETGPU_WEB_DIST [RUNNER]}
guests=${2:?guest dir}
dist=${3:?hetgpu_web dist}
runner=${4:-}
mkdir -p "$out"
cp "$here"/{index.html,style.css,app.js,mvvm-hetgpu.js,life-ref.js} "$out/"
cp "$dist"/{hetgpu.js,ptx_wgsl_web.wasm} "$out/"
cp "$guests"/{life.wasm,ptxbench.wasm} "$out/"
mkdir -p "$out/chromium"
cp "$here"/chromium/{index.html,chromium.js,status.json} "$out/chromium/"
reactors=()
for g in chromium_wasix_paint hgcdemo; do
  [[ -f $guests/$g.wasm ]] && reactors+=("$g") && cp "$guests/$g.wasm" "$out/"
done
# Only offer the guests this build has.
node -e '
  const fs = require("fs");
  const [file, ...have] = process.argv.slice(1);
  const st = JSON.parse(fs.readFileSync(file, "utf8"));
  st.guests = st.guests.filter((g) => have.includes(g.name));
  fs.writeFileSync(file, JSON.stringify(st, null, 2) + "\n");
' "$out/chromium/status.json" "${reactors[@]}"

if [[ -n $runner ]]; then
  mkdir -p "$out/samples" "$out/results"
  # Same arguments as the page's defaults; paused mid-run (~generation 800).
  "$runner" --checkpoint-at 1200 --snapshot "$out/samples/life-native.mvvmhg" \
    "$guests/life.wasm" 256 192 2000 4 11 > "$out/samples/life-native.txt"
  bench() { # bench LABEL ADAPTER ARGS...
    local label=$1 adapter=$2
    shift 2
    WGPU_ADAPTER_NAME=$adapter "$runner" ${aot:+--aot "$guests/ptxbench.aot"} "$guests/ptxbench.wasm" "$@" |
      node -e '
        const lines = require("fs").readFileSync(0, "utf8").split("\n").filter((l) => l.startsWith("{"));
        const rows = lines.map((l) => JSON.parse(l));
        const device = rows.find((r) => r.device && !r.runner).device;
        const run = rows.find((r) => r.runner);
        console.log(JSON.stringify({ label: process.argv[1].replace("%d", device), device, mode: run.mode, rows: rows.filter((r) => r.bench) }));
      ' "$label"
  }
  aot=
  [[ -f $guests/ptxbench.aot ]] && aot=1
  {
    bench "native %d" "" 2097152 1024 16384 20
    for a in ${NATIVE_ADAPTERS-llvmpipe}; do bench "native %d" "$a" 262144 256 2048 3; done
  } | node -e '
    const runs = require("fs").readFileSync(0, "utf8").trim().split("\n").map((l) => JSON.parse(l));
    console.log(JSON.stringify({ note: `mvvm_hetgpu_runner (WAMR ${runs[0].mode.toUpperCase()}, wgpu/Vulkan) running the same ptxbench.wasm, recorded ${new Date().toISOString().slice(0, 10)}`, runs }, null, 1));
  ' > "$out/results/native.json"

  for g in "${reactors[@]}"; do
    reactor() { # reactor ADAPTER RUNNER_ARGS... -> the run's JSON line
      WGPU_ADAPTER_NAME=$1 "$runner" --reactor --frames 120 "${@:2}" "$guests/$g.wasm" 1024 640 2>/dev/null | grep '^{' | tail -1
    }
    {
      reactor "" --frame-png "$out/samples/$g-f119.png"
      for a in ${NATIVE_ADAPTERS-llvmpipe}; do reactor "$a"; done
    } > "$out/samples/$g-runs.txt"
    reactor "" --checkpoint-at 60 --snapshot "$out/samples/$g-native.mvvmhg" > /dev/null
    gzip -9f "$out/samples/$g-native.mvvmhg"
    # The runner writes stored (uncompressed) PNGs.
    python3 -c 'import sys; from PIL import Image; Image.open(sys.argv[1]).save(sys.argv[1], optimize=True)' "$out/samples/$g-f119.png"
    node -e '
      const [file, g] = process.argv.slice(1);
      const runs = require("fs").readFileSync(file, "utf8").trim().split("\n").map((l) => JSON.parse(l));
      const pick = (r) => ({ device: r.device, frame_sha256: r.frame_sha256, fps: r.fps, launches: r.launches });
      const bad = runs.filter((r) => r.status !== "finished" || r.frame_sha256 !== runs[0].frame_sha256);
      if (bad.length) { console.error(`${g} frames differ between adapters:`, runs); process.exit(1); }
      console.log(JSON.stringify({ ...pick(runs[0]), frame: runs[0].frame, also: runs.slice(1).map(pick),
        snapshot: `${g}-native.mvvmhg.gz`, png: `${g}-f119.png`,
        note: `mvvm_hetgpu_runner --reactor (WAMR ${runs[0].mode}), recorded ${new Date().toISOString().slice(0, 10)}` }, null, 1));
    ' "$out/samples/$g-runs.txt" "$g" > "$out/samples/$g-native.json"
    rm "$out/samples/$g-runs.txt"
  done
fi
# GitHub Pages serves JS and wasm with max-age=43200: version every URL with
# a hash of the build so the next reload never mixes old and new files.
build=$(cd "$out" && find . -type f ! -name '*.txt' -print0 | sort -z | xargs -0 cat | sha256sum | cut -c1-12)
sed -i -E "s#(from '\.\.?/[A-Za-z0-9_-]+\.js)'#\1?v=$build'#" "$out/app.js" "$out/chromium/chromium.js"
sed -i -E "s#((src|href)=\"\.\.?/[A-Za-z0-9_-]+\.(js|css))\"#\1?v=$build\"#" "$out/index.html" "$out/chromium/index.html"
echo "build $build"
ls -lR "$out"
