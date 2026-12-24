/*
 * Host unit tests of what surrounds the C55x in the BB5 phones (nokia770_dsp_bb5.h): the level 2.1 interrupt controller
 * and the SSI to the modem.  Run by make -C tests/c55x check.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "../../src/qemu-ngage/hw/arm/nokia770_dsp_bb5.h"
#include "../../src/qemu-ngage/hw/arm/nokia9500_aic23.h"
#include <stdio.h>

static int fails, checks;

#define CHECKEQ(a, b) do { checks++; unsigned long long _a = (a), _b = (b); if (_a != _b) { fails++; \
    printf("FAIL %s:%d: %s = %llx, want %llx\n", __FILE__, __LINE__, #a, _a, _b); } } while (0)

#define MIR(line) (B5_INTH + ((line) >> 4) * 0x80 + 2)
#define ILR(line) (B5_INTH + ((line) >> 4) * 0x80 + 0x0e + 2 * ((line) & 15))

static B5Intc ic;
static B5Ssi ssi;

static void unmask(int line, int prio)
{
    b5_intc_write(&ic, MIR(line), b5_intc_read(&ic, MIR(line)) & ~(1u << (line & 15)));
    b5_intc_write(&ic, ILR(line), prio << 2);
}

static void test_intc(void)
{
    b5_intc_reset(&ic);
    b5_intc_raise(&ic, B5_LINE_SSR1);
    CHECKEQ(b5_intc_output(&ic), 0);                    /* every line is masked after reset */
    unmask(B5_LINE_SSR1, 5);
    CHECKEQ(b5_intc_output(&ic), 1);                    /* a request made while masked is kept */
    CHECKEQ(b5_intc_output(&ic), 0);                    /* one at a time */
    CHECKEQ(b5_intc_read(&ic, B5_INTH + B5_INTH_SIR_FIQ), B5_LINE_SSR1);
    CHECKEQ(b5_intc_read(&ic, B5_INTH + 0x80), 0);      /* reading the line took its request */

    /* two more while the first is served: the lower priority number first, though its line is higher */
    unmask(B5_LINE_GDD6, 3);
    unmask(B5_LINE_GDD7, 1);
    b5_intc_raise(&ic, B5_LINE_GDD6);
    b5_intc_raise(&ic, B5_LINE_GDD7);
    CHECKEQ(b5_intc_output(&ic), 0);
    b5_intc_write(&ic, B5_INTH + B5_INTH_CTRL, 1);      /* bit 0 is not the FIQ's */
    CHECKEQ(b5_intc_output(&ic), 0);
    b5_intc_write(&ic, B5_INTH + B5_INTH_CTRL, 2);
    CHECKEQ(b5_intc_output(&ic), 1);
    CHECKEQ(b5_intc_read(&ic, B5_INTH + B5_INTH_SIR_FIQ), B5_LINE_GDD7);
    b5_intc_write(&ic, B5_INTH + B5_INTH_CTRL, 2);
    CHECKEQ(b5_intc_output(&ic), 1);
    CHECKEQ(b5_intc_read(&ic, B5_INTH + B5_INTH_SIR_FIQ), B5_LINE_GDD6);
    b5_intc_write(&ic, B5_INTH + B5_INTH_CTRL, 2);
    CHECKEQ(b5_intc_output(&ic), 0);

    /* writing a bank's requests clears the zeros, and only in that bank */
    b5_intc_raise(&ic, B5_LINE_SSR1);
    b5_intc_raise(&ic, B5_LINE_GDD6);
    b5_intc_write(&ic, B5_INTH + 0x80, 0);
    CHECKEQ(b5_intc_next(&ic), B5_LINE_GDD6);

    CHECKEQ(b5_intc_is(B5_INTH - 1), 0);
    CHECKEQ(b5_intc_is(B5_INTH), 1);
    CHECKEQ(b5_intc_is(B5_INTH + 0x1ff), 0);
    CHECKEQ(b5_intc_is(ILR(63)), 1);
    CHECKEQ(b5_intc_is(B5_INTH + 0x200), 0);
}

static uint32_t rx(void)
{
    uint32_t lo = b5_ssi_read(&ssi, B5_SSR_CH1);
    return lo | (uint32_t)b5_ssi_read(&ssi, B5_SSR_CH1 + 2) << 16;
}

static void test_ssi_words(void)
{
    uint32_t w = 0;

    b5_ssi_reset(&ssi);
    CHECKEQ(rx(), 0);                                   /* empty */
    b5_ssi_send(&ssi, 0x11223344);
    b5_ssi_send(&ssi, 0x55667788);
    CHECKEQ(b5_ssi_read(&ssi, B5_SSR_CH1 + 2), 0x1122); /* either half first; the word stays until both were read */
    CHECKEQ(ssi.rx_n, 2);
    CHECKEQ(b5_ssi_read(&ssi, B5_SSR_CH1), 0x3344);
    CHECKEQ(rx(), 0x55667788);
    CHECKEQ(ssi.rx_n, 0);

    CHECKEQ(b5_ssi_write(&ssi, B5_SST_CH1, 0x61cf, &w), 0);
    CHECKEQ(b5_ssi_write(&ssi, B5_SST_CH1 + 2, 0x3200, &w), 1);
    CHECKEQ(w, 0x320061cf);
    CHECKEQ(b5_ssi_write(&ssi, B5_GDD(6) + B5G_CEN, 240, &w), 0);
    CHECKEQ(b5_ssi_read(&ssi, B5_GDD(6) + B5G_CEN), 240);

    for (int i = 0; i < B5_FIFO; i++) {
        CHECKEQ(b5_ssi_send(&ssi, i + 1), 1);
    }
    CHECKEQ(b5_ssi_send(&ssi, 99), 0);                  /* full: counted, the older words stay */
    CHECKEQ(ssi.lost, 1);
    CHECKEQ(rx(), 1);
}

static void test_ssi_paths(void)
{
    b5_ssi_reset(&ssi);
    CHECKEQ(b5_ssi_answer(&ssi, B5_DSP_WAKE), B5_MODEM_AWAKE);
    CHECKEQ(b5_ssi_answer(&ssi, 0x22000004), 0);        /* "ready for a voice block" wants no answer */
    CHECKEQ(b5_ssi_tick(&ssi, 1000), 0);                /* no path, no ticks */

    CHECKEQ(b5_ssi_answer(&ssi, 0x320061cf), 0x61003fff);   /* the 6630's request: sound mode 3 */
    CHECKEQ(b5_ssi_tick(&ssi, 1000), B5_BLOCKS | B5_BLK_TICK | B5_BLK_SOUND);
    CHECKEQ(b5_ssi_tick(&ssi, 1000 + B5_TICK_US - 1), 0);
    CHECKEQ(b5_ssi_tick(&ssi, 1000 + B5_TICK_US), B5_BLOCKS | B5_BLK_TICK | B5_BLK_SOUND);

    /* voice out joins: a voice block at every fourth tick, the sound stays */
    CHECKEQ(b5_ssi_answer(&ssi, B5_DSP_VOICE | 11u << 7 | 15), 0x61003fbfu);
    int voice = 0;
    for (int i = 2; i < 10; i++) {
        uint32_t t = b5_ssi_tick(&ssi, 1000 + (int64_t)B5_TICK_US * i);
        CHECKEQ(t & ~(uint32_t)B5_BLK_VOICE, B5_BLOCKS | B5_BLK_TICK | B5_BLK_SOUND);
        voice += !!(t & B5_BLK_VOICE);
    }
    CHECKEQ(voice, 2);

    /* recording alone still ticks, with neither block; everything off stops the clock */
    b5_ssi_answer(&ssi, B5_DSP_SOUND | 15u << 7);
    CHECKEQ(b5_ssi_answer(&ssi, B5_DSP_VOICE | 15u << 7 | 11), 0x6100fffbu);
    CHECKEQ(b5_ssi_tick(&ssi, 1000000), B5_BLOCKS | B5_BLK_TICK);
    b5_ssi_answer(&ssi, B5_DSP_VOICE | 15u << 7 | 15);
    CHECKEQ(b5_ssi_tick(&ssi, 2000000), 0);
    CHECKEQ(ssi.due_us, 0);                             /* a later stream starts at its own time, no burst of old ticks */
}

/* Regression, 2026-12-24: the block was taken as interleaved; tones played an octave low with both channels mixed up. */
static void test_sound_block_is_planar(void)
{
    CHECKEQ(B5_SOUND_FRAME(0), 0);
    CHECKEQ(B5_SOUND_RIGHT(0), 0);
    CHECKEQ(B5_SOUND_FRAME(239), 239);
    CHECKEQ(B5_SOUND_RIGHT(239), 0);
    CHECKEQ(B5_SOUND_FRAME(240), 0);
    CHECKEQ(B5_SOUND_RIGHT(240), 1);
    CHECKEQ(B5_SOUND_FRAME(479), 239);
    CHECKEQ(B5_SOUND_RIGHT(479), 1);
}

/* The 9500's and 7710's codec clocks the DSP's sound port. Their sound driver writes 05Dh: 96 kHz halved [V run]; the
 * port's own generator registers, which the program also fills, would say another rate. */
static void test_aic23_rate(void)
{
    CHECKEQ(aic23_dac_rate(0x05d), 48000);
    CHECKEQ(aic23_dac_rate(0x001), 48000);              /* USB mode, 12 MHz */
    CHECKEQ(aic23_dac_rate(0x000), 48000);
    CHECKEQ(aic23_dac_rate(0x023), 44100);
    CHECKEQ(aic23_dac_rate(0x021), 0);                  /* 44.1 kHz needs BOSR in USB mode */
    CHECKEQ(aic23_dac_rate(0x003), 0);
    CHECKEQ(aic23_dac_rate(0x019), 32000);
    CHECKEQ(aic23_dac_rate(0x00d), 8000);
    CHECKEQ(aic23_dac_rate(0x011), 0);                  /* a code the codec doesn't have */
}

int main(void)
{
    test_intc();
    test_ssi_words();
    test_ssi_paths();
    test_sound_block_is_planar();
    test_aic23_rate();
    printf("bb5: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
