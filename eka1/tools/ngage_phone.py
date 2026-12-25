#!/usr/bin/env python3
"""ngage_phone: an emulator window for the virtual EKA1 phones (N-Gage, N-Gage QD, 6600, 7650, 3230, 6630, 7710, 9000, 9210, 9500, P800, P900, P910i, SX1; like `sydb phone`).

  python3 eka1/tools/ngage_phone.py [--model ngageqd|ngage|nokia6600|nokia7650|nokia7710|nokia9500|p800|p900|p910i] [--phone NAME] [--fresh]
                                    [--scale 2] [--keep] [--irda a|b|udp:...]

--model picks the phone (default ngageqd = N-Gage QD; ngage = N-Gage, NEM-4; nokia6600 = Nokia 6600, -M nokia6600); --phone
names its flash file (default: the model's name).

One command: it starts the phone (an ngage session, eka1/tools/ngage_sess.py, named phone-NAME)
when it isn't running, shows the screen and the phone's keys, and ends the session when the window
closes (--keep leaves it running; a session it joined is never stopped).
The phone keeps its flash (C:, settings) in build/ngage/phones/NAME.flash between boots (Q55);
--fresh starts factory-fresh: the first boot formats C: before drawing anything (a blank/white screen: N-Gage ~40 s,
6600 ~60 s, 3230 ~150 s; not a hang, docs/eka1-ngage.md "First boot is slow"); later boots are fast.

- Screen: QMP screendump of the board's console, i.e. what the board shows (the window server's
  screen chunk, H-ngage-fb, or the panel), refreshed 10 times a second.
- Keys: the buttons and the host keyboard send real key down/up events (QMP input-send-event,
  QEMU key codes); the board maps them to the N-Gage keypad (ngage.c NGAGE_KEYS), so a long
  press is a long press.
  Host keyboard: arrows, Enter = select, F1/F2 = left/right softkey, F3 = call (green),
  F4 = end (red), F5 = menu, Backspace = clear, Shift = edit, 0-9, * and #, F12 = power.
- Infrared (6600, 6260, 9210, 9500, 9000, 9110 ...): --irda a on one phone and --irda b on another (different --phone names)
  links them; eka1/tools/ngage_irsend.py takes end b for a phone on a. 6600: Menu, Connect., Infrared to receive,
  an item's Send, Via infrared to send. 9210: Menu, Tools, Receive via infrared; File, Send, Via infrared. 9500:
  Chr + Right turns infrared on; a Calendar entry's File, Send, Via infrared (docs/eka1-ngage.md "Infrared").
- Nokia 7650: a Slide button (or F7) opens and closes the keypad slide (qom-set /machine slide-closed); the
  phone starts with it open. Closed, the keypad locks and the camera (behind the slide) is on stand-by; open,
  the camera shows the board's test pattern (ngage_cam.c, docs/devices/nokia-7650-nhl2/camera.md).
- Nokia 6260: a Fold/swivel list sets the position of the fold and the swivel display (qom-set /machine swivel 0-5,
  ekeyb's own position numbers; H-rm25-switches). Open (1) is the power-on state; Closed (0) turns the lights off;
  3, 4 and 5 start Camera, each with its own screen orientation; 2 has no visible effect. Which real positions 2-5
  are is [I] (docs/devices/nokia-6260-rm25/bring-up.md "Swivel").
- Nokia 9500 Communicator: two screens, the cover (130x130, its own console: screendump
  device=cover) and the inner 640x200 (the OMAP LCD controller, console 0), and a Lid button
  (qom-set /machine cover-open). The phone starts with the lid closed. The host keyboard is the
  phone's QWERTY while the lid is open (nokia9500_kbd.c maps the keys): letters, digits, Esc, Tab,
  arrows, Enter, Space, Backspace, Shift, Ctrl, Alt = Chr, Menu; F1-F8 = the application keys.
  F9-F12 = the four command buttons beside the inner screen (Cmd 1 = OK), lid open or closed.
  With the lid closed the same keys drive the cover keypad: 0-9, * and # (or \\), F1/F2 = left/right
  softkey, Enter = select, F3 = call, F4/Esc = end, arrows = scroll (not confirmed).
- Ericsson R380: starts with the flip open (the whole 360x120 screen, the mouse = the pen); Close flip
  (F9) = the phone view seen through the flip's window, turned upright, and the flip's keys, which press the touch
  screen. Host keys with the flip closed: 0-9 * #, Backspace = C, Enter = Yes, Esc = No, arrows.
- Sony Ericsson P910i, P900, P800: one 208x320 screen; the mouse is the pen (pressed = touching); a Flip button
  (qom-set /machine flip-closed; the phone starts with the flip open). Keys go to the flip keypad's
  pads: with the flip closed 0-9, * and # (or \\), F1-F4 the keys above the digits; with it open the
  QWERTY letters, Backspace, Enter, Space, Shift, comma, period; F5-F7 the corner pads, Enter =
  Confirm, Up/Down = the jog dial, F8 = the side key (p910i_input.c; key names partly [I]).
- Nokia 9000 / 9000i Communicator (--model nokia9000 / nokia9000i; GEOS on an x86 PDA side, qemu-system-i386,
  docs/devices/nokia-9000/bring-up.md): one 640x200 screen; the host keyboard is the QWERTY (letters, digits,
  arrows, Enter, Esc, Tab, Space, Backspace); F1-F4 = the four command buttons beside the screen (F1 = OK);
  F5-F12, Page Up/Down and Insert reach the other keys [I which]. A blank phone formats its user flash on the
  first boot (the board holds the service keys); no phone side ("PHONE OFF"); no crash catches.
- Nokia 9110 / 9110i Communicator (--model nokia9110 / nokia9110i; GEOS on an AMD Élan SC450, qemu-system-i386,
  docs/devices/nokia-9110/bring-up.md): one 640x200 screen, the host keyboard is the QWERTY as on the 9000.
  A new phone is formatted on its first boot (the board holds Shift+Tab+F and presses F1 = Format; ~40 s
  until the start-up wizard). Hold keys at least ~0.1 s: the BIOS debounces.
- Nokia N90: the cover (130x130) and the main 352x416 display; a Position list sets fold, display twist and camera angle
  together: Fold open, Camera mode (closed, camera at 90 degrees: viewfinder on the cover), Fold closed, Imaging mode
  (twisted: the main display is shown in landscape). F10 = capture key fully pressed, F14 = half (focus), Page Down / F11
  and Page Up / F13 = the display half's two softkeys, I J K L M = the side joystick, F9 = voice key [I].
- Nokia 7710: one 640x320 touch screen; the mouse is the pen (pressed = touching). Keys
  (nokia7710_input.c, names partly [I]): arrows + Enter = the 5-way key, F1 = Menu, F2 or Home = Desk,
  F3 = call, F4 = end, Esc or Backspace = back, F5-F7 = the other hardware keys. C: is kept in
  build/ngage/phones/NAME.flash (the partition image).
"""
import argparse, os, pathlib, subprocess, sys, time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import ngage_sess as ns  # noqa: E402
import ngage_models as M  # noqa: E402  (every model's displays, keys, buttons and switches)

from PyQt6 import QtCore, QtGui, QtWidgets
Qt = QtCore.Qt


def qt_key(name):
    return getattr(Qt.Key, 'Key_' + name)


def qt_keys(names):
    """A model's host key map (Qt.Key names, ngage_models) -> {Qt.Key: value}."""
    return {qt_key(k): v for k, v in names.items()}


class PhoneIO:
    """What the phone window and a wall tile share: the model's displays, keys, pen and switches, over QMP.
    The widget provides cmd(name, **args) (a QMP command; raises OSError / ValueError) and note(text) (an error line),
    and calls setup_io() before laying out self.labels (one per view)."""

    def setup_io(self, model, scale, exact=False):
        self.model, self.m = model, M.MODELS[model]
        # (name, QMP screendump arguments, size in phone pixels, scale)
        self.views = [(d.name, d.dump_args, d.size, M.display_scale(d, scale, exact)) for d in self.m.displays]
        self.host_keys = qt_keys(self.m.keys)
        self.hotkey = qt_key(self.m.toggle.hotkey) if self.m.toggle and self.m.toggle.hotkey else None
        t = self.m.toggle
        self.switch_on = bool(t and t.start)
        self.turned = set(t.turn) if t and self.switch_on else set()
        self.pad_closed = False                     # the R380's flip (the board starts open)

    def view_size(self, name, size, sc):
        w, h = (size[1], size[0]) if name in self.turned else size
        if self.pad_closed and name == 'screen':
            x0, x1 = self.m.flip_pad.strip
            w, h = size[1], x1 - x0
        return round(w * sc), round(h * sc)

    def size_labels(self):
        for (name, _, size, sc), label in zip(self.views, self.labels):
            label.setFixedSize(*self.view_size(name, size, sc))

    def view_image(self, name, img):
        """As the phone is held: a display drawn sideways turned upright; the R380's closed flip shows only its window."""
        if self.pad_closed and name == 'screen':
            x0, x1 = self.m.flip_pad.strip
            img = img.copy(x0, 0, x1 - x0, img.height()).transformed(QtGui.QTransform().rotate(-90))
        elif name in self.turned:
            img = img.transformed(QtGui.QTransform().rotate(-90))
        return img

    def grab(self, shot):
        """Screendump every view into its label (raises OSError / ValueError when QEMU is gone)."""
        for (name, args, _, sc), label in zip(self.views, self.labels):
            if 'error' in self.cmd('screendump', filename=shot, **args):
                continue
            img = QtGui.QImage(shot)
            if img.isNull():
                continue
            img = self.view_image(name, img)
            label.setPixmap(QtGui.QPixmap.fromImage(img).scaled(
                round(img.width() * sc), round(img.height() * sc), Qt.AspectRatioMode.IgnoreAspectRatio,
                Qt.TransformationMode.SmoothTransformation if sc < 1 else Qt.TransformationMode.FastTransformation))

    # ---- input ----
    def key(self, code, down):
        codes = code.split('+')                     # 'a+b': b is pressed after a and released before it
        try:
            for c in codes if down else reversed(codes):
                self.cmd('input-send-event', events=[
                    {'type': 'key', 'data': {'down': down, 'key': {'type': 'qcode', 'data': c}}}])
        except (OSError, ValueError) as e:
            self.note('key: %s' % e)

    def touch(self, x, y, w, h, down=None):
        """Absolute pointer at (x, y) of a w x h screen, with the button down / up / unchanged (None)."""
        ev = [{'type': 'abs', 'data': {'axis': 'x', 'value': (2 * x + 1) * 32768 // (2 * w)}},
              {'type': 'abs', 'data': {'axis': 'y', 'value': (2 * y + 1) * 32768 // (2 * h)}}]
        if down is not None:
            ev.append({'type': 'btn', 'data': {'down': down, 'button': 'left'}})
        try:
            self.cmd('input-send-event', events=ev)
        except (OSError, ValueError) as err:
            self.note('pen: %s' % err)

    def pen(self, e, down=None):
        """The touch screen: the mouse on the first display."""
        l, (w, h) = self.labels[0], self.views[0][2]
        x = min(max(int(e.position().x() * w / l.width()), 0), w - 1)
        y = min(max(int(e.position().y() * h / l.height()), 0), h - 1)
        self.touch(x, y, w, h, down)

    def pen_event(self, e):
        """The pen part of an event filter on the first display: True when the event was the pen's."""
        t = e.type()
        mouse = (QtCore.QEvent.Type.MouseButtonPress, QtCore.QEvent.Type.MouseButtonRelease, QtCore.QEvent.Type.MouseMove)
        if t not in mouse:
            return False
        if self.pad_closed:
            return True                             # the closed flip covers the touch screen: its keys instead
        if t == QtCore.QEvent.Type.MouseMove:
            if not e.buttons() & Qt.MouseButton.LeftButton:
                return False
            self.pen(e)
            return True
        if e.button() != Qt.MouseButton.LeftButton:
            return False
        self.pen(e, t == QtCore.QEvent.Type.MouseButtonPress)
        return True

    def pad_key(self, name, down):
        """A key on the R380's closed flip: the pen down / up at the point the key presses."""
        x, y = {k[0]: k[1] for row in self.m.flip_pad.pad for k in row if k}[name]
        w, h = self.views[0][2]
        self.touch(x, y, w, h, down)

    # ---- switches ----
    def release_all(self, codes):
        for code in sorted(codes):
            self.key(code, False)

    def toggle_switch(self):
        """The model's two-state switch (slide, flip, lid, fold): True when it moved."""
        t = self.m.toggle
        try:
            cur = self.switch_on if t.start is not None else bool(
                self.cmd('qom-get', path='/machine', property=t.prop).get('return'))
            new = not cur
            r = self.cmd('qom-set', path='/machine', property=t.prop,
                         value=t.gpio + str(int(new)) if t.gpio else new)
        except (OSError, ValueError) as err:
            self.note('%s: %s' % (t.prop, err))
            return False
        if 'error' in r:
            self.note('%s: %s' % (t.prop, r['error']))
            return False
        self.switch_on = new
        if t.keys is not None:
            self.switched_keys(qt_keys(t.keys if new else self.m.keys))
        if t.turn:
            self.turned = set(t.turn) if new else set()
            self.size_labels()
        return True

    def switched_keys(self, keys):
        """The host key map changes (the E70 unfolded): the keys down now would never be released."""
        self.host_keys = keys

    def switch_label(self):
        return self.m.toggle.labels[self.switch_on]

    def set_choice(self, index):
        """One of the model's positions: every property it names, then the displays it turns."""
        _, props, turned = self.m.choice.items[index]
        try:
            for prop, value in props.items():
                self.cmd('qom-set', path='/machine', property=prop, value=value)
        except (OSError, ValueError) as err:
            self.note('position: %s' % err)
        self.turned = set(turned)
        self.size_labels()

    def set_pad(self, closed):
        """The R380's flip (r380_input.c flip-closed): True when it moved."""
        try:
            self.cmd('qom-set', path='/machine', property=self.m.flip_pad.prop, value=closed)
        except (OSError, ValueError) as err:
            self.note('flip: %s' % err)
            return False
        self.pad_closed = closed
        self.size_labels()
        return True


def no_focus(w):
    w.setFocusPolicy(Qt.FocusPolicy.NoFocus)
    return w


class Phone(PhoneIO, QtWidgets.QWidget):
    def __init__(self, session, scale, model='ngageqd'):
        super().__init__()
        self.session, self.scale = session, scale
        self.qmp = ns.Qmp(session)
        self.shot = str(ns.sdir(session) / 'screen.ppm')
        self.setup_io(model, scale)
        m = self.m
        self.setWindowTitle('%s (%s, session %s)' % (m.title, model, session))
        lay = QtWidgets.QVBoxLayout(self)
        self.labels = []
        row = QtWidgets.QHBoxLayout()
        for _ in self.views:
            l = QtWidgets.QLabel()
            l.setStyleSheet('background: white')
            row.addWidget(l, alignment=Qt.AlignmentFlag.AlignVCenter)
            self.labels.append(l)
        self.size_labels()
        lay.addLayout(row)
        self.status = QtWidgets.QLabel('booting...')
        lay.addWidget(self.status)
        if m.touch:
            self.labels[0].installEventFilter(self)   # the pen
        lay.addLayout(self.button_grid(m.buttons, self.key))
        if m.flip_pad:
            self.pad_closed = self.read_bool(m.flip_pad.prop)
            self.flip = no_focus(QtWidgets.QPushButton())
            self.flip.clicked.connect(lambda: self.on_pad(not self.pad_closed))
            lay.addWidget(self.flip)
            self.pad = QtWidgets.QWidget()
            self.pad.setLayout(self.button_grid(m.flip_pad.pad, self.pad_key, by_label=True))
            lay.addWidget(self.pad)
            self.on_pad(self.pad_closed, move=False)
        self.switch = None
        if m.toggle:
            self.switch = no_focus(QtWidgets.QPushButton(self.switch_label()))
            self.switch.clicked.connect(self.on_switch)
            lay.addWidget(self.switch)
        if m.choice:
            row = QtWidgets.QHBoxLayout()
            row.addWidget(QtWidgets.QLabel(m.choice.label))
            self.choice = no_focus(QtWidgets.QComboBox())
            for text, _, _ in m.choice.items:
                self.choice.addItem(text)
            self.choice.activated.connect(self.set_choice)
            row.addWidget(self.choice, 1)
            lay.addLayout(row)
        self.t0 = time.time()
        self.timer = QtCore.QTimer(self)
        self.timer.timeout.connect(self.tick)
        self.timer.start(100)
        self.held = set()                           # host keys down now (released when the window loses the focus)

    def button_grid(self, rows, send, by_label=False):
        grid = QtWidgets.QGridLayout()
        for r, row in enumerate(rows):
            for c, k in enumerate(row):
                if not k:
                    continue
                label, code = k
                if by_label:
                    code = label
                b = no_focus(QtWidgets.QPushButton(label))
                b.pressed.connect(lambda code=code: send(code, True))
                b.released.connect(lambda code=code: send(code, False))
                grid.addWidget(b, r, c)
        return grid

    # PhoneIO's widget side
    def cmd(self, name, **args):
        return self.qmp.cmd(name, **args)

    def note(self, text):
        self.status.setText(text)

    def read_bool(self, prop):
        try:
            return bool(self.cmd('qom-get', path='/machine', property=prop).get('return'))
        except (OSError, ValueError):
            return False

    def size_labels(self):
        super().size_labels()
        QtCore.QTimer.singleShot(0, self.adjustSize)

    def switched_keys(self, keys):
        self.release_all(self.held)
        self.held.clear()
        super().switched_keys(keys)

    def on_switch(self):
        if self.toggle_switch():
            self.switch.setText(self.switch_label())

    def on_pad(self, closed, move=True):
        if move and not self.set_pad(closed):
            return
        self.pad.setVisible(self.pad_closed)
        self.flip.setText('Open flip' if self.pad_closed else 'Close flip')
        self.size_labels()

    def keyPressEvent(self, e):
        if e.isAutoRepeat():
            return
        if self.hotkey is not None and e.key() == self.hotkey:
            self.on_switch()                        # the 7650's F7 = the slide (keeps the button's label right)
            return
        pad = self.m.flip_pad
        if pad:
            if e.key() == qt_key(pad.hotkey):
                self.on_pad(not self.pad_closed)
            elif self.pad_closed and e.key() in qt_keys(pad.host):
                self.pad_key(qt_keys(pad.host)[e.key()], True)
            return
        code = self.host_keys.get(e.key())
        if code:
            self.held.add(code)
            self.key(code, True)

    def keyReleaseEvent(self, e):
        if e.isAutoRepeat():
            return
        pad = self.m.flip_pad
        if pad:
            if self.pad_closed and e.key() in qt_keys(pad.host):
                self.pad_key(qt_keys(pad.host)[e.key()], False)
            return
        code = self.host_keys.get(e.key())
        if code:
            self.held.discard(code)
            self.key(code, False)

    def changeEvent(self, e):
        # Alt+Tab (or any switch away) takes the focus before the key comes up: the window never sees the release
        # and the phone kept Alt pressed. Release every host key still down when the window loses the focus.
        if e.type() == QtCore.QEvent.Type.ActivationChange and not self.isActiveWindow():
            self.release_all(self.held)
            self.held.clear()
        super().changeEvent(e)

    def eventFilter(self, obj, e):
        return self.pen_event(e) or super().eventFilter(obj, e)

    def tick(self):
        try:
            self.grab(self.shot)
        except (OSError, ValueError) as e:
            self.status.setText('QEMU gone: %s' % e)
            self.timer.stop()
            return
        st = ns.call(self.session, {'op': 'status'}, 2)
        hit = st.get('hit') or {}
        self.status.setText('%s, %.0f s%s' % (st['state'], time.time() - self.t0,
                            ('  (%s: see %s)' % (hit.get('label'), hit.get('dump', ''))) if hit else ''))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--scale', type=int, default=2)
    ap.add_argument('--model', default='ngageqd', choices=sorted(M.MODELS),
                    help='which phone model: ' + ', '.join('%s = %s' % (k, v.title) for k, v in M.MODELS.items()))
    ap.add_argument('--phone', help="which phone (its flash file); default: the model's name")
    ap.add_argument('--mmc', default='', help='memory card image (E:), made with eka1/tools/ngage_card.py')
    ap.add_argument('--mmc2', default='', help='Nokia N800 / N810: a card image in the internal slot as well')
    ap.add_argument('--irda', default='', help='infrared (6600, 9210, 9500 ...): "a" or "b" = the two ends of a local UDP link (one phone '
                    'each), or udp:HOST:PORT@[LHOST]:LPORT (docs/eka1-ngage.md "Infrared")')
    ap.add_argument('--dsp', default='', choices=['', 'c55x', 'stub'], help='Nokia 770, N800, N810, 9500, 7710, 6630, 6680, N70, N72, N90: stub = without the phone\'s own DSP '
                    'program, for comparisons (default: c55x, the program runs on src/c55x)')
    ap.add_argument('--fresh', action='store_true', help='factory-fresh: forget the saved flash')
    ap.add_argument('--keep', action='store_true', help='leave the session running when the window closes')
    a = ap.parse_args()
    a.phone = a.phone or a.model
    a.session = 'phone-' + a.phone
    flash = ns.ROOT / 'build/ngage/phones' / (a.phone + '.flash')
    flash.parent.mkdir(parents=True, exist_ok=True)
    started = False
    try:
        running = ns.call(a.session, {'op': 'status'}, 2)['state'] in ('running', 'frozen', 'paused')
    except OSError:
        running = False
    if running and a.fresh:
        subprocess.run([sys.executable, ns.__file__, '-s', a.session, 'stop'], stdout=subprocess.DEVNULL)
        running = False
    if a.fresh and flash.exists():
        flash.unlink()
    if not running:
        # crash catches only: a fault freezes the machine and the status line names the dump
        subprocess.run([sys.executable, ns.__file__, '-s', a.session, 'start', '--model', a.model,
                        '--flash', str(flash)]
                       + (['--mmc', os.path.abspath(a.mmc)] if a.mmc else [])
                       + (['--mmc2', os.path.abspath(a.mmc2)] if a.mmc2 else [])
                       + (['--irda', a.irda] if a.irda else [])
                       + (['--dsp', a.dsp] if a.dsp else []),
                       check=True, stdout=subprocess.DEVNULL)
        started = True
    app = QtWidgets.QApplication(sys.argv)
    import signal
    for sig in (signal.SIGINT, signal.SIGTERM):        # Ctrl+C closes the window like the X button
        signal.signal(sig, lambda *_: app.quit())
    w = Phone(a.session, a.scale, a.model)
    w.show()
    rc = app.exec()
    if started and not a.keep:
        subprocess.run([sys.executable, ns.__file__, '-s', a.session, 'stop'], stdout=subprocess.DEVNULL)
    return rc


if __name__ == '__main__':
    sys.exit(main())
