/* Ericsson R380: the file-system flash on the board (r380_lfs.c). SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_ARM_R380_LFS_H
#define HW_ARM_R380_LFS_H

#include "system/memory.h"

/* image_part: the image's bytes at R380_LFS_BASE; file: the backing file (NULL: not kept) */
void r380_lfs_new(MemoryRegion *bus, const uint8_t *image_part, const char *file);

#endif
