/*
 * Nokia 770 (SU-18): the DSP side of Nokia's DSP Gateway (H-su18-dsp).
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * QEMU has no TMS320C55x. The ARM side is complete and unmodified: dsp_dld loads avs_kernel.out (DSP_IMAGES) into the
 * DSP's memory, programs its MMU and starts it. This file then answers on the mailbox as that program would: the
 * gateway protocol (configuration, task descriptions, buffers), and the tasks with sound (pcm0, pcm1, pcm2) and
 * without a visible result (audiopp, avsync). The task descriptions are the firmware's own, read from the memory the
 * loader filled. Tasks that decode (mp3dec, aacdec, mpeg4dec, ...) are refused, as a DSP out of memory does.
 *
 * Evidence: [V kernel] = vmlinux's omapdsp driver, [V image] = avs_kernel.out's sections and symbols, [V esd], [V gst]
 * = libesd.so.0.2.35, libgstdspaudio.so.0.0.0.
 */
#include "qemu/osdep.h"
#include "qemu/audio.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "system/address-spaces.h"
#include "hw/core/irq.h"
#include "nokia770.h"

/* ---- the DSP's memory: byte addresses in its 16 MB space ------------------------------------------- */

#define DSP_ARM_BASE    0xe0000000              /* its internal memory as the ARM sees it */
#define DSP_INTERNAL    0x28000                 /* DARAM 64 KB, SARAM 96 KB */
#define DSP_TLB         32

static struct {
    uint16_t lock, cam_h, cam_l, ram_h, ram_l, rd_cam_h, rd_cam_l, rd_ram_h, rd_ram_l, cntl;
    struct {
        uint16_t cam_h, cam_l, ram_h, ram_l;
    } tlb[DSP_TLB];
} dsp_mmu;

#define DSP_CAM_VALID   4
#define DSP_CAM_KEEP    8

static const uint32_t DSP_PAGE[4] = { 0x100000, 0x10000, 0x1000, 0x400 };

static uint32_t dsp_cam_va(uint16_t h, uint16_t l)
{
    return (uint32_t)(h & 3) << 22 | (uint32_t)(l & 0xfff0) << 6;
}

static hwaddr dsp_phys(uint32_t a)
{
    if (a < DSP_INTERNAL) {
        return DSP_ARM_BASE + a;
    }
    for (int i = 0; i < DSP_TLB; i++) {
        uint16_t l = dsp_mmu.tlb[i].cam_l;
        uint32_t size = DSP_PAGE[l & 3];

        if ((l & DSP_CAM_VALID) && (a & ~(size - 1)) == dsp_cam_va(dsp_mmu.tlb[i].cam_h, l)) {
            return ((hwaddr)dsp_mmu.tlb[i].ram_h << 16 | (dsp_mmu.tlb[i].ram_l & 0xfc00)) + (a & (size - 1));
        }
    }
    qemu_log_mask(LOG_GUEST_ERROR, "n770-dsp: nothing mapped at %06x\n", a);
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

static uint64_t dsp_mmu_read(void *opaque, hwaddr addr, unsigned size)
{
    switch (addr) {
    case 0x08: return dsp_mmu.cntl;
    case 0x24: return dsp_mmu.lock;
    case 0x2c: return dsp_mmu.cam_h;
    case 0x30: return dsp_mmu.cam_l;
    case 0x34: return dsp_mmu.ram_h;
    case 0x38: return dsp_mmu.ram_l;
    case 0x44: return dsp_mmu.rd_cam_h;
    case 0x48: return dsp_mmu.rd_cam_l;
    case 0x4c: return dsp_mmu.rd_ram_h;
    case 0x50: return dsp_mmu.rd_ram_l;
    default:   return 0;                        /* no fault, the walker is idle */
    }
}

static void dsp_mmu_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    int victim = (dsp_mmu.lock >> 4) & (DSP_TLB - 1);

    switch (addr) {
    case 0x08: dsp_mmu.cntl = val; break;
    case 0x24: dsp_mmu.lock = val; break;
    case 0x2c: dsp_mmu.cam_h = val; break;
    case 0x30: dsp_mmu.cam_l = val; break;
    case 0x34: dsp_mmu.ram_h = val; break;
    case 0x38: dsp_mmu.ram_l = val; break;
    case 0x28:                                  /* LD_TLB: bit 0 loads the victim, bit 1 reads it back [V kernel] */
        if (val & 1) {
            dsp_mmu.tlb[victim].cam_h = dsp_mmu.cam_h;
            dsp_mmu.tlb[victim].cam_l = dsp_mmu.cam_l | DSP_CAM_VALID;
            dsp_mmu.tlb[victim].ram_h = dsp_mmu.ram_h;
            dsp_mmu.tlb[victim].ram_l = dsp_mmu.ram_l;
        }
        if (val & 2) {
            dsp_mmu.rd_cam_h = dsp_mmu.tlb[victim].cam_h;
            dsp_mmu.rd_cam_l = dsp_mmu.tlb[victim].cam_l;
            dsp_mmu.rd_ram_h = dsp_mmu.tlb[victim].ram_h;
            dsp_mmu.rd_ram_l = dsp_mmu.tlb[victim].ram_l;
        }
        break;
    case 0x3c:                                  /* GFLUSH: all but the preserved */
        for (int i = 0; i < DSP_TLB; i++) {
            if (!(dsp_mmu.tlb[i].cam_l & DSP_CAM_KEEP)) {
                dsp_mmu.tlb[i].cam_l = 0;
            }
        }
        break;
    case 0x40:                                  /* FLUSH_ENTRY: the one CAM_H and CAM_L name */
        for (int i = 0; i < DSP_TLB; i++) {
            if (dsp_cam_va(dsp_mmu.tlb[i].cam_h, dsp_mmu.tlb[i].cam_l) ==
                dsp_cam_va(dsp_mmu.cam_h, dsp_mmu.cam_l)) {
                dsp_mmu.tlb[i].cam_l = 0;
            }
        }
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

/* the shared structures of avs_kernel.out, byte addresses, the same in both programs below [V image: symbols] */
#define IMG_IPBUF       0x200000                /* __ipbuf_body: IPB_N buffers of a 6-word header and IPB_WORDS */
#define IMG_IPBUF_SYS_DA 0xfffd10               /* _ipbuf_sys_da: DSP to ARM */
#define IMG_IPBUF_SYS_AD 0xfffd50               /* _ipbuf_sys_ad: ARM to DSP */
#define IMG_MBSEQ       0xfffd08                /* _mbseq: {ARM to DSP, DSP to ARM} command counts */
#define IMG_DBGBUF      0x2040c0
#define IMG_DBGBUF_WORDS 0x800
#define IPB_N           16
#define IPB_WORDS       512
#define IPB_KEEP        8                       /* buffers the DSP side holds [inferred] */

/* what differs between the DSP programs of the firmware versions [V images: symbols] */
typedef struct {
    const char *what;
    uint32_t mem_sync[3];                       /* DARAM_seq, SARAM_seq, SDRAM_seq */
    uint32_t task[4];                           /* struct dsptask of the built-in tasks, in their order; 0 = none */
} DspImage;

static const DspImage DSP_IMAGES[] = {
    { "3.2006.49-2", { 0xf8f2, 0x1df64, 0xfffd00 },
      { 0x115904, 0x115928, 0x115970 } },                   /* _pcm0_, _pcm1_, _audiopp_dsptask */
    { "3.2005.51-13", { 0xfaaa, 0x1e8e4, 0xfffd00 },
      { 0x103324, 0x103348, 0x10336c, 0x103390 } },         /* _pcm0_, _pcm1_, _avsync_task_, _audiopp_socket_node */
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
    t->pcm = g_str_equal(t->name, "pcm0") || g_str_equal(t->name, "pcm1") || g_str_equal(t->name, "pcm2");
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

/* the first two built-in tasks are pcm0 and pcm1 in every program */
static bool dsp_is_image(const DspImage *img)
{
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
    dsp_wr(IMG_MBSEQ, 0);
    dsp_wr(IMG_MBSEQ + 2, 0);
    dsp_image = NULL;
    for (unsigned k = 0; k < ARRAY_SIZE(DSP_IMAGES) && !dsp_image; k++) {
        if (dsp_is_image(&DSP_IMAGES[k])) {
            dsp_image = &DSP_IMAGES[k];
        }
    }
    if (!dsp_image) {
        warn_report_once("nokia770: the DSP program is none of those the stand-in knows (DSP_IMAGES)");
        return;                                 /* no answer: the loader reports a configuration error */
    }
    for (dsp_builtin = 0; dsp_builtin < 4 && dsp_image->task[dsp_builtin]; dsp_builtin++) {
        task_load(dsp_builtin, dsp_image->task[dsp_builtin]);
    }
    c[1] = dsp_builtin;
    /* the configuration [V kernel mbx1_dspcfg]: it goes into ipbuf_sys_da before its address is sent */
    dsp_hi_lo(&c[4], IMG_IPBUF);
    dsp_hi_lo(&c[8], IMG_IPBUF_SYS_AD);
    dsp_hi_lo(&c[10], IMG_MBSEQ);
    dsp_hi_lo(&c[12], IMG_DBGBUF);
    c[14] = IMG_DBGBUF_WORDS;
    c[15] = 128;                                /* words a line [inferred: any up to the size] */
    for (int i = 0; i < 3; i++) {
        dsp_hi_lo(&c[16 + 2 * i], dsp_image->mem_sync[i]);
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

void n770_dsp_reset(void)
{
    g_queue_clear_full(&mb.out, g_free);
    timer_del(mb.timer);
    mb.full = false;
    for (int i = 0; i < DSP_TASKS; i++) {
        task_drop(i);
    }
    memset(&dsp_mmu, 0, sizeof(dsp_mmu));
}

void n770_dsp_init(MemoryRegion *sys, qemu_irq irq, const char *audiodev)
{
    static MemoryRegion ram, mbox, mmu;
    Error *err = NULL;

    dsp_audio = audiodev ? audio_be_by_name(audiodev, &err) : audio_get_default_audio_be(&err);
    if (!dsp_audio) {
        warn_report_err(err);                   /* no sound; the samples are dropped as fast as they come */
    }
    mb.irq = irq;
    mb.timer = timer_new_us(QEMU_CLOCK_VIRTUAL, dsp_deliver, NULL);
    g_queue_init(&mb.out);
    memory_region_init_ram(&ram, NULL, "nokia770.dspram", DSP_INTERNAL, &error_fatal);
    memory_region_add_subregion_overlap(sys, DSP_ARM_BASE, &ram, 15);
    memory_region_init_io(&mbox, NULL, &dsp_mbox_ops, NULL, "nokia770.mailbox", 0x24);
    memory_region_add_subregion_overlap(sys, 0xfffcf000, &mbox, 20);
    memory_region_init_io(&mmu, NULL, &dsp_mmu_ops, NULL, "nokia770.dspmmu", 0x54);
    memory_region_add_subregion_overlap(sys, 0xfffed200, &mmu, 20);
}
