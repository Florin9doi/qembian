#!/usr/bin/env python3
"""Build a SLICE of a ROFS module as a patched copy of the original E32 image (docs/recovered.md "Slices of large modules").

  tools/recovered/slicelink.py MODULE [--device ID] [--out DIR]       (also: tools/recovered/build.py MODULE, when the
                                                                        module.toml has a [slice] table)

The rest of the module stays the firmware's own code. The recovered functions are compiled with the module's flags,
linked at a fixed address behind the original code section, and appended to it:
  - every recovered function's ORIGINAL entry (its first instruction, address from the `// @ 0xADDR` comment above the
    function) becomes `B ours`: the original's vtables, export directory, callbacks and callers all reach our code
    without being touched (the vtables of the classes the objects define are the original's, ours are dropped);
  - our calls back into the module's own code are plain calls to the original addresses (symbols from def/symbols.txt,
    FUN_xxxxxxxx / export_N names, the headers' `// 0xADDR` comments, vtable slots of the original's vtables);
  - our calls into other DLLs go through a veneer that loads the ORIGINAL's import slot (the word the loader fills with
    the target) or, for XIP DLLs, the ROM export's address;
  - relocations: every absolute word of our code that points into the image gets a code relocation entry; references to
    the module's writable static data (gHuiStatic) get a data relocation entry;
  - exceptions: the original's exception index is copied behind ours into one table (prel31 entries rebased), the
    exception descriptor is updated, so drtaeabi unwinds through both.
Output: <device build dir>/recovered/<stem>-slice/<target> (an uncompressed E32 image), report.json, map.txt.
"""
import argparse, collections, glob, json, os, re, struct, subprocess, sys, tomllib

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, 'tools'))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import e32patch as P  # noqa: E402
import build as B  # noqa: E402
import dso_ordinals  # noqa: E402

GCC = B.GCC
RecoveredError = B.RecoveredError
ARM_ABS = (2, 38, 41, 23)          # R_ARM_ABS32, TARGET1, TARGET2 (--target1-abs --target2=abs): absolute words
KNOWN_REL = set(ARM_ABS) | {3, 10, 28, 29, 30, 42, 0, 96, 1, 40}   # REL32, CALL/JUMP24/PC24/PLT32, PREL31, NONE, ...


def run(cmd, **kw):
    return B.run(cmd, **kw)


def nm(path, *flags):
    return B.nm(path, *flags)


def demangle(syms):
    syms = list(syms)
    if not syms:
        return {}
    out = subprocess.run([GCC + 'c++filt'] + syms, capture_output=True, text=True, check=True).stdout.splitlines()
    return dict(zip(syms, out))


def key_of(dem):
    """'non-virtual thunk to X::f(int)' / 'X::f(int) const' -> 'X::f'"""
    dem = re.sub(r'^(?:non-virtual|virtual) thunk to ', '', dem)
    return dem.split('(')[0].strip()


# ---------------------------------------------------------------- original image facts

class Original:
    def __init__(self, data, sdk_lib):
        self.e32 = P.E32(data)
        e = self.e32
        self.base = e.h['codebase']
        self.size = len(e.code)
        self.sdk_lib = sdk_lib
        self._slots = None

    def word(self, a):
        return self.e32.word(a)

    def export_addr(self, n):
        e = self.e32
        off = e.h['expdiroff'] - e.h['codeoff']
        if not 1 <= n <= e.h['expdircount']:
            raise RecoveredError('export %d: the original has %d' % (n, e.h['expdircount']))
        return struct.unpack_from('<I', e.code, off + 4 * (n - 1))[0] & ~1

    def import_slots(self):
        """{(dll stem, symbol): slot address} of the original's imports (the word at that address holds the target
        after loading); names from the SDK import libraries (tools/dso_ordinals.py)"""
        if self._slots is not None:
            return self._slots
        e = self.e32
        lib = {n.lower(): n for n in os.listdir(self.sdk_lib)}
        out = {}
        self.import_dlls = []
        for nm_, offs in e.import_list:
            dll = re.sub(r'[\[{][0-9a-fA-F]+[\]}]', '', nm_)
            stem = os.path.splitext(dll.lower())[0]
            self.import_dlls.append(stem + '.dll')
            k = stem + '.dso'
            # every name of an ordinal (C1/C2 constructors, D1/D2 destructors share one: dso_ordinals keeps one only)
            byord = {}
            if k in lib:
                for name_, (o_, _isdata) in B.dso_symbols(os.path.join(self.sdk_lib, lib[k])).items():
                    byord.setdefault(o_, []).append(name_)
            for coff in offs:
                w = struct.unpack_from('<I', e.code, coff)[0]
                for n in byord.get(w & 0xffff, []):
                    out.setdefault((stem, n), self.base + coff)
        self._slots = out
        return out

    def primary_slots(self, v):
        """number of primary slots of the vtable at v (slot 0): up to the secondary vtable's offset-to-top word (a small
        negative number followed by that vtable's typeinfo pointer); None when the class has no secondary vtable
        right behind"""
        for i in range(2, 120):
            w = self.word(v + 4 * i)
            if w >= 0xffffff00 and self.base <= self.word(v + 4 * i + 4) < self.base + self.size \
                    and self.word(v + 4 * i - 4) != 0xffffffff:
                return i
        return None

    def find_vtables(self, classes):
        """{class: address of slot 0 (the vptr value)} by the RTTI name strings (build/recovered/<m>/REPAIR.md):
        name string "<len><Class>\\0" -> typeinfo (name pointer at +4) -> the word that points at the typeinfo is
        vtable[-1]; the primary vtable is the lowest one whose offset-to-top (vtable[-2]) is 0. Only 4-aligned words
        are looked at; words are the link-time (relocated at codebase) values."""
        code = bytes(self.e32.code)
        words = struct.unpack_from('<%dI' % (len(code) // 4), code, 0)
        where = collections.defaultdict(list)
        for i, w in enumerate(words):
            where[w].append(self.base + 4 * i)
        out = {}
        for c in classes:
            nm_ = ('%d%s\0' % (len(c), c)).encode()
            i = code.find(nm_)
            while i >= 0 and (i == 0 or code[i - 1] != 0 or True):
                name_addr = self.base + i
                best = None
                for a in where.get(name_addr, []):      # a = typeinfo + 4
                    ti = a - 4
                    for w in where.get(ti, []):         # vtable[-1]
                        v = w + 4
                        if v - 8 >= self.base and self.word(v - 8) == 0:
                            best = v if best is None else min(best, v)
                if best:
                    out[c] = best
                    break
                i = code.find(nm_, i + 1)
        return out


# ---------------------------------------------------------------- symbols

def read_symbols_file(path):
    """def/symbols.txt: `NAME  0xADDR` (a function of the original), `NAME  data 0xADDR` (original writable/static
    data), `Class  vtable 0xADDR` (the original's primary vtable, when the RTTI scan cannot find it). NAME is a
    mangled symbol or a demangled `Class::Method`. '#' comments."""
    t = {}
    if path and os.path.exists(path):
        for ln in open(path):
            f = ln.split('#', 1)[0].split()
            if len(f) == 2:
                t[f[0]] = ('func', int(f[1], 0))
            elif len(f) == 3 and f[1] in ('data', 'vtable'):
                t[f[0]] = (f[1], int(f[2], 0))
            elif f:
                raise RecoveredError('%s: bad line %r' % (path, ln))
    return t


COMMENT_ADDR = re.compile(r'(?:export \d+,\s*)?(?:\(?see )?0x([0-9a-fA-F]+)')


def header_addrs(mdir):
    """{function name: address} from `Name(...);  // 0xADDR` declarations in the module's headers (the statement's own
    trailing comment: a declaration may span lines; names are the identifier before the first parenthesis)"""
    out = {}
    for d in ('inc', 'src'):
        for f in sorted(glob.glob(os.path.join(mdir, d, '*.h'))):
            buf = ''
            for ln in open(f, errors='replace'):
                code, _, cm = ln.partition('//')
                if re.match(r'\s*#', code) or '{' in code or '}' in code:
                    buf = ''
                    continue
                buf += ' ' + code
                if ';' in code:
                    m = re.match(r'^[^()]*?(\w+)\s*\(', buf.strip())
                    a = COMMENT_ADDR.match(cm.strip())
                    if m and a:
                        out.setdefault(m.group(1), int(a.group(1), 16))
                    buf = ''
    return out


def vtable_layouts(mdir, gdir, gen, bspec):
    """{class: [entry names by slot]} from g++ -fdump-lang-class of the module header: slot = (offset - 8) / 4"""
    hdr = os.path.join(mdir, 'inc', bspec.get('header', os.path.basename(mdir) + '.h'))
    tmp = os.path.join(gen, 'vt')
    os.makedirs(tmp, exist_ok=True)
    src = os.path.join(tmp, 'vt.cpp')
    open(src, 'w').write('#include "%s"\n' % hdr)
    fl = [f for f in B.compile_flags({}, bspec, gdir, gen, []) if f != '-c']
    subprocess.run([GCC + 'g++'] + fl + ['-fsyntax-only', '-fdump-lang-class', '-o', os.devnull, src],
                   capture_output=True, text=True, cwd=tmp)
    dump = glob.glob(os.path.join(tmp, '*.class'))
    if not dump:
        return {}
    cur, out = None, {}
    for ln in open(dump[0], errors='replace'):
        m = re.match(r'^Vtable for (\S+)\s*$', ln)
        if m:
            cur = m.group(1)
            out[cur] = {}
            continue
        m = re.match(r'^(\d+)\s+(.*)$', ln)
        if cur and m:
            off = int(m.group(1))
            if off >= 8:
                out[cur][(off - 8) // 4] = m.group(2).split('))')[-1].strip()
        elif cur and not ln.strip():
            cur = None
    return out


def rank_rom_symbols(modules, import_dlls):
    """{symbol: (module, address)} of the ROM exports. The DLLs the original imports from come first (a name can be
    exported by several modules: ekern.exe has its own RPointerArrayBase constructors, kernel-side; bug 2026-12-02: the
    first module in the index won and our private block's array was never initialised); other DLLs next, executables
    (the kernel) only as a last resort."""
    rank = {n.lower(): i for i, n in enumerate(import_dlls)}
    out = {}
    for m in sorted(modules, key=lambda m: (rank.get(m['name'].lower(), 1000 + m['name'].lower().endswith('.exe')))):
        for ex in m['exports']:
            out.setdefault(ex[2], (m['name'], ex[1]))
    return out


class Resolver:
    def __init__(self, orig, rom_syms, header, manual, vtables, layouts, slots):
        self.orig, self.rom, self.header, self.manual = orig, rom_syms, header, manual
        self.vtables, self.layouts, self.slots = vtables, layouts, slots
        self.why = {}

    def slot_by_method(self, key):
        cls, _, meth = key.rpartition('::')
        lay = self.layouts.get(cls)
        v = self.vtables.get(cls)
        if lay is None or v is None:
            return None
        for i, n in lay.items():
            if n == key or (meth.startswith('~') and n.startswith('~') and False):
                w = self.orig.word(v + 4 * i)
                return w & ~1
        return None

    @staticmethod
    def rom_kind(sym):
        # vtables, typeinfo and typeinfo names are data exports ([inferred] from the Itanium names: the symbol index
        # does not say): the symbol is the ROM address itself, not a veneer
        return 'romdata' if sym.startswith(('_ZTV', '_ZTI', '_ZTS')) else 'rom'

    def resolve(self, sym, dem):
        """-> (kind, value, why): kind 'abs' (address inside the image: symbol = value), 'slot' (veneer through the
        original's import slot at value), 'rom' (veneer to the ROM address value), 'romdata' (symbol = ROM address),
        'data' (symbol = original data address)"""
        key = key_of(dem)
        for k in (sym, key):
            if k in self.manual:
                kind, v = self.manual[k]
                return ('data' if kind == 'data' else 'abs', v, 'symbols.txt')
        m = re.match(r'^(?:_Z\d+)?FUN_([0-9a-f]{8})', sym)
        if m:
            return 'abs', int(m.group(1), 16), 'FUN_ name'
        m = re.match(r'^_Z\d+Ord([0-9a-f]+)', sym)
        if m:
            n = int(m.group(1)) if m.group(1).isdigit() else None
            if n is not None and n <= self.orig.e32.h['expdircount']:     # [inferred] OrdN = export ordinal N
                return 'abs', self.orig.export_addr(n), 'OrdN = export ordinal'
            return 'abs', int(m.group(1), 16), 'Ord<hex address>'
        m = re.match(r'^_Z\d+export_(\d+)', sym) or re.match(r'^export_(\d+)$', sym)
        if m:
            n = int(m.group(1))
            if n > self.orig.e32.h['expdircount']:     # [inferred] export_44178: a worker's slip for FUN_00044178
                return 'abs', int(m.group(1), 16), 'export_<hex address> (above the export count)'
            return 'abs', self.orig.export_addr(n), 'export ordinal'
        plain = re.sub(r'\(.*$', '', dem)
        m = re.match(r'^imp_(\w+?)_(_Z\w+)$', sym)
        if m:
            sym2 = m.group(2)
            r = self.slots.get((m.group(1).lower(), sym2))
            if r:
                return 'slot', r, 'import slot (imp_ name)'
            if sym2 in self.rom:
                return self.rom_kind(sym2), self.rom[sym2][1], 'ROM export (imp_ name)'
        if sym.startswith(('_ZTV', '_ZTI', '_ZTS')) and sym in self.rom:
            # a data export of an XIP DLL (typeinfo, vtables of the C++ runtime): the ROM address itself, never an import
            # slot veneer (bug 2026-12-02: __class_type_info's vtable was a veneer, so catch matching ran code)
            return 'romdata', self.rom[sym][1], 'ROM data export of %s' % self.rom[sym][0]
        if plain in self.header:
            return 'abs', self.header[plain], 'header comment'
        for (dll, name), a in self.slots.items():
            if name == sym:
                return 'slot', a, 'import slot %s' % dll
        if sym in self.rom:
            return self.rom_kind(sym), self.rom[sym][1], 'ROM export of %s' % self.rom[sym][0]
        a = self.slot_by_method(key)
        if a:
            return 'abs', a, 'vtable slot of the original'
        m = re.match(r'^_ZTV\d+(\w+)$', sym)
        if m:
            c = dem.replace('vtable for ', '')
            if c in self.vtables:
                return 'data', self.vtables[c] - 8, 'original vtable (RTTI scan)'
        return None


def nm_defined_vtables(objs):
    out = {}
    for o in objs:
        for a, t, n in nm(o, '--defined-only'):
            if n.startswith('_ZTV') and t in 'RrVvDd':
                out.setdefault(n, []).append(o)
    return out


# ---------------------------------------------------------------- ELF readers (32-bit LE)

def elf_sections(path):
    d = open(path, 'rb').read()
    shoff, = struct.unpack_from('<I', d, 0x20)
    shentsize, shnum, shstrndx = struct.unpack_from('<HHH', d, 0x2E)
    secs = []
    for i in range(shnum):
        n, ty, fl, addr, off, size, link, info, al, es = struct.unpack_from('<10I', d, shoff + i * shentsize)
        secs.append(dict(i=i, nameoff=n, type=ty, flags=fl, addr=addr, off=off, size=size, link=link, info=info, entsize=es))
    sh = secs[shstrndx]
    for s in secs:
        o = sh['off'] + s['nameoff']
        s['name'] = d[o:d.index(b'\0', o)].decode()
    return d, secs


def elf_relocs(path):
    """[(address of the relocated word, type, value of the symbol, section name)] of every SHT_REL section of an
    --emit-relocs output whose target section is allocated (the symbol table of each REL section is its sh_link)"""
    d, secs = elf_sections(path)
    out = []
    symcache = {}
    symtab = next((x for x in secs if x['type'] == 2), None)      # .symtab: the authoritative values

    def names_values(st):
        strtab = secs[st['link']]
        out = []
        for i in range(st['size'] // 16):
            nm_, val = struct.unpack_from('<II', d, st['off'] + 16 * i)
            o = strtab['off'] + nm_
            out.append((d[o:d.index(b'\0', o)].decode(errors='replace'), val))
        return out
    full = {n: v for n, v in names_values(symtab)} if symtab else {}

    def symval(link, idx):
        if link not in symcache:
            symcache[link] = names_values(secs[link])
        if idx >= len(symcache[link]):
            return 0
        n, v = symcache[link][idx]
        # .dynsym keeps 0 for symbols the linker script assigned (absolute): take the .symtab value by name
        return full.get(n, v) if n and secs[link]['type'] == 11 else v
    for s in secs:
        if s['type'] != 9:       # SHT_REL
            continue
        dyn = secs[s['link']]['type'] == 11
        if not dyn and (s['info'] >= len(secs) or not secs[s['info']]['flags'] & 2):   # target SHF_ALLOC
            continue
        for off in range(s['off'], s['off'] + s['size'], 8):
            r_off, r_info = struct.unpack_from('<II', d, off)
            if dyn:
                # the dynamic relocation tables have no target section (sh_info 0, one table per input section):
                # the section is the allocated one the address falls into
                tg = next((x['name'] for x in secs if x['flags'] & 2 and x['type'] in (1, 8, 0x70000001)
                           and x['addr'] <= r_off < x['addr'] + x['size']), '?')
            else:
                tg = secs[s['info']]['name']
            out.append((r_off, r_info & 0xff, symval(s['link'], r_info >> 8), tg, dyn))
    return out


def resolve_absolute_words(elf, blob, base, keep):
    """ld 2.29's Symbian target links like a shared object: an absolute word against a global symbol (an ABS32
    dynamic relocation) is left with only its addend in place, a word against a symbol of the image became a
    R_ARM_RELATIVE (in place already final). Apply the first kind: word = symbol value + addend. Returns the count."""
    n = 0
    done = set()
    for r_off, ty, val, secname, dyn in elf_relocs(elf):
        if not dyn or ty != 2 or r_off in done or secname not in keep:
            continue
        done.add(r_off)
        i = r_off - base
        w = struct.unpack_from('<I', blob, i)[0]
        struct.pack_into('<I', blob, i, (val + w) & 0xffffffff)
        n += 1
    return n


# ---------------------------------------------------------------- the build

def parse_functions(mdir, srcs):
    """[(address, source file, line)] of the `// @ 0xADDR` comments that open a function in the merged sources"""
    out = []
    pat = re.compile(r'^\s*//\s*@\s*0x([0-9a-fA-F]+)\b')
    for s in srcs:
        for i, ln in enumerate(open(s, errors='replace'), 1):
            m = pat.match(ln)
            if m and not re.search(r'\bruntime\b', ln):
                # `runtime` = a compiler-generated original (deleting destructor, this-adjusting thunk of a secondary
                # vtable): its recovered counterpart takes the primary `this`, the original entry must keep running
                # the original thunk (which reaches the redirected primary function)
                out.append((int(m.group(1), 16), os.path.basename(s), i))
    return out


def function_symbols(elf):
    """[(address, size, mangled name)] of the function symbols the objects define (nm -S)"""
    out = []
    for ln in run([GCC + 'nm', '-S', '--defined-only', elf]).splitlines():
        f = ln.split()
        if len(f) == 4 and f[2] in 'TtWw':
            out.append((int(f[0], 16), int(f[1], 16), f[3]))
    return out


def build_slice(module, dev=None, out_dir=None, quiet=False):
    import device as devmodel
    prof = devmodel.load(dev)
    ps = devmodel.paths(prof)
    mdir = os.path.abspath(os.path.join(ROOT, 'src', 'recovered', module))
    gdir = os.path.join(mdir, 'group')
    spec_all = tomllib.load(open(os.path.join(gdir, 'module.toml'), 'rb'))
    spec, bspec, sl = spec_all['module'], spec_all.get('build', {}), spec_all['slice']
    target = spec['target']
    stem = os.path.splitext(target)[0]
    sdk = B.SDKS[spec.get('sdk', 'symbian3')]
    sdk_lib = os.path.join(sdk, 'release', 'armv5', 'lib')
    data = B.rofs_file(ps, spec.get('rofs_path', 'sys/bin/' + target))
    orig = Original(data, sdk_lib)
    e = orig.e32
    B.check_facts(spec, B.e32_facts(data))
    out = out_dir or os.path.join(ps['dir'], 'recovered', stem.lower() + '-slice')
    gen = os.path.join(out, 'gen')
    os.makedirs(gen, exist_ok=True)

    # 1. compile (-g1: line tables, to tie each function to its `// @ 0xADDR` comment)
    srcs = sorted(sum((glob.glob(os.path.normpath(os.path.join(gdir, s))) for s in bspec.get('sources', ['../src/*.cpp'])), []))
    cflags = B.compile_flags(spec, bspec, gdir, gen, srcs) + ['-g1', '-gdwarf-4']   # binutils 2.29 reads DWARF up to 4
    objs = []
    for s in srcs:
        o = os.path.join(gen, os.path.splitext(os.path.basename(s))[0] + '.o')
        if not os.path.exists(o) or os.path.getmtime(o) < max(os.path.getmtime(s), *(os.path.getmtime(h) for h in
                glob.glob(os.path.join(mdir, 'inc', '*.h')) + glob.glob(os.path.join(mdir, 'src', '*.h')))):
            run([GCC + 'g++'] + cflags + ['-o', o, s])
        objs.append(o)

    # 2. facts about the original
    manual = read_symbols_file(os.path.normpath(os.path.join(gdir, sl.get('symbols', '../def/symbols.txt'))))
    header = header_addrs(mdir)
    layouts = vtable_layouts(mdir, gdir, gen, bspec)
    defined_vt = nm_defined_vtables(objs)
    classes = sorted({re.sub(r'^_ZTV\d+', '', n) for n in defined_vt} | {c for c in layouts})
    cls_names = {}
    dm = demangle(list(defined_vt))
    for n, d_ in dm.items():
        cls_names[d_.replace('vtable for ', '')] = n
    vtables = orig.find_vtables(sorted(set(layouts) | set(cls_names)))
    for k, (kind, v) in manual.items():
        if kind == 'vtable':
            vtables[k] = v
    slots = orig.import_slots()
    orig.import_slots()
    rom_syms = rank_rom_symbols(json.load(open(ps['symindex']))['modules'], orig.import_dlls)
    res = Resolver(orig, rom_syms, header, manual, vtables, layouts, slots)

    # 3. resolve the undefined symbols; libsupc++/libgcc (static, as the SDK builds do) fill what no DLL provides;
    #    members they pull in bring new undefined symbols: iterate to a fixpoint
    libs_static = [os.path.normpath(os.path.join(os.path.dirname(GCC[:-1]), '..', 'arm-none-symbianelf', 'lib', 'libsupc++.a')),
                   run([GCC + 'gcc', '-march=armv5t', '-mfloat-abi=soft', '-print-libgcc-file-name']).strip()]
    extra_abs, vt_drop = {}, {}
    for n in defined_vt:
        c = demangle([n])[n].replace('vtable for ', '')
        if c in vtables:
            vt_drop[n] = c
            extra_abs[n] = vtables[c] - 8
    datasyms = {n: v for n, (k, v) in manual.items() if k == 'data'}
    for o_ in objs:
        for a_, t_, n_ in nm(o_, '--defined-only'):
            if t_ in 'Bb' and n_ in datasyms:
                extra_abs[n_] = datasyms[n_]
    # our definitions of those symbols are weakened (the original's address, from the stubs object, wins) and their
    # sections are left out of the image
    wdir = os.path.join(gen, 'w')
    os.makedirs(wdir, exist_ok=True)
    wk_objs, secnames = [], set()
    for o_ in objs:
        w_ = os.path.join(wdir, os.path.basename(o_))
        run([GCC + 'objcopy'] + ['--weaken-symbol=' + n for n in extra_abs] + [o_, w_])
        wk_objs.append(w_)
        secnames |= set(re.findall(r'\]\s+(\S+)\s+(?:PROGBITS|NOBITS)', run([GCC + 'readelf', '-S', '-W', o_])))
    drop_secs = sorted(sec for n in extra_abs for sec in ('.rodata.' + n, '.data.rel.ro.' + n, '.data.' + n, '.bss.' + n)
                       if sec in secnames)
    # the dso-first rule of the SDK builds: a symbol a DLL provides (ROM export, original import slot, original
    # code) is resolved to it; the archives' members are pulled in only for what remains, and their own undefined
    # symbols go through the same rule
    arindex = {}
    for ar in libs_static:
        for ln in run([GCC + 'nm', '-A', '--defined-only', ar]).splitlines():
            m = re.match(r'^(.*?):([^:]+):[0-9a-f]+ ([A-Za-z]) (\S+)$', ln)
            if m and m.group(3) in 'TtRrDdBbVWwSs':
                arindex.setdefault(m.group(4), (ar, m.group(2)))
    resolved = {}                 # symbol -> (kind, value, why)
    members = {}                  # (archive, member) -> extracted .o
    inputs = list(wk_objs)
    skip = set(extra_abs)
    for it in range(60):
        defined, undef_all, weak_undef = set(), set(), set()
        for o in inputs:
            for _a, t, n in nm(o):
                if t == 'w':
                    weak_undef.add(n)
                elif t == 'U':
                    undef_all.add(n)
                elif t not in 'Uwv':
                    defined.add(n)
        pending = sorted((undef_all | weak_undef) - defined - set(resolved) - skip)
        if not pending:
            break
        dem = demangle(pending)
        added = False
        for u in pending:
            if u in weak_undef and u not in undef_all and not res.resolve(u, dem[u]):
                continue                      # an optional (weak) reference nothing provides: stays 0
            r = res.resolve(u, dem[u])
            if r:
                resolved[u] = r
                added = True
            elif u in arindex and arindex[u] not in members:
                ar, mem = arindex[u]
                d = os.path.join(gen, 'ar')
                os.makedirs(d, exist_ok=True)
                o = os.path.join(d, os.path.basename(ar) + '.' + mem)
                with open(o, 'wb') as fh:
                    fh.write(subprocess.run([GCC + 'ar', 'p', ar, mem], capture_output=True, check=True).stdout)
                members[arindex[u]] = o
                inputs.append(o)
                added = True
        if not added:
            break
        stubs_o = os.path.join(gen, 'stubs.o')
        provide = write_stubs(os.path.join(gen, 'stubs.S'), resolved, extra_abs, stubs_o)
        if stubs_o not in inputs:
            inputs.insert(0, stubs_o)
    stubs_o = os.path.join(gen, 'stubs.o')
    defined, undef_all = set(), set()
    for o in inputs:
        for _a, t, n in nm(o):
            if t == 'U':
                undef_all.add(n)
            elif t not in 'Uwv':
                defined.add(n)
    final_undef = sorted(n for n in undef_all - defined - set(resolved) - skip if not n.startswith('__slot_'))
    if final_undef:
        txt = demangle(final_undef)
        raise RecoveredError('%d undefined symbols not resolved (def/symbols.txt):\n  ' % len(final_undef)
                             + '\n  '.join('%s  %s' % (n, txt[n]) for n in final_undef))
    # 4. link at the address behind the original code, with room in front of our exception index for the original's
    codebase = orig.base
    slice_base = orig.e32.layout()
    exidx_orig = orig.e32.exidx()
    gap = 8 * len(exidx_orig)
    lds = os.path.join(gen, 'slice.ld')
    discard = ' '.join('*(%s)' % sct for sct in drop_secs)
    # the static initialiser of an object whose global we replace by the original's (gHuiStatic: zero-filled bss in the
    # original, the C++ constructor of THuiStaticData only zero-initialises) is not run: it would re-construct the
    # ORIGINAL's global at load time [inferred: all members are plain data or RFile, whose constructor writes 0]
    for o_ in objs:
        if any(n_ in datasyms for _a, t_, n_ in nm(o_, '--defined-only') if t_ in 'Bb'):
            discard += ' *%s(.init_array*)' % os.path.basename(o_)
    keep_secs = ('.text', '.rodata', '.ARM.extab', '.exidx_orig', '.ARM.exidx')
    extra_inputs = []

    def link(shift, tag):
        """link the objects at slice_base + shift, every in-image absolute symbol (original code/data, import slots,
        original vtables) shifted by the same amount: (elf path, blob bytes, section table)"""
        prov = write_stubs(os.path.join(gen, 'stubs.S'), resolved, extra_abs, stubs_o, shift)
        open(lds, 'w').write(prov + """/* Generated by tools/recovered/slicelink.py: the recovered slice appended to the original code section */

SECTIONS
{
\t. = SLICE_BASE;
\t/DISCARD/ : { %s *(.comment) *(.note*) *(.ARM.attributes) *(.gnu.attributes) *(.eh_frame*) }
\t.text : { *(.text .text.*) *(.glue_7t) *(.glue_7) *(.vfp11_veneer) *(.v4_bx) }
\t.rodata : ALIGN(4) { *(.rodata .rodata.* .constdata .constdata.*) *(.data.rel.ro .data.rel.ro.*) }
\t.ARM.extab : ALIGN(4) { *(.ARM.extab* .gnu.linkonce.armextab.*) }
\t.exidx_orig : ALIGN(8) { PROVIDE(__exidx_orig = .); . += %d; }
\t.ARM.exidx : { PROVIDE(__exidx_ours = .); *(.ARM.exidx* .gnu.linkonce.armexidx.*) PROVIDE(__exidx_end = .); }
\t.slice_data : { *(.data .data.* .init_array* .fini_array* .ctors* .bss .bss.* COMMON) }
}
""" % (discard, gap))
        elf_ = os.path.join(gen, 'slice%s.elf' % tag)
        run([GCC + 'ld', '-nostdlib', '--target1-abs', '--target2=abs', '--emit-relocs', '-T', lds,
             '--entry', '0', '--defsym', 'SLICE_BASE=0x%x' % (slice_base + shift),
             '-Map', os.path.join(out, 'slice%s.map' % tag), '-o', elf_] + inputs + extra_inputs)
        d_, secs_ = elf_sections(elf_)
        by_ = {x['name']: x for x in secs_}
        if by_.get('.slice_data', {}).get('size'):
            raise RecoveredError('the slice has writable/initialised data or static initialisers (%d bytes): not supported'
                                 % by_['.slice_data']['size'])
        top_ = max(x['addr'] + x['size'] for x in secs_ if x['flags'] & 2 and x['name'] in keep_secs)
        blob_ = bytearray(top_ - slice_base - shift)
        for x in secs_:
            if x['flags'] & 2 and x['type'] == 1 and x['name'] in keep_secs:
                blob_[x['addr'] - slice_base - shift:x['addr'] - slice_base - shift + x['size']] = d_[x['off']:x['off'] + x['size']]
        resolve_absolute_words(elf_, blob_, slice_base + shift, keep_secs)
        return elf_, blob_, by_, top_

    # 6. entry redirects: each recovered function's original entry branches to ours. First link (nothing extra)
    #    only to read the function symbols; the final link follows with the r0-keeping trampolines appended.
    pre_elf = link(0, '-pre')[0]
    fsyms = function_symbols(pre_elf)
    comments = parse_functions(mdir, srcs)
    names = {}
    ft = os.path.normpath(os.path.join(gdir, sl.get('functions', '../functions.tsv')))
    if os.path.exists(ft):
        for ln_ in list(open(ft))[1:]:
            f_ = ln_.rstrip('\n').split('\t')
            if len(f_) > 2:
                names[int(f_[0], 16)] = f_[2]
    redirects, problems, notes = map_functions(pre_elf, fsyms, comments, srcs, orig, names)
    if problems:
        raise RecoveredError('function mapping:\n  ' + '\n  '.join(problems[:40]))
    # vtable consistency (tools/recovered/vtable_check.py spirit): a recovered virtual method that sits in the original's
    # vtable must be at the slot our header gives it, i.e. the original vtable word there is the function's own address
    vt_bad = []
    vok = set()
    vp = os.path.normpath(os.path.join(gdir, sl.get('vtable_ok', '../def/vtable-ok.txt')))
    if os.path.exists(vp):
        vok = {ln_.split('#', 1)[0].strip() for ln_ in open(vp) if ln_.split('#', 1)[0].strip()}
    dm_ = demangle([n_ for _a, _o, n_ in redirects])
    for a_, _o, n_ in redirects:
        k_ = key_of(dm_[n_])
        cls_ = k_.rpartition('::')[0]
        lay_, v_ = layouts.get(cls_), vtables.get(cls_)
        if not lay_ or not v_ or k_ in vok or n_.startswith(('_ZThn', '_ZTv', '.LTHUNK')):
            continue
        slots_ = [(i_, orig.word(v_ + 4 * i_) & ~1) for i_, nm_ in lay_.items() if nm_ == k_]
        if not slots_ or k_.split('::')[-1].startswith('~'):
            continue
        ok_ = False
        for i_, w_ in slots_:
            if not orig.base <= w_ < orig.base + orig.size:
                ok_ = True            # not code: past the original's primary table (secondary vtables, offset-to-top)
            elif w_ == a_:
                ok_ = True
            else:
                # the original's slot may hold a this-adjusting thunk (`sub r0, r0, #n` ; `b target`) of the function
                w0, w1 = orig.word(w_), orig.word(w_ + 4)
                if w0 >> 20 == 0xE24 and (w0 >> 12) & 0xf == 0 and w1 >> 24 == 0xEA:
                    d_ = w1 & 0xffffff
                    d_ -= (1 << 24) if d_ & 0x800000 else 0
                    ok_ = ok_ or (w_ + 4 + 8 + 4 * d_) == a_
        if not ok_:
            vt_bad.append('%s: slot(s) %s of the original %s vtable (0x%x) hold %s, the function is 0x%x'
                          % (k_, [i_ for i_, _w in slots_], cls_, v_, ['0x%x' % w_ for _i, w_ in slots_], a_))
    if vt_bad and not os.environ.get('SLICE_ALLOW_VTABLE_MISMATCH'):
        raise RecoveredError('recovered virtual methods at the wrong vtable slot:\n  ' + '\n  '.join(vt_bad[:40]))
    # classes with a secondary base: the compiler stores secondary vptrs computed from OUR primary slot count; where it
    # differs from the original's an object our code constructs gets a wrong vptr (CHuiEffectable, CHuiCanvasWsPainter
    # were such: their constructors/factories now store the original's vtables by hand). Reported, not fatal.
    layout_warn = []
    for c_, v_ in sorted(vtables.items()):
        lay_ = layouts.get(c_)
        if not lay_ or c_ not in vt_drop.values():
            continue
        ours_ = next((i_ for i_ in sorted(lay_) if i_ >= 2 and lay_[i_].lstrip('-').isdigit() and int(lay_[i_]) < 0), None)
        orig_ = orig.primary_slots(v_)
        if ours_ is not None and orig_ is not None and ours_ != orig_:
            layout_warn.append('%s: %d primary slots in our header, %d in the original (secondary vptr differs by %d bytes)'
                               % (c_, ours_, orig_, 4 * (orig_ - ours_)))
    # original functions that never write r0 (leaf, no calls) hand r0 back to the caller: a caller may use it (ARM
    # constructors return this, export_98 chains export_108's result). Our function is `void` or returns something
    # else, so the entry gets a trampoline that keeps the original r0: push {r0,lr}; bl ours; pop {r0,pc}.
    # def/r0-kept.txt (tools/recovered/r0scan.py): addresses of such originals.
    kept = set()
    kp = os.path.normpath(os.path.join(gdir, sl.get('r0_kept', '../def/r0-kept.txt')))
    if os.path.exists(kp):
        for ln_ in open(kp):
            ln_ = ln_.split('#', 1)[0].strip()
            if ln_:
                kept.add(int(ln_.split()[0], 0))
    tr = [(a_, n_) for a_, _o, n_ in redirects if a_ in kept]
    if tr:
        tsrc = os.path.join(gen, 'tramps.S')
        with open(tsrc, 'w') as fh:
            fh.write('@ Generated by tools/recovered/slicelink.py: r0-keeping trampolines\n\t.text\n\t.arm\n')
            for _a, n_ in tr:
                fh.write('\t.global __r0keep_%s\n\t.type __r0keep_%s, %%function\n\t.align 2\n__r0keep_%s:\n'
                         '\tpush\t{r0, lr}\n\tbl\t%s\n\tpop\t{r0, pc}\n\t.size __r0keep_%s, 12\n' % (n_, n_, n_, n_, n_))
        run([GCC + 'as', '-march=armv5t', '-o', os.path.join(gen, 'tramps.o'), tsrc])
        extra_inputs.append(os.path.join(gen, 'tramps.o'))
    elf, blob, byname, top = link(0, '')
    exidx_new_at = byname['.exidx_orig']['addr']
    exidx_end = byname['.ARM.exidx']['addr'] + byname['.ARM.exidx']['size']
    newcode_end = top

    fsyms_final = {n_: a_ for a_, _s, n_ in function_symbols(elf)}
    trset = {a_ for a_, _n in tr}
    redirects = [(a_, fsyms_final['__r0keep_' + n_ if a_ in trset else n_], n_) for a_, _o, n_ in redirects]
    # 5. relocations. The oracle: link again with everything in-image shifted by DELTA; a word that differs holds an
    #    absolute in-image address (it must differ by exactly DELTA) and needs a relocation entry. PC-relative words
    #    (branches, prel31) are the same in both links. ld's own --emit-relocs records are cross-checked, not trusted
    #    (ld 2.29 lists some sites twice, as ABS32 and RELATIVE, and none for words it folds).
    delta = 0x01000000
    _elf2, blob2, _by2, _top2 = link(delta, '-shifted')
    if len(blob2) != len(blob):
        raise RecoveredError('the shifted link has another size')
    dbase, dsize = e.h['database'], e.h['bss'] + e.h['datasize']
    relocs, types = [], collections.Counter()
    for i in range(0, len(blob), 4):
        a_ = struct.unpack_from('<I', blob, i)[0]
        b_ = struct.unpack_from('<I', blob2, i)[0]
        if a_ == b_:
            continue
        if (b_ - a_) & 0xffffffff != delta:
            raise RecoveredError('word at 0x%x differs between the two links by 0x%x, not by the shift: a relative word '
                                 'that is not position independent' % (slice_base + i, (b_ - a_) & 0xffffffff))
        if codebase <= a_ <= newcode_end:
            relocs.append((slice_base + i, P.KText))
        elif dbase <= a_ < dbase + max(dsize, 1):
            relocs.append((slice_base + i, P.KData))
        else:
            raise RecoveredError('absolute word 0x%08x at 0x%x is neither in the code nor in the data of the image' % (a_, slice_base + i))
    emitted = set()
    for r_off, ty, _v, secname, _dyn in elf_relocs(elf):
        types[ty] += 1
        if ty not in KNOWN_REL:
            raise RecoveredError('relocation type %d at 0x%x (%s) needs a runtime fix-up this tool does not do' % (ty, r_off, secname))
        if ty in ARM_ABS:
            emitted.add(r_off)
    missing = {r for r, _t in relocs} - emitted
    if missing:
        raise RecoveredError('%d words differ between the links but have no ld relocation record (first 0x%x)' % (len(missing), min(missing)))
    # bisecting a difference: SLICE_ONLY=0xa,0xb-0xc / SLICE_SKIP=... (original entry addresses or ranges) keep or drop
    # redirects (the appended code stays; the dropped entries keep the firmware's own code)
    def spans(v):
        out = []
        for part in filter(None, (v or '').split(',')):
            lo, _, hi = part.partition('-')
            out.append((int(lo, 0), int(hi or lo, 0)))
        return out
    only, skip = spans(os.environ.get('SLICE_ONLY')), spans(os.environ.get('SLICE_SKIP'))
    redirects = [r for r in redirects if (not only or any(a <= r[0] <= b for a, b in only))
                 and not any(a <= r[0] <= b for a, b in skip)]
    code = e.code
    for addr, ours, name in redirects:
        old = struct.unpack_from('<I', code, addr - codebase)[0]
        if old >> 28 == 0xF or addr & 3:
            raise RecoveredError('original entry 0x%x is not ARM code (first word 0x%08x)' % (addr, old))
        struct.pack_into('<I', code, addr - codebase, P.b_insn(addr, ours))
    # 7. the exception index: original entries rebased behind ours is not needed: they go in front (sorted by address)
    moved = P.rebase_exidx(exidx_orig, e.exdesc()[1][0], exidx_new_at)
    for i, (w0, w1) in enumerate(moved):
        struct.pack_into('<II', blob, exidx_new_at - slice_base + 8 * i, w0, w1)
    off, words = e.exdesc()
    struct.pack_into('<I', code, off + 0, exidx_new_at)           # exidx base   (relocated words)
    struct.pack_into('<I', code, off + 4, exidx_end)              # exidx limit
    struct.pack_into('<I', code, off + 12, newcode_end)           # RO limit
    img = e.serialize(bytes(blob), relocs)
    os.makedirs(out, exist_ok=True)
    dll = os.path.join(out, target)
    open(dll, 'wb').write(img)
    rep = {'module': target, 'device': prof['_id'], 'slice': True, 'dll': dll, 'size': len(img),
           'original_code': len(e.code), 'appended': len(blob), 'redirected': len(redirects), 'relocs': len(relocs),
           'reloc_types': dict(types), 'slice_base': '0x%x' % slice_base, 'exidx_entries_orig': len(exidx_orig),
           'resolved': {k: [v[0], hex(v[1]), v[2]] for k, v in sorted(resolved.items())},
           'vtables_original': sorted(vt_drop.values()), 'archive_members': sorted(os.path.basename(m) for m in members.values()), 'mapping_notes': notes, 'vtable_layout_warnings': layout_warn}
    json.dump(rep, open(os.path.join(out, 'report.json'), 'w'), indent=1)
    with open(os.path.join(out, 'map.txt'), 'w') as fh:
        for addr, ours, name in sorted(redirects):
            fh.write('0x%06x -> 0x%06x  %s\n' % (addr, ours, name))
    return rep


def map_functions(elf, fsyms, comments, srcs, orig, names=None):
    """[(original address, our address, symbol)] for every `// @ 0xADDR` comment that opens a function with a body in
    the sources: the function symbol whose start line (addr2line of its first instruction) is the first function
    start at or after the comment line in that file. Comments with no function after them (compiler-generated
    destructors: 'runtime') stay un-redirected."""
    cmtext = {}
    for _f in srcs:
        for _i, _ln in enumerate(open(_f, errors='replace'), 1):
            if '@ 0x' in _ln:
                cmtext[(os.path.basename(_f), _i)] = _ln
    inputs = '\n'.join('0x%x' % a for a, _s, _n in fsyms) + '\n'
    out = run([GCC + 'addr2line', '-e', elf], input=inputs) if False else subprocess.run(
        [GCC + 'addr2line', '-e', elf], input=inputs, capture_output=True, text=True, check=True).stdout.splitlines()
    starts = {}      # file -> sorted [(line, symbol address, symbol)]
    for (a, sz, n), loc in zip(fsyms, out):
        f, _, ln = loc.rpartition(':')
        ln = ln.split()[0]
        if not ln.isdigit() or ln == '0':
            continue
        starts.setdefault(os.path.basename(f), []).append((int(ln), a, n))
    problems, redirects, seen, notes = [], [], {}, []
    byfile = collections.defaultdict(list)
    for addr, f, ln in comments:
        byfile[f].append((ln, addr))
    for f, cl in byfile.items():
        fs = sorted(starts.get(f, []))
        cl.sort()
        for i, (ln, addr) in enumerate(cl):
            nxt = cl[i + 1][0] if i + 1 < len(cl) else 1 << 30
            cand = [x for x in fs if ln <= x[0] < nxt]
            # not the entry of an original function: GCC's outlined parts, deleting destructors (the original's own
            # deleting destructor stays and calls our destructor), cold parts
            cand = [x for x in cand if '.part.' not in x[2] and '.cold' not in x[2] and not re.search(r'D0E[iv]|C0E', x[2])]
            if not cand:
                continue
            # the function the original's table names (export_N, FUN_xxxxxxxx: the readable body is written behind it
            # as a wrapper with the BINARY's calling convention, e.g. a struct return as first argument) wins; else the
            # first function after the comment (by source line): wrappers, accessors and helper classes written below
            # it are ours alone. Bug 2026-12-02: CHuiGc::DisplayArea(TRect&) const was chosen for 0x1be2c, whose
            # original is `void (TRect* out, const CHuiGc* gc)` = export_1475: this and the result swapped.
            cand.sort()
            want = names.get(addr) if names else None
            if want:
                dm = demangle([x[2] for x in cand])
                named = [x for x in cand if key_of(dm[x[2]]) == want or x[2] == want]
                if named:
                    cand = named
            first = cand[0]
            cand = [x for x in cand if x[1] == first[1]] or cand[:1]
            # an override of a SECONDARY base's virtual (`MHuiEffectable slot N`, `secondary vtable slot`): the original's
            # function takes the sub-object pointer (RVCT emits a second body instead of a thunk); our member takes the
            # primary `this`, so the entry goes to GCC's adjusting thunk (_ZThn<N>_<method>), which subtracts N
            if re.search(r'MHuiEffectable slot|secondary (?:vtable )?slot', cmtext.get((f, ln), ''), re.I):
                ca = cand[0][1]
                bases = [n_ for a_, _s, n_ in fsyms if a_ == ca and not n_.startswith(('.LTHUNK', '_ZThn', '_ZTv'))]
                if bases:
                    tn = [(a_, n_) for a_, _s, n_ in fsyms if re.match(r'^_ZThn\d+_' + re.escape(bases[0][2:]) + '$', n_)]
                    if len(tn) == 1:
                        cand = [(cand[0][0], tn[0][0], tn[0][1])]
                    else:
                        problems.append('%s:%d 0x%x: a secondary-interface override has no adjusting thunk (%s)' % (f, ln, addr, bases[0]))
                        continue
                elif not cand[0][2].startswith(('.LTHUNK', '_ZThn')):
                    problems.append('%s:%d 0x%x: a secondary-interface override that is no thunk (%s)' % (f, ln, addr, cand[0][2]))
                    continue
            if addr in seen:
                # one original function written down twice (as a CHuiVisual and a CHuiCanvasVisual method, say):
                # the first one (by file, line) takes the entry; the second is ours alone
                notes.append('0x%x also written as %s (kept %s)' % (addr, cand[0][2], seen[addr][1]))
                continue
            seen[addr] = (cand[0][1], cand[0][2])
            redirects.append((addr, cand[0][1], cand[0][2]))
    # second chance by name: a comment whose function the line table placed elsewhere (a constructor whose first
    # instructions come from member initialisers is attributed to the class declaration): the function table's name
    # (functions.tsv) is a plain symbol (export_N, FUN_xxxxxxxx) or `Class::Method` of the demangled symbols
    if names:
        dem = demangle([n for _a, _s, n in fsyms])
        bykey = collections.defaultdict(list)
        for a, _s, n in fsyms:
            if '.part.' in n or '.cold' in n or re.search(r'D0E[iv]|C0E', n):
                continue
            bykey[key_of(dem[n])].append((a, n))
        done = {r[0] for r in redirects}
        for addr, f, ln in comments:
            if addr in done or addr not in names:
                continue
            nm_ = re.sub(r'\s*\(.*$', '', names[addr]).strip()
            cand = bykey.get(nm_, [])
            addrs = sorted({a for a, _n in cand})
            if len(addrs) == 1:
                redirects.append((addr, addrs[0], cand[0][1]))
                done.add(addr)
    return redirects, problems, notes



def write_stubs(path, resolved, extra_abs, out_o, shift=0):
    """veneers (assembled to out_o) for functions of other DLLs, and the absolute symbols (returned as linker-script
    PROVIDE lines: ld 2.29 crashes on `.set` absolute symbols in an object, and PROVIDE has the weak semantics wanted:
    an archive member that defines the symbol itself wins, as in the SDK builds where DLL imports come first and the
    static archives last):
      slot  a veneer that jumps through the ORIGINAL's import slot (the word the loader fills with the target)
      rom   a veneer to a ROM address (XIP DLL export; data exports are plain absolute symbols)
      abs   the address of code or data inside the original image (calls are PC-relative branches to it, words are
            absolute and get a relocation entry)"""
    lines = ['@ Generated by tools/recovered/slicelink.py: veneers to other DLLs\n\t.text\n\t.arm\n']
    prov = []
    for sym, (kind, v, why) in sorted(resolved.items()):
        if kind == 'slot':
            # the slot address is an address inside the image: a symbol, so the final link keeps a relocation record
            lines.append('\t.global %s\n\t.type %s, %%function\n\t.align 2\n%s:\n\tldr\tip, 1f\n\tldr\tpc, [ip]\n'
                         '1:\t.word\t__slot_%s\t@ %s\n' % (sym, sym, sym, sym, why))
            prov.append('PROVIDE(__slot_%s = 0x%x);' % (sym, v + shift))
        elif kind == 'rom':
            lines.append('\t.global %s\n\t.type %s, %%function\n\t.align 2\n%s:\n\tldr\tpc, [pc, #-4]\n'
                         '\t.word\t0x%08x\t@ %s\n' % (sym, sym, sym, v, why))
        else:
            prov.append('PROVIDE(%s = 0x%x);' % (sym, v + (0 if kind == 'romdata' else shift)))
    for sym, v in sorted(extra_abs.items()):
        prov.append('%s = 0x%x;' % (sym, v + shift))      # a plain assignment: overrides our own (weakened) definition
    open(path, 'w').write(''.join(lines))
    run([GCC + 'as', '-march=armv5t', '-o', out_o, path])
    return '\n'.join(prov) + '\n'
