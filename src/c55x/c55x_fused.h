/* c55x_fused.h: fused parallel pairs 88h-8Fh (see c55x_fused.c) */
#ifndef C55X_FUSED_H
#define C55X_FUSED_H
#include <stdint.h>

/* b: the fused bytes; on success returns the fused length and the two ordinary encodings (half 2 without its E
 * bit), else 0 */
int c55x_unfuse(const uint8_t *b, int avail, uint8_t h1[12], int *l1, uint8_t h2[12], int *l2);

/* the same; xy[i] = 1 when half i's pointer is a dual-operand (Xmem/Ymem) one in the fused word.  Those modes do not
 * depend on ARMS, while the rebuilt AAAAAAAI byte would be read as *ARn(short(#k)) for *(ARn+T1) with ARMS = 1 */
int c55x_unfuse_xy(const uint8_t *b, int avail, uint8_t h1[12], int *l1, uint8_t h2[12], int *l2, int xy[2]);

#endif
