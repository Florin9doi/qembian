#!/usr/bin/env python3
"""Build a recovered firmware module and the patches that swap it into the device's ROM.

  tools/recovered/build.py MODULE [--device ID] [--variant V] [--at ADDR]
                           [--module-dir DIR] [--def FILE] [--passthrough 1,5-9]

MODULE is a folder src/recovered/<module>/ (src/*.cpp, inc/, def/<target>U.def, group/module.toml = the mmp facts).
Two outputs from the same objects, both in <device build dir>/recovered/<module>/:
  <target>          an E32 DLL (elf2e32, exports frozen by the .def): header facts checked, usable from ROFS/C:
  <stem>.bin/.elf   the same code linked at a fixed ROM address (the profile's [[rom.recovered]] `at`, read-only:
                    no writable data), its imports turned into veneers to the ROM's exports (symindex.json)
  redirect.txt      romcompose --patches lines: every XIP import thunk of the firmware that targets export N of
                    the original module and the original's export directory word N -> our function N, so XIP
                    importers (bound at ROM build time) and ROFS importers (bound by the loader through the
                    export directory) both call our code; the original's code stays in place, unused
  report.json       what was checked and patched
tools/device.py build adds the blob and the patches for each [[rom.recovered]] entry (or a variant's `recovered`).
ROFS modules (module.toml `xip = false`): only the E32 DLL is built (no blob, no redirect): header facts (uids, SID, VID,
capability, version, export count) are checked against the original's E32 header read from the device's ROFS images;
the ROM variant adds the file to ROFS3 under the original's name ([[rom.rofs_add]], it shadows the ROFS1 original).
Refused: export count/ordinals differing from the original's, an ordinal some firmware module imports that is
neither implemented nor in `passthrough`, writable static data in a module that replaces an XIP one.
Toolchain: $GCC14 (~/gcc-builds/gcc-14.2.0), $ELF2E32, $S3SDK (Symbian^3 SDK epoc32). docs/recovered.md.
"""
import argparse, glob, json, os, re, struct, subprocess, sys, tomllib

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, 'tools'))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import impdef

GCC = os.path.join(os.path.expanduser(os.environ.get('GCC14', '~/gcc-builds/gcc-14.2.0')), 'bin', 'arm-none-symbianelf-')
ELF2E32 = os.path.expanduser(os.environ.get('ELF2E32', '~/work/elf2e32_next/elf2e32_next_release'))
SDKS = {'symbian3': os.path.expanduser(os.environ.get('S3SDK', '~/work/Nokia_Symbian3_SDK_v1.0/epoc32'))}
CAPS = ['TCB', 'CommDD', 'PowerMgmt', 'MultimediaDD', 'ReadDeviceData', 'WriteDeviceData', 'DRM', 'TrustedUI',
        'ProtServ', 'DiskAdmin', 'NetworkControl', 'AllFiles', 'SwEvent', 'NetworkServices', 'LocalServices',
        'ReadUserData', 'WriteUserData', 'Location', 'SurroundingsDD', 'UserEnvironment']
RUNTIME_LIBS = ['drtaeabi', 'scppnwdl', 'dfpaeabi']     # what every GCCE DLL links (SDK helpers)
B = 0x80000000


class RecoveredError(Exception):
    pass


# ------------------------------------------------------------------ pure checks (tests/recovered_build_test.py)
def parse_def(text):
    """EABI .def -> {ordinal: (symbol, absent)}; ordinals must be explicit and unique"""
    out = {}
    for ln in text.splitlines():
        ln = ln.split(';', 1)[0].strip()
        if not ln or ln.upper() == 'EXPORTS':
            continue
        m = re.match(r'(\S+)\s*@\s*(\d+)(.*)$', ln)
        if not m:
            raise RecoveredError('def: cannot read line %r' % ln)
        o = int(m.group(2))
        if o in out:
            raise RecoveredError('def: ordinal %d twice' % o)
        out[o] = (m.group(1), 'ABSENT' in m.group(3).upper().split())
    return out


def parse_ordinals(spec):
    """'1,5-9' -> {1,5,6,7,8,9}"""
    s = set()
    for part in filter(None, (spec or '').replace(' ', '').split(',')):
        a, _, b = part.partition('-')
        s.update(range(int(a), int(b or a) + 1))
    return s


def check_exports(defmap, orig_count, used, passthrough=()):
    """the .def must freeze exactly the original's ordinals 1..orig_count; every ordinal a firmware module imports
    must be implemented (present, not ABSENT) or explicitly left on the firmware's code (passthrough).
    Returns the ordinals to redirect."""
    if sorted(defmap) != list(range(1, len(defmap) + 1)):
        holes = sorted(set(range(1, max(defmap or [0]) + 1)) - set(defmap))
        raise RecoveredError('def: ordinals not contiguous from 1 (missing %s): mark holes ABSENT' % holes[:10])
    if len(defmap) != orig_count:
        raise RecoveredError('def has %d exports, the original module %d: ordinals must equal the original\'s'
                             % (len(defmap), orig_count))
    passthrough = set(passthrough)
    bad = sorted(o for o in passthrough if not 1 <= o <= orig_count)
    if bad:
        raise RecoveredError('passthrough ordinals outside 1..%d: %s' % (orig_count, bad))
    missing = sorted(o for o in used if (o not in defmap or defmap[o][1]) and o not in passthrough)
    if missing:
        raise RecoveredError('ordinals imported by the firmware but ABSENT in the def and not in passthrough: %s'
                             % missing)
    return sorted(o for o, (_s, absent) in defmap.items() if not absent and o not in passthrough)


def check_writable(datasize, bsssize, xip, what):
    if xip and (datasize or bsssize):
        raise RecoveredError('%s: %d bytes of writable data + %d bytes of bss, but the module replaces an XIP one '
                             '(ROM code: no writable static data; make tables const)' % (what, datasize, bsssize))


def check_facts(spec, orig):
    """the group/module.toml facts against the original's ROM image header"""
    for key, okey in (('uid2', 'uid2'), ('uid3', 'uid3'), ('vid', 'vid'), ('capability', 'cap0')):
        if key in spec and spec[key] != orig[okey]:
            raise RecoveredError('module.toml %s = 0x%x, the firmware\'s module has 0x%x' % (key, spec[key], orig[okey]))
    if 'sid' in spec and 'sid' in orig and spec['sid'] != orig['sid']:
        raise RecoveredError('module.toml sid = 0x%x, the firmware\'s module has 0x%x' % (spec['sid'], orig['sid']))
    if 'version' in spec and 'version' in orig:
        vmaj, vmin = (int(x) for x in str(spec['version']).split('.'))
        if (vmaj << 16 | vmin) != orig['version']:
            raise RecoveredError('module.toml version %s, the firmware\'s module has %d.%d'
                                 % (spec['version'], orig['version'] >> 16, orig['version'] & 0xffff))
    if spec.get('xip') and not orig.get('xip', True):
        raise RecoveredError('module.toml says xip, the firmware\'s module is not in the core ROM')


def redirect_patches(img, mods, target, new_by_ord, base=B):
    """romcompose patch lines: export directory words and XIP import thunks of `target` -> new addresses.
    mods: symindex modules (name, exports [[ord, addr, ..]], thunks {addr: value}); img: the core flat image.
    An address that several ordinals share (the original's linker folded identical functions) is sent to the
    lowest such ordinal's new function: the importer cannot tell them apart, and the original code was one."""
    t = mods[target.lower()]
    exp = {e[0]: e[1] for e in t['exports']}
    lines, notes = [], []
    by_addr = {}
    for o, a in exp.items():
        by_addr.setdefault(a, []).append(o)
    expdir = t['expdir']
    for o in sorted(new_by_ord):
        if o not in exp:
            raise RecoveredError('%s has no export %d' % (target, o))
        at = expdir + 4 * (o - 1)
        old = struct.unpack_from('<I', img, at - base)[0]
        if old != exp[o]:
            raise RecoveredError('%s export directory word %d is 0x%08x, the index says 0x%08x' % (target, o, old, exp[o]))
        lines.append('%08x  %s  %s   # %s export %d -> recovered' % (at, struct.pack('<I', old).hex(),
                                                                    struct.pack('<I', new_by_ord[o]).hex(), target, o))
    nthunk = 0
    for m in sorted(mods.values(), key=lambda m: m['name'].lower()):
        if m['name'].lower() == target.lower():
            continue
        for k, v in sorted(m['thunks'].items(), key=lambda kv: int(kv[0])):
            ords = sorted(by_addr.get(v, []))
            if not ords:
                continue
            red = [o for o in ords if o in new_by_ord]
            if not red:
                continue
            if len(red) != len(ords):
                raise RecoveredError('%s: thunk 0x%x targets 0x%08x, shared by ordinals %s of which only %s are '
                                     'recovered: recover all or none' % (m['name'], int(k), v, ords, red))
            if len(set(new_by_ord[o] for o in red)) > 1:
                notes.append('%s thunk 0x%x: ordinals %s share one original address; sent to ordinal %d'
                             % (m['name'], int(k), ords, red[0]))
            at = int(k) + 4                          # the literal after "ldr pc,[pc,#-4]"
            old = struct.unpack_from('<I', img, at - base)[0]
            if old != v:
                raise RecoveredError('%s thunk literal 0x%08x is 0x%08x, the index says 0x%08x' % (m['name'], at, old, v))
            lines.append('%08x  %s  %s   # %s: %s ord %d -> recovered' % (
                at, struct.pack('<I', old).hex(), struct.pack('<I', new_by_ord[red[0]]).hex(), m['name'], target, red[0]))
            nthunk += 1
    return lines, nthunk, notes


def e32_header(path):
    """the fields we check of an uncompressed E32ImageHeader"""
    d = open(path, 'rb').read(0x7c)
    if d[16:20] != b'EPOC':
        raise RecoveredError('%s: not an E32 image' % path)
    u = struct.unpack_from('<III', d, 0)
    f = lambda off: struct.unpack_from('<I', d, off)[0]
    return {'uid1': u[0], 'uid2': u[1], 'uid3': u[2], 'compression': f(0x1c), 'codesize': f(0x30),
            'datasize': f(0x34), 'bsssize': f(0x44), 'expcount': f(0x5c)}


def cap_names(mask):
    if mask & 0xFFFFF == 0xFFFFE:
        return 'All-TCB'
    names = [n for i, n in enumerate(CAPS) if mask >> i & 1]
    return '+'.join(names) or 'None'


def dso_symbols(path):
    """{name: (ordinal, is_data)} of an import library (.dso: ELF, each symbol's value points at its ordinal)"""
    d = open(path, 'rb').read()
    shoff, = struct.unpack_from('<I', d, 0x20)
    shentsize, shnum = struct.unpack_from('<HH', d, 0x2E)
    secs = [struct.unpack_from('<IIIIIIIIII', d, shoff + i * shentsize) for i in range(shnum)]
    out = {}
    for s in secs:
        if s[1] != 11:      # SHT_DYNSYM
            continue
        strtab = secs[s[6]]
        for off in range(s[4], s[4] + s[5], 16):
            st_name, st_value, _sz, st_info, _o, st_shndx = struct.unpack_from('<IIIBBH', d, off)
            if st_shndx == 0 or st_shndx >= len(secs):
                continue
            name = d[strtab[4] + st_name:d.index(b'\0', strtab[4] + st_name)].decode()
            tgt = secs[st_shndx]
            ordinal, = struct.unpack_from('<I', d, tgt[4] + (st_value - tgt[3]))
            out[name] = (ordinal, (st_info & 0xf) == 1)
    return out


INCLUDE_RE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]', re.M)


def case_shim(files, dirs, shim):
    """Symbian sources spell headers in any case (Windows); on Linux the SDK's are lower case. Follow the
    #includes from `files` through `dirs` and link each name found only case-insensitively into `shim`
    under the spelling asked for. Returns the number of links."""
    lower = {}
    for d in dirs:
        for dp, _dn, fn in os.walk(d):
            for f in fn:
                rel = os.path.relpath(os.path.join(dp, f), d)
                lower.setdefault(rel.lower(), os.path.join(dp, f))
    os.makedirs(shim, exist_ok=True)
    todo, seen, n = list(files), set(), 0
    while todo:
        f = todo.pop()
        if f in seen or not os.path.isfile(f):
            continue
        seen.add(f)
        with open(f, errors='replace') as fh:
            names = INCLUDE_RE.findall(fh.read())
        for name in names:
            name = name.replace('\\', '/')
            local = os.path.join(os.path.dirname(f), name)
            exact = local if os.path.isfile(local) else next(
                (os.path.join(d, name) for d in dirs if os.path.isfile(os.path.join(d, name))), None)
            if exact:
                todo.append(exact)
                continue
            real = lower.get(name.lower())
            if real:
                link = os.path.join(shim, name)
                os.makedirs(os.path.dirname(link), exist_ok=True)
                if not os.path.lexists(link):
                    os.symlink(real, link)
                    n += 1
                todo.append(real)
    return n


# ------------------------------------------------------------------ build
def rofs_file(ps, path):
    """the bytes of a file of the device's ROFS images (tools/recovered/prep.py reads them the same way)"""
    import rofs
    for rimg in (ps['rofs'] if isinstance(ps['rofs'], list) else ps['rofs'].split()):
        data = open(rimg, 'rb').read()
        rb, ents = rofs.files(data)
        hit = [(o - rb, s) for o, s, p in ents if p.lower() == path.lower()]
        if hit and 0 <= hit[0][0] < len(data):
            return data[hit[0][0]:hit[0][0] + hit[0][1]]
    raise RecoveredError('%s is in none of the ROFS images %s' % (path, ps['rofs']))


def e32_facts(d):
    """the header facts of an E32 image's first 0x90 bytes (the part that is never compressed), in the key names of
    core.json's `image` records: uid1-3, SID, VID, cap0, module version, export count, flags, CPU/priority word"""
    if len(d) < 0x90 or d[16:20] != b'EPOC':
        raise RecoveredError('not an E32 image')
    f = lambda off: struct.unpack_from('<I', d, off)[0]
    return {'uid1': f(0), 'uid2': f(4), 'uid3': f(8), 'version': f(0x18), 'compression': f(0x1c), 'flags': f(0x2c),
            'expcount': f(0x5c), 'priority_cpu': f(0x78), 'sid': f(0x80), 'vid': f(0x84), 'cap0': f(0x88),
            'cap1': f(0x8c)}


def check_built(spec, got, orig):
    """the rebuilt E32 header against the original's: every fact that decides how the loader treats the file"""
    bad = []
    for k in ('uid1', 'uid2', 'uid3', 'sid', 'vid', 'cap0', 'cap1', 'expcount', 'priority_cpu'):
        if got[k] != orig[k]:
            bad.append('%s: built 0x%x, original 0x%x' % (k, got[k], orig[k]))
    if got['version'] != orig['version']:
        bad.append('module version: built 0x%08x, original 0x%08x' % (got['version'], orig['version']))
    if bad:
        raise RecoveredError('the rebuilt DLL differs from the original in header facts:\n  ' + '\n  '.join(bad))


def run(cmd, **kw):
    r = subprocess.run(cmd, capture_output=True, text=True, **kw)
    if r.returncode:
        raise RecoveredError('%s failed (%d):\n%s%s' % (os.path.basename(cmd[0]), r.returncode, r.stdout[-3000:], r.stderr[-3000:]))
    return r.stdout


def section_sizes(elf):
    out = {}
    for ln in run([GCC + 'size', '-A', elf]).splitlines():
        p = ln.split()
        if len(p) >= 2 and p[0].startswith('.') and p[1].isdigit():
            out[p[0]] = int(p[1])
    return out


def writable_sizes(secs):
    data = sum(v for k, v in secs.items() if k.startswith('.data') or k in ('.init_array', '.fini_array'))
    bss = sum(v for k, v in secs.items() if k.startswith('.bss') or k == 'COMMON')
    return data, bss


def nm(path, *flags):
    rows = []
    for ln in run([GCC + 'nm'] + list(flags) + [path]).splitlines():
        p = ln.split()
        if len(p) == 3:
            rows.append((int(p[0], 16), p[1], p[2]))
        elif len(p) == 2:
            rows.append((None, p[0], p[1]))
    return rows


def clean_def(defp, gen):
    """elf2e32 refuses a .def with comment lines before EXPORTS ('Bad input deffile'): hand it a copy without
    comments, so the module's .def can carry its documentation"""
    out = os.path.join(gen, 'definput.def')
    lines = [l.split(';', 1)[0].rstrip() for l in open(defp)]
    open(out, 'w').write('\n'.join(l for l in lines if l.strip()) + '\n')
    return out


def compile_flags(spec, bspec, gdir, gen, srcs):
    """the g++ flags of a recovered module (also used by tools/recovered/gaps.py for -fsyntax-only)"""
    sdk = SDKS[spec.get('sdk', 'symbian3')]
    os.makedirs(gen, exist_ok=True)
    fixed = os.path.join(gen, 'gcce_fixed.h')
    open(fixed, 'w').write(open(os.path.join(sdk, 'include', 'gcce', 'gcce.h')).read().replace('"../symcpp.h"', '<symcpp.h>'))
    inc = [os.path.normpath(os.path.join(gdir, i)) for i in bspec.get('includes', ['../inc'])]
    sysinc = [os.path.join(sdk, 'include', p) for p in ('', 'variant', 'gcce', 'mw', 'platform', 'platform/mw',
                                                         'app', 'platform/app', 'stdapis')]
    cflags = ['-c', '-march=armv5t', '-marm', '-mthumb-interwork', '-mfloat-abi=soft', '-O2', '-std=gnu++98',
              '-nostdinc', '-fexceptions' if bspec.get('exceptions') else '-fno-exceptions', '-fno-rtti', '-fno-threadsafe-statics', '-fshort-wchar',
              '-fno-strict-aliasing', '-fno-builtin', '-fno-common', '-ffunction-sections', '-fdata-sections',
              ] + ([] if bspec.get('exceptions') else ['-fno-unwind-tables', '-fno-asynchronous-unwind-tables']) + [
              '-Wno-attributes', '-Wno-narrowing', '-Wno-return-local-addr', '-Wno-deprecated',
              '-D__SYMBIAN32__', '-D__EPOC32__', '-D__MARM__', '-D__MARM_ARMV5__', '-D__EABI__', '-D__GCCE__',
              '-D__DLL__', '-D_UNICODE', '-D__SUPPORT_CPP_EXCEPTIONS__', '-DNDEBUG', '-D_UREL', '-DSYMBIAN_ENABLE_SPLIT_HEADERS',
              '-D__PRODUCT_INCLUDE__="%s"' % os.path.join(sdk, 'include', 'variant', 'symbian_os.hrh'),
              '-include', fixed] + ['-D' + d for d in bspec.get('defines', [])] + list(bspec.get('flags', []))
    shim = os.path.join(gen, 'caseshim')
    case_shim(srcs + [fixed], inc + sysinc, shim)
    cflags += ['-I' + i for i in inc] + ['-I' + i for i in sysinc] + ['-I' + shim]
    return cflags


def build(module, dev=None, variant=None, at=None, module_dir=None, def_path=None, passthrough_cli=None):
    import device as devmodel
    prof = devmodel.load(dev)
    ps = devmodel.paths(prof)
    mdir = os.path.abspath(module_dir or os.path.join(ROOT, 'src', 'recovered', module))
    gdir = os.path.join(mdir, 'group')
    spec_all = tomllib.load(open(os.path.join(gdir, 'module.toml'), 'rb'))
    spec, bspec = spec_all['module'], spec_all.get('build', {})
    target = spec['target']
    stem = os.path.splitext(target)[0]
    sdk = SDKS[spec.get('sdk', 'symbian3')]
    # the profile entry: [[rom.recovered]] or the variant's `recovered`
    entries = list(devmodel.get(prof, 'rom.recovered', []))
    if variant:
        var = devmodel.get(prof, 'rom.variants.%s' % variant)
        if var is None:
            raise RecoveredError('%s has no ROM variant %r' % (prof['_id'], variant))
        entries += var.get('recovered', [])
    ent = next((e for e in entries if e['module'].lower() == target.lower()), {})
    if at is None:
        at = ent.get('at')
    if isinstance(at, str):
        at = int(at, 0)
    if spec.get('xip', True) and not at:
        raise RecoveredError('no ROM address for %s: add [[rom.recovered]] module = "%s", at = ... to the profile '
                             '(or a variant\'s recovered list), or pass --at' % (target, target))
    # the original: an XIP module (core.json) or a ROFS file (its E32 header, read from the ROFS images)
    core = json.load(open(ps['core_json']))
    f = next((f for f in core['files'] if f['path'].split('/')[-1].lower() == target.lower() and f.get('image')), None)
    xip = spec.get('xip', True)
    if xip:
        if not f:
            raise RecoveredError('%s is not an XIP module of %s (a ROFS module: set xip = false in module.toml)'
                                 % (target, prof['_id']))
        orig = dict(f['image'], xip=True)
        mods = {m['name'].lower(): m for m in json.load(open(ps['symindex']))['modules']}
        mods[target.lower()]['expdir'] = orig['expdir']
    else:
        if f:
            raise RecoveredError('%s is an XIP module of %s: module.toml must say xip = true' % (target, prof['_id']))
        data = rofs_file(ps, spec.get('rofs_path', 'sys/bin/' + target))
        orig = e32_facts(data)
        orig['xip'] = False
    check_facts(spec, orig)
    if not os.path.exists(ps['imports']):
        raise RecoveredError('no import index %s: run python3 tools/import_index.py build --device %s' % (ps['imports'], prof['_id']))
    idx = json.load(open(ps['imports']))
    used = {}
    for path, m in idx['modules'].items():
        for d, o, _off, _kind in m.get('imports', []):
            if os.path.splitext(d.lower())[0] == stem.lower():
                used.setdefault(o, []).append(os.path.basename(path))
    defp = def_path or os.path.join(gdir, bspec.get('def', '../def/%sU.def' % stem))
    defp = os.path.normpath(defp if os.path.isabs(defp) else os.path.join(gdir, defp))
    if not os.path.exists(defp):
        raise RecoveredError('no .def at %s' % defp)
    defmap = parse_def(open(defp).read())
    passthrough = set(bspec.get('passthrough', [])) | parse_ordinals(passthrough_cli)
    redirect = check_exports(defmap, orig['expcount'], used, passthrough if xip else ())

    out = os.path.join(ps['dir'], 'recovered', stem.lower())
    gen = os.path.join(out, 'gen')
    os.makedirs(gen, exist_ok=True)
    # compile
    srcs = sorted(sum((glob.glob(os.path.normpath(os.path.join(gdir, s))) for s in bspec.get('sources', ['../src/*.cpp'])), []))
    if not srcs:
        raise RecoveredError('no sources in %s' % bspec.get('sources'))
    cflags = compile_flags(spec, bspec, gdir, gen, srcs)
    objs = []
    for s in srcs:
        o = os.path.join(gen, os.path.splitext(os.path.basename(s))[0] + '.o')
        run([GCC + 'g++'] + cflags + ['-o', o, s])
        objs.append(o)
    libgcc = run([GCC + 'gcc', '-march=armv5t', '-mfloat-abi=soft', '-print-libgcc-file-name']).strip()
    libdir = os.path.join(sdk, 'release', 'armv5', 'lib')
    libs = list(dict.fromkeys([l.lower() for l in bspec.get('libraries', [])] + RUNTIME_LIBS))
    dsos = [os.path.join(libdir, l + '.dso') for l in libs if os.path.exists(os.path.join(libdir, l + '.dso'))]
    # import_libs = [{dll, uid3, def?}]: ROM DLLs the SDK has no import library for. Their .def is generated: the
    # imp_<dll>_ord<N> symbols of the sources (tools/recovered/impdef.py) plus the inherited class members of
    # def/inherited.txt that the objects leave undefined; a `def` key names a hand-written one instead.
    implib = {}
    scanned = impdef.scan_ordinals(mdir) if any('def' not in il for il in bspec.get('import_libs', [])) else {}
    inh_table = impdef.read_inherited(os.path.join(mdir, 'def', 'inherited.txt'))
    undefined = set()
    for o in objs:
        undefined.update(n for _a, t, n in nm(o, '-u') if t in 'Uw')
    resolved = impdef.resolve_inherited(undefined, inh_table, GCC + 'c++filt')
    aliases = {}
    for il in bspec.get('import_libs', []):
        d = os.path.join(gen, 'implib')
        os.makedirs(d, exist_ok=True)
        stem_i = os.path.splitext(il['dll'])[0]
        dso = os.path.join(d, stem_i + '.dso')
        if 'def' in il:
            defin = os.path.normpath(os.path.join(gdir, il['def']))
        else:
            syms = dict(scanned.get(stem_i.lower(), {}))
            syms.update(resolved.get(stem_i.lower(), {}))
            txt, al = impdef.def_text(syms)
            defin = os.path.join(d, stem_i + '.def')
            open(defin, 'w').write(txt)
        run([ELF2E32, '--definput=' + defin, '--dso=' + dso,
             '--linkas=%s{000a0000}[%08x].dll' % (stem_i, il['uid3']), '--targettype=IMPLIB'])
        dsos.append(dso)
        implib[(stem_i + '{000a0000}.dso').lower()] = dso
        implib[(stem_i + '.dso').lower()] = dso

    # 1. the E32 DLL
    ver = spec.get('version', '10.0')
    vmaj, vmin = (int(x) for x in ver.split('.'))
    linkas = '%s{%04x%04x}[%08x].dll' % (stem, vmaj, vmin, spec['uid3'])
    elf = os.path.join(gen, stem + '.dll.elf')
    vers = []
    if bspec.get('export_only_def'):     # a plug-in: only the frozen exports leave the DLL (no vtables, no typeinfo)
        vs = os.path.join(gen, 'exports.vers')
        open(vs, 'w').write('%s { global: %s; local: *; };\n' % (stem.upper(), '; '.join(sym for sym, _a in defmap.values())))
        vers = ['--version-script', vs]
    run([GCC + 'ld', '--target1-abs', '--no-undefined', '-nostdlib', '-shared', '-Ttext', '0x8000', '-Tdata', '0x400000',
         '--default-symver'] + vers + ['--entry', '_E32Dll', '-u', '_E32Dll', '-soname', linkas,
         os.path.join(sdk, 'release', 'armv5', 'urel', 'edll.lib')] + objs +
        [os.path.join(sdk, 'release', 'armv5', 'urel', 'usrt2_2.lib')] + dsos
        + ([os.path.join(os.path.dirname(GCC[:-1]), '..', 'arm-none-symbianelf', 'lib', 'libsupc++.a')] if bspec.get('exceptions') else [])
        + [libgcc, '-Map', elf + '.map', '-o', elf])
    dll = os.path.join(out, target)
    # elf2e32 opens each DT_NEEDED name (the dso's soname, e.g. CdlEngine{000a0000}.dso) in --libpath: case-fold
    libshim = os.path.join(gen, 'libshim')
    os.makedirs(libshim, exist_ok=True)
    lowlib = {n.lower(): n for n in os.listdir(libdir)}
    for need in re.findall(r'\(NEEDED\)\s+Shared library: \[([^\]]+)\]', run([GCC + 'readelf', '-d', elf])):
        if need.lower() in implib:
            link = os.path.join(libshim, need)
            if not os.path.lexists(link):
                os.symlink(implib[need.lower()], link)
            continue
        real = lowlib.get(need.lower())
        if not real:
            raise RecoveredError('%s needs %s, not in %s' % (elf, need, libdir))
        link = os.path.join(libshim, need)
        if not os.path.lexists(link):
            os.symlink(os.path.join(libdir, real), link)
    e2e = run([ELF2E32, '--elfinput=' + elf, '--output=' + dll, '--targettype=' + spec.get('targettype', 'DLL'), '--linkas=' + linkas,
               '--definput=' + clean_def(defp, gen), '--defoutput=' + os.path.join(gen, stem + '.def'), '--dso=' + os.path.join(gen, stem + '.dso'),
               '--uid1=0x10000079', '--uid2=0x%08x' % spec['uid2'], '--uid3=0x%08x' % spec['uid3'],
               '--sid=0x%08x' % spec['uid3'], '--vid=0x%08x' % spec.get('vid', 0), '--capability=' + cap_names(spec.get('capability', 0)),
               '--fpu=softvfp', '--version=' + ver, '--libpath=' + libshim, '--compressionmethod=none'])
    if re.search(r'(?i)frozen export.*missing|missing from|error', e2e):
        raise RecoveredError('elf2e32 complained:\n' + e2e)
    h = e32_header(dll)
    if h['expcount'] != orig['expcount']:
        raise RecoveredError('%s exports %d ordinals, the original %d' % (dll, h['expcount'], orig['expcount']))
    check_writable(h['datasize'], h['bsssize'], spec.get('xip'), dll)
    if not xip:
        check_built(spec, e32_facts(open(dll, 'rb').read()), orig)
        rep = {'module': target, 'device': prof['_id'], 'rofs': True, 'dll': dll, 'exports': orig['expcount'],
               'used_ordinals': len(used), 'passthrough': sorted(passthrough), 'size': os.path.getsize(dll),
               'header_facts_checked': True, 'notes': []}
        json.dump(rep, open(os.path.join(out, 'report.json'), 'w'), indent=1)
        return rep

    # 2. the ROM blob: same objects at `at`, imports -> veneers to the ROM's exports
    rel = os.path.join(gen, 'objs.o')
    run([GCC + 'ld', '-r', '-o', rel] + objs)
    undef = sorted({n for _a, t, n in nm(rel, '-u') if t in 'Uw'})
    have = {n for _a, t, n in nm(libgcc, '--defined-only') if t in 'TtDdRrBbW'}
    symtab = {}
    for d in dsos:
        mod = os.path.splitext(os.path.basename(d))[0] + '.dll'
        for name, (o, isdata) in dso_symbols(d).items():
            symtab.setdefault(name, (mod, o, isdata))
    veneers, defsyms, unresolved = [], [], []
    for n in undef:
        if n in symtab:
            mod, o, isdata = symtab[n]
            m = mods.get(mod.lower())
            e = next((e for e in (m or {}).get('exports', []) if e[0] == o), None)
            if not e:
                raise RecoveredError('%s imports %s ord %d (%s): not exported by the ROM' % (target, mod, o, n))
            (defsyms if isdata else veneers).append((n, e[1], mod, o))
        elif n not in have:
            unresolved.append(n)
    if unresolved:
        raise RecoveredError('undefined, not in the libraries %s nor libgcc: %s' % (libs, unresolved[:10]))
    asm = os.path.join(gen, 'imports.S')
    with open(asm, 'w') as fh:
        fh.write('@ Generated by tools/recovered/build.py: veneers to ROM exports\n\t.text\n\t.arm\n')
        for n, a, mod, o in veneers:
            fh.write('\t.global %s\n\t.type %s, %%function\n\t.align 2\n%s:\n\tldr\tpc, [pc, #-4]\n\t.word\t0x%08x\t@ %s ord %d\n'
                     % (n, n, n, a, mod, o))
    run([GCC + 'as', '-march=armv5t', '-o', os.path.join(gen, 'imports.o'), asm])
    lds = os.path.join(gen, 'blob.ld')
    open(lds, 'w').write('''/* Generated by tools/recovered/build.py: a recovered module as read-only ROM code */
SECTIONS
{
\t. = RECOVERED_BASE;
\t.text : { *(.text .text.*) *(.glue_7 .glue_7t .vfp11_veneer .v4_bx) }
\t.rodata : { *(.rodata .rodata.* .constdata .constdata.*) }
\t.data : { *(.data .data.* .init_array* .fini_array*) }
\t.bss : { *(.bss .bss.* COMMON) }
\t/DISCARD/ : { *(.ARM.exidx* .ARM.extab* .comment .note* .ARM.attributes .gnu.attributes) }
}
''')
    belf = os.path.join(out, stem.lower() + '.elf')
    keep = sum((['-u', defmap[o][0]] for o in redirect), [])
    run([GCC + 'ld', '-nostdlib', '--no-undefined', '-T', lds, '--defsym', 'RECOVERED_BASE=0x%x' % at, '--gc-sections']
        + keep + sum((['--defsym', '%s=0x%x' % (n, a)] for n, a, _m, _o in defsyms), [])
        + ['-Map', os.path.join(out, stem.lower() + '.map'), '-o', belf, rel, os.path.join(gen, 'imports.o'), libgcc])
    data, bss = writable_sizes(section_sizes(belf))
    check_writable(data, bss, spec.get('xip'), belf)
    bbin = os.path.join(out, stem.lower() + '.bin')
    run([GCC + 'objcopy', '-O', 'binary', '-j', '.text', '-j', '.rodata', belf, bbin])
    syms = {n: a for a, _t, n in nm(belf, '--defined-only') if a is not None}
    new = {}
    for o in redirect:
        s = defmap[o][0]
        if s not in syms:
            raise RecoveredError('export %d (%s) not defined in the blob' % (o, s))
        new[o] = syms[s]
    img = open(ps['core_flat'], 'rb').read()
    lines, nthunk, notes = redirect_patches(img, mods, target, new)
    rp = os.path.join(out, 'redirect.txt')
    open(rp, 'w').write('# Generated by tools/recovered/build.py %s (%s) - do not edit\n' % (module, prof['_id'])
                        + '\n'.join(lines) + '\n')
    open(os.path.join(out, 'blob.addr'), 'w').write('0x%x\n' % at)
    rep = {'module': target, 'device': prof['_id'], 'at': '0x%x' % at, 'blob_bytes': os.path.getsize(bbin),
           'dll': dll, 'exports': orig['expcount'], 'redirected': len(redirect), 'passthrough': sorted(passthrough),
           'used_ordinals': len(used), 'xip_thunks_patched': nthunk, 'rom_imports': len(veneers) + len(defsyms),
           'notes': notes}
    json.dump(rep, open(os.path.join(out, 'report.json'), 'w'), indent=1)
    return rep


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('module')
    ap.add_argument('--device')
    ap.add_argument('--variant', help='read the ROM address from this ROM variant\'s recovered list')
    ap.add_argument('--at', type=lambda x: int(x, 0))
    ap.add_argument('--module-dir', help='default src/recovered/MODULE')
    ap.add_argument('--def', dest='def_path')
    ap.add_argument('--passthrough', help='more ordinals left on the firmware code, e.g. 104-118')
    a = ap.parse_args()
    try:
        gt = os.path.join(ROOT, 'src', 'recovered', a.module, 'group', 'module.toml')
        if os.path.exists(gt) and 'slice' in tomllib.load(open(gt, 'rb')):
            # a SLICE of a large ROFS module: a patched copy of the original image (tools/recovered/slicelink.py)
            import slicelink
            rep = slicelink.build_slice(a.module, a.device)
            print('recovered slice of %s: %d functions redirected, %d bytes appended to %d, %d relocations -> %s'
                  % (rep['module'], rep['redirected'], rep['appended'], rep['original_code'], rep['relocs'], rep['dll']))
            return
        rep = build(a.module, a.device, a.variant, a.at, a.module_dir, a.def_path, a.passthrough)
    except RecoveredError as e:
        raise SystemExit('recovered: %s' % e)
    if rep.get('rofs'):
        print('recovered %s (ROFS module): E32 DLL %d bytes, %d exports, header facts equal the original\'s -> %s'
              % (rep['module'], rep['size'], rep['exports'], rep['dll']))
        return
    print('recovered %s: %d/%d exports redirected, %d XIP thunks, blob %d bytes at %s, %d ROM imports -> %s'
          % (rep['module'], rep['redirected'], rep['exports'], rep['xip_thunks_patched'], rep['blob_bytes'], rep['at'],
             rep['rom_imports'], os.path.dirname(rep['dll'])))
    for n in rep['notes']:
        print('  note: ' + n)


if __name__ == '__main__':
    main()
