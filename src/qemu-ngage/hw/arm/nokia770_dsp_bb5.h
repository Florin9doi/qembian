/*
 * Nokia's OMAP16xx / 17xx phones with a BB5 modem (6630 and its family): what the phone's DSP program finds around the
 * C55x beyond the 770's devices: the level 2.1 interrupt controller, and the SSI to the modem, whose voice and sound path
 * it is.  Pure helpers for nokia770_dsp.c (dsp=c55x on these phones), tests in tests/c55x/test_bb5_dsp.c.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Everything here is read from the 6630's DSP program (baseimage.dof, its symbols in [V ...]) unless marked otherwise.
 */
#ifndef NOKIA770_DSP_BB5_H
#define NOKIA770_DSP_BB5_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* ---- the level 2.1 interrupt controller: I/O 4C00h, 4 banks of 16 lines, 80h words apart ---- */

#define B5_INTH         0x4c00
#define B5_INTH_SIR_FIQ 0x0a            /* the line to serve [V _inth21_fiq_isr] */
#define B5_INTH_CTRL    0x0c            /* bit 1: the FIQ is served, the next may come [V _ssi_swiRx] */
#define B5_VEC_FIQ      6               /* its output at the core [V .hwi_vec] */

#define B5_LINE_SSR1    17              /* SSI: a control word has arrived [V _inth21_fiq_isr posts _ssi_swiRx] */
#define B5_LINE_GDD6    46              /* SSI's DMA, channels 6 and 7 [V _ssi_swiGdd1, _ssi_swiGdd2] */
#define B5_LINE_GDD7    47

typedef struct {
    uint16_t itr[4], mir[4], ilr[64], sir;
    bool busy;                          /* a line was given to the core, B5_INTH_CTRL bit 1 not written yet */
} B5Intc;

static inline void b5_intc_reset(B5Intc *c)
{
    memset(c, 0, sizeof(*c));
    memset(c->mir, 0xff, sizeof(c->mir));
}

static inline bool b5_intc_is(uint16_t a)
{
    return a >= B5_INTH && a < B5_INTH + 0x200 && (a & 0x7f) < 0x2e;
}

/* the line the core gets next, or -1: the lowest priority number, then the lowest line [doubt: ties] */
static inline int b5_intc_next(const B5Intc *c)
{
    int best = -1, prio = 0;

    for (int n = 0; n < 64; n++) {
        if (c->itr[n >> 4] & ~c->mir[n >> 4] & 1u << (n & 15)) {
            int p = c->ilr[n] >> 2 & 0x1f;
            if (best < 0 || p < prio) {
                best = n;
                prio = p;
            }
        }
    }
    return best;
}

/* true: raise B5_VEC_FIQ at the core */
static inline bool b5_intc_output(B5Intc *c)
{
    int n = c->busy ? -1 : b5_intc_next(c);

    if (n < 0) {
        return false;
    }
    c->busy = true;
    c->sir = n;
    return true;
}

static inline void b5_intc_raise(B5Intc *c, int line)
{
    c->itr[line >> 4] |= 1u << (line & 15);
}

static inline uint16_t b5_intc_read(B5Intc *c, uint16_t a)
{
    int bank = (a - B5_INTH) >> 7, r = a & 0x7f;

    if (r == 0) {
        return c->itr[bank];
    }
    if (r == 2) {
        return c->mir[bank];
    }
    if (r >= 0x0e) {
        return r & 1 ? 0 : c->ilr[bank * 16 + (r - 0x0e) / 2];
    }
    if (bank == 0 && r == B5_INTH_SIR_FIQ) {    /* reading it takes the line's request [inferred: as the ARM's] */
        c->itr[c->sir >> 4] &= ~(1u << (c->sir & 15));
        return c->sir;
    }
    return 0;
}

static inline void b5_intc_write(B5Intc *c, uint16_t a, uint16_t v)
{
    int bank = (a - B5_INTH) >> 7, r = a & 0x7f;

    if (r == 0) {
        c->itr[bank] &= v;
    } else if (r == 2) {
        c->mir[bank] = v;
    } else if (r >= 0x0e) {
        if (!(r & 1)) {
            c->ilr[bank * 16 + (r - 0x0e) / 2] = v;
        }
    } else if (bank == 0 && r == B5_INTH_CTRL && (v & 2)) {
        c->busy = false;
    }
}

/* ---- the SSI, through the DSP's MMU at 30000000h: channel 1 carries control words, channel 2 the samples ---- */

#define B5_SSI          0x30000000u
#define B5_SSI_SIZE     0x2000
#define B5_SST_FULL     0x0010          /* transmitter: bit n = channel n's buffer is full */
#define B5_SST_CH1      0x0084
#define B5_SST_CH2      0x0088
#define B5_SSR_CH1      0x0884
#define B5_SSR_CH2      0x0888
#define B5_GDD(ch)      (0x1800 + 0x40 * (ch))
enum { B5G_CSDP = 0, B5G_CCR = 2, B5G_CICR = 4, B5G_CSR = 6, B5G_CSSA = 8, B5G_CDSA = 12, B5G_CEN = 16 };
#define B5G_ENABLE      0x80            /* CCR */
#define B5G_BLOCK       0x20            /* CICR, CSR: the block is complete [V _ssi_swiGdd1] */

#define B5_TICK_US      5000            /* 240 stereo frames of 48 kHz sound a tick, 160 samples of 8 kHz voice every
                                         * fourth [V the block sizes and the counter at 170174h; inferred: the rates] */
#define B5_FRAMES       240
/* word k of a sound block: the block is not interleaved, 240 words of the left channel, then 240 of the right one
 * [V 6680: a mono tone gives the same 240 samples twice, each equal to ffmpeg's decode of the file; left first: inferred] */
#define B5_SOUND_FRAME(k) ((k) % B5_FRAMES)
#define B5_SOUND_RIGHT(k) ((k) / B5_FRAMES)
#define B5_VOICE        160

/* Control words.  Bits 27..24: 1 = a path command, 2 = blocks.  The DSP's [V _SSI open, 2D1314h, 2D0270h]: */
#define B5_DSP_WAKE     0x01000000u     /* the first opened stream; it waits for the answer */
#define B5_MODEM_AWAKE  0x11000000u     /* [V _ssi_swiRx, 2CFCACh posts what it waits on] */
#define B5_MODEM_PATHS  0x61000000u     /* the paths now: bits 15..12 sound (3, 4; F off), 7..4 voice out and 3..0 voice in
                                         * (B; F off) [V 2CF940h] */
#define B5_PATHS_NONE   0x0000ffffu
#define B5_DSP_CLASS    0xff000000u     /* the DSP asks for a path: */
#define B5_DSP_SOUND    0x32000000u     /* sound: bits 10..7 = its new code [V run: 320061CF; 2CFF53h: F ends it] */
#define B5_DSP_VOICE    0x42000000u     /* voice: bits 10..7 out, 3..0 in [V 2CFDD5h, 2D0141h: F ends them; inferred: the
                                         * second digit, as sound's].  Bits 15..11 and 6..4 not decoded [doubt] */
#define B5_MODEM_SOUND3 0x51000003u     /* sound mode 4 becomes 3 [V 2CFCDCh] */
#define B5_BLOCKS       0x22000000u     /* bit 0: a tick, bit 1: send a sound block, bit 2: send a voice block; from the
                                         * DSP bit 2: ready for a voice block [V _ssi_swiRx, 2D0270h] */
#define B5_BLK_TICK     1
#define B5_BLK_SOUND    2
#define B5_BLK_VOICE    4

#define B5_FIFO         8

typedef struct {
    uint16_t reg[B5_SSI_SIZE / 2];
    uint32_t rx[B5_FIFO];               /* control words on their way to the DSP */
    unsigned rx_n;
    uint8_t rd_halves, wr_halves;       /* of a control word, touched so far */
    uint32_t paths;                     /* the last B5_MODEM_PATHS sent */
    int64_t due_us;                     /* the next tick */
    unsigned tick;
    int64_t done_us[2];                 /* GDD channels 6 and 7: when the running block ends, 0 = none */
    uint64_t ticks, blocks, voice_blocks, lost;
} B5Ssi;

static inline void b5_ssi_reset(B5Ssi *s)
{
    memset(s, 0, sizeof(*s));
    s->paths = B5_MODEM_PATHS | B5_PATHS_NONE;
}

/* the modem's answer to a control word of the DSP, 0 = none */
static inline uint32_t b5_ssi_answer(B5Ssi *s, uint32_t w)
{
    uint32_t out = w >> 7 & 15, in = w & 15;

    if (w == B5_DSP_WAKE) {
        return B5_MODEM_AWAKE;
    }
    switch (w & B5_DSP_CLASS) {
    case B5_DSP_SOUND:
        s->paths = (s->paths & ~0xf000u) | out << 12;
        return s->paths;
    case B5_DSP_VOICE:
        s->paths = (s->paths & ~0x00ffu) | out << 4 | in;
        return s->paths;
    }
    return 0;
}

static inline bool b5_ssi_send(B5Ssi *s, uint32_t w)
{
    if (s->rx_n == B5_FIFO) {
        s->lost++;
        return false;
    }
    s->rx[s->rx_n++] = w;
    return true;
}

static inline uint32_t b5_ssi_reg32(const B5Ssi *s, uint32_t off)
{
    return s->reg[off / 2] | (uint32_t)s->reg[off / 2 + 1] << 16;
}

/* the control word of a new tick, or 0: which blocks the modem wants now */
static inline uint32_t b5_ssi_tick(B5Ssi *s, int64_t now_us)
{
    bool sound = (s->paths >> 12 & 15) != 15, voice = (s->paths >> 4 & 15) == 11, rec = (s->paths & 15) == 11;

    if (!sound && !voice && !rec) {
        s->due_us = 0;
        s->tick = 0;
        return 0;
    }
    if (!s->due_us) {
        s->due_us = now_us;
    }
    if (now_us < s->due_us) {
        return 0;
    }
    s->due_us += B5_TICK_US;
    s->ticks++;
    return B5_BLOCKS | B5_BLK_TICK | (sound ? B5_BLK_SOUND : 0) | (voice && s->tick++ % 4 == 0 ? B5_BLK_VOICE : 0);
}

/* off: byte offset in the SSI.  The DSP reads and writes a control word as two 16-bit halves, the low one at the low
 * address [V 2D12E8h swaps the halves of its own order]: the word is taken once both were touched */
static inline uint16_t b5_ssi_read(B5Ssi *s, uint32_t off)
{
    if (off == B5_SST_FULL) {
        return 0;                       /* the peer takes everything at once */
    }
    if (off == B5_SSR_CH1 || off == B5_SSR_CH1 + 2) {
        uint16_t v = s->rx_n ? s->rx[0] >> (off & 2 ? 16 : 0) : 0;
        s->rd_halves |= off & 2 ? 2 : 1;
        if (s->rd_halves == 3) {
            s->rd_halves = 0;
            if (s->rx_n) {
                memmove(s->rx, s->rx + 1, --s->rx_n * sizeof(s->rx[0]));
            }
        }
        return v;
    }
    return s->reg[off / 2];
}

/* true: a control word for the modem is complete, in *word */
static inline bool b5_ssi_write(B5Ssi *s, uint32_t off, uint16_t v, uint32_t *word)
{
    s->reg[off / 2] = v;
    if (off == B5_SST_CH1 || off == B5_SST_CH1 + 2) {
        s->wr_halves |= off & 2 ? 2 : 1;
        if (s->wr_halves == 3) {
            s->wr_halves = 0;
            *word = b5_ssi_reg32(s, B5_SST_CH1);
            return true;
        }
    }
    return false;
}

#endif
