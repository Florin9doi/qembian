/*
 * OMAP1610 GP timer counting (nokia6630_soc.c), without QEMU types so tests/nokia6630_gpt_test.c can
 * run it on the host. TCLR bits: 0 ST, 1 AR, 2-4 PTV, 5 PRE, 6 CE. TISR bits: 0 match, 1 overflow.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef NOKIA6630_GPT_H
#define NOKIA6630_GPT_H

#include <stdint.h>

typedef struct {
    uint32_t tclr, tldr, tmar, tisr, cnt;
} GptCore;

/* Advance the counter by `ticks` timer clocks, setting match/overflow status on the way. */
static inline void gpt_core_step(GptCore *g, uint64_t ticks)
{
    while (ticks && (g->tclr & 1)) {
        uint64_t to_ovf = 0x100000000ull - g->cnt;      /* clocks until the wrap to TLDR */
        uint64_t to_match = (uint32_t)(g->tmar - g->cnt);

        if ((g->tclr & 0x40) && to_match && to_match < to_ovf && to_match <= ticks) {
            g->tisr |= 1;
        }
        if (ticks < to_ovf) {
            g->cnt += (uint32_t)ticks;
            return;
        }
        ticks -= to_ovf;
        g->tisr |= 2;
        g->cnt = g->tldr;
        if ((g->tclr & 0x40) && g->tmar == g->cnt) {
            g->tisr |= 1;
        }
        if (!(g->tclr & 2)) {
            g->tclr &= ~1u;                            /* one-shot: stops at the overflow */
            return;
        }
        ticks %= 0x100000000ull - g->tldr;             /* whole reload periods change nothing more */
    }
}

/* Clocks until the next match or overflow (0: stopped). */
static inline uint64_t gpt_core_next(const GptCore *g)
{
    uint64_t next = 0x100000000ull - g->cnt;
    uint64_t to_match = (uint32_t)(g->tmar - g->cnt);

    if (!(g->tclr & 1)) {
        return 0;
    }
    if ((g->tclr & 0x40) && to_match && to_match < next) {
        next = to_match;
    }
    return next;
}

/*
 * TMAR written.  A free-running counter that has already passed the new value matches at once (H-rm1-gpt-late): the
 * kernel's tick reads TCRR, picks the next tick at least 12 counts (366 us) ahead and writes it here [V N90 0x5000FD60];
 * a host that holds the emulated CPU up between the two left the match behind the counter, and the next tick came after
 * the wrap, 36 hours later: every User::After and timer of the phone stopped.  Real hardware is never that late.
 */
static inline void gpt_core_set_match(GptCore *g, uint32_t v)
{
    g->tmar = v;
    if ((g->tclr & 0x41) == 0x41 && !g->tldr && (int32_t)(g->cnt - v) >= 0) {
        g->tisr |= 1;
    }
}

/*
 * H-rm227-mstick: the EKA2 kernel's 1 ms tick (kaomap.dll MsTickIsr, 0xF804FF88) panics when its interrupt is served
 * more than 38 counts (1.2 ms) after the match, or when the count has reached the next match by the time it is
 * written ("match precondition not met", "ISR took longer than o...") [V].  Real hardware is never that late; a host
 * is.  In this mode the counter waits at the match until the handler writes the next one, only the match event itself
 * takes it to the match (a register read stops one short), and the time held back is made up at four times the speed.
 * The handler's last step is to read the counter and check that it is still before the match it just wrote, so the
 * match event also waits for that read (GPT_PACE_HOLDS tries at most, for a guest that never reads).
 */
typedef struct {
    int on, crossed;            /* crossed: the match was reached and no new one is written yet */
    int fresh;                  /* tries left for the match event to wait for a read of the counter */
    uint64_t backlog;           /* clocks not counted yet */
} GptPace;

#define GPT_PACE_SPEED 4
#define GPT_PACE_HOLDS 3000     /* one clock (30 us) apart: 90 ms */

static inline int gpt_pace_active(const GptCore *g, const GptPace *p)
{
    return p->on && (g->tclr & 0x41) == 0x41 && (p->crossed || (int32_t)(g->tmar - g->cnt) > 0);
}

/* `ticks` clocks passed; EVENT: called for the match event, not for a register access */
static inline void gpt_pace_step(GptCore *g, GptPace *p, uint64_t ticks, int event)
{
    uint64_t want = ticks + p->backlog, n;
    uint32_t room;

    if (!gpt_pace_active(g, p)) {
        p->backlog = 0;
        gpt_core_step(g, ticks);
        return;
    }
    if (event && p->fresh) {
        p->fresh--;
        event = 0;
    }
    room = p->crossed ? 0 : g->tmar - g->cnt - (event ? 0 : 1);
    n = p->backlog ? ticks * GPT_PACE_SPEED : ticks;
    n = n > want ? want : n;
    n = n > room ? room : n;
    p->backlog = want - n;
    if (n) {
        gpt_core_step(g, n);
        p->crossed = g->cnt == g->tmar;
    }
}

/* clocks of real time until the match event (0: none to wait for) */
static inline uint64_t gpt_pace_next(const GptCore *g, const GptPace *p)
{
    uint64_t next;

    if (!gpt_pace_active(g, p)) {
        return gpt_core_next(g);
    }
    next = g->tmar - g->cnt;
    if (p->backlog) {
        next = (next + GPT_PACE_SPEED - 1) / GPT_PACE_SPEED;
    }
    return p->crossed ? 0 : next;
}

#endif
