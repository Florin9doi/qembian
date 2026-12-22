/*
 * The DSP's side of Nokia's DSP Gateway, with the sound of its PCM tasks: nokia770_dsp.c (Nokia 770 and N800).
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_NOKIA770_DSP_H
#define HW_ARM_NOKIA770_DSP_H

#include "system/memory.h"

/* omap2: the N800's OMAP2420 (mailbox and MMU registers are others); else the 770's OMAP1710 */
void n770_dsp_init(MemoryRegion *sys, qemu_irq irq, const char *audiodev, bool omap2);
void n770_dsp_reset(void);
void n770_dsp_select(const char *mode);    /* "c55x": the C55x core runs the DSP program */
void n770_dsp_rom(const char *path);        /* the OMAP2420 DSP's mask ROM, 64 KB; NULL: none */
void n770_dsp_rstctrl(uint32_t val);       /* the N800: RM_RSTCTRL_DSP has been written */

#endif
