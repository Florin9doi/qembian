#!/usr/bin/env python3
"""xlat_metrics: what the translator ran, from a translated boot (hosted-arm64; docs/hosted-eka2/arm64/hacks.md).

Inputs:
  --map      Linux perf's /tmp/perf-PID.map written by the nucleus (XLAT_PERFMAP=1): "<host> <size> g<pc><t|a>-<end>"
  --log      the phone's serial log (SYBCODE lines: RAM-loaded modules' code ranges; XLAT lines)
  --device   the device (its core ROM index: tools/device.py paths core_json), default nokia-808-rm807
  --perf     optional: `perf report --stdio --sort sym` output (JIT samples named g<pc>...: the hot guest code)

Prints: guest code executed (block ranges merged: distinct bytes, distinct 4 KB pages), per module (ROM files and
RAM-loaded images), host code size, and the hottest guest blocks with their module and nearest export (syb_sym).
Original work for qembian.
"""
import argparse, bisect, collections, json, os, re, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def parse_map(path):
    blocks = []
    rx = re.compile(r'^([0-9a-f]+) ([0-9a-f]+) g([0-9a-f]+)([ta])-([0-9a-f]+)$')
    for line in open(path):
        m = rx.match(line.strip())
        if m:
            blocks.append((int(m.group(3), 16), int(m.group(5), 16), m.group(4) == 't', int(m.group(2), 16)))
    return blocks


def merge(ranges):
    out = []
    for a, b in sorted(ranges):
        if out and a <= out[-1][1]:
            out[-1][1] = max(out[-1][1], b)
        else:
            out.append([a, b])
    return out


def modules(device, log):
    """[(start, end, name)] sorted: ROM files' code (core.json) and RAM-loaded images (SYBCODE lines)"""
    env = dict(os.environ, SYBORG_DEVICE=device)
    paths = subprocess.run([sys.executable, os.path.join(ROOT, 'tools/device.py'), 'paths'], env=env,
                           capture_output=True, text=True, check=True).stdout
    cj = dict(l.split(None, 1) for l in paths.splitlines() if ' ' in l)['core_json'].strip()
    mods = []
    for f in json.load(open(cj))['files']:
        im = f.get('image')
        if isinstance(im, dict) and im.get('codesize'):
            mods.append((im['code'], im['code'] + im['codesize'], os.path.basename(f['path'])))
    if log:
        rx = re.compile(r'SYBCODE: \S*?([^\\/\s]+) code=([0-9a-f]+)\+([0-9a-f]+)')
        for line in open(log, errors='replace'):
            m = rx.search(line)
            if m:
                a, n = int(m.group(2), 16), int(m.group(3), 16)
                mods.append((a, a + n, m.group(1) + ' (RAM)'))
    mods.sort()
    return mods


def owner(mods, starts, pc):
    i = bisect.bisect_right(starts, pc) - 1
    if i >= 0 and mods[i][0] <= pc < mods[i][1]:
        return mods[i][2]
    return '?'


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--map', required=True)
    ap.add_argument('--log')
    ap.add_argument('--device', default='nokia-808-rm807')
    ap.add_argument('--perf')
    ap.add_argument('--top', type=int, default=25)
    a = ap.parse_args()
    blocks = parse_map(a.map)
    if not blocks:
        sys.exit('xlat_metrics: no blocks in %s' % a.map)
    mods = modules(a.device, a.log)
    starts = [m[0] for m in mods]
    union = merge((pc, end) for pc, end, _, _ in blocks)
    distinct = sum(b - a for a, b in union)
    pages = {p for a, b in union for p in range(a >> 12, (b - 1 >> 12) + 1)}
    host = sum(h for _, _, _, h in blocks)
    thumb = sum(1 for b in blocks if b[2])
    print('blocks %d (%d Thumb, %d ARM); block bytes %d KB; distinct guest code executed %d KB in %d pages of 4 KB; '
          'host code %d KB (x%.1f of the distinct bytes)' % (len(blocks), thumb, len(blocks) - thumb,
          sum(e - p for p, e, _, _ in blocks) >> 10, distinct >> 10, len(pages), host >> 10, host / max(distinct, 1)))
    per = collections.defaultdict(list)
    hostper = collections.Counter()
    for pc, end, _, h in blocks:
        per[owner(mods, starts, pc)].append((pc, end))
        hostper[owner(mods, starts, pc)] += h
    rows = []
    for name, rs in per.items():
        u = merge(rs)
        size = next((m[1] - m[0] for m in mods if m[2] == name), 0)
        rows.append((sum(b - a for a, b in u), name, len(rs), size, hostper[name]))
    rows.sort(reverse=True)
    print('modules with translated code: %d (ROM %d, RAM-loaded %d)' % (len(rows), sum(1 for r in rows if not r[1].endswith('(RAM)')),
          sum(1 for r in rows if r[1].endswith('(RAM)'))))
    print('%-34s %9s %9s %7s %9s' % ('module', 'executed', 'of code', '%', 'blocks'))
    for ex, name, nb, size, hb in rows[:a.top]:
        print('%-34s %8dK %8dK %6.1f%% %9d' % (name[:34], ex >> 10, size >> 10, 100.0 * ex / size if size else 0, nb))
    if a.perf:
        hot = []
        rx = re.compile(r'^\s*([0-9.]+)%.*\bg([0-9a-f]+)([ta])-([0-9a-f]+)')
        other = []
        for line in open(a.perf, errors='replace'):
            m = rx.match(line)
            if m:
                hot.append((float(m.group(1)), int(m.group(2), 16), m.group(3)))
            else:
                m2 = re.match(r'^\s*([0-9.]+)%\s+\[(.)\]\s+(\S+)', line)
                if m2:
                    other.append((float(m2.group(1)), m2.group(3)))
        jit = sum(p for p, _, _ in hot)
        print('perf: translated code %.1f%% of the samples; the rest: %s' % (jit, ', '.join(
            '%s %.1f%%' % (n, p) for p, n in sorted(other, reverse=True)[:8])))
        agg = collections.Counter()
        for p, pc, _ in hot:
            agg[owner(mods, starts, pc)] += p
        print('hot modules: ' + ', '.join('%s %.1f%%' % (n, p) for n, p in agg.most_common(10)))
        top = sorted(hot, reverse=True)[:a.top]
        names = {}
        try:
            out = subprocess.run([sys.executable, os.path.join(ROOT, 'tools/syb_sym.py'), 'addr'] +
                                 ['%x' % pc for _, pc, _ in top], env=dict(os.environ, SYBORG_DEVICE=a.device),
                                 capture_output=True, text=True, timeout=300).stdout
            for line in out.splitlines():
                p = line.split(None, 1)
                if len(p) == 2:
                    names[int(p[0], 16)] = p[1].strip()
        except (subprocess.SubprocessError, ValueError):
            pass
        print('hot guest blocks:')
        for p, pc, t in top:
            print('  %5.2f%%  %08x %s  %s' % (p, pc, 'T' if t == 't' else 'A', names.get(pc, owner(mods, starts, pc))[:90]))


if __name__ == '__main__':
    main()
