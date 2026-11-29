// Boots unkernel with an mkoverlay.sh overlay appended to the bundled
// initramfs and mvvm_wasix as PID 1, on Node (npm i unkernel).
//
//   node boot.mjs overlay.cpio.gz [--memory=MiB] [--cpus=N] [--net]
//        [--env K=V]... [--cmdline=EXTRA] [--expect=TEXT --exec=CMD]...
//        [--timeout=SEC]
//
// --cpus above 1 runs the kernel in a worker thread (unkernel's SMP mode).
//
// Without --expect the console is attached to this terminal. With it, the
// script waits for TEXT on the console, runs each --exec through the
// guest's kwbox (vm.exec), prints the results and powers off.
import { readFileSync } from "node:fs";
import {
  bundledBoot,
  bundledKernelUrl,
  createKernel,
  wispBackend,
} from "unkernel";

const opts = { memory: 2048, cpus: 1, env: [], exec: [], timeout: 0, net: false };
let overlayPath;
for (const a of process.argv.slice(2)) {
  const [k, ...rest] = a.split("=");
  const v = rest.join("=");
  if (k === "--memory") opts.memory = Number(v);
  else if (k === "--cpus") opts.cpus = Number(v);
  else if (k === "--net") opts.net = true;
  else if (k === "--env") opts.env.push(v);
  else if (k === "--cmdline") opts.cmdline = v;
  else if (k === "--expect") opts.expect = v;
  else if (k === "--exec") opts.exec.push(v);
  else if (k === "--timeout") opts.timeout = Number(v);
  else if (!a.startsWith("--")) overlayPath = a;
  else throw new Error(`unknown option ${a}`);
}
if (!overlayPath) {
  console.error("usage: node boot.mjs overlay.cpio[.gz] [options]");
  process.exit(2);
}

const kernelBytes = readFileSync(bundledKernelUrl);
const kernel = await WebAssembly.compile(kernelBytes);
const base = bundledBoot(kernel).initrd;
if (!base) throw new Error("the kernel has no bundled initramfs");
const overlay = readFileSync(overlayPath);
// cpio archives may be concatenated; each must start 4-byte aligned
const pad = (4 - (base.length % 4)) % 4;
const initrd = new Uint8Array(base.length + pad + overlay.length);
initrd.set(base, 0);
initrd.set(overlay, base.length + pad);

const cmdline = ["console=hvc0", "rdinit=/sbin/mvvm", ...opts.env, opts.cmdline]
  .filter(Boolean)
  .join(" ");

let consoleText = "";
let resolveExpect;
const expected = new Promise((r) => (resolveExpect = r));
const t0 = Date.now();
const vm = await createKernel({
  // the SDK derives the SMP kernel from the bundle's bytes, not a Module
  kernel: opts.cpus > 1 ? kernelBytes : kernel,
  initrd,
  cmdline,
  memoryMiB: opts.memory,
  ...(opts.cpus > 1 ? { worker: true, cpus: opts.cpus } : {}),
  net: opts.net ? wispBackend("wss://wisp.mercurywork.shop/") : undefined,
  consoleSize: { cols: process.stdout.columns || 120, rows: process.stdout.rows || 40 },
  log: (m) => process.stderr.write(`${m}\n`),
  onOutput: (b) => {
    process.stdout.write(b);
    if (opts.expect) {
      consoleText += Buffer.from(b).toString("utf8");
      if (consoleText.includes(opts.expect)) resolveExpect();
    }
  },
});

if (opts.timeout)
  setTimeout(() => {
    console.error(`\n[boot.mjs] timeout after ${opts.timeout}s`);
    process.exit(124);
  }, opts.timeout * 1000).unref();

if (opts.expect) {
  await expected;
  console.error(`\n[boot.mjs] saw ${JSON.stringify(opts.expect)} after ${Date.now() - t0} ms`);
  for (const c of opts.exec) {
    const r = await vm.exec("sh", ["-c", c]);
    console.error(`[boot.mjs] $ ${c}\n${r.stdout}${r.stderr}[boot.mjs] exit=${r.exitCode}`);
  }
  process.exit(0);
}

if (process.stdin.isTTY) process.stdin.setRawMode(true);
process.stdin.on("data", (d) => vm.write(d));
process.stdout.on("resize", () => vm.resize(process.stdout.columns, process.stdout.rows));
const r = await vm.exited;
if (process.stdin.isTTY) process.stdin.setRawMode(false);
console.error(`\n[boot.mjs] kernel exited: ${JSON.stringify(r)}`);
process.exit(0);
