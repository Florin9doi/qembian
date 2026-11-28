/*
 * n95-cmt: a probe machine for the N95 8GB modem (RAP3G, ARM1136) firmware (docs/research/n95-cmt-emulation.md).
 *
 * The first step of running the modem CPU's own software (MCUSW) instead of reply tables: an ARM1136 with
 * the MCUSW image (its 1 KB header + code, linked at 0xf0100000) in ROM, and everything else backed by a
 * "learning" memory that keeps what is written (reads of unwritten bytes give 0) and logs each distinct
 * (pc, address, size, direction) once. What the firmware touches, and where it then spins, tells which
 * hardware it needs. Known regions are declared in a map file instead of being learned:
 *
 *   ram  BASE SIZE [name]       plain RAM (fast, not logged)
 *   rom  BASE FILE [name]       a file in ROM
 *   onenand BASE MFR DEV VER FILE  Samsung OneNAND (syborg_cmt_onenand.h: 2 KB pages, DDP by DEV bit 3, density
 *                               16 MB << DEV[7:4]); FILE = the main area from offset 0 ("-" = erased); commands
 *                               logged (the N8's boot flash at 0)
 *   isilink CHARDEV|- [MEDIA]   (MEDIA: byte 0 of every message from the phone, default 0x15 = the SOS media)
 *                               ISI between the phone (syborg-modem link mode on CHARDEV: u16 LE length + PhoNet
 *                               message) and a partner OS under the "start" host: from the phone, queued and handed
 *                               over by the host program (HOST_RX length, isa_dispatcher +0x34 allocates an
 *                               ISA block, HOST_RXCOPY fills it, isa_dispatcher +0x30 = the SOS
 *                               media's receive takes it); to the phone, sos slot
 *                               0x14; both logged as "ISI APE->CMT / CMT->APE" (tools/cmt/isirecord.py)
 *   isihold                     phone messages wait until the partner OS sent MTC_STATE_INFO_IND (raw ones do not)
 *   pcport CHARDEV              a PC on USB PhoNet (device 0x10): u16 LE length + USB PhoNet frame (media 0x1b, length
 *                               big-endian) both ways; messages to device 0x10 go there instead of to the APE
 *                               (needs an "ssi" line before it; docs/research/n95-cmt-pc-port.md)
 *   isisend [raw] HEX...        a message for the partner OS as if from the phone, queued at start (needs isilink;
 *                               raw: byte 0 as given, not the isilink media)
 *   swirq BASE FIRST            interrupt bits: a write to +4 raises line FIRST + b for every bit b set, +8 lowers
 *                               it, +0 reads the bits (the N8's 0x20040280: ISASW raises its "fiqueue" software
 *                               interrupts 0x20/0x21 with bits 14/15; the N95's DSP doorbell/clear pair)
 *   hwconf ID WORD...           a hw_conf record the host adds before starting the partner OS (after record 0x0b)
 *   section VA PA SIZE          a mapping in the host page table that "start" builds (1 MB sections when all three
 *                               are MB-aligned, else 4 KB pages)
 *   start TTBR ENTRY SP R0 R1 R2 R3  start a partner OS as its host would (the N8's ISASW under Symbian): at
 *                               reset the CPU runs the host program at 0x1fd00000 (tools/cmt/n8host.S, loaded with
 *                               "load"): its HOST_INIT stub writes the "section" page table at TTBR, the
 *                               sos_dispatcher table (31 stubs) and hw_conf record 0x0b (in the list at R2); the
 *                               program turns the MMU on, calls ENTRY with SP and R0-R3, then runs the partner
 *                               OS's scheduler and its bound interrupt handlers (docs/research/n8-sos-dispatcher.md)
 *   sp VALUE                    the stack pointer at reset (what the previous boot stage leaves; the N8's loader
 *                               calls a function before it sets its own stacks)
 *   load BASE FILE              copy FILE into RAM declared before (a stage a boot ROM leaves in RAM: the N8's
 *                               loader RAP3NAND at 0x10010000); "loadopt BASE FILE" (probe.py): the same when FILE
 *                               exists, else nothing (per-phone state made by a tool: the N8/Belle PMM drive)
 *   keepsync BASE SIZE FILE     (probe.py, for a "keep" line with --state) BASE..BASE+SIZE written to FILE when
 *                               the partner OS takes the phone's MTC_POWER_OFF_REQ (ISI 15 03 from isilink): the
 *                               copy the phone's flash keeps (its PMM handler stops syncing as Symbian shuts down);
 *                               serve_link saves it at the power off instead of the memory as ISASW left it
 *   mirror WINDOW               repeat the previous ram region up to BASE + WINDOW (address aliasing, as an
 *                               SDRAM controller decodes too few address lines: size probes depend on it)
 *   bootrom-io ADDR             the boot-ROM stubs' host window at ADDR (inside a ROM page the firmware maps) instead
 *                               of 0xfffff000 (before the bootrom lines)
 *   val  ADDR VALUE             reads of ADDR (32 bit) always give VALUE; writes are logged and dropped
 *   valpc ADDR VALUE LO HI      reads of ADDR by code at PC LO..HI-1 give VALUE instead (one boot stage sees another
 *                               chip: the Belle phones' ADA takes the N8's non-secure path, their NLoader its v2.1)
 *   orbits ADDR MASK            reads of ADDR (32 bit) give what was written with MASK set (ready/lock bits)
 *   latch ADDR BIT SET CLR MASK  bit BIT of ADDR reads as a latch that a write with MASK to SET turns on and
 *                               to CLR turns off (enable/disable register pairs with a status bit; starts on)
 *   setclr SET CLR              a 32-bit output latch (GenIO-style pin outputs): a write to SET turns on the bits
 *                               written as 1, a write to CLR turns them off; SET reads back the latch
 *   loop ADDR BIT TERM...       board wiring between outputs and an input (the start-up self-tests' loopbacks):
 *                               bit BIT of ADDR (32 bit) reads 1 while every TERM holds, 0 otherwise; several
 *                               lines for one ADDR/BIT are OR-ed. TERM = m:ADDR:MASK[=VALUE] (a memory word, as
 *                               last written or latched) or r:REG:MASK[=VALUE] (Retu register); without =VALUE
 *                               every MASK bit must be set
 *   counter ADDR HZ             reads of ADDR (32 bit) give the virtual time in ticks of HZ (free-running timer)
 *   hwsem BASE SIZE [free]      32-bit hardware semaphores (free: all free at reset, else taken until written): a read returns 1 and takes it when free, 0 when
 *                               taken; any write frees it (MCUSW: 1 at start-up, 0xffffffff on release)
 *   stream BASE SIZE            every write in the range, in order, to LOG.stream ("offset size value"):
 *                               trace ports (the XTI at 0x401ef000)
 *   quiet BASE SIZE             learning memory, but not logged (stacks, heaps once known)
 *   bootrom ENTRY [ENTRY...]    the on-chip boot ROM, high-level: a Thumb stub at each ENTRY (odd address) hands
 *                               r0-r3 and its own address to C. 0xffff1209 is the security service: r0
 *                               points to a 16-byte service id whose u16 at +0xe is the function (0x14 =
 *                               authenticate image: answered 1 = OK); other entries are logged, answered 0
 *   usbrom CHR FILE [ASIC]      the N8's boot ROM for a USB flash (syborg_cmt_usbrom.h): the ROM program FILE
 *                               (tools/cmt/n8usbrom.S) at 0xfffd1000, its host stubs, the PC's endpoint-0 control
 *                               transfers on chardev CHR; the CPU starts in it (docs/research/n8-usb-flash.md)
 *   bootrom-pa ENTRY            the boot ROM's secure-call gate (MCUSW FUN_f049c540, MMU off): an ARM stub at
 *                               ENTRY (even) hands r4 (physical pointer to the 16-byte service id), r5
 *                               (physical pointer to the arguments {a1, a2, a3}) and sp to C, then returns as
 *                               the ROM does: r0 = result, r4 = 1 (done), pop the resume address, bx to it
 *   pflash BASE SIZE ID0 ID1    Intel-command-set NOR (QEMU pflash_cfi01, 16-bit bus, 128 KB blocks) at BASE,
 *                               contents from -drive if=pflash (index 0), device ids ID0/ID1
 *   tocboot ROOT CODE           the boot ROM's choice of NOLO, at every reset (after a pflash line): the root TOC at
 *                               NOR offset ROOT, its "TOC" entry lists the sub-TOCs (i32 offsets from that entry's
 *                               data, -1 ends); the first sub-TOC whose first entry is "SWBL" wins (as NOLO's own
 *                               FUN_080a089c picks it), and the CPU starts at its "NOLO" entry + CODE. Two software
 *                               banks: a flash writes the free one and erases the old sub-TOC, so after it NOLO comes
 *                               from the other bank. No valid sub-TOC: the CPU stays halted (a dead modem; the real
 *                               ROM would wait for a serial boot) [I: the ROM's order and checks]
 *   otp-rkh HEX                 the root key hash fused in OTP (16 bytes; model.toml [modem_cpu] root_key_hash): the
 *                               boot ROM stand-in checks the signature chain (tools/cmt/bb5sign.py has the same
 *                               rules): tocboot takes a bank only when its KEYS hash to the RKH, KEYS' self-signature
 *                               and NOLO verify; the ROM's and the secure gate's "authenticate image" (function
 *                               0x14) verify the image with that bank's KEYS. Without the line everything passes
 *   product-code TEXT           the phone's product code (model.toml [modem_cpu] product_code), for 6F/84 below
 *   cbus BASE                   the CBUS controller (serial bus to the power chips: Retu = device 1): +0x04
 *                               enable, +0x08 busy (0), +0x18 read command (dev << 6 | reg | 0x20), +0x1c
 *                               write command (dev << 6 | reg), +0x20 data, +0x2c bit count; each transfer
 *                               logged as "CBUS R/W dev reg value"
 *   cbusreg DEV REG VALUE       a CBUS device register's value at reset
 *   retuirq LINE HZ             Retu interrupts (hw_retu.c): reg 0x01 status (write 1 to clear), reg 0x02 mask (1 = masked);
 *                               intc LINE while status & ~mask; the SIM timer: card power on (reg 0x1c bit 3) with
 *                               reg 0x1d = N starts it, N ticks at HZ later status bit 0x0400 (event 5, "SIM timer
 *                               expired"); reg 0x1c = 0 stops it (docs/research/n95-cmt-sim-interface.md)
 *   retortc                     Retu's real-time clock, running with the virtual clock: reg 0x03 = days << 8 | seconds,
 *                               reg 0x04 = hours << 8 | minutes (writes set it) [I: layout as the Linux retu-rtc driver]
 *   retuadc CH VALUE            Retu's ADC: a read of Retu reg 0x08 gives its channel bits [14:10] (as last
 *                               written) | the 10-bit value of that channel
 *   intc BASE [nolock]          the interrupt controller (hw_irq_1.c): +0x04 on, +0x0c enable n, +0x10 disable n
 *                               (0xffffffff: all), +0x20 select n, +0x24 its config, +0x2c its pending flag,
 *                               +0x08 read: the lowest pending enabled n, -1 none (a status read: the idle code
 *                               polls it too; lines are levels, each source clears its own);
 *                               +0x88 lock (nests), +0x8c one level / +0x90 = value (end of critical section / of interrupt): no IRQ
 *                               reaches the CPU while locked (nolock: it does; the N8's partner OS, whose host
 *                               masks with the CPU's I bit); drives the CPU's IRQ line
 *   oneshot BASE HZ IRQ [ACK MASK] a count-down timer (ACK: a write with MASK bits at BASE + ACK lowers IRQ) (the OS timer, hal_timer.c's): +0x28 write N starts counting
 *                               down N ticks at HZ, read gives the count (signed: it goes on below zero); +0x48
 *                               write D adds D (signed) to the count; +0x68 (write pending) reads 0; reaching 0
 *                               raises IRQ (a level, cleared by the next +0x28 or +0x48 write)
 *   ssi CHARDEV|-               the SSI to the APE with a built-in APE peer (docs/research/n95-cmt-ssi-protocol.md):
 *                               SSR 0x20024600 / SST 0x20024700 (control words on channel 0: SST +0x80 out,
 *                               SSR +0x80 in with interrupt 0x3c), the GDMA at 0x20040780 (channel 3 data:
 *                               request 0x42 into the modem, 0x4a out, done interrupt = the DMA channel); the
 *                               peer brings the link up (wake test) and carries ISI messages to/from CHARDEV
 *                               (u16 LE length + PhoNet message, as syborg-modem's link); "-" = log only
 *   ssisend HEX...              the APE peer queues this PhoNet message (hex bytes) for the modem at start (tests
 *                               without a phone; needs an "ssi" line before it)
 *   ssisendat MS HEX...         the same at virtual time MS
 *   dsp [answer] [running] [sdram=BASE] [m2d=ADDR] [d2m=ADDR]  (running: started at reset, as the N8's loader
 *                               starts its DSP, "boot done" repeated until answered; sdram: the base the DSP's
 *                               buffer offsets are in, default the N95's 0x08000000; m2d/d2m: the mailbox rings,
 *                               default the N95's 0x30003800/0x30003c00; fmt=n8: long messages as flags 0x16, the
 *                               buffer's DSP address in word 0 and (big-endian) before the frame; the doorbell's bits 14/15
 *                               raise the MCU's own lines 0x20/0x21)
 *   dsp                         a fake modem DSP on the MCU-DSP interface (docs/research/n95-cmt-mdi-protocol.md):
 *                               starts on 0x20032d18 = 1, boot handshake on interrupt 0x17, mailbox rings in pdram0
 *                               (0x30003800 MCU->DSP, 0x30003c00 DSP->MCU), doorbell 0x20040284, interrupt clear
 *                               0x20040288 (lines 0x12..0x17 = bits 0..5), DSP->MCU buffers in mdi0 (0x08140000);
 *                               announces PhoNet device 0x7c (media 0x12, resource 0xDA) and logs what it gets;
 *                               "dsp answer" also replies to every request with id + 1 and status 0 [I: experiment
 *                               only; the MCU rejects those replies with f0 01 <id>]
 *   dspreply RES ID RID [echo=N] [HEX...] [len=N]  the fake DSP answers a request RES/ID (long or inline) with message RID (same resource, transaction
 *                               echoed, objects swapped) and data HEX: the DSP's replies the MCU waits for, one line
 *                               per message, each with its evidence in the map (an unlisted request gets no answer)
 *   i2c BASE IRQ                an I2C controller, TI OMAP2 layout (hal_i2c_rap.c): IE +0x04, STAT +0x08 (write 1
 *                               to clear: AL 0, NACK 1, ARDY 2, RRDY 3, XRDY 4), SYSS +0x10 (reset done), CNT +0x18,
 *                               DATA +0x1c (16 bits: two bytes per access, low first; one when one is left
 *                               [V: hal_i2c_rap.c XRDY handler FUN_f01baa1a]), SYSC +0x20, CON +0x24 (STT 0, STP 1, TRX 9, MST
 *                               10, EN 15), SA +0x2c; interrupt IRQ while STAT & IE; REV +0x00 = 0x36
 *   i2cdev BUS ADDR [REG=VAL...] a register-file slave (first byte written = register, then auto-increment) at ADDR
 *                               on the BUS-th "i2c" line (0 = first), registers 0 unless given; other addresses
 *                               NACK (logged)
 *   pokev MS VADDR VALUE SIZE   at virtual time MS, write VALUE (SIZE 1/2/4 bytes) at the guest VIRTUAL address VADDR
 *                               through the CPU's current mapping (workarounds: state the firmware would reach
 *                               by a path not emulated yet; each use documented in the map)
 *   sham BASE                   the SHA-1/MD5 hash accelerator (syborg_cmt_sham.h: digest +0x00, byte count +0x14,
 *                               control +0x18, data +0x1c..+0x58); the PRNG seeding hashes with it
 *   dev  TYPE BASE              a QEMU sysbus device (its MMIO region 0) at BASE, e.g. "dev l2x0 0x50000000"
 *
 * -M n95-cmt[,image=FILE],map=FILE,log=FILE[,entry=ADDR][,midr=0x4107b366]
 * image= puts MCUSW alone at 0xf0100000; without it, the map's "rom" lines give the flash (NOLO runs).
 * Exact PCs in the log need -accel tcg,one-insn-per-tb=on (otherwise a chained TB leaves regs[15] stale), but
 * one instruction per TB also defeats the SCTLR prefetch (patch 0011): MCUSW then faults when it enables its MMU.
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/core/boards.h"
#include "hw/core/loader.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/block/flash.h"
#include "system/blockdev.h"
#include "system/block-backend.h"
#include "chardev/char-fe.h"
#include "system/address-spaces.h"
#include "hw/arm/machines-qom.h"
#include "system/address-spaces.h"
#include "system/system.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "target/arm/cpu-qom.h"
#include "target/arm/cpu.h"
#include "hw/core/cpu.h"
#include "qemu/timer.h"
#include "qemu/host-utils.h"
#include "exec/cpu-common.h"
#include "qom/object.h"
#include "syborg_cmt_sham.h"
#include "syborg_cmt_onenand.h"

static CmtOneNand *onen_last;           /* map "onenand-save": the last "onenand" */
static char *onen_save_file;
static void onen_save(Notifier *n, void *data)
{
    g_autofree char *sp = g_strdup_printf("%s.spare", onen_save_file);
    if (!g_file_set_contents(onen_save_file, (const char *)onen_last->main, onen_last->size, NULL) ||
        !g_file_set_contents(sp, (const char *)onen_last->spare, onen_last->size / 32, NULL)) {
        error_report("n95-cmt: onenand-save %s failed", onen_save_file);
    }
}

#define CMT_IMAGE_BASE  0xf0100000u
#define CMT_ENTRY       0xf01003d0u     /* header +0x148 / +0x1c: 0x3d0 */
#define CMT_MIDR        0x4107b366u     /* ARM1136 r0p6, as the N95's flashing log reports the RAPIDO CPU */
#define LOG_CAP         400000

static char *cmt_image, *cmt_map, *cmt_log;
static uint64_t cmt_entry = CMT_ENTRY, cmt_midr = CMT_MIDR;
static struct { bool on; uint64_t base; uint32_t root, code; MemoryRegion *mr; int64_t sub; } tocboot; /* "tocboot" */
static struct { bool on; uint8_t rkh[16]; } otp;                            /* map "otp-rkh" */
static uint32_t cmt_auth_image(uint32_t addr, const char **why);
/* map "usbrom": the N8's boot ROM for a USB flash (syborg_cmt_usbrom.h) */
static bool usbrom_call(uint32_t *entry, uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3, uint32_t *ret);
static void usbrom_install(MemoryRegion *sysmem, const char *chr, const char *file, const char *asic, int line);
static uint32_t cmt_ms_info(const uint8_t *req, uint32_t n, uint8_t *ans);
static char product_code[17];                                               /* map "product-code" */
static uint32_t cmt_sp;                 /* map "sp": the stack pointer the previous boot stage leaves (0 = none) */
/* map "section" / "start": a partner OS started by its host (the N8's ISASW, docs/research/n8-cmt-emulation.md) */
typedef struct { uint32_t va, pa, size; } CmtSection;
static GArray *cmt_sections;
static struct { bool on; uint32_t ttbr, entry, sp, r[4]; } cmt_start;
#define KEEPSYNC_N 4
static struct { uint32_t base, size; char *file; } keepsync[KEEPSYNC_N];       /* map "keepsync" */
static int keepsync_n;
static void keepsync_write(void);
#define HOST_RETURN     0xfffd9001u     /* stubs the host program (tools/cmt/n8host.S) calls */
#define HOST_INIT       0xfffd9041u
#define HOST_IRQ        0xfffd9081u
#define HOST_FAULT      0xfffd90c1u
#define HOST_SOS        0xfffda001u     /* sos_dispatcher slot k: HOST_SOS + 0x40 * k (31 slots, 0x00..0x78) */
#define HOST_SOS_N      31
#define HOST_BIN        0x1fd00000u     /* the host program (build/n8-cmt/n8host.bin) */
#define HOST_VECTORS    0x1fd00400u     /* its vector table (.org 0x400), copied to 0xffff0000 */
#define HOST_SOS_TABLE  0x1fe00000u     /* the sos_dispatcher table (hw_conf record 0x0b +8) */
#define HOST_ISAPTR     0x1fe00100u     /* where ISASW puts its isa_dispatcher pointer (record 0x0b +0xc) */
#define HOST_PARAMS     0x1fe00200u     /* r0, r1, r2, r3, entry, sp, ttbr for the host program */
static uint32_t host_isr[512], host_gpio[64], host_dma_used, host_calls[HOST_SOS_N];
static GArray *host_records;            /* map "hwconf ID WORD...": records the host adds (u32 id, n, words...) */
#define HOST_RX         0xfffd9101u     /* stub: the length of the next message from the phone, 0 = none */
#define HOST_RXCOPY     0xfffd9141u     /* stub: copy that message to r0 (an ISA block from isa +0x34) and drop it */
#define HOST_RX_LINE    511             /* wakes the host when a message from the phone arrives (no ISA handler) */
#define ISIL_Q          64
#define ISIL_MAX        4096
/* map "isilink CHARDEV": ISI between the phone (syborg-modem link mode: u16 LE length + PhoNet message) and the
   partner OS: phone -> isa_dispatcher +0x1c (the host program), ISA -> sos slot 0x14 */
static struct {
    CharFrontend chr;
    bool present, connected;
    uint8_t rx[2 + ISIL_MAX];
    uint32_t rxlen;
    uint8_t q[ISIL_Q][ISIL_MAX];
    uint32_t qlen[ISIL_Q], head, count;
    bool qraw[ISIL_Q];                              /* keep byte 0 (router-internal media control, "isisend raw") */
    bool hold, up;                                  /* map "isihold": phone messages wait until the partner OS is up */
    uint64_t in, out, dropped;
    uint8_t media;
} isil;

typedef struct { uint32_t addr, value; } CmtVal;
typedef struct { uint32_t addr, value, lo, hi; } CmtValPc;
typedef struct { uint32_t addr, bit, set, clr, mask; bool on; } CmtLatch;
typedef struct { bool retu; uint32_t a, mask, value; } CmtTerm;
typedef struct { uint32_t addr, bit; unsigned n; CmtTerm t[8]; } CmtLoop;
static uint16_t cbus_regs[8][32];

static struct {
    ARMCPU *cpu;
    FILE *log;
    unsigned lines;
    GHashTable *pages;      /* page number -> uint8_t[4096] */
    GHashTable *seen;       /* (pc, addr, size, dir) key -> 1 */
    GHashTable *vals;       /* addr -> CmtVal* */
    GArray *valpcs;         /* map "valpc": CmtValPc */
    GHashTable *orbits;     /* addr -> CmtVal* (value = mask) */
    GHashTable *counters;   /* addr -> CmtVal* (value = Hz) */
    GArray *latches;        /* CmtLatch */
    GArray *setclr;         /* pairs of (set, clr) addresses */
    GArray *loops;          /* CmtLoop */
    GArray *quiet;          /* pairs of (base, end) */
    GArray *stream;         /* pairs of (base, end) */
    GArray *hwsem;          /* pairs of (base, end) */
    FILE *slog;
} cmt;

static uint32_t cmt_pc(void)
{
    if (!current_cpu) {
        return 0;
    }
    CPUARMState *env = cpu_env(current_cpu);
    return env->regs[15] | (env->thumb ? 1 : 0);
}

static bool cmt_is_quiet(uint64_t a)
{
    for (guint i = 0; i < cmt.quiet->len; i += 2) {
        if (a >= g_array_index(cmt.quiet, uint64_t, i) && a < g_array_index(cmt.quiet, uint64_t, i + 1)) {
            return true;
        }
    }
    return false;
}

static void cmt_note(char dir, uint64_t addr, unsigned size, uint64_t value)
{
    if (!cmt.log || cmt.lines >= LOG_CAP || cmt_is_quiet(addr)) {
        return;
    }
    uint32_t pc = cmt_pc();
    /* key: pc (32) ^ addr (32) ^ size/dir: a 64-bit hash key in a string is simplest and exact */
    char key[48];
    snprintf(key, sizeof key, "%08x:%08" PRIx64 ":%u%c", pc, addr, size, dir);
    if (g_hash_table_contains(cmt.seen, key)) {
        return;
    }
    g_hash_table_add(cmt.seen, g_strdup(key));
    fprintf(cmt.log, "%c pc=%08x a=%08" PRIx64 " s=%u v=%08" PRIx64 "\n", dir, pc, addr, size, value);
    if (++cmt.lines == LOG_CAP) {
        fprintf(cmt.log, "# log cap reached\n");
    }
    fflush(cmt.log);
}

static bool cmt_in(GArray *ranges, uint64_t a)
{
    for (guint i = 0; ranges && i < ranges->len; i += 2) {
        if (a >= g_array_index(ranges, uint64_t, i) && a < g_array_index(ranges, uint64_t, i + 1)) {
            return true;
        }
    }
    return false;
}

static uint8_t *cmt_page(uint64_t addr, bool create)
{
    gpointer k = GUINT_TO_POINTER((guint)(addr >> 12));
    uint8_t *p = g_hash_table_lookup(cmt.pages, k);
    if (!p && create) {
        p = g_malloc0(4096);
        g_hash_table_insert(cmt.pages, k, p);
    }
    return p;
}

static uint64_t wake_read(uint32_t addr, uint64_t v);
static bool wake_write(uint32_t addr, uint32_t v);

static uint32_t cmt_word(uint32_t addr)
{
    uint32_t w = 0;
    uint8_t *p = cmt_page(addr, false);
    if (p) {
        memcpy(&w, p + (addr & 0xffc), 4);
    }
    return w;
}

/* map "loop": the input bits wired to outputs; returns v with those bits of the word at addr recomputed */
static uint64_t cmt_loops(uint32_t addr, uint64_t v)
{
    uint32_t touched = 0, on = 0;
    for (guint i = 0; i < cmt.loops->len; i++) {
        CmtLoop *l = &g_array_index(cmt.loops, CmtLoop, i);
        if (l->addr != (addr & ~3u)) {
            continue;
        }
        bool all = true;
        for (unsigned k = 0; k < l->n && all; k++) {
            CmtTerm *t = &l->t[k];
            uint32_t x = t->retu ? cbus_regs[1][t->a & 31] : cmt_word(t->a);
            all = (x & t->mask) == t->value;
        }
        touched |= l->bit;
        on |= all ? l->bit : 0;
    }
    unsigned sh = (addr & 3) * 8;
    return (v & ~(uint64_t)(touched >> sh)) | (on >> sh);
}

static uint64_t cmt_learn_read(void *opaque, hwaddr addr, unsigned size)
{
    uint64_t v = 0;
    CmtVal *fv = g_hash_table_lookup(cmt.vals, GUINT_TO_POINTER((guint)(addr & ~3u)));
    for (guint i = 0; cmt.valpcs && current_cpu && i < cmt.valpcs->len; i++) {
        CmtValPc *vp = &g_array_index(cmt.valpcs, CmtValPc, i);
        uint32_t pc = cpu_env(current_cpu)->regs[15];
        if (vp->addr == (addr & ~3u) && pc >= vp->lo && pc < vp->hi) {
            return vp->value >> ((addr & 3) * 8);
        }
    }
    if (fv) {
        v = fv->value >> ((addr & 3) * 8);
    } else {
        uint8_t *p = cmt_page(addr, false);
        if (p) {
            unsigned o = addr & 0xfff;
            for (unsigned i = 0; i < size && o + i < 4096; i++) {
                v |= (uint64_t)p[o + i] << (8 * i);
            }
        }
    }
    if (cmt_in(cmt.hwsem, addr)) {        /* a read takes a free semaphore */
        uint8_t *sp = cmt_page(addr, true) + (addr & 0xffc);
        uint32_t cur, zero = 0;
        memcpy(&cur, sp, 4);
        memcpy(sp, &zero, 4);
        v = cur ? 1 : 0;
    }
    CmtVal *ct = g_hash_table_lookup(cmt.counters, GUINT_TO_POINTER((guint)(addr & ~3u)));
    if (ct) {
        v = muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), ct->value, NANOSECONDS_PER_SECOND) >> ((addr & 3) * 8);
    }
    for (guint i = 0; i < cmt.latches->len; i++) {
        CmtLatch *l = &g_array_index(cmt.latches, CmtLatch, i);
        if ((addr & ~3u) == l->addr) {
            uint32_t b = l->bit >> ((addr & 3) * 8);
            v = l->on ? (v | b) : (v & ~(uint64_t)b);
        }
    }
    CmtVal *ob = g_hash_table_lookup(cmt.orbits, GUINT_TO_POINTER((guint)(addr & ~3u)));
    if (ob) {
        v |= ob->value >> ((addr & 3) * 8);
    }
    v = cmt_loops(addr, v);
    if (size == 4) {
        v = wake_read(addr, v);
    }
    if (size < 8) {
        v &= (1ull << (size * 8)) - 1;
    }
    cmt_note('R', addr, size, v);
    return v;
}

static void dsp_start(void);
static void cmt_reset_request(void);
static bool dsp_on;                         /* map "dsp": 0x20032d18 = 1 starts the fake DSP */

static void cmt_learn_write(void *opaque, hwaddr addr, uint64_t v, unsigned size)
{
    if (addr == 0x20032d18 && v == 1 && dsp_on) {     /* the DSP is released from reset */
        dsp_start();
    }
    if (addr == 0x20032d14) {               /* the reset request (hw_reset_generate) */
        if (cmt.log) {
            fprintf(cmt.log, "RESET %8.3f request %#x (pc %08x)\n", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9,
                    (unsigned)v, cmt_pc());
        }
        if (v) {
            cmt_reset_request();
        }
    }
    for (guint i = 0; cmt.slog && i < cmt.stream->len; i += 2) {
        if (addr >= g_array_index(cmt.stream, uint64_t, i) && addr < g_array_index(cmt.stream, uint64_t, i + 1)) {
            fprintf(cmt.slog, "%08" PRIx64 " %u %08" PRIx64 " %08x\n", addr, size, v, cmt_pc());
            break;
        }
    }
    cmt_note('W', addr, size, v);
    for (guint i = 0; size == 4 && i < cmt.latches->len; i++) {
        CmtLatch *l = &g_array_index(cmt.latches, CmtLatch, i);
        if (addr == l->set && (v & l->mask)) {
            l->on = true;
        } else if (addr == l->clr && (v & l->mask)) {
            l->on = false;
        }
    }
    if (g_hash_table_contains(cmt.vals, GUINT_TO_POINTER((guint)(addr & ~3u)))) {
        return;
    }
    if (size == 4 && wake_write(addr, v)) {
        return;
    }
    for (guint i = 0; size == 4 && i < cmt.setclr->len; i += 2) {
        uint32_t set = g_array_index(cmt.setclr, uint32_t, i), clr = g_array_index(cmt.setclr, uint32_t, i + 1);
        if (addr == set || addr == clr) {
            uint32_t w = cmt_word(set);
            w = addr == set ? (w | (uint32_t)v) : (w & ~(uint32_t)v);
            memcpy(cmt_page(set, true) + (set & 0xffc), &w, 4);
            return;
        }
    }
    if (cmt_in(cmt.hwsem, addr)) {        /* any write frees the semaphore */
        uint32_t one = 1;
        memcpy(cmt_page(addr, true) + (addr & 0xffc), &one, 4);
        return;
    }
    uint8_t *p = cmt_page(addr, true);
    unsigned o = addr & 0xfff;
    for (unsigned i = 0; i < size && o + i < 4096; i++) {
        p[o + i] = v >> (8 * i);
    }
}

static const MemoryRegionOps cmt_learn_ops = {
    .read = cmt_learn_read,
    .write = cmt_learn_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4, .unaligned = true },
    .impl = { .min_access_size = 1, .max_access_size = 4, .unaligned = true },
};

/* ---- interrupt controller ---- */
#define SSI_IRQ_RX_DBG 0x3c
#define INTC_N 512           /* the N8's RAPU interrupt numbers go to 0x1a4 (sos slot 0x00) */
static struct {
    bool on, locked;
    bool nolock;                    /* map "intc BASE nolock": the lock registers do not gate the CPU's IRQ */
    unsigned lock_depth;            /* +0x88 nesting level (locked = depth > 0) */
    uint32_t lock_pc, unlock_pc;    /* who wrote +0x88 / +0x8c last (diagnostics in the SSI log) */
    uint32_t sel, regs[0x40];
    uint8_t enabled[INTC_N], pending[INTC_N], config[INTC_N];
    qemu_irq cpu_irq;
    bool present;
} intc;

static int intc_next(void)
{
    for (int n = 0; n < INTC_N; n++) {
        if (intc.pending[n] && intc.enabled[n]) {
            return n;
        }
    }
    return -1;
}

static void intc_update(void)
{
    if (intc.present) {
        /* +0x88 locks (the IRQ entry code 0xf049c25c and critical sections FUN_f010dbfc), +0x8c (end of a
           critical section) and +0x90 (end of interrupt) unlock; no interrupt reaches the CPU while locked [V].
           The lock nests [I]: a critical section inside an interrupt handler must not reopen interrupts
           (bug: with a plain flag its +0x8c did, a second interrupt entered the handler and the OS crashed in
           its IRQ dispatch, STR to 0x32 at 0xf0110134, in linked runs after ~10 s).
           Bugs on the way: gating without the +0x90 unlock left the lock set after the first interrupt (0x3c never
           read again); not gating at all let interrupts into the OS's critical sections (the linked run jumped
           to 0xf0c20000 from the IRQ path at ~12 s) */
        qemu_set_irq(intc.cpu_irq, intc.on && (intc.nolock || !intc.locked) && intc_next() >= 0);
    }
}

static void intc_raise(int n)
{
    if (n >= 0 && n < INTC_N) {
        intc.pending[n] = 1;
        intc_update();
    }
}

/* machine reset (a warm reset of the modem): the controller as at power-on. Bug (2026-11-25): it kept MCUSW's enabled
   and pending lines across the reset into the update agent (UPDAPP), whose dispatcher has no handler for them and
   returns without clearing: an interrupt storm (every IRQ returned to the same instruction, the agent never got back
   to its SSI loop) */
static unsigned intc_log_left = 400;    /* CMT_INTC_LOG: register reads and writes logged (first N, again after a
                                           reset) */
static void intc_reset(void)
{
    intc.on = intc.locked = false;
    intc.lock_depth = 0;
    intc.sel = 0;
    memset(intc.regs, 0, sizeof intc.regs);
    memset(intc.enabled, 0, sizeof intc.enabled);
    memset(intc.pending, 0, sizeof intc.pending);
    memset(intc.config, 0, sizeof intc.config);
    intc_update();
    intc_log_left = 400;
}

static uint64_t intc_read_reg(hwaddr addr);
static uint64_t intc_read(void *opaque, hwaddr addr, unsigned size)
{
    uint64_t v = intc_read_reg(addr);
    if (intc_log_left && getenv("CMT_INTC_LOG") && cmt.log && addr != 0x88 && addr != 0x94) {
        intc_log_left--;
        fprintf(cmt.log, "INTC R +%#x -> %#x pc=%08x\n", (unsigned)addr, (unsigned)v, cmt_pc());
    }
    return v;
}

static uint64_t intc_read_reg(hwaddr addr)
{
    switch (addr) {
    case 0x08: {
        return (uint32_t)intc_next();
    }
    case 0x24:
        return intc.config[intc.sel & 0xff];
    case 0x2c:
        return intc.pending[intc.sel & 0xff];
    default:
        return addr < sizeof intc.regs ? intc.regs[addr / 4] : 0;
    }
}

static void intc_write(void *opaque, hwaddr addr, uint64_t v, unsigned size)
{
    if (intc_log_left && getenv("CMT_INTC_LOG") && cmt.log && addr != 0x88 && addr != 0x8c && addr != 0x94 &&
        addr != 0x98) {         /* the lock and the hardware semaphore: too many */
        intc_log_left--;
        fprintf(cmt.log, "INTC W +%#x = %#x pc=%08x\n", (unsigned)addr, (unsigned)v, cmt_pc());
    }
    if (addr < sizeof intc.regs) {
        intc.regs[addr / 4] = v;
    }
    switch (addr) {
    case 0x04:
        intc.on = v & 1;
        break;
    case 0x0c:
        if (v < INTC_N) {
            intc.enabled[v] = 1;
        }
        if (getenv("CMT_INTC_LOG") && cmt.log) {
            fprintf(cmt.log, "INTC enable %#x pc=%08x\n", (unsigned)v, cmt_pc());
        }
        break;
    case 0x10:
        if (v == 0xffffffff) {
            memset(intc.enabled, 0, sizeof intc.enabled);
        } else if (v < INTC_N) {
            intc.enabled[v] = 0;
        }
        break;
    case 0x20:
        intc.sel = v;
        break;
    case 0x24:
        intc.config[intc.sel & 0xff] = v;
        break;
    case 0x88:      /* lock: the IRQ entry code and every critical section (FUN_f010dbfc) */
        if (getenv("CMT_INTC_LOG") && cmt.log) {
            fprintf(cmt.log, "INTC lock %u -> %u pc=%08x\n", intc.lock_depth, intc.lock_depth + 1, cmt_pc());
        }
        intc.lock_depth++;
        intc.locked = true;
        intc.lock_pc = cmt_pc();
        break;
    case 0x8c:      /* end of a critical section (FUN_f010dbf4): one level */
        if (getenv("CMT_INTC_LOG") && cmt.log) {
            fprintf(cmt.log, "INTC unlock %u pc=%08x\n", intc.lock_depth, cmt_pc());
        }
        if (intc.lock_depth) {
            intc.lock_depth--;
        }
        intc.locked = intc.lock_depth > 0;
        intc.unlock_pc = cmt_pc();
        break;
    case 0x90:      /* end of interrupt (both exits of the IRQ entry code, 0xf049c364 and the scheduler path,
                       write 0): the level written */
        intc.lock_depth = v;
        intc.locked = intc.lock_depth > 0;
        intc.unlock_pc = cmt_pc();
        break;
    }
    intc_update();
}

static void intc_lower(int n)
{
    if (n >= 0 && n < INTC_N) {
        intc.pending[n] = 0;
        intc_update();
    }
}

/* ---- software / doorbell interrupt bits (map "swirq") ---- */
static struct { uint32_t first, bits; } swirq;

static uint64_t swirq_read(void *opaque, hwaddr addr, unsigned size)
{
    return addr == 0 ? swirq.bits : 0;
}

static void swirq_write(void *opaque, hwaddr addr, uint64_t v, unsigned size)
{
    for (int b = 0; b < 32; b++) {
        if (!(v & (1u << b))) {
            continue;
        }
        if (addr == 4) {                    /* set: raise line first + b */
            swirq.bits |= 1u << b;
            intc_raise(swirq.first + b);
        } else if (addr == 8) {             /* clear */
            swirq.bits &= ~(1u << b);
            intc_lower(swirq.first + b);
        }
    }
}

static const MemoryRegionOps swirq_ops = {
    .read = swirq_read,
    .write = swirq_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/* ---- SHA-1/MD5 accelerator (syborg_cmt_sham.h) ---- */
static CmtSham sham;

static uint64_t sham_mmio_read(void *opaque, hwaddr off, unsigned size)
{
    return sham_read(&sham, off & ~3u);
}

static void sham_mmio_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    sham_write(&sham, off & ~3u, v);
}

static const MemoryRegionOps sham_ops = {
    .read = sham_mmio_read,
    .write = sham_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static const MemoryRegionOps intc_ops = {
    .read = intc_read,
    .write = intc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/* ---- one-shot OS timer ---- */
typedef struct {
    QEMUTimer *timer;
    uint32_t hz, irq, regs[0x40];
    uint32_t ack_off, ack_mask;     /* map: a write of ack_mask bits to ack_off acknowledges (lowers) the expiry */
    bool reloaded;                  /* the count was set (+0x28 / +0x48) since the last expiry */
    int64_t start_ns;
    uint32_t load;
    bool running;
} CmtOneshot;

static int32_t oneshot_left(CmtOneshot *t)
{
    if (!t->running) {
        return 0;
    }
    uint64_t done = muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - t->start_ns, t->hz, NANOSECONDS_PER_SECOND);
    return (int32_t)(t->load - (uint32_t)done);     /* goes on below zero, as the hardware's count does */
}

static void oneshot_arm(CmtOneshot *t)
{
    int32_t left = oneshot_left(t);
    if (left > 0) {
        timer_mod(t->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + muldiv64(left, NANOSECONDS_PER_SECOND, t->hz));
    } else {
        timer_del(t->timer);
        intc_raise(t->irq);
    }
}

static void oneshot_expire(void *opaque)
{
    CmtOneshot *t = opaque;
    t->reloaded = false;
    intc_raise(t->irq);                     /* the count goes on (negative) until reloaded */
}

static uint64_t oneshot_read(void *opaque, hwaddr addr, unsigned size)
{
    CmtOneshot *t = opaque;
    if (addr == 0x28) {
        static unsigned nlog;
        if (cmt.log && nlog++ < 2000) {
            fprintf(cmt.log, "OSTIMER %#x %.6f R +0x28 -> %d\n", t->irq, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9,
                    oneshot_left(t));
        }
        return (uint32_t)oneshot_left(t);
    }
    if (addr == 0x68) {
        return 0;
    }
    return addr < sizeof t->regs ? t->regs[addr / 4] : 0;
}

static void oneshot_write(void *opaque, hwaddr addr, uint64_t v, unsigned size)
{
    CmtOneshot *t = opaque;
    static unsigned nlog;
    if (cmt.log && nlog++ < 4000) {
        fprintf(cmt.log, "OSTIMER %#x %.6f W +0x%02x = %08x (left %d)\n", t->irq,
                qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9, (unsigned)addr, (uint32_t)v, oneshot_left(t));
    }
    if (addr < sizeof t->regs) {
        t->regs[addr / 4] = v;
    }
    if (addr == 0x28) {
        intc_lower(t->irq);                 /* a new count clears the expiry */
        t->reloaded = true;
        t->load = v;
        t->start_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        t->running = true;
        oneshot_arm(t);
    } else if (addr == 0x48 && t->running) {    /* adjust the running count */
        /* a reload clears the expiry too; oneshot_arm raises it again when the new count is already due.
           Bug: only +0x28 cleared it, but hal_timer.c's handler (MCUSW 0xf0109d2c..) chains its software timers
           with +0x48 alone: the line stayed up, the handler ran again at once and called the next timer's
           function early (aci_lib.c's 200 ms ACI timeout fired 0 ms after the presence pulse) */
        intc_lower(t->irq);
        t->load += (int32_t)v;
        t->reloaded = true;
        oneshot_arm(t);
    } else if (t->ack_off && addr == t->ack_off && (v & t->ack_mask)) {
        /* the N8's ISASW acknowledges its OS timer at +0xa0 (bit 2), after reloading it with +0x48 for the next
           timer in its list. A reload to 0 (two timers due on the same tick) is a new expiry the ack must not
           swallow: bug: the 800 ms MTC watchdog check fell on the 200 ms timer's tick, was lost, and the HI ASIC
           timer fired ("MTC:ASIC WD reset is about to happen") */
        intc_lower(t->irq);
        if (t->running && t->reloaded && oneshot_left(t) <= 0) {
            intc_raise(t->irq);
        }
    }
}

static const MemoryRegionOps oneshot_ops = {
    .read = oneshot_read,
    .write = oneshot_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/* ---- SSI + GDMA + the APE peer ---- */
#define SSI_SSR      0x20024600u
#define SST_BASE     0x20024700u
#define GDMA_BASE    0x20040780u
#define SSI_IRQ_RX   0x3c
#define SSI_MSGQ     64
#define SSI_MAXMSG   65535   /* one SSI message / PC-port frame: a flasher's DATA blocks run to 64 KiB (the
                                 RM-320 capture: 6F 40974 bytes, 21 65014); temporaries this size live on the heap */

typedef struct { uint32_t len; bool pc; uint8_t data[SSI_MAXMSG]; } SsiMsg;   /* pc: from the PC port */

static struct {
    bool present, link_up, started;
    uint32_t ssr[0x40], sst[0x40], gdma[0x1200 / 4];
    uint32_t ctrl_q[32], ctrl_head, ctrl_count;     /* control words to the modem (SSR channel 0) */
    /* APE -> CMT: queue of ISI messages; [0] is the one in flight once OPEN_CONN went out */
    SsiMsg *to_cmt[SSI_MSGQ];
    uint32_t to_cmt_head, to_cmt_count;
    bool open_sent, ready;                          /* our OPEN_CONN sent / CONN_READY received */
    uint32_t expect_words;                          /* the modem's OPEN_CONN: words it will send */
    SsiMsg *to_ape[SSI_MSGQ];                       /* CMT -> APE while the chardev is not connected */
    uint32_t to_ape_head, to_ape_count;
    CharFrontend chr;
    bool chr_on, chr_open;
    uint8_t rx[2 + SSI_MAXMSG];
    uint32_t rx_len;
    QEMUTimer *kick, *dma_timer, *activate_timer;
    bool media_active;                              /* the modem answered our media activate (d7 04) */
    bool flash_mode;                                /* the phone restarted the modem into flash mode (its update
                                                       agent: no SOS media, no media activate) */
    int dma_pending_ch;                             /* -1 none */
    uint32_t sent, received;
} ssi;

static void ssi_log(const char *fmt, ...) G_GNUC_PRINTF(1, 2);

/* ---- wake lines (docs/research/n95-cmt-ssi-protocol.md "Wake lines") ----
 * CAWake (CMT -> APE): 0x20030800, +0x04 write 1 = high, +0x08 write 1 = low, +0x00 read = level [V].
 * ACWake (APE -> CMT): GenIO bank 0 (0x20031d40) pin 29: level at +0x08, enable mask +0x0c (read/write), set
 * +0x10 / clear +0x14, status +0x20 (write 1 to clear), +0x3c = the lowest pending enabled pin or -1 (the
 * dispatcher FUN_f010e2b8 reads it, with +0x0c narrowed to the pins that have handlers); GenIO pins 0x18..0x1e
 * interrupt on intc line 0xf6 (pin table 0xf04a024c, hw_io_event.c FUN_f010e332) [V]. Only pin 29 is modelled
 * (the others have no source: +0x3c gives -1 for them). Any change of ACWake sets the status bit (edge select
 * not modelled). Bug fixed with this: +0x3c read as learned memory (0), so the dispatcher never saw pin 29.
 * The peer holds ACWake high, except during the cold-boot wake test (after its 0x00000000): there it follows
 * CAWake (CMT drops CAWake -> APE drops ACWake -> CMT raises CAWake -> APE raises ACWake -> CMT 0x10000fff).
 * ST_CMT_APE_WAKEUP_TEST (FUN_f016582c) reports the result (link state 0xd80104d0 must be 3) [V]. */
#define CAWAKE_BASE     0x20030800u
#define GENIO0_BASE     0x20031d40u
#define ACWAKE_BIT      0x20000000u
#define GENIO_WAKE_IRQ  0xf6
static struct {
    bool ca, ac, test;
    uint32_t en, st;
    QEMUTimer *follow;
} wake = { .ca = true, .ac = true };

static void wake_irq_update(void)
{
    if (wake.st & wake.en) {
        intc_raise(GENIO_WAKE_IRQ);
    } else {
        intc_lower(GENIO_WAKE_IRQ);
    }
}

static void wake_set_ac(bool level)
{
    if (wake.ac != level) {
        wake.ac = level;
        wake.st |= ACWAKE_BIT;
        ssi_log("ACWake %s", level ? "high" : "low");
        wake_irq_update();
    }
}

static void wake_follow(void *opaque)
{
    if (wake.test) {
        wake_set_ac(wake.ca);
    }
}

static uint64_t wake_read(uint32_t addr, uint64_t v)
{
    if (!ssi.present) {
        return v;
    }
    if (addr == GENIO0_BASE + 0x08) {
        return (v & ~(uint64_t)ACWAKE_BIT) | (wake.ac ? ACWAKE_BIT : 0);
    }
    if (addr == GENIO0_BASE + 0x20) {
        return wake.st;
    }
    if (addr == GENIO0_BASE + 0x0c) {
        return wake.en;
    }
    if (addr == GENIO0_BASE + 0x3c) {
        return (wake.st & wake.en & ACWAKE_BIT) ? 29 : 0xffffffffu;
    }
    if (addr == CAWAKE_BASE) {
        return wake.ca;
    }
    return v;
}

static bool wake_write(uint32_t addr, uint32_t v)
{
    if (!ssi.present) {
        return false;
    }
    if ((addr == CAWAKE_BASE + 0x04 || addr == CAWAKE_BASE + 0x08) && (v & 1)) {
        bool level = addr == CAWAKE_BASE + 0x04;
        if (wake.ca != level) {
            wake.ca = level;
            ssi_log("CAWake %s", level ? "high" : "low");
            if (wake.test) {                /* the APE answers within microseconds: the modem's wake-test timeout
                                               (FUN_f0109db6(.., 1000)) is about 1 ms [V: a 1 ms answer failed] */
                timer_mod_ns(wake.follow, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 50 * SCALE_US);
            }
        }
        return false;
    }
    if (addr == GENIO0_BASE + 0x0c) {
        wake.en = v & ACWAKE_BIT;
    } else if (addr == GENIO0_BASE + 0x10) {
        wake.en |= v & ACWAKE_BIT;
    } else if (addr == GENIO0_BASE + 0x14) {
        wake.en &= ~(v & ACWAKE_BIT);
    } else if (addr == GENIO0_BASE + 0x20) {
        wake.st &= ~v;
        wake_irq_update();
        return true;                        /* the status register is the model's, not memory */
    } else {
        return false;
    }
    wake_irq_update();
    return false;
}

static void ssi_log(const char *fmt, ...)
{
    if (!cmt.log) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    fprintf(cmt.log, "SSI %8.3f ", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9);
    vfprintf(cmt.log, fmt, ap);
    fputc('\n', cmt.log);
    va_end(ap);
    fflush(cmt.log);
}

static void ssi_log_msg(const char *dir, const uint8_t *m, uint32_t n)
{
    if (!cmt.log) {
        return;
    }
    fprintf(cmt.log, "ISI %s res=%02x tid=%02x id=%02x robj=%02x sobj=%02x len=%u:", dir,
            n > 3 ? m[3] : 0, n > 8 ? m[8] : 0, n > 9 ? m[9] : 0, n > 6 ? m[6] : 0, n > 7 ? m[7] : 0, n);
    for (uint32_t i = 0; i < n && i < 64; i++) {
        fprintf(cmt.log, " %02x", m[i]);
    }
    fputc('\n', cmt.log);
    fflush(cmt.log);
}

/* a control word to the modem: queued in SSR channel 0, interrupt 0x3c */
static void ssi_ctrl_to_cmt(uint32_t w)
{
    if (ssi.ctrl_count == ARRAY_SIZE(ssi.ctrl_q)) {
        ssi_log("ctrl queue full, %08x dropped", w);
        return;
    }
    ssi.ctrl_q[(ssi.ctrl_head + ssi.ctrl_count++) % ARRAY_SIZE(ssi.ctrl_q)] = w;
    ssi_log("ctrl -> CMT %08x (intc 0x3c enabled %d, on %d, locked %d [lock pc %08x, unlock pc %08x]; SSR mode %u)",
            w, intc.enabled[SSI_IRQ_RX], intc.on, intc.locked, intc.lock_pc, intc.unlock_pc, ssi.ssr[1]);
    intc_raise(SSI_IRQ_RX);
}

static uint32_t ssi_open_conn(uint32_t words)
{
    return 0x73000000u | (words & 0xffff) << 8 | ((0x73 ^ (words >> 8) ^ words) & 0xff);
}

/* the next queued APE message: announce it with OPEN_CONN */
static void ssi_try_send(void)
{
    if (!ssi.link_up || ssi.open_sent || !ssi.to_cmt_count) {
        return;
    }
    SsiMsg *m = ssi.to_cmt[ssi.to_cmt_head];
    ssi.open_sent = true;
    ssi.ready = false;
    ssi_ctrl_to_cmt(ssi_open_conn((m->len + 3) / 4));
}

/* the SOS media activate, until the modem answers it (it drops everything before its SOS proxy registers,
   which happens on MTC_STATE_INFO_IND some time after link-up) */
static void ssi_from_ape(const uint8_t *m, uint32_t n);
static void ssi_activate(void *opaque)
{
    static const uint8_t activate[] = { 0x1b, 0x00, 0x6c, 0xd7, 0x06, 0x00, 0x00, 0x00, 0x01, 0x03, 0x1b, 0x00 };
    /* then "media active" (0x09, byte 11 = 3): FUN_f01e5d10 case 3 moves the SOS media from 1 (activating) to 2
       (active) [V]; the modem's own answers can only leave once it is active, so it is sent without waiting */
    static const uint8_t active[] = { 0x1b, 0x00, 0x6c, 0xd7, 0x06, 0x00, 0x00, 0x00, 0x02, 0x09, 0x1b, 0x03 };
    if (ssi.media_active) {
        return;
    }
    ssi_from_ape(activate, sizeof activate);
    ssi_from_ape(active, sizeof active);
    timer_mod(ssi.activate_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 1000);
}

/* ---- map "pcport CHARDEV": a PC on the phone's USB PhoNet (docs/research/n95-cmt-pc-port.md) ----
 * On a real N95 the PC is PhoNet device 0x10 behind the APE's USB media; the APE's router passes its messages to
 * the modem over SSI unchanged (sender device 0x10) and the modem's answers to device 0x10 back to USB. Here the
 * PC side is CHARDEV (a unix socket: tools/cmt/probe.py --pc, sydb --modem real makes <session>/pc.sock), each
 * message a u16 little-endian length + the USB PhoNet frame exactly as on the wire: byte 0 = 0x1b (PN_MEDIA_USB),
 * receiver device, sender device, resource, length big-endian, receiver object, sender object, ISI bytes. The
 * modem's SSI messages carry the length little-endian [V: the SOS media activate 06 00, linkspy's replies], so
 * both directions swap bytes 4/5 and set byte 0. Only messages whose receiver device is 0x10 go to the PC; the
 * modem learns that device 0x10 is behind the SSI media from the first message the PC sends (router
 * FUN_f011c75e) [V for 0x6c, I for 0x10]. Messages for the PC while nothing is connected are dropped. */
#define PC_DEV          0x10
static struct {
    CharFrontend chr;
    bool on, open;
    uint8_t rx[2 + SSI_MAXMSG];
    uint32_t rx_len;
    uint64_t in, out, dropped;
    SsiMsg *held[SSI_MSGQ];                         /* PC messages before the modem's SOS media is active */
    uint32_t nheld;
    bool rebooting;                                 /* REBOOT 6F/04 went to the modem, its reset not yet seen */
    QEMUTimer *reboot_timer;
} pcp;

static void ssi_from_ape_as(const uint8_t *m, uint32_t n, const char *dir);

/* resources the application side serves for the PC (on a phone the PC's USB PhoNet ends there and Symbian's router
   keeps these): 0x21 = the application CPU's ADL server (its update-server upload, REBOOT into flash mode) */
static bool pcport_ape_resource(uint8_t res)
{
    return res == 0x21;
}

/* modem -> PC: the SSI message as a USB PhoNet frame */
static void pcport_send(const uint8_t *m, uint32_t n)
{
    ssi_log_msg("CMT->PC", m, n);
    if (!pcp.open) {
        pcp.dropped++;
        ssi_log("PC port: nothing connected, message for the PC dropped");
        return;
    }
    g_autofree uint8_t *f = g_malloc(n);
    memcpy(f, m, n);
    f[0] = 0x1b;
    f[4] = m[5];
    f[5] = m[4];
    uint8_t hdr[2] = { n & 0xff, n >> 8 };
    qemu_chr_fe_write_all(&pcp.chr, hdr, 2);
    qemu_chr_fe_write_all(&pcp.chr, f, n);
    pcp.out++;
}

static int pcport_can_receive(void *opaque)
{
    return sizeof(pcp.rx) - pcp.rx_len;
}

/* PC -> modem: USB PhoNet frames to SSI messages */
static void pcport_receive(void *opaque, const uint8_t *buf, int size)
{
    memcpy(pcp.rx + pcp.rx_len, buf, size);
    pcp.rx_len += size;
    while (pcp.rx_len >= 2) {
        uint32_t n = pcp.rx[0] | pcp.rx[1] << 8;
        if (n > SSI_MAXMSG) {
            ssi_log("PC port: %u-byte frame is too long: stream reset", n);
            pcp.rx_len = 0;
            return;
        }
        if (pcp.rx_len < 2 + n) {
            return;
        }
        uint8_t *f = pcp.rx + 2;
        uint32_t plen = n >= 6 ? (uint32_t)f[4] << 8 | f[5] : 0;
        if (n < 10 || f[0] != 0x1b || plen + 6 != n) {
            /* bad frames are logged and dropped; the real APE router would drop them too [I] */
            pcp.dropped++;
            ssi_log("PC port: bad frame dropped (%u bytes, media %02x, length field %u)", n, n ? f[0] : 0, plen);
        } else {
            g_autofree uint8_t *m = g_malloc(n);
            memcpy(m, f, n);
            m[4] = f[5];
            m[5] = f[4];
            pcp.in++;
            if (pcport_ape_resource(m[3])) {
                /* served by the application side (the PC's router on a phone): straight to the phone's link */
                ssi_log_msg("PC->APE", m, n);
                if (ssi.chr_on && ssi.chr_open) {
                    uint8_t hdr[2] = { n & 0xff, n >> 8 };
                    qemu_chr_fe_write_all(&ssi.chr, hdr, 2);
                    qemu_chr_fe_write_all(&ssi.chr, m, n);
                } else {
                    pcp.dropped++;
                    ssi_log("PC port: no phone on the link, message for the application side dropped");
                }
            } else if (ssi.flash_mode && m[3] == 0x6f && m[9] == 0x84) {
                /* ADL_LDR_GET_MS_INFO2 (6F/84) in flash mode: answered here (docs/hacks.md H-cmt-ms-info) */
                uint8_t a[128];
                uint32_t an = cmt_ms_info(m, n, a);
                ssi_log_msg("PC->CMT (answered by the board: MS info)", m, n);
                pcport_send(a, an);
            } else if (!ssi.media_active || pcp.rebooting) {
                /* the modem drops everything that arrives before its SOS proxy registered (it answers our media
                   activate then) [V: a PC message at 0 s was lost]; on a real phone the PC's USB PhoNet comes up
                   only after Symbian booted, long after that, so hold it */
                if (pcp.nheld < SSI_MSGQ) {
                    SsiMsg *h = g_new0(SsiMsg, 1);
                    h->len = n;
                    memcpy(h->data, m, n);
                    pcp.held[pcp.nheld++] = h;
                    ssi_log_msg("PC->CMT held", m, n);
                } else {
                    pcp.dropped++;
                    ssi_log("PC port: hold queue full, message dropped");
                }
            } else {
                ssi_from_ape_as(m, n, "PC->CMT queued");
                if (m[3] == 0x6f && m[9] == 0x04) {
                    /* REBOOT: on a phone the USB device goes away and the PC can send nothing until it enumerates
                       again after the reset; here the PC's next message would reach the modem before its reset
                       and be lost with it. Bug (2026-11-26): the owner's flasher asked at once after REBOOT 02,
                       the query went to the agent just before its reset and phase 3 got no answer. So hold what
                       comes now until the reset (then until the new SOS media, as above) */
                    pcp.rebooting = true;
                    timer_mod(pcp.reboot_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 10000);
                }
            }
        }
        memmove(pcp.rx, pcp.rx + 2 + n, pcp.rx_len - 2 - n);
        pcp.rx_len -= 2 + n;
    }
}

static void pcport_event(void *opaque, QEMUChrEvent ev)
{
    if (ev == CHR_EVENT_OPENED) {
        pcp.open = true;
        pcp.rx_len = 0;
        ssi_log("PC port: PC connected");
    } else if (ev == CHR_EVENT_CLOSED) {
        pcp.open = false;
        ssi_log("PC port: PC disconnected (in %" PRIu64 ", out %" PRIu64 ", dropped %" PRIu64 ")",
                pcp.in, pcp.out, pcp.dropped);
    }
}

/* the modem's SOS media is active: the held PC messages go in, in order */
static void pcport_release(void)
{
    if (pcp.rebooting) {
        return;                             /* the old media, before the reset the REBOOT asked for */
    }
    for (uint32_t i = 0; i < pcp.nheld; i++) {
        ssi_from_ape_as(pcp.held[i]->data, pcp.held[i]->len, "PC->CMT queued");
        g_free(pcp.held[i]);
    }
    if (pcp.nheld) {
        ssi_log("PC port: %u held message(s) released", pcp.nheld);
    }
    pcp.nheld = 0;
}

/* a REBOOT the modem did not act on in 10 s (refused, or a mode that does not reset): the PC's messages go in */
static void pcport_reboot_timeout(void *opaque)
{
    if (pcp.rebooting) {
        pcp.rebooting = false;
        ssi_log("PC port: no reset 10 s after REBOOT; held messages go in");
        if (ssi.media_active) {
            pcport_release();
        }
    }
}

static void pcport_install(const char *name, int line)
{
    Chardev *c = qemu_chr_find(name);
    if (!c) {
        error_report("n95-cmt: map line %d: pcport: no chardev '%s'", line, name);
        exit(1);
    }
    if (!ssi.present) {
        error_report("n95-cmt: map line %d: pcport needs an \"ssi\" line before it", line);
        exit(1);
    }
    qemu_chr_fe_init(&pcp.chr, c, &error_fatal);
    qemu_chr_fe_set_handlers(&pcp.chr, pcport_can_receive, pcport_receive, pcport_event, NULL, NULL, NULL, true);
    pcp.on = true;
    pcp.reboot_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, pcport_reboot_timeout, NULL);
}

/* a whole ISI message from the modem: to the chardev (or held until it connects) */
static void ssi_to_ape(const uint8_t *m, uint32_t n)
{
    if (n >= 10 && m[3] == 0xd7) {         /* media control answers (04 activate, 0a state): ours */
        ssi.media_active = true;
        ssi_log("SOS media control from the modem: id %02x status %02x", m[9], n > 11 ? m[11] : 0);
        pcport_release();
        return;                             /* not for the phone */
    }
    if (pcp.on && n >= 10 && m[1] == PC_DEV) {
        pcport_send(m, n);
        return;
    }
    ssi.received++;
    ssi_log_msg("CMT->APE", m, n);
    if (ssi.chr_on && ssi.chr_open) {
        uint8_t hdr[2] = { n & 0xff, n >> 8 };
        qemu_chr_fe_write_all(&ssi.chr, hdr, 2);
        qemu_chr_fe_write_all(&ssi.chr, m, n);
    } else if (ssi.chr_on && ssi.to_ape_count < SSI_MSGQ) {
        SsiMsg *h = g_new(SsiMsg, 1);
        h->len = n;
        memcpy(h->data, m, n);
        ssi.to_ape[(ssi.to_ape_head + ssi.to_ape_count++) % SSI_MSGQ] = h;
    }
}

/* a whole ISI message from the APE (chardev): queued for the modem */
static void ssi_from_ape(const uint8_t *m, uint32_t n)
{
    ssi_from_ape_as(m, n, "APE->CMT queued");
}

/* the same, logged as dir (the PC port's messages are not the phone's: tools/cmt/isirecord.py reads APE->CMT) */
static void ssi_from_ape_as(const uint8_t *m, uint32_t n, const char *dir)
{
    if (n < 10 || n > SSI_MAXMSG || ssi.to_cmt_count == SSI_MSGQ) {
        ssi_log("%s: message dropped (%u bytes, queue %u)", dir, n, ssi.to_cmt_count);
        return;
    }
    SsiMsg *q = g_new0(SsiMsg, 1);
    q->len = n;
    memcpy(q->data, m, n);
    /* the media byte: 0x1b = the SOS media in the modem's router (media table 0xd8001714, descriptor 0xf04b99a0;
       the SOS proxy's receive FUN_f01e5f76 sends media-0x1b messages to task 0x2d, into the router's receive path
       where the sender device is learned) [V]; the APE's own link driver fills it, ours leaves 0 */
    q->data[0] = 0x1b;
    q->pc = !strncmp(dir, "PC", 2);
    if (q->pc && ssi.flash_mode) {
        /* flash mode: the PC's messages come from the application side's update server over SSI: media 0x00
           (routing), and the update agent answers over SSI. With 0x1b (USB) it answers over the modem chip's own USB,
           which is not modelled (UPDAPP FUN_f011e498: "Message sent via USB" vs "Sending message via SSI") [V]; the
           real application server's media byte is [I] */
        q->data[0] = 0x00;
    }
    ssi.to_cmt[(ssi.to_cmt_head + ssi.to_cmt_count++) % SSI_MSGQ] = q;
    ssi_log_msg(dir, m, n);
    ssi_try_send();
}

/* the modem wrote a control word (SST channel 0) */
static void ssi_ctrl_from_cmt(uint32_t w)
{
    unsigned cmd = w >> 28;
    ssi_log("ctrl <- CMT %08x", w);
    if (w == 0xcaaccaaa) {
        ssi_log("BREAK handshake asked: not modelled (case B)");
    } else if (cmd == 1) {                  /* 0x10000fff / 0x10000ffe: link up */
        ssi.link_up = true;
        ssi_log("link up%s", w == 0x10000fff ? " (wake test passed)" : " (wake test failed or timed out)");
        wake.test = false;
        wake_set_ac(true);                  /* from now on the peer keeps ACWake high */
        /* activate the SOS media, as the APE's link driver does after link-up [I]: router media control
           (resource 0xD7) message 0x03 for media 0x1b; the modem's SOS media task (sos_usb_t.c FUN_f01e5e7a)
           answers 0x04 and only sends on the media once it is active (state 0xd801a568 = 2, FUN_f01e5be4) [V] */
        if (ssi.flash_mode) {
            /* the update agent has no SOS media: it rejects router media control ("Resource ID not recognised:
               0xd7") and reads messages as soon as the link is up [V]; bug (2026-11-25): the activate was retried
               every second, never answered, and the PC's frames stayed held behind media_active */
            ssi.media_active = true;
            pcport_release();
        } else {
            timer_mod(ssi.activate_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 200);
        }
        ssi_try_send();
    } else if (cmd == 7) {                  /* the modem wants to send */
        uint32_t words = (w >> 8) & 0xffff;
        if ((w & 0xff) != ((0x73 ^ (words >> 8) ^ words) & 0xff) || ((w >> 24) & 0xf) != 3) {
            ssi_log("bad OPEN_CONN: NAK");
            ssi_ctrl_to_cmt(0xc3000000);
            return;
        }
        ssi.expect_words = words;
        ssi_ctrl_to_cmt(0x83000000);        /* CONN_READY: send */
    } else if (cmd == 8) {                  /* CONN_READY for our OPEN_CONN */
        ssi.ready = true;
    } else if (cmd == 0xc) {                /* NAK: offer it again a little later */
        ssi.open_sent = false;
        timer_mod(ssi.kick, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 10);
    }
}

static void ssi_kick(void *opaque)
{
    if (!ssi.started) {                     /* the SSI is set up: start the link (wake test, case A) */
        ssi.started = true;
        wake.test = true;                   /* follow CAWake until the modem reports the link */
        ssi_ctrl_to_cmt(0x00000000);
        return;
    }
    ssi_try_send();
}

/* ---- GDMA: channel c registers at GDMA_BASE + 0x400 c + 0x484.., request line at GDMA_BASE + 0x88 + 4 c */
#define GD(c, off) ssi.gdma[(0x400 * (c) + (off)) / 4]

static void gdma_run(int c)
{
    uint32_t req = ssi.gdma[(0x88 + 4 * c) / 4] & 0xff;
    uint32_t words = GD(c, 0x4ac) + 1;
    ssi_log("DMA ch %d request %#x words %u src %08x dst %08x (intc %d enabled %d)", c, req, words, GD(c, 0x494),
            GD(c, 0x4a0), c, intc.enabled[c]);
    if (req == 0x42) {                      /* APE -> CMT data into SSR channel 3 */
        uint32_t dst = GD(c, 0x4a0);
        if (!ssi.to_cmt_count || !ssi.open_sent) {
            ssi_log("rx DMA %d with nothing to send (%u words)", c, words);
        } else {
            SsiMsg *m = ssi.to_cmt[ssi.to_cmt_head];
            uint32_t bn = MIN(words * 4, SSI_MAXMSG + 4);
            g_autofree uint8_t *buf = g_malloc0(MAX(bn, m->len));
            memcpy(buf, m->data, m->len);
            address_space_write(&address_space_memory, dst, MEMTXATTRS_UNSPECIFIED, buf, bn);
            ssi_log_msg(m->pc ? "PC->CMT" : "APE->CMT", m->data, m->len);
            ssi.to_cmt_head = (ssi.to_cmt_head + 1) % SSI_MSGQ;
            ssi.to_cmt_count--;
            g_free(m);
            ssi.open_sent = ssi.ready = false;
            ssi.sent++;
        }
    } else if (req == 0x4a) {               /* CMT -> APE data from SST channel 3 */
        uint32_t src = GD(c, 0x494);
        uint32_t n = MIN(words * 4, SSI_MAXMSG + 4);
        g_autofree uint8_t *buf = g_malloc(n);
        address_space_read(&address_space_memory, src, MEMTXATTRS_UNSPECIFIED, buf, n);
        uint32_t len = n >= 6 ? (buf[4] | buf[5] << 8) + 6u : n;
        ssi_to_ape(buf, MIN(len, n));
    } else {
        ssi_log("DMA %d: request %#x not modelled (%u words)", c, req, words);
    }
    GD(c, 0x488) = 0;
    intc_raise(c);                          /* the channel's done interrupt */
    timer_mod(ssi.kick, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 1);    /* the next message, if any */
}

static void gdma_fire(void *opaque)
{
    for (int c = 0; c < 4; c++) {
        if (GD(c, 0x488) == 2) {
            gdma_run(c);
        }
    }
}

static uint64_t gdma_read(void *opaque, hwaddr addr, unsigned size)
{
    return addr < sizeof ssi.gdma ? ssi.gdma[addr / 4] : 0;
}

static void gdma_write(void *opaque, hwaddr addr, uint64_t v, unsigned size)
{
    if (addr >= sizeof ssi.gdma) {
        return;
    }
    ssi.gdma[addr / 4] = v;
    if (getenv("CMT_GDMA_LOG") && cmt.log) {
        fprintf(cmt.log, "GDMA W +%#x = %#x pc=%08x\n", (unsigned)addr, (unsigned)v, cmt_pc());
    }
    for (int c = 0; c < 4; c++) {
        if (addr == 0x400u * c + 0x488 && v == 2) {     /* start: complete a little later (as hardware) */
            timer_mod(ssi.dma_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 20000);
        } else if (addr == 0x400u * c + 0x488) {        /* stop (the done handler): clears the done line */
            intc_lower(c);
        }
    }
}

static const MemoryRegionOps gdma_ops = {
    .read = gdma_read,
    .write = gdma_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static uint64_t ssr_read(void *opaque, hwaddr addr, unsigned size)
{
    if (addr == 0x80) {                     /* channel 0: the next control word (the read pops it) */
        if (!ssi.ctrl_count) {
            return 0;
        }
        uint32_t w = ssi.ctrl_q[ssi.ctrl_head];
        ssi_log("CMT read ctrl %08x (pc %08x)", w, cmt_pc());
        ssi.ctrl_head = (ssi.ctrl_head + 1) % ARRAY_SIZE(ssi.ctrl_q);
        if (!--ssi.ctrl_count) {
            intc_lower(SSI_IRQ_RX);         /* channel 0 empty */
        }
        return w;
    }
    if (addr == 0x20 || addr == 0x1c) {     /* no errors, no BREAK */
        return 0;
    }
    return addr < sizeof ssi.ssr ? ssi.ssr[addr / 4] : 0;
}

static void ssr_write(void *opaque, hwaddr addr, uint64_t v, unsigned size)
{
    if (addr < sizeof ssi.ssr) {
        ssi.ssr[addr / 4] = v;
    }
}

static uint64_t sst_read(void *opaque, hwaddr addr, unsigned size)
{
    if (addr == 0x10) {
        return 0;                           /* buffer empty: a control word goes out at once */
    }
    return addr < sizeof ssi.sst ? ssi.sst[addr / 4] : 0;
}

static void sst_write(void *opaque, hwaddr addr, uint64_t v, unsigned size)
{
    if (addr < sizeof ssi.sst) {
        ssi.sst[addr / 4] = v;
    }
    if (addr == 0x80) {
        ssi_ctrl_from_cmt(v);
    } else if (addr == 0x2c && v == 4 && !ssi.started) {   /* SSI set up: start the link shortly */
        timer_mod(ssi.kick, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 20);
    } else if (addr == 0x20 && (v & 1)) {
        ssi_log("BREAK from the modem");
    }
}

static const MemoryRegionOps ssr_ops = {
    .read = ssr_read, .write = ssr_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};
static const MemoryRegionOps sst_ops = {
    .read = sst_read, .write = sst_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static int ssi_can_receive(void *opaque)
{
    return sizeof(ssi.rx) - ssi.rx_len;
}

static void ssi_from_phone(const uint8_t *m, uint32_t n);
static void ssi_receive(void *opaque, const uint8_t *buf, int size)
{
    memcpy(ssi.rx + ssi.rx_len, buf, size);
    ssi.rx_len += size;
    while (ssi.rx_len >= 2) {
        uint32_t n = ssi.rx[0] | ssi.rx[1] << 8;
        if (n > SSI_MAXMSG) {
            ssi.rx_len = 0;
            return;
        }
        if (ssi.rx_len < 2 + n) {
            return;
        }
        ssi_from_phone(ssi.rx + 2, n);
        memmove(ssi.rx, ssi.rx + 2 + n, ssi.rx_len - 2 - n);
        ssi.rx_len -= 2 + n;
    }
}

/* a message from the phone's link: link control (0xFE 0x01 = warm reset of the modem: the phone restarts into
   flash mode), an answer for the PC (receiver device 0x10: the application side is the PC's router), or ISI for the
   modem */
static void ssi_from_phone(const uint8_t *m, uint32_t n)
{
    if (n == 2 && m[0] == 0xfe && m[1] == 0x01) {
        ssi_log("the phone asks for a warm reset of the modem (reboot into flash mode)");
        ssi.flash_mode = true;
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
        return;
    }
    if (pcp.on && n >= 10 && m[1] == PC_DEV) {
        ssi_log_msg("APE->PC", m, n);
        pcport_send(m, n);
        return;
    }
    ssi_from_ape(m, n);
}

/* the modem's own reset request (hw_reset_generate: the update agent's REBOOT after a flash, a fatal error): a warm
   reset of the machine, NOR and SDRAM kept (until 2026-11-25 it was only logged and the modem sat in the agent). The
   modem then boots normally (NOLO reads the boot flag the agent left), so the PC port is no longer in flash mode. */
static void cmt_reset_request(void)
{
    ssi_log("the modem asks for its own reset (hw_reset_generate)");
    ssi.flash_mode = false;
    qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
}

static void ssi_chr_event(void *opaque, QEMUChrEvent ev)
{
    if (ev == CHR_EVENT_OPENED) {
        ssi.chr_open = true;
        ssi_log("APE connected");
        while (ssi.to_ape_count) {          /* what the modem said before the APE was there */
            SsiMsg *h = ssi.to_ape[ssi.to_ape_head];
            ssi.to_ape_head = (ssi.to_ape_head + 1) % SSI_MSGQ;
            ssi.to_ape_count--;
            uint8_t hdr[2] = { h->len & 0xff, h->len >> 8 };
            qemu_chr_fe_write_all(&ssi.chr, hdr, 2);
            qemu_chr_fe_write_all(&ssi.chr, h->data, h->len);
            g_free(h);
        }
    } else if (ev == CHR_EVENT_CLOSED) {
        ssi.chr_open = false;
        ssi_log("APE disconnected");
    }
}

/* machine reset (a warm reset of the modem: QMP system_reset, or the phone's reboot into flash mode): the APE peer
   starts over, as the real APE's link driver does when the modem restarts. Bug (2026-11-25): after a reset into the
   update agent (UPDAPP) the peer still had the link up and "started" from MCUSW's boot, so the agent's SSI set-up got
   no wake test, it never opened the link and the PC's flash-mode messages stayed queued. Messages from the PC that
   are still queued are kept and go out once the new link is up; the phone's are dropped; the media activate is
   redone. */
static void ssi_reset(void)
{
    if (!ssi.present) {
        return;
    }
    timer_del(ssi.kick);
    timer_del(ssi.dma_timer);
    timer_del(ssi.activate_timer);
    timer_del(wake.follow);
    ssi.link_up = ssi.started = false;
    memset(ssi.ssr, 0, sizeof ssi.ssr);
    memset(ssi.sst, 0, sizeof ssi.sst);
    memset(ssi.gdma, 0, sizeof ssi.gdma);
    ssi.ctrl_head = ssi.ctrl_count = 0;
    ssi.open_sent = ssi.ready = false;
    ssi.expect_words = 0;
    ssi.media_active = false;
    /* the phone's own queued messages are dropped (on a reboot into flash mode the application side restarts too;
       a SIM request from Symbian reached the update agent before this); the PC's stay */
    uint32_t kept = 0;
    for (uint32_t i = 0; i < ssi.to_cmt_count; i++) {
        SsiMsg *q = ssi.to_cmt[(ssi.to_cmt_head + i) % SSI_MSGQ];
        if (q->pc && ssi.flash_mode) {
            ssi.to_cmt[(ssi.to_cmt_head + kept++) % SSI_MSGQ] = q;
        } else if (q->pc && pcp.nheld < SSI_MSGQ) {
            /* a normal boot (the update agent's reset after flashing): the modem drops what comes before its SOS
               media is up, so the PC's message waits with the held ones. Bug (2026-11-26): it went out at link-up,
               the modem dropped it and the flasher's post-flash phase got no answer */
            pcp.held[pcp.nheld++] = q;
        } else {
            g_free(q);
        }
    }
    ssi.to_cmt_count = kept;
    if (pcp.rebooting) {
        pcp.rebooting = false;              /* the reset the REBOOT asked for: held messages wait for the new media */
        timer_del(pcp.reboot_timer);
    }
    ssi.dma_pending_ch = -1;
    wake.ca = wake.ac = true;
    wake.test = false;
    wake.en = wake.st = 0;
    ssi_log("reset: the link starts over");
}

static void ssi_install(MemoryRegion *sysmem, const char *chr)
{
    MemoryRegion *r = g_new0(MemoryRegion, 3);
    wake.follow = timer_new_ns(QEMU_CLOCK_VIRTUAL, wake_follow, NULL);
    memory_region_init_io(&r[0], NULL, &ssr_ops, NULL, "cmt.ssr", 0x100);
    memory_region_add_subregion(sysmem, SSI_SSR, &r[0]);
    memory_region_init_io(&r[1], NULL, &sst_ops, NULL, "cmt.sst", 0x100);
    memory_region_add_subregion(sysmem, SST_BASE, &r[1]);
    memory_region_init_io(&r[2], NULL, &gdma_ops, NULL, "cmt.gdma", sizeof ssi.gdma);
    memory_region_add_subregion(sysmem, GDMA_BASE, &r[2]);
    ssi.kick = timer_new_ms(QEMU_CLOCK_VIRTUAL, ssi_kick, NULL);
    ssi.dma_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, gdma_fire, NULL);
    ssi.activate_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, ssi_activate, NULL);
    ssi.present = true;
    if (strcmp(chr, "-")) {
        Chardev *c = qemu_chr_find(chr);
        if (!c) {
            error_report("n95-cmt: ssi: no chardev '%s' (-chardev ...,id=%s)", chr, chr);
            exit(1);
        }
        qemu_chr_fe_init(&ssi.chr, c, &error_fatal);
        qemu_chr_fe_set_handlers(&ssi.chr, ssi_can_receive, ssi_receive, ssi_chr_event, NULL, NULL, NULL, true);
        ssi.chr_on = true;
    }
}

/* ---- timed APE messages (tests) ---- */
typedef struct { uint8_t m[256]; unsigned n; QEMUTimer *t; } CmtLater;

static void ssi_from_ape(const uint8_t *m, uint32_t n);
static void later_fire(void *opaque)
{
    CmtLater *l = opaque;
    ssi_from_ape(l->m, l->n);
}

/* ---- timed writes to guest virtual memory (workarounds) ---- */
typedef struct { uint64_t vaddr, value; unsigned size; QEMUTimer *t; } CmtPoke;

static void poke_fire(void *opaque)
{
    CmtPoke *p = opaque;
    uint8_t b[4] = { p->value, p->value >> 8, p->value >> 16, p->value >> 24 };
    int r = cpu_memory_rw_debug(CPU(cmt.cpu), p->vaddr, b, p->size, true);
    if (cmt.log) {
        fprintf(cmt.log, "POKE %8.3f %08" PRIx64 " = %" PRIx64 " (%u bytes)%s\n",
                qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9, p->vaddr, p->value, p->size, r ? " FAILED" : "");
        fflush(cmt.log);
    }
}

/* ---- I2C controller (OMAP2 layout) with register-file slaves ---- */
#define I2C_MAX 4
typedef struct {
    uint8_t addr, reg, regs[256];
    bool present, first;
} CmtI2cDev;

typedef struct {
    uint32_t irq, ie, stat, cnt, con, sa, other[0x20];
    uint32_t left;                       /* bytes left in the transfer */
    bool active;                         /* a transfer is running (until ARDY or NACK) */
    bool moved;                          /* DATA moved a byte since the last ready bit was raised */
    QEMUTimer *nack_timer;               /* the address phase's NACK, a bus time after STT */
    int dev;                             /* index of the addressed slave, -1 none */
    CmtI2cDev devs[8];
} CmtI2c;

static CmtI2c *i2c_bus[I2C_MAX];
static int i2c_count;

static void i2c_update(CmtI2c *b)
{
    /* completion (AL, NACK, ARDY) interrupts whatever IE says: hal_i2c_rap.c polls XRDY/RRDY in the data phase,
       never writes IE (+0x04), and finishes a transfer in its interrupt handler (FUN_f01ba974: STAT bits ->
       handlers, each acknowledged by writing it back) [V: register log; IE semantics I] */
    if ((b->stat & 0x07) || (b->stat & b->ie & 0x601f)) {
        intc_raise(b->irq);
    } else {
        intc_lower(b->irq);
    }
}

/* the FIFO thresholds in BUF (+0x14): TX bits 5:0, RX bits 13:8, each + 1 bytes (OMAP3); 0 = one byte, the
   N95's FIFO-less use */
static uint32_t i2c_thr(CmtI2c *b, bool rx)
{
    return ((b->other[0x14 / 4] >> (rx ? 8 : 0)) & 0x3f) + 1;
}

/* data-phase ready bit: XRDY/RRDY while a whole threshold of bytes is left, XDR/RDR (0x4000/0x2000) for the last
   shorter chunk [V: N8 ISASW's RRDY handler FUN_c63ee2f2 reads the RX threshold (BUF) only when BUFSTAT holds that
   many, its RDR handler FUN_c63ee2a2 reads BUFSTAT's count] */
static uint32_t i2c_ready_bit(CmtI2c *b)
{
    bool rx = !(b->con & (1 << 9));
    return b->left >= i2c_thr(b, rx) ? (rx ? 0x08 : 0x10) : (rx ? 0x2000 : 0x4000);
}

static void i2c_nack(void *opaque)
{
    CmtI2c *b = opaque;
    b->stat |= 0x2 | 0x4;
    i2c_update(b);
}

static void i2c_start(CmtI2c *b)
{
    b->dev = -1;
    for (int i = 0; i < 8; i++) {
        if (b->devs[i].present && b->devs[i].addr == (b->sa & 0x7f)) {
            b->dev = i;
        }
    }
    b->left = b->cnt ? b->cnt : 1;
    if (b->dev < 0) {
        if (cmt.log) {
            fprintf(cmt.log, "I2C irq %#x: no device at %#x (NACK)\n", b->irq, b->sa & 0x7f);
        }
        /* NACK + ARDY a little later, as the address byte takes bus time [V: N8 ISASW's ARDY handler, on a NACK,
           re-issues the transfer once (FUN_c63edbfc) and then acknowledges ARDY; bug fixed: raised at once, the
           retry's ARDY was taken by that acknowledge, its NACK alone never completed the transfer and the charger
           probe at 0x6a (em_hal_cha_usb.c) waited forever] */
        b->con &= ~3u;
        b->active = false;
        timer_mod(b->nack_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 20000);
        return;
    } else {
        b->devs[b->dev].first = true;
        b->active = true;
        /* STT clears once the start condition is out (STP when the transfer ends) [V: N8 ISASW's hal_i2c, a
           repeated-start read, sets STT alone (CON 0x8481) and polls CON until STT drops; bug fixed: STT stayed
           set, the bq2415x read in MTC_CTRL_TASK's start-up spun forever] */
        b->con &= ~1u;
        b->stat |= i2c_ready_bit(b);     /* TX: XRDY / XDR, RX: RRDY / RDR */
        b->moved = false;
    }
    i2c_update(b);
}

/* a byte moved through DATA: the next XRDY/RRDY (or ARDY at the end) follows the driver's acknowledge of this
   one (STAT write), as the driver reads/writes DATA first and acknowledges after [V: register log] */
static void i2c_byte_done(CmtI2c *b)
{
    if (b->left) {
        b->left--;
    }
    b->moved = true;
}

static void i2c_next(CmtI2c *b)
{
    if (b->dev < 0 || !(b->con & 1 << 10)) {
        return;
    }
    if (!b->left) {
        if (!(b->stat & 0x4) && b->active) {
            b->stat |= 0x4;              /* ARDY: the transfer is complete */
            b->con &= ~3u;
            b->active = false;
        }
    } else if (!(b->stat & 0x6018) && b->moved) {
        /* the next chunk once this one moved: an acknowledge before the data (the N8's RDR handler acknowledges,
           then reads BUFSTAT's count [V: FUN_c63ee2a2]) must not raise it again (bug fixed: RDR came back at
           every acknowledge and the handler spun) */
        b->stat |= i2c_ready_bit(b);
        b->moved = false;
    }
}

static uint64_t i2c_read(void *opaque, hwaddr addr, unsigned size)
{
    CmtI2c *b = opaque;
    if (cmt.log && getenv("CMT_I2C_LOG") && addr != 0x08) {
        fprintf(cmt.log, "I2C %#x R +%02x (stat %04x)\n", b->irq, (unsigned)addr, b->stat);
    }
    switch (addr) {
    case 0x00: return 0x36;
    case 0x04: return b->ie;
    case 0x08: return b->stat;
    case 0x10: return 1;                 /* reset done */
    case 0x18: return b->cnt;
    case 0x1c: {
        uint32_t v = 0;
        if (b->dev >= 0 && b->active && !(b->con & (1 << 9)) && b->left) {   /* receiving, bytes left */
            CmtI2cDev *d = &b->devs[b->dev];
            v = d->regs[d->reg++];
            i2c_byte_done(b);
            if (b->left && size > 1) {   /* the second byte of the 16-bit DATA register (N95); an 8-bit access
                                            moves one byte (the N8's FIFO driver reads DATA bytewise [V]) */
                v |= (uint32_t)d->regs[d->reg++] << 8;
                i2c_byte_done(b);
            }
            if (!(b->stat & 0x6018)) {   /* read after the acknowledge: the end (ARDY) or the next chunk now */
                i2c_next(b);
                i2c_update(b);
            }
        }
        return v;
    }
    case 0x24: return b->con;
    case 0x2c: return b->sa;
    case 0x40:                           /* BUFSTAT (OMAP3 FIFO): RXSTAT 13:8 = bytes to read now, TXSTAT 5:0 = bytes
                                            the TX FIFO still holds (0: we send at once), FIFODEPTH 15:14 = 0 (8)
                                            [V: N8 ISASW's hal_i2c reads +0x40 before draining DATA; bug fixed: 0
                                            here made it drain the RX threshold (8 bytes) for a 1-byte read and its
                                            byte count ran to -7, the transfer never completed] */
        if (b->dev < 0 || !b->active) {
            return 0;
        }
        return (b->con & (1 << 9)) ? MIN(b->left, i2c_thr(b, false))
                                   : MIN(b->left, i2c_thr(b, true)) << 8;
    default: return addr < sizeof b->other ? b->other[addr / 4] : 0;
    }
}

static void i2c_write(void *opaque, hwaddr addr, uint64_t v, unsigned size)
{
    CmtI2c *b = opaque;
    if (cmt.log && getenv("CMT_I2C_LOG")) {
        fprintf(cmt.log, "I2C %#x W +%02x = %04x (stat %04x)\n", b->irq, (unsigned)addr, (unsigned)v, b->stat);
    }
    switch (addr) {
    case 0x04: b->ie = v; i2c_update(b); break;
    case 0x08:
        b->stat &= ~v;
        if (v & 0x6018) {
            i2c_next(b);                 /* XRDY/RRDY acknowledged: the next byte, or ARDY */
        }
        i2c_update(b);
        break;
    case 0x18: b->cnt = v & 0xffff; break;
    case 0x1c:
        if (b->dev >= 0 && b->active && (b->con & (1 << 9)) && b->left) {    /* sending, bytes left */
            CmtI2cDev *d = &b->devs[b->dev];
            for (int k = 0; k < (size > 1 ? 2 : 1) && b->left; k++) {   /* up to two bytes, low first */
                uint8_t byte = v >> (8 * k);
                if (d->first) {
                    d->reg = byte;
                    d->first = false;
                } else {
                    d->regs[d->reg++] = byte;
                }
                i2c_byte_done(b);
            }
            if (!(b->stat & 0x6018)) {   /* written after the acknowledge: the end or the next chunk now */
                i2c_next(b);
                i2c_update(b);
            }
        }
        break;
    case 0x24:
        b->con = v;
        if ((v & 1) && (v & (1 << 10))) {      /* STT in master mode */
            i2c_start(b);
        } else if (v & 2) {                     /* STP alone: the stop condition goes out at once */
            b->con &= ~2u;
        }
        break;
    case 0x2c: b->sa = v; break;
    default:
        if (addr < sizeof b->other) {
            b->other[addr / 4] = v;
        }
    }
}

static const MemoryRegionOps i2c_ops = {
    .read = i2c_read, .write = i2c_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/* ---- fake DSP on the MCU-DSP interface (MDI) ---- */
#define MDI_BASE     0x20040280u
#define PDRAM        0x30000000u
#define SDRAM        (dsp.sdram)                     /* N95 0x08000000, N8 0x10000000 (map "dsp sdram=") */
#define MDI0_DSP     0x140000u                       /* mdi0 in DSP addresses (SDRAM offsets) */
#define MDI0_SIZE    0x80000u
#define MDI_M2D      (dsp.m2d)                       /* N95 PDRAM + 0x3800, N8 + 0x3ce0 (map "dsp m2d=") */
#define MDI_D2M      (dsp.d2m)                       /* N95 PDRAM + 0x3c00, N8 + 0x3df0 (map "dsp d2m=") */

static struct {
    bool present, started;
    uint32_t pending, regs[0x20], hs_step, m2d_rd, d2m_wr, alloc;
    QEMUTimer *timer;
    QEMUTimer *boot_timer;                            /* "running": the boot interrupt again until answered */
    uint32_t raise_later;                             /* bits to raise when the timer fires */
    bool answer;                                      /* map "dsp answer": generic replies to every request */
    uint32_t sdram;                                   /* SDRAM base (the DSP's addresses are offsets in it) */
    uint32_t m2d, d2m;                                /* the mailbox rings (index word + 16 entries of 16 bytes) */
    bool n8fmt;                                       /* map "dsp fmt=n8": the N8's long-message entries */
    bool running;                                     /* map "dsp running": started by the boot loader (N8) */
    GArray *replies;                                  /* map "dspreply": CmtDspReply */
} dsp;

static uint32_t dsp_rd32(uint32_t a)
{
    uint32_t v = 0;
    address_space_read(&address_space_memory, a, MEMTXATTRS_UNSPECIFIED, &v, 4);
    return le32_to_cpu(v);
}

typedef struct { uint8_t res, id, rid, n, echo; uint8_t data[64]; } CmtDspReply;

static void dsp_wr32(uint32_t a, uint32_t v)
{
    v = cpu_to_le32(v);
    address_space_write(&address_space_memory, a, MEMTXATTRS_UNSPECIFIED, &v, 4);
}

static void dsp_raise(uint32_t bits)
{
    dsp.pending |= bits;
    for (int n = 0; n < 6; n++) {
        if (bits & (1u << n)) {
            intc_raise(0x12 + n);
        }
    }
}

static void dsp_raise_later(uint32_t bits)
{
    dsp.raise_later |= bits;
    timer_mod(dsp.timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 100000);    /* 100 us */
}

static void dsp_log(const char *dir, const uint8_t *m, uint32_t n)
{
    if (!cmt.log) {
        return;
    }
    fprintf(cmt.log, "DSP %8.3f %s len=%u:", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9, dir, n);
    for (uint32_t i = 0; i < n && i < 48; i++) {
        fprintf(cmt.log, " %02x", m[i]);
    }
    fputc('\n', cmt.log);
    fflush(cmt.log);
}

static void dsp_d2m_entry(uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3)
{
    uint32_t m = dsp_rd32(MDI_M2D);
    if (((dsp.d2m_wr - (m >> 16)) & 31) >= 16) {
        if (cmt.log) {
            fprintf(cmt.log, "DSP mailbox full: entry %08x dropped\n", w2);
        }
        return;
    }
    uint32_t slot = MDI_D2M + 4 + (dsp.d2m_wr & 15) * 16;
    dsp_wr32(slot, w0);
    dsp_wr32(slot + 4, w1);
    dsp_wr32(slot + 8, w2);
    dsp_wr32(slot + 12, w3);
    dsp.d2m_wr = (dsp.d2m_wr + 1) & 31;
    dsp_wr32(MDI_D2M, dsp.m2d_rd << 16 | dsp.d2m_wr);
    dsp_raise_later(0x02);                             /* intc 0x13: D2M has entries */
}

/* a PhoNet message (big-endian length at [4..5]) from the DSP to the MCU */
static void dsp_send(const uint8_t *b, uint32_t n)
{
    uint32_t sz = (n + 31) & ~31u;
    if (dsp.alloc + sz > MDI0_SIZE) {
        dsp.alloc = 0;                                 /* wrap: buffers are returned long before */
    }
    uint32_t addr = MDI0_DSP + dsp.alloc;
    dsp.alloc += sz;
    dsp_log("-> MCU", b, n);
    if (dsp.n8fmt) {
        /* the N8's form [V: ISASW's D2M reader FUN_c63cb5d4 -> FUN_c63cb562: flags bit 4 set or "hal_mdi.c 2570"
           asserts, word 0 = the buffer's first word byte-swapped (FUN_c63cb562 compares them), the frame from
           buffer + 4, length = BE bytes 4..5 of word 1 + 6; hal_mdi_send_deallocated_blocks (FUN_c63cba1c) returns
           buffers three per M2D entry (flags 0x19, sub 2) by that first word, byte-swapped, and reports an MDI
           error when two are equal]: the buffer's own DSP address, big-endian, then the frame. Bug fixed: a copy of
           the frame's first bytes there made every buffer look the same: "MCU MDI ERROR! func:
           hal_mdi_send_deallocated_blocks" and a reset */
        if (dsp.alloc > MDI0_SIZE) {
            dsp.alloc = sz;
            addr = MDI0_DSP;
        }
        uint8_t tag[4] = { addr >> 24, addr >> 16, addr >> 8, addr };
        address_space_write(&address_space_memory, SDRAM + addr, MEMTXATTRS_UNSPECIFIED, tag, 4);
        address_space_write(&address_space_memory, SDRAM + addr + 4, MEMTXATTRS_UNSPECIFIED, b, n);
        dsp.alloc += 32;
        dsp_d2m_entry(addr, b[4] | b[5] << 8 | b[6] << 16 | (uint32_t)b[7] << 24, 0x16000000u, addr);
        return;
    }
    address_space_write(&address_space_memory, SDRAM + addr, MEMTXATTRS_UNSPECIFIED, b, n);
    dsp_d2m_entry(b[0] | b[1] << 8 | b[2] << 16 | (uint32_t)b[3] << 24,
                  b[4] | b[5] << 8 | b[6] << 16 | (uint32_t)b[7] << 24, 0x06000000u, addr);
}

/* the map's "dspreply" line for a request (a whole PhoNet frame), if any: the answer to its sender */
static bool dsp_table_reply(const uint8_t *msg)
{
    for (guint i = 0; dsp.replies && i < dsp.replies->len; i++) {
        CmtDspReply *rp = &g_array_index(dsp.replies, CmtDspReply, i);
        if (rp->res == msg[3] && rp->id == msg[9]) {
            uint8_t r[80] = { 0x12, msg[2], 0x7c, msg[3], 0x00, 4 + rp->echo + rp->n, msg[7], msg[6], msg[8],
                              rp->rid };
            memcpy(r + 10, msg + 10, rp->echo);                 /* echo=N: the request's first N data bytes */
            memcpy(r + 10 + rp->echo, rp->data, rp->n);
            dsp_send(r, 10 + rp->echo + rp->n);
            return true;
        }
    }
    return false;
}

static void dsp_drain_m2d(void)
{
    uint32_t wr = dsp_rd32(MDI_M2D) & 0xffff;
    while (dsp.m2d_rd != wr) {
        uint32_t e = MDI_M2D + 4 + (dsp.m2d_rd & 15) * 16;
        uint32_t w0 = dsp_rd32(e), w1 = dsp_rd32(e + 4), w2 = dsp_rd32(e + 8), w3 = dsp_rd32(e + 12);
        uint32_t flags = w2 >> 24;
        if (flags == 0x18) {                           /* the MCU's config entry: the DSP is "up" */
            if (cmt.log) {
                fprintf(cmt.log, "DSP config %08x %08x %08x %08x\n", w0, w1, w2, w3);
            }
            static const uint8_t alive[] = { 0x12, 0x00, 0x7c, 0xda, 0x00, 0x06, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00 };
            dsp_send(alive, sizeof alive);
        } else if (flags == 0x06 || flags == 0x16) {   /* a long PhoNet message for the DSP (0x16: the N8's, frame
                                                          after a 4-byte copy of its start [I: as the DSP's]) */
            uint32_t len = ((w1 & 0xff) << 8 | (w1 >> 8 & 0xff)) + 6;
            uint8_t msg[512];
            address_space_read(&address_space_memory, SDRAM + w3 + (flags == 0x16 ? 4 : 0), MEMTXATTRS_UNSPECIFIED,
                               msg, MIN(len, sizeof msg));
            dsp_log("<- MCU", msg, MIN(len, sizeof msg));
            dsp_d2m_entry(w3, 0, 0x09020000u, 0);      /* the buffer back (flags 8|bit0, sub 2) */
            if (len >= 10) {
                dsp_table_reply(msg);
            }
            if (len >= 10 && dsp.answer && msg[9] != 0xf0) {   /* never answer a common message (f0 01 = the
                                                                   MCU's "not identified" for a bad reply) */
                /* a generic answer [I: the DSP's real replies are not known]: same resource, message id + 1,
                   transaction echoed, objects swapped, one status byte 0 (OK) */
                uint8_t r[12] = { 0x12, msg[2], 0x7c, msg[3], 0x00, 0x06, msg[7], msg[6], msg[8], msg[9] + 1,
                                  0x00, 0x00 };
                dsp_send(r, sizeof r);
            }
        } else {
            if (cmt.log) {
                fprintf(cmt.log, "DSP %8.3f entry flags %#x: %08x %08x %08x %08x\n",
                        qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9, flags, w0, w1, w2, w3);
            }
            if (flags == 0x04) {
                /* an inline message: the frame's bytes 0..3 in word 0, 4..7 in word 1 (length big-endian), the
                   transaction and message id in word 2's low bytes, up to 4 data bytes in word 3 [V: ISASW
                   forwards the phone's F3 30 (MmfAudioServer's DSP control) as 12 7c 6c f3 / 00 06 00 24 / 01 30 ..]:
                   answered from the map's dspreply lines */
                uint8_t m[14];
                for (int k = 0; k < 4; k++) {
                    m[k] = w0 >> (8 * k);
                    m[4 + k] = w1 >> (8 * k);
                    m[10 + k] = w3 >> (8 * k);
                }
                m[8] = w2;
                m[9] = w2 >> 8;
                if ((w0 >> 24) != 0xda && dsp_table_reply(m)) {
                    goto next;
                }
            }
            if (flags == 0x04 && (w0 >> 24) == 0xda) {
                /* an inline message for the DSP's resource 0xDA (its control/alive resource): answer with a
                   0xDA message from device 0x7c, which keeps the MDI watchdog (reset 9, FUN_f0121d2a) quiet [I] */
                static const uint8_t alive[] = { 0x12, 0x00, 0x7c, 0xda, 0x00, 0x06, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00 };
                dsp_send(alive, sizeof alive);
            }
        }
    next:
        dsp.m2d_rd = (dsp.m2d_rd + 1) & 31;
        dsp_wr32(MDI_D2M, dsp.m2d_rd << 16 | dsp.d2m_wr);
    }
    dsp_raise_later(0x08);                             /* intc 0x15: M2D space */
}

static void dsp_timer(void *opaque)
{
    uint32_t b = dsp.raise_later;
    dsp.raise_later = 0;
    dsp_raise(b);
}

/* a DSP started by the boot loader ("dsp running") signals "boot done" (line 0x17) until the MCU answers with
   doorbell bit 4: the MCU's MDI start-up clears the MDI interrupts first [V: N8 ISASW, the first 0x17 raised at
   reset was cleared before its handler FUN_c63cb746 was bound, MTC then reset with "Device 0x7c synchronization
   failed"]; repeating it is [I] (the real DSP's behaviour is not known) */
static void dsp_boot_repeat(void *opaque)
{
    if (dsp.started && dsp.hs_step == 0) {
        dsp_raise(0x20);
        timer_mod(dsp.boot_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 10 * SCALE_MS);
    }
}

static void dsp_start(void)
{
    dsp.started = true;
    dsp.hs_step = dsp.m2d_rd = dsp.d2m_wr = dsp.alloc = 0;
    if (cmt.log) {
        fprintf(cmt.log, "DSP %8.3f started\n", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9);
    }
    dsp_raise_later(0x20);                             /* intc 0x17 #1 */
    if (dsp.running) {
        timer_mod(dsp.boot_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 10 * SCALE_MS);
    }
}

static uint64_t mdi_read(void *opaque, hwaddr addr, unsigned size)
{
    return addr < sizeof dsp.regs ? dsp.regs[addr / 4] : 0;
}

static void mdi_write(void *opaque, hwaddr addr, uint64_t v, unsigned size)
{
    if (cmt.log && getenv("CMT_MDI_LOG")) {
        fprintf(cmt.log, "MDI %.6f W +%02x = %08x pc=%08x\n", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9,
                (unsigned)addr, (uint32_t)v, cmt_pc());
    }
    if (addr < sizeof dsp.regs) {
        dsp.regs[addr / 4] = v;
    }
    if (addr == 0x08) {                                /* interrupt clear */
        dsp.pending &= ~v;
        for (int n = 0; n < 16; n++) {
            if (v & (1u << n)) {
                intc_lower(0x12 + n);
            }
        }
    } else if (addr == 0x04 && (v & 0xc000)) {         /* the MCU's own software interrupts: bits 14/15 = lines
                                                           0x20/0x21 (the N8's ISASW "fiqueue" and delayed-function
                                                           queues, FUN_c66e40d0 writes 0x4000) */
        for (int n = 14; n < 16; n++) {
            if (v & (1u << n)) {
                intc_raise(0x12 + n);
            }
        }
    }
    if (addr == 0x04 && dsp.started) {                 /* doorbell */
        if ((v & 0x10) && dsp.hs_step < 2) {
            dsp.hs_step++;
            dsp_raise_later(0x20);                     /* intc 0x17 #2, #3 */
        }
        if (v & 0x01) {
            dsp_drain_m2d();
        }
    }
}

static const MemoryRegionOps mdi_ops = {
    .read = mdi_read, .write = mdi_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void dsp_install(MemoryRegion *sysmem)
{
    MemoryRegion *io = g_new0(MemoryRegion, 1);
    memory_region_init_io(io, NULL, &mdi_ops, NULL, "cmt.mdi", 0x80);
    memory_region_add_subregion(sysmem, MDI_BASE, io);
    dsp.timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, dsp_timer, NULL);
    dsp.boot_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, dsp_boot_repeat, NULL);
    dsp.present = dsp_on = true;
}

/* ---- CBUS controller and the chips behind it (register files) ---- */
static uint16_t retu_adc[32];
static uint32_t cbus_io[0x40];

static uint64_t cbus_read(void *opaque, hwaddr addr, unsigned size)
{
    if (addr == 0x08) {
        return 0;                       /* never busy: transfers complete at once */
    }
    return addr < sizeof cbus_io ? cbus_io[addr / 4] : 0;
}

/* map "retortc": Retu's RTC, seconds since its zero = virtual seconds + offset */
static struct {
    bool on;
    int64_t offset;                     /* seconds */
} retu_rtc;

static uint64_t retu_rtc_now(void)
{
    return (uint64_t)(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / NANOSECONDS_PER_SECOND + retu_rtc.offset);
}

static uint16_t retu_rtc_read(unsigned reg)
{
    uint64_t t = retu_rtc_now();
    if (reg == 0x03) {
        return ((t / 86400) & 0xff) << 8 | (t % 60);
    }
    return ((t / 3600) % 24) << 8 | ((t / 60) % 60);      /* 0x04 */
}

static void retu_rtc_write(unsigned reg, uint16_t v)
{
    uint64_t t = retu_rtc_now(), want;
    if (reg == 0x03) {                  /* days and seconds; hours and minutes kept */
        want = (uint64_t)(v >> 8) * 86400 + (t % 86400) / 60 * 60 + MIN(v & 0xff, 59);
    } else {                            /* hours and minutes; days kept, seconds 0 */
        want = t / 86400 * 86400 + MIN(v >> 8, 23) * 3600 + MIN(v & 0xff, 59) * 60;
    }
    retu_rtc.offset += (int64_t)want - (int64_t)t;
}

/* map "retuirq": Retu's interrupt status/mask and its SIM timer */
static struct {
    bool on;
    int line;
    uint32_t hz;
    QEMUTimer *sim_timer;
} retu_irq;

static void retu_irq_update(void)
{
    if (!retu_irq.on) {
        return;
    }
    if (cbus_regs[1][1] & ~cbus_regs[1][2]) {
        intc_raise(retu_irq.line);
    } else {
        intc_lower(retu_irq.line);
    }
}

static void retu_sim_timer_expire(void *opaque)
{
    cbus_regs[1][1] |= 0x0400;          /* event 5: SIM timer expired (no card answered: no ATR) */
    if (cmt.log) {
        fprintf(cmt.log, "RETU %8.3f SIM timer expired: event 5\n", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9);
    }
    retu_irq_update();
}

/* a Retu register write (CBUS device 1) after it is stored (reg 0x01, status, is write-1-to-clear: cbus_write):
   interrupt and SIM timer side effects */
static void retu_written(unsigned reg, uint16_t v)
{
    if (!retu_irq.on) {
        return;
    }
    if (reg == 0x1c) {           /* SIM control: power on (bit 3, level shifter) starts the timer */
        if (!v) {
            timer_del(retu_irq.sim_timer);
        } else if ((v & 0x08) && cbus_regs[1][0x1d] && retu_irq.hz) {
            timer_mod_ns(retu_irq.sim_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                         muldiv64(cbus_regs[1][0x1d], NANOSECONDS_PER_SECOND, retu_irq.hz));
        }
    }
    retu_irq_update();
}

static void cbus_write(void *opaque, hwaddr addr, uint64_t v, unsigned size)
{
    if (addr >= sizeof cbus_io) {
        return;
    }
    cbus_io[addr / 4] = v;
    unsigned dev = (v >> 6) & 7, reg = v & 0x1f;
    if (addr == 0x18) {                 /* read: the value appears in the data register */
        static uint8_t seen[8][32];
        cbus_io[0x20 / 4] = cbus_regs[dev][reg];
        if (cmt.log && getenv("SYBORG_CMT_CBUSLOG") && seen[dev][reg] < 3) {   /* which registers firmware reads */
            seen[dev][reg]++;
            fprintf(cmt.log, "CBUS  read dev %u reg 0x%02x = 0x%04x (pc %08x)\n", dev, reg, cbus_regs[dev][reg],
                    current_cpu ? (uint32_t)cpu_env(current_cpu)->regs[15] : 0);
        }
        if (dev == 1 && (reg == 0x03 || reg == 0x04) && retu_rtc.on) {
            cbus_io[0x20 / 4] = retu_rtc_read(reg);
        }
        if (dev == 1 && reg == 0x08) {  /* Retu ADC: channel bits | that channel's result */
            static uint8_t logged[32];
            unsigned ch = (cbus_regs[1][8] >> 10) & 0x1f;
            cbus_io[0x20 / 4] = (cbus_regs[1][8] & 0x7c00) | (retu_adc[ch] & 0x3ff);
            if (cmt.log && logged[ch] < 2) {    /* which channels the firmware measures (first reads only) */
                logged[ch]++;
                fprintf(cmt.log, "ADC   ch %u read -> 0x%03x (pc %08x)\n", ch, retu_adc[ch] & 0x3ff,
                        current_cpu ? (uint32_t)cpu_env(current_cpu)->regs[15] : 0);
            }
        }
    } else if (addr == 0x1c) {          /* write the data register's value */
        if (dev == 1 && reg == 0x01 && retu_irq.on) {
            cbus_regs[1][1] &= ~cbus_io[0x20 / 4];      /* interrupt status: write 1 to clear */
        } else if (dev == 1 && (reg == 0x03 || reg == 0x04) && retu_rtc.on) {
            retu_rtc_write(reg, cbus_io[0x20 / 4]);
        } else {
            cbus_regs[dev][reg] = cbus_io[0x20 / 4];
        }
        if (dev == 1) {
            retu_written(reg, cbus_io[0x20 / 4]);
        }
        if (dev == 1 && reg == 0x17 && !(cbus_io[0x20 / 4] & 0xffff)) {
            /* Retu watchdog (reg 0x17: the period, kicked with 0x20 every few seconds) set to 0 = expire now: Retu
               cuts the phone's power. MTC does it at the end of MTC_POWER_OFF_REQ [V access log]. The machine
               stops; a linked phone sees its link close and powers off too (syborg-modem) */
            if (cmt.log) {
                fprintf(cmt.log, "Retu watchdog expired (reg 0x17 = 0): power off\n");
                fflush(cmt.log);
            }
            qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
        }
    } else {
        return;
    }
    if (cmt.log) {
        fprintf(cmt.log, "CBUS %c dev=%u reg=0x%02x v=%04x pc=%08x\n", addr == 0x18 ? 'R' : 'W', dev, reg,
                cbus_io[0x20 / 4] & 0xffff, cmt_pc());
        fflush(cmt.log);
    }
}

static const MemoryRegionOps cbus_ops = {
    .read = cbus_read,
    .write = cbus_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/* ---- boot ROM security service (high-level) ---- */
#define BOOTROM_IO 0xfffff000u
#define BOOTROM_BASE 0xfffd0000u        /* the boot ROM window: 0xfffd0000 .. the IO page */
#define BOOTROM_SIZE (BOOTROM_IO - BOOTROM_BASE)
static uint8_t *bootrom_mem;
/* where the stubs reach the host: the IO page by default; map "bootrom-io ADDR" puts a copy of the window inside
   a ROM page instead [V: the 6630's MCUSW maps the ROM's pages around its service but leaves 0xfffff000 invalid
   (fine-table entries 0x80): its first ROM call aborted in our stub] */
static uint32_t bootrom_io = BOOTROM_IO;
static void host_init(void);
static uint32_t host_irq(void);
static uint32_t host_rx(void);
static uint32_t host_rxcopy(uint32_t dest);
static void host_fault(uint32_t type, uint32_t lr, uint32_t spsr, uint32_t sp);
static uint32_t host_sos_call(int k, uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3);
static uint32_t bootrom_regs[4];

static uint32_t bootrom_entry;

static uint32_t bootrom_call(void)
{
    uint8_t id[16] = { 0 };
    uint32_t r0 = bootrom_regs[0], r1 = bootrom_regs[1], r2 = bootrom_regs[2], r3 = bootrom_regs[3];
    uint32_t ret = 0;
    const char *what = "unknown entry: answered 0";
    unsigned fn = 0;
    if (usbrom_call(&bootrom_entry, r0, r1, r2, r3, &ret)) {
        return ret;
    }
    if (bootrom_entry == HOST_INIT) {
        host_init();
        return 0;
    }
    if (bootrom_entry == HOST_IRQ) {
        return host_irq();
    }
    if (bootrom_entry == HOST_RX) {
        return host_rx();
    }
    if (bootrom_entry == HOST_RXCOPY) {
        return host_rxcopy(r0);
    }
    if (bootrom_entry == HOST_FAULT) {
        host_fault(r0, r1, r2, r3);
        return 0;
    }
    if (bootrom_entry >= HOST_SOS && bootrom_entry < HOST_SOS + 0x40 * HOST_SOS_N) {
        return host_sos_call((bootrom_entry - HOST_SOS) / 0x40, r0, r1, r2, r3);
    }
    if (bootrom_entry == HOST_RETURN) {
        if (cmt.log) {
            fprintf(cmt.log, "HOST partner OS returned to its host: r0=%08x r1=%08x r2=%08x r3=%08x\n", r0, r1, r2, r3);
            fflush(cmt.log);
        }
        return r0;
    }
    if (bootrom_entry == 0xfffd120d) {
        /* the N8's RAPUYAMA ROM service (ADA FUN_300016d4 calls 0xfffd1209 + 4 for chip 0x1107): r1 points to
           {function, a1, a2}; function 0x1f = authenticate the image at a1 (ADA: NLoader in SDRAM) [V caller] */
        uint32_t a[6] = { 0 };
        if (current_cpu) {
            cpu_memory_rw_debug(current_cpu, r1, a, sizeof a, false);
        }
        fn = a[0];
        if (fn == 0x1f && a[4] && a[5] == 2 && current_cpu) {   /* the PA form; the 701/808 ADA passes more words */
            /* a protected-application (PA) call {0x1f, PA image, 0, in, out, 2} (ISASW FUN_c6363afe through the
               gate 0xc6364728) [V]: in+2 = the PA command, out[0] = the PA status (u32, 1 = OK), the result
               after it. Command 0x16 of PA_SL3 = lock info for lock type in[8]: out[4] = lock status (0 =
               unlocked) [V: srvsec FUN_c635bab4 builds PN_SECURITY 0x68 from it: byte 10 = 1 only when the HAL
               status (our return) and the PA status are both 1]. Bug fixed: out left 0, the phone's NOKIATSY got
               lock info status 0 and the linked N8 shut down (system state 117). Other commands: status 0 [I] */
            uint8_t in[0x2c] = { 0 }, out[8] = { 0 };
            static const uint8_t code12345[10] = { '1', 0, '2', 0, '3', 0, '4', 0, '5', 0 };
            cpu_memory_rw_debug(current_cpu, a[3], in, sizeof in, false);
            if (in[2] == 0x16 && !(in[4] | in[5] | in[6] | in[7])) {     /* srvsec sets in+4 = 0; another PA's
                                                                           command 0x16 carries data there */
                out[0] = 1;
                cpu_memory_rw_debug(current_cpu, a[4], out, sizeof out, true);
                what = "PA command 0x16 (PA_SL3 lock info): OK, unlocked";
            } else if (in[2] == 0x17 && in[0x28] <= 0x20 && !(in[0x28] & 1)) {   /* the code form */
                /* PA_SL3 command 0x17 = verify the security code (srvsec FUN_c6354d04 via FUN_c6363b6e) [V]: in+8
                   = the code in UTF-16, in+0x28 = its length in bytes; out[0] = 1 accepted, 0x55 blocked, anything
                   else wrong (PN_SECURITY 08 09 cause 6, five wrong ones block the code). The phone's own code
                   storage is not modelled: the factory code 12345 is accepted [I]. Bug fixed: status 0 for every
                   code, the phone's own check of the default code failed and the linked N8 asked for the lock code
                   at start-up */
                bool ok = in[0x28] == sizeof code12345 && !memcmp(in + 8, code12345, sizeof code12345);
                out[0] = ok ? 1 : 0;
                cpu_memory_rw_debug(current_cpu, a[4], out, sizeof out, true);
                what = ok ? "PA command 0x17 (PA_SL3 code verify): 12345, OK" : "PA command 0x17 (PA_SL3 code "
                       "verify): wrong code";
            } else {
                what = "PA command: not modelled (PA status 0)";
            }
            ret = 1;
            if (cmt.log) {
                fprintf(cmt.log, "BOOTROM PA call image=%08x cmd=%02x in=%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x\n",
                        a[1], in[2], in[0], in[1], in[2], in[3], in[4], in[5], in[6], in[7], in[8], in[9], in[10],
                        in[11]);
            }
        } else if (fn == 0x1f) {
            ret = 1;
            what = "authenticate image: OK";
        } else {
            what = "unknown function: answered 0";
        }
        if (cmt.log) {
            fprintf(cmt.log, "BOOTROM %08x fn=0x%02x a1=%08x a2=%08x r0=%08x -> %u (%s)\n", bootrom_entry, fn,
                    a[1], a[2], r0, ret, what);
            fflush(cmt.log);
        }
        return ret;
    }
    /* the security service of the N95's RAP3G at 0xffff1209; the N8's RAPUYAMA ROM has the same form at
       0xfffd1209 (its bootstrap authenticates the partner OS ISASW with function 0x14, FUN_10902aa8) */
    if (bootrom_entry == 0xffff1209 || bootrom_entry == 0xfffd1209) {
        /* r0 is physical (a ROM service takes physical pointers): the 6630's MCUSW calls it with its MMU on and
           r0 = a service id in flash at PA 0x005033be [V]; read through the MMU it came back as zeros */
        address_space_read(&address_space_memory, r0, MEMTXATTRS_UNSPECIFIED, id, sizeof id);
        fn = id[14] | id[15] << 8;
        if (fn == 0x14) {   /* authenticate the BB5 image whose header is at r2 (NOLO FUN_080a1ce4): 1 = OK */
            const char *why;
            ret = cmt_auth_image(r2, &why);
            what = ret ? "authenticate image: OK" : why;
        } else if (fn == 0x18 && r1 == 0x1f && r2) {
            /* the 6630's security server (srvsec) reads a secure value: r2 (physical) gets one word, used by the
               caller only when the status is 1 [V: MCUSW 0xf037dc0c -> 0xf03b5cbe]; unanswered, MCUSW reset in
               os_init. The value 0 [I: what the secure side keeps there] */
            uint32_t zero = 0;
            address_space_write(&address_space_memory, r2, MEMTXATTRS_UNSPECIFIED, &zero, 4);
            ret = 1;
            what = "secure value read: 0";
        } else {
            what = "unknown function: answered 0";
        }
    }
    if (cmt.log) {
        fprintf(cmt.log, "BOOTROM %08x fn=0x%02x id=", bootrom_entry, fn);
        for (int i = 0; i < 12; i++) {
            fprintf(cmt.log, "%02x", id[i]);
        }
        fprintf(cmt.log, " r0=%08x r1=%08x r2=%08x r3=%08x -> %u (%s)\n", r0, r1, r2, r3, ret, what);
        fflush(cmt.log);
    }
    return ret;
}

/* the secure-call gate: bootrom_regs[0] = r4 (service id, physical), [1] = r5 (args, physical), [2] = sp */
static uint32_t bootrom_pa_call(void)
{
    uint8_t id[16] = { 0 };
    uint32_t a[3] = { 0 }, b[4][4] = { { 0 } };
    if (current_cpu) {
        cpu_memory_rw_debug(current_cpu, bootrom_regs[0], id, sizeof id, false);
        cpu_memory_rw_debug(current_cpu, bootrom_regs[1], a, sizeof a, false);
        for (int i = 0; i < 3; i++) {          /* the words an argument points to, when it is an address */
            if (a[i] >= 0x1000) {
                cpu_memory_rw_debug(current_cpu, a[i], b[i], sizeof b[i], false);
            }
        }
    }
    unsigned fn = id[14] | id[15] << 8;
    uint32_t ret = 0;
    const char *what = "not modelled: answered 0";
    if (fn == 0x14) {   /* authenticate the BB5 image whose header is at a2 (MCUSW: DSP0, hal_mdi.c): 1 = OK */
        const char *why;
        ret = cmt_auth_image(a[1], &why);
        what = ret ? "authenticate image: OK" : why;
    }
    if (cmt.log) {
        fprintf(cmt.log, "PACALL fn=0x%02x id=", fn);
        for (int i = 0; i < 12; i++) {
            fprintf(cmt.log, "%02x", id[i]);
        }
        fprintf(cmt.log, " a1=%08x a2=%08x a3=%08x", a[0], a[1], a[2]);
        for (int i = 0; i < 3; i++) {
            if (a[i] >= 0x1000) {
                fprintf(cmt.log, " [a%d: %08x %08x %08x %08x]", i + 1, b[i][0], b[i][1], b[i][2], b[i][3]);
            }
        }
        uint32_t st[48] = { 0 };                /* the stack: code addresses on it = the callers (Thumb: odd) */
        if (current_cpu) {
            cpu_memory_rw_debug(current_cpu, bootrom_regs[2], st, sizeof st, false);
        }
        fprintf(cmt.log, " id12=%02x%02x sp=%08x callers", id[12], id[13], bootrom_regs[2]);
        for (int i = 0; i < 48; i++) {
            if ((st[i] >> 20) == 0xf01 && (st[i] & 1)) {
                fprintf(cmt.log, " %08x", st[i]);
            }
        }
        fprintf(cmt.log, " -> %u (%s)\n", ret, what);
        fflush(cmt.log);
    }
    return ret;
}


/* ---- the partner-OS host (map "start"; tools/cmt/n8host.S calls these stubs) ---- */
static void host_build_table(void)
{
        /* MB-aligned ranges as sections, others as 4 KB small pages in coarse tables after the L1 table */
        uint32_t *l1 = g_new0(uint32_t, 4096);
        uint32_t l2next = cmt_start.ttbr + 0x4000;
        for (guint i = 0; cmt_sections && i < cmt_sections->len; i++) {
            CmtSection *sc = &g_array_index(cmt_sections, CmtSection, i);
            bool aligned = !((sc->va | sc->pa | sc->size) & 0xfffff);
            for (uint32_t o = 0; o < sc->size; o += aligned ? 0x100000 : 0x1000) {
                uint32_t va = sc->va + o, pa = sc->pa + o;
                if (aligned) {
                    l1[va >> 20] = (pa & 0xfff00000u) | 0xc02;
                    continue;
                }
                if ((l1[va >> 20] & 3) != 1) {          /* a coarse table for this MB: it inherits a section that
                                                           mapped the MB before (bug: the ROM pages at 0xc6070000
                                                           unmapped the rest of the peripheral MB) */
                    uint32_t pt[256] = { 0 };
                    if ((l1[va >> 20] & 3) == 2) {
                        for (int k = 0; k < 256; k++) {
                            pt[k] = ((l1[va >> 20] & 0xfff00000u) + (k << 12)) | 0xff2;
                        }
                    }
                    address_space_write(&address_space_memory, l2next, MEMTXATTRS_UNSPECIFIED, pt, sizeof pt);
                    l1[va >> 20] = l2next | 0x1;
                    l2next += 0x400;
                }
                uint32_t pte = (pa & 0xfffff000u) | 0xff2;   /* small page, AP 11 in all four subpages */
                address_space_write(&address_space_memory, (l1[va >> 20] & 0xfffffc00u) + ((va >> 12) & 0xff) * 4,
                                    MEMTXATTRS_UNSPECIFIED, &pte, 4);
            }
        }
        l1[0xfff] = 0xfff00000u | 0xc02;
        address_space_write(&address_space_memory, cmt_start.ttbr, MEMTXATTRS_UNSPECIFIED, l1, 4096 * 4);
        g_free(l1);
}

static uint32_t host_lin2phys(uint32_t va)
{
    for (guint i = 0; cmt_sections && i < cmt_sections->len; i++) {
        CmtSection *sc = &g_array_index(cmt_sections, CmtSection, i);
        if (va - sc->va < sc->size) {
            return sc->pa + (va - sc->va);
        }
    }
    return 0xffffffffu;
}

static void isil_log(const char *dir, const uint8_t *m, uint32_t n)
{
    if (!cmt.log) {
        return;
    }
    fprintf(cmt.log, "ISI %s res=%02x tid=%02x id=%02x robj=%02x sobj=%02x len=%u:", dir,
            n > 3 ? m[3] : 0, n > 8 ? m[8] : 0, n > 9 ? m[9] : 0, n > 6 ? m[6] : 0, n > 7 ? m[7] : 0, n);
    for (uint32_t i = 0; i < n && i < 64; i++) {
        fprintf(cmt.log, " %02x", m[i]);
    }
    fputc('\n', cmt.log);
    fflush(cmt.log);
}

static int isil_can_receive(void *opaque)
{
    return sizeof isil.rx - isil.rxlen;
}

static void isil_receive(void *opaque, const uint8_t *buf, int size)
{
    memcpy(isil.rx + isil.rxlen, buf, size);
    isil.rxlen += size;
    while (isil.rxlen >= 2) {
        uint32_t n = isil.rx[0] | isil.rx[1] << 8;
        if (n == 0 || n > ISIL_MAX) {
            isil.rxlen = 0;
            return;
        }
        if (isil.rxlen < 2 + n) {
            return;
        }
        if (isil.count < ISIL_Q) {
            uint32_t slot = (isil.head + isil.count) % ISIL_Q;
            memcpy(isil.q[slot], isil.rx + 2, n);
            isil.qlen[slot] = n;
            isil.count++;
            isil_log("APE->CMT queued", isil.rx + 2, n);
            intc_raise(HOST_RX_LINE);
        } else {
            isil.dropped++;
        }
        memmove(isil.rx, isil.rx + 2 + n, isil.rxlen - 2 - n);
        isil.rxlen -= 2 + n;
    }
}

static void isil_event(void *opaque, QEMUChrEvent event)
{
    if (event == CHR_EVENT_OPENED) {
        isil.connected = true;
    } else if (event == CHR_EVENT_CLOSED && isil.connected) {
        if (cmt.log) {
            fprintf(cmt.log, "ISILINK the phone closed the link\n");
        }
        isil.connected = false;
    }
}

/* the host program's HOST_RX: the length of the next message from the phone (it then allocates an ISA block of
   that size with isa_dispatcher +0x34, as DSisaExtension::AllocateBlock does through sisa_wrapper 8012b74c) */
static uint32_t host_rx(void)
{
    if (isil.count && isil.hold && !isil.up && !isil.qraw[isil.head]) {
        return 0;                       /* held until MTC_STATE_INFO_IND went out (isil_send) */
    }
    return isil.count ? isil.qlen[isil.head] : 0;
}

/* HOST_RXCOPY: the message into the ISA block at dest (virtual), dropped from the queue */
static uint32_t host_rxcopy(uint32_t dest)
{
    if (!isil.count) {
        return 0;
    }
    uint32_t slot = isil.head;
    isil.head = (isil.head + 1) % ISIL_Q;
    isil.count--;
    if (!dest) {
        isil.dropped++;
        if (cmt.log) {
            fprintf(cmt.log, "ISILINK no ISA block for a %u-byte message: dropped\n", isil.qlen[slot]);
        }
        return 0;
    }
    /* the media byte: 0x15 = the SOS media, Symbian's side of ISASW [V: its receive, isa_dispatcher +0x30 =
       FUN_c6353072, checks byte 0 = 0x15 and sender 0x6c; the SOS media task FUN_c6352b3e/FUN_c6352ab8 takes media
       control with media id 0x15]; the router learns from it where the sender device (the phone's 0x6c) lives, so
       the answers come back through the SOS media and sos 0x14. syborg-modem's link sends 0 (bug: with 0 every
       request was taken and nothing answered) */
    if (!isil.qraw[slot]) {
        isil.q[slot][0] = isil.media;
    }
    isil.qraw[slot] = false;
    if (current_cpu) {
        cpu_memory_rw_debug(current_cpu, dest, isil.q[slot], isil.qlen[slot], true);
    }
    isil.in++;
    isil_log("APE->CMT", isil.q[slot], isil.qlen[slot]);
    if (isil.qlen[slot] >= 10 && isil.q[slot][3] == 0x15 && isil.q[slot][9] == 0x03) {
        keepsync_write();               /* MTC_POWER_OFF_REQ: what the phone's flash keeps of the modem's memory */
    }
    return dest;
}

/* map "keepsync": the kept memory as the phone's flash has it, written when the phone asks for power off. Bug
   (2026-11-27): saved as ISASW left it at its power off, the 808's PMM drive made the next start fail: ISASW's
   self-test server answered the phone's SELFTEST status request (35 00) with an empty message and reset the modem
   (reset generate 13); a drive copied when MTC_POWER_OFF_REQ arrives starts cleanly [V: both drives booted linked;
   I: that the phone's PMM handler syncs no later, Symbian shutting down] */
static void keepsync_write(void)
{
    for (int i = 0; i < keepsync_n; i++) {
        g_autofree uint8_t *buf = g_malloc(keepsync[i].size);
        g_autofree char *tmp = g_strdup_printf("%s.new", keepsync[i].file);
        address_space_read(&address_space_memory, keepsync[i].base, MEMTXATTRS_UNSPECIFIED, buf, keepsync[i].size);
        if (g_file_set_contents(tmp, (const char *)buf, keepsync[i].size, NULL) && !rename(tmp, keepsync[i].file)) {
            if (cmt.log) {
                fprintf(cmt.log, "KEEPSYNC %08x+%x -> %s (MTC_POWER_OFF_REQ)\n", keepsync[i].base, keepsync[i].size,
                        keepsync[i].file);
                fflush(cmt.log);
            }
        }
    }
}

/* sos slot 0x14: a message from the partner OS to the phone */
static void isil_send(const uint8_t *m, uint32_t n)
{
    if (!isil.up && n >= 10 && m[3] == 0x15 && m[9] == 0xc0) {
        /* MTC_STATE_INFO_IND: ISASW's servers exist; held phone messages go in now (map "isihold") [V: sent
           before, the phone's start-up requests got "f0 14" (entity not reachable) from the router; on the phone
           Symbian starts the partner OS before its own servers ask anything [I]] */
        isil.up = true;
        if (isil.count) {
            intc_raise(HOST_RX_LINE);
        }
        if (cmt.log) {
            fprintf(cmt.log, "ISILINK partner OS up (MTC_STATE_INFO_IND): %u held messages go in\n", isil.count);
        }
    }
    isil.out++;
    isil_log("CMT->APE", m, n);
    if (isil.present && qemu_chr_fe_backend_connected(&isil.chr)) {
        uint8_t hdr[2] = { n & 0xff, n >> 8 };
        qemu_chr_fe_write_all(&isil.chr, hdr, 2);
        qemu_chr_fe_write_all(&isil.chr, m, n);
    }
}

static void host_init(void)
{
    host_build_table();
    /* the vector table the host program carries, at 0xffff0000 (SCTLR.V) */
    address_space_read(&address_space_memory, HOST_VECTORS, MEMTXATTRS_UNSPECIFIED,
                       bootrom_mem + (0xffff0000u - BOOTROM_BASE), 0x40);
    /* the sos_dispatcher table: slot k -> stub k */
    uint32_t tab[HOST_SOS_N], zero = 0;
    for (int k = 0; k < HOST_SOS_N; k++) {
        tab[k] = HOST_SOS + 0x40 * k;
    }
    address_space_write(&address_space_memory, HOST_SOS_TABLE, MEMTXATTRS_UNSPECIFIED, tab, sizeof tab);
    address_space_write(&address_space_memory, HOST_ISAPTR, MEMTXATTRS_UNSPECIFIED, &zero, 4);
    /* hw_conf record 0x0b {sos table, isa pointer word} before the end record (id 2), as Symbian adds it
       [V: docs/research/n8-sos-dispatcher.md: bse_sisa FUN_c63efbf8] */
    uint32_t a = cmt_start.r[2];
    for (int i = 0; i < 64; i++) {
        uint32_t h[2];
        address_space_read(&address_space_memory, a, MEMTXATTRS_UNSPECIFIED, h, 8);
        if (h[0] == 2 || h[1] < 8 || h[1] > 0x1000) {
            uint32_t rec[4] = { 0x0b, 0x10, HOST_SOS_TABLE, HOST_ISAPTR }, at = a;
            address_space_write(&address_space_memory, at, MEMTXATTRS_UNSPECIFIED, rec, sizeof rec);
            at += sizeof rec;
            for (guint i = 0; host_records && i < host_records->len;) {    /* map "hwconf" records */
                uint32_t id = g_array_index(host_records, uint32_t, i), cnt = g_array_index(host_records, uint32_t, i + 1);
                uint32_t hd[2] = { id, 8 + 4 * cnt };
                address_space_write(&address_space_memory, at, MEMTXATTRS_UNSPECIFIED, hd, 8);
                address_space_write(&address_space_memory, at + 8, MEMTXATTRS_UNSPECIFIED,
                                    &g_array_index(host_records, uint32_t, i + 2), 4 * cnt);
                at += 8 + 4 * cnt;
                i += 2 + cnt;
            }
            uint32_t end[2] = { 2, 8 };
            address_space_write(&address_space_memory, at, MEMTXATTRS_UNSPECIFIED, end, 8);
            break;
        }
        a += (h[1] + 3) & ~3u;
    }
    uint32_t prm[7] = { cmt_start.r[0], cmt_start.r[1], cmt_start.r[2], cmt_start.r[3], cmt_start.entry,
                        cmt_start.sp, cmt_start.ttbr };
    address_space_write(&address_space_memory, HOST_PARAMS, MEMTXATTRS_UNSPECIFIED, prm, sizeof prm);
    intc.on = true;                     /* the host's interrupt controller (map "intc"): lines by RAPU number */
    intc_update();
    if (cmt.log) {
        fprintf(cmt.log, "HOST init: table at %08x, record 0x0b at %08x, entry %08x\n", cmt_start.ttbr, a,
                cmt_start.entry);
    }
}

static const char *const host_sos_names[HOST_SOS_N] = {
    [0] = "irq bind", [1] = "irq bind 2", [2] = "reset generate", [3] = "linear to physical", [4] = "isa idle",
    [5] = "isi send", [6] = "dma alloc", [7] = "dma free", [8] = "power off", [11] = "sleep test",
    [19] = "reset reason", [22] = "clean dcache", [23] = "invalidate icache", [24] = "invalidate dcache",
    [25] = "clean dcache area", [26] = "clean+invalidate dcache area", [27] = "gpio irq bind", [28] = "slot 0x70",
    [29] = "power request", [30] = "symbian handler" };

static uint32_t host_sos_call(int k, uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3)
{
    uint32_t ret = 0;
    bool quiet = k == 3 || (k >= 22 && k <= 26) || k == 4;
    switch (k) {
    case 0: case 1:                     /* bind(irq, isr, prio): isr 0 = unbind */
        if (r0 < 512) {
            host_isr[r0] = r1;
            if (r0 < INTC_N) {
                intc.enabled[r0] = r1 != 0;
                intc_update();
            }
        }
        break;
    case 3:
        ret = host_lin2phys(r0);
        break;
    case 5: {                           /* send an ISI message to Symbian: a PhoNet frame, length (bytes 4-5, little
                                           endian: ISASW and syborg-modem's link both keep it in host order [V: the
                                           router FUN_c63cdc18 reads *(u16 *)(msg + 4) + 6]) + 6 bytes of header */
        uint8_t m[ISIL_MAX], h[6] = { 0 };
        uint32_t len = 0;
        if (current_cpu) {
            cpu_memory_rw_debug(current_cpu, r0, h, 6, false);
            len = MIN((uint32_t)(h[4] | h[5] << 8) + 6, sizeof m);
            cpu_memory_rw_debug(current_cpu, r0, m, len, false);
        }
        isil_send(m, len);
        break;
    }
    case 6:                             /* GDMA channel alloc: the first free of 0..5 */
        ret = 0xffffffffu;
        for (int c = 0; c < 6; c++) {
            if (!(host_dma_used & (1u << c))) {
                host_dma_used |= 1u << c;
                ret = c;
                break;
            }
        }
        break;
    case 7:
        if (r0 < 6) {
            host_dma_used &= ~(1u << r0);
        }
        break;
    case 2: case 8:                     /* reset generate / power off: the modem asks its host to end it */
        if (cmt.log) {
            fprintf(cmt.log, "HOST %s (%08x): power off\n", host_sos_names[k], r0);
            fflush(cmt.log);
        }
        /* the cause tells a reset from a power off (QMP SHUTDOWN reason guest-reset / guest-shutdown): linked
           (probe.py serve_link) a reset generate restarts the whole phone, as Symbian's Restart.exe asks; a power
           off leaves it off */
        qemu_system_shutdown_request(k == 2 ? SHUTDOWN_CAUSE_GUEST_RESET : SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
        break;
    case 27:                            /* gpio interrupt bind(pin, handler) */
        if (r0 < 64) {
            host_gpio[r0] = r1;
        }
        break;
    case 28:
        ret = (uint32_t)-5;
        break;
    default:
        break;
    }
    if (cmt.log && (!quiet || host_calls[k] < 3) && host_calls[k] < 200) {
        fprintf(cmt.log, "HOST sos 0x%02x %s(%08x, %08x, %08x, %08x) -> %08x\n", k * 4,
                host_sos_names[k] ? host_sos_names[k] : "?", r0, r1, r2, r3, ret);
        fflush(cmt.log);
    }
    host_calls[k]++;
    return ret;
}

/* the handler ISASW bound to the pending line (0 = none: lines with no handler are switched off) */
static uint32_t host_irq(void)
{
    for (;;) {
        int n = intc_next();
        if (n < 0) {
            return 0;
        }
        if (n == HOST_RX_LINE) {            /* only wakes the host loop, which takes the message (HOST_RX) */
            intc_lower(n);
            continue;
        }
        if (host_isr[n]) {
            static uint32_t cnt[512];
            if (cmt.log && !(++cnt[n] & (cnt[n] - 1))) {      /* 1, 2, 4, 8, ... */
                fprintf(cmt.log, "HOST irq %d -> %08x (%u times, %.3f s)\n", n, host_isr[n], cnt[n],
                        qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9);
            }
            return host_isr[n];
        }
        intc.enabled[n] = 0;
        intc_update();
        if (cmt.log) {
            fprintf(cmt.log, "HOST irq %d pending with no handler: switched off\n", n);
        }
    }
}

static void host_fault(uint32_t type, uint32_t lr, uint32_t spsr, uint32_t sp)
{
    static const char *const names[8] = { "?", "undefined", "swi", "prefetch abort", "data abort", "?", "?", "fiq" };
    CPUARMState *env = current_cpu ? cpu_env(current_cpu) : NULL;
    if (cmt.log) {
        fprintf(cmt.log, "HOST fault: %s lr=%08x spsr=%08x sp=%08x dfar=%08x dfsr=%08x ifar=%08x ifsr=%08x\n",
                names[type & 7], lr, spsr, sp, env ? (uint32_t)env->cp15.dfar_ns : 0,
                env ? (uint32_t)env->cp15.dfsr_ns : 0, env ? (uint32_t)env->cp15.ifar_ns : 0,
                env ? (uint32_t)env->cp15.ifsr_ns : 0);
        fflush(cmt.log);
    }
    vm_stop(RUN_STATE_PAUSED);
}

static uint64_t bootrom_read(void *opaque, hwaddr addr, unsigned size)
{
    if (addr == 0x20 && current_cpu) {  /* the read-only stub: r0-r3 and the entry (r5) live in the CPU */
        CPUARMState *env = &ARM_CPU(current_cpu)->env;
        for (int i = 0; i < 4; i++) {
            bootrom_regs[i] = env->regs[i];
        }
        bootrom_entry = env->regs[5];
        return bootrom_call();
    }
    return addr == 0x10 ? bootrom_call() : addr == 0x18 ? bootrom_pa_call() : addr < 0x10 ? bootrom_regs[addr / 4] : 0;
}

static void bootrom_write(void *opaque, hwaddr addr, uint64_t v, unsigned size)
{
    if (addr < 0x10) {
        bootrom_regs[addr / 4] = v;
    } else if (addr == 0x14) {
        bootrom_entry = v;
    }
}

static const MemoryRegionOps bootrom_ops = {
    .read = bootrom_read,
    .write = bootrom_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/* the boot ROM window starts at 0xfffd0000: the N8's RAPUYAMA ROM service is at 0xfffd120d */

static void bootrom_region(MemoryRegion *sysmem)
{
    if (!bootrom_mem) {
        MemoryRegion *rom = g_new0(MemoryRegion, 1);
        memory_region_init_rom(rom, NULL, "cmt.bootrom", BOOTROM_SIZE, &error_fatal);
        memory_region_add_subregion(sysmem, BOOTROM_BASE, rom);
        bootrom_mem = memory_region_get_ram_ptr(rom);
        memset(bootrom_mem, 0, BOOTROM_SIZE);
        MemoryRegion *io = g_new0(MemoryRegion, 1);
        memory_region_init_io(io, NULL, &bootrom_ops, NULL, "cmt.bootrom-io", 0x100);
        memory_region_add_subregion(sysmem, BOOTROM_IO, io);
    }
}

static void bootrom_pa_install(MemoryRegion *sysmem, uint32_t entry)
{
    /*
     * ARM: ldr r12, =IO; str r4, [r12]; str r5, [r12, #4]; str sp, [r12, #8]; ldr r0, =ENTRY;
     * str r0, [r12, #0x14]; ldr r0, [r12, #0x18] (the call); mov r4, #1; ldr r12, [sp], #4; bx r12; .word IO, ENTRY
     */
    const uint32_t stub[12] = { 0xe59fc020, 0xe58c4000, 0xe58c5004, 0xe58cd008, 0xe59f0014, 0xe58c0014,
                                0xe59c0018, 0xe3a04001, 0xe49dc004, 0xe12fff1c, bootrom_io, entry };
    uint32_t off = entry - BOOTROM_BASE;
    if (entry < BOOTROM_BASE || off + sizeof stub > BOOTROM_SIZE || (entry & 3)) {
        error_report("n95-cmt: bootrom-pa entry 0x%x: needs an ARM (4-byte aligned) address in "
                     "0xfffd0000..0xffffefd0", entry);
        exit(1);
    }
    bootrom_region(sysmem);
    memcpy(bootrom_mem + off, stub, sizeof stub);
}

static uint8_t bootrom_used[BOOTROM_SIZE / 2];   /* halfwords taken by stubs and branches */

static bool bootrom_free(uint32_t off, uint32_t len)
{
    for (uint32_t i = off / 2; i < (off + len) / 2; i++) {
        if (bootrom_used[i]) {
            return false;
        }
    }
    return true;
}

static void bootrom_take(uint32_t off, uint32_t len)
{
    memset(bootrom_used + off / 2, 1, len / 2);
}

static void bootrom_install(MemoryRegion *sysmem, uint32_t entry)
{
    /*
     * push {r4, r5}; ldr r4, =BOOTROM_IO; ldr r5, =ENTRY; str r5, [r4, #0x14]; str r0-r3, [r4, #0..12];
     * ldr r0, [r4, #0x10]; pop {r4, r5}; bx lr; nop; .word BOOTROM_IO, ENTRY   (32 bytes)
     * at ENTRY & ~1 when that is 4-byte aligned and free, else in a free 32-byte slot within 2 KB with a Thumb
     * "b slot" at ENTRY & ~1 (the N8's ROM has two entries 4 bytes apart: 0xfffd1209 and 0xfffd120d)
     */
    uint16_t stub[16] = { 0xb430, 0x4c05, 0x4d05, 0x6165, 0x6020, 0x6061, 0x60a2, 0x60e3, 0x6920, 0xbc30,
                          0x4770, 0x46c0, bootrom_io & 0xffff, bootrom_io >> 16, entry & 0xffff, entry >> 16 };
    if (bootrom_io != BOOTROM_IO) {
        /* a window inside the ROM is read-only to the firmware (the 6630's MCUSW maps the ROM as tiny pages with
           AP 0 [V]): push {r4, r5}; ldr r4, =IO; ldr r5, =ENTRY; ldr r0, [r4, #0x20] (the host reads r0-r3 and
           r5 from the CPU); pop {r4, r5}; bx lr; .word IO, ENTRY */
        const uint16_t ro[16] = { 0xb430, 0x4c02, 0x4d02, 0x6a20, 0xbc30, 0x4770, bootrom_io & 0xffff,
                                  bootrom_io >> 16, entry & 0xffff, entry >> 16 };
        memcpy(stub, ro, sizeof stub);
    }
    uint32_t base = BOOTROM_BASE, off = (entry & ~1u) - base;
    if (entry < base || off + sizeof stub > BOOTROM_SIZE || !(entry & 1)) {
        error_report("n95-cmt: bootrom entry 0x%x: needs a Thumb (odd) address in 0xfffd0000..0xffffefe0", entry);
        exit(1);
    }
    bootrom_region(sysmem);
    if (!(off & 3) && bootrom_free(off, sizeof stub)) {
        memcpy(bootrom_mem + off, stub, sizeof stub);
        bootrom_take(off, sizeof stub);
        return;
    }
    if (!bootrom_free(off, 2)) {
        error_report("n95-cmt: bootrom entry 0x%x: taken by another entry's stub", entry);
        exit(1);
    }
    for (uint32_t slot = (off + 0x100) & ~31u; slot + sizeof stub < off + 2000 && slot + sizeof stub <= BOOTROM_SIZE;
         slot += 32) {
        if (bootrom_free(slot, sizeof stub)) {
            memcpy(bootrom_mem + slot, stub, sizeof stub);
            bootrom_take(slot, sizeof stub);
            uint16_t b = 0xe000 | (((slot - (off + 4)) >> 1) & 0x7ff);     /* Thumb B, PC = here + 4 */
            memcpy(bootrom_mem + off, &b, 2);
            bootrom_take(off, 2);
            return;
        }
    }
    error_report("n95-cmt: bootrom entry 0x%x: no free slot within 2 KB", entry);
    exit(1);
}

static uint64_t parse_num(const char *s, const char *what, int line)
{
    char *end;
    uint64_t v = g_ascii_strtoull(s, &end, 0);
    if (!*s || *end) {
        error_report("n95-cmt: map line %d: bad %s '%s'", line, what, s);
        exit(1);
    }
    return v;
}

static void cmt_load_map(MemoryRegion *sysmem)
{
    g_autofree char *text = NULL;
    GError *err = NULL;
    if (!cmt_map) {
        return;
    }
    if (!g_file_get_contents(cmt_map, &text, NULL, &err)) {
        error_report("n95-cmt: map %s: %s", cmt_map, err->message);
        exit(1);
    }
    g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
    MemoryRegion *last_ram = NULL;
    uint64_t last_base = 0;
    for (int n = 0; lines[n]; n++) {
        char *hash = strchr(lines[n], '#');
        if (hash) {
            *hash = 0;
        }
        g_auto(GStrv) f = g_strsplit_set(g_strstrip(lines[n]), " \t", -1);
        int c = 0;
        char *w[16] = { 0 };
        for (int i = 0; f[i] && c < 16; i++) {
            if (*f[i]) {
                w[c++] = f[i];
            }
        }
        if (!c) {
            continue;
        }
        if (!strcmp(w[0], "ram") && c >= 3) {
            uint64_t base = parse_num(w[1], "base", n + 1), size = parse_num(w[2], "size", n + 1);
            MemoryRegion *mr = g_new0(MemoryRegion, 1);
            memory_region_init_ram(mr, NULL, w[3] ? w[3] : g_strdup_printf("cmt.ram@%" PRIx64, base),
                                   size, &error_fatal);
            memory_region_add_subregion(sysmem, base, mr);
            last_ram = mr;
            last_base = base;
        } else if (!strcmp(w[0], "mirror") && c >= 2) {
            uint64_t window = parse_num(w[1], "window", n + 1);
            if (!last_ram) {
                error_report("n95-cmt: map line %d: mirror without a ram line before it", n + 1);
                exit(1);
            }
            uint64_t sz = memory_region_size(last_ram);
            for (uint64_t o = sz; o + sz <= window; o += sz) {
                MemoryRegion *al = g_new0(MemoryRegion, 1);
                memory_region_init_alias(al, NULL, "cmt.mirror", last_ram, 0, sz);
                memory_region_add_subregion(sysmem, last_base + o, al);
            }
        } else if (!strcmp(w[0], "rom") && c >= 3) {
            uint64_t base = parse_num(w[1], "base", n + 1);
            int64_t size = get_image_size(w[2], NULL);
            if (size <= 0) {
                error_report("n95-cmt: map line %d: cannot read %s", n + 1, w[2]);
                exit(1);
            }
            MemoryRegion *mr = g_new0(MemoryRegion, 1);
            memory_region_init_rom(mr, NULL, w[3] ? w[3] : g_strdup_printf("cmt.rom@%" PRIx64, base),
                                   ROUND_UP(size, 4096), &error_fatal);
            memory_region_add_subregion(sysmem, base, mr);
            load_image_targphys(w[2], base, size, &error_fatal);
        } else if (!strcmp(w[0], "onenand") && c >= 6) {
            static CmtOneNand onen;
            onen_init(&onen, sysmem, parse_num(w[1], "base", n + 1), parse_num(w[2], "manufacturer", n + 1),
                      parse_num(w[3], "device", n + 1), parse_num(w[4], "version", n + 1), w[5], cmt.log);
            onen_last = &onen;
        } else if (!strcmp(w[0], "onenand-save") && c >= 2 && onen_last) {
            /* write the OneNAND (main to FILE, spare to FILE.spare) when the machine exits: what a (virtual) flash
               left, checked offline (tools/cmt/n8usb.py check) */
            onen_save_file = g_strdup(w[1]);
            static Notifier save = { .notify = onen_save };
            qemu_add_exit_notifier(&save);
        } else if (!strcmp(w[0], "isihold")) {
            isil.hold = true;
        } else if (!strcmp(w[0], "isilink") && c >= 2) {
            isil.present = true;
            isil.media = c >= 3 ? parse_num(w[2], "media", n + 1) : 0x15;
            intc.enabled[HOST_RX_LINE] = 1;
            if (strcmp(w[1], "-")) {
                Chardev *chr = qemu_chr_find(w[1]);
                if (!chr) {
                    error_report("n95-cmt: map line %d: no chardev '%s'", n + 1, w[1]);
                    exit(1);
                }
                qemu_chr_fe_init(&isil.chr, chr, &error_fatal);
                qemu_chr_fe_set_handlers(&isil.chr, isil_can_receive, isil_receive, isil_event, NULL, NULL, NULL,
                                         true);
            }
        } else if (!strcmp(w[0], "isisend") && c >= 2) {   /* a message as if from the phone, queued at start */
            uint8_t m[ISIL_MAX];
            uint32_t len = 0;
            bool raw = !strcmp(w[1], "raw");
            for (int i = raw ? 2 : 1; i < c; i++) {
                for (const char *h = w[i]; h[0] && h[1] && len < sizeof m; h += 2) {
                    m[len++] = (uint8_t)strtoul((char[3]){ h[0], h[1], 0 }, NULL, 16);
                }
            }
            if (len >= 10 && isil.count < ISIL_Q) {
                memcpy(isil.q[(isil.head + isil.count) % ISIL_Q], m, len);
                isil.qlen[(isil.head + isil.count) % ISIL_Q] = len;
                isil.qraw[(isil.head + isil.count) % ISIL_Q] = raw;
                isil.count++;
                intc.pending[HOST_RX_LINE] = 1;
            }
        } else if (!strcmp(w[0], "swirq") && c >= 3) {
            MemoryRegion *mr = g_new0(MemoryRegion, 1);
            swirq.first = parse_num(w[2], "first line", n + 1);
            memory_region_init_io(mr, NULL, &swirq_ops, NULL, "cmt.swirq", 0x10);
            memory_region_add_subregion(sysmem, parse_num(w[1], "base", n + 1), mr);
        } else if (!strcmp(w[0], "hwconf") && c >= 2) {
            if (!host_records) {
                host_records = g_array_new(false, false, sizeof(uint32_t));
            }
            uint32_t id = parse_num(w[1], "id", n + 1), cnt = c - 2;
            g_array_append_val(host_records, id);
            g_array_append_val(host_records, cnt);
            for (int i = 2; i < c; i++) {
                uint32_t v = parse_num(w[i], "word", n + 1);
                g_array_append_val(host_records, v);
            }
        } else if (!strcmp(w[0], "section") && c >= 4) {
            CmtSection sec = { parse_num(w[1], "va", n + 1), parse_num(w[2], "pa", n + 1),
                               parse_num(w[3], "size", n + 1) };
            if (!cmt_sections) {
                cmt_sections = g_array_new(false, false, sizeof(CmtSection));
            }
            g_array_append_val(cmt_sections, sec);
        } else if (!strcmp(w[0], "start") && c >= 8) {
            cmt_start.on = true;
            cmt_start.ttbr = parse_num(w[1], "ttbr", n + 1);
            cmt_start.entry = parse_num(w[2], "entry", n + 1);
            cmt_start.sp = parse_num(w[3], "sp", n + 1);
            for (int i = 0; i < 4; i++) {
                cmt_start.r[i] = parse_num(w[4 + i], "register", n + 1);
            }
            bootrom_install(sysmem, HOST_RETURN);
            bootrom_install(sysmem, HOST_INIT);
            bootrom_install(sysmem, HOST_IRQ);
            bootrom_install(sysmem, HOST_FAULT);
            bootrom_install(sysmem, HOST_RX);
            bootrom_install(sysmem, HOST_RXCOPY);
            for (int k = 0; k < HOST_SOS_N; k++) {
                bootrom_install(sysmem, HOST_SOS + 0x40 * k);
            }
            cmt_entry = HOST_BIN;
        } else if (!strcmp(w[0], "sp") && c >= 2) {
            cmt_sp = parse_num(w[1], "sp", n + 1);
        } else if (!strcmp(w[0], "load") && c >= 3) {
            /* a file copied into RAM declared before (a loader the boot ROM left in SDRAM: the N8's RAP3NAND) */
            uint64_t base = parse_num(w[1], "base", n + 1);
            int64_t size = get_image_size(w[2], NULL);
            if (size <= 0) {
                error_report("n95-cmt: map line %d: cannot read %s", n + 1, w[2]);
                exit(1);
            }
            load_image_targphys(w[2], base, size, &error_fatal);
        } else if (!strcmp(w[0], "valpc") && c >= 5) {
            CmtValPc vp = {
                .addr = parse_num(w[1], "address", n + 1) & ~3u, .value = parse_num(w[2], "value", n + 1),
                .lo = parse_num(w[3], "pc from", n + 1), .hi = parse_num(w[4], "pc to", n + 1),
            };
            if (!cmt.valpcs) {
                cmt.valpcs = g_array_new(false, false, sizeof(CmtValPc));
            }
            g_array_append_val(cmt.valpcs, vp);
        } else if (!strcmp(w[0], "val") && c >= 3) {
            CmtVal *v = g_new0(CmtVal, 1);
            v->addr = parse_num(w[1], "address", n + 1) & ~3u;
            v->value = parse_num(w[2], "value", n + 1);
            g_hash_table_insert(cmt.vals, GUINT_TO_POINTER(v->addr), v);
        } else if (!strcmp(w[0], "latch") && c >= 6) {
            CmtLatch l = {
                .addr = parse_num(w[1], "address", n + 1) & ~3u, .bit = parse_num(w[2], "bit", n + 1),
                .set = parse_num(w[3], "set address", n + 1), .clr = parse_num(w[4], "clear address", n + 1),
                .mask = parse_num(w[5], "mask", n + 1), .on = true };
            g_array_append_val(cmt.latches, l);
        } else if (!strcmp(w[0], "setclr") && c >= 3) {
            uint32_t sc[2] = { parse_num(w[1], "set address", n + 1) & ~3u,
                               parse_num(w[2], "clear address", n + 1) & ~3u };
            g_array_append_vals(cmt.setclr, sc, 2);
        } else if (!strcmp(w[0], "loop") && c >= 4) {
            CmtLoop l = { .addr = parse_num(w[1], "address", n + 1) & ~3u, .bit = parse_num(w[2], "bit", n + 1) };
            for (int k = 3; k < c; k++) {
                char kind = w[k][0];
                char *f1 = strchr(w[k], ':'), *f2 = f1 ? strchr(f1 + 1, ':') : NULL;
                if ((kind != 'm' && kind != 'r') || !f1 || !f2 || l.n >= ARRAY_SIZE(l.t)) {
                    error_report("n95-cmt: map line %d: bad loop term '%s' (m:ADDR:MASK[=V] or r:REG:MASK[=V])",
                                 n + 1, w[k]);
                    exit(1);
                }
                CmtTerm *t = &l.t[l.n++];
                char *eq = strchr(f2 + 1, '=');
                char *a = g_strndup(f1 + 1, f2 - f1 - 1);
                char *m = eq ? g_strndup(f2 + 1, eq - f2 - 1) : g_strdup(f2 + 1);
                t->retu = kind == 'r';
                t->a = parse_num(a, "loop address", n + 1);
                t->mask = parse_num(m, "loop mask", n + 1);
                t->value = eq ? parse_num(eq + 1, "loop value", n + 1) : t->mask;
                g_free(a);
                g_free(m);
            }
            g_array_append_val(cmt.loops, l);
        } else if (!strcmp(w[0], "counter") && c >= 3) {
            CmtVal *v = g_new0(CmtVal, 1);
            v->addr = parse_num(w[1], "address", n + 1) & ~3u;
            v->value = parse_num(w[2], "Hz", n + 1);
            g_hash_table_insert(cmt.counters, GUINT_TO_POINTER(v->addr), v);
        } else if (!strcmp(w[0], "orbits") && c >= 3) {
            CmtVal *v = g_new0(CmtVal, 1);
            v->addr = parse_num(w[1], "address", n + 1) & ~3u;
            v->value = parse_num(w[2], "mask", n + 1);
            g_hash_table_insert(cmt.orbits, GUINT_TO_POINTER(v->addr), v);
        } else if (!strcmp(w[0], "sham") && c >= 2) {
            MemoryRegion *io = g_new0(MemoryRegion, 1);
            memory_region_init_io(io, NULL, &sham_ops, NULL, "cmt.sham", 0x100);
            memory_region_add_subregion_overlap(sysmem, parse_num(w[1], "base", n + 1), io, 1);
        } else if (!strcmp(w[0], "intc") && c >= 2) {
            MemoryRegion *io = g_new0(MemoryRegion, 1);
            memory_region_init_io(io, NULL, &intc_ops, NULL, "cmt.intc", 0x100);
            memory_region_add_subregion(sysmem, parse_num(w[1], "base", n + 1), io);
            intc.cpu_irq = qdev_get_gpio_in(DEVICE(cmt.cpu), ARM_CPU_IRQ);
            intc.present = true;
            intc.nolock = c >= 3 && !strcmp(w[2], "nolock");
        } else if (!strcmp(w[0], "oneshot") && c >= 4) {
            CmtOneshot *t = g_new0(CmtOneshot, 1);
            t->hz = parse_num(w[2], "Hz", n + 1);
            t->irq = parse_num(w[3], "irq", n + 1);
            t->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, oneshot_expire, t);
            if (c >= 6) {
                t->ack_off = parse_num(w[4], "ack offset", n + 1);
                t->ack_mask = parse_num(w[5], "ack mask", n + 1);
            }
            MemoryRegion *io = g_new0(MemoryRegion, 1);
            /* 0x80 bytes, more only to reach an ack register (bug: a fixed 0x100 made the N95's second timer at
               0x20040180 cover its hardware semaphores at 0x20040204: every N95 boot spun in hw_csm.c) */
            memory_region_init_io(io, NULL, &oneshot_ops, t, "cmt.ostimer",
                                  t->ack_off >= 0x80 ? ROUND_UP(t->ack_off + 4, 0x40) : 0x80);
            memory_region_add_subregion(sysmem, parse_num(w[1], "base", n + 1), io);
        } else if (!strcmp(w[0], "dspreply") && c >= 4) {
            CmtDspReply rp = { .res = parse_num(w[1], "resource", n + 1), .id = parse_num(w[2], "id", n + 1),
                               .rid = parse_num(w[3], "reply id", n + 1) };
            for (int i = 4; i < c; i++) {
                if (!strncmp(w[i], "echo=", 5)) {           /* echo=N: the request's first N data bytes first */
                    rp.echo = MIN(parse_num(w[i] + 5, "echo", n + 1), 16);
                    continue;
                }
                if (!strncmp(w[i], "len=", 4)) {            /* len=N: N data bytes, zeros after those given */
                    rp.n = MIN(parse_num(w[i] + 4, "len", n + 1), sizeof rp.data);
                    continue;
                }
                for (const char *h = w[i]; h[0] && h[1] && rp.n < sizeof rp.data; h += 2) {
                    char b[3] = { h[0], h[1], 0 };
                    rp.data[rp.n++] = strtoul(b, NULL, 16);
                }
            }
            if (!dsp.replies) {
                dsp.replies = g_array_new(false, false, sizeof(CmtDspReply));
            }
            g_array_append_val(dsp.replies, rp);
        } else if (!strcmp(w[0], "ssisendat") && c >= 3) {
            CmtLater *l = g_new0(CmtLater, 1);
            uint64_t ms = parse_num(w[1], "ms", n + 1);
            for (int i = 2; i < c; i++) {
                for (const char *h = w[i]; h[0] && h[1] && l->n < sizeof l->m; h += 2) {
                    char b[3] = { h[0], h[1], 0 };
                    l->m[l->n++] = strtoul(b, NULL, 16);
                }
            }
            l->t = timer_new_ms(QEMU_CLOCK_VIRTUAL, later_fire, l);
            timer_mod(l->t, ms);
        } else if (!strcmp(w[0], "ssisend") && c >= 2) {
            uint8_t m[256];
            unsigned k = 0;
            for (int i = 1; i < c; i++) {
                for (const char *h = w[i]; h[0] && h[1] && k < sizeof m; h += 2) {
                    char b[3] = { h[0], h[1], 0 };
                    m[k++] = strtoul(b, NULL, 16);
                }
            }
            ssi_from_ape(m, k);
        } else if (!strcmp(w[0], "i2c") && c >= 3) {
            if (i2c_count == I2C_MAX) {
                error_report("n95-cmt: map line %d: at most %d i2c buses", n + 1, I2C_MAX);
                exit(1);
            }
            CmtI2c *b = g_new0(CmtI2c, 1);
            b->irq = parse_num(w[2], "irq", n + 1);
            b->dev = -1;
            b->nack_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, i2c_nack, b);
            MemoryRegion *io = g_new0(MemoryRegion, 1);
            memory_region_init_io(io, NULL, &i2c_ops, b, "cmt.i2c", 0x80);
            memory_region_add_subregion(sysmem, parse_num(w[1], "base", n + 1), io);
            i2c_bus[i2c_count++] = b;
        } else if (!strcmp(w[0], "i2cdev") && c >= 3) {
            unsigned bus = parse_num(w[1], "bus", n + 1);
            if (bus >= (unsigned)i2c_count) {
                error_report("n95-cmt: map line %d: no i2c bus %u (declare it first)", n + 1, bus);
                exit(1);
            }
            CmtI2c *b = i2c_bus[bus];
            for (int i = 0; i < 8; i++) {
                if (!b->devs[i].present) {
                    b->devs[i].present = true;
                    b->devs[i].addr = parse_num(w[2], "address", n + 1);
                    for (int k = 3; k < c; k++) {     /* REG=VALUE: the register's value at reset */
                        char *eq = strchr(w[k], '=');
                        if (!eq) {
                            error_report("n95-cmt: map line %d: i2cdev register '%s' is not REG=VALUE", n + 1, w[k]);
                            exit(1);
                        }
                        *eq = 0;
                        b->devs[i].regs[parse_num(w[k], "register", n + 1) & 0xff] =
                            parse_num(eq + 1, "value", n + 1);
                    }
                    break;
                }
            }
        } else if (!strcmp(w[0], "pokev") && c >= 5) {
            CmtPoke *pk = g_new0(CmtPoke, 1);
            uint64_t ms = parse_num(w[1], "ms", n + 1);
            pk->vaddr = parse_num(w[2], "address", n + 1);
            pk->value = parse_num(w[3], "value", n + 1);
            pk->size = parse_num(w[4], "size", n + 1);
            if (pk->size != 1 && pk->size != 2 && pk->size != 4) {
                error_report("n95-cmt: map line %d: pokev size 1, 2 or 4", n + 1);
                exit(1);
            }
            pk->t = timer_new_ms(QEMU_CLOCK_VIRTUAL, poke_fire, pk);
            timer_mod(pk->t, ms);
        } else if (!strcmp(w[0], "dsp")) {
            dsp_install(sysmem);
            dsp.sdram = 0x08000000u;
            dsp.m2d = PDRAM + 0x3800;
            dsp.d2m = PDRAM + 0x3c00;
            for (int i = 1; i < c; i++) {
                if (!strcmp(w[i], "answer")) {
                    dsp.answer = true;
                } else if (!strcmp(w[i], "running")) {
                    dsp.running = true;
                } else if (!strncmp(w[i], "sdram=", 6)) {
                    dsp.sdram = parse_num(w[i] + 6, "sdram", n + 1);
                } else if (!strcmp(w[i], "fmt=n8")) {
                    dsp.n8fmt = true;
                } else if (!strncmp(w[i], "m2d=", 4)) {
                    dsp.m2d = parse_num(w[i] + 4, "m2d", n + 1);
                } else if (!strncmp(w[i], "d2m=", 4)) {
                    dsp.d2m = parse_num(w[i] + 4, "d2m", n + 1);
                }
            }
        } else if (!strcmp(w[0], "ssi") && c >= 2) {
            ssi_install(sysmem, w[1]);
        } else if (!strcmp(w[0], "pcport") && c >= 2) {
            pcport_install(w[1], n + 1);
        } else if (!strcmp(w[0], "cbus") && c >= 2) {
            MemoryRegion *io = g_new0(MemoryRegion, 1);
            memory_region_init_io(io, NULL, &cbus_ops, NULL, "cmt.cbus", 0x100);
            memory_region_add_subregion(sysmem, parse_num(w[1], "base", n + 1), io);
        } else if (!strcmp(w[0], "keepsync") && c >= 4) {
            if (keepsync_n == KEEPSYNC_N) {
                error_report("map line %d: more than %d keepsync lines", n + 1, KEEPSYNC_N);
                exit(1);
            }
            keepsync[keepsync_n].base = parse_num(w[1], "base", n + 1);
            keepsync[keepsync_n].size = parse_num(w[2], "size", n + 1);
            keepsync[keepsync_n].file = g_strdup(w[3]);
            keepsync_n++;
        } else if (!strcmp(w[0], "retortc")) {
            retu_rtc.on = true;
        } else if (!strcmp(w[0], "retuirq") && c >= 3) {
            retu_irq.on = true;
            retu_irq.line = parse_num(w[1], "intc line", n + 1);
            retu_irq.hz = parse_num(w[2], "Hz", n + 1);
            retu_irq.sim_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, retu_sim_timer_expire, NULL);
        } else if (!strcmp(w[0], "cbusreg") && c >= 4) {
            unsigned dev = parse_num(w[1], "device", n + 1), reg = parse_num(w[2], "register", n + 1);
            if (dev > 7 || reg > 31) {
                error_report("n95-cmt: map line %d: cbus device 0..7, register 0..31", n + 1);
                exit(1);
            }
            cbus_regs[dev][reg] = parse_num(w[3], "value", n + 1);
        } else if (!strcmp(w[0], "retuadc") && c >= 3) {
            unsigned ch = parse_num(w[1], "channel", n + 1);
            if (ch > 31) {
                error_report("n95-cmt: map line %d: Retu ADC channel 0..31", n + 1);
                exit(1);
            }
            retu_adc[ch] = parse_num(w[2], "value", n + 1);
        } else if (!strcmp(w[0], "bootrom-io") && c >= 2) {    /* before the bootrom lines */
            bootrom_region(sysmem);
            bootrom_io = parse_num(w[1], "address", n + 1);
            MemoryRegion *io = g_new0(MemoryRegion, 1);
            memory_region_init_io(io, NULL, &bootrom_ops, NULL, "cmt.bootrom-io2", 0x100);
            memory_region_add_subregion_overlap(sysmem, bootrom_io, io, 1);
            if (bootrom_io >= BOOTROM_BASE && bootrom_io < BOOTROM_IO) {
                bootrom_take(bootrom_io - BOOTROM_BASE, 0x100);
            }
        } else if (!strcmp(w[0], "bootrom-pa") && c >= 2) {
            bootrom_pa_install(sysmem, parse_num(w[1], "entry", n + 1));
        } else if (!strcmp(w[0], "usbrom") && c >= 3) {
            usbrom_install(sysmem, w[1], w[2], c >= 4 ? w[3] : NULL, n + 1);
        } else if (!strcmp(w[0], "bootrom") && c >= 2) {
            for (int i = 1; i < c; i++) {
                bootrom_install(sysmem, parse_num(w[i], "entry", n + 1));
            }
        } else if (!strcmp(w[0], "pflash") && c >= 5) {
            uint64_t base = parse_num(w[1], "base", n + 1), size = parse_num(w[2], "size", n + 1);
            DriveInfo *di = drive_get(IF_PFLASH, 0, 0);
            if (!di) {
                error_report("n95-cmt: map line %d: pflash needs -drive if=pflash,format=raw,file=NOR", n + 1);
                exit(1);
            }
            DeviceState *d = qdev_new(TYPE_PFLASH_CFI01);
            qdev_prop_set_drive(d, "drive", blk_by_legacy_dinfo(di));
            qdev_prop_set_uint32(d, "num-blocks", size / (128 * KiB));
            qdev_prop_set_uint64(d, "sector-length", 128 * KiB);
            qdev_prop_set_uint8(d, "width", 2);
            qdev_prop_set_uint8(d, "device-width", 2);   /* word 0 = id0, word 1 = id1 (NOLO reads them so) */
            qdev_prop_set_uint16(d, "id0", parse_num(w[3], "id0", n + 1));
            qdev_prop_set_uint16(d, "id1", parse_num(w[4], "id1", n + 1));
            qdev_prop_set_string(d, "name", "cmt.nor");
            sysbus_realize_and_unref(SYS_BUS_DEVICE(d), &error_fatal);
            sysbus_mmio_map(SYS_BUS_DEVICE(d), 0, base);
            tocboot.base = base;
            tocboot.mr = pflash_cfi01_get_memory(PFLASH_CFI01(d));
        } else if (!strcmp(w[0], "product-code") && c >= 2) {
            g_strlcpy(product_code, w[1], sizeof product_code);
        } else if (!strcmp(w[0], "otp-rkh") && c >= 2) {
            if (strlen(w[1]) != 32) {
                error_report("n95-cmt: map line %d: otp-rkh needs 16 bytes in hex", n + 1);
                exit(1);
            }
            for (int i = 0; i < 16; i++) {
                char h[3] = { w[1][2 * i], w[1][2 * i + 1], 0 };
                otp.rkh[i] = strtoul(h, NULL, 16);
            }
            otp.on = true;
        } else if (!strcmp(w[0], "tocboot") && c >= 3) {
            if (!tocboot.mr) {
                error_report("n95-cmt: map line %d: tocboot needs a pflash line before it", n + 1);
                exit(1);
            }
            tocboot.on = true;
            tocboot.root = parse_num(w[1], "root", n + 1);
            tocboot.code = parse_num(w[2], "code", n + 1);
        } else if (!strcmp(w[0], "dev") && c >= 3) {
            DeviceState *d = qdev_new(w[1]);
            sysbus_realize_and_unref(SYS_BUS_DEVICE(d), &error_fatal);
            sysbus_mmio_map(SYS_BUS_DEVICE(d), 0, parse_num(w[2], "base", n + 1));
        } else if (!strcmp(w[0], "hwsem") && c >= 3) {
            uint64_t base = parse_num(w[1], "base", n + 1), end = base + parse_num(w[2], "size", n + 1);
            g_array_append_val(cmt.hwsem, base);
            g_array_append_val(cmt.hwsem, end);
            if (c >= 4 && !strcmp(w[3], "free")) {     /* all free at reset (the host freed them) */
                uint32_t one = 1;
                for (uint64_t a = base; a < end; a += 4) {
                    memcpy(cmt_page(a, true) + (a & 0xffc), &one, 4);
                }
            }
        } else if (!strcmp(w[0], "stream") && c >= 3) {
            uint64_t base = parse_num(w[1], "base", n + 1), end = base + parse_num(w[2], "size", n + 1);
            g_array_append_val(cmt.stream, base);
            g_array_append_val(cmt.stream, end);
            if (!cmt.slog) {
                g_autofree char *sp = g_strdup_printf("%s.stream", cmt_log ? cmt_log : "n95-cmt");
                cmt.slog = fopen(sp, "w");
                if (cmt.slog) {
                    setvbuf(cmt.slog, NULL, _IOLBF, 0);    /* a linked probe is killed, not quit: keep the trace */
                }
            }
        } else if (!strcmp(w[0], "quiet") && c >= 3) {
            uint64_t base = parse_num(w[1], "base", n + 1), end = base + parse_num(w[2], "size", n + 1);
            g_array_append_val(cmt.quiet, base);
            g_array_append_val(cmt.quiet, end);
        } else {
            error_report("n95-cmt: map line %d: unknown '%s'", n + 1, w[0]);
            exit(1);
        }
    }
}

/* a TOC entry: {i32 offset from the TOC, u32 size, ..., name[12] at +0x14}, 0x20 bytes; the table ends at an erased
   entry. Returns the entry's offset, or -1. */
static int64_t toc_find(const uint8_t *nor, uint64_t size, uint64_t toc, const char *name)
{
    for (uint64_t e = toc; e + 0x20 <= size && e < toc + 0x1000; e += 0x20) {
        uint32_t off = ldl_le_p(nor + e);
        if (off == 0xffffffffu) {
            return -1;
        }
        if (!strncmp((const char *)nor + e + 0x14, name, 12)) {
            return (int32_t)off;
        }
    }
    return -1;
}

/* ---- the BB5 signature chain (map "otp-rkh"; the same rules as tools/cmt/bb5sign.py, docs/research/n95-cmt-pc-port.md
 * "Step 5"): RSA-1024, e = 3, PKCS#1 v1.5 with SHA-1, signatures big-endian, moduli little-endian */
#define BN_LIMBS 32
static void bn_mulmod(uint32_t *r, const uint32_t *a, const uint32_t *b, const uint32_t *n)
{
    uint32_t p[2 * BN_LIMBS] = { 0 }, rem[BN_LIMBS + 1] = { 0 };
    for (int i = 0; i < BN_LIMBS; i++) {
        uint64_t carry = 0;
        for (int j = 0; j < BN_LIMBS; j++) {
            uint64_t t = (uint64_t)a[i] * b[j] + p[i + j] + carry;
            p[i + j] = (uint32_t)t;
            carry = t >> 32;
        }
        p[i + BN_LIMBS] = (uint32_t)carry;
    }
    for (int bit = 2 * BN_LIMBS * 32 - 1; bit >= 0; bit--) {       /* rem = p mod n, a bit at a time */
        uint32_t in = p[bit / 32] >> (bit % 32) & 1;
        for (int i = BN_LIMBS; i > 0; i--) {
            rem[i] = rem[i] << 1 | rem[i - 1] >> 31;
        }
        rem[0] = rem[0] << 1 | in;
        int ge = rem[BN_LIMBS] != 0;
        for (int i = BN_LIMBS - 1; !ge && i >= 0; i--) {
            if (rem[i] != n[i]) {
                ge = rem[i] > n[i];
                break;
            }
            if (i == 0) {
                ge = 1;
            }
        }
        if (ge) {
            int64_t borrow = 0;
            for (int i = 0; i <= BN_LIMBS; i++) {
                int64_t t = (int64_t)rem[i] - (i < BN_LIMBS ? n[i] : 0) - borrow;
                rem[i] = (uint32_t)t;
                borrow = t < 0;
            }
        }
    }
    memcpy(r, rem, BN_LIMBS * 4);
}

static void sha1_of(const uint8_t *p, size_t n, uint8_t out[20])
{
    GChecksum *c = g_checksum_new(G_CHECKSUM_SHA1);
    gsize len = 20;
    g_checksum_update(c, p, n);
    g_checksum_get_digest(c, out, &len);
    g_checksum_free(c);
}

/* the SHA-1 a signature carries, or false */
static bool rsa_digest(const uint8_t *sig, const uint8_t *mod_le, uint8_t out[20])
{
    static const uint8_t info[15] = { 0x30, 0x21, 0x30, 0x09, 0x06, 0x05, 0x2b, 0x0e, 0x03, 0x02, 0x1a, 0x05, 0x00,
                                      0x04, 0x14 };
    uint32_t n[BN_LIMBS], s[BN_LIMBS], m[BN_LIMBS];
    uint8_t b[128];
    for (int i = 0; i < BN_LIMBS; i++) {
        n[i] = ldl_le_p(mod_le + 4 * i);
        s[i] = ldl_be_p(sig + 4 * (BN_LIMBS - 1 - i));
    }
    bool zero = true;
    for (int i = BN_LIMBS - 1; i >= 0; i--) {
        zero &= !n[i];
    }
    for (int i = BN_LIMBS - 1; i >= 0; i--) {   /* s < n */
        if (s[i] != n[i]) {
            if (s[i] > n[i]) {
                return false;
            }
            break;
        }
    }
    if (zero) {
        return false;
    }
    bn_mulmod(m, s, s, n);
    bn_mulmod(m, m, s, n);
    for (int i = 0; i < BN_LIMBS; i++) {
        stl_be_p(b + 4 * (BN_LIMBS - 1 - i), m[i]);
    }
    if (b[0] != 0 || b[1] != 1 || b[128 - 21 - 15] != 0 || memcmp(b + 128 - 20 - 15, info, 15)) {
        return false;
    }
    for (int i = 2; i < 128 - 21 - 15; i++) {
        if (b[i] != 0xff) {
            return false;
        }
    }
    memcpy(out, b + 108, 20);
    return true;
}

/* a 32-byte TOC entry's area: true and *at/*size when the TOC at toc has name */
static bool toc_area(const uint8_t *nor, uint64_t size, uint64_t toc, const char *name, uint64_t *at, uint32_t *len);

/* KEYS of the bank whose sub-TOC is at sub: the moduli (up to 8), checked against the OTP RKH and by their
   self-signature; returns the count, 0 when the bank's KEYS fail (*why says how) */
static int keys_check(const uint8_t *nor, uint64_t size, uint64_t sub, const uint8_t *mods[8], const char **why)
{
    uint64_t k;
    uint32_t klen;
    uint8_t d[20], h[20];
    int nk = 0;
    if (!toc_area(nor, size, sub, "KEYS", &k, &klen) || k + klen > size || klen < 0x200) {
        *why = "no KEYS";
        return 0;
    }
    for (uint32_t o = 0; o + 136 <= MIN(klen, 0x400) && nk < 8; o += 4) {
        static const uint8_t exp3[8] = { 3, 0, 0, 0, 0, 0, 0x40, 0 };
        if (!memcmp(nor + k + o, exp3, 8)) {
            mods[nk++] = nor + k + o + 8;
        }
    }
    if (!nk) {
        *why = "KEYS erased or without keys";
        return 0;
    }
    sha1_of(nor + k + 4, 136, h);
    if (memcmp(h, otp.rkh, 16)) {
        *why = "KEYS do not hash to the OTP root key hash";
        return 0;
    }
    for (uint32_t o = 0x100; o + 128 <= klen; o += 4) {
        if (rsa_digest(nor + k + o, mods[0], d)) {
            sha1_of(nor + k, o, h);
            if (!memcmp(d, h, 20)) {
                return nk;
            }
        }
    }
    *why = "KEYS self-signature";
    return 0;
}

/* the BB5 image whose header is at NOR offset h, with the bank's keys: true, or false and *why */
static bool image_check(const uint8_t *nor, uint64_t size, uint64_t h, const uint8_t *const *mods, int nk,
                        const char **why)
{
    uint8_t d[20], x[20];
    if (h + 0x400 > size || ldl_le_p(nor + h) != 0x809795a3u) {
        *why = "authenticate image: FAIL (no BB5 header)";
        return false;
    }
    uint32_t key = ldl_le_p(nor + h + 4), sl = ldl_le_p(nor + h + 0x18), ent = ldl_le_p(nor + h + 0x1c),
             last = ldl_le_p(nor + h + 0x20);
    if (key >= (uint32_t)nk || sl < 0x40 || sl > 0x350 || !rsa_digest(nor + h + 0x350, mods[key], d)) {
        *why = "authenticate image: FAIL (header signature)";
        return false;
    }
    sha1_of(nor + h, sl, x);
    if (memcmp(d, x, 20)) {
        *why = "authenticate image: FAIL (header signature)";
        return false;
    }
    if (ent >= last || h + last + 1 > size) {
        *why = "authenticate image: FAIL (image bounds)";
        return false;
    }
    sha1_of(nor + h + ent, last + 1 - ent, x);
    if (memcmp(nor + h + 0x24, x, 20)) {
        *why = "authenticate image: FAIL (image hash)";
        return false;
    }
    return true;
}

/* 6F/84 ADL_LDR_GET_MS_INFO2 {count, types...}: the update agent's answer comes from the secure side (protected
 * applications PA_ESN/PA_CCC on per-phone data, not emulated: its answer is 85 01 00, and a flasher that picks the
 * signed variant by the root key hash stops). Answered here as the agent builds it (UAGetMSInfo2Req, UPDAPP
 * FUN_f011ab4c) [V layout]: {85, status, count, then per type: 13, length, type, data length, data}; type 0 = the
 * root key hash (OTP, 16 bytes), 2 = the PAPUB ID (SHA-1 of the bank's PAPUBKEYS root list, 20 bytes), 4 = the
 * product code (ASCII), 6 = IMEI (not given: per phone). All or nothing: one missing type -> {85, 01, 00} [V]. */
static uint32_t cmt_ms_info(const uint8_t *req, uint32_t n, uint8_t *ans)
{
    uint8_t body[96];
    uint32_t bn = 0, cnt = req[10];
    unsigned found = 0;
    for (uint32_t i = 0; i < cnt && 12 + i < n && bn + 32 <= sizeof body; i++) {
        uint8_t t = req[12 + i];
        const uint8_t *d = NULL;
        uint8_t buf[20];
        uint32_t dl = 0;
        if (t == 0 && otp.on) {
            d = otp.rkh;
            dl = 16;
        } else if (t == 2 && tocboot.mr && tocboot.sub >= 0) {
            const uint8_t *nor = memory_region_get_ram_ptr(tocboot.mr);
            uint64_t size = memory_region_size(tocboot.mr), at;
            uint32_t len;
            if (toc_area(nor, size, tocboot.sub, "PAPUBKEYS", &at, &len) && at + 0x48 < size &&
                !memcmp(nor + at, "UPAP", 4)) {
                uint32_t k = ldl_le_p(nor + at + 0xc);
                if (k >= 1 && k <= 16 && at + 0x48 + 144 * k <= size) {
                    sha1_of(nor + at + 0x48, 144 * k, buf);
                    d = buf;
                    dl = 20;
                }
            }
        } else if (t == 4 && product_code[0]) {
            d = (const uint8_t *)product_code;
            dl = strlen(product_code);
        }
        if (!d) {
            continue;
        }
        body[bn] = 0x13;
        body[bn + 1] = 4 + dl;
        body[bn + 2] = t;
        body[bn + 3] = dl;
        memcpy(body + bn + 4, d, dl);
        bn += 4 + dl;
        found++;
    }
    if (found < cnt) {
        found = bn = 0;
    }
    uint32_t len = 10 + 2 + bn;
    ans[0] = 0x00;
    ans[1] = req[2];                /* to the PC */
    ans[2] = 0x00;
    ans[3] = 0x6f;
    ans[4] = (len - 6) & 0xff;      /* SSI order: little-endian (pcport_send swaps) */
    ans[5] = (len - 6) >> 8;
    ans[6] = req[7];
    ans[7] = 0x00;
    ans[8] = req[8];
    ans[9] = 0x85;
    ans[10] = found ? 0 : 1;
    ans[11] = found;
    memcpy(ans + 12, body, bn);
    return len;
}

/* function 0x14 of the boot ROM and of the secure gate: the image at physical addr, checked with the KEYS of the
   bank the boot ROM stand-in started (1 = OK) */
static uint32_t cmt_auth_image(uint32_t addr, const char **why)
{
    *why = "authenticate image: OK";
    if (!otp.on || !tocboot.mr || tocboot.sub < 0) {
        return 1;
    }
    const uint8_t *nor = memory_region_get_ram_ptr(tocboot.mr);
    uint64_t size = memory_region_size(tocboot.mr);
    const uint8_t *mods[8];
    int nk = keys_check(nor, size, tocboot.sub, mods, why);
    if (!nk) {
        return 0;
    }
    if (addr < tocboot.base || addr - tocboot.base >= size) {
        *why = "authenticate image: FAIL (not in NOR)";
        return 0;
    }
    return image_check(nor, size, addr - tocboot.base, mods, nk, why);
}

#include "syborg_cmt_usbrom.h"

static bool toc_area(const uint8_t *nor, uint64_t size, uint64_t toc, const char *name, uint64_t *at, uint32_t *len)
{
    int64_t o = toc_find(nor, size, toc, name);
    if (o < 0) {
        return false;
    }
    for (uint64_t e = toc; e + 0x20 <= size && e < toc + 0x1000; e += 0x20) {
        if (!strncmp((const char *)nor + e + 0x14, name, 12)) {
            *len = ldl_le_p(nor + e + 4);
            break;
        }
    }
    *at = toc + o;
    return true;
}

/* the boot ROM stand-in's NOLO (map "tocboot"): the NOR offset of its first instruction, or -1 (nothing bootable) */
static int64_t cmt_tocboot_entry(const uint8_t *nor, uint64_t size, uint32_t root, uint32_t code, int *bank)
{
    int64_t t = toc_find(nor, size, root, "TOC");
    if (t < 0) {
        return -1;
    }
    uint64_t list = root + t;
    for (int i = 0; i < 8 && list + 4 * i + 4 <= size; i++) {
        uint32_t v = ldl_le_p(nor + list + 4 * i);
        if (v == 0xffffffffu) {
            break;
        }
        uint64_t sub = list + (int32_t)v;
        if (sub & 3 || sub + 0x20 > size || memcmp(nor + sub + 0x14, "SWBL", 4)) {
            continue;
        }
        int64_t no = toc_find(nor, size, sub, "NOLO");
        if (no < 0 || sub + no + code + 4 > size || ldl_le_p(nor + sub + no + code) == 0xffffffffu) {
            continue;                   /* no NOLO, or its code erased: the ROM's authentication would fail [I] */
        }
        if (otp.on) {                   /* the ROM authenticates the chain up to NOLO */
            const uint8_t *mods[8];
            const char *why = "ok";
            int nk = keys_check(nor, size, sub, mods, &why);
            if (!nk || !image_check(nor, size, sub + no, mods, nk, &why)) {
                if (cmt.log) {
                    fprintf(cmt.log, "BOOT sub-TOC %d: %s\n", i + 1, why);
                }
                continue;
            }
        }
        if (bank) {
            *bank = i + 1;
        }
        tocboot.sub = sub;
        return sub + no + code;
    }
    return -1;
}

static void cmt_reset(void *opaque)
{
    CPUState *cs = CPU(cmt.cpu);
    cpu_reset(cs);
    if (tocboot.on) {
        int bank = 0;
        tocboot.sub = -1;
        int64_t e = cmt_tocboot_entry(memory_region_get_ram_ptr(tocboot.mr), memory_region_size(tocboot.mr),
                                      tocboot.root, tocboot.code, &bank);
        if (cmt.log) {
            if (e < 0) {
                fprintf(cmt.log, "BOOT no valid sub-TOC with a NOLO: nothing to start, the modem stays dead\n");
            } else {
                fprintf(cmt.log, "BOOT sub-TOC %d: NOLO at %#" PRIx64 "\n", bank, tocboot.base + e);
            }
            fflush(cmt.log);
        }
        if (e < 0) {
            cs->halted = 1;             /* nothing runs; the peers below still start over */
        } else {
            cmt_entry = tocboot.base + e;
        }
    }
    cpu_set_pc(cs, cmt_entry & ~1ull);
    cmt.cpu->env.thumb = cmt_entry & 1;
    if (cmt_sp) {
        cmt.cpu->env.regs[13] = cmt_sp;
    }
    if (dsp.present && dsp.running) {   /* the boot loader started the DSP before the modem software runs (N8) */
        dsp_start();
    }
    ssi_reset();
    intc_reset();
}

static void cmt_init(MachineState *machine)
{
    MemoryRegion *sysmem = get_system_memory();
    Object *cpuobj = object_new(machine->cpu_type);

    object_property_set_uint(cpuobj, "midr", cmt_midr, &error_fatal);
    /* MCUSW turns the MMU on at its physical address and relies on the prefetched "nop; bx lr" (patch 0011) */
    object_property_set_bool(cpuobj, "x-sctlr-prefetch", true, &error_fatal);
    /* TCM region registers and the ETM cp14 interface, read by MCUSW at start-up (patch 0011) */
    object_property_set_bool(cpuobj, "x-arm1136-tcm-etm", true, &error_fatal);
    if (object_property_find(cpuobj, "has_el3")) {
        object_property_set_bool(cpuobj, "has_el3", false, &error_fatal);
    }
    /* map "usbrom": SMC goes to the board (the N8 boot ROM's secure calls, patch 0014); the CPU exists before the
       map is read, so the map is looked at here */
    g_autofree char *maptext = NULL;
    if (cmt_map && g_file_get_contents(cmt_map, &maptext, NULL, NULL) &&
        (g_str_has_prefix(maptext, "usbrom ") || strstr(maptext, "\nusbrom "))) {
        object_property_set_uint(cpuobj, "psci-conduit", QEMU_PSCI_CONDUIT_SMC, &error_fatal);
    }
    qdev_realize(DEVICE(cpuobj), NULL, &error_fatal);
    cmt.cpu = ARM_CPU(cpuobj);

    cmt.pages = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
    cmt.seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    cmt.vals = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
    cmt.latches = g_array_new(false, false, sizeof(CmtLatch));
    cmt.setclr = g_array_new(false, false, sizeof(uint32_t));
    cmt.loops = g_array_new(false, false, sizeof(CmtLoop));
    cmt.counters = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
    cmt.orbits = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
    cmt.quiet = g_array_new(false, false, sizeof(uint64_t));
    cmt.stream = g_array_new(false, false, sizeof(uint64_t));
    cmt.hwsem = g_array_new(false, false, sizeof(uint64_t));
    cmt.log = cmt_log ? fopen(cmt_log, "w") : stderr;
    if (!cmt.log) {
        error_report("n95-cmt: cannot open log %s", cmt_log);
        exit(1);
    }

    /* everything not declared: the learning memory, under every other region */
    MemoryRegion *learn = g_new0(MemoryRegion, 1);
    memory_region_init_io(learn, NULL, &cmt_learn_ops, NULL, "cmt.learn", 1ull << 32);
    memory_region_add_subregion_overlap(sysmem, 0, learn, -1);

    if (cmt_image) {            /* MCUSW alone at its link address (the first probe); NOLO runs use the map's rom */
        int64_t size = get_image_size(cmt_image, NULL);
        if (size <= 0) {
            error_report("n95-cmt: cannot read %s", cmt_image);
            exit(1);
        }
        MemoryRegion *rom = g_new0(MemoryRegion, 1);
        memory_region_init_rom(rom, NULL, "cmt.mcusw", ROUND_UP(size, 64 * KiB), &error_fatal);
        memory_region_add_subregion(sysmem, CMT_IMAGE_BASE, rom);
        load_image_targphys(cmt_image, CMT_IMAGE_BASE, size, &error_fatal);
    }

    cmt_load_map(sysmem);
    qemu_register_reset(cmt_reset, NULL);
}

#define CMT_STR_PROP(name)                                                     \
    static char *get_##name(Object *o, Error **e) { return g_strdup(cmt_##name ? cmt_##name : ""); } \
    static void set_##name(Object *o, const char *v, Error **e) { g_free(cmt_##name); cmt_##name = g_strdup(v); }
CMT_STR_PROP(image)
CMT_STR_PROP(map)
CMT_STR_PROP(log)

static char *get_entry(Object *o, Error **e) { return g_strdup_printf("0x%" PRIx64, cmt_entry); }
static void set_entry(Object *o, const char *v, Error **e) { cmt_entry = g_ascii_strtoull(v, NULL, 0); }
static char *get_midr(Object *o, Error **e) { return g_strdup_printf("0x%" PRIx64, cmt_midr); }
static void set_midr(Object *o, const char *v, Error **e) { cmt_midr = g_ascii_strtoull(v, NULL, 0); }

static void cmt_machine_init(MachineClass *mc)
{
    ObjectClass *oc = OBJECT_CLASS(mc);
    mc->desc = "N95 8GB modem (RAP3G ARM1136) probe: MCUSW at 0xf0100000 over a learning memory";
    mc->init = cmt_init;
    mc->max_cpus = 1;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("arm1136-r2");
    object_class_property_add_str(oc, "image", get_image, set_image);
    object_class_property_add_str(oc, "map", get_map, set_map);
    object_class_property_add_str(oc, "log", get_log, set_log);
    object_class_property_add_str(oc, "entry", get_entry, set_entry);
    object_class_property_add_str(oc, "midr", get_midr, set_midr);
}

DEFINE_MACHINE_ARM("n95-cmt", cmt_machine_init)
