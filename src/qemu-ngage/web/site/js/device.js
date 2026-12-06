// The drawn phone: the lid (screen, buttons beside it) and the base (keyboard), flat shapes laid out as the
// phone's (js/keyboards.js), scaled to the page or the whole screen (full-screen mode). docs/web.md.
// A model without a drawn device gets a plain one: the screen and rows of labelled buttons (models.js buttons).

const SIZES = {        // shape: [width, height] at scale 1
  oval: [50, 22], round: [32, 24], pill: [54, 20], app: [68, 16], space: [200, 16], enter: [54, 42],
  arrow: [40, 22], cmd: [46, 30], lid: [34, 34], flipkey: [34, 24],
};
const ICONS = { menu: '☰', light: '☼', tab: '⇥', extras: '✱' };

const el = (tag, cls, parent) => {
  const e = document.createElement(tag);
  if (cls) e.className = cls;
  if (parent) parent.appendChild(e);
  return e;
};

// Plain device for a model with only button rows: screen on top, the rows below
function plainSpec(model) {
  const [sw, sh] = model.screen, k = model.scale || 1, w = Math.max(sw * k + 60, 700);
  return { width: w, plain: model.buttons || [],
           lid: { height: sh * k + 40, screen: { x: (w - sw * k) / 2, y: 20, w: sw * k, h: sh * k }, keys: [] },
           base: { height: 40 + 44 * (model.buttons || []).length, keys: [] } };
}

// sendKey(code, down); sendPen(x, y, down) with x, y fractions of the screen (models with pointer: true)
export function buildDevice(root, model, spec, sendKey, sendPen) {
  spec = spec || plainSpec(model);
  root.replaceChildren();
  const wrap = el('div', 'dev-wrap', root);
  const dev = el('div', 'dev', wrap);
  dev.style.width = spec.width + 'px';
  const lid = el('div', 'dev-lid', dev);
  lid.style.height = spec.lid.height + 'px';
  const base = el('div', 'dev-base', dev);
  base.style.height = spec.base.height + 'px';
  const s = spec.lid.screen;
  const bezel = el('div', 'dev-bezel', lid);
  Object.assign(bezel.style, { left: s.x + 'px', top: s.y + 'px', width: s.w + 'px', height: s.h + 'px' });
  const canvas = el('canvas', 'dev-screen', bezel);
  canvas.width = model.screen[0]; canvas.height = model.screen[1];
  canvas.tabIndex = 0;

  const byCode = new Map(), latched = new Set();
  const press = (code, down) => {
    // the flip key (host or drawn) also shows the flip closed / open (the board toggles it on each press)
    if (down && spec.flip && code === spec.flip.code && !(byCode.get(code) || []).some((b) => b.classList.contains('down'))) {
      dev.classList.toggle('closed');
    }
    for (const b of byCode.get(code) || []) b.classList.toggle('down', down);
  };
  const releaseLatched = () => {
    for (const c of latched) { sendKey(c, false); press(c, false); }
    for (const b of dev.querySelectorAll('.latched')) b.classList.remove('latched');
    latched.clear();
  };

  function addKey(parent, k) {
    const b = el('button', 'k k-' + k.shape + (k.app ? ' k-appround' : '') + (k.chr ? ' k-chr' : '') +
                 (spec.flip && k.code === spec.flip.code ? ' k-flip' : ''), parent);
    b.type = 'button';
    const [w, h] = SIZES[k.shape];
    Object.assign(b.style, { left: (k.x - w / 2) + 'px', top: (k.y - h / 2) + 'px', width: w + 'px', height: h + 'px' });
    if (k.icon) el('span', 'k-main', b).textContent = ICONS[k.icon];
    if (k.label) el('span', 'k-main', b).textContent = k.label;
    if (k.sub) el('span', 'k-sub', b).textContent = k.sub;
    if (k.alt) el('span', 'k-alt', b).textContent = k.alt;
    b.title = k.title || k.label || '';
    wire(b, k.code, k.mod);
  }

  function wire(b, code, mod) {
    if (!byCode.has(code)) byCode.set(code, []);
    byCode.get(code).push(b);
    b.addEventListener('pointerdown', (e) => {
      e.preventDefault();
      if (mod) {                     // tap a modifier: it stays down for the next key (a second tap lets it go)
        if (latched.has(code)) { latched.delete(code); b.classList.remove('latched'); sendKey(code, false); press(code, false); }
        else { latched.add(code); b.classList.add('latched'); sendKey(code, true); press(code, true); }
        return;
      }
      b.setPointerCapture(e.pointerId);
      sendKey(code, true); press(code, true);
    });
    const up = () => {
      if (mod || !b.classList.contains('down')) return;
      sendKey(code, false); press(code, false);
      releaseLatched();
    };
    b.addEventListener('pointerup', up);
    b.addEventListener('pointercancel', up);
    b.addEventListener('contextmenu', (e) => e.preventDefault());
  }

  // the pen on the screen (mouse, finger or stylus)
  if (model.pointer && sendPen) {
    let touching = false;
    const at = (e) => {
      const r = canvas.getBoundingClientRect();
      return [Math.min(Math.max((e.clientX - r.left) / r.width, 0), 1), Math.min(Math.max((e.clientY - r.top) / r.height, 0), 1)];
    };
    canvas.style.touchAction = 'none';
    canvas.addEventListener('pointerdown', (e) => {
      e.preventDefault(); canvas.setPointerCapture(e.pointerId); touching = true; sendPen(...at(e), true);
    });
    canvas.addEventListener('pointermove', (e) => { if (touching) sendPen(...at(e), true); });
    const lift = (e) => { if (touching) { touching = false; sendPen(...at(e), false); } };
    canvas.addEventListener('pointerup', lift);
    canvas.addEventListener('pointercancel', lift);
  }

  // a flip over the screen (R380): its keys press the touch screen under them; the window shows the rest
  if (spec.flip) {
    const [sw, sh] = model.screen, f = spec.flip;
    const flip = el('div', 'dev-flip', bezel);
    flip.style.width = (f.window[0] / sw * 100) + '%';
    for (const k of f.keys) {
      const b = el('button', 'k k-flipkey', flip);
      b.type = 'button';
      const [w, h] = SIZES.flipkey;
      Object.assign(b.style, { left: `calc(${k.at[0] / f.window[0] * 100}% - ${w / 2}px)`,
                               top: `calc(${k.at[1] / sh * 100}% - ${h / 2}px)`, width: w + 'px', height: h + 'px' });
      el('span', 'k-main', b).textContent = k.label;
      const x = k.at[0] / sw, y = k.at[1] / sh;
      b.addEventListener('pointerdown', (e) => {
        e.preventDefault(); b.setPointerCapture(e.pointerId); b.classList.add('down'); sendPen && sendPen(x, y, true);
      });
      const up = () => { if (b.classList.contains('down')) { b.classList.remove('down'); sendPen && sendPen(x, y, false); } };
      b.addEventListener('pointerup', up);
      b.addEventListener('pointercancel', up);
    }
    if (f.closed) dev.classList.add('closed');
  }

  for (const k of spec.lid.keys) addKey(lid, k);
  for (const k of spec.base.keys) addKey(base, k);
  if (spec.plain) {                  // rows of labelled buttons
    const rows = el('div', 'dev-rows', base);
    for (const row of spec.plain) {
      const r = el('div', '', rows);
      for (const [label, code] of row) {
        const b = el('button', 'k k-plain', r);
        b.type = 'button'; b.textContent = label;
        wire(b, code, false);
      }
    }
  }

  // full-screen button, shown in the corner while full screen
  const exit = el('button', 'dev-exit', wrap);
  exit.type = 'button'; exit.textContent = '✕'; exit.title = 'Leave full screen';
  exit.onclick = () => leave();

  const naturalH = spec.lid.height + spec.base.height + 6, pad = 12;   // pad: room round the device in full screen
  // full screen: the Fullscreen API, else (refused, or none: iPhone) the device fills the browser window
  const isFull = () => document.fullscreenElement === wrap || wrap.classList.contains('dev-fill');
  function enter() {
    const fill = () => { wrap.classList.add('dev-fill'); fit(); };
    if (wrap.requestFullscreen) wrap.requestFullscreen().catch(fill); else fill();
  }
  function leave() {
    if (wrap.classList.contains('dev-fill')) { wrap.classList.remove('dev-fill'); fit(); }
    else if (document.fullscreenElement) document.exitFullscreen();
  }
  function fit() {
    const full = isFull();
    const aw = full ? innerWidth : root.clientWidth, ah = full ? innerHeight : Infinity;
    const k = full ? Math.min((aw - 2 * pad) / spec.width, (ah - 2 * pad) / naturalH)
                   : Math.min(aw / spec.width, 1.3);
    dev.style.transform = `scale(${k})`;
    if (full) { wrap.style.width = ''; wrap.style.height = ''; dev.style.left = (aw - spec.width * k) / 2 + 'px';
                dev.style.top = (ah - naturalH * k) / 2 + 'px'; }
    else { wrap.style.width = spec.width * k + 'px'; wrap.style.height = naturalH * k + 'px';
           dev.style.left = '0'; dev.style.top = '0'; }
  }
  addEventListener('resize', fit);
  document.addEventListener('fullscreenchange', () => {
    fit();
    // in full screen, Esc goes to the phone (Chrome: hold Esc to leave); elsewhere the browser keeps it
    if (document.fullscreenElement === wrap) navigator.keyboard?.lock?.(['Escape']).catch(() => {});
    else navigator.keyboard?.unlock?.();
  });
  fit();

  return {
    canvas,
    press,                                         // show a host key on the drawn one
    releaseLatched,
    fullscreen: () => (isFull() ? leave() : enter()),
    fit,
  };
}
