# Nokia 6600 NOS: the SIM interface, as the NOS drives it (for an empty-slot mock)

Static RE of the descrambled NOS (`build/nos-descramble/nhl10.bin`, VA = 0x52800000 + offset), Ghidra decompiles in
`build/nos-descramble/gh/sim/s*.c` (`*.r.c` = literal pools resolved). Peripheral VA 0x58xxxxxx = phys 0x0Cxxxxxx.
[V] = read in the code, [I] = inferred. Source files named by the NOS's asserts: `SIM_SW_DCT4\SIM_HWDRIVER\HAL\Hw_sim_intrs.c`,
`SIM_SUBSYSTEM\sim_l2.c`.

## 0. Short answer

The SIM card side is split: the UPP holds a small SIM UART at 0x0C150800 (data, FIFO indices, status), the UEM
(power ASIC, CBus device 1) holds the card supply, the voltage select, the card I/O control register (UEM reg 0x08)
and **the ATR/work-waiting-time timer (UEM reg 0x14)**, whose expiry is a UEM interrupt. "No card" is decided by
**ATR timeouts**, not by a card-detect line: 4 activation attempts per round, each ending in a timeout message from the
driver, then the L2 deactivates, reports and retries after a 600-tick OS timer. That is the repeating register
sequence in the catch-all log, so **the NOS already takes the no-card path with our board as it is** [I, strong]: every
read of 0 means "no byte received", and the OS-timer guard (or the UEM timer, if it fires) ends each attempt. The
"empty slot" register model needed is small (section 4). Whether Symbian then shows "Insert SIM card" depends on the
SIM-server status that follows, which this note did not trace to the end (section 2c).

## 1. Register map

### 1a. UPP SIM UART, 16-bit registers [V accesses, I meanings]

| phys | access | NOS use |
|---|---|---|
| 0x0C150800 | R, W | **Interrupt status, write-1-to-clear.** ISR `0x52a08edc` reads it, writes the value back, loops while CTSI-B status 0x0C1500B8 bit 2 stays set. Bits handled by `0x52a08e78`: **0x01, 0x02, 0x20 = errors** (parity / overrun / framing [I]) -> message 0x0F to L2; **0x04 = TX FIFO needs data** -> `0x52a09104` writes up to 16 more bytes; **0x08 = TX finished** -> `0x52a09018` turns the line to receive and starts the work-waiting timer; **0x10 = RX threshold reached** -> HISR `0x52a08f10` drains RX. |
| 0x0C150802 | RMW | low 2 bits = clock/baud divider select (`0x529ec174`: `(r & 0xFFFC) | n`, n = 1/2/3 from the ATR's TA1 [I]; with a value 0x40/0x20/0x10/0x174 stored to RAM 0x800c14e0 = ETU length [I]). |
| 0x0C150806 | W, R | **Line/mode control.** Writes: 0x7C, 0xFC, 0x7E at init (`0x529ebf50`), 0x79 before a transmit (`0x5290073c`), 0x7E (UPP version < 0x82, our 0x80) or 0x0E after a transmit (`0x52a09018`). **Read: busy bits** - the NOS spins `while (r & 0x3A)` before each transmit (`0x5290073c`) and `while (r & 0x39)` after (`0x52a09018`, one-byte case). The catch-all answers the last write (0x7E/0x79 & 0x3A != 0): **a hang as soon as the NOS transmits an APDU** (not reached with no card). |
| 0x0C150808 | W | RX threshold = byte count - 1 (`0x529ec31c`; 1 at activation, n-1 before an expected reply). |
| 0x0C15080A | W | 0xFC at init (purpose unknown [I: mask/guard time]). |
| 0x0C15080C | R, W | **Data.** Write = TX byte (`0x529ec374`, FIFO up to 16). Read low byte = RX byte (`0x529ec364`, `0x52a08f10`). 0x7C written once at init [I: reset value]. |
| 0x0C15080E | R | **RX FIFO write index / received-byte counter.** RX empty when `0x80E == 0x810` (`0x529ec3a0`); the UEM-timer handler restarts the waiting time when 0x80E changed (`0x52900938`, "the card is still talking"). |
| 0x0C150810 | R | RX FIFO read index (see above). |
| 0x0C150812 | W | **Control set** (pair with 0x814). Init: 2, (10 ms), 1, 0x610. 0x800 = TX-done interrupt / direction bit set [I] (`0x529ec32c(1)`, `0x52a09104` after the last TX byte). Deactivate (`0x529ec0f0`): 0x812 = 2. |
| 0x0C150814 | W | **Control clear.** Activate (`0x529ec01c`): 0x814 = 1 (release card reset? [I]); deactivate: 0x814 = 1; 0x800 cleared for short transmits. |
| 0x0C150030 / 0x032 | W | set / clear pair for clocks: 0x200 = SIM UART clock (set in init/deactivate, clear in `0x529ec3dc`), 0x80 = SIM card clock stop/run (`0x529ec0c0`) [I]. |
| 0x0C15002C | W | card clock divider: 8, halved on fast system clocks (`0x529ec1dc`, values 9.72/16.8/9.6/19.2/16.2 MHz) [V code, I meaning]. |

### 1b. Interrupt [V]

The SIM UART interrupt is **row 8 of the NOS's second source table** (ROM 0x52afc1e0, copied to RAM 0x80003734;
rows `{?, status, disable, enable, bit}`): **status 0x0C1500B8 bit 2 (0x0004), disable = write 4 to 0x0C150008,
enable = write 4 to 0x0C15000A** (`0x5289c164(8)` / `0x5289c0fc(8)`; the driver also writes these directly). It is
not in the 0x0C150100/102/104 table. Registered with `0x5289cee4(1, 0x529005e9, 8)` (handler slot 1 of 13,
`0x529005e8`: reads the bytes for the poll-driven driver) and, for the FIFO driver, `0x52a08e79` sits in an
initialised-data record `{0x1d, 0x52a08e79}` at 0x52afcec8 [I: CPU intc source 29 or a CTSI-B dispatcher entry].
How 0x0C1500B8 reaches the CPU (FIQ vs IRQ, intc source) was not traced [I: same CTSI line as status 1..3 or the
FIQ]. The board does not model 0x0C1500B8/0x08/0x0A yet.

### 1c. UEM (CBus device 1) registers the SIM driver uses (NOS helpers: `0x529867c8(reg<<16|mask)` read, `0x529866ec(reg<<16|mask, val)` write) [V accesses, I meanings]

| UEM reg, mask | use |
|---|---|
| 0x08 / 0x01, 0x02, 0x40 | set to 1 at every activation (`0x529ebfa4`, `0x529ec01c`): card VCC / RST / I/O enable [I] |
| 0x08 / 0x04 | 0 at activation; **read by the UEM-timer interrupt** (`0x529005c0`): 1 -> "timer tick during reception" (`0x52900938`), 0 -> "waiting time expired" (`0x52900a5c`) [V] |
| 0x08 / 0x08, 0x20 | 1 at activation; 0x08 cleared at deactivation; reg 0x08 mask 0xFF = 0x8D / 0x8B / 0x08 / 0x00 while running/stopping the timer (`0x529008dc`, `0x52900a5c`) |
| 0x08 / 0x80 | 0 at activation |
| 0x0B / 0x10 | 1 = VSIM regulator on (activation), 0 = off (deactivate, `0x52900abc`) [I] |
| 0x0B / 0x08 | VSIM voltage select (`0x529ec22c`: 0 = first try, 1 = the other class; L2 RAM 0x800c0e50 = 1/2/3) [I 1.8 V / 3 V] |
| 0x14 / 0xFFFF | **SIM timer count**: 0xBB80 (48000 card clocks [I]) at activation = ATR timeout; 0xF999 chunks, 2000-clock units otherwise (`0x52900810`) |
| 0x15 / 0x40, 0x80, 0x100 | UEM interrupt acknowledge for the 3 SIM sources (write 1) [I] |
| 0x16 / 0x40, 0x80, 0x100 | UEM interrupt mask (1 = masked; unmasked by `0x52900424`) [I] |
| 0x1F / 0x0004 | read on the UEM 0x40 interrupt (`0x52900544`): 0 -> card removed (msg 0x0D), 1 -> card present (msg 0x0C) [V code, I meaning; the board answers 0x0800, bit 2 = 0] |

UEM SIM interrupts, registered by `0x52900424` via `0x529868b8(idx, handler, mask)` [V]:
idx 0 mask 0x40 -> `0x52900544` (card presence/removal, reads reg 0x1F bit 2); idx 1 mask 0x100 -> `0x529005a4`
(error, msg 0x0F); idx 2 mask 0x80 -> `0x529005c0` (**SIM timer**).

## 2. Empty-slot path

### 2a. Driver -> L2 messages [V]
Constant 8-byte messages posted by `0x52900d20`; byte 4 = id: 0x52abcebc = 0x0F (error), 0x52abcec4 = 0x07
(TX done), 0x52abcecc = **0x06 (waiting time expired, no answer)**, 0x52abced4 = 0x0C (card present), 0x52abcedc =
0x0D (card removed), 0x52abcee4 = 0x11 (timeout while receiving).

### 2b. Activation and retry (L2 task loop `0x528eecd8`, `sim_l2.c`) [V code, I exact mapping of results]
1. Deactivate + reinit: `0x529ec0f0` (VSIM off, UART clock, 0x812 = 2, 0x814 = 1), `0x52900424` (driver state 5,
   unmask UEM SIM irqs, register handlers, `0x529ebf50` UART init).
2. Activate, `0x528ef634`: OS timer 0xC3 = 4, then `0x529ebfa4`: 0x0C150808 = 1, UEM reg 0x14 = 0xBB80, reg 0x08
   bits 0x01/0x02/0x40/0x08 = 1, 0x80/0x04 = 0, reg 0x0B bit 0x10 = 1 (VSIM on); **OS timer 0xC3 = 0x1B8 ticks
   (ATR guard)**.
3. Wait `0x528efa38` for a message (ids 3..0x11, jump table at 0x528efac0; the 0xC3 timer expiry also arrives here).
4. Result 6 / 0x11 / 0x1E (no or bad ATR): attempt counter 0x800c0e3c++; while <= 3 go back to 1 (also switching
   voltage class via UEM 0x0B/0x08); after the 4th: `0x529ec0c0(0)` (card clock off), `0x528f0c0c` -> either
   `0x528f0b5c` + `0x529e48f0` (tell the upper layer the card is gone [I]) + OS timer 0xC4 = 600 ticks, or
   `0x528efc4c(0, 0x1F, ...)` (L2 indication 0x1F to the SIM server [I "no card / card fault"]); then deactivate and
   wait for message 1 (a new activation request), and the cycle repeats.

So **the hardware must show: no RX bytes (0x0C15080E == 0x0C150810, 0x0C150800 = 0) and an expiry**. The expiry can
come from either side: (a) the UEM SIM timer interrupt (UEM irq mask 0x80, with UEM reg 0x08 bit 2 reading 0) a
few ms after activation -> msg 0x06; or (b) the OS timer 0xC3 after 0x1B8 ticks, which needs no SIM hardware at all.
Our board does neither (a) nor delivers 0x0C1500B8, so (b) is what happens now [I]; the repeating catch-all
sequence (`0x529ebf60..8e` init, 0x812/0x814 toggles, 0x808 = 1) is exactly this loop.

### 2c. What the SIM server reports [I, not traced]
The L2 indication path is `0x528efc4c` (code-indexed jump table at 0x528efcc4, codes 8..0x32) into
`SIM_SERVER_DCT4\Srvsim*.c`. The Symbian-side status bytes seen (`05 06`, `46 24`, `47 24`, `05 27 05`) were not
mapped to "no SIM" here. Next step (cheap, dynamic): break on `0x528f0c0c` and on `0x528efc4c` with r1 = 0x1F in a
throw-away session to confirm the no-card branch is reached, then look at what the SIM server sends right after;
compare with a real 6600's "Insert SIM card" ISI status (6600-tsy-sim-replies.md).

## 3. Answering as a card (for later) [V locations, I protocol]
- ATR: after activation the poll-driven path reads bytes in the 0x0C1500B8-bit-2 handler `0x529005e8` (drain
  `0x0C15080C` while `0x80E != 0x810` into the buffer at RAM 0x800c13c4+4, `0x52900bb4` parses T0/TA1.. by
  index: byte 1 low nibble = historical count stored at 0x8000b312), then message to L2; TA1 selects the divider
  (`0x529ec174` -> 0x0C150802). The UEM timer keeps running; each tick checks 0x80E for new bytes.
- Commands: `0x52900688` (length, expected reply length <= 0x10E, direction) -> `0x5290073c`: 0x0C150806 = 0x79,
  wait 0x806 & 0x3A == 0, 0x808 = n-1, bytes written to 0x80C; TX status 0x04 refills, 0x08 = done -> receive.
- T=0 procedure bytes in the RX HISR `0x52a08f10`: first byte 0x60 = NULL (wait more); 0x6X / 0x9X = SW1 (status
  word, 2 bytes then done, L2 result 10); anything else = ACK/INS (data follows, result 11). Errors 0x01/0x02/0x20 in
  0x0C150800.
- A card model therefore needs: RX FIFO with the 0x80E/0x810 indices, status 0x10 at the threshold, 0x04/0x08 for TX,
  0x806 busy bits reading 0, the 0x0C1500B8 bit 2 interrupt (+ enable 0x0C15000A / disable 0x0C150008), and an ATR
  pushed a few ms after UEM reg 0x08 enables + 0x814 = 1.

## 4. Proposed empty-slot mock (board, pseudo-C) [I]

```c
/* SIM UART, 0x0C150800..0x0C150815 (16-bit). Empty slot: nothing ever arrives. */
static uint16_t sim_ctl;      /* 0x812 set / 0x814 clear */
static uint16_t sim_rx_wr, sim_rx_rd;   /* 0x80E / 0x810, equal = empty */

uint16_t sim_read(hwaddr a) {
    switch (a) {
    case 0x0c150800: return 0;               /* no RX, no TX request, no error */
    case 0x0c150806: return 0;               /* busy bits (0x3B) clear: never hang a transmit poll */
    case 0x0c15080c: return 0xff;            /* idle line */
    case 0x0c15080e: return sim_rx_wr;
    case 0x0c150810: return sim_rx_rd;
    case 0x0c150812: case 0x0c150814: return sim_ctl;
    default: return last_written(a);          /* 0x802, 0x808, 0x80A */
    }
}
void sim_write(hwaddr a, uint16_t v) {
    switch (a) {
    case 0x0c150800: /* W1C, nothing pending */ break;
    case 0x0c150812: sim_ctl |= v; break;
    case 0x0c150814: sim_ctl &= ~v; break;
    case 0x0c15080c: /* TX byte to no card: when a card model exists, raise status 0x08 after n ETU */ break;
    default: store(a, v);
    }
}
/* 0x0C1500B8 (status, bit 2 = SIM), 0x0C150008 = disable, 0x0C15000A = enable: model like the CTSI pairs
   (enables readable), level 0 for an empty slot. */

/* Optional, makes each attempt end in ~15 ms as on the phone instead of the 0x1B8-tick OS guard:
   UEM (CBus dev 1): on a write of reg 0x08 with bit 0x08 set while reg 0x0B bit 0x10 (VSIM) is 1, arm a timer of
   reg14 card clocks (0xBB80 / 3.25 MHz ~ 15 ms); on expiry, if UEM reg 0x16 bit 0x80 is 0 (unmasked), latch UEM
   irq bit 0x80 and raise the UEM interrupt line; UEM reg 0x08 bit 0x04 reads 0 (-> "waiting time expired", msg 6).
   Needs the UEM interrupt path to the CPU, which the board does not model yet [I]: skip it at first. */
/* UEM reg 0x1F bit 2 stays 0 (no card) - already so (0x0800). Do not raise UEM irq 0x40. */
```

Expected result: unchanged retry loop (4 attempts, 600-tick pause), but no hang risk on 0x806, and the NOS's SIM
server reaches its no-card state; verify with the breakpoints in 2c before blaming the SIM hardware for "Phone
start-up failed" (the cause may be the security-server reply 02 63 16 63 or a missing TSY mapping rather than the slot).
