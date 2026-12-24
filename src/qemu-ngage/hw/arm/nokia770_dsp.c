/*
 * Nokia 770 (SU-18) and N800 (RX-34): the DSP side of Nokia's DSP Gateway (H-su18-dsp, H-rx34-dsp).
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * QEMU has no TMS320C55x. The ARM side is complete and unmodified: dsp_dld loads avs_kernel.out (DSP_IMAGES) into the
 * DSP's memory, programs its MMU and starts it. This file then answers on the mailbox as that program would: the
 * gateway protocol (configuration, task descriptions, buffers), and the tasks with sound (pcm0, pcm1, pcm2) and
 * without a visible result (audiopp, avsync, pcm_rec1). The task descriptions are the firmware's own, read from the memory the
 * loader filled. Tasks that decode (mp3dec, aacdec, mpeg4dec, ...) are refused, as a DSP out of memory does.
 *
 * Evidence: [V kernel] = vmlinux's omapdsp driver, [V image] = avs_kernel.out's sections and symbols, [V esd], [V gst]
 * = libesd.so.0.2.35, libgstdspaudio.so.0.0.0.
 *
 * The N800 has the same gateway on an OMAP2420: one 32-bit word a message in the mailbox, 32-bit MMU entries, the DSP's
 * memory elsewhere, newer builds of the same DSP program.
 */
#include "qemu/osdep.h"
#include "qemu/audio.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "nokia770_dsp_timer.h"
#include "nokia770_dsp_dma.h"
#include "nokia770_dsp_bb5.h"
#include "nokian800_dsp_io.h"
#include "qapi/error.h"
#include "qemu/main-loop.h"
#include "qemu/rcu.h"
#include "qemu/thread.h"
#include "system/address-spaces.h"
#include "system/system.h"
#include "hw/core/irq.h"
#include "nokia770_dsp.h"

/* ---- the DSP's memory: byte addresses in its 16 MB space ------------------------------------------- */

#define DSP_INTERNAL    0x28000                 /* DARAM 64 KB, SARAM 96 KB */
#define DSP_TLB         32

static hwaddr dsp_arm_base;                     /* its internal memory as the ARM sees it */

static struct {
    uint32_t lock, cam, ram, rd_cam, rd_ram, cntl;  /* the 770 has the entries as two 16-bit halves */
    uint32_t ttb;                               /* OMAP2420: the page tables, used when cntl bit 2 is set */
    struct {
        uint32_t cam, ram;
    } tlb[DSP_TLB];
    bool omap2;
} dsp_mmu;

#define DSP_CAM_VALID   4
#define DSP_CAM_KEEP    8

static uint32_t dsp_cam_va(uint32_t cam)
{
    return dsp_mmu.omap2 ? cam & 0xfffff000 : (cam >> 16 & 3) << 22 | (cam & 0xfff0) << 6;
}

static uint32_t dsp_page(uint32_t cam)
{
    static const uint32_t PAGE[2][4] = {
        { 0x100000, 0x10000, 0x1000, 0x400 }, { 0x100000, 0x10000, 0x1000, 0x1000000 },
    };

    return PAGE[dsp_mmu.omap2][cam & 3];
}

/* the OMAP2420's table walker: ARM page tables [V kernel: TTB, sections and 4 or 64 KB pages] */
static hwaddr dsp_walk(uint32_t a)
{
    uint32_t e = address_space_ldl_le(&address_space_memory, dsp_mmu.ttb + (a >> 20) * 4, MEMTXATTRS_UNSPECIFIED,
                                      NULL);

    if ((e & 3) == 2) {
        return e & 1 << 18 ? (e & 0xff000000) + (a & 0xffffff) : (e & 0xfff00000) + (a & 0xfffff);
    }
    if ((e & 3) == 1) {
        e = address_space_ldl_le(&address_space_memory, (e & 0xfffffc00) + (a >> 12 & 0xff) * 4,
                                 MEMTXATTRS_UNSPECIFIED, NULL);
        if ((e & 3) == 1) {
            return (e & 0xffff0000) + (a & 0xffff);
        }
        if (e & 2) {
            return (e & 0xfffff000) + (a & 0xfff);
        }
    }
    return HWADDR_MAX;
}

/* A miss of the TLB, OMAP16xx: the fault's address and kind are shown, line 7 of the ARM's first interrupt controller asks
 * for the entry, and the access goes on once the ARM has loaded it and written IT_ACK [V EHWAOMAP.pdd 5023030Ch].  The
 * bridge maps the buffers of a task so: it flushes the TLB and loads a 4 KB page at each miss.  Only the DSP's DMA waits
 * here, its transfer is made again from the start; the core's own accesses read 0 and are logged [doubt: no program seen
 * reaches such a buffer with the core]. */
#define DSP_FAULT_MISS  2                       /* F_ST [inferred: the driver only asks whether it is 0] */
static struct {
    qemu_irq irq;
    uint32_t ad;
    uint16_t st;
    bool dma, missed;                           /* a DMA transfer is being made; it missed */
    uint8_t waiting;                            /* its channels that wait for an entry */
} dsp_fault;
static void dsp_fault_ack(void);

static bool dsp_probing;         /* looking for the program: another one's addresses are no error */

static hwaddr dsp_phys(uint32_t a)
{
    if (a < DSP_INTERNAL) {
        return dsp_arm_base + a;
    }
    for (int i = 0; i < DSP_TLB; i++) {
        uint32_t cam = dsp_mmu.tlb[i].cam, size = dsp_page(cam);

        if ((cam & DSP_CAM_VALID) && (a & ~(size - 1)) == dsp_cam_va(cam)) {
            return (dsp_mmu.tlb[i].ram & ~(size - 1)) + (a & (size - 1));
        }
    }
    if (dsp_mmu.omap2 && (dsp_mmu.cntl & 4)) {
        hwaddr p = dsp_walk(a);

        if (p != HWADDR_MAX) {
            return p;
        }
    }
    if (!dsp_probing && !dsp_fault.dma) {
        qemu_log_mask(LOG_GUEST_ERROR, "n770-dsp: nothing mapped at %06x\n", a);
    }
    return HWADDR_MAX;
}

static uint16_t dsp_rd(uint32_t a)
{
    hwaddr p = dsp_phys(a);

    return p == HWADDR_MAX ? 0 : address_space_lduw_le(&address_space_memory, p, MEMTXATTRS_UNSPECIFIED, NULL);
}

static void dsp_wr(uint32_t a, uint16_t v)
{
    hwaddr p = dsp_phys(a);

    if (p != HWADDR_MAX) {
        address_space_stw_le(&address_space_memory, p, v, MEMTXATTRS_UNSPECIFIED, NULL);
    }
}

/* a pointer in the DSP's data: two words, high first, a word address */
static uint32_t dsp_ptr(uint32_t a)
{
    return (((uint32_t)dsp_rd(a) << 16 | dsp_rd(a + 2)) * 2) & 0xffffff;
}

static void dsp_mmu_load(uint32_t val)          /* LD_TLB: bit 0 loads the victim, bit 1 reads it back [V kernel] */
{
    int victim = (dsp_mmu.lock >> 4) & (DSP_TLB - 1);

    if (val & 1) {
        dsp_mmu.tlb[victim].cam = dsp_mmu.cam | DSP_CAM_VALID;
        dsp_mmu.tlb[victim].ram = dsp_mmu.ram;
    }
    if (val & 2) {
        dsp_mmu.rd_cam = dsp_mmu.tlb[victim].cam;
        dsp_mmu.rd_ram = dsp_mmu.tlb[victim].ram;
    }
}

static void dsp_mmu_flush(bool one)             /* the entry CAM names, or all but the preserved */
{
    for (int i = 0; i < DSP_TLB; i++) {
        if (one ? dsp_cam_va(dsp_mmu.tlb[i].cam) == dsp_cam_va(dsp_mmu.cam) : !(dsp_mmu.tlb[i].cam & DSP_CAM_KEEP)) {
            dsp_mmu.tlb[i].cam = 0;
        }
    }
}

static void c55_lock(void);      /* the C55x core's thread reads the MMU; no-ops with dsp=stub */
static void c55_unlock(void);
static void c55_remap(void);

static uint64_t dsp_mmu_read(void *opaque, hwaddr addr, unsigned size)
{
    switch (addr) {
    case 0x08: return dsp_mmu.cntl;
    case 0x0c: return dsp_fault.ad >> 16;
    case 0x10: return dsp_fault.ad & 0xffff;
    case 0x14: return dsp_fault.st;
    case 0x24: return dsp_mmu.lock;
    case 0x2c: return dsp_mmu.cam >> 16;
    case 0x30: return dsp_mmu.cam & 0xffff;
    case 0x34: return dsp_mmu.ram >> 16;
    case 0x38: return dsp_mmu.ram & 0xffff;
    case 0x44: return dsp_mmu.rd_cam >> 16;
    case 0x48: return dsp_mmu.rd_cam & 0xffff;
    case 0x4c: return dsp_mmu.rd_ram >> 16;
    case 0x50: return dsp_mmu.rd_ram & 0xffff;
    default:   return 0;                        /* the walker is idle */
    }
}

static void dsp_mmu_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    c55_lock();
    switch (addr) {
    case 0x08: dsp_mmu.cntl = val; break;
    case 0x18:
        if (val & 1) {
            dsp_fault_ack();
        }
        break;
    case 0x24: dsp_mmu.lock = val; break;
    case 0x2c: dsp_mmu.cam = deposit32(dsp_mmu.cam, 16, 16, val); break;
    case 0x30: dsp_mmu.cam = deposit32(dsp_mmu.cam, 0, 16, val); break;
    case 0x34: dsp_mmu.ram = deposit32(dsp_mmu.ram, 16, 16, val); break;
    case 0x38: dsp_mmu.ram = deposit32(dsp_mmu.ram, 0, 16, val); break;
    case 0x28: dsp_mmu_load(val); break;
    case 0x3c: dsp_mmu_flush(false); break;
    case 0x40: dsp_mmu_flush(true); break;
    }
    c55_remap();
    c55_unlock();
}

/* the OMAP2420's, at 0x5A000000 */
static uint64_t dsp_mmu2_read(void *opaque, hwaddr addr, unsigned size)
{
    int victim = (dsp_mmu.lock >> 4) & (DSP_TLB - 1);

    switch (addr) {
    case 0x00: return 0x10;                     /* revision [inferred] */
    case 0x14: return 1;                        /* reset done */
    case 0x44: return dsp_mmu.cntl;
    case 0x4c: return dsp_mmu.ttb;
    case 0x50: return dsp_mmu.lock;
    case 0x58: return dsp_mmu.cam;
    case 0x5c: return dsp_mmu.ram;
    case 0x68: return dsp_mmu.tlb[victim].cam;  /* the entry LOCK names, without a command [V kernel] */
    case 0x6c: return dsp_mmu.tlb[victim].ram;
    default:   return 0;
    }
}

static void dsp_mmu2_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    c55_lock();
    switch (addr) {
    case 0x10:
        if (val & 2) {
            memset(dsp_mmu.tlb, 0, sizeof(dsp_mmu.tlb));
            dsp_mmu.cntl = dsp_mmu.lock = 0;
        }
        break;
    case 0x44: dsp_mmu.cntl = val; break;
    case 0x4c: dsp_mmu.ttb = val & ~0x7f; break;
    case 0x50: dsp_mmu.lock = val; break;
    case 0x54: dsp_mmu_load(val); break;
    case 0x58: dsp_mmu.cam = val; break;
    case 0x5c: dsp_mmu.ram = val; break;
    case 0x60: dsp_mmu_flush(false); break;
    case 0x64: dsp_mmu_flush(true); break;
    }
    c55_remap();
    c55_unlock();
}

static const MemoryRegionOps dsp_mmu2_ops = {
    .read = dsp_mmu2_read,
    .write = dsp_mmu2_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static const MemoryRegionOps dsp_mmu_ops = {
    .read = dsp_mmu_read,
    .write = dsp_mmu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 2, .max_access_size = 2 },
};

/* ---- the mailbox ------------------------------------------------------------------------------------ */

/* command word: bits 0..7 a task or a subcommand, 8..14 the command, 15 the sequence bit [V kernel] */
enum {
    MB_BKSND = 0x20, MB_BKYLD = 0x23, MB_TCTL = 0x30, MB_POLL = 0x32,
    MB_RUNLEVEL = 0x51, MB_PM = 0x52, MB_SUSPEND = 0x53,
    MB_TCFG = 0x60, MB_TADD = 0x62, MB_TDEL = 0x63, MB_DSPCFG = 0x70, MB_REGRW = 0x72, MB_GETVAR = 0x74,
    MB_SETVAR = 0x75,
};

#define DSP_FREE        0xff                    /* owner of a free buffer */
#define DSP_ANON        0xfe
#define DSP_PROTREV     0x19                    /* the gateway protocol the kernel expects [V kernel] */

/* the shared structures of avs_kernel.out, byte addresses, the same in all the programs below [V image: symbols] */
#define IMG_IPBUF       0x200000                /* __ipbuf_body: IPB_N buffers of a 6-word header and IPB_WORDS */
#define IMG_DBGBUF_WORDS 0x800
#define IMG_IPBUF_SYS_DA (dsp_image->sys + 0x10)    /* _ipbuf_sys_da: DSP to ARM */
#define IMG_IPBUF_SYS_AD (dsp_image->sys + 0x50)    /* _ipbuf_sys_ad: ARM to DSP */
#define IMG_MBSEQ       (dsp_image->sys + 8)    /* _mbseq: {ARM to DSP, DSP to ARM} command counts */
#define IPB_N           16
#define IPB_WORDS       512
#define IPB_KEEP        8                       /* buffers the DSP side holds [inferred] */
#define DSP_BUILTIN     5

/* what differs between the DSP programs of the firmware versions [V images: symbols] */
typedef struct {
    const char *what;
    uint32_t sys;                               /* SDRAM_seq, and the system data behind it */
    uint32_t dbgbuf;
    uint32_t mem_sync[2];                       /* DARAM_seq, SARAM_seq */
    uint32_t task[DSP_BUILTIN];                 /* struct dsptask of the built-in tasks; 0 = none */
    uint32_t cinit;                             /* .cinit, when the C start-up fills the tasks from it */
} DspImage;

static const DspImage DSP_IMAGES[] = {
    { "SU-18 3.2006.49-2", 0xfffd00, 0x2040c0, { 0xf8f2, 0x1df64 },
      { 0x115904, 0x115928, 0x115970 } },                   /* _pcm0_, _pcm1_, _audiopp_dsptask */
    { "SU-18 3.2005.51-13", 0xfffd00, 0x2040c0, { 0xfaaa, 0x1e8e4 },
      { 0x103324, 0x103348, 0x10336c, 0x103390 } },         /* _pcm0_, _pcm1_, _avsync_task_, _audiopp_socket_node */
    /* _pcm0_, _pcm1_, _pcm3_, _pcm_rec1_, _audiopp_dsptask */
    { "RX-34 2.2006.51-6", 0xfffd00, 0x204140, { 0x32c, 0x1fde0 },
      { 0x12d844, 0x12d7fc, 0x12d7b4, 0x12d7d8, 0x12d820 }, 0x129df4 },
    { "RX-34 4.2007.38-2", 0xfffd00, 0x204140, { 0x32c, 0x1f5a4 },
      { 0x138700, 0x1386b8, 0x138670, 0x138694, 0x1386dc }, 0x133394 },
    { "RX-44 1.2007.42-18", 0x540000, 0x204b5c, { 0x32c, 0x1f398 },
      { 0x13fa3c, 0x13f9f4, 0x13f9ac, 0x13f9d0, 0x13fa18 }, 0x13a124 },
    { "RX-34 and RX-44 5.2008.43-7", 0x540000, 0x204b5c, { 0x32c, 0x1f398 },
      { 0x13fb34, 0x13faec, 0x13faa4, 0x13fac8, 0x13fb10 }, 0x13a22c },
};
static const DspImage *dsp_image;
static int dsp_builtin;                         /* its number of built-in tasks */

typedef struct {
    uint8_t cmd, sub;
    uint16_t data;
    uint16_t n, sys[24];                        /* what goes into ipbuf_sys_da first */
} DspMsg;

static struct {
    qemu_irq irq;
    QEMUTimer *timer;
    GQueue out;                                 /* DspMsg */
    uint16_t a2d_data, d2a_data, d2a_cmd;
    uint16_t seq;                               /* DSP to ARM count */
    bool full;                                  /* DSP2ARM1 not read yet */
    bool own[IPB_N];                            /* the global buffers on the DSP's side */
} mb;

static void dsp_post(uint8_t cmd, uint8_t sub, uint16_t data, const uint16_t *sys, int n)
{
    DspMsg *m = g_new0(DspMsg, 1);

    m->cmd = cmd;
    m->sub = sub;
    m->data = data;
    m->n = n;
    if (n) {
        memcpy(m->sys, sys, n * 2);
    }
    g_queue_push_tail(&mb.out, m);
    if (!mb.full && !timer_pending(mb.timer)) {
        timer_mod(mb.timer, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) + 30);
    }
}

static void dsp_deliver(void *opaque)
{
    DspMsg *m = g_queue_peek_head(&mb.out);

    if (!m || mb.full) {
        return;
    }
    if (m->n) {
        if (dsp_rd(IMG_IPBUF_SYS_DA) != DSP_FREE) {
            timer_mod(mb.timer, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) + 200);
            return;
        }
        for (int i = 1; i < m->n; i++) {
            dsp_wr(IMG_IPBUF_SYS_DA + 2 * i, m->sys[i]);
        }
        dsp_wr(IMG_IPBUF_SYS_DA, m->sys[0]);
    }
    g_queue_pop_head(&mb.out);
    mb.d2a_data = m->data;
    mb.d2a_cmd = (mb.seq++ & 1) << 15 | m->cmd << 8 | m->sub;
    mb.full = true;
    g_free(m);
    qemu_set_irq(mb.irq, 1);
}

static uint32_t ipb_at(int bid)
{
    return IMG_IPBUF + bid * (2 * IPB_WORDS + 12);
}

/* give a buffer back to the ARM side when the DSP holds more than its share */
static void ipb_balance(void)
{
    int n = 0, last = -1;

    for (int i = 0; i < IPB_N; i++) {
        n += mb.own[i];
        last = mb.own[i] ? i : last;
    }
    for (int i = last; i >= 0 && n > IPB_KEEP; i--) {
        if (mb.own[i]) {
            mb.own[i] = false;
            n--;
            dsp_wr(ipb_at(i) + 4, DSP_ANON);    /* held for the ARM, which then frees it [V kernel release_ipbuf] */
            dsp_wr(ipb_at(i) + 8, DSP_FREE);
            dsp_wr(ipb_at(i) + 10, DSP_ANON);
            dsp_post(MB_BKYLD, 0, i, NULL, 0);
        }
    }
}

/* ---- the tasks -------------------------------------------------------------------------------------- */

#define DSP_TASKS 32
#define PCM_FIFO  0x10000

enum { PCM_INITIALISED, PCM_PLAYING, PCM_STOPPED, PCM_PAUSED, PCM_UNINITIALISED };

typedef struct {
    uint32_t desc;                              /* the firmware's struct dsptask, 0 = none */
    char name[16];
    uint16_t ttyp;
    uint32_t map, map_words;
    GQueue reply;                               /* GByteArray of words, waiting for a buffer */

    bool pcm;
    int state;
    int rate, channels, bits;
    uint16_t fmt, rate_code, vol, left, right;
    int16_t vol_pow;
    bool muted;
    uint32_t frames;
    SWVoiceOut *voice;
    bool want;                                  /* the ARM waits for room */
    uint8_t *fifo;
    unsigned head, level;
} DspTask;

static DspTask dsp_task[DSP_TASKS];
static AudioBackend *dsp_audio;

static void task_flush(int tid)
{
    DspTask *t = &dsp_task[tid];
    GByteArray *a;

    while ((a = g_queue_peek_head(&t->reply))) {
        int bid;

        for (bid = 0; bid < IPB_N && !mb.own[bid]; bid++) {
        }
        if (bid == IPB_N) {
            return;                             /* until the ARM yields one */
        }
        mb.own[bid] = false;
        for (unsigned i = 0; i < a->len / 2; i++) {
            dsp_wr(ipb_at(bid) + 12 + 2 * i, lduw_le_p(a->data + 2 * i));
        }
        dsp_wr(ipb_at(bid), a->len / 2);
        dsp_wr(ipb_at(bid) + 4, DSP_ANON);
        dsp_wr(ipb_at(bid) + 8, DSP_FREE);
        dsp_wr(ipb_at(bid) + 10, tid);
        dsp_post(MB_BKSND, tid, bid, NULL, 0);
        g_queue_pop_head(&t->reply);
        g_byte_array_unref(a);
    }
}

static void task_reply(int tid, const uint16_t *w, int n)
{
    GByteArray *a = g_byte_array_new();

    for (int i = 0; i < n; i++) {
        uint8_t b[2] = { w[i] & 0xff, w[i] >> 8 };

        g_byte_array_append(a, b, 2);
    }
    g_queue_push_tail(&dsp_task[tid].reply, a);
    task_flush(tid);
}

/* pcm0, pcm1, pcm2: command words through the buffers, the samples in the task's mapped buffer [V esd, gst] */
enum {
    DC_INIT = 1, DC_SET_PARAMS, DC_DATA_WRITE, DC_PLAY, DC_PAUSE, DC_STOP, DC_SET_VOLUME, DC_STATE,
    DC_SET_PANNING = 13, DC_DISCONT = 14, DC_MUTE = 15, DC_UNMUTE = 16, DC_CLOSE = 20,
};

static void pcm_room(int tid)
{
    DspTask *t = &dsp_task[tid];
    unsigned ahead = MIN(t->rate * t->channels * (t->bits / 8) / 10, PCM_FIFO / 2);     /* 100 ms */

    if (t->want && t->state == PCM_PLAYING && t->level <= ahead) {
        uint16_t r[3] = { DC_DATA_WRITE, 1, t->map_words };

        t->want = false;
        task_reply(tid, r, 3);
    }
}

static void pcm_active(DspTask *t, bool on)
{
    if (t->voice) {
        audio_be_set_active_out(dsp_audio, t->voice, on);
    }
}

static void pcm_callback(void *opaque, int avail)
{
    int tid = (intptr_t)opaque;
    DspTask *t = &dsp_task[tid];
    int align = t->channels * 2;

    while (avail >= align && t->level) {
        int16_t out[512];
        unsigned bytes = t->bits / 8, n = MIN(MIN(avail / 2, ARRAY_SIZE(out)), t->level / bytes);
        size_t done;

        n -= n % t->channels;
        if (!n) {
            t->level = 0;
            break;
        }
        for (unsigned i = 0; i < n; i++) {
            unsigned p = (t->head + i * bytes) % PCM_FIFO;
            int v = bytes == 2 ? (int16_t)(t->fifo[p] | t->fifo[(p + 1) % PCM_FIFO] << 8) : (t->fifo[p] - 128) * 256;
            int64_t g = t->muted ? 0 : t->vol_pow < 0 ? t->vol >> MIN(-t->vol_pow, 15)
                                                      : (int64_t)t->vol << MIN(t->vol_pow, 8);

            g = t->channels == 2 ? g * MIN(i & 1 ? t->right : t->left, 0x4000) / 0x4000 : g;
            out[i] = CLAMP(v * g / 0x7fff, INT16_MIN, INT16_MAX);
        }
        done = audio_be_write(dsp_audio, t->voice, out, n * 2) / 2;
        if (!done) {
            break;
        }
        t->head = (t->head + done * bytes) % PCM_FIFO;
        t->level -= done * bytes;
        t->frames += done / t->channels;
        avail -= done * 2;
    }
    if (!t->level) {
        /* QEMU's mixer waits for every active voice: one without data silences the others. On again in pcm_data. */
        pcm_active(t, false);
    }
    pcm_room(tid);
}

static void pcm_open(int tid)
{
    DspTask *t = &dsp_task[tid];
    struct audsettings as = { .freq = t->rate, .nchannels = t->channels, .fmt = AUDIO_FORMAT_S16,
                              .big_endian = HOST_BIG_ENDIAN };

    if (dsp_audio) {
        t->voice = audio_be_open_out(dsp_audio, t->voice, "nokia770.pcm", (void *)(intptr_t)tid, pcm_callback, &as);
    }
}

static void pcm_stop(DspTask *t, int state)
{
    pcm_active(t, false);
    t->state = state;
    t->level = 0;
    t->want = false;
}

static bool pcm_params(DspTask *t, uint16_t fmt, uint16_t rate, uint16_t channels)
{
    static const int RATE[] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000 };

    if (rate >= ARRAY_SIZE(RATE) || channels < 1 || channels > 2 || (fmt != 1 && fmt != 2)) {
        return false;
    }
    t->fmt = fmt;
    t->rate_code = rate;
    t->bits = fmt == 1 ? 8 : 16;
    t->rate = RATE[rate];
    t->channels = channels;
    return true;
}

static void pcm_data(int tid, unsigned words)
{
    DspTask *t = &dsp_task[tid];
    unsigned bytes = t->voice ? MIN(words, t->map_words) * 2 : 0;

    for (unsigned i = 0; i < bytes && t->level < PCM_FIFO; i += 2) {
        unsigned p = (t->head + t->level) % PCM_FIFO;
        uint16_t v = dsp_rd(t->map + i);

        t->fifo[p] = v;
        t->fifo[(p + 1) % PCM_FIFO] = v >> 8;
        t->level += 2;
    }
    if (t->level && t->state == PCM_PLAYING) {
        pcm_active(t, true);
    }
    t->want = true;
    pcm_room(tid);
}

static void task_command(int tid, const uint16_t *w, int n)
{
    DspTask *t = &dsp_task[tid];
    uint16_t ok[2] = { w[0], 1 };

    if (!n) {
        return;
    }
    switch (w[0]) {
    case DC_INIT: {
        uint16_t r[5] = { DC_INIT, 1, tid, t->map_words, t->map_words };

        t->state = PCM_INITIALISED;
        t->vol = 0x7fff;
        t->vol_pow = 0;
        t->left = t->right = 0x4000;
        t->muted = false;
        t->frames = 0;
        if (t->pcm) {
            pcm_params(t, 2, 4, 2);
        }
        task_reply(tid, r, 5);
        return;
    }
    case DC_STATE: {                            /* the first answer a client asks for: state 4 makes it send INIT */
        uint16_t r[16] = { DC_STATE, tid, tid, t->map_words, t->map_words, t->state, t->frames >> 16, t->frames,
                           t->rate_code, t->channels, t->vol, t->vol_pow, t->left, t->right, t->fmt };

        task_reply(tid, r, 16);
        return;
    }
    case DC_CLOSE:
        pcm_stop(t, PCM_UNINITIALISED);
        break;
    }
    if (!t->pcm) {
        task_reply(tid, ok, 2);                 /* audiopp: its parameters are taken, nothing is processed */
        return;
    }
    switch (w[0]) {
    case DC_SET_PARAMS:
        if (n < 4 || !pcm_params(t, w[1], w[2], w[3])) {
            qemu_log_mask(LOG_UNIMP, "n770-dsp: %s: parameters %04x %04x %04x\n", t->name, w[1], w[2], w[3]);
            ok[1] = 2;                          /* anything but 1 is an error */
        }
        break;
    case DC_DATA_WRITE:
        if (n >= 2) {
            pcm_data(tid, w[1]);
        }
        return;
    case DC_PLAY:
        if (t->state != PCM_PLAYING) {
            if (t->state != PCM_PAUSED) {
                pcm_open(tid);
            }
            t->state = PCM_PLAYING;
            pcm_active(t, true);
        }
        task_reply(tid, ok, 2);
        t->want = true;
        pcm_room(tid);
        return;
    case DC_PAUSE:
        t->state = PCM_PAUSED;
        pcm_active(t, false);
        break;
    case DC_STOP:
        pcm_stop(t, PCM_STOPPED);
        break;
    case DC_SET_VOLUME:
        t->vol = n > 1 ? w[1] : 0x7fff;
        t->vol_pow = n > 2 ? w[2] : 0;          /* a signed power of two [inferred: the media server's 0x2666, -1; esd sends 0] */
        break;
    case DC_SET_PANNING:
        if (n >= 3) {
            t->left = w[1];
            t->right = w[2];
        }
        break;
    case DC_MUTE:
    case DC_UNMUTE:
        t->muted = w[0] == DC_MUTE;
        break;
    case DC_DISCONT:
    case DC_CLOSE:
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "n770-dsp: %s: command %04x (%d words)\n", t->name, w[0], n);
        break;
    }
    task_reply(tid, ok, 2);
}

static void task_drop(int tid)
{
    DspTask *t = &dsp_task[tid];

    if (t->voice) {
        audio_be_close_out(dsp_audio, t->voice);
    }
    g_queue_clear_full(&t->reply, (GDestroyNotify)g_byte_array_unref);
    g_free(t->fifo);
    memset(t, 0, sizeof(*t));
}

/*
 * struct dsptask of the DSP's side, in words [V image, the ARM's answers]: 2..3 name (one character a word), 4 type
 * (bits 0 / 1 the task asks for / sends data by itself, 2 / 3 blocks to / from it, 4 / 5 private buffers),
 * 14..15 the mapped buffer's {address, length in words}, both two words.
 */
static bool task_load(int tid, uint32_t desc)
{
    DspTask *t = &dsp_task[tid];
    uint32_t name = dsp_ptr(desc + 4), map = dsp_ptr(desc + 28);

    task_drop(tid);
    for (int i = 0; i < 15 && name; i++) {
        uint16_t c = dsp_rd(name + 2 * i);

        if (!c) {
            break;
        }
        t->name[i] = c < 0x7f && c > 0x20 ? c : '?';
    }
    t->ttyp = dsp_rd(desc + 8);
    if (!t->name[0]) {
        return false;
    }
    if (map) {
        t->map = dsp_ptr(map);
        t->map_words = (uint32_t)dsp_rd(map + 4) << 16 | dsp_rd(map + 6);
    }
    t->desc = desc;
    t->state = PCM_UNINITIALISED;
    t->pcm = g_str_equal(t->name, "pcm0") || g_str_equal(t->name, "pcm1") || g_str_equal(t->name, "pcm2") ||
             g_str_equal(t->name, "pcm3");
    if (t->pcm) {
        t->fifo = g_malloc0(PCM_FIFO);
        pcm_params(t, 2, 4, 2);
    }
    qemu_log_mask(LOG_UNIMP, "n770-dsp: task %d %s type %04x map %06x+%x words\n", tid, t->name, t->ttyp, t->map,
                  t->map_words);
    return true;
}

/* ---- the commands from the ARM ---------------------------------------------------------------------- */

static void dsp_hi_lo(uint16_t *w, uint32_t byte_addr)
{
    w[0] = byte_addr >> 17;
    w[1] = byte_addr >> 1;
}

/*
 * The C start-up's initialised data: records of {words, word address (24 bits), 0, the words}, a zero ends them
 * [V images]. Says whether one of them fills the program's first task, which is how the program is recognised.
 */
static bool dsp_cinit(const DspImage *img, bool apply)
{
    uint32_t p = img->cinit;
    bool found = false;

    for (int n, left = 0x8000; (n = dsp_rd(p)) && (left -= n) > 0; p += 6 + 2 * n) {
        uint32_t to = ((uint32_t)dsp_rd(p + 2) << 8 | dsp_rd(p + 4) >> 8) * 2;

        if (dsp_rd(p + 4) & 0xff) {
            return false;
        }
        found |= to == img->task[0];
        for (int i = 0; apply && i < n; i++) {
            dsp_wr(to + 2 * i, dsp_rd(p + 6 + 2 * i));
        }
    }
    return found;
}

/* the first two built-in tasks are pcm0 and pcm1 in every program */
static bool dsp_is_image(const DspImage *img)
{
    if (img->cinit && (!dsp_cinit(img, false) || !dsp_cinit(img, true))) {
        return false;
    }
    for (int i = 0; i < 2; i++) {
        uint32_t name = dsp_ptr(img->task[i] + 4);

        for (int k = 0; k < 5; k++) {
            if (!name || dsp_rd(name + 2 * k) != (k < 3 ? "pcm"[k] : k == 3 ? '0' + i : 0)) {
                return false;
            }
        }
    }
    return true;
}

static void dsp_configure(void)
{
    uint16_t c[22] = { DSP_ANON, 0, IPB_N, IPB_WORDS };

    g_queue_clear_full(&mb.out, g_free);
    timer_del(mb.timer);
    qemu_set_irq(mb.irq, 0);
    mb.full = false;
    mb.seq = 0;
    for (int i = 0; i < DSP_TASKS; i++) {
        task_drop(i);
    }
    for (int i = 0; i < IPB_N; i++) {
        mb.own[i] = true;
        for (int k = 0; k < 12; k += 2) {
            dsp_wr(ipb_at(i) + k, 0);
        }
        dsp_wr(ipb_at(i) + 4, DSP_ANON);
        dsp_wr(ipb_at(i) + 6, DSP_FREE);
        dsp_wr(ipb_at(i) + 8, DSP_ANON);
    }
    dsp_image = NULL;
    dsp_probing = true;
    for (unsigned k = 0; k < ARRAY_SIZE(DSP_IMAGES) && !dsp_image; k++) {
        if (dsp_is_image(&DSP_IMAGES[k])) {
            dsp_image = &DSP_IMAGES[k];
        }
    }
    dsp_probing = false;
    if (!dsp_image) {
        warn_report_once("nokia770/n800: the DSP program is none of those the stand-in knows (DSP_IMAGES)");
        return;                                 /* no answer: the loader reports a configuration error */
    }
    dsp_wr(IMG_MBSEQ, 0);
    dsp_wr(IMG_MBSEQ + 2, 0);
    for (dsp_builtin = 0; dsp_builtin < DSP_BUILTIN && dsp_image->task[dsp_builtin]; dsp_builtin++) {
        task_load(dsp_builtin, dsp_image->task[dsp_builtin]);
    }
    c[1] = dsp_builtin;
    /* the configuration [V kernel mbx1_dspcfg]: it goes into ipbuf_sys_da before its address is sent */
    dsp_hi_lo(&c[4], IMG_IPBUF);
    dsp_hi_lo(&c[8], IMG_IPBUF_SYS_AD);
    dsp_hi_lo(&c[10], IMG_MBSEQ);
    dsp_hi_lo(&c[12], dsp_image->dbgbuf);
    c[14] = IMG_DBGBUF_WORDS;
    c[15] = 128;                                /* words a line [inferred: any up to the size] */
    for (int i = 0; i < 3; i++) {
        dsp_hi_lo(&c[16 + 2 * i], i < 2 ? dsp_image->mem_sync[i] : dsp_image->sys);
    }
    dsp_wr(IMG_IPBUF_SYS_AD, DSP_FREE);
    for (unsigned i = 0; i < ARRAY_SIZE(c); i++) {
        dsp_wr(IMG_IPBUF_SYS_DA + 2 * i, c[i]);
    }
    dsp_post(MB_DSPCFG, 0x70, DSP_PROTREV, NULL, 0);
    dsp_post(MB_DSPCFG, 0x28, IMG_IPBUF_SYS_DA >> 17, NULL, 0);
    dsp_post(MB_DSPCFG, 0x29 | 0x80, (IMG_IPBUF_SYS_DA >> 1) & 0xffff, NULL, 0);
    ipb_balance();
}

static void dsp_task_add(void)
{
    uint32_t desc = dsp_ptr(IMG_IPBUF_SYS_AD + 2);
    int tid;

    dsp_wr(IMG_IPBUF_SYS_AD, DSP_FREE);
    for (tid = dsp_builtin; tid < DSP_TASKS && dsp_task[tid].desc; tid++) {
    }
    if (tid < DSP_TASKS && task_load(tid, desc)) {
        if (dsp_task[tid].pcm) {
            dsp_post(MB_TADD, tid, 0, NULL, 0);
            return;
        }
        task_drop(tid);
    }
    dsp_post(MB_TADD, DSP_ANON, 0, NULL, 0);    /* not added */
}

static void dsp_task_config(int tid)
{
    DspTask *t = &dsp_task[tid];
    uint16_t c[12] = { tid, t->ttyp };

    dsp_hi_lo(&c[6], t->map);
    c[8] = t->map_words >> 16;
    c[9] = t->map_words;
    dsp_hi_lo(&c[10], dsp_ptr(t->desc + 4));
    dsp_post(MB_TCFG, tid, 0, c, ARRAY_SIZE(c));
}

static void dsp_command(uint16_t w, uint16_t data)
{
    uint8_t cmd = (w >> 8) & 0x7f, sub = w;

    if (cmd == MB_DSPCFG && sub == 0) {
        dsp_configure();
        return;
    }
    if (!dsp_image) {
        return;
    }
    dsp_wr(IMG_MBSEQ, dsp_rd(IMG_MBSEQ) + 1);
    switch (cmd) {
    case MB_BKSND:
        if (data < IPB_N && sub < DSP_TASKS && dsp_task[sub].desc) {
            uint16_t b[IPB_WORDS] = { 0 };
            int n = MIN(dsp_rd(ipb_at(data)), IPB_WORDS);

            for (int i = 0; i < n; i++) {
                b[i] = dsp_rd(ipb_at(data) + 12 + 2 * i);
            }
            dsp_wr(ipb_at(data) + 6, DSP_FREE);
            mb.own[data] = true;
            task_command(sub, b, n);
            ipb_balance();
        }
        break;
    case MB_BKYLD:
        if (data < IPB_N) {
            mb.own[data] = true;
            for (int i = 0; i < DSP_TASKS; i++) {
                task_flush(i);
            }
        }
        break;
    case MB_TCFG:
        if (sub < DSP_TASKS && dsp_task[sub].desc) {
            dsp_task_config(sub);
        }
        break;
    case MB_TADD:
        dsp_task_add();
        break;
    case MB_TDEL:
        if (sub < DSP_TASKS) {
            task_drop(sub);
        }
        dsp_post(MB_TDEL, sub, 0, NULL, 0);
        break;
    case MB_TCTL:
        qemu_log_mask(LOG_UNIMP, "n770-dsp: task %d control %04x\n", sub, data);
        if (data >= 0x80) {                     /* the driver's own controls (below 0x80) expect no answer [inferred] */
            dsp_post(MB_TCTL, sub, 0, NULL, 0);
        }
        break;
    case MB_POLL:
    case MB_SUSPEND:
        dsp_post(cmd, 0, 0, NULL, 0);
        break;
    case MB_REGRW:
        if (sub == 0) {                         /* a register read: zero */
            dsp_post(MB_REGRW, 4, 0, NULL, 0);
        }
        break;
    case MB_GETVAR:
        dsp_post(MB_GETVAR, 0, 0, NULL, 0);
        break;
    case MB_RUNLEVEL:
    case MB_PM:
    case MB_SETVAR:
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "n770-dsp: mailbox command %04x %04x\n", w, data);
        break;
    }
}

/* ---- The DSP program itself on the C55x core (src/c55x), the default; dsp=stub: the stand-in above ----------------
 *
 * Instead of answering the gateway, the core runs avs_kernel.out where the ARM loaded it. What is modelled:
 * - memory: data word W is DSP byte 2W, through the same internal RAM and MMU as the stand-in (dsp_rd/dsp_wr); a
 *   program byte is the high (even) or low (odd) half of its word [inferred: the C55x numbers bytes big-endian;
 *   checked by the reset vector the ARM writes, see c55_boot];
 * - reset: the ARM releases the DSP with ARM_RSTCT1 bit 2 (DSP_RST) [inferred: OMAP1 kernel's dsp_run], polled here;
 *   it boots from the vector the omapdsp driver writes at DSP byte 7F00h ("direct boot") [inferred], else FFFF00h;
 * - mailbox, DSP side, I/O words F800h.. [inferred from the image: the gateway's ISR reads F800h/F802h, the sender
 *   polls F80Eh then writes F804h/F806h]: F800 ARM2DSP1 data, F802 its command, F804 DSP2ARM1 data, F806 its
 *   command, F80C/F80E/F810 the three "full" flags as on the ARM side (offsets halved);
 * - DSP/BIOS timer at I/O 2800h [inferred: _init_timer/_tick_timer_setup write there]: a 1 ms tick on vector 23
 *   (CLK_TIMERIFR = IFR1, mask 80h in the image's symbols) while bit 0 of 2800h is set [inferred];
 * - every other I/O word: read 0, writes kept, each address logged once with the PC.
 * The ARM-to-DSP mailbox interrupt is vector C55_MBOX_VEC [doubt: 5 or 13, the two vectors DSP/BIOS dispatches]. */
#include "c55x.h"
#include "c55x_boot.h"

#define C55_SLICE_US    100                     /* a slice of DSP time every 100 us of virtual time */
#define C55_REMAP_SLICES 10                     /* see c55_page */
#define C55_CATCHUP     500                     /* late slices run at once, at most: 50 ms.  With 20 (2 ms) a DSP that is
                                                 * fast enough still lost time at every hiccup of a busy host */
/* instructions per slice: the DSP at 192 MHz [V the phone's ARM_CKCTL 050Dh: DSPDIV /1, DPLL1 192 MHz], one instruction
 * or parallel pair a cycle [inferred: memory stalls and the pipeline are not counted].  With 50 MIPS, as it was, the
 * MPEG-4 decoder never met the audio clock and _VPDN_SyncClockTimer dropped every frame: a black video player. */
#define C55_SLICE_INSNS 19200
#define C55_TIMER_VEC   23
#define N8_INTC         0xfc9000                /* the OMAP2420's level 2 interrupt controller, inside the DSP: its byte
                                                 * address, not translated [V image: data words 7E4800h] */
#define C55_PREBUF      1440                    /* 30 ms before the voice starts, against late slices */
#define MCBSP1          0x8c00                  /* DRR2, DRR1, DXR2, DXR1, SPCR2, SPCR1, ... in I/O space */
#define C55_BOOT_ADR    0x7f00                  /* DSP byte address of the direct-boot vector [inferred] */

static bool c55_mode;
static bool c55_bridge;         /* TI's DSP/BIOS Bridge instead of Nokia's DSP Gateway: the BB5 phones, 9500, 7710 */
static bool c55_bb5;            /* and the BB5 phones' surroundings, nokia770_dsp_bb5.h: sound goes through the modem */
static unsigned c55_codec_hz;   /* the codec clocks McBSP1 at this rate (9500, 7710); 0: McBSP1's own generator does */
static int c55_tlb_valid(void);
static bool c55_ring_mode;
static void c55_ring_dump(void);
static int c55_mbox_vec = 5;
static C55x c55;
/* The core has a thread of its own: in a timer callback it held QEMU's lock, and the DSP and the ARM each got half of
 * the time at best.  .lock guards c55, c55s, c55_page and the DSP's MMU.  Lock order: QEMU's lock, then this one; so
 * the thread never asks for QEMU's (no device access, the ARM's interrupt and the sound go through .bh). */
static struct {
    QemuMutex lock;
    QemuThread thread;
    int waiters;                    /* others that want the lock: the thread stops within an instruction */
    bool quit;
    QEMUBH *bh;
    Notifier exit;
} c55t;
static struct {
    QEMUTimer *tick;
    bool running, halted, lo_first;
    uint32_t boot_vec, pending_vec;
    C55xBootWatch watch;
    uint16_t a2d_data, a2d_cmd, d2a_data, d2a_cmd;
    bool a2d_full, d2a_full;
    bool mbox_line;                 /* a message whose interrupt the DSP has not entered yet */
    uint32_t mbox_taken;            /* c55.irq_taken of the mailbox vector when the message came */
    uint16_t io[0x10000];
    uint8_t logged[0x10000 / 8];
    int64_t next_timer_us;
    int64_t dsp_us;                 /* the DSP's own time: advances only with the slices it was given */
    int64_t last_us;                /* virtual time of the last poll */
    C55Dma dma;
    int64_t frame_acc;              /* McBSP1 frames due, in 1/1000000 */
    unsigned voice_hz;              /* the rate .voice was opened with */
    SWVoiceOut *voice;              /* McBSP1's sound: a ring of stereo frames between the DMA and QEMU's audio */
    int16_t ring[4096][2];
    unsigned ring_rd, ring_n;
    bool playing;
    uint64_t tx_frames, tx_nonzero, ring_drops;
    uint64_t insns, slices, irqs_to_dsp, msgs_to_arm;
    uint32_t boots;
    int64_t busy_us;                /* host time spent in slices */
    bool polled;                    /* the DSP waits for the ARM to empty the mailbox */
    bool posted;                    /* a message to the ARM the DSP's thread has not given it time for (c55_let_others) */
    int64_t next_report;            /* QEMU time of the next status line, us */
} c55s;

bool n770_dsp_wanted(const char *machine, const char *mode)
{
    if (mode && strcmp(mode, "c55x") && strcmp(mode, "stub")) {
        error_report("%s: dsp=%s: c55x (the phone's own DSP program, the default) or stub (without it)", machine, mode);
        exit(1);
    }
    return !mode || !strcmp(mode, "c55x");
}

void n770_dsp_select(const char *mode)
{
    c55_mode = n770_dsp_wanted("nokia770/n800", mode);
    if (getenv("N770_C55X_MBOX_VEC")) {
        c55_mbox_vec = atoi(getenv("N770_C55X_MBOX_VEC"));
    }
}

static void c55_lock(void)
{
    if (c55_mode) {
        qatomic_inc(&c55t.waiters);
        qatomic_set(&c55.yield, 1);
        qemu_mutex_lock(&c55t.lock);
        qatomic_dec(&c55t.waiters);
    }
}

static void c55_unlock(void)
{
    if (c55_mode) {
        qemu_mutex_unlock(&c55t.lock);
    }
}

/* The core's memory: host pointers to the DSP's 4 KB pages, looked up again when the ARM writes to the MMU and every
 * C55_REMAP_SLICES for the rest (page tables, remapped memory); a page that was not there, in the next slice.  At each
 * slice for all pages it took a tenth of the thread's time.  Only RAM: a device access would need QEMU's lock.  The
 * first write of a slice marks the whole page dirty; translated ARM code is not looked for, the DSP writes only data [inferred]. */
static struct { uint32_t gen, dirty, miss; uint8_t *p; MemoryRegion *mr; hwaddr off, dev; } c55_page[0x1000];
static uint32_t c55_gen = 1, c55_slice_gen = 1;         /* .dirty, .miss: the slice of the last write, of a miss */

static void c55_remap(void)                     /* look all pages up again: ours, and the core's pointers to them */
{
    c55_gen++;
    c55x_pages_changed(&c55);
}

static bool b5_ssi_page(hwaddr pa)              /* the BB5 phones: the SSI to the modem */
{
    return c55_bb5 && pa >= B5_SSI && pa < B5_SSI + B5_SSI_SIZE;
}

static uint8_t *c55_ram(uint32_t a)
{
    uint32_t n = a >> 12;
    if (c55_page[n].gen != c55_gen || (!c55_page[n].p && c55_page[n].miss != c55_slice_gen)) {
        hwaddr pa = dsp_mmu.omap2 && n == N8_INTC >> 12 ? HWADDR_MAX : dsp_phys(a & ~0xfffu), off, len = 0x1000;
        c55_page[n].gen = c55_gen;
        c55_page[n].p = NULL;
        c55_page[n].dev = pa;
        c55_page[n].dirty = 0;
        c55_page[n].miss = c55_slice_gen;
        if (pa == HWADDR_MAX && c55_bridge && !dsp_probing && !dsp_fault.dma) {
            qemu_log_mask(LOG_GUEST_ERROR, "n770-c55x: no MMU entry for DSP %06x at pc %06x, called from %06x\n", a,
                          c55.r.pc, c55.r.reta & 0xffffff);
        }
        if (pa != HWADDR_MAX) {
            RCU_READ_LOCK_GUARD();
            MemoryRegion *mr = address_space_translate(&address_space_memory, pa, &off, &len, false,
                                                       MEMTXATTRS_UNSPECIFIED);
            if (memory_region_is_ram(mr) && len >= 0x1000) {
                c55_page[n].p = (uint8_t *)memory_region_get_ram_ptr(mr) + off;
                c55_page[n].mr = mr;
                c55_page[n].off = off;
            } else if (!dsp_probing && !dsp_mmu.omap2 && !b5_ssi_page(pa)) {
                qemu_log_mask(LOG_UNIMP, "n770-c55x: no RAM at DSP %06x (%" HWADDR_PRIx ")\n", a, pa);
            }
        }
    }
    if (dsp_fault.dma && c55_page[n].dev == HWADDR_MAX) {
        dsp_fault.missed = true;
        if (!dsp_fault.st) {
            dsp_fault.ad = a;
            dsp_fault.st = DSP_FAULT_MISS;
            qemu_bh_schedule(c55t.bh);
        }
    }
    return c55_page[n].p ? c55_page[n].p + (a & 0xffe) : NULL;
}

/* the OMAP2420's devices in the DSP's data space, below */
static uint16_t n8_dev_read(uint32_t a, hwaddr page);
static void n8_dev_write(uint32_t a, hwaddr page, uint16_t v);
static uint16_t b5_dev_read(uint32_t off);
static void b5_dev_write(uint32_t off, uint16_t v);

/* The OMAP2420 DSP's own mask ROM (64 KB [inferred: the lowest table used is at FF4AE4h]), in front of the MMU's pages
 * while ST3_MPNMC is 0 [V the OS 2008 program clears it in main and before the MP3 decoder; spru371 ST3].  The image is
 * rebuilt from an older program's tables, tools/c55x/dsp_rom.py (H-rx34-dsp-rom). */
#define N8_ROM 0xff0000
static uint8_t *n8_rom;

void n770_dsp_rom(const char *path)
{
    gsize len;
    GError *err = NULL;

    if (!path) {
        return;
    }
    if (!g_file_get_contents(path, (char **)&n8_rom, &len, &err) || len != 0x10000) {
        error_report("dsp-rom: %s", err ? err->message : "not a 64 KB image");
        exit(1);
    }
}

static uint16_t c55_rd(uint32_t a)
{
    if (a >= N8_ROM && n8_rom && !(c55.r.st3 & ST3_MPNMC)) {
        return lduw_le_p(n8_rom + (a - N8_ROM));
    }
    const uint8_t *p = c55_ram(a);
    if (!p && !dsp_probing && b5_ssi_page(c55_page[a >> 12].dev)) {
        return b5_dev_read(c55_page[a >> 12].dev - B5_SSI + (a & 0xffe));
    }
    return p ? lduw_le_p(p) : dsp_mmu.omap2 && !dsp_probing ? n8_dev_read(a, c55_page[a >> 12].dev) : 0;
}

static void c55_wr(uint32_t a, uint16_t v)
{
    uint8_t *p = c55_ram(a);
    if (p) {
        stw_le_p(p, v);
        if (c55_page[a >> 12].dirty != c55_slice_gen) {
            c55_page[a >> 12].dirty = c55_slice_gen;
            memory_region_set_dirty(c55_page[a >> 12].mr, c55_page[a >> 12].off, 0x1000);
        }
    } else if (dsp_mmu.omap2) {
        n8_dev_write(a, c55_page[a >> 12].dev, v);
    } else if (b5_ssi_page(c55_page[a >> 12].dev)) {
        b5_dev_write(c55_page[a >> 12].dev - B5_SSI + (a & 0xffe), v);
    }
}

static uint8_t c55_pfetch(void *o, uint32_t b)
{
    uint16_t w = c55_rd(b & 0xfffffe);
    return ((b & 1) ^ c55s.lo_first) ? (w & 0xff) : (w >> 8);
}

static uint16_t c55_dread(void *o, uint32_t w) { return c55_rd((w * 2) & 0xffffff); }

static void c55_dwrite(void *o, uint32_t w, uint16_t v) { c55_wr((w * 2) & 0xffffff, v); }

/* 4 KB for the core's own accesses until the next c55_remap: RAM, or the mask ROM in front of it for reading (the core
 * asks again when ST3_MPNMC changes).  A page it writes to is dirty from here on */
static uint8_t *c55_host_page(void *o, uint32_t b, int write)
{
    b &= 0xfff000;
    if (HOST_BIG_ENDIAN) {
        return NULL;                            /* the core reads the words as they are */
    }
    if (!write && b >= N8_ROM && n8_rom && !(c55.r.st3 & ST3_MPNMC)) {
        return n8_rom + (b - N8_ROM);
    }
    uint8_t *p = c55_ram(b);
    if (p && write && c55_page[b >> 12].dirty != c55_slice_gen) {
        c55_page[b >> 12].dirty = c55_slice_gen;
        memory_region_set_dirty(c55_page[b >> 12].mr, c55_page[b >> 12].off, 0x1000);
    }
    return p;
}

static void c55_log_io(uint16_t a, const char *what, uint16_t v)
{
    if (!(c55s.logged[a >> 3] & (1 << (a & 7)))) {
        c55s.logged[a >> 3] |= 1 << (a & 7);
        qemu_log_mask(LOG_UNIMP, "n770-c55x: unmodelled I/O %s %04x = %04x at pc %06x\n", what, a, v, c55.r.pc);
    }
}

/* ---- the OMAP2420's surroundings of the DSP (N800, N810), nokian800_dsp_io.h ----
 *
 * The program reaches the ARM's L4 devices through the DSP's MMU.  The DSP's thread cannot touch QEMU's devices, so it
 * has registers of its own there: the mailbox and the load counter work, the others keep what is written (H-rx34-dsp). */
#define N8_AUDIO_HZ     48000                   /* [inferred: the codec's rate in both devices] */
#define N8_TICK_HZ      32768                   /* GPTIMER 7000h [V TLDR FFFFFEC0h, 320 counts: a 10 ms tick] */
#define N8_HTIMER_HZ    12000000                /* GPTIMER 7800h, free running [doubt: the rate; only CLK_gethtime reads it] */
#define N8_FIFO         4                       /* messages a mailbox holds.  With one, _sleep_dsp's message to the ARM found it
                                                 * full and waited with the mailbox interrupt masked: no more sound */
#define N8_L2_WAKE      14                      /* level 2 lines */
#define N8_L2_DMA_L0    2
#define N8_L2_DMA_L1    3
#define N8_MIPS         (C55_SLICE_INSNS / C55_SLICE_US)

static struct {
    struct { uint32_t m[N8_FIFO]; unsigned n; } fifo[2];        /* the mailboxes: 0 ARM to DSP, 1 DSP to ARM */
    N8Intc intc;
    N8Timer timer[2];                           /* 7000h DSP/BIOS's tick, 7800h its free running clock */
    N8Dma dma;
    uint32_t mbox_en;                           /* the DSP's mailbox interrupts: bit 0 a message, bit 3 room */
    struct { bool level, wait; uint32_t taken; } line[32];      /* per vector */
    struct { hwaddr base; uint16_t r[0x800]; } page[16];
    uint64_t slice_insns;                       /* c55.insns at the slice's start */
    int64_t acc;                                /* samples due, in 1/1000000 */
    unsigned sample;                            /* the next one's place in its DMA block: even = left */
} n8;
static bool n8_held = true;                     /* RM_RSTCTRL_DSP bit 0 */

static void n8_intc_lines(void)
{
    unsigned out = n8_intc_eval(&n8.intc);

    c55x_set_irq(&c55, N8_VEC_IRQ2, out & 1);
    c55x_set_irq(&c55, N8_VEC_FIQ2, out & 2);
}

/* a level: the core gets it when it rises, and again when it is still there after the program's acknowledge.  Until the
 * vector is taken it is raised again at every turn: DSP/BIOS clears IFR while it starts. */
static void n8_line(int vec, bool level, bool ack)
{
    if (level && (ack || !n8.line[vec].level)) {
        n8.line[vec].wait = true;
        n8.line[vec].taken = c55.irq_taken[vec];
        c55x_set_irq(&c55, vec, 1);
        /* Asleep, the program masks all but the level 2 controller's line 14, whose handler is empty: the wake-up
         * [V image: _sleep_dsp enables interrupt 46 around IDLE, _void_l2_interrupt].  An event, latched until it is
         * acknowledged: as a level it interrupts without end [inferred, also what drives it] */
        if (vec != N8_VEC_TICK) {               /* the 2006 program's 10 ms tick would tell the ARM about sleep and
                                                 * waking 100 times a second; the later ones have no tick [inferred] */
            n8.intc.in |= 1u << N8_L2_WAKE;
        }
    }
    n8.line[vec].level = level;
    n8.line[vec].wait &= level;
    /* the 2006 program takes the DMA's lines at vectors 18 and 9, the later ones here [V images: _C55_enableInt of 34
     * and 35 = lines 2 and 3 for _DAD_L2_input_isr and _DAD_L2_output_isr] */
    n8.intc.in = deposit32(n8.intc.in, N8_L2_DMA_L0, 1, n8.line[N8_VEC_DMA_L0].level);
    n8.intc.in = deposit32(n8.intc.in, N8_L2_DMA_L1, 1, n8.line[N8_VEC_DMA_L1].level);
    n8_intc_lines();
}

static void n8_lines_again(void)
{
    static const uint8_t VEC[] = { N8_VEC_MBOX, N8_VEC_DMA_L0, N8_VEC_DMA_L1, N8_VEC_TICK };

    for (int i = 0; i < ARRAY_SIZE(VEC); i++) {
        int v = VEC[i];

        if (n8.line[v].wait && c55.irq_taken[v] == n8.line[v].taken) {
            c55x_set_irq(&c55, v, 1);
        } else {
            n8.line[v].wait = false;
        }
    }
}

static uint32_t n8_mbox_status(void)
{
    return (n8.fifo[0].n ? 1 : 0) | (n8.fifo[1].n < N8_FIFO ? 8 : 0);
}

static void n8_push(int box, uint32_t m)
{
    if (n8.fifo[box].n < N8_FIFO) {
        n8.fifo[box].m[n8.fifo[box].n++] = m;
    }
}

static uint32_t n8_pop(int box)
{
    uint32_t m = n8.fifo[box].m[0];

    if (n8.fifo[box].n) {
        memmove(n8.fifo[box].m, n8.fifo[box].m + 1, sizeof(n8.fifo[box].m) - 4);
        n8.fifo[box].n--;
    }
    return m;
}

static void n8_mbox_eval(bool ack)
{
    n8_line(N8_VEC_MBOX, n8_mbox_status() & n8.mbox_en, ack);
}

static void n8_dma_lines(bool ack)
{
    n8_line(N8_VEC_DMA_L0, n8.dma.status[0] & n8.dma.enable[0], ack);
    n8_line(N8_VEC_DMA_L1, n8.dma.status[1] & n8.dma.enable[1], ack);
}

static uint32_t n8_slice_us(void)               /* DSP time since the slice began */
{
    return MIN((c55.insns - n8.slice_insns) / N8_MIPS, C55_SLICE_US);
}

static uint16_t *n8_page_reg(hwaddr page, uint32_t a)
{
    int i;

    for (i = 0; i < ARRAY_SIZE(n8.page) && n8.page[i].base && n8.page[i].base != page; i++) {
    }
    if (i == ARRAY_SIZE(n8.page)) {
        return NULL;
    }
    if (!n8.page[i].base) {
        n8.page[i].base = page;
        qemu_log_mask(LOG_UNIMP, "n800-c55x: the DSP uses the device page %" HWADDR_PRIx " at %06x, pc %06x\n", page,
                      a, c55.r.pc);
    }
    return &n8.page[i].r[(a & 0xfff) >> 1];
}

#define N8_MAILBOX      0x48094000
#define N8_IS_GPT(p)    ((p) == 0x4802a000 || ((p) >= 0x48078000 && (p) < 0x48088000))

static uint16_t n8_dev_read(uint32_t a, hwaddr page)
{
    unsigned off = a & 0xffc, odd = a >> 1 & 1;
    uint16_t *r;

    if (a >= N8_INTC && a < N8_INTC + 0x200) {
        return n8_intc_read(&n8.intc, (a - N8_INTC) >> 1);
    }
    if (page == HWADDR_MAX || !(r = n8_page_reg(page, a))) {
        return 0;
    }
    if (page == N8_MAILBOX) {
        switch (off) {
        case 0x14: return odd;                  /* reset done */
        case 0x40:                              /* the ARM's message: the low half, read last, takes it */
            if (!odd) {
                return n8.fifo[0].m[0] >> 16;
            } else {
                uint16_t v = n8_pop(0);

                qemu_bh_schedule(c55t.bh);      /* the ARM may wait for room */
                n8_mbox_eval(false);
                return v;
            }
        case 0x80: return odd && n8.fifo[0].n == N8_FIFO;
        case 0x84:
            if (n8.fifo[1].n == N8_FIFO) {      /* polled until the ARM has taken a message */
                c55s.polled = true;
                c55.yield = 1;
            }
            return odd && n8.fifo[1].n == N8_FIFO;
        case 0xc0: return odd ? n8.fifo[0].n : 0;
        case 0xc4: return odd ? n8.fifo[1].n : 0;
        case 0x108: return odd ? n8_mbox_status() : 0;
        case 0x10c: return n8_half(n8.mbox_en, odd);
        }
    }
    if (N8_IS_GPT(page) && off == N8T_TCRR) {   /* the program's load measurement, 32768 Hz [V its reload value] */
        uint16_t *ld = n8_page_reg(page, (a & ~0xfffu) | N8T_TLDR);
        uint32_t tldr = (uint32_t)ld[0] << 16 | ld[1];
        uint64_t n = (uint64_t)(c55s.dsp_us + n8_slice_us()) * 32768 / 1000000;
        return n8_half(tldr + (uint32_t)(n % (0x100000000ull - tldr)), odd);
    }
    return *r;
}

/* the log: what a gateway buffer (BKSND) carries, and the DSP's time */
static void n8_log_message(const char *way, uint16_t cmd, uint16_t data)
{
    char w[80] = "";

    if (!qemu_loglevel_mask(LOG_UNIMP)) {
        return;
    }
    if ((cmd >> 8 & 0x7f) == MB_BKSND && data < IPB_N) {
        uint32_t b = ipb_at(data);
        int o = snprintf(w, sizeof(w), " [%u:", c55_rd(b));

        for (int i = 0; i < 8; i++) {
            o += snprintf(w + o, sizeof(w) - o, " %04x", c55_rd(b + 12 + 2 * i));
        }
        snprintf(w + o, sizeof(w) - o, "]");
    }
    qemu_log("n800-c55x: %s %04x %04x%s at %" PRId64 " us, pc %06x\n", way, cmd, data, w, c55s.dsp_us, c55.r.pc);
}

static void n8_dev_write(uint32_t a, hwaddr page, uint16_t v)
{
    unsigned off = a & 0xffc, odd = a >> 1 & 1;
    uint16_t *r;

    if (a >= N8_INTC && a < N8_INTC + 0x200) {
        if (a == N8_INTC + 0x4a) {              /* CONTROL's low half: the acknowledge */
            for (int k = 0; k < 2; k++) {
                if ((v >> k & 1) && n8.intc.busy[k] && n8.intc.cur[k] == N8_L2_WAKE) {
                    n8.intc.in &= ~(1u << N8_L2_WAKE);
                }
            }
        }
        n8_intc_write(&n8.intc, (a - N8_INTC) >> 1, v);
        n8_intc_lines();
        return;
    }
    if (page == HWADDR_MAX || !(r = n8_page_reg(page, a))) {
        return;
    }
    *r = v;
    if (page == N8_MAILBOX) {
        switch (off) {
        case 0x44:                              /* the high half first; the low one posts it */
            if (!odd) {
                c55s.d2a_cmd = v;
                break;
            }
            n8_push(1, (uint32_t)c55s.d2a_cmd << 16 | v);
            c55s.msgs_to_arm++;
            n8_log_message("DSP to ARM", c55s.d2a_cmd, v);
            qemu_bh_schedule(c55t.bh);
            n8_mbox_eval(false);
            break;
        case 0x108: n8_mbox_eval(odd); break;
        case 0x10c:
            n8.mbox_en = n8_set_half(n8.mbox_en, odd, v);
            n8_mbox_eval(false);
            break;
        }
    }
}

/* the DMA's view: a transfer to a device is sound to the codec, one from a device the (silent) microphone */
static uint16_t n8_dma_rd(void *o, uint32_t a)
{
    const uint8_t *p = c55_ram(a & 0xffffff);
    return p ? lduw_le_p(p) : 0;
}

static void n8_play(int16_t v);

static void n8_dma_wr(void *o, uint32_t a, uint16_t v)
{
    a &= 0xffffff;
    if (c55_ram(a)) {
        c55_wr(a, v);
        c55x_mem_written(a >> 1);
    } else {
        n8_play(v);
    }
}

static const N8DmaBus n8_dma_bus = { NULL, n8_dma_rd, n8_dma_wr };

static bool n8_dma_ready(int ch)
{
    return (n8.dma.r[ch][N8D_CCR] & N8_CCR_EN) && n8.dma.r[ch][N8D_CEN] && n8.dma.r[ch][N8D_CFN];
}

static bool n8_io(uint16_t a)
{
    return (a >= N8_DMA_IO && a < N8_DMA_IO + N8_DMA_WORDS) || (a & 0xf7c0) == 0x7000;
}

static uint16_t n8_ioread(uint16_t a)
{
    return a < 0x7000 ? n8_dma_read(&n8.dma, a - N8_DMA_IO)
                      : n8_timer_read(&n8.timer[a >> 11 & 1], a & 0x3f, a >> 11 & 1 ? n8_slice_us() * (N8_HTIMER_HZ / 1000000) : 0);
}

static void n8_iowrite(uint16_t a, uint16_t v)
{
    if (a >= 0x7000) {
        N8Timer *t = &n8.timer[a >> 11 & 1];

        n8_timer_write(t, a & 0x3f, v);
        if (a < 0x7800) {
            if ((a & 0x3f) == N8T_TCLR / 2 + 1) {
                qemu_log_mask(LOG_UNIMP, "n800-c55x: tick timer TCLR %x TLDR %08x TIER %x\n", t->tclr, t->tldr,
                              t->tier);
            }
            n8_line(N8_VEC_TICK, t->tisr & t->tier, (a & 0x3f) == N8T_TISR / 2 + 1);
        }
        return;
    }
    int ch = n8_dma_write(&n8.dma, a - N8_DMA_IO, v);

    if (ch >= 0) {
        const uint32_t *r = n8.dma.r[ch];

        if (!n8_dma_sync(&n8.dma, ch) && n8_dma_ready(ch)) {    /* no request line: memory to memory, at once */
            while (!n8_dma_element(&n8.dma, ch, &n8_dma_bus)) {
            }
        } else if (!(c55s.logged[a >> 3] & (1 << (a & 7)))) {
            c55s.logged[a >> 3] |= 1 << (a & 7);
            qemu_log_mask(LOG_UNIMP, "n800-c55x: DMA channel %d CCR %08x CSDP %08x CEN %x CFN %x %06x -> %06x CLNK %x\n",
                          ch, r[N8D_CCR], r[N8D_CSDP], r[N8D_CEN], r[N8D_CFN], r[N8D_CSSA], r[N8D_CDSA], r[N8D_CLNK]);
        }
    }
    /* the acknowledge is complete with its second half: after the first the line may only seem to be still up */
    n8_dma_lines((a & 1) && (a - N8_DMA_IO) / 2 >= 2 && (a - N8_DMA_IO) / 2 < 6);
}

/* the timers and the sound of one slice */
static void n8_slice(void)
{
    static uint8_t active[N8_DMA_CH];

    n8.slice_insns = c55.insns;
    n8_timer_run(&n8.timer[0], N8_TICK_HZ, C55_SLICE_US);
    n8_timer_run(&n8.timer[1], N8_HTIMER_HZ, C55_SLICE_US);
    n8_line(N8_VEC_TICK, n8.timer[0].tisr & n8.timer[0].tier, false);

    n8.acc += (int64_t)C55_SLICE_US * N8_AUDIO_HZ * 2;          /* 16-bit samples, two a frame */
    int due = n8.acc / 1000000;
    bool any = false, irq = false;

    for (int ch = 0; ch < N8_DMA_CH; ch++) {
        active[ch] = n8_dma_ready(ch) && n8_dma_sync(&n8.dma, ch);
        any |= active[ch];
    }
    if (!any) {
        n8.acc = 0;
        return;
    }
    n8.acc -= due * 1000000ll;
    for (int ch = 0; ch < N8_DMA_CH; ch++) {
        int c = ch, n = active[ch] ? due : 0;

        while (n > 0) {
            int words = MAX(1 << (n8.dma.r[c][N8D_CSDP] & 3), 2) / 2;

            n8.sample = n8_dma_samples(&n8.dma, c);
            if (n8_dma_element(&n8.dma, c, &n8_dma_bus)) {
                irq = true;
                c = (n8.dma.r[c][N8D_CLNK] & 0x8000) ? n8.dma.r[c][N8D_CLNK] & 0x1f : N8_DMA_CH;
                if (c >= N8_DMA_CH || !n8_dma_ready(c)) {
                    break;
                }
            }
            n -= words;
        }
    }
    if (irq) {
        n8_dma_lines(false);
    }
    if (c55s.ring_n >= C55_PREBUF && !qatomic_read(&c55s.playing)) {
        qemu_bh_schedule(c55t.bh);
    }
}

/* ---- the BB5 phones' surroundings of the DSP, nokia770_dsp_bb5.h ----
 *
 * The SSI on the DSP's side has registers of its own here, on the DSP's thread: the ARM's side of it (nokia6630_soc.c)
 * uses other channels.  The modem's audio half answers right here (H-rm1-dsp-lle). */
#define B5_BLOCK_US     500                     /* a block on the link [inferred: it only has to be less than a tick] */

static B5Intc b5_intc;
static B5Ssi b5_ssi;
static int16_t b5_sound[B5_FRAMES][2];          /* the DSP's last blocks, on their way to the speaker */
static bool b5_have_sound;
static int16_t b5_voice[2 * B5_VOICE];
static unsigned b5_voice_n;
static FILE *b5_mic;            /* N770_C55X_MIC=FILE: what the microphone hears, raw s16 mono at 8 kHz, over and over */

static int16_t b5_mic_sample(void)
{
    uint8_t b[2];

    if (!b5_mic || (fread(b, 2, 1, b5_mic) != 1 && (rewind(b5_mic), fread(b, 2, 1, b5_mic) != 1))) {
        return 0;
    }
    return lduw_le_p(b);
}

static void b5_line(int line)
{
    b5_intc_raise(&b5_intc, line);
    if (b5_intc_output(&b5_intc)) {
        c55x_set_irq(&c55, B5_VEC_FIQ, 1);
    }
}

static void b5_send(uint32_t w)                 /* the modem's control word to the DSP */
{
    if ((w & 0xff000000) != B5_BLOCKS) {
        qemu_log_mask(LOG_UNIMP, "n770-c55x: modem to DSP %08x\n", w);
    }
    b5_ssi_send(&b5_ssi, w);
    b5_line(B5_LINE_SSR1);
}

static void b5_modem(uint32_t w)                /* the DSP's to the modem */
{
    if ((w & 0xff000000) != B5_BLOCKS) {
        qemu_log_mask(LOG_UNIMP, "n770-c55x: DSP to modem %08x at pc %06x\n", w, c55.r.pc);
    }
    w = b5_ssi_answer(&b5_ssi, w);
    if (w) {
        b5_send(w);
    }
}

static uint16_t b5_dev_read(uint32_t off)
{
    bool ctl = b5_ssi.rx_n && (off & ~2u) == B5_SSR_CH1;
    unsigned n = b5_ssi.rx_n;
    uint16_t v = b5_ssi_read(&b5_ssi, off);

    if (ctl && b5_ssi.rx_n && b5_ssi.rx_n < n) {
        b5_line(B5_LINE_SSR1);                  /* the next one is there already */
    }
    return v;
}

static void b5_dev_write(uint32_t off, uint16_t v)
{
    uint32_t w;

    if (b5_ssi_write(&b5_ssi, off, v, &w)) {
        b5_modem(w);
    }
    for (int i = 0; i < 2; i++) {
        uint32_t g = B5_GDD(6 + i);
        if (off == g + B5G_CCR && (v & B5G_ENABLE) && !b5_ssi.done_us[i]) {
            b5_ssi.done_us[i] = c55s.dsp_us + B5_BLOCK_US;
        } else if (off == g + B5G_CCR && !(v & B5G_ENABLE)) {
            b5_ssi.done_us[i] = 0;
        }
    }
}

/* a block of the SSI's DMA: channel 6 from the DSP's memory to the modem, 7 back.  The memory address is the ARM's of
 * the DSP's window, E0000000h on [V 2CFE71h] */
static void b5_block(int i)
{
    uint32_t g = B5_GDD(6 + i), src = b5_ssi_reg32(&b5_ssi, g + B5G_CSSA), dst = b5_ssi_reg32(&b5_ssi, g + B5G_CDSA);
    unsigned n = b5_ssi.reg[(g + B5G_CEN) / 2] * 2;

    if (dst == B5_SSI + B5_SST_CH2) {
        for (unsigned k = 0; k < n; k++) {
            int16_t v = c55_rd((src + 2 * k) & 0xfffffe);
            if (n == 2 * B5_FRAMES) {
                b5_sound[B5_SOUND_FRAME(k)][B5_SOUND_RIGHT(k)] = v;
                b5_have_sound = true;
            } else if (n == B5_VOICE && b5_voice_n < ARRAY_SIZE(b5_voice)) {
                b5_voice[b5_voice_n++] = v;
            }
        }
        *(n == B5_VOICE ? &b5_ssi.voice_blocks : &b5_ssi.blocks) += 1;
    } else if (src == B5_SSI + B5_SSR_CH2) {
        for (unsigned k = 0; k < n; k++) {      /* the microphone: silence, or a test's file */
            uint32_t a = (dst + 2 * k) & 0xfffffe;
            c55_wr(a, b5_mic_sample());
            c55x_mem_written(a >> 1);
        }
    } else {
        qemu_log_mask(LOG_UNIMP, "n770-c55x: SSI DMA %d from %08x to %08x, %u words\n", 6 + i, src, dst, n);
    }
    b5_ssi.reg[(g + B5G_CCR) / 2] &= ~B5G_ENABLE;
    b5_ssi.reg[(g + B5G_CSR) / 2] = B5G_BLOCK;
    if (b5_ssi.reg[(g + B5G_CICR) / 2] & B5G_BLOCK) {
        b5_line(B5_LINE_GDD6 + i);
    }
}

static void c55_frame(int16_t l, int16_t r);

static void b5_slice(void)
{
    for (int i = 0; i < 2; i++) {
        if (b5_ssi.done_us[i] && c55s.dsp_us >= b5_ssi.done_us[i]) {
            b5_ssi.done_us[i] = 0;
            b5_block(i);
        }
    }
    uint32_t ask = b5_ssi_tick(&b5_ssi, c55s.dsp_us);
    if (ask) {
        unsigned used = MIN(b5_voice_n, B5_FRAMES / 6);
        for (int k = 0; k < B5_FRAMES; k++) {   /* what came since the last tick; the voice held for 6 frames */
            int v = k / 6 < used ? b5_voice[k / 6] : 0;
            c55_frame(MIN(MAX((b5_have_sound ? b5_sound[k][0] : 0) + v, INT16_MIN), INT16_MAX),
                      MIN(MAX((b5_have_sound ? b5_sound[k][1] : 0) + v, INT16_MIN), INT16_MAX));
        }
        b5_have_sound = false;
        b5_voice_n -= used;
        memmove(b5_voice, b5_voice + used, b5_voice_n * sizeof(b5_voice[0]));
        b5_send(ask);
    }
}

static void b5_reset(void)
{
    b5_intc_reset(&b5_intc);
    b5_ssi_reset(&b5_ssi);
    b5_have_sound = false;
    b5_voice_n = 0;
}

static uint32_t dsp_mbox2_level(void);

static void c55_arm_irq(void)
{
    qemu_set_irq(mb.irq, dsp_mmu.omap2 ? dsp_mbox2_level() : c55s.d2a_full);
}

static uint16_t c55_ioread(void *o, uint16_t a)
{
    if (dsp_mmu.omap2) {
        if (n8_io(a)) {
            return n8_ioread(a);
        }
        c55_log_io(a, "read", c55s.io[a]);
        return a == 0x1404 && (c55.r.st3 & ST3_CAEN) ? 4 : c55s.io[a];
    }
    if (a >= C55_DMA_BASE && a < C55_DMA_BASE + 0x20 * C55_DMA_CH) {
        return c55_dma_read(&c55s.dma, a);
    }
    if (c55_bb5 && b5_intc_is(a)) {
        return b5_intc_read(&b5_intc, a);
    }
    switch (a) {
    case 0x1405:                                /* a RAM set of the instruction cache: loaded at once, its tag is valid */
    case 0x1407: return c55s.io[a] | 0x8000;    /* [V 6630 _LoadRamset waits for bit 15 after writing the tag] */
    case 0xf800: return c55s.a2d_data;
    case 0xf802:                                /* reading the command empties ARM2DSP1 [inferred] */
        c55s.a2d_full = false;                  /* its interrupt stays: DSP/BIOS's driver empties the mailbox once
                                                 * while it starts and handles the message in the interrupt later */
        return c55s.a2d_cmd;
    case 0xf804: return c55s.d2a_data;
    case 0xf806: return c55s.d2a_cmd;
    case 0xf80c: return c55s.a2d_full;
    case 0xf80e:
        if (c55s.d2a_full) {                    /* polled until the ARM has taken the last message: let it run */
            c55s.polled = true;
            c55.yield = 1;
        }
        return c55s.d2a_full;
    case 0xf810: return 0;
    case 0x1404: return c55.r.st3 & ST3_CAEN ? 4 : 0;   /* instruction cache status: enabled, at once [V 10DD3Eh/10DD5Dh:
                                                 * _sleep_dsp waits for bit 2 to follow ST3_CAEN around IDLE] */
    }
    if ((a & 0xfff0) != 0x2800) {
        c55_log_io(a, "read", c55s.io[a]);
    }
    return c55s.io[a];
}

static void c55_audio(bool on);
static const C55DmaBus c55_dma_bus;

/* a DMA register was written, or an entry of the TLB has come: the transfer without an event that it starts */
static void c55_dma_copy(uint16_t a)
{
    int chan = (a - C55_DMA_BASE) >> 5;
    C55Dma was;

    if (c55_bridge && (a & 0x1f) == DMA_CCR) {
        memcpy(was.r[chan], c55s.dma.r[chan], sizeof(was.r[chan]));
        was.w[chan] = c55s.dma.w[chan];
        dsp_fault.dma = true;
        dsp_fault.missed = false;
        dsp_fault.waiting &= ~(1u << chan);
    }
    unsigned irq = c55_dma_start(&c55s.dma, a, &c55_dma_bus);
    if (dsp_fault.dma) {
        dsp_fault.dma = false;
        if (dsp_fault.missed) {                 /* as if it had not begun */
            memcpy(c55s.dma.r[chan], was.r[chan], sizeof(was.r[chan]));
            c55s.dma.w[chan] = was.w[chan];
            dsp_fault.waiting |= 1u << chan;
            return;
        }
    }
    for (int ch = 0; ch < C55_DMA_CH; ch++) {
        if (irq & 1u << ch) {
            c55x_set_irq(&c55, c55_dma_vector(ch), 1);
        }
    }
}

/* IT_ACK, with both locks: the ARM has loaded the entry */
static void dsp_fault_ack(void)
{
    uint8_t waiting = dsp_fault.waiting;

    dsp_fault.st = 0;
    /* down first: a block over several pages misses the next one below, and the ARM's controller takes this line on its
     * edge (rm42_video_second_page: the N90's 352x288 recording waited for that page for ever) */
    qemu_set_irq(dsp_fault.irq, 0);
    if (c55_mode) {
        c55_remap();
        for (int ch = 0; ch < C55_DMA_CH; ch++) {
            if (waiting & 1u << ch) {
                c55_dma_copy(C55_DMA_BASE + 0x20 * ch + DMA_CCR);
            }
        }
    }
    qemu_set_irq(dsp_fault.irq, dsp_fault.st != 0);
}

static void c55_iowrite(void *o, uint16_t a, uint16_t v)
{
    if (dsp_mmu.omap2) {
        if (n8_io(a)) {
            n8_iowrite(a, v);
        } else {
            c55_log_io(a, "write", v);
            c55s.io[a] = v;
        }
        return;
    }
    if (a >= C55_DMA_BASE && a < C55_DMA_BASE + 0x20 * C55_DMA_CH) {
        c55_dma_write(&c55s.dma, a, v);
        c55_dma_copy(a);
        return;
    }
    if (c55_bb5 && b5_intc_is(a)) {
        b5_intc_write(&b5_intc, a, v);
        if (b5_intc_output(&b5_intc)) {
            c55x_set_irq(&c55, B5_VEC_FIQ, 1);
        }
        return;
    }
    switch (a) {
    case 0xf804: c55s.d2a_data = v; return;
    case 0xf806:                                /* the command posts the message to the ARM */
        c55s.d2a_cmd = v;
        c55s.d2a_full = true;
        c55s.msgs_to_arm++;
        qemu_log_mask(LOG_UNIMP, "n770-c55x: DSP to ARM %04x %04x\n", v, c55s.d2a_data);
        qemu_bh_schedule(c55t.bh);
        if (c55_bridge) {
            c55s.posted = true;
            qatomic_set(&c55.yield, 1);
        }
        return;
    }
    if (a == 0x2800) {
        c55s.next_timer_us = c55_timer_after_write(c55s.io[a], v, c55s.dsp_us, c55s.next_timer_us);
    }
    if (a == 0x2800 || a == 0x2802 || a == 0x2804) {
        qemu_log_mask(LOG_UNIMP, "n770-c55x: timer %04x = %04x at pc %06x\n", a, v, c55.r.pc);
    } else {
        c55_log_io(a, "write", v);
    }
    c55s.io[a] = v;
}

static void c55_trap(void *o, uint32_t pc, const uint8_t *b, int len, const char *why)
{
    char bytes[32] = "";
    for (int i = 0; i < len && i < 8; i++) {
        snprintf(bytes + 3 * i, 4, " %02x", b[i]);
    }
    error_report("n770-c55x: DSP stopped at %06x (%s):%s after %" PRIu64 " instructions", pc, why, bytes,
                 c55s.insns);
    c55s.halted = true;
    if (c55_ring_mode) {
        c55_ring_dump();
    }
    {
        const C55xRegs *r = &c55.r;
        qemu_log_mask(LOG_UNIMP, "c55x regs: pc %06x sp %04x ssp %04x xsp %02x dp %04x dph %02x st0 %04x st1 %04x st2 %04x "
                      "st3 %04x\n", pc, r->sp, r->ssp, r->sph, r->dp, r->dph, r->st0, r->st1, r->st2, r->st3);
        for (int i = 0; i < 8; i++) {
            qemu_log_mask(LOG_UNIMP, "c55x regs: XAR%d %02x%04x%s", i, r->arh[i], r->ar[i], i == 7 ? "\n" : "  ");
        }
        qemu_log_mask(LOG_UNIMP, "c55x regs: T0-3 %04x %04x %04x %04x  AC0-3 %010" PRIx64 " %010" PRIx64 " %010" PRIx64
                      " %010" PRIx64 "\n", r->t[0], r->t[1], r->t[2], r->t[3], r->ac[0] & 0xffffffffffull,
                      r->ac[1] & 0xffffffffffull, r->ac[2] & 0xffffffffffull, r->ac[3] & 0xffffffffffull);
        /* N770_C55X_DUMP=WORDADDR:COUNT[,...] (hex): data words */
        const char *d = getenv("N770_C55X_DUMP");
        while (d && *d) {
            uint32_t a = strtoul(d, (char **)&d, 16), n = 8;
            if (*d == ':') {
                n = strtoul(d + 1, (char **)&d, 16);
            }
            d += *d == ',';
            for (uint32_t i = 0; i < n; i += 8) {
                char line[80];
                int o = snprintf(line, sizeof(line), "%06x:", a + i);
                for (uint32_t j = i; j < n && j < i + 8; j++) {
                    o += snprintf(line + o, sizeof(line) - o, " %04x", c55_dread(NULL, a + j));
                }
                qemu_log_mask(LOG_UNIMP, "c55x mem %s\n", line);
            }
        }
    }
}

static FILE *c55_pcm;           /* N770_C55X_PCM=FILE: the frames sent, raw s16 stereo, from the first sound on */

/* N770_C55X_TRACE=1: every instruction to the -D log; =ring: the last C55_RING instructions, dumped on a trap */
#define C55_RING 4000
static char c55_ring[C55_RING][96];
static unsigned c55_ring_pos;

static void c55_trace(void *o, const char *line)
{
    if (!strncmp(line, "PROBE", 5) || !strncmp(line, "WATCH", 5)) {
        qemu_log_mask(LOG_UNIMP, "c55x %s\n", line);
        return;
    }
    if (c55_ring_mode) {
        snprintf(c55_ring[c55_ring_pos++ % C55_RING], sizeof(c55_ring[0]), "%s", line);
        return;
    }
    qemu_log_mask(LOG_UNIMP, "c55x %s\n", line);
}

static void c55_ring_dump(void)
{
    for (unsigned i = 0; i < C55_RING; i++) {
        const char *l = c55_ring[(c55_ring_pos + i) % C55_RING];
        if (*l) {
            qemu_log_mask(LOG_UNIMP, "c55x ring %s\n", l);
        }
    }
}

static const C55xBus c55_bus = {
    NULL, c55_pfetch, c55_dread, c55_dwrite, c55_ioread, c55_iowrite, c55_trap, c55_trace,
    c55_host_page,
};

static int c55_tlb_valid(void)
{
    int n = 0;
    for (int i = 0; i < DSP_TLB; i++) {
        n += (dsp_mmu.tlb[i].cam & DSP_CAM_VALID) != 0;
    }
    return n;
}

/* the reset vector: bit 2 of ARM_RSTCT1 is already set by the boot loader, so the DSP is started once the driver has
 * written the vector at FFFF00h (through the DSP MMU) [V run: {0001h, 02A9h} there at the configuration message,
 * "setting DSP reset vector to 0x0102a9" on the console; program bytes high byte first: the words at 102A8h are the
 * image's bytes 04 46 B3 E6] */
static uint32_t c55_vector(void)
{
    return ((uint32_t)c55_pfetch(NULL, 0xffff01) << 16) | (c55_pfetch(NULL, 0xffff02) << 8) |
           c55_pfetch(NULL, 0xffff03);
}

/* the DSP's 16 MB as it sees them, high byte first; with state also the core, I/O space and DMA (C55Snap), for
 * tools/c55x/c55x_run.c built from the same sources */
static void c55_snapshot(const char *name, bool state)
{
    FILE *f = fopen(name, "wb");

    if (!f) {
        return;
    }
    dsp_probing = true;
    for (uint32_t b = 0; b < 0x1000000; b += 2) {
        const uint8_t *p = c55_ram(b);          /* RAM only: a device read would wait for QEMU's lock */
        uint16_t w = p ? lduw_le_p(p) : 0;
        putc(w >> 8, f);
        putc(w & 0xff, f);
    }
    dsp_probing = false;
    if (state) {
        static C55Snap s;

        s.magic = C55_SNAP_MAGIC;
        s.regs = c55.r;
        s.idle = c55.idle;
        s.stack_mode = c55.stack_mode;
        memcpy(s.mmr_mem, c55.mmr_mem, sizeof(s.mmr_mem));
        memcpy(s.io, c55s.io, sizeof(s.io));
        s.dma = c55s.dma;
        fwrite(&s, sizeof(s), 1, f);
    }
    fclose(f);
}

/* pc: the address to run from, 0 = the one in the reset vector at FFFF00h */
static void c55_boot(uint32_t pc)
{
    c55x_init(&c55, &c55_bus);
    /* the OMAP2420's DSP starts with its ROM hidden: the reset vector is the ARM's [inferred: the program clears MPNMC] */
    uint8_t *rom = n8_rom;
    n8_rom = NULL;
    c55x_reset_vec(&c55, 0xffff00);
    n8_rom = rom;
    if (pc) {
        c55.r.pc = pc;
        c55.stack_mode = 1;                     /* no vector to give it: dual stack, slow return [inferred] */
    }
    c55.r.st3 |= dsp_mmu.omap2 ? ST3_MPNMC : 0;
    const char *tr = getenv("N770_C55X_TRACE");
    c55.trace = tr != NULL;
    c55_ring_mode = tr && !strcmp(tr, "ring");
    /* N770_C55X_PROBE=ADDR[,ADDR...] (hex): log the registers each time the DSP gets there */
    const char *pr = getenv("N770_C55X_PROBE");
    for (int k = 0; pr && *pr && k < 8; k++) {
        c55.probe_pc[k] = strtoul(pr, (char **)&pr, 16);
        pr += *pr == ',';
    }
    /* N770_C55X_WATCH=LO[-HI] (hex word addresses): log each data write there with the writer's PC */
    const char *wa = getenv("N770_C55X_WATCH");
    if (wa && *wa) {
        c55.watch_lo = strtoul(wa, (char **)&wa, 16);
        c55.watch_hi = *wa == '-' ? strtoul(wa + 1, NULL, 16) : c55.watch_lo;
    }
    /* N770_C55X_STOP=ADDR[#N][,ADDR...] (hex; N decimal): stop the DSP there, the first time or after N earlier visits
     * (with =ring: dump the path) */
    const char *st = getenv("N770_C55X_STOP");
    for (int k = 0; st && *st && k < 4; k++) {
        c55.stop_pc[k] = strtoul(st, (char **)&st, 16);
        c55.stop_skip[k] = *st == '#' ? strtoul(st + 1, (char **)&st, 10) : 0;
        st += *st == ',';
    }
    qemu_log_mask(LOG_UNIMP, "n770-c55x: DSP started at %06x (vector bytes %02x %02x %02x %02x), stack mode %d, "
                  "%d TLB entries\n", c55.r.pc, c55_pfetch(NULL, 0xffff00), c55_pfetch(NULL, 0xffff01),
                  c55_pfetch(NULL, 0xffff02), c55_pfetch(NULL, 0xffff03), c55.stack_mode, c55_tlb_valid());
    c55.mem_private = 1;
    c55s.running = true;
    c55s.boots++;
    c55s.halted = false;
    c55s.insns = c55s.slices = 0;
    c55s.next_report = 0;
    c55s.a2d_full = c55s.d2a_full = false;
    c55s.msgs_to_arm = 0;
    memset(&c55s.dma, 0, sizeof(c55s.dma));
    b5_reset();
    memset(&n8, 0, sizeof(n8));
    n8.intc.mir = 0xffffffff;
    c55x_code_changed();
    c55s.io[MCBSP1 + 4] = c55s.io[MCBSP1 + 5] = 0;
    c55s.dsp_us = 0;
    c55s.last_us = qemu_clock_get_us(QEMU_CLOCK_VIRTUAL);
    c55s.next_timer_us = C55_TIMER_PERIOD_US;
    /* N770_C55X_SNAP=FILE: the DSP's 16 MB as it sees them at the kernel's start, for tools/c55x/c55x_run.c */
    if (c55_bridge && getenv("N770_C55X_MIC") && !b5_mic) {
        b5_mic = fopen(getenv("N770_C55X_MIC"), "rb");
    }
    if (getenv("N770_C55X_PCM") && !c55_pcm) {
        c55_pcm = fopen(getenv("N770_C55X_PCM"), "wb");
    }
    const char *sn = getenv("N770_C55X_SNAP");
    if (sn && c55.r.pc != 0xfffe00) {
        c55_snapshot(sn, false);
    }
}

/* ---- McBSP1 and the DMA channels that feed it: 48 kHz stereo to the codec ---- */

#define C55_RING        ARRAY_SIZE(c55s.ring)

static uint16_t c55_dma_rd(void *o, int port, uint32_t a)
{
    /* DRR1, the frame's second word: the microphone's sample; DRR2 the same [inferred: a mono microphone on both] */
    static int16_t mic;

    if (port != 3) {
        return c55_rd(a & 0xfffffe);
    }
    if ((a >> 1 & 0xffff) == MCBSP1) {
        mic = b5_mic_sample();
    }
    return mic;                                 /* silence without N770_C55X_MIC */
}

static void c55_dma_wr(void *o, int port, uint32_t a, uint16_t v)
{
    if (port == 3) {
        c55s.io[(a >> 1) & 0xffff] = v;
    } else {
        c55_wr(a & 0xfffffe, v);
        c55x_mem_written(a >> 1);
    }
}

static uint8_t *c55_dma_page(void *o, uint32_t a, int write)
{
    return dsp_fault.dma || (write && c55x_page_has_code(a)) ? NULL : c55_host_page(o, a, write);
}

static const C55DmaBus c55_dma_bus = { NULL, c55_dma_rd, c55_dma_wr, c55_dma_page };

/* McBSP1's frames per second: the codec's clock when the frame sync is an input (PCR bit 11, FSXM, clear) [V 9500:
 * _Configure_McBSP_I2S writes PCR = 3 and leaves the generator's registers at values that give no rate] */
static unsigned c55_frame_hz(void)
{
    unsigned hz = qatomic_read(&c55_codec_hz);

    return hz && !(c55s.io[MCBSP1 + 18] & 1 << 11) ? hz :
           c55_mcbsp_rate(c55s.io[MCBSP1 + 11], c55s.io[MCBSP1 + 10]);
}

void n770_dsp_codec_rate(unsigned hz)
{
    qatomic_set(&c55_codec_hz, hz);
}

static void c55_voice_cb(void *o, int avail)
{
    c55_lock();
    while (avail >= 4 && c55s.ring_n) {
        unsigned n = MIN(MIN(avail / 4, c55s.ring_n), C55_RING - c55s.ring_rd);
        size_t done = audio_be_write(dsp_audio, c55s.voice, c55s.ring[c55s.ring_rd], n * 4) / 4;
        if (!done) {
            break;
        }
        c55s.ring_rd = (c55s.ring_rd + done) % C55_RING;
        c55s.ring_n -= done;
        avail -= done * 4;
    }
    bool empty = !c55s.ring_n;
    c55_unlock();
    if (empty) {
        c55_audio(false);                       /* QEMU's mixer waits for every active voice */
    }
}

static void c55_audio(bool on)
{
    if (!dsp_audio || on == c55s.playing) {
        return;
    }
    unsigned hz = dsp_mmu.omap2 || c55_bb5 ? N8_AUDIO_HZ : c55_frame_hz();
    if (on && c55s.voice && c55s.voice_hz != hz) {      /* the codec has been set to another rate */
        audio_be_close_out(dsp_audio, c55s.voice);
        c55s.voice = NULL;
    }
    if (on && !c55s.voice) {
        c55s.voice_hz = hz;
        struct audsettings as = { .freq = hz, .nchannels = 2,
                                  .fmt = AUDIO_FORMAT_S16, .big_endian = HOST_BIG_ENDIAN };
        c55s.voice = audio_be_open_out(dsp_audio, NULL, "nokia770.mcbsp1", NULL, c55_voice_cb, &as);
    }
    qatomic_set(&c55s.playing, on);
    if (c55s.voice) {
        audio_be_set_active_out(dsp_audio, c55s.voice, on);
    }
}

static void n8_play(int16_t v)                  /* the codec's samples, left and right in turn */
{
    static int16_t left;

    /* the side is the place in the block, not a count of all samples: a transfer stopped after a left one swapped the
     * channels of everything that followed */
    if (!(n8.sample++ & 1)) {
        left = v;
    } else if (c55s.ring_n < C55_RING) {
        unsigned p = (c55s.ring_rd + c55s.ring_n++) % C55_RING;
        c55s.ring[p][0] = left;
        c55s.ring[p][1] = v;
        if (c55_pcm && (left || v || c55s.tx_nonzero)) {
            fwrite(c55s.ring[p], 2, 2, c55_pcm);
            fflush(c55_pcm);
        }
    } else {
        c55s.ring_drops++;
    }
    c55s.tx_frames++;                           /* counts samples here */
    c55s.tx_nonzero += v != 0;
}

static void c55_frame(int16_t l, int16_t r)     /* one frame to the speaker */
{
    if (c55_pcm && (l || r || c55s.tx_nonzero)) {
        fwrite((int16_t[2]) { l, r }, 2, 2, c55_pcm);
        fflush(c55_pcm);
    }
    c55s.tx_frames++;
    c55s.tx_nonzero += l || r;
    if (c55s.ring_n < C55_RING) {
        unsigned p = (c55s.ring_rd + c55s.ring_n++) % C55_RING;
        c55s.ring[p][0] = l;
        c55s.ring[p][1] = r;
    } else {
        c55s.ring_drops++;
    }
    if (c55s.ring_n >= C55_PREBUF && !qatomic_read(&c55s.playing)) {
        qemu_bh_schedule(c55t.bh);
    }
}

/* the frames of one slice of DSP time */
static void c55_mcbsp_slice(void)
{
    bool tx = c55s.io[MCBSP1 + 4] & 1, rx = c55s.io[MCBSP1 + 5] & 1;    /* SPCR2 XRST, SPCR1 RRST */

    if (!tx && !rx) {
        c55s.frame_acc = 0;
        return;
    }
    c55s.frame_acc += (int64_t)C55_SLICE_US * c55_frame_hz();
    while (c55s.frame_acc >= 1000000) {
        unsigned irq = 0;

        c55s.frame_acc -= 1000000;
        if (tx) {
            irq = c55_dma_event(&c55s.dma, C55_EVT_XMIT1, &c55_dma_bus);
            int16_t l = c55s.io[MCBSP1 + 2], r = c55s.io[MCBSP1 + 3];
            c55_frame(l, r);
        }
        if (rx) {
            irq |= c55_dma_event(&c55s.dma, C55_EVT_RECV1, &c55_dma_bus);
        }
        for (int ch = 0; ch < C55_DMA_CH; ch++) {
            if (irq & 1u << ch) {
                c55x_set_irq(&c55, c55_dma_vector(ch), 1);
            }
        }
        if (irq) {
            /* the interrupt for the last frame lets the DSP write the next block's address before this one ends, 20 us
             * on the device: give it this slice, the frames still due follow in the next one */
            break;
        }
    }
}

/* what the DSP's thread leaves to QEMU's: the ARM's mailbox interrupt and the start of the sound */
static void c55_bh(void *o)
{
    c55_lock();
    bool sound = c55s.ring_n >= C55_PREBUF;
    c55_arm_irq();
    qemu_set_irq(dsp_fault.irq, dsp_fault.st != 0);
    c55_unlock();
    if (sound) {
        c55_audio(true);
    }
}

/* up to n instructions, the mailbox line looked at first */
static int c55_part(int n)
{
    /* The mailbox line is a level: DSP/BIOS clears IFR while it starts, with the ARM's first message already
     * waiting, and still gets the interrupt [inferred: the ARM sends DSPCFG right after releasing the DSP] */
    if (dsp_mmu.omap2) {
        n8_lines_again();
    } else if (c55s.mbox_line) {
        if (c55.irq_taken[c55_mbox_vec] != c55s.mbox_taken) {
            c55s.mbox_line = false;
        } else {
            c55x_set_irq(&c55, c55_mbox_vec, 1);
        }
    }
    /* a yield left from a request that has been served would end this run at once, as if the slice were done */
    qatomic_set(&c55.yield, 0);
    smp_mb();
    if (qatomic_read(&c55t.waiters)) {
        qatomic_set(&c55.yield, 1);
    }
    uint64_t before = c55.insns;
    int r = c55x_run(&c55, n);
    c55s.insns += c55.insns - before;
    if (r == C55X_TRAP) {
        c55s.halted = true;
        qemu_log_mask(LOG_UNIMP, "n770-c55x: DSP stopped by a trap at %06x after %" PRIu64 " instructions\n",
                      c55.r.pc, c55s.insns);
        /* N770_C55X_SNAPTRAP=FILE: memory and state as the trap left them */
        if (getenv("N770_C55X_SNAPTRAP")) {
            c55_snapshot(getenv("N770_C55X_SNAPTRAP"), true);
        }
    }
    return r;
}

/* Without the lock: until those that wait for it have it.  That takes a few microseconds; g_usleep(1) here took 50 and more,
 * a fifth of the thread's time while the 770 plays a video.
 *
 * A message to the ARM comes first, for C55_POST_US at most.  Its interrupt goes through QEMU's main loop, but what the DSP
 * writes to memory is there at once, so the ARM could see the two in the wrong order.  The bridge's program reports 0101h
 * ("started") and then clears the word the driver's start waits for; the driver ignores 0101h until that wait is over and
 * takes it for a crash of the DSP afterwards: it ends every node with -39 [V 9500 Ehwaomap.pdd 507E5ACCh, 507E333Ch], and
 * DeviceManagementServer died of that in 3 of 10 boots ("ra2_dsp_started_late"). */
#define C55_POST_US     1000
static void c55_let_others(void)
{
    if (c55s.posted) {
        int64_t end = get_clock() + C55_POST_US * 1000;

        for (int i = 0; qatomic_read(&c55s.d2a_full) && !qatomic_read(&c55t.quit) && get_clock() < end; i++) {
            if (i < 2000) {
                cpu_relax();
            } else {
                g_usleep(1);
            }
        }
        c55s.posted = false;
    }
    for (int i = 0; qatomic_read(&c55t.waiters); i++) {
        if (i < 2000) {
            cpu_relax();
        } else {
            g_usleep(1);                        /* the waiting thread is not running */
        }
    }
}

/* one slice of the DSP, on its thread, with the lock: C55_SLICE_US of its own time, the timer first.  Whoever wants the
 * lock gets it in the middle of the slice. */
static void c55_slice(void)
{
    uint32_t boots = c55s.boots;
    uint64_t end = c55s.insns + C55_SLICE_INSNS;

    c55_slice_gen++;
    if (c55s.slices % C55_REMAP_SLICES) {
        c55x_writes_changed(&c55);
    } else {
        c55_remap();
    }
    if (dsp_mmu.omap2) {
        n8_slice();
    } else if ((c55s.io[0x2800] & 1) && c55s.dsp_us >= c55s.next_timer_us) {
        c55x_set_irq(&c55, C55_TIMER_VEC, 1);
        c55s.next_timer_us += C55_TIMER_PERIOD_US;
    }
    if (c55_bb5) {
        b5_slice();
    } else if (!dsp_mmu.omap2) {
        c55_mcbsp_slice();
    }
    /* The ARM's loader writes code behind the core's back, and every message has the decoded code checked against memory
     * again.  Once in a while for the rest: at each slice it cost as much as the instructions. */
    if (!(c55s.slices % 100)) {
        c55x_code_changed();
    }
    c55s.polled = false;
    while (c55_part(end - c55s.insns) == C55X_OK && !c55s.polled && c55s.insns < end &&
           (c55s.posted || qatomic_read(&c55t.waiters))) {
        qemu_mutex_unlock(&c55t.lock);
        c55_let_others();
        qemu_mutex_lock(&c55t.lock);
        if (!c55s.running || c55s.halted || c55s.boots != boots) {
            return;                             /* held in reset or started again meanwhile */
        }
    }
    c55s.dsp_us += C55_SLICE_US;
    c55s.slices++;
}

static void n8_report(void)
{
    char d[200] = "";
    int o = 0;

    for (int ch = 0; ch < 4; ch++) {
        o += snprintf(d + o, sizeof(d) - o, " %d:%08x/%x/%x", ch, n8.dma.r[ch][N8D_CCR], n8.dma.r[ch][N8D_CSR],
                      n8.dma.w[ch].fr);
    }
    qemu_log("n800-c55x: %" PRIu64 " instructions, pc %06x%s, IER %04x %04x IFR %04x %04x ST1 %04x, taken: mailbox %u "
             "DMA %u %u tick %u wake %u; DMA L0 %x/%x L1 %x/%x, CCR/CSR/frame%s; L2 in %x mask %x busy %d%d; samples %"
             PRIu64 ", not zero %" PRIu64 ", dropped %" PRIu64 ", ring %u; DSP %" PRId64 " us, busy %" PRId64 " us\n",
             c55s.insns, c55.r.pc, c55.idle ? " (idle)" : "", c55.r.ier0, c55.r.ier1, c55.r.ifr0, c55.r.ifr1, c55.r.st1,
             c55.irq_taken[N8_VEC_MBOX], c55.irq_taken[N8_VEC_DMA_L0], c55.irq_taken[N8_VEC_DMA_L1],
             c55.irq_taken[N8_VEC_TICK], c55.irq_taken[N8_VEC_FIQ2] + c55.irq_taken[N8_VEC_IRQ2],
             n8.dma.status[0], n8.dma.enable[0], n8.dma.status[1], n8.dma.enable[1], d, n8.intc.in, n8.intc.mir,
             n8.intc.busy[0], n8.intc.busy[1], c55s.tx_frames, c55s.tx_nonzero, c55s.ring_drops, c55s.ring_n,
             c55s.dsp_us, c55s.busy_us);
}

static void c55_report(int64_t now)
{
    if (dsp_mmu.omap2 && now >= c55s.next_report) {
        c55s.next_report = now + 2000000;
        if (qemu_loglevel_mask(LOG_UNIMP)) {
            n8_report();
        }
    } else if (now >= c55s.next_report) {
        c55s.next_report = now + 2000000;
        qemu_log_mask(LOG_UNIMP, "n770-c55x: %" PRIu64 " instructions, pc %06x%s, %" PRIu64 " messages to the ARM, "
                      "%" PRIu64 " from it (line %d); vectors taken: timer %u, mailbox %u; IER %04x %04x IFR %04x "
                      "%04x ST1 %04x, DSP time %" PRId64 " us; McBSP1 %" PRIu64 " frames, %" PRIu64 " not zero, "
                      "%" PRIu64 " dropped, ring %u; DMA1 CCR %04x; %" PRIu64 " slices, %" PRId64 " us busy, %" PRIu64
                      " loops cut\n", c55s.insns, c55.r.pc, c55.idle ? " (idle)" : "",
                      c55s.msgs_to_arm, c55s.irqs_to_dsp, c55s.mbox_line, c55.irq_taken[C55_TIMER_VEC],
                      c55.irq_taken[c55_mbox_vec], c55.r.ier0, c55.r.ier1, c55.r.ifr0, c55.r.ifr1, c55.r.st1,
                      c55s.dsp_us, c55s.tx_frames, c55s.tx_nonzero, c55s.ring_drops, c55s.ring_n,
                      c55s.dma.r[1][DMA_CCR], c55s.slices, c55s.busy_us, c55.spins);
    }
}

/* The timer runs in DSP time, not QEMU's: a slice delayed by the host would otherwise make a tick due after far fewer
 * instructions than on the device, in the middle of DSP/BIOS's start.  Late slices are made up for, up to C55_CATCHUP;
 * a host too slow for the DSP makes its time run slower. */
static void *c55_thread(void *o)
{
    rcu_register_thread();
    qemu_mutex_lock(&c55t.lock);
    while (!qatomic_read(&c55t.quit)) {
        int64_t now = qemu_clock_get_us(QEMU_CLOCK_VIRTUAL);
        bool on = c55s.running && !c55s.halted, due = on && now - c55s.last_us >= C55_SLICE_US;

        if (due) {
            int64_t t = get_clock();
            c55s.last_us = MAX(c55s.last_us, now - C55_CATCHUP * C55_SLICE_US) + C55_SLICE_US;
            c55_slice();
            c55s.busy_us += (get_clock() - t) / 1000;
            c55_report(now);
        }
        if (!due || c55s.posted || qatomic_read(&c55t.waiters)) {
            qemu_mutex_unlock(&c55t.lock);
            if (!due) {
                g_usleep(on ? C55_SLICE_US / 2 : 1000);
            }
            c55_let_others();
            qemu_mutex_lock(&c55t.lock);
        }
    }
    qemu_mutex_unlock(&c55t.lock);
    rcu_unregister_thread();
    return NULL;
}

static void c55_exit(Notifier *n, void *data)
{
    qatomic_set(&c55t.quit, true);
    c55_lock();                                 /* ends a slice early */
    c55s.running = false;
    c55_unlock();
    qemu_thread_join(&c55t.thread);
}

/* under QEMU's lock: whether the ARM has released the DSP, and a program to start */
static void c55_tick(void *opaque)
{
    uint16_t rstct1 = address_space_lduw_le(&address_space_memory, 0xfffece10, MEMTXATTRS_UNSPECIFIED, NULL);
    bool released = rstct1 & 4;

    c55_lock();
    c55_remap();

    /* bit 2 of RSTCT1 stays set from the boot loader on, so the release that matters is not seen as an edge.  The
     * loader writes .hwi_vec (the vector) as one section among others, so a changed vector does not mean the program
     * is complete: it only arms a start, done when the ARM sends its first mailbox command (the gateway sends DSPCFG
     * after loading and releasing) [inferred from the run: a call into .text found zeros when started on the vector] */
    uint32_t vec = c55x_boot_stable(&c55s.watch, released ? c55_vector() : 0);
    if (released && vec && c55s.running && vec != c55s.boot_vec && !c55s.msgs_to_arm && !c55s.pending_vec) {
        qemu_log_mask(LOG_UNIMP, "n770-c55x: vector changed %06x -> %06x after %" PRIu64 " instructions, start on the "
                      "next mailbox command\n", c55s.boot_vec, vec, c55s.insns);
        c55s.running = false;
        c55s.pending_vec = vec;
    }
    if (released && vec && !c55s.running && !c55s.pending_vec) {
        c55s.boot_vec = vec;
        c55_boot(0);
    } else if (!released && c55s.running) {
        qemu_log_mask(LOG_UNIMP, "n770-c55x: DSP held in reset after %" PRIu64 " instructions\n", c55s.insns);
        c55s.running = false;
    }
    int64_t period = c55s.running && c55s.msgs_to_arm ? 1000 : C55_SLICE_US;
    c55_unlock();
    timer_mod(c55s.tick, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) + period);
}

static uint64_t c55_mbox_rd(hwaddr addr)
{
    switch (addr) {
    case 0x08: return c55s.d2a_data;
    case 0x0c:                                  /* reading the command empties DSP2ARM1 */
        if (c55_bridge && c55s.d2a_full) {
            qemu_log_mask(LOG_UNIMP, "n770-c55x: the ARM took %04x\n", c55s.d2a_cmd);
        }
        qatomic_set(&c55s.d2a_full, false);
        c55_arm_irq();
        return c55s.d2a_cmd;
    case 0x18:
        /* the driver polls this for about 1 ms before it gives up on the next command [V kernel __mbcmd_send: 1000
         * tries], less than a late slice: let the DSP take the last command now, outside its own time */
        if (c55s.a2d_full && c55s.running && !c55s.halted) {
            c55_remap();
            c55_part(2000);
        }
        return c55s.a2d_full;
    case 0x1c: return c55s.d2a_full;
    default: return 0;
    }
}

static uint64_t c55_mbox_read(hwaddr addr)
{
    c55_lock();
    uint64_t v = c55_mbox_rd(addr);
    c55_unlock();
    return v;
}

static void c55_mbox_write(hwaddr addr, uint64_t val)
{
    c55_lock();
    if (addr == 0) {
        c55s.a2d_data = val;
    } else if (addr == 4) {
        c55s.a2d_cmd = val;
        if (c55s.pending_vec && !c55s.running) {
            c55_remap();
            c55s.boot_vec = c55_vector();
            c55s.pending_vec = 0;
            c55_boot(0);
        }
        /* DSPCFG to a DSP that already answered or stopped: the loader reset it and loaded the same program again,
         * which the poll of the reset bit can miss */
        if (!c55_bridge && c55s.running && (val >> 8 & 0x7f) == MB_DSPCFG && (c55s.msgs_to_arm || c55s.halted)) {
            c55_remap();
            c55s.boot_vec = c55_vector();
            c55_boot(0);
        }
        /* N770_C55X_SNAPNOW=FILE: create FILE.now while the phone runs, and FILE gets memory and state */
        const char *now = getenv("N770_C55X_SNAPNOW");
        if (now && c55s.running) {
            g_autofree char *req = g_strconcat(now, ".now", NULL);
            if (!unlink(req)) {
                c55_snapshot(now, true);
            }
        }
        /* N770_C55X_SNAPMSG=N:FILE: the running DSP, just before the ARM's Nth message; cHH[/K]:FILE: before its
         * Kth command HH (hex, without the sequence bit), e.g. c62:FILE = the first TADD; four digits: with the task
         * number, c3005; a + before the colon: again before every later message until the DSP stops, so that the file
         * ends as the last state before the trouble */
        const char *sm = getenv("N770_C55X_SNAPMSG"), *smf = sm ? strchr(sm, ':') : NULL;
        if (smf && c55s.running && !c55s.halted) {
            static unsigned seen;
            static bool rolling;
            char *e = NULL;
            bool hit = *sm != 'c' && c55s.irqs_to_dsp + 1 == strtoull(sm, NULL, 0);

            if (*sm == 'c') {
                uint32_t want = strtoul(sm + 1, &e, 16);
                if (want == (want > 0xff ? val & 0x7fff : val >> 8 & 0x7f)) {
                    hit = ++seen == (*e == '/' ? strtoul(e + 1, NULL, 0) : 1);
                }
            }
            if (hit || rolling) {
                c55_snapshot(smf + 1, true);
                rolling = smf[-1] == '+';
            }
        }
        c55x_code_changed();                    /* a module was loaded: the ARM tells the DSP with a message */
        c55s.a2d_full = true;
        c55s.irqs_to_dsp++;
        qemu_log_mask(LOG_UNIMP, "n770-c55x: ARM to DSP %04x %04x%s (7f00: %04x %04x, rstct1 %04x)\n",
                      (unsigned)val, c55s.a2d_data, c55s.running ? "" : " (DSP not running)", dsp_rd(0x7f00),
                      dsp_rd(0x7f02), address_space_lduw_le(&address_space_memory, 0xfffece10,
                                                            MEMTXATTRS_UNSPECIFIED, NULL));
        c55s.mbox_line = true;
        c55s.mbox_taken = c55.irq_taken[c55_mbox_vec];
    }
    c55_unlock();
}

/* RM_RSTCTRL_DSP, under QEMU's lock: bit 0 holds the DSP's core.  The kernel has loaded the program and written the
 * vector at FFFF00h when it releases it [V run]. */
void n770_dsp_rstctrl(uint32_t val)
{
    bool held = val & 1;

    if (!c55_mode) {
        return;
    }
    c55_lock();
    qemu_log_mask(LOG_UNIMP, "n800-c55x: RM_RSTCTRL_DSP %x\n", val);
    if (held) {
        c55s.running = false;
        n8.fifo[0].n = n8.fifo[1].n = 0;
        c55_arm_irq();
    } else if (n8_held) {
        c55_remap();
        c55_boot(0);
    }
    n8_held = held;
    c55_unlock();
}

/*
 * DSP/BIOS Bridge, under QEMU's lock.  EHWAOMAP.pdd's board start [V 6630 0x50242C98]: a branch to the program's entry at
 * DSP byte 10000h, DSP_RST cleared and set, FFFFh in the shared memory's sync word, DSP_EN cleared and set; then it waits
 * for the program to clear the word.  It has set boot mode 5 before that [V 0x50242A1C]: run from 10000h.  Its idle
 * mode, 2 [V 0x502425E0], runs nothing of the phone's.  While it loads the program it also sets DSP_EN for each access to
 * DARAM [V 0x5024240C] [V run: 51 times]: the program is there only when 10000h holds the branch (B P24, 6Ah).
 */
#define BRIDGE_BOOT_SARAM   5
#define BRIDGE_BOOT_ADR     0x10000
#define BRIDGE_BRANCH       0x6a

/* the driver's own idle loop, a branch to itself, while it loads the program [V 0x5024240C] */
static bool b5_parked(void)
{
    return c55_pfetch(NULL, BRIDGE_BOOT_ADR + 1) == (BRIDGE_BOOT_ADR >> 16) &&
           !c55_pfetch(NULL, BRIDGE_BOOT_ADR + 2) && !c55_pfetch(NULL, BRIDGE_BOOT_ADR + 3);
}

void n770_dsp_control(uint16_t rstct1, uint16_t boot_config)
{
    bool run = (rstct1 & 6) == 6 && boot_config == BRIDGE_BOOT_SARAM;   /* DSP_EN, DSP_RST */

    if (!c55_bridge) {
        return;
    }
    c55_lock();
    c55_remap();
    run = run && c55_pfetch(NULL, BRIDGE_BOOT_ADR) == BRIDGE_BRANCH && !b5_parked();
    if (run != c55s.running) {
        qemu_log_mask(LOG_UNIMP, "n770-c55x: bridge: RSTCT1 %x, boot mode %x: %s after %" PRIu64 " instructions\n",
                      rstct1, boot_config, run ? "start" : "stop", c55s.insns);
    }
    if (run && !c55s.running) {
        c55_boot(BRIDGE_BOOT_ADR);
    } else if (!run) {
        c55s.running = false;
        c55s.a2d_full = c55s.d2a_full = c55s.mbox_line = false;
        c55_arm_irq();
    }
    c55_unlock();
}

static void c55_init(void)
{
    qemu_mutex_init(&c55t.lock);
    c55t.bh = qemu_bh_new(c55_bh, NULL);
    c55t.exit.notify = c55_exit;
    qemu_add_exit_notifier(&c55t.exit);
    qemu_thread_create(&c55t.thread, "n770-c55x", c55_thread, NULL, QEMU_THREAD_JOINABLE);
    if (!dsp_mmu.omap2 && !c55_bridge) {        /* the others' reset has a call: n770_dsp_rstctrl, n770_dsp_control */
        c55s.tick = timer_new_us(QEMU_CLOCK_VIRTUAL, c55_tick, NULL);
        timer_mod(c55s.tick, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) + 1000);
    }
}

/* 0xFFFCF000: ARM2DSP1 data, command; DSP2ARM1 the same; DSP2ARM2 the same; then the three "full" flags */
static uint64_t dsp_mbox_read(void *opaque, hwaddr addr, unsigned size)
{
    if (c55_mode) {
        return c55_mbox_read(addr);
    }
    switch (addr) {
    case 0x08:
        return mb.d2a_data;
    case 0x0c:                                  /* reading the command empties the mailbox */
        if (mb.full) {
            mb.full = false;
            qemu_set_irq(mb.irq, 0);
            if (!g_queue_is_empty(&mb.out)) {
                timer_mod(mb.timer, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) + 30);
            }
        }
        return mb.d2a_cmd;
    case 0x1c:
        return mb.full;
    default:
        return 0;                               /* the ARM's commands are taken at once */
    }
}

static void dsp_mbox_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    if (c55_mode) {
        c55_mbox_write(addr, val);
        return;
    }
    if (addr == 0) {
        mb.a2d_data = val;
    } else if (addr == 4) {
        dsp_command(val, mb.a2d_data);
    }
}

static const MemoryRegionOps dsp_mbox_ops = {
    .read = dsp_mbox_read,
    .write = dsp_mbox_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 2, .max_access_size = 2 },
};

/*
 * The OMAP2420's at 0x48094000: six mailboxes of 32-bit messages, command << 16 | data; 0 = ARM to DSP, 1 = DSP to ARM.
 * Messages at 0x40, full flags at 0x80, counts at 0xC0; the ARM's interrupt status and enable at 0x100, 0x104: bit 2n =
 * mailbox n has a message, 2n + 1 = it has room [V kernel mailbox driver].
 */
static struct {
    uint32_t enable, status;
} mb2;

static uint32_t dsp_mbox2_level(void)           /* the C55x core: "has a message"; dsp_mbox2_irq adds the room bit */
{
    return n8.fifo[1].n != 0;
}

static uint32_t dsp_mbox2_room(void)
{
    return c55_mode && n8.fifo[0].n == N8_FIFO ? 0 : 2;
}

static uint32_t n8_arm_take(void)
{
    c55_lock();
    uint32_t v = n8_pop(1);
    n8_mbox_eval(false);
    c55_arm_irq();
    c55_unlock();
    return v;
}

static void n8_arm_send(uint32_t v)
{
    c55_lock();
    c55_remap();
    c55x_code_changed();                        /* a module was loaded: the ARM tells the DSP with a message */
    n8_push(0, v);
    c55s.irqs_to_dsp++;
    n8_log_message(c55s.running ? "ARM to DSP" : "ARM to DSP (not running)", v >> 16, v);
    n8_mbox_eval(false);
    c55_arm_irq();
    c55_unlock();
}

static uint32_t n8_arm_full(void)
{
    c55_lock();
    if (n8.fifo[0].n == N8_FIFO && c55s.running && !c55s.halted) {      /* as c55_mbox_rd's 0x18 */
        c55_remap();
        c55_part(2000);
    }
    uint32_t full = n8.fifo[0].n == N8_FIFO;
    c55_unlock();
    return full;
}

static void dsp_mbox2_irq(void *opaque, int n, int level)
{
    mb2.status = deposit32(mb2.status, 2, 1, level);
    qemu_set_irq(opaque, !!((mb2.status | dsp_mbox2_room()) & mb2.enable));
}

static uint64_t dsp_mbox2_read(void *opaque, hwaddr addr, unsigned size)
{
    switch (addr) {
    case 0x00: return 0x10;                     /* revision [inferred] */
    case 0x14: return 1;                        /* reset done */
    case 0x44: {
        if (c55_mode) {
            return n8_arm_take();
        }
        uint32_t v = mb.d2a_data;

        return v | (uint32_t)dsp_mbox_read(NULL, 0x0c, 2) << 16;
    }
    case 0x80: return c55_mode ? n8_arm_full() : 0;
    case 0xc0: return c55_mode ? n8.fifo[0].n : 0;
    case 0xc4: return c55_mode ? n8.fifo[1].n : mb.full;
    case 0x100: return mb2.status | dsp_mbox2_room();   /* the stand-in takes a command at once: always room */
    case 0x104: return mb2.enable;
    default: return 0;
    }
}

static void dsp_mbox2_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    switch (addr) {
    case 0x40:
        if (c55_mode) {
            n8_arm_send(val);
        } else {
            dsp_command(val >> 16, val);
        }
        break;
    case 0x100:                                 /* the new-message bit stays while there is one */
        break;
    case 0x104:
        mb2.enable = val;
        dsp_mbox2_irq(opaque, 0, c55_mode ? dsp_mbox2_level() : mb.full);
        break;
    }
}

static const MemoryRegionOps dsp_mbox2_ops = {
    .read = dsp_mbox2_read,
    .write = dsp_mbox2_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

void n770_dsp_reset(void)
{
    g_queue_clear_full(&mb.out, g_free);
    timer_del(mb.timer);
    mb.full = false;
    for (int i = 0; i < DSP_TASKS; i++) {
        task_drop(i);
    }
    c55_lock();
    memset(dsp_mmu.tlb, 0, sizeof(dsp_mmu.tlb));
    dsp_mmu.lock = dsp_mmu.cntl = 0;
    dsp_fault.st = dsp_fault.waiting = 0;
    if (dsp_mmu.omap2) {
        c55s.running = false;
        n8.fifo[0].n = n8.fifo[1].n = 0;
        n8_held = true;
    }
    if (c55_bridge) {
        c55s.running = false;
        c55s.a2d_full = c55s.d2a_full = c55s.mbox_line = false;
    }
    c55_unlock();
    mb2.enable = mb2.status = 0;
}

void n770_dsp_init(MemoryRegion *sys, qemu_irq irq, const char *audiodev, bool omap2)
{
    static MemoryRegion ram, mbox, mmu;
    Error *err = NULL;

    dsp_audio = audiodev ? audio_be_by_name(audiodev, &err) : audio_get_default_audio_be(&err);
    if (!dsp_audio) {
        warn_report_err(err);                   /* no sound; the samples are dropped as fast as they come */
    }
    dsp_mmu.omap2 = omap2;
    dsp_arm_base = omap2 ? 0x58000000 : 0xe0000000;
    mb.irq = omap2 ? qemu_allocate_irq(dsp_mbox2_irq, irq, 0) : irq;
    mb.timer = timer_new_us(QEMU_CLOCK_VIRTUAL, dsp_deliver, NULL);
    g_queue_init(&mb.out);
    memory_region_init_ram(&ram, NULL, "nokia770.dspram", DSP_INTERNAL, &error_fatal);
    memory_region_add_subregion_overlap(sys, dsp_arm_base, &ram, 15);
    if (omap2) {
        memory_region_init_io(&mbox, NULL, &dsp_mbox2_ops, irq, "nokian800.mailbox", 0x200);
        memory_region_add_subregion_overlap(sys, 0x48094000, &mbox, 20);
        memory_region_init_io(&mmu, NULL, &dsp_mmu2_ops, NULL, "nokian800.dspmmu", 0x100);
        memory_region_add_subregion_overlap(sys, 0x5a000000, &mmu, 20);
        if (c55_mode) {
            c55_init();
        }
        return;
    }
    if (c55_mode) {
        c55_init();
    }
    memory_region_init_io(&mbox, NULL, &dsp_mbox_ops, NULL, "nokia770.mailbox", 0x24);
    memory_region_add_subregion_overlap(sys, 0xfffcf000, &mbox, 20);
    memory_region_init_io(&mmu, NULL, &dsp_mmu_ops, NULL, "nokia770.dspmmu", 0x54);
    memory_region_add_subregion_overlap(sys, 0xfffed200, &mmu, 20);
}

void n770_dsp_init_bridge(MemoryRegion *sys, qemu_irq irq, qemu_irq mmu_irq, const char *audiodev, bool bb5)
{
    dsp_fault.irq = mmu_irq;
    c55_bridge = true;
    c55_bb5 = bb5;
    n770_dsp_select("c55x");
    n770_dsp_init(sys, irq, audiodev, false);
}
