/*
 * N-Gage (EKA1) boards, nos=real: a stand-in for the DCT4 DSP behind the real NOS's MCU-DSP interface (MDI,
 * CORESW\CL\PN\MDI\Mdi.c), H-nos-dsp. Layout from the 6600 NOS [V: channel descriptor 0x52ACB7D0, MDI code
 * 0x5298E600-0x5298F940, MDI_RCV task 0x528a0368]:
 *   API RAM 0x0C100000 (MCU view; RAM here, 4 KB):
 *     +0x000  M2D mailbox (MCU to DSP), 0xFA 16-bit words; +0x3E8 its write index (MCU), +0x3EA read index (DSP)
 *     +0x1F4  D2M mailbox (DSP to MCU), 0xFA words;        +0x3EC its write index (DSP), +0x3EE read index (MCU)
 *     +0xFE0  30 byte semaphores shared with the DSP (0x5298f3f8 / 0x5298f434)
 *   0x0C110000  doorbell: the MCU clears bit 0 to interrupt the DSP (0x5298f0f4: &= 0xFFFE); the stand-in sets it
 *               back once it has taken the mailbox [I]
 *   DSP to MCU: CTSI status 1 bit 10 (0x400, the NOS's row 0x405: data in D2M, wakes MDI_RCV through 0x5298eb98)
 *               and bit 9 (0x200, row 0x406, 0x5298ebb8) [V rows; I which event the DSP raises when]
 *   0x0C14B004  DSP control: the NOS writes 0x500 after loading the DSP code (0x5289d624) = the DSP starts [I]
 * Messages are phonet frames, two bytes per 16-bit word, the first in the high half (the DSP's order; the MCU's
 * copy 0x5298f174 swaps them) [V: the NOS read a length of 0x700 for bytes 00 07 packed low-first]: media, receiver device, sender device, resource,
 * length (big-endian, bytes from the receiver object on), receiver object, sender object, payload; the DSP is
 * device 0x7C [V: the MTC server's start-up supervision waits for that device (list 0x52AC53B0) and the router
 * 0x52898fdc marks a device present when a frame from it arrives].
 * Replies come from a table (dsp=FILE, default the board's): "boot FRAME" lines are sent when the DSP starts;
 * "on PREFIX : FRAME [; FRAME...]" answers M2D frames that start with PREFIX ("..": any byte). FRAME/PREFIX are hex
 * bytes from the receiver device on, without the length: RECV SEND RES OBJR OBJS PAYLOAD...; in a reply "TT" is
 * replaced by the request's first payload byte (the transaction id). Every frame both ways is logged as "ngage-dsp:".
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "system/memory.h"
#include "system/reset.h"
#include "ngage_dsp.h"
#include "ngage_keys.h"

#define DSP_API_BASE    0x0c100000
#define DSP_API_SIZE    0x1000
#define DSP_DOORBELL    0x0c110000
#define DSP_MBX_WORDS   0xfa
#define DSP_M2D         0x000
#define DSP_D2M         0x1f4
#define DSP_M2D_WIDX    0x3e8
#define DSP_M2D_RIDX    0x3ea
#define DSP_D2M_WIDX    0x3ec
#define DSP_D2M_RIDX    0x3ee
#define DSP_CTSI_DATA   0x0400
#define DSP_CTSI_ACK    0x0200
#define DSP_DEV         0x7c
#define DSP_DELAY_NS    (100 * 1000)        /* answer 100 us after the doorbell (virtual time) */
#define DSP_MAX_FRAME   (DSP_MBX_WORDS * 2)

typedef struct {
    GByteArray *b;                          /* RECV SEND RES OBJR OBJS PAYLOAD (no media, no length) */
    int tt;                                 /* index of a "TT" byte (the request's transaction id), -1 = none */
} DspFrame;

typedef struct {
    GByteArray *frame;
    GByteArray *mask;                       /* 0xFF = byte must equal, 0 = any */
    GPtrArray *replies;                     /* DspFrame */
} DspRule;

static struct {
    MemoryRegion ram, bell, idx;
    uint8_t *api;
    uint16_t bell_val;
    bool started;
    QEMUTimer *t;
    QEMUTimer *poll;                        /* the DSP's look at M2D (after an index write) */
    GPtrArray *boot;                        /* DspFrame frames sent when the DSP starts */
    GPtrArray *rules;                       /* DspRule */
    GQueue out;                             /* GByteArray frames waiting to go out (whole phonet frames) */
} dsp;

static uint16_t api16(unsigned off)
{
    return lduw_le_p(dsp.api + off);
}

static void api16_set(unsigned off, uint16_t v)
{
    stw_le_p(dsp.api + off, v);
}

static void dsp_log_frame(const char *dir, const uint8_t *f, unsigned n)
{
    g_autoptr(GString) s = g_string_new(NULL);

    for (unsigned i = 0; i < n; i++) {
        g_string_append_printf(s, "%s%02x", i ? " " : "", f[i]);
    }
    qemu_log_mask(LOG_UNIMP, "ngage-dsp: %s %s\n", dir, s->str);
}

/* a whole phonet frame (media .. payload) from a table frame; tid = the request's transaction id */
static GByteArray *dsp_frame(const DspFrame *df, uint8_t tid)
{
    const GByteArray *t = df->b;
    GByteArray *f = g_byte_array_new();
    uint8_t hdr[6] = { 0, t->data[0], t->data[1], t->data[2], 0, 0 };
    unsigned len = t->len - 3;              /* from the receiver object on */

    hdr[4] = len >> 8;
    hdr[5] = len;
    g_byte_array_append(f, hdr, sizeof(hdr));
    g_byte_array_append(f, t->data + 3, t->len - 3);
    if (df->tt >= 3) {
        f->data[df->tt + 3] = tid;          /* table index i -> frame index i + 3 (media and length added) */
    }
    return f;
}

static void dsp_frame_free(gpointer p)
{
    DspFrame *df = p;

    g_byte_array_unref(df->b);
    g_free(df);
}

static void dsp_send_now(void)
{
    /*
     * The MCU enables the D2M interrupt once its MDI channel is set up (it zeroes the indexes after the DSP was
     * started): frames wait until then [I, the order in the 6600's start-up]
     */
    if (!(ngage_ctsi_enabled(0) & DSP_CTSI_DATA)) {
        return;
    }
    while (!g_queue_is_empty(&dsp.out)) {
        GByteArray *f = g_queue_peek_head(&dsp.out);
        unsigned words = (f->len + 1) / 2;
        unsigned w = api16(DSP_D2M_WIDX), r = api16(DSP_D2M_RIDX);
        unsigned room = (r + DSP_MBX_WORDS - w - 1) % DSP_MBX_WORDS;

        if (w >= DSP_MBX_WORDS || r >= DSP_MBX_WORDS) {
            qemu_log_mask(LOG_GUEST_ERROR, "ngage-dsp: D2M indexes out of range (w %u r %u)\n", w, r);
            return;
        }
        if (words > room) {
            return;                         /* sent when the MCU has read the mailbox (next doorbell) */
        }
        for (unsigned i = 0; i < words; i++) {
            uint8_t lo = f->data[2 * i], hi = 2 * i + 1 < f->len ? f->data[2 * i + 1] : 0;

            api16_set(DSP_D2M + ((w + i) % DSP_MBX_WORDS) * 2, lo << 8 | hi);
        }
        api16_set(DSP_D2M_WIDX, (w + words) % DSP_MBX_WORDS);
        dsp_log_frame("D2M", f->data, f->len);
        g_queue_pop_head(&dsp.out);
        g_byte_array_unref(f);
    }
    ngage_ctsi_raise(DSP_CTSI_DATA);
}

static void dsp_timer(void *opaque)
{
    dsp_send_now();
}

/*
 * The DSP looks at the M2D mailbox in its own loop: the NOS writes frames and their write index without ringing the
 * doorbell (that is for the command words at +0x3F0/+0x3F4, 0x5298f0f4) [V: M2D write index 6, read index 0, no
 * doorbell write]. The stand-in looks when the M2D write index is written (dsp_idx_write).
 */
static void dsp_take_m2d(void);

/* the DSP looks at M2D DSP_DELAY_NS after the MCU moved the M2D write index (dsp_idx_write) */
static void dsp_poll(void *opaque)
{
    if (dsp.started && api16(DSP_M2D_WIDX) != api16(DSP_M2D_RIDX)) {
        dsp_take_m2d();
    }
}

/*
 * The four mailbox indexes (API RAM +0x3E8..+0x3EF) are an io window over the RAM: the NOS writes a mailbox frame
 * and moves the M2D write index without ringing the doorbell, and a write here is the DSP's cue to look (H-nos-dsp).
 * Before, the stand-in polled M2D every 1 ms, which woke the host 1000 times a second while the phone slept.
 */
static uint64_t dsp_idx_read(void *opaque, hwaddr addr, unsigned size)
{
    return size == 1 ? dsp.api[DSP_M2D_WIDX + addr] : api16(DSP_M2D_WIDX + addr);
}

static void dsp_idx_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    if (size == 1) {
        dsp.api[DSP_M2D_WIDX + addr] = val;
    } else {
        api16_set(DSP_M2D_WIDX + addr, val);
    }
    if (addr < 2 && dsp.started) {
        timer_mod(dsp.poll, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + DSP_DELAY_NS);
    }
}

static const MemoryRegionOps dsp_idx_ops = {
    .read = dsp_idx_read, .write = dsp_idx_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 2 },
};

static void dsp_queue(GByteArray *f)
{
    g_queue_push_tail(&dsp.out, f);
    timer_mod(dsp.t, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + DSP_DELAY_NS);
}

static void dsp_answer(const uint8_t *f, unsigned n)
{
    /* the table form of the request: RECV SEND RES OBJR OBJS PAYLOAD */
    uint8_t t[DSP_MAX_FRAME];
    unsigned tn = 0;

    if (n < 8) {
        return;
    }
    t[tn++] = f[1];
    t[tn++] = f[2];
    t[tn++] = f[3];
    for (unsigned i = 6; i < n && tn < sizeof(t); i++) {
        t[tn++] = f[i];
    }
    for (unsigned i = 0; i < dsp.rules->len; i++) {
        DspRule *r = g_ptr_array_index(dsp.rules, i);
        bool hit = r->frame->len <= tn;

        for (unsigned k = 0; hit && k < r->frame->len; k++) {
            hit = !r->mask->data[k] || r->frame->data[k] == t[k];
        }
        if (!hit) {
            continue;
        }
        for (unsigned k = 0; k < r->replies->len; k++) {
            dsp_queue(dsp_frame(g_ptr_array_index(r->replies, k), tn > 5 ? t[5] : 0));
        }
        return;
    }
    qemu_log_mask(LOG_UNIMP, "ngage-dsp: no reply for the frame above (dsp table)\n");
}

/* the MCU rang the doorbell: take every frame from M2D */
static void dsp_take_m2d(void)
{
    unsigned w = api16(DSP_M2D_WIDX), r = api16(DSP_M2D_RIDX);

    while (r != w && r < DSP_MBX_WORDS && w < DSP_MBX_WORDS) {
        uint8_t f[DSP_MAX_FRAME + 2];
        unsigned words, n;

        for (unsigned i = 0; i < 3; i++) {
            stw_be_p(f + 2 * i, api16(DSP_M2D + ((r + i) % DSP_MBX_WORDS) * 2));
        }
        n = 6 + ((f[4] << 8 | f[5]) & 0x7fff);
        words = (n + 1) / 2;
        if (n > DSP_MAX_FRAME) {
            qemu_log_mask(LOG_GUEST_ERROR, "ngage-dsp: M2D frame length %u too long, mailbox dropped\n", n);
            r = w;
            break;
        }
        for (unsigned i = 3; i < words; i++) {
            stw_be_p(f + 2 * i, api16(DSP_M2D + ((r + i) % DSP_MBX_WORDS) * 2));
        }
        r = (r + words) % DSP_MBX_WORDS;
        dsp_log_frame("M2D", f, n);
        dsp_answer(f, n);
    }
    api16_set(DSP_M2D_RIDX, r);
    ngage_ctsi_raise(DSP_CTSI_ACK);
}

static uint64_t dsp_bell_read(void *opaque, hwaddr addr, unsigned size)
{
    return addr == 0 ? dsp.bell_val : 0;
}

static void dsp_bell_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    if (addr != 0) {
        return;
    }
    dsp.bell_val = val;
    if (!(val & 1)) {
        if (dsp.started) {
            dsp_take_m2d();
        }
        dsp.bell_val |= 1;                  /* the DSP took the interrupt */
        dsp_send_now();
    }
}

static const MemoryRegionOps dsp_bell_ops = {
    .read = dsp_bell_read, .write = dsp_bell_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 2, .max_access_size = 2 },
};

void ngage_dsp_kick(void)
{
    if (dsp.api && !g_queue_is_empty(&dsp.out)) {
        timer_mod(dsp.t, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + DSP_DELAY_NS);
    }
}

void ngage_dsp_ctl_write(hwaddr addr, uint32_t val, unsigned size)
{
    if (addr == 0x0c14b004 && (val & 0x500) == 0x500 && !dsp.started && dsp.api) {
        dsp.started = true;
        timer_mod(dsp.poll, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + DSP_DELAY_NS);
        qemu_log_mask(LOG_UNIMP, "ngage-dsp: DSP started (0x0C14B004 = %04x), %u boot frame(s)\n", val,
                      dsp.boot->len);
        for (unsigned i = 0; i < dsp.boot->len; i++) {
            dsp_queue(dsp_frame(g_ptr_array_index(dsp.boot, i), 0));
        }
    }
}

/* hex bytes; ".." = any byte (mask 0); "TT" = the request's transaction id (its index into *tt) */
static bool dsp_parse_hex(const char *s, GByteArray *bytes, GByteArray *mask, int *tt)
{
    g_auto(GStrv) tok = g_strsplit_set(s, " \t", -1);

    for (char **p = tok; *p; p++) {
        uint8_t b, m = 0xff;

        if (!**p) {
            continue;
        }
        if (!strcmp(*p, "..")) {
            b = 0;
            m = 0;
        } else if (!strcmp(*p, "TT") && tt) {
            b = 0;
            *tt = bytes->len;
        } else {
            char *end;
            unsigned long v = strtoul(*p, &end, 16);

            if (*end || v > 0xff) {
                return false;
            }
            b = v;
        }
        g_byte_array_append(bytes, &b, 1);
        if (mask) {
            g_byte_array_append(mask, &m, 1);
        }
    }
    return bytes->len >= 5;                 /* RECV SEND RES OBJR OBJS at least */
}

static void dsp_load(const char *path)
{
    g_autofree char *text = NULL;
    g_auto(GStrv) lines = NULL;

    if (!path || !*path) {
        return;
    }
    if (!g_file_get_contents(path, &text, NULL, NULL)) {
        error_report("ngage: dsp=%s: cannot read", path);
        exit(1);
    }
    lines = g_strsplit(text, "\n", -1);
    for (unsigned i = 0; lines[i]; i++) {
        char *l = g_strstrip(lines[i]);
        char *hash = strchr(l, '#');

        if (hash) {
            *hash = 0;
            l = g_strstrip(l);
        }
        if (!*l) {
            continue;
        }
        if (g_str_has_prefix(l, "boot ")) {
            DspFrame *f = g_new0(DspFrame, 1);

            f->b = g_byte_array_new();
            f->tt = -1;
            if (!dsp_parse_hex(l + 5, f->b, NULL, &f->tt)) {
                error_report("ngage: dsp=%s:%u: bad boot frame", path, i + 1);
                exit(1);
            }
            g_ptr_array_add(dsp.boot, f);
        } else if (g_str_has_prefix(l, "on ") && strchr(l, ':')) {
            DspRule *r = g_new0(DspRule, 1);
            char *colon = strchr(l, ':');
            g_auto(GStrv) reps = NULL;

            *colon = 0;
            r->frame = g_byte_array_new();
            r->mask = g_byte_array_new();
            r->replies = g_ptr_array_new_with_free_func(dsp_frame_free);
            if (!dsp_parse_hex(l + 3, r->frame, r->mask, NULL)) {
                error_report("ngage: dsp=%s:%u: bad match", path, i + 1);
                exit(1);
            }
            reps = g_strsplit(colon + 1, ";", -1);
            for (char **p = reps; *p; p++) {
                DspFrame *f = g_new0(DspFrame, 1);

                f->b = g_byte_array_new();
                f->tt = -1;
                if (!dsp_parse_hex(*p, f->b, NULL, &f->tt)) {
                    error_report("ngage: dsp=%s:%u: bad reply frame", path, i + 1);
                    exit(1);
                }
                g_ptr_array_add(r->replies, f);
            }
            g_ptr_array_add(dsp.rules, r);
        } else {
            error_report("ngage: dsp=%s:%u: expected 'boot FRAME' or 'on PREFIX : FRAME'", path, i + 1);
            exit(1);
        }
    }
}

/* a machine reset (the NOS's hw_reset_generate): the DSP is held in reset again, its mailbox traffic dropped */
static void dsp_reset(void *opaque)
{
    dsp.started = false;
    dsp.bell_val = 1;
    timer_del(dsp.t);
    timer_del(dsp.poll);
    while (!g_queue_is_empty(&dsp.out)) {
        g_byte_array_unref(g_queue_pop_head(&dsp.out));
    }
}

void ngage_dsp_init(MemoryRegion *sys, const char *replies)
{
    dsp.boot = g_ptr_array_new_with_free_func(dsp_frame_free);
    dsp.rules = g_ptr_array_new();
    g_queue_init(&dsp.out);
    dsp_load(replies);
    memory_region_init_ram(&dsp.ram, NULL, "ngage.dsp-api", DSP_API_SIZE, &error_fatal);
    dsp.api = memory_region_get_ram_ptr(&dsp.ram);
    memory_region_add_subregion_overlap(sys, DSP_API_BASE, &dsp.ram, 0);
    memory_region_init_io(&dsp.idx, NULL, &dsp_idx_ops, NULL, "ngage.dsp-indexes", 8);
    memory_region_add_subregion_overlap(sys, DSP_API_BASE + DSP_M2D_WIDX, &dsp.idx, 1);
    dsp.bell_val = 1;
    memory_region_init_io(&dsp.bell, NULL, &dsp_bell_ops, NULL, "ngage.dsp-doorbell", 4);
    memory_region_add_subregion_overlap(sys, DSP_DOORBELL, &dsp.bell, 0);
    dsp.t = timer_new_ns(QEMU_CLOCK_VIRTUAL, dsp_timer, NULL);
    dsp.poll = timer_new_ns(QEMU_CLOCK_VIRTUAL, dsp_poll, NULL);
    qemu_register_reset(dsp_reset, NULL);
    qemu_log_mask(LOG_UNIMP, "ngage-dsp: stand-in on, %u boot frame(s), %u rule(s) (%s)\n", dsp.boot->len,
                  dsp.rules->len, replies && *replies ? replies : "no table");
}
