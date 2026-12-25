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

from PyQt6 import QtCore, QtGui, QtWidgets
Qt = QtCore.Qt

# Nokia 6260: ekeyb's swivel/fold positions (machine property swivel; scan codes 0xB6, B7, B8, BB, BA, B9) and what
# the phone does in each [V run]; the physical position behind 2-5 is [I]
SWIVEL_6260 = [
    (1, 'Work mode (1)'),
    (0, 'Closed mode (0)'),
    (2, 'Position 2: no visible effect'),
    (3, 'Imaging mode: Self-portrait (3)'),
    (4, 'Imaging mode: Normal (4)'),
    (5, 'Browse mode (5)'),
]

# Nokia N90: the positions the phone's hinges allow, (label, fold closed, display twisted, camera angle); the sensors are
# in docs/devices/nokia-n90-rm42/displays.md. The first is the power-on state.
N90_MODES = [
    ('Fold open', False, False, 180),
    ('Camera mode', True, False, 90),
    ('Fold closed', True, False, 180),
    ('Imaging mode', False, True, 180),
]
# The displays the phone draws sideways because it is held on its side then, turned back here: (position, view)
N90_TURNED = {('Camera mode', 'cover'), ('Imaging mode', 'screen')}

# (label, QEMU qcode) rows: the N-Gage QD's keys; the board maps each qcode (ngage.c NGAGE_KEYS)
KEY_ROWS = [
    [('Left soft', 'f1'), ('Menu', 'f5'), ('Right soft', 'f2')],
    [('Call', 'f3'), ('▲', 'up'), ('End', 'f4')],
    [('◀', 'left'), ('Select', 'ret'), ('▶', 'right')],
    [('C', 'backspace'), ('▼', 'down'), ('Power', 'f12')],
    [('1', '1'), ('2 (abc)', '2'), ('3 (def)', '3')],
    [('4 (ghi)', '4'), ('5 (jkl)', '5'), ('6 (mno)', '6')],
    [('7 (pqrs)', '7'), ('8 (tuv)', '8'), ('9 (wxyz)', '9')],
    [('*', 'kp_multiply'), ('0', '0'), ('#', 'f10')],
]

HOST_KEYS = {
    Qt.Key.Key_Up: 'up', Qt.Key.Key_Down: 'down', Qt.Key.Key_Left: 'left', Qt.Key.Key_Right: 'right',
    Qt.Key.Key_Return: 'ret', Qt.Key.Key_Enter: 'ret', Qt.Key.Key_Backspace: 'backspace',
    Qt.Key.Key_F1: 'f1', Qt.Key.Key_F2: 'f2', Qt.Key.Key_F3: 'f3', Qt.Key.Key_F4: 'f4',
    Qt.Key.Key_F5: 'f5', Qt.Key.Key_F12: 'f12', Qt.Key.Key_Asterisk: 'kp_multiply',
    Qt.Key.Key_NumberSign: 'f10', Qt.Key.Key_Shift: 'shift',
}
for i in range(10):
    HOST_KEYS[getattr(Qt.Key, 'Key_%d' % i)] = str(i)


TITLES = {'nokia7650': 'Nokia 7650', 'nokia3650': 'Nokia 3650', 'nokia3660': 'Nokia 3660',
          'ngageqd': 'N-Gage QD', 'ngage': 'N-Gage', 'nokia6600': 'Nokia 6600',
          'nokia3230': 'Nokia 3230', 'nokia6260': 'Nokia 6260', 'nokia6670': 'Nokia 6670', 'nokia7610': 'Nokia 7610',
          'nokia5500': 'Nokia 5500 Sport', 'nokia6630': 'Nokia 6630', 'nokia6680': 'Nokia 6680', 'nokia6681': 'Nokia 6681',
          'nokian70': 'Nokia N70', 'nokian72': 'Nokia N72', 'nokian90': 'Nokia N90', 'nokiae61i': 'Nokia E61i',
          'nokiae60': 'Nokia E60', 'nokiae61': 'Nokia E61', 'nokiae62': 'Nokia E62', 'nokiae65': 'Nokia E65',
          'nokian75': 'Nokia N75', 'nokian77': 'Nokia N77', 'nokia3250': 'Nokia 3250', 'nokiae50': 'Nokia E50', 'nokiae70': 'Nokia E70', 'nokian71': 'Nokia N71',
          'nokian73': 'Nokia N73', 'nokian80': 'Nokia N80', 'nokian91': 'Nokia N91', 'nokian92': 'Nokia N92',
          'nokia9000': 'Nokia 9000 Communicator', 'nokia9000i': 'Nokia 9000i Communicator',
          'nokia9110': 'Nokia 9110 Communicator', 'nokia9110i': 'Nokia 9110i Communicator',
          'nokia9210': 'Nokia 9210 Communicator', 'nokia9210i': 'Nokia 9210i Communicator',
          'nokia9300': 'Nokia 9300', 'nokia9300i': 'Nokia 9300i', 'nokia9500': 'Nokia 9500 Communicator', 'sx1': 'Siemens SX1',
          'nokia7710': 'Nokia 7710',
          'r380': 'Ericsson R380', 'p800': 'Sony Ericsson P800', 'p900': 'Sony Ericsson P900', 'p910i': 'Sony Ericsson P910i',
          'nokia6708': 'Nokia 6708', 'motoa925': 'Motorola A920 / A925', 'motoa1000': 'Motorola A1000',
          'nokia770_2005': 'Nokia 770 (OS 2005)', 'nokia770_2006': 'Nokia 770 (OS 2006)',
          'nokian800_2006': 'Nokia N800 (OS 2007)', 'nokian800_2007': 'Nokia N800 (OS 2007)', 'nokian800_2008': 'Nokia N800 (OS 2008)',
          'nokian810_2007': 'Nokia N810 (OS 2008, 1.2007.42)', 'nokian810_2008': 'Nokia N810 (OS 2008, 5.2008.43)'}

# the clamshell Communicators (cover panel, lid, QWERTY): the 9300 and the 9500
COMMUNICATORS = ('nokia9300', 'nokia9300i', 'nokia9500')

# Nokia 9500: every host key goes to the board as a qcode (nokia9500_kbd.c RA2_KEYS maps them)
QWERTY = {getattr(Qt.Key, 'Key_' + c): c.lower() for c in 'ABCDEFGHIJKLMNOPQRSTUVWXYZ'}
QWERTY.update({getattr(Qt.Key, 'Key_%d' % i): str(i) for i in range(10)})
QWERTY.update({getattr(Qt.Key, 'Key_F%d' % i): 'f%d' % i for i in range(1, 13)})
QWERTY.update({
    Qt.Key.Key_Escape: 'esc', Qt.Key.Key_Tab: 'tab', Qt.Key.Key_CapsLock: 'caps_lock',
    Qt.Key.Key_Shift: 'shift', Qt.Key.Key_Control: 'ctrl', Qt.Key.Key_Alt: 'alt', Qt.Key.Key_Menu: 'menu',
    Qt.Key.Key_Up: 'up', Qt.Key.Key_Down: 'down', Qt.Key.Key_Left: 'left', Qt.Key.Key_Right: 'right',
    Qt.Key.Key_Space: 'spc', Qt.Key.Key_Return: 'ret', Qt.Key.Key_Enter: 'ret',
    Qt.Key.Key_Backspace: 'backspace', Qt.Key.Key_Apostrophe: 'apostrophe', Qt.Key.Key_Semicolon: 'semicolon',
    Qt.Key.Key_Period: 'dot', Qt.Key.Key_Comma: 'comma', Qt.Key.Key_Equal: 'equal', Qt.Key.Key_Slash: 'slash',
    Qt.Key.Key_Backslash: 'backslash', Qt.Key.Key_NumberSign: 'backslash', Qt.Key.Key_Insert: 'insert',
    Qt.Key.Key_Asterisk: 'kp_multiply',
})
RA2_BUTTONS = [[('Cover: left soft', 'f1'), ('Select', 'ret'), ('Right soft', 'f2'), ('Call', 'f3'),
                ('End', 'f4'), ('*', 'kp_multiply'), ('#', 'backslash')],
               [('Cmd 1 (OK)', 'f9'), ('Cmd 2', 'f10'), ('Cmd 3', 'f11'), ('Cmd 4', 'f12'),
                ('Esc', 'esc'), ('Enter', 'ret'), ('Chr', 'alt'), ('Menu', 'menu')],
               [('Desk', 'f1'), ('Telephone', 'f2'), ('Messaging', 'f3'), ('Internet', 'f4'),
                ('Contacts', 'f5'), ('Documents', 'f6'), ('Calendar', 'f7'), ('My own', 'f8')]]


P800_BUTTONS = [[('Confirm', 'f6'), ('Jog ▲', 'up'), ('Camera', 'f8')],
                [('Jog Back', 'f5'), ('Jog ▼', 'down'), ('Jog Fwd', 'f7')]]

# Sony Ericsson P910i (p910i_input.c maps them): the flip keypad's pads (flip closed: digits, *, #,
# F1-F4 the four keys above them; flip open: the QWERTY letters, Backspace, Enter, Space, Shift,
# comma, period, Alt = RightFunc), F5-F7 the corner pads, Enter = (1023, 1023) = Confirm [I],
# arrows up/down = jog dial, F8 = camera, F9 = flip. The pen is the mouse on the screen.
P910_KEYS = dict(QWERTY)
P910_KEYS.update({Qt.Key.Key_NumberSign: 'backslash', Qt.Key.Key_Asterisk: 'kp_multiply'})
P910_BUTTONS = [[('OK', 'f1'), ('Back', 'f2'), ('C', 'f3'), ('Options', 'f4')],
                [('Jog ▲', 'up'), ('1', '1'), ('2', '2'), ('3', '3')],
                [('Confirm', 'f6'), ('4', '4'), ('5', '5'), ('6', '6')],
                [('Jog ▼', 'down'), ('7', '7'), ('8', '8'), ('9', '9')],
                [('Jog Back', 'f5'), ('*', 'kp_multiply'), ('0', '0'), ('#', 'backslash')],
                [('Jog Fwd', 'f7'), ('Camera', 'f8')]]


# Nokia 7710 (nokia7710_input.c RM12_KEYS maps the qcodes to ekeyp's matrix)
RM12_KEYS = {Qt.Key.Key_Up: 'up', Qt.Key.Key_Down: 'down', Qt.Key.Key_Left: 'left', Qt.Key.Key_Right: 'right',
             Qt.Key.Key_Return: 'ret', Qt.Key.Key_Enter: 'ret', Qt.Key.Key_Escape: 'esc',
             Qt.Key.Key_Backspace: 'backspace', Qt.Key.Key_Home: 'home'}
RM12_KEYS.update({getattr(Qt.Key, 'Key_F%d' % i): 'f%d' % i for i in range(1, 8)})
RM12_BUTTONS = [[('Menu', 'f1'), ('Desk', 'f2'), ('Call', 'f3'), ('End', 'f4'), ('Back', 'esc')],
                [('◀', 'left'), ('▲', 'up'), ('Select', 'ret'), ('▼', 'down'), ('▶', 'right')],
                [('Voice', 'f5'), ('Zoom', 'f6'), ('Switch', 'f7')]]

N7650_KEYS = {**HOST_KEYS, Qt.Key.Key_F6: 'f6'}
N7650_BUTTONS = [row[:] for row in KEY_ROWS] + [[('Voice', 'f6')]]
NGAGE_KEYS = {**HOST_KEYS, Qt.Key.Key_F6: 'f6', Qt.Key.Key_F7: 'f7'}
NGAGE_BUTTONS = [row[:] for row in KEY_ROWS] + [[('Music', 'f7'), ('Radio', 'f6')]]
N6260_KEYS = {**HOST_KEYS, Qt.Key.Key_F6: 'f6', Qt.Key.Key_F7: 'f7', Qt.Key.Key_F8: 'f8'}
N6260_BUTTONS = [row[:] for row in KEY_ROWS] + [[('Voice/Cam', 'f6'), ('Vol Up', 'f7'), ('Vol Down', 'f8')]]
SX1_BUTTONS = [row[:] for row in KEY_ROWS] + [[('Voice (F6)', 'f6'), ('Camera (F7)', 'f7')]]

# Nokia 6708 (nokia6708.c N6708_KEYS): the keypad doubles as UIQ's four-way (2 / 8 / 4 / 6, 5 = confirm: the arrows
# and Enter); side up / down on PgUp / PgDn; F3 Call, F5 Function side key, F6 End key, F7 Right soft key, F8 Left
# soft key, # F9 Camera key, F12 power; # = F10 as on the other phones. The mouse on the screen is the pen
# (pressed = touching; nokia6708.c H-6708-touch).
N6708_KEYS = {**HOST_KEYS, Qt.Key.Key_F6: 'f6', Qt.Key.Key_F7: 'f7', Qt.Key.Key_F8: 'f8', Qt.Key.Key_F9: 'f9',
              Qt.Key.Key_F10: 'f10', Qt.Key.Key_PageUp: 'pgup', Qt.Key.Key_PageDown: 'pgdn'}
N6708_BUTTONS = [
    [('Call', 'f3'), ('Left soft', 'f8'), ('Right soft', 'f7'), ('End', 'f6')],
    [('Function', 'f5'), ('1', '1'), ('2 ▲', '2'), ('3', '3')],
    [('Side ▲', 'pgup'), ('4 ◀', '4'), ('5 OK', '5'), ('6 ▶', '6')],
    [('Side ▼', 'pgdn'), ('7', '7'), ('8 ▼', '8'), ('9', '9')],
    [('Camera', 'f9'), ('*', 'kp_multiply'), ('0', '0'), ('#', 'f10')],
    [('Power', 'f12')],
]

# Motorola A920 / A925 / A1000 (moto_paragon.c PAR_A925_KEYS, PAR_A1000_KEYS): no digit keys, the screen is the keypad.
# The mouse is the pen. Names: the user manuals'. The A925's End is its power key (hold = off); it locks with Shortcut,
# then Game B. The A1000 locks with the slide switch (F9, on while held).
PARAGON_MODELS = ('motoa925', 'motoa1000')
PARAGON_KEYS = {**HOST_KEYS, Qt.Key.Key_F6: 'f6', Qt.Key.Key_F7: 'f7', Qt.Key.Key_F8: 'f8', Qt.Key.Key_F9: 'f9',
                Qt.Key.Key_PageUp: 'pgup', Qt.Key.Key_PageDown: 'pgdn'}
A925_BUTTONS = [
    [('Game A', 'f1'), ('Speakerphone', 'f5'), ('Game B', 'f2')],
    [('Vol +', 'pgup'), ('Vol −', 'pgdn'), ('Voice', 'f6')],
    [('Shortcut', 'f8'), ('▲', 'up'), ('Triangle (3)', 'f7')],
    [('◀', 'left'), ('Select', 'ret'), ('▶', 'right')],
    [('End / Power', 'f4'), ('▼', 'down'), ('Send', 'f3')],
]
A1000_BUTTONS = [
    [('Game A', 'f1'), ('Speakerphone', 'f5'), ('Game B', 'f2')],
    [('Vol +', 'pgup'), ('Vol −', 'pgdn'), ('Camera', 'f6')],
    [('Send', 'f3'), ('▲', 'up'), ('End', 'f4')],
    [('◀', 'left'), ('Select', 'ret'), ('▶', 'right')],
    [('Triangle (3)', 'f7'), ('▼', 'down'), ('Power', 'f12')],
    [('Slide lock', 'f9')],
]

# Nokia 770 (nokia770.c): Maemo Linux, 800x480 touch screen. Home = the window switcher key, F9 slides the protective
# shell over the screen and off again (the screen blanks and locks).
N770_KEYS = {Qt.Key.Key_Up: 'up', Qt.Key.Key_Down: 'down', Qt.Key.Key_Left: 'left', Qt.Key.Key_Right: 'right',
             Qt.Key.Key_Return: 'ret', Qt.Key.Key_Enter: 'ret', Qt.Key.Key_Escape: 'esc',
             Qt.Key.Key_F4: 'f4', Qt.Key.Key_F5: 'f5', Qt.Key.Key_F6: 'f6', Qt.Key.Key_F7: 'f7', Qt.Key.Key_F8: 'f8',
             Qt.Key.Key_F9: 'f9', Qt.Key.Key_F12: 'f12'}
N770_BUTTONS = [[('Power', 'f12'), ('▲', 'up'), ('Full screen', 'f6'), ('−', 'f8'), ('+', 'f7')],
                [('◀', 'left'), ('Select', 'ret'), ('▶', 'right'), ('Esc', 'esc'), ('Menu', 'f4'), ('Home', 'f5')],
                [('Cover on/off', 'f9'), ('▼', 'down')]]
# Nokia N800 (nokian800.c): the same keys and screen, without the sliding shell.
N800_MODELS = ('nokian800_2006', 'nokian800_2007', 'nokian800_2008')
N800_KEYS = {k: v for k, v in N770_KEYS.items() if v != 'f9'}
N800_BUTTONS = N770_BUTTONS[:3]
# Nokia N810 (nokian800.c N810_KEYS): the N800 with a QWERTY keyboard on a slide. Left Alt = its Fn key, Insert = Chr,
# F9 = slides the keyboard in and out, F10 = the key lock switch.
N810_MODELS = ('nokian810_2007', 'nokian810_2008')
N810_KEYS = {**QWERTY, **N770_KEYS, Qt.Key.Key_F10: 'f10', Qt.Key.Key_Insert: 'insert', Qt.Key.Key_Alt: 'alt',
             Qt.Key.Key_Minus: 'minus', Qt.Key.Key_Plus: 'equal'}
N810_BUTTONS = N770_BUTTONS[:2] + [[('Slide', 'f9'), ('▼', 'down'), ('Lock', 'f10')]]

# Common for 6630/N70/N72/N90
BB5_KEYS = dict(HOST_KEYS)
BB5_KEYS.update({Qt.Key.Key_NumberSign: 'f8', Qt.Key.Key_Escape: 'esc', Qt.Key.Key_F6: 'f6'})
BB5_BUTTONS = [row[:] for row in KEY_ROWS]
BB5_BUTTONS[3] = [('C', 'backspace'), ('▼', 'down'), ('Edit', 'f6')]
BB5_BUTTONS[7] = [('*', 'kp_multiply'), ('0', '0'), ('#', 'f8')]

# Nokia 6630 (nokia6630_keys.h maps the qcodes to ekeyp's MPUIO matrix): as the N-Gage's rows, # = f8
RM1_KEYS = {**BB5_KEYS, Qt.Key.Key_F9: 'f9'}
RM1_BUTTONS = [row[:] for row in BB5_BUTTONS] + [[('Voice', 'f9')]]

# Nokia N70 (nokia6630_keys.h RM84_KEYS)
RM84_KEYS = {**RM1_KEYS, Qt.Key.Key_F10: 'f10', Qt.Key.Key_F11: 'f11'}
# Nokia E60 (nokia6630_keys.h RM49_KEYS): the BB5 keypad; three side keys known by scan code only [I which]
RM49_KEYS = {**BB5_KEYS, Qt.Key.Key_F9: 'f9', Qt.Key.Key_F10: 'f10', Qt.Key.Key_F11: 'f11'}
RM49_BUTTONS = [row[:] for row in BB5_BUTTONS] + [[('Key AA', 'f9'), ('Key A2', 'f10'), ('Key A3', 'f11')]]

# The other S60 3rd Edition phones of the E61i's board (nokia6630_keys.h): the BB5 keypad; the rest of each matrix by scan
# code, F9 upwards [I which key is which]. model: (screen, scan codes of F9, F10, ..)
S60V3 = {'nokian80': ((352, 416), 'AB BA'), 'nokian92': ((240, 320), 'A2 A3 AB B6 B7 B8 B9 BA E0'),
         'nokian73': ((240, 320), 'A2 A3 BA E2 E3 E6'), 'nokian71': ((240, 320), 'AA BA'),
         'nokian91': ((176, 208), 'A2 A3 AA B6 B7 B8 B9'), 'nokiae70': ((352, 416), 'AA'),
         'nokian75': ((240, 320), 'A2 A3 B6 B8 B9 BA E3 E6'),
         'nokiae65': ((240, 320), 'A2 A3 AA E0 E1 E2 E3'), 'nokian77': ((240, 320), 'A2 A3 BA E3 E6')}
S60V3_SIDE = {m: [('Key ' + c, 'f%d' % (9 + i)) for i, c in enumerate(v[1].split())] for m, v in S60V3.items()}
S60V3_KEYS = {**BB5_KEYS, **{getattr(Qt.Key, 'Key_F%d' % n): 'f%d' % n for n in range(9, 18)}}
S60V3_BUTTONS = {m: [row[:] for row in BB5_BUTTONS] + [k[i:i + 3] for i in range(0, len(k), 3)] for m, k in S60V3_SIDE.items()}

# The small display outside the fold / flip, and the contact that tells the phone it is closed: 'module:line', 1 = open
S60V3_COVER = {'nokian75': ((128, 160), '31:'), 'nokian92': ((128, 36), '31:'), 'nokian71': ((98, 70), '10:')}
# Nokia E70 unfolded (nokiae70_kbd.c): letters from the PC's keyboard; Alt = Chr, F6 = Shift.
E70_QWERTY = {**QWERTY, Qt.Key.Key_NumberSign: 'f8', Qt.Key.Key_Minus: 'minus', Qt.Key.Key_Control: 'ctrl_r', Qt.Key.Key_Alt: 'ctrl'}

RM84_BUTTONS = [row[:] for row in BB5_BUTTONS] + [[('Camera', 'f10'), ('Key BA', 'f11'), ('Key AA', 'f9')]]

# Nokia N90 (nokia6630_keys.h RM42_KEYS). The capture key has two contacts: half pressed (f14) focuses, fully pressed
# both are closed; the camera ignores the second without the first. The two softkeys on the display half (f11 = left /
# Options, f13 = right) are the ones to use in imaging mode, where the display's labels are next to them.
N90_CAPTURE = 'f14+f10'
RM42_KEYS = {**BB5_KEYS, Qt.Key.Key_F9: 'f9', Qt.Key.Key_F10: N90_CAPTURE,
             Qt.Key.Key_F11: 'f11', Qt.Key.Key_F13: 'f13', Qt.Key.Key_F14: 'f14',
             Qt.Key.Key_PageUp: 'f13', Qt.Key.Key_PageDown: 'f11',
             Qt.Key.Key_I: 'i', Qt.Key.Key_J: 'j', Qt.Key.Key_K: 'k', Qt.Key.Key_L: 'l', Qt.Key.Key_M: 'm'}
RM42_BUTTONS = [row[:] for row in BB5_BUTTONS] + [
    [('Display soft (Options)', 'f11'), ('Side ▲', 'i'), ('Display soft (right)', 'f13')],
    [('Side ◀', 'j'), ('Side press', 'k'), ('Side ▶', 'l')],
    [('Capture: half', 'f14'), ('Side ▼', 'm'), ('Capture: full', N90_CAPTURE)],
    [('Voice', 'f9')]]

# Nokia 5500 (nokia5500.c th_keys): the BB5 rows; the four other keys of the matrix by their scan codes [I which]
RM86_KEYS = {**RM84_KEYS, Qt.Key.Key_F12: 'f12'}
RM86_BUTTONS = [row[:] for row in BB5_BUTTONS] + [[('Key A3', 'f9'), ('Key B6', 'f10'), ('Key B5', 'f11'), ('Key A2', 'f12')]]

# Nokia E50 (nokia5500.c rm170_keys): the BB5 rows and three side keys known by scan code only [I which]
RM170_BUTTONS = [row[:] for row in BB5_BUTTONS] + [[('Key A3', 'f9'), ('Key AA', 'f10'), ('Key A2', 'f12')]]
# Nokia 3250 (rm38_keys): the same, five side keys [I which: the music keys of the turned keypad among them]
RM38_KEYS = {**RM86_KEYS, Qt.Key.Key_F13: 'f13'}
RM38_BUTTONS = [row[:] for row in BB5_BUTTONS] + [[('Key B6', 'f9'), ('Key FE', 'f10'), ('Key B7', 'f11')],
                                                  [('Key B8', 'f12'), ('Key B9', 'f13')]]

# Nokia E61i (nokia6630_keys.h RM227_KEYS): the QWERTY as typed (digits press the letter key that carries them), Enter = select,
# Tab = the keyboard's Enter. The keys known only by scan code have it as their label [I which].
RM227_KEYS = {**QWERTY, Qt.Key.Key_NumberSign: 'f8', Qt.Key.Key_Control: 'ctrl_r'}
RM227_BUTTONS = [[('Left soft', 'f1'), ('▲', 'up'), ('Right soft', 'f2')],
                 [('◀', 'left'), ('Select', 'ret'), ('▶', 'right')],
                 [('Call', 'f3'), ('▼', 'down'), ('End', 'f4')],
                 [('Menu', 'f5'), ('Enter', 'tab'), ('C', 'backspace')],
                 [('Shift', 'shift'), ('Fn (18)', 'alt'), ('Fn (19)', 'alt_r')],
                 [('Key A3', 'f6'), ('Key A2', 'f10'), ('Key AA', 'f9')],
                 [('Key E4', 'f11'), ('Key E0', 'f12'), ('Key BA', 'f13')]]
RM89_BUTTONS = RM227_BUTTONS[:-1] + [[('Key E4', 'f11')]]      # Nokia E61 and E62

# Nokia 9210 (nokia9210_keys.h RAE3_KEYS maps the qcodes to EKeyb's matrix): the QWERTY as typed, F1-F4 the
# command buttons beside the screen (F1 = the top one, OK), F9 Menu, F10 Help, F5-F8 / F11 / F12 / Insert /
# Delete the application keys (Desk, Telephone, ... [I order])
RAE3_BUTTONS = [[('Cmd 1 (OK)', 'f1'), ('Cmd 2', 'f2'), ('Cmd 3', 'f3'), ('Cmd 4', 'f4'), ('Menu', 'f9'),
                 ('Esc', 'esc'), ('Enter', 'ret'), ('Help', 'f10')],
                [('Desk', 'f5'), ('Telephone', 'f6'), ('Messaging', 'f7'), ('Internet', 'f8'), ('Contacts', 'f11'),
                 ('Calendar', 'f12'), ('Office', 'insert'), ('Extras', 'delete')]]
RAE3_HOST = dict(QWERTY)
RAE3_HOST.update({Qt.Key.Key_Delete: 'delete'})

# Nokia 9000 / 9000i (nokia9000.c n9k_matrix_xt: GEOS reads the matrix as PC/XT scan codes): the QWERTY as typed,
# F1-F4 the command buttons beside the screen (F1 = the top one, OK) [V]; F5-F12, Page Up/Down, Insert the
# application keys and the rest [I: not identified one by one]; the key right of System is XT 0x59, QEMU's kp_equals
# (no PC key has it) [I: Extras]
N9000_BUTTONS = [[('Cmd 1 (OK)', 'f1'), ('Cmd 2', 'f2'), ('Cmd 3', 'f3'), ('Cmd 4', 'f4'),
                  ('Esc', 'esc'), ('Enter', 'ret'), ('Tab', 'tab'), ('PgUp', 'pgup'), ('PgDn', 'pgdn')],
                 [('Tel (F5)', 'f5'), ('Fax (F6)', 'f6'), ('SMS (F7)', 'f7'), ('Internet (F8)', 'f8'), ('Contacts (F9)', 'f9'), ('Notes (F10)', 'f10'),
                  ('Calendar (F11)', 'f11'), ('System (F12)', 'f12'), ('Extras', 'kp_equals'), ('Help', 'insert')]]
# Ericsson R380 (r380_input.c): the keys on the closed flip press the touch screen under them; each entry is the
# point (screen pixels) a key presses [V run: 1-9, *, 0, #, C, No; Yes, Book and the four arrows 2026-12-06: the arrows
# are a cross, up (180,60) above down (150,60); (210,60) between Yes and No does nothing in a list]. The keypad is
# rotated: the phone's top is the screen's right edge.
R380_FLIP_KEYS = [
    [('Yes', (210, 30)), None, ('No', (210, 90))],
    [('\u25c0', (180, 30)), ('\u25b2', (180, 60)), ('\u25b6', (180, 90))],
    [('Book', (150, 30)), ('\u25bc', (150, 60)), ('C', (150, 90))],
    [('1', (120, 30)), ('2', (120, 60)), ('3', (120, 90))],
    [('4', (90, 30)), ('5', (90, 60)), ('6', (90, 90))],
    [('7', (60, 30)), ('8', (60, 60)), ('9', (60, 90))],
    [('*', (30, 30)), ('0', (30, 60)), ('#', (30, 90))],
]
R380_STRIP = (240, 360)     # the screen columns seen through the flip's window, shown turned upright: tele's closed
                            # view draws from column 245 (signal bar, battery) [V run]; a 120 x 120 window [inferred]
R380_HOST = {getattr(Qt.Key, 'Key_%d' % i): str(i) for i in range(10)}
R380_HOST.update({Qt.Key.Key_Asterisk: '*', Qt.Key.Key_NumberSign: '#', Qt.Key.Key_Backspace: 'C',
                  Qt.Key.Key_Return: 'Yes', Qt.Key.Key_Enter: 'Yes', Qt.Key.Key_Escape: 'No',
                  Qt.Key.Key_Up: '\u25b2', Qt.Key.Key_Down: '\u25bc', Qt.Key.Key_Left: '\u25c0',
                  Qt.Key.Key_Right: '\u25b6'})
R380_POINT = {k[0]: k[1] for row in R380_FLIP_KEYS for k in row if k}

N9000_HOST = dict(QWERTY)
N9000_HOST.update({Qt.Key.Key_PageUp: 'pgup', Qt.Key.Key_PageDown: 'pgdn', Qt.Key.Key_Insert: 'insert'})


class Phone(QtWidgets.QWidget):
    def __init__(self, session, scale, model='ngageqd'):
        super().__init__()
        self.session, self.scale, self.model = session, scale, model
        self.qmp = ns.Qmp(session)
        self.shot = str(ns.sdir(session) / 'screen.ppm')
        self.setWindowTitle('%s (%s, session %s)' % (TITLES.get(model, model), model, session))
        lay = QtWidgets.QVBoxLayout(self)
        # (label, QMP screendump arguments, size in phone pixels, scale)
        if model == 'r380':                          # 360x120 (r380_lcd.c); flip closed: the strip + flip keys
            self.views = [('screen', {}, (360, 120), scale)]
            self.host_keys = {}
        elif model in ('p800', 'p900', 'p910i'):
            self.views = [('screen', {}, (208, 320), scale)]
            self.host_keys = P910_KEYS
        elif model == 'nokia6708':                      # 208x320 (OMAP LCD controller); keys: nokia6708.c N6708_KEYS
            self.views = [('screen', {}, (208, 320), scale)]
            self.host_keys = N6708_KEYS
        elif model in PARAGON_MODELS:                   # 208x320 (OMAP LCD controller)
            self.views = [('screen', {}, (208, 320), scale)]
            self.host_keys = PARAGON_KEYS
        elif model in ('nokia770_2005', 'nokia770_2006'):
            self.views = [('screen', {}, (400, 240), scale)]
            self.host_keys = N770_KEYS
        elif model in N800_MODELS:
            self.views = [('screen', {}, (400, 240), scale)]
            self.host_keys = N800_KEYS
        elif model in N810_MODELS:
            self.views = [('screen', {}, (400, 240), scale)]
            self.host_keys = N810_KEYS
        elif model == 'sx1':                            # 176x220; keys: the default set + F6/F7 (siemens_sx1.c SX1_KEYS)
            self.views = [('screen', {}, (176, 220), scale)]
            self.host_keys = NGAGE_KEYS
        elif model in ('nokia9210', 'nokia9210i'):
            self.views = [('screen', {}, (640, 200), max(1, scale // 2 + scale % 2))]
            self.host_keys = RAE3_HOST
        elif model in ('nokia9000', 'nokia9000i', 'nokia9110', 'nokia9110i'):
            self.views = [('screen', {}, (640, 200), max(1, scale // 2 + scale % 2))]
            self.host_keys = N9000_HOST
        elif model in COMMUNICATORS:
            self.views = [('cover', {'device': 'cover'}, (130, 130), scale),
                          ('inner', {}, (640, 200), max(1, scale // 2 + scale % 2))]
            self.host_keys = QWERTY
        elif model == 'nokia7710':
            self.views = [('screen', {}, (640, 320), max(1, scale // 2 + scale % 2))]
            self.host_keys = RM12_KEYS
        elif model in ('nokia7650', 'nokia3230', 'nokia6260'):
            self.views = [('screen', {}, (176, 208), scale)]
            self.host_keys = N6260_KEYS if model == 'nokia6260' else N7650_KEYS
        elif model == 'ngage':
            self.views = [('screen', {}, (176, 208), scale)]
            self.host_keys = NGAGE_KEYS
        elif model == 'nokia5500':
            self.views = [('screen', {}, (208, 208), scale)]
            self.host_keys = RM86_KEYS
        elif model == 'nokiae50':
            self.views = [('screen', {}, (240, 320), scale)]
            self.host_keys = RM86_KEYS
        elif model == 'nokia3250':
            self.views = [('screen', {}, (176, 208), scale)]
            self.host_keys = RM38_KEYS
        elif model in ('nokiae61i', 'nokiae61', 'nokiae62'):
            self.views = [('screen', {}, (320, 240), scale)]
            self.host_keys = RM227_KEYS
        elif model == 'nokiae60':
            self.views = [('screen', {}, (352, 416), max(1, scale // 2 + scale % 2))]
            self.host_keys = RM49_KEYS
        elif model in S60V3:
            size = S60V3[model][0]
            self.views = [('screen', {}, size, max(1, scale // 2 + scale % 2) if size[0] > 320 else scale)]
            self.host_keys = S60V3_KEYS
            if model in S60V3_COVER:
                self.views.insert(0, ('cover', {'device': 'cover'}, S60V3_COVER[model][0], scale))
        elif model in ('nokia6630', 'nokia6680', 'nokia6681'):
            self.views = [('screen', {}, (176, 208), scale)]
            self.host_keys = RM1_KEYS
        elif model in ('nokian70', 'nokian72'):        # the N72: the N70's ekeyp.dll (same code) [V]
            self.views = [('screen', {}, (176, 208), scale)]
            self.host_keys = RM84_KEYS
        elif model == 'nokian90':                       # 130x130 cover + 352x416 main display; its own key list
            self.views = [('cover', {'device': 'cover'}, (130, 130), scale),
                          ('screen', {}, (352, 416), max(1, scale // 2 + scale % 2))]
            self.host_keys = RM42_KEYS
        else:
            self.views = [('screen', {}, (176, 208), scale)]
            self.host_keys = HOST_KEYS
        self.labels = []
        row = QtWidgets.QHBoxLayout()
        for name, _, (w, h), sc in self.views:
            l = QtWidgets.QLabel()
            l.setFixedSize(w * sc, h * sc)
            l.setStyleSheet('background: white')
            row.addWidget(l, alignment=Qt.AlignmentFlag.AlignVCenter)
            self.labels.append(l)
        lay.addLayout(row)
        self.status = QtWidgets.QLabel('booting...')
        lay.addWidget(self.status)
        grid = QtWidgets.QGridLayout()
        if model in COMMUNICATORS:
            self.lid = QtWidgets.QPushButton('Open lid')
            self.lid.setFocusPolicy(Qt.FocusPolicy.NoFocus)
            self.lid.clicked.connect(self.toggle_lid)
            lay.addWidget(self.lid)
        if model in ('nokia7710', 'nokia6708', 'nokia770_2005', 'nokia770_2006') + PARAGON_MODELS + N800_MODELS + N810_MODELS:
            self.labels[0].installEventFilter(self)       # the pen
        if model == 'r380':
            self.r380_setup(lay)                        # flip button, flip keys, pen
        if model in ('p800', 'p900', 'p910i'):
            self.flip = QtWidgets.QPushButton('Close flip')
            self.flip.setFocusPolicy(Qt.FocusPolicy.NoFocus)
            self.flip.clicked.connect(self.toggle_flip)
            lay.addWidget(self.flip)
            self.labels[0].installEventFilter(self)       # the pen
        rows = {'nokia9000': N9000_BUTTONS, 'nokia9000i': N9000_BUTTONS, 'nokia9110': N9000_BUTTONS, 'nokia9110i': N9000_BUTTONS,
                'nokia9210': RAE3_BUTTONS, 'nokia9210i': RAE3_BUTTONS,
                'nokia9300': RA2_BUTTONS, 'nokia9300i': RA2_BUTTONS, 'nokia9500': RA2_BUTTONS,
                'p800': P800_BUTTONS, 'p900': P910_BUTTONS, 'p910i': P910_BUTTONS, 'nokia7710': RM12_BUTTONS,
                'nokia7650': N7650_BUTTONS, 'ngage': NGAGE_BUTTONS,
                'nokia3230': N7650_BUTTONS, 'nokia6260': N6260_BUTTONS,
                'nokia5500': RM86_BUTTONS, 'nokia6630': RM1_BUTTONS, 'nokia6680': RM1_BUTTONS, 'nokia6681': RM1_BUTTONS,
                'nokian70': RM84_BUTTONS, 'nokian72': RM84_BUTTONS, 'nokian90': RM42_BUTTONS, 'nokiae61i': RM227_BUTTONS,
                'nokiae61': RM89_BUTTONS, 'nokiae62': RM89_BUTTONS, 'nokia3250': RM38_BUTTONS,
                **S60V3_BUTTONS, 'nokiae60': RM49_BUTTONS, 'nokiae50': RM170_BUTTONS,
                'sx1': SX1_BUTTONS, 'r380': [], 'nokia6708': N6708_BUTTONS,
                'nokia770_2005': N770_BUTTONS, 'nokia770_2006': N770_BUTTONS,
                'motoa925': A925_BUTTONS, 'motoa1000': A1000_BUTTONS, **dict.fromkeys(N800_MODELS, N800_BUTTONS), **dict.fromkeys(N810_MODELS, N810_BUTTONS),
                }.get(model, KEY_ROWS)
        for r, row in enumerate(rows):
            for c, (label, code) in enumerate(row):
                b = QtWidgets.QPushButton(label)
                b.setFocusPolicy(Qt.FocusPolicy.NoFocus)
                b.pressed.connect(lambda code=code: self.key(code, True))
                b.released.connect(lambda code=code: self.key(code, False))
                grid.addWidget(b, r, c)
        lay.addLayout(grid)
        if model in ('nokia7650', 'nokia6680', 'nokia6681', 'nokian70', 'nokian72'):  # 7650 keypad slide, others lens cover
            self.slide = QtWidgets.QPushButton('Close slide')
            self.slide.setFocusPolicy(Qt.FocusPolicy.NoFocus)
            self.slide.clicked.connect(self.toggle_slide)
            lay.addWidget(self.slide)
        self.unfolded = False
        if model in S60V3_COVER or model == 'nokiae70':
            self.fold_open = model != 'nokiae70'        # as the board starts
            self.fold = QtWidgets.QPushButton('Close fold' if self.fold_open else 'Unfold keyboard')
            self.fold.setFocusPolicy(Qt.FocusPolicy.NoFocus)
            self.fold.clicked.connect(self.toggle_fold)
            lay.addWidget(self.fold)
        if model == 'nokia6260':
            row = QtWidgets.QHBoxLayout()
            row.addWidget(QtWidgets.QLabel('Fold/swivel:'))
            self.swivel = QtWidgets.QComboBox()
            self.swivel.setFocusPolicy(Qt.FocusPolicy.NoFocus)
            for pos, label in SWIVEL_6260:
                self.swivel.addItem(label, pos)
            self.swivel.activated.connect(self.set_swivel)
            row.addWidget(self.swivel, 1)
            lay.addLayout(row)
        if model == 'nokian90':
            row = QtWidgets.QHBoxLayout()
            row.addWidget(QtWidgets.QLabel('Position:'))
            self.n90_mode = QtWidgets.QComboBox()
            self.n90_mode.setFocusPolicy(Qt.FocusPolicy.NoFocus)
            for mode in N90_MODES:
                self.n90_mode.addItem(mode[0], mode[1:])
            self.n90_mode.activated.connect(self.set_n90_mode)
            row.addWidget(self.n90_mode, 1)
            lay.addLayout(row)
        self.t0 = time.time()
        self.timer = QtCore.QTimer(self)
        self.timer.timeout.connect(self.tick)
        self.timer.start(100)
        self.held = set()                           # host keys down now (released when the window loses the focus)

    # ---- Ericsson R380: flip, flip keys, pen -------------------------------------------------------------
    def r380_setup(self, lay):
        self.labels[0].installEventFilter(self)       # the pen (flip open)
        self.flip = QtWidgets.QPushButton('Close flip')
        self.flip.setFocusPolicy(Qt.FocusPolicy.NoFocus)
        self.flip.clicked.connect(self.r380_toggle_flip)
        lay.addWidget(self.flip)
        self.r380_pad = QtWidgets.QWidget()
        grid = QtWidgets.QGridLayout(self.r380_pad)
        for r, row in enumerate(R380_FLIP_KEYS):
            for c, k in enumerate(row):
                if not k:
                    continue
                b = QtWidgets.QPushButton(k[0])
                b.setFocusPolicy(Qt.FocusPolicy.NoFocus)
                b.pressed.connect(lambda n=k[0]: self.r380_key(n, True))
                b.released.connect(lambda n=k[0]: self.r380_key(n, False))
                grid.addWidget(b, r, c)
        lay.addWidget(self.r380_pad)
        self.r380_closed = False                    # the board starts open (r380_input.c)
        try:
            self.r380_closed = bool(self.qmp.cmd('qom-get', path='/machine', property='flip-closed').get('return'))
        except OSError:
            pass
        self.r380_layout()

    def r380_layout(self):
        sc = self.views[0][3]
        if self.r380_closed:
            self.labels[0].setFixedSize(120 * sc, (R380_STRIP[1] - R380_STRIP[0]) * sc)
        else:
            self.labels[0].setFixedSize(360 * sc, 120 * sc)
        self.r380_pad.setVisible(self.r380_closed)
        self.flip.setText('Open flip' if self.r380_closed else 'Close flip')
        self.adjustSize()

    def r380_toggle_flip(self):
        """The R380's flip: bit 9 of the input port, read by EKeyb (r380_input.c flip-closed)."""
        try:
            self.qmp.cmd('qom-set', path='/machine', property='flip-closed', value=not self.r380_closed)
            self.r380_closed = not self.r380_closed
            self.r380_layout()
        except OSError as err:
            self.status.setText('flip: %s' % err)

    def r380_key(self, name, down):
        """A key on the closed flip: the pen down / up at the point the key presses (R380_FLIP_KEYS)."""
        x, y = R380_POINT[name]
        try:
            self.qmp.cmd('input-send-event', events=[
                {'type': 'abs', 'data': {'axis': 'x', 'value': (2 * x + 1) * 32768 // 720}},
                {'type': 'abs', 'data': {'axis': 'y', 'value': (2 * y + 1) * 32768 // 240}},
                {'type': 'btn', 'data': {'down': down, 'button': 'left'}}])
        except OSError as err:
            self.status.setText('key: %s' % err)

    def r380_image(self, img):
        """Flip closed: only the strip under the flip's window, turned upright (the phone's top = the screen's right)."""
        if self.r380_closed:
            img = img.copy(R380_STRIP[0], 0, R380_STRIP[1] - R380_STRIP[0], 120).transformed(QtGui.QTransform().rotate(-90))
        return img

    def key(self, code, down):
        codes = code.split('+')                     # 'a+b': b is pressed after a and released before it
        try:
            for c in codes if down else reversed(codes):
                self.qmp.cmd('input-send-event', events=[
                    {'type': 'key', 'data': {'down': down, 'key': {'type': 'qcode', 'data': c}}}])
        except OSError as e:
            self.status.setText('key: %s' % e)

    def keyPressEvent(self, e):
        if e.key() == Qt.Key.Key_F7 and self.model == 'nokia7650' and not e.isAutoRepeat():
            self.toggle_slide()                     # 7650: F7 = the slide (keeps the button's label right)
            return
        if self.model == 'r380':
            if not e.isAutoRepeat():
                if e.key() == Qt.Key.Key_F9:
                    self.r380_toggle_flip()
                elif e.key() in R380_HOST and self.r380_closed:
                    self.r380_key(R380_HOST[e.key()], True)
            return
        code = self.host_keys.get(e.key())
        if code and not e.isAutoRepeat():
            self.held.add(code)
            self.key(code, True)

    def keyReleaseEvent(self, e):
        if self.model == 'r380':
            if e.key() in R380_HOST and self.r380_closed and not e.isAutoRepeat():
                self.r380_key(R380_HOST[e.key()], False)
            return
        code = self.host_keys.get(e.key())
        if code and not e.isAutoRepeat():
            self.held.discard(code)
            self.key(code, False)

    def changeEvent(self, e):
        # Alt+Tab (or any switch away) takes the focus before the key comes up: the window never sees the release
        # and the phone kept Alt pressed. Release every host key still down when the window loses the focus.
        if e.type() == QtCore.QEvent.Type.ActivationChange and not self.isActiveWindow():
            for code in sorted(self.held):
                self.key(code, False)
            self.held.clear()
        super().changeEvent(e)

    def pen(self, e, down=None):
        """The P910i's / 7710's / 6708's / A925's / 770's / N800's touch screen: absolute pointer events on the board's console."""
        l, (w, h) = self.labels[0], self.views[0][2]
        x = min(max(int(e.position().x() * w / l.width()), 0), w - 1)
        y = min(max(int(e.position().y() * h / l.height()), 0), h - 1)
        ev = [{'type': 'abs', 'data': {'axis': 'x', 'value': (2 * x + 1) * 32768 // (2 * w)}},
              {'type': 'abs', 'data': {'axis': 'y', 'value': (2 * y + 1) * 32768 // (2 * h)}}]
        if down is not None:
            ev.append({'type': 'btn', 'data': {'down': down, 'button': 'left'}})
        try:
            self.qmp.cmd('input-send-event', events=ev)
        except OSError as err:
            self.status.setText('pen: %s' % err)

    def eventFilter(self, obj, e):
        t = e.type()
        if self.model == 'r380' and self.r380_closed and t in (QtCore.QEvent.Type.MouseButtonPress,
                                                               QtCore.QEvent.Type.MouseButtonRelease,
                                                               QtCore.QEvent.Type.MouseMove):
            return True                                 # the closed flip covers the touch screen: its keys instead
        if t == QtCore.QEvent.Type.MouseButtonPress:
            self.pen(e, True)
            return True
        if t == QtCore.QEvent.Type.MouseButtonRelease:
            self.pen(e, False)
            return True
        if t == QtCore.QEvent.Type.MouseMove and e.buttons():
            self.pen(e)
            return True
        return super().eventFilter(obj, e)

    def toggle_flip(self):
        """The P910i's / P900's / P800's flip: a GPIO pin read by Exyin and the keypad driver (p910i_input.c flip-closed)."""
        try:
            closed = bool(self.qmp.cmd('qom-get', path='/machine', property='flip-closed').get('return'))
            self.qmp.cmd('qom-set', path='/machine', property='flip-closed', value=not closed)
            self.flip.setText('Open flip' if not closed else 'Close flip')
        except OSError as err:
            self.status.setText('flip: %s' % err)

    def set_swivel(self, index):
        """The 6260's fold and swivel: five sensor lines ekeyb decodes into a position (ngage_keys.c, H-rm25-switches)."""
        try:
            self.qmp.cmd('qom-set', path='/machine', property='swivel', value=self.swivel.itemData(index))
        except OSError as err:
            self.status.setText('swivel: %s' % err)

    def set_n90_mode(self, index):
        """The N90's fold, display twist and camera angle together (nokia9500.c n90_apply_switches)."""
        closed, twisted, angle = N90_MODES[index][1:]
        try:
            for prop, value in (('fold-closed', closed), ('twisted', twisted), ('camera-angle', angle)):
                self.qmp.cmd('qom-set', path='/machine', property=prop, value=value)
        except OSError as err:
            self.status.setText('position: %s' % err)
        for (name, _, (w, h), sc), label in zip(self.views, self.labels):
            turned = (N90_MODES[index][0], name) in N90_TURNED
            label.setFixedSize(*((h * sc, w * sc) if turned else (w * sc, h * sc)))
        QtCore.QTimer.singleShot(0, self.adjustSize)

    def n90_image(self, name, img):
        """Upright as the phone is held: its landscape pictures run down the panel. Pixels and colours as they are."""
        if (self.n90_mode.currentText(), name) in N90_TURNED:
            img = img.transformed(QtGui.QTransform().rotate(-90))
        return img

    def toggle_fold(self):
        """The N92's / N75's / N71's fold (a contact on a GPIO line), the E70's fold-out keyboard (nokiae70_kbd.c)."""
        new = not self.fold_open
        try:
            if self.model == 'nokiae70':
                r = self.qmp.cmd('qom-set', path='/machine', property='unfolded', value=new)
            else:
                r = self.qmp.cmd('qom-set', path='/machine', property='gpio-in', value=S60V3_COVER[self.model][1] + str(int(new)))
        except OSError as err:
            self.status.setText('fold: %s' % err)
            return
        if 'error' in r:
            self.status.setText('fold: %s' % r['error'])
            return
        self.fold_open = new
        if self.model != 'nokiae70':
            self.fold.setText('Close fold' if new else 'Open fold')
            return
        self.fold.setText('Fold keyboard' if new else 'Unfold keyboard')
        self.unfolded = new
        for code in sorted(self.held):                  # the other key map would never release them
            self.key(code, False)
        self.held.clear()
        self.host_keys = E70_QWERTY if new else S60V3_KEYS
        (w, h), sc = self.views[0][2:]
        self.labels[0].setFixedSize(*((h * sc, w * sc) if new else (w * sc, h * sc)))
        QtCore.QTimer.singleShot(0, self.adjustSize)

    def toggle_slide(self):
        """The 7650's keypad slide (ngage_keys.c, H-nhl2-slide); the 6680/N70/N72 lens cover (nokia9500.c)."""
        try:
            closed = bool(self.qmp.cmd('qom-get', path='/machine', property='slide-closed').get('return'))
            self.qmp.cmd('qom-set', path='/machine', property='slide-closed', value=not closed)
            self.slide.setText('Open slide' if not closed else 'Close slide')
        except OSError as err:
            self.status.setText('slide: %s' % err)

    def cover_open(self):
        r = self.qmp.cmd('qom-get', path='/machine', property='cover-open')
        return bool(r.get('return'))

    def toggle_lid(self):
        """The 9500's lid: the keyboard controller sends 0xE0 / 0xE1 (nokia9500_kbd.c)."""
        try:
            self.qmp.cmd('qom-set', path='/machine', property='cover-open', value=not self.cover_open())
            self.lid.setText('Close lid' if self.cover_open() else 'Open lid')
        except OSError as e:
            self.status.setText('lid: %s' % e)

    def tick(self):
        for (name, args, (w, h), sc), label in zip(self.views, self.labels):
            try:
                r = self.qmp.cmd('screendump', filename=self.shot, **args)
            except OSError as e:
                self.status.setText('QEMU gone: %s' % e)
                self.timer.stop()
                return
            if 'error' in r:
                continue
            img = QtGui.QImage(self.shot)
            if not img.isNull() and self.model == 'r380':
                img = self.r380_image(img)
                w, h = img.width(), img.height()
            if not img.isNull() and self.model == 'nokian90':
                img = self.n90_image(name, img)
                w, h = img.width(), img.height()
            if not img.isNull() and self.unfolded:      # the E70 held sideways: its landscape picture runs up the panel
                img = img.transformed(QtGui.QTransform().rotate(-90))
                w, h = img.width(), img.height()
            if not img.isNull():
                label.setPixmap(QtGui.QPixmap.fromImage(img).scaled(
                    w * sc, h * sc, Qt.AspectRatioMode.IgnoreAspectRatio,
                    Qt.TransformationMode.FastTransformation))
        st = ns.call(self.session, {'op': 'status'}, 2)
        hit = st.get('hit') or {}
        self.status.setText('%s, %.0f s%s' % (st['state'], time.time() - self.t0,
                            ('  (%s: see %s)' % (hit.get('label'), hit.get('dump', ''))) if hit else ''))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--scale', type=int, default=2)
    ap.add_argument('--model', default='ngageqd', choices=sorted(TITLES),
                    help='which phone model (ngageqd = N-Gage QD, ngage = N-Gage (NEM-4), nokia6600 = Nokia 6600, nokia7650 = Nokia 7650, '
                         'nokia9500 = Nokia 9500 Communicator, p910i = Sony Ericsson P910i, nokia7710 = Nokia 7710, p800 = Sony Ericsson P800, p900 = Sony Ericsson P900, '
                         'nokia3230 = Nokia 3230, nokia7610 = Nokia 7610, nokia6670 = Nokia 6670, nokia6260 = Nokia 6260, '
                         'nokia9000 = Nokia 9000 Communicator, nokia9110 = Nokia 9110 Communicator, r380 = Ericsson R380, '
                         'nokia770_2005, nokia770_2006 = Nokia 770 Internet Tablet, OS 2005 / OS 2006, '
                         'nokian800_2006 / _2007 / _2008 = Nokia N800 Internet Tablet with that year\'s software, '
                         'nokian810_2007 / _2008 = Nokia N810 with its first / last software)')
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
