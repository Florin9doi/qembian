#!/usr/bin/env python3
"""Run the N95 modem firmware (MCUSW) on the n95-cmt probe machine and report what it touched.

  python3 tools/cmt/probe.py [--boot nolo|mcusw] [--secs 5] [--map tools/cmt/n95-cmt.map] [--out DIR] [--exact]

--boot nolo (default): the whole modem NOR (tools/cmt/nor.py) at NOR_BASE, the PC at NOLO's code
(NOR 0xa0400), as the boot chain would start it. --boot mcusw: MCUSW alone at its link address
0xf0100000 (the first probe: it stops in bse_pre_init without NOLO's hw_conf records).

Input: build/n95-cmt/ (MCUSW@003e0000.hdr + MCUSW@00000200.bin, extracted from the RM-320 C0R by
build/n95-cmt/fpsx_parts.py; docs/research/modem-firmware-in-flash-files.md). Builds mcusw.img (the 1 KB
header + code, linked at 0xf0100000), runs QEMU (exact PCs only with --exact), samples the PC
over QMP, then prints: exceptions, PC hot spots (where it spins), and the learned accesses grouped by 64 KB
region. Docs: docs/research/n95-cmt-emulation.md.
"""
import signal
import argparse, collections, shutil, json, os, re, socket, subprocess, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
CMT = os.path.join(ROOT, 'build', 'n95-cmt')
QEMU = os.path.join(ROOT, 'build', 'qemu-modern', 'install', 'bin', 'qemu-system-arm')
NOR_FILE_BASE = 0x200            # MCUSW@00000200.bin starts at NOR offset 0x200
MCUSW_NOR = 0x3e0000             # header at NOR 0x3e0000, code from 0x3e0400 (linked at 0xf0100000)
MCUSW_END = 0x7cca00
NOR_BASE = 0x00000000            # [V] NOLO sets its TOC pointer to 0x1000 = NOR 0x1000 ("RAP3" TOC)
NOLO_CODE = 0xa0400              # NOLO header at NOR 0xa0000 (entry offset +0x1c = 0x400)


def build_image(out):
    hdr = open(os.path.join(CMT, 'MCUSW@003e0000.hdr'), 'rb').read()
    assert len(hdr) == 0x400, 'header must be 1 KB'
    with open(os.path.join(CMT, 'MCUSW@00000200.bin'), 'rb') as f:
        f.seek(MCUSW_NOR + 0x400 - NOR_FILE_BASE)
        code = f.read(MCUSW_END - MCUSW_NOR - 0x400)
    img = os.path.join(out, 'mcusw.img')
    with open(img, 'wb') as f:
        f.write(hdr + code)
    return img


class Qmp:
    def __init__(self, path):
        for _ in range(100):
            try:
                self.s = socket.socket(socket.AF_UNIX); self.s.connect(path); break
            except OSError:
                time.sleep(0.05)
        self.f = self.s.makefile('rw')
        self.f.readline()
        self.cmd('qmp_capabilities')

    def cmd(self, name, **args):
        self.f.write(json.dumps({'execute': name, 'arguments': args}) + '\n'); self.f.flush()
        while True:
            r = json.loads(self.f.readline())
            if 'return' in r or 'error' in r:
                return r

    def hmp(self, line):
        return self.cmd('human-monitor-command', **{'command-line': line}).get('return', '')


def regs(text):
    r = dict(re.findall(r'\b(R\d\d|PSR)=([0-9a-f]{8})', text))
    return r


def read_map(path, depth=0):
    """the map file with its "include FILE" lines (relative to the including file) expanded"""
    out = []
    for line in open(path).read().splitlines():
        w = line.split('#')[0].split()
        if w[:1] == ['include'] and len(w) == 2 and depth < 8:
            out.append(read_map(os.path.join(os.path.dirname(path), w[1]), depth + 1))
        else:
            out.append(line)
    text = '\n'.join(out) + '\n'
    if depth == 0:      # "bootrom-io" must come before the stubs it serves, wherever an include put them
        lines = text.splitlines()
        io = [l for l in lines if l.split('#')[0].split()[:1] == ['bootrom-io']]
        first = next((i for i, l in enumerate(lines) if l.split('#')[0].split()[:1] in (['bootrom'], ['bootrom-pa'])),
                     None)
        if io and first is not None:
            rest = [l for l in lines if l not in io]
            first = next(i for i, l in enumerate(rest) if l.split('#')[0].split()[:1] in (['bootrom'], ['bootrom-pa']))
            text = '\n'.join(rest[:first] + io + rest[first:]) + '\n'
    return text


def loadopt(lines):
    """map "loadopt BASE FILE": "load BASE FILE" when FILE exists, else nothing (state a tool makes once per phone,
    e.g. the modem's PMM drive from tools/cmt/n8pmm.sh); --map-dir points it at that phone's file, never another's"""
    out = []
    for l in lines.splitlines():
        w = l.split('#')[0].split()
        if w[:1] == ['loadopt'] and len(w) == 3:
            if os.path.exists(os.path.join(ROOT, w[2])) or os.path.exists(w[2]):
                out.append(f'load {w[1]} {w[2]}')
            else:
                print(f'map: {w[2]} not there, not loaded (loadopt)', file=sys.stderr)
            continue
        out.append(l)
    return '\n'.join(out) + '\n'


def keeps(lines, state=None):
    """map "keep BASE SIZE NAME [SEED]": modem memory kept across power cycles, as the phone keeps it in flash (the
    RAPUYAMA PMM drive: on the phone the PMM Loader copies it from NAND at every start). Loaded from STATE/NAME (the
    session's copy: --state DIR, sydb passes the phone's drives directory) when it exists, else from SEED (a file a tool
    made once per phone, tools/cmt/n8pmm.sh; --map-dir swaps it like loadopt's), else not at all. With --state the
    probe saves BASE..BASE+SIZE back to STATE/NAME when the modem powers off (and when it is stopped): as it was when
    the phone asked for power off (MTC_POWER_OFF_REQ, the board's "keepsync" copy STATE/NAME.sync) when it did, else as
    the memory is then. Returns the map with "load" and "keepsync" lines in their place and [(base, size, file to
    save)] (empty without --state)."""
    out, save = [], []
    for l in lines.splitlines():
        w = l.split('#')[0].split()
        if w[:1] == ['keep'] and len(w) in (4, 5):
            base, size, name = int(w[1], 0), int(w[2], 0), w[3]
            if '/' in name or name in ('.', '..'):
                raise SystemExit(f'map: keep {name}: a file name in the state directory, not a path')
            mine = os.path.join(state, name) if state else None
            seed = w[4] if len(w) == 5 else None
            if seed and not os.path.isabs(seed) and not os.path.exists(seed):
                seed = os.path.join(ROOT, seed)
            src = mine if mine and os.path.exists(mine) else seed if seed and os.path.exists(seed) else None
            if src:
                out.append(f'load {base:#x} {os.path.abspath(src)}')
            else:
                print(f'map: keep {name}: no saved copy and no seed, starts empty', file=sys.stderr)
            if mine:
                mine = os.path.abspath(mine)
                save.append((base, size, mine))
                # the copy the phone's flash keeps: written by the board when the phone asks for power off
                if os.path.exists(mine + '.sync'):
                    os.unlink(mine + '.sync')
                out.append(f'keepsync {base:#x} {size:#x} {mine}.sync')
            continue
        out.append(l)
    return '\n'.join(out) + '\n', save


class PowerQmp:
    """the linked modem's power, on a QMP monitor of its own (flashbench uses qmp.sock): its QEMU runs with
    -action shutdown=pause, so a power off (Retu's watchdog, the partner-OS host's power off or reset generate) stops
    it with its memory intact; the probe saves the kept memory, then ends it (the phone sees the link close)"""
    def __init__(self, path):
        for _ in range(200):
            try:
                self.s = socket.socket(socket.AF_UNIX); self.s.connect(path); break
            except OSError:
                self.s.close(); time.sleep(0.05)
        else:
            raise OSError(f'no QMP at {path}')
        self.buf, self.events = b'', []
        self._line()                                   # greeting
        self.cmd('qmp_capabilities')

    def _line(self, timeout=None):
        self.s.settimeout(timeout)
        while b'\n' not in self.buf:
            d = self.s.recv(65536)
            if not d:
                raise EOFError
            self.buf += d
        line, self.buf = self.buf.split(b'\n', 1)
        return json.loads(line)

    def cmd(self, name, **args):
        self.s.sendall((json.dumps({'execute': name, 'arguments': args}) + '\n').encode())
        while True:
            r = self._line(30)
            if 'event' in r:
                self.events.append(r)
            elif 'return' in r or 'error' in r:
                return r

    def wait_event(self, names, timeout):
        """the next event in names, or None after timeout seconds"""
        while self.events:
            e = self.events.pop(0)
            if e['event'] in names:
                return e
        try:
            e = self._line(timeout)
        except socket.timeout:
            return None
        return e if e.get('event') in names else None


def serve_link(q, out, save, start=True):
    """sydb --modem real: run until the modem powers off or the probe is told to stop; then save the kept memory
    (keep lines) and write out/power.txt: "off" (power off), "reset" (the modem asked for a reset of the phone: the
    partner-OS host's reset generate) or "stop" (ended from outside, e.g. sydb stop)"""
    stop = []
    signal.signal(signal.SIGTERM, lambda *_: stop.append(1))
    signal.signal(signal.SIGINT, lambda *_: stop.append(1))
    print(f'modem running (pid {q.pid}), logs in {out}', flush=True)
    why = None
    try:
        c = PowerQmp(os.path.join(out, 'pwr.sock'))
        if start:                                      # QEMU waits (-S) until this monitor listens
            c.cmd('cont')
        while q.poll() is None and not stop:
            e = c.wait_event(('SHUTDOWN',), 0.25)
            if e:
                why = 'reset' if e.get('data', {}).get('reason') == 'guest-reset' else 'off'
                break
        if why is None and q.poll() is None:
            why = 'stop'
            c.cmd('stop')
        if q.poll() is None:
            for base, size, path in save:
                if os.path.exists(path + '.sync'):     # as the phone's flash has it (keepsync)
                    os.replace(path + '.sync', path)
                    print(f'kept {base:#x}+{size:#x} in {path} (as at the phone\'s power off request)', flush=True)
                    continue
                r = c.cmd('pmemsave', val=base, size=size, filename=path + '.new')
                if 'error' in r:
                    print(f'keep {path}: {r["error"].get("desc")}', flush=True)
                else:
                    os.replace(path + '.new', path)
                    print(f'kept {base:#x}+{size:#x} in {path}', flush=True)
            c.cmd('quit')
    except (OSError, EOFError) as e:
        print(f'modem power monitor: {e}', flush=True)
    finally:
        open(os.path.join(out, 'power.txt'), 'w').write((why or 'gone') + '\n')
        try:
            q.wait(10)
        except subprocess.TimeoutExpired:
            q.kill()
            q.wait()
    print(f'modem stopped ({q.returncode}): {why or "gone"}', flush=True)


def map_dir_swap(lines, subs):
    """--map-dir OLD=NEW: another phone's files under the same map (files NEW does not have, e.g. the shared host
    program, stay OLD's); per-phone state (loadopt FILE, keep's SEED) becomes NEW's file or none, never OLD's"""
    for sub in subs:
        old, _, new = sub.partition('=')          # (files DIR does not have, e.g. the shared host program, stay)
        old, new = old.rstrip('/'), new.rstrip('/')
        def swap(m, old=old, new=new):
            p = new + m.group(1)
            return p if os.path.exists(os.path.join(ROOT, p)) or os.path.exists(p) else m.group(0)
        lines = '\n'.join(re.sub(r'^(\s*(?:loadopt\s+\S+|keep\s+\S+\s+\S+\s+\S+)\s+)' + re.escape(old) + '/',
                                 r'\g<1>' + new.replace('\\', r'\\') + '/', l)
                          for l in lines.splitlines()) + '\n'      # per-phone state: that phone's file or none
        lines = re.sub(r'(?<=\s)' + re.escape(old) + r'(/\S+)', swap, lines)
    return lines


def _die_with_parent():
    """the modem QEMU dies with the probe (Linux PR_SET_PDEATHSIG), so a killed session leaves none behind"""
    import ctypes
    ctypes.CDLL(None).prctl(1, signal.SIGKILL)


def default_icount(link):
    """-icount options when --icount is not given: real-time pacing (sleep=on) for a modem linked to a phone, which
    must idle like the real one (docs/research/n95-cmt-emulation.md "Host CPU"); deterministic virtual time
    (sleep=off) for stand-alone probe runs"""
    return 'shift=2,sleep=on' if link else 'shift=2,sleep=off'


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--secs', type=float, default=5,
                    help='how long to run; 0 = until the modem machine stops (power off) or the probe is '
                         'terminated (sydb --modem real runs it so), without PC sampling')
    ap.add_argument('--map', default=os.path.join(ROOT, 'tools', 'cmt', 'n95-cmt.map'))
    ap.add_argument('--out', default=os.path.join(CMT, 'probe'))
    ap.add_argument('--exact', action='store_true',
                    help='one instruction per TB: exact PCs in the access log, but MCUSW faults at its MMU enable '
                         '(the SCTLR prefetch, QEMU patch 0011, needs multi-instruction TBs)')
    ap.add_argument('--top', type=int, default=25)
    ap.add_argument('--dump', action='append', default=[], metavar='ADDR:LEN:FILE',
                    help='save guest physical memory at the end of the run (repeatable)')
    ap.add_argument('--gdb', type=int, metavar='PORT', help='gdbstub on PORT; with --gdb-cmds FILE, gdb runs it at the end')
    ap.add_argument('--gdb-cmds', metavar='FILE')
    ap.add_argument('--gdb-after', type=float, metavar='SECS',
                    help='run --gdb-cmds once SECS (wall clock) into the run, the guest running untouched until then '
                         '(breakpoints from reset slow the guest and change what it reaches); put "continue" in it')
    ap.add_argument('--gdb-from-start', action='store_true',
                    help='start paused and run --gdb-cmds from reset (put "continue" in it), instead of at the end')
    ap.add_argument('--link', metavar='SOCKET',
                    help='serve the SSI APE peer on this unix socket (the phone connects: SYDB_QEMU_EXTRA='
                         '"-chardev socket,id=cmt,path=SOCKET -global syborg-modem.link=cmt")')
    ap.add_argument('--pc', metavar='SOCKET',
                    help='serve a PC on USB PhoNet (device 0x10) on this unix socket: u16 LE length + the USB PhoNet '
                         'frame (0x1b, length big-endian), as a flasher sends it (map line "pcport"; '
                         'docs/research/n95-cmt-pc-port.md); works with or without --link')
    ap.add_argument('--usb', metavar='SOCKET',
                    help='the N8 boot ROM for a USB flash (map line "usbrom", syborg_cmt_usbrom.h): a PC\'s endpoint-0 '
                         'control transfers on this unix socket (tools/cmt/n8usb.py); the CPU starts in the ROM. '
                         'Needs tools/cmt/build-n8usbrom.sh; with --rkh the ROM checks the signatures')
    ap.add_argument('--state', metavar='DIR',
                    help='map "keep" lines: load from and save to DIR (sydb: the phone\'s drives directory)')
    ap.add_argument('--map-dir', metavar='OLD=NEW', action='append', default=[],
                    help='replace the directory OLD in the map\'s file paths by NEW (another phone\'s images under '
                         'the same map, e.g. build/n8-cmt=build/cmt-nokia-701-rm774)')
    ap.add_argument('--onenand-image', metavar='FILE', help='the OneNAND image instead of the map\'s (FILE + FILE.spare)')
    ap.add_argument('--onenand-save', metavar='FILE',
                    help='write the OneNAND (FILE, FILE.spare) when the machine exits (map line "onenand-save")')
    ap.add_argument('--icount', metavar='OPTS',
                    help='-icount options. Default with --link: shift=2,sleep=on (4 ns per instruction, ~250 MIPS; '
                         'while MCUSW sleeps in its wait-for-interrupt the virtual clock follows real time, so a '
                         'linked modem idles at ~0%% host CPU and its timers keep pace with the phone). Default '
                         'without --link: shift=2,sleep=off (deterministic: virtual time jumps over idle periods, '
                         'runs repeat exactly and finish sooner; an idle modem then spins a host core). "off" = '
                         'free-running TCG, where the modem\'s tick calibrations can see 0 elapsed ticks and divide by '
                         'zero)')
    ap.add_argument('--qemu-arg', action='append', default=[], metavar='ARG',
                    help='extra QEMU argument (repeatable), e.g. --qemu-arg=--trace --qemu-arg="pflash_*"')
    ap.add_argument('--boot', choices=('nolo', 'mcusw', 'map'), default='nolo',
                    help='map: everything from the map file (ram/load/rom lines), the CPU starts at --entry '
                         '(the N8: tools/cmt/n8-cmt.map, entry 0x10010000)')
    ap.add_argument('--entry', type=lambda x: int(x, 0), default=0x10010000,
                    help='--boot map: the first instruction (odd = Thumb)')
    ap.add_argument('--device', help="whose firmware: the core flash file (C0R) of that device's firmware in the ROM "
                    'store (default $SYBORG_DEVICE, else the registry default); an id may name a firmware, MODEL@FW')
    ap.add_argument('--c0r', metavar='FILE', help='this core flash file instead of the device\'s')
    ap.add_argument('--cpu', choices=('arm1136', 'arm1176', 'arm926'), default='arm1136',
                    help='the modem CPU: arm1136 (the N95\'s RAP3G, default) or arm1176 (the N8\'s RAPUYAMA: ARMv6K, '
                         'CLREX, TrustZone SMC; MIDR 0x410fb767 r0p7 [I])')
    ap.add_argument('--int-log', action='store_true',
                    help='log every exception and mode switch (-d int) to int.log; default for the N95, off for '
                         '--cpu arm1176 (the N8 runs take an interrupt every few ms: int.log grew to 3 GB in a minute)')
    ap.add_argument('--nor-base', type=lambda x: int(x, 0), default=NOR_BASE)
    ap.add_argument('--nor-ids', default='0x89 0x8809',
                    help='NOR manufacturer and device id (default Intel 0x8809, one of the N95 NOLO\'s parts; the 6630\'s PMM '
                         'tables want device index 3/5/6: 0x89 0x8874)')
    ap.add_argument('--nor-image', metavar='FILE',
                    help='--boot nolo from this 16 MB NOR image as it is (a NOR dumped after a flash or an interrupted '
                         'one: pmemsave 0 0x1000000) instead of building it from the C0R; map "pa"/"pmm" lines are '
                         'not applied')
    ap.add_argument('--rkh', help='the OTP root key hash (16 bytes hex) instead of the profile\'s (tests)')
    ap.add_argument('--no-otp', action='store_true',
                    help='no root key hash: the first signed variant of each partition, no signature checks (the boot '
                         'ROM stand-in approves every image, as before 2026-11-26)')
    ap.add_argument('--nolo-code', type=lambda x: int(x, 0), default=NOLO_CODE,
                    help='NOR offset of NOLO\'s first instruction (N95 0xa0400; the 6630: header 0x6c0 + 0x3d0 = 0xa90)')
    a = ap.parse_args()
    if a.icount is None:
        a.icount = default_icount(a.link)
    os.makedirs(a.out, exist_ok=True)
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    runmap = os.path.join(a.out, 'run.map')
    lines = read_map(a.map) if os.path.exists(a.map) else ''
    if a.boot == 'nolo':
        import nor
        rkh = None if a.no_otp else bytes.fromhex(a.rkh) if a.rkh else nor.device_rkh(a.device)   # fused root key hash
        if a.nor_image:
            img_bytes = bytearray(open(a.nor_image, 'rb').read())
            print(f'modem NOR image {a.nor_image}', flush=True)
            lines = '\n'.join(l for l in lines.splitlines() if l.split()[:1] not in (['pa'], ['pmm']))
        else:
            c0r = a.c0r or nor.device_c0r(a.device)
            print(f'modem firmware from {os.path.relpath(c0r, ROOT)}', flush=True)
            img_bytes, _ = nor.build(c0r, rkh=rkh)
        pas = [l.split()[1] for l in lines.splitlines() if l.split()[:1] == ['pa'] and len(l.split()) > 1]
        if pas:                             # map "pa NAME": stand-in PA directory entries (nor.pa_stub)
            nor.pa_stub(img_bytes, pas)
        small, large = [], []               # map "pmm GROUP INDEX LEN [HEX] [large]": stand-in PMM records
        for l in lines.splitlines():         # (HEX: the first bytes, the rest zeros)
            w = l.split('#')[0].split()
            if w[:1] == ['pmm'] and len(w) >= 4:
                data = bytearray(int(w[3], 0))
                hx = [x for x in w[4:] if x != 'large']
                if hx:
                    b = bytes.fromhex(hx[0])
                    data[:len(b)] = b
                (large if 'large' in w[4:] else small).append((int(w[1], 0), int(w[2], 0), bytes(data)))
        if small or large:
            nor.pmm_records(img_bytes, small, large)
        norimg = os.path.join(a.out, 'nor.img'); open(norimg, 'wb').write(img_bytes)
        # Intel-command-set NOR, 16 MB, ids 0x89/0x8809 (one of NOLO's supported parts; the N95's own part
        # is not known [I])
        lines += f'\npflash {a.nor_base:#x} 0x1000000 {a.nor_ids}\n'
        if nor.has_root_toc(img_bytes):     # the boot ROM's choice of software bank (NOLO from the valid sub-TOC)
            lines += f'tocboot {nor.ROOT_TOC:#x} {nor.NOLO_CODE_OFF:#x}\n'
            if rkh:                         # ... and its signature checks (docs/hacks.md H-cmt-tocboot)
                lines += f'otp-rkh {rkh.hex()}\n'
            pc = nor.device_product_code(a.device)
            if pc:
                lines += f'product-code {pc}\n'
        drive = ['-drive', f'if=pflash,format=raw,file={norimg},snapshot=on']
        machine_extra = f',entry={a.nor_base + a.nolo_code:#x}'
    elif a.boot == 'map':
        machine_extra = f',entry={a.entry:#x}'
        drive = []
    else:
        machine_extra = f',image={build_image(a.out)}'
        drive = []
    if a.link:
        lines = lines.replace('\nssi -\n', '\nssi ape\n').replace('\nisilink -\n', '\nisilink ape\n')
        a.qemu_arg += ['-chardev', f'socket,id=ape,path={a.link},server=on,wait=off']
    lines = map_dir_swap(lines, a.map_dir)
    lines = loadopt(lines)
    lines, save = keeps(lines, a.state)
    if a.onenand_image:             # another OneNAND image for the map's "onenand" line
        lines = '\n'.join(' '.join(l.split()[:5] + [os.path.abspath(a.onenand_image)])
                           if l.split()[:1] == ['onenand'] else l for l in lines.splitlines()) + '\n'
    if a.onenand_save:
        lines += f'\nonenand-save {os.path.abspath(a.onenand_save)}\n'
    if a.usb:
        if os.path.exists(a.usb):
            os.unlink(a.usb)
        lines += '\nusbrom usb build/n8-cmt/n8usbrom.bin\n'
        if a.rkh and not a.no_otp:
            lines += f'otp-rkh {a.rkh}\n'
        a.qemu_arg += ['-chardev', f'socket,id=usb,path={a.usb},server=on,wait=off']
    if a.pc:
        if '\nssi ' not in lines:
            raise SystemExit('--pc needs an "ssi" line in the map (the N95 8GB: tools/cmt/n95-cmt.map)')
        if os.path.exists(a.pc):
            os.unlink(a.pc)
        lines += '\npcport pc\n'
        a.qemu_arg += ['-chardev', f'socket,id=pc,path={a.pc},server=on,wait=off']
    # "pa" / "pmm" lines shape the NOR image (above), the board does not know them
    lines = '\n'.join(l for l in lines.splitlines() if l.split()[:1] not in (['pa'], ['pmm'])) + '\n'
    open(runmap, 'w').write(lines)
    log, intlog, qmp = (os.path.join(a.out, n) for n in ('access.log', 'int.log', 'qmp.sock'))
    for p in (qmp,):
        if os.path.exists(p): os.unlink(p)
    m = f'n95-cmt,log={log},map={runmap}' + machine_extra
    if a.cpu == 'arm1176':
        m += ',midr=0x410fb767'
        a.qemu_arg = ['-cpu', 'arm1176'] + a.qemu_arg
    elif a.cpu == 'arm926':                 # the 6630's modem CPU [V: its MCUSW cleans the D-cache with the ARM926's
        m += ',midr=0x41069265'             # "mrc p15, 0, pc, c7, c14, 3" loop, undefined on the ARM1136]
        a.qemu_arg = ['-cpu', 'arm926'] + a.qemu_arg
    cmd = [QEMU, '-M', m, '-display', 'none', '-monitor', 'none', '-serial', 'none', '-nodefaults',
           '-accel', 'tcg' + (',one-insn-per-tb=on' if a.exact else ''),
           '-d', 'int,unimp,guest_errors' if (a.cpu == 'arm1136' or a.int_log) else 'unimp,guest_errors', '-D', intlog,
           *drive,
           *(['-gdb', f'tcp:127.0.0.1:{a.gdb}'] if a.gdb else []), *(['-S'] if a.gdb_from_start else []), *a.qemu_arg,
           *(['-icount', a.icount] if a.icount != 'off' else []), '-qmp', f'unix:{qmp},server=on,wait=off']
    if a.secs == 0:                         # linked: a power off pauses it (serve_link saves the kept memory, ends it)
        power = os.path.join(a.out, 'pwr.sock')
        if os.path.exists(power):
            os.unlink(power)
        cmd += ['-action', 'shutdown=pause', '-qmp', f'unix:{power},server=on,wait=off']
        if not a.gdb_from_start:            # started once the power monitor listens (no power event missed)
            cmd += ['-S']
    q = subprocess.Popen(cmd, stderr=open(os.path.join(a.out, 'qemu.err'), 'w'), preexec_fn=_die_with_parent,
                         cwd=ROOT)                # map paths (load/rom FILE) are relative to the repository
    if a.secs == 0:                         # serve the link until the modem powers off or we are told to stop
        serve_link(q, a.out, save, start=not a.gdb_from_start)
        return
    try:
        c = Qmp(qmp)
        if a.gdb_from_start:
            try:
                g = subprocess.run(['gdb', '-q', '-batch', '-ex', 'set architecture arm', '-ex',
                                    f'target remote 127.0.0.1:{a.gdb}', '-x', a.gdb_cmds],
                                   capture_output=True, text=True, timeout=max(60, a.secs * 4))
                gout = g.stdout + g.stderr
            except subprocess.TimeoutExpired as e:      # a breakpoint never hit: keep what gdb said
                gout = ((e.stdout or b'').decode(errors='replace') + (e.stderr or b'').decode(errors='replace')
                        + '\n[gdb timed out: no breakpoint hit]\n')
                c.cmd('stop')
            open(os.path.join(a.out, 'gdb.txt'), 'w').write(gout)
            print('== gdb (from reset)'); print(gout.strip()[-6000:])
            c.cmd('cont')
        pcs = collections.Counter(); last = None; t0 = time.time(); after_done = False
        while time.time() - t0 < a.secs and q.poll() is None:
            if a.gdb_after is not None and a.gdb_cmds and not after_done and time.time() - t0 >= a.gdb_after:
                left = max(5, a.secs - (time.time() - t0))
                try:
                    g = subprocess.run(['gdb', '-q', '-batch', '-ex', 'set architecture arm', '-ex',
                                        f'target remote 127.0.0.1:{a.gdb}', '-x', a.gdb_cmds],
                                       capture_output=True, text=True, timeout=left)
                    gout = g.stdout + g.stderr
                except subprocess.TimeoutExpired as e:
                    gout = ((e.stdout or b'').decode(errors='replace') + (e.stderr or b'').decode(errors='replace')
                            + '\n[gdb stopped at the end of the run]\n')
                    c.cmd('stop')
                open(os.path.join(a.out, 'gdb.txt'), 'w').write(gout)
                print(f'== gdb (after {a.gdb_after} s)'); print(gout.strip()[-6000:])
                after_done = True
                c.cmd('cont')
                continue
            r = regs(c.hmp('info registers'))
            if 'R15' in r:
                pcs[r['R15']] += 1; last = r
            time.sleep(0.02)
        final = c.hmp('info registers')
        if a.gdb and a.gdb_cmds and not a.gdb_from_start and a.gdb_after is None:
            c.cmd('stop')
            g = subprocess.run(['gdb-multiarch' if shutil.which('gdb-multiarch') else 'gdb', '-q', '-batch', '-ex',
                                'set architecture arm', '-ex', f'target remote 127.0.0.1:{a.gdb}', '-x', a.gdb_cmds],
                               capture_output=True, text=True, timeout=60)
            open(os.path.join(a.out, 'gdb.txt'), 'w').write(g.stdout + g.stderr)
            print('== gdb'); print(g.stdout.strip()[-4000:])
        for spec in a.dump:
            ad, ln, fn = spec.split(':', 2)
            c.cmd('pmemsave', val=int(ad, 0), size=int(ln, 0), filename=os.path.abspath(fn))
        c.cmd('quit')
    finally:
        try: q.wait(5)
        except subprocess.TimeoutExpired: q.kill()
    open(os.path.join(a.out, 'final-regs.txt'), 'w').write(final)

    print('== final registers'); print(final.strip())
    print(f'\n== PC samples ({sum(pcs.values())}), top')
    for pc, n in pcs.most_common(a.top): print(f'  {pc}  {n}')
    ints = open(intlog, errors='replace').read().splitlines() if os.path.exists(intlog) else []
    exc = [l for l in ints if 'Taking exception' in l or 'exception' in l.lower()]
    print(f'\n== exceptions / guest errors ({len(ints)} log lines), first 30')
    for l in ints[:30]: print('  ' + l)
    acc = [l.split() for l in open(log) if l[:2] in ('R ', 'W ')]
    reg = collections.defaultdict(lambda: [0, 0, set()])
    for d, pc, ad, sz, v in acc:
        addr = int(ad[2:], 16); k = addr >> 16
        reg[k][0 if d == 'R' else 1] += 1; reg[k][2].add(pc[3:])
    print(f'\n== learned accesses: {len(acc)} distinct (pc, addr) by 64 KB region')
    for k in sorted(reg):
        r, w, p = reg[k]
        print(f'  {k << 16:08x}  R {r:6d}  W {w:6d}  sites {len(p)}')
    print(f'\nlogs: {a.out}/ (access.log, int.log, final-regs.txt)')


if __name__ == '__main__':
    main()
