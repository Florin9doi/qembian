"""Host-bridge service `camera`: the frames and stills behind our ECam plug-in (src/adaptation/hbcamera: cameraplugin.dll
shadowed from ROFS3, hack H-camera-hostbridge; docs/hostbridge/camera.md). One channel per CCamera; a camera index is
held by one channel at a time (RESERVE). Original work (no EPL, no GPL code).

Frames travel in the message mode of the bridge (no shared ring yet: payload <= 8192 bytes): the guest asks for the
next frame (VF_FRAME offset 0 waits until a frame newer than `after` exists: the host paces the viewfinder) and then
for the rest of that frame by offset; the frame is kept per channel until the next offset-0 request.

  op 1 INFO        u32 index -> u32 count, u32 facing (0 back, 1 front), u32 mount degrees, u32 nstill, nstill x
                   (u32 w, u32 h) largest first, u32 nvf, nvf x (u32 w, u32 h). index >= count: only the count (12
                   bytes of header with facing 0, mount 0, nstill 0, nvf 0) and status KErrNotFound (-1)
  op 2 RESERVE     u32 index -> status: KErrNone, KErrNotFound (no such camera), KErrInUse (-14: another channel holds
                   it), KErrHardwareNotAvailable (-44: the real camera does not open)
  op 3 RELEASE     -> KErrNone (also implied by closing the channel); stops the viewfinder
  op 4 VF_START    u32 w, u32 h, u32 format (1 XRGB8888 = bytes B,G,R,X; 2 RGB565 LE), u32 fps (0 = 15)
                   -> u32 w, u32 h, u32 stride, u32 format. Needs RESERVE (else KErrNotReady). Bad format/size:
                   KErrNotSupported / KErrArgument
  op 5 VF_STOP     -> KErrNone; an outstanding VF_FRAME completes KErrCancel
  op 6 VF_FRAME    u32 after, u32 offset -> u32 seq, u32 total, u32 offset, u32 0, then up to CHUNK bytes of the frame.
                   offset 0: answered when frame seq > after exists (deferred). offset > 0: from the frame taken at
                   offset 0 (KErrNotReady if none). No viewfinder: KErrNotReady.
  op 7 CAPTURE     u32 w, u32 h, u32 format (1 JPEG (JFIF baseline), 2 XRGB8888), u32 quality 1..100
                   -> u32 total bytes, u32 w, u32 h. The still is taken now and kept until the next CAPTURE.
                   JPEG without an encoder on the host: KErrNotSupported.
  op 8 CAPTURE_READ u32 offset -> up to 8192 bytes of the still (KErrNotReady: no still)
  op 9 SET         u32 key, i32 value -> KErrNone (1 zoom, 2 digital zoom, 3 flash, 4 exposure, 5 white balance,
                   6 brightness, 7 contrast, 8 jpeg quality: kept and logged; the fake source shows the zoom)
Errors: unknown op KErrNotSupported (-5), short payload KErrArgument (-6).

fake  a test pattern (colour bars, a moving square, a frame counter) or, when <socket dir>/camera.json (a sydb session's
      <session>/camera.json, written by `sydb camera`; $HOSTBRIDGE_CAMERA_FILE overrides) names {"image": PATH}, that
      picture scaled to the frame (needs PIL). {"cameras": 0} = no camera, {"fail_reserve": -44} = a camera that does
      not open. Two cameras: 0 back, 1 front.
real  libcamera on the phone (camss on the Pixel 3a: imx363 back, imx355 front): cameras from `cam --list`, frames from
      a GStreamer pipeline `libcamerasrc camera-name=... ! videoconvert ! videoscale ! video/x-raw,format=BGRx,...
      ! fdsink` while the viewfinder runs; a still is the newest viewfinder frame scaled to the asked size (no full
      resolution capture yet). [inferred: written from libcamera's and GStreamer's documented CLIs; not run on the
      Pixel yet] Fails soft: a missing tool (`cam`, `gst-launch-1.0`, the libcamerasrc element), an empty `cam --list`
      or a failing probe = count 0, logged once with what is missing (the plug-in then keeps camera 0 with its fallback
      sizes and Reserve fails KErrHardwareNotAvailable: the 808's camera app shows its own error screen, no crash). A
      pipeline that exits while the viewfinder runs: its stderr is in the log, frames answer KErrHardwareNotAvailable.
      The probe (`cam --list`, `gst-inspect-1.0`) runs in a thread started with the hub: the daemon serves its other
      services meanwhile; INFO waits for it at most PROBE_WAIT seconds.
backend  <socket dir>/camera.json {"backend": "fake" | "libcamera" | "none"} (read when the hub is made, i.e. at the
      first camera channel) overrides the mode's choice: "fake" = the test pattern on the Pixel (checks the guest path
      without libcamera), "libcamera" = the real branch in a QEMU session (on a PC without libcamera: the no-camera path),
      "none" = no camera. $HOSTBRIDGE_CAMERA_BACKEND overrides the file.
JPEG: PIL if importable, else `ffmpeg` (mjpeg) if on PATH, else none.
"""
import json
import os
import shutil
import struct
import subprocess
import sys
import threading
import time

KErrNone, KErrNotFound, KErrCancel, KErrNotSupported, KErrArgument = 0, -1, -3, -5, -6
KErrInUse, KErrNotReady, KErrHardwareNotAvailable = -14, -18, -44
OP_INFO, OP_RESERVE, OP_RELEASE, OP_VF_START, OP_VF_STOP, OP_VF_FRAME, OP_CAPTURE, OP_CAPTURE_READ, OP_SET = range(1, 10)
FMT_XRGB, FMT_RGB565 = 1, 2
CAP_JPEG, CAP_XRGB = 1, 2
MAX_PAYLOAD = 8192
FRAME_HDR = 16
CHUNK = MAX_PAYLOAD - FRAME_HDR
MAX_W, MAX_H = 4096, 4096
STILL_SIZES = [(2592, 1944), (2048, 1536), (1600, 1200), (1280, 960), (640, 480)]
VF_SIZES = [(640, 480), (320, 240)]
KEYS = {1: 'zoom', 2: 'digital_zoom', 3: 'flash', 4: 'exposure', 5: 'white_balance', 6: 'brightness', 7: 'contrast',
        8: 'jpeg_quality'}

# colour bars (B, G, R): white, yellow, cyan, green, magenta, red, blue, black
BARS = [(255, 255, 255), (0, 255, 255), (255, 255, 0), (0, 255, 0), (255, 0, 255), (0, 0, 255), (255, 0, 0), (0, 0, 0)]
# 3x5 digit glyphs, rows top to bottom, 3 bits each (bit 2 = left)
DIGITS = ['75557', '26227', '71747', '71717', '55711', '74717', '74757', '71111', '75757', '75717']


def rgb565(b, g, r):
    return struct.pack('<H', ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3))


def px(fmt, bgr):
    return bytes((bgr[0], bgr[1], bgr[2], 255)) if fmt == FMT_XRGB else rgb565(*bgr)


def bpp(fmt):
    return 4 if fmt == FMT_XRGB else 2


def test_pattern(w, h, fmt, seq, zoom=0):
    """colour bars with a white square moving down and the frame number in the top left corner (fast enough in pure
    Python for 640x480: rows are copied, only the square and the digits are drawn per frame)"""
    p = bpp(fmt)
    row = bytearray()
    for x in range(w):
        row += px(fmt, BARS[min(7, x * 8 // w)])
    lower = bytearray()
    for x in range(w):
        v = (x * 255 // max(1, w - 1))
        lower += px(fmt, (v, v, v))
    split = h * 3 // 4
    frame = bytearray(bytes(row) * split + bytes(lower) * (h - split))
    side = max(4, min(w, h) // 8 + (zoom % 8) * 2)
    y0 = (seq * 4) % max(1, h - side)
    x0 = (w - side) // 2
    white = px(fmt, (255, 255, 255)) * side
    for y in range(y0, y0 + side):
        o = (y * w + x0) * p
        frame[o:o + side * p] = white
    scale = max(2, h // 60)
    text = str(seq % 100000)
    black, on = px(fmt, (0, 0, 0)), px(fmt, (255, 255, 255))
    for i, ch in enumerate(text):
        glyph = DIGITS[ord(ch) - 48]
        for gy in range(5):
            bits = int(glyph[gy])
            for gx in range(3):
                c = on if bits & (4 >> gx) else black
                for sy in range(scale):
                    y = 4 + gy * scale + sy
                    x = 4 + (i * 4 + gx) * scale
                    if y < h and x + scale <= w:
                        o = (y * w + x) * p
                        frame[o:o + scale * p] = c * scale
    return bytes(frame)


def convert_bgrx(data, w, h, fmt):
    """BGRx bytes -> the asked format"""
    if fmt == FMT_XRGB:
        return data
    out = bytearray(w * h * 2)
    for i in range(w * h):
        b, g, r = data[4 * i], data[4 * i + 1], data[4 * i + 2]
        v = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)
        out[2 * i], out[2 * i + 1] = v & 0xff, v >> 8
    return bytes(out)


def jpeg_encoder():
    try:
        import PIL.Image  # noqa: F401
        return 'pil'
    except ImportError:
        pass
    if shutil.which('ffmpeg'):
        return 'ffmpeg'
    return None


def encode_jpeg(bgrx, w, h, quality, encoder=None):
    """BGRx -> JPEG bytes, or None without an encoder"""
    encoder = encoder or jpeg_encoder()
    quality = max(1, min(100, quality or 90))
    if encoder == 'pil':
        import io
        import PIL.Image
        img = PIL.Image.frombytes('RGB', (w, h), bgrx, 'raw', 'BGRX')
        b = io.BytesIO()
        img.save(b, 'JPEG', quality=quality)
        return b.getvalue()
    if encoder == 'ffmpeg':
        q = max(2, min(31, 31 - (quality * 29) // 100))
        r = subprocess.run(['ffmpeg', '-loglevel', 'error', '-f', 'rawvideo', '-pix_fmt', 'bgra', '-s', '%dx%d' % (w, h),
                            '-i', '-', '-frames:v', '1', '-q:v', str(q), '-f', 'mjpeg', '-'], input=bgrx,
                           capture_output=True, timeout=30)
        return r.stdout if r.returncode == 0 and r.stdout[:2] == b'\xff\xd8' else None
    return None


def scale_bgrx(data, sw, sh, w, h):
    """nearest-neighbour scaling of BGRx rows"""
    if (sw, sh) == (w, h):
        return data
    out = bytearray(w * h * 4)
    xs = [(x * sw // w) * 4 for x in range(w)]
    for y in range(h):
        srow = (y * sh // h) * sw * 4
        o = y * w * 4
        for x, sx in enumerate(xs):
            out[o + 4 * x:o + 4 * x + 4] = data[srow + sx:srow + sx + 4]
    return bytes(out)


# ---------------------------------------------------------------- sources

def fake_file(ctx):
    env = getattr(ctx, 'env', None) or os.environ
    if env.get('HOSTBRIDGE_CAMERA_FILE'):
        return env['HOSTBRIDGE_CAMERA_FILE']
    return os.path.join(os.path.dirname(os.path.abspath(ctx.path)), 'camera.json')


def read_fake(path):
    try:
        with open(path) as f:
            v = json.load(f)
        return v if isinstance(v, dict) else {}
    except (OSError, ValueError):
        return {}


class FakeSource:
    """test pattern (or a picture file) at the asked size, paced by the clock"""

    def __init__(self, ctx):
        self.ctx, self.cfg_path = ctx, fake_file(ctx)
        self.image_cache = {}

    def cfg(self):
        return read_fake(self.cfg_path)

    def cameras(self):
        n = self.cfg().get('cameras', 2)
        return [{'facing': i, 'mount': 90 if i else 270, 'still': STILL_SIZES, 'vf': VF_SIZES} for i in range(int(n))]

    def open(self, index):
        fail = self.cfg().get('fail_reserve')
        return int(fail) if fail else KErrNone

    def close(self, index):
        pass

    def start(self, index, w, h, fps):
        self.t0, self.fps = time.monotonic(), fps

    def stop(self, index):
        pass

    def seq_now(self):
        return int((time.monotonic() - self.t0) * self.fps) + 1

    def next_due(self, after):
        """seconds until frame after+1"""
        return max(0.0, self.t0 + after / self.fps - time.monotonic())

    def image(self, w, h):
        path = self.cfg().get('image')
        if not path:
            return None
        key = (path, w, h)
        if key not in self.image_cache:
            try:
                import PIL.Image
                img = PIL.Image.open(path).convert('RGBA').resize((w, h))
                self.image_cache = {key: img.tobytes('raw', 'BGRA')}
            except Exception as e:      # noqa: BLE001 (no PIL, bad file: back to the pattern)
                self.ctx.log('camera: image %s not usable (%s): test pattern' % (path, e))
                self.image_cache = {key: None}
        return self.image_cache[key]

    def frame_bgrx(self, index, w, h, seq, settings):
        img = self.image(w, h)
        return img if img is not None else test_pattern(w, h, FMT_XRGB, seq, settings.get('zoom', 0))

    def frame(self, index, w, h, fmt, seq, settings):
        img = self.image(w, h)
        if img is not None:
            return convert_bgrx(img, w, h, fmt)
        return test_pattern(w, h, fmt, seq, settings.get('zoom', 0))

    def still(self, index, w, h, settings):
        return self.frame_bgrx(index, w, h, getattr(self, 't0', None) and self.seq_now() or 1, settings)


# what the real branch runs, and the Alpine/pmOS packages that give it (tools/hosted/pixel/install.sh installs them)
# [inferred: Alpine package names, docs/hostbridge/camera.md "Pixel"]
LIBCAMERA_TOOLS = {'cam': 'libcamera-tools', 'gst-launch-1.0': 'gstreamer-tools', 'gst-inspect-1.0': 'gstreamer-tools'}
LIBCAMERA_ELEMENTS = {'libcamerasrc': 'libcamera-gstreamer', 'videoconvert': 'gst-plugins-base',
                      'videoscale': 'gst-plugins-base', 'videorate': 'gst-plugins-base', 'fdsink': 'gstreamer'}
PROBE_WAIT = 15.0


def parse_cam_list(out):
    """`cam --list` -> [(camera id, front?)]; lines like
    "1: Internal back camera (/base/soc@0/cci@ac4a000/i2c-bus@0/camera@10)" (the id libcamerasrc's camera-name takes)"""
    names = []
    for line in out.splitlines():
        line = line.strip()
        if line[:1].isdigit() and ':' in line and '(' in line and line.endswith(')'):
            names.append((line.split('(', 1)[1][:-1], 'front' in line.lower()))
    return names


def probe_libcamera(which=shutil.which, run=subprocess.run):
    """-> (cameras [(id, front)], problem or None). Never raises: a missing tool or element, a failing or empty
    `cam --list` = no cameras with the reason (and the package to install)"""
    missing = sorted({'%s (%s)' % (t, p) for t, p in LIBCAMERA_TOOLS.items() if not which(t)})
    if missing:
        return [], 'missing ' + ', '.join(missing)
    try:
        gone = []
        for el, pkg in LIBCAMERA_ELEMENTS.items():
            r = run(['gst-inspect-1.0', '--exists', el], capture_output=True, text=True, timeout=20)
            if r.returncode != 0:
                gone.append('%s (%s)' % (el, pkg))
        if gone:
            return [], 'missing GStreamer elements ' + ', '.join(gone)
        r = run(['cam', '--list'], capture_output=True, text=True, timeout=20)
    except (OSError, subprocess.SubprocessError) as e:
        return [], 'probe failed: %s' % e
    names = parse_cam_list(r.stdout or '')
    if not names:
        err = ' '.join((r.stderr or '').split())[:300]
        return [], '`cam --list` found no camera (exit %s%s)' % (r.returncode, ': ' + err if err else '')
    return names, None


class NoSource:
    """no camera at all (backend "none")"""

    def __init__(self, ctx):
        self.ctx = ctx

    def cameras(self):
        return []

    def open(self, index):
        return KErrHardwareNotAvailable

    def close(self, index):
        pass

    def start(self, index, w, h, fps):
        pass

    def stop(self, index):
        pass

    def seq_now(self):
        return 0

    def next_due(self, after):
        return 1.0

    def frame(self, index, w, h, fmt, seq, settings):
        return None

    def still(self, index, w, h, settings):
        return None


class LibcameraSource:
    """libcamera through its CLI (`cam --list`) and GStreamer's libcamerasrc [inferred: not run on the Pixel yet]"""

    def __init__(self, ctx, probe=probe_libcamera):
        self.ctx, self.proc, self.reader, self.latest, self.seq = ctx, None, None, None, 0
        self.lock, self.size, self.names = threading.Lock(), None, None
        self.dead = None                        # the pipeline's exit code once it died while the viewfinder ran
        self.probed = threading.Event()
        threading.Thread(target=self._probe, args=(probe,), daemon=True).start()

    def _probe(self, probe):
        try:
            names, problem = probe()
        except Exception as e:                  # noqa: BLE001 (whatever happens: no camera, not a dead daemon)
            names, problem = [], 'probe failed: %s' % e
        self.names = names
        if problem:
            self.ctx.log('camera: libcamera not usable: %s: no cameras (the 808 shows its camera error screen)'
                         % problem)
        else:
            self.ctx.log('camera: libcamera cameras: %s' % ', '.join('%s%s' % (n, ' (front)' if f else '')
                                                                     for n, f in names))
        self.probed.set()

    def list_names(self):
        if not self.probed.wait(PROBE_WAIT):
            self.ctx.log('camera: libcamera probe still running after %d s: no cameras for now' % PROBE_WAIT)
            return []
        return self.names or []

    def cameras(self):
        return [{'facing': 1 if front else 0, 'mount': 90 if front else 270, 'still': STILL_SIZES, 'vf': VF_SIZES}
                for _, front in self.list_names()]

    def open(self, index):
        return KErrNone if index < len(self.list_names()) else KErrHardwareNotAvailable

    def close(self, index):
        self.stop(index)

    def start(self, index, w, h, fps):
        self.stop(index)
        self.dead = None
        names = self.list_names()
        if index >= len(names):
            self.dead = 'no camera %d' % index
            return
        name = names[index][0]
        cmd = ['gst-launch-1.0', '-q', 'libcamerasrc', 'camera-name=%s' % name, '!', 'videoconvert', '!', 'videoscale',
               '!', 'video/x-raw,format=BGRx,width=%d,height=%d' % (w, h), '!', 'videorate', '!',
               'video/x-raw,framerate=%d/1' % fps, '!', 'fdsink', 'fd=1']
        self.size, self.latest, self.seq = (w, h), None, 0
        try:
            self.proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        except OSError as e:
            self.ctx.log('camera: %s' % e)
            self.proc, self.dead = None, str(e)
            return
        self.reader = threading.Thread(target=self._read, args=(self.proc, w * h * 4), daemon=True)
        self.reader.start()
        threading.Thread(target=self._errors, args=(self.proc,), daemon=True).start()

    def _errors(self, proc, keep=20):
        """the pipeline's stderr into the daemon log (the first `keep` lines: why libcamerasrc did not stream)"""
        for n, line in enumerate(iter(proc.stderr.readline, b'')):
            if n < keep:
                self.ctx.log('camera: gst: %s' % line.decode('utf-8', 'replace').rstrip())

    def _read(self, proc, size):
        while True:
            buf = proc.stdout.read(size)
            if not buf or len(buf) < size:
                rc = proc.wait()
                if self.proc is proc:           # not a stop(): the pipeline died while the viewfinder ran
                    self.dead = 'exit %s' % rc
                    self.ctx.log('camera: the GStreamer pipeline exited %s (no more frames)' % rc)
                return
            with self.lock:
                self.latest, self.seq = buf, self.seq + 1

    def failed(self):
        """why no frame will come (the pipeline died or did not start), else None"""
        return self.dead

    def stop(self, index):
        if self.proc:
            proc, self.proc = self.proc, None
            proc.terminate()
            try:
                proc.wait(2)
            except subprocess.TimeoutExpired:
                proc.kill()

    def seq_now(self):
        with self.lock:
            return self.seq

    def next_due(self, after):
        return 0.02

    def frame_bgrx(self, index, w, h, seq, settings):
        with self.lock:
            f = self.latest
        if f is None:
            return None
        sw, sh = self.size
        return scale_bgrx(f, sw, sh, w, h)

    def frame(self, index, w, h, fmt, seq, settings):
        f = self.frame_bgrx(index, w, h, seq, settings)
        return None if f is None else convert_bgrx(f, w, h, fmt)

    def still(self, index, w, h, settings):
        return self.frame_bgrx(index, w, h, 0, settings)


# ---------------------------------------------------------------- shared state and channels

class Hub:
    """one per daemon: the source and which channel holds which camera"""

    def __init__(self, ctx, source=None):
        self.ctx = ctx
        if source is None:
            name = backend_name(ctx)
            source = BACKENDS.get(name)
            if source is None:
                ctx.log('camera: unknown backend %r: none' % name)
                source = NoSource
            ctx.log('camera: backend %s' % name)
        self.source = source(ctx)
        self.owner = {}


BACKENDS = {'fake': FakeSource, 'libcamera': LibcameraSource, 'none': NoSource}


def backend_name(ctx):
    """the mode's backend (real: libcamera, fake: the test pattern) unless $HOSTBRIDGE_CAMERA_BACKEND or camera.json's
    "backend" names another"""
    env = getattr(ctx, 'env', None) or os.environ
    name = env.get('HOSTBRIDGE_CAMERA_BACKEND') or read_fake(fake_file(ctx)).get('backend')
    return str(name) if name else ('libcamera' if ctx.mode == 'real' else 'fake')


HUBS = {}


def hub_for(ctx):
    h = HUBS.get(id(ctx))
    if h is None:
        h = HUBS[id(ctx)] = Hub(ctx)
    return h


class Handler:
    def __init__(self, ctx, channel, hub=None):
        self.ctx, self.ch, self.hub = ctx, channel, hub or hub_for(ctx)
        self.index, self.vf, self.waiting, self.timer = None, None, None, None
        self.frame, self.still, self.settings, self.fail_logged = None, None, {}, None

    @property
    def src(self):
        return self.hub.source

    def request(self, id, op, data):
        if op == OP_INFO:
            if len(data) < 4:
                return KErrArgument, b''
            return self.info(struct.unpack_from('<I', data)[0])
        if op == OP_RESERVE:
            if len(data) < 4:
                return KErrArgument, b''
            return self.reserve(struct.unpack_from('<I', data)[0]), b''
        if op == OP_RELEASE:
            self.release()
            return KErrNone, b''
        if op == OP_VF_START:
            if len(data) < 16:
                return KErrArgument, b''
            return self.vf_start(*struct.unpack_from('<4I', data))
        if op == OP_VF_STOP:
            self.vf_stop()
            return KErrNone, b''
        if op == OP_VF_FRAME:
            if len(data) < 8:
                return KErrArgument, b''
            return self.vf_frame(id, *struct.unpack_from('<2I', data))
        if op == OP_CAPTURE:
            if len(data) < 16:
                return KErrArgument, b''
            return self.capture(*struct.unpack_from('<4I', data))
        if op == OP_CAPTURE_READ:
            if len(data) < 4:
                return KErrArgument, b''
            if self.still is None:
                return KErrNotReady, b''
            off = struct.unpack_from('<I', data)[0]
            return KErrNone, self.still[off:off + MAX_PAYLOAD]
        if op == OP_SET:
            if len(data) < 8:
                return KErrArgument, b''
            key, value = struct.unpack_from('<Ii', data)
            self.settings[KEYS.get(key, key)] = value
            self.ctx.log('camera: set %s = %d' % (KEYS.get(key, key), value))
            return KErrNone, b''
        return KErrNotSupported, b''

    def info(self, index):
        cams = self.src.cameras()
        if index >= len(cams):
            return KErrNotFound, struct.pack('<5I', len(cams), 0, 0, 0, 0)
        c = cams[index]
        out = struct.pack('<4I', len(cams), c['facing'], c['mount'], len(c['still']))
        out += b''.join(struct.pack('<2I', w, h) for w, h in c['still'])
        out += struct.pack('<I', len(c['vf'])) + b''.join(struct.pack('<2I', w, h) for w, h in c['vf'])
        return KErrNone, out

    def reserve(self, index):
        if index >= len(self.src.cameras()):
            return KErrNotFound
        holder = self.hub.owner.get(index)
        if holder is not None and holder is not self:
            return KErrInUse
        if self.index is not None and self.index != index:
            self.release()
        r = self.src.open(index)
        if r != KErrNone:
            self.ctx.log('camera: reserve %d refused %d' % (index, r))
            return r
        self.hub.owner[index], self.index = self, index
        self.ctx.log('camera: reserved %d' % index)
        return KErrNone

    def release(self):
        self.vf_stop()
        if self.index is not None:
            if self.hub.owner.get(self.index) is self:
                del self.hub.owner[self.index]
                self.src.close(self.index)
            self.ctx.log('camera: released %d' % self.index)
        self.index, self.still = None, None

    def vf_start(self, w, h, fmt, fps):
        if self.index is None:
            return KErrNotReady, b''
        if fmt not in (FMT_XRGB, FMT_RGB565):
            return KErrNotSupported, b''
        if not (0 < w <= MAX_W and 0 < h <= MAX_H) or w % 2:
            return KErrArgument, b''
        fps = fps or 15
        self.vf_stop()
        self.vf = {'w': w, 'h': h, 'fmt': fmt, 'fps': fps, 'stride': w * bpp(fmt)}
        self.src.start(self.index, w, h, fps)
        self.ctx.log('camera: viewfinder %dx%d fmt %d %d fps' % (w, h, fmt, fps))
        return KErrNone, struct.pack('<4I', w, h, self.vf['stride'], fmt)

    def vf_stop(self):
        if self.timer:
            self.timer.cancelled = True
            self.timer = None
        if self.waiting is not None:
            self.ch.reply(self.waiting[0], KErrCancel, b'')
            self.waiting = None
        if self.vf is not None:
            self.src.stop(self.index)
            self.ctx.log('camera: viewfinder stopped')
        self.vf, self.frame = None, None

    def chunk(self, offset):
        seq, data = self.frame
        return struct.pack('<4I', seq, len(data), offset, 0) + data[offset:offset + CHUNK]

    def vf_frame(self, id, after, offset):
        if self.vf is None:
            return KErrNotReady, b''
        if offset:
            if self.frame is None or offset >= len(self.frame[1]):
                return (KErrNotReady if self.frame is None else KErrArgument), b''
            return KErrNone, self.chunk(offset)
        if self.waiting is not None:            # one outstanding frame wait per channel: the newer replaces it
            self.ch.reply(self.waiting[0], KErrCancel, b'')
        self.waiting = (id, after)
        return self._try_frame()

    def _try_frame(self, from_timer=False):
        self.timer = None
        if self.waiting is None or self.vf is None:
            return None
        id, after = self.waiting
        why = getattr(self.src, 'failed', lambda: None)()
        if why:
            self.waiting = None
            if self.fail_logged != why:          # the guest asks again every 500 ms: once per reason
                self.fail_logged = why
                self.ctx.log('camera: no frames (%s)' % why)
            if from_timer:
                self.ch.reply(id, KErrHardwareNotAvailable, b'')
                return None
            return KErrHardwareNotAvailable, b''
        seq = self.src.seq_now()
        if seq > after:
            v = self.vf
            data = self.src.frame(self.index, v['w'], v['h'], v['fmt'], seq, self.settings)
            if data is not None:
                self.frame, self.waiting = (seq, data), None
                if from_timer:
                    self.ch.reply(id, KErrNone, self.chunk(0))
                    return None
                return KErrNone, self.chunk(0)
        self.timer = self.ctx.call_later(self.src.next_due(max(after, seq)), lambda: self._try_frame(True))
        return None

    def capture(self, w, h, fmt, quality):
        if self.index is None:
            return KErrNotReady, b''
        if not (0 < w <= MAX_W and 0 < h <= MAX_H):
            return KErrArgument, b''
        if fmt not in (CAP_JPEG, CAP_XRGB):
            return KErrNotSupported, b''
        bgrx = self.src.still(self.index, w, h, self.settings)
        if bgrx is None:
            return KErrNotReady, b''
        if fmt == CAP_JPEG:
            data = encode_jpeg(bgrx, w, h, quality or self.settings.get('jpeg_quality', 90))
            if data is None:
                return KErrNotSupported, b''
        else:
            data = bgrx
        self.still = data
        self.ctx.log('camera: still %dx%d fmt %d: %d bytes' % (w, h, fmt, len(data)))
        return KErrNone, struct.pack('<3I', len(data), w, h)

    def cancel(self, id):
        if self.waiting is not None and self.waiting[0] == id:
            self.waiting = None
            if self.timer:
                self.timer.cancelled = True
                self.timer = None

    def close(self):
        self.release()


def create(ctx, channel):
    return Handler(ctx, channel)
