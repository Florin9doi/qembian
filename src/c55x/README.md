# c55x: a TMS320C55x DSP core

A functional (not cycle-exact) interpreter and x86-64 recompiler for the C55x DSP core of the OMAP1510/1610/1710/2420. It's written
in plain C with no QEMU dependency, so a board can run the phone's own DSP program instead of a stand-in that
answers on the DSP's behalf. **Status:** every phone below runs its DSP program here by default (`--dsp stub` leaves it out, for comparisons). The Nokia 770's own DSP program boots, enables
its four gateway tasks, plays the start-up tune correctly and decodes video: the Video player shows OS 2005's
`IceAge2_trailer` (MPEG-4 and MP3) in real time on an i9-9820X (0.8 on a loaded host), see "Speed".

| File | What |
|---|---|
| `c55x.h` | API: `C55xBus` callbacks, registers, `c55x_step/run/reset/set_irq`, `c55x_decode/disas` |
| `c55x_ops.c/.h` | Opcode table: all 393 rows of SPRU374G Table 6-1, transcribed |
| `c55x.c` | Decoder (table compiled into mask/value per first byte), the interpreter and the general way ("Speed") |
| `c55x_deps.h` | What each instruction reads and writes: which parallel pairs need no copy of the registers |
| `c55x_x86.h` | The recompiler: DSP code to x86-64 |
| `../../tests/c55x/` | Host tests (`make -C tests/c55x check`) |
| `c55x_fused.c`, `c55x_fused.h` | The fused parallel pairs 88h-8Fh, rebuilt into their two instructions |
| `c55x_hwe.c/.h` | The video extensions behind COPR: 8x8 IDCT, half-pel interpolation |
| `c55x_boot.h` | When the board may start the DSP |
| `../qemu-ngage/hw/arm/nokia770_dsp.c` | The 770's board side: mailbox, timer, McBSP1 to QEMU audio, debug options |
| `../qemu-ngage/hw/arm/nokia770_dsp_dma.h` | The DSP's DMA controller and McBSP frame rate, pure and unit-tested |
| `../../tools/c55x/c55x_scan.c` | Decodes a DSP image's code (TI COFF) and reports coverage and branch checks |
| `../../tools/c55x/c55x_run.c` | Replays a memory snapshot of the 770's DSP on the host: traces, probes, sound to a file |
| `../../tools/c55x/c55x_vec.c`, `spru374_check.py` | Runs the worked examples of SPRU374G against the core |

| `../qemu-ngage/hw/arm/nokia770_dsp_bb5.h` | The BB5 phones' level 2.1 interrupts and SSI (voice and sound path) |
| `../../tools/c55x/doff2coff.py`, `dsp_rom.py` | DSP programs out of a phone's image; the DSP's mask ROM tables |

**BB5 phones** (Nokia 6630, 6680, N70, N72, N90): their DSP/BIOS Bridge loads the program and its nodes itself. Ring
tones equal ffmpeg's decode (correlation 0.9999; the N72's HE-AAC tone only below 8.5 kHz, the core decodes no SBR; the N90's mono tone
differs by a constant quarter of a sample, its resampler's). The 6630 records video, with sound that is **bit-exact** AMR 12.2 against
opencore-amrnb. In real time also while the video encoder runs (21.3 s of sound for a 21.0 s clip).

**Nokia 9500 and 7710** (OMAP1510): the same Bridge, but sound goes through DSP DMA and McBSP1 to the AIC23 codec, as
on the 770, clocked by the codec (docs/devices/nokia-9500-ra2/bring-up.md "Sound and video").

## Sources

- TI SPRU374G (mnemonic instruction set): Table 6-1 opcodes, Table 6-2 fields, and the per-instruction pages
  for RPTB, INTR and CALL.
- TI SPRU371F (CPU reference): status bits, memory-mapped register map, stack configurations, interrupt
  vectors, addressing modes and the M40/SATD/SXMD rules.
- **debauer/c55x_emulator** (MIT, https://github.com/debauer/c55x_emulator) is a C55x emulator for a Zen Touch
  player that runs TI dis55 text, not binary code. It has no decoder, so nothing of it is used for decoding.
  Its Rust core was used as a second opinion where TI's text is unclear. Code comments mark these places
  `[X debauer]`, and the ones adapted from it say "adapted from debauer/c55x_emulator, MIT, FILE":
  - CARRY of add and subtract (no-borrow convention, bit 31/39): agreed with mine.
  - CARRY of the `<< #16` forms (an addition only sets it, a subtraction only clears it): adapted, `expr.rs`.
  - `rnd()` with RDM=1, round to nearest even: adapted, `dsp.rs`.
  - SMUL: 8000h×8000h saturates only with SATD and always reports an overflow: adapted, `dsp.rs`.
  - dbl(Lmem): the addressed word is the MSW and the LSW is at address XOR 1 (it cites SWPU073E 3.3.2).
    Adapted from `mem.rs`; my first guess (MSW at the even address) was wrong for odd addresses.
  - Circular addressing (one wrap by ±BK; indexed forms wrap too) and the ARMS short forms: `addr.rs`, agreed.
  - Overflow tested on the full result against 32 or 40 bits: `dsp.rs saturate_acc`, agreed.

Markers in the code: `[V spru374/spru371 ...]` read in TI's text; `[X debauer]` cross-checked as above;
`[inferred]` a best guess with its reason; `[doubt]` an open question.

## Model

- **Program space**: 24-bit byte addresses. Instructions are 1–6 bytes, plus a 2-byte extension
  (`*abs16(#k16)`, `port(#k16)`, `*ARn(#K16)`, `*+ARn(#K16)`, `*CDP(#K16)`, `*+CDP(#K16)`) or a 3-byte one
  (`*(#k23)`), so up to 7 bytes.
- **Data space**: 23-bit word addresses. Words 0–5Fh are the CPU registers (the MMR map in `mmr_ptr`).
- **I/O space**: 16-bit, used through `port()`.
- **Parallel pairs**: the second instruction carries E=1. Both run against the same starting registers.
  Their register changes are merged bit by bit, and their memory writes are held until both have read.
- **RPT**: RPTC+1 executions. **RPTB/RPTBLOCAL**: two levels, BRC0, then BRC1 loaded from BRS1, with the
  end address taken from pmad. A branch out of a loop ends it.
- **Calls, interrupts, RETI**: the stack frames SPRU374 shows. Both slow-return stack modes are modelled
  (dual, and the 32-bit stack where SP and SSP move together); fast return through RETA/CFCT is a rough draft.
- **Address phase.** AADD/ASUB/AMOV/AMAR in a pair run before the partner reads its operands, but the partner's own
  addresses use the pointers from before the pair [verified: DSP/BIOS queue and semaphore code].
- **Post-modified pointers.** A second half that reads as data a pointer its partner post-modifies gets the new value
  [verified: the N800's sound mixer list, AMR; `reads_moved`]. The other way round occurs in no program [doubt].
- **ARMS** changes only single-operand pointers. The dual (Xmem/Ymem) modes ignore it, also inside a fused pair.
- **Decoded units** are cached by PC. An entry is compared with memory again at each `c55x_run` and after a DSP write
  into a line that holds decoded code.
- **Waiting loops.** `c55x_run` ends its slice when a loop comes back with the same registers and no write or I/O access:
  only the outside can end it (DSP/BIOS idles by polling IFR and IER).
- **IDLE**: stops `c55x_step` until an enabled interrupt arrives.
- **Unknown or unimplemented opcode**: `bus->trap(pc, bytes, why)` is called and the step returns
  `C55X_TRAP`. Nothing is ever silently skipped.

## Speed

One DSP program can run in three ways, with the same result to the bit:

1. **The general way** (`C55x.reference`): the original interpreter; every parallel pair works on copies of the whole register
   set. It is the reference for the tests, and still runs the rare pairs the others leave to it.
2. **The fast interpreter:** a pair whose halves don't touch each other's registers (`c55x_deps.h`) runs in place, and RAM is
   read and written through host pointers to its 4 KB pages (`C55xBus.page`). Used on hosts other than x86-64 and in the
   browser, or with the environment variable `C55X_JIT=0`; `-DC55X_NO_JIT` leaves the recompiler out of the build.
3. **The recompiler:** blocks of DSP code become x86-64 code. Frequent instructions are native, the rest call the
   interpreter's function for them. Blocks jump to each other directly; a block compares its code with memory when code
   may have changed, and several versions are kept per address, because the programs load overlays. A block ends early
   (`C55x.brk`) after I/O and after writes to CPU registers in memory or to code. Code is interpreted 16 times before a
   block is made of it (`jit_cold`): making one costs more than running the code once.

| Run (i9-9820X) | Original | Now |
|---|---|---|
| Core alone, snapshots of the 6630's and 770's video code | 10-14 million instructions/s | 83-87 |
| N800 OS 2008, MP3 | 0.33 of real time | 1.00, DSP thread about 60 % busy |
| 6630 recording video with sound | 3.8 s of sound for 10.8 s | complete, thread 53 % busy |
| 770 OS 2005, the video trailer | 0.17 of real time | 1.00 on an idle host (45 s of film in 45 s), 0.8 to 0.9 with other emulators running |

The trailer is the one case without headroom: on a slower or busy host its sound will stutter.

## Checks

| Check | Result |
|---|---|
| `make -C tests/c55x check` | 407,600 checks, 0 failed (most of them the IDCT against a reference) |
| `test_c55x_fast N SEED` (part of `check`) | random programs on the recompiler and the general way side by side: registers and memory equal in all but 2 of 1,680,000; those run into junk, a software interrupt that its partner XCCPART takes back |
| A decoded picture of the trailer against ffmpeg | frame 22, luma: differs by 3 at most, 0.15 on average (decoders may round the IDCT differently) |
| `make -C tests/c55x examples SPRU374_TXT=FILE` (the manual's text, not in the repo) | 105 worked examples, 96 agree; the other 9 are listed as errors of the manual; 24 not assembled |
| `make -C tests/c55x oracle` (TI's dis55/masm55, not in the repo) | 35,397 instruction lengths and 280 fused pairs of the 770's image, 0 differ |
| Start-up tune on the board | coherence with the source file 0.99 and more in every quarter second up to the fade-out |
| Tones through the DSP's converter, equaliser and compressor | 440, 1000, 3000 Hz: distortion and noise -37 to -41 dB |

`c55x_scan` on `avs_kernel.out`:

```
code sections: 15, 114838 bytes; decoded by linear sweep from 2222 symbols: 115075 bytes (100.2%)
instructions: 39916, unknown-opcode stops: 1, E-bit (parallel second halves): 2433
table rows: 396, implemented 395; rows used by this image: 258, of them implemented 258
dynamic-free static coverage: 39636 of 39916 instructions use an implemented row (99.3%)
PC-relative branches: 2792; target on an instruction start if base = next insn: 2749 (98.5%), base = this insn: 1004 (36.0%)
absolute P24 branches/calls: 1218, on an instruction start: 1218 (100.0%)
```

## On the 770 board

The DSP program runs on this core unless the board property `dsp=stub` (`src/qemu-ngage/hw/arm/nokia770.c`) asks for the
gateway stand-in. The glue is in `nokia770_dsp.c`, in the block "The DSP program itself on the C55x core":

- **Bus.** Program bytes and data words go through the existing `dsp_rd`/`dsp_wr`: internal RAM directly,
  the rest through the DSP MMU's TLB. Data word W is DSP byte 2W. The program byte at an even address is
  the halfword's high byte [verified: the words at 102A8h are the image's bytes 04 46 B3 E6].
- **Start.** RSTCT1 bit 2 (DSP_RST) stays set from the boot loader on, so there is no release edge to see.
  - The boot loader's small program (vector FFFE00h) starts once the vector reads the same, nonzero, on two
    polls in a row (`c55x_boot.h`: a single read once caught a half-written vector, BF AC C0 3F). It runs
    12 instructions to IDLE.
  - When the vector changes to the kernel's (0102A9h), `.text` may still be loading. The loader writes
    `.hwi_vec` as one section among others: started at once, a call into `.text` found zeros. So the change
    only arms a start, made when the ARM sends its first mailbox command (DSPCFG, 7000h) [inferred].
- **I/O space** (logged once per address with the PC when not modelled):
  - Mailbox: F800h A2D data, F802h A2D command, F804h/F806h D2A data/command, F80Ch-F810h full flags. Its interrupt is
    vector 5, a level that stays up until the DSP enters it: DSP/BIOS clears IFR while it starts, with DSPCFG waiting.
  - Timer 2800h-2804h: vector 23 every 1 ms while 2800h bit 0 is set [inferred].
  - DMA 0C00h: six channels of 32 registers. A channel without an event (ACPY2) copies its block at once when it is
    enabled. Elements of 8, 16 and 32 bits; vectors 9 and 20, 21, 14, 15 for channels 1 and 2-5 [verified: the running
    vector table], 18 for channel 0. Taking a register set clears ENDPROG; with auto-initialisation and no
    REPEAT the channel then waits until the program sets it again [V: `_DAD_FrameCompleted` does so for every block].
  - McBSP1 8C00h: the frame rate from SRGR1/2, a DMA event for each frame, the frames to QEMU's audio.
  - 1404h bit 2: the I-cache is on, follows ST3 CAEN.
- **Running.** The core has a thread and a lock of its own. A slice is 100 us of the DSP's own time: 19,200 instructions,
  192 MHz as the phone sets it (ARM_CKCTL 050Dh). With 50 MIPS the decoder never met the audio clock and
  `_VPDN_SyncClockTimer` dropped every frame. Late slices are made up for, 500 (50 ms) at most; after that DSP time runs slower
  than real time. The ARM side takes the lock for the mailbox and the MMU and gets it in the middle of a slice. The
  thread never asks for QEMU's lock: the ARM's interrupt and the start of the sound go through a bottom half.
- **Loaded code.** The core trusts its decoded units until a message from the ARM, a write of the DSP or its DMA into
  them, or 100 slices.
- A trap stops only the DSP. One is logged at each start (garbage vector ACC03Fh, before the loader has run) and is harmless.

### Debugging

Board options (environment): `N770_C55X_TRACE=1|ring`, `N770_C55X_STOP`, `N770_C55X_PROBE`, `N770_C55X_WATCH`,
`N770_C55X_DUMP` (described where `nokia770_dsp.c` reads them), and
- `N770_C55X_SNAP=FILE`: the DSP's 16 MB at the kernel's start;
- `N770_C55X_SNAPMSG=N:FILE`: memory, registers, I/O and DMA just before the ARM's Nth message; `cHH[/K]:FILE` before its Kth
  command HH (`c62` = the first TADD, `c3005` with the task number); with `+` before the colon, again before each later
  message until the DSP stops;
- `N770_C55X_SNAPTRAP=FILE`: the same when a trap stops the DSP;
- `N770_C55X_MIC=FILE` (BB5): the microphone, raw 16-bit mono at 8 kHz, looped; without it silence;
- `N770_C55X_PCM=FILE`: the frames sent to the codec, raw 16-bit stereo at 48 kHz.

`c55x_run` replays a snapshot in seconds instead of a 70 s boot (options in its source; `-D` logs each DMA start). `make
check` does not build it: name it (`make OUT=DIR DIR/c55x_run`). To send sound through the DSP
without the ARM: `-a -f`, and for each block `-l` with 0x800 words at word 218000h, `-l` with the shared buffer's header
`2, FFFFh, 1, 1, 1, 1, 3, 800h`, and `-m` with the buffer's number. A tone that isn't a multiple of 200 Hz shows faults
at the borders of the DSP's 240-sample blocks; a multiple hides them. Snapshots hold firmware: keep them out of the repo.

### Bugs that took long to find

Each has a regression test in `tests/c55x/test_c55x.c`.

| Symptom | Cause |
|---|---|
| `_MEM_alloc` fails, `78C0 00FE` to the ARM | 9Eh/9Fh XCC conditions its own pair, not the next instruction |
| Broken semaphores and queues, jumps into data | the address-phase order in pairs, see "Model" |
| Noise instead of sound | the 98h suffix of a dual MAC selects LO/HI(Cmem); ARMS applied to dual pointers of fused pairs |
| Music in wrong pieces | the third byte of a fused pair (9Ah) taken for the port-write qualifier: a load read an I/O port |
| 44.1 kHz sound at -21 dB distortion (9500, 7710) | the DMA model read the frame count live: the next block's, 839 or 840, changed the running one |
| N800: left and right exchanged in some runs | the board took the side from a count of all samples; now from the place in the DMA block |
| 9500: blank screen in 3 of 10 boots, `0102` to the ARM ("_MSG_toDSPFxn, no MSG frame available") | the recompiler made a block of all code at its first run, so the starting DSP fell behind the ARM's messages (`ra2_dsp_cold_code`) |
| ST1 read with M40 set | a dual MAC with "40" set the bit before it read its operands, one of which can be ST1 |
| Recompiler against the general way, one random program in 100,000 | with SATD and without SXMD a shift by 0 saturates too; a branch sees what its address-phase partner loads; a CDP moved by the partner (`run_regressions`) |
| 200 Hz modulation of everything | the DMA model kept ENDPROG set and played the half-buffer that the DSP was refilling |
| N800: stack overwritten by `_EAP_submix` | `MOV *AR3+ .. \|\| MOV XAR3,..` stored the old pointer, see "Post-modified pointers" |
| N800 OS 2008: MP3 runs but is silent | not the core: the tables are in the OMAP2420 DSP's mask ROM (`tools/c55x/dsp_rom.py`) |
| Video: trap at 11E69Fh, the 770 resets | fused pairs, COPR and MOV Smem,MDP05/MDP67 not decoded |
| Video: the decoder's TADD fails | MOV TAx,HI(ACx) left the low half of ACx |
| Video: jump to 080000h, a task's TCB overwritten | AADD/ASUB on a circular ARn did not wrap (the MP3 synthesis filter) |
| Video: `_ACPY2_wait` never ends | DMA channels without an event never ran |
| Video: black, sound runs | 50 MIPS: every frame came too late |
| Video: jump at the first picture | 8-bit DMA elements copied as 16-bit: the scaler's object overrun |
| Video: dots every 16 lines | COPR 2Bh (the IDCT's input overlaps its output) ignored |
| Video: green stripe at the right edge | `*AR2+` and `*AR2(T0)` in one instruction: the second address came after the first one's step |

The BB5 phones' AMR encoder (2026-12-24; `test_c55x.c` has a test per row). Found by comparing the recorded frames with opencore-amrnb's
for the same samples, parameter by parameter; `c55x_run -R ROM` replays a snapshot with the mask ROM in place (it is not in a snapshot):

| Seen | Cause |
|---|---|
| Recorded sound is noise, `Az_lsp` finds no roots | `*AR2+` as Xmem **and** Ymem stepped the pointer twice and Ymem read the next word |
| LSF indices nearly all 0 | a block repeat was left when XCC skipped its last instruction, so parameters lost the bits after their first 0 |
| Pitch lags too short, level halved | `MPYM T3 = Smem, T3, ACx` multiplied by the new T3 |

### 88h–8Fh: fused parallel pairs [verified: dis55/masm55 4.4.1]

They are in no TI opcode table (SPRU374G, SWPU067E Table 6-1), but they are real. TI's assembler encodes some
common parallel pairs as one opcode of 4–7 bytes, with the fields of the two instructions packed and partly
re-coded. For example, `8E 21 8B 10 C5 60` = `MOV XAR4,dbl(*AR1) || AADD T2,AR0` (the old stop at 101700h in
`_DEV_match`), and `8C 21 97 14 02` = `MOV T3,*AR1 || AADD #2,AR1`.

The word is regular, so `c55x_fused.c` rebuilds the two instructions by a rule (its head comment has the layout) and the core
runs them as an ordinary pair; the generated table of 188 forms is gone. `tools/c55x/fused_check.py` checks the rule against
dis55 on random words and on listings, so it does not depend on which phones' programs were read.

**Oracle** (`make -C tests/c55x oracle`, skipped without the CGT; it runs dis55 on the image):
- Instruction lengths: before, 307 of 35,397 lines differed (280 fused, 27 rarer fused forms); after, 0.
- The 280 fused lines' halves against masm55's encoding of dis55's half texts: 0 differ.
- `c55x_oracle -n` compares mnemonics. It found two table errors, both fixed:
  - Table 6-1 puts `MOV XAsrc,dbl(Lmem)` under EDh and `MOV RETA,dbl(Lmem)` as EBh `xxxx01xx`. dis55 and masm55
    have RETA at EBh `xxxx0100` and XAsrc at EBh `XSSS0101`. Every `MOV XARx,dbl(Lmem)` in the image (hundreds)
    had run as a RETA store.
  - `AMOV XACsrc,XACdst` (`14 1aaa0001 1bbb0001`, 0111 = XCDP) was missing.
  - The ~2,950 lines that remain differ only in naming (`MOV`/`MOV[40]`, `CMPU`/`CMP[U]`) or in dis55 printing
    an XCC prefix on the instruction line.

## Next steps

1. **Speed.** The 770's trailer needs about 80 million instructions per DSP second [inferred: instructions / DSP time of a run],
   just what the recompiler gives. Next: keep DSP registers in host registers across a block, and more instructions native
   (`c55x_run -B` times a snapshot). An ARM64 recompiler does not exist.
2. Recording: McBSP1 receive gives silence (770); the BB5 phones have `N770_C55X_MIC`, no host microphone yet.
3. I/O still only stored and logged: 0E00h-0E02h (DMA, global), 1400h/1403h, 2803h, 2C00h, 3000h, 3400h-3404h
   (watchdog), 4000h-4004h.
4. The N800 and N810 (OMAP2420) run their programs too, MP3 in real time. `lmsf` (87251461h, 87251261h; in the
   echo canceller, needs the microphone) is undocumented and traps.

## Open doubts

- `[verified]` 5Eh 80h: NOP_16 (dis55 4.4.1).
- `[verified]` 88h–8Fh: fused parallel pairs, derived with masm55/dis55 4.4.1 (see above).
- `[inferred]` The kernel's start is tied to the first ARM mailbox command; the real hardware may hold the
  DSP in another way (DSP_EN, an MPUI boot register) that this board doesn't model.
- `[doubt]` Where the qualifier bytes (`mmap` 98h, `port` 99h/9Ah, `.LR`/`.CR` 9Ch/9Dh) go: the code assumes
  they follow the instruction they qualify [verified from the image: `E6 6E 05 98` in the interrupt vectors].
- `[doubt]` E bit: the code assumes the second instruction of a pair carries it. This rests on the
  RPTBLOCAL notes in SPRU374. The 1,800 E=1 instructions in the image are consistent with it but don't
  prove it.
- `[doubt]` The layout of the 8 "loop context bits" saved on calls and interrupts. A private encoding is
  used, so it works only for code that doesn't read them.
- `[verified]` 9Eh/9Fh XCC/XCCPART condition the preceding instruction (pair); 96h/97h the next one.
- `[doubt]` A pair whose address-phase half loads CDP, DP or SP: its partner's address uses the new value; for ARn it uses the old
  one, as the programs need. No program seen does the former.
- `[doubt]` XCC with a label: modelled as plain XCC. XCCPART false still runs the address phase [verified: the sound code].
- `[doubt]` RPTCC is the one table row not modelled (it traps); the 770 image does not use it. PSHBOTH/POPBOTH are modelled with the low
  16 bits on SP and the high bits on SSP [inferred].
- `[inferred]` The A-unit SATA bounds, CARRY after MAX/MIN, TRAP keeping INTM, and DBGM/EALLOW on
  interrupt entry.
- `[inferred]` DMA interrupt vectors: channel 1 is 9 [verified: the program enables IER0 bit 9]; the other five follow the
  OMAP5910's table; 2-5 are verified, 0 is not. Memory-to-memory DMA takes no time.
- `[inferred]` One instruction or pair a cycle: memory stalls are not counted, so the DSP is faster than the real one.
- `[inferred]` COPR: the rounding of the half-pel forms and the IDCT's inner widths; COPR with an extended address.
- `[inferred]` The right channel is the exact inverse of the left (mono over the codec's two outputs as a bridge?).
- `[inferred]` The interrupt priority is "lowest vector first"; the real order is per device.
- `[inferred]` The sign extension for `MOV K8, Smem` and the 17-bit high operand of an accumulator in
  MPY/MAC (bits 32–16).
- `[doubt]` The C54x compatibility mode (C54CM=1, the reset value) is covered only for `*(ARn+AR0)` and the
  sign test. The 770's kernel is native C55x code, which probably clears C54CM early [inferred].
