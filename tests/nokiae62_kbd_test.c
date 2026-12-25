/*
 * Host tests of the Nokia E62's keyboard controller (src/qemu-ngage/hw/arm/nokia5500_e62_kbd.h).
 *   cc -O2 -Wall -o build/nokiae62_kbd_test tests/nokiae62_kbd_test.c && build/nokiae62_kbd_test
 * Bugs:
 *  the driver polled for ever: after a reset the chip must say its type and version in four bytes.
 *  punctuation came out wrong: the E62 has the E61's letters, but not its comma, dot and '@' at the same keys.
 */
#include <assert.h>
#include <stdio.h>
#include "../src/qemu-ngage/hw/arm/nokia5500_e62_kbd.h"

int main(void)
{
    E62Kbd k = { 0 };

    assert(e62_kbd_line(&k) && e62_kbd_get(&k) == 0);   /* nothing to read: the line is high */

    e62_kbd_reset(&k);
    assert(!e62_kbd_line(&k));
    assert(e62_kbd_get(&k) == 0x83 && e62_kbd_get(&k) == 0x90 && e62_kbd_get(&k) == 0xa0);
    assert(!e62_kbd_line(&k) && e62_kbd_get(&k) == 0xb0 && e62_kbd_line(&k));

    /* press, the host's auto-repeat, release, a second release */
    e62_kbd_key(&k, 17, true);
    e62_kbd_key(&k, 17, true);
    e62_kbd_key(&k, 17, false);
    e62_kbd_key(&k, 17, false);
    assert(k.n == 2 && e62_kbd_get(&k) == (0x40 | 17) && e62_kbd_get(&k) == 17 && e62_kbd_line(&k));

    /* a phone that does not read: the queue fills and stays whole, then works again */
    for (int i = 0; i < 100; i++) {
        e62_kbd_key(&k, i % 50, !(i / 50));
    }
    assert(k.n == sizeof(k.q) && e62_kbd_get(&k) == 0x40);
    e62_kbd_reset(&k);
    assert(k.n == 4 && !k.held);

    /* by scan code: every letter, space, Enter, softkeys, arrows; ';' is the '@' key; what is not there */
    static const uint8_t want[] = "QWEASDZXCIOPKL0123456789";
    for (int i = 0; want[i]; i++) {
        int n = e62_kbd_find(want[i]);
        assert(n >= 0 && e62_kbd_scan[n] == want[i]);
    }
    static const uint8_t keys[] = { 0x01, 0x05, 0x0e, 0x0f, 0x10, 0x11, 0x79, 0x7a, 0x7b, 0x7e, 0xa4, 0xa5, 0xa7, 0xb4, 0xc4, 0xc5 };
    for (unsigned i = 0; i < sizeof(keys); i++) {
        assert(e62_kbd_find(keys[i]) >= 0);
    }
    assert(e62_kbd_find(0x7d) == e62_kbd_find(0x40) && e62_kbd_find(0x40) == 51);
    assert(e62_kbd_find(0) == -1 && e62_kbd_find(0xee) == -1);
    printf("nokiae62_kbd_test: ok\n");
    return 0;
}
