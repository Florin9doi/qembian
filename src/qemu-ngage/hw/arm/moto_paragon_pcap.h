/*
 * Motorola PCAP2 (power, audio, ADC / touch, RTC) as the A920 / A925 / A1000 use it: plain C, no QEMU types.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef MOTO_PARAGON_PCAP_H
#define MOTO_PARAGON_PCAP_H

#include <stdbool.h>
#include <stdint.h>

/* Register numbers and bits [V: tmpcap.dll reads / writes them; names I: the PCAP2 of Motorola's EZX phones] */
enum {
    PCAP_ISR = 0x00, PCAP_MSR = 0x01, PCAP_PSTAT = 0x02, PCAP_ADC = 0x09, PCAP_ADR = 0x0a,
    PCAP_RTC_TOD = 0x0e, PCAP_RTC_TODA = 0x0f, PCAP_RTC_DAY = 0x10, PCAP_RTC_DAYA = 0x11,
    PCAP_NREGS = 0x20,
};
#define PCAP_INT_ADCDONE  (1u << 0)
#define PCAP_INT_TS       (1u << 1)       /* the pen touches while the touch screen is in standby */
#define PCAP_INT_1HZ      (1u << 2)
#define PCAP_INT_TODA     (1u << 5)
#define PCAP_INT_ONOFF    (1u << 7)       /* the power key; PSTAT: low = pressed [I] */
#define PCAP_INT_ADCDONE2 (1u << 20)      /* the application processor's own conversions [V tmpcap table 0x500a9dc0] */
#define PCAP_ADC_ADEN     (1u << 0)
#define PCAP_ADR_ASC      (1u << 22)      /* start a conversion [V tmpcap 0x500a7f40] */

typedef struct {
    uint32_t reg[PCAP_NREGS];
    bool converting;                    /* a conversion runs: pcap_convert() ends it */
    bool pen;
    uint16_t x, y;                      /* raw 10-bit pen position */
    int64_t rtc_offset;                 /* seconds: the phone's clock - the host's */
} Pcap;

void pcap_reset(Pcap *s);
/* One 32-bit SPI frame: bit 31 write, 30:26 register, 24:0 value. now = the host's local time in seconds. */
uint32_t pcap_frame(Pcap *s, uint32_t w, int64_t now);
void pcap_convert(Pcap *s);
void pcap_pen(Pcap *s, bool down, uint16_t x, uint16_t y);
void pcap_key(Pcap *s, bool down);
bool pcap_irq(const Pcap *s);

#endif
