# hetGPU backend: wasm32 guests calling PTX

`mvvm_hetgpu_runner` runs a wasm32 guest that launches CUDA PTX kernels
through a small CUDA-driver-like import module, `hetgpu`. The kernels run on
[hetGPU](https://github.com/vickiegpt/hetGPU)'s `hetgpu_wgpu` runtime, which
translates PTX to WGSL (`ptx_wgsl`) and executes it with wgpu on Vulkan,
Metal, DX12 or GL. The same `.wasm` also runs in a browser: `web/mvvm-hetgpu.js`
implements the same imports with `hetgpu_web/hetgpu.js` on WebGPU.

Both hosts write the same snapshot format, so a guest can be checkpointed on
one host and resumed on the other, or on a different GPU. Live demo:
<https://asplos.dev/MVVM/> (Life and PTX benchmarks) and
<https://asplos.dev/MVVM/chromium/> (Chromium's Skia composited by hgc).

## Build

```sh
cmake -S . -B build-hetgpu -G Ninja -DCMAKE_CXX_COMPILER=g++-16 \
  -DMVVM_BUILD_HETGPU=ON -DMVVM_HETGPU_DIR=/path/to/hetGPU
cmake --build build-hetgpu --target mvvm_hetgpu_runner
```

| Option | Meaning |
|---|---|
| `MVVM_BUILD_HETGPU` | Build `mvvm_hetgpu_runner` (default `OFF`) |
| `MVVM_HETGPU_DIR` | hetGPU checkout with `hetgpu_wgpu` (its `webgpu-backend` branch until merged); `hetgpu_wgpu/include/hetgpu.h` is used |
| `MVVM_HETGPU_LIBRARY` | Prebuilt `libhetgpu_wgpu.a`; without it CMake runs `cargo build --release -p hetgpu_wgpu` |

The runner is defined in `dwarf/CMakeLists.txt`, so it also needs
`MVVM_ENABLE_DWARF_RUNTIME=ON` (the default). It links WAMR,
`libhetgpu_wgpu.a` and OpenSSL (SHA-256 for snapshots).
Pick the adapter with `WGPU_BACKEND=vulkan|metal|dx12|gl` and
`WGPU_ADAPTER_NAME=<substring>` (for example `llvmpipe` for lavapipe).

## Guest interface

Guests include [test/hetgpu/hetgpu_guest.h](../test/hetgpu/hetgpu_guest.h).
Every import returns 0 or a CUresult-compatible error code.

| Import | Meaning |
|---|---|
| `hetgpu.module_load(out*, ptx*, len)` | Load PTX text; returns a module handle |
| `hetgpu.module_get_function(out*, module, name*, len)` | Look up a kernel |
| `hetgpu.mem_alloc(out*, bytes)` / `mem_free(dptr)` | Device memory; pointers are 64-bit and host-independent |
| `hetgpu.memcpy_htod` / `memcpy_dtoh` / `memset_d8` | Copies between linear memory and the device |
| `hetgpu.launch_kernel(f, gx, gy, gz, bx, by, bz, shared, params**)` | As `cuLaunchKernel` |
| `hetgpu.synchronize()` | Wait for the device |
| `mvvm.log(msg*, len)`, `mvvm.now_ns()`, `mvvm.device_name(buf*, cap)` | Host services |
| `mvvm.frame(cells*, w, h, generation)` | Show a grid of cells (Life); non-zero asks the guest to stop |
| `mvvm.present(fb, w, h, stride_px, frame)` | Show RGBA8 pixels that are already in device memory |

There are two kinds of guests:

- **Asyncify guests** (`life`, `ptxbench`) export `run(args...)`. They are
  built with `wasm-opt --asyncify` so the host can stop them before any
  `hetgpu.*` call or `mvvm.frame`. Their linear memory is fixed
  (`test/hetgpu/guests.txt`).
- **Reactor guests** (`hgcdemo`, `chromium_wasix_paint`) are WASI reactors
  that export `init(args...)` and `render_frame(i32 frame, f64 ms)`. The host
  calls `_initialize` (if exported), `init`, then `render_frame` once per
  frame, and snapshots between frames. They may grow their memory; the runner
  grows the instance to the snapshot's size on restore.

## Snapshots

The MVVMHG format is described in
[include/mvvm/hetgpu_snapshot.hpp](../include/mvvm/hetgpu_snapshot.hpp). It
holds the guest's SHA-256, entry and arguments, the pending import (Asyncify)
or number of frames rendered (reactor), exported mutable globals, the
non-zero runs of linear memory, the PTX modules, kernel handles and every
device allocation, followed by a SHA-256 of the whole snapshot. The browser
host also accepts gzip-compressed snapshots.

## Runner

```
mvvm_hetgpu_runner [options] guest.wasm [i32 args...]
  --aot FILE           execute this AOT build of guest.wasm
  --entry NAME         export to call (default run)
  --checkpoint-at N    stop before the N-th hetgpu.*/mvvm.frame call
  --snapshot FILE      where --checkpoint-at writes the snapshot
  --continue           keep running after writing the snapshot
  --restore FILE       resume a snapshot (entry and args come from it)
  --heap BYTES         device heap size (default 64 MiB)
  --reactor            WASI reactor guest: init(args...), then render_frame per frame;
                       --checkpoint-at N snapshots after N frames
  --frames N           frames to render in total (--reactor; default 1)
  --frame-png FILE     save the last presented frame (--reactor)
  --quiet              no hetgpu error details on stderr
```

The last line of standard output is a JSON summary (device, mode, status,
timings, and for reactors `fps`, `frame` and `frame_sha256`, the SHA-256 of
the last presented frame's `w*h*4` RGBA bytes).

```sh
# Checkpoint a reactor guest after 60 frames, then resume it on lavapipe.
mvvm_hetgpu_runner --reactor --frames 120 --checkpoint-at 60 --snapshot s.mvvmhg hgcdemo.wasm 1024 640
WGPU_ADAPTER_NAME=llvmpipe mvvm_hetgpu_runner --reactor --frames 120 --restore s.mvvmhg hgcdemo.wasm
```

## hgc: GPU layer compositing

[test/hetgpu/hgc](../test/hetgpu/hgc) is a small compositor for reactor
guests. A guest rasterizes layers on the CPU, uploads them with
`hgc_layer_upload[_rect]`, draws them with an affine transform, opacity and
clip (`hgc_draw`, source-over with bilinear filtering) and shows the result
with `hgc_present`, which calls `mvvm.present`. The two kernels,
`hgc_fill` and `hgc_blend` (`compositor.cu`), use integer blending, so the
composited frame is bit-identical on every adapter. The PTX is checked in;
`test/hetgpu/ptx.sh` regenerates it with nvcc.

`hgcdemo.c` paints a browser-like page with hgc. The Chromium port in
[Multi-V-VM/chromium-wasix32](https://github.com/Multi-V-VM/chromium-wasix32)
builds `chromium_wasix_paint.wasm`, which rasterizes with Chromium's Skia
(CPU backend, built for `wasm32-wasix`) and composites with hgc.

## Tests

```sh
# Guests (clang with the wasm32 target, binaryen; WASI_SDK for hgcdemo)
test/hetgpu/build.sh OUT
# Native checkpoint/restore, optionally restoring on a second adapter
test/hetgpu/migrate_test.sh build-hetgpu/dwarf/mvvm_hetgpu_runner OUT llvmpipe
# Web demo, then browser <-> native migration in headless Chromium
web/build.sh SITE OUT /path/to/hetGPU/hetgpu_web/dist build-hetgpu/dwarf/mvvm_hetgpu_runner
CHROMIUM=/path/to/chrome-headless-shell node web/test/run.mjs SITE build-hetgpu/dwarf/mvvm_hetgpu_runner OUT
```

`web/test/run.mjs` serves the site, runs every guest in the browser on
WebGPU, and checks that native and browser runs agree: Life boards against a
CPU reference, benchmark results, and for each reactor guest frame 119 and
snapshots moved in both directions and onto WebGPU's fallback adapter
(SwiftShader). `ONLY=chromium` runs only the reactor guests.

## Limits

- One device per guest; the device heap defaults to 64 MiB.
- `ptx_wgsl` keeps the low 32 bits of 64-bit integer registers: address
  arithmetic below 4 GiB is exact, but 64-bit division, right shifts and
  comparisons only see the low word.
- Kernel state is not captured mid-launch; snapshots are taken between
  imports (Asyncify) or between frames (reactor).
- AOT builds of `chromium_wasix_paint.wasm` with `wamrc --opt-level` 1 or
  higher fail to load (`resolve symbol __udivti3 failed`); `--opt-level=0`
  and the interpreter work.
