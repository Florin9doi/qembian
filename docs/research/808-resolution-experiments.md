# 808 screen-resolution experiments (Pixel 3a research, option B)

Summary (kept current):
1. Screen size alone (Wsini + board): no UI, akncapserver CdlEng 7 (Avkon loads a layout pack only of the exact
   screen size) [verified]. Patching the 36 pack sizes: stock 360x640 UI in a corner [verified].
2. **A 78/84-byte scaler at the exit of Avkon's layout decoder gives a real Belle UI at 1.5x and 3x (1080x1920)**:
   status pane, CBA, menu, lists, popups, Messaging, landscape [verified]. 3x also needs FBSERV's large-bitmap pile
   raised (64 MB through a TInt overflow -> 512 MB), else apps die -4 "memory full" [verified].
3. **Virtual keyboard fixed** (2026-11-28): it is a QML keyboard (qmltouchinput.dll) with px heights in
   KeypadContainer; scaling 3 numbers there gives a 3x keyboard [verified]. Key labels stay small (Qt side, open).
4. **Avkon fonts all at once**: the font metrics table (CdlFontInst_qhd_touch, 50 heights) scales every Avkon
   font id and logical font (screensaver clock now 3x) [verified]. Widget fonts are Xuikon px sizes that all pass
   through one function (xn3layoutengine.dll export 219): one x3 there would scale them all; needs a trampoline (plan below).
5. Recipe: `python3 tools/res808/gen.py res30 3 0`, build `nokia-808-res30` ("Recipe"). Verdict: yes for Avkon and
   the keyboard; widget fonts and keyboard labels open, each with a known single point to patch.

Setup common to all experiments: device `nokia-808-res15` = firmware overlay
`models/nokia-808-rm807/firmware/113.010.1508~res15/` (extends the stock 113.010.1508; own build dir; delete the
folder to drop it). The stock `nokia-808-rm807` ROM and the owner's `808` instance are untouched.
Build: `src/khr/build.sh` (SYBORG_DEVICE=nokia-808-res15), `src/gcebe/build.sh --device nokia-808-res15`,
`tools/device.py build nokia-808-res15` (the build dir needs the firmware linked first: `device.link_firmware`,
see docs/tooling-ideas.md). Boot (own session, seeded past the wizard):
`SYBORG_DEVICE=nokia-808-res15 python3 tools/sydb/sydb.py --session build/sydb-res808 start --seed build/seeds/nokia-808-rm807 --no-wait`.
Screenshots: `./screenshots/res-*.png` (not committed).

## Sources used

The Symbian Foundation sources on disk (`~/work/symbian/oss.FCL.sf.mw.uiresources/layouts/`,
`~/work/symbian/oss.FCL.sf.mw.classicui/uifw/AvKon/src/aknenv.cpp`) contain CdlEngine, Avkon's pack selection
and the *generated* layout packs of S^3 for many resolutions (`aknlayout2/generated/`: Qhd_touch (360x640),
Vga, Vga_touch, Vga3, Vga4_touch, Nhd, Nhd4, Qvga, Qvga2), each as C++ with the byte-coded data, which explains
the format without disassembly. The 808's 10283389.dll is the compiled Qhd_touch_akn_app set (same pack names
and layout line names) [verified: names; inferred: values may differ in later Belle releases].

## Experiment 1 (2026-11-27): screen 540x960, nothing else

Changed: `[board.display]` width 540, height 960, line_pitch 2160, panel_rows 960 (QEMU syborg-fb, DTB,
d_display stand-in; our LCD HAL reads the size from the board). ROFS patch `system/data/Wsini.ini`
(H-808-res-wsini): `SCR_WIDTH1/HEIGHT1 360/640 -> 540/960`, `SCR_WIDTH2/HEIGHT2 640/360 -> 960/540`; TWIPs kept
(2786x4953: same physical 4" panel, so 1.5x the DPI).

Seen [verified, serial.log]: boot proceeds normally to ~64 s, then
`akncapserver.exe::akncapserver Panic CdlEng 7` repeated (64.6, 65.6, 66.4, 67.0 s ...), with
`sysap.exe::sysap Killed -1` and `apsexe AppArcServerThread Killed -11` after each; also new vs stock:
alarmserver, agsvexe, CalenSvr, CFServer killed -1 (consequences: no Avkon environment). Screen stays black
(`res-01-540x960-boot-progress.png`). The idle milestone never comes.

CdlEng 7 = `ECdlEngPanic_NoInstanceLoaded` (CdlPanic.h, enum from 0) [verified]: a CDL customisation was used
with no instance loaded.

Why [verified, aknenv.cpp:1267]: `CAknEnv::LoadAknLayoutL` walks every `LayoutPack` instance (CDL interface
0x101feb1b: `name`, `size`, `id`, `contents`, `zoom`, `styleHash`, `priority`, `appUid`) and keeps the ones with
`id == ELAF/ABRW/APAC`, `size == screen mode pixel size`, `zoom == current zoom`, preferring a `styleHash` match.
No pack has size 540x960, nothing loads (`TryLoadAknLayoutL` falls back to zoom normal and ELAF, same result).

The packs in the ROM [verified: UTF-16 pack names followed by their `SCdlSize`]:
- `Sys/Bin/10283389.dll` (0x817a2480): `{Elaf,Abrw,Apac}_Qhd_touch[_land]_{Normal,Small,Large}_Pack`, 18 packs,
  sizes 360x640 (portrait) / 640x360 (land).
- `Sys/Bin/10285d7b.dll` (0x81939e40): the same 18 as `UiAccel_*` (the UI accelerator toolkit's layouts).
- `101fe2aa.dll` has no pack (adaptation layer instances referenced by the packs).
So the guess in the handoff holds: only QHD-touch portrait + landscape.

## Experiment 2 (2026-11-27): pack sizes patched to 540x960

Changed: in addition to experiment 1, `res15-patches.txt` in the overlay (H-808-res-packsize): the 36
`SCdlSize` words, `68010000 80020000 -> 1c020000 c0030000` (360x640 -> 540x960) and
`80020000 68010000 -> c0030000 1c020000` (640x360 -> 960x540), absolute ROM addresses listed in the file.
Expectation: the 360x640 layout loads on the 540x960 screen (UI in the top-left 2/3, or windows sized to the
screen where the layout says "parent width").

Booted: `SYBORG_DEVICE=nokia-808-res15 python3 tools/sydb/sydb.py --session build/sydb-res808 start --seed
build/seeds/nokia-808-rm807 --no-wait`; reference: the stock device in `build/sydb-res808ref` (same seed).

Seen [verified: screenshots, `sydb ui` geometry]: **the phone boots to its home screen; no CdlEng panic, no new
deaths vs stock** (the remaining Panic/Killed lines are the stock 808's usual set: wlmserver, usbsvr, radio
adaptation, camera, location...). Every Avkon view uses the 360x640 layout in the top-left of the 540x960
screen; the rest stays black (nothing draws there, not even the wallpaper):

| View | 540x960 screenshot | Reference | Result |
|---|---|---|---|
| Home screen | res-02-540x960-packsize-boot.png | res-00-...-a-home | 360x640 in the corner; layout intact; wallpaper not stretched; CBA `[0,580 360x60]` |
| Menu grid | res-03-540x960-menu.png | b-menu | same, 3x4 grid, scroll bar `[350,32 10x542]` |
| Settings list | res-04-540x960-settings-list.png | c-settings-list | same |
| Popup (Profiles, long press) | res-07-540x960-profiles-longpress-popup.png | d-profiles-longpress-popup | popup and fade correct inside 360x640 |
| Clock app (an accidental tap) | res-08-540x960-clock-app.png | - | same |
| Messaging | res-09-540x960-messaging.png | e-messaging | same |
| Message editor | res-10-540x960-message-editor.png | f-message-editor | same |
| Virtual keyboard (ITU-T/QWERTY pen input) | res-11-540x960-virtual-keyboard.png | g-virtual-keyboard | peninputserver lays out inside 360x640, keys usable |
| Landscape (`sydb accel landscape`) | res-12-540x960-landscape-menu.png | i-landscape-home | screen mode 2 (960x540) loads the 640x360 pack; Avkon reports `CEikCba [0,310 640x50]`: 640x360 layout in the corner |
| Status bar tap (drawer) | (res-06, unchanged) | h-statusbar-tap | no drawer on stock either: not a resolution effect (our emulation) |

Not looked at yet: boot animation, lock screen (next boot).

Conclusion [verified]: the pack-size patch is the whole "selection" problem: 36 x 8 bytes, equal-length,
and the stock UI runs unchanged in a 540x960 frame buffer. Nothing in Avkon, the window server, ALF/GCE or the
apps seen so far depended on the screen being exactly 360x640 apart from the pack match. Everything is
"only" a scale question from here (step 2).

## Experiment 3 (2026-11-27): run-time x1.5 in the layout decoder

Idea [verified in the Foundation source, then in the 808's own binary with Ghidra]: every scalable layout line is
decoded by an `AknLayoutScalableDecodeSupport` export of `AknLayout2scalable.dll`
(`WindowLine`, `TextLine`, `WindowTable`, `TextTable`, both parameter forms, and `GetWindow/TextComponentById`:
ordinals 27, 28, 30-35, 100, 101 in the S^3 `.DEF`), and each of them ends with a call to a small internal
helper `MirrorValues(aLine)` (one for window lines at 0x81780de6, 22 bytes; one for text lines at 0x817812b2,
42 bytes; Ghidra xrefs: only these callers). The decoded line struct (`TAknWindowComponentLayoutImp` /
`TAknTextComponentLayoutImp`, AknLayout2ScalableDataDef.h) has `l,t,r,b,W,H` as TInt16 at +0x0e..+0x18 and, for
text, `J` at +0x1a and the 32-bit font id at +0x1c. Values: plain pixels (signed), `ELayoutEmpty` = -16380,
parent-relative `ELayoutP - n` with `ELayoutP` = 16384, range 8192 (AknLayout2Def.h / SDK). Encoded font ids
(bit 31) carry the pixel height in bits 21..30 (AknFontId.cpp).

Changed: `tools/res808/layoutscale.s` (84 bytes, Thumb, assembled with `llvm-mc -triple=thumbv6-none-eabi`)
placed at 0x80310000 (the free ROM gap after gcebe; the ROM is mapped in every process); both MirrorValues
helpers replaced by `movs r1,#isText; ldr r2,[pc,#0]; bx r2; .word 0x80310001` (a tail call; mirroring for
right-to-left languages dropped in this experiment). The scaler: each of l,t,r,b,W,H: empty kept;
parent-relative: P - 3n/2; else 3v/2 (arithmetic shift); text: an encoded font's height x3/2. All in
`res15-patches.txt`, tag H-808-res-layoutscale (the 3 patch lines carry the bytes). The pack-size patch of
experiment 2 stays. `tools/device.py build nokia-808-res15 --variant noscale` rebuilds experiment 2.

Booted as before (`start --seed build/seeds/nokia-808-rm807 --no-wait`). No new deaths (same set as stock).

Seen [verified: screenshots and `sydb ui` geometry]:

| View | Screenshot | Result |
|---|---|---|
| Home screen | res-20-540x960-scaled-home.png | status pane `[0,0 540x39]`, CBA `[0,870 540x90]`, toolbar buttons 90x90, icons 45x45 (exactly 1.5x of 26/60/60/30); wallpaper full screen. **Not scaled**: the flip-clock widget's digits and date (left half of its now-wider cards) and the shortcut labels (small text) |
| Menu grid | res-21-540x960-scaled-menu.png | full screen 3x4 grid, scroll bar `[525,45 15x819]`, SVG icons and labels sharp: looks native |
| Settings list | res-22-540x960-scaled-settings-list.png | `CGSMainContainer [0,39 540x831]`, large list items, sharp |
| Profiles + long-press popup | res-23-540x960-scaled-profiles-popup.png | popup and fade correct at 1.5x |
| Messaging | res-24-540x960-scaled-messaging.png | correct |
| SMS editor (To: field, number keyboard) | res-25-540x960-scaled-message-editor.png | editor lines, number VKB full width |
| Virtual keyboard (Cyrillic) | res-26-540x960-scaled-virtual-keyboard.png | full width, key labels scaled |
| Landscape home / menu | res-27/28-540x960-scaled-landscape-*.png | `CMenuGridControl [0,0 960x540]`, 6x2 grid; widgets as in portrait |
| Screensaver clock (`sydb lock`) | res-29-540x960-scaled-lock-screen.png vs res-00-...-j-lock-screen-reference | the clock and date keep their 360x640 pixel sizes |

Conclusion: the layout system needs no regenerated data: one multiplication at the decoder's exit scales
Avkon and every app that uses AknLayoutScalable (what all S60 UI chrome and most native apps use).
Remaining unscaled content comes from components with their own pixel numbers: the home-screen widget
framework (XML layouts in `private/` of the HS, ALF), the screensaver plugin. Rounding: 3v/2 floors, so a
row of n items can lose up to n/2 pixels against the parent; nothing visibly misaligned in the views above.
Factor 1.5 is hard-coded in the code (three multiply-and-shift sequences); 2x or 3x is a one-instruction change
each (`lsls #1`, or `adds` twice), plus Wsini/pack sizes/board size.

## Experiment 4 (2026-11-27): 3x = 1080x1920 (landscape 1920x1080)

Generator: the overlays are now made by `tools/res808/gen.py NAME NUM SHIFT` (factor NUM/2^SHIFT, NUM 2 or 3):
`res15 3 1` (reproduces experiment 3 byte for byte) and `res30 3 0`. It writes
`models/nokia-808-rm807/firmware/113.010.1508~NAME/{firmware.toml, NAME-patches.txt}`: board size/stride/rows,
the Wsini block (for 3x "360" becomes "1080": one more character per value, so the edit spans the block up to the
"// QHD Portrait TOUCH" comment, whose text absorbs the difference: equal length), the 36 pack sizes, the scaler
assembled for the factor (`layoutscale.s` macro `mulnum`; x3 needs no shift: 78 bytes), the two hooks, and per factor
the FBSERV constants below. `--variant noscale` = pack sizes only.

### First boot at 3x: taskswitcher and popupclock die -4, a "memory full" note covers every view

`taskswitcher.exe::Task Switcher Killed -4` every ~0.4 s from 54 s and `popupclock Killed -4`; akncapserver shows
"Task Switcher: Память заполнена" over every app (res-3x screenshots of that run were replaced). RAM: ~290 MB free.
At 3x without the scaler (`noscale`) these deaths do not happen: they come from the bigger layout values.

What did not help (each a boot): raising both executables' heap maximum in their E32 headers (ROFS edit with a
recomputed header CRC: CRC-32, init 0, no final xor, over the header with iHeaderCrc = 0xc90fdaa2; reproduced on the
stock files); EGL graphics memory 128 -> 1152 MB (`syborg-gl.gpu-memory-mb`); KFbServLargeChunkMaxVirtualSize 256
-> 768 MB; KFbServSharedHeapMaxSize 64 -> 256 MB; FBSERV's own heap 16 -> 64 MB. (Lesson: I guessed for too long;
the KIPC trace answered it in one boot.)

The cause [verified]: a KIPC trace build (`tools/device.py build nokia-808-res30 --trace 0x80000800 --out
.../hybrid-ipc.img`, skill symbian-debugging section 3) shows FBSERV completing message 14 (bitmap create) with -4
from ~38 s, for ordinary sizes (270x270 icons, 640x640 skin items, 1080x1920 screen buffers for Wserv, ALF,
popupclock, taskswitcher, screensaver), with no kernel allocation failure (KFAIL trace bit 0x00800000 silent). In
FBSERV (Foundation source, `fbs/fontandbitmapserver/sfbs/PILE.CPP:81`) the large-bitmap pile chunk is
`Min(Max(KFbServLargeChunkMinVirtualSize, EMemoryRAM << 2), KFbServLargeChunkMaxVirtualSize)`; with 512 MB RAM
`EMemoryRAM << 2` = 0x80000000 is a negative TInt, so the pile is the minimum, **64 MB** (the top 3/4 for bitmaps of
16 KB and more). At 1.5x the 808's bitmaps fit; at 3x (9x the pixels: AknIconServer alone made ~205 MB of bitmaps by
38 s, counted without frees) they do not. On the real phone the same overflow applies [inferred: same RAM].

Fix (H-808-res-fbsmem, x3): fbscli.dll `KFbServLargeChunkMinVirtualSize` 0x8065f77c 64 MB -> 512 MB and
`KFbServLargeChunkMaxVirtualSize` 0x8065f780 256 MB -> 512 MB (both, so the pile is 512 MB). Result: no -4 deaths, no
note, no new deaths against stock; RAM free at idle ~290 MB.

### What it looks like at 3x [verified, screenshots ./screenshots/res-3*]

| View | Screenshot | Result |
|---|---|---|
| Home | res-30-1080x1920-home.png | chrome, wallpaper, shortcut icons at 3x; widget cards scale, clock digits/date/shortcut labels stay at 1x font sizes |
| Menu grid | res-31-1080x1920-menu.png | native look, sharp SVG icons and text |
| Settings | res-32-1080x1920-settings-list.png | correct |
| Profiles popup | res-33-1080x1920-profiles-popup.png | correct |
| Messaging | res-34-1080x1920-messaging.png | correct |
| Editor + virtual keyboard | res-35-1080x1920-editor-vkb.png | editor correct; **VKB full width but only ~360 px tall** (keys short and wide, small labels): its height is not from the scaled layout (also ~360 px at 1.5x, 357 px of 640 at 1x) |
| Landscape | res-36-1080x1920-landscape-menu.png | 1920x1080 home laid out correctly |

### Widgets (short look, as asked)

Home-screen widgets are HSPS packages per **resolution family**: each manifest says `<family>qhd_tch</family>`
(the 808 ships only that family), with a compiled Xuikon layout per widget (`private/200159c0/install/
<widget>/xuikon/00/<widget>.o0000`, binary: string table + typed property values: width/height/left/top,
font-size, font-family "Nokia Sans S60"). So the system does have a per-resolution mechanism (HSPS picks the family
for the screen), but this firmware only carries qhd_tch. In practice at 1.5x/3x the widget boxes scale with our
hook and the fonts do not, which suggests box sizes in Xuikon's layout-derived unit and font sizes in px
[inferred; the Xuikon source (sf.mw.homescreen) is not on disk, the binary property encoding not decoded].
Cheapest routes if wanted: decode the .o0000 property encoding and scale px values (a ROFS edit per widget), or
find the unit/px conversion in the Xuikon DLLs.

## Recipe (Pixel 3a 3x, 1080x1920)

```
python3 tools/res808/gen.py res30 3 0                    # writes the overlay (needs the extracted 808 firmware)
python3 -c "import sys; sys.path.insert(0,'tools'); import device; device.link_firmware(device.load('nokia-808-res30'))"
SYBORG_DEVICE=nokia-808-res30 src/khr/build.sh
src/gcebe/build.sh --device nokia-808-res30             # (rewrites the comment of models/.../composition/gcebe-patches.txt: git checkout it)
python3 tools/device.py build nokia-808-res30
SYBORG_DEVICE=nokia-808-res30 python3 tools/sydb/sydb.py --session build/sydb-res808x3 start --seed build/seeds/nokia-808-rm807 --no-wait
```
Patch set (all absolute addresses of firmware 113.010.1508): Wsini screen modes; 36 LayoutPack sizes; the scaler at
0x80310000 + two hooks in AknLayout2scalable.dll; the two FBSERV pile constants. For the hosted kernel on the phone
the same ROM changes apply; the board side is the screen size.

## Experiment 5 (2026-11-28): virtual keyboard height, Avkon fonts, widget fonts

### Virtual keyboard [verified]

The keyboard at 1.5x and 3x was full width but ~360 px tall. It is not Avkon: Belle's QWERTY/ITU-T keyboard is
Qt Quick 1.0 in `sys/bin/qmltouchinput.dll` (459 KB, ROFS1; loaded by peninputqmllayout.dll), its QML compiled in as
Qt resources (some zlib-compressed). `KeypadContainer` hard-codes the height: `maxPtKeyboardHeight :
vietnameseHeight ? 377 : 312`, `maxLsKeyboardHeight : vietnameseHeight ? 236 : 190`, candidate pane `? 45 : 0`
(312 + 48 = the 360 px seen). Key rectangles are on a design grid (`buttonGroup.gridSize` 360x312, landscape
640x190) that ButtonGroup (C++) maps onto the container, so x followed the screen width and y did not.

Fix (H-808-res-vkb): gen.py unpacks the DLL (tools/e32load.py), replaces those numbers by the factor in that one
QML resource, recompresses it into the same slot (Qt resource header: BE length, BE uncompressed size, zlib), writes
an uncompressed E32 image (iCompressionType 0, iUncompressedSize = body, header CRC recomputed) into the device's
build dir (`res/qmltouchinput.dll`, firmware-derived: never committed) and adds a `[[rom.rofs_replace]]` for it.
Result at 3x (res-40-1080x1920-vkb-fixed.png): keys 3x tall, grid correct. Left: the key labels stay at their
1x font size and the word-suggestion bar is still 45 px tall inside its 135 px slot (its own component).
Label font: ButtonGroup's C++ uses a default `QFont()` (the DLL imports no setPixelSize/setPointSize); the Avkon font
table patch below did not change it, so Qt's default font here is not taken from those metrics [inferred].

Trap hit: in a firmware overlay a list of tables replaces the parent's list, so the overlay's one
`[[rom.rofs_replace]]` dropped the model's six H-khr EGL/VG/GLES replacements: GOOM, alfredserver and
AknIconServer panicked KERN-EXEC 0 at 4 s. gen.py now repeats the model's entries (regression test
`test_overlay_keeps_model_rofs_replace`).

### Avkon fonts all at once [verified]

The layout packs reference one CDL_Font instance, `CdlFontInst_qhd_touch` (Foundation source
aknlayout2/generated/Qhd_touch_akn_app/Cdlfontinst_qhd_touch.cpp; the 808's table equals it): `metricsArray`, 50
records `{font id, category, height px, weight, posture, flag}` at 0x817fe8cc in 10283389.dll, and the logical fonts
(EAknLogicalFontPrimaryFont 29 px, Secondary 26, Title 33, PrimarySmall 22, Digital 29) map to its last six. All 50
heights x factor (H-808-res-fonts). At 3x: the screensaver clock is now 3x (res-45); menu/settings titles unchanged
(their layout text lines carry encoded font heights the scaler already handles: no double scaling).

### Widget fonts (Xuikon) [verified: code path; not patched]

Home-screen widgets are Xuikon (xn3layoutengine.dll, ROFS). Every font it creates goes through one function,
**export 219** (code +0x1d99e), with the size in **pixels** (`param_2`, kept at `[sp,#0x24]`): named fonts ("Nokia
Sans S60") convert it with the screen device's PixelsToTwips and call `AknFontAccess::GetFont/GetClosestFont`
(twips); logical names build an encoded font id with the px height in bits 21..30 for
`AknLayoutUtils::FontFromId`. So one x3 of `param_2` scales every widget font. The two read sites (+0x1d9de,
+0x1da08) have no room for an in-place multiply (4-6 bytes short) and the function's literal pool has no padding for
a `ldr r2,[pc]; blx r2` trampoline into the ROM gap. Routes: (a) since gen.py already rewrites ROFS DLLs as
uncompressed images, append a small code section/literal (needs relocation-aware rewriting), or (b) make the
FontFromId/GetFont callers' px scale in AknFontAccess::DoGetFont (avkon.dll), which only Xuikon calls in this ROM
(classicui source: no other callers) [inferred for the 808 build]. Estimate: half a day for (b).

## Is system-wide scaling possible (as in modern UI shells)? (2026-11-28, for later)

Short answer: **no native mechanism**. Symbian has no density-independent unit the whole UI is expressed in. Each
toolkit stores device pixels:
- Avkon: pixel values compiled into per-resolution layout packs (Nokia supported a new screen by shipping a new
  pack, never by scaling);
- Qt 4.7 / Qt Quick 1.0: plain px (a global scale factor, QT_SCALE_FACTOR, only came with Qt 5);
- Xuikon home-screen widgets: px in their compiled layouts (per resolution family, only `qhd_tch` shipped);
- Java, Flash, games and apps drawing with CWindowGc: their own px numbers.

What is reachable is **near-universal with one hook per toolkit**:
- Avkon (done): the layout-decoder scaler + the font metrics table: chrome and every app using standard controls.
- Qt (not tried, ~1 day): render QML/QGraphicsView scenes at 1x behind a xN view transform, once in Qt's
  declarative view (or per component, as qmltouchinput.dll's keyboard). This scales everything consistently,
  including what number patching cannot: the keyboard's 9-slice frame borders/gradients (the "relief" stays 1x thin
  with the height patch [inferred: fixed px borders in ButtonGroup's C++]), margins, fonts. Taps map back through
  the view. Risk: components caching 1x pixmaps would look soft.
- Xuikon widgets: the single font function (xn3layoutengine.dll export 219, above) plus whatever px their box
  layouts use.

No common point exists for apps with their own pixel numbers (third-party, games, Java, Flash). For those the only
universal answer is the modern shells' legacy-app path: render 360x640 and upscale on the GPU (plan option A), uniform
and correct but not more detailed. Realistic ceiling: a **hybrid**, native xN for Avkon/Qt/widgets through the hooks
and GPU upscaling for the rest (ideally chosen per app). Decision deferred.

## Plan: one scaling point per toolkit, the way Nokia would have done it (2026-11-28)

What Nokia would have done with the source (they never shipped a Symbian screen above 360x640; Qt 5.0 dropped
Symbian and Qt's `devicePixelRatio` only came in Qt 5.6): a new Avkon layout pack per resolution from the layout
compiler (skins and icons are SVG, fonts outline: drawn fresh at the new size), Qt widget apps following Avkon through
`QS60Style`, and hard-coded QML numbers fixed per app in source.

Facts from the 808 ROM [verified]:
- wsini: `RENDERSTAGES sssrenderstage alf compositor platformcompositor`. Avkon is not a CPU framebuffer: window
  draw commands go through the alf render stage to alfredserver and are replayed with OpenVG
  (`huirenderpluginvg.dll`) on the GPU. Fonts and SVG icons are rasterised on the CPU at the size the layout asks.
- Qt is 4.8.1 (`QtCore.dll`). 105 ROM modules import QtGui, 73 import QtDeclarative (camera, gallery `glx.exe`, car
  mode, peninputserver/keyboard, smartshare, NFC...), sources of most never published.

Why not Qt 5: no Symbian platform plugin exists; Qt 5 is binary-incompatible (every Qt module and app rebuilt, sources
missing); QML 1 -> QtQuick 2 and Nokia's `com.nokia.symbian 1.1` components and `xq*` plugins have no QtQuick 2
versions; and for apps without @3x images Qt 5's high-DPI equals Qt 4 + a x3 view transform anyway.

The plan:
| toolkit | scaling point | state |
|---|---|---|
| Avkon (+ Qt widgets through QS60Style) | layout-decoder scaler + font table (H-808-res-layoutscale, -fonts) | done |
| QML (Qt Quick 1) | x3 transform on `QDeclarativeView` (QtDeclarative.dll), root item at view size / 3, plus the screen size QML sees | this section |
| Xuikon widgets | the font function, xn3layoutengine.dll export 219 | this section |
| legacy apps with own px | x3 transform where alf replays an app's commands, or upscaling in the host GL server | later |

### QML at native density: done (2026-11-29) [verified in QEMU, res30 and res15]

`tools/res808/qmlscale.s` (ROM gap 0x80310100) + patched copies of `QtDeclarative.dll` and
`symbianplugin_1_1_3.dll` (gen.py writes them into the build dir; `rofs_replace`, never committed); H-808-res-qml in
docs/hacks.md. Ghidra over the ROFS images (exports named from the S^3 SDK's Qt 4.7.2 `.dso`s, ordinal-compatible
with the ROM's Qt 4.8.1).

How it works, per `QDeclarativeView` in `SizeRootObjectToView` mode with a `QDeclarativeItem` root (Qt 5's
devicePixelRatio, done once in Qt instead of per app):
- `QDeclarativeViewPrivate::updateSize` reads the view size through two private copies of the inline
  `QWidget::width()/height()` (only it calls them): they return size / K, so the root gets the 808's logical size
  (360x614 under the status pane at 3x); the width query also sets the view's transform `scale(K, K)` and the scene
  rect (0, 0, size / K);
- the end of `QDeclarativeView::resizeEvent` sets the same transform before `QGraphicsView::resizeEvent`;
- `sizeHint` returns the root x K; `setRootObject` keeps the view's own size instead of resizing it to the root;
- the Qt Quick Components' `screen` (it reads `CWsScreenDevice::GetScreenModeSizeAndRotation`) reports the pixel
  size / K with the twips kept, so the dpi is the 808's (186) and the components pick their 808 style parameters
  (`640_360_*.params`) instead of the fallback scaled by `scaleFactor`, which made them 3x on their own; two
  component heights the plugin reads from Avkon layouts (already x K by H-808-res-layoutscale) are divided back.
- QtGui functions QtDeclarative does not import (`QGraphicsView::setTransform`) are found from one it does
  (`QGraphicsView::resizeEvent`'s import word + the fixed distance between the two QtGui exports); QtDeclarative's
  code base comes from the return address (code bases are page-aligned, so `lr - offset` tells two callers apart).

Results (screenshots/q-r30-strip.png, q-r15-strip.png, against the stock 808 in q-16/q-17/q-28):
- Car mode and Share/DLNA (smartshare) are laid out exactly as on the stock 808 and drawn at 3x (and 1.5x); text,
  rounded frames and gradients come out sharp at panel resolution (Qt draws vector content through the transform),
  bitmaps are upscaled; landscape (640x360 logical over 1920x1080) and taps (mapped through the view) work.
- The components (toolbar, info banner, busy indicator) are 808-sized inside the scaled view, not scaled twice.
- The virtual keyboard was first left out (its process skipped, its heights scaled by number) because it went
  invisible under the transform; the cause and the fix are in the next section.
- Not covered: Gallery (glx.exe) builds its view through the app booster with an OpenGL viewport and never takes
  these paths (its grid is unchanged); views in `SizeViewToRootObject` mode; Camera dies with KERN-EXEC 3 on the
  stock 808 too (no camera here).
- Once: smartshare exited (-1003) right after start in one run (right after dlnaappbooster -11s); every other launch
  in res30 and res15 was fine.

Bugs met on the way (each has a regression test in tests/res808_layoutscale_test.py):
1. keyboard shrank to nothing (above): its process skipped;
2. smartshare at 1/3 width: `show()` and `setRootObject` sized the view to the root's logical width (its root says
   `width: screen.width`); then, with the root x K, a 3x too tall root (its height is a native 1842 from its C++):
   `setRootObject` keeps the view's size for a transformed view;
3. smartshare black: its resize events all came before its root, so no transform and a native scene rect (the view
   showed the middle of a 3x scene): the width query in `updateSize` sets transform and scene rect too;
4. home screen KERN-EXEC 3 (widget experiment below): the trampoline went into an export that no ROM module
   imports, but another export at the same address (a C1/C2 constructor alias) is imported.

Home-screen widgets (Xuikon), tried at the code level and dropped (H-808-res-widgetpx; superseded by H-808-res-xnlayout below):
- font sizes only (export 219, the function every widget font goes through): text larger than its 1x px boxes
  (shortcut labels clipped, clock digits gone);
- every px value (the px/number case of Xuikon's vertical and horizontal unit conversions, 0x126a8 / 0x127e0,
  `__aeabi_d2iz` -> x K; code removed since): text right (clock digits as on the stock 808), but the widget slots grew x K twice
  (one oversized clock box): the home screen passes some sizes it took from Avkon's (scaled) layout as px. A fix
  would separate those (find where the home screen writes px into the widget DOM). 'u' units already follow Avkon's
  layout, cm/mm/in/pt/pc the twips (the real panel size).

### Keyboard and home-screen widgets at native density: done (2026-11-29) [verified in QEMU, res30 and res15]

Keyboard (H-808-res-vkb, now under the transform; the peninputserver skip and the height numbers are gone):
- Its QML root is a full-screen canvas (`InputCanvas`, 360x640 logical; the keypad slides in at the bottom). Why
  it was invisible: inputlib.dll export 597 sets the keyboard window's shape (`RWindowBase::SetShape`) from the
  `sceneBoundingRect` of every visible item, i.e. logical px, so the window showed a 1/K slice where the 3x keyboard
  is not drawn (the view itself was 1080x1920 and its root 360x640, read with gdb at the resize hook). Fix: the
  call that appends each rect to the shape list (export 597 +0xd16) goes to qmlscale.s `shape`, which multiplies
  the QRectF by K (`__aeabi_fmul`) when the view is a transformed QDeclarativeView (same test as the resize hook).
- `keyboardHeight` (KeypadContainer `logicalVkbHeight`, "used for application layout size calculation") is read by
  qmltouchinput's C++ (vkbHeightChanged slot) and published in P&S KPSUidAknFep 0x100056de key 5; apps shrink their
  area by it, so it must be native: x K in the QML.
- `touchInputSettings.screenDimensions()` (landscapeMode, preview panes) is already logical (640x360 / 360x640 at
  res30, logged with a temporary console.log); dividing it by K made the landscape keyboard the portrait one
  (regression test).
- Result (k-12/k-13 vs the stock k-14/k-15): identical layout in portrait and landscape, key labels, relief and
  candidate bar at panel resolution, taps type the right letters, the editor shrinks above the keyboard.

Widgets (H-808-res-xnlayout): the compiled Xuikon layouts carry only the widgets' own numbers. Format: string table
(u16 count; u16 length + TCardinality + bytes), then property records `<u16 name> 03 <u32 count> <u8 CSS primitive
type> <value>`; px is CSS_PX (5) with an IEEE double, % (2) and numbers (1) relative, 'u' (0x1c) Avkon units. gen.py
scales the single px values of length properties (width/height/left/top/padding/margin/border/font-size...),
11623 values in 118 files (every widget, 9 languages), writes them into the build dir at their ROFS paths, and one
`[[rom.rofs_replace]] built_tree` entry (new in device.py) puts them over ROFS1/2. The home screen reads them from Z:
(the seed's C: only names Z: paths), so no fresh phone is needed. Result (w-01/w-06 vs the stock w-09): flip clock,
date, shortcut labels and the calendar widget as on the stock 808; the calendar header's date fades out a few px
earlier than on stock.

Page dots (H-808-res-hsdots): not in any layout file. Found by breaking on ws32's `CWindowGc::BitBltMasked` only for
targets in the dots' band (y 1650..1745) during a rotation: the blit came from aknskins.dll, called from
xn3layoutengine.dll +0x2a4e1, `AknsDrawUtils::DrawFrame` in CXnBackgroundManager's draw with the rect at +0x9c and a
skin item chosen by page count and current page (+0x94). That rect is set in its size-change handler (+0x2a584) from
hard-coded px: x = width/2 - 70, y = (rect bottom - the toolbar's Avkon layout height) - 15, size 140 x 15. The
instructions there cannot hold 420 (Thumb imm8), so the sequence at +0x2a61a calls qmlscale.s `xndots` (through a
trampoline in unused export 140, the slot the removed widgetpx experiment used) which stores the rect x K. Result
(w-13/w-15/w-16): the dots at the stock 808's size and place in portrait and landscape, at 3x and 1.5x.

The assembled scaler and helper are `[[rom.blobs]]` now (built into the build dir, romcompose `--blob`), not hex
lines in the patch files.

Where this leaves the "one scaling point per toolkit" plan: Avkon (+ Qt widgets) native, Qt Quick native for views
of the usual kind (the keyboard included), Xuikon widgets native through their layout data, legacy apps still need
GPU upscaling.
