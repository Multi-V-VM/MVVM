// Browser <-> native migration test for the MVVM hetGPU web host.
//   node web/test/run.mjs SITE_DIR RUNNER GUEST_DIR [BENCH_JSON_OUT]
// SITE_DIR is the output of web/build.sh. Needs a WebGPU-capable Chromium
// (CHROMIUM=path; chrome-headless-shell works) and playwright-core
// (PLAYWRIGHT_CORE=path/to/playwright-core if it is not resolvable).
// ONLY=chromium runs just the /chromium/ checks (its reactor guests).
import { execFileSync } from 'node:child_process';
import { createServer } from 'node:http';
import { existsSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { gunzipSync } from 'node:zlib';
import { tmpdir } from 'node:os';
import { extname, join, resolve } from 'node:path';
import { lifeReference } from '../life-ref.js';
import { decodeSnapshot } from '../mvvm-hetgpu.js';

const [site, runner, guests, benchOut] = process.argv.slice(2).map((p) => p && resolve(p));
if (!guests) throw new Error('usage: run.mjs SITE_DIR RUNNER GUEST_DIR [BENCH_JSON_OUT]');
const { chromium } = await import(process.env.PLAYWRIGHT_CORE ?? 'playwright-core');
const tmp = mkdtempSync(join(tmpdir(), 'mvvm-hetgpu-'));
const types = { '.html': 'text/html', '.js': 'text/javascript', '.css': 'text/css', '.png': 'image/png', '.wasm': 'application/wasm', '.json': 'application/json' };
const server = createServer((req, res) => {
  try {
    const path = join(site, decodeURIComponent(new URL(req.url, 'http://x').pathname).replace(/\/$/, '/index.html'));
    if (!path.startsWith(site)) throw new Error('outside');
    const body = readFileSync(path);
    res.writeHead(200, { 'content-type': types[extname(path)] ?? 'application/octet-stream' });
    res.end(body);
  } catch {
    res.writeHead(404).end();
  }
});
await new Promise((ok) => server.listen(0, '127.0.0.1', ok));
const browser = await chromium.launch({
  executablePath: process.env.CHROMIUM,
  args: ['--enable-unsafe-webgpu', '--enable-features=Vulkan', '--use-angle=vulkan', '--ignore-gpu-blocklist'],
});

let failed = 0;
const check = (ok, what) => {
  console.log(`${ok ? 'PASS' : 'FAIL'} ${what}`);
  if (!ok) failed++;
};
const args = [256, 192, 300, 25, 11];
const ref = lifeReference(args[0], args[1], args[2], args[4]);
const hex = (v) => `0x${(v >>> 0).toString(16).padStart(8, '0')}`;
const nativeRun = (...a) => execFileSync(runner, a, { encoding: 'utf8' });
const nativeResult = (out) => JSON.parse(out.trim().split('\n').at(-1));

try {
  if (process.env.ONLY !== 'chromium') {
    const page = await browser.newPage();
    page.on('pageerror', (e) => console.log('pageerror:', e.message));
    await page.goto(`http://127.0.0.1:${server.address().port}/`);
    await page.waitForFunction(() => window.mvvmHetgpu && !document.getElementById('device').textContent.includes('probing'));
    console.log((await page.textContent('#device')).trim());

    // 1. The page's own Run button.
    for (const [id, v] of [['w', 256], ['h', 192], ['gens', 300], ['every', 25], ['seed', 11]]) await page.fill(`#${id}`, String(v));
    await page.click('#run');
    await page.waitForFunction(() => document.getElementById('verdict').textContent, null, { timeout: 120000 });
    check((await page.getAttribute('#verdict', 'class')) === 'ok', `UI run: ${await page.textContent('#verdict')}`);

    // Adapters reporting 4 GiB limits (0xFFFFFFFF, as on Metal) once made the
    // heap cap wrap to -256 through a 32-bit `&`.
    const bigLimits = await page.evaluate(async () => {
      const { HetGpu } = await import('./hetgpu.js');
      const adapter = await navigator.gpu.requestAdapter();
      const device = await adapter.requestDevice();
      const over = { maxStorageBufferBindingSize: 4294967295, maxBufferSize: 4294967296 };
      const limits = new Proxy(device.limits, { get: (l, k) => (k in over ? over[k] : l[k]) });
      const fake = new Proxy(device, { get: (d, k) => (k === 'limits' ? limits : typeof d[k] === 'function' ? d[k].bind(d) : d[k]) });
      try {
        const gpu = new HetGpu(adapter, fake, await window.mvvmHetgpu.translator(), 64 << 20);
        const heap = gpu.heapBytes;
        gpu.destroy();
        return heap;
      } catch (e) {
        return e.message;
      }
    });
    check(bigLimits === 64 << 20, `64 MiB heap on an adapter reporting 4 GiB binding limits: ${bigLimits}`);

    const inPage = (fn, arg) => page.evaluate(fn, arg);
    const browserCheckpoint = (n) =>
      inPage(
        async ({ n, args }) => {
          const r = await window.mvvmHetgpu.lifeSession((host) => {
            host.checkpointAt = n;
            return host.run('run', args);
          });
          let s = '';
          for (let i = 0; i < r.snapshot.length; i += 0x8000) s += String.fromCharCode(...r.snapshot.subarray(i, i + 0x8000));
          return { status: r.status, pending: r.pendingImport, b64: btoa(s) };
        },
        { n, args },
      );
    const browserRestore = (bytes) =>
      inPage(async (b64) => {
        const bytes = Uint8Array.from(atob(b64), (c) => c.charCodeAt(0));
        try {
          const r = await window.mvvmHetgpu.lifeSession((host) => host.restore(bytes));
          return { status: r.status, result: r.result };
        } catch (e) {
          return { error: e.message };
        }
      }, Buffer.from(bytes).toString('base64'));

    // 2. Checkpoints at different kinds of suspension points, both directions.
    for (const n of [4, 7, 32, 33, 150, 296]) {
      const b = await browserCheckpoint(n);
      const browserSnap = Buffer.from(b.b64, 'base64');
      const file = join(tmp, `browser-${n}.mvvmhg`);
      writeFileSync(file, browserSnap);
      const resumed = nativeResult(nativeRun('--restore', file, join(guests, 'life.wasm')));
      check(b.status === 'checkpointed' && resumed.result >>> 0 === ref.hash,
        `browser checkpoint at call ${n} (before ${b.pending}) -> native restore on ${resumed.device}: ${hex(resumed.result)}`);

      const nfile = join(tmp, `native-${n}.mvvmhg`);
      const stopped = nativeResult(nativeRun('--checkpoint-at', String(n), '--snapshot', nfile, join(guests, 'life.wasm'), ...args.map(String)));
      const nativeSnap = readFileSync(nfile);
      const r = await browserRestore(nativeSnap);
      check(stopped.pending_import === b.pending && r.result >>> 0 === ref.hash,
        `native checkpoint at call ${n} (before ${stopped.pending_import}) -> browser restore: ${r.error ?? hex(r.result)}`);

      const [bs, ns] = [await decodeSnapshot(browserSnap), await decodeSnapshot(nativeSnap)];
      const sameDevice = bs.allocations.length === ns.allocations.length &&
        bs.allocations.every((a, i) => a.dptr === ns.allocations[i].dptr && Buffer.compare(Buffer.from(a.bytes), Buffer.from(ns.allocations[i].bytes)) === 0);
      check(sameDevice && bs.nextHandle === ns.nextHandle && bs.calls === ns.calls,
        `call ${n}: browser and native snapshots hold identical device memory (${bs.allocations.length} allocations) and handles`);
    }

    // 3. Browser -> browser, in-page continue, chained browser -> native -> browser.
    const b = Buffer.from((await browserCheckpoint(150)).b64, 'base64');
    check(((await browserRestore(b)).result >>> 0) === ref.hash, 'browser checkpoint -> browser restore');
    const cont = await inPage(async (args) => {
      let snaps = 0;
      const r = await window.mvvmHetgpu.lifeSession((host) => {
        host.checkpointAt = 100;
        return host.run('run', args, { onCheckpoint: () => (snaps++, 'continue') });
      });
      return { result: r.result, snaps };
    }, args);
    check(cont.snaps === 1 && cont.result >>> 0 === ref.hash, 'checkpoint + continue in the same page');
    const f1 = join(tmp, 'chain1.mvvmhg');
    const f2 = join(tmp, 'chain2.mvvmhg');
    writeFileSync(f1, b);
    nativeRun('--restore', f1, '--checkpoint-at', '250', '--snapshot', f2, join(guests, 'life.wasm'));
    check(((await browserRestore(readFileSync(f2))).result >>> 0) === ref.hash, 'browser -> native -> browser (chained migration)');

    // 4. Rejections.
    const bad = Buffer.from(b);
    bad[4096] ^= 1;
    const e1 = await browserRestore(bad);
    check(/checksum mismatch/.test(e1.error ?? ''), `corrupt snapshot rejected: ${e1.error}`);
    const nb = join(tmp, 'bench.mvvmhg');
    nativeRun('--checkpoint-at', '5', '--snapshot', nb, join(guests, 'ptxbench.wasm'), '65536', '64', '256', '1');
    const e2 = await browserRestore(readFileSync(nb));
    check(/different guest/.test(e2.error ?? ''), `snapshot of another guest rejected: ${e2.error}`);

    // 5. The page's "Restore native snapshot" button (paused at mvvm.frame, rAF frames).
    await page.evaluate(() => (document.getElementById('verdict').textContent = ''));
    await page.click('#sample');
    await page.waitForFunction(() => document.getElementById('verdict').textContent, null, { timeout: 120000 });
    check((await page.getAttribute('#verdict', 'class')) === 'ok', `UI restore of samples/life-native.mvvmhg: ${await page.textContent('#verdict')}`);
    // mvvm.now_ns is epoch-based on both hosts, so a timestamp taken natively
    // before the checkpoint is still comparable after the browser resumes.
    const since = Number((await page.textContent('#life-log')).match(/ms_since_seed=([0-9.]+)/g).at(-1).split('=')[1]);
    check(since >= 0 && since < 365 * 24 * 3600e3, `guest clock continuous across native -> browser (ms_since_seed=${since})`);

    // 6. ptxbench in the browser.
    const bench = await inPage(() => window.mvvmHetgpu.runBench([2097152, 1024, 16384, 20]));
    for (const r of bench.rows) console.log(`  ${JSON.stringify(r)}`);
    check(bench.failures === 0 && bench.rows.length === 6, `ptxbench on ${bench.device}: ${bench.failures} failures`);
    if (benchOut) writeFileSync(benchOut, JSON.stringify({ host: 'browser', ua: await page.evaluate(() => navigator.userAgent), ...bench }, null, 1));
  }

  // 7. /chromium/: each reactor guest's layers composited by hgc's PTX kernels
  // and presented into a WebGPU canvas; frames must match native MVVM bit for
  // bit. chromium_wasix_paint is Chromium's Skia built for wasm32-wasix.
  const statusFile = join(site, 'chromium/status.json');
  const reactors = existsSync(statusFile)
    ? JSON.parse(readFileSync(statusFile, 'utf8')).guests.map((g) => g.name).filter((n) => existsSync(join(guests, `${n}.wasm`)))
    : [];
  if (!reactors.length) console.log('SKIP /chromium/ (no reactor guests)');
  let cp;
  for (const [i, name] of reactors.entries()) {
    const wasm = join(guests, `${name}.wasm`);
    if (!cp) {
      cp = await browser.newPage();
      cp.on('pageerror', (e) => console.log('pageerror:', e.message));
      cp.on('console', (m) => m.type() === 'error' && console.log('console:', m.text()));
      await cp.goto(`http://127.0.0.1:${server.address().port}/chromium/`);
      check(await cp.evaluate(() => window.mvvmChromium.ready), `/chromium/ boots ${await cp.evaluate(() => window.mvvmChromium.s.guest.name)}: ${(await cp.textContent('#device')).trim()}`);
    } else {
      await cp.evaluate((n) => window.mvvmChromium.select(n).then(() => window.mvvmChromium.play()), name);
    }
    check(await cp.evaluate(() => window.mvvmChromium.s.guest.name) === name, `[${name}] selected`);
    const t0 = await cp.evaluate(() => [window.mvvmChromium.s.cur.host.calls, performance.now()]);
    await cp.waitForFunction((n) => window.mvvmChromium.s.cur.host.calls >= n, t0[0] + 30, { timeout: 60000 });
    const playing = await cp.evaluate((t) => ({ frame: window.mvvmChromium.s.cur.host.calls - 1, rate: (window.mvvmChromium.s.cur.host.calls - t[0]) / ((performance.now() - t[1]) / 1000), log: document.getElementById('log').textContent }), t0);
    check(!/error|fail/i.test(playing.log), `[${name}] plays in requestAnimationFrame: frame ${playing.frame}, ${playing.rate.toFixed(1)} fps`);

    const ref = nativeResult(nativeRun('--reactor', '--frames', '120', wasm, '1024', '640'));
    const v = await cp.evaluate(() => window.mvvmChromium.verify());
    check(v.fromScratch === ref.frame_sha256, `[${name}] frame 119 rendered in the browser == native on ${ref.device}: ${v.fromScratch?.slice(0, 16)}`);
    check(v.resumed === ref.frame_sha256, `[${name}] native snapshot (frames 0-59) resumed in the browser -> frame 119 bit-identical`);
    check((await cp.textContent('#verdict')).includes('bit-identical to native MVVM'), `[${name}] page shows the verdict`);

    // What the canvas shows is the frame the guest presented.
    const shown = await cp.evaluate(async () => {
      const m = window.mvvmChromium;
      m.render();
      const screen = document.getElementById('screen');
      const c2d = new OffscreenCanvas(screen.width, screen.height).getContext('2d');
      c2d.drawImage(screen, 0, 0);
      const px = c2d.getImageData(0, 0, screen.width, screen.height).data;
      const hash = m.hexBytes(new Uint8Array(await crypto.subtle.digest('SHA-256', px)));
      return { hash, frameHash: await m.s.cur.host.frameHash() };
    });
    check(shown.hash === shown.frameHash, `[${name}] canvas pixels == presented frame (${shown.hash.slice(0, 16)})`);

    // Browser -> native: checkpoint between frames 89 and 90, finish natively.
    const b64gz = await cp.evaluate(async () => {
      const m = window.mvvmChromium;
      await m.resume(m.s.nativeSnap);
      while (m.s.cur.host.calls < 90) m.render();
      await m.checkpoint();
      const gz = new Uint8Array(await new Response(new Blob([m.s.snapshot]).stream().pipeThrough(new CompressionStream('gzip'))).arrayBuffer());
      let s = '';
      for (let i = 0; i < gz.length; i += 0x8000) s += String.fromCharCode(...gz.subarray(i, i + 0x8000));
      return btoa(s);
    });
    const bfile = join(tmp, `${name}-browser.mvvmhg`);
    writeFileSync(bfile, gunzipSync(Buffer.from(b64gz, 'base64')));
    const fin = nativeResult(nativeRun('--reactor', '--frames', '120', '--restore', bfile, wasm));
    check(fin.frame === 119 && fin.frame_sha256 === ref.frame_sha256, `[${name}] browser checkpoint at frame 90 -> native restore on ${fin.device}: frame 119 bit-identical`);

    // Browser -> browser on another adapter (SwiftShader, if Chrome has one).
    const fb = await cp.evaluate(async () => {
      const m = window.mvvmChromium;
      if (!(await navigator.gpu.requestAdapter({ forceFallbackAdapter: true }))) return null;
      await m.resume(m.s.snapshot, true);
      while (m.s.cur.host.calls < 120) m.render();
      return { device: m.s.cur.gpu.deviceName, hash: await m.s.cur.host.frameHash() };
    });
    if (fb) check(fb.hash === ref.frame_sha256, `[${name}] migrated to ${fb.device}: frame 119 bit-identical`);
    else console.log('SKIP no fallback WebGPU adapter');

    if (i > 0) continue;
    // The buttons.
    const resumes = () => cp.evaluate(() => (document.getElementById('log').textContent.match(/resumed at frame/g) ?? []).length);
    const waitResumes = (n) => cp.waitForFunction((n) => (document.getElementById('log').textContent.match(/resumed at frame/g) ?? []).length >= n, n);
    const before = await resumes();
    await cp.click('#native');
    await waitResumes(before + 1);
    await cp.click('#checkpoint');
    await cp.waitForFunction(() => /checkpoint in \d+ ms/.test(document.getElementById('log').textContent));
    await cp.click('#resume');
    await waitResumes(before + 2);
    check(!(await cp.isDisabled('#download')) && /restored from mvvm-hetgpu\.js/.test(await cp.textContent('#origin')),
      `[${name}] UI: Restore native snapshot, Checkpoint, Resume (${await cp.textContent('#origin')})`);
  }
} finally {
  await browser.close();
  server.close();
  rmSync(tmp, { recursive: true, force: true });
}
console.log(failed ? `${failed} check(s) failed` : 'all checks passed');
process.exit(failed ? 1 : 0);
