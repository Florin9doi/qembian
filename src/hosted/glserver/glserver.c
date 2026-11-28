/*
 * glserver: the syborg-gl device (src/qemu-syborg/hw/arm/syborg_gl.c, compiled here unchanged against the
 * QEMU shim in shim/) as a host process for the hosted EKA2 board. The hosted kernel's register accesses
 * arrive over the channel (include/board/syborg_glchan.h); guest memory the device needs while it runs
 * (command buffers, layers, read-back areas, the composed frame) goes back over the same channel. GL, EGL and
 * OpenVG run here, on the host's GPU (Mesa, surfaceless EGL), exactly as inside QEMU.
 *
 *   glserver --chan FILE [--identity FILE] [--egl-configs FILE] [--gpu-memory-mb N] [--msaa N] [--quiet]
 *            [--kms [DEVICE]] [--selftest N] [--phone-shm FILE --keys FILE]
 *
 * --kms: present on the machine's own panel (a phone running Linux, docs/hosted-eka2/pixel-3a-native-plan.md P1):
 * EGL on GBM instead of surfaceless, each composed screen drawn at the largest integer scale at the top of the
 * panel (syborg_gl_present.h) and page-flipped (one flip pending at most: presents follow the panel's vblank). No
 * read-back: the channel's frame area stays empty (no window, no screenshots from it). Nothing else may hold the
 * panel (stop phosh/greetd first: qembian-mode). --selftest N: no channel; N frames of a moving test pattern
 * through the same present path, then the frame rate.
 *
 * Original work for qembian. SPDX-License-Identifier: GPL-2.0-or-later (it contains syborg_gl.c)
 */
#include "qemu_shim.h"
#include <sys/mman.h>
#include <sys/stat.h>
#include <signal.h>
#include "syborg_glchan.h"

/* ---- the shim's state, before the device source sees it */
AddressSpace address_space_memory = { 0 };
AddressSpace gs_user_space = { 1 };
static CPUState gs_cpu;
CPUState *current_cpu = &gs_cpu;

#include "syborg_gl.c"


static volatile uint32_t *Chan;          /* the channel (words) */
static int Quiet;
static int SameHost;                    /* --kms / --same-host: the board runs on this kernel */
static uint64_t StCallbacks, StCbBytes, StRequests, StWlog, StPfHits, StBusyNs, StCbWaitNs, StLatNs;
static int Stat;
static unsigned FailLogs, CbFailLogs;

#define W(i) Chan[i]
static inline uint32_t ld(int i) { return __atomic_load_n(&Chan[i], __ATOMIC_ACQUIRE); }
static inline void st(int i, uint32_t v) { __atomic_store_n(&Chan[i], v, __ATOMIC_RELEASE); }

static int64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

/* --vsync-hz N (default 60, 0: off): a request that ran an EGL window swap answers at the next vsync */
static int VsyncHz = 60;
static int QueuedSwap = 1;              /* KMS: one swap queued ahead (--swap-wait: every swap waits, as before) */
static int64_t SwapDue;                 /* KMS: the vblank the last answered swap is for */
static int QueuedSwapForce;             /* --queued-swap: the queued pacing without a panel (its 60 Hz grid) */
static int QueueFlips = 1;              /* KMS: a frame ready while a flip is pending waits as the newest (--flip-wait: the
                                           present waits for that flip, as before) */
extern uint32_t syborg_gl_presents;
static uint32_t SeenPresents;
static uint64_t StPaced;

/* spin-wait hint: x86 pause, arm64 yield - this program also runs on phones (docs/hosted-eka2/pixel-3a.md) */
static inline void cpu_pause(void)
{
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
    asm volatile("yield" ::: "memory");
#else
    asm volatile("" ::: "memory");
#endif
}

/* ---- bells (syborg_glchan.h, docs/hosted-eka2/gl-transport-design.md 6.1): with --kms (same host) and a board
   whose futex works, the server sleeps on SRV_BELL and rings BRD_BELL instead of both sides polling */
#include <linux/futex.h>
#include <sys/syscall.h>
static uint64_t StBellSleeps, StBellRings;
static inline int bells(void) { return SameHost && (ld(GLCHAN_W_FEAT_BOARD) & 1); }

static void ring_board(void)
{
    if (!bells()) {
        return;
    }
    __atomic_fetch_add(&Chan[GLCHAN_W_BRD_BELL], 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&Chan[GLCHAN_W_BRD_WAITING], __ATOMIC_SEQ_CST)) {
        syscall(SYS_futex, &Chan[GLCHAN_W_BRD_BELL], FUTEX_WAKE, 1, NULL, NULL, 0);
        StBellRings++;
    }
}

/* the server rings itself (the input thread: a strip redraw, a screenshot) */
static void ring_server(void)
{
    if (!Chan || !bells()) {
        return;
    }
    __atomic_fetch_add(&Chan[GLCHAN_W_SRV_BELL], 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&Chan[GLCHAN_W_SRV_WAITING], __ATOMIC_SEQ_CST)) {
        syscall(SYS_futex, &Chan[GLCHAN_W_SRV_BELL], FUTEX_WAKE, 1, NULL, NULL, 0);
    }
}

/* sleep on SRV_BELL until rung or `us` passed. until_eq: unless word i already equals v (a callback answered);
   else: unless word i already differs from v (a new request) */
static void bell_sleep(int i, uint32_t v, int until_eq, int64_t us)
{
    uint32_t b = __atomic_load_n(&Chan[GLCHAN_W_SRV_BELL], __ATOMIC_SEQ_CST);
    __atomic_store_n(&Chan[GLCHAN_W_SRV_WAITING], 1, __ATOMIC_SEQ_CST);
    if (until_eq ? ld(i) != v : ld(i) == v) {
        struct timespec ts = { us / 1000000, (us % 1000000) * 1000 };
        StBellSleeps++;
        syscall(SYS_futex, &Chan[GLCHAN_W_SRV_BELL], FUTEX_WAIT, b, &ts, NULL, 0);
    }
    __atomic_store_n(&Chan[GLCHAN_W_SRV_WAITING], 0, __ATOMIC_SEQ_CST);
}

/* poll a word until it equals a value: spin a while (latency under TCG), then sleep in small steps; with bells:
   spin up to 50 us, then sleep on the bell (the board rings when it answers a callback) */
static int wait_eq(int i, uint32_t v, int64_t timeout_ns)
{
    int64_t t0 = now_ns();
    if (bells()) {
        for (unsigned n = 0;; n++) {
            if (ld(i) == v) {
                return 0;
            }
            if ((n & 63) != 63) {
                cpu_pause();
                continue;
            }
            int64_t t = now_ns();
            if (t - t0 < 50000) {
                continue;
            }
            if (timeout_ns && t - t0 > timeout_ns) {
                return -1;
            }
            bell_sleep(i, v, 1, 2000);
        }
    }
    for (unsigned n = 0;; n++) {
        if (ld(i) == v) {
            return 0;
        }
        if (n < 4000) {
            cpu_pause();
            continue;
        }
        struct timespec d = { 0, 20000 };
        nanosleep(&d, NULL);
        if (timeout_ns && now_ns() - t0 > timeout_ns) {
            return -1;
        }
    }
}

/* ---- guest memory over the channel */
/* v3: the request's prefetched virtual memory and its write log (syborg_glchan.h) */
static uint32_t PfN, WlogN, WlogBytes;
static int InRequest;                   /* timer work between requests uses plain callbacks */

static uint8_t *pf_find(uint32_t addr, size_t n)
{
    for (uint32_t i = 0; i < PfN; i++) {
        uint32_t va = ld(GLCHAN_W_PF + 3 * i), len = ld(GLCHAN_W_PF + 3 * i + 1), off = ld(GLCHAN_W_PF + 3 * i + 2);
        if (addr >= va && addr - va <= len && n <= len - (addr - va)) {
            return (uint8_t *)(uintptr_t)Chan + GLCHAN_PF + off + (addr - va);
        }
    }
    return NULL;
}

/* a virtual write into the log (and into prefetched copies it overlaps); 0 when it does not fit */
static int wlog_add(uint32_t addr, const void *p, size_t n)
{
    size_t need = 8 + ((n + 3) & ~(size_t)3);
    if (WlogBytes + need > GLCHAN_WLOG_MAX) {
        return 0;
    }
    uint8_t *e = (uint8_t *)(uintptr_t)Chan + GLCHAN_WLOG + WlogBytes;
    ((uint32_t *)e)[0] = addr;
    ((uint32_t *)e)[1] = (uint32_t)n;
    memcpy(e + 8, p, n);
    WlogBytes += need;
    for (uint32_t i = 0; i < PfN; i++) {
        uint32_t va = ld(GLCHAN_W_PF + 3 * i), len = ld(GLCHAN_W_PF + 3 * i + 1), off = ld(GLCHAN_W_PF + 3 * i + 2);
        uint32_t lo = MAX(va, addr), hi = MIN((uint64_t)va + len, (uint64_t)addr + n);
        if (lo < hi) {
            memcpy((uint8_t *)(uintptr_t)Chan + GLCHAN_PF + off + (lo - va), (const uint8_t *)p + (lo - addr), hi - lo);
        }
    }
    st(GLCHAN_W_WLOG_BYTES, WlogBytes);
    st(GLCHAN_W_WLOG_N, ++WlogN);           /* the board applies entries up to here before any callback */
    StWlog++;
    return 1;
}

/* ---- direct reads (syborg_glchan.h AS_*, design 5.2): READ_VIRT inside a request by process_vm_readv on the board,
   valid only while the requester's process is in place; GLDIRECT=0 or no --same-host/--kms: callbacks as before */
#include <sys/uio.h>
static int Direct = -1;                 /* -1 not probed, 0 off, 1 on */
static pid_t BoardPid;
static uint64_t StDirect, StDirectMiss, StCbOp[5];

static int direct_probe(void)
{
    if (Direct >= 0) {
        return Direct;
    }
    const char *e = getenv("GLDIRECT");
    if (!SameHost || (e && !strcmp(e, "0"))) {
        Direct = 0;
        return 0;
    }
    if (!ld(GLCHAN_W_BOARD_PID)) {
        return 0;                       /* the board has not attached yet: ask again later */
    }
    Direct = 0;
    BoardPid = (pid_t)ld(GLCHAN_W_BOARD_PID);
    uint32_t v = 0;
    struct iovec l = { &v, 4 }, r = { (void *)(uintptr_t)ld(GLCHAN_W_NONCE_VA), 4 };
    if (process_vm_readv(BoardPid, &l, 1, &r, 1, 0) == 4 && v == ld(GLCHAN_W_NONCE)) {
        Direct = 1;
    }
    if (!Quiet) {
        fprintf(stderr, "glserver: direct guest reads %s (board pid %d)\n", Direct ? "on" : "off", (int)BoardPid);
    }
    return Direct;
}

/* the request's own logged writes over what was just read (they reach guest memory only after the response) */
static void wlog_overlay(uint32_t addr, uint8_t *p, size_t n)
{
    const uint8_t *e = (const uint8_t *)(uintptr_t)Chan + GLCHAN_WLOG, *end = e + WlogBytes;
    while (e < end) {
        uint32_t va = ((const uint32_t *)e)[0], len = ((const uint32_t *)e)[1];
        uint64_t lo = MAX(va, addr), hi = MIN((uint64_t)va + len, (uint64_t)addr + n);
        if (lo < hi) {
            memcpy(p + (lo - addr), e + 8 + (lo - va), hi - lo);
        }
        e += 8 + ((len + 3) & ~3u);
    }
}

static int direct_read(uint32_t addr, void *p, size_t n)
{
    if (!InRequest || direct_probe() <= 0) {
        return -1;
    }
    uint32_t s1 = __atomic_load_n(&Chan[GLCHAN_W_AS_SEQ], __ATOMIC_ACQUIRE);
    if ((s1 & 1) || ld(GLCHAN_W_AS_PID) != ld(GLCHAN_W_REQ_PID)) {
        StDirectMiss++;
        return -1;
    }
    struct iovec l = { p, n }, r = { (void *)(uintptr_t)addr, n };
    ssize_t k = process_vm_readv(BoardPid, &l, 1, &r, 1, 0);
    if (k != (ssize_t)n || __atomic_load_n(&Chan[GLCHAN_W_AS_SEQ], __ATOMIC_ACQUIRE) != s1) {
        StDirectMiss++;
        return -1;                      /* unmapped, or a process switch raced it: the callback decides */
    }
    wlog_overlay(addr, p, n);
    StDirect++;
    return 0;
}

static int gs_mem(int op, uint32_t addr, void *p, size_t n)
{
    if (op == GLCHAN_CB_READ_VIRT && InRequest && !pf_find(addr, n) && direct_read(addr, p, n) == 0) {
        return 0;
    }
    if (op >= 1 && op <= 4) {
        StCbOp[op]++;
    }
    if (!InRequest) {
        /* nothing deferred outside a request */
    } else if (op == GLCHAN_CB_READ_VIRT) {
        uint8_t *c = pf_find(addr, n);
        if (c) {
            memcpy(p, c, n);
            StPfHits++;
            return 0;
        }
    } else if (op == GLCHAN_CB_WRITE_VIRT && wlog_add(addr, p, n)) {
        return 0;
    }
    uint8_t *b = p;
    while (n) {
        size_t c = MIN(n, (size_t)GLCHAN_DATA_MAX);
        if (op == GLCHAN_CB_WRITE_VIRT || op == GLCHAN_CB_WRITE_PHYS) {
            memcpy((void *)(Chan + GLCHAN_DATA / 4), b, c);
        }
        st(GLCHAN_W_CB_OP, op);
        st(GLCHAN_W_CB_ADDR, addr);
        st(GLCHAN_W_CB_LEN, (uint32_t)c);
        uint32_t seq = ld(GLCHAN_W_CB_SEQ) + 1;
        st(GLCHAN_W_CB_SEQ, seq);
        ring_board();                   /* the helper sleeps on its bell: wake it for the callback */
        int64_t tw = Stat ? now_ns() : 0;
        int w = wait_eq(GLCHAN_W_CB_DONE, seq, 10ll * 1000000000);
        if (Stat)
            StCbWaitNs += now_ns() - tw;
        if (w) {
            fprintf(stderr, "glserver: the board did not answer a memory callback (op %d addr %08x)\n", op, addr);
            return -1;
        }
        if (ld(GLCHAN_W_CB_STATUS)) {
            if (CbFailLogs++ < 32) {
                fprintf(stderr, "glserver: the board refused memory op %d at %08x (+%zu)\n", op, addr, c);
            }
            return -1;
        }
        if (op == GLCHAN_CB_READ_VIRT || op == GLCHAN_CB_READ_PHYS) {
            memcpy(b, (const void *)(Chan + GLCHAN_DATA / 4), c);
        }
        StCallbacks++;
        StCbBytes += c;
        addr += c; b += c; n -= c;
    }
    return 0;
}

MemTxResult address_space_read(AddressSpace *as, hwaddr a, MemTxAttrs at, void *p, hwaddr n)
{
    return gs_mem(as->virt ? GLCHAN_CB_READ_VIRT : GLCHAN_CB_READ_PHYS, (uint32_t)a, p, n) ? MEMTX_ERROR : MEMTX_OK;
}

MemTxResult address_space_write(AddressSpace *as, hwaddr a, MemTxAttrs at, const void *p, hwaddr n)
{
    return gs_mem(as->virt ? GLCHAN_CB_WRITE_VIRT : GLCHAN_CB_WRITE_PHYS, (uint32_t)a, (void *)p, n)
           ? MEMTX_ERROR : MEMTX_OK;
}

/* every page "MMIO": syborg_gl.c copies through address_space_read/write (the channel). The page size is
   large so that a big read (a GCE layer) is one callback per MB, not per 4 KB. */
size_t qemu_target_page_size(void) { return 1u << 20; }

int probe_access_full_mmu(CPUARMState *env, uint32_t va, int size, int access, int idx, void **host,
                          CPUTLBEntryFull **full)
{
    static __thread CPUTLBEntryFull f;
    f.phys_addr = va & ~(uint32_t)(qemu_target_page_size() - 1);
    f.attrs = (MemTxAttrs){ .user = 1 };
    *full = &f;
    *host = (void *)&f;                 /* non-NULL; never dereferenced for MMIO pages */
    return TLB_MMIO;
}

/* ---- logging, clocks, timers */
static void vlog(const char *pre, const char *fmt, va_list ap)
{
    if (Quiet) {
        return;
    }
    fprintf(stderr, "glserver: %s", pre);
    vfprintf(stderr, fmt, ap);
    size_t l = strlen(fmt);
    if (!l || fmt[l - 1] != '\n') {
        fputc('\n', stderr);
    }
}
void qemu_log_mask(int mask, const char *fmt, ...) { va_list ap; va_start(ap, fmt); vlog("", fmt, ap); va_end(ap); }
void warn_report(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vlog("warning: ", fmt, ap); va_end(ap); }
void info_report(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vlog("", fmt, ap); va_end(ap); }
void error_report(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vlog("error: ", fmt, ap); va_end(ap); }
void error_setg_shim(Error **errp, const char *fmt, ...) { va_list ap; va_start(ap, fmt); vlog("error: ", fmt, ap); va_end(ap); }

int64_t qemu_clock_get_ns(int clock) { return now_ns(); }
int64_t get_clock(void) { return now_ns(); }
int64_t qemu_clock_get_ms(int clock) { return now_ns() / 1000000; }

#define MAX_TIMERS 8
static QEMUTimer *Timers[MAX_TIMERS];
QEMUTimer *timer_new_ms(int clock, void (*cb)(void *), void *opaque)
{
    QEMUTimer *t = g_new0(QEMUTimer, 1);
    t->cb = cb;
    t->opaque = opaque;
    t->deadline_ms = -1;
    for (int i = 0; i < MAX_TIMERS; i++) {
        if (!Timers[i]) {
            Timers[i] = t;
            break;
        }
    }
    return t;
}
void timer_mod(QEMUTimer *t, int64_t deadline_ms) { t->deadline_ms = deadline_ms; }
void timer_del(QEMUTimer *t) { t->deadline_ms = -1; }

static void run_timers(void)
{
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    for (int i = 0; i < MAX_TIMERS; i++) {
        QEMUTimer *t = Timers[i];
        if (t && t->deadline_ms >= 0 && t->deadline_ms <= now) {
            t->deadline_ms = -1;
            t->cb(t->opaque);
        }
    }
}

static int64_t next_timer_ms(void)
{
    int64_t best = -1;
    for (int i = 0; i < MAX_TIMERS; i++) {
        if (Timers[i] && Timers[i]->deadline_ms >= 0 && (best < 0 || Timers[i]->deadline_ms < best)) {
            best = Timers[i]->deadline_ms;
        }
    }
    return best;
}

/* the composed screen into the channel when it changed (header: syborg_glchan.h, GLCHAN_FRAME) */
static void publish_frame(void)
{
    uint32_t w, h;
    const uint8_t *px;
    if (!syborg_gl_frame(&w, &h, &px)) {
        /* composition stopped (QEMU's syborg-fb shows guest memory again): say so, size 0. Bug 2026-11-12: the
           last frame stayed on the screen, the 808 kept its start-up animation over the language dialog */
        if (ld(GLCHAN_W_FRAME_W)) {
            uint32_t seq = ld(GLCHAN_W_FRAME_SEQ);
            st(GLCHAN_W_FRAME_SEQ, seq | 1);
            st(GLCHAN_W_FRAME_W, 0);
            st(GLCHAN_W_FRAME_H, 0);
            st(GLCHAN_W_FRAME_SEQ, (seq | 1) + 1);
        }
        return;
    }
    size_t bytes = (size_t)w * h * 4;
    uint8_t *dst = (uint8_t *)(uintptr_t)Chan + GLCHAN_FRAME;
    if (bytes && bytes <= GLCHAN_FRAME_MAX &&
        (ld(GLCHAN_W_FRAME_W) != w || ld(GLCHAN_W_FRAME_H) != h || memcmp(dst, px, bytes))) {
        uint32_t seq = ld(GLCHAN_W_FRAME_SEQ);
        st(GLCHAN_W_FRAME_SEQ, seq | 1);            /* odd: being written */
        memcpy(dst, px, bytes);
        st(GLCHAN_W_FRAME_W, w);
        st(GLCHAN_W_FRAME_H, h);
        st(GLCHAN_W_FRAME_SEQ, (seq | 1) + 1);      /* even: whole */
    }
    syborg_gl_frame_done();
}

/* ---- present=kms: the panel through DRM/KMS and GBM */
#ifdef GLSERVER_KMS
#include <poll.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <gbm.h>

static struct {
    int fd;
    uint32_t conn, crtc;
    drmModeModeInfo mode;
    struct gbm_device *gbm;
    struct gbm_surface *surf;
    struct gbm_bo *cur, *next, *queued; /* on the panel; flip pending; the newest frame waiting for that flip */
    int set;                            /* the mode is set */
    uint64_t flips, late, replaced, waits;  /* replaced: queued frames a newer one took the place of */
    int64_t last_vblank_ns, period_ns;  /* the last flip's vblank (CLOCK_MONOTONIC), the panel's refresh period */
} K = { .fd = -1 };

static void kms_fb_destroy(struct gbm_bo *bo, void *data)
{
    uint32_t fb = (uint32_t)(uintptr_t)data;
    if (fb) {
        drmModeRmFB(K.fd, fb);
    }
}

/* the bo's DRM framebuffer, made once per bo (GBM reuses its few buffers) */
static uint32_t kms_fb(struct gbm_bo *bo)
{
    uint32_t fb = (uint32_t)(uintptr_t)gbm_bo_get_user_data(bo);
    if (fb) {
        return fb;
    }
    uint32_t h[4] = { gbm_bo_get_handle(bo).u32 }, st[4] = { gbm_bo_get_stride(bo) }, off[4] = { 0 };
    if (drmModeAddFB2(K.fd, gbm_bo_get_width(bo), gbm_bo_get_height(bo), gbm_bo_get_format(bo), h, st, off, &fb, 0)) {
        perror("glserver: kms: drmModeAddFB2");
        return 0;
    }
    gbm_bo_set_user_data(bo, (void *)(uintptr_t)fb, kms_fb_destroy);
    return fb;
}

static volatile uint32_t *PhoneShm;     /* the board's shared file (input rings; counters below), NULL: none */
/* counters for tools (tools/hosted/pixel/uiload.py) in the board's shared file, in the header's free words:
   0xC0 pictures presented, 0xC4 page flips done, 0xC8 flips whose event was late (> 100 ms) */
static void kms_count(int word, uint32_t v)
{
    if (PhoneShm) {
        __atomic_store_n(&PhoneShm[word / 4], v, __ATOMIC_RELEASE);
    }
}

static int kms_flip(struct gbm_bo *bo);

static void kms_flip_done(int fd, unsigned seq, unsigned sec, unsigned usec, void *data)
{
    if (sec || usec) {
        K.last_vblank_ns = (int64_t)sec * 1000000000ll + (int64_t)usec * 1000;
    }
    if (K.cur) {
        gbm_surface_release_buffer(K.surf, K.cur);
    }
    K.cur = K.next;
    K.next = NULL;
    K.flips++;
    kms_count(0xC4, (uint32_t)K.flips);
    kms_count(0xC8, (uint32_t)K.late);
    if (K.queued) {                     /* the newest frame that waited for this flip goes now */
        struct gbm_bo *q = K.queued;
        K.queued = NULL;
        if (kms_flip(q)) {
            gbm_surface_release_buffer(K.surf, q);
        }
    }
}

/* handle a finished flip; wait: until the pending one is done (at most ~one refresh) */
static void kms_events(int wait)
{
    drmEventContext ev = { .version = 2, .page_flip_handler = kms_flip_done };
    while (K.next) {
        struct pollfd p = { K.fd, POLLIN, 0 };
        int r = poll(&p, 1, wait ? 100 : 0);
        if (r <= 0) {
            if (wait) {                 /* a lost event must not stop the phone: take the flip as done */
                K.late++;
                fprintf(stderr, "glserver: kms: no flip event in 100 ms (%lu so far)\n", (unsigned long)K.late);
                kms_flip_done(K.fd, 0, 0, 0, NULL);
            }
            return;
        }
        drmHandleEvent(K.fd, &ev);
    }
}

/* syborg_gl_after_swap: the buffer just swapped onto the panel */
static void kms_after_swap(void)
{
    struct gbm_bo *bo = gbm_surface_lock_front_buffer(K.surf);
    if (!bo) {
        fprintf(stderr, "glserver: kms: no front buffer after the swap\n");
        return;
    }
    uint32_t fb = kms_fb(bo);
    if (!fb) {
        gbm_surface_release_buffer(K.surf, bo);
        return;
    }
    if (!K.set) {
        if (drmModeSetCrtc(K.fd, K.crtc, fb, 0, 0, &K.conn, 1, &K.mode)) {
            perror("glserver: kms: drmModeSetCrtc (does another program hold the panel? stop phosh: qembian-mode)");
            exit(1);
        }
        K.set = 1;
        K.cur = bo;
        return;
    }
    kms_events(0);                      /* a flip already done: handle it (frees a buffer) */
    if (K.next && !QueueFlips) {
        K.waits++;
        kms_events(1);                  /* --flip-wait: the old way, this present waits for the last vblank */
    }
    if (K.next) {
        /* 2026-11-28 (design 8): a flip is pending: this frame waits as the newest (an older waiting one is
           replaced), and kms_flip_done flips it at the vblank. Before, the server's only thread waited here up to a
           refresh and every GL client with it. cur + next + queued + the buffer being drawn = GBM's 4. */
        if (K.queued) {
            gbm_surface_release_buffer(K.surf, K.queued);
            K.replaced++;
        }
        K.queued = bo;
        return;
    }
    if (kms_flip(bo)) {
        gbm_surface_release_buffer(K.surf, bo);
    }
}

/* a page flip of bo (its framebuffer made on first use); 0 = flipping, K.next set */
static int kms_flip(struct gbm_bo *bo)
{
    uint32_t fb = kms_fb(bo);
    if (!fb) {
        return -1;
    }
    if (drmModePageFlip(K.fd, K.crtc, fb, DRM_MODE_PAGE_FLIP_EVENT, NULL)) {
        perror("glserver: kms: drmModePageFlip");
        return -1;
    }
    K.next = bo;
    return 0;
}

static void kms_overlay(int pw, int ph, const SyglPlace *pl, int sw, int sh);

/* the panel: the first connected connector, its preferred mode, a CRTC for it; GBM + EGL on it */
static int kms_open(const char *dev)
{
    K.fd = open(dev, O_RDWR | O_CLOEXEC);
    if (K.fd < 0) {
        perror(dev);
        return -1;
    }
    drmModeRes *r = drmModeGetResources(K.fd);
    if (!r) {
        fprintf(stderr, "glserver: kms: %s has no KMS resources\n", dev);
        return -1;
    }
    drmModeConnector *c = NULL;
    for (int i = 0; i < r->count_connectors && !c; i++) {
        c = drmModeGetConnector(K.fd, r->connectors[i]);
        if (c && (c->connection != DRM_MODE_CONNECTED || !c->count_modes)) {
            drmModeFreeConnector(c);
            c = NULL;
        }
    }
    if (!c) {
        fprintf(stderr, "glserver: kms: no connected panel on %s\n", dev);
        return -1;
    }
    K.conn = c->connector_id;
    K.mode = c->modes[0];
    for (int i = 0; i < c->count_modes; i++) {
        if (c->modes[i].type & DRM_MODE_TYPE_PREFERRED) {
            K.mode = c->modes[i];
            break;
        }
    }
    drmModeEncoder *e = c->encoder_id ? drmModeGetEncoder(K.fd, c->encoder_id) : NULL;
    K.crtc = e ? e->crtc_id : 0;
    for (int i = 0; i < c->count_encoders && !K.crtc; i++) {
        drmModeEncoder *e2 = drmModeGetEncoder(K.fd, c->encoders[i]);
        for (int j = 0; e2 && j < r->count_crtcs && !K.crtc; j++) {
            if (e2->possible_crtcs & (1u << j)) {
                K.crtc = r->crtcs[j];
            }
        }
        drmModeFreeEncoder(e2);
    }
    if (e) {
        drmModeFreeEncoder(e);
    }
    if (!K.crtc) {
        fprintf(stderr, "glserver: kms: no CRTC for connector %u\n", K.conn);
        return -1;
    }
    K.period_ns = K.mode.vrefresh ? 1000000000ll / K.mode.vrefresh : 0;
    K.gbm = gbm_create_device(K.fd);
    K.surf = K.gbm ? gbm_surface_create(K.gbm, K.mode.hdisplay, K.mode.vdisplay, GBM_FORMAT_XRGB8888,
                                        GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING) : NULL;
    if (!K.surf) {
        fprintf(stderr, "glserver: kms: no GBM surface %ux%u\n", K.mode.hdisplay, K.mode.vdisplay);
        return -1;
    }
    EGLDisplay dpy = eglGetPlatformDisplayEXT(EGL_PLATFORM_GBM_KHR, K.gbm, NULL);
    if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, NULL, NULL)) {
        fprintf(stderr, "glserver: kms: no EGL display on GBM\n");
        return -1;
    }
    /* a window config whose native visual is the surface's format; GLES 3 if one has it */
    EGLConfig cfg = NULL;
    for (int v = 3; v >= 2 && !cfg; v--) {
        const EGLint a[] = { EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE,
                             v == 3 ? EGL_OPENGL_ES3_BIT : EGL_OPENGL_ES2_BIT,
                             EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE };
        EGLConfig cs[64];
        EGLint n = 0;
        eglChooseConfig(dpy, a, cs, 64, &n);
        for (int i = 0; i < n && !cfg; i++) {
            EGLint vis = 0;
            eglGetConfigAttrib(dpy, cs[i], EGL_NATIVE_VISUAL_ID, &vis);
            if ((uint32_t)vis == GBM_FORMAT_XRGB8888) {
                cfg = cs[i];
            }
        }
    }
    if (!cfg) {
        fprintf(stderr, "glserver: kms: no EGL config for XRGB8888 windows\n");
        return -1;
    }
    drmModeFreeConnector(c);
    drmModeFreeResources(r);
    syborg_gl_ext_dpy = dpy;
    syborg_gl_ext_cfg = cfg;
    syborg_gl_after_swap = kms_after_swap;
    syborg_gl_overlay = kms_overlay;
    if (!Quiet) {
        fprintf(stderr, "glserver: kms: %s connector %u crtc %u %ux%u@%u\n", dev, K.conn, K.crtc,
                K.mode.hdisplay, K.mode.vdisplay, K.mode.vrefresh);
    }
    return 0;
}

/* ---- input on the panel (KMS mode): the touchscreen and the phone's buttons from evdev into the hosted board's
   rings (the same shared file and format as tools/hosted/phone.py: src/hosted/variant/hdisplay.cpp). Touch in the
   picture -> the guest's pointer (syborg_gl_present.h: exact at any scale and guest size); touch in the key strip
   below the picture -> the device's front keys (--keys FILE: "name 0xSCAN" lines, the keymap's scan codes; the
   strip shows call, menu, end). Buttons: Volume +/- -> volup/voldown; Power: a short press -> lock (screen and keys,
   like a phone's power button), held 0.7 s -> power (the device's power menu). */
#include <linux/input.h>
#include <dirent.h>
#include <pthread.h>

static int KeyScan[8];                  /* scan codes: */
enum { KK_CALL, KK_MENU, KK_END, KK_POWER, KK_LOCK, KK_VOLUP, KK_VOLDOWN, KK_N };
static const char *const KeyNames[KK_N] = { "call", "menu", "end", "power", "lock", "volup", "voldown" };
static volatile int PanelW, PanelH, GuestW, GuestH;   /* written by the present hook, read by the input thread */
static volatile int StripPressed = -1;   /* the strip key held (drawn lighter) */
static volatile int KmsRedraw;           /* the input thread asks for a re-present (strip highlight) */
static uint64_t InTouches, InKeys, InDropped;

static void load_keys(const char *path)
{
    for (int i = 0; i < KK_N; i++) {
        KeyScan[i] = -1;
    }
    FILE *f = path ? fopen(path, "r") : NULL;
    char name[64];
    unsigned code;
    while (f && fscanf(f, "%63s %x%*[^\n]", name, &code) == 2) {
        for (int i = 0; i < KK_N; i++) {
            if (!strcmp(name, KeyNames[i])) {
                KeyScan[i] = (int)code;
            }
        }
    }
    if (f) {
        fclose(f);
    }
}

static void ring_key(int k, int pressed)
{
    if (!PhoneShm || k < 0 || KeyScan[k] < 0) {
        return;
    }
    uint32_t head = PhoneShm[0x100 / 4], tail = __atomic_load_n(&PhoneShm[0x104 / 4], __ATOMIC_ACQUIRE);
    if (head - tail >= 64) {
        InDropped++;
        return;
    }
    PhoneShm[0x108 / 4 + head % 64] = (KeyScan[k] & 0xffff) | (pressed ? 0x80000000u : 0);
    __atomic_store_n(&PhoneShm[0x100 / 4], head + 1, __ATOMIC_RELEASE);
    InKeys++;
}

static int StripOn = 1;                 /* --no-strip: no keys under the picture (touch there is ignored) */

/* one pointer sample. A press or a release must arrive: when the ring is full it waits for room (the board
   drains it every 10 ms) up to 100 ms; a move is dropped instead (a newer one follows), and one equal to the
   last is not sent at all */
/* one pointer sample into the board's ring (hdisplay.cpp DrainPointer): {x | y << 16, down | slot << 8 | cancel << 16}.
   A press or a release (edge) is never dropped: it waits for room (up to 2 s, the board polls every 10 ms); a
   move needs a quarter of the ring free, else it is dropped (a newer one follows). 2026-11-28: edges were dropped
   after 100 ms of a full ring, a lost release kept the press: the long taps nobody made */
static void ring_ptr(int ax, int ay, int down, int edge, int slot, int cancel)
{
    static int lx[16] = { -1 }, ly[16], ld[16], init;
    if (!init) {
        for (int i = 0; i < 16; i++) lx[i] = ly[i] = ld[i] = -1;
        init = 1;
    }
    slot &= 15;
    if (!PhoneShm || (!edge && ax == lx[slot] && ay == ly[slot] && down == ld[slot])) {
        return;
    }
    uint32_t head = PhoneShm[0x400 / 4], tail = __atomic_load_n(&PhoneShm[0x404 / 4], __ATOMIC_ACQUIRE);
    for (int n = 0; head - tail >= (edge ? 64u : 48u); n++) {
        if (!edge || n >= 2000) {
            InDropped++;
            return;
        }
        struct timespec d = { 0, 1000000 };
        nanosleep(&d, NULL);
        tail = __atomic_load_n(&PhoneShm[0x404 / 4], __ATOMIC_ACQUIRE);
    }
    lx[slot] = ax;
    ly[slot] = ay;
    ld[slot] = down;
    PhoneShm[0x408 / 4 + 2 * (head % 64)] = (uint32_t)(ax & 0x7fff) | (uint32_t)(ay & 0x7fff) << 16;
    PhoneShm[0x408 / 4 + 2 * (head % 64) + 1] = (down ? 1u : 0u) | (uint32_t)slot << 8 | (cancel ? 1u << 16 : 0);
    __atomic_store_n(&PhoneShm[0x400 / 4], head + 1, __ATOMIC_RELEASE);
    InTouches++;
}

#define BIT(a, n) ((a)[(n) / (8 * sizeof(long))] >> ((n) % (8 * sizeof(long))) & 1)

#include "touch_mt.h"

static void *input_thread(void *arg)
{
    struct pollfd fds[16];
    int nfd = 0, touch = -1, mt = 0;
    struct input_absinfo ax = { 0 }, ay = { 0 };
    DIR *d = opendir("/dev/input");
    for (struct dirent *e; d && (e = readdir(d)) && nfd < 16;) {
        if (strncmp(e->d_name, "event", 5)) {
            continue;
        }
        char path[300];
        snprintf(path, sizeof(path), "/dev/input/%s", e->d_name);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }
        unsigned long ev[1] = { 0 }, keys[(KEY_MAX + 1) / (8 * sizeof(long)) + 1] = { 0 },
                      abs[(ABS_MAX + 1) / (8 * sizeof(long)) + 1] = { 0 };
        char name[128] = "";
        ioctl(fd, EVIOCGNAME(sizeof(name)), name);
        ioctl(fd, EVIOCGBIT(0, sizeof(ev)), ev);
        ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys);
        ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs)), abs);
        int is_touch = BIT(ev, EV_ABS) && BIT(abs, ABS_X) && BIT(abs, ABS_Y) && BIT(keys, BTN_TOUCH);
        int is_button = BIT(ev, EV_KEY) && (BIT(keys, KEY_POWER) || BIT(keys, KEY_VOLUMEUP) || BIT(keys, KEY_VOLUMEDOWN));
        if (!is_touch && !is_button) {
            close(fd);
            continue;
        }
        ioctl(fd, EVIOCGRAB, 1);        /* ours alone (logind must not act on Power either: install.sh) */
        if (is_touch && touch < 0) {
            touch = fd;
            ioctl(fd, EVIOCGABS(ABS_X), &ax);
            ioctl(fd, EVIOCGABS(ABS_Y), &ay);
            mt = BIT(abs, ABS_MT_SLOT) && BIT(abs, ABS_MT_TRACKING_ID) && BIT(abs, ABS_MT_POSITION_X) &&
                 BIT(abs, ABS_MT_POSITION_Y) && !getenv("TOUCH_SINGLE");
            if (mt) {
                ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &MtAx);
                ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &MtAy);
                mt_reset();
                mt_read_slots(fd);
                for (int s = 0; s < MT_SLOTS; s++) {
                    Mt[s].changed = 0;          /* fingers already down at start: not ours (no press seen) */
                    if (Mt[s].id >= 0) {
                        Mt[s].mode = MT_IGNORED;
                        Mt[s].cid = Mt[s].id;
                    }
                }
            }
        }
        if (!Quiet) {
            fprintf(stderr, "glserver: input: %s \"%s\"%s%s\n", path, name, is_touch ? " touch" : "",
                    is_button ? " buttons" : "");
            if (is_touch && mt) {
                fprintf(stderr, "glserver: input: multitouch x %d..%d, y %d..%d, %d slots used\n", MtAx.minimum,
                        MtAx.maximum, MtAy.minimum, MtAy.maximum, MT_SLOTS);
            } else if (is_touch) {
                fprintf(stderr, "glserver: input: touch x %d..%d, y %d..%d\n", ax.minimum, ax.maximum, ay.minimum, ay.maximum);
            }
        }
        fds[nfd++] = (struct pollfd){ fd, POLLIN, 0 };
    }
    if (d) {
        closedir(d);
    }
    int rx = 0, ry = 0, fdown = 0, was = 0;     /* the finger: raw position, down now, down at the last report */
    int dropped = 0;                            /* SYN_DROPPED: skip to the next report, then read the state */
    int mode = 0, key = -1;                     /* this contact: 0 none, 1 the picture, 2 the strip (key) */
    int64_t pwr_t = 0;                          /* Power held since (ns), 0: not held */
    int pwr_long = 0;
    for (;;) {
        int tmo = -1;
        if (pwr_t && !pwr_long) {
            int64_t left = pwr_t + 700000000ll - now_ns();
            tmo = left > 0 ? (int)(left / 1000000) + 1 : 0;
        }
        int r = poll(fds, nfd, tmo);
        if (pwr_t && !pwr_long && now_ns() - pwr_t >= 700000000ll) {
            pwr_long = 1;                       /* held: the device's power key, down until released */
            ring_key(KK_POWER, 1);
        }
        if (r <= 0) {
            continue;
        }
        for (int i = 0; i < nfd; i++) {
            if (!(fds[i].revents & POLLIN)) {
                continue;
            }
            struct input_event evs[64];
            ssize_t n = read(fds[i].fd, evs, sizeof(evs));
            for (int j = 0; n > 0 && j < n / (ssize_t)sizeof(evs[0]); j++) {
                struct input_event *e = &evs[j];
                if (fds[i].fd == touch && mt) {
                    mt_event(touch, e, &dropped);
                } else if (fds[i].fd == touch) {
                    if (e->type == EV_SYN && e->code == SYN_DROPPED) {
                        dropped = 1;            /* the kernel's buffer overflowed: events lost */
                        continue;
                    }
                    if (dropped && !(e->type == EV_SYN && e->code == SYN_REPORT)) {
                        continue;
                    }
                    if (dropped) {              /* resync from the device's current state (no stuck press) */
                        unsigned long kb[(KEY_MAX + 1) / (8 * sizeof(long)) + 1] = { 0 };
                        struct input_absinfo a;
                        ioctl(touch, EVIOCGKEY(sizeof(kb)), kb);
                        fdown = BIT(kb, BTN_TOUCH);
                        if (!ioctl(touch, EVIOCGABS(ABS_X), &a)) {
                            rx = a.value;
                        }
                        if (!ioctl(touch, EVIOCGABS(ABS_Y), &a)) {
                            ry = a.value;
                        }
                        dropped = 0;
                    }
                    if (e->type == EV_ABS && e->code == ABS_X) {
                        rx = e->value;
                    } else if (e->type == EV_ABS && e->code == ABS_Y) {
                        ry = e->value;
                    } else if (e->type == EV_KEY && e->code == BTN_TOUCH) {
                        fdown = e->value != 0;
                    } else if (e->type == EV_SYN && e->code == SYN_REPORT) {
                        int pw = PanelW, ph = PanelH, sw = GuestW, sh = GuestH;
                        if (!pw || !sw) {
                            continue;           /* nothing presented yet */
                        }
                        SyglPlace p = sygl_place(pw, ph, sw, sh, 1);
                        int px = sygl_axis(rx, ax.minimum, ax.maximum, pw), py = sygl_axis(ry, ay.minimum, ay.maximum, ph);
                        int gx, gy, in = sygl_touch(p, sw, sh, px, py, &gx, &gy);
                        int hit = StripOn ? sygl_strip_hit(pw, ph, p, px, py) : -1;
                        if (fdown && !was) {    /* a new contact: where it starts decides what it is */
                            key = hit;
                            mode = in ? 1 : key >= 0 ? 2 : 0;
                            if (mode == 1) {
                                ring_ptr(gx, gy, 1, 1, 0, 0);
                            } else if (mode == 2) {
                                ring_key(key, 1);
                                StripPressed = key;
                                KmsRedraw = 1;
                                ring_server();
                            }
                        } else if (fdown && mode == 1) {
                            ring_ptr(gx, gy, 1, 0, 0, 0);         /* a drag; outside the picture: along its edge */
                        } else if (fdown && mode == 2 && hit != key) {
                            ring_key(key, 0);   /* slid off the key: released */
                            mode = 0;
                            StripPressed = -1;
                            KmsRedraw = 1;
                        } else if (!fdown && was) {
                            if (mode == 1) {
                                ring_ptr(gx, gy, 0, 1, 0, 0);
                            } else if (mode == 2) {
                                ring_key(key, 0);
                                StripPressed = -1;
                                KmsRedraw = 1;
                            }
                            mode = 0;
                        }
                        was = fdown;
                    }
                } else if (e->type == EV_KEY && e->value != 2) {   /* buttons; autorepeat (2) ignored */
                    if (e->code == KEY_VOLUMEUP) {
                        ring_key(KK_VOLUP, e->value);
                    } else if (e->code == KEY_VOLUMEDOWN) {
                        ring_key(KK_VOLDOWN, e->value);
                    } else if (e->code == KEY_POWER && e->value) {
                        pwr_t = now_ns();
                        pwr_long = 0;
                    } else if (e->code == KEY_POWER && pwr_t) {
                        if (pwr_long) {
                            ring_key(KK_POWER, 0);
                        } else {                /* a tap: lock/unlock */
                            ring_key(KK_LOCK, 1);
                            ring_key(KK_LOCK, 0);
                        }
                        pwr_t = 0;
                        pwr_long = 0;
                    }
                }
            }
        }
    }
    return NULL;
}

static void input_start(const char *shm, const char *keys)
{
    int fd = open(shm, O_RDWR);
    void *m = fd >= 0 ? mmap(NULL, 4 << 20, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    if (m == MAP_FAILED) {
        fprintf(stderr, "glserver: input: cannot map %s: no touch or keys\n", shm);
        return;
    }
    PhoneShm = m;
    load_keys(keys);
    pthread_t t;
    pthread_create(&t, NULL, input_thread, NULL);
}

/* syborg_gl_overlay: after the picture, before the swap: remember the geometry for the input thread and draw
   the key strip (call green, menu grey with a 3x3 dot grid, end red; the held one lighter) */
static void kms_overlay(int pw, int ph, const SyglPlace *pl, int sw, int sh)
{
    static uint32_t presents;
    kms_count(0xC0, ++presents);
    PanelW = pw;
    PanelH = ph;
    GuestW = sw;
    GuestH = sh;
    int y0, h;
    if (!StripOn || !sygl_strip(pw, ph, *pl, &y0, &h)) {
        return;
    }
    static const float col[3][3] = { { 0.10f, 0.55f, 0.20f }, { 0.30f, 0.30f, 0.32f }, { 0.70f, 0.12f, 0.12f } };
    glEnable(GL_SCISSOR_TEST);
    for (int i = 0; i < SYGL_STRIP_KEYS; i++) {
        int r[4];
        sygl_strip_key_rect(pw, y0, h, i, r);
        float k = StripPressed == i ? 1.6f : 1.0f;
        glScissor(r[0], ph - r[1] - r[3], r[2], r[3]);          /* GL rows bottom-up */
        glClearColor(MIN(col[i][0] * k, 1.0f), MIN(col[i][1] * k, 1.0f), MIN(col[i][2] * k, 1.0f), 1);
        glClear(GL_COLOR_BUFFER_BIT);
        if (i == 1) {                                           /* the menu key: a 3x3 grid of dots */
            int dot = r[3] / 10, gap = dot, gw = 3 * dot + 2 * gap;
            for (int a = 0; a < 3; a++) {
                for (int b = 0; b < 3; b++) {
                    int x = r[0] + (r[2] - gw) / 2 + a * (dot + gap), y = r[1] + (r[3] - gw) / 2 + b * (dot + gap);
                    glScissor(x, ph - y - dot, dot, dot);
                    glClearColor(0.85f, 0.85f, 0.85f, 1);
                    glClear(GL_COLOR_BUFFER_BIT);
                }
            }
        }
    }
    glDisable(GL_SCISSOR_TEST);
}

/* a screenshot on request (tools/hosted/pixel/uiload.py --shot): the board's shared file word 0xCC changed ->
   the composed guest screen (scrFbo, guest resolution, before the panel's scale and the key strip) as a PPM in
   $SHOT_DIR (default /run/qembian/shot.ppm), then word 0xD0 = the request number done */
static uint32_t ShotSeen;
static void kms_screenshot(SyborgGlState *s)
{
    const char *path = getenv("SHOT_FILE") ? getenv("SHOT_FILE") : "/run/qembian/shot.ppm";
    eglMakeCurrent(s->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, s->ctx);
    uint32_t w = s->scrW, h = s->scrH;
    uint8_t *px = g_malloc((size_t)w * h * 4);
    glBindFramebuffer(GL_FRAMEBUFFER, s->scrFbo);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    char tmp[300];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (f) {
        fprintf(f, "P6 %u %u 255\n", w, h);
        for (size_t i = 0; i < (size_t)w * h; i++) {
            uint8_t rgb[3] = { px[4 * i + 2], px[4 * i + 1], px[4 * i] };     /* the screen keeps B,G,R,A */
            fwrite(rgb, 1, 3, f);
        }
        fclose(f);
        rename(tmp, path);
    }
    g_free(px);
    kms_count(0xD0, ShotSeen);
}

/* ---- the phone's CPUs (docs/hosted-eka2/gl-transport-design.md 6.3, 6.4): the server's main thread on a big core
   that is not the nanothreads' (they are pinned to the last CPU: HPIN), and shallow idle states while requests come
   (CPU 7's deep state takes 2.4 ms to leave on the Pixel 3a: every wake landing in it waited that long) */
#include <sched.h>
static int CpuLatFd = -1;
static int64_t LastReqNs;

static void cpu_place(int want)
{
    int n = (int)sysconf(_SC_NPROCESSORS_CONF), best = -1, bestcap = -1;
    if (want < 0) {                         /* the highest-capacity CPU below the last one */
        for (int c = 0; c < n - 1; c++) {
            char path[96];
            snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpu_capacity", c);
            FILE *f = fopen(path, "r");
            int cap = -1;
            if (f) {
                if (fscanf(f, "%d", &cap) != 1) cap = -1;
                fclose(f);
            }
            if (cap > bestcap) {
                bestcap = cap;
                best = c;
            }
        }
        want = bestcap > 0 ? best : -1;
    }
    if (want < 0 || want >= n) {
        return;
    }
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(want, &set);
    if (sched_setaffinity(0, sizeof(set), &set) == 0 && !Quiet) {
        fprintf(stderr, "glserver: main thread on CPU %d\n", want);
    }
}

/* /dev/cpu_dma_latency held at 50 us while requests arrive, let go after 2 s without one */
static void cpu_latency(int busy)
{
    if (busy && CpuLatFd < 0) {
        CpuLatFd = open("/dev/cpu_dma_latency", O_WRONLY | O_CLOEXEC);
        int32_t us = 50;
        if (CpuLatFd >= 0 && write(CpuLatFd, &us, sizeof(us)) != sizeof(us)) {
            close(CpuLatFd);
            CpuLatFd = -1;
        }
    } else if (!busy && CpuLatFd >= 0) {
        close(CpuLatFd);
        CpuLatFd = -1;
    }
}

/* after realize: the GL context on the GBM display and the panel as present=window's window */
static int kms_start(SyborgGlState *s)
{
    g_free(s->present);
    s->present = g_strdup("kms");
    if (!gl_init(s)) {
        fprintf(stderr, "glserver: kms: no GL context on the panel's display\n");
        return -1;
    }
    window_take(s, K.surf);             /* clears to black and sets the mode */
    eglMakeCurrent(s->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    return s->wsurf ? 0 : -1;
}

/* --selftest N: a 360x640 screen with a moving bar and a 1-pixel checker (sharp at an integer scale) */
static int kms_selftest(SyborgGlState *s, int frames)
{
    const uint32_t W = 360, H = 640;
    eglMakeCurrent(s->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, s->ctx);
    glGenFramebuffers(1, &s->scrFbo);
    glGenTextures(1, &s->scrTex);
    glBindTexture(GL_TEXTURE_2D, s->scrTex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glBindFramebuffer(GL_FRAMEBUFFER, s->scrFbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s->scrTex, 0);
    s->scrW = W;
    s->scrH = H;
    uint8_t *chk = g_malloc(64 * 64 * 4);
    for (int i = 0; i < 64 * 64; i++) {
        uint8_t v = ((i & 1) ^ ((i >> 6) & 1)) ? 255 : 0;
        chk[4 * i] = chk[4 * i + 1] = chk[4 * i + 2] = v;
        chk[4 * i + 3] = 255;
    }
    int64_t t0 = now_ns();
    for (int f = 0; f < frames; f++) {
        eglMakeCurrent(s->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, s->ctx);
        glBindFramebuffer(GL_FRAMEBUFFER, s->scrFbo);
        glViewport(0, 0, W, H);
        glEnable(GL_SCISSOR_TEST);
        glScissor(0, 0, W, H);
        glClearColor(0.1f, 0.2f, 0.5f, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        int y = (f * 4) % (H - 40);
        glScissor(0, y, W, 40);
        glClearColor(1, 1, 1, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glScissor(20, 20, 40, 40);              /* corner markers: red top-left in GL = screen row 20.. */
        glClearColor(1, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glDisable(GL_SCISSOR_TEST);
        glBindTexture(GL_TEXTURE_2D, s->scrTex);
        glTexSubImage2D(GL_TEXTURE_2D, 0, W - 84, H - 84, 64, 64, GL_RGBA, GL_UNSIGNED_BYTE, chk);
        present_window(s);
    }
    kms_events(1);
    double sec = (now_ns() - t0) / 1e9;
    fprintf(stderr, "glserver: selftest: %d frames in %.3f s = %.1f fps, flips %lu, late events %lu, replaced while "
            "queued %lu\n", frames, sec, frames / sec, (unsigned long)K.flips, (unsigned long)K.late,
            (unsigned long)K.replaced);
    g_free(chk);
    return 0;
}
#endif

/* ---- --replay FILE: a GPU journal again (SYBORG_GL_JOURNAL with SYBORG_GL_JOURNAL_PAYLOADS, tools/glprobe/)
   without a phone: every command with its recorded reads, as fast as the host GPU goes. What it measures is the
   host's own share of a frame (GL driver, composition, presents), with no transport and no guest. --replay-loop N
   runs the part after the capture marker (0xfffffff0, a sydb capture) N times more; without a marker, the whole
   journal once. */
typedef struct { uint32_t owner, words; const uint32_t *cmd; } RpRec;

static int replay_run(SyborgGlState *s, const char *path, int loops, int fps_owner)
{
    uint64_t swaps = 0;
    int64_t tsw = 0;
    int fd = open(path, O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) || st.st_size < 8) {
        perror(path);
        return 1;
    }
    const uint8_t *m = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (m == MAP_FAILED || memcmp(m, "SYGLCAP1", 8)) {
        fprintf(stderr, "glserver: %s: not a SYGLCAP1 journal\n", path);
        return 1;
    }
    madvise((void *)m, st.st_size, MADV_SEQUENTIAL);
    size_t cap = 1 << 16, nrec = 0, mark = 0;
    RpRec *rec = g_new(RpRec, cap);
    for (size_t off = 8; off + 16 <= (size_t)st.st_size;) {
        const uint32_t *h = (const uint32_t *)(m + off);
        uint32_t owner = le32_to_cpu(h[0]), words = le32_to_cpu(h[1]);
        if (words < 2 || off + 8 + (size_t)words * 4 > (size_t)st.st_size) {
            fprintf(stderr, "glserver: replay: truncated record at %zu; stopping there\n", off);
            break;
        }
        if (nrec == cap) {
            rec = g_renew(RpRec, rec, cap *= 2);
        }
        rec[nrec++] = (RpRec){ owner, words, h + 2 };
        if (le32_to_cpu(h[2]) == 0xfffffff0) {
            mark = nrec;
        }
        off += 8 + (size_t)words * 4;
    }
    size_t incap = 64, cmds = 0, fails = 0;
    GlReplayIn *in = g_new(GlReplayIn, incap);
    uint64_t pres0 = syborg_gl_presents;
    int64_t t0 = now_ns(), tl = t0, tloop = t0;
    uint32_t pl = syborg_gl_presents;
    for (int pass = 0; pass <= loops; pass++) {
        size_t from = pass ? mark : 0;
        if (pass && !mark) {
            break;
        }
        if (pass == 1 || (pass == 0 && !mark)) {
            tloop = now_ns();
            pl = syborg_gl_presents;
        }
        for (size_t i = from; i < nrec; i++) {
            uint32_t op = le32_to_cpu(rec[i].cmd[0]);
            if (op >= 0xfffffff0) {
                continue;               /* markers and payloads (taken with their command below) */
            }
            size_t nin = 0;
            for (size_t k = i + 1; k < nrec && le32_to_cpu(rec[k].cmd[0]) >= 0xfffffff2; k++) {
                if (le32_to_cpu(rec[k].cmd[0]) != 0xfffffff2 || rec[k].words < 4) {
                    continue;
                }
                if (nin == incap) {
                    in = g_renew(GlReplayIn, in, incap *= 2);
                }
                in[nin++] = (GlReplayIn){ le32_to_cpu(rec[k].cmd[2]), le32_to_cpu(rec[k].cmd[3]),
                                          (const uint8_t *)(rec[k].cmd + 4) };
            }
            if (syborg_gl_replay_cmd(s, rec[i].owner, rec[i].cmd, rec[i].words, in, nin)) {
                fails++;
            }
            /* --replay-fps OWNER: that app's eglSwapBuffers rate, per 200 swaps */
            if (fps_owner >= 0 && rec[i].owner == (uint32_t)fps_owner && op == SYGL_EGL && rec[i].words >= 3 &&
                le32_to_cpu(rec[i].cmd[2]) == 30 /* EGL2_FN_SwapBuffers (src/syvg/egl2_fn.h) */) {
                if (swaps++ % 200 == 0) {
                    int64_t t = now_ns();
                    if (tsw) {
                        fprintf(stderr, "glserver: replay: owner %d swaps %lu..%lu: %.1f swaps/s\n", fps_owner,
                                (unsigned long)swaps - 201, (unsigned long)swaps - 1, 200e9 / (t - tsw));
                    }
                    tsw = t;
                }
            }
            cmds++;
            if ((cmds & 1023) == 0) {
#ifdef GLSERVER_KMS
                if (K.next) {
                    kms_events(0);
                }
#endif
                run_timers();
                int64_t t = now_ns();
                if (!Quiet && t - tl > 2000000000ll) {
                    uint64_t h, ms;
                    syborg_gl_replay_stats(&h, &ms);
                    fprintf(stderr, "glserver: replay: %zu commands, %lu presents, %.1f s; reads served %lu, missing "
                            "%lu, failed commands %zu\n", cmds, (unsigned long)(syborg_gl_presents - pres0),
                            (t - t0) / 1e9, (unsigned long)h, (unsigned long)ms, fails);
                    tl = t;
                }
            }
        }
    }
    double sec = (now_ns() - t0) / 1e9, lsec = (now_ns() - tloop) / 1e9;
    uint64_t h, ms;
    syborg_gl_replay_stats(&h, &ms);
    fprintf(stderr, "glserver: replay done: %zu commands, %lu presents in %.3f s; %s %u presents in %.3f s = %.1f "
            "presents/s; reads served %lu, missing %lu, failed commands %zu\n", cmds,
            (unsigned long)(syborg_gl_presents - pres0), sec, mark && loops ? "loop part:" : "all:",
            syborg_gl_presents - pl, lsec, lsec > 0 ? (syborg_gl_presents - pl) / lsec : 0, (unsigned long)h,
            (unsigned long)ms, fails);
    g_free(in);
    g_free(rec);
    munmap((void *)m, st.st_size);
    close(fd);
    return 0;
}

/* ---- main */
static char *slurp_arg(const char *v) { return v ? g_strdup(v) : NULL; }

int main(int argc, char **argv)
{
    const char *chan = NULL, *kms = NULL, *phone_shm = NULL, *keys_file = NULL;
    int selftest = 0, cpu_pin = -1, same_host = 0, replay_loops = 0, replay_fps = -1;
    const char *replay = NULL;
    int scr_w = 0, scr_h = 0, msaa_1x = -1;
    SyborgGlState *s = g_malloc0(sizeof(SyborgGlState));
    syborg_gl_instance_init(OBJECT(s));
    s->thread = false;                  /* GL on the request thread: the board waits for each request */
    s->gpu_mem_mb = 32;
    Stat = getenv("GLSTAT") != NULL;      /* busy and callback-wait time every 2 s on stderr */
    for (int i = 1; i < argc; i++) {
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(argv[i], "--chan") && v) { chan = v; i++; }
        else if (!strcmp(argv[i], "--identity") && v) { s->identity = slurp_arg(v); i++; }
        else if (!strcmp(argv[i], "--egl-configs") && v) { s->egl_configs = slurp_arg(v); i++; }
        else if (!strcmp(argv[i], "--gpu-memory-mb") && v) { s->gpu_mem_mb = atoi(v); i++; }
        else if (!strcmp(argv[i], "--msaa") && v) { s->msaa = atoi(v); i++; }
        /* --screen WxH (the guest's) + --msaa-at-1x N: on a panel, N samples when the picture is shown 1:1 (a guest
           at the panel's resolution: the 808's 3x build), the --msaa value when it is scaled up (stock 808 at 3x) */
        else if (!strcmp(argv[i], "--screen") && v) { sscanf(v, "%dx%d", &scr_w, &scr_h); i++; }
        else if (!strcmp(argv[i], "--msaa-at-1x") && v) { msaa_1x = atoi(v); i++; }
        else if (!strcmp(argv[i], "--frame-file") && v) { s->frame_file = slurp_arg(v); i++; }   /* as QEMU's: FSEQ counter */
        else if (!strcmp(argv[i], "--quiet")) { Quiet = 1; }
        else if (!strcmp(argv[i], "--replay") && v) { replay = v; i++; }
        else if (!strcmp(argv[i], "--replay-loop") && v) { replay_loops = atoi(v); i++; }
        else if (!strcmp(argv[i], "--replay-fps") && v) { replay_fps = atoi(v); i++; }
        else if (!strcmp(argv[i], "--vsync-hz") && v) { VsyncHz = atoi(v); i++; }
        else if (!strcmp(argv[i], "--kms")) { kms = v && v[0] == '/' ? (i++, v) : "/dev/dri/card0"; }
        else if (!strcmp(argv[i], "--selftest") && v) { selftest = atoi(v); i++; }
        else if (!strcmp(argv[i], "--phone-shm") && v) { phone_shm = v; i++; }
        else if (!strcmp(argv[i], "--keys") && v) { keys_file = v; i++; }
        else if (!strcmp(argv[i], "--no-strip")) { StripOn = 0; }
        else if (!strcmp(argv[i], "--same-host")) { same_host = 1; }  /* bells without --kms (tests) */
        else if (!strcmp(argv[i], "--swap-wait")) { QueuedSwap = 0; }
        else if (!strcmp(argv[i], "--flip-wait")) { QueueFlips = 0; }
        else if (!strcmp(argv[i], "--queued-swap")) { QueuedSwapForce = 1; }   /* without --kms (tests) */
        else if (!strcmp(argv[i], "--cpu") && v) { cpu_pin = atoi(v); i++; }    /* -1 auto (default), -2 none */
        else { fprintf(stderr, "usage: glserver --chan FILE [--identity F] [--egl-configs F] [--gpu-memory-mb N] [--msaa N] [--vsync-hz N] [--kms [DEV]] [--selftest N] [--phone-shm FILE] [--keys FILE] [--no-strip] [--replay JOURNAL [--replay-loop N]]\n"); return 2; }
    }
#ifdef GLSERVER_KMS
    if (kms && kms_open(kms)) {
        return 1;
    }
    if (kms && msaa_1x >= 0 && scr_w > 0 && scr_h > 0) {
        /* H-pixel-msaa: 4x MSAA at 1080x1920 cost the Pixel 3a a third of its frames; at 360x640 shown 3x it is a
           ninth of that work and smooths what the 3x blocks magnify (owner, 2026-11-28: option 1) */
        SyglPlace pl = sygl_place(K.mode.hdisplay, K.mode.vdisplay, scr_w, scr_h, 1);
        if (pl.scale == 1) {
            s->msaa = msaa_1x;
        }
        fprintf(stderr, "glserver: guest %dx%d on the %ux%u panel at %dx: MSAA %u\n", scr_w, scr_h,
                K.mode.hdisplay, K.mode.vdisplay, pl.scale, s->msaa);
    }
    if (selftest) {
        if (!kms) {
            fprintf(stderr, "glserver: --selftest needs --kms\n");
            return 2;
        }
        syborg_gl_realize((DeviceState *)s, NULL);
        return kms_start(s) || kms_selftest(s, selftest);
    }
#else
    if (kms || selftest) {
        fprintf(stderr, "glserver: built without KMS (gbm/libdrm missing at build time)\n");
        return 2;
    }
#endif
    if (replay) {
        syborg_gl_realize((DeviceState *)s, NULL);
#ifdef GLSERVER_KMS
        if (kms && kms_start(s)) {
            return 1;
        }
#endif
        return replay_run(s, replay, replay_loops, replay_fps);
    }
    if (!chan) {
        fprintf(stderr, "glserver: --chan FILE needed\n");
        return 2;
    }
    int fd = open(chan, O_RDWR | O_CREAT, 0644);
    if (fd < 0 || ftruncate(fd, GLCHAN_BYTES) != 0) {
        perror(chan);
        return 1;
    }
    void *m = mmap(NULL, GLCHAN_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) {
        perror("mmap");
        return 1;
    }
    Chan = m;
    signal(SIGPIPE, SIG_IGN);
    syborg_gl_realize((DeviceState *)s, NULL);
#ifdef GLSERVER_KMS
    if (kms && kms_start(s)) {
        return 1;
    }
    if (kms && phone_shm) {
        input_start(phone_shm, keys_file);  /* its thread keeps every CPU: started before the pinning */
    }
    if (kms && cpu_pin != -2) {
        cpu_place(cpu_pin);
    }
#endif
    st(GLCHAN_W_VERSION, GLCHAN_VERSION);
    SameHost = (kms != NULL || same_host) && !getenv("GLSERVER_NO_BELLS");
    st(GLCHAN_W_FEAT_SERVER, SameHost ? 1 : 0);
    st(GLCHAN_W_MAGIC, GLCHAN_MAGIC);
    st(GLCHAN_W_SERVER_UP, 1);
    if (!Quiet) {
        fprintf(stderr, "glserver: syborg-gl device up, channel %s\n", chan);
    }
    uint32_t seen = ld(GLCHAN_W_REQ_SEQ);
    st(GLCHAN_W_RESP_SEQ, seen);
    int64_t last_frame = 0;
    uint32_t last_seq = 0;
    for (unsigned idle = 0;;) {
        /* publish each composed frame as soon as it is complete (its frame-file sequence turns even and new);
           without a frame file, every 16 ms as before. 2026-11-13 (tools/ui_compare.py): the 16 ms poll plus two
           more polling stages showed about half the composed frames in the hosted window */
        int64_t now_ms = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
        uint32_t fseq = s->frame_seq ? qatomic_read(&s->frame_seq[1]) : 0;
        if (s->frame_seq ? (fseq != last_seq && !(fseq & 1)) : now_ms - last_frame >= 16) {
            last_frame = now_ms;
            last_seq = fseq;
            publish_frame();
        }
        uint32_t seq = ld(GLCHAN_W_REQ_SEQ);
        if (seq == seen) {
            if (ld(GLCHAN_W_MAGIC) != GLCHAN_MAGIC) {
                return 0;               /* the owner cleared the channel: the phone is gone */
            }
            if (next_timer_ms() >= 0) {
                run_timers();
            }
#ifdef GLSERVER_KMS
            if (K.next) {
                kms_events(0);          /* a finished flip frees its predecessor's buffer */
            }
            if (PhoneShm && s->scrFbo && PhoneShm[0xCC / 4] != ShotSeen) {
                ShotSeen = PhoneShm[0xCC / 4];
                kms_screenshot(s);      /* tools ask (0xCC): the composed screen into a file (no read-back otherwise) */
            }
            if (CpuLatFd >= 0 && (idle & 1023) == 0 && now_ns() - LastReqNs > 2000000000ll) {
                cpu_latency(0);         /* a still screen: deep idle states again */
            }
            if (KmsRedraw && s->scrFbo && s->wsurf) {
                KmsRedraw = 0;          /* the strip changed (a key held or let go): present the same frame again */
                present_window(s);
            }
#endif
            if (bells()) {
                /* spin ~100 us after the last request (they come in bursts), then sleep until rung: at most until
                   the next timer, 4 ms while a page flip is pending (its event frees a buffer), else 100 ms */
                static int64_t spin_from;
                if (idle == 1) {
                    spin_from = now_ns();
                }
                if ((idle++ & 63) != 63 || now_ns() - spin_from < 100000) {
                    cpu_pause();
                    continue;
                }
                int64_t us = 100000, nt = next_timer_ms();
                if (nt >= 0) {
                    int64_t left = (nt - qemu_clock_get_ms(QEMU_CLOCK_REALTIME)) * 1000;
                    us = left < 1000 ? 1000 : left < us ? left : us;
                }
#ifdef GLSERVER_KMS
                if (K.next && us > 4000) {
                    us = 4000;
                }
#endif
                bell_sleep(GLCHAN_W_REQ_SEQ, seen, 0, us);
                idle = 64;              /* checks below run again; the spin restarts only after a request */
                continue;
            }
            if (++idle < 4000) {
                cpu_pause();
            } else {
                struct timespec d = { 0, idle < 100000 ? 20000 : 1000000 };
                nanosleep(&d, NULL);
            }
            continue;
        }
        idle = 0;
        seen = seq;
#ifdef GLSERVER_KMS
        if (kms) {
            LastReqNs = now_ns();
            cpu_latency(1);
        }
#endif
        int64_t t_req = Stat ? now_ns() : 0;
        gs_cpu.env.ttbr0 = ld(GLCHAN_W_REQ_PID);
        MemTxAttrs at = { .user = ld(GLCHAN_W_REQ_USER) & 1 };
        uint32_t reg = ld(GLCHAN_W_REQ_REG);
        uint64_t v = 0;
        /* v3: the board's deferred writes, its prefetched memory, an empty write log */
        WlogN = WlogBytes = 0;
        InRequest = 1;
        st(GLCHAN_W_WLOG_N, 0);
        st(GLCHAN_W_WLOG_BYTES, 0);
        PfN = MIN(ld(GLCHAN_W_REQ_NPF), (uint32_t)GLCHAN_PF_ENTRIES);
        for (uint32_t i = 0, npre = MIN(ld(GLCHAN_W_REQ_NPRE), (uint32_t)GLCHAN_PRE_MAX); i < npre; i++) {
            syborg_gl_write(s, ld(GLCHAN_W_PRE + 2 * i), ld(GLCHAN_W_PRE + 2 * i + 1), 4, at);
        }
        if (ld(GLCHAN_W_REQ_OP) == GLCHAN_REQ_READ) {
            syborg_gl_read(s, reg, &v, 4, at);
        } else {
            syborg_gl_write(s, reg, ld(GLCHAN_W_REQ_VALUE), 4, at);
            syborg_gl_read(s, reg, &v, 4, at);      /* v3: the register after the write (KICK: the result) */
            /* a run that failed in a command: say which (the device itself only returns its offset) */
            if ((reg >> 2 == SYGL_REG_KICK || reg >> 2 == SYGL_REG_EXEC) && s->result && s->result != ~0u &&
                FailLogs++ < 64) {
                GlExec *e = &s->exv;
                uint32_t at_w = s->result - 1;
                fprintf(stderr, "glserver: run of %u words failed at word %u:", e->len / 4, at_w);
                for (uint32_t k = at_w; e->cmd && k < at_w + 8 && k < e->len / 4; k++) {
                    fprintf(stderr, " %08x", e->cmd[k]);
                }
                fprintf(stderr, " (owner %u, auth %u/%u)\n", e->owner, e->auth_owner, e->auth_rights);
            }
        }
        StRequests++;
        if (Stat) {
            static int64_t last;
            static uint64_t r0, c0, b0, w0, p0, l0;
            StBusyNs += now_ns() - t_req;
            if (now_ns() - last > 2000000000ll) {
#ifdef GLSERVER_KMS
                static uint64_t f0, rp0;
                if (last && kms)
                    fprintf(stderr, "glserver: kms: %lu flips/s, %lu frames replaced while queued/s, late events %lu\n",
                            (unsigned long)(K.flips - f0) / 2, (unsigned long)(K.replaced - rp0) / 2,
                            (unsigned long)K.late);
                f0 = K.flips; rp0 = K.replaced;
#endif
                static uint64_t d0, dm0, op0[5];
                if (last)
                    fprintf(stderr, "glserver: direct reads %lu/s (refused %lu/s); callback attempts by op/s: read virt "
                            "%lu, write virt %lu, read phys %lu, write phys %lu\n", (unsigned long)(StDirect - d0) / 2,
                            (unsigned long)(StDirectMiss - dm0) / 2, (unsigned long)(StCbOp[1] - op0[1]) / 2,
                            (unsigned long)(StCbOp[2] - op0[2]) / 2, (unsigned long)(StCbOp[3] - op0[3]) / 2,
                            (unsigned long)(StCbOp[4] - op0[4]) / 2);
                d0 = StDirect; dm0 = StDirectMiss; memcpy(op0, StCbOp, sizeof op0);
                if (last)
                    fprintf(stderr, "glserver: %lu req/s, busy %lu us/s, of it waiting for callbacks %lu us/s; "
                            "%lu cb/s, %lu prefetch hits/s, %lu logged writes/s\n",
                            (unsigned long)(StRequests - r0) / 2, (unsigned long)(StBusyNs - b0) / 2000,
                            (unsigned long)(StCbWaitNs - w0) / 2000, (unsigned long)(StCallbacks - c0) / 2,
                            (unsigned long)(StPfHits - p0) / 2, (unsigned long)(StWlog - l0) / 2);
                last = now_ns();
                r0 = StRequests; c0 = StCallbacks; b0 = StBusyNs; w0 = StCbWaitNs; p0 = StPfHits; l0 = StWlog;
            }
        }
        InRequest = 0;
        PfN = 0;
        /* an EGL window swap answers at the next vsync, as on the phone (eglSwapBuffers, swap interval 1): the
           requester waits blocked meanwhile (hgl.cpp) and other threads run. 2026-11-13: unpaced, the 808's
           home-screen spinners took the whole CPU and the widgets' loaders never ran */
        if (VsyncHz > 0 && syborg_gl_presents != SeenPresents) {
            SeenPresents = syborg_gl_presents;
            int64_t period = 1000000000ll / VsyncHz, t = now_ns(), next;
            if ((kms || QueuedSwapForce) && QueuedSwap) {
                /* KMS (2026-11-28, design 8): swap interval 1 with a buffer queued, as a double-buffered phone: the
                   swap is answered at once unless the previous swap's vblank has not come yet (then it waits for
                   that one). Before, every swap slept to the next 60 Hz tick in the server's only thread: alf could
                   not start its next frame and no other process could use the GPU meanwhile (the board spent
                   600-960 ms a second inside GL requests while the server was busy ~400 ms). The grid is the panel's
                   own vblank (page-flip timestamps) when a flip happened in the last 100 ms. */
                next = SwapDue;
            } else
                next = (t / period + 1) * period;
            while ((t = now_ns()) < next) {
                if (next - t > 200000) {
                    struct timespec d = { 0, next - t - 150000 };
                    nanosleep(&d, NULL);
                }
            }
            if ((kms || QueuedSwapForce) && QueuedSwap) {   /* this swap is for the vblank after now (after any wait) */
                int64_t vb = 0, per = period;
#ifdef GLSERVER_KMS
                vb = K.last_vblank_ns;
                per = K.period_ns ? K.period_ns : period;
#endif
                int64_t base = vb && t - vb < 100000000ll ? vb : (t / per) * per;
                SwapDue = base + ((t - base) / per + 1) * per;
            }
            StPaced++;
        }
        st(GLCHAN_W_RESP_VALUE, (uint32_t)v);
        st(GLCHAN_W_RESP_SEQ, seq);
        ring_board();                   /* a blocked requester's helper sleeps on its bell */
    }
}
