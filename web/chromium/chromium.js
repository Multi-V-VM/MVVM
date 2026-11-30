import { HetGpu, PtxTranslator } from '../hetgpu.js';
import { MvvmHetGpuHost, decodeSnapshot, hexBytes } from '../mvvm-hetgpu.js';

const $ = (id) => document.getElementById(id);
// Loaded as chromium.js?v=<build>; every asset gets the same version (see ../app.js).
const V = new URL(import.meta.url).search;

async function fetchBytes(url) {
  const r = await fetch(url);
  if (!r.ok) throw new Error(`${url}: HTTP ${r.status}`);
  return new Uint8Array(await r.arrayBuffer());
}
const fetchJson = async (url) => JSON.parse(new TextDecoder().decode(await fetchBytes(url)));

const logEl = $('log');
function log(line, cls) {
  const div = document.createElement('div');
  div.textContent = line;
  if (cls) div.className = cls;
  logEl.append(div);
  logEl.scrollTop = logEl.scrollHeight;
}

let translatorP;
const translator = () => (translatorP ??= PtxTranslator.load(`../ptx_wgsl_web.wasm${V}`));
const wasmCache = {};
const guestBytes = (g) => (wasmCache[g.file] ??= fetchBytes(`${g.file}${V}`));
const nativeCache = {};
const native = (g) => (nativeCache[g.name] ??= fetchJson(`../samples/${g.name}-native.json${V}`).catch(() => null));

const canvas = $('screen');
const s = { status: null, guest: null, cur: null, playing: false, busy: false, snapshot: null, fps: 0, last: 0 };

/** A fresh device + MVVM reactor host for the selected guest, presenting into the canvas. */
async function instance({ fallback = false } = {}) {
  let adapter = null;
  if (fallback) {
    adapter = await navigator.gpu.requestAdapter({ forceFallbackAdapter: true });
    if (!adapter) log('no fallback adapter here; using the default one', 'dim');
  }
  const gpu = await HetGpu.create({ translator: await translator(), adapter: adapter ?? undefined });
  const [w, h] = s.guest.size;
  canvas.width = w;
  canvas.height = h;
  const ctx = gpu.configureCanvas(canvas);
  const host = await MvvmHetGpuHost.create({
    wasm: await guestBytes(s.guest),
    gpu,
    reactor: true,
    log: (l) => log(l),
    present: (fb, fw, fh, stride) => gpu.present(ctx, fb, fw, fh, stride),
  });
  return { gpu, host, origin: 'fresh instance' };
}

function adopt(next) {
  const old = s.cur;
  s.cur = next;
  if (old && old.gpu !== next.gpu) old.gpu.destroy();
  $('device').textContent = `WebGPU: ${next.gpu.deviceName}`;
  $('origin').textContent = next.origin;
  stats();
}

async function boot() {
  const next = await instance();
  const t0 = performance.now();
  const rc = next.host.init(...s.guest.size);
  if (rc) throw new Error(`init failed (${rc}) ${next.host.lastError}`);
  log(`${s.guest.name}: init ${s.guest.size.join('x')} in ${(performance.now() - t0).toFixed(1)} ms on ${next.gpu.deviceName}`);
  adopt(next);
  render();
}

function stats(ms) {
  const h = s.cur?.host;
  $('frame').textContent = h ? Math.max(0, h.calls - 1) : '–';
  $('launches').textContent = h ? h.launches : '–';
  $('fps').textContent = s.playing && s.fps ? s.fps.toFixed(1) : '–';
  if (ms !== undefined) $('ms').textContent = ms.toFixed(2);
}

/** Renders the host's next frame. */
function render() {
  const { host } = s.cur;
  const t0 = performance.now();
  const rc = host.renderFrame();
  const ms = performance.now() - t0;
  if (rc) {
    pause();
    log(`render_frame(${host.calls - 1}) failed (${rc}) ${host.lastError}`, 'bad');
  }
  stats(ms);
  return rc;
}

function tick(t) {
  if (!s.playing) return;
  if (s.last) s.fps = s.fps ? s.fps * 0.9 + (1000 / (t - s.last)) * 0.1 : 1000 / (t - s.last);
  s.last = t;
  render();
  requestAnimationFrame(tick);
}

function play() {
  if (s.playing || !s.cur) return;
  s.playing = true;
  s.last = 0;
  s.fps = 0;
  $('play').textContent = 'Pause';
  requestAnimationFrame(tick);
}

function pause() {
  s.playing = false;
  $('play').textContent = 'Play';
  stats();
}

function buttons() {
  const ok = !!s.cur && !s.busy;
  for (const id of ['play', 'step', 'checkpoint', 'verify', 'guest']) $(id).disabled = !ok;
  $('native').disabled = !ok || !s.nativeSnap;
  $('resume').disabled = !ok || !s.snapshot;
  $('download').disabled = !s.snapshot;
}

/** Runs fn with the UI locked and the animation paused; resumes playing
 * afterwards if it was playing and `resume`. */
async function busy(fn, resume = true) {
  const was = s.playing;
  pause();
  s.busy = true;
  buttons();
  try {
    return await fn();
  } catch (e) {
    log(`error: ${e.message}`, 'bad');
    throw e;
  } finally {
    s.busy = false;
    buttons();
    if (was && resume && s.cur) play();
  }
}
const ui = (fn, resume) => () => busy(fn, resume).catch((e) => console.error(e));

async function describe(bytes) {
  const d = await decodeSnapshot(bytes);
  return `${(bytes.length / 1048576).toFixed(1)} MiB, between frames ${d.calls - 1} and ${d.calls}, from ${d.producer}`;
}

async function checkpoint() {
  const t0 = performance.now();
  s.snapshot = await s.cur.host.snapshot();
  log(`checkpoint in ${(performance.now() - t0).toFixed(0)} ms: ${await describe(s.snapshot)}`, 'ok');
}

/** Moves the guest into a fresh instance (new WebGPU device) from a snapshot. */
async function resumeFrom(bytes, label, fallback = false) {
  const next = await instance({ fallback });
  const r = await next.host.restore(bytes);
  next.origin = `restored from ${next.host.restoredFrom} at frame ${r.frame}`;
  log(`${label}: resumed at frame ${r.frame} on ${next.gpu.deviceName}`, 'ok');
  adopt(next);
  render();
  return next;
}

function verdict(rows) {
  const dl = $('verdict');
  dl.textContent = '';
  for (const [k, v, ok] of rows) {
    const dt = document.createElement('dt');
    dt.textContent = k;
    const dd = document.createElement('dd');
    dd.textContent = v;
    if (ok !== undefined) dd.className = ok ? 'ok' : 'bad';
    dl.append(dt, dd);
  }
}

/** Frame `verifyFrame` rendered from scratch here and resumed here from the
 * native snapshot must both hash to what native MVVM rendered. */
async function verify() {
  const n = s.guest.verifyFrame;
  const ref = await native(s.guest);
  const rows = [];
  const fresh = await instance();
  if (fresh.host.init(...s.guest.size)) throw new Error(`init failed: ${fresh.host.lastError}`);
  adopt(fresh);
  const t0 = performance.now();
  while (fresh.host.calls <= n) if (render()) throw new Error('render failed');
  const fromScratch = await fresh.host.frameHash();
  const elapsed = performance.now() - t0;
  rows.push([`frame ${n} here`, `${fromScratch} (${n + 1} frames, ${((n + 1) / (elapsed / 1000)).toFixed(0)} fps unthrottled)`]);
  if (ref) {
    rows.push([`frame ${n} native`, `${ref.frame_sha256} (${ref.device})`]);
    for (const extra of ref.also ?? []) rows.push([`frame ${n} native`, `${extra.frame_sha256} (${extra.device})`]);
    rows.push(['from scratch', fromScratch === ref.frame_sha256 ? 'bit-identical to native MVVM' : 'MISMATCH', fromScratch === ref.frame_sha256]);
  }
  let resumed = null;
  if (s.nativeSnap) {
    const r = await resumeFrom(s.nativeSnap, 'native snapshot');
    while (r.host.calls <= n) if (render()) throw new Error('render failed');
    resumed = await r.host.frameHash();
    const ok = resumed === (ref?.frame_sha256 ?? fromScratch);
    rows.push([`resumed native snapshot`, `${resumed}: ${ok ? 'bit-identical' : 'MISMATCH'}`, ok]);
  }
  verdict(rows);
  log(`verify: ${rows.filter((r) => r[2] === false).length ? 'FAILED' : 'passed'}`, rows.some((r) => r[2] === false) ? 'bad' : 'ok');
  return { fromScratch, resumed, native: ref?.frame_sha256 ?? null };
}

function download() {
  const a = document.createElement('a');
  a.href = URL.createObjectURL(new Blob([s.snapshot]));
  a.download = `${s.guest.name}-frame${s.cur.host.calls}.mvvmhg`;
  a.click();
  setTimeout(() => URL.revokeObjectURL(a.href), 1000);
}

async function selectGuest(name) {
  s.guest = s.status.guests.find((g) => g.name === name);
  if (!s.guest) throw new Error(`no guest ${name}`);
  $('guest').value = name;
  s.snapshot = null;
  s.nativeSnap = null;
  const ref = await native(s.guest);
  if (ref?.snapshot) {
    s.nativeSnap = await fetchBytes(`../samples/${ref.snapshot}${V}`).catch(() => null);
  }
  await boot();
}

function milestones(list) {
  const ol = $('milestones');
  ol.textContent = '';
  for (const m of list) {
    const li = document.createElement('li');
    const tag = document.createElement('span');
    tag.className = `state ${m.state === 'done' ? 'done' : m.state === 'in progress' ? 'progress' : ''}`;
    tag.textContent = m.state;
    li.append(tag, m.name);
    if (m.note) {
      const note = document.createElement('div');
      note.className = 'dim';
      note.textContent = m.note;
      li.append(note);
    }
    ol.append(li);
  }
}

$('play').onclick = () => (s.playing ? pause() : play());
$('step').onclick = () => {
  pause();
  render();
};
$('checkpoint').onclick = ui(checkpoint);
$('resume').onclick = ui(() => resumeFrom(s.snapshot, 'snapshot', $('fallback').checked));
$('native').onclick = ui(() => resumeFrom(s.nativeSnap, 'native snapshot', $('fallback').checked));
$('download').onclick = download;
$('verify').onclick = ui(verify, false);
$('guest').onchange = (e) => ui(() => selectGuest(e.target.value))();

const ready = (async () => {
  s.status = await fetchJson(`./status.json${V}`);
  milestones(s.status.milestones);
  for (const g of s.status.guests) $('guest').append(new Option(g.title, g.name));
  s.guest = s.status.guests[0];
  try {
    if (!navigator.gpu) throw new Error('navigator.gpu is missing.');
    if (!(await navigator.gpu.requestAdapter())) throw new Error('No WebGPU adapter was found.');
  } catch (e) {
    $('device').textContent = 'WebGPU: unavailable';
    $('banner-msg').textContent = e.message;
    $('banner').style.display = 'block';
    const ref = await native(s.guest);
    if (ref?.png) $('poster').src = `../samples/${ref.png}${V}`;
    return false;
  }
  try {
    await busy(() => selectGuest(s.guest.name));
  } catch {
    return false;
  }
  play();
  return true;
})();

// for tests and the console
window.mvvmChromium = {
  ready,
  s,
  verify: () => busy(verify, false),
  checkpoint: () => busy(checkpoint),
  resume: (bytes, fallback = false) => busy(() => resumeFrom(bytes, 'snapshot', fallback)),
  select: (name) => busy(() => selectGuest(name), false),
  pause,
  play,
  render,
  hexBytes,
};
