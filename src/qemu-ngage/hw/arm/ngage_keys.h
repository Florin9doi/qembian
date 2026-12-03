/* N-Gage (EKA1) board: the keypad (ngage_keys.c). */
#ifndef NGAGE_KEYS_H
#define NGAGE_KEYS_H

typedef struct {
    unsigned host;              /* Linux key number (QEMU input layer) */
    const char *name;
    int row, col;               /* position in ekeyb's matrix; -1 = not in it; -2 = 6600 joystick bit;
                                   -3 = 7610 joystick: col = GPIO 0x0C120C04 bit */
} NgageKey;

/* nhl10: the Nokia 6600 key table, GPIO sense line and joystick port */
/* key layouts: the N-Gage's matrix, the 6600's (two sub-matrices + joystick port; also the 7650), the 3230's */
/* NGAGE_KPD_NGAGE: the N-Gage QD's matrix; NGAGE_KPD_NEM4: the first N-Gage (the 6600's ports, its own grid) */
typedef enum { NGAGE_KPD_NGAGE, NGAGE_KPD_NHL8X, NGAGE_KPD_NHL10, NGAGE_KPD_RM51, NGAGE_KPD_NEM4,
               NGAGE_KPD_RH51 /* 7610/6670: the 6600 matrix, line 5 and joystick on GPIO */,
               NGAGE_KPD_RM25 /* 6260: the 7610's ports, its own 6x6 grid, line 5 on GPIO bit 19 */,
               NGAGE_KPD_NHL2 /* 7650: the 6600's matrix + the voice key */ } NgageKpdLayout;
void ngage_keys_init(MemoryRegion *sys, qemu_irq irq, NgageKpdLayout layout);
/* CTSI status 2 (0x0C150102): raise bits (bit 4 = Bluetooth module), same interrupt source */
void ngage_ctsi2_raise(uint16_t bits);
/* CTSI status 1 (0x0C150100): raise bits (bit 7 = the real NOS's OS timer), the same IRQ line */
void ngage_ctsi_raise(uint16_t bits);
/* CTSI enable bits of status group 0..2 (ngage.c, H-nos-ctsi-en) */
uint16_t ngage_ctsi_enabled(int group);
/* the UEM register file (ngage.c) */
uint32_t ngage_cbus_uem(unsigned reg);
/* nos=real: the 6600 GPIO port's self-test loop-backs (H-nos-selftest), the CTSI software interrupt (H-nos-softirq) */
void ngage_keys_nos_real(bool on);
/* 7650: a device on the joystick port's free lines (the camera's I2C pins: 0x0C15020C bits 7/8 in,
   0x0C150210 written = which lines it pulls low) */
void ngage_keys_gpio_peer(uint16_t (*lines)(void *opaque), void (*drive)(void *opaque, uint16_t drive),
                          void *opaque);
/* 7650: the keypad slide on the switch line (0x0C15020C bit 9); present, and its position */
void ngage_keys_slide(bool present, bool closed);
bool ngage_keys_slide_closed(void);
/* 6260: the swivel/fold position as ekeyb decodes it (0-5 -> scan codes 0xB6, B7, B8, BB, BA, B9); 1 at power-on */
#define NGAGE_SWIVEL_POSITIONS 6
void ngage_keys_swivel(int pos);
int ngage_keys_swivel_pos(void);

#endif
