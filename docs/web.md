# The EKA1 / Communicator boards in the browser

The QEMU boards of `src/qemu-ngage/` compiled to WebAssembly and served as a static site (GitHub Pages).
Phones: the Nokia 9000 / 9000i and 9110 (`qemu-system-i386`), the Ericsson R380 (`qemu-system-arm`). No firmware is published: the page asks
the visitor for their own ROM dump and keeps it, with the phone's flash, in the browser (IndexedDB).

## Pieces

| Piece | What |
|---|---|
| `scripts/build-qemu-wasm.sh [i386] [arm]` | prepares its own patched QEMU tree (a copy of the native `scripts/build-qemu-ngage.sh`'s tree steps: keep both in step), builds `qemu-system-TARGET.{js,wasm}` with Emscripten in a container, assembles `build/web/site/` |
| `src/qemu-ngage/web/web-ui.c` | QEMU side of the page: pushes graphic consoles to the page, takes keys (Linux codes) from it; wasm build only |
| `src/qemu-ngage/web/site/` | the page: `index.html`, `js/app.js` (loader, storage, screen, keys), `js/models.js` (the phones), `js/keyboards.js` (drawn devices: lid and keyboard as data), `js/device.js` (draws them, full screen), `js/keys.js`, `coi-serviceworker.js` |
| `.github/workflows/web.yml` | CI: toolchain image (layer cache), wasm build, Pages deploy |

How it runs: QEMU's `main` runs in a worker (`-sPROXY_TO_PTHREAD`), the vCPU and the block layer in more workers;
the TCG interpreter (TCI) executes the guest, since wasm has no JIT. A 30 Hz QEMU timer in web-ui.c refreshes each
graphic console and posts the surface (shared wasm memory) to the page, which draws it on a canvas. Keys go the
other way through a lock-free ring (`web_key`). The ROM is written to Emscripten's FS as `/phone/rom`
(`-bios`), the flash as `/phone/flash` (`flash=`); the page copies the flash back to IndexedDB every 15 s, when
the tab is hidden and when QEMU stops.

Browser needs: 64-bit wasm memory (QEMU 11 builds only wasm64: Chrome/Edge 133+, Firefox 134+; not Safari
[inferred: Safari had no memory64 when this was written]) and SharedArrayBuffer. GitHub Pages cannot send the
COOP/COEP headers that SharedArrayBuffer needs, so `coi-serviceworker.js` adds them and the page reloads once.

## Building locally

```
scripts/build-qemu-wasm.sh            # i386 (9000/9110); first run builds the toolchain image (~30 min)
python3 -m http.server -d build/web/site 8000     # then http://localhost:8000/?model=nokia9000
scripts/build-qemu-wasm.sh site       # after changing only the page
```
The toolchain image is QEMU's own `tests/docker/dockerfiles/emsdk-wasm64-cross.docker` with one change made on the
fly (zlib's URL: zlib.net keeps only its latest release). Podman's builder cannot read that Dockerfile's heredocs:
use docker (`CONTAINER=docker`, the default).

## The drawn phone and full screen

`js/keyboards.js` describes a phone as positioned keys (shape, legends, KeyboardEvent code) on a lid (screen,
buttons beside it) and a base (keyboard); `js/device.js` draws them as flat shapes and scales the whole device to
the page. The 9110's places come from a photograph of the phone [inferred]; every key's code is one of the 9110
BIOS table's (tests/web_site_test.py checks it). Host keys light the drawn key; a tapped Shift / Ctrl / Chr stays
down for the next key. Full screen: the button or a double-click on the screen; Esc then goes to the phone
(Chrome: hold Esc to leave), the ✕ in the corner leaves. Where the Fullscreen API is refused or missing (iPhone,
headless Chrome) the device fills the browser window instead.

The R380 (`r380` in keyboards.js) is drawn sideways, as its 360 x 120 touch screen runs: the mouse or a finger on
the screen is the pen (`web_pointer` in web-ui.c: absolute pointer + left button, what r380_input.c takes). Flip
(or the host's F9) closes the flip: its keys then sit over the screen and press the points under them
(eka1/tools/ngage_phone.py's R380_FLIP_KEYS), columns 240.. show through its window. The GSM side's reply table
(`src/qemu-ngage/r380-ose-replies.txt`) is served from `data/` and written to `/phone/ose.txt` (`isi=`); only
files a model names in `models.js` are copied. ROM: `ROM.bin`, 8 MB (`eka1/tools/r380_flp_decrypt.py`).
Double-click does not toggle full screen on pen screens (double taps are the phone's).

Open: [doubt] which lid keys are Menu / Zoom / Light (Esc, PgUp, PgDn guessed) and which application key is
which F-key: check with `N9110_KBDLOG=1` on the native board. The 9000 has no drawn device yet (button rows).

## Adding a phone

1. Its QEMU target must be built: `arm` for every ARM board (add `arm` to the workflow's `targets`).
2. An entry in `site/js/models.js`: binary, `-M` machine, whether it takes `flash=`, the ROM's size and hint,
   screen size, and either `device:` (a drawn phone in `js/keyboards.js`) or button rows (`[label,
   KeyboardEvent.code]`, from the phone's rows in `eka1/tools/ngage_phone.py`).
3. Keys: the page sends Linux key codes (`js/keys.js`), the board's own key table maps them, as for QMP.
4. Boards that need more host files than ROM + flash (`isi=` / `nos=` / `dsp=` reply tables from
   `src/qemu-ngage/*.txt`): `files: { '/phone/NAME': 'data/NAME' }` and `props: ['isi=/phone/NAME']` in
   `models.js` (the R380's is the example); MMC images are the user's and would need a file picker.
5. A touch screen: `pointer: true` (web-ui.c sends an absolute pointer + left button).
6. Second screens (the 9500's cover screen) arrive as console 1 in `Module.qembianFrame`; `app.js` draws only
   console 0 so far.

## Open doubts

- [doubt] **No phone boots fully in the browser yet** (2026-12-06):
  - Nokia 9000: GEOS starts and shows its first-boot "Erasing data..." (the flash format), then a worker aborts:
    "RuntimeError: unreachable" (Asyncify), "table index is out of bounds", "corrupted its heap memory area
    (address zero)" (a NULL write). Not `ASYNCIFY_IMPORTS=ffi_call_js` (tried: no change). Next: a stack with
    names (`--profiling-funcs` is in the link flags now), suspect the block layer's coroutines (fibers) on the vCPU
    thread, or coroutine stacks without guard pages (mprotect is a no-op in wasm).
  - Nokia 9110i (uk704) and Ericsson R380: boot loop (owner's report), not looked at.

- [doubt] Speed: TCI in wasm, not measured yet against the native boot (`eka1/tools/ngage_phone.py`).
- [doubt] `-sINITIAL_MEMORY=256MB`, `tb-size=64`, `PTHREAD_POOL_SIZE=8`: picked, not measured.
- [inferred] The IR link (`irda=`, sockets) does nothing in the browser; the boards build with Emscripten's socket
  stubs and the page never passes `irda=`.
