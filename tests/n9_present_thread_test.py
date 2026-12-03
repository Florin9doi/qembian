#!/usr/bin/env python3
"""The GL server's --present-thread on the N9 (2026-12-03, "eglSwapBuffers holds the server ~21 ms a frame"): TI's
eglSwapBuffers waits until the GPU has drawn the frame, so the window's swap and page flip moved to a thread of their
own (syborg_gl.c syborg_gl_present_frame, glserver.c present_thread) and the server answers the phone meanwhile.

Needs the phone (N9_LIVE=1; it stops the 808 there: the replay needs the panel): tools/hosted/n9/ptcheck.sh replays the
boot journal with --window-bound and with --present-thread and grabs the panel's last frame. Checks: both runs end
cleanly with every present; the present thread's frame is the old path's frame: same size, not shifted by a pixel
(the frame texture is copied 1:1), and equal up to filtering (the scaled layer drawn into a texture instead of the
window rounds differently on edges: measured mean 0.57 of 765, max 129 on 0.06% of the pixels) [inferred: the
rounding of the 1.333x bilinear scale, not a fault: no row, column or pixel shift].
Without the phone: the source checks only."""
import os, subprocess, sys, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
N9 = os.path.join(ROOT, 'tools/hosted/n9')
LIVE = os.environ.get('N9_LIVE') == '1'


def n9sh(cmd, t=60):
    return subprocess.run([sys.executable, os.path.join(N9, 'n9sh.py'), cmd, str(t)], capture_output=True,
                          text=True, timeout=t + 30).stdout.replace('\r', '')


def pull(path):
    import base64, gzip
    out = n9sh('gzip -c %s | base64' % path, 50)
    b64 = ''.join(l for l in out.splitlines() if l and all(c.isalnum() or c in '+/=' for c in l))
    return gzip.decompress(base64.b64decode(b64))


def ppm(data):
    import numpy as np
    head = data[:32].split()
    w, h = int(head[1]), int(head[2])
    return np.frombuffer(data[len(data) - w * h * 3:], np.uint8).reshape(h, w, 3).astype(int)


class Source(unittest.TestCase):
    def test_window_target_is_the_frame_texture(self):
        with open(os.path.join(ROOT, 'src/qemu-syborg/hw/arm/syborg_gl.c')) as f:
            src = f.read()
        self.assertIn('gls_pf_target(ww, wh);', src)
        i = src.index('if (syborg_gl_present_frame) {\n            /* --present-thread')
        tail = src[i:i + 600]
        self.assertIn('glFlush();', tail)               # kicked, not waited for
        self.assertNotIn('glFinish', tail)
        self.assertIn('gls_pf_slot ^= 1;', tail)        # two frame textures, used in turn

    def test_present_thread_waits_only_for_its_slot(self):
        with open(os.path.join(ROOT, 'src/hosted/glserver/glserver.c')) as f:
            src = f.read()
        self.assertIn('while (PfBusy[slot])', src)
        th = src[src.index('static void *present_thread'):src.index('static int present_start')]
        self.assertLess(th.index('eglSwapBuffers'), th.index('PfBusy[j.slot] = 0'))   # free after its swap
        self.assertIn('pthread_mutex_lock(&KLock);\n        kms_after_swap();', th)
        self.assertNotIn('glBindFramebuffer(', th.replace('epoxy_glBindFramebuffer(', ''))  # no main-thread caches

    def test_present_thread_refuses_the_window_bound_server(self):
        with open(os.path.join(ROOT, 'src/hosted/glserver/glserver.c')) as f:
            src = f.read()
        st = src[src.index('static int present_start'):]
        self.assertIn('syborg_gl_nosurf == s->wsurf', st[:400])


@unittest.skipUnless(LIVE, 'needs the N9 (N9_LIVE=1; stops the 808 there)')
class OnThePhone(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        subprocess.run([sys.executable, os.path.join(N9, 'pushfiles.py'), '/mnt/q/bundle',
                        os.path.join(N9, 'ptcheck.sh')], capture_output=True, timeout=60)
        cls.out = n9sh('sh /mnt/q/bundle/ptcheck.sh %s' % os.environ.get('N9_GLSERVER', ''), 280)
        cls.res = {}
        for l in cls.out.splitlines():
            p = l.split()
            if p[:1] == ['PTCHECK']:
                cls.res[p[1]] = dict(rc=int(p[3]), presents=int(p[5]), seconds=float(p[7]))

    def test_both_modes_end_cleanly_with_every_present(self):
        wb, pt = self.res.get('window-bound'), self.res.get('present-thread')
        self.assertTrue(wb and pt, self.out[-2000:])
        self.assertEqual(wb['rc'], 0)
        self.assertEqual(pt['rc'], 0)
        self.assertGreater(wb['presents'], 100)
        self.assertEqual(pt['presents'], wb['presents'])

    def test_panel_shows_the_same_frame(self):
        import numpy as np
        a, b = ppm(pull('/tmp/ptcheck-present-thread.ppm')), ppm(pull('/tmp/ptcheck-window-bound.ppm'))
        self.assertEqual(a.shape, b.shape)
        h, w = a.shape[:2]
        d0 = np.abs(a[2:h - 2, 2:w - 2] - b[2:h - 2, 2:w - 2]).sum()
        for dy, dx in ((-1, 0), (1, 0), (0, -1), (0, 1)):       # not shifted: the 1:1 copy picks no neighbour texel
            dn = np.abs(a[2 + dy:h - 2 + dy, 2 + dx:w - 2 + dx] - b[2:h - 2, 2:w - 2]).sum()
            self.assertLess(d0 * 5, dn, 'shifted by (%d, %d)?' % (dx, dy))
        diff = np.abs(a - b).sum(2)
        self.assertLess(diff.mean(), 2.0)                       # filtering only (measured 0.57)
        self.assertLess((diff > 64).mean(), 0.01)               # < 1% of the pixels visibly different (0.06%)


if __name__ == '__main__':
    unittest.main()
