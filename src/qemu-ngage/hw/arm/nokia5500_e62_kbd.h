/*
 * The Nokia E62's keyboard controller, on I2C address 9 (nokia5500.c; tests/nokiae62_kbd_test.c). From the phone's
 * ekeyb.dll (TI2CKeyboard): it reads one byte each time the interrupt line, GPIO 17, is low. 0x40 | n = key n pressed,
 * n = released, n = row << 3 | column, see e62_kbd_scan. After a reset (GPIO 12 low, then
 * high) the chip says what it is in four bytes: 0x80 | low, 0x90 | high nibble of its type, 0xa0 | low, 0xb0 | high nibble
 * of its version; the driver reads on until it has them all, and takes the later one of its two key tables from type 3 on
 * [V code 0xf804de14]. Commands (lights, version) are taken and not answered.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef NOKIA5500_E62_KBD_H
#define NOKIA5500_E62_KBD_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

typedef struct {
    uint8_t q[64];
    unsigned head, n;
    uint64_t held;                      /* keys down */
} E62Kbd;

/* the driver's scan code of each key [V: ekeyb.dll 0xf804fc9c]; the letters are where the E61 has them, the punctuation not */
static const uint8_t e62_kbd_scan[64] = {
    0xa3, 0xa2, 0xaa, 0x0f, 0x10, 0x0e, 0x11, 0xa7, 0xa4, 0xb4, 0x31, 0x32, 0x33, 0x2a, 0xe4, 0xa5,
    0xc4, 0x45, 0x34, 0x35, 0x36, 0x7f, 0x49, 0xc5, 0x51, 0x57, 0x44, 0x38, 0x39, 0x4b, 0x4f, 0x50,
    0x41, 0x53, 0x43, 0x37, 0x30, 0x79, 0x4c, 0x01, 0x5a, 0x58, 0x00, 0x05, 0x7e, 0x17, 0x7a, 0x03,
    0x19, 0x12, 0x7b, 0x40, 0x00, 0x00, 0x13, 0x18,
};

/* the key with this scan code, -1 = none. The E61's ';' (0x7d) is the E62's '@' key (0x40). */
static inline int e62_kbd_find(uint8_t scan)
{
    for (int i = 0; scan && i < 64; i++) {
        if (e62_kbd_scan[i] == (scan == 0x7d ? 0x40 : scan)) {
            return i;
        }
    }
    return -1;
}

#define E62_KBD_TYPE    3               /* [I]: the first with the E62's own table; type 2 and below are older boards */

static inline void e62_kbd_reset(E62Kbd *k)
{
    static const uint8_t id[4] = { 0x80 | E62_KBD_TYPE, 0x90, 0xa0, 0xb0 };

    memset(k, 0, sizeof(*k));
    memcpy(k->q, id, sizeof(id));
    k->n = sizeof(id);
}

static inline void e62_kbd_key(E62Kbd *k, unsigned key, bool down)
{
    uint64_t bit = 1ull << (key & 63);

    if (!(k->held & bit) == !down || k->n == sizeof(k->q)) {
        return;                         /* the host's auto-repeat; a phone that does not read */
    }
    k->held ^= bit;
    k->q[(k->head + k->n++) % sizeof(k->q)] = (down ? 0x40 : 0) | (key & 63);
}

/* the byte the phone reads; without one, the release of key 0 */
static inline uint8_t e62_kbd_get(E62Kbd *k)
{
    uint8_t b;

    if (!k->n) {
        return 0;
    }
    b = k->q[k->head];
    k->head = (k->head + 1) % sizeof(k->q);
    k->n--;
    return b;
}

/* the interrupt line's level */
static inline bool e62_kbd_line(const E62Kbd *k)
{
    return !k->n;
}

#endif
