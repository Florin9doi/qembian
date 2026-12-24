/*
 * c55x_run: replays the Nokia 770's DSP program on the host, without the ARM side, from a memory snapshot that the
 * board wrote (N770_C55X_SNAP=FILE, 16 MB, big-endian words).  Deterministic, well under a second, so a core bug can be
 * traced without a 45 s boot.  The snapshot holds firmware: keep it out of the repo.
 *
 *   c55x_run SNAP [-n INSNS] [-m CMD:DATA[@INSN]]... [-b PC[:COUNT]] [-p PC]... [-w LO[-HI]] [-t] [-r RING] [-d W:N]...
 *
 * A snapshot of the running DSP (N770_C55X_SNAPMSG=N:FILE) goes on from there.  -o FILE: McBSP1's frames (raw s16le
 * stereo); -q: no I/O lines.
 * -l WORD:FILE[@INSN]  loads raw little-endian words at a data address, e.g. a test tone into the ARM's sound buffer
 * -m  an ARM-to-DSP mailbox message (hex), delivered from instruction INSN (decimal) on, once the mailbox is empty
 * -f  fast: whole slices through c55x_run, as the board does (no -b; -m/-l only between slices)
 * -a  each message, and the -l files due with it, waits for the DSP's answer to the one before, as the ARM driver does
 * -D  a line for each DMA channel that is started
 * -R ROM  the mask ROM in front of the memory while the program has it on (tools/c55x/dsp_rom.py; it is not in a snapshot:
 *     without it every table there reads as 0)
 * -b  stop when PC is reached the COUNTth time; -p registers at a PC; -w data writes; -t full trace; -r last N lines
 */
#include "c55x.h"
#include "../../src/qemu-ngage/hw/arm/nokia770_dsp_timer.h"
#include "../../src/qemu-ngage/hw/arm/nokia770_dsp_dma.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SLICE 19200                             /* as the board: 19200 instructions = 100 us */
#define SLICE_US 100

static uint8_t *mem, *rom;                      /* rom: 64 KB, little endian, at FF0000h while ST3_MPNMC is 0 */
static C55Dma dma;
static FILE *pcm;
static int full_dma, quiet, fast, wait_answer, answers;
static int64_t frame_acc;
static uint16_t io[0x10000];
static uint8_t seen[0x10000];
static C55x c;
static uint64_t total;
static int64_t us, next_us = C55_TIMER_PERIOD_US;
static int a2d_full;
static uint16_t a2d_cmd, a2d_data;
static int full_trace, ring_n;
static char (*ring)[128];
static unsigned ring_pos;

static uint8_t pf(void *o, uint32_t b) { (void)o; return mem[b & 0xffffff]; }
static uint16_t dr(void *o, uint32_t w)
{
    (void)o;
    w = (w * 2) & 0xffffff;
    if (rom && w >= 0xff0000 && !(c.r.st3 & ST3_MPNMC)) {
        return rom[w - 0xff0000] | rom[w - 0xff0000 + 1] << 8;
    }
    return mem[w] << 8 | mem[w + 1];
}
static void dw(void *o, uint32_t w, uint16_t v)
{
    (void)o;
    w = (w * 2) & 0xffffff;
    mem[w] = v >> 8;
    mem[w + 1] = v;
}
static uint16_t ior(void *o, uint16_t a)
{
    (void)o;
    if (a >= C55_DMA_BASE && a < C55_DMA_BASE + 0x20 * C55_DMA_CH) {
        return c55_dma_read(&dma, a);
    }
    switch (a) {
    case 0xf800: return a2d_data;
    case 0xf802:
        printf("%8llu mailbox read %04x %04x%s at %06x\n", (unsigned long long)c.insns, a2d_cmd, a2d_data, a2d_full ? "" : " (empty)", c.insn_pc);
        a2d_full = 0;
        return a2d_cmd;
    case 0xf80c: return a2d_full;
    case 0x1404: return c.r.st3 & ST3_CAEN ? 4 : 0;     /* instruction cache status, as the board */
    case 0xf80e: case 0xf810: return 0;         /* the ARM takes every message at once */
    }
    if (!seen[a]++ && !quiet) {
        printf("%8llu io read  %04x = %04x at %06x\n", (unsigned long long)c.insns, a, io[a], c.insn_pc);
    }
    return io[a];
}
static const C55DmaBus dma_bus;
static void iow(void *o, uint16_t a, uint16_t v)
{
    (void)o;
    if (a >= C55_DMA_BASE && a < C55_DMA_BASE + 0x20 * C55_DMA_CH) {
        c55_dma_write(&dma, a, v);
        int ch = (a - C55_DMA_BASE) >> 5;
        const uint16_t *r = dma.r[ch];
        if (full_dma && (a & 0x1f) == DMA_CCR && (v & C55_DMA_EN)) {
            printf("%8llu DMA%d CSDP %04x CCR %04x CICR %04x %04x%04x -> %04x%04x, %u x %u, src index %d %d, dst index %d "
                   "%d\n", (unsigned long long)c.insns, ch, r[DMA_CSDP], v, r[DMA_CICR], r[DMA_CSSA_U], r[DMA_CSSA_L],
                   r[DMA_CDSA_U], r[DMA_CDSA_L], r[DMA_CEN], r[DMA_CFN], (int16_t)r[DMA_CSEI], (int16_t)r[DMA_CSFI],
                   (int16_t)r[DMA_CDEI], (int16_t)r[DMA_CDFI]);
        }
        unsigned irq = c55_dma_start(&dma, a, &dma_bus);
        for (ch = 0; ch < C55_DMA_CH; ch++) {
            if (irq & 1u << ch) {
                c55x_set_irq(&c, c55_dma_vector(ch), 1);
            }
        }
        return;
    }
    if (a == 0xf806) {
        answers++;
        printf("%8llu DSP to ARM %04x %04x\n", (unsigned long long)c.insns, v, io[0xf804]);
    } else if (a != 0xf804 && !quiet) {
        printf("%8llu io write %04x = %04x at %06x\n", (unsigned long long)c.insns, a, v, c.insn_pc);
    }
    if (a == 0x2800) {
        next_us = c55_timer_after_write(io[a], v, us, next_us);
    }
    io[a] = v;
}
static void trap(void *o, uint32_t pc, const uint8_t *b, int len, const char *why)
{
    (void)o;
    printf("%8llu TRAP %06x (%s):", (unsigned long long)c.insns, pc, why);
    for (int i = 0; i < len && i < 8; i++) {
        printf(" %02x", b[i]);
    }
    printf("\n");
}
static void trace(void *o, const char *l)
{
    (void)o;
    int special = !strncmp(l, "PROBE", 5) || !strncmp(l, "WATCH", 5);
    if (full_trace || special) {
        printf("%8llu %s\n", (unsigned long long)c.insns, l);
    } else if (ring_n) {
        snprintf(ring[ring_pos++ % ring_n], sizeof(ring[0]), "%8llu %s", (unsigned long long)c.insns, l);
    }
}
static const C55xBus bus = { NULL, pf, dr, dw, ior, iow, trap, trace };

static uint16_t dma_rd(void *o, int port, uint32_t a) { return port == 3 ? 0 : dr(o, a >> 1); }
static void dma_wr(void *o, int port, uint32_t a, uint16_t v)
{
    if (port == 3) {
        io[(a >> 1) & 0xffff] = v;
    } else {
        dw(o, a >> 1, v);
        c55x_mem_written(a >> 1);
    }
}
static const C55DmaBus dma_bus = { NULL, dma_rd, dma_wr };

/* McBSP1 in one slice, as the board's c55_mcbsp_slice */
static void mcbsp_slice(void)
{
    if (!(io[0x8c04] & 1)) {
        frame_acc = 0;
        return;
    }
    frame_acc += (int64_t)SLICE_US * c55_mcbsp_rate(io[0x8c0b], io[0x8c0a]);
    while (frame_acc >= 1000000) {
        frame_acc -= 1000000;
        unsigned irq = c55_dma_event(&dma, C55_EVT_XMIT1, &dma_bus);
        if (pcm) {
            fwrite(&io[0x8c02], 2, 2, pcm);
        }
        for (int ch = 0; ch < C55_DMA_CH; ch++) {
            if (irq & 1u << ch) {
                c55x_set_irq(&c, c55_dma_vector(ch), 1);
            }
        }
        if (irq) {
            break;
        }
    }
}

static void load_words(uint32_t word, const char *name)
{
    FILE *f = fopen(name, "rb");
    uint8_t b[2];

    if (!f) {
        fprintf(stderr, "%s: cannot open\n", name);
        exit(1);
    }
    for (; fread(b, 1, 2, f) == 2; word++) {
        dw(NULL, word, (uint16_t)(b[1] << 8 | b[0]));
    }
    fclose(f);
}

int main(int argc, char **argv)
{
    uint64_t max = 5000000;
    struct { unsigned cmd, data; unsigned long long at; } msg[512];
    struct { uint32_t word; char *name; unsigned long long at; } load[512];
    int nl = 0, l = 0;
    uint32_t da[8], dn[8], brk = 0;
    uint32_t taken = 0;
    int line = 0;
    int nmsg = 0, m = 0, nd = 0, np = 0, hits = 1;
    uint32_t probes[8] = { 0 }, wlo = 0, whi = 0;

    if (argc < 2) {
        fprintf(stderr, "usage: c55x_run SNAP [options], see the source\n");
        return 2;
    }
    for (int i = 2; i < argc; i++) {
        char *o = argv[i], *a = i + 1 < argc ? argv[i + 1] : "", *e;
        if (!strcmp(o, "-t")) {
            full_trace = 1;
            continue;
        }
        if (!strcmp(o, "-a")) {
            wait_answer = 1;
            continue;
        }
        if (!strcmp(o, "-f")) {
            fast = 1;
            continue;
        }
        if (!strcmp(o, "-D")) {
            full_dma = 1;
            continue;
        }
        if (!strcmp(o, "-q")) {
            quiet = 1;
            continue;
        }
        i++;
        if (!strcmp(o, "-o")) {
            pcm = fopen(a, "wb");
        } else if (!strcmp(o, "-R")) {
            FILE *f = fopen(a, "rb");
            rom = malloc(0x10000);
            if (!f || fread(rom, 1, 0x10000, f) != 0x10000) {
                fprintf(stderr, "%s: not a 64 KB ROM\n", a);
                return 1;
            }
            fclose(f);
        } else if (!strcmp(o, "-n")) {
            max = strtoull(a, NULL, 0);
        } else if (!strcmp(o, "-m") && nmsg < 512) {
            msg[nmsg].at = 0;
            if (sscanf(a, "%x:%x@%llu", &msg[nmsg].cmd, &msg[nmsg].data, &msg[nmsg].at) >= 2) {
                nmsg++;
            }
        } else if (!strcmp(o, "-l") && nl < 512) {
            load[nl].name = strchr(a, ':');
            if (!load[nl].name) {
                fprintf(stderr, "-l WORD:FILE[@INSN]\n");
                return 2;
            }
            load[nl].name++;
            load[nl].at = 0;
            load[nl].word = strtoul(a, NULL, 16);
            if ((e = strrchr(load[nl].name, '@'))) {
                *e = 0;
                load[nl].at = strtoull(e + 1, NULL, 0);
            }
            nl++;
        } else if (!strcmp(o, "-b")) {
            brk = strtoul(a, &e, 16);
            hits = *e == ':' ? atoi(e + 1) : 1;
        } else if (!strcmp(o, "-p") && np < 8) {
            probes[np++] = strtoul(a, NULL, 16);
        } else if (!strcmp(o, "-w")) {
            wlo = strtoul(a, &e, 16);
            whi = *e == '-' ? strtoul(e + 1, NULL, 16) : wlo;
        } else if (!strcmp(o, "-r")) {
            ring_n = atoi(a);
        } else if (!strcmp(o, "-d") && nd < 8) {
            da[nd] = strtoul(a, &e, 16);
            dn[nd++] = *e == ':' ? strtoul(e + 1, NULL, 16) : 8;
        } else {
            fprintf(stderr, "bad option %s\n", o);
            return 2;
        }
    }
    mem = calloc(1, 0x1000002);
    ring = calloc(ring_n + 1, sizeof(ring[0]));
    FILE *f = fopen(argv[1], "rb");
    if (!f || fread(mem, 1, 0x1000000, f) != 0x1000000) {
        fprintf(stderr, "%s: not a 16 MB snapshot\n", argv[1]);
        return 1;
    }
    static C55Snap snap;
    int running = fread(&snap, sizeof(snap), 1, f) == 1 && snap.magic == C55_SNAP_MAGIC;
    fclose(f);
    c55x_init(&c, &bus);
    c55x_reset_vec(&c, 0xffff00);
    if (running) {
        c.r = snap.regs;
        c.idle = snap.idle;
        c.stack_mode = snap.stack_mode;
        memcpy(c.mmr_mem, snap.mmr_mem, sizeof(c.mmr_mem));
        memcpy(io, snap.io, sizeof(io));
        dma = snap.dma;
    }
    c.trace = full_trace || ring_n;
    c.mem_private = 1;
    memcpy(c.probe_pc, probes, sizeof(probes));
    c.watch_lo = wlo;
    c.watch_hi = whi;
    int r = C55X_OK;
    while (total < max && r != C55X_TRAP) {
        if ((io[0x2800] & 1) && us >= next_us) {
            c55x_set_irq(&c, 23, 1);
            next_us += C55_TIMER_PERIOD_US;
        }
        mcbsp_slice();
        if (line && c.irq_taken[5] == taken) {      /* the mailbox line stays up until its interrupt is entered */
            c55x_set_irq(&c, 5, 1);
        }
        for (int k = 0; k < SLICE; k++, total++) {
            while (l < nl && total >= load[l].at && (!wait_answer || (answers >= m && m < nmsg && load[l].at <= msg[m].at))) {
                load_words(load[l].word, load[l].name);
                l++;
            }
            if (m < nmsg && !a2d_full && total >= msg[m].at && (!wait_answer || answers >= m)) {
                a2d_cmd = msg[m].cmd;
                a2d_data = msg[m].data;
                a2d_full = 1;
                m++;
                line = 1;
                taken = c.irq_taken[5];
            }
            if (fast) {
                r = c55x_run(&c, SLICE);
                total += SLICE - 1;             /* the whole slice's time has passed, also when a waiting loop was cut */
                k = SLICE - 1;
                continue;
            }
            r = c55x_step(&c);
            if (r == C55X_TRAP || (brk && c.r.pc == brk && !--hits)) {
                r = C55X_TRAP;
                break;
            }
        }
        us += SLICE_US;
    }
    for (int i = 0; i < ring_n; i++) {
        char *l = ring[(ring_pos + i) % ring_n];
        if (*l) {
            puts(l);
        }
    }
    const C55xRegs *q = &c.r;
    printf("END %llu steps, %llu insns, pc %06x%s sp %02x%04x ssp %04x st0-3 %04x %04x %04x %04x reta %06x ier %04x %04x ifr %04x %04x\n",
           (unsigned long long)total, (unsigned long long)c.insns, q->pc, c.idle ? " idle" : "", q->sph, q->sp, q->ssp,
           q->st0, q->st1, q->st2, q->st3, q->reta, q->ier0, q->ier1, q->ifr0, q->ifr1);
    for (int i = 0; i < 8; i++) {
        printf("XAR%d %02x%04x ", i, q->arh[i], q->ar[i]);
    }
    printf("\nT %04x %04x %04x %04x AC", q->t[0], q->t[1], q->t[2], q->t[3]);
    for (int i = 0; i < 4; i++) {
        printf(" %010llx", (unsigned long long)q->ac[i]);
    }
    printf("\n");
    for (int k = 0; k < nd; k++) {
        for (uint32_t i = 0; i < dn[k]; i++) {
            if (!(i % 8)) {
                printf("%s%06x:", i ? "\n" : "", da[k] + i);
            }
            printf(" %04x", dr(NULL, da[k] + i));
        }
        printf("\n");
    }
    return 0;
}
