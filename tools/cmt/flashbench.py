#!/usr/bin/env python3
"""The flasher test bench on a --modem real session: replay a flash (or part of one) and check what it left.

  python3 tools/cmt/flashbench.py run SESSION [--normal CAPTURE] [--phase2 CAPTURE] [--stop-after FRAME]
  python3 tools/cmt/flashbench.py check-ape SESSION/ape-flash.img PHASE2_CAPTURE
  python3 tools/cmt/flashbench.py regions PHASE2_CAPTURE [--res 21|6f]
  python3 tools/cmt/flashbench.py interrupt SESSION --out DIR [--points F,F,...]

run: the PC's frames of a USB capture (nokia_flash jsonl) against SESSION/pc.sock: the normal-mode part (update
server uploads, REBOOT 21/04 00 into flash mode), then phase 2 (both processors: 6F the modem's update agent, 0x21
the application side's update server, syborg-modem H-ape-update-server), stopping after FRAME if given (a pulled
cable: nothing more is sent). Prints the verdict counts. check-ape: the application flash model against the regions
the capture programs (BLOCK_ADDR + DATA; named regions relative to their partition, as the server maps them).
interrupt (step 7): one whole flash on a fresh session whose application flash model first holds the firmware the
phone had before (the same release: the capture's own regions [I]); at each stop point (a pulled cable / dead
battery after that frame) the state is saved: the modem NOR (QMP pmemsave) and the application side judged at once
(its two loader copies intact / erased / partial, the chains). Afterwards every saved NOR is cold-booted on the
modem machine (probe.py --nor-image) and what it does is recorded: dead / NOLO stops / update agent (USB reflash
possible) / normal. Writes DIR/table.md and DIR/results.json.
Docs: docs/research/n95-cmt-pc-port.md "Step 6", "Step 7".
"""
import argparse, json, os, re, struct, sys, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import pcport  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
CAPTURES = os.path.expanduser('~/work/nokia_flash/test')


def rows(path, first=0, last=10 ** 9):
    out = []
    with open(path) as f:
        for line in f:
            r = json.loads(line)
            if r['f'] > last:
                break
            if r['f'] >= first:
                out.append((r['f'], r['d'], bytes.fromhex(r['h'])))
    return out


def regions(path, res=0x21):
    """[(frame, address as written, name, data)] of a capture's BLOCK_ADDR + DATA to resource res; the partition
    table (0x21/10) applied to named regions (SOS-USER: the first attribute-1 partition)"""
    parts, out = [], []
    for fn, d, b in rows(path):
        if d != 'out' or len(b) < 10 or b[3] != res:
            continue
        if b[9] == 0x10 and res == 0x21:
            parts = [struct.unpack('>IIII', b[p + 4:p + 20]) for p in range(24, len(b) - 19, 20)
                     if b[p] == 6 and b[p + 1] == 0x14]
        elif b[9] == 0x4c:
            ln, ad = struct.unpack('>II', b[12:20])
            name = b[20:36].rstrip(b'\0').decode('latin1') if len(b) >= 36 else ''
            if name == 'SOS-USER':
                ad += next(p[2] for p in parts if p[1] == 1)
            out.append([fn, ad, name, bytearray()])
        elif b[9] == 0x4b and out:
            n = struct.unpack('>H', b[10:12])[0]
            out[-1][3].extend(b[14:14 + n])
    return out


def check_ape(img_path, capture):
    """{'same': n, 'differ': [(frame, address, name)]}: each region of the capture against the model"""
    res = {'same': 0, 'differ': []}
    with open(img_path, 'rb') as f:
        for fn, ad, name, data in regions(capture, 0x21):
            f.seek(ad)
            if f.read(len(data)) == bytes(data):
                res['same'] += 1
            else:
                res['differ'].append((fn, ad, name))
    return res


APE_SIZE = 256 << 20
LOADERS = (('primary', 0x200, 0xb000), ('spare', 0xd800, 0xea00))     # KEYS + PRIMAPP + X-LOADER, twice [V regions]
SOS = (('core', 0xa40000, 0x3a40000), ('rofs', 0x3a40000, 0x6f40000))
DEFAULT_POINTS = (400, 1000, 2216, 2219, 2366, 2390, 2405, 2500, 2799, 2804, 2822, 2829, 2849, 2869, 3500, 6000, 8000,
                  8990, 8996, 8998, 9000)


def ape_reference(capture, path):
    """the application flash as the phone had it before (the same firmware): erased, then every region"""
    with open(path, 'wb') as f:
        f.truncate(APE_SIZE)
        blank = b'\xff' * (1 << 20)
        for o in range(0, APE_SIZE, len(blank)):
            f.write(blank)
        for fn, ad, name, data in regions(capture, 0x21):
            f.seek(ad)
            f.write(data)


def _state(img, ref, lo, hi, spans):
    """intact / erased / partial of [lo, hi) over the bytes the capture writes there"""
    inside = [(a, a + len(d)) for _, a, _, d in spans if lo <= a < hi]
    same = all(img[a:b] == ref[a:b] for a, b in inside)
    if same:
        return 'intact'
    if all(img[a:b] == b'\xff' * (b - a) for a, b in inside):
        return 'erased'
    return 'partial'


def ape_judge(img, ref, spans, device=None):
    """the application side after a cut: per loader copy and SOS image intact/erased/partial, the chain, a verdict"""
    import bb5sign
    out = {n: _state(img, ref, lo, hi, spans) for n, lo, hi in LOADERS + SOS}
    rkh, layout = bb5sign.ape_layout(device)
    chain = bb5sign.verify_ape(img, rkh, layout)
    out['chain_ok'] = sorted(k for k, v in chain.items() if v[0])
    loader = out['primary'] == 'intact' or out['spare'] == 'intact'
    out['verdict'] = ('boots' if loader and out['core'] == out['rofs'] == 'intact' else
                      'loader only: USB flash mode reachable [I]' if loader else
                      'no loader: only the boot ROM\'s serial route (a box)')
    return out


def modem_judge(boot_dir):
    """what a cold boot of a saved modem NOR did (probe.py out dir)"""
    import xti
    log = open(os.path.join(boot_dir, 'access.log'), errors='replace').read()
    if 'BOOT no valid sub-TOC' in log:
        return 'dead (no bootable bank)'
    bank = re.search(r'BOOT sub-TOC (\d): NOLO', log)
    trace = '\n'.join(xti.render(d) for _, d in xti.messages(open(os.path.join(boot_dir, 'access.log.stream'))))
    b = f'bank {bank.group(1)}: ' if bank else ''
    if 'Starting Update Agent' in trace:
        return b + 'update agent (USB reflash possible)'
    if 'Image authentication failed' in trace:
        return b + 'NOLO stops: an image does not verify'
    if 'BSE: MMU switched on' in trace:
        return b + 'normal (MCUSW runs)'
    return b + 'NOLO, then nothing'


def interrupt(session, outdir, points=DEFAULT_POINTS, normal=None, phase2=None, device='nokia-n95-8gb-rm320',
              log=print):
    """step 7: see the module doc. Returns [{frame, modem, ape}]"""
    import mmap, subprocess
    normal = normal or os.path.join(CAPTURES, 'capture_packets.jsonl')
    phase2 = phase2 or os.path.join(CAPTURES, 'capture_phase2.jsonl')
    os.makedirs(outdir, exist_ok=True)
    root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    sydb = [sys.executable, os.path.join(root, 'tools', 'sydb', 'sydb.py'), '--session', session]
    env = dict(os.environ, SYBORG_DEVICE=device)
    subprocess.run(sydb + ['stop'], capture_output=True, cwd=root, env=env)
    os.makedirs(session, exist_ok=True)
    ref_path = os.path.join(outdir, 'ape-reference.img')
    ape_reference(phase2, ref_path)
    model = os.path.join(session, 'ape-flash.img')
    for f in (model, model + '.log'):
        if os.path.exists(f):
            os.unlink(f)
    import shutil
    shutil.copyfile(ref_path, model)
    r = subprocess.run(sydb + ['start', '--modem', 'real', '--seed', os.path.join(root, 'build', 'seeds', device)],
                       capture_output=True, text=True, cwd=root, env=env, timeout=240)
    if 'phone idle' not in r.stdout:
        raise SystemExit('the session did not start: ' + r.stdout[-500:] + r.stderr[-500:])
    spans = regions(phase2, 0x21)
    ref = mmap.mmap(os.open(ref_path, os.O_RDONLY), 0, access=mmap.ACCESS_READ)
    reqs = pcport.select(pcport.expected_answers(rows(normal)), include_adl=True) + \
        pcport.select(pcport.expected_answers(rows(phase2)), include_adl=True)
    results, port, i = [], pcport.Port(os.path.join(session, 'pc.sock')), 0
    try:
        for pt in sorted(points):
            seg = []
            while i < len(reqs) and reqs[i][0] <= pt:
                seg.append(reqs[i])
                i += 1
            if seg and seg[0][0] > 2300 and (not results or results[-1]['frame'] < 2300):
                time.sleep(3)                               # the modem's warm reset into its agent
            res = pcport.replay(port, seg, wait=30, log=lambda *_: None)
            time.sleep(1)
            nor = os.path.join(outdir, f'nor-{pt}.bin')
            q = __import__('probe').Qmp(os.path.join(session, 'modem', 'qmp.sock'))
            q.cmd('pmemsave', val=0, size=0x1000000, filename=nor)
            q.f.close(); q.s.close()
            with open(model, 'rb') as f:
                img = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
                ape = ape_judge(img, ref, spans, device)
            results.append({'frame': pt, 'answers': pcport.summary(res), 'ape': ape})
            log(f'{pt}: {pcport.summary(res)} APE {ape["verdict"]}')
    finally:
        port.close()
        subprocess.run(sydb + ['stop'], capture_output=True, cwd=root, env=env)
    for r in results:                                       # the power comes back: cold boot of each saved NOR
        bd = os.path.join(outdir, f'boot-{r["frame"]}')
        subprocess.run([sys.executable, os.path.join(root, 'tools', 'cmt', 'probe.py'), '--secs', '12', '--device',
                        device, '--nor-image', os.path.join(outdir, f'nor-{r["frame"]}.bin'), '--out', bd],
                       capture_output=True, cwd=root, timeout=180)
        r['modem'] = modem_judge(bd)
        log(f'{r["frame"]}: modem {r["modem"]}')
    with open(os.path.join(outdir, 'results.json'), 'w') as f:
        json.dump(results, f, indent=1)
    with open(os.path.join(outdir, 'table.md'), 'w') as f:
        f.write('| cut after frame | modem (cold boot, observed) | application side (judged) | loaders p/s | core / rofs |\n')
        f.write('|---|---|---|---|---|\n')
        for r in results:
            a = r['ape']
            f.write(f'| {r["frame"]} | {r["modem"]} | {a["verdict"]} | {a["primary"]} / {a["spare"]} | '
                    f'{a["core"]} / {a["rofs"]} |\n')
    return results


def run(session, normal, phase2, stop_after=None, log=print):
    port = pcport.Port(os.path.join(session, 'pc.sock'))
    try:
        reqs = pcport.select(pcport.expected_answers(rows(normal)), include_adl=True, last=stop_after)
        r1 = pcport.replay(port, reqs, wait=20, log=lambda *_: None)
        log('normal mode:', pcport.summary(r1))
        if stop_after is not None and reqs and reqs[-1][0] >= stop_after:
            return r1, []
        time.sleep(3)              # the modem's warm reset into its update agent
        reqs = pcport.select(pcport.expected_answers(rows(phase2)), include_adl=True, last=stop_after)
        r2 = pcport.replay(port, reqs, wait=30, log=lambda *_: None)
        log('phase 2:', pcport.summary(r2))
        return r1, r2
    finally:
        port.close()


FLASHER = os.path.expanduser('~/work/nokia_flash/zig-out/bin/nokia_flash')


def try_commands(session, outdir, commands, device='nokia-n95-8gb-rm320', flasher=FLASHER, log=print):
    """the pre-flight check for any flasher command (docs/research/n95-cmt-pc-port.md "Try before a real phone"):
    a fresh linked phone (RM-320 seed, its real modem firmware, the application flash as the RM-320 files leave it),
    then each command of the flasher against it (NOKIA_FLASH_QEMU; a command is a list of arguments, prefixed
    'PID=0x0105' to set the mode the emulator reports), then both processors judged as after a power cycle: the
    modem NOR cold-booted (bank, normal / update agent / dead), the application flash's loaders and images.
    Returns {'commands': [(args, exit, tail)], 'nor_changed': [(offset, before, after)], 'modem': verdict, 'ape': {...}}"""
    import hashlib, mmap, shutil, subprocess
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import probe
    os.makedirs(outdir, exist_ok=True)
    env = dict(os.environ, SYBORG_DEVICE=device)
    sydb = [sys.executable, os.path.join(ROOT, 'tools', 'sydb', 'sydb.py'), '--session', session]
    subprocess.run(sydb + ['stop'], capture_output=True, cwd=ROOT, env=env)
    os.makedirs(session, exist_ok=True)
    cap2 = os.path.join(CAPTURES, 'capture_phase2.jsonl')
    ref = os.path.join(outdir, 'ape-ref.img')
    ape_reference(cap2, ref)
    model = os.path.join(session, 'ape-flash.img')
    for f in (model, model + '.log'):
        if os.path.exists(f):
            os.unlink(f)
    shutil.copyfile(ref, model)
    r = subprocess.run(sydb + ['start', '--modem', 'real', '--seed', os.path.join(ROOT, 'build', 'seeds', device)],
                       capture_output=True, text=True, cwd=ROOT, env=env, timeout=240)
    if 'phone idle' not in r.stdout:
        raise SystemExit('no phone: ' + r.stdout[-500:])
    q = probe.Qmp(os.path.join(session, 'modem', 'qmp.sock'))

    def nor(name):
        p = os.path.join(outdir, name)
        q.cmd('pmemsave', val=0, size=0x1000000, filename=p)
        time.sleep(1)
        return open(p, 'rb').read()
    res = {'commands': []}
    before = nor('nor-before.bin')
    for k, cmd in enumerate(commands):
        e = dict(env, NOKIA_FLASH_QEMU=os.path.join(session, 'pc.sock'))
        args = list(cmd)
        if args and args[0].startswith('PID='):
            e['NOKIA_FLASH_QEMU_PID'] = args.pop(0)[4:]
        p = subprocess.run([flasher] + args, capture_output=True, text=True, timeout=900, env=e)
        open(os.path.join(outdir, f'cmd{k}.log'), 'w').write(p.stdout + p.stderr)
        tail = (p.stdout + p.stderr).strip().splitlines()[-3:]
        res['commands'].append((args, p.returncode, tail))
        log(f"{' '.join(args)}: exit {p.returncode}")
    after = nor('nor-after.bin')
    q.f.close()
    q.s.close()
    res['nor_changed'] = [(i, before[i], after[i]) for i in range(len(before)) if before[i] != after[i]][:64]
    with open(model, 'rb') as f, open(ref, 'rb') as g:
        a = ape_judge(mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ),
                      mmap.mmap(g.fileno(), 0, access=mmap.ACCESS_READ), regions(cap2, 0x21), device)
    res['ape'] = {k: a[k] for k in ('primary', 'spare', 'core', 'rofs', 'verdict')}
    subprocess.run(sydb + ['stop'], capture_output=True, cwd=ROOT, env=env)
    bd = os.path.join(outdir, 'boot')
    subprocess.run([sys.executable, os.path.join(ROOT, 'tools', 'cmt', 'probe.py'), '--secs', '12', '--device',
                    device, '--nor-image', os.path.join(outdir, 'nor-after.bin'), '--out', bd],
                   capture_output=True, cwd=ROOT, timeout=180)
    res['modem'] = modem_judge(bd)
    os.unlink(ref)
    log(f"modem after a power cycle: {res['modem']}; application side: {res['ape']['verdict']}; "
        f"NOR bytes changed: {len(res['nor_changed'])} {[(hex(o), hex(x), hex(y)) for o, x, y in res['nor_changed'][:4]]}")
    return res


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)
    r = sub.add_parser('run')
    r.add_argument('session')
    r.add_argument('--normal', default=os.path.join(CAPTURES, 'capture_packets.jsonl'))
    r.add_argument('--phase2', default=os.path.join(CAPTURES, 'capture_phase2.jsonl'))
    r.add_argument('--stop-after', type=int)
    c = sub.add_parser('check-ape')
    c.add_argument('img')
    c.add_argument('capture', nargs='?', default=os.path.join(CAPTURES, 'capture_phase2.jsonl'))
    it = sub.add_parser('interrupt')
    it.add_argument('session')
    it.add_argument('--out', required=True)
    it.add_argument('--points', type=lambda x: [int(v) for v in x.split(',')], default=list(DEFAULT_POINTS))
    t = sub.add_parser('try', help='run flasher commands on a fresh emulated phone, then judge it after a power cycle')
    t.add_argument('session')
    t.add_argument('--out', required=True)
    t.add_argument('--cmd', dest='commands', action='append', required=True,
                   help="one flasher command, its arguments space-separated (prefix 'PID=0x0105 ' for the mode)")
    g = sub.add_parser('regions')
    g.add_argument('capture', nargs='?', default=os.path.join(CAPTURES, 'capture_phase2.jsonl'))
    g.add_argument('--res', default='21')
    a = ap.parse_args()
    if a.cmd == 'run':
        run(a.session, a.normal, a.phase2, a.stop_after)
    elif a.cmd == 'try':
        try_commands(os.path.abspath(a.session), os.path.abspath(a.out), [c.split() for c in a.commands])
    elif a.cmd == 'interrupt':
        interrupt(a.session, a.out, a.points)
        print(open(os.path.join(a.out, 'table.md')).read())
    elif a.cmd == 'check-ape':
        res = check_ape(a.img, a.capture)
        print(f"{res['same']} regions as the capture, {len(res['differ'])} differ")
        for fn, ad, name in res['differ'][:20]:
            print(f'  frame {fn} {ad:#x} {name}')
        sys.exit(1 if res['differ'] else 0)
    else:
        for fn, ad, name, data in regions(a.capture, int(a.res, 16)):
            print(f'{fn:6d} {ad:#010x} {len(data):#8x} {name}')


if __name__ == '__main__':
    main()
