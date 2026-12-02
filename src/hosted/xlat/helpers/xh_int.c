/* xh_int.c: integer helpers (ARMv5TE/ARMv6 saturating, parallel, DSP multiplies; ARM DDI 0100I A4.1).
 * Original work for qembian. */
#include "xh.h"

static int32_t sat_s(int64_t v, int32_t lo, int32_t hi, uint32_t *q)
{
	if (v < lo) {
		*q = 1;
		return lo;
	}
	if (v > hi) {
		*q = 1;
		return hi;
	}
	return (int32_t)v;
}

/* one lane: a op b, signed/unsigned of `bits` width; returns the lane result, *geb = GE bit(s) for S/U forms */
static uint32_t lane(uint32_t fam, int sub, uint32_t a, uint32_t b, uint32_t bits, uint32_t *geb)
{
	int64_t sa, sb, r;
	uint32_t mask = (1u << bits) - 1u;
	int sgn = fam < 3;
	if (sgn) {
		sa = (int64_t)(int32_t)(a << (32 - bits)) >> (32 - bits);
		sb = (int64_t)(int32_t)(b << (32 - bits)) >> (32 - bits);
	} else {
		sa = a & mask;
		sb = b & mask;
	}
	r = sub ? sa - sb : sa + sb;
	int64_t lo = sgn ? -((int64_t)1 << (bits - 1)) : 0;
	int64_t hi = sgn ? ((int64_t)1 << (bits - 1)) - 1 : (int64_t)mask;
	switch (fam) {
	case 0:	/* S: GE = result >= 0 */
		*geb = r >= 0;
		return (uint32_t)r & mask;
	case 3:	/* U: GE = carry (add) / no borrow (sub) */
		*geb = sub ? r >= 0 : r > (int64_t)mask;
		return (uint32_t)r & mask;
	case 1: case 4:	/* Q, UQ: saturate */
		if (r < lo)
			r = lo;
		if (r > hi)
			r = hi;
		return (uint32_t)r & mask;
	default:	/* SH, UH: halve */
		return (uint32_t)(r >> 1) & mask;
	}
}

uint32_t xh_parallel(uint32_t family, uint32_t op, uint32_t a, uint32_t b, uint32_t *ge)
{
	uint32_t r = 0, g = 0, gb = 0;
	if (op >= 4) {	/* ADD8 / SUB8 */
		for (uint32_t i = 0; i < 4; i++) {
			r |= lane(family, op == 5, a >> (8 * i), b >> (8 * i), 8, &gb) << (8 * i);
			g |= gb << i;
		}
	} else {
		/* lane 0 (low) and lane 1 (high): ADD16, ASX (lo = a.lo - b.hi, hi = a.hi + b.lo), SAX, SUB16 */
		uint32_t al = a & 0xffffu, ah = a >> 16, bl = b & 0xffffu, bh = b >> 16;
		uint32_t lo, hi, g0 = 0, g1 = 0;
		switch (op) {
		case 0: lo = lane(family, 0, al, bl, 16, &g0); hi = lane(family, 0, ah, bh, 16, &g1); break;
		case 1: lo = lane(family, 1, al, bh, 16, &g0); hi = lane(family, 0, ah, bl, 16, &g1); break;
		case 2: lo = lane(family, 0, al, bh, 16, &g0); hi = lane(family, 1, ah, bl, 16, &g1); break;
		default: lo = lane(family, 1, al, bl, 16, &g0); hi = lane(family, 1, ah, bh, 16, &g1); break;
		}
		r = lo | (hi << 16);
		g = (g0 ? 3u : 0u) | (g1 ? 12u : 0u);
	}
	if (family == 0 || family == 3)
		*ge = g << 16;
	return r;
}

uint32_t xh_qaddsub(uint32_t which, uint32_t rm, uint32_t rn, uint32_t *q)
{
	*q = 0;
	int64_t n = (int32_t)rn;
	if (which >= 2)
		n = sat_s(2 * n, INT32_MIN, INT32_MAX, q);
	int64_t r = (which & 1) ? (int64_t)(int32_t)rm - n : (int64_t)(int32_t)rm + n;
	return (uint32_t)sat_s(r, INT32_MIN, INT32_MAX, q);
}

uint32_t xh_ssat(uint32_t v, uint32_t bits, uint32_t *q)
{
	*q = 0;
	int64_t hi = ((int64_t)1 << (bits - 1)) - 1;
	return (uint32_t)sat_s((int32_t)v, (int32_t)(-hi - 1), (int32_t)hi, q);
}

uint32_t xh_usat(uint32_t v, uint32_t bits, uint32_t *q)
{
	*q = 0;
	int64_t hi = ((int64_t)1 << bits) - 1, x = (int32_t)v;
	if (x < 0) {
		*q = 1;
		return 0;
	}
	if (x > hi) {
		*q = 1;
		return (uint32_t)hi;
	}
	return (uint32_t)x;
}

uint32_t xh_ssat16(uint32_t v, uint32_t bits, uint32_t *q)
{
	uint32_t q0, q1;
	uint32_t lo = xh_ssat((uint32_t)(int32_t)(int16_t)(v & 0xffffu), bits, &q0);
	uint32_t hi = xh_ssat((uint32_t)(int32_t)(int16_t)(v >> 16), bits, &q1);
	*q = q0 | q1;
	return (lo & 0xffffu) | (hi << 16);
}

uint32_t xh_usat16(uint32_t v, uint32_t bits, uint32_t *q)
{
	uint32_t q0, q1;
	uint32_t lo = xh_usat((uint32_t)(int32_t)(int16_t)(v & 0xffffu), bits, &q0);
	uint32_t hi = xh_usat((uint32_t)(int32_t)(int16_t)(v >> 16), bits, &q1);
	*q = q0 | q1;
	return (lo & 0xffffu) | (hi << 16);
}

uint32_t xh_sel(uint32_t rn, uint32_t rm, uint32_t ge)
{
	uint32_t r = 0;
	for (uint32_t i = 0; i < 4; i++)
		r |= (((ge >> (16 + i)) & 1u) ? rn : rm) & (0xffu << (8 * i));
	return r;
}

uint32_t xh_usad8(uint32_t a, uint32_t b)
{
	uint32_t s = 0;
	for (uint32_t i = 0; i < 4; i++) {
		uint32_t x = (a >> (8 * i)) & 0xffu, y = (b >> (8 * i)) & 0xffu;
		s += x > y ? x - y : y - x;
	}
	return s;
}

uint32_t xh_xtab16(int sign, uint32_t rn, uint32_t m)
{
	uint32_t b0 = m & 0xffu, b2 = (m >> 16) & 0xffu;
	if (sign) {
		b0 = (uint32_t)(int32_t)(int8_t)b0;
		b2 = (uint32_t)(int32_t)(int8_t)b2;
	}
	uint32_t lo = (rn + b0) & 0xffffu, hi = ((rn >> 16) + b2) & 0xffffu;
	return lo | (hi << 16);
}

static int32_t half(uint32_t v, int top)
{
	return top ? (int16_t)(v >> 16) : (int16_t)(v & 0xffffu);
}

static uint32_t add_q(int64_t p, uint32_t ra, uint32_t *q)
{
	int64_t r = p + (int32_t)ra;
	*q = (r < INT32_MIN || r > INT32_MAX) ? 1u : 0u;
	return (uint32_t)r;
}

uint32_t xh_smla(int x, int y, uint32_t rm, uint32_t rs, uint32_t ra, uint32_t *q)
{
	return add_q((int64_t)half(rm, x) * half(rs, y), ra, q);
}

uint32_t xh_smlaw(int y, uint32_t rm, uint32_t rs, uint32_t ra, uint32_t *q)
{
	int64_t p = ((int64_t)(int32_t)rm * half(rs, y)) >> 16;
	return add_q(p, ra, q);
}

uint64_t xh_smlal(int x, int y, uint32_t rm, uint32_t rs, uint64_t acc)
{
	return acc + (uint64_t)(int64_t)((int64_t)half(rm, x) * half(rs, y));
}

uint32_t xh_smlad(int sub, int x, uint32_t rm, uint32_t rs, uint32_t ra, uint32_t *q)
{
	int64_t p1 = (int64_t)half(rm, 0) * half(rs, x), p2 = (int64_t)half(rm, 1) * half(rs, !x);
	return add_q(sub ? p1 - p2 : p1 + p2, ra, q);
}

uint64_t xh_smlald(int sub, int x, uint32_t rm, uint32_t rs, uint64_t acc)
{
	int64_t p1 = (int64_t)half(rm, 0) * half(rs, x), p2 = (int64_t)half(rm, 1) * half(rs, !x);
	return acc + (uint64_t)(sub ? p1 - p2 : p1 + p2);
}

uint32_t xh_smmla(int sub, int round, uint32_t rm, uint32_t rs, uint32_t ra)
{
	uint64_t p = (uint64_t)((int64_t)(int32_t)rm * (int32_t)rs);
	uint64_t a = (uint64_t)ra << 32;
	uint64_t r = sub ? a - p : a + p;
	if (round)
		r += 0x80000000u;
	return (uint32_t)(r >> 32);
}
