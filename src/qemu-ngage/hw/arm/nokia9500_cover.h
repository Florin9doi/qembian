/*
 * Nokia 9500 (RA-2): the cover display on Microwire CS0 (nokia9500_cover.c).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef NOKIA9500_COVER_H
#define NOKIA9500_COVER_H

struct omap_mpu_state_s;
void ra2_cover_init(struct omap_mpu_state_s *mpu);
void n90_cover_init(void);
DeviceState *ra2_cover_device(void);
void rm227_cover_init(unsigned dev, int w, int h, int x0, int y0);

#endif
