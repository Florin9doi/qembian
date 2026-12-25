"""ngage_models: what the EKA1 phone windows (ngage_phone.py, ngage_wall.py) know about each model, as data (no Qt).

MODELS[model] = Model(title, displays, keys, buttons, touch, toggle, choice, flip_pad):
- displays: Display(name, size, device, shrink); size = the drawn size in phone pixels (the screendump is scaled to it),
  device = the QMP screendump device ('' = console 0), shrink = 2 for big panels (drawn at half the window's scale).
- keys: host key -> QEMU qcode. Host keys are Qt.Key names without 'Key_' ('F1', 'Up', 'NumberSign', 'A'); the board
  maps each qcode to the phone's keypad (ngage.c NGAGE_KEYS, nokia6630_keys.h, ...). 'a+b' presses a, then b.
- buttons: rows of (label, qcode) under the screen.
- touch: the mouse on the first display is the pen.
- toggle: a two-state switch (slide, flip, lid, fold), a QOM property of /machine.
- choice: a list of positions, each setting several /machine properties (6260 swivel, N90 fold/twist/camera).
- flip_pad: the R380's flip, whose keys press the touch screen.
"""
from dataclasses import dataclass, field


@dataclass(frozen=True)
class Display:
    name: str                       # 'screen', 'cover', 'inner'
    size: tuple                     # (w, h) drawn, in phone pixels
    device: str = ''                # QMP screendump device; '' = the board's console 0
    shrink: int = 1                 # 2: drawn at half the window's scale (640-wide and 352x416 panels)

    @property
    def dump_args(self):
        return {'device': self.device} if self.device else {}


@dataclass(frozen=True)
class Toggle:
    """A two-state switch: QOM property `prop` of /machine. labels = (button text while False, while True)."""
    prop: str
    labels: tuple
    start: object = None            # None: read the property (qom-get) at each toggle, False assumed for the first label;
                                    # True / False: kept here (write-only properties such as gpio-in), starting so
    gpio: str = ''                  # 'module:line': prop is gpio-in and the value 'module:line' + '0' / '1' (1 = open)
    hotkey: str = ''                # host key that toggles it too
    keys: object = None             # host key map while True (the E70's unfolded QWERTY)
    turn: tuple = ()                # displays drawn turned upright while True (held sideways)


@dataclass(frozen=True)
class Choice:
    """A list of positions; items = (text, {property: value}, displays drawn turned upright). The first is the power-on one."""
    label: str
    items: tuple


@dataclass(frozen=True)
class FlipPad:
    """A flip whose keys press the touch screen under them (Ericsson R380, r380_input.c)."""
    prop: str
    pad: tuple                      # rows of (label, (x, y)) or None: the point each key presses
    strip: tuple                    # (x0, x1): the screen columns seen through the flip's window, shown turned upright
    host: dict                      # host key -> pad label
    hotkey: str


@dataclass(frozen=True)
class Model:
    title: str
    displays: tuple
    keys: dict
    buttons: tuple = ()
    touch: bool = False
    toggle: object = None
    choice: object = None
    flip_pad: object = None


def _f(lo, hi):
    return {'F%d' % i: 'f%d' % i for i in range(lo, hi + 1)}


def _rows(base, *extra):
    return tuple(tuple(r) for r in list(base) + list(extra))


def _screen(w, h, shrink=1):
    return (Display('screen', (w, h), shrink=shrink),)


DIGITS = {str(i): str(i) for i in range(10)}
ARROWS = {'Up': 'up', 'Down': 'down', 'Left': 'left', 'Right': 'right'}
ENTER = {'Return': 'ret', 'Enter': 'ret'}

# ---- key maps -----------------------------------------------------------------------------------------------------
# The N-Gage QD's keys (ngage.c NGAGE_KEYS): arrows, Enter = select, F1/F2 softkeys, F3/F4 call/end, F5 menu,
# Backspace = clear, Shift = edit, F12 power, * and # (= f10)
HOST_KEYS = {**ARROWS, **ENTER, 'Backspace': 'backspace', **_f(1, 5), 'F12': 'f12', 'Asterisk': 'kp_multiply',
             'NumberSign': 'f10', 'Shift': 'shift', **DIGITS}

# Every host key to the board as a qcode (nokia9500_kbd.c RA2_KEYS, p910i_input.c, ...)
QWERTY = {**{c: c.lower() for c in 'ABCDEFGHIJKLMNOPQRSTUVWXYZ'}, **DIGITS, **_f(1, 12),
          'Escape': 'esc', 'Tab': 'tab', 'CapsLock': 'caps_lock', 'Shift': 'shift', 'Control': 'ctrl', 'Alt': 'alt',
          'Menu': 'menu', **ARROWS, 'Space': 'spc', **ENTER, 'Backspace': 'backspace', 'Apostrophe': 'apostrophe',
          'Semicolon': 'semicolon', 'Period': 'dot', 'Comma': 'comma', 'Equal': 'equal', 'Slash': 'slash',
          'Backslash': 'backslash', 'NumberSign': 'backslash', 'Insert': 'insert', 'Asterisk': 'kp_multiply'}

N7650_KEYS = {**HOST_KEYS, **_f(6, 6)}
NGAGE_KEYS = {**HOST_KEYS, **_f(6, 7)}
N6260_KEYS = {**HOST_KEYS, **_f(6, 8)}
# Nokia 6708 (nokia6708.c N6708_KEYS): side up / down on PgUp / PgDn; F3 Call, F5 Function, F6 End, F7 Right soft,
# F8 Left soft, F9 Camera, F12 power; # = F10
N6708_KEYS = {**HOST_KEYS, **_f(6, 10), 'PageUp': 'pgup', 'PageDown': 'pgdn'}
# Motorola A920 / A925 / A1000 (moto_paragon.c PAR_A925_KEYS, PAR_A1000_KEYS)
PARAGON_KEYS = {**HOST_KEYS, **_f(6, 9), 'PageUp': 'pgup', 'PageDown': 'pgdn'}
# Nokia 7710 (nokia7710_input.c RM12_KEYS)
RM12_KEYS = {**ARROWS, **ENTER, 'Escape': 'esc', 'Backspace': 'backspace', 'Home': 'home', **_f(1, 7)}
# Nokia 770 (nokia770.c): F9 slides the protective shell; N800 the same without it; N810 + QWERTY on a slide
# (Alt = Fn, Insert = Chr, F9 = slide, F10 = key lock)
N770_KEYS = {**ARROWS, **ENTER, 'Escape': 'esc', **_f(4, 9), 'F12': 'f12'}
N800_KEYS = {k: v for k, v in N770_KEYS.items() if v != 'f9'}
N810_KEYS = {**QWERTY, **N770_KEYS, 'F10': 'f10', 'Insert': 'insert', 'Alt': 'alt', 'Minus': 'minus', 'Plus': 'equal'}
# BB5 phones (6630, N70, N72, N90, S60 3rd): # = f8, Esc, F6 = Edit
BB5_KEYS = {**HOST_KEYS, 'NumberSign': 'f8', 'Escape': 'esc', 'F6': 'f6'}
RM1_KEYS = {**BB5_KEYS, **_f(9, 9)}                     # Nokia 6630 (nokia6630_keys.h)
RM84_KEYS = {**RM1_KEYS, **_f(10, 11)}                  # Nokia N70 (RM84_KEYS); E60 (RM49_KEYS) the same
RM86_KEYS = {**RM84_KEYS, 'F12': 'f12'}                 # Nokia 5500 (nokia5500.c th_keys), E50
RM38_KEYS = {**RM86_KEYS, 'F13': 'f13'}                 # Nokia 3250
S60V3_KEYS = {**BB5_KEYS, **_f(9, 17)}
# Nokia N90 (RM42_KEYS): the capture key has two contacts, half pressed (f14) focuses, fully pressed both; f11 / f13 =
# the softkeys on the display half (PgDn / PgUp too); I J K L M = the side joystick
N90_CAPTURE = 'f14+f10'
RM42_KEYS = {**BB5_KEYS, 'F9': 'f9', 'F10': N90_CAPTURE, 'F11': 'f11', 'F13': 'f13', 'F14': 'f14',
             'PageUp': 'f13', 'PageDown': 'f11', **{c: c.lower() for c in 'IJKLM'}}
# Nokia E61i / E61 / E62 (RM227_KEYS): the QWERTY as typed, Tab = the keyboard's Enter
RM227_KEYS = {**QWERTY, 'NumberSign': 'f8', 'Control': 'ctrl_r'}
# Nokia E70 unfolded (nokiae70_kbd.c): Alt = Chr
E70_QWERTY = {**QWERTY, 'NumberSign': 'f8', 'Minus': 'minus', 'Control': 'ctrl_r', 'Alt': 'ctrl'}
RAE3_KEYS = {**QWERTY, 'Delete': 'delete'}              # Nokia 9210 (nokia9210_keys.h RAE3_KEYS)
N9000_KEYS = {**QWERTY, 'PageUp': 'pgup', 'PageDown': 'pgdn', 'Insert': 'insert'}   # nokia9000.c n9k_matrix_xt

# ---- button rows --------------------------------------------------------------------------------------------------
KEY_ROWS = _rows([
    [('Left soft', 'f1'), ('Menu', 'f5'), ('Right soft', 'f2')],
    [('Call', 'f3'), ('▲', 'up'), ('End', 'f4')],
    [('◀', 'left'), ('Select', 'ret'), ('▶', 'right')],
    [('C', 'backspace'), ('▼', 'down'), ('Power', 'f12')],
    [('1', '1'), ('2 (abc)', '2'), ('3 (def)', '3')],
    [('4 (ghi)', '4'), ('5 (jkl)', '5'), ('6 (mno)', '6')],
    [('7 (pqrs)', '7'), ('8 (tuv)', '8'), ('9 (wxyz)', '9')],
    [('*', 'kp_multiply'), ('0', '0'), ('#', 'f10')],
])
BB5_BUTTONS = _rows(KEY_ROWS[:3], [('C', 'backspace'), ('▼', 'down'), ('Edit', 'f6')], *KEY_ROWS[4:7],
                    [('*', 'kp_multiply'), ('0', '0'), ('#', 'f8')])

RA2_BUTTONS = _rows([[('Cover: left soft', 'f1'), ('Select', 'ret'), ('Right soft', 'f2'), ('Call', 'f3'),
                      ('End', 'f4'), ('*', 'kp_multiply'), ('#', 'backslash')],
                     [('Cmd 1 (OK)', 'f9'), ('Cmd 2', 'f10'), ('Cmd 3', 'f11'), ('Cmd 4', 'f12'),
                      ('Esc', 'esc'), ('Enter', 'ret'), ('Chr', 'alt'), ('Menu', 'menu')],
                     [('Desk', 'f1'), ('Telephone', 'f2'), ('Messaging', 'f3'), ('Internet', 'f4'),
                      ('Contacts', 'f5'), ('Documents', 'f6'), ('Calendar', 'f7'), ('My own', 'f8')]])
P800_BUTTONS = _rows([[('Confirm', 'f6'), ('Jog ▲', 'up'), ('Camera', 'f8')],
                      [('Jog Back', 'f5'), ('Jog ▼', 'down'), ('Jog Fwd', 'f7')]])
# Sony Ericsson P910i / P900 (p910i_input.c): F1-F4 the keys above the digits, F5-F7 the corner pads, Enter = Confirm
# [I], arrows up/down = jog dial, F8 = camera
P910_BUTTONS = _rows([[('OK', 'f1'), ('Back', 'f2'), ('C', 'f3'), ('Options', 'f4')],
                      [('Jog ▲', 'up'), ('1', '1'), ('2', '2'), ('3', '3')],
                      [('Confirm', 'f6'), ('4', '4'), ('5', '5'), ('6', '6')],
                      [('Jog ▼', 'down'), ('7', '7'), ('8', '8'), ('9', '9')],
                      [('Jog Back', 'f5'), ('*', 'kp_multiply'), ('0', '0'), ('#', 'backslash')],
                      [('Jog Fwd', 'f7'), ('Camera', 'f8')]])
RM12_BUTTONS = _rows([[('Menu', 'f1'), ('Desk', 'f2'), ('Call', 'f3'), ('End', 'f4'), ('Back', 'esc')],
                      [('◀', 'left'), ('▲', 'up'), ('Select', 'ret'), ('▼', 'down'), ('▶', 'right')],
                      [('Voice', 'f5'), ('Zoom', 'f6'), ('Switch', 'f7')]])
N7650_BUTTONS = _rows(KEY_ROWS, [('Voice', 'f6')])
NGAGE_BUTTONS = _rows(KEY_ROWS, [('Music', 'f7'), ('Radio', 'f6')])
N6260_BUTTONS = _rows(KEY_ROWS, [('Voice/Cam', 'f6'), ('Vol Up', 'f7'), ('Vol Down', 'f8')])
SX1_BUTTONS = _rows(KEY_ROWS, [('Voice (F6)', 'f6'), ('Camera (F7)', 'f7')])
N6708_BUTTONS = _rows([
    [('Call', 'f3'), ('Left soft', 'f8'), ('Right soft', 'f7'), ('End', 'f6')],
    [('Function', 'f5'), ('1', '1'), ('2 ▲', '2'), ('3', '3')],
    [('Side ▲', 'pgup'), ('4 ◀', '4'), ('5 OK', '5'), ('6 ▶', '6')],
    [('Side ▼', 'pgdn'), ('7', '7'), ('8 ▼', '8'), ('9', '9')],
    [('Camera', 'f9'), ('*', 'kp_multiply'), ('0', '0'), ('#', 'f10')],
    [('Power', 'f12')],
])
# Motorola: no digit keys, the screen is the keypad. The A925's End is its power key; the A1000 locks with the slide
# switch (F9, on while held).
A925_BUTTONS = _rows([
    [('Game A', 'f1'), ('Speakerphone', 'f5'), ('Game B', 'f2')],
    [('Vol +', 'pgup'), ('Vol −', 'pgdn'), ('Voice', 'f6')],
    [('Shortcut', 'f8'), ('▲', 'up'), ('Triangle (3)', 'f7')],
    [('◀', 'left'), ('Select', 'ret'), ('▶', 'right')],
    [('End / Power', 'f4'), ('▼', 'down'), ('Send', 'f3')],
])
A1000_BUTTONS = _rows([
    [('Game A', 'f1'), ('Speakerphone', 'f5'), ('Game B', 'f2')],
    [('Vol +', 'pgup'), ('Vol −', 'pgdn'), ('Camera', 'f6')],
    [('Send', 'f3'), ('▲', 'up'), ('End', 'f4')],
    [('◀', 'left'), ('Select', 'ret'), ('▶', 'right')],
    [('Triangle (3)', 'f7'), ('▼', 'down'), ('Power', 'f12')],
    [('Slide lock', 'f9')],
])
N770_BUTTONS = _rows([[('Power', 'f12'), ('▲', 'up'), ('Full screen', 'f6'), ('−', 'f8'), ('+', 'f7')],
                      [('◀', 'left'), ('Select', 'ret'), ('▶', 'right'), ('Esc', 'esc'), ('Menu', 'f4'), ('Home', 'f5')],
                      [('Cover on/off', 'f9'), ('▼', 'down')]])
N800_BUTTONS = N770_BUTTONS
N810_BUTTONS = _rows(N770_BUTTONS[:2], [('Slide', 'f9'), ('▼', 'down'), ('Lock', 'f10')])
RM1_BUTTONS = _rows(BB5_BUTTONS, [('Voice', 'f9')])
RM84_BUTTONS = _rows(BB5_BUTTONS, [('Camera', 'f10'), ('Key BA', 'f11'), ('Key AA', 'f9')])
RM49_BUTTONS = _rows(BB5_BUTTONS, [('Key AA', 'f9'), ('Key A2', 'f10'), ('Key A3', 'f11')])   # E60 [I which]
RM42_BUTTONS = _rows(BB5_BUTTONS,
                     [('Display soft (Options)', 'f11'), ('Side ▲', 'i'), ('Display soft (right)', 'f13')],
                     [('Side ◀', 'j'), ('Side press', 'k'), ('Side ▶', 'l')],
                     [('Capture: half', 'f14'), ('Side ▼', 'm'), ('Capture: full', N90_CAPTURE)],
                     [('Voice', 'f9')])
RM86_BUTTONS = _rows(BB5_BUTTONS, [('Key A3', 'f9'), ('Key B6', 'f10'), ('Key B5', 'f11'), ('Key A2', 'f12')])   # [I which]
RM170_BUTTONS = _rows(BB5_BUTTONS, [('Key A3', 'f9'), ('Key AA', 'f10'), ('Key A2', 'f12')])     # E50 [I which]
RM38_BUTTONS = _rows(BB5_BUTTONS, [('Key B6', 'f9'), ('Key FE', 'f10'), ('Key B7', 'f11')],
                     [('Key B8', 'f12'), ('Key B9', 'f13')])                                      # 3250 [I which]
RM227_BUTTONS = _rows([[('Left soft', 'f1'), ('▲', 'up'), ('Right soft', 'f2')],
                       [('◀', 'left'), ('Select', 'ret'), ('▶', 'right')],
                       [('Call', 'f3'), ('▼', 'down'), ('End', 'f4')],
                       [('Menu', 'f5'), ('Enter', 'tab'), ('C', 'backspace')],
                       [('Shift', 'shift'), ('Fn (18)', 'alt'), ('Fn (19)', 'alt_r')],
                       [('Key A3', 'f6'), ('Key A2', 'f10'), ('Key AA', 'f9')],
                       [('Key E4', 'f11'), ('Key E0', 'f12'), ('Key BA', 'f13')]])
RM89_BUTTONS = _rows(RM227_BUTTONS[:-1], [('Key E4', 'f11')])          # Nokia E61 and E62
# Nokia 9210: F1-F4 the command buttons (F1 = OK), F9 Menu, F10 Help, the application keys [I order]
RAE3_BUTTONS = _rows([[('Cmd 1 (OK)', 'f1'), ('Cmd 2', 'f2'), ('Cmd 3', 'f3'), ('Cmd 4', 'f4'), ('Menu', 'f9'),
                       ('Esc', 'esc'), ('Enter', 'ret'), ('Help', 'f10')],
                      [('Desk', 'f5'), ('Telephone', 'f6'), ('Messaging', 'f7'), ('Internet', 'f8'), ('Contacts', 'f11'),
                       ('Calendar', 'f12'), ('Office', 'insert'), ('Extras', 'delete')]])
# Nokia 9000 / 9110: F1-F4 the command buttons [V]; the application keys [I: not identified one by one]; kp_equals = the
# key right of System [I: Extras]
N9000_BUTTONS = _rows([[('Cmd 1 (OK)', 'f1'), ('Cmd 2', 'f2'), ('Cmd 3', 'f3'), ('Cmd 4', 'f4'),
                        ('Esc', 'esc'), ('Enter', 'ret'), ('Tab', 'tab'), ('PgUp', 'pgup'), ('PgDn', 'pgdn')],
                       [('Tel (F5)', 'f5'), ('Fax (F6)', 'f6'), ('SMS (F7)', 'f7'), ('Internet (F8)', 'f8'),
                        ('Contacts (F9)', 'f9'), ('Notes (F10)', 'f10'), ('Calendar (F11)', 'f11'),
                        ('System (F12)', 'f12'), ('Extras', 'kp_equals'), ('Help', 'insert')]])

# ---- switches -----------------------------------------------------------------------------------------------------
SLIDE = Toggle('slide-closed', ('Close slide', 'Open slide'))           # 7650 keypad slide; 6680/N70/N72 lens cover
FLIP = Toggle('flip-closed', ('Close flip', 'Open flip'))               # P800/P900/P910i (p910i_input.c)
LID = Toggle('cover-open', ('Open lid', 'Close lid'))                   # 9300/9500 (nokia9500_kbd.c 0xE0 / 0xE1)

# Nokia 6260: ekeyb's fold/swivel positions (scan codes 0xB6-0xBB) and what the phone does in each [V run]; the
# physical position behind 2-5 is [I]
SWIVEL_6260 = Choice('Fold/swivel:', (
    ('Work mode (1)', {'swivel': 1}, ()),
    ('Closed mode (0)', {'swivel': 0}, ()),
    ('Position 2: no visible effect', {'swivel': 2}, ()),
    ('Imaging mode: Self-portrait (3)', {'swivel': 3}, ()),
    ('Imaging mode: Normal (4)', {'swivel': 4}, ()),
    ('Browse mode (5)', {'swivel': 5}, ()),
))
# Nokia N90: the positions its hinges allow (docs/devices/nokia-n90-rm42/displays.md); the display the phone draws
# sideways in a position (held on its side then) is turned back
N90_MODES = Choice('Position:', (
    ('Fold open', {'fold-closed': False, 'twisted': False, 'camera-angle': 180}, ()),
    ('Camera mode', {'fold-closed': True, 'twisted': False, 'camera-angle': 90}, ('cover',)),
    ('Fold closed', {'fold-closed': True, 'twisted': False, 'camera-angle': 180}, ()),
    ('Imaging mode', {'fold-closed': False, 'twisted': True, 'camera-angle': 180}, ('screen',)),
))

# Ericsson R380 (r380_input.c): the point (screen pixels) each key on the closed flip presses [V run: 1-9, *, 0, #, C,
# No; Yes, Book and the four arrows 2026-12-06: the arrows are a cross, up (180,60) above down (150,60); (210,60)
# between Yes and No does nothing in a list]. The keypad is rotated: the phone's top is the screen's right edge.
R380_FLIP_KEYS = (
    (('Yes', (210, 30)), None, ('No', (210, 90))),
    (('\u25c0', (180, 30)), ('\u25b2', (180, 60)), ('\u25b6', (180, 90))),
    (('Book', (150, 30)), ('\u25bc', (150, 60)), ('C', (150, 90))),
    (('1', (120, 30)), ('2', (120, 60)), ('3', (120, 90))),
    (('4', (90, 30)), ('5', (90, 60)), ('6', (90, 90))),
    (('7', (60, 30)), ('8', (60, 60)), ('9', (60, 90))),
    (('*', (30, 30)), ('0', (30, 60)), ('#', (30, 90))),
)
R380_FLIP = FlipPad(
    'flip-closed', R380_FLIP_KEYS,
    strip=(240, 360),       # tele's closed view draws from column 245 (signal bar, battery) [V run]; 120 x 120 [inferred]
    host={**DIGITS, 'Asterisk': '*', 'NumberSign': '#', 'Backspace': 'C', 'Return': 'Yes', 'Enter': 'Yes',
          'Escape': 'No', 'Up': '\u25b2', 'Down': '\u25bc', 'Left': '\u25c0', 'Right': '\u25b6'},
    hotkey='F9')

# ---- the S60 3rd Edition phones of the E61i's board (nokia6630_keys.h) --------------------------------------------
# the BB5 keypad; the rest of each matrix by scan code, F9 upwards [I which key is which]. model: (screen, scan codes)
S60V3 = {
    'nokian91': ((176, 208), 'A2 A3 AA B6 B7 B8 B9'),
    'nokian71': ((240, 320), 'AA BA'),
    'nokian73': ((240, 320), 'A2 A3 BA E2 E3 E6'),
    'nokian75': ((240, 320), 'A2 A3 B6 B8 B9 BA E3 E6'),
    'nokian77': ((240, 320), 'A2 A3 BA E3 E6'),
    'nokian92': ((240, 320), 'A2 A3 AB B6 B7 B8 B9 BA E0'),
    'nokiae65': ((240, 320), 'A2 A3 AA E0 E1 E2 E3'),
    'nokiae70': ((352, 416), 'AA'),
    'nokian80': ((352, 416), 'AB BA'),
}
# the small display outside the fold / flip, and the contact that tells the phone it is closed: 'module:line', 1 = open
S60V3_COVER = {'nokian75': ((128, 160), '31:'), 'nokian92': ((128, 36), '31:'), 'nokian71': ((98, 70), '10:')}
# Nokia E70 (nokiae70_kbd.c): the fold-out keyboard; unfolded the phone is held sideways, the QWERTY typed as is
E70_UNFOLD = Toggle('unfolded', ('Unfold keyboard', 'Fold keyboard'), start=False, keys=E70_QWERTY, turn=('screen',))


def _s60v3(model):
    (w, h), codes = S60V3[model]
    side = [('Key ' + c, 'f%d' % (9 + i)) for i, c in enumerate(codes.split())]
    displays = _screen(w, h, 2 if w > 320 else 1)
    toggle = E70_UNFOLD if model == 'nokiae70' else None
    if model in S60V3_COVER:
        size, gpio = S60V3_COVER[model]
        displays = (Display('cover', size, 'cover'),) + displays
        toggle = Toggle('gpio-in', ('Open fold', 'Close fold'), start=True, gpio=gpio)
    return dict(displays=displays, keys=S60V3_KEYS,
                buttons=_rows(BB5_BUTTONS, *[side[i:i + 3] for i in range(0, len(side), 3)]), toggle=toggle)


# ---- the table ----------------------------------------------------------------------------------------------------
_S = _screen
_COMMUNICATOR = dict(displays=(Display('cover', (130, 130), 'cover'), Display('inner', (640, 200), shrink=2)),
                     keys=QWERTY, buttons=RA2_BUTTONS, toggle=LID)
_DEFAULT = dict(displays=_S(176, 208), keys=HOST_KEYS, buttons=KEY_ROWS)

_TABLE = {
    # --- Series 60 1st / 2nd Edition, N-Gage (176x208, the N-Gage QD's keys unless said) ---
    'ngageqd': ('N-Gage QD', _DEFAULT),
    'ngage': ('N-Gage', dict(_DEFAULT, keys=NGAGE_KEYS, buttons=NGAGE_BUTTONS)),
    'nokia7650': ('Nokia 7650', dict(_DEFAULT, keys=N7650_KEYS, buttons=N7650_BUTTONS,
                                     toggle=Toggle(SLIDE.prop, SLIDE.labels, hotkey='F7'))),
    'nokia3650': ('Nokia 3650', _DEFAULT),
    'nokia3660': ('Nokia 3660', _DEFAULT),
    'nokia6600': ('Nokia 6600', _DEFAULT),
    'nokia3230': ('Nokia 3230', dict(_DEFAULT, keys=N7650_KEYS, buttons=N7650_BUTTONS)),
    'nokia6260': ('Nokia 6260', dict(_DEFAULT, keys=N6260_KEYS, buttons=N6260_BUTTONS, choice=SWIVEL_6260)),
    'nokia6670': ('Nokia 6670', _DEFAULT),
    'nokia7610': ('Nokia 7610', _DEFAULT),
    'sx1': ('Siemens SX1', dict(displays=_S(176, 220), keys=NGAGE_KEYS, buttons=SX1_BUTTONS)),
    'nokia6630': ('Nokia 6630', dict(_DEFAULT, keys=RM1_KEYS, buttons=RM1_BUTTONS)),
    'nokia6680': ('Nokia 6680', dict(_DEFAULT, keys=RM1_KEYS, buttons=RM1_BUTTONS, toggle=SLIDE)),
    'nokia6681': ('Nokia 6681', dict(_DEFAULT, keys=RM1_KEYS, buttons=RM1_BUTTONS, toggle=SLIDE)),
    'nokian70': ('Nokia N70', dict(_DEFAULT, keys=RM84_KEYS, buttons=RM84_BUTTONS, toggle=SLIDE)),
    'nokian72': ('Nokia N72', dict(_DEFAULT, keys=RM84_KEYS, buttons=RM84_BUTTONS, toggle=SLIDE)),  # the N70's ekeyp [V]
    'nokian90': ('Nokia N90', dict(displays=(Display('cover', (130, 130), 'cover'), Display('screen', (352, 416), shrink=2)),
                                   keys=RM42_KEYS, buttons=RM42_BUTTONS, choice=N90_MODES)),
    # --- S60 3rd Edition ---
    'nokia5500': ('Nokia 5500 Sport', dict(displays=_S(208, 208), keys=RM86_KEYS, buttons=RM86_BUTTONS)),
    'nokiae50': ('Nokia E50', dict(displays=_S(240, 320), keys=RM86_KEYS, buttons=RM170_BUTTONS)),
    'nokia3250': ('Nokia 3250', dict(_DEFAULT, keys=RM38_KEYS, buttons=RM38_BUTTONS)),
    'nokiae60': ('Nokia E60', dict(displays=_S(352, 416, 2), keys=RM84_KEYS, buttons=RM49_BUTTONS)),
    'nokiae61i': ('Nokia E61i', dict(displays=_S(320, 240), keys=RM227_KEYS, buttons=RM227_BUTTONS)),
    'nokiae61': ('Nokia E61', dict(displays=_S(320, 240), keys=RM227_KEYS, buttons=RM89_BUTTONS)),
    'nokiae62': ('Nokia E62', dict(displays=_S(320, 240), keys=RM227_KEYS, buttons=RM89_BUTTONS)),
    'nokiae65': ('Nokia E65', _s60v3('nokiae65')),
    'nokiae70': ('Nokia E70', _s60v3('nokiae70')),
    'nokian71': ('Nokia N71', _s60v3('nokian71')),
    'nokian73': ('Nokia N73', _s60v3('nokian73')),
    'nokian75': ('Nokia N75', _s60v3('nokian75')),
    'nokian77': ('Nokia N77', _s60v3('nokian77')),
    'nokian80': ('Nokia N80', _s60v3('nokian80')),
    'nokian91': ('Nokia N91', _s60v3('nokian91')),
    'nokian92': ('Nokia N92', _s60v3('nokian92')),
    # --- Communicators ---
    'nokia9000':  ('Nokia 9000 Communicator',  dict(displays=_S(640, 200, 2), keys=N9000_KEYS, buttons=N9000_BUTTONS)),
    'nokia9000i': ('Nokia 9000i Communicator', dict(displays=_S(640, 200, 2), keys=N9000_KEYS, buttons=N9000_BUTTONS)),
    'nokia9110':  ('Nokia 9110 Communicator',  dict(displays=_S(640, 200, 2), keys=N9000_KEYS, buttons=N9000_BUTTONS)),
    'nokia9110i': ('Nokia 9110i Communicator', dict(displays=_S(640, 200, 2), keys=N9000_KEYS, buttons=N9000_BUTTONS)),
    'nokia9210':  ('Nokia 9210 Communicator',  dict(displays=_S(640, 200, 2), keys=RAE3_KEYS, buttons=RAE3_BUTTONS)),
    'nokia9210i': ('Nokia 9210i Communicator', dict(displays=_S(640, 200, 2), keys=RAE3_KEYS, buttons=RAE3_BUTTONS)),
    'nokia9300': ('Nokia 9300', _COMMUNICATOR),
    'nokia9300i': ('Nokia 9300i', _COMMUNICATOR),
    'nokia9500': ('Nokia 9500 Communicator', _COMMUNICATOR),
    # --- touch screens ---
    'nokia7710': ('Nokia 7710', dict(displays=_S(640, 320, 2), keys=RM12_KEYS, buttons=RM12_BUTTONS, touch=True)),
    'r380': ('Ericsson R380', dict(displays=_S(360, 120), keys={}, touch=True, flip_pad=R380_FLIP)),
    'p800': ('Sony Ericsson P800', dict(displays=_S(208, 320), keys=QWERTY, buttons=P800_BUTTONS, touch=True, toggle=FLIP)),
    'p900': ('Sony Ericsson P900', dict(displays=_S(208, 320), keys=QWERTY, buttons=P910_BUTTONS, touch=True, toggle=FLIP)),
    'p910i': ('Sony Ericsson P910i', dict(displays=_S(208, 320), keys=QWERTY, buttons=P910_BUTTONS, touch=True, toggle=FLIP)),
    'nokia6708': ('Nokia 6708', dict(displays=_S(208, 320), keys=N6708_KEYS, buttons=N6708_BUTTONS, touch=True)),
    'motoa925': ('Motorola A920 / A925', dict(displays=_S(208, 320), keys=PARAGON_KEYS, buttons=A925_BUTTONS, touch=True)),
    'motoa1000': ('Motorola A1000', dict(displays=_S(208, 320), keys=PARAGON_KEYS, buttons=A1000_BUTTONS, touch=True)),
    # --- Maemo tablets (800x480 drawn at half size) ---
    'nokia770_2005': ('Nokia 770 (OS 2005)', dict(displays=_S(800, 480, 2), keys=N770_KEYS, buttons=N770_BUTTONS, touch=True)),
    'nokia770_2006': ('Nokia 770 (OS 2006)', dict(displays=_S(800, 480, 2), keys=N770_KEYS, buttons=N770_BUTTONS, touch=True)),
    'nokian800_2006': ('Nokia N800 (OS 2007)', dict(displays=_S(800, 480, 2), keys=N800_KEYS, buttons=N800_BUTTONS, touch=True)),
    'nokian800_2007': ('Nokia N800 (OS 2007)', dict(displays=_S(800, 480, 2), keys=N800_KEYS, buttons=N800_BUTTONS, touch=True)),
    'nokian800_2008': ('Nokia N800 (OS 2008)', dict(displays=_S(800, 480, 2), keys=N800_KEYS, buttons=N800_BUTTONS, touch=True)),
    'nokian810_2007': ('Nokia N810 (OS 2008)', dict(displays=_S(800, 480, 2), keys=N810_KEYS, buttons=N810_BUTTONS, touch=True)),
    'nokian810_2008': ('Nokia N810 (OS 2008)', dict(displays=_S(800, 480, 2), keys=N810_KEYS, buttons=N810_BUTTONS, touch=True)),
}

MODELS = {m: Model(title, **spec) for m, (title, spec) in _TABLE.items()}
TITLES = {m: v.title for m, v in MODELS.items()}


def display_scale(d, scale, exact=False):
    """The scale a display is drawn at in a window of `scale`: big panels (shrink 2) at about half. exact: the
    fraction (the wall: drawn the size of the others), else a whole number, at least 1."""
    if exact:
        return scale / d.shrink
    return max(1, -(-scale // d.shrink))
