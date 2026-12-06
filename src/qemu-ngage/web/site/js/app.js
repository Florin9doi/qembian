// The page: pick a phone and its ROM, run the board's QEMU (wasm) in workers, show its screen, send keys,
// keep the phone's flash (C:, settings) in the browser (IndexedDB). docs/web.md.
import { MODELS } from './models.js';
import { linuxKey } from './keys.js';
import { DEVICES } from './keyboards.js';
import { buildDevice } from './device.js';

const $ = (id) => document.getElementById(id);
const status = (t) => { $('status').textContent = t; };
let mod = null, model = null, saveTimer = null, dev = null;

// ---- cross-origin isolation (threads need SharedArrayBuffer) ----
async function ensureIsolated() {
  if (self.crossOriginIsolated) return true;
  if (!('serviceWorker' in navigator)) return false;
  await navigator.serviceWorker.register('coi-serviceworker.js');
  if (!sessionStorage.getItem('coi-reloaded')) {
    sessionStorage.setItem('coi-reloaded', '1');
    location.reload();
  }
  return false;
}

// ---- storage: one IndexedDB store, keys "MODEL/rom" and "MODEL/flash" ----
function db() {
  return new Promise((ok, fail) => {
    const r = indexedDB.open('qembian', 1);
    r.onupgradeneeded = () => r.result.createObjectStore('files');
    r.onsuccess = () => ok(r.result);
    r.onerror = () => fail(r.error);
  });
}
async function idb(mode, fn) {
  const d = await db();
  return new Promise((ok, fail) => {
    const t = d.transaction('files', mode), req = fn(t.objectStore('files'));
    t.oncomplete = () => ok(req && req.result);
    t.onerror = () => fail(t.error);
  });
}
const load = (k) => idb('readonly', (s) => s.get(k));
const store = (k, v) => idb('readwrite', (s) => s.put(v, k));
const forget = (k) => idb('readwrite', (s) => s.delete(k));

// ---- the screen: web-ui.c hands over 32-bit xRGB rows (little-endian B, G, R, x) ----
let ctx = null, img = null;
function frame(i, src, w, h, stride) {
  self.qembianFrames = (self.qembianFrames || 0) + 1;     // for tests and the curious (DevTools)
  if (i !== 0) return;                         // one screen for now (the 9500's second: docs/web.md)
  const c = dev.canvas;
  if (c.width !== w || c.height !== h) { c.width = w; c.height = h; img = null; ctx = null; }
  ctx = ctx || c.getContext('2d');
  img = img || ctx.createImageData(w, h);
  const d = img.data;
  for (let y = 0; y < h; y++) {
    let s = y * stride, o = y * w * 4;
    for (let x = 0; x < w; x++, s += 4, o += 4) {
      d[o] = src[s + 2]; d[o + 1] = src[s + 1]; d[o + 2] = src[s]; d[o + 3] = 255;
    }
  }
  ctx.putImageData(img, 0, 0);
}

// ---- keys ----
// the pen: x, y as fractions of the screen (0..1)
function pen(x, y, down) {
  if (mod) mod._web_pointer(Math.round(x * 32767), Math.round(y * 32767), down ? 1 : 0);
}
function key(code, down) {
  const k = linuxKey(code);
  if (mod && k !== undefined) mod._web_key(k, down ? 1 : 0);
  return k !== undefined;
}
function onKey(e) {
  if (!mod || e.target.tagName === 'SELECT' || e.target.tagName === 'INPUT') return;
  if (e.repeat) { e.preventDefault(); return; }
  const down = e.type === 'keydown';
  if (key(e.code, down)) { e.preventDefault(); dev.press(e.code, down); }
}

// the drawn phone of the chosen model (before Start too, so the page shows what will run)
function showDevice(id) {
  const m = { id, ...MODELS[id] };
  dev = buildDevice($('device'), m, DEVICES[m.device], key, pen);
  // double-click = full screen, except where the screen takes the pen (double taps are the phone's there)
  if (!m.pointer) dev.canvas.addEventListener('dblclick', () => dev.fullscreen());
}

// ---- the flash file: QEMU writes /phone/flash in Emscripten's FS; copied to IndexedDB now and then ----
async function saveFlash() {
  if (!mod || !model.flash) return;
  try {
    await store(model.id + '/flash', mod.FS.readFile('/phone/flash'));
  } catch (e) { /* not made yet (first moments of the first boot) */ }
}

async function start() {
  model = { id: $('model').value, ...MODELS[$('model').value] };
  const rom = await load(model.id + '/rom');
  if (!rom) { status('Pick the ROM file first.'); return; }
  const flash = model.flash ? await load(model.id + '/flash') : null;
  status('Loading the emulator...');
  // QEMU's Emscripten build is an ES module (export default factory); it finds its .wasm beside itself
  const factory = (await import('../qemu/' + model.qemu + '.js')).default;
  const machine = [model.machine, ...(model.flash ? ['flash=/phone/flash'] : []), ...(model.props || [])].join(',');
  const files = {};
  for (const [path, url] of Object.entries(model.files || {})) {
    const r = await fetch(url);
    if (!r.ok) throw new Error('cannot fetch ' + url);
    files[path] = new Uint8Array(await r.arrayBuffer());
  }
  const args = ['-M', machine, '-bios', '/phone/rom', '-display', 'none', '-monitor', 'none',
    '-serial', 'null', '-serial', 'null', '-accel', 'tcg,tb-size=64', ...model.args];
  $('start').disabled = true; $('model').disabled = true;
  const log = (t) => { console.log(t); $('log').textContent = (t + '\n' + $('log').textContent).slice(0, 4000); };
  mod = await factory({
    arguments: args,
    print: log, printErr: log,
    preRun: [(M) => {
      M.FS.mkdir('/phone');
      M.FS.writeFile('/phone/rom', new Uint8Array(rom));
      if (flash) M.FS.writeFile('/phone/flash', new Uint8Array(flash));
      for (const [path, data] of Object.entries(files)) M.FS.writeFile(path, data);
    }],
    qembianFrame: frame,
    qembianReady: () => status('Running: ' + model.title + (flash ? ' (your saved phone)' : ' (first boot)')),
    onExit: (c) => { status('QEMU stopped (' + c + ')'); saveFlash(); },
  });
  saveTimer = setInterval(saveFlash, 15000);
  dev.canvas.focus();
}

async function refreshRomState() {
  const id = $('model').value, m = MODELS[id];
  const rom = await load(id + '/rom'), flash = await load(id + '/flash');
  $('romhint').textContent = m.rom.hint + (rom ? ' - stored in this browser.' : ' - not given yet.');
  $('phonestate').textContent = flash ? 'A saved phone (flash) exists for this model.' : 'No saved phone: first boot.';
  $('notes').textContent = m.notes || '';
}

async function main() {
  if (!(await ensureIsolated())) {
    status('This browser cannot give the page threads (SharedArrayBuffer); try a current Chrome, Edge or Firefox.');
    return;
  }
  if (!WebAssembly.validate(new Uint8Array([0, 97, 115, 109, 1, 0, 0, 0, 5, 3, 1, 4, 0]))) {
    status('This browser has no 64-bit WebAssembly memory (memory64): Chrome/Edge 133+, Firefox 134+.');
  }
  for (const [id, m] of Object.entries(MODELS)) {
    const o = document.createElement('option');
    o.value = id; o.textContent = m.title;
    $('model').appendChild(o);
  }
  // URL options: ?model=ID, &rom=URL (fetch the ROM from this site: local testing, docs/web.md), &autostart=1
  const q = new URLSearchParams(location.search), p = q.get('model');
  if (p && MODELS[p]) $('model').value = p;
  if (q.get('rom')) {
    const r = await fetch(q.get('rom'));
    if (r.ok) await store($('model').value + '/rom', await r.arrayBuffer());
  }
  if (q.get('fresh') === '1') await forget($('model').value + '/flash');
  $('model').onchange = () => { showDevice($('model').value); refreshRomState(); };
  showDevice($('model').value);
  $('full').onclick = () => dev.fullscreen();
  $('rom').onchange = async (e) => {
    const f = e.target.files[0], m = MODELS[$('model').value];
    if (!f) return;
    if (m.rom.size && f.size !== m.rom.size) { status(`${f.name} is ${f.size} bytes, want ${m.rom.size}.`); return; }
    await store($('model').value + '/rom', await f.arrayBuffer());
    status(f.name + ' stored in this browser.');
    refreshRomState();
  };
  $('start').onclick = () => start().catch((e) => status('Failed: ' + e.message));
  $('fresh').onclick = async () => {
    if (!confirm('Forget the saved phone (its C: drive and settings) for this model?')) return;
    await forget($('model').value + '/flash');
    refreshRomState();
  };
  $('download').onclick = async () => {
    await saveFlash();
    const f = await load($('model').value + '/flash');
    if (!f) { status('No saved phone to download.'); return; }
    const a = document.createElement('a');
    a.href = URL.createObjectURL(new Blob([f]));
    a.download = $('model').value + '.flash';
    a.click();
  };
  addEventListener('keydown', onKey);
  addEventListener('keyup', onKey);
  document.addEventListener('visibilitychange', () => { if (document.hidden) saveFlash(); });
  addEventListener('pagehide', saveFlash);
  await refreshRomState();
  status('Ready. Pick the ROM, then Start.');
  if (q.get('autostart') === '1') $('start').onclick();
}

main();
