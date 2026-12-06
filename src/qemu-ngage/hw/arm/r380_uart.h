/* Ericsson R380: the ASIC's UARTs (r380_uart.c). SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_ARM_R380_UART_H
#define HW_ARM_R380_UART_H

#include "exec/hwaddr.h"
#include "hw/core/irq.h"
#include "chardev/char.h"

typedef struct R380Uart R380Uart;

R380Uart *r380_uart_new(MemoryRegion *bus, hwaddr base, qemu_irq irq, Chardev *chr);
/* the receive FIFO level that raises "data available" for an FCR value */
unsigned r380_uart_trigger(uint8_t fcr);

#endif
