/* Siemens SX1 modem peer (GSM 07.10 mux on UART2): siemens_sx1_modem.c */
#ifndef SIEMENS_SX1_MODEM_H
#define SIEMENS_SX1_MODEM_H

#include "chardev/char.h"
#include "hw/core/irq.h"
#include "siemens_sx1_ipc.h"

/* The chardev for UART2 (QEMU patch 0035: omap1_uart_chr[1]) */
Chardev *sx1_modem_new(void);
/* The modem raises WAKE before it sends and lowers it after */
void sx1_modem_set_wake(Chardev *chr, qemu_irq wake);
/* The DSY IPC reply table (isi=FILE) */
void sx1_modem_load_replies(const char *file);
/* Where the modem keeps its clock across runs (the offset from the host clock, set by request 09 09) */
void sx1_modem_set_clock_file(const char *file);

#endif
