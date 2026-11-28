#!/usr/bin/env python3
"""The Nokia 6630 (RM-1) modem side on the n95-cmt probe (tools/cmt/rm1-cmt.map, docs/research/rm1-cmt-emulation.md).

  python3 -m unittest tests.rm1_cmt_test          (the probe run needs build/qemu-modern and the 6630 C0R)
"""
import os, shutil, subprocess, sys, tempfile, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'cmt'))
QEMU = os.path.join(ROOT, 'build', 'qemu-modern', 'install', 'bin', 'qemu-system-arm')
C0R = os.path.join(ROOT, 'eka1', 'rm1_rom', 'RM1_6.050340_B4.C0R')


class MapExpansion(unittest.TestCase):
    def test_regression_bootrom_io_before_included_stubs(self):
        # bug: rm1-cmt.map includes n95-cmt.map, whose "bootrom" line came before rm1's "bootrom-io": the stub
        # was built for the old window at 0xfffff000 and MCUSW's first ROM call aborted
        import probe
        d = tempfile.mkdtemp()
        try:
            open(os.path.join(d, 'base.map'), 'w').write('val 1 2\nbootrom 0xffff1209\n')
            open(os.path.join(d, 'top.map'), 'w').write('include base.map\nbootrom-io 0xffff1300\n')
            lines = [l for l in probe.read_map(os.path.join(d, 'top.map')).splitlines() if l]
            self.assertEqual(lines, ['val 1 2', 'bootrom-io 0xffff1300', 'bootrom 0xffff1209'])
        finally:
            shutil.rmtree(d)


@unittest.skipUnless(os.path.exists(QEMU) and os.path.exists(C0R), 'build/qemu-modern and the 6630 C0R needed')
class ModemStartUp(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        out = tempfile.mkdtemp()
        subprocess.run([sys.executable, os.path.join(ROOT, 'tools', 'cmt', 'probe.py'), '--cpu', 'arm926', '--boot',
                        'nolo', '--nolo-code', '0xa90', '--nor-ids', '0x89 0x8874', '--c0r', C0R, '--map',
                        os.path.join(ROOT, 'tools', 'cmt', 'rm1-cmt.map'), '--out', out, '--secs', '6'],
                       capture_output=True, timeout=200)
        cls.xti = subprocess.run([sys.executable, os.path.join(ROOT, 'tools', 'cmt', 'xti.py'),
                                  os.path.join(out, 'access.log.stream')], capture_output=True, text=True).stdout
        cls.log = open(os.path.join(out, 'access.log'), errors='replace').read()
        shutil.rmtree(out, ignore_errors=True)

    def test_regression_nolo_starts_mcusw(self):
        # bugs: NOLO started at the N95's offset (undefined instruction at once); its PLL locks are bit 0 of
        # 0x20032d20.. ; with chip revision 1.1 it hands MCUSW to an unmodelled ROM service and parks
        self.assertIn('BSE: bse_pre_init(', self.xti)

    def test_regression_arm926_and_mmu(self):
        # bug: on the ARM1136 MCUSW's "mrc p15, 0, pc, c7, c14, 3" cache loop was undefined
        self.assertIn('BSE: MMU switched on, R/O offset 0xEFF00000', self.xti)

    def test_regression_rom_call_through_read_only_window(self):
        # bug: the ROM stub wrote its arguments to 0xfffff000, invalid in MCUSW's page table: DATA ABORT in the stub
        self.assertNotIn('DATA ABORT', self.xti)
        self.assertIn('BOOTROM ffff1209', self.log)

    def test_mtc_start_up_reaches_os_init(self):
        self.assertIn('MTC:SU:os_init()', self.xti)

    def test_regression_trace_channels_and_pmm_flash(self):
        # bugs: the trace window missed channel 0x2016b000 (the reset reason was invisible); with the N95's NOR
        # id (Intel 0x8809 = MCUSW flash device index 8) pmm_data.c:917 asserted "flash_dev_ok == 1": the
        # 6630's PMM tables are for device indexes 6, 3, 5 (Intel 0x8874 = index 3)
        self.assertNotIn('pmm_data.c', self.xti)
        self.assertIn('MTC:SU:Resume PMM_TASK', self.xti)

    def test_regression_secure_value_read(self):
        # the ROM service id is read physically (r0 = PA in flash, MMU on): it came back as zeros, fn 0x00
        self.assertIn('BOOTROM ffff1209 fn=0x18', self.log)

    def test_mtc_reaches_its_idle_loop(self):
        self.assertIn('MTC:SU:mtc_idle_loop()', self.xti)


if __name__ == '__main__':
    unittest.main()
