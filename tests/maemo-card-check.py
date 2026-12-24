#!/usr/bin/env python3
"""Memory card check of the Nokia 770, N800 and N810: every firmware mounts the card(s), reads a file and writes it back;
the host compares the copies. The N800 / N810 get a card in each slot.

Regressions (2026-12-24), both on the Nokia 770 with OS 2005 (nokia770_2005), whose slot looked empty:
  card_was_sd           the board plugged in an SD card; kernel 2.6.12 speaks MMC only (CMD1)
  dma_tipb_address      its driver gives the DMA 0x4EFB7C20 for MMC_DATA (patches/qemu-ngage/0061): "Data xfer timeout"

Boots R&D-mode copies of eka1/<firmware>/nand.img (made here, in a temporary folder) into the initfs shell. Needs mtools.
About a minute for all of them, three machines at a time.
  python3 tests/maemo-card-check.py [MODEL...]        e.g. nokia770_2005
NGAGE_QEMU=another qemu-system-arm: check that build.
"""
import concurrent.futures, os, pathlib, re, select, shutil, socket, subprocess, sys, tempfile, time

import numpy as np

ROOT = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'eka1/tools'))
import n770_flash, n800_flash, ngage_run  # noqa: E402

MODELS = ['nokia770_2005', 'nokia770_2006', 'nokian800_2006', 'nokian800_2007', 'nokian800_2008', 'nokian810_2007',
          'nokian810_2008']
RD = b'master,serial-console,no-lifeguard-reset,no-omap-wd,no-retu-wd\0'
PART = 63 * 512


def rd_image(model, out):
    """the model's nand.img with an R&D-mode record: the console's start-up menu offers a shell"""
    tool = n770_flash if model.startswith('nokia770') else n800_flash
    nand = np.fromfile(ngage_run.MODELS[model]['root'] / 'nand.img', dtype=np.uint8).reshape(-1, tool.PAGE + tool.OOB)
    ecc = (40,) if tool is n770_flash else ()
    tool.put(nand, tool.CONFIG + 2 * tool.BLOCK, n770_flash.cal_records({'r&d_mode': RD}, 1), *ecc, tool.BLOCK)
    nand.tofile(out)


class Machine:
    def __init__(self, model, d, cards):
        m = ngage_run.MODELS[model]
        n = m['serials']
        self.console = 0 if n == 4 else 2
        opts = ''.join(',%s=%s' % (k, c) for k, c in zip(('mmc', 'mmc2'), cards))
        self.q = subprocess.Popen(
            [str(ngage_run.QEMU), '-M', '%s,nand=%s,flash=%s%s' % (m['machine'], d / 'nand.img', d / 'flash', opts),
             '-display', 'none', '-audio', 'none', '-monitor', 'none']
            + [x for i in range(n) for x in ('-serial', 'unix:%s,server,nowait' % (d / ('s%d' % i))
                                             if i == self.console else 'null')],
            stdout=open(d / 'out', 'w'), stderr=subprocess.STDOUT)
        self.s = socket.socket(socket.AF_UNIX)
        end = time.time() + 20
        while True:
            try:
                self.s.connect(str(d / ('s%d' % self.console)))
                break
            except OSError:
                if self.q.poll() is not None or time.time() > end:
                    raise RuntimeError('QEMU did not start: ' + (d / 'out').read_text()[-500:])
                time.sleep(0.1)
        self.text = ''
        self.seen = 0

    def expect(self, rx, secs):
        end = time.time() + secs
        while time.time() < end:
            m = re.search(rx, self.text[self.seen:])
            if m:
                self.seen += m.end()
                return m
            if select.select([self.s], [], [], 0.5)[0]:
                b = self.s.recv(65536)
                if not b:
                    break
                self.text += b.decode('latin1')
        raise RuntimeError('no %r on the console; its end:\n%s' % (rx, self.text[-1500:]))

    def sh(self, cmd, secs=60):
        self.s.sendall((cmd + '; echo "ST"ATUS=$?\r').encode())
        return int(self.expect(r'STATUS=(\d+)', secs)[1])


def check(model):
    t0 = time.time()
    with tempfile.TemporaryDirectory(prefix='maemo-card-') as tmp:
        d = pathlib.Path(tmp)
        rd_image(model, d / 'nand.img')
        data = os.urandom(3000001)              # odd: the last sector is not full
        (d / 'src').mkdir()
        (d / 'src/in.bin').write_bytes(data)
        cards = [d / 'card0.img'] + ([] if model.startswith('nokia770') else [d / 'card1.img'])
        subprocess.run([sys.executable, str(ROOT / 'eka1/tools/ngage_card.py'), str(cards[0]), str(d / 'src')],
                       check=True, capture_output=True)
        for c in cards[1:]:
            shutil.copy(cards[0], c)
        m = Machine(model, d, cards)
        try:
            m.expect('Press any key', 90)
            m.s.sendall(b' ')
            m.expect('Start a shell', 30)
            time.sleep(0.5)
            m.s.sendall(b'9\r')
            m.expect('/ # ', 30)
            for i in range(len(cards)):
                rc = m.sh('mkdir -p /tmp/c && mount -t vfat /dev/mmcblk%dp1 /tmp/c && cp /tmp/c/in.bin /tmp/c/out.bin '
                          '&& echo card%d > /tmp/c/name.txt && umount /tmp/c' % (i, i))
                if rc:
                    raise RuntimeError('card %d: exit %d; console:\n%s' % (i, rc, m.text[-1500:]))
        finally:
            m.q.kill()
            m.q.wait()
        names = set()
        for c in cards:
            def read(f):
                return subprocess.run(['mtype', '-i', '%s@@%d' % (c, PART), '::/' + f], capture_output=True).stdout
            if read('out.bin') != data or read('in.bin') != data:
                raise RuntimeError('%s: the copy on the card differs' % c.name)
            names.add(read('name.txt'))
        if names != {b'card%d\n' % i for i in range(len(cards))}:
            raise RuntimeError('the slots share a card: %s' % names)
    return '%d card(s), %.0f s' % (len(cards), time.time() - t0)


def main():
    models = sys.argv[1:] or [m for m in MODELS if (ngage_run.MODELS[m]['root'] / 'nand.img').exists()]
    bad = 0
    with concurrent.futures.ThreadPoolExecutor(3) as pool:
        for model, job in [(m, pool.submit(check, m)) for m in models]:
            try:
                print('ok   %s: %s' % (model, job.result()), flush=True)
            except Exception as e:
                bad += 1
                print('FAIL %s: %s' % (model, e), flush=True)
    if not models:
        sys.exit('no firmware in eka1/ (n770_*, n800_*, n810_*)')
    return bad != 0


if __name__ == '__main__':
    sys.exit(main())
