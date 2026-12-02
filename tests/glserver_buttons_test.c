/* src/hosted/glserver/buttons.h (the Linux phone's buttons -> the board's key ring) on the PC: a keys file and a
   buttons file as device-bundle.py writes them, evdev events in, ring keys out (tests/glserver_buttons_test.py
   builds and runs it with KEYS and BUTTONS file arguments). Regression of 2026-11-30
   (power_hold_is_never_a_held_power_key): Power held on the Pixel kept the 808's power key down until released, and
   the 808's SysAp switches the phone off when that key stays down ~1.5 s. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static struct { int k, down; } Out[64];
static int NOut;
static void ring_key(int k, int down) { Out[NOut++].k = k; Out[NOut - 1].down = down; }
#include "../src/hosted/glserver/buttons.h"

#define MS 1000000ll
static void expect(int n, ...)
{
    __builtin_va_list ap;
    __builtin_va_start(ap, n);
    if (NOut != n) {
        fprintf(stderr, "expected %d ring keys, got %d:", n, NOut);
        for (int i = 0; i < NOut; i++) fprintf(stderr, " %s/%d", KeyName[Out[i].k], Out[i].down);
        fprintf(stderr, "\n");
        assert(0);
    }
    for (int i = 0; i < n; i++) {
        int k = __builtin_va_arg(ap, int), d = __builtin_va_arg(ap, int);
        if (Out[i].k != k || Out[i].down != d) {
            fprintf(stderr, "ring key %d: %s/%d, expected %s/%d\n", i, KeyName[Out[i].k], Out[i].down, KeyName[k], d);
            assert(0);
        }
    }
    __builtin_va_end(ap);
    NOut = 0;
}

/* the poll loop of glserver's input thread, time simulated: wait for TIMEOUT or the next event */
static void hold_power(int64_t t0, int64_t ms)
{
    int p = btn_lookup("pm8941_pwrkey", KEY_POWER);
    btn_event(p, 1, t0);
    int64_t t = t0;
    for (int64_t rep = t0 + 500 * MS; t < t0 + ms * MS;) {   /* autorepeat every 500 ms, ignored */
        int tmo = btn_timeout_ms(t);
        int64_t next = tmo < 0 ? t0 + ms * MS : t + tmo * MS;
        if (rep < next && rep < t0 + ms * MS) {
            next = rep;
            btn_event(p, 2, rep);
            rep += 500 * MS;
        }
        t = next < t0 + ms * MS ? next : t0 + ms * MS;
        btn_tick(t);
    }
    btn_event(p, 0, t);
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    load_keys(argv[1]);
    /* the keymap's scan codes (808): the fixed roles and an extra key of the keymap */
    assert(KeyScan[KK_POWER] == 0xa6 && KeyScan[KK_LOCK] == 0xb3);
    assert(KeyScan[KK_VOLUP] == 0xa2 && KeyScan[KK_VOLDOWN] == 0xa3);
    assert(key_index("camera") >= KK_N && KeyScan[key_index("camera")] == 0xab);

    /* no --buttons: by capability, as before 2026-11-30 */
    assert(btn_device_wanted("Google Pixel 3a Headset Jack", 0, 1, 1) == 1);
    assert(btn_lookup("anything", KEY_VOLUMEUP) == KK_VOLUP);
    assert(btn_lookup("anything", KEY_POWER) == BTN_ROLE_POWER);

    assert(load_buttons(argv[2]) == 4);
    /* by name: the three button devices, not the headset jack (it reports volume keys too), not the panel */
    assert(btn_device_wanted("pm8941_pwrkey", 1, 0, 0));
    assert(btn_device_wanted("pm8941_resin", 0, 0, 1));
    assert(btn_device_wanted("gpio-keys", 0, 1, 0));
    assert(!btn_device_wanted("Google Pixel 3a Headset Jack", 0, 1, 1));
    assert(!btn_device_wanted("Synaptics S3706B", 0, 0, 0));
    assert(btn_device_wanted("Some Device With Spaces", 0, 0, 0));
    /* codes per device: resin is Vol-, gpio-keys Vol+ (the Pixel's wiring), a code a device lacks is not ours */
    assert(btn_lookup("pm8941_resin", KEY_VOLUMEDOWN) == KK_VOLDOWN);
    assert(btn_lookup("gpio-keys", KEY_VOLUMEUP) == KK_VOLUP);
    assert(btn_lookup("gpio-keys", KEY_VOLUMEDOWN) == -1);
    assert(btn_lookup("pm8941_pwrkey", KEY_POWER) == BTN_ROLE_POWER);
    assert(btn_lookup("Some Device With Spaces", 212) == key_index("camera"));
    assert(btn_lookup("pm8941_pwrkey", KEY_VOLUMEUP) == -1);

    /* volume: pressed and released with the button; autorepeat ignored */
    int up = btn_lookup("gpio-keys", KEY_VOLUMEUP);
    btn_event(up, 1, 1 * MS); btn_event(up, 2, 300 * MS); btn_event(up, 0, 400 * MS);
    expect(2, KK_VOLUP, 1, KK_VOLUP, 0);
    btn_event(-1, 1, 1 * MS);                       /* not ours: nothing */
    expect(0);

    /* Power tap (0.2 s): the lock key pressed and released (the 808's lock slider), nothing while held */
    int p = btn_lookup("pm8941_pwrkey", KEY_POWER);
    btn_event(p, 1, 1000 * MS);
    assert(btn_timeout_ms(1000 * MS) == 701);
    btn_tick(1200 * MS);
    expect(0);
    btn_event(p, 0, 1200 * MS);
    expect(2, KK_LOCK, 1, KK_LOCK, 0);
    assert(btn_timeout_ms(1300 * MS) == -1);

    /* Power held 0.7 s: one press of the power key (the 808's power menu), nothing at release */
    hold_power(5000 * MS, 900);
    expect(2, KK_POWER, 1, KK_POWER, 0);

    /* regression 2026-11-30 power_hold_is_never_a_held_power_key: held 5 s, the power key is down for no time
       (released in the same breath), exactly once; not a lock at release */
    hold_power(10000 * MS, 5000);
    expect(2, KK_POWER, 1, KK_POWER, 0);

    /* the long press is due exactly at 0.7 s, not before */
    btn_event(p, 1, 20000 * MS);
    btn_tick(20699 * MS);
    expect(0);
    btn_tick(20700 * MS);
    expect(2, KK_POWER, 1, KK_POWER, 0);
    btn_tick(21500 * MS);                           /* no second one while still held */
    expect(0);
    btn_event(p, 0, 22000 * MS);
    expect(0);

    /* a release without a press (the button was down when glserver started): nothing */
    btn_event(p, 0, 30000 * MS);
    expect(0);
    puts("glserver buttons: ok");
    return 0;
}
