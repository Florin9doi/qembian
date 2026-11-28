# Nokia 6600 NOS start-up self-tests: what a mock must answer

Static RE of the descrambled NOS (`build/nos-descramble/nhl10.bin`, VA = 0x52800000 + offset), Ghidra headless
(`tools/ghidra/rawdec.sh`). Goal: the start-up self-tests that end in `SELFTEST_FAIL:FATAL` on `-M nokia6600,nos=real`
pass on our board. Addresses below are physical (VA 0x58xxxxxx = phys 0x0Cxxxxxx). Marks: [V] read in the code,
[I] inferred.

## Helpers the tests use

| NOS function | What it does |
|---|---|
| 0x529867c8(a) | UEM CBus read, a = (reg << 16) \| mask: reads CBus device 1, register `reg`, returns `(value & mask) >> ctz(mask)` (the field, shifted down) [V] |
| 0x529866ec(a, v) | UEM CBus write of the field: read-modify-write of the whole register (reads it with mask 0xFFFF first unless the register is write-only) [V] |
| 0x52986880(b) | = 0x529866ec(0x0C0020, b): UEM reg 0x0C bit 5 [V] |
| 0x5298dba0(pin, b) | GPIO output. Pin descriptor table 0x52ACA718, 0x24 bytes per pin [V] |
| 0x5298dbe8(pin) | GPIO input: returns `(IN & mask) == mask` [V] |
| 0x52a7e5c0 / 0x52a7e678 | Save and set per-pin enable / function-select bits at 0x0C14F01A/1C and 0x0C14F000..06 (plain registers, restored at the end; a mock can treat them as RAM) [V tables; meaning I] |
| 0x52a7e6ec(out, in) | Loop check: out=1, wait 50, in must read 1; out=0, wait 50, in must read 0. Returns 1 when both hold [V] |
| 0x52aaff58(50) | Delay before each read (calls 0x5288a164). A mock answers at once, so the length does not matter [V call, unit I] |

GPIO descriptor (pins 0-15 = bank A, 16-19 = bank B) [V]:

| Bank | SET (write mask = drive 1) | CLR (write mask = drive 0) | IN (read) | pin n mask |
|---|---|---|---|---|
| A (pins 0-15) | 0x0C150202 | 0x0C150204 | 0x0C15020A | 1 << n |
| B (pins 16-19) | 0x0C150206 | 0x0C150208 | 0x0C15020C | 1 << (n-16) |

(Other read modes of 0x5298de3c use 0x0C15020E/10 and 0x0C150212/14; the tests use only IN.)

## Result codes

The loop tests wrap a worker [V]: worker 0 -> result **0** (pass); 2 -> **6** (the loop never closed: the input did
not follow the output); 3 -> **5** (the loop could not be opened: the input still follows with the enable off, a
short); anything else -> 1. The boolean tests (0, 10) store **1** for failure [V]. 3 = not run (runner).

## Per test

| # | Test | Worker | Drives | Reads | Pass condition |
|---|---|---|---|---|---|
| 0 | ST_UPP_REGISTER_VER_TEST | 0x52a7e43c | - | halfword 0x0C14B000 (0x52a09174(0)) | `(v >> 4) & 0xF == 8` [V] |
| 4 | ST_EAR_DATA_LOOP_TEST | 0x52a7dc14 | GPIO 0 (A bit 0) | GPIO 1 (A bit 1) | with UEM 0x0A bit 3 = 1 the loop closes; with it 0 the loop is open [V] |
| 5 | ST_TX_IDP_LOOP_TEST | 0x52a7e2cc | GPIO 2 (A bit 2) | GPIO 3 (A bit 3) | with UEM 0x24 bit 10 = 1 the loop closes (no open check) [V] |
| 7 | ST_SIM_CLK_LOOP_TEST | 0x52a7df10 | GPIO 16 (B bit 0), GPIO 18 = 1 | GPIO 17 (B bit 1) | closes with UEM 0x0C bit 5 = 1, open with it 0 [V] |
| 8 | ST_SIM_IO_CTRL_LOOP_TEST | 0x52a7e094 | GPIO 16, UEM 0x0C bit 5 = 1 | GPIO 17 | closes with GPIO 18 = 1, open with GPIO 18 = 0 [V] |
| 9 | ST_MBUS_RX_TX_LOOP_TEST | 0x52a7de50 | 0x0C15021E bit 7 | 0x0C15021E bit 6 | write 0x80 -> bit 6 reads 1; write 0 -> bit 6 reads 0 [V] |
| 10 | ST_BACKUP_BATT_TEST | 0x52a7e4e4 | - | UEM 0x1F bit 5, bit 11 | bit 11 == 1 and bit 5 == 0 [V] |

Details:

- **0 UPP version.** Bits 7:4 of 0x0C14B000 must be 8; our board answers 0. Other users of the same register:
  0x52964974 stores it and branches `> 0x107F` / `< 0x82` / else (3 settings sets: DSP-related values 2/5/0x200,
  0/3/0x100, 1/5/0x200); 0x52989698 sets a flag when it is exactly 0x1120 (optional, not required) [V]. The real
  6600 value is unknown [I]; candidates that pass: 0x0080/0x0081 (branch `< 0x82`), 0x0082..0x008F (middle branch),
  0x1080..0x108F (branch `> 0x107F`). Pick one and watch what the DSP path does with it.
- **4 Ear data.** Saves and clears UEM 0x17 bits 12-13 (0x173000) and bits 10-11 (0x170C00), sets 0x0A bit 3,
  loop 0 -> 1 must close; clears 0x0A bit 3, loop must be open (else result 5). Restores everything [V].
- **5 TX IDP.** Sets UEM 0x24 bit 10, loop 2 -> 3 must close, clears the bit [V].
- **7 SIM clock.** Clears UEM 0x08 bit 3 (0x080008) for the test, GPIO 18 = 1, UEM 0x0C bit 5 = 1: loop 16 -> 17
  must close; UEM 0x0C bit 5 = 0: loop must be open [V].
- **8 SIM I/O control.** Same set-up, UEM 0x0C bit 5 = 1 throughout: loop 16 -> 17 closes with GPIO 18 = 1, is open
  after GPIO 18 = 0 (an always-closed loop gives result 6 here, not 5) [V].
- **9 MBUS.** Clears function select 0x0C14F006 bit 4 (pin 0x12 of the e678 table), clears 0x0C150200 bit 0,
  0x0C15021C = 0x200, 0x0C15021E = 0x80, wait, bit 6 must be 1; 0x0C15021E = 0, wait, bit 6 must be 0. Restores
  0x0C15021E (old & 0x80), 0x0C15021C (old & 0x202), 0x0C150200 [V]. Meaning: bit 7 = MBUS TX drive, bit 6 = RX line
  read-back [I].
- **10 Backup battery.** Fails when bit 11 != 1, or both bits are 1. Meaning: bit 11 = backup battery present/OK,
  bit 5 = fault/low [I].
- 1 ST_UEM_CBUS_IF_TEST (passes today): writes 0xAAA0 to UEM 0x16 and reads it back with 0x52ab0180(1, 0x16, 15) [V].

## Proposed mock (src/qemu-ngage/hw/arm/ngage.c)

```c
/* H-nos-selftest-loops: the 6600 NOS's start-up loop tests (docs/research/6600-nos-selftests.md) */
static uint16_t gpio_latch[2];                          /* bank A, bank B output latches */

/* writes, in ngage_unknown_write (size 2) */
case 0x0c150202: gpio_latch[0] |= val;  break;          /* SET A */
case 0x0c150204: gpio_latch[0] &= ~val; break;          /* CLR A */
case 0x0c150206: gpio_latch[1] |= val;  break;          /* SET B */
case 0x0c150208: gpio_latch[1] &= ~val; break;          /* CLR B */

/* reads, in ngage_unknown_read: start from what the board answers today, add the loop-backs */
static uint16_t uem(unsigned reg) { return cbus.regs[1 << 5 | reg]; }   /* CBus register file, device 1 */
case 0x0c15020a:
    v &= ~0x000a;
    if ((gpio_latch[0] & 1) && (uem(0x0a) & 0x0008)) v |= 0x0002;       /* ear data:  GPIO 0 -> 1 */
    if ((gpio_latch[0] & 4) && (uem(0x24) & 0x0400)) v |= 0x0008;       /* TX IDP:    GPIO 2 -> 3 */
    break;
case 0x0c15020c:
    v &= ~0x0002;
    if ((gpio_latch[1] & 1) && (gpio_latch[1] & 4) && (uem(0x0c) & 0x0020))
        v |= 0x0002;                                                    /* SIM clk/io: GPIO 16 -> 17 */
    break;
case 0x0c15021e:                                                        /* MBUS: RX follows TX */
    v = (v & ~0x40) | ((v & 0x80) ? 0x40 : 0);
    break;
case 0x0c14b000:
    v = 0x0080;   /* UPP version, bits 7:4 = 8; exact value [I], see test 0 */
    break;

/* CBus read of device 1 reg 0x1F (in ngage_cbus_write's read path) */
if (r == (1 << 5 | 0x1f)) v = (v | 0x0800) & ~0x0020;                  /* backup battery OK */
```

Notes for the implementer:
- Keep the loop-backs conditional on the enable (UEM bit or GPIO 18): tests 4 and 7 return 5 for an always-closed loop,
  test 8 returns 6 [V].
- The CBus write is read-modify-write, so the register file must keep the written bits of 0x0A, 0x0C, 0x24 (it does);
  forcing reg 0x1F bits on read is safe for the RMW (it only writes back what it read) [I].
- Other NOS code may read 0x0C15020A/C as inputs (hook, SIM detect, ...): only the four loop bits are touched [I].
- Regression test: one test per loop that drives the registers as the NOS does and checks pass and open cases
  (named after this bug, `selftest_fail_fatal`).
