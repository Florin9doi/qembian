/* xh_vfp.c: VFPv2 arithmetic as the ARM1176 runs it for user code (ARM DDI 0100I C2-C5; the ARMv7 ARM's FPRound /
 * FPUnpack pseudocode states the same rules): all in integer code, no host floating point, so the result does not
 * depend on the host's FPU or its NaN rules.
 *  - rounding: FPSCR.RMode (0 nearest even, 1 towards +inf, 2 towards -inf, 3 towards zero); vcvt to integer rounds
 *    towards zero, vcvtr by RMode;
 *  - cumulative flags IOC, DZC, OFC, UFC, IXC, IDC as the pseudocode sets them with all traps disabled;
 *  - FZ: denormal inputs read as signed zero (IDC); a result that is tiny BEFORE rounding becomes signed zero (UFC,
 *    no IXC) [inferred: ARMv7 ARM FPRound tests the unrounded exponent; qemu-arm agrees on every case drawn];
 *    without FZ, UFC = tiny before rounding and inexact;
 *  - DN: every NaN result is the default NaN; otherwise the first signalling NaN operand (quietened), else the first
 *    quiet NaN;
 *  - short vectors (FPSCR.LEN/STRIDE): xh_vfp_vector, the VFPv2 bank rules.
 * Original work for qembian. */
#include "xh.h"

enum {
	FPSCR_IOC = 1u << 0, FPSCR_DZC = 1u << 1, FPSCR_OFC = 1u << 2, FPSCR_UFC = 1u << 3, FPSCR_IXC = 1u << 4,
	FPSCR_IDC = 1u << 7, FPSCR_FZ = 1u << 24, FPSCR_DN = 1u << 25
};

/* format: single (d = 0) or double (d = 1) */
#define FB(d) ((d) ? 52 : 23)			/* fraction bits */
#define BIAS(d) ((d) ? 1023 : 127)
#define EMAXF(d) ((d) ? 2047 : 255)		/* the all-ones exponent field */
#define SIGNB(d) ((d) ? 0x8000000000000000ull : 0x80000000ull)
#define FRACM(d) ((d) ? 0x000fffffffffffffull : 0x007fffffull)
#define QBIT(d) ((d) ? 0x0008000000000000ull : 0x00400000ull)
#define DNAN(d) ((d) ? 0x7ff8000000000000ull : 0x7fc00000ull)
#define INFB(d) ((d) ? 0x7ff0000000000000ull : 0x7f800000ull)

enum { C_ZERO, C_NORM, C_INF, C_NAN };

/* an unpacked number: value = sig * 2^(e - 62), sig with bit 62 set (C_NORM) */
typedef struct unp { int cls, sign; int32_t e; uint64_t sig; uint64_t bits; } unp;

static int msb64(uint64_t v)
{
	int n = 63;
	while (!(v >> n))
		n--;
	return n;
}

static unp unpack(int d, uint64_t v, uint32_t *fpscr)
{
	unp u;
	u.bits = v;
	u.sign = (v & SIGNB(d)) != 0;
	uint64_t E = (v >> FB(d)) & (uint64_t)EMAXF(d), F = v & FRACM(d);
	u.e = 0;
	u.sig = 0;
	if (E == (uint64_t)EMAXF(d)) {
		u.cls = F ? C_NAN : C_INF;
	} else if (E == 0) {
		if (F && (*fpscr & FPSCR_FZ)) {
			*fpscr |= FPSCR_IDC;
			F = 0;
			u.bits = v & SIGNB(d);
		}
		if (!F) {
			u.cls = C_ZERO;
		} else {
			int m = msb64(F);
			u.cls = C_NORM;
			u.sig = F << (62 - m);
			u.e = 1 - BIAS(d) - FB(d) + m;
		}
	} else {
		u.cls = C_NORM;
		u.sig = (F | (1ull << FB(d))) << (62 - FB(d));
		u.e = (int32_t)E - BIAS(d);
	}
	return u;
}

/* round sig * 2^(e - 62) (bit 62 set; bit 0 may carry a sticky 1) to format d per FPSCR */
static uint64_t round_pack(int d, int sign, int32_t e, uint64_t sig, uint32_t *fpscr)
{
	uint32_t rm = (*fpscr >> 22) & 3u;
	uint64_t s = sign ? SIGNB(d) : 0;
	int32_t E = e + BIAS(d);
	int tiny = E <= 0;
	if (tiny && (*fpscr & FPSCR_FZ)) {
		*fpscr |= FPSCR_UFC;
		return s;
	}
	int shift = 62 - FB(d) + (tiny ? 1 - E : 0);
	if (shift > 63) {
		sig = sig != 0;
		shift = 63;
	}
	uint64_t kept = sig >> shift, rest = sig & ((1ull << shift) - 1), half = 1ull << (shift - 1);
	int up = 0;
	switch (rm) {
	case 0: up = rest > half || (rest == half && (kept & 1)); break;
	case 1: up = rest && !sign; break;
	case 2: up = rest && sign; break;
	default: break;
	}
	if (rest) {
		*fpscr |= FPSCR_IXC;
		if (tiny)
			*fpscr |= FPSCR_UFC;
	}
	kept += (uint64_t)up;
	if (tiny)	/* a denormal (or the smallest normal after rounding up): the bits are the fraction itself */
		return s | kept;
	if (kept >> (FB(d) + 1)) {
		kept >>= 1;
		E++;
	}
	if (E >= EMAXF(d)) {
		*fpscr |= FPSCR_OFC | FPSCR_IXC;
		int to_inf = rm == 0 || (rm == 1 && !sign) || (rm == 2 && sign);
		return to_inf ? (s | INFB(d)) : (s | (INFB(d) - 1));
	}
	return s | ((uint64_t)E << FB(d)) | (kept & FRACM(d));
}

static uint64_t nan_of(int d, uint64_t bits, uint32_t *fpscr)
{
	return (*fpscr & FPSCR_DN) ? DNAN(d) : (bits | QBIT(d));
}

/* the NaN operand rule (signalling first, then quiet, in operand order); 1 when a NaN result was produced */
static int nans(int d, const unp *a, const unp *b, uint32_t *fpscr, uint64_t *out)
{
	const unp *v[2] = { a, b };
	for (int i = 0; i < 2; i++)
		if (v[i] && v[i]->cls == C_NAN && !(v[i]->bits & QBIT(d))) {
			*fpscr |= FPSCR_IOC;
			*out = nan_of(d, v[i]->bits, fpscr);
			return 1;
		}
	for (int i = 0; i < 2; i++)
		if (v[i] && v[i]->cls == C_NAN) {
			*out = nan_of(d, v[i]->bits, fpscr);
			return 1;
		}
	return 0;
}

static uint64_t invalid(int d, uint32_t *fpscr)
{
	*fpscr |= FPSCR_IOC;
	return DNAN(d);
}

static uint64_t zero_of(int d, int sign)
{
	return sign ? SIGNB(d) : 0;
}

static uint64_t shr_sticky(uint64_t v, uint32_t n)
{
	if (n == 0)
		return v;
	if (n >= 63)
		return v != 0;
	return (v >> n) | ((v & ((1ull << n) - 1)) != 0);
}

static uint64_t fadd(int d, uint64_t x, uint64_t y, int negate_y, uint32_t *fpscr)
{
	unp a = unpack(d, x, fpscr), b = unpack(d, y, fpscr);
	uint64_t r;
	if (nans(d, &a, &b, fpscr, &r))
		return r;
	if (negate_y)
		b.sign ^= 1, b.bits ^= SIGNB(d);
	if (a.cls == C_INF || b.cls == C_INF) {
		if (a.cls == C_INF && b.cls == C_INF && a.sign != b.sign)
			return invalid(d, fpscr);
		return a.cls == C_INF ? (a.bits & (SIGNB(d) | INFB(d))) : (b.bits & (SIGNB(d) | INFB(d)));
	}
	uint32_t rm = (*fpscr >> 22) & 3u;
	if (a.cls == C_ZERO && b.cls == C_ZERO)
		return zero_of(d, a.sign == b.sign ? a.sign : rm == 2);
	if (a.cls == C_ZERO)
		return b.bits;
	if (b.cls == C_ZERO)
		return a.bits;
	if (b.e > a.e || (b.e == a.e && b.sig > a.sig)) {
		unp t = a;
		a = b;
		b = t;
	}
	uint64_t bs = shr_sticky(b.sig, (uint32_t)(a.e - b.e) > 70 ? 70 : (uint32_t)(a.e - b.e));
	int32_t e = a.e;
	uint64_t s;
	if (a.sign == b.sign) {
		s = a.sig + bs;
		if (s >> 63) {
			s = (s >> 1) | (s & 1);
			e++;
		}
	} else {
		s = a.sig - bs;
		if (!s)
			return zero_of(d, rm == 2);
		int m = msb64(s);
		s <<= 62 - m;
		e -= 62 - m;
	}
	return round_pack(d, a.sign, e, s, fpscr);
}

/* 64 x 64 -> 128 bits from 32-bit halves (no compiler extension) */
static void mul128(uint64_t a, uint64_t b, uint64_t *hi, uint64_t *lo)
{
	uint64_t al = a & 0xffffffffu, ah = a >> 32, bl = b & 0xffffffffu, bh = b >> 32;
	uint64_t ll = al * bl, lh = al * bh, hl = ah * bl, hh = ah * bh;
	uint64_t mid = (ll >> 32) + (lh & 0xffffffffu) + (hl & 0xffffffffu);
	*lo = (ll & 0xffffffffu) | (mid << 32);
	*hi = hh + (lh >> 32) + (hl >> 32) + (mid >> 32);
}

static uint64_t fmul(int d, uint64_t x, uint64_t y, uint32_t *fpscr)
{
	unp a = unpack(d, x, fpscr), b = unpack(d, y, fpscr);
	uint64_t r;
	if (nans(d, &a, &b, fpscr, &r))
		return r;
	int sign = a.sign ^ b.sign;
	if (a.cls == C_INF || b.cls == C_INF) {
		if (a.cls == C_ZERO || b.cls == C_ZERO)
			return invalid(d, fpscr);
		return zero_of(d, sign) | INFB(d);
	}
	if (a.cls == C_ZERO || b.cls == C_ZERO)
		return zero_of(d, sign);
	uint64_t hi, lo;
	mul128(a.sig, b.sig, &hi, &lo);	/* in [2^124, 2^126) */
	uint64_t s = (hi << 2) | (lo >> 62), st = (lo & ((1ull << 62) - 1)) != 0;
	int32_t e = a.e + b.e;
	if (s >> 63) {
		st |= s & 1;
		s >>= 1;
		e++;
	}
	return round_pack(d, sign, e, s | st, fpscr);
}

static uint64_t fdiv(int d, uint64_t x, uint64_t y, uint32_t *fpscr)
{
	unp a = unpack(d, x, fpscr), b = unpack(d, y, fpscr);
	uint64_t r;
	if (nans(d, &a, &b, fpscr, &r))
		return r;
	int sign = a.sign ^ b.sign;
	if (a.cls == C_INF)
		return b.cls == C_INF ? invalid(d, fpscr) : (zero_of(d, sign) | INFB(d));
	if (b.cls == C_INF)
		return zero_of(d, sign);
	if (b.cls == C_ZERO) {
		if (a.cls == C_ZERO)
			return invalid(d, fpscr);
		*fpscr |= FPSCR_DZC;
		return zero_of(d, sign) | INFB(d);
	}
	if (a.cls == C_ZERO)
		return zero_of(d, sign);
	uint64_t rem = a.sig, q = 0;
	for (int i = 0; i < 64; i++) {
		q <<= 1;
		if (rem >= b.sig) {
			rem -= b.sig;
			q |= 1;
		}
		rem <<= 1;
	}
	int32_t e = a.e - b.e - 1;	/* q = floor(sa / sb * 2^63) */
	uint64_t st = rem != 0;
	if (q >> 63) {
		st |= q & 1;
		q >>= 1;
		e++;
	}
	return round_pack(d, sign, e, q | st, fpscr);
}

static uint64_t fsqrt(int d, uint64_t x, uint32_t *fpscr)
{
	unp a = unpack(d, x, fpscr);
	uint64_t r;
	if (nans(d, &a, 0, fpscr, &r))
		return r;
	if (a.cls == C_ZERO)
		return a.bits;
	if (a.sign)
		return invalid(d, fpscr);
	if (a.cls == C_INF)
		return a.bits;
	uint64_t m = a.sig >> 10;	/* exact: at most 53 significant bits; m in [2^52, 2^53) */
	int32_t t = a.e - 52;		/* value = m * 2^t */
	if (t & 1) {
		m <<= 1;
		t--;
	}
	uint64_t root = 0, rem = 0;
	for (int p = 108; p >= 0; p -= 2) {
		rem = (rem << 2) | (p >= 56 ? (m >> (p - 56)) & 3u : 0);
		uint64_t trial = (root << 2) | 1u;
		if (rem >= trial) {
			rem -= trial;
			root = (root << 1) | 1u;
		} else {
			root <<= 1;
		}
	}
	/* root = floor(sqrt(m * 2^56)) in [2^54, 2^55): value = root * 2^((t - 56) / 2) */
	return round_pack(d, 0, (t - 56) / 2 + 54, (root << 8) | (rem != 0), fpscr);
}

uint64_t xh_sqrt64(uint64_t bits)
{
	uint32_t f = 0;
	return fsqrt(1, bits, &f);
}

static void vcmp(int d, int e, uint64_t x, uint64_t y, uint32_t *fpscr)
{
	unp a = unpack(d, x, fpscr), b = unpack(d, y, fpscr);
	uint32_t nzcv;
	if (a.cls == C_NAN || b.cls == C_NAN) {
		if (e || (a.cls == C_NAN && !(a.bits & QBIT(d))) || (b.cls == C_NAN && !(b.bits & QBIT(d))))
			*fpscr |= FPSCR_IOC;
		nzcv = 0x3;
	} else {
		/* order as signed magnitudes: zeros equal whatever their sign */
		int lt, eq;
		if (a.cls == C_ZERO && b.cls == C_ZERO) {
			lt = 0;
			eq = 1;
		} else {
			uint64_t ma = a.cls == C_ZERO ? 0 : (a.bits & ~SIGNB(d)), mb = b.cls == C_ZERO ? 0 : (b.bits & ~SIGNB(d));
			int sa = a.cls == C_ZERO ? 0 : a.sign, sb = b.cls == C_ZERO ? 0 : b.sign;
			if (sa != sb) {
				lt = sa;
				eq = 0;
			} else {
				eq = ma == mb;
				lt = sa ? ma > mb : ma < mb;
			}
		}
		nzcv = eq ? 0x6 : lt ? 0x8 : 0x2;
	}
	*fpscr = (*fpscr & 0x0fffffffu) | (nzcv << 28);
}

/* float/double -> 32-bit integer; rmode as FPSCR.RMode (3 = towards zero) */
static uint32_t to_int(int d, uint64_t x, int sgn, uint32_t rm, uint32_t *fpscr)
{
	unp a = unpack(d, x, fpscr);
	uint64_t lo_mag = sgn ? 0x80000000u : 0, hi_mag = sgn ? 0x7fffffffu : 0xffffffffu;
	if (a.cls == C_NAN) {
		*fpscr |= FPSCR_IOC;
		return 0;
	}
	if (a.cls == C_ZERO)
		return 0;
	uint64_t ip = 0, rest = 0, half = 0;
	int big = 0;
	if (a.cls == C_INF || a.e > 40) {
		big = 1;
	} else if (a.e >= 0) {
		int sh = 62 - a.e;
		ip = a.sig >> sh;
		rest = a.sig & ((1ull << sh) - 1);
		half = 1ull << (sh - 1);
	} else {
		/* |value| < 1: compare with one half on the scaled significand */
		ip = 0;
		rest = a.e == -1 ? a.sig : 1;	/* e < -1: below one half, nonzero */
		half = a.e == -1 ? (1ull << 62) : 2;
	}
	if (!big) {
		int up = 0;
		switch (rm) {
		case 0: up = rest > half || (rest == half && (ip & 1)); break;
		case 1: up = rest && !a.sign; break;
		case 2: up = rest && a.sign; break;
		default: break;
		}
		ip += (uint64_t)up;
		if (a.sign ? ip <= lo_mag : ip <= hi_mag) {
			if (rest)
				*fpscr |= FPSCR_IXC;
			return a.sign ? (uint32_t)(0 - (uint32_t)ip) : (uint32_t)ip;
		}
	}
	*fpscr |= FPSCR_IOC;
	return a.sign ? (sgn ? 0x80000000u : 0) : (uint32_t)hi_mag;
}

static uint64_t from_int(int d, uint32_t v, int sgn, uint32_t *fpscr)
{
	int sign = sgn && (v >> 31);
	uint64_t mag = sign ? (uint64_t)(0u - v) : v;
	if (!mag)
		return 0;
	int m = msb64(mag);
	return round_pack(d, sign, m, mag << (62 - m), fpscr);
}

static uint64_t cvt_other(int d, uint64_t x, uint32_t *fpscr)
{
	unp a = unpack(d, x, fpscr);
	int o = !d;
	if (a.cls == C_NAN) {
		if (!(a.bits & QBIT(d)))
			*fpscr |= FPSCR_IOC;
		if (*fpscr & FPSCR_DN)
			return DNAN(o);
		if (d)	/* double -> single: keep the top fraction bits */
			return (uint32_t)(((x >> 63) << 31) | 0x7fc00000u | (uint32_t)((x >> 29) & 0x003fffffu));
		return ((uint64_t)(x >> 31) << 63) | 0x7ff8000000000000ull | ((x & 0x003fffffull) << 29);
	}
	if (a.cls == C_INF)
		return zero_of(o, a.sign) | INFB(o);
	if (a.cls == C_ZERO)
		return zero_of(o, a.sign);
	return round_pack(o, a.sign, a.e, a.sig, fpscr);
}

uint64_t xh_vfp(uint32_t op, int dbl, uint64_t a, uint64_t b, uint64_t c, uint32_t *fpscr)
{
	int d = dbl ? 1 : 0;
	if (!d) {
		a &= 0xffffffffu;
		b &= 0xffffffffu;
		c &= 0xffffffffu;
	}
	uint32_t rm = (*fpscr >> 22) & 3u;
	switch (op) {
	case 0: return fadd(d, b, c, 0, fpscr);
	case 1: return fadd(d, b, c, 1, fpscr);
	case 2: return fmul(d, b, c, fpscr);
	case 3:	/* VNMUL: FPNeg(FPMul(n, m)): the sign of a NaN flips too [verified: qemu-arm; ARM ARM FPNeg] */
		return fmul(d, b, c, fpscr) ^ SIGNB(d);
	case 4: return fdiv(d, b, c, fpscr);
	case 5: case 6: case 7: case 8: {
		/* MLA: d + n*m; MLS: d + -(n*m); NMLA: -d + -(n*m); NMLS: -d + n*m (VFPv2: the product is rounded, then the
		 * sum; negations are sign flips before the add, NaNs included) */
		uint64_t p = fmul(d, b, c, fpscr);
		if (op == 6 || op == 7)
			p ^= SIGNB(d);
		return fadd(d, (op == 7 || op == 8) ? a ^ SIGNB(d) : a, p, 0, fpscr);
	}
	case 9: return fsqrt(d, c, fpscr);
	case 10: vcmp(d, 0, b, c, fpscr); return 0;
	case 11: vcmp(d, 1, b, c, fpscr); return 0;
	case 12: return cvt_other(d, c, fpscr);
	case 13: return from_int(d, (uint32_t)c, 0, fpscr);
	case 14: return from_int(d, (uint32_t)c, 1, fpscr);
	case 15: return to_int(d, c, 0, 3, fpscr);
	case 16: return to_int(d, c, 0, rm, fpscr);
	case 17: return to_int(d, c, 1, 3, fpscr);
	case 18: return to_int(d, c, 1, rm, fpscr);
	case 19: return c;					/* VMOV (FCPY): bits, no flags */
	case 20: return c & ~SIGNB(d);		/* VABS */
	case 21: return c ^ SIGNB(d);		/* VNEG */
	default: return 0;
	}
}

/* ---- short vectors (VFPv2, ARM DDI 0100I C5.1: register banks of 8 singles / 4 doubles; bank 0 is scalar) ---- */

static uint64_t rd_reg(const uint64_t *dr, int d, uint32_t n)
{
	return d ? dr[n] : ((n & 1) ? dr[n / 2] >> 32 : dr[n / 2] & 0xffffffffu);
}

static void wr_reg(uint64_t *dr, int d, uint32_t n, uint64_t v)
{
	if (d)
		dr[n] = v;
	else if (n & 1)
		dr[n / 2] = (dr[n / 2] & 0xffffffffu) | (v << 32);
	else
		dr[n / 2] = (dr[n / 2] & ~0xffffffffull) | (v & 0xffffffffu);
}

void xh_vfp_vector(uint32_t op, int dbl, uint32_t vd, uint32_t vn, uint32_t vm, uint64_t *dregs, uint32_t *fpscr)
{
	int d = dbl ? 1 : 0;
	uint32_t bank = d ? 4u : 8u;
	uint32_t len = ((*fpscr >> 16) & 7u) + 1u;
	uint32_t stride = ((*fpscr >> 20) & 3u) == 3u ? 2u : 1u;	/* 01/10 are UNPREDICTABLE: read as 1 [inferred] */
	if (vd < bank)
		len = 1;	/* destination in bank 0: a scalar operation */
	int m_scalar = vm < bank;
	for (uint32_t i = 0; i < len; i++) {
		uint32_t off = i * stride;
		uint32_t rd = (vd & ~(bank - 1)) | ((vd + off) & (bank - 1));
		uint32_t rn = (vn & ~(bank - 1)) | ((vn + off) & (bank - 1));
		uint32_t rmr = m_scalar ? vm : ((vm & ~(bank - 1)) | ((vm + off) & (bank - 1)));
		uint64_t r = xh_vfp(op, d, rd_reg(dregs, d, rd), rd_reg(dregs, d, rn), rd_reg(dregs, d, rmr), fpscr);
		wr_reg(dregs, d, rd, r);
	}
}
