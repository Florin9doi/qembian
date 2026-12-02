#!/usr/bin/env python3
"""808 resolution experiments (docs/research/808-resolution-experiments.md): the generated overlays
models/nokia-808-rm807/firmware/113.010.1508~res15 (x1.5) and ~res30 (x3) (tools/res808/gen.py).

- hook_literal_aligned: the first hook assembled with `ldr r2,[pc,#4]` would have read its target from the wrong
  word, because both MirrorValues helpers sit at 2 mod 4 (Thumb ldr literal uses Align(PC,4)). Each hook must load
  exactly the word it carries.
- scaler_bytes_match_source: the bytes at 0x80310000 equal tools/res808/layoutscale.s assembled (when llvm-mc is
  installed), so the source and the ROM patch cannot drift apart.
- fbs_pile_minimum_raised (bug 2026-11-27, x3: taskswitcher/popupclock died -4, 'memory full' note over the UI):
  FBSERV's large-bitmap pile is Min(Max(KFbServLargeChunkMinVirtualSize, EMemoryRAM << 2), ...Max...), and
  512 MB << 2 overflows a TInt, so only raising the minimum (with the maximum >= it) enlarges the pile.
- scale_semantics: a Python model of the scaler on the values it must handle (empty, parent-relative, negative,
  font ids), checked against the documented rules.
Run: python3 tests/res808_layoutscale_test.py
"""
import os, shutil, struct, subprocess, sys, tempfile, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FWDIR = os.path.join(ROOT, 'models', 'nokia-808-rm807', 'firmware')
OVERLAYS = {'res15': (3, 1), 'res30': (3, 0)}          # name -> (NUM, SHIFT)
SCALER_AT = 0x80310000


def patch_lines(tag, name='res15'):
    out = []
    for ln in open(os.path.join(FWDIR, '113.010.1508~' + name, name + '-patches.txt')):
        if '[%s]' % tag in ln and not ln.startswith('#'):
            f = ln.split()
            out.append((int(f[0], 16), bytes.fromhex(f[1]), bytes.fromhex(f[2])))
    return out


def scale_model(v):
    """the scaler's rule for one TInt16 cell (layoutscale.s)"""
    if v == -16380:                         # ELayoutEmpty
        return v
    d = 16384 - v                           # ELayoutP - v
    if 0 <= d < 8192:                       # parent-relative
        return 16384 - ((3 * d) >> 1)
    return (3 * v) >> 1


def font_model(f):
    if f >= 0x80000000:
        h = (f >> 21) & 0x3ff
        f = (f + ((((3 * h) >> 1) - h) << 21)) & 0xffffffff
    return f


class LayoutScalePatches(unittest.TestCase):
    def test_hook_literal_aligned(self):
      for name in OVERLAYS:
        hooks = [p for p in patch_lines('H-808-res-layoutscale', name) if p[0] != SCALER_AT]
        self.assertEqual(len(hooks), 2)
        for addr, old, new in hooks:
            op = struct.unpack_from('<H', new, 2)[0]
            self.assertEqual(op & 0xff00, 0x4a00, 'second instruction is ldr r2,[pc,#imm]')
            lit = ((addr + 2 + 4) & ~3) + (op & 0xff) * 4
            off = lit - addr
            self.assertTrue(0 <= off <= len(new) - 4, 'literal inside the patch')
            self.assertEqual(struct.unpack_from('<I', new, off)[0], SCALER_AT | 1, 'loads the Thumb scaler address')
            self.assertEqual(struct.unpack_from('<H', new, 4)[0], 0x4710, 'bx r2')
            self.assertEqual(len(old), len(new))

    def test_hooks_pass_line_kind(self):
        kinds = {addr: new[0] for addr, old, new in patch_lines('H-808-res-layoutscale') if addr != SCALER_AT}
        self.assertEqual(kinds, {0x81780de6: 0, 0x817812b2: 1})     # window: r1 = 0, text: r1 = 1

    def test_code_is_blobs_not_hex_lines(self):
        # the owner (2026-11-29): the assembled scaler and Qt Quick helper were one long hex line each in the patch
        # files; they are [[rom.blobs]] built into the build dir now, the patch files keep only the hooks
        sys.path.insert(0, os.path.join(ROOT, 'tools'))
        import device
        for name in OVERLAYS:
            self.assertFalse([p for p in patch_lines('H-808-res-layoutscale', name) if p[0] == SCALER_AT])
            self.assertFalse(patch_lines('H-808-res-qml', name))
            for ln in open(os.path.join(FWDIR, '113.010.1508~' + name, name + '-patches.txt')):
                self.assertLess(len(ln), 200)
            blobs = {int(b['at'], 16): b for b in device.get(device.load('nokia-808-' + name), 'rom.blobs', [])}
            self.assertEqual(blobs[SCALER_AT]['hack'], 'H-808-res-layoutscale')   # omitted with the hooks (noscale)
            self.assertEqual(blobs[0x80310100]['hack'], 'H-808-res-qml')

    def built_blob(self, name, rel):
        sys.path.insert(0, os.path.join(ROOT, 'tools'))
        import device
        f = os.path.join(device.paths(device.load('nokia-808-' + name))['dir'], rel)
        if not os.path.exists(f):
            self.skipTest('%s not generated (tools/res808/gen.py)' % f)
        return open(f, 'rb').read()

    @unittest.skipUnless(shutil.which('llvm-mc') and shutil.which('llvm-objcopy'), 'llvm-mc not installed')
    def test_scaler_bytes_match_source(self):
      for name, (num, shift) in OVERLAYS.items():
        new = self.built_blob(name, 'res/layoutscale.bin')
        self.assertLessEqual(SCALER_AT + len(new), 0x80310100, 'scaler ends before the Qt Quick helper')
        with tempfile.TemporaryDirectory() as d:
            o, b = os.path.join(d, 's.o'), os.path.join(d, 's.bin')
            subprocess.run(['llvm-mc', '-triple=thumbv6-none-eabi', '-filetype=obj', '--defsym', 'NUM=%d' % num,
                            '--defsym', 'SHIFT=%d' % shift,
                            os.path.join(ROOT, 'tools', 'res808', 'layoutscale.s'), '-o', o], check=True)
            subprocess.run(['llvm-objcopy', '-O', 'binary', '-j', '.text', o, b], check=True)
            self.assertEqual(open(b, 'rb').read(), new)

    def test_scale_semantics(self):
        self.assertEqual(scale_model(-16380), -16380)            # empty kept
        self.assertEqual(scale_model(360), 540)                  # screen width
        self.assertEqual(scale_model(26), 39)                    # status pane height
        self.assertEqual(scale_model(0), 0)
        self.assertEqual(scale_model(16384), 16384)              # P: the whole parent
        self.assertEqual(scale_model(16384 - 10), 16384 - 15)    # P-10 -> P-15
        self.assertEqual(scale_model(-6), -9)                    # negative literal
        self.assertEqual(scale_model(8192), 12288)               # just outside the parent range: a literal
        f = 0x80000000 | (20 << 21) | 0x15                       # encoded font, height 20, category bits kept
        self.assertEqual(font_model(f), 0x80000000 | (30 << 21) | 0x15)
        self.assertEqual(font_model(0x1234), 0x1234)             # not encoded: kept

    def test_pack_sizes(self):
      for name, (num, shift) in OVERLAYS.items():
        sizes = patch_lines('H-808-res-packsize', name)
        self.assertEqual(len(sizes), 36)
        for addr, old, new in sizes:
            w, h = struct.unpack('<II', old)
            self.assertEqual(struct.unpack('<II', new), ((num * w) >> shift, (num * h) >> shift))

    def test_fbs_pile_minimum_raised(self):
        def tint(v):
            v &= 0xffffffff
            return v - (1 << 32) if v & 0x80000000 else v
        def pile(mn, mx, ram=512 << 20):                    # PILE.CPP:81
            return min(max(mn, tint(ram << 2)), mx)
        self.assertEqual(pile(0x04000000, 0x10000000), 64 << 20)    # stock 808: the minimum, by the overflow
        self.assertEqual(pile(0x04000000, 0x30000000), 64 << 20)    # raising only the maximum does nothing
        consts = {a: struct.unpack('<I', new)[0] for a, old, new in patch_lines('H-808-res-fbsmem', 'res30')}
        self.assertEqual(pile(consts[0x8065f77c], consts[0x8065f780]), 512 << 20)


    def test_font_heights_scaled(self):
        for name, (num, shift) in OVERLAYS.items():
            fonts = patch_lines('H-808-res-fonts', name)
            self.assertEqual(len(fonts), 50)                     # CdlFontInst_qhd_touch metricsArray
            for addr, old, new in fonts:
                self.assertEqual(struct.unpack('<I', new)[0], (struct.unpack('<I', old)[0] * num) >> shift)

    def test_overlay_keeps_model_rofs_replace(self):
        # bug 2026-11-28: the overlay's own [[rom.rofs_replace]] (the keyboard) replaced the model's list, dropping our
        # EGL/VG/GLES DLLs (H-khr): GOOM, alfredserver and AknIconServer panicked KERN-EXEC 0 at 4 s
        sys.path.insert(0, os.path.join(ROOT, 'tools'))
        import device
        base = {r['path'] for r in device.get(device.load('nokia-808-rm807'), 'rom.rofs_replace', [])}
        for name in OVERLAYS:
            paths = {r.get('path') for r in device.get(device.load('nokia-808-' + name), 'rom.rofs_replace', [])}
            self.assertTrue(base <= paths, base - paths)
            self.assertIn('sys/bin/qmltouchinput.dll', paths)

    def test_gpu_budget_scaled(self):
        sys.path.insert(0, os.path.join(ROOT, 'tools'))
        import device
        for name, (num, shift) in OVERLAYS.items():
            self.assertEqual(device.get(device.load('nokia-808-' + name), 'gl.gpu_memory_mb'), (128 * num * num) >> (2 * shift))

    def test_vkb_qml_heights(self):
        sys.path.insert(0, os.path.join(ROOT, 'tools'))
        import device, zlib, re
        for name, (num, shift) in OVERLAYS.items():
            f = os.path.join(device.paths(device.load('nokia-808-' + name))['dir'], 'res', 'qmltouchinput.dll')
            if not os.path.exists(f):
                continue                                          # generated, firmware-derived: only after gen.py
            d = open(f, 'rb').read()
            self.assertEqual(struct.unpack_from('<I', d, 0x1c)[0], 0, 'uncompressed E32 image')
            texts = []
            for m in re.finditer(rb'\x78[\x9c\xda]', d):
                try:
                    texts.append(zlib.decompressobj().decompress(d[m.start():m.start() + 400000]))
                except zlib.error:
                    pass
            kc = [x for x in texts if b'maxPtKeyboardHeight' in x]
            self.assertEqual(len(kc), 1)
            # the keyboard is drawn through H-808-res-qml's transform: its own heights stay the 808's, the height it
            # publishes for apps' layout is native px
            self.assertIn(b'vietnameseHeight ? 377 : 312', kc[0])
            self.assertIn(b'vietnameseHeight ? 236 : 190', kc[0])
            self.assertIn(('visible ? %g * (logicalCandPaneHeight' % (num / (1 << shift))).encode(), kc[0])



# ---- H-808-res-qml (tools/res808/qmlscale.s, gen.py qml_code_patches): Qt Quick at native density
sys.path.insert(0, os.path.join(ROOT, 'tools'))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'res808'))
import gen                                                     # noqa: E402

FAKE = {'qml': 0x80310100, 'screen': 0x80310200, 'hdiv': 0x80310240, 'xndots': 0x80310280, 'shape': 0x803102c0}


def thumb_bl_target(at, b):
    hi, lo = struct.unpack('<HH', b)
    assert hi & 0xf800 == 0xf000 and lo & 0xf800 == 0xf800, b.hex()      # BL (Thumb target), not BLX
    off = ((hi & 0x7ff) << 12) | ((lo & 0x7ff) << 1)
    if off & 0x400000:
        off -= 0x800000
    return at + 4 + off


def ldr_literal(at, b):
    """the address a Thumb "ldr rN,[pc,#imm]" at `at` reads"""
    op = struct.unpack('<H', b)[0]
    assert op & 0xf800 == 0x4800, hex(op)
    return ((at + 4) & ~3) + (op & 0xff) * 4


def firmware_ready():
    try:
        import device
        ps = device.paths(device.load('nokia-808-rm807'))
        return all(os.path.exists(p) for p in ps['rofs'].split()) if isinstance(ps['rofs'], str) else True
    except Exception:
        return False


class QmlScalePatches(unittest.TestCase):
    def patches(self):
        return {m: {o: (old, new, what) for o, old, new, what in p} for m, p in gen.qml_code_patches(FAKE).items()}

    def test_trampoline_literals_aligned(self):
        # every trampoline's "ldr rN,[pc,#imm]" must read exactly the word that carries the helper's address
        # (Thumb ldr literal uses Align(PC, 4): a word at 2 mod 4 would be read from the wrong place)
        P = self.patches()
        for mod, at, lit, sym in ((gen.QML_DECL, 0xaa41c, 0xaa420, 'qml'), (gen.QML_PLUGIN, 0x2b32, 0x2b38, 'screen'),
                                  (gen.QML_PLUGIN, 0x12758, 0x1275c, 'hdiv'), (gen.XN_DLL, 0x12170, 0x12174, 'xndots'),
                                  (gen.QML_INPUT, 0xa18c, 0xa190, 'shape')):
            base = max(o for o in P[mod] if o <= at)
            old, new, what = P[mod][base]
            self.assertEqual(ldr_literal(at, new[at - base:at - base + 2]), lit, what)
            self.assertEqual(struct.unpack_from('<I', new, lit - base)[0], FAKE[sym] | 1, what)

    def test_qtdeclarative_entries(self):
        # 0xaa40c width (kind 0), 0xaa410 resizeEvent (2), 0xaa414 rootObjectSize (3), 0xaa418 height (1): each
        # "movs r2,#kind" then a branch to the shared trampoline at 0xaa41c
        old, new, what = self.patches()[gen.QML_DECL][0xaa40c]
        self.assertEqual(len(old), len(new))
        for entry, kind in ((0xaa40c, 0), (0xaa410, 2), (0xaa414, 3), (0xaa418, 1)):
            o = entry - 0xaa40c
            self.assertEqual(struct.unpack_from('<H', new, o)[0], 0x2200 | kind)
            b = struct.unpack_from('<H', new, o + 2)[0]
            self.assertEqual(b & 0xf800, 0xe000)
            off = (b & 0x7ff) << 1
            off -= 0x1000 if off & 0x800 else 0                       # signed 12-bit
            self.assertEqual(entry + 2 + 4 + off, 0xaa41c)

    def test_call_sites_reach_their_entries(self):
        P = self.patches()
        want = {gen.QML_DECL: {0x7d194: 0xaa410, 0x7d0aa: 0xaa414, 0x7d400: 0xaa414},
                gen.QML_PLUGIN: {0x5c14: 0x12758, 0x5cc2: 0x12758},
                gen.XN_DLL: {0x2a61a: 0x12170},
                gen.QML_INPUT: {0xd16: 0xa18c}}
        for mod, sites in want.items():
            for at, to in sites.items():
                old, new, what = P[mod][at]
                self.assertEqual(len(old), len(new), what)
                self.assertEqual(thumb_bl_target(at, new[:4]), to, what)

    def test_return_offsets_tell_callers_apart(self):
        # the helper finds QtDeclarative's (page-aligned) code base as lr - offset and picks the caller whose offset
        # leaves a page-aligned base: the two offsets of each pair must differ in their low 12 bits
        D = gen.QML_DEFS
        for a, b in (('SH_RET', 'SR_RET'), ('W1_RET', 'W2_RET')):
            self.assertNotEqual(D[a] & 0xfff, D[b] & 0xfff)
            self.assertTrue(D[a] & 1 and D[b] & 1, 'Thumb return addresses')

    def test_keyboard_window_shape_scaled(self):
        # bug 2026-11-29: under the transform the QML keyboard (peninputserver) was invisible: inputlib export 597
        # cuts its window (RWindowBase::SetShape) to its items' scene rects, logical px, so only a 1/K slice where
        # the keyboard is not drawn was shown. Each rect goes through "shape" (x K for a transformed view) before
        # the list append; no process is left out of the transform any more (the earlier peninputserver skip)
        src = open(os.path.join(ROOT, 'tools', 'res808', 'qmlscale.s')).read()
        self.assertNotIn('SecureId', src)
        self.assertFalse(hasattr(gen, 'QML_SKIP_SID'))
        shape = src[src.index('shape:'):src.index('@ r0 = r0 / K')]
        self.assertIn('FMUL', shape)
        self.assertIn('OFF_MODE', shape)
        old, new, what = self.patches()[gen.QML_INPUT][0xd16]
        self.assertEqual(thumb_bl_target(0xd16, old) | 1, gen.QML_DEFS['SHAPE_APPEND'], 'tail call = the replaced callee')
        self.assertEqual(0xd16 + 4 + 1, gen.QML_DEFS['SHAPE_RET'], 'return of the patched call (Thumb)')
        import device
        for name in OVERLAYS:
            paths = {r.get('path') for r in device.get(device.load('nokia-808-' + name), 'rom.rofs_replace', [])}
            for mod in (gen.VKB_DLL, gen.QML_INPUT, gen.QML_DECL, gen.QML_PLUGIN):
                self.assertIn(mod, paths)

    def test_keyboard_published_height_native(self):
        # apps shrink their area by the height the keyboard publishes (P&S KPSUidAknFep key 5): native px, x K
        for k, num, shift in (('3', 3, 0), ('1.5', 3, 1)):
            src = b'height : 1\r\n    property int logicalVkbHeight : ' + gen.VKB_HEIGHT + b'\r\n  : logicalVkbHeight'
            out = gen.vkb_qml(src, num, shift)
            self.assertIn(b'visible ? ' + k.encode() + b' * (logicalCandPaneHeight + (landscapeMode ? '
                          b'maxLsKeyboardHeight : maxPtKeyboardHeight))', out)

    def test_keyboard_landscape_screen_dimensions_untouched(self):
        # bug 2026-11-29: dividing touchInputSettings.screenDimensions() by K (thought native) made landscapeMode
        # false in landscape (213 != 640): the portrait keyboard filled the landscape screen. It is already logical.
        src = b'property bool landscapeMode : touchInputSettings.screenDimensions(true).width == width\r\n' + gen.VKB_HEIGHT
        out = gen.vkb_qml(src, 3, 0)
        self.assertIn(b'touchInputSettings.screenDimensions(true).width == width', out)
        self.assertNotIn(b'screenDimensionsK', out)

    def test_setrootobject_keeps_view_size(self):
        # bug 2026-11-29 (smartshare): setRootObject resized the view to the root's initial size, whose width was
        # logical (screen.width 360) and height native (1842 from the app's C++): first 1/3 width, then (x K) a
        # 3x too tall root; for a transformed view it keeps the view's own size
        src = open(os.path.join(ROOT, 'tools', 'res808', 'qmlscale.s')).read()
        self.assertIn('setRootObject: the view\'s own size', src)
        self.assertIn(0x7d400, self.patches()[gen.QML_DECL])

    def test_scene_rect_follows_transform(self):
        # bug 2026-11-29 (smartshare, black): a view whose resize events all came before its root kept the native
        # scene rect; the width query (in updateSize) sets the transform and the logical scene rect too
        src = open(os.path.join(ROOT, 'tools', 'res808', 'qmlscale.s')).read()
        width_path = src[src.index('qml:'):src.index('resize:')]
        self.assertIn('bl\tsettf', width_path)
        self.assertIn('bl\tsetscene', width_path)
        self.assertIn('STUB_SCENERECT', gen.QML_DEFS)

    @unittest.skipUnless(shutil.which('llvm-mc') and shutil.which('llvm-objcopy'), 'llvm-mc not installed')
    def test_helper_assembles_for_both_factors(self):
        for num, shift in OVERLAYS.values():
            code, sym = gen.assemble_qml(num, shift, 0x804b8360, 0x804b88a8, 0x804b87e1)
            self.assertLess(len(code), 0x400)
            for s in ('qml', 'screen', 'hdiv', 'xndots', 'settf', 'setscene', 'shape'):
                self.assertIn(s, sym)

    @unittest.skipUnless(shutil.which('llvm-mc') and shutil.which('llvm-objcopy'), 'llvm-mc not installed')
    def test_helper_blob_in_overlay(self):
        for name, (num, shift) in OVERLAYS.items():
            sys.path.insert(0, os.path.join(ROOT, 'tools'))
            import device
            f = os.path.join(device.paths(device.load('nokia-808-' + name))['dir'], gen.QML_BLOB)
            if not os.path.exists(f):
                continue
            code, sym = gen.assemble_qml(num, shift, 0x804b8360, 0x804b88a8, 0x804b87e1)
            self.assertEqual(len(open(f, 'rb').read()), len(code))
            self.assertGreaterEqual(gen.QML_AT, SCALER_AT + 84)

    @unittest.skipUnless(firmware_ready(), 'extracted 808 firmware not present')
    def test_patches_apply_to_firmware(self):
        # old bytes as expected, no relocation under any patch (e32_code_patch asserts both)
        import device
        ps = device.paths(device.load('nokia-808-rm807'))
        for mod, patches in gen.qml_code_patches(FAKE).items():
            gen.e32_code_patch(gen.rofs_raw(ps, mod), patches)

    @unittest.skipUnless(firmware_ready(), 'extracted 808 firmware not present')
    def test_widget_trampoline_not_aliased(self):
        # bug 2026-11-29: the first trampoline went into export 53, which shares its address with the imported
        # export 52: the home screen jumped into it and crashed (KERN-EXEC 3)
        import device, e32load, json
        ps = device.paths(device.load('nokia-808-rm807'))
        h, img = e32load.parse_bytes(gen.rofs_raw(ps, gen.XN_DLL))
        co = h['codeoff']
        exps = [struct.unpack_from('<I', img, h['expdiroff'] + 4 * k)[0] for k in range(h['expdircount'])]
        mods = json.load(open(os.path.join(ps['dir'], 'imports.json')))['modules']
        used = {i[1] for v in mods.values() for i in v['imports'] if i[0].lower() == 'xn3layoutengine.dll'}
        tramp = h['codebase'] + 0x12170
        self.assertNotIn(tramp, {exps[o - 1] & ~1 for o in used})

    def test_page_dots_scaled(self):
        # bug 2026-11-29 (owner: "those three dots not scaling"): CXnBackgroundManager places the home screen's page
        # dots in a rect of hard-coded px (x = w/2 - 70, y = toolbar - 15, 140 x 15; one skin image stretched into
        # it): its sequence goes through xndots, which stores the same rect x K, and continues after the stores
        old, new, what = self.patches()[gen.XN_DLL][0x2a61a]
        self.assertEqual(old, bytes.fromhex('4638491b0490'), 'subs r0,#70; subs r1,r1,r5; str r0,[sp,#0x10]')
        self.assertEqual(thumb_bl_target(0x2a61a, new[:4]), 0x12170)
        b = struct.unpack_from('<H', new, 4)[0]
        self.assertEqual(b & 0xf800, 0xe000)
        self.assertEqual(0x2a61e + 4 + ((b & 0x7ff) << 1), 0x2a62c, 'continues past the original stores')
        src = open(os.path.join(ROOT, 'tools', 'res808', 'qmlscale.s')).read()
        dots = src[src.index('xndots:'):src.index('@ ---- inputlib.dll')]
        for v in ('70 * NUM', '15 * NUM', '140 * NUM', '#8 + 0x10', '#8 + 0x14', '#8 + 0x4c', '#8 + 0x50'):
            self.assertIn(v, dots)
        import device
        for name in OVERLAYS:
            paths = {r.get('path') for r in device.get(device.load('nokia-808-' + name), 'rom.rofs_replace', [])}
            self.assertIn(gen.XN_DLL, paths)



# ---- H-808-res-xnlayout (gen.py xuikon_*): the home-screen widgets' compiled Xuikon layouts, px values x K
def xn_layout(strings, records):
    """a minimal compiled layout: header bytes, the string table, then property records (name, type, value)"""
    out = bytearray(b'7\0\0\x10' + bytes(12))
    out += struct.pack('<H', len(strings))
    for s in strings:
        b = s.encode('latin-1')
        out += struct.pack('<H', len(b)) + bytes([((2 * len(b) + 1) << 1) & 0xff]) + b
    for name, typ, val in records:
        out += struct.pack('<HBIB', strings.index(name), 3, 1, typ)
        out += struct.pack('<d', val) if typ < 0x13 or typ == 0x1c else struct.pack('<H', val)
        out += b'\0\0'
    return bytes(out)


class XuikonLayouts(unittest.TestCase):
    S = ['xmluiml', 'width', 'height', 'font-size', 'z-index', 'padding-left', 'left', 'max-line-amount']

    def values(self, d):
        s, end = gen.xuikon_strings(d)
        out = []
        for i in range(end, len(d) - 8):
            if d[i + 2:i + 7] == b'\x03\x01\x00\x00\x00' and d[i + 7] < 0x13:
                out.append((s[struct.unpack_from('<H', d, i)[0]], d[i + 7], struct.unpack_from('<d', d, i + 8)[0]))
        return out

    def test_string_table(self):
        d = xn_layout(self.S, [])
        s, end = gen.xuikon_strings(d)
        self.assertEqual(s, self.S)
        self.assertEqual(end, len(d))

    def test_px_lengths_scaled(self):
        d = xn_layout(self.S, [('width', 5, 41), ('font-size', 5, 16), ('padding-left', 5, 6), ('left', 5, 200)])
        for num, shift, k in ((3, 0, 3), (3, 1, 1.5)):
            new, n = gen.xuikon_scale(d, num, shift)
            self.assertEqual(n, 4)
            self.assertEqual([v for _, _, v in self.values(new)], [41 * k, 16 * k, 6 * k, 200 * k])

    def test_other_units_and_properties_kept(self):
        # percentages (2) and plain numbers (1) are relative or not lengths; z-index / max-line-amount are not
        # lengths even in px; 'u' units (0x1c) already follow Avkon's scaled layout
        d = xn_layout(self.S, [('height', 2, 100), ('left', 1, 0), ('z-index', 5, 3), ('max-line-amount', 5, 2),
                               ('font-size', 0x1c, 4)])
        new, n = gen.xuikon_scale(d, 3, 0)
        self.assertEqual(n, 0)
        self.assertEqual(new, d)

    def test_slots_not_scaled_twice(self):
        # bug 2026-11-29 (H-808-res-widgetpx): scaling every px Xuikon converts also scaled the slot sizes the home
        # screen writes at run time from Avkon's (already scaled) layout: one oversized clock box. Only the layout
        # files are scaled now; the code-level patch stays off
        self.assertFalse(hasattr(gen, 'WIDGET_PX'))
        self.assertFalse([p for p in gen.qml_code_patches(FAKE)[gen.XN_DLL] if p[0] in (0x126a8, 0x127e0)],
                         'no x K at the px unit conversions')
        sys.path.insert(0, os.path.join(ROOT, 'tools'))
        import device
        for name in OVERLAYS:
            repl = device.get(device.load('nokia-808-' + name), 'rom.rofs_replace', [])
            tree = [r for r in repl if r.get('hack') == 'H-808-res-xnlayout']
            self.assertEqual(tree, [{'built_tree': gen.XN_LAYOUT_BUILT, 'hack': 'H-808-res-xnlayout'}],
                             'one built_tree entry, not one per file')

    @unittest.skipUnless(firmware_ready(), 'extracted 808 firmware not present')
    def test_firmware_layouts(self):
        # every widget layout of the firmware parses; scaling changes only px doubles of length properties
        import device
        ps = device.paths(device.load('nokia-808-rm807'))
        lay = gen.xuikon_layouts(ps)
        self.assertGreaterEqual(len(lay), 100)
        total = 0
        for _, path, data in lay:
            new, n = gen.xuikon_scale(data, 3, 0)
            total += n
            self.assertEqual(len(new), len(data), path)
            diff = [i for i in range(len(data)) if data[i] != new[i]]
            self.assertLessEqual(len(diff), 8 * n, path)
        self.assertGreater(total, 1000)

    @unittest.skipUnless(firmware_ready(), 'extracted 808 firmware not present')
    def test_built_tree_expands_to_rofs_files(self):
        # device.py: a built_tree entry becomes one entry per file, at the path and image the ROFS has it
        import device
        prof = device.load('nokia-808-res30')
        ps = device.paths(prof)
        if not os.path.isdir(os.path.join(ps['dir'], gen.XN_LAYOUT_BUILT)):
            self.skipTest('layouts not generated')
        rofs = [r for r in ps['rofs'] if os.path.exists(r)]
        ents = [e for e in device.rofs_replace_entries(prof, ps, rofs) if e.get('hack') == 'H-808-res-xnlayout']
        self.assertGreaterEqual(len(ents), 118)
        self.assertEqual({e['image'] for e in ents}, {1, 2})
        for e in ents:
            self.assertTrue(gen.XN_LAYOUT_RE.match(e['path']), e['path'])
            self.assertEqual(e['built'].lower(), (gen.XN_LAYOUT_BUILT + '/' + e['path']).lower())


if __name__ == '__main__':
    unittest.main()
