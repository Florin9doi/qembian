/* xh.h: C semantics of rare guest instructions, called from translated code (module `helpers`, prefix xh_;
 * hosted-arm64 plan 5.2, 5.8). Plain functions of values: no guest memory, no context, no IR types (helpers include
 * nothing of ir; the IR's helper ids are mapped to these functions by each back end and by the test evaluator).
 *
 * Values are passed as uint64_t (32-bit operands in the low half, singles as their bit pattern). `aux` is the
 * helper's side value: for the saturating family the Q bit to OR in (set to 0/1), for the parallel S/U family the new
 * GE (bits 19:16), for VFP the FPSCR (in: control bits; out: + cumulative flags, NZCV for compares).
 * C11, freestanding, no state. Original work for qembian. */
#ifndef XH_H
#define XH_H
#include <stdint.h>

/* parallel add/subtract: family 0 S, 1 Q, 2 SH, 3 U, 4 UQ, 5 UH; op 0 ADD16, 1 ASX, 2 SAX, 3 SUB16, 4 ADD8, 5 SUB8 */
uint32_t xh_parallel(uint32_t family, uint32_t op, uint32_t a, uint32_t b, uint32_t *ge);
/* QADD/QSUB/QDADD/QDSUB (which 0..3): rm op rn (doubled); *q = 1 on saturation */
uint32_t xh_qaddsub(uint32_t which, uint32_t rm, uint32_t rn, uint32_t *q);
uint32_t xh_ssat(uint32_t v, uint32_t bits, uint32_t *q);	/* bits 1..32 */
uint32_t xh_usat(uint32_t v, uint32_t bits, uint32_t *q);	/* bits 0..31 */
uint32_t xh_ssat16(uint32_t v, uint32_t bits, uint32_t *q);
uint32_t xh_usat16(uint32_t v, uint32_t bits, uint32_t *q);
uint32_t xh_sel(uint32_t rn, uint32_t rm, uint32_t ge);
uint32_t xh_usad8(uint32_t a, uint32_t b);
uint32_t xh_xtab16(int sign, uint32_t rn, uint32_t rm_rotated);	/* rn + extend bytes 0 and 2, per halfword */
/* SMLA<x><y>: x, y pick the top halves of rm, rs; *q on overflow of the accumulate */
uint32_t xh_smla(int x, int y, uint32_t rm, uint32_t rs, uint32_t ra, uint32_t *q);
uint32_t xh_smlaw(int y, uint32_t rm, uint32_t rs, uint32_t ra, uint32_t *q);
uint64_t xh_smlal(int x, int y, uint32_t rm, uint32_t rs, uint64_t acc);
/* dual 16x16: sub = products subtracted, x = rs halves exchanged */
uint32_t xh_smlad(int sub, int x, uint32_t rm, uint32_t rs, uint32_t ra, uint32_t *q);
uint64_t xh_smlald(int sub, int x, uint32_t rm, uint32_t rs, uint64_t acc);
/* SMMLA/SMMLS (+R rounding): the top word of ra:0 +/- rm*rs */
uint32_t xh_smmla(int sub, int round, uint32_t rm, uint32_t rs, uint32_t ra);

/* VFP (VFPv2 as the ARM1176 runs it, plan 5.3): op = the IR's xi_vfpop numbering (repeated here so helpers do not
 * include ir): 0 ADD 1 SUB 2 MUL 3 NMUL 4 DIV 5 MLA 6 MLS 7 NMLA 8 NMLS 9 SQRT 10 CMP 11 CMPE 12 CVT_OTHER 13 UITO
 * 14 SITO 15 TOUI 16 TOUIR 17 TOSI 18 TOSIR 19 CPY 20 ABS 21 NEG. a = accumulator (MLA family), b = n, c = m;
 * dbl = double precision (CVT_OTHER: of the source; TO*: of the source; *ITO: of the result). FPSCR.RMode, FZ, DN
 * honoured, cumulative flags set; integer code only (no host floating point). One element: LEN/STRIDE not read. */
enum { XH_V_COUNT = 22 };
uint64_t xh_vfp(uint32_t op, int dbl, uint64_t a, uint64_t b, uint64_t c, uint32_t *fpscr);
/* a VFP data-processing op under FPSCR.LEN/STRIDE (VFPv2 short vectors: banks of 8 singles / 4 doubles, a destination
 * in bank 0 is scalar, an m operand in bank 0 is a scalar for every element): runs on the register file d0-d15 */
void xh_vfp_vector(uint32_t op, int dbl, uint32_t vd, uint32_t vn, uint32_t vm, uint64_t *dregs, uint32_t *fpscr);

/* exactly rounded square root of a double's bit pattern (no libm in freestanding code) */
uint64_t xh_sqrt64(uint64_t bits);

#endif
