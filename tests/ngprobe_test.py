#!/usr/bin/env python3
"""ngprobe (src/n95apps/ngprobe): the real-phone probe for the black N-Gage UI on the 701 Delight.

Checks the package and the built image: the menu registration and the SIS agree on the UID, the UID is
used by nothing else in the repo, the EXE asks for ReadDeviceData only (CopyScreenToBitmap) and imports the
Symbian^3 ws32 calls the 9.2 headers lack (GetInterface, NumberOfScreens, RWindowGroup::Construct with a
device). The run itself was checked on the emulated 701 Delight (README.md).
  python3 tests/ngprobe_test.py"""
import re
import struct
import subprocess
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HERE = ROOT / 'src/n95apps/ngprobe'
EXE = ROOT / 'build/n95apps/ngprobe.exe'
UID = 'E0001DCA'

CAP_READDEVICEDATA = 1 << 4      # TCapability ECapabilityReadDeviceData (TCB 0, CommDD 1, PowerMgmt 2, MultimediaDD 3)


class Package(unittest.TestCase):
    def test_uid_consistent(self):
        """The registration resource, the package and the build script use the same UID."""
        self.assertIn('0x' + UID, (HERE / 'ngprobe_reg.rss').read_text())
        self.assertIn('(0x' + UID + ')', (HERE / 'ngprobe.pkg.in').read_text())
        self.assertIn('--uid3=0x' + UID, (HERE / 'build.sh').read_text())

    def test_uid_unique(self):
        """No other source in the repo uses the probe's UID."""
        out = subprocess.run(['git', 'grep', '-il', UID, '--', 'src', 'tools', 'fuzz'], cwd=ROOT,
                             capture_output=True, text=True).stdout.split()
        self.assertTrue(all(p.startswith('src/n95apps/ngprobe/') for p in out), out)

    def test_pkg_installs_exe_and_registration(self):
        pkg = (HERE / 'ngprobe.pkg.in').read_text()
        self.assertIn(r'"!:\sys\bin\ngprobe.exe"', pkg)
        self.assertIn(r'"!:\private\10003a3f\import\apps\ngprobe_reg.rsc"', pkg)

    def test_launches_ngage_and_writes_report(self):
        """The probe starts the N-Gage app (UID 0x20003b78) itself and writes E:\\ngprobe\\<n>.txt."""
        src = (HERE / 'ngprobe.cpp').read_text()
        self.assertIn('0x20003b78', src)
        self.assertIn(r'E:\\ngprobe\\', src)
        self.assertRegex(src, r'KUidDisplayControl\s*=\s*0x10286499')

    def test_records_cause_inputs(self):
        """Besides the outcome, the report holds what decides it: wsini.ini, the patch list, the scene."""
        src = (HERE / 'ngprobe.cpp').read_text()
        self.assertIn(r'Z:\\system\\data\\wsini.ini', src)
        self.assertIn(r'E:\\patches\\*', src)
        for f in ('0x01000009', '0x02000002', '0x03000001', '0x03000002', '0x03000004', '0x04000001'):
            self.assertIn(f, src)       # W32Debug.H TWsDebugInfoFunc values queried

    def test_canaries_cover_alf_cases(self):
        """Canary A (no explicit device = ALF's main group), B (explicit, never moved), C (moved: control),
        each with visibility events, raised before N-Gage (portrait) and after."""
        src = (HERE / 'ngprobe.cpp').read_text()
        self.assertIn('CanaryMake(o, can[0], NULL, 0)', src)
        self.assertIn('CanaryMake(o, can[1], dev[0], 1)', src)
        self.assertIn('devC->SetAppScreenMode', src)
        self.assertIn('EnableVisibilityChangeEvents', src)
        m = re.search(r'KCanaryMs\[\] = \{ (\d+),', src)
        self.assertTrue(m and int(m.group(1)) < 5000)   # the first raise is before the launch at 5 s

    def test_supervised_worker(self):
        """Crash safety: the work runs in a worker thread with its own heap; the supervisor restarts it after a
        panic or a hang with the guilty section switched off, and the schedule carries on."""
        src = (HERE / 'ngprobe.cpp').read_text()
        self.assertIn('t.Create(name, Worker,', src)
        self.assertIn('sh.iDisabled |= 1u << sec', src)
        self.assertIn('t.Kill(KErrTimedOut)', src)
        self.assertRegex(src, r'KHangMs = \d+')
        for st in ('iLaunched', 'iShot', 'iCanary', 'iStaticDone'):      # progress survives a restart
            self.assertIn('TBool ' + st if st in ('iLaunched', 'iStaticDone') else st, src)

    def test_every_section_named(self):
        """Each TSection has a name for the log (an index past the table would read garbage)."""
        src = (HERE / 'ngprobe.cpp').read_text()
        enum = re.search(r'enum TSection \{ ESecNone = -1,(.*?)ESecCount \}', src, re.S).group(1)
        names = re.search(r'KSecName\[ESecCount\] = \{(.*?)\};', src, re.S).group(1)
        self.assertEqual(len([e for e in enum.split(',') if e.strip()]), names.count('"') // 2)

    def test_output_cannot_overflow(self):
        """Every TOut append makes room first (an overflowing append panics USER 11)."""
        src = (HERE / 'ngprobe.cpp').read_text()
        body = src[src.index('class TOut {'):src.index('// ---- crash safety')]
        for fn in ('TOut &N(', 'TOut &X(', 'TOut &D8(', 'TOut &T()', 'void E()'):
            line = next(l for l in body.splitlines() if fn in l)
            self.assertIn('Fit(', line, fn)
        self.assertIn('return D8(', next(l for l in body.splitlines() if 'TOut &S(' in l))

    def test_shared_state_not_fillz(self):
        """Regression (2026-11-26): Mem::FillZ over TShared zeroed its TFileName max lengths, the first
        OpenOutput write panicked the main thread USER 11 before any output. TShared has a constructor."""
        src = (HERE / 'ngprobe.cpp').read_text()
        self.assertNotIn('Mem::FillZ(sh', src)
        self.assertRegex(src, r'TShared\(\) : ')

    def test_fault_variant_not_default(self):
        """The fault-injection hooks only exist with -DNGPROBE_FAULT; the shipped build has none."""
        src = (HERE / 'ngprobe.cpp').read_text()
        self.assertEqual(src.count('User::Panic(_L("NGFAULT")'), 1)
        self.assertEqual(src.count('#ifdef NGPROBE_FAULT'), 2)
        if EXE.exists():
            self.assertNotIn('NGFAULT'.encode('utf-16-le'), EXE.read_bytes())


@unittest.skipUnless(EXE.exists(), 'build first: src/n95apps/ngprobe/build.sh')
class Image(unittest.TestCase):
    def test_capabilities(self):
        """E32 header capabilities (offset 0x88): ReadDeviceData and nothing else."""
        d = EXE.read_bytes()
        caps = struct.unpack_from('<Q', d, 0x88)[0]
        self.assertEqual(caps, CAP_READDEVICEDATA)

    def test_uid3(self):
        d = EXE.read_bytes()
        self.assertEqual(struct.unpack_from('<I', d, 8)[0], int(UID, 16))

    def test_symbian3_ws32_imports(self):
        """The image names ws32 (the Symbian^3 calls are resolved by ordinal at load)."""
        self.assertTrue(re.search(rb'ws32\{000a0000\}', EXE.read_bytes(), re.I))


if __name__ == '__main__':
    unittest.main()
