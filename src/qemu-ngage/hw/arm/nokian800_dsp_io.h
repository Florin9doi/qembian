/*
 * Nokia N800 / N810: what the OMAP2420's DSP finds around itself, as far as the phone's DSP program uses it: the level 2
 * interrupt controller, two GPTIMERs and the 24-channel DMA controller.  Pure helpers for nokia770_dsp.c (dsp=c55x).
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The blocks are the OMAP24xx's usual ones (register offsets as on the ARM side), seen through 16-bit words: a 32-bit
 * register has its high half in the even word, the low half in the odd one [V avs_kernel.out: _CLK_setup writes
 * HI(AC0) to 7014h and AC0 to 7015h].
 */
#ifndef NOKIAN800_DSP_IO_H
#define NOKIAN800_DSP_IO_H

#include <stdint.h>
#include <string.h>
#include "c55x.h"

/* half h (0 = the even word, high) of a 32-bit register */
static inline uint16_t n8_half(uint32_t r, int odd)
{
    return odd ? r : r >> 16;
}

static inline uint32_t n8_set_half(uint32_t r, int odd, uint16_t v)
{
    return odd ? (r & 0xffff0000u) | v : (r & 0xffff) | (uint32_t)v << 16;
}

/* the value written, with zeros in the half that was not: for write-1-to-clear registers */
static inline uint32_t n8_ones(int odd, uint16_t v)
{
    return odd ? v : (uint32_t)v << 16;
}

/* ---- the CPU's interrupt lines: levels, while the C55x latches edges ---- */

#define N8_VEC_FIQ2     2               /* the level 2 controller's two outputs [V the program's vectors] */
#define N8_VEC_IRQ2     3
#define N8_VEC_MBOX     5
#define N8_VEC_DMA_L1   9               /* playing [V _Configure_DMA and the _C55_plug calls] */
#define N8_VEC_DMA_L0   18              /* recording */
#define N8_VEC_TICK     22              /* DSP/BIOS's tick */

/* ---- GPTIMER ---- */

typedef struct {
    uint32_t tisr, tier, tclr, tcrr, tldr;
    uint32_t frac;                      /* of a count, in 1/1000000 */
} N8Timer;

enum { N8T_TIOCP = 0x10, N8T_TISTAT = 0x14, N8T_TISR = 0x18, N8T_TIER = 0x1c, N8T_TCLR = 0x24, N8T_TCRR = 0x28,
       N8T_TLDR = 0x2c, N8T_TTGR = 0x30 };

/* us microseconds at hz: the count, with overflow and reload */
static inline void n8_timer_run(N8Timer *t, uint32_t hz, uint32_t us)
{
    if (!(t->tclr & 1)) {
        return;
    }
    uint64_t f = (uint64_t)hz * us + t->frac, n = f / 1000000, sum = t->tcrr + n;
    t->frac = f % 1000000;
    if (sum >> 32) {
        uint64_t period = 0x100000000ull - t->tldr;
        t->tisr |= 2;
        if (t->tclr & 2) {
            sum = t->tldr + (sum - 0x100000000ull) % period;
        } else {
            sum = 0;
            t->tclr &= ~1u;
        }
    }
    t->tcrr = sum;
}

/* extra: counts since the last n8_timer_run, for a program that reads the time in the middle of a slice */
static inline uint16_t n8_timer_read(const N8Timer *t, unsigned word, uint32_t extra)
{
    int odd = word & 1;

    switch (word * 2 & ~3u) {
    case N8T_TISTAT: return odd;        /* reset done */
    case N8T_TISR: return n8_half(t->tisr, odd);
    case N8T_TIER: return n8_half(t->tier, odd);
    case N8T_TCLR: return n8_half(t->tclr, odd);
    case N8T_TCRR: return n8_half(t->tclr & 1 && t->tcrr + (uint64_t)extra <= 0xffffffffu ? t->tcrr + extra : t->tcrr,
                                  odd);
    case N8T_TLDR: return n8_half(t->tldr, odd);
    default: return 0;
    }
}

static inline void n8_timer_write(N8Timer *t, unsigned word, uint16_t v)
{
    int odd = word & 1;

    switch (word * 2 & ~3u) {
    case N8T_TIOCP:
        if (odd && (v & 2)) {
            memset(t, 0, sizeof(*t));
        }
        break;
    case N8T_TISR: t->tisr &= ~n8_ones(odd, v); break;
    case N8T_TIER: t->tier = n8_set_half(t->tier, odd, v); break;
    case N8T_TCLR: t->tclr = n8_set_half(t->tclr, odd, v); break;
    case N8T_TCRR: t->tcrr = n8_set_half(t->tcrr, odd, v); break;
    case N8T_TLDR: t->tldr = n8_set_half(t->tldr, odd, v); break;
    case N8T_TTGR: t->tcrr = t->tldr; break;
    }
}

/* ---- the level 2 interrupt controller (the OMAP's INTC with 32 lines) ---- */

typedef struct {
    uint32_t in, mir, soft;             /* lines, masked, set by software */
    uint32_t ilr[32];                   /* bit 0: to FIQ */
    uint32_t cur[2];                    /* SIR_IRQ, SIR_FIQ */
    uint8_t busy[2];                    /* presented and not acknowledged with CONTROL yet */
} N8Intc;

/* the outputs (bit 0 IRQ, bit 1 FIQ) that have a new interrupt */
static inline unsigned n8_intc_eval(N8Intc *s)
{
    unsigned out = 0;

    for (int k = 0; k < 2; k++) {
        for (int i = 0; i < 32 && !s->busy[k]; i++) {
            if (((s->in | s->soft) & ~s->mir) >> i & 1 && (s->ilr[i] & 1) == (unsigned)k) {
                s->cur[k] = i;
                s->busy[k] = 1;
                out |= 1u << k;
            }
        }
    }
    return out;
}

static inline uint16_t n8_intc_read(const N8Intc *s, unsigned word)
{
    int odd = word & 1;
    unsigned r = word * 2 & ~3u;

    switch (r) {
    case 0x14: return odd;              /* reset done */
    case 0x40: return n8_half(s->cur[0], odd);
    case 0x44: return n8_half(s->cur[1], odd);
    case 0x80: return n8_half(s->in | s->soft, odd);
    case 0x84: return n8_half(s->mir, odd);
    case 0x90: return n8_half(s->soft, odd);
    case 0x98:
    case 0x9c: return n8_half((s->in | s->soft) & ~s->mir, odd);
    default: return r >= 0x100 && r < 0x180 ? n8_half(s->ilr[(r - 0x100) / 4], odd) : 0;
    }
}

static inline void n8_intc_write(N8Intc *s, unsigned word, uint16_t v)
{
    int odd = word & 1;
    unsigned r = word * 2 & ~3u;

    switch (r) {
    case 0x10:
        if (odd && (v & 2)) {
            uint32_t in = s->in;
            memset(s, 0, sizeof(*s));
            s->in = in;
            s->mir = 0xffffffff;
        }
        break;
    case 0x48:                          /* CONTROL: bit 0 a new IRQ, bit 1 a new FIQ may come */
        if (odd) {
            s->busy[0] &= !(v & 1);
            s->busy[1] &= !(v & 2);
        }
        break;
    case 0x84: s->mir = n8_set_half(s->mir, odd, v); break;
    case 0x88: s->mir &= ~n8_ones(odd, v); break;
    case 0x8c: s->mir |= n8_ones(odd, v); break;
    case 0x90: s->soft |= n8_ones(odd, v); break;
    case 0x94: s->soft &= ~n8_ones(odd, v); break;
    default:
        if (r >= 0x100 && r < 0x180) {
            s->ilr[(r - 0x100) / 4] = n8_set_half(s->ilr[(r - 0x100) / 4], odd, v);
        }
    }
}

/* ---- the DMA controller (I/O 3000h, the OMAP24xx's sDMA) ---- */

#define N8_DMA_CH       24
#define N8_DMA_IO       0x3000          /* I/O words 3000h..34BFh */
#define N8_DMA_WORDS    (0x40 + N8_DMA_CH * 0x30)

enum { N8D_CCR = 0, N8D_CLNK = 1, N8D_CICR = 2, N8D_CSR = 3, N8D_CSDP = 4, N8D_CEN = 5, N8D_CFN = 6, N8D_CSSA = 7,
       N8D_CDSA = 8, N8D_CSEI = 9, N8D_CSFI = 10, N8D_CDEI = 11, N8D_CDFI = 12, N8D_CSAC = 13, N8D_CDAC = 14 };

#define N8_CCR_EN       (1u << 7)
#define N8_CSR_HALF     (1u << 2)
#define N8_CSR_FRAME    (1u << 3)
#define N8_CSR_LAST     (1u << 4)
#define N8_CSR_BLOCK    (1u << 5)

typedef struct {
    uint32_t status[4], enable[4], gcr, sysconfig;
    uint32_t r[N8_DMA_CH][24];
    struct { uint32_t src, dst, el, fr; } w[N8_DMA_CH];
} N8Dma;

typedef struct {
    void *opaque;
    uint16_t (*rd)(void *opaque, uint32_t byte_addr);       /* DSP byte addresses, through its MMU */
    void (*wr)(void *opaque, uint32_t byte_addr, uint16_t v);
} N8DmaBus;

static inline int n8_dma_sync(const N8Dma *d, int ch)       /* the request line, 0 = none */
{
    return (d->r[ch][N8D_CCR] & 0x1f) | (d->r[ch][N8D_CCR] >> 19 & 3) << 5;
}

static inline void n8_dma_load(N8Dma *d, int ch)
{
    d->w[ch].src = d->r[ch][N8D_CSSA];
    d->w[ch].dst = d->r[ch][N8D_CDSA];
    d->w[ch].el = d->w[ch].fr = 0;
}

static inline uint32_t n8_dma_next(uint32_t a, int mode, int size, int32_t ei, int32_t fi, int end_of_frame)
{
    switch (mode) {
    case 1: return a + size;
    case 2: return a + size + ei - 1;
    case 3: return a + size + (end_of_frame ? fi : ei) - 1;
    default: return a;
    }
}

/* the 16-bit samples of the running block that are through: the next one is a left one when this is even */
static inline uint32_t n8_dma_samples(const N8Dma *d, int ch)
{
    int size = 1 << (d->r[ch][N8D_CSDP] & 3);
    return (d->w[ch].fr * (d->r[ch][N8D_CEN] & 0xffffff) + d->w[ch].el) * (size > 2 ? 2 : 1);
}

/* one element of a running channel; true at the end of the block */
static inline int n8_dma_element(N8Dma *d, int ch, const N8DmaBus *bus)
{
    uint32_t *r = d->r[ch], st = 0;
    uint32_t cen = r[N8D_CEN] & 0xffffff, cfn = r[N8D_CFN] & 0xffff, src = d->w[ch].src, dst = d->w[ch].dst;
    int size = 1 << (r[N8D_CSDP] & 3), done = 0;

    size = size > 4 ? 4 : size;
    if (size == 1) {                    /* the byte at an even address is the word's high one */
        uint16_t v = bus->rd(bus->opaque, src & ~1u), old = bus->rd(bus->opaque, dst & ~1u);
        v = src & 1 ? v & 0xff : v >> 8;
        bus->wr(bus->opaque, dst & ~1u, dst & 1 ? (old & 0xff00) | v : (old & 0xff) | v << 8);
    }
    for (int k = 0; k + 1 < size; k += 2) {
        bus->wr(bus->opaque, dst + k, bus->rd(bus->opaque, src + k));
    }
    int eof = ++d->w[ch].el >= cen;
    d->w[ch].src = n8_dma_next(src, r[N8D_CCR] >> 12 & 3, size, r[N8D_CSEI], r[N8D_CSFI], eof);
    d->w[ch].dst = n8_dma_next(dst, r[N8D_CCR] >> 14 & 3, size, r[N8D_CDEI], r[N8D_CDFI], eof);
    if (eof) {
        d->w[ch].el = 0;
        st |= N8_CSR_FRAME;
        if (++d->w[ch].fr >= cfn) {
            st |= N8_CSR_BLOCK;
            done = 1;
            r[N8D_CCR] &= ~N8_CCR_EN;
            if (r[N8D_CLNK] & 0x8000) {
                int next = (r[N8D_CLNK] & 0x1f) % N8_DMA_CH;
                n8_dma_load(d, next);
                d->r[next][N8D_CCR] |= N8_CCR_EN;
            }
        } else if (d->w[ch].fr == cfn - 1) {
            st |= N8_CSR_LAST;
        }
    }
    r[N8D_CSR] |= st;
    if (st & r[N8D_CICR]) {
        for (int l = 0; l < 4; l++) {
            d->status[l] |= 1u << ch;
        }
    }
    return done;
}

static inline uint32_t *n8_dma_reg(N8Dma *d, unsigned word)
{
    unsigned r = word / 2;

    if (r >= 0x20) {
        return &d->r[(r - 0x20) / 0x18][(r - 0x20) % 0x18];
    }
    switch (r) {
    case 2: case 3: case 4: case 5: return &d->status[r - 2];
    case 6: case 7: case 8: case 9: return &d->enable[r - 6];
    case 0x2c / 4: return &d->sysconfig;
    case 0x78 / 4: return &d->gcr;
    default: return NULL;
    }
}

static inline uint16_t n8_dma_read(N8Dma *d, unsigned word)
{
    uint32_t *p = n8_dma_reg(d, word);

    if (word / 2 == 0x28 / 4) {
        return word & 1;                /* reset done */
    }
    if (word >= 0x40 && (word - 0x40) / 2 % 0x18 == N8D_CSAC) {
        return n8_half(d->w[(word - 0x40) / 0x30].src, word & 1);
    }
    if (word >= 0x40 && (word - 0x40) / 2 % 0x18 == N8D_CDAC) {
        return n8_half(d->w[(word - 0x40) / 0x30].dst, word & 1);
    }
    return p ? n8_half(*p, word & 1) : 0;
}

/* returns the channel this write has enabled, or -1 */
static inline int n8_dma_write(N8Dma *d, unsigned word, uint16_t v)
{
    uint32_t *p = n8_dma_reg(d, word);
    int odd = word & 1, ch = word >= 0x40 ? (int)((word - 0x40) / 0x30) : -1;

    if (!p) {
        return -1;
    }
    if ((word / 2 >= 2 && word / 2 < 6) || (ch >= 0 && (word - 0x40) / 2 % 0x18 == N8D_CSR)) {
        *p &= ~n8_ones(odd, v);
        return -1;
    }
    uint32_t old = *p;
    *p = n8_set_half(old, odd, v);
    if (ch >= 0 && (word - 0x40) / 2 % 0x18 == N8D_CCR && (*p & ~old & N8_CCR_EN)) {
        n8_dma_load(d, ch);
        return ch;
    }
    return -1;
}

#endif
