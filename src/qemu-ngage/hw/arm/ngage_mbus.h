/* N-Gage (EKA1) boards, nos=real: the UPP's MBUS UART (ngage_mbus.c). */
#ifndef NGAGE_MBUS_H
#define NGAGE_MBUS_H

void ngage_mbus_init(MemoryRegion *sys);
bool ngage_mbus_on(void);
/* the bus is free and the UART on: CTSI status 1 bit 5 (ngage_keys.c) */
bool ngage_mbus_idle(void);
/* its two registers inside the joystick port block (ngage_keys.c): 0x0C15021E status, 0x0C15021C enables */
uint16_t ngage_mbus_status(void);
void ngage_mbus_status_write(uint16_t v);
uint16_t ngage_mbus_enables(void);
void ngage_mbus_enables_write(uint16_t v);

#endif
