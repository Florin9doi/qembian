/* xb_a64_helpers.c: the a64 back end's helper table (xi_helper id -> function with one signature), called from emitted
 * code through xb_a64_call (x0-x2 = values, x3 = &xr_thread.aux). The C semantics are helpers/ (xh.h); this file only
 * adapts the signatures, as the evaluator's call_helper does. A const table: no mutable state. Original work for qembian. */
#include "xb_a64.h"
#include "xh.h"

typedef uint64_t (*xb_hfn)(uint64_t a, uint64_t b, uint64_t c, uint32_t *aux);

#define PAR(f, o) static uint64_t par_##f##_##o(uint64_t a, uint64_t b, uint64_t c, uint32_t *aux) \
	{ (void)c; return xh_parallel(f, o, (uint32_t)a, (uint32_t)b, aux); }
#define PAR6(f) PAR(f, 0) PAR(f, 1) PAR(f, 2) PAR(f, 3) PAR(f, 4) PAR(f, 5)
PAR6(0) PAR6(1) PAR6(2) PAR6(3) PAR6(4) PAR6(5)
#define PARE(f) (const void *)par_##f##_0, (const void *)par_##f##_1, (const void *)par_##f##_2, \
	(const void *)par_##f##_3, (const void *)par_##f##_4, (const void *)par_##f##_5

#define H3(name, expr) static uint64_t name(uint64_t a, uint64_t b, uint64_t c, uint32_t *aux) \
	{ uint32_t x = (uint32_t)a, y = (uint32_t)b, z = (uint32_t)c; (void)x; (void)y; (void)z; (void)c; (void)aux; return expr; }
H3(h_qadd, xh_qaddsub(0, x, y, aux))
H3(h_qsub, xh_qaddsub(1, x, y, aux))
H3(h_qdadd, xh_qaddsub(2, x, y, aux))
H3(h_qdsub, xh_qaddsub(3, x, y, aux))
H3(h_ssat, xh_ssat(x, y, aux))
H3(h_usat, xh_usat(x, y, aux))
H3(h_ssat16, xh_ssat16(x, y, aux))
H3(h_usat16, xh_usat16(x, y, aux))
H3(h_sel, xh_sel(x, y, z))
H3(h_usad8, xh_usad8(x, y))
H3(h_sxtab16, xh_xtab16(1, x, y))
H3(h_uxtab16, xh_xtab16(0, x, y))
H3(h_smlabb, xh_smla(0, 0, x, y, z, aux))
H3(h_smlatb, xh_smla(1, 0, x, y, z, aux))
H3(h_smlabt, xh_smla(0, 1, x, y, z, aux))
H3(h_smlatt, xh_smla(1, 1, x, y, z, aux))
H3(h_smlawb, xh_smlaw(0, x, y, z, aux))
H3(h_smlawt, xh_smlaw(1, x, y, z, aux))
H3(h_smlalbb, xh_smlal(0, 0, x, y, c))
H3(h_smlaltb, xh_smlal(1, 0, x, y, c))
H3(h_smlalbt, xh_smlal(0, 1, x, y, c))
H3(h_smlaltt, xh_smlal(1, 1, x, y, c))
H3(h_smlad, xh_smlad(0, 0, x, y, z, aux))
H3(h_smladx, xh_smlad(0, 1, x, y, z, aux))
H3(h_smlsd, xh_smlad(1, 0, x, y, z, aux))
H3(h_smlsdx, xh_smlad(1, 1, x, y, z, aux))
H3(h_smlald, xh_smlald(0, 0, x, y, c))
H3(h_smlaldx, xh_smlald(0, 1, x, y, c))
H3(h_smlsld, xh_smlald(1, 0, x, y, c))
H3(h_smlsldx, xh_smlald(1, 1, x, y, c))
H3(h_smmla, xh_smmla(0, 0, x, y, z))
H3(h_smmlar, xh_smmla(0, 1, x, y, z))
H3(h_smmls, xh_smmla(1, 0, x, y, z))
H3(h_smmlsr, xh_smmla(1, 1, x, y, z))
H3(h_none, 0)

#define VFP(o) \
	static uint64_t vfp_##o##_s(uint64_t a, uint64_t b, uint64_t c, uint32_t *aux) { return xh_vfp(o, 0, a, b, c, aux); } \
	static uint64_t vfp_##o##_d(uint64_t a, uint64_t b, uint64_t c, uint32_t *aux) { return xh_vfp(o, 1, a, b, c, aux); }
VFP(0) VFP(1) VFP(2) VFP(3) VFP(4) VFP(5) VFP(6) VFP(7) VFP(8) VFP(9) VFP(10) VFP(11) VFP(12) VFP(13) VFP(14)
VFP(15) VFP(16) VFP(17) VFP(18) VFP(19) VFP(20) VFP(21)
#define VFPE(o) (const void *)vfp_##o##_s, (const void *)vfp_##o##_d

static void vfp_vector(xg_context *ctx, uint32_t x)
{
	xh_vfp_vector(XI_VEC_OP(x), (int)XI_VEC_DBL(x), XI_VEC_VD(x), XI_VEC_VN(x), XI_VEC_VM(x), ctx->d, &ctx->fpscr);
}

#define N4 (const void *)h_none, (const void *)h_none, (const void *)h_none, (const void *)h_none
const void *const xb_a64_helpers[XB_A64_NHELPERS] = {
	PARE(0), PARE(1), PARE(2), PARE(3), PARE(4), PARE(5),
	(const void *)h_qadd, (const void *)h_qsub, (const void *)h_qdadd, (const void *)h_qdsub,
	(const void *)h_ssat, (const void *)h_usat, (const void *)h_ssat16, (const void *)h_usat16,
	(const void *)h_sel, (const void *)h_usad8, (const void *)h_sxtab16, (const void *)h_uxtab16,
	(const void *)h_smlabb, (const void *)h_smlatb, (const void *)h_smlabt, (const void *)h_smlatt,
	(const void *)h_smlawb, (const void *)h_smlawt,
	(const void *)h_smlalbb, (const void *)h_smlaltb, (const void *)h_smlalbt, (const void *)h_smlaltt,
	(const void *)h_smlad, (const void *)h_smladx, (const void *)h_smlsd, (const void *)h_smlsdx,
	(const void *)h_smlald, (const void *)h_smlaldx, (const void *)h_smlsld, (const void *)h_smlsldx,
	(const void *)h_smmla, (const void *)h_smmlar, (const void *)h_smmls, (const void *)h_smmlsr,
	/* 70..95: unused ids */
	N4, N4, N4, N4, N4, N4, (const void *)h_none, (const void *)h_none,
	VFPE(0), VFPE(1), VFPE(2), VFPE(3), VFPE(4), VFPE(5), VFPE(6), VFPE(7), VFPE(8), VFPE(9), VFPE(10), VFPE(11),
	VFPE(12), VFPE(13), VFPE(14), VFPE(15), VFPE(16), VFPE(17), VFPE(18), VFPE(19), VFPE(20), VFPE(21),
	N4,	/* 140..143: xi_vfpop 22, 23 (none) */
	(const void *)vfp_vector
};

_Static_assert(sizeof xb_a64_helpers / sizeof xb_a64_helpers[0] == XB_A64_NHELPERS, "table size");
_Static_assert(XI_H_SMMLSR == 69 && XI_H_VFP == 96 && XI_HELPER_COUNT == 144 && XH_V_COUNT == 22,
               "helper id layout (xi.h) changed: update xb_a64_helpers");
