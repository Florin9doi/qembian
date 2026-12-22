/*
 * c55x_hwe.c: the C55x hardware extensions for image and video, copr(k8, ...) / "COPR #k8".
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Sources: TI SPRU098 "TMS320C55x Hardware Extensions for Image/Video Applications" (functions, macros, control bits)
 * [V spru098]; the encodings, which that manual does not give, from dis55 4.4.1 on single-bit variants [V dis55]; the
 * order of loads and stores in the Nokia 770's MPEG-4 decoder (mpeg4.o: f_vd_idct, f_vd_InterpolateBlock) [V mpeg4.o].
 *
 * Modelled: the 8x8 inverse DCT and the decoder's half-pixel interpolation.  Not modelled, so the core traps: forward
 * and 4x4 DCT, motion estimation, the encoder's interpolation.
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

static uint64_t pair(uint16_t hi, uint16_t lo)
{
    return (uint32_t)hi << 16 | lo;
}

static int idct_op(C55xHwe *h, int k8, uint32_t load, uint64_t *res)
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
    case 0x2b: h->in[7] = h->out[0]; break;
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
 * take their places at the end without a load.  Each returns two pixels, one in each half of ACy.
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

static int interp_op(C55xHwe *h, int k8, uint64_t src, uint32_t load, uint64_t *res)
{
    int below = !(k8 & 1);

    if (k8 == 0) {
        memset(h->line, 0, sizeof(h->line));
        h->line[0][0] = load;
        h->misalign = src & 3;
        h->vector = src >> 2 & 3;
        h->round = src >> 4 & 1;
        h->coder = src >> 5 & 1;
        *res = 0;
        return !h->coder && h->vector;
    }
    if (k8 < 0x10 || k8 > 0x13 || h->coder || !h->vector) {
        return 0;
    }
    h->line[below][1] = h->line[below][1] << 32 | h->line[below][0] >> 32;
    h->line[below][0] = h->line[below][0] << 32 | (k8 & 2 ? 0 : load);
    /* distance of pixel A from the last byte loaded, in the block's line and in the one below: the line loaded by this
     * operation is one word ahead of where it stood when the other one was loaded */
    int off = h->misalign & 1, at[2] = { below ? 13 - off : 15 - off, below ? 13 - off : 11 - off };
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
    return k8 < 0x20 ? interp_op(h, k8, src, load, result) : k8 < 0x40 ? idct_op(h, k8, load, result) : 0;
}
