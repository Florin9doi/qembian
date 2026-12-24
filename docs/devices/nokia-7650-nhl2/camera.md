# Nokia 7650 camera (test pattern)

The phone's own camera stack runs unchanged on `-M nokia7650`. The board models the hardware it drives and
feeds a generated test pattern; there is no host-camera passthrough. Model: `src/qemu-ngage/hw/arm/ngage_cam.c`
(QEMU-free core) with glue in `ngage.c`, `ngage_mmc.c` (DMA) and `ngage_keys.c` (pins, slide). Hacks:
H-nhl2-camera, H-nhl2-slide (docs/hacks.md). Test: `tests/ngage_cam_test.c`.

Marks: **[V]** read in the firmware or seen in a run, **[I]** inferred.

## Result (2026-11-26)

- Home screen, left softkey Camera: the viewfinder shows colour bars, a red square top-left (orientation) and a
  grey ramp with a marker that moves every frame (20 frames/s) [V run].
- Select takes a picture: a 640x480 still, shown converted, saved as a JPEG under Images ("Image",
  thumbnail and full view correct) [V run].
- Slide closed (F7, the window's Slide button, `qom-set /machine slide-closed true`): SysAp locks the keypad and
  the camera shows "Camera on stand-by: Open cover"; opening it unlocks and resumes the viewfinder [V run].

```sh
python3 eka1/tools/ngage_phone.py --model nokia7650          # Camera = left softkey on the home screen
cc -std=gnu11 -Wall -o build/ngage_cam_test tests/ngage_cam_test.c \
   src/qemu-ngage/hw/arm/ngage_cam.c && build/ngage_cam_test
```

## Software stack

| Module | Role |
|---|---|
| Camera.app (Thumb) | UI; reads System Agent state 0x100052DD (1 = cover closed) before it starts the camera [V] |
| CameraServer.exe/.dll | session server; loads `cameraldd` / `camerapdd.pdd` [V strings] |
| Csu.dll | camera service utility: viewfinder/capture calls (Camera.app imports 2, 4, 5, 7); converts a still's YUV to 12-bit (preview) and 24-bit (JPEG) [V 0x50a606cc, 0x50a6097c] |
| cameraldd.ldd | logical channel (2 KB) |
| camerapdd.pdd (0x503d5fc4-0x503d8af4) | the hardware driver: everything below [V static RE] |
| SysAp.app | sets 0x100052DD from the slide's key events [V: the only writer besides Phone] |
| ekeyb.dll | reads the slide on 0x0C15020C bit 9 (0x50367370: key-state bit 24 when the line is low) [V] |

## camerapdd's hardware

All addresses are physical (the ASIC is at virtual 0x58000000 = physical 0x0C000000; the PDD goes through
ekern's accessors #234 modify16, #315 read16, #396 write16, #397 write32, #316 read32) [V].

### Sensor I2C (bit-banged)

| What | Value |
|---|---|
| lines | 0x0C15020C input: bit 7 SCL, bit 8 SDA; 0x0C150210 bits 7/8 = pull that line low (open drain) [V 0x503d6b98-0x503d6c04] |
| address | 0x78 write / 0x79 read (7-bit 0x3C) [V] |
| read | START 0x78 reg STOP, START 0x79, n bytes (ACK each, NACK the last), STOP [V 0x503d666c] |
| write | START 0x78 reg value STOP; the PDD caches all 128 registers and writes only changed ones [V 0x503d762c, 0x503d7968] |
| clock stretching | the PDD waits up to 10 x 1 us for SCL high (0x503d6b20); the model never stretches |
| identification | at power-up the PDD reads 0..0x7F. Table 0x503d8738 (2 entries) -> "type 2"; table 0x503d8740 (16 entries) -> "type 1"; entry = reg \| shift << 8 \| width << 11 \| value << 16 \| variant << 24. Type 1: reg 1 = 0x01, 0x11 .. 0xF1 -> variant 1, 1, 2, 3 .. [V] |
| model | reg 1 = 0x01 (type 1, variant 1); all else 0; writes stored. Variant 0 would drop the first 12 viewfinder frames after each start, variants 1-3 one [V 0x503d7f28] |

Sensor settings by mode (table 0x503d8780, 17 entries of 0x14 bytes: picture-mode mask, phase mask (bit 0
power-up, bit 1 still, bit 2 viewfinder: `(byte4 >> phase) & 1`, phase = PDD +0x148), variant mask, ASIC
writes, sensor patches, frame size) [V]: register 3 selects size and output (VGA 0x96000 bytes, QCIF 0xC600, viewfinder 0x9600; bit 6 set
for the viewfinder), 0x10/0x14/0x55/0x56 differ per phase. The model ignores them.

### CCP receiver (0x0C121000)

| Offset | Use |
|---|---|
| +00..+28 | set once at power-up: +00 = 0x1E0, +04 = 0x20, +0C/+14/+1C/+24 = the CCP2 sync codes FF000002 (frame start), FF000003 (frame end), FF000000 (line start), FF000001 (line end), +28 = 0x3FF [V mode entry 0] |
| +2C | receive FIFO; the DMA engine reads it as 0x1012102C [V run] |
| +30 | status: bit 3 frame end; 0x340 and 0x400 = a bad frame [V ISR 0x503d7f28]. Read once per interrupt, never written: read-to-clear [I] |
| +34 | interrupt mask, 1 = masked: 0x3FF at set-up, bit 3 cleared while running, 0x340 set during the ISR and cleared after [V usage; mask polarity I] |
| +38 | bit 0 = receiver on (1 at power-up, 0 at power-down) [V] |
| +3C | bit 0 pulsed = restart at the next frame (0x503d7ca8); bits 1-2 = 3 in the viewfinder mode, 0 for a still [V mode entries 5/6] |

Interrupt: `IrqCCPStatus`, interrupt name index 95 -> controller source 86 [V ekern table 0x5030a9f4, slots 8
bytes apart from IrqTimer0 = 0]. Also GPIO 0x0C120C0C..14 bit 10 and 0x0C14F018 bit 4 (power or clock for the
module), CBus +0x0C (0x0C15042C) 0x800 or 8 by sensor type, and a variant call `(6, 0x2E, 7, 0, clear, set)` that
must return 0 [V calls; meaning I]; the catch-all and existing models answer them.

### Frames and DMA

- Buffer: the variant's hardware chunk at SDRAM physical **0x0A000000**, 0x96000 bytes (ecust 0x5032fcd0, through
  Kern::Variant()->vtable+0xE8) [V]. On our board this RAM holds only the bootstrap's map table from boot time.
- The PDD arms a kernel DMA channel (#313: source 0x1012102C, destination the buffer's physical address, count
  = bytes / 4 - 1, control 2 = device-paced) [V run: channel 1, count 0x257F for the viewfinder].
- The ISR (0x503d7f28): read +30, stop the DMA (#37), check the DMA's remaining count (+2C) reads -1 (a whole frame),
  then account the frame and re-arm the DMA for the next buffer (viewfinder: two buffers, 0x0A000000 / 0x0A009600)
  and pulse +3C. Up to 19 bad frames in a row are retried, then KErrOverflow ("Temporary overload") [V].
- A 70 ms watchdog timer restarts the receiver when no frame ended within two ticks [V 0x503d7d7c].

### Frame formats

| Mode | Size | Format |
|---|---|---|
| viewfinder (+3C bits 1-2 = 3) | 160x120, 0x9600 bytes | one little-endian word 0x0RGB (4444) per pixel; the app draws it as it is [V run: YUV data showed white as cyan] |
| still (+3C = 0) | 640x480 (0x96000) or 176x144 (0xC600) | YUV 4:2:2, per pixel pair the bytes Y1 Cr Y0 Cb; Csu.dll: R = Y + 2(Cr - 128), B = Y + 2(Cb - 128), G = Y - (7(Cb - 128) + 15(Cr - 128)) / 16 [V 0x50a606cc] |

Which part converts the viewfinder to RGB (the sensor, reg 3 bit 6, or the receiver, +3C) is not known [I]; the
model keys on +3C. The pattern's YUV is the exact inverse of Csu.dll's converter (Y = (15R + 32G + 7B) / 54).

## Model

`ngage_cam.c`: the I2C slave (edge-driven state machine on the two lines), the CCP registers, the pattern.
`ngage.c`: the CCP region, a 50 ms frame timer while +38 bit 0 is set: if a DMA transfer from the FIFO is
armed, the pattern is written to its destination and the channel completes (`ngage_dma_finish`: count -1, idle);
then the frame-end event, interrupt 86 unless masked. `ngage_mmc.c`: the DMA engine's peer hook (a transfer that
does not touch the MMC FIFO is offered to the camera). The DMA channel's own interrupt is not raised for it [I].

## Nokia 6600 (2026-11-26)

`-M nokia6600` has the model too (`.camera = NGAGE_CAM_NHL2`; no slide): its campdd.pdd drives the same hardware (sensor
0x3C, 8-bit registers, reads 0..0x9F; CCP block, interrupt 86, buffer 0x0A000000, 0x97000 bytes) [V]. It is not
usable as shipped: **BTTestServer opens the camera channel (camdrv) at boot** for SelfTestServer's test session
and keeps it, so CamServerCore's open fails -11 (it reports -19 and panics "CamServerCore panic" 4) and Camera stays
blank [V run].
- Ending the session works like the N-Gage's H-ngage-selftest-stop: `reply+ 59 01 01 08 00 media=00 robj=38` in
  `isi-replies-nhl10.txt` (after DosServer's own 59 01) sends PN_EPOC_TEST msg 1 sub-id 8 to SelfTestServer (object
  0x38 = isa_if channel 1, table 0x5040f788; dispatcher 0x503586e8, table 0x50358740: 8 -> 0x50357dd0 ->
  CActiveScheduler::Stop). SelfTestServer and BTTestServer exit, the camera works: viewfinder in RGB444, VGA capture
  in YUV, JPEG saved under Images [V run].
- Not enabled: with it the Menu key does nothing until about 120 s after boot (60 s without it): SysAp waits in
  DosServer function 404 (DSClient 0x50a1aba0, argument 1); the Bluetooth stack starts after BTTestServer frees btldd
  and looks normal; cause not found. The owner chose the old behaviour (2026-11-26).

## Nokia 3650 and 3660 (2026-11-26)

`-M nokia3650` / `-M nokia3660` (`.camera = NGAGE_CAM_NHL8`; no slide). Viewfinder, capture, the saved JPEG in
Images: all [V run]; `python3 tests/ngage-boot-check.py --model nokia3650 --camera` (and 3660). Their camerapdd
drives the same receiver, interrupt 86, DMA source 0x1012102C and buffer 0x0A000000 (0x97000 bytes) [V], with
another sensor:

| What | 3650 / 3660 |
|---|---|
| I2C | address 0x08 / 0x09 (7-bit 0x04), register number 16 bits high byte first, 8-bit data (0x5040c780) [V] |
| identification | 3650: none (13 registers read and cached); 3660: register 0xC007 = 0x36 selects sensor variant 2 (0x503ea1c4), else variant 1 [V]; the model answers 0 (variant 1) |
| mode table | 3650 0x5040ee24 (20 entries), 3660 0x503ea350 (24): picture-mode mask, state mask, variant mask, receiver writes, sensor writes (16-bit register, value), frame size. Mode 2 uploads 8051 code to 0x8165-0x81A1 [V]; the model stores every write |
| frame layout | w x (h + 2) x 2: a header line, the picture, a spare line; the driver hands out buffer + 0x140 (0x5040db2c) [V] |
| viewfinder, 3650 (12-bit screen) | state 5: CCP control 6, sensor 0xC005 = 2: RGB 4444, 160x122 [V run] |
| viewfinder, 3660 (16-bit screen) | state 6: control 0, 0xC005 = 7: RGB565 little-endian, copied into the bitmap as it is (Csu.dll 0x50aa0c88, display mode 7) [V; byte order V run] |
| still | states 7-9 (quality in 0xC20C): 0xC102 = 6, the sensor's own JPEG in 640x482 x 2 bytes, two bytes of the file per 32-bit word at byte offsets 3 and 2; 0x5040e87c checks FF D8, compacts the bytes and finds FF D9 [V] |
| preview after a still | state 10: 0xC102 = 4, raw YUV 160x122, bytes Cr Y1 Cb Y0 with Csu.dll's own matrix (0x50abfee0: R = 1.128 Y + 1.569 Cr', G = 1.157 Y - 0.814 Cr' - 0.393 Cb', B = 1.108 Y + 1.988 Cb') [V] |

The model's JPEG (`ngage_cam_jpeg`): baseline, JFIF, YCbCr 4:2:2, quality 75, the standard Huffman tables (identical
to libjpeg's, `tests/ngage-cam-jpeg-check.py`); the phone's gallery shows it [V run]. Two wrong turns, kept as
regression tests: the preview read as the 7650's YUV order (white came out magenta, black green), and the 3660's
viewfinder sent as YUV (it is RGB565).

## Nokia 6260 (2026-11-26)

`-M nokia6260` (`.camera = NGAGE_CAM_RM25`). campdd.pdd is the 6600's driver with small changes [V diff]: it caches 128
sensor registers (0..0x7F, as the 7650) instead of 160, its variant tables differ, and its power-down touches only bit 7
of 0x0C15020E/0x0C150212. Same sensor bus, CCP block, interrupt 86, buffer 0x0A000000. Camera is in the Menu
(Calendar is the left softkey). Viewfinder 176x144 YUV in two buffers (0x0A000000 / 0x0A00C600), stills 640x480 YUV,
saved under Images [V run].
- The phone turns every frame 90 degrees anticlockwise for display (the frame's right edge at the top) [V run: the
  bars came out horizontal]. The model draws the upright picture turned clockwise (`rot90`). Why (the sensor on its
  side, or the swivel position, H-rm25-switches) is not known [I].
- BTTestServer holds the camera channel as on the 6600; H-dct4-selftest-stop ends the boot test session (object
  0x37). Menu still opens ~75 s after power-on [V run].

## Nokia 7610 and 6670 (2026-11-26)

`-M nokia7610` / `nokia6670` (`.camera = NGAGE_CAM_CAMX`): camxpdd.pdd (0x503E2B80) [V static + run]. Camera = left
softkey (the Camcorder app, Image mode); viewfinder, capture and the saved picture shown [V run, both phones].

| What | Value |
|---|---|
| sensor | I2C 0x3C, 8-bit registers, the 7650's pins; register 1 <= 0x52 picks one of two register tables (0x503e4984) [V]; register 0x10 is written inverted and read back as a test (0x503e3908) |
| CCP | the 7650's block and interrupt 86; mask 0xFFE7: frame end (bit 3) **and frame start (bit 4)** |
| frame start | the ISR (0x503e5310 -> 0x503e5600) queues a DFC on bit 4 that arms the next buffer (0x503e5b30, through the receiver object at +0x1E0); bits 3 and 4 in one read = an error [V]. Without frame start nothing was armed and a 5 s timer (0x4C4B40 us, callback 0x503e4f4c) closed the camera every time |
| DMA | the kernel DMA API (channel 2, source 0x1012102C); bytes moved = size - (remaining + 1) * 4 (0x503e6f18) [V] |
| frames | a 44-byte header, then the picture; mode tables 0x503e7c64 / 0x503e7ee4 (40-byte entries, +0x20 expected size, +0x24 DMA size): 160x120 (0x962C), 320x240, 640x480 (0x9602C: the camera server's start-up frames), 128x96, 176x144, 352x288, and mode 5 = JPEG still (expected 0, DMA 0xED82C) [V] |
| JPEG still | the sensor's transport, undone by 0x503e6258 (each word byte-reversed) and 0x503e6290: trailing 0xA5 (up to 3) stripped, `FF 00 00` appended as the end; an 0xA5 follows every 0x00 whose two previous bytes (a, b) have b = 2^n - 1 and a | b = 0xFF, and is dropped. Its length (to FF D9) must equal registers 0xF6-0xF8 (high byte first) and register 0xFA needs bits 7 and 6 (0x503e5e6c) [V]. The model sends a 1152x864 JPEG [I: the 7610's still size] |

The viewfinder is YUV in the 7650's byte order (bars right first time). Header content: zeros, never read [I].
Regressions in `tests/ngage_cam_test.c`: `camx_no_frame_start`, `camx_header_shift` (the bars 22 pixels left),
`camx_still_rejected` (a port of the driver's decoder checks the stream), `camx_raw_vga_as_jpeg`.

## Nokia 3230 (2026-11-26; working since 2026-12-24)

`-M nokia3230` (`.camera = NGAGE_CAM_RM51`): viewfinder, photo and review, video recording and playback [V run]. No
recorded sound (no microphone data). Camera = left softkey.

campdd.pdd (0x50408670) drives a camera **module** with its own controller: I2C address 0x30 (0x60/0x61), the 7650's
pins (`rm51.gpio2`), commands of 8 bytes written to register 0xFE and 8-byte answers read from it, byte 0 bit 7 = busy
(polled up to 200 times, 0x5040b9c0) [V]. The CCP receiver, interrupt 86, DMA source and buffer are the 7650's.

| Command | Meaning |
|---|---|
| F0 C0 .. (0x1FDC bytes, 0x5040d620), F0 02 06 | the module's firmware, at power-up [V] |
| 04 | identify: answer bytes 2-3 -> +0x54, 4-5 -> +0x58 [V]; the model answers 0 and nothing refuses it [V run] |
| 06 01 03 | stop sending frames [I: sent before every size change] |
| 06 00 NN | send frames: 2 = 128x96, 3 = 160x120, 4 = 176x144, 5 = 320x240, 6 = 352x288, 7 = 640x480 [V mode table 0x5040f7b0, 9 entries of 0x28: +0 modes, +0x18 function, +0x20 expected size, +0x24 DMA size] |
| 07 07 10 QQ | take a JPEG still, QQ from the quality setting (0x5040b318..) [V code; meaning of 07 10: I] |
| 07 00 07 | one raw 640x480 frame [I: mode 0x42200200, whose data the driver overwrites with A5] |
| 10, 14 00 01, 17, 18 00 00 0D, 1D 01 | after the size, for mode 0x42200100 only [I: calibration] |
| 11 00 NN | digital zoom, 1.1x-3.2x (parameter 4 = 110..320) [I]; accepted, the picture does not change |
| 13 00 NN, 0A NN | parameters 3 and 6 [I: night mode, a picture setting] |
| 1B 00 06 / 07 | sent when a still starts, and on other changes, if GPIO 0x0C15020A bit 0 is set [V; meaning I] |

- **Frames:** raw YUV in the 7650's byte order, no header, the 7610's frame-start / frame-end ISR (0x50409688). The
  frame is handed out 5 kernel ticks (up to 78 ms) after its end, on a timer that the **next frame end cancels**
  (0x504093e0 -> DFC 0x504094d0 -> timer 0x504094e4 -> DFC 0x504094f8) [V run]: at the other phones' 50 ms no frame
  ever came out. The model sends one every 100 ms; the module's real rate is not known [I].
- **Still** (mode 0x52300000, 0x5040af2c, a poll loop, not the ISR): the driver arms a DMA of up to 0x96000 bytes, sends
  07 07 10 QQ and polls the answer; when it is no longer busy it takes what the DMA moved. The first word must be
  0xFFD8FFE0, at most 0x8D9A0 bytes [V]. Then the 7610's transport is undone: words byte-swapped (0x50409cec), A5
  escapes dropped (0x50409d7c); the first 18 bytes (the JFIF header) are cut and FF D8 written before the rest [V].
  The camera server takes one such still each time it starts, which is why the viewfinder needed this too: answered
  "done" at once with no data, the camera closed after 10 s.
- The model's still is 1280x960 [I: the phone's 1.23 megapixels].
- **Video:** 176x144 frames, encoded on the ARM side. Stopping hung on "Saving video clip" until the modem table answered
  DevSound's stop-recording request `E8 1E` (any reply ends its wait, 0x5078a520 [V]).
- `3A 03` (set brightness, sent on the twist) is answered; it is not related to the camera.

## Nokia 6630 (2026-11-27)

`-M nokia6630` (OMAP1610 board, `nokia6630_cam.c` + `ngage_cam.c`): Camera (right softkey on the home screen, or the
Menu) shows the viewfinder; Select takes a picture, the post-capture view shows it ("27112026") and Gallery > Images
lists it (31 kB, thumbnail) [V run, from a kept NAND: `ngage_sess.py --model nokia6630 --flash COPY`]. campdd.pdd
(0x5009F3A0) drives the 7650's sensor and receiver, with the 7610's frame layout, on other wiring:

| What | 6630 |
|---|---|
| sensor I2C | 0x78 / 0x79 (0x3C), bit-banged, open drain: SCL GPIO1 line 11 (DATAIN 0xFFFBE42C, DIRECTION +0x34), SDA GPIO4 line 14 (0xFFFBBC2C / +0x34); a line is pulled low by making it an output (latch cleared at power-up) [V 0x5009fac8-0x5009fb9c] |
| sensor registers | 8-bit; at power-up the PDD reads 1..0xEA once into a shadow (0x500a1200) [V] |
| CCP receiver | physical 0x2007D000 (VA 0x58105000), the 7650's registers 0x10 apart: +10..+40 sync codes, +50 0x3FF, +60 bit 0 on (pulsed to restart), +70 FIFO, +80 status, +90 mask (0xFFFFFFE7: frame start and end, as the 7610), +A0 control [V table 0x500a5064 + run] |
| interrupt | "Lv2_CCPStatus" = kernel id 0x52 = level-2 line 50 [V name table] |
| ISR | 0x500a0248, the 7610's: frame start (bit 4) arms the DMA from a DFC, frame end (bit 3) stops it and counts the bytes: 64 KB markers 0xFF0000FF in the buffer plus the DMA's CDAC (0x500a33d8), then up to 4 words from the FIFO while status bit 10 is set (0x500a0344) [V] |
| DMA | system DMA channel 2: source 0x2007D070 constant, destination the buffer (0x10F43000), 32-bit, 4 elements a frame, frame-synchronised on request 3; viewfinder 0x962 frames (0x9620 bytes of a 0x962C frame), still 0xC802 frames [V run] |
| frames | 44-byte header + 160x120 YUV (the 7650's byte order) for the viewfinder; the still a JPEG in the 7610's transport (0xA5 escapes, length in registers 0xF6-0xF8, 0xFA bits 7/6) but **in stream order** (the same decoder 0x500a0d6c; only the header is byte-swapped, 0x500a0934, when CCP +0x60 reads 1) [V code + run] |
| header | the sensor's embedded data, 7-bit fields with bit 7 set: +1..+3 a frame counter, +4..+6 exposure, +8/+9 gain, +10; the PDD rewrites +4..+10 from its shadow (gain = shadow 0x5E/0x5F) in one mode; CamServerCore turns them into EXIF (0x501fbce0: FNumber 3.2, FocalLength 4.5, ShutterSpeedValue = a logarithm) [V] |

The way there (each a regression test):
1. Camera blank, no hardware touched: CamServerCore waited for RMobilePhone::GetPhoneId; the TSY's `1B 00 {41}` (IMEI)
   was unanswered. H-rm1-imei (`rm1_camera_waits_for_imei`); the string one byte early in the sub-block faulted the
   kernel.
2. The sensor talked and frames were generated, but every frame arrived empty (nothing fed the DMA), so the driver
   retried and gave up (its interrupt then stayed masked; it looked like a missed enable). Fixed by feeding QEMU's
   omap_dma from the FIFO with request 3; the first open now shows the viewfinder [V run].
3. Stills retaken for ever: the 7610's word swap (`rm1_still_word_order`), then a count 12-16 bytes high: the request
   was held while one DMA frame was left and QEMU ran one more (`rm1_dma_one_frame_past`).
4. "Saving image", then CamServerCore gone: USER-EXEC 3 from EUSER's floating point, the EXIF exposure and gain were 0
   in the header (`rm1_exif_zero_header`): a made-up header (palindromic words, as the PDD swaps it only sometimes)
   and the gain registers' power-on values.

Not done: night mode, the other still sizes; the header's real content.

**Video (2026-11-27): needs the DSP.** Camera > Video starts the video recorder controller (CAMCCONTROLLER.DLL, threads
CCMRVideoRecorderThread / CCMRAudioThread) and the viewfinder stays blank, no camera traffic [V run]. The 6630 encodes
both streams on its C55x DSP: H.263 in `VENCODER_NOKIA` (VideoEncoderSocket_Dyn.o55l, behind DevVideo) and AMR in
AmrEncHwDeviceTI.dll ("DSP->AMR Encoder") [V strings in the core ROFS]. Options: a DSP model (large), or stand-ins at
the DevVideo / hw-device level that produce H.263 and AMR on the ARM side [I: not tried].

## Nokia 6680 (2026-11-27)

`-M nokia6680` takes the 6630's model as it is (`rm1_phone_6680` camera `RM1_CAM_6630`): campdd.pdd (0x500A00E0, 26 KB)
is another build of the 6630's driver: the same receiver set-up table (sync codes at +10..+40 of VA 0x58105000), I2C
pins (GPIO1 line 11 / GPIO4 line 14), 44-byte header frame sizes and frame count (64 KB markers, not the N90's DMA
count) [V static]; it also touches GPIO2 (0x580BEC00) and 0x58080082 [V; meaning I]. Camera (right softkey) shows the
viewfinder, Select takes the picture ("27112026") and Gallery > Images lists it (31 kB) [V run, copy of a kept NAND].
Not done: video (the 6630's DSP wall) and the front camera: camparifpdd.pdd ("Lv1_CameraIF", registers 0x58105804/808,
raw frames with no header, 160x120 .. 640x480) [V static].

## Nokia N70 (2026-11-28)

`-M nokian70` (`RM1_CAM_N70`: `ngage_cam_n70_setup`, the soc sensor in `ngage_cam.c`). campdd.pdd (0x500B6710, 45 KB) has
the 6630's receiver, pins, DMA (channel 2, CSDP 0x800A, CCR 0x40E3 = request 3) and frame count (64 KB markers), but
**raw frames with no header** and its own sensor [V static + runs]:

| What | N70 |
|---|---|
| sensor | I2C 0xBA (else 0x90, probe 0x500b9160): 8-bit register numbers, **16-bit values** high byte first, a STOP before a read (0x500b6bb4 / 0x500b6c14); page register 0xF0; MCU variables through page-1 0xC6 (address: bits 12:8 driver, 7:0 offset, bit 15 8-bit) / 0xC8 (data); the driver's access functions take page << 8 \| reg, with "pages" >= 4 meaning variable driver (page - 4) (0x500b69e8). A Micron MT9D111 layout [I] |
| power-up | the driver writes its settings, then reads the whole variable space back into three 7 KB shadows (16 bits a variable byte at 0x800 + driver x 0x200 + offset x 2); values it never writes must be the sensor's power-on ones |
| frames | mode table 0x500c1460: viewfinder 176x132 (46464 bytes) and 160x120, raw 320x240..640x480, 128x96, 176x144, 352x288; JPEG stills expected 0, DMA 0xFA000 |
| still | the sensor sends the **entropy-coded scan only**: the driver writes SOI, APP0, DQT (Annex K tables x q-scale: q = (T x qs + 16) >> 5, 0x500ba8cc), SOF0 (Y 2x1, size from variables 7:0x07/0x09), DHT, SOS, appends FF D9 (0x500bab70); the scan arrives in the 7610's 0xA5 transport (decoder 0x500b8a5c); page-2 registers 2..4 (2 bit 0 = done, bits 1-5 errors, bits 7:6 which q-scale) and the length in 9:0x0F (bits 23:16) / 9:0x10 must match the decoded length (0x500b8680) |
| EXIF | exposure from page-0 0x04/0x05 or 0x07/0x09/0x0A/0x0C/0x23 and AE variables 2:0x1F/0x24 (0x500b81c0); CamServerCore takes their logarithm |

Model: the pattern as the viewfinder; a still = our encoder's JPEG cut to its scan (the same layout and Huffman tables;
q-scale 16 makes the driver's DQT our quality-75 tables, so the composed file decodes exactly: checked from a RAM dump).
The way there: the viewfinder showed stripes until 176x132 was a known size; stills were retaken while the length
variables were 0, then while the page-2 status was 0, then while the next still had already replaced the length the
driver was checking (published at the frame's end and kept until read); the composed JPEG had a 0x0 SOF and an all-zero
DQT (capture size and q-scales are power-on variables); CamServerCore panicked USER-EXEC 3 on the zero exposure
registers. Result [V run, fresh boot]: viewfinder, capture ("01012007", 56 kB) shown after the capture. Not checked:
Gallery (the Menu stayed blank after leaving Camera in that run), video, the front camera (camparifpdd.pdd, as the
6680's), the night mode and other sizes.

## Nokia N90 (2026-11-27; working since 2026-12-24)

`-M nokian90` (`RM1_CAM_N90`: `ngage_cam_n90_setup`, `nokia6630_cam.c`). campdd.pdd (0x500C2AE0, 60 KB) has the 6630's
receiver and pins, but [V static + runs]:

| What | N90 |
|---|---|
| I2C | four parts on the bus (0x500c6098 write / 0x500c615c read, device 0..3): 0x78 the sensor, **16-bit register numbers** high byte first; 0x7C one register byte (a 256-byte table written at power-up); 0xC8 no register (written 2 bytes, read 4, their rounded mean must not be 0, 0x500c4ec4); 0xA0..0xA6 an EEPROM paged by register >> 8 (table 0x500cd380: calibration reads 0x000, 0x010, 0x111, 0x020, 0x122, 0x126). A missing 0x7C gave "Hardware failure: Restart Camera" |
| frames | the picture in the 7650's byte order (Y1 Cr Y0 Cb), **then 296 metadata bytes** (0x128; ISR 0x500c7324: count > 0x128, picture = count - 0x128; read at buffer + length 0x500c79d8, words byte-reversed when CCP +0x60 reads 1); mode table 0x500d0a88 (0x2C-byte entries, +0x24 expected, +0x28 DMA): 160x120 (0x9728), 320x240, 640x480, 800x600, 128x96, 176x144, 352x288; JPEG stills expected 0, DMA 0xE1128 |
| DMA | channel 4, CSDP 0x800A (source port 2 = OCP-T1, QEMU's "imif": the board accepts the receiver window there), CCR 0x40E5 (**request 5**, frame-synchronised), CCR2 BS, 16 x 32-bit frames; armed for 0x9740 (frame rounded up) |
| count | 4 x (DMA +0x34 \| +0x36 << 16) after the channel stops (0x500cc6c8, through ekern 0x5000E79C) plus up to 4 FIFO words; must equal the expected size. Frames end inside a 64-byte DMA frame (0x9728 = 604 x 64 + 40), which the real DMA counts partly; QEMU patch 0029 decodes +0x34/+0x36 and lets the board clamp it to the words the FIFO gave (`omap_dma_count_hook`); the N90's DMA drains the whole frame |

| still | FF BE, a raw 160x120 preview (0x9600 bytes, byte n stored at n ^ 3), FF BF (0x500c88a4), then the JPEG in stream order with 0xA5 escapes (0x500c8a20), exactly as long as it is, then the metadata; sensor registers 0x280..0x282 = the JPEG's length, 0x283 bits 7-5 set (0x500c84f0). The cover shows the preview after a capture; the driver looks for it only when attribute 0x10011 is 2, which it was with the display twisted and with the fold closed [V run: both accept it] |

Working: viewfinder, photo and video [V run]. The notes of 2026-11-27, before the DSP program ran:

With that, ~20 frames/s land in the buffer and the ISR's error paths (0x500c73f8, 0x500c743c, 0x500c7458) are never
taken [V breakpoints]. Still blank: twisting the display starts Camera with the video recorder loaded
(CCMRVideoRecorderThread, CCMRAudioThread, CAMCH263EHWDDSP) and the app and CamServerCore sit idle, no "Options"
softkey: the 6630's video wall, likely the DSP [I: not proven]. Imaging has no Camera item; the twist is the way in.
`3A 03` (set brightness, sent on the twist) is now answered; it did not change this.

## Open

- Host camera as a source (a later step; the owner asked for a pattern only).
- 3230: digital zoom does not change the picture; the module's real frame rate and identity; sound in videos (the `E8 19`
  recording data).
- 6630: the real embedded-data header.
- Sensor type 2 (the other module) is not exercised; neither are the night mode and the QCIF still size.
- 3650/3660: the camcorder (176x144 video, mode state 6 with control 0 on the 3650 [I]) is untried; the 3660's sensor
  variant 2 is not exercised.
