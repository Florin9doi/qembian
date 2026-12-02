/* xd.h: the guest instruction decoder of the hosted-arm64 translator (module `decode`, plan.md 5.2, 5.8).
 *
 * One guest instruction (ARM, Thumb-1, the Thumb BL/BLX pair, VFPv2) at a guest address -> one fully explicit
 * xd_insn: the IR lifter never looks at instruction bits again. ARMv5TE + ARMv6K User mode as the ARM1176
 * implements it. The tables behind xd_decode() are generated from arm.isa by tools/xlat/gen_decoder.py (gen/);
 * the per-op operand contract is generated into gen/xd_ops.h next to each op. C11, freestanding, no state.
 *
 * General operand rules (every op):
 *  - Registers are 0..15, XD_REG_NONE when unused. ARM pc reads give addr+8, Thumb addr+4: `pc_read` holds that
 *    value, so a lifter needs no ISA knowledge for a register operand equal to 15 (XD_F_READS_PC tells it one is).
 *    ARM `str pc` / `stm` with pc store addr+8 on the ARM1176 [inferred: ARM11 TRM, "STR PC" = +8].
 *  - rd is the destination, or the transferred register of a single load/store (Rt), or the core register of a
 *    VFP transfer. rn first source / base / Rt2 of a 64-bit VFP transfer; rm second source (for STREX* the stored
 *    register Rt); rs multiply operand; ra accumulator; rdhi/rdlo 64-bit results; rt2 the second register of
 *    ldrd/strd/ldrexd/strexd (always rd+1 / rm+1).
 *  - Shifter: `imm` holds an ARM data-processing immediate already rotated; XD_F_IMM_CARRY means the rotation was
 *    nonzero, so a flag-setting logical op sets C = imm bit 31 (else C is unchanged). Register operand rm is shifted by
 *    `shift`: type NONE (immediate operand), LSL/LSR/ASR/ROR with `amount` (immediate encodings already normalised:
 *    lsr/asr #0 are 32, ror #0 is RRX with amount 1, lsl #0 = unshifted) or by register (`rs` != XD_REG_NONE:
 *    amount = bottom byte of that register, `amount` field 0). Extends (sxt*, uxt*) use ROR by 0/8/16/24.
 *  - Branch targets are absolute (`target`), Thumb BL pair combined, BLX imm target already Align(.., 4) with
 *    XD_F_ISA_SWITCH. Indirect branches (XD_F_INDIRECT) have target 0 (except Thumb `bx pc`: target = pc_read).
 *  - Memory: `mem` (kind IMM/REG/MULTI). Address = base (+/- offset or shifted index) when pre, else base;
 *    wback: base is written with base +/- offset (post-indexed always writes back). Literal loads (base = pc,
 *    XD_F_LITERAL) have the absolute address in mem.addr (Align(pc,4) in Thumb). MULTI: `count` transfers of `size`
 *    bytes, IA (add=1 pre=0), IB (1,1), DA (0,0), DB (0,1); registers in `reglist` (VFP: vd .. vd+count-1).
 *  - VFP registers: vd/vn/vm are s0..s31 or d0..d15 by their bit in `vdbl` (XD_VD_DBL/XD_VN_DBL/XD_VM_DBL).
 *  - Unpredictable encodings decode to the instruction ARM1176 executes with XD_F_UNPREDICTABLE set; should-be
 *    bits that do not match are ignored by ARM1176 (XD_F_SBO_IGNORED). Privileged, Thumb-2, NEON, ARMv7-only,
 *    VFPv3 and unallocated encodings decode to XD_OP_UNDEFINED with a reason; `form` still names the entry.
 */
#ifndef XD_H
#define XD_H

#include <stdint.h>

#include "gen/xd_ops.h"   /* enum xd_op (+ the operand contract of each op), XD_FORM_COUNT */

#define XD_REG_NONE 0xFFu
#define XD_COND_AL  14u

typedef enum xd_status {
    XD_OK = 0,             /* *out filled (possibly with XD_OP_UNDEFINED and a reason) */
    XD_NEED_MORE = 1,      /* not enough bytes: ARM word, Thumb halfword, or the second half of a BL/BLX pair */
    XD_BAD_ARGUMENT = 2    /* null pointer, misaligned address for the ISA, unknown ISA */
} xd_status;

typedef enum xd_isa { XD_ISA_ARM = 0, XD_ISA_THUMB = 1 } xd_isa;

typedef enum xd_undef {
    XD_UNDEF_NONE = 0,
    XD_UNDEF_UNALLOCATED,  /* no ARMv6K encoding (Undefined Instruction exception on the ARM1176) */
    XD_UNDEF_THUMB2,       /* a 32-bit Thumb-2 encoding (incl. a BL prefix not followed by a suffix) */
    XD_UNDEF_NEON,         /* Advanced SIMD */
    XD_UNDEF_ARMV7,        /* ARMv6T2/ARMv7-only (movw/movt, bitfields, barriers as instructions, cbz, it, ...) */
    XD_UNDEF_VFPV3,        /* VFPv3 forms or d16-d31 */
    XD_UNDEF_PRIVILEGED,   /* not allowed in User mode (rfe/srs/smc, ldm^/stm^, movs pc, CP15 other than TPIDR/barriers) */
    XD_UNDEF_COPROC,       /* a coprocessor the guest does not have */
    XD_UNDEF_COUNT
} xd_undef;

typedef enum xd_shift_type {
    XD_SH_NONE = 0, XD_SH_LSL, XD_SH_LSR, XD_SH_ASR, XD_SH_ROR, XD_SH_RRX
} xd_shift_type;

typedef enum xd_mem_kind { XD_MEM_NONE = 0, XD_MEM_IMM, XD_MEM_REG, XD_MEM_MULTI } xd_mem_kind;

/* xd_insn.flags */
#define XD_F_S             (1u << 0)   /* sets NZCV (or N Z only, as the op's contract says) */
#define XD_F_COND          (1u << 1)   /* cond != AL */
#define XD_F_WRITES_PC     (1u << 2)
#define XD_F_READS_PC      (1u << 3)   /* a register operand (or stored register) is r15: value pc_read */
#define XD_F_BRANCH        (1u << 4)   /* changes the flow (when its condition passes) */
#define XD_F_LINK          (1u << 5)   /* writes lr with the return address */
#define XD_F_EXCHANGE      (1u << 6)   /* interworking: the target's bit 0 selects ARM/Thumb */
#define XD_F_ISA_SWITCH    (1u << 7)   /* always switches ISA (blx imm, lone blx suffix) */
#define XD_F_INDIRECT      (1u << 8)   /* target from a register or memory */
#define XD_F_MEM_READ      (1u << 9)
#define XD_F_MEM_WRITE     (1u << 10)
#define XD_F_EXCLUSIVE     (1u << 11)  /* ldrex/strex family: uses the reservation (plan 5.3) */
#define XD_F_UNPREDICTABLE (1u << 12)  /* ARM UNPREDICTABLE: decoded as the ARM1176 executes it */
#define XD_F_SBO_IGNORED   (1u << 13)  /* should-be-one/zero bits did not match; ARM1176 ignores them */
#define XD_F_IMM_CARRY     (1u << 14)  /* rotated immediate: shifter carry-out = imm bit 31 */
#define XD_F_LITERAL       (1u << 15)  /* pc-relative memory access: mem.addr is the absolute address */
#define XD_F_SPLIT_BL      (1u << 16)  /* a lone Thumb BL/BLX half (ARM1176 executes the halves separately) */
#define XD_F_USER_NOP      (1u << 17)  /* no architectural effect in User mode (cps) */
#define XD_F_VFP           (1u << 18)  /* VFP instruction (needs FPEXC.EN; reads/writes FPSCR as its contract says) */
#define XD_F_SETS_Q        (1u << 19)  /* may set CPSR.Q */
#define XD_F_SETS_GE       (1u << 20)  /* writes CPSR.GE[3:0] */
#define XD_F_MSR_IMM       (1u << 21)  /* MSR source is imm3 (else rm) */
#define XD_F_IMM_OPERAND   (1u << 22)  /* Thumb ALU op: second operand is imm, not rm */
#define XD_F_FLDMX         (1u << 23)  /* FLDMX/FSTMX: odd imm8, one extra (format-unknown) word */

/* xd_insn.vdbl */
#define XD_VD_DBL 1u
#define XD_VN_DBL 2u
#define XD_VM_DBL 4u

/* xd_decode options */
#define XD_OPT_SPLIT_BL 1u   /* Thumb: a BL prefix that is last in the buffer or not followed by a suffix decodes
                                alone (XD_OP_BL_PREFIX) as the ARM1176 executes it, instead of XD_NEED_MORE /
                                XD_UNDEF_THUMB2 */

typedef struct xd_shift {
    uint8_t type;      /* xd_shift_type */
    uint8_t amount;    /* immediate amount 0..32 (normalised, see above) */
    uint8_t rs;        /* shift by register (bottom byte), or XD_REG_NONE */
} xd_shift;

typedef struct xd_mem {
    uint8_t kind;      /* xd_mem_kind */
    uint8_t base;      /* base register (13 for Thumb sp forms, 15 for literals) */
    uint8_t index;     /* index register (kind REG) or XD_REG_NONE */
    uint8_t size;      /* bytes per element: 1, 2, 4, 8 */
    uint8_t sign;      /* sign-extending load */
    uint8_t add;       /* 1: + offset / increment; 0: - offset / decrement */
    uint8_t pre;       /* 1: offset applied before the access (IB/DB for MULTI) */
    uint8_t wback;     /* base register written back */
    uint8_t user;      /* ldrt/strt family (User-mode access; same as normal for user code) */
    uint8_t count;     /* MULTI: number of transfers */
    xd_shift ishift;   /* shift applied to the index register */
    uint32_t offset;   /* immediate offset magnitude, already scaled */
    uint32_t addr;     /* XD_F_LITERAL: absolute address of the access */
} xd_mem;

typedef struct xd_cp {
    uint8_t num, opc1, crn, crm, opc2;   /* CP15 mcr/mrc forms that are decoded (TPIDR, barriers) */
} xd_cp;

typedef struct xd_insn {
    uint32_t addr;     /* guest address of the first byte */
    uint32_t raw;      /* ARM word; Thumb halfword; BL/BLX pair and Thumb-2: first halfword << 16 | second */
    uint32_t pc_read;  /* the value a read of r15 gives: addr + 8 (ARM) / addr + 4 (Thumb) */
    uint32_t flags;    /* XD_F_* */
    uint32_t imm;      /* op-specific immediate (contract per op in gen/xd_ops.h) */
    uint32_t imm2;     /* second immediate (msr: spsr bit; cps: mode or 0xff; adr: offset) */
    uint32_t imm3;     /* third immediate (msr imm: the rotated value) */
    uint32_t target;   /* absolute branch target, or 0 for indirect branches */
    uint16_t op;       /* xd_op */
    uint16_t form;     /* entry of arm.isa that decoded it (xd_form_name) */
    uint16_t reglist;  /* ldm/stm/push/pop register list (bit n = rn) */
    uint8_t size;      /* 2 or 4 bytes */
    uint8_t isa;       /* xd_isa of the instruction */
    uint8_t cond;      /* 0..14; AL (14) for unconditional instructions; Thumb b<cond> carries its own */
    uint8_t undef;     /* xd_undef (XD_OP_UNDEFINED only) */
    uint8_t rd, rn, rm, rs, ra, rdhi, rdlo, rt2;
    uint8_t vd, vn, vm, vdbl;
    xd_shift shift;
    xd_mem mem;
    xd_cp cp;
} xd_insn;

/* Decode one instruction at guest address `addr` from `bytes` (guest memory starting at addr, little-endian),
 * `avail` bytes readable. ARM needs 4 bytes, Thumb 2, or 4 for a BL/BLX prefix (else XD_NEED_MORE unless
 * XD_OPT_SPLIT_BL). Never reads beyond avail. */
xd_status xd_decode(uint32_t addr, xd_isa isa, const uint8_t *bytes, uint32_t avail, uint32_t options,
                    xd_insn *out);

const char *xd_op_name(uint32_t op);        /* "ADD", "UNDEFINED", ...; "?" when out of range */
const char *xd_form_name(uint32_t form);    /* "arm.ADD_imm", ...; "?" when out of range */
const char *xd_undef_name(uint32_t undef);  /* "NONE", "THUMB2", ... */
const char *xd_status_name(uint32_t status);

#endif /* XD_H */
