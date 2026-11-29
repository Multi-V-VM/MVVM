# mvvm_wasix

`mvvm_wasix` runs WASIX32 command modules (`wasix_32v1`,
`wasi_snapshot_preview1` and `wasi.thread-spawn`, shared memory imported from
`env`) on MVVM's WAMR, either interpreted or as AOT files from `wamrc`. It is
what runs the WASIX build of Node.js (and Claude Code on top of it) without
Wasmer.

The same binary is also an init: started as PID 1 it sets up a minimal
Linux system and runs the configured module on the console. That is how it is
used on [unkernel](https://github.com/pithings/unkernel) guests, i.e. Linux
compiled to WebAssembly and booted in a browser.

## Building

Host build (interpreter + AOT loader for the host architecture):

```sh
cmake -S wasix -B build-wasix -DCMAKE_BUILD_TYPE=Release
cmake --build build-wasix --target mvvm_wasix
# or, from the top level: -DMVVM_ENABLE_WASIX_RUNNER=ON
```

Static aarch64 build for an unkernel initramfs:

```sh
cmake -S wasix -B build-a64 -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_TOOLCHAIN_FILE=wasix/toolchain-aarch64-linux-gnu.cmake \
    -DMVVM_WASIX_STATIC=ON
cmake --build build-a64 --target mvvm_wasix
```

The runner is built with software bounds checks
(`WAMR_DISABLE_HW_BOUND_CHECK`), so AOT files must be compiled with
`--bounds-checks=1`.

## AOT compiling

Use a `wamrc` built by `wasix/build-wamrc.sh`:

```sh
wasix/build-wamrc.sh build-wamrc \
    -DWAMR_BUILD_WITH_CUSTOM_LLVM=1 -DLLVM_DIR=/usr/lib/llvm-21/lib/cmake/llvm
build-wamrc/wamrc --target=aarch64 --cpu=generic --enable-multi-thread \
    --bounds-checks=1 -o node.aot node.wasm
```

A stock `wamrc` includes WAMR's own libc-wasi and lowers every
`wasi_snapshot_preview1` call whose WAMR signature has pointer parameters
into a call that passes host pointers. The shim expects wasm offsets, so such
AOT files load and run but their WASI calls fail (no output, for instance).
The interpreter is not affected.

## Running

```
mvvm_wasix [options] module.{wasm,aot} [args...]
  --env=KEY=VALUE      add or override a guest environment variable
  --no-inherit-env     do not pass the host environment to the guest
  --cwd=DIR            change to DIR before starting the guest
  --argv0=NAME         guest argv[0] (default: the module path)
  --stack-size=SIZE    wasm stack per guest thread (default 1M)
  --native-stack=SIZE  native stack of the guest main thread (default 256M)
  --max-memory=SIZE    cap the guest linear memory (default: module maximum)
  --max-threads=N      maximum guest threads (default 128)
  -v, --verbose        WAMR warnings and load information
```

```sh
mvvm_wasix --argv0=node node.aot -e 'console.log(process.platform)'
```

The guest sees the host file system: guest fds are host fds and fd 3 is a
preopen of `/`. Sockets, DNS (`/etc/hosts`, then the `/etc/resolv.conf`
servers over UDP and TCP), TTY modes and window size, signals, futexes and
threads map onto the host. Not supported: `proc_exec3` (the guest cannot
start other programs, so e.g. Node's `child_process` fails) and renumbering
onto fd 3.

## As PID 1

When `getpid() == 1` and `MVVM_NOT_INIT` is unset, `mvvm_wasix`:

1. mounts `/dev`, `/proc`, `/sys`, `/run` and `/tmp`, and runs unkernel's
   `/usr/lib/kw/rc` and `/usr/lib/kw/net background` if present;
2. builds the environment from, in increasing precedence: built-in defaults
   (`PATH`, `HOME=/workspace`, `TERM=xterm-256color`), `/etc/mvvm/env`,
   `/etc/mvvm/session.env` and the `KEY=VALUE` words of the kernel command
   line (the kernel's own `HOME=/` and `TERM=linux` are ignored);
3. keeps `kwbox tty serve` running when `/usr/bin/kwbox` exists, so the host
   can still use `vm.exec` and file transfer;
4. waits up to `MVVM_NET_WAIT` seconds (default 20, 0 to skip) for the
   network;
5. runs itself in runner mode with the kernel command line words after `--`,
   or else one argument per line of `/etc/mvvm/cmdline`, in a new session
   on `MVVM_TTY` (default `hvc0`, else `console`) with `HOME` as the working
   directory;
6. when that program exits, follows `MVVM_ON_EXIT`: `shell` (default, a
   `/bin/sh` on the console), `restart`, `poweroff` or `reboot`.

`session.env` exists for per-boot values such as credentials: a host appends
a small cpio holding it to the initramfs rather than putting secrets on the
kernel command line.

## unkernel

`unkernel/mkoverlay.sh` builds an initramfs overlay that installs the runner
as `/sbin/mvvm`:

```sh
printf 'MVVM_ON_EXIT=poweroff\n' > env
wasix/unkernel/mkoverlay.sh -o overlay.cpio.gz -r build-a64/mvvm_wasix \
    -f node.aot:/opt/mvvm/node.aot -e env -- \
    --argv0=node /opt/mvvm/node.aot -e 'console.log(1 + 1)'
```

Append it, 4-byte aligned, to unkernel's bundled initramfs and boot with
`console=hvc0 rdinit=/sbin/mvvm`. `unkernel/boot.mjs` does that with the
`unkernel` npm package under Node.js (run it from a directory where
`npm i unkernel` has been done):

```sh
node boot.mjs overlay.cpio.gz --memory=3072 --net
```

Guest memory has to hold the unpacked initramfs (the AOT file stays mapped
from it) plus the loaded code and the guest heap; Node.js needs about 3 GiB.
Shared linear memory reserves its maximum (4 GiB for Node.js) as
`PROT_NONE` and commits only what the module uses, so the reservation does
not count against the guest's overcommit limit.

`--cpus=N` boots unkernel's SMP kernel in a worker thread. Node.js startup is
bound by its main thread, so it gains nothing from more CPUs.

## Performance and limits

Measured with Node.js v25.0.0-pre (WASIX32, 86,907 functions) and Claude Code
2.0.0 on a 2026-11 x86-64 host, unkernel 0.2.0 under Node.js 24:

| | x86-64, native AOT | unkernel guest, aarch64 AOT |
|---|---|---|
| `node --version` | 1.3 s | 1.1 s (boot included) |
| `node -e 'console.log(1)'` | 2.6 s | 90 s |
| `claude --version` | 11.5 s | 372 s |

Loading the 191 MB aarch64 AOT file takes about a second even in the guest;
the time goes to JavaScript running in jitless V8 on kwemu, unkernel's
aarch64 emulator. This Node.js build has no startup snapshot and no
built-in code cache (`process.config.variables.node_use_node_snapshot` is
false), so every start compiles Node's own JavaScript, and V8 code caches do
not survive a process (`NODE_COMPILE_CACHE` crashes the second run, in any
runtime mode), so they cannot be shipped either.

- `child_process` does not work: the module imports `proc_exec3` only, and
  the shim answers it with `ENOSYS`.
- Guest DNS goes through `/etc/resolv.conf` (unkernel's `kw/net` writes it);
  HTTPS from the guest works through unkernel's Wisp network.
- Compiling the Node.js module with `wamrc` takes about 40 minutes and up to
  36 GB of memory per target.
