/*
 * Nokia 770 (SU-18) board devices: see nokia770.c.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef NOKIA770_H
#define NOKIA770_H

#include "hw/arm/omap.h"
#include "nokia770_cbus.h"
#include "nokia770_dsp.h"

/* nokia770_lcd.c: SoSSI, the Epson HWA742, the LCD DMA channel and the panel's command port */
#define N770_LCD_W 800
#define N770_LCD_H 480

void n770_lcd_init(MemoryRegion *sys, struct omap_mpu_state_s *mpu);
void n770_panel_send(void *opaque, uint16_t word, int nbits);
uint16_t n770_panel_receive(void *opaque, int nbits);


#endif
