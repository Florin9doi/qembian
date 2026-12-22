/*
 * Motorola PCAP2 (moto_paragon_pcap.h). Evidence: docs/devices/moto-a925/bring-up.md "PCAP".
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "moto_paragon_pcap.h"

#define MASK25 0x1ffffffu

void pcap_reset(Pcap *s)
{
    int64_t off = s->rtc_offset;

    memset(s, 0, sizeof(*s));
    s->rtc_offset = off;
    s->reg[PCAP_MSR] = MASK25;                          /* every interrupt masked [I] */
    s->reg[PCAP_PSTAT] = PCAP_INT_ONOFF | 1u << 8 | 0x3000;  /* no key, no charger, no USB [I]; 12 and 13
                                                             * high: no headset [V maccadi.dll 0x50e0ecb0] */
}

bool pcap_irq(const Pcap *s)
{
    return s->reg[PCAP_ISR] & ~s->reg[PCAP_MSR] & MASK25;
}

/* Channel values (10 bits). Voltages are mid-scale guesses except the pen's [I]. */
static uint32_t pcap_channel(const Pcap *s, unsigned mode, unsigned bank, unsigned ch)
{
    if (mode == 1) {                                    /* X / Y: Exyin takes channel 5 as X, 3 as Y [V 0x51b47274] */
        return ch == 5 ? s->x : ch == 3 ? s->y : 0;
    }
    if (mode == 2) {                                    /* pressure: Exyin's pen threshold is 21..1000 [V 0x51b47418] */
        return s->pen ? 400 : 0;
    }
    return bank ? 0x200 : 0x2c0;
}

void pcap_convert(Pcap *s)
{
    uint32_t c = s->reg[PCAP_ADC];
    unsigned mode = c >> 17 & 7, bank = c >> 2 & 1;

    if (!s->converting) {
        return;
    }
    s->converting = false;
    s->reg[PCAP_ADR] = pcap_channel(s, mode, bank, c >> 4 & 7) | pcap_channel(s, mode, bank, c >> 7 & 7) << 10;
    s->reg[PCAP_ISR] |= PCAP_INT_ADCDONE | PCAP_INT_ADCDONE2;
}

uint32_t pcap_frame(Pcap *s, uint32_t w, int64_t now)
{
    unsigned r = w >> 26 & 0x1f;
    uint32_t v = w & MASK25;
    int64_t t = now + s->rtc_offset;

    if (!(w >> 31)) {
        if (r == PCAP_RTC_TOD) {
            return t % 86400;
        }
        if (r == PCAP_RTC_DAY) {
            return t / 86400 & 0x3fff;
        }
        return s->reg[r];
    }
    switch (r) {
    case PCAP_ISR:                                      /* write 1 to clear [V tmpcap 0x500a8640] */
        s->reg[r] &= ~v;
        break;
    case PCAP_PSTAT:
        break;
    case PCAP_ADR:
        if (v & PCAP_ADR_ASC && s->reg[PCAP_ADC] & PCAP_ADC_ADEN) {
            s->converting = true;
        }
        break;
    case PCAP_RTC_TOD:
        s->rtc_offset += (int64_t)(v & 0x1ffff) - t % 86400;
        break;
    case PCAP_RTC_DAY:
        s->rtc_offset += ((int64_t)(v & 0x3fff) - (t / 86400 & 0x3fff)) * 86400;
        break;
    default:
        s->reg[r] = v;
    }
    return 0;
}

void pcap_pen(Pcap *s, bool down, uint16_t x, uint16_t y)
{
    if (down && !s->pen) {
        s->reg[PCAP_ISR] |= PCAP_INT_TS;
    }
    s->pen = down;
    if (down) {
        s->x = x;
        s->y = y;
    }
}

void pcap_key(Pcap *s, bool down)
{
    uint32_t old = s->reg[PCAP_PSTAT];

    s->reg[PCAP_PSTAT] = down ? old & ~PCAP_INT_ONOFF : old | PCAP_INT_ONOFF;
    if (old != s->reg[PCAP_PSTAT]) {
        s->reg[PCAP_ISR] |= PCAP_INT_ONOFF;
    }
}
