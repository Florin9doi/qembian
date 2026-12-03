"""Host-bridge service `light`: HWRM's light commands from our lightsadaptation.dll (src/adaptation/hwrmbridge,
docs/hostbridge/light.md). Op = HWRM command id, payload = HWRM's TPckgBuf, unparsed by the guest; reply = status only.

  1001 LightsOn        {i32 target, i32 intensity 0..100 (0 = default), i32 fadeIn}
  1002 LightsOnSensor  {target, i32 sensitivity, fadeIn}            on at the sensitivity level (no light sensor)
  1003 LightsBlink     {target, intensity, i32 onMs, i32 offMs}     shown lit (no blinking)
  1004 LightsOff       {target, i32 fadeOut}                        display: backlight 0 + panel off (the 808's screen-off);
                                                                    on an OLED host (HOST_PANEL=oled) while the board's
                                                                    partial band is on (the big-clock screensaver):
                                                                    backlight HOST_IDLE_BRIGHTNESS % (the GL server keeps
                                                                    the panel on and shows only the band; panel=idle)
  1005 SetIntensity    {target, intensity}                          display: the level for later "on", applied if lit
  1006 SetSensitivity  {i32 1..100}                                 the 808's brightness slider: the level while
                                                                    lit by sensor (1002), applied at once
  1007 SetColor        {target, u8 r, g, b, pad, i32 default}       KErrNotSupported
Only target bit 1 (primary display) acts; other targets (the 808 has no keypad light) answer KErrNone and do nothing.
Short payload / intensity outside 0..100 -> KErrArgument; another op -> KErrNotSupported.
Real mode: HOST_BACKLIGHT (sysfs backlight dir, scaled to its max_brightness) and the panel through the GL server's
channel GLCHAN (glserver --kms: DPMS); either missing: that part is only logged. Fake mode: every call is recorded
(ctx.records, hostbridge.log). Original work.
"""
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import _hostdev as hd  # noqa: E402

KErrNone, KErrNotSupported, KErrArgument = 0, -5, -6
DISPLAY = 1
DEFAULT_INTENSITY = 100     # "0 = the device default" [I: the 808's own default not read; Settings sets one at start]
NAMES = {1001: 'on', 1002: 'on-sensor', 1003: 'blink', 1004: 'off', 1005: 'intensity', 1006: 'sensitivity',
         1007: 'color'}
SIZES = {1001: 12, 1002: 12, 1003: 16, 1004: 8, 1005: 8, 1006: 4, 1007: 12}


class Handler:
    def __init__(self, ctx, channel):
        self.ctx, self.ch = ctx, channel
        self.real = ctx.mode == 'real'
        self.on, self.intensity, self.sensitivity, self.sensor = True, DEFAULT_INTENSITY, 0, False
        self.backlight = self.panel = None
        env = hd.env_of(ctx)
        self.oled, self.idle_level = hd.panel_kind(env) == 'oled', hd.idle_percent(env)
        if self.real:
            if env.get('HOST_BACKLIGHT'):
                try:
                    self.backlight = hd.Backlight(env['HOST_BACKLIGHT'])
                except (OSError, ValueError) as e:
                    ctx.log('light: backlight %s unusable (%s): levels only logged' % (env['HOST_BACKLIGHT'], e))
            if env.get('GLCHAN'):
                try:
                    self.panel = hd.GlPanel(env['GLCHAN'])
                except OSError as e:
                    ctx.log('light: GL channel %s unusable (%s): panel power only logged' % (env['GLCHAN'], e))

    def _apply(self, op, target, level, panel):
        """level: percent for the backlight, panel: True/False/None (unchanged)"""
        out = {'op': NAMES[op], 'target': target, 'level': level}
        if panel is not None:
            out['panel'] = 'on' if panel else 'off'
        if self.real:
            if self.backlight:
                out['brightness'] = self.backlight.set(level)
            if self.panel and panel is not None:
                self.panel.set(panel)
        hd.record(self.ctx, 'light', **out)

    def request(self, id, op, data):
        if op not in NAMES:
            return KErrNotSupported, b''
        if len(data) < SIZES[op]:
            return KErrArgument, b''
        if op == 1006:
            v = struct.unpack_from('<i', data)[0]
            if not 0 <= v <= 100:
                return KErrArgument, b''
            self.sensitivity = v
            if self.on and self.sensor and v:     # Settings' brightness slider on the 808 (1..100)
                self._apply(op, DISPLAY, v, None)
            else:
                hd.record(self.ctx, 'light', op='sensitivity', value=v)
            return KErrNone, b''
        target = struct.unpack_from('<i', data)[0]
        if op == 1007:
            hd.record(self.ctx, 'light', op='color', target=target, status=KErrNotSupported)
            return KErrNotSupported, b''
        if op in (1001, 1003, 1005):
            intensity = struct.unpack_from('<i', data, 4)[0]
            if not 0 <= intensity <= 100:
                return KErrArgument, b''
        if not target & DISPLAY:
            hd.record(self.ctx, 'light', op=NAMES[op], target=target, ignored=1)
            return KErrNone, b''
        if op in (1001, 1003):
            if intensity:
                self.intensity = intensity
            was = self.on
            self.on, self.sensor = True, False
            self._apply(op, target, self.intensity, None if was else True)
        elif op == 1002:
            # lit by the ambient light sensor: the host has none here, so the sensitivity the user set (Settings >
            # Display > Brightness writes it, 1..100) is the level [I]; none set yet: the intensity
            was = self.on
            self.on, self.sensor = True, True
            self._apply(op, target, self.sensitivity or self.intensity, None if was else True)
        elif op == 1004:
            self.on = False
            if self.oled and self.panel and self.panel.partial_active():
                # the 808's idle clock (docs/research/808-idle-screen.md): the band stays lit at the idle level; the GL
                # server sees light off + partial mode and keeps the panel on (no black flash from a 0 level first)
                out = {'op': 'off', 'target': target, 'level': self.idle_level, 'panel': 'idle'}
                if self.backlight:
                    out['brightness'] = self.backlight.set(self.idle_level)
                self.panel.set(False)
                hd.record(self.ctx, 'light', **out)
            else:
                self._apply(op, target, 0, False)
        elif op == 1005:
            self.intensity = intensity or DEFAULT_INTENSITY
            if self.on and not self.sensor:
                self._apply(op, target, self.intensity, None)
            else:
                hd.record(self.ctx, 'light', op='intensity', target=target, level=self.intensity, lit=0)
        return KErrNone, b''

    def close(self):
        if self.panel:
            self.panel.close()


def create(ctx, channel):
    return Handler(ctx, channel)
