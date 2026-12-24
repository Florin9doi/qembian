"""The phones with their own DSP program run it without being asked (docs/hacks.md H-rm1-dsp-lle, H-ra2-dsp-lle, H-su18-dsp,
H-rx34-dsp); --dsp stub leaves it out.  The boards are started paused; those without images in eka1/ are skipped.
Run: python3 -m unittest -v tests/ngage_dsp_default_test.py
"""
import argparse
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

REPO = Path(__file__).resolve().parent.parent
sys.path[:0] = [str(REPO / 'eka1/tools'), str(REPO / 'tools/c55x')]
import dsp_rom  # noqa: E402
import ngage_run as nr  # noqa: E402


def opts(model, dsp=None, nos=None):
    nr.use_model(model)
    with mock.patch.object(dsp_rom, 'ensure', lambda: Path('/omap2420')), \
            mock.patch.object(dsp_rom, 'ensure_bb5', lambda: dsp_rom.OUT_BB5):
        return nr.dsp_opts(argparse.Namespace(dsp=dsp, nos=nos))


class Options(unittest.TestCase):
    def test_default_brings_the_mask_rom(self):
        self.assertEqual(opts('nokia6630'), ',dsp-rom=%s' % dsp_rom.OUT_BB5)
        self.assertEqual(opts('nokia9500'), ',dsp-rom=%s' % dsp_rom.OUT_BB5)
        self.assertEqual(opts('nokian800_2008'), ',dsp-rom=/omap2420')
        self.assertEqual(opts('nokia770_2006'), '')         # its board has no dsp-rom=

    def test_stub(self):
        for model in ('nokia6630', 'nokian810_2008', 'nokia770_2005'):
            self.assertEqual(opts(model, 'stub'), ',dsp=stub')

    def test_c55x_by_name(self):
        self.assertEqual(opts('nokia770_2005', 'c55x'), ',dsp=c55x')

    def test_other_phones(self):
        self.assertEqual(opts('nokia9300'), '')
        self.assertEqual(opts('ngageqd'), '')
        self.assertEqual(opts('nokia6600', 'x.txt'), '')    # the reply table only counts with its own NOS
        self.assertEqual(opts('nokia6600', 'x.txt', 'real'), ',dsp=x.txt')


class Boards(unittest.TestCase):
    """The board's own default, without the tools: is the DSP's thread there?"""
    def test_ra2_dsp_started_late(self):
        """Regression ra2_dsp_started_late: the DSP reports 0101h, then clears the word the driver's start waits for.  The
        interrupt could reach the ARM after the word; the driver then took the DSP for crashed and the 9500 stayed
        blank in 3 of 10 boots.  So the ARM has the message before the DSP does anything else, seen by its next I/O."""
        with tempfile.TemporaryDirectory() as t:
            log = Path(t) / 'log'
            q, _ = self.start('nokia9500', ',isi=%s' % nr.MODELS['nokia9500']['isi'], ['-d', 'unimp', '-D', str(log)])
            end, after = time.time() + 30, []
            while time.time() < end and len(after) < 3 and q.poll() is None:
                time.sleep(.2)
                lines = log.read_text(errors='replace').splitlines() if log.exists() else []
                dsp = [x for x in lines if x.startswith('n770-c55x: ')]
                sent = [i for i, x in enumerate(dsp) if 'DSP to ARM 0101' in x]
                after = dsp[sent[0] + 1:] if sent else []
            q.kill()
            q.wait()
        self.assertGreater(len(after), 2, 'the DSP did not start')
        self.assertIn('the ARM took 0101', after[0])

    def start(self, model, extra, args=('-S',)):
        m = nr.use_model(model)
        need = [m['rom']] + [Path(o.split('=')[1]) for o in m.get('opts', '').split(',') if o.startswith('nand=')]
        if not nr.QEMU.exists() or not all(p.exists() for p in need):
            self.skipTest('no QEMU or no images of ' + model)
        t = tempfile.TemporaryDirectory()
        self.addCleanup(t.cleanup)
        out = open(Path(t.name) / 'out', 'w+')
        self.addCleanup(out.close)
        q = subprocess.Popen([str(nr.QEMU), '-M', nr.machine_arg(m) + (',ppm=%s' % m['ppm'] if m['ppm'] else '') + extra, '-bios',
                              str(m['rom']), '-display', 'none', '-audio', 'none', '-monitor', 'none', '-serial', 'null', *args],
                             stdout=out, stderr=subprocess.STDOUT)
        self.addCleanup(lambda: (q.kill(), q.wait()))
        return q, out

    def has_dsp(self, model, extra=''):
        q, out = self.start(model, extra)
        seen, end = set(), time.time() + 20
        while time.time() < end and q.poll() is None:
            for c in Path('/proc/%d/task' % q.pid).glob('*/comm'):
                try:
                    seen.add(c.read_text().strip())
                except OSError:
                    pass
            if 'n770-c55x' in seen:
                return True
            if any(s.startswith('CPU 0') for s in seen):    # made after the board
                time.sleep(.5)
                end = min(end, time.time() + .5)
        out.seek(0)
        self.assertIsNone(q.poll(), out.read())
        return False

    def test_default(self):
        for model in ('nokia6630', 'nokian90', 'nokia9500', 'nokia7710', 'nokia770_2006', 'nokian800_2008'):
            with self.subTest(model):
                self.assertTrue(self.has_dsp(model))

    def test_stub(self):
        for model in ('nokia6630', 'nokia9500', 'nokia770_2006', 'nokian800_2008'):
            with self.subTest(model):
                self.assertFalse(self.has_dsp(model, ',dsp=stub'))

    def test_not_brought_up_stays_without(self):
        self.assertFalse(self.has_dsp('nokia9300'))

    def test_unknown_word(self):
        q, out = self.start('nokia6630', ',dsp=off')
        self.assertEqual(q.wait(20), 1)
        out.seek(0)
        self.assertIn('or stub', out.read())


if __name__ == '__main__':
    unittest.main()
