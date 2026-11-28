#!/usr/bin/env python3
"""Regression (2026-11-26): black N-Gage UI on the 701 Delight; the cause was a missing EGL extension.

Belle FP2's ALF renderer (huirenderpluginvg.dll, CHuiVg10RenderSurface::CreateSurface) checks, in EwSrv
(SID 0x10003b20), whether EGL_EXTENSIONS contains EGL_NOK_window_type_eglwindowbase. If it does, ALF wraps its
window in an REglStandAloneWindow (eglwindow.dll), whose observer hands the surface to ALF's compositor, as on
the real phone: the window server's scene has no surface window (ngprobe on a real 603). Without the extension,
ALF gives EGL its plain RWindow and the surface becomes that window's background. That window's screen device
never follows a landscape mode switch, so the window server conceals it and the whole UI goes black.
docs/research/ngage-701-black-ui.md.
  python3 tests/egl_windowbase_test.py"""
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
EXT = 'EGL_NOK_window_type_eglwindowbase'
# Belle FP2 devices whose ALF renderer has the eglwindow route (the 701 Delight runs the 808's image)
FP2 = ('nokia-701-rm774', 'nokia-808-rm807', 'nokia-701-rm774-delight')


def device(*args):
    return subprocess.run([sys.executable, '-I', str(ROOT / 'tools/device.py'), *args], cwd=ROOT,
                          capture_output=True, text=True)


class Profile(unittest.TestCase):
    def test_fp2_profiles_advertise_eglwindowbase(self):
        """The 701 and 808 profiles list the extension, as the real phone's EGL does (eglprobe)."""
        for dev in FP2:
            r = device('get', dev, 'gl.identity.egl_extensions')
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn(EXT, r.stdout.split(), dev)

    def test_listed_on_the_real_phone(self):
        """We only list extensions the real phone lists (H-egl-extensions); the FP2-line capture has it."""
        ev = ROOT / 'build/evidence/eglprobe/n8-delight-real-1.txt'
        if not ev.exists():
            self.skipTest('no eglprobe evidence on this machine')
        self.assertIn(EXT, ev.read_text(errors='replace'))


class Glue(unittest.TestCase):
    """The extension promises that eglCreateWindowSurface takes an REglWindowBase; src/khr/eglos.cpp does that."""
    src = (ROOT / 'src/khr/eglos.cpp').read_text()

    def test_eglwindowbase_recognised(self):
        """An REglWindowBase has 0xFFFFFFFF in word 1, where an RWindowBase keeps its buffer pointer
        (eglwindow.dll: the base constructor stores -1 there and the type test compares it)."""
        self.assertRegex(self.src, r'\[1\] == 0xFFFFFFFFu \? \(REglWindowIf \*\)aWindow : NULL')

    def test_vtable_order(self):
        """SetBackgroundSurface is virtual slot 5 (offset 0x14), RemoveBackgroundSurface slot 6 (0x18), as
        eglwindow.dll's dispatchers call them."""
        body = self.src[self.src.index('class REglWindowIf {'):]
        body = body[:body.index('};')]
        slots = re.findall(r'virtual [^;]*? (\w+)\(', body)
        self.assertEqual(slots[:7], ['IsValid', 'SizeInPixels', 'SizeInTwips', 'ScreenNumber',
                                     'SetBackgroundColor', 'SetBackgroundSurface', 'RemoveBackgroundSurface'])

    def test_surface_goes_to_the_eglwindow(self):
        """For an REglWindowBase the surface goes through its SetBackgroundSurface (the ALF observer), never
        RWindowBase::SetBackgroundSurface on the window."""
        self.assertIn('r = c->iEglWindow->SetBackgroundSurface(cfg, ETrue);', self.src)


class Firmware(unittest.TestCase):
    def test_renderer_gates_on_the_extension(self):
        """Every built FP2 device whose ALF renderer names the extension must list it in its profile."""
        checked = 0
        for dev in FP2:
            r = device('paths', dev)
            dirs = dict(l.split(None, 1) for l in r.stdout.splitlines() if ' ' in l.strip())
            rofs1 = Path(dirs.get('dir', '').strip()) / 'rofs1.img'
            if not rofs1.exists():
                continue
            with tempfile.TemporaryDirectory() as t:
                dll, elf = Path(t) / 'r.dll', Path(t) / 'r.elf'
                x = subprocess.run([sys.executable, '-I', str(ROOT / 'tools/rofs.py'), '--extract',
                                    'sys/bin/huirenderpluginvg.dll', str(dll), str(rofs1)], capture_output=True)
                if x.returncode or not dll.exists():
                    continue
                subprocess.run([sys.executable, '-I', str(ROOT / 'tools/e32load.py'), str(dll), str(elf)],
                               capture_output=True)
                if not elf.exists():
                    continue
                if EXT.encode() not in elf.read_bytes():
                    continue
            ext = device('get', dev, 'gl.identity.egl_extensions').stdout.split()
            self.assertIn(EXT, ext, dev)
            checked += 1
        if not checked:
            self.skipTest('no FP2 device built on this machine')


if __name__ == '__main__':
    unittest.main()
