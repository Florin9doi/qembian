/*
 * Nokia 9500 (RA-2) and 7710 (RM-12) cameras: the sensor on I2C 0x3C (nokia9500_cam.c).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef NOKIA9500_CAM_H
#define NOKIA9500_CAM_H

struct omap_mpu_state_s;
void ra2_cam_init(struct omap_mpu_state_s *mpu, bool rm12);     /* rm12: the 7710's sensor */

#endif
