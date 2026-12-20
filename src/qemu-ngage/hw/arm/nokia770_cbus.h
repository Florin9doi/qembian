/*
 * The CBUS power chips Retu and Tahvo of the Nokia 770 and the N800: see nokia770_cbus.c.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef NOKIA770_CBUS_H
#define NOKIA770_CBUS_H

#include "hw/core/irq.h"

typedef struct {
    qemu_irq clk;
    qemu_irq dat;
    qemu_irq sel;
} N770CBus;

N770CBus *n770_cbus_init(qemu_irq dat_out);
void n770_cbus_attach(N770CBus *bus, void *slave);
void *n770_retu_init(qemu_irq irq, bool vilma);      /* the N800 has Retu's successor, Vilma */
void n770_retu_key_event(void *retu, bool down);
void n770_retu_rtc_keep(const char *flash);       /* before n770_retu_init */
void n770_retu_power_on(void *retu, bool cold);
void *n770_tahvo_init(qemu_irq irq);

#endif
