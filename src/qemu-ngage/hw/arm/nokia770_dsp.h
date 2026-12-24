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
/* the machines' dsp= option: NULL (not given) or "c55x" = true, the phone's own DSP program runs on the C55x core;
 * "stub" = false, without it (the stand-in, for comparisons); anything else ends QEMU with a message */
bool n770_dsp_wanted(const char *machine, const char *mode);
void n770_dsp_select(const char *mode);    /* the 770, N800 and N810: which of the two, before n770_dsp_init */
void n770_dsp_rom(const char *path);        /* the OMAP2420 DSP's mask ROM, 64 KB; NULL: none */
void n770_dsp_rstctrl(uint32_t val);       /* the N800: RM_RSTCTRL_DSP has been written */

/*
 * The same OMAP16xx DSP under TI's DSP/BIOS Bridge (EHWAOMAP.pdd of the Nokia 6630 and its BB5 relatives), always on the
 * C55x core: there is no stand-in here for the bridge.  Call n770_dsp_control at every write of ARM_RSTCT1 or
 * DSP_BOOT_CONFIG (QEMU patch 0054, omap1_dsp_control).
 */
/* irq: the mailbox; mmu_irq: the DSP MMU wants an entry; bb5: sound through the modem (nokia770_dsp_bb5.h), else through
 * McBSP1 to a codec (the OMAP1510 of the Nokia 9500 and 7710) */
void n770_dsp_init_bridge(MemoryRegion *sys, qemu_irq irq, qemu_irq mmu_irq, const char *audiodev, bool bb5);
void n770_dsp_codec_rate(unsigned hz);      /* the codec is McBSP1's clock master and runs at hz frames a second */
void n770_dsp_control(uint16_t rstct1, uint16_t boot_config);

#endif
