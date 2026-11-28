/* N-Gage (EKA1) boards, nos=real: the UPP's SIM UART with a scripted GSM card behind it (ngage_sim.c). */
#ifndef NGAGE_SIM_H
#define NGAGE_SIM_H

/* state: NULL = the default card, "none" = an empty slot, else a file of EF contents (semc_simcard.c) */
void ngage_sim_init(MemoryRegion *sys, const char *state);
/* the UEM (CBus device 1) register 0x08 was written: card supply / reset (activation, deactivation) */
void ngage_sim_uem08(uint16_t old, uint16_t val);

/* ngage.c: a level source in the CTSI FIQ group (group 0 = status 0x0C1500B8, 1 = 0x0C1500BA) */
void ngage_fiq_level(unsigned group, uint16_t bit, bool on);

#endif
