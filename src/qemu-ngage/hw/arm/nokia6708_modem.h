/* Nokia 6708 modem peer (AT and the GSM 07.10 advanced-option mux on UART1): nokia6708_modem.c */
#ifndef NOKIA6708_MODEM_H
#define NOKIA6708_MODEM_H

#include "chardev/char.h"
#include "nokia6708_mux.h"

/* The chardev for UART1 (QEMU patch 0048: omap1_uart_chr[0]) */
Chardev *n6708_modem_new(void);
/* The modem CPU runs (the board's power-key pulse) or not: off, it answers nothing */
void n6708_modem_set_power(Chardev *chr, bool on);

#endif
