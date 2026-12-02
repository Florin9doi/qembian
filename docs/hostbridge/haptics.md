# Host-bridge service `haptics` (HWRM vibra + haptics, 2026-11-29)

Guests: our `vibraadaptation.dll` (HWRM vibra plug-in, ECom 0x10205028 "HWRMVibra", implementation 0x10204CB4) and
`hapticsadaptation.dll` (the haptics server's plug-in, ECom 0x2001CBE4, implementation 0x2001CB6E), both in
src/adaptation/hwrmbridge, each with its own channel. Daemon: tools/hostbridge/services/haptics.py. Contracts:
src/recovered/vibraadaptation/README.md, src/recovered/hapticsadaptation/README.md, docs/research/haptics-isi-808.md.

Op = HWRM command id, payload = HWRM's data as it came. One answer per command, none after CancelCommandL; vibra leaves
only on ids outside 2001..2004 (KErrGeneral), haptics on ids other than 3001 (KErrNotSupported). Unlike the 808's
savibraservice, a failed start or stop is answered (with the error) and nothing panics.

| op | command | payload | daemon |
|---|---|---|---|
| 2001 | StartVibra | i32 intensity -100..100 | rumble at abs/100 until 2003 (HWRM times it; capped at 30 s on the host); 0 = stop |
| 2002 | StartVibraWithDefaultSettings | - | rumble at full strength until 2003 [I: the default] |
| 2003 | StopVibra | - | stop (KErrNone when off) |
| 2004 | PulseVibra | u32 durationMs, s8 intensity (8 bytes) | one timed rumble; duration >= 65536 -> KErrArgument |
| 3001 | haptics vibe packet | u16 LE opcode + fields (haptics-isi-808.md 2) | reply payload = the reply packet |

3001 replies (the packetizer decodes them; an OK must never come without a decodable packet, so the plug-in turns an
OK with fewer than 3 bytes into KErrGeneral): `{u16 opcode, s8 status 0, values}`: 0x12 open -> u32 handle 1; 0x1C/0x1D
and 0x04/0x05 -> u32 effect handle (a counter); 0x17 -> u32 0; 0x1B -> s8 0; 0x09/0x11 queries -> 4 zero bytes, type,
length, value (int32 1, bool 1, string empty [I: values the server accepted from the stopgap]); 0x13, 0x07, 0x08,
0x10, 0x16, 0x18, 0x19, 0x1A, 0x1E, 0x1F, 0x20 -> status only. Another opcode -> KErrNotSupported, no packet (the server
fails the request without decoding). Motor: 0x1C-0x1F duration [6..9] and magnitude [10..13] (0..10000); 0x04/0x05
(IVT, the 808's touch feedback) a 30 ms full pulse; 0x07/0x08 stop. The plug-in builds the response record for the
server: {Int32 1, Int32 error, Int32 packet length, the packet as a stream descriptor}, <= 128 bytes.

At construction the haptics plug-in reports PluginEnabled(Any) and PluginEnabled(Device) as the 808's does.

Host side (real mode): evdev FF_RUMBLE on the device named `HOST_HAPTICS` (or a path; looked up by EVIOCGNAME in
`HOST_INPUT_DIR`, default /dev/input; the daemon needs it read-write), one effect re-uploaded per play (struct
ff_effect of the daemon's own ABI: 48 bytes on aarch64). Missing: only logged. Fake mode: calls recorded
(`haptics: op=vibra-start strength=0.6 ms=0`, `op=ivt-05 ...`). Tests: tests/hostbridge_hwrm_test.py; guest:
src/n95apps/hwrmbtest (CHWRMVibra / CHWRMLight through HWRM).
