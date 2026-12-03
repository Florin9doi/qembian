#!/usr/bin/env python3
"""The Linux phone's display panel for the hosted phone: platform/hosts/<id>.toml [host] panel / idle_brightness ->
the GL server's --panel / --idle-brightness / --backlight (src/hosted/glserver/glserver.c panel_tick) and, as every
[host] key, HOST_PANEL / HOST_IDLE_BRIGHTNESS for the light service (tools/hostbridge/services/light.py).

    python3 tools/hosted/host_panel.py HOST          # prints the glserver arguments

  panel = "oled" | "lcd"   (default "lcd"): an OLED panel stays powered while the display light is off and the phone's
                           display is in partial (power-save) mode, showing only the band (the 808's big-clock
                           screensaver, docs/research/808-idle-screen.md); an LCD panel is switched off (DPMS)
  idle_brightness = 1..100 (default 5): the backlight while that band is shown, percent of max_brightness
Anything else is refused (a typo must not silently give an LCD's black idle screen). Original work for qembian.
"""
import os, shlex, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from host_buttons import host_profile  # noqa: E402

PANELS = ('oled', 'lcd')
DEFAULTS = {'panel': 'lcd', 'idle_brightness': 5}


def panel_config(host):
    """{'panel', 'idle_brightness', 'backlight'} of the host profile (defaults without --host / keys)"""
    cfg = dict(DEFAULTS, backlight=None)
    if not host:
        return cfg
    h = host_profile(host).get('host', {})
    panel = h.get('panel', DEFAULTS['panel'])
    if panel not in PANELS:
        raise SystemExit('host profile %s: panel = %r, not one of %s' % (host, panel, ', '.join(PANELS)))
    idle = h.get('idle_brightness', DEFAULTS['idle_brightness'])
    if not isinstance(idle, int) or isinstance(idle, bool) or not 1 <= idle <= 100:
        raise SystemExit('host profile %s: idle_brightness = %r, not a percent 1..100' % (host, idle))
    cfg.update(panel=panel, idle_brightness=idle, backlight=h.get('backlight') or None)
    return cfg


def glserver_args(host):
    c = panel_config(host)
    a = ['--panel', c['panel'], '--idle-brightness', str(c['idle_brightness'])]
    if c['backlight']:
        a += ['--backlight', c['backlight']]
    return a


if __name__ == '__main__':
    print(' '.join(shlex.quote(x) for x in glserver_args(sys.argv[1] if len(sys.argv) > 1 else None)))
