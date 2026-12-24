/* c55x_hwe.h: the C55x hardware extensions for video, "copr()" (see c55x_hwe.c) */
#ifndef C55X_HWE_H
#define C55X_HWE_H
#include <stdint.h>

typedef struct C55xHwe {
    /* inverse DCT: inputs being loaded, the column in the pipe, the finished column */
    int16_t in[8], pipe[8], out[8];
    /* pixel interpolation: the last four 32-bit loads of the upper and the lower line, newest in the low word */
    uint64_t line[2][2];
    uint8_t vector, misalign, round, coder;
    /* the encoder's interpolation: the word loaded by the last operation, operations since 00h, two lines of the upper and
     * of the lower stream in turn, 32-bit loads made for each */
    uint32_t latch;
    int n;
    uint8_t px[2][2][24], loads[2];
    /* motion estimation: half pixels, or 1, 2, 4, 8 as the distance (0 = 1/2); the last two pixel pairs of the odd (X) and
     * the even (Y) line, the last nine of the reference block and which line each operation took (newest first) */
    uint8_t dist, sel[9];
    uint16_t s[2][2], r[9];
} C55xHwe;

enum { HWE_LOAD_XY = 1, HWE_LOAD_LMEM, HWE_STORE, HWE_LOAD_STORE, HWE_REG, HWE_ME };

typedef struct C55xHweInsn {
    int kind;               /* HWE_*: which memory operands go with it */
    int len;
    uint8_t k8, src, dst, st;       /* function, ACx, ACy, the accumulator stored */
    uint8_t cm;             /* HWE_ME: the coefficient pointer's mode (*CDP, *CDP+, *CDP-, *(CDP+T0)) */
    uint8_t x, y;           /* pointers: XXXMMM / YYYMMM; HWE_LOAD_LMEM and HWE_STORE use the AAAAAAAI byte 1 */
} C55xHweInsn;

/* one of the copr() encodings at b?  Returns its length, 0 = no */
int c55x_hwe_decode(const uint8_t *b, int avail, C55xHweInsn *out);

/* one operation: src = ACx, load = Xmem:Ymem or Lmem.  Returns 0 when the function is not modelled */
int c55x_hwe_op(C55xHwe *h, int k8, uint64_t src, uint32_t load, uint64_t *result);

/* one motion estimation operation: ac[0], ac[1] = ACx, ACy, in and out; the pixel pairs loaded.  0 when not modelled */
int c55x_hwe_me(C55xHwe *h, int k8, uint64_t ac[2], uint16_t x, uint16_t y, uint16_t c);

#endif
