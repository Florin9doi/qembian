#!/usr/bin/env python3
"""The mask ROM of the OMAP2420's DSP (Nokia N800, N810), as far as the phones' DSP programs use it.

  dsp_rom.py --bb5 [OUT.bin]          the BB5 phones' ROM, from the images in eka1/
  dsp_rom.py NAND.img OUT.bin         NAND.img: an N800's with OS 2006 or 2007 (eka1/tools/n800_flash.py)

The MP3 and AMR decoders of the N800's OS 2008 and of both N810 systems read their tables from the ROM inside the DSP
(data words 7F8000h-7FFFFFh, visible while ST3_MPNMC is 0), which no flash file has.  Their symbol tables name each table
and its address; the decoders of OS 2006 and 2007 have the same tables, under the same names, in their own data
[V every distance between two tables is the same in both].  This puts those at the ROM's addresses.
Not in the older programs: 13 tables of the AMR encoder; without them recorded sound is almost silent.  encoder() takes
them from the Motorola A1000 and the Nokia 6708, whose AMR encoders have the same tables in their own data.

The OMAP1610 / OMAP1710 of the BB5 phones (Nokia 6630, 6680, N70, N72, N90) has the same ROM, with the video and AAC tables in
front [V the N90's MP3 decoder uses the N800's MP3 addresses; the video tables end at the word where those begin].  Their
video encoder, video decoder and AAC decoder read it; the Nokia 7710 (OMAP1510) has the same three programs with the
tables in their own data.  bb5() puts those in too (H-rm1-dsp-rom).

OUT.bin: 64 KB, little endian words, from DSP byte address FF0000h.  It holds firmware data: never commit it.
Untrusted input: run with python3 -I.
"""
import ctypes
import os
import pathlib
import re
import struct
import sys
import zlib

ROOT = pathlib.Path(__file__).resolve().parents[2]
OUT = ROOT / 'build/ngage/omap2420-dsp-rom.bin'
OUT_BB5 = ROOT / 'build/ngage/bb5-dsp-rom.bin'
SOURCE_7710 = ROOT / 'eka1/rm12/core/ROM.bin'
SOURCE_A1000 = ROOT / 'eka1/a1000/ROM.bin'
SOURCE_6708 = ROOT / 'eka1/n6708/ROM.bin'
SOURCES = [ROOT / 'eka1/n800_2006/nand.img', ROOT / 'eka1/n800_2007/nand.img']
# word offset from 7F8000h [V the symbols of avs_kernel.out, OS 2008; the same in all three programs]
PREFIX = {'M': '_MP3_TNI_', 'A': 'AS0_TIF_r_', 'r': 'r_'}
TABLES = """
    M:MADSYNTHESISWINDOW=2572 M:D_CHEN_DCT_TABLE=2972 M:WINDOW=2a30 M:AS12=2b50 M:AS36=2b5c M:DINV=2b80
    M:DINVLONG=2b98 M:INVERSEDERIVTABLE=2ba4 M:CUBEROOTPOLY=2bdc M:QEXPTABLE=2be0 M:DQFRACTIONTABLE=2c60
    M:QSHIFTTABLE=2d60 M:Q12thsTable=2d70 M:FOURTH_ROOT_TABLE=2d80 M:TWELTHROOTTABLE=2d88 M:PRETAB=2dba
    M:H0=2dd2 M:H1=2dd4 M:H2=2ddc M:H3=2dee M:H5=2e00 M:H6=2e20 M:H7=2e40 M:H8=2e88 M:H9=2ed0 M:H10=2f18
    M:H11=2f98 M:H12=3018 M:H13=3098 M:H15=3298 M:H16=3498 M:H24=3698 M:HA=3898 M:HB=38b8 M:H_CUE_0=38d8
    M:H_CUE_1=3918 M:H_CUE_2=3958 M:H_CUE_3=3998 M:H_CUE_5=39d8 M:H_CUE_6=3a18 M:H_CUE_7=3a58 M:H_CUE_8=3a98
    M:H_CUE_9=3ad8 M:H_CUE_10=3b18 M:H_CUE_11=3b58 M:H_CUE_12=3b98 M:H_CUE_13=3bd8 M:H_CUE_15=3c18
    M:H_CUE_16=3c58 M:H_CUE_24=3c98 M:H_CUE_A=3cd8 M:H_CUE_B=3d18 M:T_LINBITS=3d58 M:sfbtable=3d78 M:SLEN=3d80
    M:sfBandIndex=3da0 M:NR_OF_SFB_BLOCK=3eed M:MPEG2MAXSF=3f35 M:ISTAB_R=3f3c M:ISTAB_L=3f4a M:MPEG2_ITAB=3f58
    M:S_FREQ=3f98 M:NEWBITRATE=3fb0 M:XALIASCA=3fe0 A:dico1_lsf_MR122=4400 A:dico2_lsf_MR122=4600
    A:dico3_lsf_MR122=4a00 A:dico4_lsf_MR122=4e00 A:dico5_lsf_MR122=5200 A:dico1_lsf=5300 A:dico2_lsf=5600
    A:dico3_lsf=5c00 A:mr515_3_lsf=6400 A:mr795_1_lsf=6600 A:window_200_40=6c00 r:window_232_8=6cf0
    r:window_160_80=6de0 r:corrwght=6ed0 r:dgray=6fcc r:lsp_old=6fd4 r:dhf_mask=6fde r:pdown=7017
    r:pdown_AMR=701e r:f_gamma3=7025 r:f_gamma4=702f r:f_gamma3_is641=7039 r:f_gamma4_is641=7043 r:cdown=704d
    r:cdown_AMR=7054 r:interp_factor=705b r:notch_filt_b=7073 r:notch_filt_a=7076 r:past_qua_en=7079
    r:past_qua_en_MR122=707d r:dhf_MR122=7081 r:dhf_MR102=70ba r:dhf_MR795=70e1 r:dhf_MR74=70f8 r:dhf_MR67=710b
    r:dhf_MR59=711e r:dhf_MR515=7131 r:dhf_MR475=7144 r:bitno_MR475=7155 r:bitno_MR515=7166 r:bitno_MR59=7179
    r:bitno_MR67=718c r:bitno_MR74=719f r:bitno_MR795=71b2 r:bitno_MR102=71c9 r:bitno_MR122=71f0
    r:bitno_MRDTX=7229 r:ph_imp_low_MR795=722e r:ph_imp_low=7256 r:ph_imp_mid=727e r:lsf_hist_mean_scale=72a6
    r:dtx_log_en_adjust=72b0 r:lag_hl=72ba r:grid=72ce r:f_gamma1=730b r:f_gamma1_is641=7315 r:f_gamma2=731f
    r:inter_6=7329 r:ab=7342 r:track_table=7347 r:lsp_init_data=735b r:codeword_enc=7365 A:inv_sqrt=739e
    r:log2=73cf A:cos=73f0 A:pow2=7431 A:mean_lsf_MR122=7452 A:mean_lsf=745c A:pred_fac=7466 r:pred_6=7470
    A:qua_gain_pitch=74ad A:qua_code_AMR=74bd A:qua_code=751d A:pred=753d A:pred_MR122=7541 A:past_rq_init=7545
    A:table_gain_highrates=7595 A:table_gain_lowrates=7795 A:table_gain_MR475=7895 A:startpos=7c95
    A:startpos1=7ca5 A:startpos2=7ca7 A:sqrt=7cab r:slope=7cdc
"""
END = 0x8000
# without a name in the old program: file, section, offset, words [V both Alias55X functions load CDP with it]
UNNAMED = {'_MP3_TNI_XALIASCA': ('mp3.o', '.const', 0x628, 0x20)}

# the 7710's DOFF programs: table section -> (first word there, word after the last, word offset in the ROM).  The code of
# each pair of programs is the same but for these addresses; matching it gives the pairs (tools: dis55 of both) [V].
# Tables that two programs share are in the ROM once; the 7710 has them twice, equal [V, checked by bb5()].
TWINS = {
    'mp4ve_noderom': [(0x4bbc, 0x5600, 0x1b2e)],
    'mp4vd_noderom': [(0x4064, 0x40da, 0x1444), (0x40da, 0x4125, 0x1f8a), (0x4125, 0x4648, 0x14ba), (0x4648, 0x4688, 0x1fed),
                      (0x4688, 0x47d9, 0x19dd)],
    # In the order of the ROM.  An address in the code is not always a table's first word (an index that starts at 40h, 8 or
    # 0c8h, a table read from its low words down): with those allowed for, each table ends where the next begins [V].
    # The Huffman books' place is [inferred], only the list at 0a4ah points to them.
    'aac_noderom': [(0x2f98, 0x39ce, 0x0014),           # Huffman books
                    (0x39ce, 0x400e, 0x0a4a),           # their list, and more books
                    (0x4228, 0x434a, 0x108a),           # scale factor bands
                    (0x4548, 0x4550, 0x11ac), (0x45ea, 0x462a, 0x11b4), (0x4666, 0x4696, 0x11f4), (0x46b4, 0x46bc, 0x1224),
                    (0x400e, 0x4226, 0x122c),           # the FFT's exchanges
                    (0x434a, 0x4548, 0x7d1e),           # sampling rates, with pointers to the bands; square roots
                    (0x4550, 0x4578, 0x7f1c), (0x462a, 0x4662, 0x7f44), (0x4662, 0x4666, 0x7f7c)],
}

# The AMR encoder's tables, word offsets.  The A1000 has the ROM's words 72BAh..739Dh in one piece: lag_hl, grid, f_gamma1,
# f_gamma1_is641, f_gamma2, inter_6, ab, track_table, lsp_init_data, codeword_enc [V the order and the lengths are those of
# the symbols above; the 6630's encoder reads ab as a1 a2 b0 b1 b2 and f_gamma1 for the 12.2 and 10.2 kbit/s modes].
# The 6708 has the three windows one behind the other, in another order [V its 200_40 is the ROM's], and corrwght, whose
# 252nd word is only padding [V the encoder starts at word 250 and at 266, going down].
ENC_AT, ENC_END = 0x72ba, 0x739e
ENC_LAG = (32728, 11904, 32619, 17280, 32438, 30720)
ENC_LSP_AT, ENC_LSP = 0x735b, (30000, 26000, 21000, 15000, 8000, 0, -8000, -15000, -21000, -26000)
W200, W232, W160, CORR, WIN = 0x6c00, 0x6cf0, 0x6de0, 0x6ed0, 240
CORR_START, CORR_LEN = (20473, 20506, 20539, 20572, 20605), 251


def jffs2_files(nand, wanted):
    """The newest contents of the files whose names are in wanted (root file system of nand.img)."""
    m = b''.join(nand[i:i + 2048] for i in range(0, len(nand), 2112))
    inodes, names, pos = {}, {}, 0x480000               # behind kernel and initfs [V n800_flash.py]
    while (pos := m.find(b'\x85\x19', pos)) >= 0:
        if pos & 3:
            pos += 1
            continue
        _, kind, size, crc = struct.unpack_from('<HHII', m, pos)
        if zlib.crc32(m[pos:pos + 8], 0xffffffff) ^ 0xffffffff != crc:
            pos += 4
            continue
        if kind == 0xe001:
            _, ver, ino, _, n = struct.unpack_from('<IIIIB', m, pos + 12)
            name = m[pos + 40:pos + 40 + n].decode('latin1')
            if name in wanted and ino and names.get(name, (0,))[0] <= ver:
                names[name] = ver, ino
        elif kind == 0xe002:
            inodes.setdefault(struct.unpack_from('<I', m, pos + 12)[0], []).append(pos)
        pos += max(size + 3 & ~3, 4)
    return {name: jffs2_data(m, inodes.get(ino, [])) for name, (_, ino) in names.items()}


def jffs2_data(m, nodes):
    nodes = sorted((struct.unpack_from('<I', m, p + 16)[0], p) for p in nodes)
    out = bytearray(struct.unpack_from('<I', m, nodes[-1][1] + 28)[0] if nodes else 0)
    for _, p in nodes:
        off, csize, dsize, comp = struct.unpack_from('<IIIB', m, p + 44)
        d = m[p + 68:p + 68 + csize]
        if comp == 1:
            d = bytes(dsize)
        elif comp == 2:
            d = rtime(d, dsize)
        elif comp == 6:
            d = zlib.decompress(d)
        elif comp == 7:
            buf, n = ctypes.create_string_buffer(dsize), ctypes.c_size_t(dsize)
            if ctypes.CDLL('liblzo2.so.2').lzo1x_decompress_safe(d, ctypes.c_size_t(len(d)), buf, ctypes.byref(n), None):
                raise ValueError('damaged LZO data')
            d = buf.raw
        elif comp:
            raise ValueError(f'JFFS2 compression {comp}')
        d = d[:max(0, len(out) - off)]
        out[off:off + len(d)] = d
    return bytes(out)


def rtime(d, size):
    last, out = [0] * 256, bytearray()
    for i in range(0, len(d) - 1, 2):
        out.append(d[i])
        back, last[d[i]] = last[d[i]], len(out)
        for _ in range(d[i + 1]):
            out.append(out[back])
            back += 1
    return bytes(out[:size])


def coff(d):
    """TI COFF2: ({section: (address, data)}, {symbol: address}), byte addresses"""
    magic, count, _, symbols, n, opt = struct.unpack_from('<HHIiIH', d)
    if magic != 0xc2:
        raise ValueError('not a TI COFF2 file')
    strings = symbols + 18 * n

    def name(at):
        if d[at:at + 4] == bytes(4):
            at = strings + struct.unpack_from('<I', d, at + 4)[0]
            return d[at:d.index(b'\0', at)].decode('latin1')
        return d[at:at + 8].rstrip(b'\0').decode('latin1')
    sections, table = [], {}
    for i in range(count):
        at = 22 + opt + 48 * i
        _, addr, size, raw = struct.unpack_from('<IIII', d, at + 8)
        sections.append((name(at), addr, d[raw:raw + size] if raw else b''))
    i = 0
    while i < n:
        at = symbols + 18 * i
        value, section = struct.unpack_from('<Ih', d, at + 8)
        if section > 0 and sections[section - 1][2]:
            table[name(at)] = section - 1, value - sections[section - 1][1]
        i += 1 + d[at + 17]
    return sections, table


def build(nand):
    """(64 KB image, names of the tables that are missing)"""
    files = jffs2_files(nand, ('mp3.o', 'avs_kernel.out'))
    if len(files) != 2:
        raise ValueError('no DSP programs in this image')
    rom, missing = bytearray(0x10000), []
    objs = {f: coff(d) for f, d in files.items()}
    where = {}
    for sections, table in objs.values():
        where.update({n: (sections[s][2], o) for n, (s, o) in table.items()})
    for n, (f, section, o, size) in UNNAMED.items():
        where[n] = next(s[2] for s in objs[f][0] if s[0] == section)[:o + 2 * size], o
    tables = [(PREFIX[k] + n, int(a, 16)) for k, n, a in re.findall(r'(\w):(\w+)=(\w+)', TABLES)]
    for i, (n, at) in enumerate(tables):
        size = (tables[i + 1][1] if i + 1 < len(tables) else END) - at
        if n not in where:
            missing.append(n)
            continue
        data, o = where[n]
        words = data[o:o + 2 * size]                    # to the next table; the last of a section ends with it
        words = words[:len(words) & ~1]
        for w in range(0, len(words), 2):               # COFF data is big endian
            rom[2 * at + w], rom[2 * at + w + 1] = words[w + 1], words[w]
    if struct.unpack_from('<4H', rom, 2 * 0x3fb0 + 34) != (32, 40, 48, 56) or len(missing) > 20:
        raise ValueError('not the tables expected (Layer III bit rates)')
    return bytes(rom), missing


def encoder(rom, rom_a1000, rom_6708):
    """rom (64 KB) with the AMR encoder's tables; it must have the decoder's (build()'s image) already."""
    rom = bytearray(rom)

    def put(at, data):                                  # big endian words
        for w in range(0, len(data), 2):
            old, new = bytes(rom[2 * at + w:2 * at + w + 2]), bytes((data[w + 1], data[w]))
            if any(old) and old != new:
                raise ValueError('AMR encoder: word %04x differs from the ROM' % (at + w // 2))
            rom[2 * at + w:2 * at + w + 2] = new

    def find(d, words, what):
        i = d.find(struct.pack('>%dh' % len(words), *words))
        if i < 0:
            raise ValueError('AMR encoder: no %s in this image' % what)
        return i
    i = find(rom_a1000, ENC_LAG, 'lag window')
    block = rom_a1000[i:i + 2 * (ENC_END - ENC_AT)]
    if struct.unpack_from('>10h', block, 2 * (ENC_LSP_AT - ENC_AT)) != ENC_LSP:
        raise ValueError('AMR encoder: another order of the tables')
    window = struct.unpack_from('<%dh' % WIN, rom, 2 * W200)
    if not any(window):
        raise ValueError('AMR encoder: the ROM has no decoder tables')
    w = find(rom_6708, window, 'window')
    c = find(rom_6708, CORR_START, 'correlation weights')
    put(ENC_AT, block)
    put(W160, rom_6708[w + 2 * WIN:w + 4 * WIN])
    put(W232, rom_6708[w + 4 * WIN:w + 6 * WIN])
    put(CORR, rom_6708[c:c + 2 * CORR_LEN])
    return bytes(rom)


def bb5(rom_7710, base=None):
    """64 KB image for the BB5 phones: the 7710's video and AAC tables over base (build()'s image: MP3, AMR)."""
    sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
    import doff2coff
    rom, known, found = bytearray(base or 0x10000), {}, set()
    for _, prog in doff2coff.find(rom_7710):
        for s in prog['sections']:
            if s['name'] not in TWINS or s['name'] in found:
                continue
            found.add(s['name'])
            pointers = {(s['addr'] + r) // 2 for r in s['relocs']}
            for first, end, at in TWINS[s['name']]:
                o = 2 * first - s['addr']
                data = s['data'][o:o + 2 * (end - first)]
                if o < 0 or len(data) != 2 * (end - first):
                    raise ValueError('%s: another version of the program' % s['name'])
                data = bytearray(data)
                for w in pointers & set(range(first, end)):     # 32 bits, a word address: to the table's place in the ROM
                    old, = struct.unpack_from('>I', data, 2 * (w - first))
                    new = next((0x7f8000 + t + old - f for f, e, t in TWINS[s['name']] if f <= old < e), None)
                    if new is None:
                        raise ValueError('%s: pointer at %04x to %x, no table there' % (s['name'], w, old))
                    struct.pack_into('>I', data, 2 * (w - first), new)
                for w in range(end - first):            # DOFF data is big endian here
                    v = data[2 * w + 1], data[2 * w]
                    if known.setdefault(at + w, v) != v:
                        raise ValueError('%s: word %04x differs from the other program' % (s['name'], at + w))
                    rom[2 * (at + w)], rom[2 * (at + w) + 1] = v
    if found != set(TWINS):
        raise ValueError('without %s' % ' '.join(sorted(set(TWINS) - found)))
    # H.263's CBPY code: 0 -> 4 bits 0011, 15 -> 2 bits 11 [V ITU-T H.263 table 8]
    if struct.unpack_from('<16H', rom, 2 * 0x1d30)[::15] != (0x0403, 0x0203):
        raise ValueError('not the tables expected (CBPY)')
    return bytes(rom)


def stale(out, *sources):
    """out has to be made: it is not there, or older than this tool and what it is made from is still there."""
    return not out.exists() or (out.stat().st_mtime < pathlib.Path(__file__).stat().st_mtime and all(p.exists() for p in sources))


def write(out, data):
    """In one step: another phone may be starting."""
    out.parent.mkdir(parents=True, exist_ok=True)
    part = out.with_name('%s.%d' % (out.name, os.getpid()))
    part.write_bytes(data)
    part.replace(out)


def ensure_bb5():
    """OUT_BB5, made from the 7710's ROM and what ensure() has; that alone, or None, without them."""
    base = ensure()
    if stale(OUT_BB5, SOURCE_7710) or base and base.stat().st_mtime > OUT_BB5.stat().st_mtime and SOURCE_7710.exists():
        if not SOURCE_7710.exists():
            return base
        write(OUT_BB5, bb5(SOURCE_7710.read_bytes(), base and base.read_bytes()))
    return OUT_BB5


def ensure():
    """OUT, made from the first of SOURCES that is there; None without one.  With the AMR encoder's tables if the A1000
    and the 6708 are there too."""
    source = next((p for p in SOURCES if p.exists()), None)
    if stale(OUT, *([source] if source else SOURCES)):
        if not source:
            return None
        image, _ = build(source.read_bytes())
        if SOURCE_A1000.exists() and SOURCE_6708.exists():
            image = encoder(image, SOURCE_A1000.read_bytes(), SOURCE_6708.read_bytes())
        write(OUT, image)
    return OUT


if __name__ == '__main__':
    if sys.argv[1:2] == ['--bb5'] and len(sys.argv) < 4:
        older = ensure()
        image = bb5(SOURCE_7710.read_bytes(), older and older.read_bytes())
        out = pathlib.Path(sys.argv[2]) if len(sys.argv) > 2 else OUT_BB5
        out.write_bytes(image)
        sys.exit(print(out, '' if older else 'without the MP3 and AMR tables'))
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    image, absent = build(pathlib.Path(sys.argv[1]).read_bytes())
    pathlib.Path(sys.argv[2]).write_bytes(image)
    print(sys.argv[2], 'without', ' '.join(absent))
