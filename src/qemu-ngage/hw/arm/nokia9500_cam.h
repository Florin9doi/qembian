/*
 * Nokia 9500 (RA-2) camera: the sensor on I2C 0x3C (nokia9500_cam.c).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef NOKIA9500_CAM_H
#define NOKIA9500_CAM_H

struct omap_mpu_state_s;
void ra2_cam_init(struct omap_mpu_state_s *mpu);

#endif
