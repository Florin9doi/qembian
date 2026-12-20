/*
 * "Inventra" High-speed Dual-Role Controller (MUSB-HDRC), Mentor Graphics,
 * USB2.0 OTG compliant core used in various chips.
 *
 * Only host-mode and non-DMA accesses are currently supported.
 *
 * Copyright (C) 2008 Nokia Corporation
 * Written by Andrzej Zaborowski <balrog@zabor.org>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_USB_HCD_MUSB_H
#define HW_USB_HCD_MUSB_H

#include "exec/hwaddr.h"

enum n800_musb_irq_source_e {
    n800_musb_irq_suspend = 0,
    n800_musb_irq_resume,
    n800_musb_irq_rst_babble,
    n800_musb_irq_sof,
    n800_musb_irq_connect,
    n800_musb_irq_disconnect,
    n800_musb_irq_vbus_request,
    n800_musb_irq_vbus_error,
    n800_musb_irq_rx,
    n800_musb_irq_tx,
    n800_musb_set_vbus,
    n800_musb_set_session,
    /* Add new interrupts here */
    n800_musb_irq_max /* total number of interrupts defined */
};

/* TODO convert hcd-musb to QOM/qdev and remove MUSBReadFunc/MUSBWriteFunc */
typedef void MUSBWriteFunc(void *opaque, hwaddr addr, uint32_t value);
typedef uint32_t MUSBReadFunc(void *opaque, hwaddr addr);
extern MUSBReadFunc * const n800_musb_read[];
extern MUSBWriteFunc * const n800_musb_write[];

typedef struct MUSBState MUSBState;

MUSBState *n800_musb_init(DeviceState *parent_device, int gpio_base);
void n800_musb_reset(MUSBState *s);
uint32_t n800_musb_core_intr_get(MUSBState *s);
void n800_musb_core_intr_clear(MUSBState *s, uint32_t mask);
void n800_musb_set_size(MUSBState *s, int epnum, int size, int is_tx);

#endif
