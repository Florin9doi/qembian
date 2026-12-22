/*
 * Nokia 770 DSP: the DSP/BIOS timer at I/O 2800h, as far as the board needs it (pure helper, unit-tested in
 * tests/c55x).
 *
 * The count starts when bit 0 (start) of 2800h goes from 0 to 1 [inferred: CLK_F_start32 clears and sets it].
 * Before this fix the first tick was due 1 ms after the DSP's boot, so a timer started later fired at once:
 * DSP/BIOS's PRD software interrupt then ran _prd_10ms -> _TSK_yield inside BIOS_start's SWI_enable, before
 * TSK_startup, and the yield job rotated the not yet set-up ready-queue set (089CF2h still holds its static
 * value), which spliced queue heads together and made _KNL_run call a queue head as a job.
 */
#ifndef NOKIA770_DSP_TIMER_H
#define NOKIA770_DSP_TIMER_H

#include <stdint.h>

#define C55_TIMER_PERIOD_US 1000                /* a 1 ms DSP/BIOS tick [inferred: CLK set-up for 1 ms] */

/* the time the next tick is due after a write of v to 2800h (old: the register before the write) */
static inline int64_t c55_timer_after_write(uint16_t old, uint16_t v, int64_t now, int64_t next)
{
    if ((v & 1) && !(old & 1)) {
        return now + C55_TIMER_PERIOD_US;
    }
    return next;
}

#endif
