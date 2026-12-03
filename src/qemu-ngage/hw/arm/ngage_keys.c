/*
 * N-Gage (EKA1) board: the keypad (Q53).
 *
 * ekeyb.dll scans a 6 x 5 key matrix itself through two UPP ports [V, static RE of ekeyb]:
 *   0x0C150400 columns: +00 input (active low, bits 0-4), +02 drive latch (low byte sets, high
 *              byte clears), +04 interrupt enable [I], +08/+0A other latches
 *   0x0C15040C rows (bits 0-5): +00 input, +02 drive latch, +04 (0x0C150410) row interrupt
 *              enable (low byte enables, high byte disables [I])
 *   0x0C150100 CTSI status: bit 2 = keypad (bit 15 = CBUS/UEM); write 1 to clear [I]
 *   0x0C150102 CTSI status 2: bit 4 = the Bluetooth module (LPRF, ngage_lprf.c) [V: cbus.dll ISR
 *              0x5037d5bc tests it and calls btldd's ISR, which writes 0x10 back to ack]
 *   interrupt source 25 (IrqCTSI_IRQ) for both [I for status 2].
 * Idle: all columns driven, row interrupts enabled; a press pulls its row. The ISR disables the
 * row interrupts, acks, and a DFC scans: drive one row, read the columns. Scan codes come from
 * ekeyb's layout 3 table (0x5041c4b0, index row * 5 + col) [V], so the board only needs to
 * know where each key sits in the matrix.
 *
 * Host keys (QEMU input layer: ngage_phone.py, QMP input-send-event) map through NGAGE_KEYS.
 * The power key is not in the matrix (UEM over CBUS, dev 1 reg 0x1F bit 1): not modelled yet.
 *
 * Nokia 6600 (-M nokia6600; research agent's static RE of its ekeyb.dll, 2026-11-18, in
 * docs/devices/nokia-6600-nhl10/bring-up.md): the same ports and scan, but [V]
 *   - two sub-matrices scanned together: rows 0-1 x sense lines 0-1 (left soft, menu, right soft,
 *     0xAA) and rows 2-5 x sense lines 2-5, where line 5 is GPIO 0x0C120C04 bit 19 (active low);
 *   - a 5-way joystick outside the matrix: 0x0C15020A bits 13 left, 1 up, 2 right, 10 down,
 *     11 select (active low); enable 0x0C150216 / disable 0x0C150214 with left 0x08, up 0x20,
 *     right 0x80, down 0x02, select 0x04, which are also its CTSI status-2 bits [I];
 *   - a switch line 0x0C15020C bit 9 (0xA8/0xA9 on change; idle high = not asserted [I]).
 * Unmapped, these read 0 = asserted (joystick held), so the 6600 board maps both pages.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "hw/core/irq.h"
#include "system/memory.h"
#include "standard-headers/linux/input-event-codes.h"
#include "ui/input.h"
#include "ngage_keys.h"
#include "ngage_mbus.h"

#define NGAGE_KPD_BASE   0x0c150400
#define NGAGE_CTSI_BASE  0x0c150100
#define NGAGE_CTSI_KPD   0x0004

/* host key -> matrix position (row, column) [V: ekeyb layout 3; key names inferred from the
 * standard scan codes] */
static const NgageKey ngage_keys[] = {
    { KEY_UP, "up", 0, 0 },          { KEY_LEFT, "left", 0, 1 },
    { KEY_F2, "right soft", 0, 2 },  { KEY_BACKSPACE, "clear", 0, 3 },
    { KEY_F5, "menu", 0, 4 },
    { KEY_DOWN, "down", 1, 0 },      { KEY_RIGHT, "right", 1, 1 },
    { KEY_F4, "end", 1, 2 },         { KEY_LEFTSHIFT, "edit", 1, 3 },
    { KEY_ENTER, "select", 1, 4 },
    { KEY_F1, "left soft", 2, 0 },   { KEY_1, "1", 2, 2 }, { KEY_6, "6", 2, 3 }, { KEY_8, "8", 2, 4 },
    { KEY_F3, "call", 3, 0 },        { KEY_5, "5", 3, 2 }, { KEY_7, "7", 3, 3 }, { KEY_F10, "#", 3, 4 },
    { KEY_9, "9", 4, 2 },            { KEY_0, "0", 4, 3 }, { KEY_3, "3", 4, 4 },
    { KEY_KPASTERISK, "*", 5, 2 },   { KEY_2, "2", 5, 3 }, { KEY_4, "4", 5, 4 },
    { KEY_F12, "power", -1, -1 },
};

/* Nokia 6600 [V positions; names from the scan codes]; row -2 = joystick bit in 0x0C15020A */
static const NgageKey nhl10_keys[] = {
    { KEY_F1, "left soft", 0, 0 },   { KEY_F5, "menu", 0, 1 },
    { KEY_F2, "right soft", 1, 0 },
    { KEY_LEFTSHIFT, "edit", 2, 2 }, { KEY_KPASTERISK, "*", 2, 3 }, { KEY_F10, "#", 2, 4 },
    { KEY_BACKSPACE, "clear", 2, 5 },
    { KEY_1, "1", 3, 2 }, { KEY_2, "2", 3, 3 }, { KEY_3, "3", 3, 4 }, { KEY_0, "0", 3, 5 },
    { KEY_4, "4", 4, 2 }, { KEY_5, "5", 4, 3 }, { KEY_6, "6", 4, 4 }, { KEY_F3, "call", 4, 5 },
    { KEY_7, "7", 5, 2 }, { KEY_8, "8", 5, 3 }, { KEY_9, "9", 5, 4 }, { KEY_F4, "end", 5, 5 },
    { KEY_LEFT, "left", -2, 13 },    { KEY_UP, "up", -2, 1 },   { KEY_RIGHT, "right", -2, 2 },
    { KEY_DOWN, "down", -2, 10 },    { KEY_ENTER, "select", -2, 11 },
    { KEY_F12, "power", -1, -1 },
};

/* Nokia 7650: the 6600's table + the voice key 0xAA at (1, 1) (ekeyb 0x24C8: A4 B4 A5 AA [V]) */
static const NgageKey nhl2_keys[] = {
    { KEY_F1, "left soft", 0, 0 },   { KEY_F5, "menu", 0, 1 },
    { KEY_F2, "right soft", 1, 0 },  { KEY_F6, "voice", 1, 1 },
    { KEY_LEFTSHIFT, "edit", 2, 2 }, { KEY_KPASTERISK, "*", 2, 3 }, { KEY_F10, "#", 2, 4 },
    { KEY_BACKSPACE, "clear", 2, 5 },
    { KEY_1, "1", 3, 2 }, { KEY_2, "2", 3, 3 }, { KEY_3, "3", 3, 4 }, { KEY_0, "0", 3, 5 },
    { KEY_4, "4", 4, 2 }, { KEY_5, "5", 4, 3 }, { KEY_6, "6", 4, 4 }, { KEY_F3, "call", 4, 5 },
    { KEY_7, "7", 5, 2 }, { KEY_8, "8", 5, 3 }, { KEY_9, "9", 5, 4 }, { KEY_F4, "end", 5, 5 },
    { KEY_LEFT, "left", -2, 13 },    { KEY_UP, "up", -2, 1 },   { KEY_RIGHT, "right", -2, 2 },
    { KEY_DOWN, "down", -2, 10 },    { KEY_ENTER, "select", -2, 11 },
    { KEY_F12, "power", -1, -1 },
};

/*
 * Nokia 3660 (NHL-8X V 05.08): the 6600's ports, scan and joystick, but ekeyb picks its second key grid
 * (ekeyb 0x2360 + 0x90 * index, index from a virtual call at init; 6x6 entries of {scan code, key id}, row * 6 + line):
 *     row 0: .     .     call  1     2     3         row 3: menu  .     .     .     .     .
 *     row 1: .     .     0     4     5     6         row 4: rsk   lsk   .     .     .     .
 *     row 2: .     .     edit  *     #     C         row 5: .     .     7     8     9     end
 * Rows 2 and 5 equal the 6600's, so only those keys worked on the 6600 grid [V static; the index 1 is inferred from which keys
 * worked: only rows 2 and 5, no soft keys].
 */
static const NgageKey nhl8x_keys[] = {
    { KEY_F3, "call", 0, 2 },        { KEY_1, "1", 0, 3 }, { KEY_2, "2", 0, 4 }, { KEY_3, "3", 0, 5 },
    { KEY_0, "0", 1, 2 },            { KEY_4, "4", 1, 3 }, { KEY_5, "5", 1, 4 }, { KEY_6, "6", 1, 5 },
    { KEY_LEFTSHIFT, "edit", 2, 2 }, { KEY_KPASTERISK, "*", 2, 3 }, { KEY_F10, "#", 2, 4 },
    { KEY_BACKSPACE, "clear", 2, 5 },
    { KEY_F5, "menu", 3, 0 },
    { KEY_F2, "right soft", 4, 0 },  { KEY_F1, "left soft", 4, 1 },
    { KEY_7, "7", 5, 2 }, { KEY_8, "8", 5, 3 }, { KEY_9, "9", 5, 4 }, { KEY_F4, "end", 5, 5 },
    { KEY_LEFT, "left", -2, 13 },    { KEY_UP, "up", -2, 1 },   { KEY_RIGHT, "right", -2, 2 },
    { KEY_DOWN, "down", -2, 10 },    { KEY_ENTER, "select", -2, 11 },
    { KEY_F12, "power", -1, -1 },
};

/*
 * N-Gage (NEM-4 V 4.03): the 6600's ports and scan (ekeyb reads the joystick port 0x0C15020A, which the QD's never does)
 * [V run log], with its own key lists (ekeyb 0x5041B10C, sub-matrix g: list_g[line + (row << g)], 0x50419D14) [V static]:
 *     row 0: lsk   menu                          row 3: .  .  1     2  3  0
 *     row 1: C     0xB6                          row 4: .  .  4     5  6  call
 *     row 2: .     .     rsk   *     #   edit    row 5: .  .  7     8  9  end
 * Left / up / right also have scan codes in its list; down and select are taken to be the 6600's joystick lines [I].
 * 0xB6 (EStdKeyApplication2 [I]) is a key the QD does not have; its place on the phone is not known.
 * 0xB5 (list entry 21) is 0x0C15020C bit 12, active low (ekeyb 0x5041AB44; its interrupt enable is 0x40 at
 * 0x0C150014/16, beside the joystick's: CTSI status 2 bit 6 [I]) [V static]. 0xB5 and 0xB6 are the radio and music
 * keys, which is which [I]. Row -4 = a line of 0x0C15020C (idle high).
 */
static const NgageKey nem4_keys[] = {
    { KEY_F1, "left soft", 0, 0 },   { KEY_F5, "menu", 0, 1 },
    { KEY_BACKSPACE, "clear", 1, 0 }, { KEY_F6, "radio", 1, 1 },
    { KEY_F2, "right soft", 2, 2 },  { KEY_KPASTERISK, "*", 2, 3 }, { KEY_F10, "#", 2, 4 },
    { KEY_LEFTSHIFT, "edit", 2, 5 },
    { KEY_1, "1", 3, 2 }, { KEY_2, "2", 3, 3 }, { KEY_3, "3", 3, 4 }, { KEY_0, "0", 3, 5 },
    { KEY_4, "4", 4, 2 }, { KEY_5, "5", 4, 3 }, { KEY_6, "6", 4, 4 }, { KEY_F3, "call", 4, 5 },
    { KEY_7, "7", 5, 2 }, { KEY_8, "8", 5, 3 }, { KEY_9, "9", 5, 4 }, { KEY_F4, "end", 5, 5 },
    { KEY_LEFT, "left", -2, 13 },    { KEY_UP, "up", -2, 1 },   { KEY_RIGHT, "right", -2, 2 },
    { KEY_DOWN, "down", -2, 10 },    { KEY_ENTER, "select", -2, 11 },
    { KEY_F7, "music", -4, 12 },
    { KEY_F12, "power", -1, -1 },
};

/*
 * Nokia 3230 (RM-51): one 6x6 table (ekeyb 0x503905F0, row * 6 + line) on the same ports as the N-Gage;
 * the joystick is in the matrix (rows 0-1) and 0x0C15020A is never read [V: docs/research/rm51-keys.md].
 * The N-Gage's layout with edit and C swapped, plus 0xAC (EStdKeyDevice8, a side key [I]) at (4, 1).
 */
static const NgageKey rm51_keys[] = {
    { KEY_UP, "up", 0, 0 },          { KEY_LEFT, "left", 0, 1 },
    { KEY_F2, "right soft", 0, 2 },  { KEY_LEFTSHIFT, "edit", 0, 3 },
    { KEY_F5, "menu", 0, 4 },
    { KEY_DOWN, "down", 1, 0 },      { KEY_RIGHT, "right", 1, 1 },
    { KEY_F4, "end", 1, 2 },         { KEY_BACKSPACE, "clear", 1, 3 },
    { KEY_ENTER, "select", 1, 4 },
    { KEY_F1, "left soft", 2, 0 },   { KEY_1, "1", 2, 2 }, { KEY_6, "6", 2, 3 }, { KEY_8, "8", 2, 4 },
    { KEY_F3, "call", 3, 0 },        { KEY_5, "5", 3, 2 }, { KEY_7, "7", 3, 3 }, { KEY_F10, "#", 3, 4 },
    { KEY_F6, "voice", 4, 1 },       { KEY_9, "9", 4, 2 }, { KEY_0, "0", 4, 3 }, { KEY_3, "3", 4, 4 },
    { KEY_KPASTERISK, "*", 5, 2 },   { KEY_2, "2", 5, 3 }, { KEY_4, "4", 5, 4 },
    { KEY_F12, "power", -1, -1 },
};

/*
 * Nokia 7610 / 6670 (RH-51 / RH-67 V 4.20): the 6600's key table and two sub-matrices (ekeyb 0x5036AD50, the same
 * 20 scan codes and 0xAA) [V], but its read helper (0x5036A608) takes sense line 5 from GPIO 0x0C120C04 bit 18
 * (the 6600: bit 19) and the 5-way joystick from GPIO bits 6, 3, 4, 5, 7 (active low; virtual bits 16-20 ->
 * the list 0x5036ADAC: left, up, right, down, select [I order]). No 0x0C15020A port. ekeyb binds those lines as
 * IrqGPIO3Low..IrqGPIO7Low, which the board does not model: H-rh51-joy-ctsi raises the keypad's CTSI bit on a
 * joystick edge instead; its ISR (0x50368F2C) starts a scan whose read covers the GPIO bits [V code].
 * row -3 = joystick: col = GPIO bit.
 */
static const NgageKey rh51_keys[] = {
    { KEY_F1, "left soft", 0, 0 },   { KEY_F5, "menu", 0, 1 },
    { KEY_F2, "right soft", 1, 0 },  { KEY_F6, "0xAA", 1, 1 },
    { KEY_LEFTSHIFT, "edit", 2, 2 }, { KEY_KPASTERISK, "*", 2, 3 }, { KEY_F10, "#", 2, 4 },
    { KEY_BACKSPACE, "clear", 2, 5 },
    { KEY_1, "1", 3, 2 }, { KEY_2, "2", 3, 3 }, { KEY_3, "3", 3, 4 }, { KEY_0, "0", 3, 5 },
    { KEY_4, "4", 4, 2 }, { KEY_5, "5", 4, 3 }, { KEY_6, "6", 4, 4 }, { KEY_F3, "call", 4, 5 },
    { KEY_7, "7", 5, 2 }, { KEY_8, "8", 5, 3 }, { KEY_9, "9", 5, 4 }, { KEY_F4, "end", 5, 5 },
    { KEY_LEFT, "left", -3, 6 },     { KEY_UP, "up", -3, 3 },   { KEY_RIGHT, "right", -3, 4 },
    { KEY_DOWN, "down", -3, 5 },     { KEY_ENTER, "select", -3, 7 },
    { KEY_F12, "power", -1, -1 },
};

/*
 * Nokia 6260 (RM-25 V 5.0536): the 7610's ports and GPIO joystick (bits 6, 3, 4, 5, 7), but one 6x6 table (ekeyb
 * 0x503955D8, row * 6 + line) [V], and its read helper (0x50394854) takes sense line 5 from GPIO 0x0C120C04 bit 19
 * (the 7610: bit 18) [V]; GPIO bits 22-26 are five more lines (switch entries 0xB6-0xBB after the joystick's in the
 * list, the swivel/fold positions [I]), idle high = not asserted [I]:
 *     row 0: lsk   menu  .     .     .     .         row 3: 0xAC  .     1     2     3     0
 *     row 1: rsk   C     .     .     .     .         row 4: .     .     4     5     6     call
 *     row 2: .     edit  0xA2  *     #     0xA3      row 5: .     .     7     8     9     end
 * 0xA2 / 0xA3 (EStdKeyIncVolume / DecVolume [I]) and 0xAC (EStdKeyDevice8, a side key [I]): F7, F8, F6.
 */
static const NgageKey rm25_keys[] = {
    { KEY_F1, "left soft", 0, 0 },   { KEY_F5, "menu", 0, 1 },
    { KEY_F2, "right soft", 1, 0 },  { KEY_BACKSPACE, "clear", 1, 1 },
    { KEY_LEFTSHIFT, "edit", 2, 1 }, { KEY_F7, "0xA2", 2, 2 }, { KEY_KPASTERISK, "*", 2, 3 },
    { KEY_F10, "#", 2, 4 },          { KEY_F8, "0xA3", 2, 5 },
    { KEY_F6, "side 0xAC", 3, 0 },
    { KEY_1, "1", 3, 2 }, { KEY_2, "2", 3, 3 }, { KEY_3, "3", 3, 4 }, { KEY_0, "0", 3, 5 },
    { KEY_4, "4", 4, 2 }, { KEY_5, "5", 4, 3 }, { KEY_6, "6", 4, 4 }, { KEY_F3, "call", 4, 5 },
    { KEY_7, "7", 5, 2 }, { KEY_8, "8", 5, 3 }, { KEY_9, "9", 5, 4 }, { KEY_F4, "end", 5, 5 },
    { KEY_LEFT, "left", -3, 6 },     { KEY_UP, "up", -3, 3 },   { KEY_RIGHT, "right", -3, 4 },
    { KEY_DOWN, "down", -3, 5 },     { KEY_ENTER, "select", -3, 7 },
    { KEY_F12, "power", -1, -1 },
};

/* joystick line (bit in 0x0C15020A) -> its enable / CTSI status-2 bit [I] */
static uint16_t joy_irq_bit(int line)
{
    switch (line) {
    case 13: return 0x08;
    case 1: return 0x20;
    case 2: return 0x80;
    case 10: return 0x02;
    case 11: return 0x04;
    }
    return 0;
}

typedef struct {
    MemoryRegion mr, ctsi_mr, gpio_mr, joy_mr;
    const NgageKey *keys;
    unsigned nkeys;
    bool line5_on_gpio;             /* sense line 5 is a GPIO bit (0x0C120C04), not a keypad-port line: the 6600's
                                       two sub-matrices (also 3660, 7650, N-Gage, 7610, 6260) */
    bool switch_line20;             /* 3230: GPIO bit 20 is a switch line (0xAB/0xAD), idle = not asserted */
    bool rh51;                      /* 7610/6670: line 5 on GPIO bit 18, joystick on GPIO bits 3-7 (6260: also) */
    uint32_t gpio_line5;            /* rh51: GPIO bit of sense line 5 (7610: 18, 6260: 19) */
    uint32_t gpio_idle;             /* rh51: GPIO bits that idle high */
    uint32_t gpio_joy;              /* 7610/6670: pressed joystick GPIO bits */
    uint32_t gpio_swivel;           /* 6260: swivel/fold lines held low (H-rm25-switches) */
    int swivel;                     /* 6260: ekeyb's position 0-5 */
    uint16_t joy;                   /* pressed joystick lines (bits of 0x0C15020A) */
    uint16_t joy_ier;               /* joystick interrupt enables (CTSI status-2 bits) */
    uint16_t sw_lines, sw_pressed;  /* NEM-4: key lines of 0x0C15020C (row -4; idle high) and the pressed ones */
    uint16_t joy_regs[16];
    uint32_t gpio_regs[8];
    qemu_irq irq;
    uint16_t ctsi, ctsi2;
    uint16_t regs[16];
    uint8_t xc, xr, ier;            /* driven columns, driven rows, row interrupt enable */
    uint8_t pressed[6];             /* pressed[row] = column bits */
    /* 7650: the camera sensor's I2C pins on this port (ngage_cam.c) and the keypad slide on its switch line */
    uint16_t (*gpio_lines)(void *opaque);
    void (*gpio_drive)(void *opaque, uint16_t drive);
    void *gpio_opaque;
    bool has_slide, slide_closed;
} NgageKpd;

static NgageKpd kpd;

static uint8_t kpd_rows(NgageKpd *k)            /* rows pulled by a pressed key on a driven column */
{
    uint8_t v = 0;

    for (int r = 0; r < 6; r++) {
        /* 6600 / 3660: sense line 5 (GPIO bit 19) counts as always driven [I] */
        if (k->pressed[r] & (k->xc | (k->line5_on_gpio ? 0x20 : 0))) {
            v |= 1 << r;
        }
    }
    return v;
}

static uint8_t kpd_cols(NgageKpd *k)            /* columns pulled through a driven row */
{
    uint8_t v = 0;

    for (int r = 0; r < 6; r++) {
        if (k->xr & (1 << r)) {
            v |= k->pressed[r];
        }
    }
    return v;
}

/*
 * CTSI status-1 bit 7: the real NOS's OS timer (H-nos-ostimer), on the CTSI IRQ line like the keypad bit, while
 * enabled (0x0C150012) [V: the NOS registers its tick 0x528921d0 for status 0x0C150100 mask 0x80 (0x52891b3c) in
 * the same table as the IRQ-group sources]
 */
#define NGAGE_CTSI_OSTIMER 0x0080
/* the DSP stand-in's interrupts to the MCU (H-nos-dsp): bit 10 = data in the D2M mailbox, bit 9 = M2D taken */
/*
 * H-nos-softirq: status 1 bit 12 is always pending; the real NOS uses it as a software interrupt: its "signal"
 * (0x5289c0fc, row 0x403) writes the bit to the enable-set register 0x0C150012, the interrupt fires at once, and the
 * handler 0x528863ac disables it again (0x0C150010) and runs the queued EPOC calls (Symbian's requests through
 * enosdriver, queue 0x80006DE8) [V code; I that the bit is a constant source]
 */
#define NGAGE_CTSI_SOFTIRQ 0x1000
/*
 * H-nos-softirq: bit 13 is the same kind of source for calls deferred from FIQ context: the NOS's FIQ-side deferral
 * (0x52ab0050 -> 0x528898b8) queues the call in 0x8001DB74 and writes 0x2000 to 0x0C150012. The SIM driver completes
 * its ATR that way (0x529005e8 defers 0x52900abd); without the bit the ATR was read and never reported [V code,
 * I the constant source]
 */
#define NGAGE_CTSI_FIQDEFER 0x2000
/*
 * H-nos-softirq: bit 14 is the third such source, for signals posted from FIQ context: 0x52ab01d8 -> 0x528897fc
 * queues (task, signal) in 0x8001DE0C and writes 0x4000 to 0x0C150012; the handler 0x5288954c delivers them and
 * writes 0x4000 to 0x0C150010. The MBUS driver reports "frame sent" (signal 3/4 to its task, 0x52989364) and the FBUS
 * wake handler 0x5298a24c its wake-up that way; without the bit the MBUS task waited for ever with a frame queued
 * (0x8000A989 = 1) and both sleep voters held the CPU at 100% on the home screen [V code, I the constant source]
 */
#define NGAGE_CTSI_FIQSIG 0x4000
/*
 * H-nos-mbus-uart: bit 5 = the MBUS idle detector: set while the MBUS UART is on and not sending. The NOS's MBUS task
 * unmasks it when it has a frame to send (0x5289e5a4 -> 0x529897a4) and sends from its handler (slot 0x10,
 * 0x52989294 -> 0x52989600), which masks it again [V registration 0x5289df5c, I that it is a level]
 */
#define NGAGE_CTSI_MBUS_IDLE 0x0020
#define NGAGE_CTSI_NOS_BITS (NGAGE_CTSI_OSTIMER | 0x0400 | 0x0200 | NGAGE_CTSI_SOFTIRQ | NGAGE_CTSI_FIQDEFER | \
                             NGAGE_CTSI_FIQSIG | NGAGE_CTSI_MBUS_IDLE)

static bool nos_real;

static void kpd_update(NgageKpd *k)
{
    if (nos_real) {
        k->ctsi |= NGAGE_CTSI_SOFTIRQ | NGAGE_CTSI_FIQDEFER | NGAGE_CTSI_FIQSIG;
        k->ctsi = ngage_mbus_idle() ? k->ctsi | NGAGE_CTSI_MBUS_IDLE : k->ctsi & ~NGAGE_CTSI_MBUS_IDLE;
    }
    if (kpd_rows(k) & k->ier) {
        k->ctsi |= NGAGE_CTSI_KPD;
    }
    qemu_set_irq(k->irq, (k->ctsi & NGAGE_CTSI_KPD) != 0 || k->ctsi2 != 0 ||
                         (k->ctsi & NGAGE_CTSI_NOS_BITS & ngage_ctsi_enabled(0)) != 0);
}

static void kpd_latch(uint8_t *l, uint16_t v, uint8_t mask)
{
    *l = (*l | (v & mask)) & ~((v >> 8) & mask);
}

static uint64_t kpd_read(void *opaque, hwaddr a, unsigned size)
{
    NgageKpd *k = opaque;

    if (a == 0x00) {
        return ~kpd_cols(k) & 0x1f;             /* active low; 6600 line 5 is on the GPIO */
    }
    if (a == 0x0c) {
        return ~kpd_rows(k) & 0x3f;
    }
    return k->regs[(a >> 1) & 15];
}

static void kpd_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    NgageKpd *k = opaque;

    k->regs[(a >> 1) & 15] = v;
    if (a == 0x02) {
        kpd_latch(&k->xc, v, 0x1f);
    } else if (a == 0x0e) {
        kpd_latch(&k->xr, v, 0x3f);
    } else if (a == 0x10) {
        kpd_latch(&k->ier, v, 0x3f);
    }
    kpd_update(k);
}

static uint64_t ctsi_read(void *opaque, hwaddr a, unsigned size)
{
    NgageKpd *k = opaque;

    return a == 0 ? k->ctsi : a == 2 ? k->ctsi2 : 0;
}

static void ctsi_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    NgageKpd *k = opaque;

    if (a == 0) {
        static unsigned acks;

        if ((v & k->ctsi & NGAGE_CTSI_OSTIMER) && acks++ < 3) {
            qemu_log_mask(LOG_UNIMP, "ngage-ctsi: OS timer acknowledged (H-nos-ostimer)\n");
        }
        k->ctsi &= ~v;
    } else if (a == 2) {
        k->ctsi2 &= ~v;
    }
    kpd_update(k);
}

void ngage_ctsi_raise(uint16_t bits)
{
    kpd.ctsi |= bits;
    kpd_update(&kpd);
}

void ngage_ctsi2_raise(uint16_t bits)
{
    kpd.ctsi2 |= bits;
    kpd_update(&kpd);
}

void ngage_keys_gpio_peer(uint16_t (*lines)(void *opaque), void (*drive)(void *opaque, uint16_t drive),
                          void *opaque)
{
    kpd.gpio_lines = lines;
    kpd.gpio_drive = drive;
    kpd.gpio_opaque = opaque;
}

/*
 * H-nhl2-slide: the 7650's keypad slide on the switch line 0x0C15020C bit 9, which ekeyb reads (0x50367370: state bit
 * 24 = line low) and reports as 0xA8/0xA9; SysAp turns it into System Agent state 0x100052DD, which Camera.app reads
 * ("Camera on stand-by: Open cover" while it is 1). Low = open [V run]. A change raises CTSI status 2 bit 6 (0x40), the
 * bit ekeyb enables at 0x0C150216 next to the joystick's [I].
 */
#define NGAGE_CTSI2_SLIDE 0x0040

void ngage_keys_slide(bool present, bool closed)
{
    bool change = kpd.has_slide && closed != kpd.slide_closed;

    kpd.has_slide = present;
    kpd.slide_closed = closed;
    if (change) {
        qemu_log_mask(LOG_UNIMP, "ngage-key: slide %s\n", closed ? "closed" : "open");
        kpd.ctsi2 |= NGAGE_CTSI2_SLIDE;
        kpd_update(&kpd);
    }
}

bool ngage_keys_slide_closed(void)
{
    return kpd.slide_closed;
}

/*
 * H-rm25-switches: the 6260's swivel/fold sensors, GPIO 0x0C120C04 bits 22-26 (active low; ekeyb's read helper
 * 0x50394854 makes them virtual bits 25, 26, 27, 29, 30). ekeyb 0x50392CA4 turns them into a position, with
 * A..E = bit 22..26 high:
 *     D && E:  A && B && C -> 1,  B && C -> 2,  else 0
 *     D && !E: B && C -> 4,  else 5
 *     !D:      E -> 3,  else none (-1)
 * and, once a position has held for 200 scans (position 4: 800; table 0x503956B0), queues the scan code of the
 * table 0x50395690: 0 -> 0xB6, 1 -> 0xB7, 2 -> 0xB8, 3 -> 0xBB, 4 -> 0xBA, 5 -> 0xB9 (EStdKeyApplication2..7) [V code].
 * The keypad DFC (0x503926C4) checks it on every scan and keeps scanning while it counts [V code]; a change here
 * raises the keypad's CTSI bit to start a scan, as the 7610's GPIO joystick (H-rh51-joy-ctsi). Which line pattern
 * the phone's magnets make in each mode is not known: each position gets one pattern that decodes to it [I].
 */
static const uint32_t rm25_swivel_low[NGAGE_SWIVEL_POSITIONS] = {
    1u << 23,                       /* 0: B low */
    0,                              /* 1: all high (the power-on state so far) */
    1u << 22,                       /* 2: A low */
    1u << 25,                       /* 3: D low */
    1u << 26,                       /* 4: E low */
    (1u << 23) | (1u << 26),        /* 5: B and E low */
};

void ngage_keys_swivel(int pos)
{
    if (pos < 0 || pos >= NGAGE_SWIVEL_POSITIONS || pos == kpd.swivel) {
        return;
    }
    kpd.swivel = pos;
    kpd.gpio_swivel = rm25_swivel_low[pos];
    qemu_log_mask(LOG_UNIMP, "ngage-key: swivel position %d\n", pos);
    kpd.ctsi |= NGAGE_CTSI_KPD;
    kpd_update(&kpd);
}

int ngage_keys_swivel_pos(void)
{
    return kpd.swivel;
}

/* 6600: GPIO block 0x0C120C00; +04 bit 19 = sense line 5 (active low), the rest read back */
static uint64_t gpio_read(void *opaque, hwaddr a, unsigned size)
{
    NgageKpd *k = opaque;
    uint32_t v = k->gpio_regs[(a >> 2) & 7];

    if ((a & ~3) == 0x04 && k->rh51) {
        v |= k->gpio_idle;                      /* idle: line 5, the joystick (and 6260 switch) lines high */
        v &= ~k->gpio_joy & ~k->gpio_swivel;
        if (kpd_cols(k) & 0x20) {
            v &= ~k->gpio_line5;
        }
    } else if ((a & ~3) == 0x04) {
        v |= 1u << 19;
        if (k->switch_line20) {
            v |= 1u << 20;              /* 3230 switch line (0xAB/0xAD): not asserted [I] */
        }
        if (kpd_cols(k) & 0x20) {
            v &= ~(1u << 19);
        }
    }
    return v >> ((a & 3) * 8);
}

static void gpio_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    ((NgageKpd *)opaque)->gpio_regs[(a >> 2) & 7] = v;
}

/*
 * H-nos-selftest (nos=real): the 6600 NOS's start-up loop tests drive the GPIO port at 0x0C150200 (bank A pins 0-15:
 * SET +02, CLR +04, IN +0A; bank B pins 16-19: SET +06, CLR +08, IN +0C [V: descriptor table 0x52ACA718]) and read the
 * looped pin back; each loop is closed only while its UEM enable is on [V: docs/research/6600-nos-selftests.md]:
 *   ear data   GPIO 0 -> GPIO 1   while UEM 0x0A bit 3
 *   TX IDP     GPIO 2 -> GPIO 3   while UEM 0x1B bit 10 (the NOS's logical UEM register 0x24; the variant's CBus
 *              object maps it to 0x1B [V: CBus write 0x468 to register 0x1B during the test])
 *   SIM clock  GPIO 16 -> GPIO 17 while GPIO 18 and UEM 0x0C bit 5
 *   MBUS       +1E bit 7 -> +1E bit 6
 * An open loop reads what the pin reads otherwise (the joystick line idles high), which the tests also check.
 */
static bool selftest_loops;
static uint16_t gpio_latch[2];

void ngage_keys_nos_real(bool on)
{
    selftest_loops = on;
    nos_real = on;
    kpd_update(&kpd);
}

static uint16_t loop_bit(uint16_t v, unsigned bit, bool closed, bool level)
{
    return closed ? (uint16_t)((v & ~(1u << bit)) | (level ? 1u << bit : 0)) : v;
}

/* 6600: joystick and switch port 0x0C150200 (+0A lines, +0C bit 9 switch; active low) */
static uint64_t joy_read(void *opaque, hwaddr a, unsigned size)
{
    NgageKpd *k = opaque;

    if (a == 0x0a) {
        uint16_t v = ~k->joy & 0xffff;

        if (selftest_loops) {
            v = loop_bit(v, 1, ngage_cbus_uem(0x0a) & 0x0008, gpio_latch[0] & 0x0001);
            v = loop_bit(v, 3, ngage_cbus_uem(0x1b) & 0x0400, gpio_latch[0] & 0x0004);
        }
        return v;
    }
    if (a == 0x0c) {
        uint16_t v = k->joy_regs[6] | 0x0200;   /* switch not asserted [I] */
        v = (v | k->sw_lines) & ~k->sw_pressed;
        if (k->has_slide && !k->slide_closed) {
            v &= ~0x0200;                       /* 7650: slide open = line low (H-nhl2-slide) */
        }
        if (k->gpio_lines) {
            v = (v & ~0x0180) | (k->gpio_lines(k->gpio_opaque) & 0x0180);
        }
        if (selftest_loops) {
            v = loop_bit(v, 1, (gpio_latch[1] & 0x0004) && (ngage_cbus_uem(0x0c) & 0x0020), gpio_latch[1] & 0x0001);
        }
        return v;
    }
    if (ngage_mbus_on() && (a == 0x1c || a == 0x1e)) {    /* nos=real: the MBUS UART (ngage_mbus.c) */
        return a == 0x1e ? ngage_mbus_status() : ngage_mbus_enables();
    }
    if (a == 0x1e && selftest_loops) {
        uint16_t v = k->joy_regs[15];

        return (v & ~0x0040) | ((v & 0x0080) ? 0x0040 : 0);
    }
    return k->joy_regs[(a >> 1) & 15];
}

static void joy_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    NgageKpd *k = opaque;

    if (a == 0x1c) {
        /*
         * H-nos-mbus: the real NOS (nos=real) writes 0x8000 here in its MBUS bit-rate set-up and polls bit 15
         * clear (6600 0x529899a0): a strobe the hardware clears at once [V code, I timing]
         */
        v &= ~0x8000u;
    }
    k->joy_regs[(a >> 1) & 15] = v;
    if (ngage_mbus_on() && a == 0x1e) {
        ngage_mbus_status_write(v);
    } else if (ngage_mbus_on() && a == 0x1c) {
        ngage_mbus_enables_write(v);
    }
    if (a == 0x02 || a == 0x06) {               /* GPIO SET (H-nos-selftest) */
        gpio_latch[a == 0x06] |= v;
    } else if (a == 0x04 || a == 0x08) {        /* GPIO CLR */
        gpio_latch[a == 0x08] &= ~v;
    }
    if (a == 0x10 && k->gpio_drive) {
        k->gpio_drive(k->gpio_opaque, v);       /* 7650: bits 7/8 pull the camera's SCL/SDA low */
    }
    if (a == 0x16) {
        k->joy_ier |= v & 0xee;
    } else if (a == 0x14) {
        k->joy_ier &= ~v;
    }
}

static const MemoryRegionOps gpio_ops = {
    .read = gpio_read, .write = gpio_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static const MemoryRegionOps joy_ops = {
    .read = joy_read, .write = joy_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 2, .max_access_size = 4 },
    .impl = { .min_access_size = 2, .max_access_size = 2 },
};

static const MemoryRegionOps kpd_ops = {
    .read = kpd_read, .write = kpd_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 2, .max_access_size = 4 },
    .impl = { .min_access_size = 2, .max_access_size = 2 },
};

static const MemoryRegionOps ctsi_ops = {
    .read = ctsi_read, .write = ctsi_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 2, .max_access_size = 4 },
    .impl = { .min_access_size = 2, .max_access_size = 2 },
};

static void ngage_key_event(DeviceState *dev, QemuConsole *src, QemuInputEvent *evt)
{
    if (kpd.has_slide && evt->key.key == KEY_F7) {
        if (evt->key.down) {
            ngage_keys_slide(true, !kpd.slide_closed);      /* 7650: F7 opens / closes the slide */
        }
        return;
    }
    for (unsigned i = 0; i < kpd.nkeys; i++) {
        const NgageKey *key = &kpd.keys[i];

        if (key->host != evt->key.key) {
            continue;
        }
        qemu_log_mask(LOG_UNIMP, "ngage-key: %s %s\n", key->name, evt->key.down ? "down" : "up");
        if (key->row == -2) {                   /* 6600 joystick line */
            uint16_t b = joy_irq_bit(key->col);

            if (evt->key.down) {
                kpd.joy |= 1 << key->col;
            } else {
                kpd.joy &= ~(1 << key->col);
            }
            /*
             * Raise the line's CTSI status-2 bit on every edge. Gating it on the enables
             * (0x0C150214/16) as first modelled lost every press: the values ekeyb leaves there
             * (0x0645 / 0x0186 at idle) do not match the remap bits [V run, regression
             * "joystick_dead"; the enable layout is [I]]. ekeyb's ISR acks with 0xEE.
             */
            kpd.ctsi2 |= b;
            kpd_update(&kpd);
            return;
        }
        if (key->row == -3) {                   /* 7610/6670 joystick: a GPIO line */
            if (evt->key.down) {
                kpd.gpio_joy |= 1u << key->col;
            } else {
                kpd.gpio_joy &= ~(1u << key->col);
            }
            kpd.ctsi |= NGAGE_CTSI_KPD;         /* H-rh51-joy-ctsi: the keypad ISR scans the GPIO lines too */
            kpd_update(&kpd);
            return;
        }
        if (key->row == -4) {                   /* NEM-4: a key line of 0x0C15020C */
            if (evt->key.down) {
                kpd.sw_pressed |= 1u << key->col;
            } else {
                kpd.sw_pressed &= ~(1u << key->col);
            }
            kpd.ctsi2 |= 0x40;
            kpd_update(&kpd);
            return;
        }
        if (key->row < 0) {
            return;                             /* power: UEM, not modelled */
        }
        if (evt->key.down) {
            kpd.pressed[key->row] |= 1 << key->col;
        } else {
            kpd.pressed[key->row] &= ~(1 << key->col);
        }
        kpd_update(&kpd);
        return;
    }
}

static const QemuInputHandler ngage_key_handler = {
    .name  = "ngage keypad",
    .mask  = INPUT_EVENT_MASK_KEY,
    .event = ngage_key_event,
};

/* each layout's key table and features */
#define KEYS(t) .keys = t, .n = ARRAY_SIZE(t)
static const struct {
    const NgageKey *keys;
    unsigned n;
    bool gpio2;                     /* maps the GPIO ports 0x0C120C00 and 0x0C150200 */
    bool line5_on_gpio;             /* sense line 5 is a GPIO bit: the 6600's two sub-matrices */
    bool switch_line20;             /* GPIO bit 20 is a switch line (the 3230) */
} layout_keys[] = {
    [NGAGE_KPD_NGAGE] = { KEYS(ngage_keys) },
    [NGAGE_KPD_NHL8X] = { KEYS(nhl8x_keys), .gpio2 = true, .line5_on_gpio = true },
    [NGAGE_KPD_NHL10] = { KEYS(nhl10_keys), .gpio2 = true, .line5_on_gpio = true },
    [NGAGE_KPD_RM51]  = { KEYS(rm51_keys),  .gpio2 = true, .switch_line20 = true },
    [NGAGE_KPD_NEM4]  = { KEYS(nem4_keys),  .gpio2 = true, .line5_on_gpio = true },    /* NEM-4: the 6600's ports */
    [NGAGE_KPD_RH51]  = { KEYS(rh51_keys),  .gpio2 = true, .line5_on_gpio = true },    /* 7610: the 6600's matrix */
    [NGAGE_KPD_RM25]  = { KEYS(rm25_keys),  .gpio2 = true, .line5_on_gpio = true },
    [NGAGE_KPD_NHL2]  = { KEYS(nhl2_keys),  .gpio2 = true, .line5_on_gpio = true },
};
#undef KEYS

void ngage_keys_init(MemoryRegion *sys, qemu_irq irq, NgageKpdLayout layout)
{
    QemuInputHandlerState *s;

    kpd.irq = irq;
    kpd.rh51 = layout == NGAGE_KPD_RH51 || layout == NGAGE_KPD_RM25;    /* 6260: the 7610's ports */
    kpd.gpio_line5 = layout == NGAGE_KPD_RM25 ? 1u << 19 : 1u << 18;
    kpd.gpio_idle = (1u << 19) | (1u << 18) | 0xf8
                    | (layout == NGAGE_KPD_RM25 ? 0x7c00000 : 0);        /* 6260: bits 22-26 not asserted [I] */
    kpd.swivel = 1;                 /* 6260: all switch lines high */
    kpd.gpio_swivel = 0;
    kpd.line5_on_gpio = layout_keys[layout].line5_on_gpio;
    kpd.switch_line20 = layout_keys[layout].switch_line20;
    kpd.keys = layout_keys[layout].keys;
    kpd.nkeys = layout_keys[layout].n;
    for (unsigned i = 0; i < kpd.nkeys; i++) {
        if (kpd.keys[i].row == -4) {
            kpd.sw_lines |= 1u << kpd.keys[i].col;
        }
    }
    if (layout_keys[layout].gpio2) {
        memory_region_init_io(&kpd.gpio_mr, NULL, &gpio_ops, &kpd, "ngage.gpio", 0x20);
        memory_region_add_subregion(sys, 0x0c120c00, &kpd.gpio_mr);
        /* the 6600's joystick; the 3230: the camera module's I2C pins (bits 7/8 of +0C / +10, as the 7650's;
           campdd 0x5040880c) [V], its keys are not on this port */
        memory_region_init_io(&kpd.joy_mr, NULL, &joy_ops, &kpd, "ngage.gpio2", 0x20);
        memory_region_add_subregion(sys, 0x0c150200, &kpd.joy_mr);
    }
    memory_region_init_io(&kpd.mr, NULL, &kpd_ops, &kpd, "ngage.keypad", 0x20);
    memory_region_add_subregion(sys, NGAGE_KPD_BASE, &kpd.mr);
    memory_region_init_io(&kpd.ctsi_mr, NULL, &ctsi_ops, &kpd, "ngage.ctsi", 0x4);
    memory_region_add_subregion(sys, NGAGE_CTSI_BASE, &kpd.ctsi_mr);
    s = qemu_input_handler_register(NULL, &ngage_key_handler);
    qemu_input_handler_activate(s);
}
