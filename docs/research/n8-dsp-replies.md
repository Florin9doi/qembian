# N8 ISASW: DSP requests and the AUDIO server's 0B 5E reply (mock-level)

Scope: which of ISASW's requests to the fake DSP (PhoNet device 0x7c) the AUDIO server's start-up needs, and
where the 0x55 in its `0B 5E` reply comes from. Budget-limited research (Ghidra on `isasw_c6300400.bin`, VA
0xc6300400 = file offset 0; evidence log `build/sydb-n8real/modem/access.log`). Claims marked [verified] (read
in the code or the log) or [inferred].

## Main finding: 0B 5E "00 55" is a success reply, 0x55 is filler

Log (line 5835-5837):

    APE->CMT res=0b tid=03 id=5d robj=00 sobj=24: ... 03 5d 06 01 00 00 00 00
    CMT->APE res=0b tid=03 id=5e robj=24 sobj=2b: ... 03 5e 00 55

- The AUDIO server's ISI dispatcher is `FUN_c631661e` (audio.c), keyed on `resource << 8 | id`
  (constants 0xb00 / 0xb0b / 0xb19 / 0xb2e / 0xb74 at 0xc63166cc..dc); key 0x0b5d (= 0xb2e + 0x2f, compare at
  0xc6316756) goes to 0xc6316da2, which calls the handler `FUN_c6315d3c` [verified].
- `FUN_c6315d3c(msg)` (msg = from the transaction byte on): checks `msg[2] == 0x06` (else status 2),
  `msg[3] == 0x01` (else 3), `msg[4..5]` BE in {0x0000, 0x0026} (else 4); then status =
  `FUN_c6315c4c(value)`. It allocates a **4-byte** reply buffer and fills only `tid, 0x5e, status`; byte 3 is
  never written [verified]. The 0x55 is the buffer's fill (ISI filler) [inferred, strongly: ISASW replies
  elsewhere end in `55 55`, e.g. 31/31 `... 00 55 55`, d9/40 `... 04 55 55 00`].
- `FUN_c6315c4c` returns `FUN_c6315c1e() == 0`, and `FUN_c6315c1e` returns `FUN_c63429fc(...) == 0` (an OS
  service call). So status 0x00 = that call succeeded [verified chain; inferred that FUN_c63429fc == 0 is OK].
  Value 0 additionally clears a "0x26" mode, sets the module's flag +0x18 = 1 and, back in the dispatcher,
  `FUN_c6315bfe` runs once that flag is 1 [verified flow, meaning inferred].

Conclusion: the request was accepted (status 0x00); **the phone is not waiting because of 0B 5E**. The 0x55 does
not point at a missing DSP answer. Look for the phone's next unanswered request after 4.823 s (the F3 30 at
4.823 is answered by our 58-byte 31; next are the inline E6 1B at 5.948 / 6.264, unanswered).

## The DSP requests seen (who sends them, layout)

Message buffer convention (ISASW builds messages from the transaction byte): `b[0]` = transaction, `b[1]` = id,
`b[2..]` = data; the frame adds media/devs/resource/length/objects in front, so frame offset = b-offset + 8.
All are sent with `FUN_c63d941e(handle, ..., resource, buf)` (plain send) [verified].

| Request (frame) | Sender | Layout | Response handled? |
|---|---|---|---|
| F3 1D, obj 0x19, `00 01 00 XX 00 08 00 YY 00 00` | acc_hal.c (accessory HAL), builders 0xc6301cbc / 0xc6301d40 and siblings; send only if `[0xc630205c]+4 != 0` (DSP present) [verified] | [10..11] n of sub-blocks = 1; [12..13] sub-block id XX (0x0b/0x0c/0x0d/0x0e/0x5a/0x5b); [14..15] sub-block length 8; [16..17] value YY (accessory state: e.g. 0/3 from the caller's 0/1 argument for XX 0x0d) ; [18..19] 0 [verified layout, inferred meaning] | No response parser found in budget; builders return right after the send (no wait state set) [verified for 0xc6301cbc/0xc6301d40]. Likely a "set accessory audio routing" notification [inferred] |
| F3 1B, obj 0x2b, `00 01 00 04 00 08 0c 18 00 00` and 180-byte form | audio_control.c, 0xc6309650 (loop over sub-blocks, count in [11]) [verified] | [10..11] n sub-blocks; then sub-blocks `id(2) len(2) data` [verified for the builder] | Not found in budget [inferred: fire-and-forget configuration, same style as F3 1D] |
| inline F3 64 (obj 0x2b), E6 03/10/1B, F0 0E/13, F2 0C, FD 05/06, ED 5A | various | header only + up to 4 bytes | not examined |

The AUDIO server takes its DSP handle with `FUN_c63d3a5c(0xF3)` ("pDSPServer", audio.c 0xc63159e2), next to
handles for resources 0x1C and 0x17 [verified].

## Proposed fake-DSP lines

None is required by the evidence for the 0B 5D/5E path. If an experiment wants answers to the configuration
messages, the cheapest guesses (id + 1, transaction echoed, sub-block count echoed, status 0) are:

    # [inferred] F3 1D accessory routing set: echo n-of-sub-blocks, then status OK
    dspreply 0xf3 0x1d 0x1e echo=2 00 00
    # [inferred] F3 1B audio configuration
    dspreply 0xf3 0x1b 0x1c echo=2 00 00

Caution: the N95 experiment ("dsp answer", id+1 status 0 for everything) showed the MCU rejecting unknown
replies with `f0 01 <id>`; check for f0 01 after adding these and drop any that draw it.

## Not done (budget)

- The F3 1E / F3 1C receive paths (no `cmp #0x1e` in acc_hal/audio_control that matched a resource-F3
  dispatcher within the budget).
- The E6 1B inline request (repeated at 5.948 s and 6.264 s, i.e. after the phone's 0B 5D; a retry suggests a
  waited-for answer) is the best next target [inferred].
