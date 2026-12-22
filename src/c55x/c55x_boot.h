/*
 * c55x_boot.h: when a board starts the DSP from its reset vector (pure logic, unit-tested in tests/c55x).
 *
 * The ARM writes the vector through the DSP MMU while it is still filling the TLB, so a single read can be a half
 * write or garbage: on the 770 a start at ACC03Fh (vector bytes BF AC C0 3F, 1 TLB entry) was seen once.  A vector
 * counts only when it reads the same, nonzero, on two consecutive polls [inferred: the loader writes it once].
 */
#ifndef C55X_BOOT_H
#define C55X_BOOT_H

#include <stdint.h>

typedef struct C55xBootWatch {
    uint32_t last;                  /* the value read on the previous poll */
} C55xBootWatch;

/* one poll: returns the vector when it is stable (nonzero and equal to the previous poll), else 0 */
static inline uint32_t c55x_boot_stable(C55xBootWatch *w, uint32_t vec)
{
    uint32_t prev = w->last;
    w->last = vec;
    return (vec && vec == prev) ? vec : 0;
}

#endif
