# Nokia 770 bring-up

The Nokia 770 Internet Tablet (SU-18, 2005): a TI OMAP1710, 64 MB RAM, 128 MB NAND, an 800x480 touch screen, WLAN,
Bluetooth and **Maemo Linux**. Not a Symbian phone: it is in the EKA1 tree because its SoC is the Nokia 6630's. Runs on
`-M nokia770` (`src/qemu-ngage/hw/arm/nokia770*.c`), QEMU's OMAP1510 made a 16xx by patches 0021-0027 and
`nokia6630_soc.c`. What the N800/N810 share with it came from QEMU's own n8x0 boards (removed in QEMU 9.2): the CBUS with
Retu and Tahvo, and the structure of the Epson display controller and the panel.

Marks: **[V]** verified in the firmware or by a run, **[I]** inferred, **[doubt]** open.

## State (2026-12-20)

Both firmware versions held boot unmodified, boot loaders included, to the **home screen** [V runs]:

| Model (tools) | Firmware | Notes |
|---|---|---|
| `nokia770_2006` | OS 2006, SU-18 3.2006.49-2, kernel 2.6.16 | home screen about 80 s after power-on |
| `nokia770_2005` | OS 2005, SU-18R 3.2005.51-13, kernel 2.6.12.3 | setup wizard, home screen; less tried than OS 2006 |

Works [V, OS 2006]: touch screen, all keys, the protective shell, menus, File manager, the browser on local pages (full
screen, zoom), Marbles with sound, the start-up tune, the memory card, power off, reboot, the flash kept between boots.
The machine idles at about 1% of a host core.

Does not work: Bluetooth and WLAN (not modelled: the drivers time out, "No connections available"), the
microphone, USB.

```sh
python3 eka1/tools/ngage_phone.py --model nokia770_2006 [--phone NAME] [--fresh] [--mmc CARD.img]   # the mouse is the pen
python3 eka1/tools/ngage_sess.py -s NAME start --model nokia770_2006 [--flash FILE]     # console: <session>/serial4
```

`NGAGE_AUDIO=none` silences the window, `NGAGE_AUDIO=pa` picks a QEMU audio driver. A new device starts with the
setup wizard; the screen dims and goes dark by itself, and the first tap only wakes it.

Hacks: [../../hacks.md](../../hacks.md) "Nokia 770".

## Files (git-ignored)

`python3 -I eka1/tools/n770_flash.py SU-18_..._ARM.bin eka1/n770_2006` (or `n770_2005`) writes `nand.img`: the 128 MB NAND
with its spare areas, laid out as NoLo does when it flashes the same file [V]. `--rd FLAGS` adds an R&D-mode record for
debugging (`master,serial-console,no-lifeguard-reset,no-omap-wd,no-retu-wd`): the console moves to the first `-serial` and
the start-up offers a menu with a shell.

| NAND | Contents |
|---|---|
| 0x0000000, 0x0004000 | X-Loader, NoLo (ECC in spare 1..12) |
| 0x0020000, 3 blocks | the factory's records ("CAL"): in no flash file; only `bme` is generated (H-su18-cal) |
| 0x0080000 | kernel: a "NOLO img" page, the zImage |
| 0x0280000, 0x0480000 | initfs, rootfs (JFFS2) |

Board options: `nand=` the image (never written), `flash=` the device's own copy, made from it on first use (its clock in
`FLASH.rtc`), `mmc=` the card, `touch=X,Y,D`, `audiodev=`.

## Hardware as the firmware uses it

| Part | Where | Model |
|---|---|---|
| NAND | controller 0xFFFBCC00, K9F1G08 | `nokia770_nand.h` |
| Display | Epson HWA742 behind the OMAP's SoSSI, fed by the LCD DMA; panel LPH8923 on uWire CS 3 | `nokia770_lcd.c` |
| Touch screen | ADS7846 on uWire CS 0, pen GPIO 15 | `nokia770.c`; raw range from the firmware's `pointercal` |
| Keys | MPUIO matrix; power key on Retu; shell GPIO 5 | `nokia770.c` |
| Power | CBUS bit-banged on MPUIO 9/10/11: Retu (GPIO 62; clock, watchdog, ADC), Tahvo (GPIO 40; backlight, charger) | `nokia770_cbus.c` |
| Memory card | second MMC controller 0xFFFB7C00; an RS-MMC (MMC 3.x, up to 1 GB). A larger image becomes an SD card, which only OS 2006 finds | QEMU's omap_mmc and eMMC with the 6630's CSD, `nokia770.c` n770_mmc_init |
| Sound, video | the firmware's own DSP program (`src/c55x`) behind Nokia's DSP Gateway; mailbox 0xFFFCF000 | `nokia770_dsp.c` |
| Console | the STI trace port 0xFFFEA000 | the fourth `-serial` |

Host keys: arrows, Enter, Esc = back, F4 menu, F5 home, F6 full screen, F7 / F8 zoom in / out, F9 the protective shell,
F12 power (hold for power off; a short press opens the power menu).

Start-up reason [V NoLo]: a reset status register at 0xFFFE086C, then ARM_SYSST bit 1 (software reset), then Retu's
status. X-Loader clears ARM_SYSST, so NoLo gets it from the words the boot ROM leaves at 0x200003E0 (+8 and +0xC).

## Stalls worth knowing

| Symptom | Cause | Fix |
|---|---|---|
| `bme` dies with signal 11, DSME resets the device in a loop | it reads the factory's "bme" record | H-su18-cal |
| the wizard hangs in `retutime` | the kernel waits for Retu's seconds interrupt | Retu's clock and its interrupts |
| `dsp_dld` "configuration error", "spawning too fast -> reset" | no DSP answers the mailbox | H-su18-dsp |
| a game stops at a blank dialog, `esd` blocked in `dsp_task_read_bk_acv` | QEMU's mixer waits for every active voice: the idle `pcm0` voice starved `pcm1` | a voice is switched off when it runs dry |
| the start-up tune clipped | the volume's second word is a signed exponent (the media server sends -1) | same file |
| after `reboot`: "Bootup reason: unknown", state MALF | the boot ROM's status words were zero | `n770_bootrom` |
| OS 2005: the card slot looks empty | its kernel (2.6.12) speaks MMC only, and the board had an SD card [V trace] | the card is an MMC |
| OS 2005: "MMC2: Data xfer timeout" | the driver gives the DMA `virt_to_phys()` of an I/O address, 0x4EFB7C20 for 0xFFFB7C20 [V trace]; the chip's peripheral port ignores the upper lines [inferred] | patch 0061 |
| OS 2005: taps wake the screen but hit nothing | its driver sets the uWire's other read edge, which drops the ADS7846's leading null bit | `n770_ts_send` reads SR1 |

Card check, every Maemo firmware: `python3 tests/maemo-card-check.py` (mount, read, write, compared on the host).

## Open doubts

- [inferred] The other two words at 0x200003E0, the ADC's temperature and battery values, the HWA742's revision, the
  LCD DMA's speed; each is marked where it is in the code.
- [doubt] The volume's exponent: read as a signed power of two from two clients' values only.
- [verified] The Video player of OS 2005 plays File manager > Video clips > `IceAge2_trailer`: picture (YUV
  4:2:2 through the HWA742), position, close and reopen, in real time on an idle i9-9820X (2026-12-24, recompiler; 0.17
  before). With other emulators running it falls to 0.8: the sound can stutter and the position runs slow.
  What was wrong on the way: `src/c55x/README.md` "Bugs that took long to find".
- [doubt] The trailer's first open after a boot fails with "Unable to open. File format not supported.", the second one
  plays, later ones sometimes say "Unable to perform operation. Try again." (OK and open it again). [verified] The same
  with the recompiler, the interpreter and the core before both, in each of 8 boots. The DSP's answers match those of a
  good run and the ARM side's player ends the decoder task [inferred: a race in the player, or a gateway detail of ours].
- `date` in a shell does not set Retu's clock; the wizard and the control panel do [I]. A device whose date was never set
  starts in 1970 (OS 2006) or 2005 (OS 2005).
