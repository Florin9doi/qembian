# Nokia N95 (RM-320, RAP3Gv1.10 "RAPIDO") — per-device security storage and the certificate read/write paths

Static research document. **No code, firmware, image, emulator configuration or backup was modified. No
emulator, firmware, Phoenix/JAF executable, probe or hardware was run.** Everything below comes from reading
binaries and host-side decompiled text; the only analysis artifacts created were Ghidra programs and
`/tmp` extracts.

Companion documents:
- `n95-cmt-security-test-pa-esn.md` — the `ST_SECURITY_TEST` / `PA_ESN` dependency graph inside MCUSW (the
  modem firmware), which is a *different* subsystem from the flash-loader certificate paths described here.
- `n95-rapido-cert-storage-evidence.md` — raw disassembly/decompiler excerpts, byte dumps and exact
  commands behind every claim below.

Evidence classes used throughout (the task's scheme):
**VERIFIED STATIC** — read directly out of an inspected binary (address, offset, instruction, string).
**PRIOR OBSERVATION** — asserted by an existing document, not re-tested here.
**INFERRED** — reasoned interpretation of static evidence; alternatives may exist.
**UNKNOWN** — not enough evidence; see §10.

---

## 0. Bottom line

1. `RAPIDOv11_algo.fg` is a **flash-loader algorithm image**, not phone firmware. It is the code that runs on
   the modem CPU *while a flasher (JAF/Phoenix/Prommer) is writing the phone's flash*. Its certificate code
   is a **transport/service layer for a flasher**, keyed by certificate *name*, not a runtime key store.
   [VERIFIED: container layout §2, handlers §3]
2. In this loader, **"store" does not mean persistent storage.** `store_certificate_request_handler`
   (VA `0x0800BDCA`) copies a named certificate into a **RAM TOC** — the trace strings call it
   `First RAM TOC entry` / `Add another entry to RAM TOC` / `Certificate copied` — and marks the entry
   `inhold`. [VERIFIED: §5.1]
3. **Persistent writing is a separate sub-block**: `certificate_block_program_handler` (VA `0x0800B3D6`)
   takes a *payload size* (`P+0x2D`), an *expected checksum* (`P+0x2B`) and a *destination address*
   (`P+0x31`, where `0xFFFFFFFF` means "use the named record's base"), verifies
   `FUN_0800A136(buffer, size) == checksum`, optionally erases the old area for the five per-phone record
   names `NPC`/`R&D`/`VARIANT`/`CCC`/`HWC`, and then programs. (§4.6 has the instruction trace.)
   The flash address is **supplied by the host**, not hard-coded in the loader. [VERIFIED: §5.2]
4. **Cryptographic processing was not established in the inspected path.** The loader contains no
   certificate-parsing code and no RSA/SHA-named routines or strings, and every certificate handler inspected
   moves opaque bytes; but *absence of strings is not evidence of absence of cryptography*, and helpers or
   secure services outside this image were not inspected. The defensible statement is that the inspected
   handlers perform no cryptographic validation **that could be shown**, not that none exists.
   [NOT ESTABLISHED — see §8]
5. Host side: `CSecImei::ReadCertificate` / `BB5ReadCertificate` send FLS request **0xD5** and accept only
   **0xD6**; `WriteCertificate` sends **0xC9**. All of them go through `fls1wn32.dll`
   (`FLS1_BB5CertificateRequest/Program/Read/Erase`), i.e. the **flash-loader** transport, not the phone's
   runtime services. `SEND_CERTIFICATE_REQUEST_BB5` in `ta_adl2_impl.dll` is the ADL/loader request that
   creates the loader sub-block **0x2B** carrying a 12-byte certificate name. [VERIFIED: §6]
6. `ST_SECURITY_TEST` (`0x5D`) is **not** a certificate-storage test: it is a per-phone security-data +
   `PA_ESN` test in MCUSW (companion document). Its record is
   `{fn 0xF016502D, "ST_SECURITY_TEST", kind 0x02, id 0x5D}`, it issues the request `06 1B 00 09`, and it
   accepts the reply only with `reply[1] == 0x1C` and `reply[2] == 1` — the exact layout `FUN_f01a3f6c`
   builds. [VERIFIED]
7. **Which of the two algorithm files belongs to this phone is not established.** `RAPIDOv1_algo.fg` and
   `RAPIDOv11_algo.fg` carry the same certificate handler family but different `0xD4` hardware-compatibility
   payloads (`… 10 03 / 11 03 / 12 03` vs `… 20 03 / 21 03`), and the RM-320's own ASIC-ID value is not
   known — the emulator's `0x1100` was a *selected* value, not a measurement. Everything below is derived
   from **v11**; §2.5 states exactly what is and is not transferable. [UNKNOWN]

---

## 1. Artifacts, hashes, and how the addresses were established

| Artifact | Size | SHA-256 | Role |
|---|---|---|---|
| `nokia-phoenix/JAF/flash/RAPIDOv11_algo.fg` | 265 461 (0x40CF5) | `5271f226b2146ea8c6c63e158592118cd939359ee7171cf3f71a52fc36f0739f` | "XSR 1.5" ALG image (NAND-capable loader; also carries NOR and MUXONENAND drivers) |
| `nokia-phoenix/JAF/flash/RAPIDOv1_algo.fg` | 250 539 (0x3D2AB) | `70e3990ae6e3b4f495f6f771c5ba585cb839a9352662e0ce32ccbc507551a5a6` | "BB5 ALGORITHM" ALG image (older/smaller build, same handler family) |
| `nokia-phoenix/JAF/flash/RAPIDOv1_2nd.fg` | 40 726 (0x9F16) | `83f384fbece71993cf8e8d713e39a925ac6d8316d5293c5b882648d5e949d52c` | 2nd bootloader (loader stage 1); contains **no** certificate strings |
| `syborg-pg/build/n95-cmt/mcusw_f0100000.bin` | 4 114 944 | `549f076117af464d3e4130312e0b42f72ae626d7af894e910182b1c80d0cb204` | RM-320 MCUSW (modem OS) extract, base `0xf0100000` |
| `nokia-phoenix/TssProductApiA/ta_adl2_impl.dll` | 615 424 | `7f289ed3cd860ad27db8746640b92867eb28fdcbbd80128e0dbbe52b256342fb` | Phoenix TSS ADL2 (loader/ALG client) |
| `nokia-phoenix/ta_adl2_impl.dll.c` | — | `b09ceb14779c976855c047cfdc80f346f7b8e29bbc5b4b0cffe28ce004ba6a30` | decompiled text of the above (not an authority; cross-checked against the binary where it mattered) |
| `nokia-phoenix/TssProductApiA/ta_security_impl.dll` | — | `bcf5c5cddde7070aa75a24ded715cf4f6b552a350c06927538096d65fc435627` | Phoenix security API (`CSecImei`, `FlsXApi`) |
| `nokia-phoenix/ta_security_impl.dll.c` | — | `29f9fc69cba3e9d112cacf2dc679f0471e57a9cbaad3b50f7d077d1f6f70b91f` | decompiled text of the above |

Not available in this tree: `fls1wn32.dll` (loaded at runtime by `FlsXApi`, see §6). Everything the host
does *below* the `FLS1_BB5Certificate*` exports is therefore **UNKNOWN** (§10).

**Architecture / mode of the ALG image** [VERIFIED]: ARM, little-endian, **Thumb** for the certificate code
(`push {r3,r4,r5,r6,r7,lr}` = `b5 f8`), with a small amount of ARM code elsewhere in the same file (mixed-mode
image). The 2nd-loader (`_2nd.fg`) and MCUSW are Thumb as well; MCUSW's loader-visible base is `0xf0100000`,
the ALG's is `0x08005000` (§2.3).

Tooling actually used (reproducible, §11): `objdump -D -b binary -m arm -M force-thumb --adjust-vma=<base>`
for disassembly; Ghidra 12.1.4 with the GhidraMCP REST plugin on `:8089` (`/mcp/schema`, `/import_file`,
`/set_image_base`, `/run_script_inline`) for decompilation. One trap worth recording: **the ALG image's file
offsets and load addresses differ by an odd constant**, so a linear Thumb decode that starts at a *virtual*
address is correct while the same bytes decoded in *file-offset* space come out as garbage (§2.3).

---

## 2. Container structure of `RAPIDOv11_algo.fg` [VERIFIED unless marked]

The `.fg` is a Nokia BB5 "flash file" wrapper. The structure below was derived byte-wise; all offsets are
**file offsets**.

```
0x00000  sub-block stream (TLV) through 0x062; last sub-block 0xE9 at 0x63, 36-byte payload 0x065..0x088
           (that payload contains the ASCII "PASUBTOC" at 0x079)
0x00065  nine signed TOC blocks, TOC stride 0x2AB3:
           TOC n at 0x0A0 + n*0x2AB3   (n = 0..8; last block 0x15638)
           each block = TOC (0x60) + PASUBTOC blob (0xC20) + PA_LABEL blob (0x1E10) = 0x2A90
           block 1's prologue is 0x65..0x9F (0x3B bytes, i.e. the tail of the 0xE9 payload above);
           blocks 2..9 have a 0x23-byte prologue between them (0x2AB3 = 0x2A90 + 0x23)
0x180C8  nine "PAPUB key hash request" records, stride 0x3E7 (999): 0x18105 + n*0x3E7
0x1A40D  payload header + content TOC  (see below)
0x1A421  TOC entry 1: name "PASUBTOC", offset 0x3000, size 0x238E4
0x1A441  TOC entry 2: name "ALG", offset 0xFFFFFFFF (end marker)
0x1D40D  PASUBTOC partition content, 0x238E4 bytes, ends at 0x40CF1 (EOF is 0x40CF5)
```

Sub-block stream (the part that matters here):

| Offset | Bytes | Meaning |
|---|---|---|
| 0x00 | `B1 00 01 A4 08 00 00 00 19` | algorithm header; `0x01A4` = 420 pages = `0x1A400` predicts the content area at ~0x1A40D |
| 0x09 | `C3 08 "XSR 1.5" 00` | algorithm description (v11) |
| 0x13 | `D8 02 00 00` | BB5 protocol version |
| 0x17 | `D2 02 33` | algorithm config (`02 33`) |
| 0x1B | `D4 41 …` | ASIC-ID compatibility table, 65-byte payload, 8 entries of `{cmd, asic hi/lo, rev hi/lo, hw hi/lo}`; all entries are `19 21` = RAP3Gv1/v2 family with rev/hw variants |
| 0x5E | `DB 03 01 0E 07` | version/timestamp |

`RAPIDOv1_algo.fg` has the same layout with the description `"BB5 ALGORITHM"` (no `XSRPART5` NAND partition
table, i.e. it is the older NOR-only build). Its block stride and 0xE5/0xE4 record sizes are the same family;
its certificate handler strings sit at file offsets that are **+0x1C** relative to v11 (§9).

Corrections to the pre-existing `fg-file-format.md` are listed in §9; the biggest one is that the file does
**not** end after the sub-block stream with one flat "CMT content image": nine per-root-key signed copies of
the `{PASUBTOC, PA_LABEL}` declaration precede the payload, and nine further 999-byte records precede the
payload TOC.

### 2.1 Anchor verification

The five anchors given as file offsets exist exactly where stated; they are **string starts**, not
addresses:

| File offset | String |
|---|---|
| `0x20905` | `"----> certificate_block_program_handler()"` (the `----> ` prefix; the bare name starts at `0x2090B`) |
| `0x210D9` | `"----> send_certificate_request_handler()"` |
| `0x212DD` | `"----> store_certificate_request_handler()"` |
| `0x21311` | `"CERTIFICATE_NAME sub block"` |
| `0x3E10D` | `"restore_certificates"` (a *name string* in a handler table, not code — see §2.4) |

Second occurrences (`certificate_block_program_handler` twice, `restore_certificates` once) match the two
uses: the trace string at the handler entry and the "Leaving …" string at its exit.

### 2.2 Payload header and TOC

```
0x1A40D  C0 00 00 00   -> u32 0x000000C0
0x1A411  90 2A 00 00   -> u32 0x00002A90   (== one signed TOC block size)
0x1A415  00 * 12
0x1A421  "PASUBTOC" + 4 zero bytes        (name[12])
0x1A42D  00 30 00 00                       (offset 0x3000, relative to the content base)
0x1A431  E4 38 02 00                       (size 0x238E4)
0x1A435  00 * 12
0x1A441  "ALG" + 9 zero bytes              (name[12])
0x1A44D  FF FF FF FF  FF FF FF FF          (end marker)
```

The two header words' meaning is **UNKNOWN**; `0x2A90` equals the size of one signed TOC block, which
suggests the header records the block size (INFERRED).

### 2.3 Load address: `VA = file_offset + 0x07FEABF3`

Derivation (see evidence appendix §A.2 for the histogram): every 32-bit literal in the code region is
scanned, and for each one the set of nearby strings (±0x600) that it could legitimately point at is
collected; the offset `K` that makes the most literals land on strings wins by a wide margin
(**66 hits for `K = 0x07FEABF3`**, next best 16).

Consequences:

- Content base `0x08005000` = file offset `0x1A40D` = the payload header. Independently corroborated by the
  data layout: the word `0x08005000` sits immediately before the ASCII `"PASUBTOC"` at VA `0x0800B9C0`, which
  is followed by the format string `"PASUBTOC address 0x%x"` at VA `0x0800B9CC`; under the same mapping the
  `PASUBTOC` partition itself (`f=0x1D40D`) lands on the round address `0x08008000`.
- The Ghidra program was created by importing `d[0x1A40D:0x40CF5]` (157 928 bytes, SHA-256
  `71fc24e7ed0ca1de294d97d2b28c088d049890a4fd11b1d61e59f337dfe0103d`) as raw binary and rebasing it to
  `0x08005000`; the resulting block is `0x08005000-0x0802B8E7`.
- Because `K` is **odd**, Thumb code appears at *odd file offsets* and at *even virtual addresses*. Any
  analysis done in file-offset space with `force-thumb` decodes halfway into the next instruction and
  produces nonsense; this is why naive disassembly of this file looks like garbage. Decode at the virtual
  address (or shift the extraction by the parity) instead.
- `K` is a property of *this* container. `RAPIDOv1_algo.fg` has its own constant
  (`K = 0x07FEABDD`, same histogram method, 67 hits), so **addresses must be re-derived per build**.

Boundaries: the linear mapping is verified over file `0x1EEE0..0x30200` (VA `0x08009AD3..0x0801ADF3`) by the
literal/string agreement. Beyond that, the loader references **further images**: the table area near VA
`0x0802B0A8` contains Thumb pointers `0x0800BB95`/`0x0800BDCB` (this image) *and* pointers into
`0x0828_xxxx`, and the declaration block at VA `0x08028CD0` pairs `0x08280400/0x08280800/0x08280C00/…` with
sub-block ids `0x1B/0x13/0x12/0x11/0x1F/0x00`. Those are **other sub-partitions of the same PASUBTOC
partition**, loaded at addresses that were **not** pinned here (§10).

### 2.4 The declaration area at VA `0x08028C94`  [VERIFIED bytes, meaning UNKNOWN]

```
08028C9C  00000001 00000002 00000003
08028CAC  080091D3 080091DD 080091E7 080091F1 080091FB 08009205 0800920F 08009219   (8 Thumb pointers)
08028CCC  00000017
08028CD0  08280400 0000001B  08280800 00000013  08280C00 00000012
08028CE0  08281C00 00000011  08282000 0000001F  082C0000 00000000
08028D00  "restore_certificates" "mcu_configuration_request_handler"
          "msg_copy_sub_blocks" "calculate_data_checksum" …
```

Verified only: eight Thumb pointers into the mapped image (`0x080091D3..0x08009219`, LSB set), a `0x17`
word, six `{u32,u32}` pairs, and a run of handler-name strings starting at `0x08028D00` (which is why the
`0x3E10D` anchor is a *name*, not code).

**Withdrawn interpretations.** Revision 1 read the six `{u32,u32}` pairs as pointers into a separate
executable sub-partition at `0x0828_xxxx` and looked for that partition. Nothing establishes that: the words
are only address-*looking*, no code/data flow in the analysed ranges dereferences them, and a pointer-shaped
word is not evidence of an executable region. The pairs are left as **UNKNOWN** data. The implementation of
the name `restore_certificates` that *is* reachable is `0x08009BE4` (§5.3), reached through the string/table
usage that the handlers themselves make.

### 2.5 Which `.fg` belongs to this phone

Three files of this family exist locally; a fourth name appears in the historical record. Inventory
(verified with `ls`/`find`, this tree):

| File | Local | Size | Local `0xD4` set (8-byte records) | Internal version string |
|---|---|---|---|---|
| `RAPIDOv1_2nd.fg` | present | 40 726 (0x9F16) | 1003, 1103, 1203, 2003, 2103 (all version `0x0100`) | `"  Version: 01.14.007"` (`f=0x7226`) |
| `RAPIDOv11_2nd.fg` | **absent** | — | — | — |
| `RAPIDOv1_algo.fg` | present | 250 539 (0x3D2AB) | 1003, 1103, 1203 (all version `0x0100`) | `"  Version: 01.14.007"` (`f=0x1EA0B`) |
| `RAPIDOv11_algo.fg` | present | 265 461 (0x40CF5) | 2003, 2103 (all version `0x0100`) | `"  Version: 01.14.007"` (`f=0x1E9F5`) |

So the local set is **incomplete for the `v11` pair** (no `RAPIDOv11_2nd.fg`) and no local file carries a
`0x1105` or a version `0x0101/0x0102/0x0103` record.

#### 2.5.1 What a `0xD4` record *is*  [VERIFIED structure, corpus-confirmed meaning]

Payload = `1 byte (0x08)` then 8-byte records `{b0, b1, u16 X, u16 Y, u16 Z}`. Public flashing logs print the
same table verbatim, which fixes the field roles without any guessing:

```
SecondaryBoot: RAPIDOv11_2nd.fg [BB5] version: 1.37.1 revision: 0.0 size: 0x3B80
Supported RAP Ids: 0003192101002003, 000C192101002003, 4003192101002003, 400C192101002003,
                   4003192101011103, 400C192101011103, 4003192101021103, 400C192101021103,
                   4003192101031103, 400C192101031103, 4003192101011105, 400C192101011105,
                   400C192101021105, 400C192101031105
   RAPIDOv11_algo.fg: [XSR 1.5] version: 1.35.0 revision: 0.0 size: 0x272B0
   RAPIDOv11_2nd.fg: [BB5]      version: 1.30.0 revision: 0.0 size: 0x3AC0
```
[PRIOR OBSERVATION: public flashing logs, quoted from search-result excerpts of the threads below; the pages
themselves returned HTTP 403 from this environment, so the strings are second-hand and are used only as
corpus evidence for the *encoding*, not as proof about any specific phone.
<https://forum.gsmhosting.com/vbb/5308654-post1.html>, <https://forum.gsmhosting.com/vbb/4335410-post2.html>,
<https://forum.gsmhosting.com/vbb/f609/n95-8gb-after-downgrade-mobile-dead-solved-1378863/>]

The decisive cross-check: RM-320 units in those logs report

```
CMT_SYSTEM_ASIC_ID: 000000010000022600010006400C192101021103
```

whose **last 8 bytes are `40 0C 19 21 01 02 11 03`** — byte-for-byte one of the "Supported RAP Ids" entries.
So a record is: `{u8, u8, u16 asic=0x1921, u16 version, u16 hw}`, and matching is a comparison of this 8-byte
tail of the phone's 20-byte CMT ASIC ID. That also explains why no `0x1921` literal is needed in the matcher:
the comparison can be a byte/word compare against the reported ID. [PRIOR (log data) + INFERRED (match
mechanism); the matcher itself was **not located** — see §10]

#### 2.5.2 Consequence for this document

The RM-320 ID above requires an entry `…01 02 11 03` (version `0x0102`, hw `0x1103`). Checking the local
files:

| Need | `RAPIDOv1_algo.fg` | `RAPIDOv11_algo.fg` | `RAPIDOv1_2nd.fg` |
|---|---|---|---|
| `40 0C 19 21 01 02 11 03` | no (has `1103` at version `0x0100`) | **no `1103` entry at all** | no (has `1103` at `0x0100`) |

Therefore, keeping the four questions apart as required:

1. **Family naming** — `RAPIDOv11_2nd.fg` + `RAPIDOv11_algo.fg` is what RM-320 flashing logs use. That is
   evidence about the *family names*, from logs. [PRIOR]
2. **Exact revision compatibility** — the local files are **not** the revisions in those logs: their `0xD4`
   sets lack the `0x0102`/`0x1105` entries the logged loaders carry, and all three report the same internal
   `"Version: 01.14.007"` while the logs report 1.30.0/1.37.1 (2nd) and 1.35.0/1.40.0 (algo) — a version
   field I did not locate statically, so the numbers cannot be compared directly. On the one hard datum
   available (the `0xD4` set), **no local file matches the logged RM-320 ASIC ID.** [VERIFIED sets;
   conclusion restricted to that datum]
3. **The physical phone** — unknown; several units may report different `version`/`hw` bytes.
4. **The emulator's value** — `0x1100` was selected, not measured [PRIOR, do not promote].

What this means for the rest of the document: every address below belongs to **`RAPIDOv11_algo.fg`** (local
revision). The handler *set* and the record/framing structure are shared with `RAPIDOv1_algo.fg` (identical
trace strings, anchors `+0x1C`, own mapping constant `K = 0x07FEABDD`), so the *shape* generalises; no address
may be reused across files, and no claim here should be read as "this is what the owner's RM-320 runs".

## 3. The certificate-related sub-block handlers

All addresses are virtual (base `0x08005000`); file offsets are `VA - 0x07FEABF3`.

| Entry (VERIFIED by disassembly) | Trace string (VA / file offset) | Purpose |
|---|---|---|
| `0x0800B3D6` `certificate_block_program_handler` | `0x0800B4F8` / `0x20905`, exit string `0x0800B7B0` / `0x20BB8` | verify + erase + program a named certificate block at a host-supplied address |
| `0x0800BB94` `send_certificate_request_handler` | `0x0800BCCC` / `0x210D9` | find a certificate by name and send it out (to the "APE"/prommer) |
| `0x0800BDCA` `store_certificate_request_handler` | `0x0800BED0` / `0x212DD` | take a `CERTIFICATE_NAME` sub-block and copy that certificate into the RAM TOC |
| `0x0800C220` (function containing) | `0x0800C3C4` / `0x214B0` (`group_erase_request_handler`), check at `0x0800C3F8` | group erase; refuses while certificates are held |
| `0x08009BE4` | `0x08009D3C` / `0x209D0` (`Restose a certificate` — sic) | re-materialise every held certificate from the RAM TOC |
| `0x0800A9D8` | `0x0800AAE0`, names `NPC`/`RD` at `0x0800AD30`/`0x0800AD50` | special-case path for the `NPC` and `RD` certificate names (sub-block type `0x22`) |
| `0x0800C14C`-region | `0x0800C14C` (`partition_info_handler`), `PARTITION_INFO_BB5` at `0x0800C34C` | partition/volume information (`PARTITION IMAGE DATA, volume 0x%04x id 0x%04x, offset 0x%x size 0x%x` at `0x08028D63` region) |
| `0x0800C36C`-region | `0x0800C36C` (`programming_status_request_handler`) | "Allready programming, return" |
| `0x0800A2AA` (function containing) | `0x0800A514` (`"ERROR, data checksum fail, expected 0x%x, calculated 0x%x!"`), `0x0800A584` (`"Program device..."`) | generic data-block program handler with the loader's **checksum** verification |
| `0x0800A3D0` (function containing) | same strings + `0x0800A5A0` (`"Verify device..."`), `0x0800A5C4` (`"NOTE, VERIFY NOT IMPLEMENTED FOR PARTITION_IMAGE!"`) | data-block verify handler |
| `0x0800B94?`-region | `0x0800B940` (`phone_info_request_handler`) | `PAPUBKEYS, KEYS, NPC, R&D: %x, %x, %x, %x`, `Read papubkeys ID`, `PASUBTOC address 0x%x`, `Init secure environment..`, `Read necessary files..` |

The generic-message trace strings `"Send message to APE"` (`0x0800BCE7`), `"Send message to prommer..."`
(`0x0800BEB9`) and the send-message helper calls (`FUN_0800887C(id, 0, buf, 0xef)` with ids `0x20`, `0x6`,
`100`, `0x107`, `0x1CC`) show that both certificate directions terminate in a **message to the flashing
host**, not in a local key store.

Handler dispatch: the table region at VA `0x0802B0A8..0x0802B0D4` holds the Thumb pointers
`… 0x0800B3D7 (certificate block program), 0x0800BDCB (store), 0x0800BB95 (send) …` interleaved with small
integers (sub-block ids). The exact record encoding of that table was not decoded (UNKNOWN, §10); the
adjacency of the three handler pointers with the ids is VERIFIED byte-wise.

---

## 4. Request / response layouts

Everything in this loader is **big-endian** on the wire: the byte readers are
`FUN_080096E4(p)` = BE16 at `p` and `FUN_080096F0(p)` = BE32 at `p` (a 16-bit read shifted left 16, OR the
next 16-bit read — VERIFIED by disassembly at `0x080096E4`/`0x080096F0`).

Field offsets below are relative to the handler's argument pointer `P`. The relationship between the
*host-framed* sub-block and `P` is now pinned by the host parser (`ta_adl_impl.dll.c` → `FUN_1000d898`):

```
host framing (VERIFIED in the parser):
  sub-block = { u8 type ; u8 count ; … }
  case 0x54/0x56/0x5D:  if (byte[1] != 1) "This image is not supported by USB flashing"
                        inner type = byte[2]
                        if inner type == 0x27 or 0x28:
                             payload length = BE32 at bytes 0x29..0x2C
                             total size     = byte[3] + 5 + payload length
                        if inner type == 0x17: length field at 0x0A..0x0D
                        if inner type == 0x2e: length field at 0x15..0x18
                        if inner type == 0x30: length field at 0x11..0x14
```

and the ALG argument satisfies **`P = framed_sub_block − 4`** — a correspondence supported by four
independent field coincidences below, **not** by tracing the dispatch code that produces `P` (which is the
remaining gap, §10 item 1):

| ALG offset | framed offset | meaning (verified by use, not by name) |
|---|---|---|
| `P+4` | `[0]` | outer sub-block type `0x5D` (`cmp r0,#0x5D` at `0x0800B61C`) |
| `P+5` | `[1]` | count/flag byte, must be `1` (parser and handler agree) |
| `P+6` | `[2]` | **inner type**: `0x27`/`0x28` (program), `0x2B` (store), `0x22` (NPC/RD) |
| `P+0x1C` | `[0x18]` | certificate name (`"Certifiate name: %s"`, and `strcmp` source) |
| `P+0x28` | `[0x24]` | flag; `1` selects the "APE data block" short path |
| `P+0x29`, `P+0x2A` | `[0x25]`, `[0x26]` | two bytes passed as the *type/flag* selector to the flash layer |
| `P+0x2B` | `[0x27..0x28]` | **expected checksum**, BE16 — compared with `FUN_0800A136(buf,size)` (§4.6) |
| `P+0x2D` | `[0x29..0x2C]` | **payload size**, BE32 — the host parser's length field; printed as `"data size"` |
| `P+0x31` | `[0x2D..0x30]` | **destination address**, BE32; `0xFFFFFFFF` = "use the named record's base" (`record+0x10`) |

**Correction (revision 2).** Revision 1 called `P+0x2D` the "target address" and left `P+0x31` unexplained.
Both layouts contradict themselves; the instruction-level trace in §4.6 shows the opposite assignment:
`P+0x31` is the address (with the `0xFFFFFFFF` sentinel), `P+0x2D` is the length, and `P+0x2B` is a checksum,
not a length. All downstream text (summary, pseudocode, diagrams, open items) has been reconciled.

One discrepancy remains and is not papered over: for the `0x2B` (`CERTIFICATE_NAME`) sub-block the host payload
is 15 bytes `{0x00, 0x00, name[12], version}` (`memcpy(&block+2, name, 12)`), which puts the name at
`payload+2` = `P+0xA`, while the store handler reads the name at `P+8` = `payload+0` (§4.2). Either the two
leading zero bytes form a nested/zero TLV that the loader strips, or the store handler's base differs by two
from the program handler's. This is the one open alignment item (§10).

### 4.1 `certificate_block_program_handler` — `0x0800B3D6`

Read from the disassembly (`0x0800B3D6..0x0800B7BF`):

| Field | Value / check | Meaning |
|---|---|---|
| `P+5` | must be `1` | sub-block version/flag; otherwise `FUN_08008CDC(...)` (assert-style trace with two literals) |
| `P+6` | `0x27` or `0x28` | sub-block type ("certificate block program"); any other value prints the "Certifiate name: %s" path and returns `-2` |
| `P+0x1C` | 0-terminated string | certificate **name** (printed by `"Certifiate name: %s"` at `0x0800B714`) |
| `P+0x26..0x2A` | `[+0x28] == 1` selects the short path | flag block: byte `P+0x28 == 1` → calls `0x0800A0C0` and returns 0 when the global at `0x0800B70C` is non-zero, else returns `-2` (`0xFFFFFFFF-1`); bytes `P+0x29` and `P+0x2A` are passed to the certificate lookup `FUN_08010184(type, subtype, name)` |
| `P+0x2B` | BE16 | **expected checksum** of the payload (§4.6) |
| `P+0x2D` | BE32 | **payload size** (the field printed as `"data size"`, passed to the program routine) |
| `P+0x31` | BE32 | **destination address**; `0xFFFFFFFF` ⇒ take `record+0x10` from the named lookup |
| `P+4` | byte `0x5D` selects the "program with prior erase" branch | see §5.2 |

Return values seen: `0` = success, `0xFFFFFFFE` = "not a certificate block program sub-block" / short-path
rejection.

### 4.2 `store_certificate_request_handler` — `0x0800BDCA`

| Field | Value / check | Meaning |
|---|---|---|
| `P+5` | sub-block **count** (`ldrb r6,[r4,#1]` with `r4 = P+4`) | number of sub-blocks that follow |
| `P+6 …` | loop: `type = P+6`, `len = P+7`, data from `P+8` | sub-block list |
| type `0x2B` | `"CERTIFICATE_NAME sub block"` | the only type this handler acts on |
| `P+0x14` (i.e. data byte 12 when data starts at `P+8`) | must be `0` | "not a RAP sub block, continue" otherwise |
| name | at `P+8` | compared/found via `FUN_08010184(...)` and `FUN_08027BE4(p, name)` (`strcmp`) |

Host side of the same sub-block (`ta_adl2_impl.dll FUN_1002b18c`): a **15-byte payload**
`{0x00, 0x00, name[12], version}`, where `memcpy(&block+2, name, 12)` and the last byte comes from
`FUN_1003FDC1(asic)`. Wrapped as ALG sub-block **0x2B** by `FUN_1002266E(buf, 0x2B, payload, 0x0F)` and sent
with a 15 000 ms timeout; the reply's sub-blocks are extracted in a loop and copied back out
(`FUN_10009F03(out, ptr+2, ptr[1], 1)` — i.e. `{u8 type, u8 len, data[len]}` framing is used in *both*
directions).

### 4.3 `send_certificate_request_handler` — `0x0800BB94`

| Field | Value / check | Meaning |
|---|---|---|
| `P+0x14` (data byte 12) | `1` selects the `"Send message to APE"` branch (message id `0x107`); any other value selects the read-out branch | knob between "hand the whole request to the APE" and "read the certificate out" |
| name | `P+8` | `"Find certificate, name:"` then `FUN_08010184(0,0,name)`; `"ERROR, certificate not found"` when the lookup is 0 |

Read-out framing, from the decompiled body (VERIFIED bytes):

```
response = C6 | count(0) | count * { 0x2C, len, data[len] }
   data     : certificate body, capped at 0x10000 (64 KB) and copied out in <=0xFF-byte chunks
   count    : at most 0x78 (120) sub-blocks
```

Trace order: `"Ceritifcate found, create sub blocks..."`, `"Certificate data length 0x%x"`, then
`"Add sub block"` per chunk, then `"Send message to prommer..."`. The response is handed to the message
layer with `FUN_0800C7A2` and the handler returns 0.

### 4.4 `NPC`/`RD` special path — `0x0800A9D8` (sub-block type `0x22`)

| Field | Value | Meaning |
|---|---|---|
| `P+5` | must be `1` | version/flag |
| `P+6` | must be `0x22` | sub-block type |
| `P+0x14` | `1` → a short erase/send path that calls `FUN_0800FCC6(0x1CC, P+4)` | |
| name (`P+8`) | compared with `"NPC"` and `"RD"` | `"…for NPC certificate…"`, `"…for RD certificate…"`; builds a response of the form `C4 <count>` followed by `{0x23, len, data}` chunks (max 0xFF per chunk, same chunking loop as §4.3) and sends it as message `0x1CC`; a variant sends `C4 01 34 02 <flag> <0xFF|2>` with message id `0x6` |

The `0xC4`/`0xC6` bytes and the per-chunk types (`0x23` vs `0x2C`) are the loader's **response** framing; they
are unrelated to the host-side FLS opcodes `0xD5/0xD6/0xC9` (§6), which live one layer up.

### 4.5 Error / status conventions observed

- Handlers return a 32-bit status; `0` = OK, `0xFFFFFFFE` (`-2`) = "not my sub-block"/rejected,
  `0xFFFFFFFF` (`-1`) = failure/`halt`-style error path in several helpers.
- `group_erase_request_handler`: `"Cannot procede group erase because handling certificates"` — the erase is
  refused while certificates are held in the RAM TOC (VERIFIED string + reference from `0x0800C272`);
  `"Mark group erase area..."`, `"File, start and end: %s, %x, %x"`, `"Request is not sent to APE! Return.."`.
- `programming_status_request_handler`: `"Allready programming, return"`.
- The flash layer reports `ERASE ERROR: 0x%x`, `WRITE ERROR: 0x%x`, `VERIFY ERROR: 0x%x`,
  `AREA NOT EMPTY: 0x%x`, `ADDRESS ERROR: 0x%x`, `ERROR, address out of flash range!`,
  `ERROR, read fail` (§5.4).

---

### 4.6 `certificate_block_program_handler`: instruction-level field trace  [VERIFIED]

Verified against the listing at `0x0800B530..0x0800B6D8` (registers, not decompiler names):

```
0x0800B56C: r0 = P+0x31 ; bl 0x080096F0 (BE32)      ; r6 = value
0x0800B574: r3 = r6 + 1 ; bne 0x0800B5B8            ; if r6 == 0xFFFFFFFF -> named lookup below
0x0800B57A..0x0800B584: FUN_08010184(type,subtype,name@P+0x1C) ; r4 = record
0x0800B5AE: r0 = record+0x0C (byte) -> [sp,#8] ; r6 = word at record+0x10    ; r6 = base
0x0800B5B4: r0 = record+0x0D (byte) -> [sp,#4]
            (i.e. 0xFFFFFFFF means "use the address the name resolves to")
0x0800B5B8: r0 = P+0x2D ; bl 0x080096F0 (BE32) -> [sp,#12]      ; the SIZE
0x0800B5C2: r0 = arg ; r1 = [sp,#12] ; r0 = word at arg+0 ; r0 += 4
0x0800B5CA: bl 0x0800A136                                       ; checksum over the buffer
0x0800B5D0: r0 = P+0x2B ; bl 0x080096E4 (BE16)                  ; the expected checksum
0x0800B5DC: cmp [sp,#16], r5 ; beq 0x0800B610                   ; checksum match -> proceed
0x0800B610: trace "Target address 0x%x, data size 0x%x" (0x0800B750) with r6, r5
0x0800B61A: ldrb r0,[P+4] ; cmp r0,#0x5D ; bne 0x0800B6DA       ; outer type selects the path
0x0800B620: trace "Program device..." (0x0800A584)
0x0800B668: r0 = rec[0x0C] (u8) ; r1 = rec[0x0D] (u8) ; r2 = rec[0x10] ; r3 = rec[0x10]+rec[0x14]-1
0x0800B674: bl 0x0800F1F2                                        ; erase(type, high, start, end)
0x0800B67C: trace "Erase old %s" ; 0x0800B686: FUN_080103DE(record)
0x0800B68A: trace "Program..."
0x0800B692: r2 = [sp,#12] (size) ; str r2,[sp,#0]                ; 5th argument = size
0x0800B69A: r3 = r6 (address) ; r2 = word at arg+0, +4            ; buffer
0x0800B69E: r0 = [sp,#8] (rec[0x0C]) ; r1 = [sp,#4] (rec[0x0D])
0x0800B6A2: bl 0x0800F2A8                                        ; program(type, high, buf, addr, size)
0x0800B6DA: (non-0x5D path) trace + FUN_0800F75C(same argument shape)
```

So:

- **`P+0x31` = destination address** (or `0xFFFFFFFF` ⇒ `record+0x10` from the name lookup).
- **`P+0x2D` = payload size**, passed on the stack as the 5th argument of the program routine.
- **`P+0x2B` = expected checksum** (BE16), compared against `FUN_0800A136(buf, size)`.

`FUN_0800A136(buf, len)` is **not** a fill/memset. Instruction trace (`0x0800A136..0x0800A180`):

```
0x0800A14E: lsls r0,r4,#31 ; beq    -> assert if the pointer is odd
0x0800A15C: lsls r0,r4,#30 ; bne    -> non-word-aligned path (trace "OBS, this would be faster if
                                       source was dword aligned")
0x0800A160: r1 = len >> 2
0x0800A164: loop: ldmia r4!,{r2} ; eors r0,r2 ; subs r1,#1      ; word-wise XOR accumulate
0x0800A16E: r1 = r0 >> 16 ; r0 &= 0xFFFF ; r0 ^= r1
0x0800A174: r1 = r0 >> 8  ; r0 <<= 8     ; r0 += r1             ; fold to 16 bits
```

i.e. a **word-wise XOR checksum with a 16-bit fold** — CRC-like bookkeeping, *not* a signature. Its exact
relationship to the certificate body (which bytes, which padding) is determined by the caller: the range is
`word at arg+0 + 4` for `[sp,#12]` bytes, i.e. the request's data pointer plus a 4-byte skip.

Flash-layer argument shapes (verified prologues):

```
FUN_0800F1F2 (erase)  : r0 = rec[0x0C], r1 = rec[0x0D], r2 = start, r3 = end
                        0x0800F210: if (r2 >= 0x04000000 && r0 == 0) -> force r1 = 1   (window select)
                        then FUN_0800EF60(r0, r1) selects NOR vs MUXONENAND
FUN_0800F2A8 (program): r0 = rec[0x0C], r1 = rec[0x0D], r2 = buf, r3 = address,
                        stack[40] = size ; same >= 0x04000000 / r0 == 0 rule at 0x0800F2C6
```

## 5. Storage semantics: "store" vs "program"

### 5.1 Store = RAM TOC ("inhold")  [VERIFIED]

`0x0800BDCA` → on a matching `CERTIFICATE_NAME` sub-block:

1. `FUN_0800EC68(&type,&subtype)` fetches the certificate class (two bytes) — from loader state, not from the
   request.
2. `FUN_08010184(type, subtype, name)` returns a pointer to a **certificate record** (§5.5) or 0
   (`halt`/error).
3. Trace: `"Certificate found, copy to RAM TOC, size=0x%x, name:"` + the record's length (`record+0x14`) and
   the name string.
4. An entry is taken from the **static first slot** (`"First RAM TOC entry"`, the base of the RAM TOC at
   `0x0800C078`) or from the **first unused slot** of that same table (`"Add another entry to RAM TOC"`,
   `FUN_08008C36`), with `FUN_08008C0E` supplying the next free data offset (see the field list below).
5. Entry fields written: `entry[0] = data offset`, `entry[1] = certificate length`,
   `entry+0x14 = name[12]` (`FUN_08027C84`), then the certificate body is copied
   (`FUN_080104F4(record, entry+8+…, record[0x14])`), the entry is marked `0xFF`
   (`*(u8*)(entry+0x34) = 0xFF`), a counter at `*(0x0800C0B4+8)` is incremented, and the trace
   `"New entry created (at 0x%x (0x%x)), inhold:"` + `"Certificate copied"` is emitted.
6. A message is sent to the host: `FUN_0800887C(0x20, 0, entry, 0xEF)`.

Nothing in this path touches flash. The RAM TOC entry layout as far as established:

```
+0x00  u32  offset of this entry's data within the RAM TOC area (0x200 for the first static entry;
             later entries use FUN_08008C0E = max(existing offset+length) of the table)
+0x04  u32  certificate length
+0x08  ..   certificate body (length from +0x04)
+0x14  char name[12]
+0x34  u8   state (0xFF = in hold)
```

(VERIFIED: `+0x00`/`+0x04` stores, `FUN_08008C0E`'s use for later entries, and the `+0x34` state byte; the
copy destination is `entry[0] + 0x0800C078`, which is what makes `+0x00` an *offset*. The RAM TOC's own size
bound is not established.)

### 5.2 Program = erase + write at a host-supplied address  [VERIFIED]

`0x0800B3D6` with outer type `P+4 == 0x5D`, a matching checksum, and `FUN_0800A136`-verified size
(§4.6):

```
size     = BE32 at P+0x2D              ; payload size
checksum = BE16 at P+0x2B              ; expected checksum
addr     = BE32 at P+0x31              ; 0xFFFFFFFF -> addr = record+0x10 (named lookup)
if FUN_0800A136(buffer, size) != checksum:  -> accept? (equal goes on; unequal takes the error path)

record = FUN_08010184(type, subtype, name at P+0x1C)      ; when addr came from the sentinel
trace "Target address 0x%x, data size 0x%x"  (addr, size)

if strcmp(record, "NPC")==0 || strcmp(record,"R&D")==0 || strcmp(record,"VARIANT")==0 ||
   strcmp(record,"CCC")==0 || strcmp(record,"HWC")==0:
        if FUN_0800F1F2(record+0x0C, record+0x0D, record+0x10, record+0x10+record+0x14-1) != 0:
              trace "Erase old %s";  FUN_080103DE(record)
trace "Program..."
FUN_0800F2A8(record+0x0C, record+0x0D, buffer, addr, size)      ; 0x5D path
```

and for the non-`0x5D` case (0x0800B6DA) the same argument shape through `FUN_0800F75C`.

- `buffer` is `word at (handler arg) + 4` — the request's own data pointer, not a RAM TOC entry (§4.6).
- The **destination address** is either host-supplied (`P+0x31`) or the named record's `record+0x10`
  (sentinel `0xFFFFFFFF`). Both are *addresses in whatever address space the record resolved into*; whether
  that is flash or RAM is decided by `record+0x0D` (set when `address >= 0x04000000`, §5.6) and by the
  flash-layer selector `record+0x0C` (§4.6).
- `"NPC"`/`"R&D"` are reached through pool words (`0x0800B778 -> 0x0800AAAC`, `0x0800B77C -> 0x0800AAC4`),
  `"VARIANT"`/`"CCC"`/`"HWC"` through `adr` to inline strings at `0x0800B780/0x0800B788/0x0800B78C`. Those
  five names are exactly the per-phone record names the emulation notes place at `NOR 0x60000-0x7FFFF`
  (§7) — the loader is told *what* is old data by the certificate name it is writing.
- The `P+0x28 == 1` short path is the **APE data block** path: it prints `"APE data block"` (`0x0800A6B0`)
  and, when a loader-state flag is clear, `"ERROR, programming APE, but APE not alive"` (`0x0800A6C4`)
  instead of programming — the APE side is not reachable from the modem loader in that state.
- Return value: `0` on success, `0xFFFFFFFE` for "not this sub-block". This is a *synchronous* handler return;
  the messages the other handlers emit (`0x20`, `0x6`, `0x100`, `0x107`, `0x1CC`) report *asynchronous*
  operation status to the host and are not the same thing.

### 5.3 Restore  [VERIFIED]

`0x08009BE4` (`"Restose a certificate"`, `"Restoring…"` strings at `0x08009D3C`/`0x08009D54`) walks the RAM
TOC (`count` at `*(0x08009D38)`, entries at `*(0x08009D34)`, stride 0x20) and for each held entry:

```
record = FUN_08010184(0,0, entry+0x14)          ; look the name up again
len    = min(entry[1], record[0x14])
FUN_080104F4(record, 0x08009D70, 0x10000)       ; copy into a 64 KB staging buffer
FUN_08027A5C(entry[0] + base, 0x08009D70, len)  ; compare staged copy with the held copy
if equal:  entry[5] = 0xFF; count--
else:      FUN_080103DE(record); FUN_0801046A(record, entry[0]+base, len)   ; write back
```

Interpretation: "restore" re-establishes the loader's certificate directory from the RAM TOC copies.
Where `record` lives (loader file store vs flash window) was not resolved (§10). The `0x10000` staging buffer
and the `memcmp`-style comparison are VERIFIED; the meaning of `FUN_080104F4`'s second argument
(`0x08009D70`, a fixed buffer) is INFERRED.

### 5.4 Flash primitives used by the certificate path  [VERIFIED strings, function boundaries INFERRED]

The flash layer lives in `alg_flash.c` (its assertion strings are at `0x0800F3B0`) and contains, in order:

```
0x0800EE04  "28F640L18 (or similar) found"        NOR, Intel/Numonyx 64 Mbit
0x0800EE24  "Test for S29NS064J (or similar)..."  NOR, Spansion
0x0800F020  "Test for KFM1G16Q2M (or similar)..." MUXONENAND (Samsung 8 Gbit-class)
0x0800F068  "+++SET SECURE AREA"
0x0800F3D0  "Erase MUXONENAND flash, start and end: 0x%x, 0x%x"
0x0800F404  "Erase NOR flash, start and end: 0x%x, 0x%x"
0x0800F448  "Empty check NOR flash" / "AREA NOT EMPTY: 0x%x"
0x0800F4CC  "Write MUXONENAND flash"
0x0800F66C  "Write NOR flash" / "RESULT: 0x%x" / "WRITE ERROR: 0x%x"
0x0800F71C  "Erase NOR blocks, start and end: 0x%x, 0x%x"          (function at 0x0800F530)
0x0800FB2C  "Verify MUXONENAND flash" / 0x0800FB64 "Verify NOR flash"
0x0800FBA4  "ERROR, address out of flash range!"  "ADDRESS ERROR: 0x%x"
0x0800FBE0  "Block start and end: 0x%x, 0x%x"  "Type = 0x%x, index = 0x%x"
0x0800FDF0  "XSRPART5"  "Partition signature: %s"  "ERROR, repartioning failed!"
```

`FUN_0800F1F2(start, end)` (the erase the certificate path calls) issues a **range erase**; the trace
`"Erase NOR blocks, start and end: 0x%x, 0x%x"` at `0x0800F71C` is its NOR sibling. `"XSRPART5"` only exists
in the v11 build, consistent with v11 being the NAND ("XSR 1.5") algorithm. No cipher or hash primitive is
referenced anywhere in this file (no RSA/SHA/AES strings, no key-schedule-shaped code) — the loader writes
opaque bytes. [VERIFIED by string/function inventory; the "no crypto" conclusion is VERIFIED for *this file*]

### 5.5 Certificate record and directory  [VERIFIED shape, INFERRED backing]

`FUN_08010184(type, subtype, name)` (VA `0x08010184`):

```
if strlen(name) > 0xB  -> assert
if type == 0:  require a loader-state flag; type = 3 (fallback) else 0
if type == 3:  require another flag; type = 0
lookup   via FUN_08008BBC(name) / FUN_08008BF2(name)      (TOC walk, §5.6)
record = 0x0801064C (static)
record+0x00  name[12]
record+0x0C  u8  type
record+0x0D  u8  flag = (address >= 0x04000000)      ; set by the lookup (0x080103AA)
record+0x10  u32 base address
record+0x14  u32 length
record+0x18  u32 0
record+0x1C  u8 0
```

The same 32-byte shape is used by the RAM TOC walkers (`stride 0x20`, name at `+0x14`, state at `+0x34` in
the *TOC* case). Names are limited to 11 characters plus NUL — which is why the transport carries a
fixed 12-byte name field.

### 5.6 Name → address: the TOC walk behind `FUN_08010184`  [VERIFIED]

Revision 1 claimed "nothing in this image writes the directory base" and concluded that certificate bodies
"live in loader RAM". Both are **withdrawn**. The setter sits next to the readers, and the bases it is given
are TOC-resolved pointers, not RAM buffers.

#### 5.6.1 The setter (revision-1 error, corrected)

```
0x08008C08:  ldr  r1,[pc,#72]        ; literal at 0x08008C54 = 0x08035004
0x08008C0A:  str  r0,[r1,#0]         ; *(u32*)0x08035004 = r0      <- the base variable
0x08008C0C:  bx   lr
0x08008C54:  .word 0x08035004
```

Neighbours (all on the same variable): `0x08008BEC` = get base; `0x08008BBC(name)` = walk 32-byte entries,
`name` at `+0x14`, `0xFF` terminator; `0x08008BF2` = `base + entry[0x00]`; `0x08008C0E` = max
`entry[0]+entry[4]` over the table (the table's extent); `0x08008C36` = first unused slot. So
`0x08035004` holds the *current base pointer*; the variable is in RAM, its **pointee is wherever the base
points**, which the trace strings identify as the flash image (5.6.3).

#### 5.6.2 `FUN_08010184` = `file_open(name)`, three nested bases

`0x08010184` traces `"file_open(): %s"` (string at `0x0801027C`) and walks a TOC hierarchy:

```
0x080101FA: r6 = 0x1000 ; trace "NOR flash, search TOC from 0x%x" (0x080102EC)
0x08010208: bl 0x08008C08                      ; *** base = 0x1000 ***
0x0801020C: bl 0x08008BEC ; r1 = base + 0x14
0x08010214: strcmp("RAP3", r1)                 ; root-TOC magic at base+0x14
             else -> "No root TOC found from NOR" (0x08010314) -> fail
0x08010224: r0 = name "TOC" (0x080100C8) ; bl 0x08008BF2      ; resolve the sub-TOC entry
0x0801022E: r6 = entry + word[entry+0x00]      ; candidate base #1 (self-relative)
0x08010234: r7 = entry + word[entry+0x04]      ; candidate base #2 (self-relative)
0x08010238: trace "TOC sub image found (switch block structure)" (0x08010334)
0x08010240: bl 0x08008C08                      ; *** base = candidate #1 ***
0x08010244: r0 = "NOLO" (0x08010364) ; bl 0x08008BBC
0x0801024A: if (not found) { trace "Use auxiliary TOC #2"; 0x08010258: bl 0x08008C08 }  ; *** base = #2 ***
0x0801025C: bl 0x08008BBC(requested name)      ; final lookup in the selected base
0x08010262: if found -> 0x08010388 (build the record) else trace "File not found" (0x080100A4)
```

Record built on success (`0x08010388..0x080103BE`):

```
0x0801038C: FUN_08027C84(record, name)         ; name[12] -> record+0x00
0x08010392: record+0x0C = r5                   ; the CALLER's "type" (0 or 3), not from the entry
0x08010394: r0 = *(0x08035004)                 ; the base in force
0x08010398: r1 = word at entry+0x00 ; r3 = base + r1 ; record+0x10 = r3      ; *** body address ***
0x0801039E: r0 = word at entry+0x04  ; record+0x14 = r0                      ; *** body length ***
0x080103A8: record+0x18 = 0 ; record+0x1C = 0
0x080103AA: r1 = 1<<26 (0x04000000) ; record+0x0D = (address >= 0x04000000)
```

So the descriptor supplies `{address = base + word[+0], length = word[+4]}`, the base being whichever TOC
level was selected, and `record+0x0D` records whether that address is in the ≥64 MB window (which the flash
layer also tests; §4.6).

#### 5.6.3 What establishes the address space

- The initial base is the literal `0x1000` and is validated by the root-TOC magic `"RAP3"` at `+0x14`.
- The trace strings for this path name the device, not RAM: `"NOR flash, search TOC from 0x%x"`,
  `"No root TOC found from NOR"` (`0x08010314`), `"No root TOC found from MUXONENAND"` (`0x080100CC`),
  `"MUXONENAND not found, try NOR"` (`0x08010290`), `"NOR not found, try MUXONENAND"` (`0x080102B0`),
  `"Search for SWBL"`/`"SWBL found at 0x%x"` (`0x080100B8`/`0x08010140`).
- The two candidate bases come from words *inside the resolved TOC entry* (`+0x00`, `+0x04`), i.e. they are
  self-relative offsets within the same image, and the `"NOLO"` presence test chooses between them.

Conclusion (INFERRED, but from three independent statements): the named objects are resolved inside the
**flash image** the loader is working on (NOR, or MUXONENAND on the other path), through a multi-level TOC,
not from a loader-RAM file store. A *copy* is made into RAM only where a handler explicitly does so
(`"copy to RAM TOC"`, §5.1). What is **UNKNOWN** is the mapping of these low addresses (`0x1000`-relative)
onto the physical part, and whether the loader reads flash directly or a RAM-resident image of it.

## 6. Host → loader → storage call-path map

The required deliverable, as a map. Left column = Phoenix/JAF host, right = phone/loader side.

```
(1) Phoenix "flash a file" / "read certificate" operation
    |
    |  ta_security_impl.dll  (TSS security API)
    |    CSecImei::ReadCertificate      securityimei.cpp:2779-2800   req 1st byte 0xD5
    |    CSecImei::BB5ReadCertificate   securityimei.cpp:280-...     req 1st byte 0xD5
    |    CSecImei::WriteCertificate     securityimei.cpp:2818-2861   req 1st byte 0xC9
    |    (response accepted only if 1st byte == 0xD6 and BE16 @+2 == 0; payload = rest)
    v
(2) FlsXApi object  (ta_security_impl.dll, `FlsXApi::vftable`)
       FUN_10070110 loads "fls1wn32.dll" and binds:
         FLS1_BB5CertificateRequest   -> vtable +0x64
         FLS1_BB5CertificateProgram   -> vtable +0x68
         FLS1_BB5CertificateRead      -> vtable +0x6c
         FLS1_BB5CertificateErase     -> vtable +0x70
       calls go through FUN_100750C0(this, req, reqLen, ..., resp, ..., timeout=10000)
    v
(3) fls1wn32.dll  (NOT PRESENT in this tree — see §10)
    v
(4) Flash-loader protocol on the phone: 2nd bootloader (RAPIDOv1_2nd.fg) then the ALG payload
    (RAPIDOv11_algo.fg / RAPIDOv1_algo.fg) loaded at VA 0x08005000
    |
    |  ALG sub-block types on this path:
    |    0x2B  CERTIFICATE_NAME   -> 0x0800BDCA  store  (copy into RAM TOC, "inhold")
    |    0x27/0x28 certificate..   -> 0x0800B3D6  verify + erase-old + program at P+0x2D
    |    0x22  NPC/RD             -> 0x0800A9D8
    |    (read path)              -> 0x0800BB94  send  ("Send message to prommer...")
    |    group erase              -> 0x0800C220  refuses while certificates are held
    v
(5) Storage
      RAM:   the loader's RAM TOC (first slot at 0x0800C078, later slots from FUN_08008C36),
             data at entry[0] + 0x0800C078, state byte 0xFF = in hold
      FLASH: the address the host put at P+0x2D (BE32); erase via FUN_0800F1F2, program via
             FUN_0800F2A8 / FUN_0800F75C, NOR and MUXONENAND back-ends
```

The parallel ADL path (used by JAF/Phoenix when a flasher drives the loader directly):

```
ta_adl2_impl.dll FUN_1002b18c    "Asic %s: SEND_CERTIFICATE_REQUEST_BB5"
    builds ALG sub-block 0x2B, 15-byte payload {0,0,name[12],ver}
    transport: (**(code**)(*(int*)(this+8)+4))(pipe, req, resp, 15000)
    response: list of {u8 type, u8 len, data} extracted with FUN_10009F03
```

**Normal firmware service vs flash-loader operation.** The phone's *runtime* per-device reads (IMEI, product
data, PMM records) travel over ISI to the modem's own servers — `PN_SECURITY` resource `0x1B`,
`PN_PERMANENT_DATA` `0x23`, `NVD`, `Monitor 0x38` — and are answered by MCUSW. The paths in this document are
a different world: they only exist while a flasher owns the phone, they speak the loader's sub-block
protocol, and they are addressed by certificate *name*, not by device record id. Mixing the two is the main
source of confusion in the earlier notes. [VERIFIED for the host-side split; runtime/loader coexistence is
INFERRED]

---

## 7. Per-device storage areas — build-specific, not universal

The emulation notes place the per-phone data at **NOR `0x60000-0x7FFFF`** (NPC/VARIANT/HWC/R&D/CCC) and the
PMM record store at **`0xF00000-0xFFFFFF`**, with the PA directory at `0xB0000` for the studied RM-320 build.
Status here:

| Claim | Status |
|---|---|
| PMM = `0xF00000..0xFFFFFF`, 7×128 KB + 4×32 KB pages, 16-byte record headers, format in `n95-cmt-perm-data.md` | **PRIOR OBSERVATION** (verified there by a boot dump + a synthetic image the firmware accepted). Not re-tested here. |
| Per-phone records at `0x60000-0x7FFFF` | **PRIOR OBSERVATION**; independently corroborated by the loader's `"Erase old %s"` handling of `VARIANT`/`CCC`/`HWC` and by `"…for NPC certificate…"`, but the **addresses are host/partition-table choices, not loader constants** |
| PA directory at `0xB0000` = MCUSW VA `0xEFDD0000` | **PRIOR OBSERVATION**; here independently corroborated in MCUSW: the PA lookup walks 32-byte entries with the name at `+0x14` and a `0xFF` terminator (`FUN_f01e40b2`, see companion doc) |
| "the certificate area is `0x60000-0x7FFFF`" as a *loader* fact | **CORRECTED**: no loader code references those constants; `"Target address 0x%x"` comes from the request. The area is whatever the flasher's partition table says (`.fg` `PASUBTOC` / `PARTITION_INFO_BB5`), so the same loader build serves several layouts. |

The loader does contain a partition/volume notion (`"PARTITION IMAGE DATA, volume 0x%04x id 0x%04x, offset
0x%x size 0x%x"`, `"Partition signature: %s"`, `"XSRPART5"`, `"Block size 0x%x"`), i.e. **logical → physical
translation is table-driven inside the loader**; the tables are in the `PASUBTOC` partition and/or the second
sub-partition, whose records were not decoded (§10). Any statement of the form "certificates live at
`0xNNNNN`" must therefore be qualified with the *build* and the *flash file* it came from.

---

## 8. Authentication prerequisites, and what a "successful write" does not prove

- **Boot chain**: the `.fg` carries nine copies of the `{PASUBTOC, PA_LABEL}` declaration and nine 999-byte
  "PAPUB key hash request" records, i.e. one per Nokia root key slot. The loader is only reached after the
  boot ROM has accepted the chain OTP → PAPUBKEYS → signed 2nd/ALG. That is `PRIOR OBSERVATION` (documented
  in `fg-file-format.md`) and consistent with the nine-fold structure VERIFIED here; the certificate
  *verification* itself is not in this file.
- **What the loader checks** for a certificate write: sub-block type, version byte, the "in hold" state,
  name equality (`strcmp`), and `size(request) == size(record)`. That is all. [VERIFIED]
- **The one integrity check the loader does perform** is a **checksum**, in the generic data-block program
  handler: `"ERROR, data checksum fail, expected 0x%x, calculated 0x%x!"` (VA `0x0800A514`, used by the
  functions at `0x0800A2AA` and `0x0800A3D0`; the declaration table also lists a handler named
  `calculate_data_checksum`). It is a plain arithmetic/CRC-style check, not a signature. [VERIFIED strings
  and call sites; the algorithm's exact form is UNKNOWN]
- **What the loader does not do**: no signature check, no key handling, no per-device identity check. A
  return code of 0 from a program handler means "the bytes were erased and written", **not** "the phone will
  accept this certificate". [INFERRED from the code inventory, §5.4]
- **What decides acceptance later**: the boot ROM / PA (protected application) code in the modem's secure
  environment; that path is in the companion document. `UNKNOWN`: whether the phone validates the certificate
  area at boot, and with what key.
- **Explicit scope limit on the "no cryptography" question.** Three things would be needed to settle it, none
  of which is in this tree: (a) the other sub-partitions of the same `PASUBTOC` container (the tables at
  `0x08028CD0`, whose meaning is UNKNOWN), (b) the secure-gate implementations
  behind `0xF049C8C9` (per-chip ROM), (c) the phone-side consumers of these records. Until then, statements
  about cryptography must stay at "not established in the inspected path".

---

## 9. Contradictions / corrections to prior research

| Prior claim | Correction | Basis |
|---|---|---|
| "`0x20905 certificate_block_program_handler()` … these are code/data addresses" | They are **string** file offsets; the code is at `0x0800B3D6`, file `0x2092F`, and the trace string is `"----> certificate_block_program_handler()"` starting at `0x20905` | VERIFIED |
| "24-byte SHA-1" (`.fg` `0xE2`/`0xE3` "root key hash") | The 0xE2/0xE3 payloads are 24 bytes **as stored**, but nothing in this file hashes them; the field is an opaque 24-byte value. Calling it a "SHA-1" digest is at best an assumption | VERIFIED (no SHA code in the ALG) / claim UNKNOWN |
| "256-byte RSA-1024 signature" (`.fg` `0xE4`/`0xE5`) | The 0xE4/0xE5 payloads are ~1368/~996 bytes and are opaque here; the ALG contains no RSA code. The "1024-bit / 256-byte" label is unsupported by this file | VERIFIED by size + absence of crypto |
| "`store_certificate_request_handler` stores a certificate" | It copies into a **RAM** TOC ("inhold"); persistence is a separate `0x27/0x28` *program* step whose target address comes from the host | VERIFIED |
| "the per-phone certificate area is NOR `0x60000-0x7FFFF`" | True for the studied image's *layout*, but the loader hard-codes no such address; it is a partition-table choice | PRIOR + VERIFIED absence |
| "`ST_SECURITY_TEST` (0x5D) is the SEC 1B/09 test, i.e. `FUN_f01a3f6c`" | **The earlier note is correct in substance** and revision 1 of the companion doc wrongly contradicted it. The 0x5D record is `{fn 0xF016502D, "ST_SECURITY_TEST", 0x02, 0x5d}` at `0xF04B0C64`; that function issues `06 1B 00 09` and accepts only a reply with `[1] == 0x1C` and `[2] == 1`, which is exactly `FUN_f01a3f6c`'s reply. The link is a *message*, not a call, so a BL/BLX scan cannot see it. Revision 1's pairing was off by one record (it analysed `0xF0164DEC`, the power-key test) | VERIFIED / revision-1 error corrected |
| ".fg choice does not matter, the certificate handlers are shared" | **Corrected**: the two algorithm files carry *different* `0xD4` compatibility payloads (`hw` = `0x1003/0x1103/0x1203` vs `0x2003/0x2103`) and the RM-320's ASIC-ID/version is unknown; the match is **not established** (§2.5) | VERIFIED difference; match UNKNOWN |
| "`restore_certificates` at `0x3E10D`" is code | It is a **name string** in a handler/declaration table at VA `0x08028D00`; the implementation of "restore a certificate" is `0x08009BE4` | VERIFIED |
| "`send`/`store` handlers keyed by message ids `0x20/0x6/0x1CC`" | Those are *outgoing* message ids the handlers emit to the host; the handlers themselves are selected by sub-block type (`0x22/0x27/0x28/0x2B`) | VERIFIED |
| "nothing in the inspected loader writes `0x08035004`; certificate bodies must live in loader RAM" | **ERROR, withdrawn**: the setter is `0x08008C08` (`str r0,[*(0x08008C54)]`, literal `0x08035004`) and the bases fed to it are TOC-resolved pointers, not RAM buffers (§5.6). A RAM *variable* holding a base says nothing about where the pointee is | VERIFIED (revision-1 error) |
| "`P+0x2D` is the target address; `P+0x31` is a size/limit" | **ERROR, corrected**: `P+0x31` is the destination address (`0xFFFFFFFF` ⇒ named record's base), `P+0x2D` is the payload size, `P+0x2B` is an expected checksum compared against `FUN_0800A136` (a word-wise XOR fold, not a memset) | VERIFIED (§4.6) |
| "the `0x0828_xxxx` words are pointers into another executable sub-partition" | **Withdrawn**: pointer-shaped data in the declaration area at `0x08028CD0`; no code or data flow in the analysed ranges dereferences it, so the area is left as UNKNOWN data (§2.4) | VERIFIED bytes / interpretation withdrawn |
| "`.fg` selection does not matter / v11 assumed to be the phone's" | **Corrected**: local `RAPIDOv11_algo.fg` has no `0x1103` entry at all and the logged RM-320 ASIC ID needs `...01021103`; `RAPIDOv11_2nd.fg` is absent from this tree (§2.5) | VERIFIED sets + PRIOR corpus |
| Literal "`0x20905`" style offsets usable as load addresses | No: `VA = file_offset + K` with **odd** `K` (`0x07FEABF3` for v11, `0x07FEABDD` for v1) and `base = 0x08005000` | VERIFIED |

---

## 10. Unresolved questions and the evidence needed

1. **The dispatch that produces `P`, and the `0x2B` payload's leading two bytes.** `P = framed − 4` is
   supported by four field correspondences (§4: type `0x5D` at `P+4`, the `byte[1]==1` rule at `P+5`, the
   inner type at `P+6`, and the host length field `0x29..0x2C` at `P+0x2D`), but the wrapping code itself was
   not traced, and the correspondence fails for exactly one payload:
   the host writes `{0,0,name[12],ver}` (name at payload+2) while the store handler reads the name at
   payload+0. *Needed:* the loader's message/sub-block decoder (`FUN_0800C7A2` / `FUN_0800CCA6`
   neighbourhood, `VA 0x0800C700..0x0800CD00`) traced from its entry, or a captured loader exchange with a
   known certificate name (runtime — **not performed**).
2. **Where the TOC addresses live physically.** §5.6 pins the walk (base `0x1000`, magic `"RAP3"`, `"TOC"`,
   `"NOLO"`, descriptor `{offset,length}`), but not the mapping of those low addresses onto the NOR /
   MUXONENAND windows, nor whether the loader reads the part directly or a RAM image of it. *Needed:* the
   functions behind the flash layer's `FUN_0800EF60` (selector) and the readers used by
   `"NOR flash, search TOC from 0x%x"`; that is a bounded, in-image investigation.
3. **The checksum's exact coverage.** `FUN_0800A136` is a word-wise XOR fold (§4.6), but which bytes of the
   request it covers is fixed by the caller (`word at arg+0 + 4`, `size` bytes) and whether the host computes
   the same thing is `fls1wn32.dll`'s business — absent. *Needed:* that DLL, or a captured request whose
   checksum can be recomputed.
3b. **The `0xD4` matcher.** Not located (§2.5); the corpus now shows *what* is compared (the 8-byte tail of
   the 20-byte CMT ASIC ID) but not the code. *Needed:* the flashing engine that consumes the parsed table
   (not in this tree) — the comparison is generic and may live outside `ta_adl*`/`flasher`.
4. **`FUN_0800F2A8` / `FUN_0800F75C` internals** (program path). Their trace strings
   (`"Program..."`, `"Write NOR flash"`, `"Verify NOR flash"`) and their arguments are known; the exact
   address arithmetic inside (block alignment, page split for MUXONENAND) was not traced.
5. **`fls1wn32.dll`** — absent from this tree, so the host-side encoding of `0xD5/0xD6/0xC9` below the
   `FLS1_BB5Certificate*` exports is UNKNOWN. *Needed:* the DLL (plus `fls1wn32.dll`'s import/export table).
6. **Whether the 2nd loader or boot ROM touches the certificate area at all.** The 2nd stage carries no
   certificate-flavoured strings, which is *not* evidence that it does nothing of the kind (it is a loader;
   absence of strings proves absence of those strings only). Its reported job — erase/program the image and
   hand the algorithm over — is visible in its own traces (`"2nd_main.c: Receive algorithm"`,
   `"Algorithm address 0x%x"`). *Needed:* an instruction-level review of the 2nd stage's flash write paths
   with the certificate area in mind, and the boot ROM image (absent from this tree).
7. **Which algorithm file matches this phone** (§2.5) — and, consequently, the per-build function table for
   `RAPIDOv1_algo.fg` (same handler family, anchors `+0x1C`, own `K = 0x07FEABDD`).
   *Needed:* the device's reported ASIC-ID/version (hardware read — out of scope) and the comparison code
   (not in `ta_adl_impl`/`ta_adl2`/`flasher`), or a flasher log naming the chosen file.
8. **`RAPIDOv11_algo.fg`'s nine 999-byte records** (`0x18105 + n*0x3E7`) — content and purpose
   (PAPUB key hash requests, by analogy with `"Sub block: PAPUB_KEYS_HASH_REQ_BB5"`) — INFERRED only.
9. **`FUN_0800F1F2`'s NOR/MUXONENAND split.** Now partly resolved: the erase calls `FUN_0800EF60(a0, a1)`
   with `a0 = record+0x0C` and `a1 = record+0x0D` (the latter forced to 1 when the start address is
   `>= 0x04000000` and `a0 == 0`). What `FUN_0800EF60` does with that pair — and hence which device a given
   address lands on — was not traced.

A runtime experiment that *would* resolve (1)/(2)/(4) — driving the real loader with a `0x2B` sub-block and
dumping loader RAM — is **not performed** and is out of scope for this task.

---

## 11. Reproducing the static analysis

All steps are read-only and recreate only analysis artifacts.

```bash
FG=~/work/nokia-phoenix/JAF/flash/RAPIDOv11_algo.fg
sha256sum "$FG"                     # 5271f226…0739f (see §1)

# 1. anchor verification (string offsets)
python3 - <<'PY'
import re
d=open('~/work/nokia-phoenix/JAF/flash/RAPIDOv11_algo.fg','rb').read()
for s in [b'certificate_block_program_handler',b'send_certificate_request_handler',
          b'store_certificate_request_handler',b'CERTIFICATE_NAME',b'restore_certificates']:
    print(s, [hex(m.start()) for m in re.finditer(re.escape(s),d)])
PY
# 0x2090b 0x210df 0x212e3 0x21311 0x3e10d   (the '----> ' prefix starts 6 bytes earlier)

# 2. extract the mapped image and disassemble in *virtual* space (K = 0x07FEABF3, base 0x08005000)
python3 -c "d=open('$FG','rb').read(); open('/tmp/alg.img','wb').write(d[0x1A40D:])"
objdump -D -b binary -m arm -M force-thumb --adjust-vma=0x08005000 /tmp/alg.img > /tmp/alg_thumb.txt
grep -n "0x800bccc\|0x800bed0\|0x800b4f8" /tmp/alg_thumb.txt      # handler references

# 3. MCUSW (modem OS) — base 0xf0100000, Thumb
M=build/n95-cmt/mcusw_f0100000.bin
objdump -D -b binary -m arm -M force-thumb --adjust-vma=0xf0100000 \
         --start-address=0xf01a3f6c --stop-address=0xf01a4030 "$M"
```

Ghidra (optional, for decompilation): import `/tmp/alg.img` as raw binary (`ARM:LE:32:v5t`), rebase to
`0x08005000`, then force Thumb before analysis — a Java script through
`POST /run_script_inline` (`{"code": "...", "program": "..."}`; schema at `GET /mcp/schema`) that does
`clearListing(a,b)`, `setValue(TMode, a, b, 1)`, `DisassembleCommand(set,set,false)` per 0x600-byte window,
`CreateFunctionCmd`, and disables the "Non-Returning Functions - Discovered" analyzer (otherwise the trace
helper `0x08008954` is marked non-returning and every decompilation stops at the first call).
