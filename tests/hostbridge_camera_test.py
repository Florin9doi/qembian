#!/usr/bin/env python3
"""Host-bridge `camera` (docs/hostbridge/camera.md, hack H-camera-hostbridge):
- the protocol helpers our plug-in uses (src/adaptation/hbcamera/inc/hbcameramap.h, compiled for the host): INFO
  parsing, frame chunk parsing, viewfinder size choice, chunk-to-rows copy with a destination stride;
- tools/hostbridge/services/camera.py in fake mode: INFO, RESERVE (one holder per camera, release on close), the
  viewfinder (paced frames, chunked reads, stop cancels a waiting frame, offsets past the end), stills (JPEG and XRGB,
  chunked reads), SET, camera.json (no camera, a camera that does not open, a picture file), errors;
- the built plug-in (dll uid, ECom identity, imports of the CCameraPlugin base, no writable data) and the profile entries.
  python3 tests/hostbridge_camera_test.py"""
import json
import os
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HBCAM = os.path.join(ROOT, 'src/adaptation/hbcamera')
sys.path.insert(0, os.path.join(ROOT, 'tools/hostbridge/services'))
import camera as C  # noqa: E402

MAP_DRIVER = r'''
#include <stdio.h>
#include <string.h>
#include "hbcameramap.h"
using namespace HbCamera;
int main() {
    TU8 b[256]; memset(b, 0, sizeof b);
    Put32(b, 2); Put32(b + 4, 1); Put32(b + 8, 90); Put32(b + 12, 2);
    Put32(b + 16, 2592); Put32(b + 20, 1944); Put32(b + 24, 640); Put32(b + 28, 480);
    Put32(b + 32, 2); Put32(b + 36, 640); Put32(b + 40, 480); Put32(b + 44, 320); Put32(b + 48, 240);
    TInfo info;
    int r = ParseInfo(b, 52, info);
    printf("info %d %d %d %d %d %dx%d %d %dx%d\n", r, info.iCount, info.iFacing, info.iMount, info.iStill,
           info.iStillSize[0].iW, info.iStillSize[0].iH, info.iVf, info.iVfSize[1].iW, info.iVfSize[1].iH);
    printf("short %d %d\n", ParseInfo(b, 15, info), ParseInfo(b, 51, info));
    ParseInfo(b, 52, info);
    printf("pick %d %d %d\n", PickVfSize(info, 640, 360), PickVfSize(info, 1280, 720), PickVfSize(info, 100, 100));
    TInfo none; memset(&none, 0, sizeof none);
    printf("pick_none %d\n", PickVfSize(none, 640, 360));
    TU8 f[64]; memset(f, 0, sizeof f);
    Put32(f, 7); Put32(f + 4, 100); Put32(f + 8, 90);
    TFrameChunk c;
    int rc = ParseFrameChunk(f, 16 + 10, c);
    printf("chunk %d %d\n", rc, c.iLen);
    printf("chunk_past %d\n", ParseFrameChunk(f, 16 + 11, c));
    printf("chunk_short %d\n", ParseFrameChunk(f, 15, c));
    // a 4x3 frame of 2-byte pixels (8-byte rows) into a destination with a 12-byte stride, in two chunks
    TU8 src[24]; for (int i = 0; i < 24; i++) src[i] = (TU8)(i + 1);
    TU8 dst[36]; memset(dst, 0, sizeof dst);
    CopyChunk(dst, 12, 8, 3, 0, src, 13);
    CopyChunk(dst, 12, 8, 3, 13, src + 13, 11);
    printf("copy");
    for (int i = 0; i < 36; i++) printf(" %d", dst[i]);
    printf("\n");
    TU8 d2[8]; memset(d2, 0, sizeof d2);
    CopyChunk(d2, 4, 4, 1, 4, src, 4);          // past the last row: nothing written
    printf("past %d\n", d2[0] + d2[4]);
    TInfo fb; memset(&fb, 0, sizeof fb);
    FallbackInfo(fb);
    printf("fallback %d %d %d %d", fb.iCount, fb.iFacing, fb.iStill, fb.iVf);
    for (int i = 0; i < fb.iStill; i++) printf(" %dx%d", fb.iStillSize[i].iW, fb.iStillSize[i].iH);
    printf(" /");
    for (int i = 0; i < fb.iVf; i++) printf(" %dx%d", fb.iVfSize[i].iW, fb.iVfSize[i].iH);
    printf("\n");
    printf("pick_fallback %d\n", PickVfSize(fb, 640, 360));
    // ConstructChoice(index, INFO error, still sizes): 0 host, 1 fallback, -1 leave
    printf("choice %d %d %d %d %d %d %d\n", ConstructChoice(0, 0, 5), ConstructChoice(0, -1, 0), ConstructChoice(0, -18, 0),
           ConstructChoice(0, 0, 0), ConstructChoice(1, -1, 0), ConstructChoice(1, -18, 0), ConstructChoice(1, 0, 5));
    // ReportedCameras(host error, host count)
    printf("reported %d %d %d %d %d %d\n", ReportedCameras(0, 2), ReportedCameras(-1, 0), ReportedCameras(-18, 0),
           ReportedCameras(0, 1), ReportedCameras(-1, 2), ReportedCameras(-18, 7));
    return 0;
}
'''


class CameraMapping(unittest.TestCase):
    def test_mapping(self):
        with tempfile.TemporaryDirectory() as d:
            src, exe = os.path.join(d, 't.cpp'), os.path.join(d, 't')
            open(src, 'w').write(MAP_DRIVER)
            subprocess.run(['c++', '-Wall', '-Werror', '-I', os.path.join(HBCAM, 'inc'), src, '-o', exe], check=True)
            out = dict(l.split(' ', 1) for l in subprocess.run([exe], capture_output=True, text=True,
                                                               check=True).stdout.splitlines())
        self.assertEqual(out['info'], '0 2 1 90 2 2592x1944 2 320x240')
        self.assertEqual(out['short'], '-6 -6')
        self.assertEqual(out['pick'], '1 0 1')            # 640x360 -> 320x240; 1280x720 -> 640x480; too small -> smallest
        self.assertEqual(out['pick_none'], '-1')
        self.assertEqual(out['chunk'], '0 10')
        self.assertEqual(out['chunk_past'], '-6')
        self.assertEqual(out['chunk_short'], '-6')
        copy = [int(x) for x in out['copy'].split()]
        self.assertEqual(copy[0:8], list(range(1, 9)))
        self.assertEqual(copy[8:12], [0, 0, 0, 0])        # the destination's padding stays
        self.assertEqual(copy[12:20], list(range(9, 17)))
        self.assertEqual(copy[24:32], list(range(17, 25)))
        self.assertEqual(out['past'], '0')
        # no camera on the host / no daemon: camera 0 keeps the service's own size lists (never empty)
        fb = out['fallback'].split()
        self.assertEqual(fb[:4], ['0', '0', str(len(C.STILL_SIZES)), str(len(C.VF_SIZES))])
        self.assertEqual(fb[4:4 + len(C.STILL_SIZES)], ['%dx%d' % wh for wh in C.STILL_SIZES])
        self.assertEqual(fb[5 + len(C.STILL_SIZES):], ['%dx%d' % wh for wh in C.VF_SIZES])
        self.assertEqual(out['pick_fallback'], '1')
        self.assertEqual(out['choice'], '0 1 1 1 -1 -1 0')
        self.assertEqual(out['reported'], '2 1 1 1 2 1')


class FakeTimer:
    cancelled = False


class Ctx:
    def __init__(self, mode, d, env=None):
        self.mode, self.path, self.env, self.timers, self.lines = mode, os.path.join(d, 'hb.sock'), env or {}, [], []
        self.now = 0.0

    def call_later(self, secs, fn):
        t = FakeTimer()
        t.fn, t.secs = fn, secs
        self.timers.append(t)
        return t

    def log(self, text):
        self.lines.append(text)

    def fire(self):
        due, self.timers = self.timers, []
        for t in due:
            if not t.cancelled:
                t.fn()


class Ch:
    def __init__(self):
        self.replies = []

    def reply(self, id, status, payload=b''):
        self.replies.append((id, status, payload))

    def notify(self, op, status=0, payload=b''):
        pass


def u32(*v):
    return struct.pack('<%dI' % len(v), *v)


class Clock:
    """FakeSource's clock, stepped by the test"""
    def __init__(self):
        self.t = 1000.0

    def __call__(self):
        return self.t


class CameraFake(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.d = self.tmp.name
        self.ctx = Ctx('fake', self.d)
        C.HUBS.clear()
        self.clock = Clock()
        self._mono = C.time.monotonic
        C.time.monotonic = self.clock

    def tearDown(self):
        C.time.monotonic = self._mono
        C.HUBS.clear()
        self.tmp.cleanup()

    def open(self):
        ch = Ch()
        return C.create(self.ctx, ch), ch

    def cfg(self, **kw):
        with open(os.path.join(self.d, 'camera.json'), 'w') as f:
            json.dump(kw, f)

    def test_info(self):
        h, _ = self.open()
        st, p = h.request(1, C.OP_INFO, u32(0))
        self.assertEqual(st, 0)
        count, facing, mount, ns = struct.unpack_from('<4I', p)
        self.assertEqual((count, facing, ns), (2, 0, len(C.STILL_SIZES)))
        self.assertEqual(struct.unpack_from('<2I', p, 16), C.STILL_SIZES[0])
        nv = struct.unpack_from('<I', p, 16 + 8 * ns)[0]
        self.assertEqual(nv, len(C.VF_SIZES))
        st, p = h.request(2, C.OP_INFO, u32(1))
        self.assertEqual(struct.unpack_from('<I', p, 4)[0], 1)          # the front camera
        st, p = h.request(3, C.OP_INFO, u32(5))
        self.assertEqual(st, C.KErrNotFound)
        self.assertEqual(struct.unpack_from('<I', p)[0], 2)             # the count still there
        self.assertEqual(h.request(4, C.OP_INFO, b'')[0], C.KErrArgument)

    def test_no_camera(self):
        self.cfg(cameras=0)
        h, _ = self.open()
        st, p = h.request(1, C.OP_INFO, u32(0))
        self.assertEqual((st, struct.unpack_from('<I', p)[0]), (C.KErrNotFound, 0))
        self.assertEqual(h.request(2, C.OP_RESERVE, u32(0))[0], C.KErrNotFound)

    def test_backend_choice(self):
        self.assertEqual(C.backend_name(self.ctx), 'fake')
        self.assertEqual(C.backend_name(Ctx('real', self.d)), 'libcamera')
        self.cfg(backend='none')
        self.assertEqual(C.backend_name(Ctx('real', self.d)), 'none')
        self.assertEqual(C.backend_name(Ctx('real', self.d, {'HOSTBRIDGE_CAMERA_BACKEND': 'fake'})), 'fake')
        h, _ = self.open()
        self.assertIsInstance(h.src, C.NoSource)
        st, p = h.request(1, C.OP_INFO, u32(0))
        self.assertEqual((st, struct.unpack_from('<I', p)[0]), (C.KErrNotFound, 0))
        self.assertEqual(h.request(2, C.OP_RESERVE, u32(0))[0], C.KErrNotFound)
        C.HUBS.clear()
        self.cfg(backend='bogus')
        h, _ = self.open()
        self.assertIsInstance(h.src, C.NoSource)
        self.assertTrue(any('unknown backend' in l for l in self.ctx.lines))

    def test_reserve_one_holder(self):
        a, _ = self.open()
        b, _ = self.open()
        self.assertEqual(a.request(1, C.OP_RESERVE, u32(0)), (0, b''))
        self.assertEqual(b.request(1, C.OP_RESERVE, u32(0))[0], C.KErrInUse)
        self.assertEqual(b.request(2, C.OP_RESERVE, u32(1))[0], 0)      # the other camera is free
        self.assertEqual(a.request(2, C.OP_RESERVE, u32(0))[0], 0)      # again by the holder: fine
        a.close()                                                       # the channel went: the camera is free
        self.assertEqual(b.request(3, C.OP_RESERVE, u32(0))[0], 0)

    def test_reserve_refused(self):
        self.cfg(fail_reserve=-44)
        h, _ = self.open()
        self.assertEqual(h.request(1, C.OP_RESERVE, u32(0))[0], C.KErrHardwareNotAvailable)
        self.assertEqual(h.request(2, C.OP_VF_START, u32(320, 240, 2, 15))[0], C.KErrNotReady)

    def start_vf(self, h, w=320, h_=240, fmt=C.FMT_RGB565, fps=10):
        self.assertEqual(h.request(1, C.OP_RESERVE, u32(0))[0], 0)
        st, p = h.request(2, C.OP_VF_START, u32(w, h_, fmt, fps))
        self.assertEqual(st, 0)
        return struct.unpack('<4I', p)

    def read_frame(self, h, ch, after):
        """offset 0 (maybe deferred), then the rest by offset; returns (seq, bytes)"""
        r = h.request(10, C.OP_VF_FRAME, u32(after, 0))
        if r is None:
            self.clock.t += 0.2
            self.ctx.fire()
            id, st, p = ch.replies.pop()
            self.assertEqual((id, st), (10, 0))
        else:
            st, p = r
            self.assertEqual(st, 0)
        seq, total, off, _ = struct.unpack_from('<4I', p)
        self.assertEqual(off, 0)
        data = bytearray(p[16:])
        while len(data) < total:
            st, p = h.request(11, C.OP_VF_FRAME, u32(after, len(data)))
            self.assertEqual(st, 0)
            s2, t2, o2, _ = struct.unpack_from('<4I', p)
            self.assertEqual((s2, t2, o2), (seq, total, len(data)))
            self.assertLessEqual(len(p), C.MAX_PAYLOAD)
            data += p[16:]
        return seq, bytes(data)

    def test_viewfinder_frames(self):
        h, ch = self.open()
        w, hh, stride, fmt = self.start_vf(h)
        self.assertEqual((w, hh, stride, fmt), (320, 240, 640, C.FMT_RGB565))
        self.clock.t += 0.05
        seq1, f1 = self.read_frame(h, ch, 0)
        self.assertGreaterEqual(seq1, 1)
        self.assertEqual(len(f1), 320 * 240 * 2)
        seq2, f2 = self.read_frame(h, ch, seq1)                         # waits for the next frame (deferred)
        self.assertGreater(seq2, seq1)
        self.assertNotEqual(f1, f2)                                     # the square moved / the counter changed

    def test_frame_xrgb(self):
        h, ch = self.open()
        self.start_vf(h, 640, 480, C.FMT_XRGB)
        seq, f = self.read_frame(h, ch, 0)
        self.assertEqual(len(f), 640 * 480 * 4)
        self.assertEqual(f[640 * 4 * 100 + 3], 255)                     # X byte

    def test_stop_cancels_waiting_frame(self):
        h, ch = self.open()
        self.start_vf(h)
        seq, _ = self.read_frame(h, ch, 0)
        self.assertIsNone(h.request(20, C.OP_VF_FRAME, u32(seq + 100, 0)))
        self.assertEqual(h.request(21, C.OP_VF_STOP, b''), (0, b''))
        self.assertIn((20, C.KErrCancel, b''), ch.replies)
        self.assertEqual(h.request(22, C.OP_VF_FRAME, u32(0, 0))[0], C.KErrNotReady)
        self.ctx.fire()                                                 # the cancelled timer does nothing

    def test_guest_cancel(self):
        h, ch = self.open()
        self.start_vf(h)
        self.assertIsNone(h.request(30, C.OP_VF_FRAME, u32(10 ** 6, 0)))
        h.cancel(30)
        self.clock.t += 10 ** 6
        self.ctx.fire()
        self.assertEqual(ch.replies, [])

    def test_frame_offsets(self):
        h, ch = self.open()
        self.start_vf(h)
        self.assertEqual(h.request(1, C.OP_VF_FRAME, u32(0, 100))[0], C.KErrNotReady)   # no frame taken yet
        seq, f = self.read_frame(h, ch, 0)
        self.assertEqual(h.request(2, C.OP_VF_FRAME, u32(seq, len(f)))[0], C.KErrArgument)

    def test_vf_needs_reserve_and_good_args(self):
        h, _ = self.open()
        self.assertEqual(h.request(1, C.OP_VF_START, u32(320, 240, 2, 15))[0], C.KErrNotReady)
        h.request(2, C.OP_RESERVE, u32(0))
        self.assertEqual(h.request(3, C.OP_VF_START, u32(320, 240, 9, 15))[0], C.KErrNotSupported)
        self.assertEqual(h.request(4, C.OP_VF_START, u32(0, 240, 2, 15))[0], C.KErrArgument)
        self.assertEqual(h.request(5, C.OP_VF_START, u32(321, 240, 2, 15))[0], C.KErrArgument)
        self.assertEqual(h.request(6, C.OP_VF_START, u32(320))[0], C.KErrArgument)

    def capture(self, h, w, hh, fmt, q=90):
        st, p = h.request(40, C.OP_CAPTURE, u32(w, hh, fmt, q))
        if st:
            return st, None
        total, rw, rh = struct.unpack('<3I', p)
        self.assertEqual((rw, rh), (w, hh))
        data = b''
        while len(data) < total:
            st, p = h.request(41, C.OP_CAPTURE_READ, u32(len(data)))
            self.assertEqual(st, 0)
            self.assertLessEqual(len(p), C.MAX_PAYLOAD)
            data += p
        return 0, data

    @unittest.skipUnless(C.jpeg_encoder(), 'no JPEG encoder on this host (PIL or ffmpeg)')
    def test_capture_jpeg(self):
        h, _ = self.open()
        h.request(1, C.OP_RESERVE, u32(0))
        st, data = self.capture(h, 640, 480, C.CAP_JPEG)
        self.assertEqual(st, 0)
        self.assertEqual(data[:2], b'\xff\xd8')
        self.assertEqual(data[-2:], b'\xff\xd9')
        # the frame size is in the SOF0 marker
        i = data.find(b'\xff\xc0')
        self.assertGreater(i, 0)
        self.assertEqual(struct.unpack('>HH', data[i + 5:i + 9]), (480, 640))

    def test_capture_xrgb_and_errors(self):
        h, _ = self.open()
        self.assertEqual(h.request(1, C.OP_CAPTURE, u32(64, 48, 2, 90))[0], C.KErrNotReady)     # not reserved
        h.request(2, C.OP_RESERVE, u32(0))
        st, data = self.capture(h, 64, 48, C.CAP_XRGB)
        self.assertEqual((st, len(data)), (0, 64 * 48 * 4))
        self.assertEqual(h.request(3, C.OP_CAPTURE, u32(64, 48, 7, 90))[0], C.KErrNotSupported)
        self.assertEqual(h.request(4, C.OP_CAPTURE, u32(0, 48, 1, 90))[0], C.KErrArgument)
        h.request(5, C.OP_RELEASE, b'')
        self.assertEqual(h.request(6, C.OP_CAPTURE_READ, u32(0))[0], C.KErrNotReady)            # released: still gone

    def test_capture_jpeg_without_encoder(self):
        h, _ = self.open()
        h.request(1, C.OP_RESERVE, u32(0))
        orig = C.jpeg_encoder
        C.jpeg_encoder = lambda: None
        try:
            self.assertEqual(h.request(2, C.OP_CAPTURE, u32(64, 48, 1, 90))[0], C.KErrNotSupported)
        finally:
            C.jpeg_encoder = orig

    def test_set_and_unknown(self):
        h, _ = self.open()
        self.assertEqual(h.request(1, C.OP_SET, struct.pack('<Ii', 1, 3)), (0, b''))
        self.assertEqual(h.settings['zoom'], 3)
        self.assertEqual(h.request(2, C.OP_SET, b'\0'), (C.KErrArgument, b''))
        self.assertEqual(h.request(3, 99, b''), (C.KErrNotSupported, b''))

    @unittest.skipUnless(C.jpeg_encoder() == 'pil', 'needs PIL')
    def test_picture_file(self):
        import PIL.Image
        pic = os.path.join(self.d, 'red.png')
        PIL.Image.new('RGB', (40, 30), (255, 0, 0)).save(pic)
        self.cfg(image=pic)
        h, ch = self.open()
        self.start_vf(h, 320, 240, C.FMT_XRGB)
        _, f = self.read_frame(h, ch, 0)
        self.assertEqual(f[:4], bytes((0, 0, 255, 255)))                # B, G, R, X of red
        self.cfg(image=os.path.join(self.d, 'missing.png'))
        h.request(50, C.OP_VF_STOP, b'')
        self.start_vf(h, 320, 240, C.FMT_XRGB)
        _, f = self.read_frame(h, ch, 0)                                # unusable picture: the test pattern
        self.assertEqual(f[:4], bytes((255, 255, 255, 255)))

    def test_pattern_and_scaling(self):
        p = C.test_pattern(64, 48, C.FMT_XRGB, 3)
        self.assertEqual(len(p), 64 * 48 * 4)
        self.assertEqual(C.test_pattern(64, 48, C.FMT_RGB565, 3).__len__(), 64 * 48 * 2)
        s = C.scale_bgrx(p, 64, 48, 32, 24)
        self.assertEqual(len(s), 32 * 24 * 4)
        self.assertEqual(C.convert_bgrx(bytes((0, 0, 255, 255)), 1, 1, C.FMT_RGB565), struct.pack('<H', 0xf800))


class Run:
    """subprocess.run stand-in: answers by the command's first words"""
    def __init__(self, answers, raise_on=None):
        self.answers, self.raise_on, self.calls = answers, raise_on, []

    def __call__(self, cmd, **kw):
        self.calls.append(cmd)
        if self.raise_on and cmd[0] == self.raise_on:
            raise subprocess.TimeoutExpired(cmd, 20)
        rc, out, err = self.answers.get(' '.join(cmd[:3]), self.answers.get(cmd[0], (0, '', '')))
        return subprocess.CompletedProcess(cmd, rc, out, err)


CAM_LIST = """[0:00:01.234] [1234]  INFO Camera camera_manager.cpp:325 libcamera v0.3.2
Available cameras:
1: Internal back camera (/base/soc@0/cci@ac4a000/i2c-bus@0/camera@1a)
2: Internal front camera (/base/soc@0/cci@ac4a000/i2c-bus@1/camera@10)
"""


class CameraLibcamera(unittest.TestCase):
    """the real branch fails soft (task pixel-camera-device): no tool, no element, no camera = count 0 with the reason"""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.ctx = Ctx('real', self.tmp.name)
        C.HUBS.clear()

    def tearDown(self):
        C.HUBS.clear()
        self.tmp.cleanup()

    def test_parse_cam_list(self):
        self.assertEqual(C.parse_cam_list(CAM_LIST), [('/base/soc@0/cci@ac4a000/i2c-bus@0/camera@1a', False),
                                                       ('/base/soc@0/cci@ac4a000/i2c-bus@1/camera@10', True)])
        self.assertEqual(C.parse_cam_list('Available cameras:\n'), [])
        self.assertEqual(C.parse_cam_list('1: broken line without id\n'), [])

    def test_probe_missing_tool(self):
        names, why = C.probe_libcamera(which=lambda t: None if t == 'cam' else '/usr/bin/' + t, run=Run({}))
        self.assertEqual(names, [])
        self.assertIn('cam (libcamera-tools)', why)

    def test_probe_missing_element(self):
        run = Run({'gst-inspect-1.0 --exists libcamerasrc': (1, '', '')})
        names, why = C.probe_libcamera(which=lambda t: '/usr/bin/' + t, run=run)
        self.assertEqual(names, [])
        self.assertIn('libcamerasrc (libcamera-gstreamer)', why)
        self.assertNotIn(['cam', '--list'], run.calls)

    def test_probe_no_camera_and_errors(self):
        names, why = C.probe_libcamera(which=lambda t: '/usr/bin/' + t,
                                       run=Run({'cam': (0, 'Available cameras:\n', 'no sensor bound')}))
        self.assertEqual(names, [])
        self.assertIn('found no camera', why)
        self.assertIn('no sensor bound', why)
        names, why = C.probe_libcamera(which=lambda t: '/usr/bin/' + t, run=Run({}, raise_on='cam'))
        self.assertEqual(names, [])
        self.assertIn('probe failed', why)

    def test_probe_ok(self):
        names, why = C.probe_libcamera(which=lambda t: '/usr/bin/' + t, run=Run({'cam': (0, CAM_LIST, '')}))
        self.assertIsNone(why)
        self.assertEqual([f for _, f in names], [False, True])

    def hub(self, probe):
        h = C.Hub(self.ctx, source=lambda ctx: C.LibcameraSource(ctx, probe=probe))
        h.source.probed.wait(5)
        C.HUBS[id(self.ctx)] = h
        return C.create(self.ctx, Ch())

    def test_no_libcamera_no_camera(self):
        """the Pixel without the packages: INFO count 0 / KErrNotFound, RESERVE KErrNotFound, the reason logged"""
        h = self.hub(lambda: ([], 'missing cam (libcamera-tools)'))
        st, p = h.request(1, C.OP_INFO, u32(0))
        self.assertEqual((st, struct.unpack_from('<I', p)[0]), (C.KErrNotFound, 0))
        self.assertEqual(h.request(2, C.OP_RESERVE, u32(0))[0], C.KErrNotFound)
        self.assertTrue(any('libcamera not usable: missing cam' in l for l in self.ctx.lines))

    def test_probe_exception_is_no_camera(self):
        def boom():
            raise RuntimeError('bad')
        h = self.hub(boom)
        self.assertEqual(h.request(1, C.OP_INFO, u32(0))[0], C.KErrNotFound)

    def test_dead_pipeline_frames_fail(self):
        """a pipeline that exits (libcamerasrc does not stream) must not leave the viewfinder waiting for ever"""
        h = self.hub(lambda: ([('cam0', False)], None))
        src = h.src
        src.start = lambda index, w, h_, fps: setattr(src, 'dead', 'exit 1')
        self.assertEqual(h.request(1, C.OP_RESERVE, u32(0))[0], 0)
        self.assertEqual(h.request(2, C.OP_VF_START, u32(320, 240, 2, 15))[0], 0)
        self.assertEqual(h.request(3, C.OP_VF_FRAME, u32(0, 0))[0], C.KErrHardwareNotAvailable)
        self.assertEqual(h.request(4, C.OP_VF_FRAME, u32(0, 0))[0], C.KErrHardwareNotAvailable)
        self.assertEqual(sum('no frames (exit 1)' in l for l in self.ctx.lines), 1)     # logged once
        self.assertEqual(h.request(5, C.OP_CAPTURE, u32(640, 480, 1, 90))[0], C.KErrNotReady)

    def test_install_has_the_packages(self):
        # the list moved to host-packages.sh (install.sh and every deploy run it: bug camera-pkgs-never-installed,
        # tests/pixel_host_packages_test.py)
        inst = open(os.path.join(ROOT, 'tools/hosted/pixel/host-packages.sh')).read()
        line = inst[inst.index('CAMERA_APK="libcamera-tools'):].split('\n')[0]
        for pkg in set(C.LIBCAMERA_TOOLS.values()) | set(C.LIBCAMERA_ELEMENTS.values()) - {'gstreamer'}:
            self.assertIn(pkg, line)
        self.assertIn('py3-pillow', line)                 # the JPEG encoder
        self.assertIn('CAMERA_PKGS', inst)
        self.assertIn('host-packages.sh', open(os.path.join(ROOT, 'tools/hosted/pixel/install.sh')).read())


class CameraBuilt(unittest.TestCase):
    DLL = os.path.join(ROOT, 'build/adaptation/hbcamera/cameraplugin.dll')

    @unittest.skipUnless(os.path.exists(os.path.join(ROOT, 'build/adaptation/hbcamera/cameraplugin.dll')),
                         'plug-in not built (src/adaptation/hbcamera/build.sh)')
    def test_dll(self):
        d = open(self.DLL, 'rb').read()
        self.assertEqual(struct.unpack_from('<3I', d, 0), (0x10000079, 0x10009D8D, 0x101F87DB))
        e2e = os.path.expanduser('~/work/elf2e32_next/elf2e32_next_release')
        if not os.path.exists(e2e):
            self.skipTest('no elf2e32')
        out = subprocess.run([e2e, '--dump=hi', '--e32input=' + self.DLL], capture_output=True, text=True).stdout
        self.assertIn('ecampluginsupport{000a0000}[1020708f].dll', out)
        self.assertIn('surfaceupdateclient{000a0000}[10282ff1].dll', out)
        imp = subprocess.run([e2e, '--dump=i', '--e32input=' + self.DLL], capture_output=True, text=True).stdout
        ords, inside = [], False
        for line in imp.splitlines():
            if 'imports from' in line:
                inside = 'ecampluginsupport' in line
            elif inside and line.strip().isdigit():
                ords.append(int(line))
        self.assertTrue(set(ords) <= {10, 12, 13, 14, 16, 17, 18}, ords)   # only the recovered base-class ordinals
        self.assertIn(10, ords)

    def test_no_writable_statics_in_source(self):
        src = open(os.path.join(HBCAM, 'src/hbcamera.cpp')).read()
        self.assertIn('const TImplementationProxy KImplementationTable[]', src)
        self.assertIn('IMPLEMENTATION_PROXY_ENTRY(KUidNokiaCameraImplValue', src)
        self.assertIn('IMPLEMENTATION_PROXY_ENTRY(KUidNokiaCameraInfoImplValue', src)

    def test_capture_during_viewfinder_own_buffers(self):
        """bug 2026-12-01: the capture shared the viewfinder's receive buffer; a frame chunk arriving between CAPTURE
        and CAPTURE_READ overwrote it and the photo failed KErrCorrupt (-20). Each running request has its own."""
        src = open(os.path.join(HBCAM, 'src/hbcamera.cpp')).read()
        cap = src[src.index('void CHbCamera::CaptureImage()'):src.index('void CHbCamera::CaptureFinished')]
        self.assertNotIn('iRxPtr', cap.replace('iCapRxPtr', ''))
        self.assertNotIn('iRx->', cap.replace('iCapRx->', ''))
        self.assertNotIn('iReqIn', cap)
        res = src[src.index('void CHbCamera::Reserve()'):src.index('void CHbCamera::Release()')]
        self.assertNotIn('iReqIn', res)

    def test_advanced_settings_answered(self):
        """bug 2026-12-01: CustomInterface answered NULL for every uid; cxengine then called
        CCameraAdvancedSettings::SupportedFlashModes() on a NULL wrapper (KERN-EXEC 3 at cxengine 0x1609a).
        The advanced-settings uid (and its wrapper's optional siblings) must be answered."""
        src = open(os.path.join(HBCAM, 'src/hbcamera.cpp')).read()
        ci = src[src.index('TAny* CHbCamera::CustomInterface(TUid aInterface)\n'):]
        ci = ci[:ci.index('\n\t}\n')]
        for uid in ('KRecECamAdvancedSettingsUid', 'KRecECamAdvancedSettings2Uid', 'KRecECamAdvancedSettings3Uid',
                    'KRecECamAdvancedSettings5Uid'):
            self.assertIn('case %s:' % uid, ci)
        intf = open(os.path.join(ROOT, 'src/recovered/_shared/inc/ecam/ecamintf.h')).read()
        self.assertIn('KRecECamAdvancedSettingsUid   = 0x1020E76D', intf)
        adv = open(os.path.join(HBCAM, 'inc/hbadvsettings.h')).read()
        self.assertIn('TInt SupportedFlashModes() const', adv)
        self.assertIn('void Release() {}', adv)          # one object behind four interfaces: Release must not delete

    def test_no_host_camera_keeps_camera0(self):
        """bug 2026-12-01 (Pixel, task pixel-camera-device): with no camera on the host (no libcamera: count 0) the
        plug-in left camera 0's construction KErrNotSupported, and with the daemon not up yet it built camera 0 with
        no still sizes; either way the pre-started camera app read the first entry of an empty image-quality list
        (KERN-EXEC 3, cameraapp 0xdc2a, FAR 0x18). Camera 0 must always construct with sizes (FallbackInfo), the info
        plug-in report at least one camera, and Reserve ask the host again and fail KErrHardwareNotAvailable."""
        src = open(os.path.join(HBCAM, 'src/hbcamera.cpp')).read()
        con = src[src.index('void CHbCamera::ConstructL(TInt aIndex)'):src.index('TInt CHbCamera::QueryInfo()')]
        self.assertIn('ConstructChoice(aIndex', con)
        self.assertIn('FallbackInfo(iHost)', con)
        self.assertNotIn('Mem::FillZ(&iHost', con)
        res = src[src.index('void CHbCamera::Reserve()'):src.index('void CHbCamera::Release()')]
        self.assertIn('if (iNoHost)', res)
        self.assertIn('QueryInfo()', res)
        self.assertIn('SelfComplete(KErrHardwareNotAvailable)', res)
        info = src[src.index('class CHbCameraInfo'):]
        self.assertIn('ReportedCameras(err, n)', info)

    def test_profile(self):
        m = open(os.path.join(ROOT, 'models/nokia-808-rm807/model.toml')).read()
        self.assertIn('path = "sys/bin/cameraplugin.dll"', m)
        self.assertIn('[rom.variants.camera-hostbridge]', m)
        pix = m[m.index('[rom.variants.pixel]'):]
        pix = pix[:pix.index('\n\n')]
        self.assertIn('"H-camera-hostbridge"', pix.split('restore_patches')[1].split('\n')[0])   # the Pixel has it
        hacks = open(os.path.join(ROOT, 'docs/hacks.md')).read()
        self.assertIn('H-camera-hostbridge', hacks)


if __name__ == '__main__':
    unittest.main()
