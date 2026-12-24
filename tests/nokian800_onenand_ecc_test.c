/*
 * Host test of the OneNAND's own ECC (src/qemu-ngage/hw/arm/nokian800_onenand_ecc.h).
 *   cc -O2 -Wall -o build/nokian800_onenand_ecc_test tests/nokian800_onenand_ecc_test.c && build/nokian800_onenand_ecc_test
 *
 * Regression rm170_c_formatted_at_every_boot: the model left the ECC bytes of a programmed sector at 0xff. The E50's
 * flash layer took every block header for an interrupted write, found C: empty and formatted it at each start.
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../src/qemu-ngage/hw/arm/nokian800_onenand_ecc.h"

/* medusii.pdd 0xf80631f4: two or more pairs of equal bits = an unfinished header */
static int equal_pairs(const uint8_t *ecc)
{
    int n = 0;

    for (int i = 0; i < 24; i += 2) {
        n += (ecc[i / 8] >> (i % 8) & 1) == (ecc[i / 8] >> (i % 8 + 1) & 1);
    }
    return n;
}

int main(void)
{
    uint8_t d[512], e[3], f[3];

    memset(d, 0xff, sizeof(d));
    onenand_ecc(d, e);
    assert(e[0] == 0xff && e[1] == 0xff && e[2] == 0xff);       /* erased stays erased */

    for (int at = 0; at < 4096; at += 37) {                     /* an odd number of ones: accepted */
        memset(d, 0xff, sizeof(d));
        d[at / 8] ^= 1 << (at % 8);
        onenand_ecc(d, e);
        assert(equal_pairs(e) == 0);
        d[(at / 8 + 100) % 512] ^= 1;                           /* an even number: every pair is equal */
        onenand_ecc(d, f);
        assert(equal_pairs(f) == 12 && memcmp(e, f, 3));
    }
    printf("nokian800_onenand_ecc: ok\n");
    return 0;
}
