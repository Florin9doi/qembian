# Nokia N800 bring-up

The Nokia N800 Internet Tablet (RX-34, 2007): a TI OMAP2420 (ARM1136), 128 MB RAM, 256 MB OneNAND, an 800x480 touch screen,
two SD slots, WLAN, Bluetooth and **Maemo Linux**. The successor of the [Nokia 770](../nokia-770/bring-up.md), with which
it shares the CBUS chips and the DSP Gateway. Runs on `-M nokian800` (`src/qemu-ngage/hw/arm/nokian800*.c`).

QEMU had an `n800` machine (`nseries.c`, `omap2.c`) until 9.2. Its code from 9.1.3 is brought forward here and corrected
against the device's own software: the old machine started a Linux kernel directly, this one runs the whole boot chain
from the flash.

Marks: **[V]** verified in the firmware or by a run, **[I]** inferred, **[doubt]** open.

## State (2026-12-20)

One machine runs the three software generations; nothing in them is patched. Boot loaders, kernel and system are the
device's own.

| Model (tools) | Firmware (RX-34_...) | State |
|---|---|---|
| `nokian800_2006` | 2007SE_2.2006.51-6, kernel 2.6.18 | setup wizard, home screen, menus [V] |
| `nokian800_2007` | 2007SE_4.2007.38-2 | run by the owner only: kernel and DSP come up [V log], the rest is theirs to judge |
| `nokian800_2008` | DIABLO_5.2008.43-7, kernel 2.6.21 | setup wizard, home screen, menus, File manager, Media player [V] |

Works [V]: touch screen, keys, power menu and power off (2006 and 2008); the start-up tune, MP3, a WAV file at its right pitch
and both memory cards, read and written (all three versions, `tests/maemo-card-check.py`); the flash kept between boots (2006). The wizard comes up in about 70 s; the machine then
idles at 1 to 2% of a host core.

Does not work: WLAN and Bluetooth (not modelled: drivers time out), camera,
microphone, FM radio. USB: both kernels find the controller; nothing is connected to it. Not tried: video through the display controller's YUV path.

```sh
python3 eka1/tools/ngage_phone.py --model nokian800_2008 [--phone NAME] [--fresh] [--mmc CARD.img] [--mmc2 CARD.img]   # the mouse is the pen
python3 eka1/tools/ngage_sess.py -s NAME start --model nokian800_2008 [--flash FILE]    # console: <session>/serial3
```

Keys: arrows, Enter = select, Esc = back, F4 = menu, F5 = home, F6 = full screen, F7 / F8 = + / -, F12 = power (hold it to
switch on or off, a short press gives the menu). Hacks: [../../hacks.md](../../hacks.md) "Nokia N800".

## Files (git-ignored)

`python3 -I eka1/tools/n800_flash.py RX-34_..._ARM.bin eka1/n800_2008` (or `n800_2006`, `n800_2007`) writes `nand.img`,
the OneNAND with its spare areas. `--rd master,serial-console,no-lifeguard-reset,no-omap-wd,no-retu-wd` makes an
R&D-mode image: the kernel's console on the third `-serial`. A normal image prints only the boot loaders there.

| OneNAND | Contents |
|---|---|
| 0x0000000 | X-Loader |
| 0x0004000 | NoLo ("secondary") |
| 0x0020000, 3 blocks | the factory's records ("CAL"), in no flash file: `bme` and `part_table` are generated |
| 0x0080000 | kernel |
| 0x0280000 (2006, 2007) | initfs; then rootfs from 0x0480000, or 0x0680000 in 2008 (JFFS2) |

`part_table` is NoLo's partition table [V secondary.bin]: `NOLOpart`, bytes 0, 1, 1, 3, then `{id, 3 bytes, first page,
bytes}` with ids 0 X-Loader, 1 NoLo, 2 config, 3 kernel, 4 initfs, 5 rootfs. The file has boot loaders for several
hardware revisions; the device is a 1301, which every version knows.

Board options: `nand=` the image (never written), `flash=` the device's own copy, made on first use (its clock in
`FLASH.rtc`), `mmc=` the card in the outer slot, `mmc2=` the one under the cover, `touch=X,Y,D`, `audiodev=`.

## Hardware

| Part | Where | Model |
|---|---|---|
| OMAP2420 | 19.2 MHz crystal; SDRAM 0x80000000, SRAM 0x40200000 | `nokian800_soc.c` and its siblings |
| OneNAND | GPMC CS 0, GPIO 26 | `nokian800_onenand.c` |
| Display | Epson S1D13745 behind the RFBI; panel ls041y3 on McSPI1 CS 1 | `nokian800_blizzard.c`, `nokian800.c` |
| Touch screen, keypad | TSC2301 on McSPI1 CS 0, data ready GPIO 103, keys GPIO 109 | `nokian800_tsc.c` |
| Power | Menelaus on I2C 0x72; Vilma (Retu) and Betty (Tahvo) on the CBUS, GPIO 64..66 | `nokian800_menelaus.c`, `nokia770_cbus.c` |
| Memory cards | one controller, slot by GPIO 96; slot 0 = under the cover ("internal"), 1 = outer | `nokian800_mmc.c` |
| USB | TUSB6010 on GPMC CS 1 (async) and CS 4 (sync) | `nokian800_tusb.c`, `_musb.c` |
| Sound | the DSP program's tasks behind the DSP Gateway, mailbox 0x48094000, DSP MMU 0x5A000000 | `nokia770_dsp.c` |

## What was wrong in QEMU's old model

Found because the real boot chain and three kernels check more than the one kernel it was written for:

| Symptom | Cause |
|---|---|
| no serial output | the UART's extra registers sat at the wrong offset |
| clocks and timers off | PRCM region B at the wrong offset; timer clock sources could not be chosen; stale start times; crystal taken as 12 MHz |
| kernel BUG in bootmem | SDRC registers read 0, so both memory banks were at one address |
| "Unable to detect TUSB6010" | its first memory window was never initialised; the old code mapped it empty |
| a register cannot be set to 0 | the TSC2301 took a data word of 0 for a read |
| the LCD is reset every few seconds (2008) | the panel did not answer command 0xBD, the kernel's ESD check |
| taps do nothing (2006) | the modelled pen had 234 ohm of contact resistance; 2.6.18 takes a first contact only below 215 |

| with cards in, 2 boots of 12 hang or lose a card (2008) | DMA had no duration (bytes / Hz in integers), so a transfer could end between the two writes with which the driver starts a channel, and ran twice; the SYNC status also interrupted without being enabled. Now paced at the card's speed, plus H-rx34-dma-restart: 28 boots of 28 with two cards [V] |

And two of our own:

- **"Battery too low for boot"**: Vilma's STATUS bit 8 (battery present) was missing.
- **X gives up in 2 boots of 10 (2006)**, then the desktop crashes: udev makes `/dev/tty2` in the background while the
  start-up scripts run on, and X was faster. The OneNAND model answered at once; with the chip's busy times the same
  flash booted well 12 times of 12 [V].

A hung R&D-mode boot tells what it waits for: on the console's chardev, the monitor's `chardev-send-break ID`, then `t`
on the console = SysRq, every task's kernel stack.

## DSP

The firmware's own DSP program runs on `src/c55x` (`-M nokian800,dsp-rom=FILE`; the tools give the file). State: all three versions start it once and play the start-up tune without a trap; on OS 2008 the Media
player's bundled MP3 plays in order and without gaps in real time (0.33 until the recompiler, 2026-12-24), and the decoder's output equals ffmpeg's
(0.08 LSB rms) [V runs]. Not tried: AAC, AMR, G.711/729, iLBC, recording. What the program needs of the chip [V runs, listings]:

| What | How |
|---|---|
| Reset | RM_RSTCTRL_DSP (PRCM 48008850h) bit 0; the start address is the vector at DSP FFFF00h |
| Device pages in DSP space | FE0000h EAC, FE2000h mailbox, FDC000h GPT5, FCE000h PRCM, through the DSP's MMU; FC9000h, the second interrupt controller, is inside the DSP |
| Interrupts | 5 mailbox, 9 / 18 sDMA lines 1 / 0 and 22 the BIOS tick (OS 2006), 2 / 3 the second controller (2007 on: its line 2 / 3 = sDMA, 14 = wake-up) |
| Mailbox | four messages deep each way; a depth of 1 locks the kernel and the DSP against each other |
| Mask ROM | 64 KB at FF0000h while ST3_MPNMC is 0; the MP3 and AMR tables of OS 2008 are there and in no flash file: `tools/c55x/dsp_rom.py`, H-rx34-dsp-rom |

The stand-in (`--dsp stub`, for comparisons) plays PCM only:

The programs differ per version, so `DSP_IMAGES` in `nokia770_dsp.c` has each one's structure addresses: the built-in
tasks `pcm0`, `pcm1`, `pcm3`, `pcm_rec1`, `audiopp`. Unlike the 770's, their descriptors are zero until the program's start-up code
copies its `.cinit` records; the stand-in does that copy. The kernel maps the DSP's memory through locked TLB entries and
page tables, both followed. The 2007 entry was read from the file alone; in the owner's
first run the kernel took all five tasks from it [V log]. A wrong one shows as the warning "the DSP program is none of those the stand-in knows".

## N810 (RX-44)

Runs on the same board code as `-M nokian810`: [../nokia-n810/bring-up.md](../nokia-n810/bring-up.md).
