/* xb_a64_enc.h: the arm64 instruction encoder of the back end (module a64, private header; hosted-arm64 P3a step 2).
 * One function per instruction form, returning the 32-bit word; register numbers 0-31 (31 = zr or sp as the form
 * says), `sf` 1 = the 64-bit form. Written from the Arm ARM (DDI 0487) encoding tables; every form is checked against
 * llvm-mc in tests/xlat_a64_emit_test.py (EncoderTest). No other JIT's code is used. Original work for qembian. */
#ifndef XB_A64_ENC_H
#define XB_A64_ENC_H
#include <stdint.h>

#define XA_ZR 31u
#define XA_SP 31u

/* condition codes (the same sixteen as ARM: plan 5.3) */
enum { XA_EQ = 0, XA_NE, XA_CS, XA_CC, XA_MI, XA_PL, XA_VS, XA_VC, XA_HI, XA_LS, XA_GE, XA_LT, XA_GT, XA_LE, XA_AL };
enum { XA_LSL = 0, XA_LSR = 1, XA_ASR = 2, XA_ROR = 3 };

static inline uint32_t xa_sf(int sf) { return sf ? 0x80000000u : 0; }
static inline uint32_t xa_r3(uint32_t d, uint32_t n, uint32_t m) { return (m & 31u) << 16 | (n & 31u) << 5 | (d & 31u); }

/* ADD/SUB/ADDS/SUBS (shifted register); op: 0 add, 1 adds, 2 sub, 3 subs */
static inline uint32_t xa_addsub_r(int sf, int op, uint32_t d, uint32_t n, uint32_t m, uint32_t sh, uint32_t amt)
{
	static const uint32_t base[4] = { 0x0B000000u, 0x2B000000u, 0x4B000000u, 0x6B000000u };
	return xa_sf(sf) | base[op & 3] | (sh & 3u) << 22 | (amt & 63u) << 10 | xa_r3(d, n, m);
}
/* ADD/SUB/ADDS/SUBS (immediate): imm12, optionally << 12 */
static inline uint32_t xa_addsub_i(int sf, int op, uint32_t d, uint32_t n, uint32_t imm12, int lsl12)
{
	static const uint32_t base[4] = { 0x11000000u, 0x31000000u, 0x51000000u, 0x71000000u };
	return xa_sf(sf) | base[op & 3] | (lsl12 ? 1u << 22 : 0) | (imm12 & 0xfffu) << 10 | (n & 31u) << 5 | (d & 31u);
}
/* ADC/ADCS/SBC/SBCS; op: 0 adc, 1 adcs, 2 sbc, 3 sbcs */
static inline uint32_t xa_adc(int sf, int op, uint32_t d, uint32_t n, uint32_t m)
{
	static const uint32_t base[4] = { 0x1A000000u, 0x3A000000u, 0x5A000000u, 0x7A000000u };
	return xa_sf(sf) | base[op & 3] | xa_r3(d, n, m);
}
/* logical (shifted register); op: 0 and, 1 bic, 2 orr, 3 orn, 4 eor, 5 eon, 6 ands, 7 bics */
static inline uint32_t xa_log_r(int sf, int op, uint32_t d, uint32_t n, uint32_t m, uint32_t sh, uint32_t amt)
{
	return xa_sf(sf) | 0x0A000000u | ((uint32_t)op >> 1 & 3u) << 29 | ((uint32_t)op & 1u) << 21 | (sh & 3u) << 22 |
		(amt & 63u) << 10 | xa_r3(d, n, m);
}
/* the N:immr:imms field of a bitmask immediate, or -1 when v is not one (all-zero and all-one never are) */
static inline int32_t xa_bitmask(uint64_t v, int sf)
{
	if (!sf)
		v = (v & 0xffffffffu) | (v << 32);
	if (v == 0 || v == ~(uint64_t)0)
		return -1;
	uint32_t size = 64;
	while (size > 2) {
		uint32_t h = size / 2;
		uint64_t m = ((uint64_t)1 << h) - 1;
		if ((v & m) != ((v >> h) & m))
			break;
		size = h;
	}
	uint64_t mask = size == 64 ? ~(uint64_t)0 : ((uint64_t)1 << size) - 1;
	uint64_t e = v & mask;
	uint32_t ones = 0;
	for (uint64_t x = e; x; x &= x - 1)
		ones++;
	uint64_t pat = ((uint64_t)1 << ones) - 1;	/* ones < size <= 64 */
	for (uint32_t r = 0; r < size; r++) {
		uint64_t rot = r == 0 ? pat : ((pat >> r) | (pat << (size - r))) & mask;
		if (rot == e) {
			uint32_t imms = ((~(size * 2 - 1)) & 0x3fu) | (ones - 1);
			return (int32_t)((size == 64 ? 1u << 12 : 0) | r << 6 | imms);
		}
	}
	return -1;
}
/* logical (immediate) with an encoded field from xa_bitmask; op: 0 and, 1 orr, 2 eor, 3 ands */
static inline uint32_t xa_log_i(int sf, int op, uint32_t d, uint32_t n, uint32_t field)
{
	return xa_sf(sf) | 0x12000000u | ((uint32_t)op & 3u) << 29 | (field & 0x1fffu) << 10 | (n & 31u) << 5 | (d & 31u);
}
/* MOVN/MOVZ/MOVK; op: 0 movn, 2 movz, 3 movk; hw = which 16-bit piece */
static inline uint32_t xa_movw(int sf, int op, uint32_t d, uint32_t imm16, uint32_t hw)
{
	return xa_sf(sf) | 0x12800000u | ((uint32_t)op & 3u) << 29 | (hw & 3u) << 21 | (imm16 & 0xffffu) << 5 | (d & 31u);
}
/* LSLV/LSRV/ASRV/RORV (kind XA_LSL..XA_ROR) */
static inline uint32_t xa_shiftv(int sf, uint32_t kind, uint32_t d, uint32_t n, uint32_t m)
{
	return xa_sf(sf) | 0x1AC02000u | (kind & 3u) << 10 | xa_r3(d, n, m);
}
/* SBFM/BFM/UBFM; op: 0 sbfm, 1 bfm, 2 ubfm */
static inline uint32_t xa_bfm(int sf, int op, uint32_t d, uint32_t n, uint32_t immr, uint32_t imms)
{
	return xa_sf(sf) | (sf ? 1u << 22 : 0) | 0x13000000u | ((uint32_t)op & 3u) << 29 | (immr & 63u) << 16 |
		(imms & 63u) << 10 | (n & 31u) << 5 | (d & 31u);
}
static inline uint32_t xa_lsl_i(int sf, uint32_t d, uint32_t n, uint32_t s)
{
	uint32_t w = sf ? 64 : 32;
	return xa_bfm(sf, 2, d, n, (w - s) % w, w - 1 - s);
}
static inline uint32_t xa_lsr_i(int sf, uint32_t d, uint32_t n, uint32_t s) { return xa_bfm(sf, 2, d, n, s, sf ? 63 : 31); }
static inline uint32_t xa_asr_i(int sf, uint32_t d, uint32_t n, uint32_t s) { return xa_bfm(sf, 0, d, n, s, sf ? 63 : 31); }
static inline uint32_t xa_ubfx(int sf, uint32_t d, uint32_t n, uint32_t lsb, uint32_t width)
{
	return xa_bfm(sf, 2, d, n, lsb, lsb + width - 1);
}
/* BFI: insert the low `width` bits of n at lsb */
static inline uint32_t xa_bfi(int sf, uint32_t d, uint32_t n, uint32_t lsb, uint32_t width)
{
	uint32_t w = sf ? 64 : 32;
	return xa_bfm(sf, 1, d, n, (w - lsb) % w, width - 1);
}
/* EXTR: (n:m) >> lsb (ROR immediate when n == m) */
static inline uint32_t xa_extr(int sf, uint32_t d, uint32_t n, uint32_t m, uint32_t lsb)
{
	return xa_sf(sf) | (sf ? 1u << 22 : 0) | 0x13800000u | (lsb & 63u) << 10 | xa_r3(d, n, m);
}
/* MADD/MSUB d = a +/- n*m */
static inline uint32_t xa_madd(int sf, int sub, uint32_t d, uint32_t n, uint32_t m, uint32_t a)
{
	return xa_sf(sf) | 0x1B000000u | (sub ? 1u << 15 : 0) | (a & 31u) << 10 | xa_r3(d, n, m);
}
/* UMADDL/SMADDL xd = xa + wn*wm (UMULL/SMULL with a = zr) */
static inline uint32_t xa_maddl(int is_signed, uint32_t d, uint32_t n, uint32_t m, uint32_t a)
{
	return (is_signed ? 0x9B200000u : 0x9BA00000u) | (a & 31u) << 10 | xa_r3(d, n, m);
}
/* one-source data processing: op 0 rbit, 1 rev16, 2 rev (32-bit form: rev w), 4 clz */
static inline uint32_t xa_dp1(int sf, uint32_t op, uint32_t d, uint32_t n)
{
	return xa_sf(sf) | 0x5AC00000u | (op & 63u) << 10 | (n & 31u) << 5 | (d & 31u);
}
#define XA_DP1_REV16 1u
#define XA_DP1_REV32 2u		/* REV for sf = 0 */
#define XA_DP1_CLZ 4u
/* CSEL/CSINC */
static inline uint32_t xa_csel(int sf, int inc, uint32_t d, uint32_t n, uint32_t m, uint32_t cond)
{
	return xa_sf(sf) | 0x1A800000u | (inc ? 1u << 10 : 0) | (cond & 15u) << 12 | xa_r3(d, n, m);
}
static inline uint32_t xa_cset(uint32_t d, uint32_t cond) { return xa_csel(0, 1, d, XA_ZR, XA_ZR, cond ^ 1u); }
static inline uint32_t xa_mov(int sf, uint32_t d, uint32_t m) { return xa_log_r(sf, 2, d, XA_ZR, m, 0, 0); }

/* loads/stores, unsigned scaled 12-bit offset. kind: 0 strb 1 ldrb 2 ldrsb(w) 3 strh 4 ldrh 5 ldrsh(w) 6 str w 7 ldr w
 * 8 str x 9 ldr x 10 str d 11 ldr d */
enum { XA_STRB = 0, XA_LDRB, XA_LDRSB, XA_STRH, XA_LDRH, XA_LDRSH, XA_STRW, XA_LDRW, XA_STRX, XA_LDRX, XA_STRD, XA_LDRD };
static inline uint32_t xa_ldst(uint32_t kind, uint32_t t, uint32_t n, uint32_t byte_off)
{
	static const uint32_t base[12] = { 0x39000000u, 0x39400000u, 0x39C00000u, 0x79000000u, 0x79400000u, 0x79C00000u,
	                                   0xB9000000u, 0xB9400000u, 0xF9000000u, 0xF9400000u, 0xFD000000u, 0xFD400000u };
	static const uint8_t shift[12] = { 0, 0, 0, 1, 1, 1, 2, 2, 3, 3, 3, 3 };
	return base[kind] | ((byte_off >> shift[kind]) & 0xfffu) << 10 | (n & 31u) << 5 | (t & 31u);
}
/* the unscaled forms (LDUR/STUR ..), signed byte offset -256..255; kind as xa_ldst */
static inline uint32_t xa_ldur(uint32_t kind, uint32_t t, uint32_t n, int32_t byte_off)
{
	static const uint32_t base[12] = { 0x38000000u, 0x38400000u, 0x38C00000u, 0x78000000u, 0x78400000u, 0x78C00000u,
	                                   0xB8000000u, 0xB8400000u, 0xF8000000u, 0xF8400000u, 0xFC000000u, 0xFC400000u };
	return base[kind] | ((uint32_t)byte_off & 0x1ffu) << 12 | (n & 31u) << 5 | (t & 31u);
}
/* register-offset forms with a 32-bit index zero-extended (guest-base addressing): `ldr t, [xn, wm, uxtw]`; kind as
 * xa_ldst */
static inline uint32_t xa_ldst_uxtw(uint32_t kind, uint32_t t, uint32_t n, uint32_t m)
{
	static const uint32_t base[12] = { 0x38000000u, 0x38400000u, 0x38C00000u, 0x78000000u, 0x78400000u, 0x78C00000u,
	                                   0xB8000000u, 0xB8400000u, 0xF8000000u, 0xF8400000u, 0xFC000000u, 0xFC400000u };
	return base[kind] | 0x00204800u | (m & 31u) << 16 | (n & 31u) << 5 | (t & 31u);
}
/* exclusives (the guest's swp, ldrex/strex: plan 5.3, a64/README.md "Atomic guest accesses"): size 0 byte, 1 half,
 * 2 word, 3 doubleword; `ldaxr t, [xn]`, `stlxr ws, t, [xn]` (ws = 0: stored), `clrex` */
static inline uint32_t xa_ldaxr(uint32_t size, uint32_t t, uint32_t n)
{
	return 0x085FFC00u | (size & 3u) << 30 | (n & 31u) << 5 | (t & 31u);
}
static inline uint32_t xa_stlxr(uint32_t size, uint32_t s, uint32_t t, uint32_t n)
{
	return 0x0800FC00u | (size & 3u) << 30 | (s & 31u) << 16 | (n & 31u) << 5 | (t & 31u);
}
static inline uint32_t xa_clrex(void) { return 0xD5033F5Fu; }
/* ADD (extended register) xd = xn + uxtw(wm) */
static inline uint32_t xa_add_uxtw(uint32_t d, uint32_t n, uint32_t m)
{
	return 0x8B204000u | (m & 31u) << 16 | (n & 31u) << 5 | (d & 31u);
}
/* the host stack (XB_OPT_RSTACK): stp xA, xB, [sp, #-16]!; ldp xA, xB, [sp], #16; mov xd, sp; mov sp, xn */
static inline uint32_t xa_stp_push16(uint32_t a, uint32_t b) { return 0xA9BF03E0u | (b & 31u) << 10 | (a & 31u); }
static inline uint32_t xa_ldp_pop16(uint32_t a, uint32_t b) { return 0xA8C103E0u | (b & 31u) << 10 | (a & 31u); }
static inline uint32_t xa_mov_from_sp(uint32_t d) { return 0x910003E0u | (d & 31u); }
static inline uint32_t xa_mov_to_sp(uint32_t n) { return 0x9100001Fu | (n & 31u) << 5; }
/* STP/LDP of w registers, signed offset (a multiple of 4 in -256..252) */
static inline uint32_t xa_ldstp_w(int load, uint32_t t1, uint32_t t2, uint32_t n, int32_t byte_off)
{
	return (load ? 0x29400000u : 0x29000000u) | ((uint32_t)(byte_off / 4) & 127u) << 15 | (t2 & 31u) << 10 |
		(n & 31u) << 5 | (t1 & 31u);
}
/* FMOV x <- d (low 64 bits of v) and d <- x (zeroes the upper half) */
static inline uint32_t xa_fmov_xd(uint32_t x, uint32_t v) { return 0x9E660000u | (v & 31u) << 5 | (x & 31u); }
static inline uint32_t xa_fmov_dx(uint32_t v, uint32_t x) { return 0x9E670000u | (x & 31u) << 5 | (v & 31u); }
/* UMOV w <- v.s[lane]; INS v.s[lane] <- w (the other lanes kept: plan 5.3) */
static inline uint32_t xa_umov_s(uint32_t w, uint32_t v, uint32_t lane)
{
	return 0x0E043C00u | (lane & 3u) << 19 | (v & 31u) << 5 | (w & 31u);
}
static inline uint32_t xa_ins_s(uint32_t v, uint32_t lane, uint32_t w)
{
	return 0x4E041C00u | (lane & 3u) << 19 | (w & 31u) << 5 | (v & 31u);
}
/* MRS/MSR NZCV */
static inline uint32_t xa_mrs_nzcv(uint32_t x) { return 0xD53B4200u | (x & 31u); }
static inline uint32_t xa_msr_nzcv(uint32_t x) { return 0xD51B4200u | (x & 31u); }
/* branches; offsets in bytes from the branch itself */
static inline uint32_t xa_b(int32_t off) { return 0x14000000u | ((uint32_t)(off >> 2) & 0x3ffffffu); }
static inline uint32_t xa_bl(int32_t off) { return 0x94000000u | ((uint32_t)(off >> 2) & 0x3ffffffu); }
static inline uint32_t xa_bcond(uint32_t cond, int32_t off) { return 0x54000000u | ((uint32_t)(off >> 2) & 0x7ffffu) << 5 | (cond & 15u); }
static inline uint32_t xa_cbz(int sf, int nz, uint32_t t, int32_t off)
{
	return xa_sf(sf) | (nz ? 0x35000000u : 0x34000000u) | ((uint32_t)(off >> 2) & 0x7ffffu) << 5 | (t & 31u);
}
static inline uint32_t xa_tbz(int nz, uint32_t t, uint32_t bit, int32_t off)
{
	return (nz ? 0x37000000u : 0x36000000u) | (bit >> 5 & 1u) << 31 | (bit & 31u) << 19 |
		((uint32_t)(off >> 2) & 0x3fffu) << 5 | (t & 31u);
}
/* ADR xd, pc + off (+-1 MB); LDR (literal) wt/xt, pc + off (+-1 MB, a multiple of 4); NOP */
static inline uint32_t xa_adr(uint32_t d, int32_t off)
{
	return 0x10000000u | ((uint32_t)off & 3u) << 29 | ((uint32_t)(off >> 2) & 0x7ffffu) << 5 | (d & 31u);
}
static inline uint32_t xa_ldr_lit(int sf, uint32_t t, int32_t off)
{
	return (sf ? 0x58000000u : 0x18000000u) | ((uint32_t)(off >> 2) & 0x7ffffu) << 5 | (t & 31u);
}
/* ADRP xd, the 4 KB page at pc's page + pages */
static inline uint32_t xa_adrp(uint32_t d, int32_t pages)
{
	return 0x90000000u | ((uint32_t)pages & 3u) << 29 | ((uint32_t)(pages >> 2) & 0x7ffffu) << 5 | (d & 31u);
}
static inline uint32_t xa_nop(void) { return 0xD503201Fu; }
static inline uint32_t xa_br(uint32_t n) { return 0xD61F0000u | (n & 31u) << 5; }
static inline uint32_t xa_ret(void) { return 0xD65F03C0u; }
static inline uint32_t xa_blr(uint32_t n) { return 0xD63F0000u | (n & 31u) << 5; }

/* branch range checks (bytes) for patching */
static inline int xa_fits(int32_t off, uint32_t bits) { return off >= -(1 << (bits + 1)) && off < (1 << (bits + 1)) && !(off & 3); }

#endif
