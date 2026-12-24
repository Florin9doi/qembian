/*
 * The Nokia E70's keyboard: where each key is, and the protocol of the controller of the fold-out keyboard's left half
 * (nokiae70_kbd.c; tests/nokiae70_kbd_test.c). From the phone's ekeyp.dll (RM-10 V 3.0633.09.04):
 *
 * - The main matrix (7 steps x 7 rows) has the keys of the right half and the navigation keys. The driver takes the table
 *   0xF806F509 when the phone is unfolded, 0xF806F53A when it is folded [V code].
 * - The other keys, the folded phone's digits among them, come from a controller on I2C address 9 with its interrupt on
 *   GPIO 15 (high while it has something to say: the phone takes the rising edge) [V run]. Its bytes: 0x40 | n = key n pressed, n = released, 0xA5 = it
 *   has reset, 0xB0 | x = sixteen of these, a map of the held keys, all F = none; 0xFF = no more. The phone writes 0xA5
 *   (reset), 0x90 | x (lights), 0xB0 (send the map) [V code]. The key table is 0xF806F57C.
 * - Without the controller the driver takes a third table with every key of the folded phone in the matrix [V run].
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef NOKIAE70_KBD_H
#define NOKIAE70_KBD_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define E70_STEPS 7
#define E70_ROWS  7
#define E70_CHIP_KEYS 64
#define E70_CHIP  0x100                 /* e70_route: | the controller's key number */

/* scan codes by [step][row] and by the controller's key number [V] */
static const uint8_t e70_matrix[2][E70_STEPS][E70_ROWS] = {
    {   /* folded */
        { 0 }, { 0 },
        { 0, 0, 0, 0, 0, 0, 0xa5 },
        { 0, 0, 0, 0, 0, 0, 0xa4 },
        { 0, 0xa7, 0x0f, 0x11, 0x10, 0x0e, 0 },
        { 0, 0, 0, 0, 0, 0xaa, 0 },
        { 0 },
    }, { /* unfolded */
        { 0x36, 0x37, 0x38, 0x39, 0x30, 0x01, 0 },
        { 0x59, 0x55, 0x49, 0x4f, 0x50, 0x82, 0 },
        { 0x48, 0x4a, 0x4b, 0x4c, 0x7d, 0x7e, 0xa5 },
        { 0x4e, 0x4d, 0x79, 0x7a, 0x7b, 0x03, 0xa4 },
        { 0x05, 0xa7, 0x10, 0x0f, 0x0e, 0x11, 0 },
        { 0, 0, 0x13, 0x17, 0xc5, 0xaa, 0 },
        { 0 },
    }
};

static const uint8_t e70_chip_key[E70_CHIP_KEYS] = {
    [3] = 0x35, [7] = 0x12, [8] = 0xc4, [9] = 0xc5, [11] = 0x34, [12] = 0x43, [13] = 0xc4, [14] = 0x42, [15] = 0x18,
    [16] = 0x31, [17] = 0x39, [18] = 0xb4, [19] = 0x33, [20] = 0x54, [21] = 0x47, [22] = 0x52, [23] = 0xb4, [24] = 0x30,
    [25] = 0x32, [26] = 0x7f, [27] = 0x31, [28] = 0x97, [29] = 0x56, [30] = 0x7f, [32] = 0x37, [33] = 0x2a, [34] = 0x01,
    [35] = 0x32, [36] = 0x53, [37] = 0x51, [38] = 0x2b, [40] = 0x34, [41] = 0x35, [42] = 0x36, [43] = 0x5a, [44] = 0x44,
    [45] = 0x57, [46] = 0x05, [48] = 0x12, [49] = 0x38, [50] = 0x33, [51] = 0x41, [52] = 0x46, [53] = 0x45, [54] = 0x58,
};

/* the contact of a scan code: step * E70_ROWS + row in the matrix, E70_CHIP | key at the controller, -1 = no such key
 * in this position of the phone */
static inline int e70_route(bool unfolded, uint8_t scan)
{
    for (int i = 0; scan && i < E70_STEPS * E70_ROWS; i++) {
        if (e70_matrix[unfolded][i / E70_ROWS][i % E70_ROWS] == scan) {
            return i;
        }
    }
    for (int i = 0; scan && i < E70_CHIP_KEYS; i++) {
        if (e70_chip_key[i] == scan) {
            return E70_CHIP | i;
        }
    }
    return -1;
}

typedef struct {
    uint8_t q[64];
    unsigned head, n;
    uint64_t held;                      /* keys down */
} E70Chip;

static inline void e70_chip_put(E70Chip *c, uint8_t b)
{
    if (c->n < sizeof(c->q)) {
        c->q[(c->head + c->n++) % sizeof(c->q)] = b;
    }
}

static inline uint8_t e70_chip_get(E70Chip *c)
{
    uint8_t b;

    if (!c->n) {
        return 0xff;
    }
    b = c->q[c->head];
    c->head = (c->head + 1) % sizeof(c->q);
    c->n--;
    return b;
}

static inline void e70_chip_key_event(E70Chip *c, unsigned key, bool down)
{
    uint64_t bit = 1ull << (key & 63);

    if (!(c->held & bit) == !down) {
        return;                         /* the host's auto-repeat */
    }
    c->held ^= bit;
    e70_chip_put(c, (down ? 0x40 : 0) | (key & 63));
}

/* a byte from the phone */
static inline void e70_chip_command(E70Chip *c, uint8_t b)
{
    if (b == 0xa5) {
        memset(c, 0, sizeof(*c));
        e70_chip_put(c, 0xa5);
    } else if (b == 0xb0) {             /* the order of the bits [inferred: key number, low nibble first] */
        for (int i = 0; i < 16; i++) {
            e70_chip_put(c, 0xb0 | (~(c->held >> (4 * i)) & 15));
        }
    }
}

#endif
