/*
 * TLV320AIC23, the audio codec of the Nokia 9500 / 9300 and 7710 (I2C 1Ah): the frame rate it clocks the DSP's McBSP1
 * with, from its register 8.  Pure, unit-tested in tests/c55x/test_bb5_dsp.c.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef NOKIA9500_AIC23_H
#define NOKIA9500_AIC23_H

#include <stdint.h>

#define AIC23_DIGITAL_IF    7               /* bit 6: the codec is the I2S clock master */
#define AIC23_RATE          8               /* bit 0 USB mode (12 MHz), 1 BOSR, 2..5 SR, 6 the input clock halved */
#define AIC23_RESET         15

/* the DAC's rate in Hz, 0 = a reserved code [TI SLWS106, tables 3-2 to 3-4; normal mode: a 12.288 / 11.2896 MHz crystal
 * or 1.5 times that with BOSR, the SR code says which] */
static inline unsigned aic23_dac_rate(uint16_t reg8)
{
    unsigned sr = reg8 >> 2 & 15, bosr = reg8 >> 1 & 1, hz = 0;

    switch (sr) {
    case 0: case 2: hz = 48000; break;                          /* 2: ADC 8 kHz */
    case 1: case 3: hz = 8000; break;                           /* 1: ADC 48 kHz */
    case 6: hz = 32000; break;
    case 7: hz = 96000; break;
    case 8: case 10: hz = 44100; break;                         /* 10: ADC 8 kHz */
    case 9: case 11: hz = 8021; break;                          /* 9: ADC 44.1 kHz */
    case 15: hz = 88200; break;
    }
    /* USB mode has one BOSR per family: 0 for 48 kHz's, 1 for 44.1 kHz's */
    if ((reg8 & 1) && bosr != (sr >= 8)) {
        return 0;
    }
    return reg8 & 0x40 ? hz / 2 : hz;
}

#endif
