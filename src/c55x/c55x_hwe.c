/*
 * c55x_hwe.c: the C55x hardware extensions for image and video, copr(k8, ...) / "COPR #k8".
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Sources: TI SPRU098 "TMS320C55x Hardware Extensions for Image/Video Applications" (functions, macros, control bits)
 * [V spru098]; the encodings, which that manual does not give, from dis55 4.4.1 on single-bit variants [V dis55]; the
 * order of loads and stores in the Nokia 770's MPEG-4 decoder (mpeg4.o: f_vd_idct, f_vd_InterpolateBlock) [V mpeg4.o]
 * and in the BB5 phones' video encoder (VideoEncoderSocket_Dyn) [V encoder].
 *
 * Modelled: the 8x8 DCT and inverse DCT, the half-pixel interpolation of the decoder and of the encoder (16x16 blocks),
 * motion estimation.  Not modelled, so the core traps: the 4x4 transforms (no program seen has them).
 */
#include <string.h>
#include "c55x_hwe.h"

/* ---- encodings [V dis55] ---- */

int c55x_hwe_decode(const uint8_t *b, int avail, C55xHweInsn *o)
{
    memset(o, 0, sizeof(*o));
    if (avail >= 5 && b[0] == 0x86 && b[4] == 0x9B && (b[3] & 0xE0) == 0x40) {
        /* ACy = copr(k8, ACx, Xmem, Ymem): 86 XXXMMMYY YMMMSSDD 010kkkkk 9B */
        o->kind = HWE_LOAD_XY;
        o->k8 = 0x20 | (b[3] & 0x1f);
        o->x = b[1] >> 2;
        o->y = (uint8_t)((b[1] & 3) << 4 | b[2] >> 4);
        o->src = b[2] >> 2 & 3;
        o->dst = b[2] & 3;
        return o->len = 5;
    }
    if (avail >= 5 && b[4] == 0x9B && (b[3] & 4) &&
        ((b[0] == 0x84 && (b[2] & 0x0C) == 0) || (b[0] == 0x85 && (b[2] & 0x0C) == 4))) {
        /* ACx, ACy = copr(k8, ACx, ACy, Xmem, Ymem, Cmem): 84 XXXMMMYY YMMM00mm kkSSDDkk 9B, k8 = 40h + kkkk; dis55 writes
         * k8 = 50h + kkkk, the initialisation, as "COPR2": 85 .. YMMM01mm .. 9B */
        o->kind = HWE_ME;
        o->k8 = (uint8_t)(0x40 | (b[0] & 1) << 4 | (b[3] >> 4 & 0x0C) | (b[3] & 3));
        o->x = b[1] >> 2;
        o->y = (uint8_t)((b[1] & 3) << 4 | b[2] >> 4);
        o->cm = b[2] & 3;
        o->src = b[3] >> 4 & 3;
        o->dst = b[3] >> 2 & 3;
        return o->len = 5;
    }
    if (avail >= 4 && b[0] == 0x54 && (b[1] & 0x0E) == 0x04 && b[2] == 0x5F && (b[3] & 0xC0) == 0x40) {
        /* ACy = copr(k8, ACx): 54 DDSS010k 5F 01kkkkkk */
        o->kind = HWE_REG;
        o->k8 = (uint8_t)((b[1] & 1) << 6 | (b[3] & 0x3f));
        o->dst = b[1] >> 6;
        o->src = b[1] >> 4 & 3;
        return o->len = 4;
    }
    if (avail >= 5 && b[0] == 0xED && (b[2] & 0x0C) == 0 && b[3] == 0x5F && (b[4] & 0xC0) == 0x40) {
        /* ACy = copr(k8, ACx, Lmem): ED AAAAAAAI SSDD00kk 5F 01kkkkkk */
        o->kind = HWE_LOAD_LMEM;
        o->k8 = (uint8_t)(b[2] << 6 | (b[4] & 0x3f));
        o->src = b[2] >> 6;
        o->dst = b[2] >> 4 & 3;
        return o->len = 5;
    }
    if (avail >= 5 && b[0] == 0xEB && (b[2] & 0x0C) == 0 && (b[3] & 0xFE) == 0x54 && (b[4] & 0x08) == 0) {
        /* ACy = copr(k8, ACx, ACy), Lmem = ACz: EB AAAAAAAI kkSS00kk 5x DDSS0kkk; "MOV AC, dbl(Lmem)" has 10 there */
        o->kind = HWE_STORE;
        o->k8 = (uint8_t)((b[4] & 7) << 4 | (b[2] >> 4 & 0x0C) | (b[2] & 3));
        o->st = b[2] >> 4 & 3;
        o->dst = b[4] >> 6;
        o->src = b[4] >> 4 & 3;
        return o->len = 5;
    }
    if (avail >= 6 && b[0] == 0x8E && (b[2] & 0x0F) == 0x0D && b[3] == 0xEB && (b[4] & 0x0C) == 0 && (b[5] & 0x0C) == 0) {
        /* ACy = copr(k8, ACx, Lmem), Lmem = ACz, fused: 8E XXXMMMYY YMMM1101 EB SSDD00kk kkSS00kk */
        o->kind = HWE_LOAD_STORE;
        o->k8 = (uint8_t)((b[4] & 3) << 4 | (b[5] >> 4 & 0x0C) | (b[5] & 3));
        o->x = b[1] >> 2;
        o->y = (uint8_t)((b[1] & 3) << 4 | b[2] >> 4);
        o->src = b[4] >> 6;
        o->dst = b[4] >> 4 & 3;
        o->st = b[5] >> 4 & 3;
        return o->len = 6;
    }
    return 0;
}

/* ---- inverse DCT, 8 points at a time ----
 *
 * The eight steps of a column [V spru098 2.3, appendix A.2]: 2Dh 2Fh 2Eh 3Ah 3Bh 29h 28h, then 2Ch (first pass) or 2Ah
 * (second pass).  2Dh, 29h, 28h, 2Ch/2Ah load inputs 0-7 of the NEXT column, two each; what 2Dh, 2Fh, 2Eh, 3Ah return is
 * stored by the following instruction: outputs 0-7 of the PREVIOUS column.  Here the column is computed at its last step.
 * 2Bh, the "special IDCT mode" between the passes: 2Ch has just loaded input 7 of the second pass's first line, which is
 * output 0 of the first pass's last column and is stored only by the instruction after next; the unit takes its own value
 * [V spru098 A.2, mpeg4.o 1051BFh-1051CDh; inferred: what it does is only this].
 *
 * Scale: inputs are the coefficients times 8, the second pass gives rounded samples [V mpeg4.o: a block with only a DC
 * coefficient skips the unit and is filled with (DC + 32) >> 6].  [inferred] The first pass keeps the scale of its
 * input (orthonormal), 16 bits, rounded: it goes only to the program's own scratch buffer.  The hardware's internal
 * widths are not published, so single samples may differ from the device by one. */

static void idct8(const int16_t in[8], int16_t out[8], int shift)
{
    /* cos(k pi / 16) / 2 * 2^15; k = 4 also stands for the DC term (1 / sqrt 8) */
    enum { C1 = 16069, C2 = 15137, C3 = 13623, C4 = 11585, C5 = 9102, C6 = 6270, C7 = 3196 };
    int64_t p = (int64_t)(in[0] + in[4]) * C4, m = (int64_t)(in[0] - in[4]) * C4;
    int64_t a = (int64_t)in[2] * C2 + (int64_t)in[6] * C6, b = (int64_t)in[2] * C6 - (int64_t)in[6] * C2;
    int64_t e[4] = { p + a, m + b, m - b, p - a };
    int64_t i1 = in[1], i3 = in[3], i5 = in[5], i7 = in[7];
    int64_t o[4] = {
        i1 * C1 + i3 * C3 + i5 * C5 + i7 * C7, i1 * C3 - i3 * C7 - i5 * C1 - i7 * C5,
        i1 * C5 - i3 * C1 + i5 * C7 + i7 * C3, i1 * C7 - i3 * C5 + i5 * C3 - i7 * C1,
    };
    for (int n = 0; n < 8; n++) {
        int64_t v = n < 4 ? e[n] + o[n] : e[7 - n] - o[7 - n];
        v = (v + (1ll << (shift - 1))) >> shift;
        out[n] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }
}

/* the forward transform.  Its eight steps are the inverse one's [V spru098 appendix A.1]: 24h 20h 21h 33h 32h 26h 27h, then
 * 25h (first pass) or 22h (second), and 23h between the passes.
 * Scale: samples << 3 in, true coefficients out, both passes as the inverse one's [V encoder: it loads the samples with
 * MOV *AR1+ << #3, takes 1/8 of the DC result as INTRADC, and scaler / 2 of DC and QP / 2 of the others as the
 * quantiser's rounding; with the scale 8 times larger every INTRADC was 254]. */
static void fdct8(const int16_t in[8], int16_t out[8], int shift)
{
    static const int16_t c[8] = { 0, 16069, 15137, 13623, 11585, 9102, 6270, 3196 };    /* cos(k pi / 16) / 2 * 2^15 */
    for (int k = 0; k < 8; k++) {
        int64_t v = 0;
        for (int n = 0; n < 8; n++) {
            int a = k ? (2 * n + 1) * k % 32 : 4;           /* the angle in pi / 16; 4 is 1 / sqrt 8, the DC term */
            if (a > 16) {
                a = 32 - a;
            }
            v += (int64_t)in[n] * (a > 8 ? -c[16 - a] : a == 8 ? 0 : c[a]);
        }
        v = (v + (1ll << (shift - 1))) >> shift;
        out[k] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }
}

static uint64_t pair(uint16_t hi, uint16_t lo)
{
    return (uint32_t)hi << 16 | lo;
}

static int dct_op(C55xHwe *h, int k8, uint32_t load, uint64_t *res)
{
    /* Xmem carries the odd input, Ymem the even one [V spru098 example 2-1: AR2 = the odd row] */
    int16_t odd = (int16_t)(load >> 16), even = (int16_t)load;
    int n = -1, first = -1;

    switch (k8) {
    case 0x2d: memcpy(h->pipe, h->in, sizeof(h->pipe)); n = 0; first = 0; break;
    case 0x2f: first = 2; break;
    case 0x2e: first = 4; break;
    case 0x3a: first = 6; break;
    case 0x3b: break;
    case 0x29: n = 2; break;
    case 0x28: n = 4; break;
    case 0x2c: idct8(h->pipe, h->out, 15); n = 6; break;
    case 0x2a: idct8(h->pipe, h->out, 18); n = 6; break;
    case 0x2b: case 0x23: h->in[7] = h->out[0]; break;
    case 0x24: memcpy(h->pipe, h->in, sizeof(h->pipe)); n = 0; first = 0; break;
    case 0x20: first = 2; break;
    case 0x21: first = 4; break;
    case 0x33: first = 6; break;
    case 0x32: break;
    case 0x26: n = 2; break;
    case 0x27: n = 4; break;
    case 0x25: fdct8(h->pipe, h->out, 15); n = 6; break;
    case 0x22: fdct8(h->pipe, h->out, 18); n = 6; break;
    default: return 0;
    }
    if (n >= 0) {
        h->in[n] = even;
        h->in[n + 1] = odd;
    }
    *res = first >= 0 ? pair((uint16_t)h->out[first], (uint16_t)h->out[first + 1]) : 0;
    return 1;
}

/* ---- pixel interpolation, decoder mode ----
 *
 * 00h sets the mode from ACx: bit 5 encoder, bit 4 rounding, bits 3-2 the vector (1 = U, between A and B on a line;
 * 2 = M, the middle of four; 3 = R, between B and D, one above the other), bits 1-0 the byte where the first pixel stands
 * in its 32-bit word [V spru098 4.3.1].  Then 10h loads four pixels of one line, 11h of the other, in turn; 12h and 13h
 * take their places at the end.  Each returns two pixels, one in each half of ACy.  An operation works on the word that the
 * one before it read, as in encoder mode: the last 13h of a block can read the first word of the next, which goes on
 * without another 00h [V encoder 0069BFh-0069DAh: V after U].
 *
 * [V mpeg4.o] Its twelve loops (three vectors, four alignments) use the first result of operation 6 after 00h for
 * alignments 0 and 1, of operation 7 for 2 and 3, and then eight in ten: operation n gives the pixels at byte
 * 2n - 12 + (alignment & 1) of the lines, a fixed delay behind the loads.  00h itself loads the first word of the line that
 * 11h continues, which is the block's own line; 10h has the line below it (AR3 = AR2 + one line).
 * [inferred] Rounding: (A + B + rnd) / 2, (A + B + C + D + 1 + rnd) / 4 as TI's patent US6930689 has it and MPEG-4 needs;
 * SPRU098 prints 2 * rnd for the second. */

static int line_byte(const uint64_t l[2], int behind)    /* the byte "behind" bytes before the end of the last load */
{
    return (int)(l[behind >> 3] >> (8 * (behind & 7)) & 0xff);
}

/* ---- pixel interpolation, encoder mode ----
 *
 * All half-pixel positions of a 16x16 block, from 18 lines of its surroundings (one pixel more on each side).  For line L and
 * columns c, c + 1 of the upper line (A, B) and the lower (C, D) one operation returns U = (A + B) / 2 and B itself for two
 * columns, the next M = (A + B + C + D) / 4 and R = (B + D) / 2; nine such pairs of operations make a line, 17 lines the
 * block [V spru098 4.2, figures 4-5 to 4-7, macros A.13-A.16; that the original pixel is B: M is the vector (-1/2, -1/2),
 * and the encoder's searches address all four kinds from the same pair].  Vector bits other than 0 ("alternate") put the two
 * U in the high half and the two originals in the low one, likewise M and R.
 *
 * The unit takes the word that the PREVIOUS operation read: even codes shift it into the upper line's register, odd ones
 * into the lower's, 12h and 13h into neither.  The styles (10h, 16h, 18h, 1Ah for a line's first word by its alignment)
 * only say how many of the four pixels count, which the alignment tells too.  So a line's first words come 1 (upper) and 2
 * (lower) operations after 18 L, its results from operation 18 L + 10 (alignment 3: + 11) on.  A first word anywhere else
 * is a program for another block size: not modelled, the core traps. */
static int interp_encode_op(C55xHwe *h, int k8, uint32_t load, uint64_t *res)
{
    static const uint8_t first[4] = { 0x10, 0x16, 0x18, 0x1a };
    int n = ++h->n, lower = k8 & 1, t = n - (h->misalign == 3 ? 11 : 10);

    if (n % 18 == 1 && k8 != first[h->misalign]) {
        return 0;
    }
    if (k8 != 0x12 && k8 != 0x13) {
        int line = (n - 1 - lower) / 18 & 1;
        if ((n - 1 - lower) % 18 == 0) {
            h->loads[lower] = 0;
        }
        if (h->loads[lower] < 6) {
            uint8_t *p = &h->px[lower][line][4 * h->loads[lower]++];
            for (int i = 0; i < 4; i++) {
                p[i] = (uint8_t)(h->latch >> (24 - 8 * i));
            }
        }
    }
    h->latch = load;
    *res = 0;
    if (t < 0) {
        return 1;
    }
    const uint8_t *u = &h->px[0][t / 18 & 1][h->misalign + t % 18 / 2 * 2], *l = &h->px[1][t / 18 & 1][h->misalign + t % 18 / 2 * 2];
    uint8_t between[2], right[2];
    for (int i = 0; i < 2; i++) {
        if (t & 1) {
            between[i] = (uint8_t)((u[i] + u[i + 1] + l[i] + l[i + 1] + 1 + h->round) >> 2);
            right[i] = (uint8_t)((u[i + 1] + l[i + 1] + h->round) >> 1);
        } else {
            between[i] = (uint8_t)((u[i] + u[i + 1] + h->round) >> 1);
            right[i] = u[i + 1];
        }
    }
    *res = h->vector ? pair((uint16_t)(between[0] << 8 | between[1]), (uint16_t)(right[0] << 8 | right[1]))
                     : pair((uint16_t)(between[0] << 8 | right[0]), (uint16_t)(between[1] << 8 | right[1]));
    return 1;
}

static int interp_op(C55xHwe *h, int k8, uint64_t src, uint32_t load, uint64_t *res)
{
    int below = !(k8 & 1);

    if (k8 == 0) {
        memset(h->line, 0, sizeof(h->line));
        h->misalign = src & 3;
        h->vector = src >> 2 & 3;
        h->round = src >> 4 & 1;
        h->coder = src >> 5 & 1;
        *res = 0;
        h->latch = load;
        h->n = 0;
        return h->coder || h->vector;
    }
    if (h->coder && k8 >= 0x10 && k8 <= 0x1d) {
        return interp_encode_op(h, k8, load, res);
    }
    if (k8 < 0x10 || k8 > 0x13 || h->coder || !h->vector) {
        return 0;
    }
    /* the word that the previous operation read goes into the block's line (even codes) or the one below (odd) */
    h->line[!below][1] = h->line[!below][1] << 32 | h->line[!below][0] >> 32;
    h->line[!below][0] = h->line[!below][0] << 32 | h->latch;
    h->latch = load;
    /* distance of pixel A from the last byte taken, in the block's line and in the one below */
    int off = h->misalign & 1, at[2] = { below ? 13 - off : 11 - off, below ? 9 - off : 11 - off };
    uint16_t px[2];

    for (int i = 0; i < 2; i++) {
        int a = line_byte(h->line[0], at[0] - i), b = line_byte(h->line[0], at[0] - i - 1);
        int c = line_byte(h->line[1], at[1] - i), d = line_byte(h->line[1], at[1] - i - 1);

        px[i] = (uint16_t)(h->vector == 1 ? (a + b + h->round) >> 1 :
                           h->vector == 2 ? (a + b + c + d + 1 + h->round) >> 2 : (b + d + h->round) >> 1);
    }
    *res = pair(px[0], px[1]);
    return 1;
}

int c55x_hwe_op(C55xHwe *h, int k8, uint64_t src, uint32_t load, uint64_t *result)
{
    return k8 < 0x20 ? interp_op(h, k8, src, load, result) : k8 < 0x40 ? dct_op(h, k8, load, result) : 0;
}

/* ---- motion estimation ----
 *
 * Up to three sums of absolute differences of a reference block (Cmem, two pixels a word) with blocks of the search window
 * that lie one "distance" apart: AD1 in ACx(15-0), AD2 in ACx(31-16), AD3 in ACy(15-0) [V spru098 3.3, 3.4.2; encoder
 * 005D27h].  k8 = 50h + 2 * (code of the distance) starts and clears the sums, else bits 3-1 enable AD3, AD2, AD1.
 *
 * An operation works on what the operations before it loaded [V the macros of appendix A; every sum of theirs then covers
 * exactly its block, tests/c55x test_copr_motion].  With S the last pair of the search window and R the last of the
 * reference: distances 2, 4, 8: AD1 = |S - R|, AD2 and AD3 take the reference 1/2 and 1 distance (in words: d / 2, d)
 * earlier.  Distance 1 ("for blocks whose first pixel is the second of a word"): AD2 = |S - R|, AD1 the pair that
 * straddles the last two words, AD3 the same with the reference one word earlier.  Distance 1/2: AD1 = |S - R|, AD2 and AD3
 * with the reference one word earlier, AD2 with the straddling pair, AD3 with S itself [V encoder 004BA4h: the same mode
 * searches x - 1, x, x + 1 for an odd x; its 4-block search 00492Ch gives AD3 a second pointer's block].
 *
 * Bit 0 of k8 says which line the pairs come from, 1 = X, 0 = Y; it is delayed with the reference, so that AD2 and AD3 can
 * finish a line while AD1 is on the next. */
static uint32_t sad2(uint16_t a, uint16_t b)
{
    int h = (a >> 8) - (b >> 8), l = (a & 0xff) - (b & 0xff);
    return (uint32_t)((h < 0 ? -h : h) + (l < 0 ? -l : l));
}

int c55x_hwe_me(C55xHwe *h, int k8, uint64_t ac[2], uint16_t x, uint16_t y, uint16_t c)
{
    if (k8 & 0x10) {
        int d = k8 >> 1 & 7;
        if ((k8 & 1) || (d != 1 && d != 2 && d < 4) || d == 7) {
            return 0;
        }
        h->dist = (uint8_t)(d == 1 ? 0 : d == 2 ? 1 : d == 4 ? 2 : d == 5 ? 4 : 8);
        memset(h->sel, 1, sizeof(h->sel));
        ac[0] = ac[1] = 0;
    } else {
        int d2 = h->dist == 0 ? 1 : h->dist / 2, d3 = h->dist == 0 ? 1 : h->dist;      /* delays of AD2 and AD3 */
        memmove(h->sel + 1, h->sel, sizeof(h->sel) - 1);
        h->sel[0] = k8 & 1;
        const uint16_t *s1 = h->s[!h->sel[0]], *s2 = h->s[!h->sel[d2]], *s3 = h->s[!h->sel[d3]];
        #define STRADDLE(s) ((uint16_t)((s)[1] << 8 | (s)[0] >> 8))
        uint32_t a1 = ac[0] & 0xffff, a2 = ac[0] >> 16 & 0xffff, a3 = ac[1] & 0xffff;
        if (k8 & 2) {
            a1 += sad2(h->dist == 1 ? STRADDLE(s1) : s1[0], h->r[0]);
        }
        if (k8 & 4) {
            a2 += sad2(h->dist == 0 ? STRADDLE(s2) : s2[0], h->r[d2]);
        }
        if (k8 & 8) {
            a3 += sad2(h->dist == 1 ? STRADDLE(s3) : s3[0], h->r[d3]);
        }
        #undef STRADDLE
        ac[0] = (uint64_t)(a2 & 0xffff) << 16 | (a1 & 0xffff);
        ac[1] = a3 & 0xffff;
    }
    h->s[0][1] = h->s[0][0];
    h->s[1][1] = h->s[1][0];
    h->s[0][0] = x;
    h->s[1][0] = y;
    memmove(h->r + 1, h->r, sizeof(h->r) - sizeof(h->r[0]));
    h->r[0] = c;
    return 1;
}
