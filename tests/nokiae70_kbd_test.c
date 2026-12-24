/*
 * Host tests of the Nokia E70's key routing and keyboard controller (src/qemu-ngage/hw/arm/nokiae70_kbd.h).
 *   cc -O2 -Wall -o build/nokiae70_kbd_test tests/nokiae70_kbd_test.c && build/nokiae70_kbd_test
 */
#include <assert.h>
#include <stdio.h>
#include "../src/qemu-ngage/hw/arm/nokiae70_kbd.h"

int main(void)
{
    E70Chip c = { 0 };

    /* every letter and digit has a key when unfolded; digits work folded */
    for (int k = 'A'; k <= 'Z'; k++) {
        assert(e70_route(true, k) >= 0);
    }
    for (int k = '0'; k <= '9'; k++) {
        assert(e70_route(true, k) >= 0);
        assert(e70_route(false, k) >= 0);
        assert(e70_route(false, k) & E70_CHIP);
    }
    /* softkeys, call, end, menu, C and the joystick press in both positions */
    static const uint8_t both[] = { 0xa4, 0xa5, 0xc4, 0xc5, 0xb4, 0x01, 0xa7, 0x0e, 0x0f, 0x10, 0x11 };
    for (unsigned i = 0; i < sizeof(both); i++) {
        assert(e70_route(false, both[i]) >= 0 && e70_route(true, both[i]) >= 0);
    }
    assert(e70_route(false, 0) == -1 && e70_route(true, 0xee) == -1);
    /* the arrows sit on other contacts once unfolded */
    assert(e70_route(false, 0x10) != e70_route(true, 0x10));

    /* an empty queue says "no more" */
    assert(e70_chip_get(&c) == 0xff);
    /* press, the host's auto-repeat, release */
    e70_chip_key_event(&c, 37, true);
    e70_chip_key_event(&c, 37, true);
    e70_chip_key_event(&c, 37, false);
    e70_chip_key_event(&c, 37, false);
    assert(c.n == 2 && e70_chip_get(&c) == (0x40 | 37) && e70_chip_get(&c) == 37 && e70_chip_get(&c) == 0xff);
    /* the map: sixteen bytes, held keys are zero bits */
    e70_chip_key_event(&c, 5, true);
    e70_chip_get(&c);
    e70_chip_command(&c, 0xb0);
    assert(c.n == 16);
    for (int i = 0; i < 16; i++) {
        assert(e70_chip_get(&c) == (i == 1 ? 0xbd : 0xbf));
    }
    /* reset answers and forgets; the lights are silent */
    e70_chip_command(&c, 0xa5);
    assert(!c.held && e70_chip_get(&c) == 0xa5 && !c.n);
    e70_chip_command(&c, 0x9f);
    assert(!c.n);
    /* a full queue drops, never overruns */
    for (int i = 0; i < 100; i++) {
        e70_chip_put(&c, i);
    }
    assert(c.n == sizeof(c.q) && e70_chip_get(&c) == 0);
    puts("nokiae70_kbd_test: ok");
    return 0;
}
