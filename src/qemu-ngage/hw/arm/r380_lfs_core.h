/*
 * Ericsson R380: the flash part that holds the internal file system (C:), Intel command set, as medint.pdd
 * drives it. No QEMU types: host-testable (tests/r380_lfs_test.c); r380_lfs.c maps it.
 *
 * [V medint.pdd, ROM 0x8088E360]: the file system's flash is bus 0x00EA0000 + 0x160000 (offset 0xEA0000 added to
 * every address, size 0x160000 in 0x8088F068); erase blocks of 0x20000 (0x8088F1CC); 16-bit commands:
 *   0xE8 write to buffer: the driver reads status until bit 7, writes the word count - 1 (0x0F: 16 words),
 *        then the data (32-bit stores = two words each), then 0xD0 (0x8088E8F8)
 *   0x20 + 0xD0 block erase; 0xB0 suspends an erase, 0xD0 resumes it (0x8088E6BC, 0x8088E7CC, 0x8088E870)
 *   0x70 read status (bit 7 ready, bit 6 erase suspended), 0x50 clear status, 0xFF read array
 * Program and erase finish at once here (status ready on the next read) [I: timing not modelled]; a program
 * only clears bits, as on the chip.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_R380_LFS_CORE_H
#define HW_ARM_R380_LFS_CORE_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define R380_LFS_BASE   0x00EA0000u
#define R380_LFS_SIZE   0x00160000u
#define R380_LFS_BLOCK  0x20000u
#define R380_LFS_BUF    32              /* write-buffer bytes (16 words) */

typedef enum { LFS_ARRAY, LFS_STATUS, LFS_ERASE_SETUP, LFS_BUF_COUNT, LFS_BUF_DATA, LFS_BUF_CONFIRM,
               LFS_PROGRAM } R380LfsMode;

typedef struct {
    uint8_t *mem;                       /* R380_LFS_SIZE bytes */
    R380LfsMode mode;
    uint8_t status;
    unsigned buf_words, buf_got;        /* write buffer: words announced, words received */
    uint32_t buf_addr[R380_LFS_BUF / 2];
    uint16_t buf_data[R380_LFS_BUF / 2];
    /* the last changed range since r380_lfs_dirty() was cleared (for the backing file) */
    uint32_t dirty_lo, dirty_hi;
} R380Lfs;

void r380_lfs_init(R380Lfs *f, uint8_t *mem);
/* a 16-bit write at offset off (from R380_LFS_BASE) */
void r380_lfs_write16(R380Lfs *f, uint32_t off, uint16_t v);
/* a 16-bit read; *array is set when it came from the array (else status) */
uint16_t r380_lfs_read16(R380Lfs *f, uint32_t off);
/* true while reads return the array (the memory can be mapped directly) */
bool r380_lfs_reads_array(const R380Lfs *f);

#endif
