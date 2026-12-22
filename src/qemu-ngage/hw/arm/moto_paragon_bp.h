/* Motorola Paragon (A920/A925, A1000): the baseband processor (BP) as the phone sees it (moto_paragon_bp.c) */
#ifndef MOTO_PARAGON_BP_H
#define MOTO_PARAGON_BP_H

#include "exec/hwaddr.h"
#include "hw/core/irq.h"

enum { BP_PIPE_IPC, BP_PIPE_ACM1, BP_PIPES };       /* mot_ipc_ipc, mot_ipc_acm1 */

/* moto_paragon_bp.c: the 27.010 mux and the AT peer */
void bp_reset(void);
void bp_receive(unsigned pipe, const uint8_t *p, size_t n);

/* moto_paragon_usb.c: the OHCI host, its local-bus MMU and the BP's USB device */
void paragon_usb_init(MemoryRegion *sys, qemu_irq ohci_irq);
void paragon_usb_reset(void);
void paragon_usb_send(unsigned pipe, const uint8_t *p, size_t n);      /* one transfer to the phone */

/* moto_paragon_dsp.c: the DSP's memory, MMU and mailbox, and the program's side (H-par-dsp) */
void paragon_dsp_init(MemoryRegion *sys, qemu_irq mailbox_irq, bool (*running)(void));
void paragon_dsp_reset(void);

#endif
