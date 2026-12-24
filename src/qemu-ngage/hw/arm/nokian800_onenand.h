/*
 * Samsung OneNAND of the Nokia N800 (2 Gbit, 2 KB pages): buffer RAM, registers and commands.
 *
 * After QEMU's hw/block/onenand.c (removed with the n8x0 boards in 9.2; Copyright (C) 2008 Nokia Corporation, written by
 * Andrzej Zaborowski, GPL version 2 or (at your option) version 3). Changes: the array is one file of pages with their
 * spare areas, written through as it changes; loading and programming a page move main and spare data together, as the
 * chip does (Linux's JFFS2 writes both with one command); transfers wrap inside the buffer.
 */
#ifndef NOKIAN800_ONENAND_H
#define NOKIAN800_ONENAND_H

#include "system/memory.h"

#define N800_ONENAND_PAGE   2048
#define N800_ONENAND_SPARE  64
#define N800_ONENAND_RAW    (N800_ONENAND_PAGE + N800_ONENAND_SPARE)
#define N800_ONENAND_PPB    64
#define N800_ONENAND_BLOCKS 2048
#define N800_ONENAND_PAGES  (N800_ONENAND_BLOCKS * N800_ONENAND_PPB)
#define N800_ONENAND_SIZE   ((size_t)N800_ONENAND_PAGES * N800_ONENAND_RAW)

/* Before init, for another chip than the N800's: blocks, device ID, and where the array starts in the image files */
void n800_onenand_chip(uint32_t blocks, uint16_t id, off_t at);
/* The chip as a region for the GPMC; irq is its INT pin. image is the pristine array, own the device's (may be NULL) */
MemoryRegion *n800_onenand_init(const char *image, const char *own, qemu_irq irq);
void n800_onenand_reset(void);
/* a page of the array: 2048 bytes and its 64 spare bytes */
uint8_t *n800_onenand_page(uint32_t page);
/* a page of the one-time programmable block (the factory's write-protected records) */
uint8_t *n800_onenand_otp(uint32_t page);

#endif
