/*
 * On-chip DMA controller framework.
 *
 * Copyright (C) 2008 Nokia Corporation
 * Written by Andrzej Zaborowski <andrew@openedhand.com>
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 or
 * (at your option) version 3 of the License.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, see <http://www.gnu.org/licenses/>.
 */

#ifndef HW_SOC_DMA_H
#define HW_SOC_DMA_H

#include "exec/hwaddr.h"

struct omap2_soc_dma_s;
struct omap2_soc_dma_ch_s;
typedef void (*omap2_soc_dma_io_t)(void *opaque, uint8_t *buf, int len);
typedef void (*omap2_soc_dma_transfer_t)(struct omap2_soc_dma_ch_s *ch);

enum omap2_soc_dma_port_type {
    omap2_soc_dma_port_mem,
    omap2_soc_dma_port_fifo,
    omap2_soc_dma_port_other,
};

enum omap2_soc_dma_access_type {
    omap2_soc_dma_access_const,
    omap2_soc_dma_access_linear,
    omap2_soc_dma_access_other,
};

struct omap2_soc_dma_ch_s {
    /* Private */
    struct omap2_soc_dma_s *dma;
    int num;
    QEMUTimer *timer;

    /* Set by omap2_soc_dma.c */
    int enable;
    int update;

    /* This should be set by dma->setup_fn().  */
    int bytes;
    /* Initialised by the DMA module, call omap2_soc_dma_ch_update after writing.  */
    enum omap2_soc_dma_access_type type[2];
    hwaddr vaddr[2];	/* Updated by .transfer_fn().  */
    /* Private */
    void *paddr[2];
    omap2_soc_dma_io_t io_fn[2];
    void *io_opaque[2];

    int running;
    int synced;     /* paced by a peripheral */
    omap2_soc_dma_transfer_t transfer_fn;

    /* Set and used by the DMA module.  */
    void *opaque;
};

struct omap2_soc_dma_s {
    /* Following fields are set by the SoC DMA module and can be used
     * by anybody.  */
    uint64_t drqbmp;	/* Is zeroed by omap2_soc_dma_reset() */
    qemu_irq *drq;
    void *opaque;
    int64_t freq;
    omap2_soc_dma_transfer_t transfer_fn;
    omap2_soc_dma_transfer_t setup_fn;
    /* Set by omap2_soc_dma_init() for use by the DMA module.  */
    struct omap2_soc_dma_ch_s *ch;
};

/* Call to activate or stop a DMA channel.  */
void omap2_soc_dma_set_request(struct omap2_soc_dma_ch_s *ch, int level);
/* Call after every write to one of the following fields and before
 * calling omap2_soc_dma_set_request(ch, 1):
 *   ch->type[0...1],
 *   ch->vaddr[0...1],
 *   ch->paddr[0...1],
 * or after a omap2_soc_dma_port_add_fifo() or omap2_soc_dma_port_add_mem().  */
void omap2_soc_dma_ch_update(struct omap2_soc_dma_ch_s *ch);

/* The SoC should call this when the DMA module is being reset.  */
void omap2_soc_dma_reset(struct omap2_soc_dma_s *s);
struct omap2_soc_dma_s *omap2_soc_dma_init(int n);

void omap2_soc_dma_port_add_fifo(struct omap2_soc_dma_s *dma, hwaddr virt_base,
                omap2_soc_dma_io_t fn, void *opaque, int out);
void omap2_soc_dma_port_add_mem(struct omap2_soc_dma_s *dma, uint8_t *phys_base,
                hwaddr virt_base, size_t size);

static inline void omap2_soc_dma_port_add_fifo_in(struct omap2_soc_dma_s *dma,
                hwaddr virt_base, omap2_soc_dma_io_t fn, void *opaque)
{
    return omap2_soc_dma_port_add_fifo(dma, virt_base, fn, opaque, 0);
}

static inline void omap2_soc_dma_port_add_fifo_out(struct omap2_soc_dma_s *dma,
                hwaddr virt_base, omap2_soc_dma_io_t fn, void *opaque)
{
    return omap2_soc_dma_port_add_fifo(dma, virt_base, fn, opaque, 1);
}

#endif
