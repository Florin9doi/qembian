#!/usr/bin/env python3
"""Compare ARM ELF32 objects, resolving only same-section branch relocations.

This is a structural audit, not a proof of semantic equivalence. Unknown differences
remain in the report. No input objects are modified. Uses only the Python standard library.
"""
import argparse
import hashlib
import json
from pathlib import Path
import struct


class Elf:
    def __init__(self, path):
        self.path = Path(path)
        self.raw = self.path.read_bytes()
        assert self.raw[:7] == b'\x7fELF\x01\x01\x01', 'expected little-endian ELF32'
        hdr = struct.unpack_from('<16sHHIIIIIHHHHHH', self.raw)
        assert hdr[2] == 40 and hdr[1] == 1, 'expected ARM relocatable object'
        self.sections = []
        for i in range(hdr[12]):
            vals = struct.unpack_from('<10I', self.raw, hdr[6] + i * hdr[11])
            self.sections.append(dict(zip(('nameoff', 'type', 'flags', 'addr', 'offset', 'size',
                                           'link', 'info', 'align', 'entsize'), vals)))
        names = self.data(self.sections[hdr[13]])
        for s in self.sections:
            s['name'] = self.string(names, s['nameoff'])
        self.byname = {s['name']: s for s in self.sections}
        self.symbols = []
        tab = self.byname['.symtab']
        strings = self.data(self.sections[tab['link']])
        for off in range(tab['offset'], tab['offset'] + tab['size'], tab['entsize']):
            name, value, size, info, other, section = struct.unpack_from('<IIIBBH', self.raw, off)
            self.symbols.append(dict(name=self.string(strings, name), value=value, size=size,
                                     bind=info >> 4, type=info & 15, visibility=other, section=section))
        self.relocations = []
        for s in self.sections:
            if s['type'] not in (4, 9):
                continue
            assert s['type'] == 9, 'RELA not supported'
            assert s['link'] == self.sections.index(tab), 'unexpected symbol table'
            for off in range(s['offset'], s['offset'] + s['size'], s['entsize']):
                at, info = struct.unpack_from('<II', self.raw, off)
                self.relocations.append(dict(section=s['info'], offset=at, type=info & 255,
                                             symbol=self.symbols[info >> 8]))

    @staticmethod
    def string(data, off):
        return data[off:data.index(b'\0', off)].decode('utf-8', errors='replace')

    def data(self, section):
        if section['type'] == 8:
            return bytes(section['size'])
        return self.raw[section['offset']:section['offset'] + section['size']]

    def section_name(self, idx):
        return self.sections[idx]['name'] if idx < len(self.sections) else str(idx)

    def normalized(self, section):
        """Resolve nonpreemptible ARM-state CALL/JUMP24 within this same section.

        ELF REL contains the signed PC-relative addend in imm24. S+A-P is the
        relocated displacement. Preserve the instruction's high byte. External
        relocations are retained for comparison, never guessed or zeroed out.
        """
        data = bytearray(self.data(section))
        remaining = []
        resolved = []
        idx = self.sections.index(section)
        for r in self.relocations:
            if r['section'] != idx:
                continue
            sym, at = r['symbol'], r['offset']
            nonpreemptible = sym['bind'] == 0 or sym['visibility'] in (2, 3)
            if (r['type'] in (28, 29) and sym['section'] == idx
                    and not sym['value'] & 1 and nonpreemptible):
                word, = struct.unpack_from('<I', data, at)
                assert word & 0x0e000000 == 0x0a000000, 'not an ARM branch'
                assert word >> 28 != 15, 'BLX immediate is not supported'
                addend = (word & 0xffffff) << 2
                if addend & 0x2000000:
                    addend -= 0x4000000
                displacement = sym['value'] + addend - at
                assert displacement % 4 == 0 and -(1 << 25) <= displacement < (1 << 25)
                struct.pack_into('<I', data, at, (word & 0xff000000) | ((displacement >> 2) & 0xffffff))
                resolved.append(at)
            else:
                target = sym['name'] if sym['bind'] else [self.section_name(sym['section']), sym['value']]
                remaining.append([at, r['type'], target, sym['bind'], sym['visibility']])
        return bytes(data), sorted(remaining, key=lambda r: r[0]), resolved

    def globals(self):
        return {s['name']: [self.section_name(s['section']), s['value'], s['size'],
                            s['type'], s['bind'], s['visibility']]
                for s in self.symbols if s['bind'] and s['section']}

    def unwind(self):
        out = {}
        for s in self.sections:
            if s['type'] == 0x70000001:
                data = self.data(s)
                out[s['name']] = dict(entries=len(data)//8,
                    descriptors=[struct.unpack_from('<I', data, i+4)[0] for i in range(0, len(data), 8)])
        return out


def compare(old, new):
    result = dict(old_sha256=hashlib.sha256(old.raw).hexdigest(),
                  new_sha256=hashlib.sha256(new.raw).hexdigest(), sections={})
    names = sorted({s['name'] for e in (old, new) for s in e.sections if s['flags'] & 2 and s['size']})
    for name in names:
        a, b = old.byname.get(name), new.byname.get(name)
        row = {'sizes': [a['size'] if a else 0, b['size'] if b else 0]}
        if a and b:
            x, xr, xa = old.normalized(a)
            y, yr, ya = new.normalized(b)
            row.update(raw_equal=old.data(a) == new.data(b), normalized_equal=x == y,
                       relocations_equal=xr == yr, attributes_equal=all(a[k] == b[k] for k in ('type','flags','align')),
                       resolved_branches=[xa, ya], differing_word_offsets=[i for i in range(0, max(len(x),len(y)),4)
                           if x[i:i+4] != y[i:i+4]])
            if xr != yr:
                row['remaining_relocations'] = [xr, yr]
        result['sections'][name] = row
    a, b = old.globals(), new.globals()
    result['global_differences'] = {n: [a.get(n), b.get(n)] for n in sorted(a.keys() | b.keys()) if a.get(n) != b.get(n)}
    result['unwind'] = [old.unwind(), new.unwind()]
    result['debug_frame_raw_equal'] = (old.data(old.byname['.debug_frame']) == new.data(new.byname['.debug_frame'])
                                      if '.debug_frame' in old.byname and '.debug_frame' in new.byname else None)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('old', type=Path)
    parser.add_argument('new', type=Path)
    parser.add_argument('--names', type=Path, help='one object basename per line')
    args = parser.parse_args()
    names = args.names.read_text().splitlines() if args.names else sorted(p.name for p in args.old.glob('*.o'))
    report = {n: compare(Elf(args.old/n), Elf(args.new/n)) for n in names}
    print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()
