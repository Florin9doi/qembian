/*
 * c55x_fused.c: the fused parallel pairs, first bytes 88h-8Fh.
 *
 * TI's assembler encodes some common parallel pairs ("MOV T3,*AR1 || AADD #2,AR1") as one opcode of 4-7 bytes that
 * no TI opcode table lists (SPRU374G, SWPU067E Table 6-1).  The word is regular [verified: masm55/dis55 4.4.1 on random
 * words, tools/c55x/fused_check.py]:
 *
 *   byte 0     1000 1hhh             half 1's first byte is 1hhh llll
 *   byte 1, 2  PPPPPPpp pppp llll    P: half 1's pointer, p: half 2's: RRRMMM, ARn and a 3-bit mode
 *   byte 3     half 2's first byte   (1xxx xxxx)
 *   then       half 1's bytes from its third on, then half 2's
 *
 * and when half 2 is an address-unit operation (14h, no pointer), which leaves half 1 its whole pointer byte:
 *
 *   byte 1     half 1's AAAAAAAI
 *   byte 2     FDDD llll             F DDD: the operation's destination
 *   byte 3     0001 xooo             ooo: the operation (its third byte is FDDD 0ooo; x is shown and does nothing [I])
 *
 * The core rebuilds the two instructions and runs them as an ordinary pair.
 */
#include <string.h>
#include "c55x.h"
#include "c55x_fused.h"

/* a dual-operand pointer RRRMMM as an AAAAAAAI byte: *ARn, *ARn+, *ARn-, *(ARn+AR0), *(ARn+T1), *(ARn-T0/AR0),
 * *(ARn-T1), *ARn(T0/AR0) [verified: every sample] */
static uint8_t pointer(unsigned p)
{
    static const uint8_t mode[8] = { 0x01, 0x03, 0x05, 0x07, 0x13, 0x09, 0x15, 0x0B };
    return (p >> 3) << 5 | mode[p & 7];
}

/* the length of the instruction in b, 0 if it is none; pointers with extension bytes have no place in a fused word */
static int half_len(const uint8_t *b, int avail)
{
    C55xInsn in;
    if (b[0] >= 0x88 && b[0] <= 0x8F) {
        return 0;
    }
    int l = c55x_decode(b, avail, &in);
    return l >= 2 && l == in.base_len ? l : 0;
}

int c55x_unfuse(const uint8_t *b, int avail, uint8_t h1[12], int *l1, uint8_t h2[12], int *l2)
{
    int xy[2];
    return c55x_unfuse_xy(b, avail, h1, l1, h2, l2, xy);
}

int c55x_unfuse_xy(const uint8_t *b, int avail, uint8_t h1[12], int *l1, uint8_t h2[12], int *l2, int xy[2])
{
    if (avail < 4 || b[0] < 0x88 || b[0] > 0x8F) {
        return 0;
    }
    int au = (b[3] & 0xF0) == 0x10, tail = avail - 4 > 3 ? 3 : avail - 4;
    if (!au && !(b[3] & 0x80)) {
        return 0;
    }
    memset(h1, 0, 12);
    memset(h2, 0, 12);
    h1[0] = (b[0] & 7) << 4 | 0x80 | (b[2] & 0xF);
    h1[1] = au ? b[1] : pointer(b[1] >> 2);
    memcpy(h1 + 2, b + 4, tail);
    *l1 = half_len(h1, 2 + tail);
    if (!*l1) {
        return 0;
    }
    int at = 4 + *l1 - 2;                       /* half 2's own bytes */
    if (au) {
        if (at >= 4 + tail) {
            return 0;
        }
        h2[0] = 0x14;
        h2[1] = b[at];
        h2[2] = (b[2] & 0xF0) | (b[3] & 7);
        *l2 = half_len(h2, 3);
    } else {
        h2[0] = b[3];
        h2[1] = pointer((b[1] & 3) << 4 | b[2] >> 4);
        memcpy(h2 + 2, b + at, 4 + tail - at);
        *l2 = half_len(h2, 2 + 4 + tail - at);
    }
    if (!*l2) {
        return 0;
    }
    memset(h1 + *l1, 0, 12 - *l1);
    memset(h2 + *l2, 0, 12 - *l2);
    xy[0] = xy[1] = !au;
    return at + (au ? 1 : *l2 - 2);
}
