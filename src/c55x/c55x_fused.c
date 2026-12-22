/*
 * c55x_fused.c: the fused parallel pairs, first bytes 88h-8Fh.
 *
 * TI's assembler encodes some common parallel pairs ("MOV T3,*AR1 || AADD #2,AR1") as one opcode of 4-6 bytes that
 * no TI opcode table lists (SPRU374G, SWPU067E Table 6-1). The fields of the two instructions are packed and partly
 * re-coded (pointer modes as 3-bit Xmem-like codes). c55x_fused_tab.h maps every bit of the two ordinary encodings
 * to a fused bit, a constant or a small lookup [verified: masm55/dis55 4.4.1, tools/c55x/fused_gen.py]. The core
 * rebuilds the two instructions and runs them as an ordinary pair.
 */
#include <string.h>
#include "c55x_fused.h"

typedef struct { uint8_t n, bits[4]; uint16_t tab, known; } Lut;
typedef struct { uint8_t len, mask[6], val[6], l1, l2; int16_t src[96]; } Form;

static const Lut luts[] = {
#define C55X_FUSED_LUTS
#include "c55x_fused_tab.h"
#undef C55X_FUSED_LUTS
};

static const Form forms[] = {
#include "c55x_fused_tab.h"
};

_Static_assert(C55X_FUSED_MAXHALVES <= 12, "fused halves longer than the table rows");

static int bit(const uint8_t *b, int k)
{
    return (b[k / 8] >> (7 - k % 8)) & 1;
}

static int popcount8(uint8_t v)
{
    int n = 0;
    for (; v; v &= v - 1) {
        n++;
    }
    return n;
}

/* the form that matches b, the most specific one when several do; NULL if none */
static const Form *find(const uint8_t *b, int avail)
{
    const Form *best = NULL;
    int best_bits = -1;
    for (size_t i = 0; i < sizeof(forms) / sizeof(forms[0]); i++) {
        const Form *f = &forms[i];
        if (f->len > avail) {
            continue;
        }
        int ok = 1, bits = 0;
        for (int j = 0; j < f->len && ok; j++) {
            ok = (b[j] & f->mask[j]) == f->val[j];
            bits += popcount8(f->mask[j]);
        }
        if (ok && bits > best_bits) {
            best = f;
            best_bits = bits;
        }
    }
    return best;
}

int c55x_unfuse(const uint8_t *b, int avail, uint8_t h1[12], int *l1, uint8_t h2[12], int *l2)
{
    int xy[2];
    return c55x_unfuse_xy(b, avail, h1, l1, h2, l2, xy);
}

/* bits 11-14 of a half are the MMMM of its AAAAAAAI byte (when it has one).  Copied one by one from the fused word they
 * are the ordinary 4-bit mode; through a lookup, the word has a 3-bit Xmem/Ymem mode there. */
static int xy_mode(const Form *f, int start)
{
    for (int k = start + 11; k <= start + 14; k++) {
        if (f->src[k] <= -3) {
            return 1;
        }
    }
    return 0;
}

int c55x_unfuse_xy(const uint8_t *b, int avail, uint8_t h1[12], int *l1, uint8_t h2[12], int *l2, int xy[2])
{
    if (avail < 1 || b[0] < 0x88 || b[0] > 0x8F) {
        return 0;
    }
    const Form *f = find(b, avail);
    if (!f) {
        return 0;
    }
    uint8_t out[16];
    memset(out, 0, sizeof(out));
    int nbits = (f->l1 + f->l2) * 8;
    for (int k = 0; k < nbits; k++) {
        int s = f->src[k], v;
        if (s >= 0) {
            v = bit(b, s);
        } else if (s == -1 || s == -2) {
            v = s == -2;
        } else {
            const Lut *l = &luts[-3 - s];
            int key = 0;
            for (int j = 0; j < l->n; j++) {
                key = (key << 1) | bit(b, l->bits[j]);
            }
            if (!(l->known >> key & 1)) {
                return 0;           /* a combination no sample showed: refuse rather than guess */
            }
            v = l->tab >> key & 1;
        }
        out[k / 8] |= v << (7 - k % 8);
    }
    memcpy(h1, out, f->l1);
    memcpy(h2, out + f->l1, f->l2);
    xy[0] = xy_mode(f, 0);
    xy[1] = xy_mode(f, f->l1 * 8);
    *l1 = f->l1;
    *l2 = f->l2;
    return f->len;
}
