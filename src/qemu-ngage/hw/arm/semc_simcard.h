/*
 * Scripted GSM SIM card shared by the SEMC boards (semc_simcard.c).
 * GPL v2 or later.
 */
#ifndef HW_ARM_SEMC_SIMCARD_H
#define HW_ARM_SEMC_SIMCARD_H

typedef void (*SimcardSend)(const uint8_t *b, int n);

/* state: NULL = default card, "none" = no card, else a file of EF contents (loaded if present, saved) */
void simcard_init(const char *state, SimcardSend send, const char *log_prefix);
void simcard_reset(void);
void simcard_power(bool on);        /* on: cold/warm reset, the card answers with its ATR */
void simcard_rx(uint8_t b);         /* a byte from the phone */
bool simcard_save(void);
bool simcard_present(void);
bool simcard_powered(void);

#endif
