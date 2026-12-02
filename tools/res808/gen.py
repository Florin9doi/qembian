#!/usr/bin/env python3
"""Generate an 808 resolution-experiment overlay (docs/research/808-resolution-experiments.md).

  python3 tools/res808/gen.py NAME NUM SHIFT     e.g.  res15 3 1  (x1.5, 540x960)   res30 3 0  (x3, 1080x1920)

Writes models/nokia-808-rm807/firmware/113.010.1508~NAME/{firmware.toml, NAME-patches.txt}: a firmware overlay of the
stock 113.010.1508 with its own device id nokia-808-NAME, the screen NUM/2^SHIFT times 360x640:
- [board.display] size, stride, panel rows;
- Wsini.ini screen modes (H-808-res-wsini): an equal-length ROFS edit of the block from SCR_WIDTH1 to the
  "// QHD Portrait TOUCH" comment, whose comment text absorbs the extra digits;
- every LayoutPack `size` (36, in 10283389.dll and 10285d7b.dll; H-808-res-packsize);
- the run-time layout scaler tools/res808/layoutscale.s at 0x80310000 and the two AknLayout2scalable.dll
  MirrorValues helpers turned into tail calls to it (H-808-res-layoutscale; omit it with --variant noscale);
- the QML keyboard's heights (H-808-res-vkb) and Qt Quick at native density (H-808-res-qml: tools/res808/qmlscale.s
  at 0x80310100, patched QtDeclarative.dll and Qt Quick Components plugin), written into the device's build dir
  (firmware-derived, never committed) and put into ROFS by [[rom.rofs_replace]].
Reads the extracted firmware of nokia-808-rm807 (tools/device.py paths). Needs llvm-mc and llvm-objcopy.
"""
import json, os, re, shutil, struct, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, 'tools'))
import device                                    # noqa: E402
import rofs                                      # noqa: E402

FW = '113.010.1508'
SCALER_AT = 0x80310000
SCALER_BUILT = 'res/layoutscale.bin'    # the assembled scaler, a [[rom.blobs]] entry (build dir)
HOOKS = ((0x81780de6, 0, 'window'), (0x817812b2, 1, 'text'))   # MirrorValues helpers (Ghidra, fw 113.010.1508)
PACK_DLLS = (('10283389.dll', 0x817a2480, 1669436), ('10285d7b.dll', 0x81939e40, 86536))
COMMENT = '// QHD Portrait TOUCH'
# H-808-res-heap: processes whose maximum heap (E32 header) is too small for the bigger screen: name -> MB, per
# factor. Tried for x3 (popupclock 16 MB, taskswitcher 48 MB): not the cause of their -4 deaths, so empty.
# H-808-res-fbsmem: FBSERV's large-bitmap pile (CChunkPile, PILE.CPP:81): its chunk is
#   Min(Max(KFbServLargeChunkMinVirtualSize, EMemoryRAM << 2), KFbServLargeChunkMaxVirtualSize)
# and with 512 MB of RAM `EMemoryRAM << 2` overflows to a negative TInt, so the pile is the minimum, 64 MB (16 MB
# small cells + 48 MB for bitmaps from 16 KB up). At x3 icons and skin bitmaps take 9x the pixels: the KIPC trace
# shows FBSERV completing EFbsMessBitmapCreate (message 14) with -4 from ~38 s (270x270, 640x640, 1080x1920) while
# ~290 MB RAM is free; taskswitcher and popupclock die -4 at start-up and the 'memory full' note covers the UI.
# Both patchable constants of fbscli.dll raised, so the pile is their value. (Raising only the maximum, the shared
# heap or FBSERV's own heap changed nothing: tried 2026-11-27.)
CONSTS = {(3, 0): [
    (0x8065f77c, 0x04000000, 0x20000000, 'fbscli.dll KFbServLargeChunkMinVirtualSize'),
    (0x8065f780, 0x10000000, 0x20000000, 'fbscli.dll KFbServLargeChunkMaxVirtualSize'),
]}
HEAPS = {}                   # tried for x3 (popupclock 16 MB, taskswitcher 48 MB): not the cause, see FBS_LARGE


def e32_crc(b):
    import zlib
    return zlib.crc32(b, 0xffffffff) ^ 0xffffffff         # Mem::Crc32: CRC-32 table, init 0, no final xor


# H-808-res-vkb: the QML virtual keyboard (qmltouchinput.dll, Qt Quick 1.0 compiled in as Qt resources) runs in
# peninputserver under H-808-res-qml's transform like any QML view (its 360x640 canvas drawn x K). Two values cross
# from its logical px to native ones:
# - KeypadContainer's logicalVkbHeight ("used for application layout size calculation": qmltouchinput's C++
#   publishes it in P&S KPSUidAknFep 0x100056de key 5, apps shrink their area by it): x K in its QML;
# - the window shape (inputlib export 597, from the items' scene rects): qmlscale.s "shape".
# touchInputSettings.screenDimensions() (landscapeMode, preview panes) is already logical: 640x360 / 360x640 at res30.
# H-808-res-fonts: Avkon's font metrics table (CdlFontInst_qhd_touch metricsArray in 10283389.dll: 50 records of
# {font id, category, height px, weight, posture, flag}; the logical fonts EAknLogicalFontPrimaryFont etc. map to
# its last 6 records). Every height is scaled: logical fonts, legacy font ids, and what follows them (Qt's default font).
FONT_TABLE, FONT_RECORDS = 0x817fe8cc, 50

VKB_DLL = 'sys/bin/qmltouchinput.dll'
VKB_BUILT = 'res/qmltouchinput.dll'                    # under the device's build dir (firmware-derived: never in git)
VKB_MARK = b'property int maxPtKeyboardHeight'
VKB_HEIGHT = b'visible ? logicalCandPaneHeight + (landscapeMode ? maxLsKeyboardHeight : maxPtKeyboardHeight)'


def vkb_qml(text, num, shift):
    """KeypadContainer's QML with the H-808-res-vkb edits (K = num / 2^shift)"""
    k = '%g' % (num / (1 << shift))
    assert text.count(VKB_HEIGHT) == 1
    return text.replace(VKB_HEIGHT, ('visible ? %s * (%s)' % (k, VKB_HEIGHT[10:].decode())).encode())


def vkb_patch(raw, num, shift):
    """qmltouchinput.dll (as stored in ROFS) -> an uncompressed E32 image with KeypadContainer's QML edited"""
    import re as _re, zlib
    sys.path.insert(0, os.path.join(ROOT, 'tools'))
    import e32load
    h, img = e32load.parse_bytes(raw)
    img = bytearray(img)
    co = h['codeoff']
    done = 0
    for m in _re.finditer(rb'\x78[\x9c\xda\x01\x5e]', bytes(img)):
        i = m.start()
        try:
            zo = zlib.decompressobj()
            text = zo.decompress(bytes(img[i:i + 400000]))
        except zlib.error:
            continue
        if VKB_MARK not in text:
            continue
        zlen = len(img[i:i + 400000]) - len(zo.unused_data)
        qlen, ulen = struct.unpack_from('>II', img, i - 8)   # Qt resource: BE length (4 + zlib), BE uncompressed size
        assert qlen == zlen + 4 and ulen == len(text), (qlen, zlen, ulen, len(text))
        new = vkb_qml(text, num, shift)
        z = zlib.compress(new, 9)
        assert len(z) <= zlen, 'recompressed QML larger than its slot'
        struct.pack_into('>II', img, i - 8, len(z) + 4, len(new))
        img[i:i + zlen] = z + b'\0' * (zlen - len(z))
        done += 1
    assert done == 1, done
    struct.pack_into('<I', img, 0x1c, 0)                    # iCompressionType: none
    struct.pack_into('<I', img, 0x7c, len(img) - co)        # iUncompressedSize: the body after the header
    hdr = bytearray(img[:co])
    struct.pack_into('<I', hdr, 0x14, 0xc90fdaa2)
    struct.pack_into('<I', img, 0x14, e32_crc(bytes(hdr)))
    return bytes(img)


# H-808-res-qml: Qt Quick at native density (tools/res808/qmlscale.s, in the ROM gap after the layout scaler). Each
# QDeclarativeView that sizes its QML root to itself lays the root out at its size / K and draws it through a
# QGraphicsView transform scale(K, K); the Qt Quick Components' screen object reports the display / K at the 808's
# dpi (so components load the 808's own style parameters instead of scaling themselves); two component heights read
# from Avkon layouts are divided back. Offsets: Ghidra over the ROFS images of firmware 113.010.1508, code offsets
# from the module's code base.
QML_AT = 0x80310100
QML_BLOB = 'res/qmlscale.bin'           # the assembled helper, a [[rom.blobs]] entry (build dir)
QML_DECL = 'sys/bin/qtdeclarative.dll'
QML_PLUGIN = 'sys/bin/symbianplugin_1_1_3.dll'
XN_DLL = 'sys/bin/xn3layoutengine.dll'      # H-808-res-hsdots
QML_INPUT = 'sys/bin/inputlib.dll'      # the QML input views' window shape (H-808-res-vkb)
# (H-808-res-widgetpx, 2026-11-29, removed: x K at Xuikon's two px unit conversions also scaled the widget slot sizes
# the home screen writes at run time from Avkon's already scaled layout; H-808-res-xnlayout scales the layout files.)

# H-808-res-xnlayout: the home-screen widgets' own px, scaled in their compiled Xuikon layouts instead
# (private/200159c0/install/<widget>/xuikon/<language>/<name>.o<language>, one per language, ROFS1/2). A layout is
# a string table (u16 count; per string u16 length, TCardinality header, bytes; the element and property names and
# string values) and a DOM whose property records are <u16 name> 03 <u32 value count> <u8 CSS primitive type>
# <value>; a px value (CSS_PX, type 5) is an IEEE double. Only the widgets' own numbers live there (their element
# boxes, padding, fonts, borders); the slot sizes the home screen sets at run time from Avkon's (already scaled)
# layout do not, which is what made the code-level H-808-res-widgetpx scale them twice.
XN_LAYOUT_RE = re.compile(r'private/200159c0/install/[^/]+/xuikon/\d+/[^/]+\.o\d{4}$', re.I)
XN_LAYOUT_BUILT = 'res/xuikon'          # + the ROFS path, lower case (build dir, firmware-derived)
XN_LENGTH_PROPS = {
    'width', 'height', 'left', 'top', 'right', 'bottom', 'max-height', 'max-width', 'min-height', 'min-width',
    'font-size', 'line-height', 'border-width', 'border-top', 'border-bottom', 'border-left', 'border-right',
    'padding-left', 'padding-right', 'padding-top', 'padding-bottom', 'padding-up', 'padding-down',
    'margin-left', 'margin-right', 'margin-top', 'margin-bottom',
    'editor-margin-left', 'editor-margin-right', 'editor-margin-top', 'editor-margin-bottom',
    '_s60-scrollbar-width'}


def xuikon_strings(d):
    """(strings, end offset) of a compiled Xuikon layout's string table"""
    i = d.index(b'\x07\x00\x1exmluiml') - 2       # the table's first string is "xmluiml"
    n, = struct.unpack_from('<H', d, i)
    p, out = i + 2, []
    for _ in range(n):
        ln, = struct.unpack_from('<H', d, p)
        p += 2 + (2 if d[p + 2] & 1 else 1)           # TCardinality: 1 byte, or 2 (low bit set)
        out.append(d[p:p + ln].decode('latin-1'))
        p += ln
    return out, p


def xuikon_scale(d, num, shift):
    """(layout with every single px value of a length property x num/2^shift, number of values scaled)"""
    s, end = xuikon_strings(d)
    out, n = bytearray(d), 0
    for m in re.finditer(rb'(?=(..)\x03\x01\x00\x00\x00\x05)', d[end:], re.S):
        o = end + m.start()
        name, = struct.unpack_from('<H', d, o)
        if name < len(s) and s[name] in XN_LENGTH_PROPS:
            v, = struct.unpack_from('<d', d, o + 8)
            struct.pack_into('<d', out, o + 8, v * num / (1 << shift))
            n += 1
    return bytes(out), n


def xuikon_layouts(ps):
    """[(ROFS image number, path, bytes)] of every compiled widget layout"""
    out = []
    for i, rimg in enumerate(ps['rofs'] if isinstance(ps['rofs'], list) else ps['rofs'].split()):
        data = open(rimg, 'rb').read()
        rb, ents = rofs.files(data)
        for o, sz, p in ents:
            if XN_LAYOUT_RE.match(p) and 0 <= o - rb < len(data):
                out.append((i + 1, p, data[o - rb:o - rb + sz]))
    return out
# comments above the model's rofs_replace entries repeated in the overlay (first entry of each hack)
BASE_NOTES = {'H-808-pixel-id': '''# H-808-pixel-id (owner, 2026-11-28): the phone calls itself a Google Pixel 3a, type "sargo" (*#0000#, About, user
# agent, USB, Bluetooth name): the version/product text files read by SysUtil, sysversioninfo and the BT defaults
# (docs/research/808-pixel-identity.md). Our files in models/nokia-808-rm807/pixel/.
'''}
QML_BUILT = {QML_DECL: 'res/QtDeclarative.dll', QML_PLUGIN: 'res/symbianplugin_1_1_3.dll',
             XN_DLL: 'res/xn3layoutengine.dll', QML_INPUT: 'res/inputlib.dll'}
QML_DEFS = {
    'RET_OFF': 0x7d199,      # QDeclarativeView::resizeEvent (export 142): return of its call of QGraphicsView::resizeEvent
    'IAT_RESIZE': 0x285c,    # import word of QGraphicsView::resizeEvent (its stub "ldr pc,[pc,#-4]" at 0x2858)
    'STUB_CTOR': 0x990,      # import stub QTransform::QTransform()
    'STUB_SCALE': 0xa50,     # import stub QTransform::scale(float, float)
    'STUB_SCENERECT': 0x2850,   # import stub QGraphicsView::setSceneRect(QRectF const&)
    'DELTA': 0x4b3b5 - 0x4db5b,   # QtGui exports 2391 QGraphicsView::setTransform - 2384 QGraphicsView::resizeEvent
    'OFF_MODE': 0x338,       # QDeclarativeViewPrivate::resizeMode
    'OFF_ROOT': 0x30c,       # QDeclarativeViewPrivate::declarativeItemRoot
    'SH_RET': 0x7d0af,       # QDeclarativeView::sizeHint (export 1145): return of its call of rootObjectSize
    'ROOTSIZE': 0xa93ab,     # QDeclarativeViewPrivate::rootObjectSize() (Thumb)
    'SR_RET': 0x7d405,       # QDeclarativeView::setRootObject (export 145): return of its rootObjectSize call
    'W1_RET': 0x7ce93,       # QDeclarativeViewPrivate::updateSize: returns of its two QWidget::width() calls
    'W2_RET': 0x7cea7,
    'SHAPE_RET': 0xd1b,      # inputlib export 597: return of its "bl 0x12b08" (append a scene rect to the shape list)
    'SHAPE_APPEND': 0x12b09,     # that callee (Thumb)
}
I2D_ORD = 41                 # dfpaeabi.dll __aeabi_i2d
I2F_ORD = 42                 # dfpaeabi.dll __aeabi_i2f
FMUL_ORD = 37                # dfpaeabi.dll __aeabi_fmul


def thumb_b(at, to):
    return struct.pack('<H', 0xe000 | (((to - at - 4) >> 1) & 0x7ff))


def thumb_bl(at, to):
    off = to - at - 4
    return struct.pack('<HH', 0xf000 | ((off >> 12) & 0x7ff), 0xf800 | ((off >> 1) & 0x7ff))


def qml_code_patches(sym):
    """{module: [(code offset, old bytes, new bytes, what)]} for the RAM-loaded (ROFS) modules: QtDeclarative, the
    Qt Quick Components plugin, inputlib and Xuikon's layout engine"""
    q, s, h = sym['qml'] | 1, sym['screen'] | 1, sym['hdiv'] | 1
    decl = [
        # QWidget::width()/height() copies at 0xaa40c/0xaa418 (only caller: QDeclarativeViewPrivate::updateSize) and
        # a third entry at 0xaa410: r2 = kind, then "ldr r3,[pc,#0]; bx r3; .word qml"
        (0xaa40c, bytes.fromhex('10b500691030fff7b1fe10bd10b500691030fff7b0fe10bd'), struct.pack('<H', 0x2200) + thumb_b(0xaa40e, 0xaa41c) + struct.pack('<H', 0x2202)
         + thumb_b(0xaa412, 0xaa41c) + struct.pack('<H', 0x2203) + thumb_b(0xaa416, 0xaa41c) + struct.pack('<H', 0x2201)
         + thumb_b(0xaa41a, 0xaa41c) + struct.pack('<HHI', 0x4b00, 0x4718, q),
         'QWidget::width/height copies -> qml (kind 0/1); kind 2 (resize) and 3 (sizeHint) entries'),
        (0x7d0aa, bytes.fromhex('2cf07ef9'), thumb_bl(0x7d0aa, 0xaa414),
         'QDeclarativeView::sizeHint: bl rootObjectSize -> bl kind-3 entry'),
        (0x7d400, bytes.fromhex('2bf0d3ff'), thumb_bl(0x7d400, 0xaa414),
         'QDeclarativeView::setRootObject: bl rootObjectSize (d->initialSize) -> bl kind-3 entry'),
        (0x7d194, bytes.fromhex('85f760eb'), thumb_bl(0x7d194, 0xaa410),
         'QDeclarativeView::resizeEvent: blx QGraphicsView::resizeEvent -> bl kind-2 entry'),
    ]
    plug = [
        # end of the screen-mode reader (0x2af8): "movs r0,r4; add r1,sp,#4; ldr r3,[pc,#4]; bx r3; nop;
        # .word screen" in place of "movs r2,#0x14; movs r0,r4; add r1,sp,#4; blx memcpy; add sp,#0x18; pop"
        (0x2b2e, bytes.fromhex('1422200001a9fdf7c0eb06b070bd'), struct.pack('<HHHHHI', 0x0020, 0xa901, 0x4b01, 0x4718, 0x46c0, s),
         'screen mode TPixelsTwipsAndRotation copy -> screen (pixel size / K)'),
        # the deprecated colorChecked() warning text becomes a trampoline (first byte NUL: an empty warning)
        (0x12754, b'warning: SDe', b'\0\0\0\0' + struct.pack('<HHI', 0x4900, 0x4708, h),
         'colorChecked() warning text -> "ldr r1,[pc,#0]; bx r1; .word hdiv"'),
        (0x5c14, bytes.fromhex('faf7d8ed'), thumb_bl(0x5c14, 0x12758), 'Avkon-derived height 1: blx __aeabi_i2d -> bl hdiv trampoline'),
        (0x5cc2, bytes.fromhex('faf782ed'), thumb_bl(0x5cc2, 0x12758), 'Avkon-derived height 2: blx __aeabi_i2d -> bl hdiv trampoline'),
    ]
    xn = [
        # export 140: no ROM module imports it or an alias at its address (export 53 shares its address with the
        # imported 52: the home screen crashed), nothing in the DLL calls it or points to it -> trampoline
        (0x12170, bytes.fromhex('f8b504000f000800'), struct.pack('<HHI', 0x4b00, 0x4718, sym['xndots'] | 1),
         'unused export 140 -> "ldr r3,[pc,#0]; bx r3; .word xndots"'),
        # CXnBackgroundManager size change: "subs r0,#70; subs r1,r1,r5" -> "bl trampoline; b +0x2a62c" (the page
        # dots' rect x K, stored by xndots)
        (0x2a61a, bytes.fromhex('4638491b0490'), thumb_bl(0x2a61a, 0x12170) + thumb_b(0x2a61e, 0x2a62c),
         'page dots rect (x = w/2 - 70, y = toolbar - 15, 140 x 15) -> bl xndots; b past the stores'),
    ]
    inp = [
        # the languageName() locale warning text becomes a trampoline (first byte NUL: an empty warning)
        (0xa188, b'InputSetting', b'\0\0\0\0' + struct.pack('<HHI', 0x4b00, 0x4718, sym['shape'] | 1),
         'languageName warning text -> "ldr r3,[pc,#0]; bx r3; .word shape"'),
        (0xd16, bytes.fromhex('11f0f7fe'), thumb_bl(0xd16, 0xa18c),
         'export 597 (window shape): bl append(list, sceneBoundingRect) -> bl shape trampoline'),
    ]
    return {QML_DECL: decl, QML_PLUGIN: plug, XN_DLL: xn, QML_INPUT: inp}


def e32_code_patch(raw, patches):
    """an E32 image as stored in ROFS -> uncompressed, with code patches applied; refuses a patch over a relocation
    or whose old bytes differ"""
    import e32load
    h, img = e32load.parse_bytes(raw)
    img = bytearray(img)
    co = h['codeoff']
    rel = e32load.relocs(bytes(img), h['codereloff'])
    for off, old, new, what in patches:
        cur = bytes(img[co + off:co + off + len(new)])
        if old is not None:
            assert cur[:len(old)] == old, (hex(off), cur.hex(), old.hex(), what)
        hit = [r for r, t in rel if off - 3 <= r < off + len(new)]
        assert not hit, ('patch over a relocation', hex(off), [hex(r) for r in hit], what)
        img[co + off:co + off + len(new)] = new
    struct.pack_into('<I', img, 0x1c, 0)                    # iCompressionType: none
    struct.pack_into('<I', img, 0x7c, len(img) - co)        # iUncompressedSize
    hdr = bytearray(img[:co])
    struct.pack_into('<I', hdr, 0x14, 0xc90fdaa2)
    struct.pack_into('<I', img, 0x14, e32_crc(bytes(hdr)))
    return bytes(img)


def assemble_qml(num, shift, i2d, fmul, i2f):
    """(bytes, {symbol: address}) of tools/res808/qmlscale.s at QML_AT"""
    src = os.path.join(ROOT, 'tools', 'res808', 'qmlscale.s')
    fk = struct.unpack('<I', struct.pack('<f', num / (1 << shift)))[0]
    defs = dict(QML_DEFS, NUM=num, SHIFT=shift, FK=fk, I2D=i2d, I2F=i2f, FMUL=fmul)
    with tempfile.TemporaryDirectory() as d:
        o, b = os.path.join(d, 'q.o'), os.path.join(d, 'q.bin')
        cmd = ['llvm-mc', '-triple=thumbv6-none-eabi', '-filetype=obj', src, '-o', o]
        for k, v in defs.items():
            cmd += ['--defsym', '%s=%d' % (k, v)]
        subprocess.run(cmd, check=True)
        subprocess.run(['llvm-objcopy', '-O', 'binary', '-j', '.text', o, b], check=True)
        nm = subprocess.run(['llvm-nm', o], check=True, capture_output=True, text=True).stdout
        sym = {f[2]: QML_AT + int(f[0], 16) for f in (l.split() for l in nm.splitlines()) if len(f) == 3}
        return open(b, 'rb').read(), sym


def rofs_raw(ps, path):
    for rimg in (ps['rofs'] if isinstance(ps['rofs'], list) else ps['rofs'].split()):
        data = open(rimg, 'rb').read()
        rb, re_ = rofs.files(data)
        hit = [(o - rb, s) for o, s, p in re_ if p.lower() == path]
        if hit and 0 <= hit[0][0] < len(data):
            return data[hit[0][0]:hit[0][0] + hit[0][1]]
    raise SystemExit('%s not in ROFS' % path)


def heap_edit(img_bytes, maxmb):
    """(old, new) header bytes 0x14..0x44 of an E32 image: iHeapSizeMax raised, iHeaderCrc recomputed"""
    d = bytearray(img_bytes)
    co = struct.unpack_from('<I', d, 0x64)[0]
    h = bytearray(d[:co])
    assert struct.unpack_from('<I', h, 0x14)[0] == e32_crc(bytes(h[:0x14]) + struct.pack('<I', 0xc90fdaa2) + bytes(h[0x18:]))
    old = bytes(h[0x14:0x44])
    struct.pack_into('<I', h, 0x3c, max(maxmb << 20, struct.unpack_from('<I', h, 0x3c)[0]))
    struct.pack_into('<I', h, 0x14, 0xc90fdaa2)
    struct.pack_into('<I', h, 0x14, e32_crc(bytes(h)))
    return old, bytes(h[0x14:0x44])


def scaled(v, num, shift):
    return (v * num) >> shift


def assemble(num, shift):
    src = os.path.join(ROOT, 'tools', 'res808', 'layoutscale.s')
    with tempfile.TemporaryDirectory() as d:
        o, b = os.path.join(d, 's.o'), os.path.join(d, 's.bin')
        subprocess.run(['llvm-mc', '-triple=thumbv6-none-eabi', '-filetype=obj', '--defsym', 'NUM=%d' % num,
                        '--defsym', 'SHIFT=%d' % shift, src, '-o', o], check=True)
        subprocess.run(['llvm-objcopy', '-O', 'binary', '-j', '.text', o, b], check=True)
        return open(b, 'rb').read()


def wsini_edit(text, w, h):
    """(old, new) of equal length: both screen modes resized, the comment shortened or padded to fit"""
    a = text.index('SCR_WIDTH1 360')
    b = text.index(COMMENT) + len(COMMENT)
    old = text[a:b]
    new = (old.replace('SCR_WIDTH1 360', 'SCR_WIDTH1 %d' % w).replace('SCR_HEIGHT1 640', 'SCR_HEIGHT1 %d' % h)
              .replace('SCR_WIDTH2 640', 'SCR_WIDTH2 %d' % h).replace('SCR_HEIGHT2 360', 'SCR_HEIGHT2 %d' % w))
    extra = len(new) - len(old)
    if extra > len(COMMENT) - 3:
        raise SystemExit('wsini: no room for %d more characters' % extra)
    body = COMMENT[:len(COMMENT) - extra] if extra >= 0 else COMMENT + ' ' * -extra
    new = new[:-len(COMMENT)] + body
    assert len(new) == len(old)
    return old, new


def toml_str(s):
    return '"' + s.replace('\\', '\\\\').replace('"', '\\"').replace('\r', '\\r').replace('\n', '\\n') + '"'


def main():
    if len(sys.argv) != 4:
        raise SystemExit(__doc__)
    name, num, shift = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
    if num not in (2, 3) or shift not in (0, 1):
        raise SystemExit('NUM 2 or 3, SHIFT 0 or 1 (the scaler multiplies with adds)')
    w, h = scaled(360, num, shift), scaled(640, num, shift)
    prof = device.load('nokia-808-rm807')
    ps = device.paths(prof)
    core = open(ps['core_flat'], 'rb').read()
    base = json.load(open(ps['core_json']))['base']
    rofs1 = ps['rofs'].split()[0] if isinstance(ps['rofs'], str) else ps['rofs'][0]
    img = open(rofs1, 'rb').read()
    rbase, ents = rofs.files(img)
    (off, size), = [(o - rbase, s) for o, s, p in ents if p.lower() == 'system/data/wsini.ini']
    wsini = img[off:off + size].decode('utf-16')
    wold, wnew = wsini_edit(wsini, w, h)

    heaps = []
    for exe, mb in sorted(HEAPS.get((num, shift), {}).items()):
        for i, rimg in enumerate(ps['rofs'] if isinstance(ps['rofs'], list) else ps['rofs'].split()):
            data = open(rimg, 'rb').read()
            rb, re_ = rofs.files(data)
            hit = [(o - rb, s) for o, s, p in re_ if p.lower() == 'sys/bin/' + exe]
            if hit and 0 <= hit[0][0] < len(data):
                o, s = hit[0]
                ho, hn = heap_edit(data[o:o + s], mb)
                heaps.append((i + 1, exe, mb, ho, hn))
                break
        else:
            raise SystemExit('heap: %s not found' % exe)
    out = os.path.join(ROOT, 'models', 'nokia-808-rm807', 'firmware', '%s~%s' % (FW, name))
    os.makedirs(out, exist_ok=True)
    pf = '%s-patches.txt' % name
    L = ['# Generated by tools/res808/gen.py %s %d %d -- do not edit. EXPERIMENT nokia-808-%s: the 808 at %dx%d'
         % (name, num, shift, name, w, h),
         '# (docs/research/808-resolution-experiments.md). Absolute addresses of firmware %s only.' % FW,
         '#',
         '# H-808-res-packsize: every LayoutPack instance\'s SCdlSize "size" (Avkon loads a pack only when it equals',
         '# the screen mode\'s pixel size, CAknEnv::LoadAknLayoutL; else akncapserver CdlEng 7).']
    P = (struct.pack('<II', 360, 640), struct.pack('<II', 640, 360))
    n = 0
    for mod, lo, sz in PACK_DLLS:
        m = core[lo - base:lo - base + sz]
        for mm in re.finditer(rb'(?:[A-Za-z0-9_]\x00){4,60}P\x00a\x00c\x00k\x00', m):
            pname = mm.group().decode('utf-16le')
            if pname == 'LayoutPack':
                continue
            win = m[mm.end():mm.end() + 64]
            c = [win.find(p) for p in P if win.find(p) >= 0 and (mm.end() + win.find(p)) % 4 == 0]
            assert len(c) == 1, (pname, c)
            o = mm.end() + c[0]
            pw, ph = struct.unpack_from('<II', m, o)
            nw, nh = scaled(pw, num, shift), scaled(ph, num, shift)
            L.append('0x%08x  %s  %s   # %s %s size %dx%d -> %dx%d  [H-808-res-packsize]' % (
                lo + o, struct.pack('<II', pw, ph).hex(), struct.pack('<II', nw, nh).hex(), mod, pname, pw, ph, nw, nh))
            n += 1
    assert n == 36, n
    if CONSTS.get((num, shift)):
        L += ['', '# H-808-res-fbsmem: FBSERV memory limits']
    for a, v, nv, what in CONSTS.get((num, shift), []):
        assert struct.unpack_from('<I', core, a - base)[0] == v, hex(a)
        L.append('0x%08x  %s  %s   # %s %d MB -> %d MB  [H-808-res-fbsmem]' % (
            a, struct.pack('<I', v).hex(), struct.pack('<I', nv).hex(), what, v >> 20, nv >> 20))
    L += ['', '# H-808-res-fonts: Avkon font metrics (CdlFontInst_qhd_touch, 10283389.dll): every height x%d/%d'
          % (num, 1 << shift)]
    for k in range(FONT_RECORDS):
        a = FONT_TABLE + 24 * k
        fid, cat, hgt, wgt, pos, flag = struct.unpack_from('<6I', core, a - base)
        assert cat <= 5 and 0 < hgt < 200 and wgt <= 1 and pos <= 1, (k, hex(a))
        L.append('0x%08x  %s  %s   # font id 0x%x category %d height %d -> %d  [H-808-res-fonts]' % (
            a + 8, struct.pack('<I', hgt).hex(), struct.pack('<I', scaled(hgt, num, shift)).hex(), fid, cat, hgt,
            scaled(hgt, num, shift)))
    sc = assemble(num, shift)
    L += ['', '# H-808-res-layoutscale: every decoded scalable layout line x%d/%d at run time (tools/res808/layoutscale.s).'
          % (num, 1 << shift),
          '# The two MirrorValues helpers of AknLayout2scalable.dll become tail calls "movs r1,#isText;',
          '# ldr r2,[pc,#0]; bx r2; .word 0x80310001" (both sit at 2 mod 4, so the literal follows bx).']
    for addr, t, kind in HOOKS:
        new = struct.pack('<HHHI', 0x2100 | t, 0x4a00, 0x4710, SCALER_AT | 1)
        L.append('0x%08x  %s  %s   # AknLayout2scalable.dll MirrorValues(%s line) -> scale  [H-808-res-layoutscale]'
                 % (addr, core[addr - base:addr - base + len(new)].hex(), new.hex(), kind))
    L.append('# scale (layoutscale.s NUM=%d SHIFT=%d, %d bytes) at 0x%08x in the free ROM gap: [[rom.blobs]] %s'
             % (num, shift, len(sc), SCALER_AT, SCALER_BUILT))
    core_files = {f['path'].lower(): f for f in json.load(open(ps['core_json']))['files']}
    dfp = core_files['sys/bin/dfpaeabi.dll']['image']
    i2d = struct.unpack_from('<I', core, dfp['expdir'] - base + 4 * (I2D_ORD - 1))[0]
    fmul = struct.unpack_from('<I', core, dfp['expdir'] - base + 4 * (FMUL_ORD - 1))[0]
    i2f = struct.unpack_from('<I', core, dfp['expdir'] - base + 4 * (I2F_ORD - 1))[0]
    qc, qsym = assemble_qml(num, shift, i2d, fmul, i2f)
    assert QML_AT >= SCALER_AT + len(sc)
    L += ['', '# H-808-res-qml: Qt Quick views at native density (tools/res808/qmlscale.s, %d bytes at 0x%08x in the free'
          % (len(qc), QML_AT),
          '# ROM gap: [[rom.blobs]] %s; reached from the patched QtDeclarative.dll, symbianplugin_1_1_3.dll and' % QML_BLOB,
          '# inputlib.dll that this overlay puts into ROFS)']
    open(os.path.join(out, pf), 'w').write('\n'.join(L) + '\n')

    T = '''# Generated by tools/res808/gen.py {name} {num} {shift} -- do not edit.
# EXPERIMENT ({date}, docs/research/808-resolution-experiments.md): the stock 808 firmware {fw} with a {w}x{h} screen
# (x{f}; landscape {h}x{w}) and Avkon's layout scaled at run time. Same firmware files as the stock firmware; its own
# device id, so its own build dir. Drop the folder to remove it. Not a phone anyone uses.
extends = "{fw}"

[device]
id = "nokia-808-{name}"
model = "808 PureView (EXPERIMENT: {w}x{h} screen)"
aliases = []
notes = "Resolution experiment: stock {fw} at {w}x{h} (docs/research/808-resolution-experiments.md)."

[board.display]
width = {w}
height = {h}
line_pitch = {pitch}                         # {w} x 4 bytes
panel_rows = {h}

[gl]
# H-808-res-gpumem: the graphics memory budget our EGL reports (EGL_NOK_resource_profiling, src/syvg), scaled with the
# screen area from the model's 128 MB so GOOM keeps the GPU path: at x3 the home screen idles at ~82 MB and peaks at
# ~111 MB of the old 128 MB, so GOOM (goomconfig.xml low_ram_threshold 3637 KB) sends EAlfEnableLowMemoryState and ALF
# drops to software rendering (Pixel 3a session, 2026-11-28; docs/devices/nokia-808-rm807/frame-uploads.md)
gpu_memory_mb = {gpumem}

[rom]
code_patches = ["code-patches.txt", "{pf}"]   # the model's H-fmradio-none + this experiment's patches
# the layout scaler and the Qt Quick helper, assembled by tools/res808/gen.py into the build dir (free ROM gap)
blobs = [{{ at = "0x{sat:08x}", built = "{sbuilt}", hack = "H-808-res-layoutscale" }},
         {{ at = "0x{qat:08x}", built = "{qbuilt}", hack = "H-808-res-qml" }}]
# (lists of unnamed tables replace the parent's: the model's swipolicy patch is repeated)
[[rom.rofs_patches]]
image = 1
path = "system/data/swipolicy.ini"
old = "AllowUnsigned = false"
new = "AllowUnsigned = true "
encoding = "latin-1"
hack = "H-808-allow-unsigned"

# H-808-res-wsini: the window server's screen modes (TWIPs kept: the same 4" panel at a higher DPI); the comment
# line at the end of the block absorbs the length difference
[[rom.rofs_patches]]
image = 1
path = "system/data/Wsini.ini"
old = {wold}
new = {wnew}
hack = "H-808-res-wsini"

{heaps}
# (lists of unnamed tables replace the parent's: the model's rofs_replace entries are repeated first)
{basereplace}
# H-808-res-vkb: the QML virtual keyboard under H-808-res-qml's transform: its KeypadContainer QML (the height it
# publishes for apps x K) and inputlib's window shape (x K) (tools/res808/gen.py writes the images into the build dir:
# firmware-derived, never committed)
[[rom.rofs_replace]]
image = 1
path = "{vkbdll}"
built = "{vkbbuilt}"
hack = "H-808-res-vkb"

[[rom.rofs_replace]]
image = 1
path = "{qinput}"
built = "{qinputbuilt}"
hack = "H-808-res-vkb"

# H-808-res-qml: QtDeclarative.dll and the Qt Quick Components plugin with trampolines into tools/res808/qmlscale.s
# (written into the build dir like the keyboard)
[[rom.rofs_replace]]
image = 1
path = "{qdecl}"
built = "{qdeclbuilt}"
hack = "H-808-res-qml"

[[rom.rofs_replace]]
image = 1
path = "{qplug}"
built = "{qplugbuilt}"
hack = "H-808-res-qml"

{widget}
{xnlayout}
# the pack sizes only, no run-time scaling (the stock layout in the top-left corner):
# tools/device.py build nokia-808-{name} --variant noscale
[rom.variants.noscale]
omit_patches = ["H-808-res-layoutscale"]
'''
    import datetime
    xnl = xuikon_layouts(ps)
    xnlayout = ('# H-808-res-xnlayout: the home-screen widgets\' compiled Xuikon layouts (%d files) with their px values x%g:\n'
                '# tools/res808/gen.py writes them into the build dir at their ROFS paths (firmware-derived, never committed)\n'
                '[[rom.rofs_replace]]\nbuilt_tree = "%s"\nhack = "H-808-res-xnlayout"\n'
                % (len(xnl), num / (1 << shift), XN_LAYOUT_BUILT))
    open(os.path.join(out, 'firmware.toml'), 'w').write(T.format(xnlayout=xnlayout, sat=SCALER_AT, sbuilt=SCALER_BUILT,
        qat=QML_AT, qbuilt=QML_BLOB, 
        name=name, num=num, shift=shift, fw=FW, w=w, h=h, f=('%g' % (num / (1 << shift))), pitch=w * 4, pf=pf, gpumem=(128 * num * num) >> (2 * shift), vkbdll=VKB_DLL, vkbbuilt=VKB_BUILT, qdecl=QML_DECL, qdeclbuilt=QML_BUILT[QML_DECL], qplug=QML_PLUGIN, qplugbuilt=QML_BUILT[QML_PLUGIN], qinput=QML_INPUT, qinputbuilt=QML_BUILT[QML_INPUT], widget='''# H-808-res-hsdots: Xuikon's layout engine with the home screen's page-dot rect x%g (tools/res808/qmlscale.s
# xndots; written into the build dir like the Qt DLLs)
[[rom.rofs_replace]]
image = 1
path = "%s"
built = "%s"
hack = "H-808-res-hsdots"
''' % (num / (1 << shift), XN_DLL, QML_BUILT[XN_DLL]), basereplace=''.join(
            BASE_NOTES.get(r.get('hack'), '') * (r is [x for x in device.get(prof, 'rom.rofs_replace', [])
                                                      if x.get('hack') == r.get('hack')][0]) +
            '[[rom.rofs_replace]]\n' + ''.join('%s = %s\n' % (k, json.dumps(v)) for k, v in r.items()) + '\n'
            for r in device.get(prof, 'rom.rofs_replace', [])),
        wold=toml_str(wold), wnew=toml_str(wnew), heaps=''.join(
            '''# H-808-res-heap: %s's maximum heap raised to %d MB (E32 header iHeapSizeMax + iHeaderCrc, bytes 0x14..0x44)
[[rom.rofs_patches]]
image = %d
path = "sys/bin/%s"
old = "%s"
new = "%s"
encoding = "hex"
hack = "H-808-res-heap"

''' % (exe, mb, img, exe, ho.hex(), hn.hex()) for img, exe, mb, ho, hn in heaps), date=datetime.date.today().isoformat()))
    # the scaled keyboard into this overlay's build dir (a rofs_replace source; the overlay's own paths)
    vprof = device.load('nokia-808-%s' % name)
    device.link_firmware(vprof)
    vdir = device.paths(vprof)['dir']
    dst = os.path.join(vdir, VKB_BUILT)
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    open(dst, 'wb').write(vkb_patch(rofs_raw(ps, VKB_DLL), num, shift))
    for mod, patches in qml_code_patches(qsym).items():
        dst = os.path.join(vdir, QML_BUILT[mod])
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        open(dst, 'wb').write(e32_code_patch(rofs_raw(ps, mod), patches))
    for rel, code in ((SCALER_BUILT, sc), (QML_BLOB, qc)):
        dst = os.path.join(vdir, rel)
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        open(dst, 'wb').write(code)
    xtop = os.path.join(vdir, XN_LAYOUT_BUILT)
    if os.path.isdir(xtop):
        shutil.rmtree(xtop)             # built_tree replaces every file in it: nothing stale
    nv = 0
    for _, pth, data in xnl:
        dst = os.path.join(vdir, XN_LAYOUT_BUILT, pth.lower())
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        new, k = xuikon_scale(data, num, shift)
        open(dst, 'wb').write(new)
        nv += k
    print('%s: %dx%d, %d pack sizes, scaler %d bytes, %d widget layouts (%d px values) -> %s' % (
        name, w, h, n, len(sc), len(xnl), nv, os.path.relpath(out, ROOT)))


if __name__ == '__main__':
    main()
