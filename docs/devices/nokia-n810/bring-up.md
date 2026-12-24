# Nokia N810 bring-up

The Nokia N810 Internet Tablet (RX-44, 2007): the [N800](../nokia-n800/bring-up.md) with a QWERTY keyboard on a slide, GPS
and another sound codec and touch controller. Runs on `-M nokian810`, the N800's board with this device's parts
(`src/qemu-ngage/hw/arm/nokian800*.c`). Read the N800's page first: boot chain, flash layout, DSP and the OMAP2420 are the same
and are described only there.

Marks: **[V]** verified in the firmware or by a run, **[I]** inferred, **[doubt]** open.

## State (2026-12-20)

One machine runs the first and the last software; nothing in them is patched.

| Model (tools) | Firmware (RX-44_...) | Kernel |
|---|---|---|
| `nokian810_2007` | 2008SE_1.2007.42-18, the first | 2.6.21 |
| `nokian810_2008` | DIABLO_5.2008.43-7, the last | 2.6.21 |

Works on both [V]: setup wizard, home screen, menus, touch screen, typing (letters, digits, Shift, `- . ,`), slide (closed, the
on-screen keyboard comes up in 5.2008), key lock switch, power menu and Switch off, the flash kept between boots, both memory
cards in File manager, read and written (`tests/maemo-card-check.py`), the start-up tune and a WAV file at its right pitch. The wizard is up within 100 s.

Does not work: WLAN, Bluetooth, GPS and camera (not modelled), microphone.
Not tried: Chr, Fn symbols other than the digits, Ctrl, +/-, headphone, USB.

```sh
python3 eka1/tools/ngage_phone.py --model nokian810_2008 [--phone NAME] [--fresh] [--mmc CARD.img] [--mmc2 CARD.img]   # the mouse is the pen
python3 eka1/tools/ngage_sess.py -s NAME start --model nokian810_2008 [--flash FILE]    # console: <session>/serial3
```

Keys: letters, Shift, Ctrl, Tab, Space, Backspace as they are; left Alt = Fn, Insert = Chr; arrows, Enter = select, Esc = back,
F4 = menu, F6 = full screen, F7 / F8 = + / -, F9 = slide the keyboard in or out (a boot starts with it out), F10 = the key lock
switch, F12 = power. The device has no digit keys: a host digit is sent as Fn and the letter that carries it
(Q..P = 1..0 [V xkb `rx-44`]; a layout with other symbols there gives those).

## Files (git-ignored)

`python3 -I eka1/tools/n800_flash.py RX-44_..._ARM.bin eka1/n810_2008` (or `n810_2007`) writes `nand.img`. The tool knows the
device from the file. Both files have boot loaders for hardware revision 0802, which is our choice (H-rx34-cal).

Board options are the N800's. `mmc=` is the card in the outer slot, slot 0 here (1 on the N800); `mmc2=` the internal one [V
File manager's icons].

## Hardware that differs from the N800

| Part | Where | Model |
|---|---|---|
| Touch screen | TSC2005 on McSPI1 CS 0, pen GPIO 106 | `nokian800_tsc2005.c` |
| Keyboard | LM8323 on I2C bus 2, 0x45, interrupt GPIO 109 | `nokian800_lm832x.c` |
| Sound codec, light sensor, notification light | TLV320AIC33 0x18, TSL2563 0x29, LP5521 0x32 on I2C bus 2 | `nokian800_n810.c` (H-rx44-i2c) |
| Slide, lock switch | GPIO 110 high = open; GPIO 102 low while pushed | `nokian800.c` |

The DSP program runs as on the N800 (its page, "DSP"): both versions start it and play the start-up tune, with this
device's own speaker equaliser [V runs]; MP3 was only tried on the N800. For the stand-in (`--dsp stub`) 1.2007.42-18 has its own
entry in `DSP_IMAGES` (`nokia770_dsp.c`); 5.2008.43-7 has the N800's addresses.

## What was wrong in QEMU's old model

| Symptom | Cause |
|---|---|
| no keyboard | `nseries.c` had the LM8323 on the first I2C bus |
| key events one behind | READ_FIFO kept back the last event, and READ_ERROR never cleared the error |
| no sound card, multimediad restarts for ever | there was no codec |
| short taps are lost (1.2007) | a TSC2005 scan took 7.8 ms, one kernel tick, and the driver takes a tick without data for a lifted pen. Now 4 ms [I data sheet fields]: taps of 0.08 s arrive [V] |
| 5.2008 hangs in the start-up now and then | not QEMU's n810 alone: the kernel waits for the 32 kHz counter to EQUAL a value, which a busy host makes it miss (H-rx34-volt-wait, the N800 too) |
