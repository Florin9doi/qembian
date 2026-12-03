#!/usr/bin/env python3
"""GL channel panel power (syborg_glchan.h GLCHAN_W_PANEL / PANEL_DONE, 2026-11-29, docs/hosted-eka2/phone-services.md
#1): the hosted board's light model asks the GL server to switch the panel off/on. Without --kms (this test, the test
VM, a PC window) the server takes every request as done at once and keeps answering requests; with --kms it sets the
connector's DPMS property, an off only after 500 ms (the 808 turns its display light off and on within 15 ms during
start-up) - that path needs a panel and is checked on the phone (phone-services.md row #1).
  python3 tests/glserver_panel_test.py"""
import os, struct, subprocess, sys, tempfile, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tests'))
import glserver_test as G

W_PANEL, W_PANEL_DONE = 176, 177
W_PARTIAL, W_PARTIAL_START, W_PARTIAL_END, W_PANEL_SHOWN = 178, 179, 180, 181
PANEL_ON, PANEL_OFF = 1, 2
SHOWN_LIT, SHOWN_IDLE, SHOWN_DARK = 1, 2, 3     # 1 + SYGL_PANEL_LIT / IDLE / DARK
fails = 0


def check(cond, what):
    global fails
    fails += not cond
    print('  %s %s' % ('ok' if cond else 'FAIL', what))


def word(c, i):
    return struct.unpack_from('<I', c.m, 4 * i)[0]


def wait_word(c, i, v, secs=2.0):
    t0 = time.time()
    while word(c, i) != v and time.time() - t0 < secs:
        time.sleep(0.005)
    return word(c, i) == v


def put(c, i, v):
    struct.pack_into('<I', c.m, 4 * i, v)


def start(path, *extra):
    open(path, 'wb').truncate(G.BYTES)
    srv = subprocess.Popen([os.path.join(ROOT, 'build/hosted/glserver/glserver'), '--chan', path, '--quiet'] + list(extra),
                           stderr=subprocess.DEVNULL)
    c = G.Chan(path)
    t0 = time.time()
    while c.get('UP') != 1 and time.time() - t0 < 10:
        time.sleep(0.01)
    return srv, c


def idle_cases(d):
    """the 808's idle clock (docs/research/808-idle-screen.md): partial band + display light off -> idle on an OLED host,
    dark on an LCD host; leaving partial mode -> dark; the light back -> lit. Without a panel only the words change."""
    path = os.path.join(d, 'gl2.chan')
    srv, c = start(path, '--panel', 'oled', '--idle-brightness', '5')
    try:
        put(c, W_PARTIAL_START, 60)
        put(c, W_PARTIAL_END, 172)
        put(c, W_PARTIAL, 7)
        put(c, W_PANEL, PANEL_ON)
        check(wait_word(c, W_PANEL_SHOWN, SHOWN_LIT), 'oled: light on, band set: lit')
        put(c, W_PANEL, PANEL_OFF)
        time.sleep(0.1)
        check(word(c, W_PANEL_SHOWN) == SHOWN_LIT, 'oled: a darker state waits (no blink for a quick off/on)')
        check(wait_word(c, W_PANEL_SHOWN, SHOWN_IDLE), 'test_808_idle_clock_not_blanked_on_oled_host: idle, not dark')
        check(word(c, W_PANEL_DONE) == PANEL_OFF, 'oled idle: the off counts as done')
        put(c, W_PARTIAL_START, 65)                 # the band moves (a minute later): still idle
        put(c, W_PARTIAL_END, 177)
        put(c, W_PARTIAL, 7)
        time.sleep(0.1)
        check(word(c, W_PANEL_SHOWN) == SHOWN_IDLE, 'oled: band moved, still idle')
        put(c, W_PANEL, PANEL_ON)                   # a key: the light comes back at once
        check(wait_word(c, W_PANEL_SHOWN, SHOWN_LIT, 0.3), 'oled: light back -> lit at once')
        put(c, W_PANEL, PANEL_OFF)
        check(wait_word(c, W_PANEL_SHOWN, SHOWN_IDLE), 'oled: off again -> idle')
        put(c, W_PARTIAL, 0)                        # partial mode left (ctl 8) while the light is off
        check(wait_word(c, W_PANEL_SHOWN, SHOWN_DARK), 'oled: partial left while the light is off -> dark')
        put(c, W_PARTIAL, 7)                        # entered again while dark: lighter, at once
        check(wait_word(c, W_PANEL_SHOWN, SHOWN_IDLE, 0.3), 'oled: partial entered while dark -> idle at once')
        check(srv.poll() is None, 'oled server still running')
    finally:
        srv.kill()
    srv, c = start(path)                            # no --panel: lcd (as before)
    try:
        put(c, W_PARTIAL_START, 60)
        put(c, W_PARTIAL_END, 172)
        put(c, W_PARTIAL, 7)
        put(c, W_PANEL, PANEL_OFF)
        check(wait_word(c, W_PANEL_SHOWN, SHOWN_DARK), 'lcd (default): band + light off -> dark (DPMS)')
    finally:
        srv.kill()


def main():
    hdr = open(os.path.join(ROOT, 'src/hosted/include/board/syborg_glchan.h')).read()
    check('GLCHAN_W_PANEL = 176, GLCHAN_W_PANEL_DONE' in hdr and 'GLCHAN_PANEL_ON = 1, GLCHAN_PANEL_OFF = 2' in hdr,
          'channel words as this test assumes')
    r = subprocess.run(['bash', os.path.join(ROOT, 'scripts/build-glserver.sh')], capture_output=True, text=True)
    if r.returncode:
        print(r.stdout + r.stderr)
        return 1
    d = tempfile.mkdtemp()
    path = os.path.join(d, 'gl.chan')
    open(path, 'wb').truncate(G.BYTES)
    srv = subprocess.Popen([os.path.join(ROOT, 'build/hosted/glserver/glserver'), '--chan', path, '--quiet'],
                           stderr=subprocess.DEVNULL)
    try:
        c = G.Chan(path)
        t0 = time.time()
        while c.get('UP') != 1 and time.time() - t0 < 10:
            time.sleep(0.01)
        check(c.get('UP') == 1, 'server up')
        check(word(c, W_PANEL_DONE) == 0, 'no panel request yet: PANEL_DONE 0')
        struct.pack_into('<I', c.m, 4 * W_PANEL, PANEL_OFF)
        check(wait_word(c, W_PANEL_DONE, PANEL_OFF), 'no panel: an off is taken as done')
        check(c.rd('ID') == 0xc51d0011, 'requests still answered while the panel is off')
        struct.pack_into('<I', c.m, 4 * W_PANEL, PANEL_ON)
        check(wait_word(c, W_PANEL_DONE, PANEL_ON), 'and an on')
        check(srv.poll() is None, 'server still running')
    finally:
        srv.kill()
    idle_cases(d)
    print('glserver_panel_test: %s' % ('PASS' if not fails else '%d FAIL' % fails))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
