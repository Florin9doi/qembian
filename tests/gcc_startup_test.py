#!/usr/bin/env python3
"""GCC 14 guest builds start through the SDK's own eexe.lib / edll.lib + usrt2_2.lib (2026-11-24).

Bug it guards: the GCC scripts linked a hand-written startup.s instead, so the images had no exception
descriptor (E32 header iExceptionDescriptor = 0, no Symbian$$CPP$$Exception$$Descriptor). drtaeabi then
finds no unwind table for the image's frames and the first Leave through them dies USER-EXEC 3
(tools/probes/ehprobe on the N95). The SDK's startup objects carry the descriptor; GCC 14 symbianelf's
linker script defines the RVCT-named symbols it needs (Image$$ER_RO$$Base/Limit, .ARM.exidx$$Base/Limit).
docs/research/clang-apps.md "GCC 14 default". The on-phone half is tools/probes/ehprobe.
  python3 tests/gcc_startup_test.py"""
import os
import re
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SDK = Path(os.environ.get('S60SDK', Path.home() / 'work/S60_3rd_FP1/Epoc32'))
GCC = Path(os.environ.get('GCC14', Path.home() / 'gcc-builds/gcc-14.2.0')) / 'bin/arm-none-symbianelf'
HAVE = (SDK / 'release/armv5/urel/eexe.lib').exists() and Path(str(GCC) + '-ld').exists()

# GCC scripts that make E32 images: (script, startup library). pvr2dif (freestanding, no SDK, no C++),
# sygl/gcebe (raw ROM blobs) and nos-standin (EKA1) have no E32 startup.
SCRIPTS = [(s, 'eexe.lib') for s in (
    'src/n95apps/devagent/build.sh', 'src/n95apps/wgprobe/build.sh', 'src/n95apps/dsbtest/build.sh',
    'src/n95apps/isiprobe/build.sh', 'src/n95apps/alfsw/build.sh', 'src/n95apps/eglprobe/build.sh',
    'src/n95apps/glprobe1/build.sh', 'src/n95apps/playfile/build.sh', 'src/n95apps/netap/build.sh',
    'tools/probes/glsec/build.sh', 'tools/probes/cf/build-cfprobe.sh', 'tools/probes/cf/build-chprobe.sh',
    'tools/probes/ehprobe/build.sh')] + [(s, 'edll.lib') for s in ('src/n95apps/uiprobe/build.sh', 'src/khr/build.sh')]

# images the scripts above write to build/n95apps (checked when present)
IMAGES = ['devagent.exe', 'dafs.exe', 'boothook.exe', 'oracle.exe', 'sisinst.exe', 'dbset.exe', 'wgprobe.exe',
          'dsbtest.exe', 'isiprobe.exe', 'alfsw.exe', 'eglprobe.exe', 'glprobe1.exe', 'playfile.exe', 'netap.exe',
          'netallow.exe', 'glsec.exe', 'cfprobe.exe', 'chprobe.exe', 'ehprobe.exe', 'uiprobe.dll']


def exception_descriptor(path):
    """(header field, the 4 descriptor words or None) of an E32 image (V header)."""
    d = Path(path).read_bytes()
    comp, flags = struct.unpack_from('<I', d, 0x1c)[0], struct.unpack_from('<I', d, 0x2c)[0]
    assert (flags >> 24) & 0xf == 2, '%s: not a V-format header' % path
    ex = struct.unpack_from('<I', d, 0x90)[0]
    if not ex & 1 or comp:
        return ex, None
    code = struct.unpack_from('<I', d, 0x64)[0]
    return ex, struct.unpack_from('<4I', d, code + (ex & ~1))


class GccScriptsUseSdkStartup(unittest.TestCase):
    def test_no_hand_written_startup_in_gcc_links(self):
        """gcc_images_without_exception_descriptor: no GCC script links startup.o; each links the SDK's
        startup library and usrt2_2.lib."""
        for script, lib in SCRIPTS:
            text = (ROOT / script).read_text()
            with self.subTest(script=script):
                self.assertNotIn('startup.o', text)
                self.assertRegex(text, r'release/armv5/urel/%s"' % re.escape(lib))
                self.assertIn('release/armv5/urel/usrt2_2.lib"', text)

    def test_clang_twins_keep_their_startup(self):
        """The opt-in clang builds still use startup.s (lld does not define the RVCT region symbols)."""
        for script, _ in SCRIPTS:
            twin = ROOT / re.sub(r'(build(-\w+)?)\.sh$', r'\1-clang.sh', script)
            if twin.exists():
                with self.subTest(twin=str(twin)):
                    self.assertIn('startup', twin.read_text())

    def test_uiprobe_fault_helpers_outside_startup(self):
        """uiprobe's setjmp helpers live in fault.s: kept in startup.s, the GCC link would need startup.o,
        whose _E32Dll would win over edll.lib's and drop the descriptor."""
        here = ROOT / 'src/n95apps/uiprobe'
        self.assertNotIn('uiprobe_setjmp', (here / 'startup.s').read_text())
        self.assertIn('uiprobe_setjmp', (here / 'fault.s').read_text())
        for s in ('build.sh', 'build-clang.sh'):
            self.assertIn('fault.s', (here / s).read_text())


@unittest.skipUnless(HAVE, 'needs GCC 14 symbianelf ($GCC14) and the S60 3rd FP1 SDK ($S60SDK)')
class SdkStartupLink(unittest.TestCase):
    def link(self, tmp, entry, startup, src):
        c = Path(tmp) / 'm.cpp'
        c.write_text(src)
        o = Path(tmp) / 'm.o'
        subprocess.run([str(GCC) + '-g++', '-c', '-march=armv5t', '-marm', '-mfloat-abi=soft', '-O2', '-fexceptions',
                        '-o', str(o), str(c)], check=True, capture_output=True)
        elf = Path(tmp) / 'm.elf'
        L = SDK / 'release/armv5'
        r = subprocess.run([str(GCC) + '-ld', '--target1-abs', '--no-undefined', '-nostdlib', '-shared',
                            '-Ttext', '0x8000', '-Tdata', '0x400000', '--default-symver', '--entry', entry,
                            '-u', entry, str(L / 'urel' / startup), str(o), str(L / 'urel/usrt2_2.lib'),
                            str(L / 'lib/euser.dso'), str(L / 'lib/scppnwdl.dso'), str(L / 'lib/drtaeabi.dso'),
                            '-o', str(elf)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        return elf

    def descriptor(self, elf):
        nm = subprocess.run([str(GCC) + '-nm', str(elf)], check=True, capture_output=True, text=True).stdout
        sym = {m.group(2): int(m.group(1), 16) for m in re.finditer(r'^([0-9a-f]+) \w (\S+)$', nm, re.M)}
        self.assertIn('Symbian$$CPP$$Exception$$Descriptor', sym)
        a = sym['Symbian$$CPP$$Exception$$Descriptor']
        dump = subprocess.run([str(GCC) + '-objdump', '-s', '--start-address=%#x' % a, '--stop-address=%#x' % (a + 16),
                               str(elf)], check=True, capture_output=True, text=True).stdout
        hexwords = dump.strip().splitlines()[-1].split()[1:5]
        words = [struct.unpack('<I', bytes.fromhex(w))[0] for w in hexwords]
        return sym, words

    def check(self, sym, words):
        # {exidx base, exidx limit, RO base | 1 (prel31 tables), RO limit}, all from the GNU ld script
        self.assertEqual(words[0], sym['.ARM.exidx$$Base'])
        self.assertEqual(words[1], sym['.ARM.exidx$$Limit'])
        self.assertEqual(words[2], sym['Image$$ER_RO$$Base'] | 1)
        self.assertEqual(words[3], sym['Image$$ER_RO$$Limit'])
        self.assertLess(words[0], words[1])

    def test_exe_gets_descriptor(self):
        """An EXE linked with eexe.lib + usrt2_2.lib (as every GCC script now does) has the descriptor."""
        with tempfile.TemporaryDirectory() as tmp:
            elf = self.link(tmp, '_E32Startup', 'eexe.lib', 'int E32Main() { return 0; }\n')
            self.check(*self.descriptor(elf))

    def test_dll_gets_descriptor(self):
        """A DLL linked with edll.lib + usrt2_2.lib has it too."""
        with tempfile.TemporaryDirectory() as tmp:
            elf = self.link(tmp, '_E32Dll', 'edll.lib', 'int f(int x) { return x + 1; }\n')
            self.check(*self.descriptor(elf))


class BuiltImages(unittest.TestCase):
    def test_built_gcc_images_have_descriptor(self):
        """Images in build/n95apps (if built): header field valid, RO base word = 0x8000 | 1."""
        seen = 0
        for name in IMAGES:
            p = ROOT / 'build/n95apps' / name
            if not p.exists():
                continue
            seen += 1
            ex, words = exception_descriptor(p)
            with self.subTest(image=name):
                self.assertTrue(ex & 1, 'no exception descriptor')
                if words:
                    self.assertEqual(words[2], 0x8001)
                    self.assertLess(words[0], words[1])
        if not seen:
            self.skipTest('nothing built in build/n95apps')


if __name__ == '__main__':
    unittest.main()
