import { HetGpu, PtxTranslator } from './hetgpu.js';
import { MvvmHetGpuHost, decodeSnapshot, hexBytes } from './mvvm-hetgpu.js';
import { lifeReference } from './life-ref.js';

const $ = (id) => document.getElementById(id);
const num = (id) => Number($(id).value) | 0;
// build.sh loads this module as app.js?v=<build>; pass that on to every asset
// so a deploy is never mixed with copies the browser cached (max-age 12 h).
const V = new URL(import.meta.url).search;

async function fetchBytes(url) {
  const r = await fetch(url);
  if (!r.ok) throw new Error(`${url}: HTTP ${r.status}`);
  return new Uint8Array(await r.arrayBuffer());
}

let translatorP;
const translator = () => (translatorP ??= PtxTranslator.load(`./ptx_wgsl_web.wasm${V}`));
const guests = {};
const guest = (name) => (guests[name] ??= fetchBytes(`./${name}.wasm${V}`));

function logger(el) {
  return (line, cls) => {
    const div = document.createElement('div');
    div.textContent = line;
    if (cls) div.className = cls;
    el.append(div);
    el.scrollTop = el.scrollHeight;
  };
}
const lifeLog = logger($('life-log'));
const benchLog = logger($('bench-log'));

async function newGpu() {
  return HetGpu.create({ translator: await translator() });
}

// ------------------------------------------------------------ Life

const palette = new Uint32Array(256);
palette[0] = 0xff17110d;
for (let age = 1; age < 256; age++) {
  const t = Math.min(1, (age - 1) / 40);
  const r = Math.round(120 * (1 - t) + 40 * t);
  const g = Math.round(255 * (1 - t) + 90 * t);
  const b = Math.round(220 * (1 - t) + 255 * t);
  palette[age] = (0xff << 24) | (b << 16) | (g << 8) | r;
}

const life = { busy: false, host: null, gpu: null, snapshot: null, stop: false };
const ctx = $('board').getContext('2d');
let image = null;

function draw(cells, w, h, gen) {
  const canvas = $('board');
  if (canvas.width !== w || canvas.height !== h || !image) {
    canvas.width = w;
    canvas.height = h;
    image = ctx.createImageData(w, h);
  }
  const px = new Uint32Array(image.data.buffer);
  for (let i = 0; i < cells.length; i++) px[i] = palette[cells[i] & 255];
  ctx.putImageData(image, 0, 0);
  $('gen').textContent = `generation ${gen}`;
}

function frame(cells, w, h, gen) {
  draw(cells, w, h, gen);
  return new Promise((resolve) => requestAnimationFrame(() => resolve(life.stop ? 1 : 0)));
}

function lifeButtons() {
  $('run').disabled = life.busy;
  $('checkpoint').disabled = !life.busy;
  $('stop').disabled = !life.busy;
  $('resume').disabled = life.busy || !life.snapshot;
  $('download').disabled = !life.snapshot;
  $('upload').disabled = life.busy;
  $('sample').disabled = life.busy;
}

async function showSnapshot(bytes) {
  const s = await decodeSnapshot(bytes);
  const rows = [
    ['producer', s.producer],
    ['entry', `${s.entry}(${s.args.join(', ')})`],
    ['paused before', `${s.pendingImport} (suspension call #${s.calls})`],
    ['size', `${(bytes.length / 1024).toFixed(1)} KiB — ${s.memory.length} memory chunks, ${s.allocations.length} device allocations, ${s.modules.length} PTX module`],
    ['guest sha256', `${hexBytes(s.wasmSha256).slice(0, 16)}…`],
  ];
  $('snapinfo').replaceChildren(...rows.flatMap(([k, v]) => {
    const dt = document.createElement('dt');
    dt.textContent = k;
    const dd = document.createElement('dd');
    dd.textContent = v;
    return [dt, dd];
  }));
  return s;
}

async function lifeSession(start) {
  life.busy = true;
  life.stop = false;
  lifeButtons();
  $('verdict').textContent = '';
  try {
    life.gpu = await newGpu();
    life.host = await MvvmHetGpuHost.create({ wasm: await guest('life'), gpu: life.gpu, log: (l) => lifeLog(l), frame });
    const t0 = performance.now();
    const r = await start(life.host);
    const ms = performance.now() - t0;
    if (r.status === 'checkpointed') {
      life.snapshot = r.snapshot;
      await showSnapshot(r.snapshot);
      lifeLog(`checkpointed before ${r.pendingImport}: ${(r.snapshot.length / 1024).toFixed(1)} KiB snapshot`, 'ok');
      return r;
    }
    const [w, h, gens, , seed] = life.host.args;
    const hash = r.result >>> 0;
    lifeLog(`finished in ${ms.toFixed(0)} ms, ${life.host.launches} kernel launches, ${life.host.frames} frames`);
    await new Promise((ok) => setTimeout(ok, 0));
    const ref = lifeReference(w, h, gens, seed);
    const good = ref.hash === hash;
    const v = $('verdict');
    v.className = good ? 'ok' : 'bad';
    v.textContent = `board hash 0x${hash.toString(16).padStart(8, '0')} ${good ? '=' : '≠'} CPU reference ${ref.hex}`;
    lifeLog(v.textContent, v.className);
    return { ...r, reference: ref.hash };
  } catch (e) {
    lifeLog(`error: ${e.message}`, 'bad');
    throw e;
  } finally {
    life.gpu?.destroy();
    life.gpu = null;
    life.host = null;
    life.busy = false;
    lifeButtons();
  }
}

const quiet = (p) => p.catch(() => {});

$('run').onclick = () => {
  const args = [num('w'), num('h'), num('gens'), num('every'), num('seed')];
  lifeLog(`run(${args.join(', ')}) in the browser`, 'dim');
  quiet(lifeSession((host) => host.run('run', args)));
};
$('checkpoint').onclick = () => life.host?.requestCheckpoint();
$('stop').onclick = () => {
  life.stop = true;
};

async function restore(bytes, from) {
  let s;
  try {
    s = await showSnapshot(bytes);
  } catch (e) {
    lifeLog(`error: ${e.message}`, 'bad');
    throw e;
  }
  lifeLog(`restoring ${from}: ${s.producer}, paused before ${s.pendingImport}`, 'dim');
  life.snapshot = bytes;
  return lifeSession((host) => host.restore(bytes));
}

$('resume').onclick = () => quiet(restore(life.snapshot, 'the last snapshot'));
$('download').onclick = () => {
  const a = document.createElement('a');
  a.href = URL.createObjectURL(new Blob([life.snapshot], { type: 'application/octet-stream' }));
  a.download = 'life.mvvmhg';
  a.click();
  setTimeout(() => URL.revokeObjectURL(a.href), 1000);
};
$('upload').onclick = () => $('file').click();
$('file').onchange = async () => {
  const f = $('file').files[0];
  $('file').value = '';
  if (f) quiet(restore(new Uint8Array(await f.arrayBuffer()), f.name));
};
$('sample').onclick = () =>
  quiet(
    fetchBytes(`./samples/life-native.mvvmhg${V}`).then(
      (b) => restore(b, 'a snapshot taken by native MVVM'),
      (e) => lifeLog(`error: ${e.message}`, 'bad'),
    ),
  );

// ------------------------------------------------------------ benchmark

let native = null;
const rate = (r) => (r.GBps !== undefined ? `${r.GBps.toFixed(1)} GB/s` : `${r.GFLOPs.toFixed(1)} GFLOP/s`);

function benchTable(rows) {
  const runs = native?.runs ?? [];
  const head = ['kernel', 'n', 'browser ms', 'browser', 'max err ×1e-6', 'ok', ...runs.map((r) => r.label)];
  const tr = (cells, tag) => {
    const row = document.createElement('tr');
    for (const c of cells) {
      const cell = document.createElement(tag);
      if (c instanceof Node) cell.append(c);
      else cell.textContent = c;
      row.append(cell);
    }
    return row;
  };
  $('bench-table').tHead.replaceChildren(tr(head, 'th'));
  const names = rows.length ? rows.map((r) => r.bench) : (runs[0]?.rows ?? []).map((r) => r.bench);
  $('bench-table').tBodies[0].replaceChildren(
    ...names.map((name) => {
      const b = rows.find((r) => r.bench === name);
      const ok = document.createElement('span');
      if (b) {
        ok.textContent = b.ok ? 'yes' : 'NO';
        ok.className = b.ok ? 'ok' : 'bad';
      }
      const nat = runs.map((run) => {
        const r = run.rows.find((x) => x.bench === name);
        return r ? `${rate(r)} (n=${r.n})` : '–';
      });
      return tr([name, b ? b.n : '', b ? b.ms.toFixed(3) : '', b ? rate(b) : '', b ? b.maxerr_e6.toFixed(3) : '', ok, ...nat], 'td');
    }),
  );
}

fetch(`./results/native.json${V}`)
  .then((r) => (r.ok ? r.json() : null))
  .then((j) => {
    native = j;
    if (j) {
      $('bench-note').textContent = `Native columns: ${j.note ?? 'mvvm_hetgpu_runner, same guest and PTX'}.`;
      benchTable([]);
    }
  })
  .catch(() => {});

async function runBench(args) {
  const rows = [];
  let device = '';
  const gpu = await newGpu();
  try {
    const host = await MvvmHetGpuHost.create({
      wasm: await guest('ptxbench'),
      gpu,
      log: (l) => {
        benchLog(l);
        if (!l.startsWith('{')) return;
        const j = JSON.parse(l);
        if (j.bench) {
          rows.push(j);
          benchTable(rows);
        } else if (j.device) device = j.device;
      },
    });
    const r = await host.run('run', args);
    return { failures: r.result, device, rows };
  } finally {
    gpu.destroy();
  }
}

$('bench').onclick = async () => {
  $('bench').disabled = true;
  $('bench-log').replaceChildren();
  try {
    const args = [num('vec'), num('mat'), num('bodies'), num('reps')];
    benchLog(`run(${args.join(', ')}) in the browser`, 'dim');
    const r = await runBench(args);
    benchLog(r.failures ? `${r.failures} kernel(s) failed their check` : 'all kernels match the CPU reference', r.failures ? 'bad' : 'ok');
  } catch (e) {
    benchLog(`error: ${e.message}`, 'bad');
  } finally {
    $('bench').disabled = false;
  }
};

// ------------------------------------------------------------ startup

lifeButtons();
(async () => {
  try {
    if (!navigator.gpu) throw new Error('navigator.gpu is missing.');
    const adapter = await navigator.gpu.requestAdapter({ powerPreference: 'high-performance' });
    if (!adapter) throw new Error('No WebGPU adapter was found.');
    const i = adapter.info || {};
    $('device').textContent = `WebGPU: ${[i.vendor, i.architecture, i.description].filter(Boolean).join(' ') || 'adapter ready'}`;
  } catch (e) {
    $('device').textContent = 'WebGPU: unavailable';
    $('banner-msg').textContent = e.message;
    $('banner').style.display = 'block';
    for (const id of ['run', 'sample', 'upload', 'bench']) $(id).disabled = true;
  }
})();

// for tests and the console
window.mvvmHetgpu = { runBench, lifeSession, restore, newGpu, translator, guest };
