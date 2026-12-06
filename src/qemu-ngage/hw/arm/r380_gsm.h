/* Ericsson R380: stand-in for the GSM side of the PDA/GSM link (r380_gsm.c). SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_ARM_R380_GSM_H
#define HW_ARM_R380_GSM_H

#include "chardev/char.h"
#include "p910i_gsm_peer.h"

/*
 * The GSM side's clock indication [V: ereq.dll's indication object for 0x18B3 (start 0x809C078C, RunL 0x809D28C8)
 * decodes 7 bytes from sig[2] (0x809D0F40 -> 0x809CB180) and calls observer slot 0x64; ehwserv's start-up state 1
 * waits for it and panics (class 0x14) on its timer]. Bytes: YY MM DD (BCD; YY < 50 = 20YY), hour (tens in bits
 * 6-7, units in bits 2-5; bit 0 = 12-hour value, bit 1 = PM), mm, ss (BCD), one byte not read.
 */
#define R380_TIME_IND 0x18B3
/* the reply to 0x12CB (the clock read, jreq stub 0x809AA1DC): the same 7 bytes from sig[2] [V: ereq 0x809BD750 decodes
 * them with 0x809CB180 and reports error 11 for an invalid date, which panics ehwserv ("HW Server" 8)] */
#define R380_TIME_REPLY 0x034D
/* true for the signals whose first 7 data bytes the peer fills with the host's clock */
static inline int r380_gsm_is_time(uint16_t signo)
{
    return signo == R380_TIME_IND || signo == R380_TIME_REPLY;
}
void r380_gsm_time(uint8_t *out, const struct tm *t);

/*
 * The display contrast [I: ereq's "ContrastSetResponse" / "ContrastGetResponse"]: 0x17DA {value} sets it (jreq stub
 * 0x809B3C84), 0x17DC {} reads it back in 0x17DD {value} (stub 0x809B3CE4, decoder 0x809B3D3C) [V]. The peer keeps
 * the last value set and answers 0x17DD with it, so Settings > General > Display shows what the phone set.
 */
#define R380_CONTRAST_SET   0x17DA
#define R380_CONTRAST_REPLY 0x17DD

/* table: an OSE reply table file in the P910i's format (p910i_gsm_peer.h), NULL for none */
Chardev *r380_gsm_new(const char *table);
/* the table entry answering signal signo with data d (a /SUB entry matching d[0] first) */
const P910PeerEntry *r380_gsm_lookup(const P910Peer *t, uint16_t signo, const uint8_t *d, size_t n);
/* one link frame (payload, XOR, 0x7E) into out (n + 6 bytes); returns its length */
size_t r380_gsm_frame(uint8_t *out, uint8_t type, uint8_t seq, const uint8_t *data, size_t n);
/* 1: a whole frame of *used bytes at p; 0: need more bytes; -1: no frame starts at p */
int r380_gsm_scan(const uint8_t *p, unsigned n, unsigned *used);

#endif
