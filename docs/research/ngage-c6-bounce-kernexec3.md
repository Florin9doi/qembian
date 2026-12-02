# N-Gage 1.30 on the C6-00: Bounce (Bounce3D.exe) KERN-EXEC 3 at start (2026-11-29)

Owner's phone `c6` (nokia-c6-00-rm612, 42.0.004), N-Gage 1.30.1541 installed from the inner `n-gage.sisx`
with the machine-UID conditions patched (0x20014DDD N97 -> 0x2002BF91 C6-00; `build/ngage/c6/`). The owner
reports the same KERN-EXEC 3 on a real C6-00. [V] = seen in the log, gdb or the firmware code; [I] = inferred.

## The crash

- [V] `Bounce3D.exe::Main` data abort, write to 0 (`FAR=0`, `FSR=0x805`), pc `ngibackbuffer.dll+0x6fc0`,
  r6 = 0x9600 words = a 320x240 RGB565 frame.
- [V] `ngibackbuffer.dll` FUN_+0x6df0 (present a frame): `dst = surfaceBuffer(+0xe4)->vfunc4()` (the buffer's
  data address), then copies the game's back buffer word by word into `dst`. It checks neither the status
  of the buffer wait nor `dst`.
- [V] `+0xe0` is a posting surface from `Z:\sys\bin\PostingSurfaceFactory.dll` (ordinal 1 factory);
  `+0xe4 = surface->vfunc0x24()` after `surface->vfunc0x20(status)` + `User::WaitForRequest`.
- [V] The surface is the display driver's posting (overlay) API (N95 map in
  `docs/devices/nokia-n95-8gb-rm320/nokia-d_display.md` 2.1, same numbers on the C6-00): ctl 15 create,
  16 capabilities, 17 buffer addresses (3 words), 18/19 post, 20 settings, 21 status, 22 cancel; requests
  0x2001 (stop) / 0x2002 (buffer free). `r_display` ord16 copies ctl 17's 3 words even when ctl 17 fails.

## Why it is NULL on qembian

- [V] Our `d_display` stand-in ignores ctl 15, 16, 17, 44, 45 (log `ignored 0`) and completes req 0x2002 at
  once: ctl 17 writes nothing, the buffer address stays 0 -> the copy writes to 0.

## The game's posting request (gdb at `RBusLogicalChannel::DoControl(15)`, caller PostingSurfaceFactory+0x19e4)

```
9 words  (source):      00001111 00000001 00000140 000000f0 01000004 00010001 00000000 00000001 000a0004
                        flags 0x1111, buffering 1, 320 x 240, format 0x01000004, ...
15 words (destination): 00000001 01e00050 01680000 01400000 00f00000 00000000 00000000 00640064
                        01400000 00f00000 00000001 00000000 00000000 00000000 00000000
                        -> 320x240 scaled into x 80..560, y 0..360 of the 640x360 landscape panel [I layout]
```

## What the C6-00's own d_display.ldd does with it (static, Ghidra)

- [V] ctl 15 (FUN_8012ba38): the flag checks pass for 0x1111; format 0x01000004 is accepted (4 = 2 bytes
  per pixel, FUN_8012b7d0); FUN_80133ebc passes; FUN_8012b880 (rectangles, scaling, 0xe1000 byte limit) not
  fully evaluated.
- [V] If ctl 15 failed, PostingSurfaceFactory leaves (FUN_795f1934 `User::Leave`), and ngibackbuffer gets no
  surface (no crash on this path). So on the real phone create most likely succeeded [I].
- [V] ctl 17 (FUN_8012c2d8): -2 unless `+0x17c` ("buffer ready"); address 0 with success when create flag
  0x2000 was set (not set here). `+0x17c = 1` is set together with completing req 0x2002 (FUN_8012c178),
  only when a free buffer exists. Req 0x2002 (FUN_8012c200 [I]) completes -18 at once without a session.
- [I] Open: where a real C6-00 still gets a 0 address. Candidates: req 0x2002 completed with an error
  (-18 / cancel -3) and ngibackbuffer ignoring it; the buffer table entry `+0x124 + 12*i` empty; or a
  different fault address on the real phone (ask the owner for the real crash's pc/module).

## Next steps

1. Implement the posting API in the d_display stand-in as the C6-00 driver does (create validation with its
   error codes, buffer table, req 0x2002, ctl 17 semantics). Then the emulator reproduces the real
   behaviour, and the failing branch shows itself.
2. Compare the N97's (RM-505, N-Gage's own target) d_display posting create with the C6-00's for this exact
   request (scaling 1.5x into 480x360, landscape rotation).
3. A real-phone crash log (pc, module) would tell which of the candidates it is.

## Why the posting path: N-Gage's per-phone hardware description

- [V] `ngibackbuffer` reads `/hardware/graphics/backbuffer/backbufferscaling` from N-Gage's device
  capabilities (runtime object 0x402; `ngidevicecapabilities.dll`, CenRep 0x20001079): non-zero = posting
  surface (hardware scaling), zero = DSA + `CDirectScreenBitmap` / `CFbsScreenDevice`.
- [V] The inner `n-gage.sisx` installs `c:\private\10202be9\20001079.cre` from one of ~30 machine-UID
  branches (N95 family, N82, N79, N97 0x20014DDD, 0x20023766, ...). With the UID patch our `c6` got the
  N97's: `backbufferscaling = 1`, `postingsurfacefullscreenwidth/height = 640 x 360`, display 0 640 x 360,
  `minimumupdateperiodus = 30000` (values read from the installed file).
- [I] An RP+ "N-Gage on all 9.4" patch most plausibly makes the phone pass as an N97 too, so a real C6-00
  runs the same posting path with the same description. The C6-00's own d_display.ldd implements posting
  (ctl 15..22, req 0x2001/0x2002, verified above), so the stand-in has to follow that driver.

## Result with the C6-00 driver's posting behaviour in the stand-in (2026-11-29)

`d_display.posting = 1` (C6-00 profile; `src/standins/d_display/posting_checks.h` + the posting block in
`d_display.cpp`; protocol in `docs/research/c6-posting-api.md`). On the owner's `c6`:
- [V] create from Bounce3D: src 320x240, format 0x01000001 (the first capture showed 0x01000004), flags 0x1111,
  dst 80,0 480x360 -> 0; frames posted; the PEGI splash, the main menu and a level render (1200+ frames), no panic.
- [V] one create returned -14 (KErrInUse): a second Bounce3D (started directly by us earlier) still held the
  session. The real driver does the same; the game went on.
- Conclusion: with the real driver's posting rules this game does not hit the NULL write. The real phone's
  KERN-EXEC 3 must come from a difference not modelled yet [I]: e.g. create refused on the phone (-14: another
  posting user such as a video/camera component; -40: the screen not landscape at that moment; -25 display off)
  and N-Gage's handling of that refusal, the hardware status (ctl 21), or a fault elsewhere. A crash log from the
  real phone (thread, pc, module) is the decisive input; with it the matching branch can be forced here.

## The owner's bundle: RP+ patch and trial patch (2026-11-29)

From "A (possibly) proper collection for N-Gage on S60v5_Update01.zip" (README by the Symbian World group, tested on
a C6-00):
- [V] `n-gageN97 for ALL s60v5.rmp`: for MACHINE_2002BF91 (C6-00) a search-and-replace in `sys\bin\hal.dll`
  `91BF0220 91BF0220` -> `DD4D0120 DD4D0120`, i.e. EModel + EMachineUid C6-00 -> N97 (the value-table pair at
  Hal.dll 0x8073831c). The README enables it only for the N-Gage install. So a real C6-00 installs the N97
  branch (the same `20001079.cre`: posting path) and runs with its own UID afterwards: the same state as our `c6`
  (SIS conditions edited instead of hal.dll).
- [V] `N-Gage.Patch_UnPatch_v1.30.1541_By_DeltaFoX.sis`: option 1 "Patch TS" replaces
  `E:\Resource\apps\playcommon.mbm` (752464 -> 750939 bytes; the "TRIAL" ribbon), option 2 "UnPatch TS" restores
  it. Installed on `c6` with option 1 only: the ribbon is gone, Bounce (which loads `BounceBVCrack.dll`) starts,
  posts and reaches its main menu, no panic.
- Open [I]: other parts of the bundle on the real phone (VirtualKey, VirtualKeyBoard: an overlay window drawn over
  the game; Rock'n'Scroll), the owner's exact install order, or real-hardware state the stand-in does not model.
