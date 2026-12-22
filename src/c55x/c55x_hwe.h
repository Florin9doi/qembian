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
} C55xHwe;

enum { HWE_LOAD_XY = 1, HWE_LOAD_LMEM, HWE_STORE, HWE_LOAD_STORE, HWE_REG };

typedef struct C55xHweInsn {
    int kind;               /* HWE_*: which memory operands go with it */
    int len;
    uint8_t k8, src, dst, st;       /* function, ACx, ACy, the accumulator stored */
    uint8_t x, y;           /* pointers: XXXMMM / YYYMMM; HWE_LOAD_LMEM and HWE_STORE use the AAAAAAAI byte 1 */
} C55xHweInsn;

/* one of the copr() encodings at b?  Returns its length, 0 = no */
int c55x_hwe_decode(const uint8_t *b, int avail, C55xHweInsn *out);

/* one operation: src = ACx, load = Xmem:Ymem or Lmem.  Returns 0 when the function is not modelled */
int c55x_hwe_op(C55xHwe *h, int k8, uint64_t src, uint32_t load, uint64_t *result);

#endif
