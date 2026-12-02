# decode: the guest instruction decoder (`xd_`, hosted-arm64 P2)

`xd_decode(addr, isa, bytes, avail, options, &insn)` turns one guest instruction into an `xd_insn` (xd.h) that the
IR lifter lowers without looking at bits again. ARM, Thumb-1 (16-bit), the Thumb BL/BLX pair, VFPv2.

| file | what |
|---|---|
| `arm.isa` | the description of the instruction set: the only place encodings are written down |
| `xd.h` | public header: `xd_insn`, flags, status, undefined reasons, general operand rules |
| `gen/xd_ops.h` | generated: `enum xd_op` with each op's operand contract (forms, members set, flags, semantics) |
| `gen/xd_gen.inc` | generated: mask/value per form, bucket candidate lists, per-form field fill |
| `xd_decode.c` | hand-written control only: byte reading, the BL pair rule, defaults, post-pass |
| `tests/xd_dump.c` | host test tool: decodes stdin lines, prints every member |

**Generated files are committed** (`gen/`), and `tests/xlat_decode_test.py` fails when they are stale
(`gen_decoder.py --check`). Reason: the translator is compiled by several builds (phone process, `symxlat`,
tests, later an Android NDK build) that should not each need the Python step; the generated tables are also
reviewed in diffs when `arm.isa` changes.

## Description format (`arm.isa`)

One `form` per encoding form; first match in file order wins (the generator checks that no form is shadowed):

```
form arm.LDREXD arm LDREXD                          name, table (arm | thumb | thumb32), op
  bits  cond:4 0001 1 011 Rn:4 Rd:4 {1111} 1001 {1111}   0/1 literal, - don't care, {..} should-be, name:N field
  when  C-EXPR                                      extra match condition (cond never matches 1111 implicitly)
  set   rd=Rd; rt2=Rd+1; mem.base=Rn; ...           xd_insn members, C expressions on fields, addr, pc, w
  flags MEM_READ; EXCLUSIVE; UNPREDICTABLE=Rn==15   XD_F_*, always or when the expression holds
  undef VFPV3 if D                                  decode to XD_OP_UNDEFINED with that reason (or always)
  asm   {op}{c} {rd}{pair}, {mem}                   llvm-style text for the oracle test
  sem   one line of semantics + reference (ARM DDI 0100I section)
  example HEX ...                                   extra encodings for the enumerator (catch-all forms)
```

`foreach A/B in a1/b1 a2/b2 ... end` expands text (nestable); `part NAME` blocks are inserted with `include NAME`
(their `bits` lines are merged into the form's pattern: e.g. the compare ops' S = 1 and Rd should-be-zero).
Numbers with a leading zero are refused (octal in C). Helpers available in expressions: `xd_sext`, `xd_ror`,
`xd_sel`, `xd_align4`, `xd_popcount`, `xd_sh_type`, `xd_sh_amt` (C in xd_decode.c, Python twins in the generator).

The generator (`tools/xlat/gen_decoder.py`) also has a Python model of the same description. The tests compare the
C decoder with it on all 65536 halfwords, 35000 random words and the enumerated encodings (every field).

## Operand contract (summary; per op: gen/xd_ops.h)

- `rd` destination or transferred register (Rt), `rn` first source/base, `rm` second source (STREX*: the stored
  register), `rs` multiply operand / shift register, `ra` accumulator, `rdhi:rdlo` 64-bit, `rt2` = Rt+1 of the
  doubleword forms. Unused registers are `XD_REG_NONE`. `pc_read` is what r15 reads as (addr+8 / addr+4).
- Shifter: `imm` already rotated, `XD_F_IMM_CARRY` when the rotation is nonzero (logical S-ops: C = imm bit 31);
  `shift` normalised (lsr/asr #0 = 32, ror #0 = RRX amount 1, by register: `shift.rs`).
- Branches: absolute `target`; Thumb BL pair combined; BLX imm aligned, `XD_F_ISA_SWITCH`; indirect ones
  `XD_F_INDIRECT` (+ `XD_F_EXCHANGE` when bit 0 picks the state: bx, blx reg, ldr pc, ldm/pop with pc).
  ALU writes to pc (ARM `mov pc, rX`, Thumb `mov/add pc, rX`) do not interwork on ARMv5/v6.
- Memory: `mem` kind IMM/REG/MULTI, base, index (+ishift), add, pre, wback, size, sign, user (T forms), count;
  literal loads have `XD_F_LITERAL` and the absolute `mem.addr` (Thumb: Align(pc, 4)).
- `msr`: `imm` = field mask (8 f, 4 s, 2 x, 1 c), `imm2` = SPSR bit, source `rm` or `imm3` (`XD_F_MSR_IMM`);
  User mode writes only NZCVQ, GE and E. `cps` has `XD_F_USER_NOP`.
- VFP: `vd/vn/vm` numbers with `vdbl` bits (XD_VD_DBL 1, XD_VN_DBL 2, XD_VM_DBL 4); d16-d31 -> UNDEFINED VFPV3.
- CP15: `MRC_TPIDR` (imm 2 TPIDRURW / 3 TPIDRURO), `MCR_TPIDRURW`, barriers `DSB`/`DMB`/`ISB` (c7 forms); any
  other CP15 access is UNDEFINED PRIVILEGED.
- Thumb BL/BLX prefix followed by a suffix: one 4-byte instruction. Prefix as the last halfword: `XD_NEED_MORE`
  (the caller reads the next page and calls again). Prefix followed by anything else: UNDEFINED THUMB2 (size 4),
  or with `XD_OPT_SPLIT_BL` the ARM1176 behaviour (`BL_PREFIX` alone, lr = pc + offset). Lone suffixes decode as
  `BL_SUFFIX` / `BLX_SUFFIX` (branch via lr) with `XD_F_SPLIT_BL`.

## Numbers (2026-12-01)

- `arm.isa`: 393 forms (after `foreach` expansion; about 150 written entries), 212 ops.
- Enumerator: about 18600 encodings (edge field values, should-be mismatches), all decoded to their form with
  every expected field.
- llvm-mc 23 oracle (armv6k / thumbv6k + vfp2) over the enumerated encodings: about 14950 agree; the rest are
  explicit exception classes in the test (llvm rejects UNPREDICTABLE / should-be mismatches the ARM1176 executes,
  privileged and foreign-coprocessor forms llvm decodes and we stop on, lone BL halves, llvm aliases).
- 808 census coverage (`insn_census.py --encodings`): 1,099,759 distinct reached user-side encodings (637,445 ARM,
  42,412 Thumb 16-bit, 419,902 Thumb pairs) in 214 classes, **all decoded** except 2 known exceptions
  (drtaeabi.dll +0x5c `vstmia r0, {d16-d31}` and +0x74 `vldmia r0, {d16-d31}`: exported VFP-D32 save/restore
  helpers, UNDEFINED VFPV3 on the ARM1176, as on the phone). 152 ops are reached.
- llvm oracle over every reached 808 encoding (`XD_CENSUS_SAMPLE=0`): 1,099,749 agree, 8 UNPREDICTABLE (MVN with a
  nonzero Rn, words 0xe1e1e1e0 .. 0xe1efe1ee: a byte table reached as code [inferred]) rejected by llvm, 2 both undefined.

Bugs the checks found while writing it (each has a regression test): BLX pair offset scaled by 2 instead of 4
(llvm oracle), Thumb SETEND E bit (llvm oracle), ARMv7 ubfx/sbfx catch swallowing `ldr rX, [rY, rZ, shift]`
(808 coverage report).

## Open doubts

- [inferred] SBZ/SBO mismatches execute as the normal instruction on the ARM1176 (`XD_F_SBO_IGNORED`). The P0
  notes say the N95 ROM had one such CLZ/BX; none is reached on the 808. Check on the phone if one ever matters.
- [inferred] UNPREDICTABLE encodings are decoded as their nearest defined reading (flag set); e.g. ldm with the base
  in the list and writeback, stm with a non-lowest base, register lists past s31/d15, odd ldrexd Rt. The 808 reaches
  only 8 (the MVN byte table above). The lifter may stop on `XD_F_UNPREDICTABLE` instead.
- [inferred] `bxj` behaves as `bx` (Jazelle disabled for user code); never reached.
- [inferred] every ARM hint number above 4 runs as a nop on the ARM1176 (llvm names some as ARMv8 hints).
- [doubt] A BL prefix followed by a non-suffix halfword is UNDEFINED THUMB2 by default, although the ARM1176 would run
  the prefix alone and continue: `XD_OPT_SPLIT_BL` gives that reading. None is reached by the 808 census.
- [doubt] `ldm^`/`stm^`, `movs pc`/`subs pc, lr` (exception return) and `mrs/msr spsr` are UNPREDICTABLE in User mode;
  the first two decode as UNDEFINED PRIVILEGED (stop), the SPSR forms as MRS/MSR with UNPREDICTABLE. None is reached.
- [doubt] VFP short vectors (FPSCR.LEN != 0) are not decoded statically: an op's register numbers are the scalar
  reading; plan 5.3 leaves short vectors to `helpers/`. FLDMX/FSTMX (odd imm8) are flagged `XD_F_FLDMX`.
- [doubt] `vmrs rX, fpsid` decodes as allowed in User mode, `fpexc` as UNDEFINED PRIVILEGED; on the ARM1176 FPSID may
  also be privileged. Not reached on the 808.
- [doubt] other CP14 user accesses (debug DSCR reads) decode as UNDEFINED COPROC; none reached.
