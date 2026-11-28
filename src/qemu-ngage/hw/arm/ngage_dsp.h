/* N-Gage (EKA1) boards, nos=real: the DCT4 DSP stand-in behind the NOS's MCU-DSP interface (ngage_dsp.c). */
#ifndef NGAGE_DSP_H
#define NGAGE_DSP_H

void ngage_dsp_init(MemoryRegion *sys, const char *replies);
/* a catch-all write the DSP side cares about (the DSP control block 0x0C14B000) */
void ngage_dsp_ctl_write(hwaddr addr, uint32_t val, unsigned size);
/* the CTSI enables changed: frames held back may go now */
void ngage_dsp_kick(void);

#endif
