/*
 * Motorola Paragon (A920/A925, A1000): the OMAP1510's C55x DSP as ehwaomap.PDD (TI DSP/BIOS Bridge) sees it (H-par-dsp).
 *
 * QEMU has no TMS320C55x. The ARM side is the phone's own and unmodified: the PDD maps the DSP's shared memory
 * through the DSP MMU, writes a branch to the program's entry into the DSP's internal memory, releases the DSP and
 * waits for the program to clear its sync word. This file is the DSP's memory, its MMU and mailbox 1, and the first
 * thing the program does.
 *
 * Evidence: [V PDD] = ehwaomap.PDD (A1000 54.08.00, its code at 0x50eff9e8..0x50f09024 and a run),
 * [I] = inferred from the OMAP1510's layout (as nokia770_dsp.c's 1710, the same blocks).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "hw/core/irq.h"
#include "moto_paragon_bp.h"

#define DSP_INTERNAL    0x28000                 /* DARAM 64 KB, SARAM 96 KB, at 0xE0000000 for the ARM [I] */
#define DSP_ARM_BASE    0xe0000000
#define DSP_TLB         32
#define DSP_CAM_VALID   4
#define DSP_SHM         0x400000                /* the first entry the PDD loads: its shared memory [V PDD 0x50f08d94] */

/*
 * The shared memory, as the PDD lays it out (its constants, not the DSP image's) [V PDD 0x50efe3xx, run]:
 *   SHM+0x10            the control block: 16-bit words, +2 the host's mask (0xFFFF until the program runs), then the
 *                       channel descriptors at +0x98 + n * 0x20
 *   SHM+0x2a8           the input channel buffer (DSP to ARM), 0xFE24 bytes; SHM+0x100cc the output one
 *   SHM+0x1fef0         message area, 0x110 bytes: DSP to ARM {buf_empty, post_swi, size, -} and 8 messages of 16
 *                       bytes, then at SHM+0x1ff78 the same for ARM to DSP
 */
#define SHM_CTRL        0x10
#define SHM_CTRL_LOG    0x298                   /* the control block and the descriptors, logged when they change */
#define SHM_MSG_IN      0x1fef0                 /* DSP to ARM */
#define SHM_MSG_OUT     0x1ff78                 /* ARM to DSP */
#define SHM_MSGS        8
/* control block words [V PDD 0x50efe620 output, 0x50efeda4 input] */
#define CTL_DSP_FREE    0x00                    /* channels the DSP has a buffer free on */
#define CTL_HOST_FREE   0x02                    /* channels the ARM has a buffer free on */
#define CTL_IN_FULL     0x04                    /* DSP to ARM: full, channel, size in words */
#define CTL_IN_ID       0x06
#define CTL_IN_SIZE     0x08
#define CTL_OUT_FULL    0x0a                    /* ARM to DSP */
#define CTL_OUT_ID      0x0c
#define CTL_OUT_SIZE    0x0e
#define SHM_CHNL_IN     0x2a8                   /* the buffers [V run: the PDD's pointers] */
#define SHM_CHNL_OUT    0x100cc

static struct {
    uint32_t lock, cam, ram;
    struct {
        uint32_t cam, ram;
    } tlb[DSP_TLB];
} mmu;

static struct {
    uint16_t a2d[2], d2a1[2], d2a2[2];          /* {data, command}: ARM to DSP 1, DSP to ARM 1 and 2 */
    bool a2d_full, d2a1_full, d2a2_full;
    qemu_irq irq;                               /* "Lv1_DSPMailBox1" [V PDD] */
} mb;

static QEMUTimer *dsp_timer;
static uint16_t shm_seen[SHM_CTRL_LOG / 2];    /* the control block as last logged */
/* DSP to ARM messages waiting for the ARM's area to be empty: {cmd, arg1, arg2, queue}, little-endian [V PDD 0x50eff128] */
#define MSGQ_LEN        32
static uint32_t msgq[MSGQ_LEN][4];
static unsigned msgq_n;
static bool (*dsp_running)(void);
static bool dsp_was_running;
static unsigned dsp_logged;

/* ---- MMU (OMAP1 layout: CAM {va bits 23..22 in the high half, va >> 6 | valid | page size}, RAM {pa}) ---- */

static uint32_t cam_va(uint32_t cam)
{
    return (cam >> 16 & 3) << 22 | (cam & 0xfff0) << 6;
}

static uint32_t cam_page(uint32_t cam)
{
    static const uint32_t PAGE[4] = { 0x100000, 0x10000, 0x1000, 0x400 };

    return PAGE[cam & 3];
}

static hwaddr dsp_phys(uint32_t a)
{
    if (a < DSP_INTERNAL) {
        return DSP_ARM_BASE + a;
    }
    for (int i = 0; i < DSP_TLB; i++) {
        uint32_t c = mmu.tlb[i].cam, size = cam_page(c);

        if ((c & DSP_CAM_VALID) && (a & ~(size - 1)) == cam_va(c)) {
            return (mmu.tlb[i].ram & ~(size - 1)) + (a & (size - 1));
        }
    }
    return HWADDR_MAX;
}

static uint64_t dsp_mmu_read(void *opaque, hwaddr addr, unsigned size)
{
    switch (addr) {
    case 0x24: return mmu.lock;
    case 0x2c: return mmu.cam >> 16;
    case 0x30: return mmu.cam & 0xffff;
    case 0x34: return mmu.ram >> 16;
    case 0x38: return mmu.ram & 0xffff;
    default:   return 0;                        /* no fault */
    }
}

static void dsp_mmu_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    int victim = (mmu.lock >> 4) & (DSP_TLB - 1);

    switch (addr) {
    case 0x24: mmu.lock = val; break;
    case 0x2c: mmu.cam = deposit32(mmu.cam, 16, 16, val); break;
    case 0x30: mmu.cam = deposit32(mmu.cam, 0, 16, val); break;
    case 0x34: mmu.ram = deposit32(mmu.ram, 16, 16, val); break;
    case 0x38: mmu.ram = deposit32(mmu.ram, 0, 16, val); break;
    case 0x28:                                  /* LD_TLB [V PDD: CAM, RAM, LOCK, then 1] */
        if (val & 1) {
            mmu.tlb[victim].cam = mmu.cam | DSP_CAM_VALID;
            mmu.tlb[victim].ram = mmu.ram;
            qemu_log_mask(LOG_UNIMP, "paragon-dsp: tlb %d dsp %06x -> %08x (%x)\n", victim, cam_va(mmu.cam),
                          mmu.ram & ~(cam_page(mmu.cam) - 1), cam_page(mmu.cam));
        }
        break;
    case 0x3c:                                  /* flush all */
        memset(mmu.tlb, 0, sizeof(mmu.tlb));
        break;
    }
}

static const MemoryRegionOps dsp_mmu_ops = {
    .read = dsp_mmu_read,
    .write = dsp_mmu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 2, .max_access_size = 2 },
};

/* ---- mailbox (0xFFFCF000) [I: the OMAP1510's: 0/4 ARM to DSP, 8/C and 10/14 DSP to ARM, flags at 18, 1C, 20] -- */

static void mb_update(void)
{
    qemu_set_irq(mb.irq, mb.d2a1_full);
}

static void dsp_mailbox(uint16_t cmd, uint16_t data);
static void dsp_notify(void);

static uint64_t dsp_mb_read(void *opaque, hwaddr addr, unsigned size)
{
    switch (addr) {
    case 0x00: return mb.a2d[1];
    case 0x04: return mb.a2d[0];
    case 0x08: return mb.d2a1[1];
    case 0x0c:                                  /* reading the command takes the message [I] */
        mb.d2a1_full = false;
        mb_update();
        return mb.d2a1[0];
    case 0x10: return mb.d2a2[1];
    case 0x14:
        mb.d2a2_full = false;
        return mb.d2a2[0];
    case 0x18: return mb.a2d_full;
    case 0x1c: return mb.d2a1_full;
    case 0x20: return mb.d2a2_full;
    default:   return 0;
    }
}

static void dsp_mb_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    switch (addr) {
    case 0x00: mb.a2d[1] = val; break;          /* data */
    case 0x04:                                  /* command: the message goes [I] */
        mb.a2d[0] = val;
        mb.a2d_full = true;
        dsp_mailbox(mb.a2d[0], mb.a2d[1]);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "paragon-dsp: mailbox W %02x %04x\n", (unsigned)addr, (unsigned)val);
    }
}

static const MemoryRegionOps dsp_mb_ops = {
    .read = dsp_mb_read,
    .write = dsp_mb_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 2, .max_access_size = 2 },
};

/* ---- the program ---------------------------------------------------------------------------------------- */

static uint16_t shm_rd(hwaddr shm, uint32_t o)
{
    return address_space_lduw_le(&address_space_memory, shm + o, MEMTXATTRS_UNSPECIFIED, NULL);
}

static void shm_wr(hwaddr shm, uint32_t o, uint16_t v)
{
    address_space_stw_le(&address_space_memory, shm + o, v, MEMTXATTRS_UNSPECIFIED, NULL);
}

/* what the ARM changed in the control block since the last look */
static void shm_log_ctrl(hwaddr shm)
{
    for (unsigned i = 0; i < SHM_CTRL_LOG / 2; i++) {
        uint16_t v = shm_rd(shm, SHM_CTRL + i * 2);

        if (v != shm_seen[i] && dsp_logged < 400) {
            dsp_logged++;
            qemu_log_mask(LOG_UNIMP, "paragon-dsp: ctrl+%03x %04x -> %04x\n", i * 2, shm_seen[i], v);
        }
        shm_seen[i] = v;
    }
}

static bool shm_put_msgs(hwaddr shm)
{
    unsigned n = MIN(msgq_n, SHM_MSGS);

    if (!n || shm_rd(shm, SHM_MSG_IN) == 0) {
        return false;                           /* nothing, or the ARM has not read the last ones */
    }
    for (unsigned i = 0; i < n; i++) {
        for (unsigned j = 0; j < 4; j++) {
            address_space_stl_le(&address_space_memory, shm + SHM_MSG_IN + 8 + i * 16 + j * 4, msgq[i][j],
                                 MEMTXATTRS_UNSPECIFIED, NULL);
        }
    }
    msgq_n -= n;
    memmove(msgq, msgq[n], msgq_n * sizeof(msgq[0]));
    shm_wr(shm, SHM_MSG_IN + 4, n);
    shm_wr(shm, SHM_MSG_IN, 0);                 /* not empty */
    return true;
}

/*
 * A node's task answers every message with the same command [V maudiopolicyserver 0x50e4ecc8: another command is
 * "DSP rejected"]; for 0x66 and 0x67 arg2 is a UID that must not be 0 [V 0x50e4ed00] [inferred: any non-zero].
 * The node-exit command 0x80000000 (sent by ehwaomap.PDD 0x50f031e4 when a node is terminated) is answered with
 * the exit acknowledgement 0x40000000, the only command the PDD's receive path takes as "node exited" [V PDD
 * 0x50eff22c]; arg1 = the node's exit status, 0 [inferred]. An echo left the terminate request open for ever:
 * startup.app's video player waited in it, so uuudserver never acknowledged power event RfOn and QStart never
 * removed the splash (H-par-dsp).
 */
#define NODE_EXIT     0x80000000u
#define NODE_EXIT_ACK 0x40000000u

/*
 * The video decoder's 2 ("play", arg1:arg2 = a 32-bit clock) is the one command it reads no answer to [V A1000
 * mp4videodecoderserver.gc CGCDecode::StartL 0x50f79094]. The echo stayed queued, DoStopL (0x50f77a4c) read it as
 * the answer to its 4 and left with error 3 [V run]; the client closed its session and startup.app used it again:
 * KERN-EXEC 0 in a system thread, a kernel fault. The audio nodes' 2 carries a sample rate and is answered; that is
 * how the two are told apart [inferred: a clock whose high half is 8000 or more would be taken for a rate].
 * The audio policy server's node is always answered: its one send routine waits for the same command back whatever
 * it sent [V A1000 maudiopolicyserver 0x50e4eb94], a "2 0 0" included. Without that answer the server hung, and the
 * first volume key hung EikSrvs, so the whole UI, in it [V run]. Commands 0x60..0x7f are only its own; the
 * first is 0x72, at its start [V run, both phones].
 */
#define NODE_PLAY     2
#define POLICY_FIRST  0x60
#define POLICY_LAST   0x7f
static uint32_t policy_node;
#define RATE_MIN      8000
#define RATE_MAX      48000

/* answers a real DSP gives later, moved to the message area by dsp_tick when due */
#define LATER_LEN 8
static struct { uint32_t m[4]; int64_t due_ms; } later[LATER_LEN];
static unsigned later_n;

static void node_later(const uint32_t m[4], int64_t ms)
{
    if (later_n == LATER_LEN) {
        qemu_log_mask(LOG_GUEST_ERROR, "paragon-dsp: delayed queue full\n");
        return;
    }
    memcpy(later[later_n].m, m, sizeof(later[0].m));
    later[later_n++].due_ms = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + ms;
}

static void node_message(const uint32_t m[4])
{
    if (msgq_n == MSGQ_LEN) {
        qemu_log_mask(LOG_GUEST_ERROR, "paragon-dsp: message queue full\n");
        return;
    }
    if (m[0] == NODE_EXIT) {
        const uint32_t ack[4] = { NODE_EXIT_ACK, 0, 0, m[3] };

        memcpy(msgq[msgq_n++], ack, sizeof(msgq[0]));
        return;
    }
    if (m[0] >= POLICY_FIRST && m[0] <= POLICY_LAST) {
        policy_node = m[3];
    }
    if (m[0] == NODE_PLAY && m[1] < RATE_MIN && m[3] != policy_node) {
        return;
    }
    memcpy(msgq[msgq_n], m, sizeof(msgq[0]));
    if ((m[0] == 0x66 || m[0] == 0x67) && !m[2]) {
        msgq[msgq_n][2] = 1;
    }
    msgq_n++;
}

/*
 * A GC audio decoder node (mp4aacdecoder.gc's CAACSession [V A925 0x50cbb470, CAACSession::MessageReceivedL]):
 * 2 = the sample rate (arg1, Hz), 3 = "decode" (no arguments), 8 = "frames played?"; the answer to 8 carries the
 * frames played in arg1, which the session turns into the playing time (FUN_50cbcdfc). An echo gave back the
 * request's own words. The stand-in plays in virtual time from "decode": frames = elapsed * rate / 1024 (AAC frames)
 * [inferred], and sends 4 half a second after a buffer marked as the last one; an instant 4 made the session send
 * the same buffers for ever [V run]. The A925's start-up clip (AAC + MPEG-4) ends with these and NODE_PLAY's fix
 * together [V run]; which of them it needs was not tested apart [doubt].
 */
#define GC_RATE         2
#define GC_DECODE       3
#define GC_FRAMES       8
#define GC_DONE         4                       /* "decode complete": all buffers up to the last one played */
#define GC_HDR_LAST     0x10                    /* byte 3 of a buffer's header = the high byte of DSP word 1 */
#define AAC_FRAME       1024

#define GC_DONE_MS      500                     /* "playing" the buffers before "done" [inferred: any delay] */

static uint32_t gc_node, gc_rate;
static int64_t gc_start_ms;

static bool gc_message(uint32_t m[4])
{
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);

    if (m[0] == GC_RATE && m[1] >= RATE_MIN && m[1] <= RATE_MAX) {
        gc_node = m[3];
        gc_rate = m[1];
        gc_start_ms = 0;
    } else if (m[0] == GC_DECODE && !m[1] && !m[2] && m[3] == gc_node && !gc_start_ms) {
        gc_start_ms = now;                      /* a later "decode" (a restart) does not reset the clock */
    } else if (m[0] == GC_FRAMES && m[3] == gc_node && gc_rate) {
        m[1] = (now - gc_start_ms) * gc_rate / AAC_FRAME / 1000;
        m[2] = 0;
        return true;
    }
    return false;
}

/* messages the ARM posted: taken, each answered by its node */
static void shm_take_msgs(hwaddr shm)
{
    unsigned n = shm_rd(shm, SHM_MSG_OUT + 4);

    if (shm_rd(shm, SHM_MSG_OUT) != 0) {
        return;                                 /* empty */
    }
    for (unsigned i = 0; i < n && i < SHM_MSGS; i++) {
        uint32_t m[4];

        for (unsigned j = 0; j < 4; j++) {
            m[j] = address_space_ldl_le(&address_space_memory, shm + SHM_MSG_OUT + 8 + i * 16 + j * 4,
                                        MEMTXATTRS_UNSPECIFIED, NULL);
        }
        qemu_log_mask(LOG_UNIMP, "paragon-dsp: msg %x %x %x to %x\n", m[0], m[1], m[2], m[3]);
        if (gc_message(m)) {
            qemu_log_mask(LOG_UNIMP, "paragon-dsp: %x plays: %u frames\n", m[3], m[1]);
        }
        if (m[3]) {
            node_message(m);
        }
    }
    shm_wr(shm, SHM_MSG_OUT + 4, 0);
    shm_wr(shm, SHM_MSG_OUT, 1);                /* buf_empty: the ARM may post again */
}

/* DSP to ARM: "look at the shared memory" (0: no power-management value, so the PDD scans) [V PDD 0x50eff990] */
static void dsp_notify(void)
{
    mb.d2a1[0] = mb.d2a1[1] = 0;
    mb.d2a1_full = true;
    mb_update();
}

/*
 * The RMS server's answer to a command (channel 0 in, channel 1 out [V run]): two 32-bit DSP words {status, value},
 * status 0 = done, value = the node's environment for RMS_createNode (any non-zero DSP address) [I: DSP/BIOS Bridge
 * RMS convention]. Padded to the 0x40 bytes the PDD reads [V PDD 0x50f06688].
 */
#define RMS_CHNL_CMD    0
#define RMS_CHNL_REPLY  1
#define RMS_REPLY_WORDS 0x20

static unsigned rms_nodes;


static void rms_reply(hwaddr shm, uint32_t status, uint32_t value)
{
    uint16_t w[4] = { status >> 16, status, value >> 16, value };

    for (unsigned i = 0; i < RMS_REPLY_WORDS; i++) {
        shm_wr(shm, SHM_CHNL_IN + i * 2, i < 4 ? w[i] : 0);
    }
    shm_wr(shm, SHM_CTRL + CTL_IN_ID, RMS_CHNL_REPLY);
    shm_wr(shm, SHM_CTRL + CTL_IN_SIZE, RMS_REPLY_WORDS);
    shm_wr(shm, SHM_CTRL + CTL_IN_FULL, 1);
    qemu_log_mask(LOG_UNIMP, "paragon-dsp: chnl %u in: status %x value %x\n", RMS_CHNL_REPLY, status, value);
}

/* a buffer the ARM wrote on one of the DSP's channels: taken, logged as DSP words */
static void shm_take_output(hwaddr shm)
{
    unsigned id, words;
    char line[3 * 24 * 5 + 1];
    size_t n = 0;

    if (shm_rd(shm, SHM_CTRL + CTL_OUT_FULL) == 0) {
        return;
    }
    id = shm_rd(shm, SHM_CTRL + CTL_OUT_ID);
    words = shm_rd(shm, SHM_CTRL + CTL_OUT_SIZE);
    for (unsigned i = 0; i < words && i < 24; i++) {
        uint16_t w = shm_rd(shm, SHM_CHNL_OUT + i * 2);

        n += snprintf(line + n, sizeof(line) - n, " %04x", w);
    }
    qemu_log_mask(LOG_UNIMP, "paragon-dsp: chnl %u out [%u words]%s\n", id, words, line);
    shm_wr(shm, SHM_CTRL + CTL_OUT_FULL, 0);
    shm_seen[CTL_OUT_FULL / 2] = 0;
    if (id != RMS_CHNL_CMD && words >= 2 && gc_rate && shm_rd(shm, SHM_CHNL_OUT) == 0 &&
        (shm_rd(shm, SHM_CHNL_OUT + 2) >> 8) & GC_HDR_LAST) {
        qemu_log_mask(LOG_UNIMP, "paragon-dsp: last buffer on chnl %u: %x done in %d ms\n", id, gc_node, GC_DONE_MS);
        const uint32_t done[4] = { GC_DONE, 0, 0, gc_node };

        node_later(done, GC_DONE_MS);
    }
    if (id == RMS_CHNL_CMD) {
        if (shm_rd(shm, SHM_CTRL + CTL_IN_FULL) || !(shm_rd(shm, SHM_CTRL + CTL_HOST_FREE) & 1 << RMS_CHNL_REPLY)) {
            qemu_log_mask(LOG_UNIMP, "paragon-dsp: no room for the RMS answer [doubt: queue it]\n");
        } else {
            rms_reply(shm, 0, 0x8000 + 0x40 * ++rms_nodes);
        }
    }
    dsp_notify();
}

static void dsp_mailbox(uint16_t cmd, uint16_t data)
{
    hwaddr shm = dsp_phys(DSP_SHM);

    if (dsp_logged < 400) {
        dsp_logged++;
        qemu_log_mask(LOG_UNIMP, "paragon-dsp: ARM->DSP %04x %04x\n", cmd, data);
    }
    mb.a2d_full = false;                        /* taken at once [inferred] */
    if (shm != HWADDR_MAX && dsp_was_running) {
        shm_log_ctrl(shm);
        shm_take_msgs(shm);
        shm_take_output(shm);
        if (msgq_n) {
            shm_put_msgs(shm);
            dsp_notify();
        }
    }
}

/*
 * The program's start: the PDD writes 0xFFFF to a halfword of the shared memory before it releases the DSP and spins
 * until it reads 0 [V PDD 0x50f08f20]. Which halfword is the program's own choice (a symbol of the base image); the
 * one the PDD set is the only 0xFFFF in the first words [V run: SHM+0x12, A1000] [inferred for other images].
 */
static void dsp_start(void)
{
    hwaddr shm = dsp_phys(DSP_SHM);

    if (shm == HWADDR_MAX) {
        qemu_log_mask(LOG_GUEST_ERROR, "paragon-dsp: started with no shared memory mapped\n");
        return;
    }
    for (unsigned o = 0; o < 0x80; o += 2) {
        if (address_space_lduw_le(&address_space_memory, shm + o, MEMTXATTRS_UNSPECIFIED, NULL) == 0xffff) {
            address_space_stw_le(&address_space_memory, shm + o, 0, MEMTXATTRS_UNSPECIFIED, NULL);
            qemu_log_mask(LOG_UNIMP, "paragon-dsp: started, sync word SHM+%02x cleared\n", o);
            shm_wr(shm, SHM_MSG_OUT, 1);        /* the ARM's message area is empty [inferred: the PDD posts only then] */
            shm_wr(shm, SHM_MSG_IN, 1);
            shm_wr(shm, SHM_CTRL + CTL_DSP_FREE, 0xffff);   /* a buffer free on every channel [inferred] */
            shm_log_ctrl(shm);
            return;
        }
    }
    qemu_log_mask(LOG_UNIMP, "paragon-dsp: started, no sync word yet\n");
}

static void dsp_tick(void *opaque)
{
    bool run = dsp_running();

    if (run && !dsp_was_running) {
        dsp_start();
    }
    dsp_was_running = run;
    if (run) {
        int64_t now = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);
        hwaddr shm = dsp_phys(DSP_SHM);

        for (unsigned i = 0; i < later_n;) {
            if (later[i].due_ms <= now) {
                node_message(later[i].m);
                later[i] = later[--later_n];
            } else {
                i++;
            }
        }
        if (msgq_n && shm != HWADDR_MAX && shm_put_msgs(shm)) {  /* also what waited for the ARM to read */
            dsp_notify();
        }
    }
    timer_mod(dsp_timer, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) + 500);
}

void paragon_dsp_reset(void)
{
    memset(&mmu, 0, sizeof(mmu));
    memset(mb.a2d, 0, sizeof(mb.a2d));
    mb.a2d_full = mb.d2a1_full = mb.d2a2_full = false;
    mb_update();
    dsp_was_running = false;
    rms_nodes = 0;
    gc_node = gc_rate = 0;
    policy_node = 0;
    later_n = 0;
    msgq_n = 0;
    timer_mod(dsp_timer, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) + 500);
}

void paragon_dsp_init(MemoryRegion *sys, qemu_irq irq, bool (*running)(void))
{
    static MemoryRegion ram, mbox, mmur;

    mb.irq = irq;
    dsp_running = running;
    dsp_timer = timer_new_us(QEMU_CLOCK_VIRTUAL, dsp_tick, NULL);
    memory_region_init_ram(&ram, NULL, "paragon.dspram", DSP_INTERNAL, &error_fatal);
    memory_region_add_subregion_overlap(sys, DSP_ARM_BASE, &ram, 15);
    memory_region_init_io(&mbox, NULL, &dsp_mb_ops, NULL, "paragon.mailbox", 0x24);
    memory_region_add_subregion_overlap(sys, 0xfffcf000, &mbox, 20);
    memory_region_init_io(&mmur, NULL, &dsp_mmu_ops, NULL, "paragon.dspmmu", 0x54);
    memory_region_add_subregion_overlap(sys, 0xfffed200, &mmur, 20);
}
