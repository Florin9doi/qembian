#!/usr/bin/env python3
"""bug 2026-11-29 (C6-00, N-Gage Bounce KERN-EXEC 3): the d_display stand-in ignored the posting API (ctl 15/17), so
ctl 17 left the buffer address 0 and ngibackbuffer.dll wrote the game's frame to address 0. The stand-in now answers
as the C6-00's d_display.ldd (d_display.posting = 1). This compiles the shared create checks
(src/standins/d_display/posting_checks.h) on the host and runs them on the request the game sent (captured with gdb),
on the portrait case, and on each refusal; plus source checks for the wiring."""
import os, shutil, subprocess, sys, tempfile, unittest
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools'))
import device as D

CC = shutil.which('cc') or shutil.which('gcc') or shutil.which('clang')

# the game's create request (gdb at RBusLogicalChannel::DoControl(15), Bounce3D.exe on the C6-00)
SRC = [0x00001111, 0x00000001, 0x00000140, 0x000000f0, 0x01000004, 0x00010001, 0, 0x00000001, 0x000a0004]
DST = [0x00000001, 0x01e00050, 0x01680000, 0x01400000, 0x00f00000, 0, 0, 0x00640064,
       0x01400000, 0x00f00000, 0x00000001, 0, 0, 0, 0]

HARNESS = r'''
#include <stdio.h>
#include <stdlib.h>
typedef int TInt; typedef unsigned int TUint32; typedef short TInt16; typedef unsigned char TUint8;
#include "posting_checks.h"
int main(int argc, char** argv) {
  /* argv: 9 src words, 15 dst words, screen w, screen h (hex / decimal) */
  TUint32 s[9], d[15]; int i;
  for (i = 0; i < 9; i++) s[i] = (TUint32)strtoul(argv[1 + i], 0, 0);
  for (i = 0; i < 15; i++) d[i] = (TUint32)strtoul(argv[10 + i], 0, 0);
  int r = PostCheckSrc(s);
  if (r == 0) r = PostCheckDst(s, d, atoi(argv[25]), atoi(argv[26]));
  printf("%d\n", r);
  return 0;
}
'''


@unittest.skipUnless(CC, 'needs a host C compiler')
class CreateChecks(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp()
        c = os.path.join(cls.tmp, 'h.c')
        open(c, 'w').write(HARNESS)
        cls.exe = os.path.join(cls.tmp, 'h')
        subprocess.run([CC, '-O1', '-I', os.path.join(ROOT, 'src/standins/d_display'), c, '-o', cls.exe], check=True)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def run_checks(self, src=SRC, dst=DST, screen=(640, 360)):
        args = [hex(w) for w in src] + [hex(w) for w in dst] + [str(screen[0]), str(screen[1])]
        return int(subprocess.run([self.exe] + args, capture_output=True, text=True, check=True).stdout)

    def test_game_request_accepted_on_landscape_screen(self):
        self.assertEqual(self.run_checks(), 0)

    def test_game_request_too_big_on_portrait_screen(self):
        # the driver's only orientation-dependent check: x 80 + w 480 > 360
        self.assertEqual(self.run_checks(screen=(360, 640)), -40)

    def test_flag_conflicts(self):
        for flags in (0x1113, 0x1101, 0x1131, 0x1311, 0x3111, 0x1115, 0x1311 | 0x200):
            s = list(SRC); s[0] = flags
            self.assertEqual(self.run_checks(src=s), -2, hex(flags))

    def test_type_format_size_shorts(self):
        s = list(SRC); s[1] = 3
        self.assertEqual(self.run_checks(src=s), -19)
        s = list(SRC); s[4] = 0x1000005
        self.assertEqual(self.run_checks(src=s), -13)
        s = list(SRC); s[4] = 0x1000002
        self.assertEqual(self.run_checks(src=s), -4)
        s = list(SRC); s[2], s[3] = 640, 400            # 640*400*4 > 0xe1000
        self.assertEqual(self.run_checks(src=s), -40)
        s = list(SRC); s[2] = 321
        self.assertEqual(self.run_checks(src=s), -6)
        s = list(SRC); s[5] = 0x00010000
        self.assertEqual(self.run_checks(src=s), -41)

    def test_destination_checks(self):
        d = list(DST); d[1] = 0x00000050                # width 0
        self.assertEqual(self.run_checks(dst=d), -43)
        d = list(DST); d[3] = 0x01420000                # crop width 322 > source 320
        self.assertEqual(self.run_checks(dst=d), -6)
        d = list(DST); d[6] = 4                         # rotation
        self.assertEqual(self.run_checks(dst=d), -13)
        d = list(DST); d[2] = 0x01680002                # y 2 + 360 > 360
        self.assertEqual(self.run_checks(dst=d), -40)


class Wiring(unittest.TestCase):
    def test_standin_uses_the_shared_checks_and_config(self):
        s = open(os.path.join(ROOT, 'src/standins/d_display/d_display.cpp')).read()
        self.assertIn('#include "posting_checks.h"', s)
        self.assertIn('BoardConfigInt("d_display.posting", 0)', s)
        for call in ('PostCreate(aClient, this, a1)', 'PostGetBuffer(aClient, a1)', 'PostWait(aClient, this',
                     'EMapAttrUserRw'):
            self.assertIn(call, s)

    def test_only_the_c6_enables_posting(self):
        prof = D.load('nokia-c6-00-rm612')
        disp = [x for x in prof['standins'] if x['name'] == 'd_display'][0]
        self.assertEqual(disp.get('config', {}).get('posting'), 1)
        prof = D.load('nokia-5800-rm356')               # driver not read: stays off
        disp = [x for x in prof['standins'] if x['name'] == 'd_display'][0]
        self.assertNotIn('posting', disp.get('config', {}))


if __name__ == '__main__':
    unittest.main()
