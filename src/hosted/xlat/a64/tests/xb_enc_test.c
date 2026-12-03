/* xb_enc_test.c: prints every encoder form of xb_a64_enc.h as "WORD<TAB>assembly"; tests/xlat_a64_emit_test.py
 * (EncoderTest) assembles the text with llvm-mc and compares the words. A host program (any CPU). Also checks the
 * bitmask-immediate encoder against a brute-force decoder of every (N, immr, imms). Original work for qembian. */
#include <stdio.h>
#include <stdint.h>
#include "xb_a64_enc.h"

#define E(word, ...) do { printf("%08x\t", (unsigned)(word)); printf(__VA_ARGS__); printf("\n"); } while (0)

/* DecodeBitMasks (Arm ARM, shared pseudocode) for the immediate forms: the reference for xa_bitmask */
static int decode_bitmask(uint32_t n, uint32_t immr, uint32_t imms, int sf, uint64_t *out)
{
	uint32_t x = (n << 6) | (~imms & 0x3fu);
	int len = -1;
	for (int i = 6; i >= 0; i--)
		if (x & (1u << i)) {
			len = i;
			break;
		}
	if (len < 1 || (!sf && n))
		return 0;
	uint32_t size = 1u << len, levels = size - 1;
	uint32_t s = imms & levels, r = immr & levels;
	if (s == levels)
		return 0;
	uint64_t mask = size == 64 ? ~(uint64_t)0 : ((uint64_t)1 << size) - 1;
	uint64_t welem = ((uint64_t)1 << (s + 1)) - 1;
	uint64_t e = r ? ((welem >> r) | (welem << (size - r))) & mask : welem;
	uint64_t v = 0;
	for (uint32_t i = 0; i < 64; i += size)
		v |= e << i;
	*out = sf ? v : (v & 0xffffffffu);
	return 1;
}

int main(void)
{
	static const char *const ao[4] = { "add", "adds", "sub", "subs" };
	static const char *const sh[4] = { "lsl", "lsr", "asr", "ror" };
	for (int sf = 0; sf < 2; sf++) {
		char r = sf ? 'x' : 'w';
		for (int op = 0; op < 4; op++) {
			E(xa_addsub_r(sf, op, 1, 2, 3, 0, 0), "%s %c1, %c2, %c3", ao[op], r, r, r);
			E(xa_addsub_r(sf, op, 9, 26, 17, 1, 7), "%s %c9, %c26, %c17, lsr #7", ao[op], r, r, r);
			E(xa_addsub_i(sf, op, 0, 15, 4095, 0), "%s %c0, %c15, #4095", ao[op], r, r);
			E(xa_addsub_i(sf, op, 8, 27, 3, 1), "%s %c8, %c27, #3, lsl #12", ao[op], r, r);
		}
		static const char *const ad[4] = { "adc", "adcs", "sbc", "sbcs" };
		for (int op = 0; op < 4; op++)
			E(xa_adc(sf, op, 4, 5, 6), "%s %c4, %c5, %c6", ad[op], r, r, r);
		static const char *const lo[8] = { "and", "bic", "orr", "orn", "eor", "eon", "ands", "bics" };
		for (int op = 0; op < 8; op++)
			for (int s = 0; s < 4; s++)
				E(xa_log_r(sf, op, 7, 8, 16, (uint32_t)s, 3), "%s %c7, %c8, %c16, %s #3", lo[op], r, r, r, sh[s]);
		static const char *const li[4] = { "and", "orr", "eor", "ands" };
		static const uint64_t imms[] = { 1, 3, 0x30000000u, 0x10000000u, 0xf0000u, 0xff, 0xffff, 0x80000000u,
		                                 0xfffffffcu, 0x55555555u, 0x0f0f0f0fu, 0x00ff00ffu, 0xfffffffeu };
		for (unsigned i = 0; i < sizeof imms / sizeof imms[0]; i++)
			for (int op = 0; op < 4 && xa_bitmask(imms[i], sf) >= 0; op++)
				E(xa_log_i(sf, op, 2, 3, (uint32_t)xa_bitmask(imms[i], sf)), "%s %c2, %c3, #0x%llx", li[op], r, r,
				  (unsigned long long)imms[i]);
		if (sf)
			E(xa_log_i(1, 0, 2, 3, (uint32_t)xa_bitmask(0xffffffff00000000ull, 1)), "and x2, x3, #0xffffffff00000000");
		static const char *const mv[4] = { "movn", "?", "movz", "movk" };
		for (int op = 0; op < 4; op++)
			if (op != 1)
				for (uint32_t hw = 0; hw < (sf ? 4u : 2u); hw++)
					E(xa_movw(sf, op, 5, 0xbeef, hw), "%s %c5, #0xbeef, lsl #%u", mv[op], r, hw * 16);
		for (uint32_t k = 0; k < 4; k++)
			E(xa_shiftv(sf, k, 1, 2, 3), "%sv %c1, %c2, %c3", sh[k], r, r, r);
		for (uint32_t s = 1; s < (sf ? 64u : 32u); s += 5) {
			E(xa_lsl_i(sf, 0, 1, s), "lsl %c0, %c1, #%u", r, r, s);
			E(xa_lsr_i(sf, 0, 1, s), "lsr %c0, %c1, #%u", r, r, s);
			E(xa_asr_i(sf, 0, 1, s), "asr %c0, %c1, #%u", r, r, s);
			E(xa_extr(sf, 0, 1, 1, s), "ror %c0, %c1, #%u", r, r, s);
			E(xa_extr(sf, 0, 1, 2, s), "extr %c0, %c1, %c2, #%u", r, r, r, s);
		}
		E(xa_ubfx(sf, 3, 4, 29, 1), "ubfx %c3, %c4, #29, #1", r, r);
		E(xa_ubfx(sf, 3, 4, 5, 3), "ubfx %c3, %c4, #5, #3", r, r);
		E(xa_bfi(sf, 3, 4, 27, 1), "bfi %c3, %c4, #27, #1", r, r);
		E(xa_bfi(sf, 3, 4, 16, 4), "bfi %c3, %c4, #16, #4", r, r);
		E(xa_bfi(sf, 3, 4, 0, 8), "bfxil %c3, %c4, #0, #8", r, r);
		E(xa_bfm(sf, 0, 3, 4, 0, 7), "sxtb %c3, w4", r);
		E(xa_bfm(sf, 0, 3, 4, 0, 15), "sxth %c3, w4", r);
		E(xa_madd(sf, 0, 1, 2, 3, 4), "madd %c1, %c2, %c3, %c4", r, r, r, r);
		E(xa_madd(sf, 1, 1, 2, 3, 4), "msub %c1, %c2, %c3, %c4", r, r, r, r);
		E(xa_madd(sf, 0, 1, 2, 3, XA_ZR), "mul %c1, %c2, %c3", r, r, r);
		E(xa_dp1(sf, XA_DP1_CLZ, 6, 7), "clz %c6, %c7", r, r);
		E(xa_dp1(sf, XA_DP1_REV16, 6, 7), "rev16 %c6, %c7", r, r);
		E(xa_csel(sf, 0, 1, 2, 3, XA_GT), "csel %c1, %c2, %c3, gt", r, r, r);
		E(xa_mov(sf, 4, 26), "mov %c4, %c26", r, r);
		E(xa_cbz(sf, 0, 9, 64), "cbz %c9, #64", r);
		E(xa_cbz(sf, 1, 9, -64), "cbnz %c9, #-64", r);
	}
	E(xa_dp1(0, XA_DP1_REV32, 6, 7), "rev w6, w7");
	E(xa_maddl(0, 1, 2, 3, XA_ZR), "umull x1, w2, w3");
	E(xa_maddl(1, 1, 2, 3, XA_ZR), "smull x1, w2, w3");
	E(xa_maddl(1, 1, 2, 3, 4), "smaddl x1, w2, w3, x4");
	for (int c = 0; c < 15; c++) {
		static const char *const cc[15] = { "eq", "ne", "hs", "lo", "mi", "pl", "vs", "vc", "hi", "ls", "ge", "lt",
		                                    "gt", "le", "al" };
		if (c < 14)
			E(xa_cset(5, (uint32_t)c), "cset w5, %s", cc[c]);
		E(xa_bcond((uint32_t)c, 1024), "b.%s #1024", cc[c]);
	}
	static const char *const ls[12] = { "strb w1", "ldrb w1", "ldrsb w1", "strh w1", "ldrh w1", "ldrsh w1", "str w1",
	                                    "ldr w1", "str x1", "ldr x1", "str d1", "ldr d1" };
	static const uint32_t lsz[12] = { 1, 1, 1, 2, 2, 2, 4, 4, 8, 8, 8, 8 };
	for (uint32_t k = 0; k < 12; k++) {
		E(xa_ldst(k, 1, 9, 0), "%s, [x9]", ls[k]);
		E(xa_ldst(k, 1, 28, lsz[k] * 37), "%s, [x28, #%u]", ls[k], lsz[k] * 37);
		static const char *const lu[12] = { "sturb w1", "ldurb w1", "ldursb w1", "sturh w1", "ldurh w1", "ldursh w1",
		                                    "stur w1", "ldur w1", "stur x1", "ldur x1", "stur d1", "ldur d1" };
		E(xa_ldur(k, 1, 21, -256), "%s, [x21, #-256]", lu[k]);
		E(xa_ldur(k, 1, 21, -4), "%s, [x21, #-4]", lu[k]);
		E(xa_ldur(k, 1, 21, 255), "%s, [x21, #255]", lu[k]);
		E(xa_ldst_uxtw(k, 1, 8, 16), "%s, [x8, w16, uxtw]", ls[k]);	/* guest-base addressing */
		E(xa_ldst_uxtw(k, 1, 8, 25), "%s, [x8, w25, uxtw]", ls[k]);
	}
	E(xa_add_uxtw(16, 8, 13), "add x16, x8, w13, uxtw");
	E(xa_stp_push16(15, 17), "stp x15, x17, [sp, #-16]!");	/* the shadow return stack */
	E(xa_ldp_pop16(16, 17), "ldp x16, x17, [sp], #16");
	E(xa_mov_from_sp(16), "mov x16, sp");
	E(xa_mov_to_sp(16), "mov sp, x16");
	E(xa_ret(), "ret");
	E(xa_add_uxtw(3, 8, 26), "add x3, x8, w26, uxtw");
	{	/* exclusives (swp, strex: a64/README.md "Atomic guest accesses") */
		static const char *const sx[4] = { "b", "h", "", "" };
		for (uint32_t z = 0; z < 4; z++) {
			const char *t = z == 3 ? "x" : "w";
			E(xa_ldaxr(z, 1, 17), "ldaxr%s %s1, [x17]", sx[z], t);
			E(xa_stlxr(z, 3, 9, 16), "stlxr%s w3, %s9, [x16]", sx[z], t);
		}
		E(xa_clrex(), "clrex");
	}
	E(xa_bl(-4096), "bl #-4096");
	E(xa_bl(1 << 20), "bl #1048576");
	E(xa_ldstp_w(0, 9, 10, 27, 0), "stp w9, w10, [x27]");
	E(xa_ldstp_w(1, 16, 1, 27, 248), "ldp w16, w1, [x27, #248]");
	E(xa_ldstp_w(1, 16, 1, 27, -8), "ldp w16, w1, [x27, #-8]");
	for (uint32_t v = 8; v < 24; v += 15) {
		E(xa_fmov_xd(3, v), "fmov x3, d%u", v);
		E(xa_fmov_dx(v, 3), "fmov d%u, x3", v);
		for (uint32_t l = 0; l < 2; l++) {
			E(xa_umov_s(4, v, l), "mov w4, v%u.s[%u]", v, l);
			E(xa_ins_s(v, l, 4), "mov v%u.s[%u], w4", v, l);
		}
	}
	E(xa_mrs_nzcv(16), "mrs x16, nzcv");
	E(xa_msr_nzcv(17), "msr nzcv, x17");
	E(xa_b(-4096), "b #-4096");
	E(xa_b(0x7fffffc), "b #0x7fffffc");
	E(xa_tbz(0, 3, 31, 64), "tbz w3, #31, #64");
	E(xa_tbz(1, 3, 0, -32), "tbnz w3, #0, #-32");
	E(xa_tbz(1, 3, 40, 8), "tbnz x3, #40, #8");
	E(xa_br(16), "br x16");
	E(xa_adr(16, -8), "adr x16, #-8");
	E(xa_adr(2, 1048575), "adr x2, #1048575");
	E(xa_adr(16, 4097), "adr x16, #4097");
	E(xa_ldr_lit(1, 17, 64), "ldr x17, #64");
	E(xa_ldr_lit(1, 17, -1048576), "ldr x17, #-1048576");
	E(xa_ldr_lit(0, 3, 12), "ldr w3, #12");
	E(xa_nop(), "nop");
	E(xa_adrp(2, 3), "adrp x2, #12288");
	E(xa_adrp(2, -5), "adrp x2, #-20480");
	E(xa_adrp(17, 0x7ffff), "adrp x17, #2147479552");
	E(xa_cbz(0, 1, 16, 1048572), "cbnz w16, #1048572");
	E(xa_blr(17), "blr x17");
	/* the bitmask encoder against the decoder: every encodable (N, immr, imms) round-trips */
	unsigned bad = 0, n_ok = 0;
	for (int sf = 0; sf < 2; sf++)
		for (uint32_t f = 0; f < 0x2000u; f++) {
			uint64_t v;
			if (!decode_bitmask(f >> 12, (f >> 6) & 63u, f & 63u, sf, &v))
				continue;
			int32_t e = xa_bitmask(v, sf);
			uint64_t back;
			if (e < 0 || !decode_bitmask((uint32_t)e >> 12, ((uint32_t)e >> 6) & 63u, (uint32_t)e & 63u, sf, &back) ||
			    back != v)
				bad++;
			n_ok++;
		}
	if (xa_bitmask(0, 0) != -1 || xa_bitmask(0xffffffffu, 0) != -1 || xa_bitmask(0x12345678u, 0) != -1)
		bad++;
	fprintf(stderr, "bitmask round trips %u, bad %u\n", n_ok, bad);
	return bad != 0;
}
