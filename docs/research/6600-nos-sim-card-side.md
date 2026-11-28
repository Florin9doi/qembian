# Nokia 6600 NOS: the SIM UART as a card model must drive it

Static RE, follow-up to `6600-nos-sim-interface.md` (read that first: register map, empty-slot path). Descrambled ROM
`build/nos-descramble/nhl10.bin` (VA = 0x52800000 + offset), decompiles in `build/nos-descramble/gh/sim/` plus fresh
ones of 0x52900bb4, 0x5289c244 (headless `tools/ghidra/rawdec.sh`). Peripheral VA 0x58xxxxxx = phys 0x0Cxxxxxx.
[V] = read in the code, [I] = inferred. Target: an ISO 7816 T=0 card model (bytes in / bytes out, ATR `3B 02 14 50`).

## 0. Short answers

1. **ATR end = by parsing, no timeout needed** [V]. The ATR is read by the poll-driven driver with an expected byte
   count: 2 (TS, T0), then `0x52900bb4` computes the rest from T0/TDi (interface bytes + historical + TCK if any T!=0)
   and re-arms the RX threshold. When the count reaches 0, `0x52900abc` posts the ATR to L2. The UEM SIM timer is
   started during the ATR (`0x529008dc`: reg 0x14, reg 0x08 = 0x8D) but only matters when it expires; it need not be
   modelled. For `3B 02 14 50`: threshold 1 (2 bytes), then threshold 1 again (2 more bytes), done.
2. **Reads of 0x0C15080C advance 0x0C150810 in hardware** [V: the NOS never writes 0x810 and drains with
   `while (0x80E != 0x810) read 0x80C` in `0x52900938`]. **Status 0x10 = RX count >= threshold + 1** (count > value
   of 0x808) [V: the handlers read exactly threshold+1 bytes with no index check]. Depth >= 32 bytes (thresholds up to
   0x1E, TX chunks up to 31); index width not visible (only equality is tested) [I: use a 64-byte ring, 6-bit indices].
3. **Both drivers are active, one after the other** [V]: slot 1 of the FIQ-group dispatcher holds the poll driver
   `0x529005e9` from init (`0x52900424`) for the ATR; when the ATR is complete `0x52900abc` re-registers slot 1 with
   RAM word 0x80004424 = **0x52a08e79** (the FIFO driver ISR) for all APDUs. TX: 0x04 = TX FIFO emptied while
   0x812 bit 0x800 is clear (refill 16), 0x08 = TX FIFO emptied while 0x800 is set (done). The reply comes through the
   RX FIFO + status 0x10, threshold = expected count - 1 (<= 0x1F, else batches of 16). Procedure bytes in
   `0x52a08f10`.
4. **0x0C1500B8 bit 0x4 must be a level that drops when 0x0C150800 is cleared** [V: ISR `0x52a08edc` W1C-loops until
   B8 bit 4 reads 0]. The dispatcher calls slot n when `*status & *enable_reg & bit` (enable_reg = 0x0C15000A, so it
   must read back the enable mask) [V]. Slot 1 handler reads + W1C status itself (`0x52a08edc`, also through the RAM
   pointer 0x800060d8 in the poll driver).
5. **Not needed** (question 1). The UEM timer is the work-waiting timeout only; a card that answers never lets it
   expire. Cheapest alternative to a UEM interrupt path: none needed; the L2's OS timer guards (0xC3) cover no-answer.
6. **Nothing else for "card inserted" at boot** [V]: UEM reg 0x1F bit 2 is read only in the UEM irq 0x40 handler
   `0x52900544` (literal 0x001F0004 has one reference, 0x52900568). The driver state is set to 5 ("ready") by every
   `0x52900424`. Recommend reg 0x1F bit 2 = 1 when a card is in (harmless), never raise UEM irq 0x40 at first.

## 1. The ATR path [V unless marked]

- Init `0x52900424`: RX expected count RAM 0x800c13c4 = 2, received 0x800c13c6 = 0, parse index 0x800c1608 = 1,
  mode 0x800c1604 = 4, registers slot 1 = `0x529005e9` (row 8 = SIM UART), UEM handlers, sets the RX HISR pointer
  0x800c6b0c = `0x52a08f11`, UART init `0x529ebf50`, acks/unmasks UEM SIM irqs, enables row 8 (write 4 -> 0x0C15000A).
- Activation: cold `0x529ebfa4` (0x808 = 1, UEM 0x14 = 0xBB80, reg 0x08 bits 0x80=0 0x04=0 0x40 0x02 0x01 = 1,
  reg 0x0B bit 0x10 = 1, **reg 0x08 bit 0x08 = 1 last**) or warm `0x529ec01c` (0x814 = 1, 200 delay, `0x52900424`,
  0x808 = 1, same reg 0x08 bits, **reg 0x08 bit 0x20 = 1 last**). Deactivate `0x529ec0f0`: 0x812 = 2, reg 0x0B bit
  0x10 = 0, **reg 0x08 bit 0x08 = 0**, 0x814 = 1.
- Slot-1 handler `0x529005e8`: `st = read+W1C status` (via `*0x800060d8` = 0x52a08edd, from the init-data image:
  ROM 0x52afc1dc <-> RAM 0x80003734, so RAM 0x800060d8 <-> ROM 0x52afeb80 = 0x52a08edd [V]). If `st & 1`: post msg 6
  (error/no answer). Else if `st & 0x10`: read `count` bytes from 0x80C (no index check), call `0x52900bb4`; if count
  != 0: 0x808 = count - 1, return; else disable row 8, run `0x52900abc` (post ATR, msg byte 4 = 5; switch slot 1 to
  `0x52a08e79`; UEM reg 0x0B bit 0x10 = 0; reg 0x08 = 0x08).
- Parser `0x52900bb4` (index i in 0x800c1608, buffer 0x800c13c8): at i == 1 schedule `0x529008dd` (start the UEM timer,
  irrelevant here) and store hist = T0 & 0xF (0x8000b312). For byte Y = buf[i]: n = popcount(Y & 0x70); if i > 1 and
  Y & 0xF != 0 -> TCK flag 0x8000b310 = 1. If Y & 0x80 (TD follows): count = n + 1, i += n + 1. Else i = 0xFF, count =
  n + hist + TCK flag. At i == 0xFF it returns without changing anything.
- So the hardware only has to deliver the bytes and raise 0x10 at each threshold.

## 2. Register-level spec

### 2a. SIM UART (16-bit registers, phys 0x0C150800..0x0C150815)

| reg | read | write | side effects / timing | tag |
|---|---|---|---|---|
| 0x800 STATUS | latched bits: 0x01/0x02/0x20 errors, 0x04 TX refill, 0x08 TX done, 0x10 RX threshold | W1C | must NOT re-assert while the condition merely persists (an idle UART with an empty TX FIFO would make `0x52a08edc` loop forever); set only on events (below) | [V loop, I bit sources] |
| 0x802 | last written | low 2 bits = baud divider from TA1 | none for the model (no TA1 in our ATR) | [I] |
| 0x806 LINE | `last & ~0x3B` (busy bits 0x01/0x02/0x08/0x10/0x20 read 0) | 0x7C/0xFC/0x7E init, 0x79 before TX, 0x7E (UPP 0x80) after TX | NOS spins on `& 0x3A` before TX, `& 0x39` after TX when expecting 1 byte | [V spins] |
| 0x808 THR | last written | RX threshold = count - 1; also written with TX chunk - 1 during TX | on write: if RX count > value, latch 0x10 now (the poll driver re-arms with bytes already queued) | [V use, I latch rule] |
| 0x80A | last written | 0xFC at init | none | [I] |
| 0x80C DATA | RX byte at read index, low 8 bits; advances 0x810 if not empty | TX byte into TX FIFO | TX bytes leave one per char time (~12 ETU = 12*372 card clocks, ~1.3 ms at 3.25 MHz; any small delay works) | [V] |
| 0x80E RXWR | RX write index | ignore | +1 per received byte | [V] |
| 0x810 RXRD | RX read index | ignore | +1 per 0x80C read | [V reads only] |
| 0x812 CTL set / 0x814 CTL clear | ctl | set/clear bits | bit 0x800 = TX-done mode (0x08 instead of 0x04 when the TX FIFO empties); writing 0x800 to 0x812 while TX is empty and a transmission is pending -> latch 0x08 now (`0x52a09104` sets it after the last refill, when the FIFO is already empty). bit 0x002 written to 0x812 = UART reset [I]: flush RX/TX, clear status | [V writes, I meanings] |

Events:
- RX byte from the card (only while the card is active and TX is idle; no echo of TX bytes into RX [I: the NOS
  never flushes RX after TX and would take an echo as a procedure byte]): store, wr++, if count > THR latch 0x10.
- TX FIFO becomes empty after sending: tx_pending -> if ctl & 0x800 latch 0x08 (tx_pending = 0) else latch 0x04.
- Error bits: never (a model card has no parity errors).

### 2b. FIQ group bits (0x0C1500B8 / 0x0C150008 / 0x0C15000A)
- 0x0C1500B8 bit 0x0004 = `STATUS != 0` (live level, unmasked) [V that it must drop after W1C; I raw vs masked].
- 0x0C15000A write = enable bits (set), read = enable mask [V: dispatcher `0x5289c244` reads `*B8 & *0A & 4`].
  0x0C150008 write = disable bits (clear). The NOS toggles the SIM bit around TX FIFO writes (`0x5290073c`,
  `0x52a09104`) and disables it after each completed reply (`0x52a08f10`) / ATR.
- Line to the kernel FIQ (intc source 26) = `(B8 & enables) != 0` over the group. The dispatcher runs one slot per
  call and returns; the slot ISR clears STATUS, so the line drops. Re-evaluate the line on every STATUS, enable or
  B8 change.

### 2c. APDU path (FIFO driver, slot 1 = 0x52a08e79 after the ATR) [V]
- `0x52900688(buf, reply_len, dir)`: reply_len (<= 0x10E) -> 0x800c13c4, 0x800c15fc = min(reply_len, 0x10) when
  reply_len >= 0x20, else reply_len; dir -> 0x800c1604 (bit 0 = check T=0 procedure byte).
- `0x5290073c`: 0x806 = 0x79; wait 0x806 & 0x3A == 0; read+W1C status; L = length (0x800c14dc). L < 0x20: 0x812 =
  0x800, chunk = L. Else 0x814 = 0x800, chunk = (L & 0xF) | 0x10. 0x808 = chunk - 1; UEM timer start; row 8 disabled;
  chunk bytes -> 0x80C; row 8 enabled.
- ISR `0x52a08e78`: st = `0x52a08edc()`. st & 0x23 -> post error (msg 0x0F). Else 0x04 -> `0x52a09104` (if more:
  disable row 8, write exactly 16 bytes, enable row 8; else 0x812 = 0x800); 0x08 -> `0x52a09018` (0x806 = 0x7E,
  post msg 7 "TX done", state 4, if expecting 1 byte spin 0x806 & 0x39, RX batch = 0x800c15fc, 0x808 = batch - 1,
  start the UEM WWT timer); 0x10 -> `0x52a08f10`.
- RX HISR `0x52a08f10` (called directly): reads `batch` bytes from 0x80C. While nothing is stored yet and dir bit 0
  is set: 0x60 = NULL (dropped, not counted), 0x6X/0x9X = SW1 (remaining = 2, result 10), else ACK (result 11,
  stored and counted). After the batch: remaining 0 -> disable row 8, post result (`0x52900abd`); nothing stored yet
  -> batch = 0x800c15fc, 0x808 = batch - 1; remaining < 0x20 -> batch = remaining, 0x808 = remaining - 1; else batch
  = 16 (0x808 left at 0x0F).
- So the reply length the NOS expects counts the ACK, the data and SW1 SW2; case 3 commands go out as header
  (expect 1: ACK) then data (expect 2: SW). A standard T=0 card model fits. Keep NULL bytes out of the model (a NULL
  makes the NOS read a whole batch whose last byte it does not count) [I].

### 2d. UEM bits (CBus device 1) the model touches
| reg | need | tag |
|---|---|---|
| 0x08 | store and read back; **ATR trigger = a write that sets bit 0x08 or 0x20 (0 -> 1) with bits 0x80 and 0x04 clear** (the last write of cold/warm activation; timer runs write 0x8D/0x8B, the end of ATR writes 0x08); card off when bit 0x08 is written 0 (deactivate) | [V writes, I trigger] |
| 0x0B bit 0x10 | store only; do NOT power the card down on 0 (`0x52900abc` clears it right after a good ATR) | [V write, I meaning] |
| 0x14, 0x15, 0x16 | store only (no timer expiry modelled) | [I] |
| 0x1F bit 2 | 1 with a card in (read only in the irq 0x40 handler) | [V] |

## 3. Proposed board code (pseudo-C) [I]

```c
#define SIM_FIFO 64
typedef struct {
    uint16_t status, ctl, line, thr, r802, r80a;
    uint8_t  rx[SIM_FIFO]; uint8_t rx_wr, rx_rd;      /* 6-bit indices, equal = empty */
    uint8_t  tx[SIM_FIFO]; int tx_n, tx_pending;
    int      card_on;
    QEMUTimer *tx_timer, *rx_timer;                   /* char time ~ 12*372 / 3.25 MHz = 1.37 ms */
    /* card model: */ void *card;                      /* sim_card_reset(), sim_card_rx_byte(), callback -> sim_from_card() */
} SimUart;

static int rx_count(SimUart *s) { return (uint8_t)(s->rx_wr - s->rx_rd) & (SIM_FIFO - 1); }
static void sim_update_irq(SimUart *s) {              /* group bit B8.2 = status != 0 */
    ctsi_set_raw(B8_SIM, s->status != 0);             /* line = (B8 & en_0A) != 0 -> intc 26 -> FIQ */
}
static void rx_check(SimUart *s) { if (rx_count(s) > s->thr) { s->status |= 0x10; sim_update_irq(s); } }

/* card model -> board: one byte, paced by the card model or queued and released by rx_timer (one per char time) */
void sim_from_card(SimUart *s, uint8_t b) {
    if (!s->card_on || s->tx_pending) return;          /* no echo, nothing while transmitting */
    if (rx_count(s) == SIM_FIFO - 1) { s->status |= 0x02; sim_update_irq(s); return; }  /* overrun */
    s->rx[s->rx_wr] = b; s->rx_wr = (s->rx_wr + 1) & (SIM_FIFO - 1);
    rx_check(s);
}

static void tx_tick(void *o) {                         /* one char time per byte */
    SimUart *s = o;
    if (s->tx_n) { uint8_t b = s->tx[0]; memmove(s->tx, s->tx + 1, --s->tx_n); sim_card_rx_byte(s->card, b); }
    if (s->tx_n) { timer_mod(s->tx_timer, now + CHAR_NS); return; }
    if (s->ctl & 0x800) { s->status |= 0x08; s->tx_pending = 0; }
    else                  s->status |= 0x04;            /* refill request; tx_pending stays */
    sim_update_irq(s);
}

uint16_t sim_read(SimUart *s, hwaddr off) {
    switch (off) {
    case 0x00: return s->status;
    case 0x02: return s->r802;
    case 0x06: return s->line & ~0x3B;               /* never busy */
    case 0x08: return s->thr;
    case 0x0A: return s->r80a;
    case 0x0C: { uint8_t b = 0xFF;
                 if (rx_count(s)) { b = s->rx[s->rx_rd]; s->rx_rd = (s->rx_rd + 1) & (SIM_FIFO - 1); }
                 return b; }
    case 0x0E: return s->rx_wr;
    case 0x10: return s->rx_rd;
    case 0x12: case 0x14: return s->ctl;
    }
    return 0;
}
void sim_write(SimUart *s, hwaddr off, uint16_t v) {
    switch (off) {
    case 0x00: s->status &= ~v; sim_update_irq(s); break;   /* W1C */
    case 0x02: s->r802 = v; break;
    case 0x06: s->line = v; break;
    case 0x08: s->thr = v; rx_check(s); break;
    case 0x0A: s->r80a = v; break;
    case 0x0C: if (s->tx_n < SIM_FIFO) s->tx[s->tx_n++] = v;
               if (!s->tx_pending) { s->tx_pending = 1; timer_mod(s->tx_timer, now + CHAR_NS); }
               else if (!timer_pending(s->tx_timer)) timer_mod(s->tx_timer, now + CHAR_NS);
               break;
    case 0x12: s->ctl |= v;
               if (v & 0x002) { s->rx_wr = s->rx_rd = 0; s->tx_n = 0; s->tx_pending = 0; s->status = 0; sim_update_irq(s); }
               if ((v & 0x800) && s->tx_pending && !s->tx_n && !timer_pending(s->tx_timer)) {
                   s->status |= 0x08; s->tx_pending = 0; sim_update_irq(s); }
               break;
    case 0x14: s->ctl &= ~v; break;
    }
}

/* UEM (CBus dev 1) hook, called on every write of reg 0x08 with old/new values */
void uem_sim_reg08(SimUart *s, uint16_t old, uint16_t new) {
    if ((old & 0x08) && !(new & 0x08)) { s->card_on = 0; return; }           /* deactivate */
    if (!(new & 0x84) && (((new & ~old) & 0x08) || ((new & ~old) & 0x20))) {   /* cold / warm activation */
        s->card_on = 1; s->rx_wr = s->rx_rd = 0; s->status = 0;
        sim_card_reset(s->card);          /* the card model then sends 3B 02 14 50, ~2 ms later, paced */
    }
}
/* UEM reg 0x1F: bit 2 = card present (1). No UEM SIM interrupt, no timer expiry. */
```

Notes for the implementer:
- Deliver card bytes paced (>= one QEMU timer tick each): the RX latch rule (count > THR at arrival or THR write)
  relies on the NOS draining between arrivals for batches of 16; queued-all-at-once also works for the ATR (THR write
  re-latches) but not for 16-byte batches of long replies.
- The ATR must arrive after `0x52900424` has enabled row 8: true for both activation orders (it runs before the last
  reg 0x08 write); a ~2 ms delay after the trigger is safe.
- If the warm path is ever used without a prior deactivate, bit 0x20 is the trigger (it is cleared by the
  post-ATR reg 0x08 = 0x08 write).

## 4. Open / not checked
- Bits 0x400/0x200/0x010/0x001 of 0x812 (init 0x610, 1) and 0x0C150030/0x032 clock gating are not modelled; if the
  NOS turns out to gate the RX threshold interrupt on one of them, gate 0x10 on it [I].
- `0x52ab0050` / `0x52ab01e0` are ARM veneers (deferred calls); whether they queue or call directly does not change
  the hardware contract.
- After a successful ATR the L2 may send a PPS or SELECT at once; the L2's parsing of the ATR (TA1 absent -> default
  divider) was not followed further.
