// Drawn devices (js/device.js renders them; docs/web.md "Adding a phone"). A model names one with device: ID.
// Coordinates are in a design space (pixels at scale 1); the whole device is scaled to fit the window.
// A key: { x, y (centre), shape, label, sub (a small second legend), alt (the Chr legend, green), code, icon }
//   shape: 'oval' (a QWERTY key), 'round' (small side keys), 'pill', 'app' (application keys), 'space',
//          'enter', 'arrow', 'cmd' (the buttons beside the screen), 'lid' (round lid keys)
// flip: a flip over the screen (R380): { code (the key that opens / closes it), window: [x, ...] (the screen
//   columns from x on stay visible), keys: [{ label, at: [x, y] }] (the screen pixel each key presses), closed }
//   code: a KeyboardEvent.code; js/keys.js gives its Linux key code and the board's own table maps that to its
//   matrix (nokia9110.c e9_matrix), as for QMP keys. Modifiers (mod: true) latch when tapped on screen.

// Nokia 9110 / 9110i Communicator, opened. Key places from a photograph of the phone (Wikimedia Commons,
// File:Nokia-9110-2.jpg) [inferred: read off the picture, x from the keyboard's left edge, y from its top].
// Every key code is one of the 9110 BIOS table's (e9_matrix) [V]; which physical key gives which code:
//   letters, digits, Space, Enter, Shift, Ctrl, Tab, Caps, arrows: as printed [V: the table's PC set-1 codes];
//   "← " = 0Dh Backspace, "+ −" = 0Eh, "i <" = 29h, ": ;" = 27h [V: GEOS's 9110 keyboard table, nokia9110.c];
//   Chr = 38h (Alt) [inferred: the only modifier code left];
//   application keys = F5-F12 and 59h in the printed order [inferred: as eka1/tools/ngage_phone.py];
//   lid keys Menu, Zoom, Light = Esc, PgUp, PgDn [inferred: the three codes left over; Esc is also printed on Q
//   as a Chr legend, so the physical Esc key is likely elsewhere]. Check: N9110_KBDLOG=1 (docs/devices/nokia-9110).
// Command buttons = F1-F4 top to bottom [V: F1 = OK in the start-up wizard].
const r = (y) => y;   // marks a row's y, for reading the table
export const DEVICES = {
  nokia9110: {
    width: 860,
    lid: {
      height: 250,
      screen: { x: 115, y: 28, w: 610, h: 190 },   // 640 x 200 pixels shown 0.953:1
      keys: [
        { x: 52, y: 62, shape: 'lid', icon: 'menu', code: 'Escape', title: 'Menu' },
        { x: 52, y: 148, shape: 'lid', label: '+', code: 'PageUp', title: 'Zoom' },
        { x: 52, y: 190, shape: 'lid', icon: 'light', code: 'PageDown', title: 'Light' },
        { x: 790, y: 45, shape: 'cmd', code: 'F1' },
        { x: 790, y: 87, shape: 'cmd', code: 'F2' },
        { x: 790, y: 157, shape: 'cmd', code: 'F3' },
        { x: 790, y: 199, shape: 'cmd', code: 'F4' },
      ],
    },
    base: {
      height: 206,
      keys: [
        // application keys
        { x: 52, y: r(20), shape: 'round', label: 'Tel', code: 'F5', app: true },
        { x: 146, y: r(20), shape: 'app', label: 'Fax', code: 'F6' },
        { x: 222, y: r(20), shape: 'app', label: 'SMS', code: 'F7' },
        { x: 309, y: r(20), shape: 'app', label: 'Internet', code: 'F8' },
        { x: 431, y: r(20), shape: 'app', label: 'Contacts', code: 'F9' },
        { x: 511, y: r(20), shape: 'app', label: 'Notes', code: 'F10' },
        { x: 591, y: r(20), shape: 'app', label: 'Calendar', code: 'F11' },
        { x: 670, y: r(20), shape: 'app', label: 'System', code: 'F12' },
        { x: 758, y: r(20), shape: 'round', icon: 'extras', code: 'NumpadEqual', app: true, title: 'Extras' },
        // digits
        ...[['1', '!'], ['2', '" ?'], ['3', '£ _'], ['4', '$'], ['5', '&'], ['6', '#'], ['7', '%'], ['8', '* ~'],
            ['9', '( ['], ['0', ') ]']].map(([l, s], i) => (
          { x: 62 + i * 70.5, y: r(52), shape: 'oval', label: l, sub: s, code: 'Digit' + l })),
        { x: 762, y: r(52), shape: 'pill', label: '←', code: 'Backspace' },
        // Q row
        { x: 46, y: r(84), shape: 'round', icon: 'tab', code: 'Tab' },
        ...'QWERTYUIOP'.split('').map((c, i) => (
          { x: 106 + i * 63.5, y: r(84), shape: 'oval', label: c, code: 'Key' + c, alt: c === 'Q' ? 'Esc' : '' })),
        { x: 757, y: r(84), shape: 'pill', label: '+ −', alt: '=', code: 'Minus' },
        // A row
        { x: 48, y: r(116), shape: 'round', label: 'Caps', code: 'CapsLock' },
        ...'ASDFGHJKL'.split('').map((c, i) => (
          { x: 109 + i * 62, y: r(116), shape: 'oval', label: c, code: 'Key' + c })),
        { x: 690, y: r(116), shape: 'oval', label: ': ;', code: 'Semicolon' },
        { x: 770, y: r(124), shape: 'enter', label: '↵', code: 'Enter' },
        // Z row
        { x: 48, y: r(148), shape: 'round', label: 'Chr', code: 'AltLeft', mod: true, chr: true },
        ...'ZXCVBNM'.split('').map((c, i) => (
          { x: 116 + i * 63.5, y: r(148), shape: 'oval', label: c, code: 'Key' + c })),
        { x: 562, y: r(148), shape: 'oval', label: ', @', code: 'Comma' },
        { x: 626, y: r(148), shape: 'oval', label: ". ' \\", code: 'Period' },
        { x: 726, y: r(146), shape: 'arrow', label: '▲', code: 'ArrowUp' },
        // bottom row
        { x: 44, y: r(181), shape: 'round', label: 'Ctrl', code: 'ControlLeft', mod: true },
        { x: 135, y: r(181), shape: 'pill', label: 'Shift', code: 'ShiftLeft', mod: true },
        { x: 222, y: r(181), shape: 'oval', label: 'ⓘ <', code: 'Backquote' },
        { x: 296, y: r(181), shape: 'oval', label: '/ >', code: 'Slash' },
        { x: 466, y: r(184), shape: 'space', code: 'Space', title: 'Space' },
        { x: 636, y: r(181), shape: 'pill', label: 'Shift', code: 'ShiftRight', mod: true },
        { x: 686, y: r(167), shape: 'arrow', label: '◀', code: 'ArrowLeft' },
        { x: 735, y: r(181), shape: 'arrow', label: '▼', code: 'ArrowDown' },
        { x: 783, y: r(165), shape: 'arrow', label: '▶', code: 'ArrowRight' },
      ],
    },
  },
  // Ericsson R380, held sideways with its top to the right, as its 360 x 120 touch screen runs. Closed, the flip's
  // keys press the screen under them and columns 240.. show through its window [V run: the points, eka1/tools/
  // ngage_phone.py R380_FLIP_KEYS; the window size inferred there]. F9 opens / closes the flip (r380_input.c),
  // which starts open.
  r380: {
    width: 540,
    lid: { height: 204, screen: { x: 54, y: 30, w: 432, h: 144 }, keys: [] },
    base: { height: 56, keys: [{ x: 270, y: 26, shape: 'pill', label: 'Flip', code: 'F9', title: 'Open / close the flip' }] },
    flip: {
      code: 'F9', window: [240],
      keys: [
        { label: 'Yes', at: [210, 30] }, { label: 'No', at: [210, 90] },
        { label: '◀', at: [180, 30] }, { label: '▲', at: [180, 60] }, { label: '▶', at: [180, 90] },
        { label: 'Book', at: [150, 30] }, { label: '▼', at: [150, 60] }, { label: 'C', at: [150, 90] },
        { label: '1', at: [120, 30] }, { label: '2', at: [120, 60] }, { label: '3', at: [120, 90] },
        { label: '4', at: [90, 30] }, { label: '5', at: [90, 60] }, { label: '6', at: [90, 90] },
        { label: '7', at: [60, 30] }, { label: '8', at: [60, 60] }, { label: '9', at: [60, 90] },
        { label: '*', at: [30, 30] }, { label: '0', at: [30, 60] }, { label: '#', at: [30, 90] },
      ],
    },
  },
};
