#!/usr/bin/env python3
"""The 808's idle screen on a host panel (src/qemu-syborg/hw/arm/syborg_gl_present.h sygl_panel_state, sygl_band_rect,
sygl_band_mask; docs/research/808-idle-screen.md). At idle the 808's big-clock screensaver puts the display in partial
mode (a band of rows lit, moved every minute against burn-in) and then switches the display light off. Bug 2026-12-01:
the Pixel 3a (OLED) went fully black (DPMS off) instead of keeping the clock band lit. Now: light off + partial mode on
an OLED host = idle (panel on, only the band drawn, the key strip black); on an LCD host or without partial mode = dark.
  python3 tests/oled_idle_test.py"""
import os, subprocess, sys, tempfile, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = r'''
#include <stdio.h>
#include "syborg_gl_present.h"
int main(void) {
    char op;
    while (scanf(" %c", &op) == 1) {
        if (op == 's') {            /* light_off partial oled -> state */
            int off, oled; unsigned partial;
            scanf("%d %u %d", &off, &partial, &oled);
            printf("%d\n", sygl_panel_state(off, partial, oled));
        } else {                    /* pw ph sw sh mode start end -> have x y w h | n masks */
            int pw, ph, sw, sh, r[4] = { 0, 0, 0, 0 }, m[4][4];
            unsigned mode, start, end;
            scanf("%d %d %d %d %u %u %u", &pw, &ph, &sw, &sh, &mode, &start, &end);
            SyglPlace p = sygl_place(pw, ph, sw, sh, 1);
            int have = sygl_band_rect(p, sw, sh, mode, start, end, r);
            int n = sygl_band_mask(pw, ph, have, r, m);
            printf("%d %d %d %d %d %d", have, r[0], r[1], r[2], r[3], n);
            for (int i = 0; i < n; i++) printf(" %d %d %d %d", m[i][0], m[i][1], m[i][2], m[i][3]);
            printf("\n");
        }
    }
    return 0;
}
'''
LIT, IDLE, DARK = 0, 1, 2
PANEL = (1080, 2220, 360, 640)      # the Pixel 3a, the stock 808 at 3x (picture rows 0..1919, the strip below)
_exe = None


def run(lines):
    global _exe
    if not _exe:
        d = tempfile.mkdtemp(prefix='oled-idle-')
        c, _exe = os.path.join(d, 't.c'), os.path.join(d, 't')
        open(c, 'w').write(SRC)
        r = subprocess.run([os.environ.get('CC', 'cc'), '-O1', '-Wall', '-I',
                            os.path.join(ROOT, 'src/qemu-syborg/hw/arm'), '-o', _exe, c], capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
    out = subprocess.run([_exe], input='\n'.join(lines) + '\n', capture_output=True, text=True).stdout
    return [list(map(int, l.split())) for l in out.strip().split('\n')]


def state(off, partial, oled):
    return run(['s %d %d %d' % (off, partial, oled)])[0][0]


def band(mode, start, end, geom=PANEL):
    v = run(['b %d %d %d %d %d %d %d' % (geom + (mode, start, end))])[0]
    return v[0], tuple(v[1:5]), [tuple(v[6 + 4 * i:10 + 4 * i]) for i in range(v[5])]


def covered(masks, x, y):
    return any(mx <= x < mx + mw and my <= y < my + mh for mx, my, mw, mh in masks)


class PanelState(unittest.TestCase):
    def test_808_idle_clock_not_blanked_on_oled_host(self):
        # the screensaver's band (ctl 7 {60, 172}, PARTIAL_MODE on|full colour|rows = 7), then the light off
        self.assertEqual(state(1, 7, 1), IDLE)

    def test_lcd_host_still_blanks(self):
        self.assertEqual(state(1, 7, 0), DARK)

    def test_oled_without_partial_mode_blanks(self):
        # the display light off at the lock time-out with no screensaver (Screen saver: None): dark on any panel
        self.assertEqual(state(1, 0, 1), DARK)
        self.assertEqual(state(1, 6, 1), DARK)       # bits other than "on" do not count

    def test_light_on_is_lit(self):
        for partial in (0, 7):
            for oled in (0, 1):
                self.assertEqual(state(0, partial, oled), LIT)


class Band(unittest.TestCase):
    def test_808_band_rows_on_the_pixel(self):
        have, r, masks = band(7, 60, 172)
        self.assertEqual(have, 1)
        self.assertEqual(r, (0, 180, 1080, 339))     # rows 60..172 at 3x: panel rows 180..518
        self.assertFalse(covered(masks, 540, 180))
        self.assertFalse(covered(masks, 540, 518))
        self.assertTrue(covered(masks, 540, 179))
        self.assertTrue(covered(masks, 540, 519))

    def test_key_strip_is_black_in_idle(self):
        _, _, masks = band(7, 60, 172)
        for x in (10, 540, 1070):
            for y in (1920, 2000, 2219):              # the strip: rows below the 3x picture
                self.assertTrue(covered(masks, x, y), (x, y))

    def test_band_moves_per_minute(self):
        # the screensaver moves the band 5 rows each minute (QEMU log: {60,172} then {65,177})
        _, r1, m1 = band(7, 60, 172)
        _, r2, m2 = band(7, 65, 177)
        self.assertEqual(r2[1] - r1[1], 15)
        self.assertEqual(r2[3], r1[3])
        self.assertTrue(covered(m2, 540, 181))       # the old band's top is black now
        self.assertFalse(covered(m2, 540, 530))

    def test_band_to_the_last_row_and_beyond(self):
        have, r, _ = band(7, 600, 700)                # clamped to the picture's last row
        self.assertEqual((have, r[1] + r[3]), (1, 1920))
        self.assertEqual(band(7, 640, 700)[0], 0)    # starts below the picture: no band

    def test_no_band_masks_the_whole_panel(self):
        have, _, masks = band(0, 60, 172)
        self.assertEqual((have, masks), (0, [(0, 0, 1080, 2220)]))
        self.assertEqual(band(7, 172, 60)[0], 0)     # start after end

    def test_columns_band(self):
        # an N95-style band of picture columns (mode bit 2 clear): columns 100..199 of a 360-wide picture at 3x
        have, r, masks = band(3, 100, 199)
        self.assertEqual((have, r), (1, (300, 0, 300, 1920)))
        self.assertTrue(covered(masks, 299, 500) and covered(masks, 600, 500) and covered(masks, 450, 2000))
        self.assertFalse(covered(masks, 450, 500))



class HostedWindow(unittest.TestCase):
    def test_808_idle_band_in_the_hosted_window(self):
        # bug 2026-12-01: tools/hosted/phone.py showed the GL server's whole frame (from the channel) while the board's
        # composed screen showed only the band: in partial mode the window must take the board's copy
        import importlib.util, struct
        spec = importlib.util.spec_from_file_location('hphone', os.path.join(ROOT, 'tools/hosted/phone.py'))
        ph = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(ph)
        chan = bytearray(4096)
        self.assertFalse(ph.gl_partial_active(chan))
        struct.pack_into('<I', chan, 178 * 4, 7)
        self.assertTrue(ph.gl_partial_active(chan))
        struct.pack_into('<I', chan, 178 * 4, 6)
        self.assertFalse(ph.gl_partial_active(chan))


if __name__ == '__main__':
    unittest.main(verbosity=1)
