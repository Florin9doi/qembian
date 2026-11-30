/* Siemens SX1 modem peer, the parts without QEMU state: siemens_sx1_ipc.c */
#ifndef SIEMENS_SX1_IPC_H
#define SIEMENS_SX1_IPC_H

#include <stdint.h>
#include <time.h>

/* 07.10 frame check sequence over P[0..N) (address, control, length) */
uint8_t sx1_mux_fcs(const uint8_t *p, unsigned n);

/* sx1_modem_parse_reply's result for ": time" (the data is the clock at request time) */
#define SX1_REPLY_TIME 1000
/* One reply-table line "reply GROUP FUNC [STATUS] [: DATA...]" -> group, function, status (default
 * 0x30), data; returns the data length, SX1_REPLY_TIME, or -1 (not a reply line or malformed) */
int sx1_modem_parse_reply(const char *line, uint8_t *group, uint8_t *func, uint8_t *status,
                          uint8_t *data, unsigned max);
/* One indication line "ind GROUP FUNC [: DATA...] [@MS] [dlci=N]" -> data length, or -1 */
int sx1_modem_parse_ind(const char *line, uint8_t *group, uint8_t *func, uint8_t *data, unsigned max,
                        unsigned *ms, unsigned *dlci);
/* The clock as the 09 03 reply data: 7 u16 LE (s, min, h, mday, mon 1.., year, wday) into D[14] */
void sx1_modem_time_data(const struct tm *t, uint8_t *d);
/*
 * Request 09 09 (set the modem clock): the same 7 u16 LE as the 09 03 reply (s, min, h, day, month 1..,
 * year, day of week) + 1 byte [V: DsyReqHandler 0x5069FD68, frames from the owner's run]. The time it
 * gives in seconds since 1970 (as timegm: the phone's wall clock); false for a short or invalid request.
 */
bool sx1_modem_time_parse(const uint8_t *d, unsigned n, int64_t *secs);

#endif
