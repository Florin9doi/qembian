/*
 * OMAP1610 blocks the Nokia 6630 (-M nokia6630) needs on top of QEMU's OMAP310/1510 model.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef NOKIA6630_SOC_H
#define NOKIA6630_SOC_H

#include "hw/arm/omap.h"

/* The 1610's eight 32-bit GP timers (0xFFFB1400 + 0x800 * i), IRQs as the 1610's interrupt map. */
void rm1_gptimers_init(MemoryRegion *sys, struct omap_mpu_state_s *mpu);
/* timer 7 or 8 also at AT (0xFFFB7400, 0xFFFBD400: where the Nokia 770's loader and Linux use them) */
void rm1_gptimer_alias(MemoryRegion *sys, int timer, hwaddr at);

/* display: SoSSI (0xFFFBAC00), the panel (console 0: W x H, 0 = the 6630's 176x208; CTRL = the N90's display
 * controller instead of a DCS panel), the LCD DMA channel (0xFFFEE3C0) */
void rm1_display_init(MemoryRegion *sys, struct omap_mpu_state_s *mpu, unsigned w, unsigned h, bool ctrl, bool raw);
void rm1_display_cover_init(unsigned w, unsigned h);

/* GPIO modules 1-4 (0xFFFBE400, 0xFFFBEC00, 0xFFFBB400, 0xFFFBBC00); module 0..3, line 0..15 */
/* TIMER (1..8) waits for the handler of its match interrupt (nokia6630_gpt.h H-rm227-mstick) */
void rm1_gptimer_pace(int timer);
void rm1_gpio_init(MemoryRegion *sys, struct omap_mpu_state_s *mpu);
void rm1_mpuio_inputs(uint16_t high);        /* after rm1_keys_init: the MPUIO input pins that are high */
void rm1_gpio_set_input(int module, int line, bool level);

/* another chip than the 64 MB small-page Samsung; LARGE: 2048-byte pages (before rm1_nand_init) */
void rm1_nand_set_chip(uint8_t maker, uint8_t device, uint32_t blocks, bool large);
/* NAND controller + chip (0xFFFBCC00); PRISTINE = rm1_nand.py image, FLASH = kept copy (or NULL) */
void rm1_nand_init(MemoryRegion *sys, struct omap_mpu_state_s *mpu, const char *pristine,
                   const char *flash);

/* OMAP1710 SPI (0xFFFB0C00, level-2 line 49): transfers complete at once; the panels answer RDDID */
void rm1_spi_init(MemoryRegion *sys, struct omap_mpu_state_s *mpu);

/* the DCS panels on SPI devices 1 and 3 answer bit-banged reads (nokia6630_dcs.h); LOW1: device 1's extra status bits */
void rm1_dcs_init(struct omap_mpu_state_s *mpu, uint32_t low1);

/* nokia6630_wlan.c: McBSP2 as an SPI port with the Nokia E61i's Wi-Fi chip */
void rm1_wlan_init(MemoryRegion *sys, struct omap_mpu_state_s *mpu);
void rm1_secrom_init(MemoryRegion *sys);      /* nokia6630_secrom.c */
void rm1_spi_attach(unsigned dev, void (*tx)(void *opaque, uint16_t w, int nbits), void *opaque);

/* memory card slot: FILE (or NULL: empty) in the chip's own MMC/SD controller 1 (0xFFFB7800) */
void rm1_mmc_init(struct omap_mpu_state_s *mpu, const char *file);

/* 32 kHz watchdog (0xFFFEB000): a register file that never expires */
void rm1_wdt_init(MemoryRegion *sys);

void rm1_gpio_set_output_hook(int module, void (*fn)(void *opaque, uint16_t out), void *opaque);
/* called after every DIRECTION write of that module (1 = input) */
void rm1_gpio_set_dir_hook(int module, void (*fn)(void *opaque, uint16_t dir), void *opaque);

/* camera (nokia6630_cam.c): the sensor's I2C on GPIO1 line 11 / GPIO4 line 14, the CCP receiver (0x2007D000) */
enum { RM1_CAM_NONE, RM1_CAM_6630, RM1_CAM_N90, RM1_CAM_N70 };
void rm1_cam_init(MemoryRegion *sys, struct omap_mpu_state_s *mpu, int variant);

/* modem link: SSI (0x30000000) + the modem's end of xbus.ldd's protocol; ISI = reply table or NULL */
void rm1_ssi_init(MemoryRegion *sys, struct omap_mpu_state_s *mpu, const char *isi);

/* keypad: host keys to the MPUIO matrix ekeyp.dll scans (nokia6630_keys.h): the 6630's, the N70's (two more keys),
   the N90's (6 columns) */
enum { RM1_KEYS_6630, RM1_KEYS_N70, RM1_KEYS_N90, RM1_KEYS_E61I, RM1_KEYS_E60, RM1_KEYS_N80, RM1_KEYS_N92, RM1_KEYS_N73,
       RM1_KEYS_N71, RM1_KEYS_N91, RM1_KEYS_E70, RM1_KEYS_E61, RM1_KEYS_E65, RM1_KEYS_N77, RM1_KEYS_N75 };
void rm1_keys_init(struct omap_mpu_state_s *mpu, int variant);
extern bool (*rm1_key_hook)(int qcode, bool down);
void rm1_mmc_connect_dma(DeviceState *mmc, int controller); /* 0 or 1: its requests through the DMA multiplexer */
void rm43_hdd_init(struct omap_mpu_state_s *mpu, const char *file);     /* nokia6630_hdd.c */
void rm43_accel_init(struct omap_mpu_state_s *mpu);         /* nokia6630_accel.c */
void e70_kbd_init(struct omap_mpu_state_s *mpu);            /* nokiae70_kbd.c */
void e70_kbd_class_props(ObjectClass *oc);

#endif
