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
#include "qapi/error.h"
#include "system/address-spaces.h"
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
    if (!dsp_probing) {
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

static uint64_t dsp_mmu_read(void *opaque, hwaddr addr, unsigned size)
{
    switch (addr) {
    case 0x08: return dsp_mmu.cntl;
    case 0x24: return dsp_mmu.lock;
    case 0x2c: return dsp_mmu.cam >> 16;
    case 0x30: return dsp_mmu.cam & 0xffff;
    case 0x34: return dsp_mmu.ram >> 16;
    case 0x38: return dsp_mmu.ram & 0xffff;
    case 0x44: return dsp_mmu.rd_cam >> 16;
    case 0x48: return dsp_mmu.rd_cam & 0xffff;
    case 0x4c: return dsp_mmu.rd_ram >> 16;
    case 0x50: return dsp_mmu.rd_ram & 0xffff;
    default:   return 0;                        /* no fault, the walker is idle */
    }
}

static void dsp_mmu_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    switch (addr) {
    case 0x08: dsp_mmu.cntl = val; break;
    case 0x24: dsp_mmu.lock = val; break;
    case 0x2c: dsp_mmu.cam = deposit32(dsp_mmu.cam, 16, 16, val); break;
    case 0x30: dsp_mmu.cam = deposit32(dsp_mmu.cam, 0, 16, val); break;
    case 0x34: dsp_mmu.ram = deposit32(dsp_mmu.ram, 16, 16, val); break;
    case 0x38: dsp_mmu.ram = deposit32(dsp_mmu.ram, 0, 16, val); break;
    case 0x28: dsp_mmu_load(val); break;
    case 0x3c: dsp_mmu_flush(false); break;
    case 0x40: dsp_mmu_flush(true); break;
    }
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

/* 0xFFFCF000: ARM2DSP1 data, command; DSP2ARM1 the same; DSP2ARM2 the same; then the three "full" flags */
static uint64_t dsp_mbox_read(void *opaque, hwaddr addr, unsigned size)
{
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

static void dsp_mbox2_irq(void *opaque, int n, int level)
{
    mb2.status = deposit32(mb2.status, 2, 1, level);
    qemu_set_irq(opaque, !!((mb2.status | 2) & mb2.enable));
}

static uint64_t dsp_mbox2_read(void *opaque, hwaddr addr, unsigned size)
{
    switch (addr) {
    case 0x00: return 0x10;                     /* revision [inferred] */
    case 0x14: return 1;                        /* reset done */
    case 0x44: {
        uint32_t v = mb.d2a_data;

        return v | (uint32_t)dsp_mbox_read(NULL, 0x0c, 2) << 16;
    }
    case 0xc4: return mb.full;
    case 0x100: return mb2.status | 2;          /* the ARM's commands are taken at once: always room */
    case 0x104: return mb2.enable;
    default: return 0;
    }
}

static void dsp_mbox2_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    switch (addr) {
    case 0x40:
        dsp_command(val >> 16, val);
        break;
    case 0x100:                                 /* the new-message bit stays while there is one */
        break;
    case 0x104:
        mb2.enable = val;
        dsp_mbox2_irq(opaque, 0, mb.full);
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
    memset(dsp_mmu.tlb, 0, sizeof(dsp_mmu.tlb));
    dsp_mmu.lock = dsp_mmu.cntl = 0;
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
        return;
    }
    memory_region_init_io(&mbox, NULL, &dsp_mbox_ops, NULL, "nokia770.mailbox", 0x24);
    memory_region_add_subregion_overlap(sys, 0xfffcf000, &mbox, 20);
    memory_region_init_io(&mmu, NULL, &dsp_mmu_ops, NULL, "nokia770.dspmmu", 0x54);
    memory_region_add_subregion_overlap(sys, 0xfffed200, &mmu, 20);
}
