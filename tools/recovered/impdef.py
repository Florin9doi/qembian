#!/usr/bin/env python3
"""The .def files of the import libraries a recovered module needs (used by tools/recovered/build.py).

A ROM DLL that the SDK has no import library for (hitchcock, eglwindow, nvgdecoder, ...) is linked through a .dso that
elf2e32 makes from a .def (module.toml `import_libs`). The .def lists, per DLL:
  - every `imp_<dll>_ord<N>` symbol the sources use (extern "C" functions standing for export N of that DLL: the module
    was recovered by ordinal, the DLL exports by ordinal only);
  - the inherited members: src/recovered/<module>/def/inherited.txt, lines `Class::Method <dll> <ordinal>`: a class
    method the module inherits from a hitchcock base class (a vtable slot that is hitchcock's own function, a
    constructor, a destructor). The compiler refers to it by its mangled name; build.py demangles every undefined C++
    symbol of the objects (c++filt), looks `Class::Method` up and exports the real mangled name at that ordinal.
Holes between ordinals are ABSENT exports (elf2e32 wants the ordinals in sequence).
"""
import os, re, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def scan_ordinals(mdir):
    """{dll stem: {symbol: ordinal}} of the imp_<dll>_ord<N> names in the module's sources and headers"""
    out = {}
    pat = re.compile(r'\bimp_([A-Za-z0-9]+)_ord(\d+)\b')
    for sub in ('src', 'inc'):
        d = os.path.join(mdir, sub)
        for f in sorted(os.listdir(d)):
            if f.endswith(('.cpp', '.h')):
                for dll, o in pat.findall(open(os.path.join(d, f), errors='replace').read()):
                    out.setdefault(dll.lower(), {})['imp_%s_ord%s' % (dll, o)] = int(o)
    return out


def read_inherited(path):
    """{'Class::Method': (dll stem, ordinal)} from def/inherited.txt"""
    t = {}
    if os.path.exists(path):
        for ln in open(path):
            ln = ln.split('#', 1)[0].split()
            if len(ln) == 3:
                t[ln[0]] = (os.path.splitext(ln[1])[0].lower(), int(ln[2]))
    return t


def demangle_key(dem):
    """'non-virtual thunk to CHuiFxEngine::X()' / 'CHuiGc::Disable(int)' -> 'CHuiGc::Disable'"""
    dem = re.sub(r'^(?:non-virtual|virtual) thunk to ', '', dem)
    return dem.split('(')[0].strip()


def resolve_inherited(undefined, table, cxxfilt):
    """undefined mangled symbols -> ({dll: {symbol: ordinal}}, [symbols of the table's classes still missing])"""
    out = {}
    syms = [s for s in undefined if s.startswith('_Z')]
    if not syms:
        return out
    r = subprocess.run([cxxfilt] + syms, capture_output=True, text=True, check=True).stdout.splitlines()
    for sym, dem in zip(syms, r):
        key = demangle_key(dem)
        if key in table:
            dll, o = table[key]
            out.setdefault(dll, {})[sym] = o
    return out


def def_text(syms):
    """.def text of {symbol: ordinal}: several names of one ordinal are aliases, holes are ABSENT"""
    byord = {}
    for sym, o in syms.items():
        byord.setdefault(o, []).append(sym)
    lines = ['EXPORTS']
    for o in range(1, max(byord) + 1):
        if o not in byord:
            lines.append('\t_._.absent_export_%d @ %d NONAME ABSENT' % (o, o))
            continue
        names = sorted(byord[o])
        lines.append('\t%s @ %d NONAME' % (names[0], o))
        # a second name for the same ordinal is not a second export: the first name stands for it in the .dso
    return '\n'.join(lines) + '\n', {o: sorted(v) for o, v in byord.items() if len(v) > 1}
