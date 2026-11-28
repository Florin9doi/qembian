# N8 ISASW: the self-test's current request to EM (st_current_cons_test)

Mock-level notes (2026-11-25, static reading in Ghidra only, no run). Image `build/n8-cmt/isasw_c6300400.bin`
(VA 0xc6300400 = offset 0). [V] = verified in code, [I] = inferred.

## 1. The message and who receives it

- st_current_cons_test (FUN_c63e60b8) builds `{0a, 11, 0e, 01}` and calls `FUN_c63d4a0e(0x17, 0xc680bd00, msg)` [V].
  FUN_c63d4a0e is the generic ISI send: arg 1 is the **ISI resource** (0x17), arg 2 the sender's object record
  (name at +0x10, used only for trace) [V]. It resolves the resource with `FUN_c63cf6ae(0x17)` (per-resource hook
  table at `*0xc63cf714`, else a name-service lookup `FUN_c63cf10c`); **if that returns 0 the message is freed and
  the send returns -6 (0xfffffffa) silently** [V], then `FUN_c63d48cc` writes the ISI header and queues it [V].
- So the receiver is the **EM server (em_srv.c, resource 0x17)**, message **0x11 = read ADC/measurement**, byte 2 =
  channel 0x0e, byte 3 = sample count 1 [V]. Message dispatcher of em_srv: **FUN_c632159c** (args ..., r3 = message,
  5th arg = `resource << 8 | msg id`) [V]. Case `0x170a + 7` = 0x1711 [V: constants 0xc6321664 = 0x170a]:
  - `st = FUN_c6323dc2(ch)` (calibration-state lookup; for ch 0x0e it gives 0) [V: FUN_c63276f0 only reads dev 1
    reg 9 for ch 1; FUN_c63276e0(0) = 0];
  - `v = FUN_c63235a6(ch, count)` (the measurement) [V];
  - reply `{tid, 0x12, status, 00, v as u32 BE}`; status = 2 if v == 0xffff8000, else 1 if st == 0, else 0 [V].
    It is sent back with `FUN_c63d9440` to the requester [V]. The self test then wants status 1 and v not in
    0x7ffd..0x7fff (0x7ffe = "current value not received", it re-sends once) [V].
- The em_srv trace call at the top of the handler, `FUN_c6320b60(0x250000, id)`, is **filtered** (FUN_c634c378 /
  FUN_c634c338 per-id enable) [V]: an empty trace does not prove EM never got the message [I].

## 2. How EM measures channel 0x0e (FUN_c63235a6)

Register fields are `(reg << 16) | mask`, reg >= 0x20 = CBUS device 2 (Gazoo's second half), as n8-hw.map [V].

1. If bit `ch` of the forced-value word `*0xc681252c` is set: return the stored short at +0xe0 + 2*ch (no hardware) [V].
2. Only if MTC state `*(*0xc63b8a20 + 5)` (FUN_c63b8800) is **4 or 5** and count != 0 the "coulomb counter" path runs
   [V]; in any other state it goes straight to step 4 (no wait at all) [V].
3. Measured path [V]:
   - save period `dev2 reg 0x0c [7:0]` (field 0x2c00ff); save `dev2 reg 0x0c bit 8` (field 0x2c0100) and set it to 1;
   - save `dev2 reg 0x03 bit 6` (field 0x230040);
   - event 0x17 (EM HAL irq event table at 0xc66b2c64: -0x78 = 0x230040, -0xf0 = 0x210040): FUN_c63f02b2(0x17) sets
     dev2 reg 3 bit 6 = 1, FUN_c63f028e(0x17) writes 0x0040 to **dev2 reg 1** (write-1-to-clear status) [V];
   - FUN_c63234dc(250): period = ceil(250/250) = 1 into dev2 reg 0x0c [7:0] (field 0x2c00ff), then **dev2 reg 0x0c
     bit 8 written 0 then 1** (restart the measurement) [V];
   - **250 x FUN_c632378c(1000)**: each a 1000 us hal_timer one-shot (FUN_c63d9960, hal_timer interrupt line
     **0x24**) whose callback FUN_c632359c posts OS signal 0x27, and the EM task waits for it (FUN_c63bf172(0x27))
     [V]. ~250 ms of sleeping inside the EM task, which handles no other message meanwhile [V];
   - then polls `dev2 reg 3 bit 6` (FUN_c63f02be(0x17)) up to 25 more 1 ms sleeps; never set -> returns 0x7ffe
     ("not received") [V]. The same bit was just written 1, so a plain register file reads it back as done
     immediately [V: probe stores dev 2 registers as written]; on the chip it is presumably the conversion-done
     flag [I];
   - restores period, the reg 3 bit if it was 0, and the 0x2c0100 bit [V].
4. Value: FUN_c632350e(0x0e) -> switch (table 0xc6323530) -> FUN_c63234b0: an ADC read of channel 5 (Retu ADC, reg 8,
   synchronous through FUN_c63efc8c: no wait) and **FUN_c6327704**: `raw = (s16) dev2 reg 0x0d`, period = dev2 reg
   0x0c [7:0] (0 -> 1); if -0x7fff < raw < 0x7fff: `v = -(raw / period * 0.80304 ...)` (double 0x3fe9b2f286bca1af,
   rounded via x10000) else v = 0x7fff [V]. Unit mA [I].

Hardware involved: CBUS dev 2 regs 0x01 (W1C status), 0x03 bit 6, 0x0c, 0x0d; Retu ADC ch 5; hal_timer line 0x24 [V].
No I2C, no DSP message, no ADC interrupt [V].

## 3. What the probe needs

With the probe's plain dev-2 register file the hardware side already answers: reg 0x0d = 0 gives v = 0 (accepted),
reg 3 bit 6 reads back 1 [V by reading the code; not run]. **No hardware stand-in is required for status 1.**
A realistic value is optional:

```
# dev 2 reg 0x0d: the Gazoo current measurement (signed raw; EM reports -(raw * 0.803) mA [I unit]); dev 2 reg 3 bit 6
# reads back as "measurement done" [V: em_srv FUN_c63235a6 polls the bit it set itself]
cbusreg 2 0x0d 0xff83      # -125 -> about +100 mA
```

So the missing reply is not a hardware wait. The candidates, in the order to check (gdb, hw breakpoints):

1. **Resource 0x17 not resolvable** when the self test sends: break at the return of `FUN_c63cf6ae` inside
   FUN_c63d4a0e (call at ~0xc63d4a2a; r0 == 0 -> message dropped, FUN_c63d4a0e returns -6) [V path, I that it
   happens]. Then EM had not registered its server yet (em boot not finished, or ENERGY_TASK 0x1d still blocked in its
   start-up).
2. **EM never dispatches it**: break at 0xc632159c (`*(sp+0x..)` 5th arg == 0x1711) and at 0xc63235a6 (r0 == 0x0e,
   r1 == 1).
3. **EM stuck in the 1 ms sleeps**: break at 0xc632359c (hal_timer callback). If it never hits, hal_timer line 0x24
   one-shots do not fire for this task (or signal 0x27 does not wake it) [I]; a pragmatic stand-in is to make the MTC
   state not 4/5 at that time (no sleep path) or set the forced-value bit: write bit 14 of `*0xc681252c` and a short at
   `0xc681252c + 0xe0 + 0x1c` (patch in RAM, [V layout]) so EM answers from its table at once.
4. Timing: even when everything works the reply takes >= 250 ms; the self test arms FUN_c63e14f4(400) [V] (unit
   ms [I]). If hal_timer sleeps run long under emulation the self test times out first (state 0xff) [I].

Addresses: st_current_cons_test 0xc63e60b8; ISI send FUN_c63d4a0e / FUN_c63d48cc; resource lookup FUN_c63cf6ae;
em_srv dispatcher FUN_c632159c; measurement FUN_c63235a6; current register read FUN_c6327704; CBUS field read/write
FUN_c63f0232 / FUN_c63f0154; EM HAL irq-event helpers FUN_c63f028e (W1C status) / 02a6 (clear) / 02b2 (set) /
02be (read); hal_timer one-shot FUN_c63d9960; ADC FUN_c63efc8c.
