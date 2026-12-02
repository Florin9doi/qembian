/* xd_decode.c: dispatch of one guest instruction to the generated tables (gen/xd_gen.inc from arm.isa).
 * Hand-written here: reading the bytes, the Thumb BL/BLX pair rule, defaults and the post-pass (COND, READS_PC,
 * clearing an UNDEFINED result). No decode table lives in this file (plan.md 5.8.5). */
#include "xd.h"

/* field helpers used by the generated fill code (their Python twins are in tools/xlat/gen_decoder.py) */
static inline uint32_t xd_sext(uint32_t v, uint32_t bits)
{
    uint32_t m = 1u << (bits - 1u);
    v &= (m << 1) - 1u;
    return (v ^ m) - m;
}

static inline uint32_t xd_ror(uint32_t v, uint32_t n)
{
    n &= 31u;
    return n ? (v >> n) | (v << (32u - n)) : v;
}

static inline uint32_t xd_align4(uint32_t v) { return v & ~3u; }

static inline uint32_t xd_popcount(uint32_t v)
{
    uint32_t n = 0;
    for (; v; v &= v - 1u)
        n++;
    return n;
}

/* ARM immediate shift: type 0..3 + imm5 -> xd_shift_type / normalised amount (lsr/asr #0 = 32, ror #0 = rrx) */
static inline uint32_t xd_sh_type(uint32_t type, uint32_t imm5)
{
    return type == 3u ? (imm5 ? XD_SH_ROR : XD_SH_RRX) : type + 1u;
}

static inline uint32_t xd_sh_amt(uint32_t type, uint32_t imm5)
{
    if (type == 0u)
        return imm5;
    if (type == 3u)
        return imm5 ? imm5 : 1u;
    return imm5 ? imm5 : 32u;
}

#define xd_sel(c, a, b) ((c) ? (a) : (b))

#include "gen/xd_gen.inc"

typedef enum { XD_T_ARM = 0, XD_T_THUMB = 1, XD_T_THUMB32 = 2 } xd_table;

static uint32_t xd_bucket(xd_table t, uint32_t w)
{
    switch (t) {
    case XD_T_ARM:
        return xd_bucket_arm[((uint32_t)((w >> 28) == 0xFu) << 12) | (((w >> 20) & 0xFFu) << 4) | ((w >> 4) & 0xFu)];
    case XD_T_THUMB:
        return xd_bucket_thumb[(w >> 6) & 0x3FFu];
    default:
        return xd_bucket_thumb32[(w >> 22) & 0x3FFu];
    }
}

static void xd_defaults(xd_insn *o)
{
    uint8_t *p = (uint8_t *)o;
    for (uint32_t i = 0; i < sizeof *o; i++)
        p[i] = 0;
    o->cond = XD_COND_AL;
    o->rd = o->rn = o->rm = o->rs = o->ra = o->rdhi = o->rdlo = o->rt2 = XD_REG_NONE;
    o->shift.rs = XD_REG_NONE;
    o->mem.base = o->mem.index = o->mem.ishift.rs = XD_REG_NONE;
}

static void xd_match(xd_table t, uint32_t w, uint32_t addr, uint32_t pc, xd_insn *o)
{
    for (const uint16_t *c = &xd_cand[xd_bucket(t, w)]; *c != 0xFFFFu; c++) {
        if ((w & xd_form_mask[*c]) == xd_form_value[*c] && xd_form_when(*c, w)) {
            o->form = *c;
            xd_form_fill(*c, w, addr, pc, o);
            return;
        }
    }
    /* unreachable: every table ends with a catch-all form (checked by the generator test) */
    o->op = XD_OP_UNDEFINED;
    o->undef = XD_UNDEF_UNALLOCATED;
}

static void xd_post(xd_insn *o)
{
    if (o->undef != XD_UNDEF_NONE) {
        xd_insn keep = *o;
        xd_defaults(o);
        o->addr = keep.addr;
        o->raw = keep.raw;
        o->pc_read = keep.pc_read;
        o->size = keep.size;
        o->isa = keep.isa;
        o->form = keep.form;
        o->cond = keep.cond;
        o->undef = keep.undef;
        o->op = XD_OP_UNDEFINED;
    } else if (o->rn == 15u || o->rm == 15u || o->rs == 15u || o->ra == 15u || o->shift.rs == 15u ||
               o->mem.base == 15u || o->mem.index == 15u) {
        o->flags |= XD_F_READS_PC;
    }
    if (o->cond != XD_COND_AL)
        o->flags |= XD_F_COND;
}

static uint32_t xd_rd16(const uint8_t *b) { return (uint32_t)b[0] | ((uint32_t)b[1] << 8); }

xd_status xd_decode(uint32_t addr, xd_isa isa, const uint8_t *bytes, uint32_t avail, uint32_t options,
                    xd_insn *out)
{
    if (!bytes || !out)
        return XD_BAD_ARGUMENT;
    if (isa == XD_ISA_ARM) {
        if (addr & 3u)
            return XD_BAD_ARGUMENT;
        if (avail < 4u)
            return XD_NEED_MORE;
        uint32_t w = xd_rd16(bytes) | (xd_rd16(bytes + 2) << 16);
        xd_defaults(out);
        out->addr = addr;
        out->raw = w;
        out->size = 4;
        out->isa = XD_ISA_ARM;
        out->pc_read = addr + 8u;
        xd_match(XD_T_ARM, w, addr, addr + 8u, out);
        xd_post(out);
        return XD_OK;
    }
    if (isa != XD_ISA_THUMB || (addr & 1u))
        return XD_BAD_ARGUMENT;
    if (avail < 2u)
        return XD_NEED_MORE;
    uint32_t h1 = xd_rd16(bytes), w = h1;
    xd_table t = XD_T_THUMB;
    uint8_t size = 2;
    if ((h1 >> 11) == 0x1Eu) {             /* BL/BLX prefix: pair with the next halfword */
        if (avail >= 4u) {
            uint32_t h2 = xd_rd16(bytes + 2);
            if ((h2 >> 11) == 0x1Fu || (h2 >> 11) == 0x1Du || !(options & XD_OPT_SPLIT_BL)) {
                t = XD_T_THUMB32;
                w = (h1 << 16) | h2;
                size = 4;
            }
        } else if (!(options & XD_OPT_SPLIT_BL)) {
            return XD_NEED_MORE;
        }
    }
    xd_defaults(out);
    out->addr = addr;
    out->raw = w;
    out->size = size;
    out->isa = XD_ISA_THUMB;
    out->pc_read = addr + 4u;
    xd_match(t, w, addr, addr + 4u, out);
    xd_post(out);
    return XD_OK;
}

static const char *const xd_undef_names[XD_UNDEF_COUNT] = {
    "NONE", "UNALLOCATED", "THUMB2", "NEON", "ARMV7", "VFPV3", "PRIVILEGED", "COPROC",
};

const char *xd_op_name(uint32_t op) { return op < XD_OP_COUNT ? xd_op_names[op] : "?"; }
const char *xd_form_name(uint32_t form) { return form < XD_FORM_COUNT ? xd_form_names[form] : "?"; }
const char *xd_undef_name(uint32_t u) { return u < XD_UNDEF_COUNT ? xd_undef_names[u] : "?"; }

const char *xd_status_name(uint32_t s)
{
    switch (s) {
    case XD_OK: return "OK";
    case XD_NEED_MORE: return "NEED_MORE";
    case XD_BAD_ARGUMENT: return "BAD_ARGUMENT";
    default: return "?";
    }
}
