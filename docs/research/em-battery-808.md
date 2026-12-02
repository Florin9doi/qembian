# Battery and charger over ISI on the 808: the EM server (0x17) as saemservice reads it; SA vibra (1C 67)

Task `pixel-vibra-battery` (objective pixel-phone), 2026-11-29. Device nokia-808-rm807, firmware
RM-807/113.010.1508/04.01+C00.01. Static reading of `saemservice.dll` (XIP 0x80f2d080) and `savibraservice.dll`
(0x80f381c0) in Ghidra (`python3 tools/recovered/prep.py MODULE.dll`; the undiscovered state-machine handlers
0x80f2d6d6..0x80f2d9e6 and 0x80f2dd12 made Thumb functions with `tools/recovered/ghidra_thumb.py`), checked against an
isolated QEMU boot (`build/sydb-vibra`, serial log kept in `build/evidence/phone-services/`).
Scope: what the fake modem must send so that the 808 shows battery level and charger state. Marks: [V] read in code or
seen on the boot, [I] inferred. Offsets are whole-message offsets ([3] resource, [8] tid, [9] message id, data from [10]);
`isimessage` ord20/22 = 8/16-bit big-endian get, ord18 = sub-block search (type 1 = `id8 len8`).

**Correction (2026-11-29, recovered code src/recovered/saemservice/, emadaptation/):** type 2 below is
`KHWRMBatteryStatus` (0 ok, 1 low, 2 empty), not a charger state: sb 15 = 2 means *battery low* and 3 *battery empty*.
Charger presence is only visible through key 3 (charging status, 0 = not connected). The stopgap mapping in section 5
(sb 15 = 2 when plugged, 3 for "Not charging") therefore reports low/empty battery while charging; it should send
sb 15 = 1 unless the battery is low. The SA client of 17 0x10016 events is emadaptation.dll (HWRM power state plug-in).

## 1. Who talks to the EM server

| ISC channel | client | subscribes to 17 21 | requests |
|---|---|---|---|
| 35 | SA server (`saemservice.dll`, with the other SA services) | yes [V boot: subscribe list `... 17 21 ...`] | 17 0A, 17 0A, 17 08 at start-up [V] |
| 7 | NOKIATSY | yes [V: receives the indication] | 17 0A {02 00} after each indication (battery info for ETel) [V] |
| 52 | another client (not identified) | yes [V] | - |

## 2. saemservice's start-up state machine (`F_80f2d9e6`, state at obj+0x10) [V]

| state | on | does | parses |
|---|---|---|---|
| 1 | SA event 0x10015/0x30000001 (start) | sends 17 0A {02 FF} | - |
| 2 | 17 0B | type 1 (battery bars) from sb 16; sends 17 0A {01 FF} | `[10] == 1` (OK), `[11] != 0` (nsb), sb 16 from offset 12 |
| 3 | 17 0B | type 2 (charger) from sb 15; sends 17 08 {03 FF} | sb 15 from offset 12 |
| 4 | 17 09 | type 3 (charging status) from sb 13, then sb 14 if nsb == 2 or sb 13 is missing | sb 13 / sb 14 from offset 12 |
| 5 | 17 21 (indication) | re-reads all three types (`FUN_80f2d5b8`) and sends an SA event 0x10016/0x30000003 per changed type | section 3 |

Request layout (`FUN_80f2dab8`, `FUN_80f2dc50`): `[10]` = mask, `[11]` = 0xFF [V]. The core's mask handling
(`em_request`, one 4-byte sub-block per set bit in bit order: 0A bit 0 -> 15, bit 1 -> 16; 08 bit 0 -> 13, bit 1 -> 14;
docs/research/n95-isi-encoders.md 5) fits these masks [V boot].

## 3. Indication 17 21 (`FUN_80f2ddbe`) [V]

| offset | width | meaning |
|---|---|---|
| 0x0A..0x0B | u16 BE | flags: bit 3 (0x0008) = sub-blocks 15 and 16 present; bit 2 (0x0004) = 13 and 14 present; bit 5 (0x0020) without bit 3 = charger state 3 (no sub-block) |
| 0x0C..0x0F | 4 bytes | not read [V]; we send zeros [I: what a real modem puts there] |
| 0x10.. | sub-blocks `{id8, len8, b2, b3}` | searched by id from offset 16 |

Type 1 needs bit 3 + sb 16, type 2 bit 3 + sb 15 (or bit 5), type 3 bit 2 + sb 13 and/or 14. A type whose flag is
missing leaves with -1 inside a trap and is skipped. Types 1 and 3 are reported only when the value differs from the
cached one (obj+0x30, obj+0x40); type 2 is reported on every indication that carries it [V `FUN_80f2d584`].

## 4. Sub-block values

| sb | bytes | saemservice maps | P&S result seen (KPSUidHWRMPowerState 0x10205041) | mark |
|---|---|---|---|---|
| 16 | `16 04 07 bars` | `[2] == 7` and bars 1..7 -> bars; `[2] == 0` -> -1 (unknown); else KErrGeneral | key 1 = bars (2 at 2/7, 7 at 7/7); status-bar icon follows, "save energy" note at 2/7 | [V code, V boot] |
| 15 | `15 04 s 00` | 1 -> 0, 2 or 4 -> 1, 3 -> 2, else leave -2 | key 2 = the mapped value (0 unplugged, 1 plugged) | [V code, V boot]; names [I]: 1 not connected, 2 charging, 3 connected not charging |
| 13 | `13 04 c 00` | 0/1 -> 2, 2 -> 1, 3 -> 3, 4 -> 4, 5 -> -1, 6 -> 5 (HWRM charging status: 1 charging, 2 not charging, 3 almost complete, 4 complete, -1 error, 5 continued) | key 3 = the mapped value; 1 -> "Charging" note, 4 -> "Charging complete" note | [V code, V boot] |
| 14 | `14 04 t 00` | `[2]` 1, 5 or 7 -> charging status 0 (not connected), overriding sb 13 | key 3 = 0 when unplugged | [V code, V boot]; meaning of 1/5/7 [I] |

## 5. What the fake modem does with it (`syborg_modem_core.c`, hook `power_supply`)

Host values (capacity %, charger online, status) -> sub-blocks [I: our mapping, V: the 808's reaction]:
- 16: bars = 1 + (capacity * 6 + 50) / 100, clamped (0 % = 1 bar, 100 % = 7).
- 15: unplugged 1; plugged 2, or 3 when the battery says "Not charging"/"Discharging"; "Full" stays 2.
- 13: unplugged 1 (with 14 = 1); "Charging" or unknown 2; "Full" 4; "Not charging"/"Discharging" 1.
- 14: 1 unplugged, 0 plugged.
- Unknown values (capacity -1, charger -1) take the reply table's (hack H-em: 7/7 bars, charger 1, 13 {01}, 14 {00});
  no host values at all = exactly the old replies.
- Replies 17 0A / 17 08 carry the host values; an indication `00 0C 00 00 00 00 13.. 14.. 15.. 16..` goes to every
  channel subscribed to 17 21 when any of the four differs from what the phone was last told (reply or indication).

## 6. SA vibra: 1C 67 -> 1C 68 (`savibraservice.dll`) [V]

HWRM vibra goes through the SA server, not haptics: `FUN_80f38c38` builds `1C 67 {40, intensity, cmd}` (16-byte
message): `[10]` = 0x40, `[11]` = the first byte of the client's 4-byte argument for start (the HWRM intensity, a TInt:
its low byte, -100..100 [I]), 0 otherwise; `[12]` = 3 start (vibra was off), 1 new intensity while running, 4 stop (corrected from the recovered savibraservice, src/recovered/savibraservice/README.md)
(`FUN_80f38c06`). The reply 1C 68 is read at `[10]` only (`FUN_80f38b9e`): 0 = OK, 1 = KErrNotSupported (-5), other =
error. No duration: the HWRM server times the vibration and sends the stop. Unanswered before (the S60 5th phones'
logs show `no reply for resource 1c msg 67` every 30 s: c6, 5800, 5230, n97, n79); the 808 sent none in the boots seen.
The core now answers `1C 68 {00 00}` (a table line for 1C 67 takes precedence) and passes the command to the vibra hook.

## 7. [inferred] list

- Bytes 0x0C..0x0F of 17 21 (zeros) and the names of sb 15 / 14 values.
- That "Full" should keep sb 15 = 2: the phone shows "Charging complete" from sb 13 = 4 either way [V], the icon
  animation at full was not checked.
- Client of channel 52; what NOKIATSY does with the bars (ETel battery info).
- 1C 67's intensity byte being the low byte of a TInt -100..100.
