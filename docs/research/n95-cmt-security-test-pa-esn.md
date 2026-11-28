# N95 MCUSW: `ST_SECURITY_TEST` (0x5D), the secure-service handlers, and the `PA_ESN` dependency graph

Static research document — **revision 2**. Revision 1 contained an off-by-one-record error in the self-test
table and an over-stated `PA_ESN` magic claim; both are corrected here and marked as such (§10).

**Nothing was executed**: no emulator, firmware, probe, Phoenix/JAF binary or hardware operation. All
addresses were obtained by disassembling the RM-320 MCUSW extract and cross-checking the existing emulation
notes, which are treated as *leads*, not authority.

Companion: `n95-rapido-cert-storage.md` (flash-loader certificate paths — a different subsystem),
`n95-rapido-cert-storage-evidence.md` (raw excerpts), and the existing `n95-cmt-emulation.md` /
`n95-cmt-memory-read.md` / `n95-cmt-perm-data.md`.

Evidence classes: **VERIFIED STATIC**, **PRIOR OBSERVATION**, **INFERRED**, **UNKNOWN**.

## 0. Artifact

| Item | Value |
|---|---|
| file | `syborg-pg/build/n95-cmt/mcusw_f0100000.bin` |
| size / SHA-256 | 4 114 944 bytes / `549f076117af464d3e4130312e0b42f72ae626d7af894e910182b1c80d0cb204` |
| build | RM-320 (N95 8GB) MCUSW; firmware 35.0.001 per the emulation notes [PRIOR]; not re-derived here |
| architecture / mode | ARM, little-endian; **Thumb** throughout the code inspected (every function below decodes
  cleanly with `-M force-thumb`) |
| image base | `0xf0100000` (partition `MCUSW` at NOR `0x003E0000`; file offset = `VA − 0xf0100000`) |
| method | `objdump -D -b binary -m arm -M force-thumb --adjust-vma=0xf0100000`, plus a whole-image Thumb BL/BLX
  scan (136 563 call sites) for the direct call graph — which, as §3 shows, **cannot see service dispatch** |

## 1. Summary

1. The self-test record for id **0x5D** is `{fn, name, kind, id, len}` = `{0xF016502D, "ST_SECURITY_TEST",
   0x02, 0x5d, 0x0C}` at `0xF04B0C64`. The record for **0x5A** is `ST_PWR_KEY_TEST` →
   `0xF0164DEC`. [VERIFIED]
2. `0xF016502C` (`ST_SECURITY_TEST`) issues the 4-byte request **`06 1B 00 09`** — resource `0x1B` (security),
   message `0x09` — through the modem's message layer, waits for the reply, and accepts it only when
   `reply[1] == 0x1C` and `reply[2] == 1`. [VERIFIED]
3. That reply layout is exactly the one `FUN_f01a3f6c` builds — a 4-byte header `{tag, 0x1C, status}`,
   extended to 16 bytes only when the `PA_ESN` check failed (then `[3] = 1`, `[4..7] = 00 00 00 0C`, plus two
   big-endian values) — and `FUN_f01a3f6c` is the handler reached from the SEC dispatcher at `0xF01A125E`. The earlier
   emulation notes are therefore **consistent** with the binary: `ST_SECURITY_TEST` does exercise the
   SEC/`PA_ESN` path. The route is a *message*, not a function call, so a BL/BLX scan cannot show it.
   [VERIFIED for both ends; the dispatch path between them is INFERRED]
4. `FUN_f01a3f6c` runs two checks and reports their **conjunction** in the status byte: the status starts at
   1, is forced to 0 when `FUN_f01a32d2` → `FUN_f01e4506` (the `PA_ESN` secure call) fails, and forced to 0
   again when `FUN_f01a2a92` (per-phone security data) fails (`0xF01A3F9C` and `0xF01A3FDC..0xF01A3FE4`).
   [VERIFIED]
5. `FUN_f01e4506`'s visible part is a directory lookup plus marshalling; only the final `blx` goes through the
   per-chip secure gate (`0xF049C8C9`). The `0x3F67FCCB` magic is checked on the object designated by the
   *caller's* `+4` field (or the `"NPC"` lookup when that field is 0) — **not** on the `PA_ESN` entry itself.
   [VERIFIED; revision 1 overstated this]
6. Return codes of `FUN_f01e4506`: `-5` null argument, `-1` `PA_ESN` absent from the directory, `-3`
   "present but not provisioned/valid" (magic or companion check failed). `FUN_f01a32d2` accepts `-3`, or
   `1` with `*out == 1`. [VERIFIED]

## 2. The self-test table record for 0x5D  [VERIFIED]

**Record layout in this build.** 16-byte records, **function pointer first**:

```
u32 fn        ; Thumb entry (LSB set)
u32 name      ; pointer to the test name string
u8  kind      ; 0x02 for this group, 0x01 for others
u8  test_id
u16 zero
u32 subblock_len
```

The table around the security entry, word by word (so the alignment can be checked independently):

```
f04b0c54  f0164be9      <- fn   (entry 0xf0164be8)
f04b0c58  f04e62be      <- name
f04b0c5c  02210000      <- kind 0x02, id 0x21
f04b0c60  0000000c      <- len 0x0c
f04b0c64  f016502d      <- fn   (entry 0xf016502c)   *** ST_SECURITY_TEST ***
f04b0c68  f04e63bd      <- name  "ST_SECURITY_TEST"
f04b0c6c  025d0000      <- kind 0x02, id 0x5d
f04b0c70  0000000c      <- len 0x0c
f04b0c74  f0164ded      <- fn   (entry 0xf0164dec)   *** ST_PWR_KEY_TEST ***
f04b0c78  f04e63ad      <- name  "ST_PWR_KEY_TEST"
f04b0c7c  025a0000      <- kind 0x02, id 0x5a
f04b0c80  0000000a      <- len 0x0a
f04b0c84  f01646e1      <- fn   (next test)
```

Name strings (back to back, `ST_PWR_KEY_TEST` ends exactly where `ST_SECURITY_TEST` begins):

```
0xf04e63ad  "ST_PWR_KEY_TEST\0"
0xf04e63bd  "ST_SECURITY_TEST\0"
```

> **Correction (revision 1 error).** Revision 1 took the *name* word as the record start, so every name was
> paired with the following record's function. That made `0x5D` appear to point at `0xF0164DEC` (in fact
> `ST_PWR_KEY_TEST`) and produced a false "correction" of the earlier emulation notes. The pairing above is
> the correct one; the notes' original claim stands.

### 2.1 `0xF016502C` — the security test  [VERIFIED]

```
f016502c: push {r3,r4,r5,r6,r7,lr} ; r5 = out ; r6 = 0
f0165032: bl 0xf016068a                          ; precondition/state check
f0165036: if (r0 == 0) -> 0xf0165050             ; "no card/‑ not ready" branch -> build the request
f016503c: if (r0 == 1) -> 0xf0165088             ; reply-available branch
f0165040: if (r0 == 0xff) { trace; *out = 0x0d; done }

f0165050: trace(0xf0165238)                       ; builds the request
f0165056: r0 = 4 ; bl 0xf0127e4c                  ; allocate the 4-byte request
f016505e: r0 = 6   -> req[0] = 0x06
f0165062: r0 = 27  -> req[1] = 0x1B               ; resource 0x1B (security)
f0165066: r0 = 0   -> req[2] = 0x00
f016506a: r0 = 9   -> req[3] = 0x09               ; message 0x09
f016506e: r1 = pool(0xf016525c) ; r0 = 8 ; bl 0xf0125fbe   ; submit (8-byte descriptor)
f0165076: r0 = 1000 (125<<3) ; bl 0xf016069c      ; wait up to 1000
f016507e: r0 = 1 ; bl 0xf0160684                  ; arm/arm-retry
f0165084: r6 = 2 ; done

f0165088: trace(0xf0165260) ; bl 0xf016067e ; r4 = reply
f0165094: if (reply[1] != 0x1C) -> 0xf01650ac     ; sub-block length must be 0x1C (28)
f016509a: if (reply[2] != 0x01) -> 0xf01650ac     ; status byte must be 1
f01650a0: trace(0xf0165280) ; *out = 0            ; PASS
f01650ac: trace(0xf0165294) ; *out = r7 (=1)      ; FAIL
f01650b4: if (reply[3] == 0) -> 0xf01651b2        ; optional further parsing of the payload
f01650ba: r5 = reply+4 ; bl 0xf01606e2 …          ; payload walk (not resolved)
```

Result values written to the caller's byte: `0x0D` (`0xff` precondition case), `0` (pass), `1` (fail).

The `reply[3]` check at `0xF01650B4` closes the loop with the handler: `reply[3]` is `1` exactly in the branch
where `FUN_f01a3f6c` builds the **12-byte detail block** (i.e. when the `PA_ESN` check failed), and the test
then walks that block from `reply+4` (`0xF01650BA`). With `reply[3] == 0` the test skips the walk. So the
status byte the test accepts is the conjunction of both checks, and the extra payload is optional
diagnostics.

`0x1C` = 28 is exactly the length byte `FUN_f01a3f6c` writes at `arr[1]`, and `arr[2]` is that handler's
combined status (`1` = both checks passed). So the self-test consumes precisely the SEC reply.

## 3. Route from the self-test to the security handlers  [VERIFIED endpoints, INFERRED linking]

```
0xF016502C  (self-test id 0x5D)
   │ builds {06, 1B, 00, 09};  bl 0xF0125FBE (submit);  poll 0xF016069C / 0xF0160684
   ▼
[modem message router / server task for resource 0x1B]        <- not traced to the byte
   ▼
0xF01A125E → FUN_f01a3f6c                                     <- SEC handler (dispatcher region 0xF01A11xx)
   ├─ 0xF01A3F76 → FUN_f01a32d2 → 0xF01A32FA → FUN_f01e4506 → 0xF01E4528 → FUN_f01e40b2("PA_ESN")
   │                                                   └─────► blx 0xF049C8C9 (secure gate)
   └─ 0xF01A3FDC → FUN_f01a2a92 (per-phone security data)
   ▼
reply {tag, 0x1C, status} (+12-byte detail block iff the PA_ESN check failed)   <- FUN_f01a3f6c
   ▼
0xF01650A4  accept iff reply[1]==0x1C and reply[2]==1
```

**Methodological note.** A BL/BLX scan of the image shows *no* direct call from any of the `0x35`-server test
functions to `FUN_f01a3f6c`, `FUN_f01a32d2` or `FUN_f01e4506`. Revision 1 read that absence as "the self-test
does not use the `PA_ESN` path". That inference was wrong: the test reaches the handler through the message
layer (`0xF0125FBE` + poll), which a static call scan cannot see. Cross-service dependencies must be
established from the *message* (id + payload) and the reply layout, not from call graph alone.

## 4. `FUN_f01a32d2` — the `PA_ESN` gate  [VERIFIED]

```
f01a32d2: p8 = alloc(8) ; p4 = alloc(4) ; p8[1] = 0
f01a32f0: enter critical section
f01a32fa: r5 = FUN_f01e4506(p8, p4)
f01a3306: trace       (strings at 0xf01a3584)
f01a3318: if (r5 == -3) -> success
f01a331c: if (r5 != 1)  -> fail
f01a3320: if (*p4 != 1) -> fail
success: r6 = 1 ; fail: *out_status = r5, *out_value = *p4, r6 = 0
```

**Acceptance condition: `(ret == -3) || (ret == 1 && *p4 == 1)`.** Because `p8[1]` is zeroed before the call,
`FUN_f01e4506` takes its "caller field +4 == 0" branch, i.e. the `"NPC"` path (§5). [VERIFIED]

## 5. `FUN_f01e4506` — `PA_ESN` lookup, and what the magic actually applies to  [VERIFIED]

```
f01e4506: r4 = arg1 (out) ; r7 = arg0 ; sp -= 0x34
f01e450c: r3 = 0xd801a560 ; [r3+4] = 0xF049C8C9        ; per-call state + secure-gate selector
f01e4512: if (arg0 == 0 || arg1 == 0) return -5
f01e4524: r0 = "PA_ESN" ; *arg1 = 0 ; bl 0xf01e40b2    ; PA directory lookup  -> r5
f01e452e: if (r5 == 0)  return -1                      ; name absent
f01e4530: if (r5 == -2) return -1                      ; sentinel
f01e4534: r0 = word at `arg0+4`                                 ; *** caller-supplied object pointer ***
f01e4536: r7 = -3                                       ; default return
f01e4538: if (r0 == 0) { r0 = "NPC" ; blx 0xf010516c ; if (r0 == 0) return -3 }
f01e4546: if ([r0] != 0x3F67FCCB) return -3            ; magic on THAT object
f01e454e: … build request …  (sp+32 header, byte 14 = 0x11; three pointers; 0xd8004760; 0xf01e5bb2(0x3f))
f01e4590: blx [0xd801a560+4] = 0xF049C8C9              ; secure gate
f01e4592: if (r0 != 1) return r0 ; if (*arg1 != 1) return r0
f01e459c: FUN_f01e4492 ; FUN_f01e441e                  ; post-processing
```

**What is established, and what is not:**

- [VERIFIED] The `PA_ESN` lookup result (`r5`) is only tested for *presence* (`0`, `-2` ⇒ `-1`); it is **not**
  dereferenced for the magic. Its pointer is passed into the request that goes to the secure gate, so the
  `PA_ESN` blob itself is interpreted **outside** the visible firmware.
- [VERIFIED] The `0x3F67FCCB` comparison is applied to `r0`, which is either the word at `arg0+4` (a caller-supplied
  object) or, when that word is `0`, to whatever `blx 0xF010516C("NPC")` returns. In the `ST_SECURITY_TEST`
  path the word at `arg0+4` is zero, so the magic applies to the `"NPC"` object.
- [VERIFIED] `0xF010516C` is an **ARM→Thumb veneer** (`add ip,pc,#0x47 ; bx ip` → Thumb `0xF01051BA`), which
  loads the base from the RAM word at `0xD8000028` and jumps into the generic lookup at `0xF01051A6` →
  `0xF0105174`: walk 32-byte entries, `name` at `+0x14`, `0xFF` terminator, `strcmp` via `0xF010469C`;
  on a hit it returns **`base + word at entry+0`**. So `"NPC"` is resolved through a **second name directory
  whose base is `*(0xD8000028)`** — structurally identical to the `PA_*` directory but a *different table*
  (that one's base is `*(0xF01E41BC)`). It is not "the NPC PA entry" of the same directory (§5.1).
- [WITHDRAWN] Revision 1's claim that "both `PA_ESN` and `NPC` must begin with that magic" is not supported
  by this code and is removed.

### 5.0 Where the `"NPC"` object comes from  [VERIFIED chain]

```
0xF010516C : ARM veneer  -> Thumb 0xF01051BA
0xF01051BA : r1 = *(0xD8000028) ; b 0xF01051A6         ; base
0xF01051A6 : r4 = base ; bl 0xF0105174 ; on hit: return word[entry+0] + base
0xF0105174 : for (entry = base; entry[0x14] != 0xFF; entry += 0x20)
                 if (strcmp(name, entry+0x14) == 0) return entry
              return 0
0xF01051C0 : *(0xD8000028) = r0                        ; the setter
```

Setter provenance (single caller, `0xF0104B48` inside the function at `0xF0104B0C`):

```
0xF0104B10: r7 = 0x1000 ; bl 0xF0100A90            ; allocate 0x1000
0xF0104B2C: memcpy-ish(buf, arg1, 0x800)           ; blx 0xF010423C
0xF0104B3A: FUN_0xF01046D0(buf)
0xF0104B3E: r0 = 10 ; r1 = 0 ; bl 0xF0104728       ; look up record id 10
0xF0104B46: r0 = word at (record + 8)
0xF0104B48: bl 0xF01051C0                          ; base = that pointer
```

So the `"NPC"` directory base is the `+8` field of whatever `FUN_0xF0104728(10, 0)` returns, established at
boot by a routine that also allocates 0x1000 bytes and copies 0x800 into it. The record's *identity* (which
per-phone block id 10 denotes) is **UNKNOWN**; what is established is that the magic check in
`FUN_f01e4506` applies to an object from **this** table, and that the two directories (`PA_*` vs this one)
must not be conflated.

### 5.1 Return codes

| Return | Condition | Class |
|---|---|---|
| `-5` (`0xFFFFFFFB`) | `arg0 == 0` or `arg1 == 0` | VERIFIED |
| `-1` (`0xFFFFFFFF`) | `PA_ESN` lookup returned 0 or `-2` | VERIFIED |
| `-3` (`0xFFFFFFFD`) | word at `arg0+4` is `0` and the `"NPC"` lookup (second directory) missed, **or** the first word of the designated object is not `0x3F67FCCB` | VERIFIED |
| `1` | the secure gate returned 1 and `*arg1 == 1` | VERIFIED |
| other | propagated from the gate / post-processing | VERIFIED |

`-3` = "the PA record exists but is not provisioned/valid"; `-1` = "the name is not in the directory at all".

## 6. The PA directory  [VERIFIED]

`FUN_f01e40b2(name)`:

```
f01e40b2: r4 = *(&PA_dir_base at 0xf01e41bc) ; r6 = name
f01e40ba: if (r4 == 0) return -2
loop:
f01e40c2: if (strcmp(name, r4+0x14) == 0)   (helper 0xf04960f4)
f01e40d0:     return *r4 + directory_base    ; entry[0] = offset from the directory base
f01e40d8: r4 += 0x20                         ; 32-byte entries
f01e40da: if (entry[0x14] == 0xFF) return 0  ; name[0] == 0xFF terminates the table
```

This matches the emulator's PA stub (`tools/cmt/nor.py`: 32-byte entries, `{u32 offset from the directory}`,
name at `+0x14`, `0xFF` terminator, directory at NOR `0xB0000` = VA `0xEFDD0000`) — the *format* is now
corroborated by code; the **address** `0xB0000` remains a build-specific PRIOR OBSERVATION, because the
directory address is not a literal in MCUSW (it is computed from the NOR mapping).

PA names present as literals (each fed to `FUN_f01e40b2`; ~50 call sites in `0xf01e407e..0xf01e5b3a`):

| Name | Literal VA |
|---|---|
| `PAPUBKEYS` | `0xf01e41c0` |
| `PA_OTI` | `0xf01e41d4` |
| `PA_CRYPT` | `0xf01e45d0` |
| `PA_CCC` | `0xf01e45e0` |
| `PA_ESN` | `0xf01e45f0` |
| `NPC` | `0xf01e45f8` |
| `PA_SD` / `PA_SWD` / `PA_DIV` | `0xf01e4a14` / `0xf01e4a1c` / `0xf01e4a24` |
| `PA_DRM` | `0xf01e4e24` |

(`CCC`/`HWC` strings at `0xf01e45e8`/`0xf01e45ec` are the configuration-record names also used by the flash
loader — see `n95-rapido-cert-storage.md` §5.2.)

## 7. `FUN_f01a2a92` — the per-phone security-data check  [VERIFIED]

```
f01a2a92: r5 = 1
f01a2a96: bl 0xf01a2a2c ; if (r0 == 0) return 1
f01a2aa0: bl 0xf01a2d38(1)                     ; flag; tested via (r0 << 3) sign bit
f01a2aa8: p = alloc(16) ; bl 0xf01a547c(p)     ; fill a 16-byte record
f01a2ab4: if (p[0] >> 4  != 0)     fail
f01a2aba: if (p[1] != 0x40)        fail
f01a2ac0: if (p[2] != 0x04)        fail
f01a2ac6: if ((p[3] << 28) != 0)   fail        ; low nibble of byte 3 must be 0
f01a2acc: free(p) ; return 1
fail: for (i = 0; i < 3; i++) if (FUN_f01a2c84(table_base + 4*i) == 0) r5 = 0
```

The acceptance record is 16 bytes starting `{0x0?, 0x40, 0x04, 0x?0}`; what fills it (`FUN_f01a547c`) and what
the three table entries are remain **UNKNOWN** (see §10). `FUN_f01a2d38` is a second, independent accessor
(`FUN_f01e3fe6`, return `*(sp+4)` when `ret == 1 && *(sp) == 1`) and is itself reused by `FUN_f01a2d86`, which
repeats the `PA_ESN` malloc/marshal pattern and calls `FUN_f01e4506` from `0xF01A2DB6` — i.e. `PA_ESN` has two
callers, one of them inside the per-phone check.

## 8. Dependency graph

```
  0x35 self-test runner (test id 0x5D, record @0xF04B0C64)
        fn 0xF016502C
        │  builds {06, 1B, 00, 09}; submits via 0xF0125FBE; waits 1000 (0xF016069C)
        ▼
  ┌──────────────── modem message layer (resource 0x1B) ────────────────┐
  │                     (not traced to the byte)                        │
  └──────────────────────────────┬──────────────────────────────────────┘
                                 ▼
  SEC dispatcher 0xF01A125E ──► FUN_f01a3f6c
        │                          ├──► FUN_f01a32d2 ──► FUN_f01e4506 ──► FUN_f01e40b2("PA_ESN")
        │                          │        │                │            └─ PA directory (32 B entries,
        │                          │        │                │               name @+0x14, 0xFF end)
        │                          │        │                ├─► word at arg0+4, else 0xF010516C("NPC")
        │                          │        │                │     └─ second directory (base *(0xD8000028))
        │                          │        │                │        result must have word[0]==0x3F67FCCB
        │                          │        │                ├─► blx 0xF049C8C9  ← SECURE ROM
        │                          │        │                └─ state 0xD801A560, request 0xD8004760
        │                          │        └── acceptance: -3, or (1 and *out == 1)
        │                          └──► FUN_f01a2a92 ──► FUN_f01a2a2c
        │                                   ├─► FUN_f01a2d38(1) ──► FUN_f01e3fe6
        │                                   ├─► FUN_f01a547c → 16-byte record {0x0?,0x40,0x04,0x?0}
        │                                   └─► 3 × FUN_f01a2c84(table)
        └──► reply {tag, 0x1C, status} + detail block on PA_ESN failure
                                 │
                                 ▼
            0xF01650A4 accept iff reply[1]==0x1C and reply[2]==1
```

Data consumed by the `0x5D` test (as a whole chain):

1. the SEC reply produced by `FUN_f01a3f6c`;
2. inside it, the **PA directory** (per-phone; `NOR 0xB0000` for this build [PRIOR]) and the `PA_ESN` record
   it resolves (interpreted only by the secure ROM);
3. the **`"NPC"` object** designated by `0xF01e4506`'s the word at `arg0+4` == 0 branch (magic `0x3F67FCCB`);
4. the **16-byte per-phone security record** of §7 and the three table entries;
5. **OTP-derived identity**: not read directly anywhere in the visible path — the identity-dependent part
   happens behind `0xF049C8C9` [INFERRED from the absence of OTP access in the visible code];
6. the **secure ROM** services selected by chip id (`0xF049C8C8`/`0xF049C540`) [PRIOR for the mechanism,
   VERIFIED for the call site].

## 9. What a provisioned device would have to contain

[INFERRED from the checks above; no per-device data was inspected]

- a **PA directory** at the build's directory offset, entries `{u32 offset-from-base, …, name at +0x14}`,
  `0xFF`-terminated;
- a **`PA_ESN`** record resolvable by name and acceptable to the secure ROM (so the gate returns 1 and
  `*arg1 == 1`);
- an **`"NPC"`** object whose first word is `0x3F67FCCB` (required in the `word at `arg0+4` == 0` path used by the test);
- the per-phone **16-byte security record** of §7.

Nothing in the visible firmware shows how those blobs are produced; the flash loader writes named records at
host-supplied addresses and performs no cryptographic operation that was established (see the withdrawal note
in §10).

## 10. Corrections, withdrawals, and open items

| Item | Status |
|---|---|
| **Self-test table pairing (revision 1)** | **ERROR, corrected**: records start at the function pointer; `0x5D` → `0xF016502C`, `0x5A` → `0xF0164DEC` (§2). Revision 1's analysis of `0xF0164DEC` was the power-key test, and its "correction" of the earlier notes is **withdrawn**. |
| "`ST_SECURITY_TEST` exercises the SEC/`PA_ESN` path" | **re-instated as plausible and now positively supported**: `0xF016502C` sends `06 1B 00 09` and validates the `0x1C`/`1` reply that `FUN_f01a3f6c` builds (§1, §3) |
| "the self-test does not call the PA path" (rev. 1) | **WITHDRAWN** — the dependency is a message, invisible to a BL/BLX scan (§3) |
| "both `PA_ESN` and `NPC` must carry `0x3F67FCCB`" (rev. 1) | **WITHDRAWN** — the magic applies only to the object from the word at `arg0+4` / the `"NPC"` lookup (§5) |
| "`FUN_f01a2a92` is a separate per-phone check" | confirmed (§7) |
| "`FUN_f01e4506` returns `-3` for a PA stub" | confirmed, with the precise condition (§5.1) |
| PA directory format | confirmed from code (§6); directory *address* remains PRIOR |

Open, with the specific evidence needed:

1. **The dispatch between `0xF0125FBE` and the SEC handler.** *Needed:* disassemble `0xF0125FBE`,
   `0xF016068A`, `0xF016067E`, `0xF016069C`, `0xF0160684` and the resource-`0x1B` server task, to show the
   request/reply hand-off byte for byte.
2. **`0xF01650B4` onward** — the optional payload walk after the status check (reads `reply[3]`, then
   `reply+4` through `0xF01606E2`). *Needed:* disassembly of the loop.
3. **`0xF010516C`** (ARM) — the `"NPC"` helper. *Needed:* its disassembly in ARM mode.
4. **`FUN_f01a547c`** — source of the 16-byte record (6 call sites listed in the evidence appendix).
5. **The 4/8-byte values in the SEC reply** (`FUN_f01e4506`'s `arg0`/`arg1` blocks) — meaning not established.
6. **The PA directory address for RM-320** and what the secure ROM does with the `PA_ESN` blob. *Needed:* the
   per-phone NOR dump (`0xA0000–0xE0000`), which the earlier memory-read study concluded cannot be pulled out
   of a stock phone over ISI, and/or the boot ROM image (absent from every flash file in this tree).

## 11. Reproduce

```bash
M=build/n95-cmt/mcusw_f0100000.bin
sha256sum "$M"    # 549f076117af464d3e4130312e0b42f72ae626d7af894e910182b1c80d0cb204

# --- the self-test table record (word dump, so the alignment is checkable) ---
python3 - <<'PY'
import struct
d=open('build/n95-cmt/mcusw_f0100000.bin','rb').read(); B=0xf0100000
o=0xf04b0c54-B
for i in range(0,0x40,4):
    print('%08x  %08x' % (B+o+i, struct.unpack_from('<I',d,o+i)[0]))
PY
# -> f04b0c64 f016502d (fn) / f04b0c68 f04e63bd ("ST_SECURITY_TEST") / f04b0c6c 025d0000 (id 0x5d)
#    f04b0c74 f0164ded (fn) / f04b0c78 f04e63ad ("ST_PWR_KEY_TEST")    / f04b0c7c 025a0000 (id 0x5a)

# --- the test function ---
objdump -D -b binary -m arm -M force-thumb --adjust-vma=0xf0100000 \
   --start-address=0xf016502c --stop-address=0xf01650c0 "$M"
# 0xf016505e..0xf016506c: req = 06 1b 00 09   (0xF0125FBE submit, 0xF016069C wait 1000)
# 0xf0165094: reply[1] == 0x1C ; 0xf016509a: reply[2] == 1

# --- the handler that produces that reply ---
objdump -D -b binary -m arm -M force-thumb --adjust-vma=0xf0100000 \
   --start-address=0xf01a3f6c --stop-address=0xf01a4030 "$M"
objdump -D -b binary -m arm -M force-thumb --adjust-vma=0xf0100000 \
   --start-address=0xf01e4506 --stop-address=0xf01e4600 "$M"
objdump -D -b binary -m arm -M force-thumb --adjust-vma=0xf0100000 \
   --start-address=0xf01e40b2 --stop-address=0xf01e4160 "$M"
```

Call-graph scanning, and its limitation, are in the evidence appendix §A.6.5.
