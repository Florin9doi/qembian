/*
 * Syborg light device (ours): backlight levels per target and the panel's power, written by the lightldd stand-in
 * (src/standins/lightldd, the phone's SALightsService "LightDrv" requests) and shown by the host: QEMU logs it
 * (syborg_light.c, QOM /machine/light), the hosted board writes it to the Linux phone's backlight and asks the GL
 * server to blank the panel (src/hosted/variant/hlight.cpp). docs/hosted-eka2/phone-services.md #1,
 * docs/research/808-salights-lightdrv.md. Shared by QEMU and the hosted board; the stand-in has its own copy of
 * these numbers (tests/light_device_test.py keeps them equal).
 *
 * Address: the upper half of the accelerometer's page (physical 0xc001d800, linear KHwBaseSensor + 0x800), so no new
 * bootstrap mapping is needed (docs/hacks.md H-light-sensor-page).
 *
 * Registers (base + index * 4):
 *   0 ID (SYBORG_ID_LIGHT)          read-only
 *   1 TARGETS (16)                   read-only: number of LEVEL registers
 *   2 POWER                          panel power: 1 on (reset), 0 off (screen blanked)
 *   3 SEQ                            read-only: incremented on every change of POWER or a LEVEL
 *   4 MAX (255)                      read-only: the top level
 *   16 + t LEVEL[t], t = 0..15       0..255 (reset 255); target 0 = primary display backlight, 1 = primary keypad,
 *                                    others as the stand-in's phone numbers them
 *
 * SPDX-License-Identifier: GPL-2.0-or-later OR EPL-1.0
 */
#ifndef SYBORG_LIGHT_H
#define SYBORG_LIGHT_H

#define SYBORG_ID_LIGHT        0xc51d0050u
#define SYBORG_LIGHT_PHYS      0xc001d800u     /* physical; the hosted board: KHostedIoBase + 0x1d800 */
#define SYBORG_LIGHT_SIZE      0x800u
#define SYBORG_LIGHT_TARGETS   16
#define SYBORG_LIGHT_MAX       255

enum {
    SYBORG_LIGHT_R_ID = 0, SYBORG_LIGHT_R_TARGETS = 1, SYBORG_LIGHT_R_POWER = 2, SYBORG_LIGHT_R_SEQ = 3,
    SYBORG_LIGHT_R_MAX = 4, SYBORG_LIGHT_R_LEVEL = 16
};
enum { SYBORG_LIGHT_DISPLAY = 0, SYBORG_LIGHT_KEYPAD = 1 };

/* the host backlight value for a level: level * max_brightness / 255, rounded; a lit level never maps to 0 */
static inline unsigned syborg_light_scale(unsigned level, unsigned host_max)
{
    if (level > SYBORG_LIGHT_MAX) {
        level = SYBORG_LIGHT_MAX;
    }
    unsigned v = (level * host_max + SYBORG_LIGHT_MAX / 2) / SYBORG_LIGHT_MAX;
    return level && !v && host_max ? 1 : v;
}

#endif
