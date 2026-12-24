/*
 * N-Gage family MMC host: the data-phase words epbus.dll / EPBUSM.DLL write to control/go (+04), ngage_mmc.c.
 * [V code: EPBUSM.DLL of the 7610, state 8 of its block transfer]
 *
 *             first (or only) block   middle   last
 *   read              0x21             0x25    0x29
 *   write             0x15             0x19    0x1D
 *
 * 0x11 is no data phase: it is a command with a busy response (CMD7).
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef NGAGE_MMC_GO_H
#define NGAGE_MMC_GO_H

typedef enum { NGAGE_MMC_FIRST, NGAGE_MMC_MIDDLE, NGAGE_MMC_LAST } NgageMmcPhase;

/* false = a plain command (no data); else which block of the transfer this is. Writes count one step higher. */
static inline bool ngage_mmc_data_phase(uint32_t go, NgageMmcPhase *phase)
{
    int step = (go >> 2) & 3;

    if (!(go & 0x30)) {
        return false;
    }
    if ((go & 0x10) && step-- == 0) {
        return false;
    }
    *phase = step == 0 ? NGAGE_MMC_FIRST : step == 1 ? NGAGE_MMC_MIDDLE : NGAGE_MMC_LAST;
    return true;
}
#endif
