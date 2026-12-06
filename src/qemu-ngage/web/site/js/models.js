// The phones the web build offers (docs/web.md "Adding a phone"). One entry per model:
//   qemu     the emulator binary in qemu/ (scripts/build-qemu-wasm.sh TARGET makes qemu-system-TARGET)
//   machine  -M value; flash: true adds flash=/phone/flash (the board makes it from the ROM on first boot);
//            props: more -M properties
//   files    { path in the emulator: site path data/NAME } our files the board reads (reply tables), fetched;
//            scripts/build-qemu-wasm.sh copies src/qemu-ngage/NAME to data/
//   pointer  true: the screen takes the pen (mouse / touch -> absolute pointer + left button)
//   rom      what the user must pick: its size in bytes (checked) and a hint shown on the page
//   args     extra QEMU arguments
//   screen   [width, height] of the board's graphic console, scale: CSS zoom
//   device   the drawn phone in js/keyboards.js (lid, keyboard: keys where the phone has them); else
//   buttons  rows of [label, KeyboardEvent.code] under the screen (js/keys.js turns codes into Linux key codes)
// Keys and buttons follow eka1/tools/ngage_phone.py (the native window), the boards' key tables are the reference.

const COMMUNICATOR_BUTTONS = [
  [['Cmd 1 (OK)', 'F1'], ['Cmd 2', 'F2'], ['Cmd 3', 'F3'], ['Cmd 4', 'F4'],
   ['Esc', 'Escape'], ['Enter', 'Enter'], ['Tab', 'Tab'], ['PgUp', 'PageUp'], ['PgDn', 'PageDown']],
  [['Tel', 'F5'], ['Fax', 'F6'], ['SMS', 'F7'], ['Internet', 'F8'], ['Contacts', 'F9'], ['Notes', 'F10'],
   ['Calendar', 'F11'], ['System', 'F12'], ['Extras', 'NumpadEqual'], ['Help', 'Insert']],
];

export const MODELS = {
  nokia9000: {
    title: 'Nokia 9000 / 9000i Communicator',
    qemu: 'qemu-system-i386',
    machine: 'nokia9000',
    flash: true,
    rom: { size: 4 * 1024 * 1024, hint: 'the 4 MB flash dump (CS0 + UCS chips), e.g. a 9000 or 9000i firmware' },
    args: ['-rtc', 'base=localtime'],
    screen: [640, 200], scale: 2,
    buttons: COMMUNICATOR_BUTTONS,
    notes: 'GEOS 3.0 on a 386. The host keyboard is the QWERTY; F1-F4 are the command buttons beside the screen.',
  },
  nokia9110: {
    title: 'Nokia 9110 / 9110i Communicator',
    qemu: 'qemu-system-i386',
    machine: 'nokia9110',
    flash: true,
    rom: { size: 4 * 1024 * 1024, hint: 'the 4 MB flash dump of a 9110 or 9110i' },
    args: ['-rtc', 'base=localtime'],
    screen: [640, 200],
    device: 'nokia9110',                      // the drawn phone (js/keyboards.js)
    notes: 'GEOS 3.0 on an AMD Elan SC450. The host keyboard is the QWERTY as on the 9000.',
  },
  r380: {
    title: 'Ericsson R380',
    qemu: 'qemu-system-arm',
    machine: 'r380',
    props: ['isi=/phone/ose.txt'],          // the GSM side's OSE reply table (r380_gsm.c)
    flash: true,                            // C:'s flash (r380_lfs.c), made from the ROM on first boot
    files: { '/phone/ose.txt': 'data/r380-ose-replies.txt' },
    rom: { size: 8 * 1024 * 1024, hint: 'ROM.bin, the 8 MB image (eka1/tools/r380_flp_decrypt.py of the .PDA.flp)' },
    args: ['-rtc', 'base=localtime'],
    screen: [360, 120],
    pointer: true,
    device: 'r380',
    notes: 'EPOC Release 5. The mouse or a finger is the pen; Flip closes the flip, whose keys then press the screen.',
  },
};
