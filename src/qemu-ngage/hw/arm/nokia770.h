/*
 * Nokia 770 (SU-18) board devices: see nokia770.c.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef NOKIA770_H
#define NOKIA770_H

#include "hw/arm/omap.h"

/* nokia770_cbus.c: the CBUS (bit-banged) with the Retu and Tahvo power chips */
typedef struct {
    qemu_irq clk;
    qemu_irq dat;
    qemu_irq sel;
} N770CBus;

N770CBus *n770_cbus_init(qemu_irq dat_out);
void n770_cbus_attach(N770CBus *bus, void *slave);
void *n770_retu_init(qemu_irq irq);
void n770_retu_key_event(void *retu, bool down);
void n770_retu_rtc_keep(const char *flash);       /* before n770_retu_init */
void n770_retu_power_on(void *retu, bool cold);
void *n770_tahvo_init(qemu_irq irq);

/* nokia770_lcd.c: SoSSI, the Epson HWA742, the LCD DMA channel and the panel's command port */
#define N770_LCD_W 800
#define N770_LCD_H 480

void n770_lcd_init(MemoryRegion *sys, struct omap_mpu_state_s *mpu);
void n770_panel_send(void *opaque, uint16_t word, int nbits);
uint16_t n770_panel_receive(void *opaque, int nbits);

/* nokia770_dsp.c: the DSP's side of the DSP Gateway, with the sound of its PCM tasks */
void n770_dsp_init(MemoryRegion *sys, qemu_irq irq, const char *audiodev);
void n770_dsp_reset(void);

#endif
