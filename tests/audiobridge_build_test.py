#!/usr/bin/env python3
"""Build checks of our aamdaif.dll ROM blob (src/adaptation/audiobridge/aamdaif, docs/hostbridge/audio.md).

Regression "Pure virtual 174" (2026-12-01): the observer interface the links call (MLinkObserver) was declared in an
anonymous namespace with no implementation in the file, so GCC proved every call through it pure and emitted direct
calls to __cxa_pure_virtual; the audio processing engine panicked "Pure virtual 174" on the first buffer. The blob must
contain no direct call to __cxa_pure_virtual. Also: the module stays a ROM blob (12 exports, no writable data) and the
slot-3 thunk tail-calls (no frame of ours under the original factory's leaves).
Skipped when the blob has not been built (tools/recovered/build.py aamdaif.dll --device nokia-808-rm807
--variant audio-hostbridge --module-dir src/adaptation/audiobridge/aamdaif).
"""
import glob
import os
import re
import subprocess
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
GCC = os.path.join(os.path.expanduser(os.environ.get('GCC14', '~/gcc-builds/gcc-14.2.0')), 'bin', 'arm-none-symbianelf-')
ELFS = glob.glob(os.path.join(ROOT, 'build', 'roms', 'nokia-808-rm807', '*', 'recovered', 'aamdaif', 'aamdaif.elf'))
SRC = os.path.join(ROOT, 'src', 'adaptation', 'audiobridge', 'aamdaif', 'src', 'aamdaif.cpp')


class AamdaifSource(unittest.TestCase):
    def test_observer_interface_not_in_anonymous_namespace(self):
        src = open(SRC).read()
        anon = src.index('namespace {')
        self.assertLess(src.index('class MLinkObserver'), anon,
                        'MLinkObserver inside the anonymous namespace makes GCC call __cxa_pure_virtual')

    def test_no_leaving_calls(self):
        src = open(SRC).read()
        code = re.sub(r'//[^\n]*', '', src)
        for bad in (r'User::Leave\(', r'\bTRAPD?\(', r'CleanupStack::', r'new \(ELeave\)'):
            self.assertIsNone(re.search(bad, code), 'a ROM blob has no unwind tables: %s' % bad)

    def test_thunk_tail_calls(self):
        src = open(SRC).read()
        thunk = src[src.index('HbCreateLink:'):src.index('1:	b HbCreateHostLink')]
        self.assertIn('bx r2', thunk)
        self.assertNotIn('blx', thunk)


class AudioRomChoice(unittest.TestCase):
    """QEMU's default ROM keeps the original audio (a QEMU phone plays through syborg-snd); the Pixel bundle runs the
    `pixel` variant, which has our aamdaif (H-audio-hostbridge)"""
    def test_default_omits_pixel_restores(self):
        import tomllib
        m = tomllib.load(open(os.path.join(ROOT, 'models', 'nokia-808-rm807', 'model.toml'), 'rb'))
        self.assertIn('H-audio-hostbridge', m['rom']['omit_patches'])
        self.assertIn('H-audio-rawhwdevice', m['rom']['omit_patches'], 'the rawhwdevice experiment never in a ROM')
        self.assertIn('H-audio-hostbridge', m['rom']['variants']['pixel']['restore_patches'])
        self.assertNotIn('H-audio-rawhwdevice', m['rom']['variants']['pixel'].get('restore_patches', []))

    def test_bundle_variant_from_host_profile(self):
        import sys
        sys.path.insert(0, os.path.join(ROOT, 'tools', 'hosted'))
        import importlib.util
        spec = importlib.util.spec_from_file_location('device_bundle', os.path.join(ROOT, 'tools', 'hosted', 'device-bundle.py'))
        db = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(db)
        self.assertEqual(db.bundle_variant('google-sargo'), 'pixel')
        self.assertIsNone(db.bundle_variant(None))
        self.assertIsNone(db.bundle_variant('no-such-host'))


@unittest.skipUnless(ELFS and os.path.exists(GCC + 'objdump'), 'blob not built')
class AamdaifBlob(unittest.TestCase):
    def dis(self):
        return subprocess.run([GCC + 'objdump', '-d', ELFS[0]], capture_output=True, text=True, check=True).stdout

    def test_no_direct_pure_virtual_call(self):
        self.assertIsNone(re.search(r'\bbl\w*\s+\S+\s+<__cxa_pure_virtual>', self.dis()))

    def test_no_writable_data(self):
        out = subprocess.run([GCC + 'size', '-A', ELFS[0]], capture_output=True, text=True, check=True).stdout
        rw = sum(int(l.split()[1]) for l in out.splitlines() if l.split()[:1] in (['.data'], ['.bss']))
        self.assertEqual(rw, 0)


if __name__ == '__main__':
    unittest.main()
