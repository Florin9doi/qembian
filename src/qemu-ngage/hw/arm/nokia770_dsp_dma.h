/*
 * Nokia 770 DSP: the DSP's own DMA controller (I/O 0C00h, 6 channels of 32 registers) and McBSP1's frame clock, as far
 * as the DSP program uses them for sound.  Pure helpers, unit-tested in tests/c55x.
 *
 * Register layout and bits are those of TI's C55x DMA controller (CSDP, CCR, CICR, CSR, ...) [V 770 program:
 * _Configure_DMA 10E434h writes them in this order; its values make sense only so: 2 elements a frame, 240 frames,
 * destination 11804h = byte address of McBSP1's DXR2 (I/O 8C02h), frame index -3 back from DXR1 to DXR2].
 */
#ifndef NOKIA770_DSP_DMA_H
#define NOKIA770_DSP_DMA_H

#include <stdint.h>
#include "c55x.h"

enum { DMA_CSDP, DMA_CCR, DMA_CICR, DMA_CSR, DMA_CSSA_L, DMA_CSSA_U, DMA_CDSA_L, DMA_CDSA_U, DMA_CEN, DMA_CFN,
       DMA_CSFI, DMA_CSEI, DMA_CSAC, DMA_CDAC, DMA_CDEI, DMA_CDFI };

#define C55_DMA_BASE    0x0c00
#define C55_DMA_CH      6
#define C55_DMA_EN      (1u << 7)               /* CCR */
#define C55_DMA_FS      (1u << 5)               /* CCR: a whole frame at each event */
#define C55_DMA_AUTO    (1u << 8)
#define C55_DMA_REPEAT  (1u << 9)
#define C55_DMA_ENDPROG (1u << 11)
#define C55_DMA_HALF    (1u << 2)               /* CICR and CSR */
#define C55_DMA_FRAME   (1u << 3)
#define C55_DMA_LAST    (1u << 4)               /* the last frame of the block starts */
#define C55_DMA_BLOCK   (1u << 5)
#define C55_EVT_XMIT1   8                       /* CCR's event number: McBSP1 transmit [V CCR D968h for playing] */
#define C55_EVT_RECV1   9                       /* receive [V CCR F969h / C949h for recording] */

typedef struct {
    uint16_t r[C55_DMA_CH][0x20];
    struct {
        uint32_t src, dst; uint32_t el, fr;
        int on;                                 /* 1 running, 2 waiting for ENDPROG */
        uint16_t cen, cfn;                      /* the block's own counts and indexes, see c55_dma_load */
        int16_t sei, sfi, dei, dfi;
    } w[C55_DMA_CH];                            /* the running transfer */
} C55Dma;

typedef struct {
    void *opaque;
    uint16_t (*rd)(void *opaque, int port, uint32_t byte_addr);         /* port: CSDP's code; 3 = peripherals */
    void (*wr)(void *opaque, int port, uint32_t byte_addr, uint16_t v);
    /* optional: the host memory of the 4 KB at this byte address, little-endian words; NULL: a device, or a page whose
     * writes somebody has to see */
    uint8_t *(*page)(void *opaque, uint32_t byte_addr, int write);
} C55DmaBus;

/* one side of a transfer, the page it is in looked up once */
typedef struct { const C55DmaBus *bus; int port, write; uint32_t page; uint8_t *p; } C55DmaSide;

static inline uint8_t *c55_dma_at(C55DmaSide *s, uint32_t a)
{
    a &= 0xfffffe;
    if (s->page != a >> 12) {
        s->page = a >> 12;
        s->p = s->port != 3 && s->bus->page ? s->bus->page(s->bus->opaque, a & 0xfff000, s->write) : NULL;
    }
    return s->p ? s->p + (a & 0xffe) : NULL;
}

static inline uint16_t c55_dma_get(C55DmaSide *s, uint32_t a)
{
    const uint8_t *p = c55_dma_at(s, a);
    return p ? (uint16_t)(p[0] | p[1] << 8) : s->bus->rd(s->bus->opaque, s->port, a);
}

static inline void c55_dma_put(C55DmaSide *s, uint32_t a, uint16_t v)
{
    uint8_t *p = c55_dma_at(s, a);
    if (p) {
        p[0] = (uint8_t)v;
        p[1] = v >> 8;
    } else {
        s->bus->wr(s->bus->opaque, s->port, a, v);
    }
}

/* the CPU vector of each channel's interrupt [V channel 1: _dma_output's set-up enables IER0 bit 9; channels 2-5: the
 * running program's vectors 20, 21, 14, 15 lead to the handlers that read CSR of channels 2, 3, 4, 5; channel 0 is the
 * one left, IER1 bit 2] */
static inline int c55_dma_vector(int ch)
{
    static const uint8_t v[C55_DMA_CH] = { 18, 9, 20, 21, 14, 15 };
    return v[ch];
}

static inline void c55_dma_load(C55Dma *d, int ch)
{
    const uint16_t *r = d->r[ch];
    d->w[ch].src = (uint32_t)r[DMA_CSSA_U] << 16 | r[DMA_CSSA_L];
    d->w[ch].dst = (uint32_t)r[DMA_CDSA_U] << 16 | r[DMA_CDSA_L];
    d->w[ch].el = d->w[ch].fr = 0;
    /* the counts and indexes too: a program sets up the next block while this one runs [V 9500/7710 program: 44.1 kHz
     * sound comes in blocks of 839 or 840 frames; with the count read live, the running block took the next one's
     * length, and every change of length moved the sound by one sample] */
    d->w[ch].cen = r[DMA_CEN];
    d->w[ch].cfn = r[DMA_CFN];
    d->w[ch].sei = r[DMA_CSEI];
    d->w[ch].sfi = r[DMA_CSFI];
    d->w[ch].dei = r[DMA_CDEI];
    d->w[ch].dfi = r[DMA_CDFI];
    /* taking the register set clears ENDPROG: free to be programmed again [V 770 program: _DAD_FrameCompleted writes the
     * next source address and then sets the bit again, for every block (10BA42h, 10BADFh)] */
    d->r[ch][DMA_CCR] &= (uint16_t)~C55_DMA_ENDPROG;
}

static inline uint16_t c55_dma_read(C55Dma *d, uint16_t a)
{
    int ch = (a - C55_DMA_BASE) >> 5, n = a & 0x1f;
    uint16_t v = d->r[ch][n];
    switch (n) {
    case DMA_CSR: d->r[ch][n] = 0; return v;    /* read clears */
    case DMA_CSAC: return (uint16_t)d->w[ch].src;
    case DMA_CDAC: return (uint16_t)d->w[ch].dst;
    default: return v;
    }
}

static inline void c55_dma_write(C55Dma *d, uint16_t a, uint16_t v)
{
    int ch = (a - C55_DMA_BASE) >> 5, n = a & 0x1f;
    d->r[ch][n] = v;
    if (n == DMA_CCR) {
        if (!(v & C55_DMA_EN)) {
            d->w[ch].on = 0;
        } else if (!d->w[ch].on || (d->w[ch].on == 2 && (v & C55_DMA_ENDPROG))) {
            c55_dma_load(d, ch);
            d->w[ch].on = 1;
        }
    }
}

/* the next address after an element [V TI: 1 post-increment, 2 element index, 3 element and frame index; an index of 1
 * is the next byte, so the step is size + index - 1] */
static inline uint32_t c55_dma_next(uint32_t a, int mode, int size, int16_t ei, int16_t fi, int end_of_frame)
{
    switch (mode) {
    case 1: return a + size;
    case 2: return a + size + ei - 1;
    case 3: return a + size + (end_of_frame ? fi : ei) - 1;
    default: return a;
    }
}

/* an 8-bit element: the byte at an even address is the word's high one [V 770 program: the video scaler loads a line
 * of pixels to odd addresses, two apart, and reads words 00xx] */
static inline void c55_dma_byte(C55DmaSide *from, uint32_t src, C55DmaSide *to, uint32_t dst)
{
    uint16_t v = c55_dma_get(from, src & ~1u), old = c55_dma_get(to, dst & ~1u);
    v = src & 1 ? v & 0xff : v >> 8;
    c55_dma_put(to, dst & ~1u, (uint16_t)(dst & 1 ? (old & 0xff00) | v : (old & 0xff) | v << 8));
}

#define C55_EVT_NONE    0                       /* CCR: no event, the transfer starts with the enable bit */

/* one synchronisation event (C55_EVT_NONE: a frame); returns the channels (bit n) whose interrupt it raises */
static inline unsigned c55_dma_event(C55Dma *d, int event, const C55DmaBus *bus)
{
    unsigned irq = 0;
    for (int ch = 0; ch < C55_DMA_CH; ch++) {
        uint16_t *r = d->r[ch];
        if (d->w[ch].on != 1 || (r[DMA_CCR] & 0x1f) != event || !d->w[ch].cen || !d->w[ch].cfn) {
            continue;
        }
        uint16_t st = 0;
        int size = 1 << (r[DMA_CSDP] & 3);      /* 1, 2 or 4 bytes */
        size = size > 4 ? 4 : size;
        C55DmaSide from = { bus, r[DMA_CSDP] >> 2 & 15, 0, ~0u, NULL }, to = { bus, r[DMA_CSDP] >> 9 & 15, 1, ~0u, NULL };
        if (!d->w[ch].el && d->w[ch].fr == d->w[ch].cfn - 1u) {
            st |= C55_DMA_LAST;
        }
        do {
            if (size == 1) {
                c55_dma_byte(&from, d->w[ch].src, &to, d->w[ch].dst);
            }
            for (int k = 0; k + 1 < size; k += 2) {
                c55_dma_put(&to, d->w[ch].dst + k, c55_dma_get(&from, d->w[ch].src + k));
            }
            int eof = ++d->w[ch].el >= d->w[ch].cen;
            d->w[ch].src = c55_dma_next(d->w[ch].src, r[DMA_CCR] >> 12 & 3, size, d->w[ch].sei, d->w[ch].sfi, eof);
            d->w[ch].dst = c55_dma_next(d->w[ch].dst, r[DMA_CCR] >> 14 & 3, size, d->w[ch].dei, d->w[ch].dfi, eof);
            if (eof) {
                d->w[ch].el = 0;
                d->w[ch].fr++;
                st |= C55_DMA_FRAME | (d->w[ch].fr == (d->w[ch].cfn + 1u) / 2 ? C55_DMA_HALF : 0);
            }
        } while (((r[DMA_CCR] & C55_DMA_FS) || event == C55_EVT_NONE) && d->w[ch].el);
        if (d->w[ch].fr >= d->w[ch].cfn) {
            st |= C55_DMA_BLOCK;
            /* auto-initialisation: with REPEAT at once, else when the program has set ENDPROG, before or after this */
            if ((r[DMA_CCR] & C55_DMA_AUTO) && (r[DMA_CCR] & (C55_DMA_REPEAT | C55_DMA_ENDPROG))) {
                c55_dma_load(d, ch);
            } else if (r[DMA_CCR] & C55_DMA_AUTO) {
                d->w[ch].on = 2;
            } else {
                d->w[ch].on = 0;
                r[DMA_CCR] &= (uint16_t)~C55_DMA_EN;
            }
        }
        st &= r[DMA_CICR];
        r[DMA_CSR] |= st;
        irq |= st ? 1u << ch : 0;
    }
    return irq;
}

/* after a write to a CCR: a channel without an event copies its block at once [V 770 program: ACPY2_start writes CCR
 * last, D0C0h, and _ACPY2_wait polls until the block interrupt has come; the MPEG-4 decoder moves its macroblocks so].
 * The device needs a few us for it, here no time passes [inferred: nothing in the program looks at a running copy].
 * One block also with REPEAT, which would never end.  Returns the channels whose interrupt it raises. */
static inline unsigned c55_dma_start(C55Dma *d, uint16_t a, const C55DmaBus *bus)
{
    int ch = (a - C55_DMA_BASE) >> 5;
    unsigned irq = 0;
    if ((a & 0x1f) != DMA_CCR || (d->r[ch][DMA_CCR] & 0x1f) != C55_EVT_NONE || !d->r[ch][DMA_CEN] ||
        !d->r[ch][DMA_CFN]) {
        return 0;
    }
    while (d->w[ch].on == 1) {
        irq |= c55_dma_event(d, C55_EVT_NONE, bus);
        if (!d->w[ch].el && !d->w[ch].fr) {
            break;                              /* a new block: auto-initialised */
        }
    }
    return irq;
}

/* what follows the 16 MB in a snapshot of the running DSP (N770_C55X_SNAPMSG); only for tools of the same build */
#define C55_SNAP_MAGIC  0x35355843u
typedef struct {
    uint32_t magic;
    C55xRegs regs;
    int idle, stack_mode;
    uint16_t mmr_mem[0x60];
    uint16_t io[0x10000];
    C55Dma dma;
} C55Snap;

/* McBSP1's frame rate from its sample rate generator: SRGR1 (I/O 8C0Bh) CLKGDV, SRGR2 (8C0Ah) FPER, 12 MHz in
 * [V SRGR 307Ch 0001h: 12 MHz / 2 / 125 = 48 kHz, the codec's rate] */
static inline unsigned c55_mcbsp_rate(uint16_t srgr1, uint16_t srgr2)
{
    return 12000000u / ((srgr1 & 0xff) + 1u) / ((srgr2 & 0xfff) + 1u);
}

#endif
