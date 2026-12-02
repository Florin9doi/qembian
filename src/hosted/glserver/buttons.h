/* Hosted glserver: the phone's keys (--keys) and the Linux phone's buttons (--buttons) -> the board's key ring.
   Included by glserver.c before ring_key; tests/glserver_buttons_test.c includes it with a stub ring_key.
   Original work for qembian (2026-11-30, registry task pixel-keys-lock).

   --keys FILE: "name 0xSCAN" lines, the device keymap's scan codes (tools/hosted/device-bundle.py keys_txt). The
   first KK_N names have fixed indices (the key strip: call, menu, end; the button roles); any other name of the
   keymap (camera, ...) gets the next free index, so a button can send any key of the device.
   --buttons FILE: "CODE KEY DEVICE NAME" lines from the host profile ([[buttons]] in platform/hosts/<id>.toml):
   the evdev device with that name (EVIOCGNAME) sends key CODE -> KEY, a keymap name or the role "power". Only the
   devices named there are opened and grabbed (the Pixel's headset jack also reports volume keys: not ours).
   Without --buttons: any device with KEY_POWER / KEY_VOLUMEUP / KEY_VOLUMEDOWN, mapped to power / volup / voldown.

   "power" (the role): a tap (released before 0.7 s) = the device's "lock" key pressed and released (the 808's lock
   slider: locks or unlocks keys and screen; a device without one, the N95: its power key); held 0.7 s = the
   device's "power" key pressed and released at once (a short press of the 808's power key: its power menu). Never
   held down: the 808's SysAp switches the phone off when its power key stays down for ~1.5 s (QEMU 2026-11-30:
   power:1.0 -> menu, power:2.0 -> shutdown), so before 2026-11-30, when the key stayed down while the Pixel's
   button was held, a hold of ~2 s switched the phone off. */
#ifndef GLSERVER_BUTTONS_H
#define GLSERVER_BUTTONS_H
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <linux/input.h>

static void ring_key(int k, int pressed);

enum { KK_CALL, KK_MENU, KK_END, KK_POWER, KK_LOCK, KK_VOLUP, KK_VOLDOWN, KK_N };
#define KK_MAX 32
static char KeyName[KK_MAX][32] = { "call", "menu", "end", "power", "lock", "volup", "voldown" };
static int KeyScan[KK_MAX];             /* -1: the device has no such key */
static int KeyCount = KK_N;

static int key_index(const char *name)
{
    for (int i = 0; i < KeyCount; i++) {
        if (!strcmp(KeyName[i], name)) {
            return i;
        }
    }
    return -1;
}

static void load_keys(const char *path)
{
    for (int i = 0; i < KK_MAX; i++) {
        KeyScan[i] = -1;
    }
    KeyCount = KK_N;
    FILE *f = path ? fopen(path, "r") : NULL;
    char name[64];
    unsigned code;
    while (f && fscanf(f, "%63s %x%*[^\n]", name, &code) == 2) {
        int k = key_index(name);
        if (k < 0 && KeyCount < KK_MAX && strlen(name) < sizeof(KeyName[0])) {
            k = KeyCount++;
            strcpy(KeyName[k], name);
        }
        if (k >= 0) {
            KeyScan[k] = (int)code;
        }
    }
    if (f) {
        fclose(f);
    }
}

/* ---- buttons: (device name, evdev code) -> key index, or BTN_ROLE_POWER */
#define BTN_ROLE_POWER (-2)
#define BTN_MAX 16
static struct { char dev[128]; int code, key; } Btn[BTN_MAX];
static int NBtn = -1;                   /* -1: no --buttons file (match by capability) */

/* "CODE KEY DEVICE NAME..." per line, '#' comments; returns the number of buttons, -1 if the file is unreadable.
   A KEY that is neither "power" nor a key of --keys is reported and skipped. */
static int load_buttons(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        return -1;
    }
    char line[256];
    NBtn = 0;
    while (fgets(line, sizeof(line), f) && NBtn < BTN_MAX) {
        int code, n = 0;
        char key[32];
        if (line[0] == '#' || sscanf(line, "%d %31s %n", &code, key, &n) != 2 || !line[n]) {
            continue;
        }
        char *dev = line + n;
        dev[strcspn(dev, "\r\n")] = 0;
        int k = !strcmp(key, "power") ? BTN_ROLE_POWER : key_index(key);
        if (k == -1 || !*dev) {
            fprintf(stderr, "glserver: buttons: \"%s\" is no key of this device: %s", key, line);
            continue;
        }
        snprintf(Btn[NBtn].dev, sizeof(Btn[0].dev), "%s", dev);
        Btn[NBtn].code = code;
        Btn[NBtn].key = k;
        NBtn++;
    }
    fclose(f);
    return NBtn;
}

/* is this evdev device one of ours? with --buttons: named there; without: it has a power or volume key */
static int btn_device_wanted(const char *name, int has_power, int has_volup, int has_voldown)
{
    if (NBtn < 0) {
        return has_power || has_volup || has_voldown;
    }
    for (int i = 0; i < NBtn; i++) {
        if (!strcmp(Btn[i].dev, name)) {
            return 1;
        }
    }
    return 0;
}

/* what key CODE of device NAME is: a key index, BTN_ROLE_POWER, or -1 (not ours) */
static int btn_lookup(const char *name, int code)
{
    if (NBtn < 0) {
        return code == KEY_POWER ? BTN_ROLE_POWER : code == KEY_VOLUMEUP ? KK_VOLUP
             : code == KEY_VOLUMEDOWN ? KK_VOLDOWN : -1;
    }
    for (int i = 0; i < NBtn; i++) {
        if (Btn[i].code == code && !strcmp(Btn[i].dev, name)) {
            return Btn[i].key;
        }
    }
    return -1;
}

/* ---- the power role: tap = lock, held = the power key's short press */
#define BTN_LONG_NS 700000000ll
static int64_t PwrSince;                /* held since (ns), 0: not held */
static int PwrLong;                     /* the long press was sent */

/* a button event (value 1 down, 0 up; autorepeat 2 ignored) at time NOW (ns) */
static void btn_event(int key, int value, int64_t now)
{
    if (value == 2 || key == -1) {
        return;
    }
    if (key != BTN_ROLE_POWER) {
        ring_key(key, value);
        return;
    }
    if (value) {
        if (!PwrSince) {
            PwrSince = now ? now : 1;
            PwrLong = 0;
        }
    } else if (PwrSince) {
        if (!PwrLong) {                 /* a tap: lock/unlock (a device without a lock key: its power key) */
            int k = KeyScan[KK_LOCK] >= 0 ? KK_LOCK : KK_POWER;
            ring_key(k, 1);
            ring_key(k, 0);
        }
        PwrSince = 0;
        PwrLong = 0;
    }
}

/* the poll timeout (ms) until the long press is due; -1: nothing due */
static int btn_timeout_ms(int64_t now)
{
    if (!PwrSince || PwrLong) {
        return -1;
    }
    int64_t left = PwrSince + BTN_LONG_NS - now;
    return left > 0 ? (int)(left / 1000000) + 1 : 0;
}

/* after every poll: held long enough -> the power key pressed and released (the power menu) */
static void btn_tick(int64_t now)
{
    if (PwrSince && !PwrLong && now - PwrSince >= BTN_LONG_NS) {
        PwrLong = 1;
        ring_key(KK_POWER, 1);
        ring_key(KK_POWER, 0);
    }
}
#endif
