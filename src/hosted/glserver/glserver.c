/*
 * glserver: the syborg-gl device (src/qemu-syborg/hw/arm/syborg_gl.c, compiled here unchanged against the
 * QEMU shim in shim/) as a host process for the hosted EKA2 board. The hosted kernel's register accesses
 * arrive over the channel (include/board/syborg_glchan.h); guest memory the device needs while it runs
 * (command buffers, layers, read-back areas, the composed frame) goes back over the same channel. GL, EGL and
 * OpenVG run here, on the host's GPU (Mesa, surfaceless EGL), exactly as inside QEMU.
 *
 *   glserver --chan FILE [--identity FILE] [--egl-configs FILE] [--gpu-memory-mb N] [--msaa N] [--quiet]
 *            [--kms [DEVICE]] [--selftest N] [--phone-shm FILE --keys FILE [--buttons FILE]]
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

/* SYBORG_GL_TRACE=FILE: the server's events in a ring of 16384 (time, code, argument), written to FILE whenever the
   phone's diagnosis word changes (phone.shm 0x80: the same bump makes kn_efile print its GLTRACE/SCHEDTRACE rings, so
   one trigger dumps both sides; tools/hosted/n9/frametrace.py merges them). Times: CLOCK_MONOTONIC in us, truncated
   to 32 bits as on the board's side (the same clock there: hnow_ns, the syscall without a generic timer). Codes: the
   device's (syborg_gl.c SYGL_TR_*: window swap, present, composition) and these. Cost: one clock read per event, no
   output until the dump (roadmap step 2: measuring must not disturb). */
enum { TR_REQ = SYGL_TR_SERVER, TR_REQ_END, TR_CB, TR_CB_END, TR_PACE, TR_PACE_END, TR_FLIP, TR_FLIP_DONE, TR_FLIP_QUEUED,
       /* --present-thread (2026-12-03): the server's thread waits for a frame texture still being presented (arg: slot);
          the present thread takes a frame (arg: slot) and has finished it (swap, flip queued, slot free). Its swap is
          SWAP/SWAP_END with arg 1 (the server thread's own: arg 0) */
       TR_SLOT_WAIT, TR_SLOT_WAIT_END, TR_PT_JOB, TR_PT_DONE };
/* SIGUSR2 (roadmap step 4a): the SGX's drawing off / on while the phone runs: no layer draws in compositions and no
   OpenVG fills (SYGL_VG_FILL); protocol, replies and swaps stay. tools/hosted/n9/uibench.sh SKIPDRAW=1 sets up the
   phone with drawing on (its screen check reads the panel) and toggles this around the measured run only.
   Modes (measurement step: which part of the drawing costs what): when the file SYBORG_GL_DIAG_FILE names exists at
   the signal, its first word sets the mode instead of toggling: "off" (drawing on), "all", "compose" (no layer
   draws), "fills" (no OpenVG fills), "sblend" (no fills with a shader blend: multiply, darken, lighten). */
static volatile sig_atomic_t DiagSignals;
static sig_atomic_t DiagSeen;
static int DiagMode;                    /* 0 off, 1 all, 2 compose, 3 fills, 4 sblend */
static void on_usr2(int sig) { (void)sig; DiagSignals++; }
static const char *const DiagNames[] = { "off", "all", "compose", "fills", "sblend" };
static void diag_skip_apply(void)
{
    if (!SYGL_DIAG || DiagSignals == DiagSeen) {
        return;
    }
    DiagSeen = DiagSignals;
    int mode = DiagMode ? 0 : 1;        /* no mode file: toggle all / off */
    const char *fn = getenv("SYBORG_GL_DIAG_FILE");
    FILE *f = fn ? fopen(fn, "r") : NULL;
    if (f) {
        char w[16] = "";
        if (fscanf(f, "%15s", w) == 1) {
            for (int k = 0; k < 5; k++) {
                if (!strcmp(w, DiagNames[k])) {
                    mode = k;
                }
            }
        }
        fclose(f);
    }
    DiagMode = mode;
    syborg_gl_compose_skip = mode == 1 || mode == 2;
    syborg_gl_skip_op = mode == 1 || mode == 3 ? SYGL_VG_FILL : -1;
    syborg_gl_skip_sblend = mode == 4;
    fprintf(stderr, "glserver: diagnostic: drawing %s (SIGUSR2, mode %s)\n", mode ? "skipped" : "on", DiagNames[mode]);
}
static const char *TraceFile;
static volatile uint32_t *TraceShm;      /* phone.shm (--phone-shm), read-only: its diagnosis word 0x80 */
static uint32_t TraceSeen;
static struct { uint32_t us; uint32_t ev; uint32_t arg; } TraceRing[16384];
static uint32_t TraceN;
static void tr(int ev, uint32_t arg)
{
    if (!SYGL_DIAG || !TraceFile) {
        return;
    }
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    uint32_t i = __atomic_fetch_add(&TraceN, 1, __ATOMIC_RELAXED) & 16383;    /* two writers: + the present thread */
    TraceRing[i].us = (uint32_t)((uint64_t)t.tv_sec * 1000000u + t.tv_nsec / 1000);
    TraceRing[i].ev = (uint32_t)ev;
    TraceRing[i].arg = arg;
}
static void trace_dump(void)
{
    static const char *const names[] = { [SYGL_TR_SWAP] = "SWAP", [SYGL_TR_SWAP_END] = "SWAP_END",
        [SYGL_TR_PRESENT] = "PRESENT", [SYGL_TR_COMPOSE] = "COMPOSE", [TR_REQ] = "REQ", [TR_REQ_END] = "REQ_END",
        [TR_CB] = "CB", [TR_CB_END] = "CB_END", [TR_PACE] = "PACE", [TR_PACE_END] = "PACE_END", [TR_FLIP] = "FLIP",
        [TR_FLIP_DONE] = "FLIP_DONE", [TR_FLIP_QUEUED] = "FLIP_QUEUED", [TR_SLOT_WAIT] = "SLOT_WAIT",
        [TR_SLOT_WAIT_END] = "SLOT_WAIT_END", [TR_PT_JOB] = "PT_JOB", [TR_PT_DONE] = "PT_DONE" };
    FILE *f = TraceFile ? fopen(TraceFile, "w") : NULL;
    if (!f) {
        return;
    }
    uint32_t n = TraceN, first = n > 16384 ? n - 16384 : 0;
    for (uint32_t i = first; i < n; i++) {
        uint32_t e = TraceRing[i & 16383].ev;
        fprintf(f, "GLS %u.%06u %s %x\n", TraceRing[i & 16383].us / 1000000, TraceRing[i & 16383].us % 1000000,
                e < sizeof names / sizeof names[0] && names[e] ? names[e] : "?", TraceRing[i & 16383].arg);
    }
    fclose(f);
    TraceN = 0;
}
static int DummySurface;                /* --dummy-surface: see syborg_gl_nosurf (syborg_gl.c) */
static int WindowBound;                 /* --window-bound: the panel's window is every context's draw surface */
static int PresentThread;               /* --present-thread: swap and page flip on a thread of their own (syborg_gl.c) */
static int QueuedSwap = 1;              /* KMS: one swap queued ahead (--swap-wait: every swap waits, as before) */
static int64_t SwapDue;                 /* KMS: the vblank the last answered swap is for */
static int QueuedSwapForce;             /* --queued-swap: the queued pacing without a panel (its 60 Hz grid) */
static int QueueFlips = 1;              /* KMS: a frame ready while a flip is pending waits as the newest (--flip-wait: the
                                           present waits for that flip, as before) */
extern uint32_t syborg_gl_presents;
static uint32_t SeenPresents;
static uint64_t StPaced;

/* what the panel shows (panel_tick: GLCHAN_W_PANEL from the display light, GLCHAN_W_PARTIAL from the board's frame
   buffer; sygl_panel_state, docs/research/808-idle-screen.md): lit, idle (OLED: the partial band only, the key strip
   black and inert) or dark (DPMS off) */
static int PanelOled;                   /* --panel oled (the host profile's panel); lcd: no idle band, dark */
static int IdlePct = 5;                 /* --idle-brightness: the backlight while idle, percent of max_brightness */
static const char *BacklightDir;        /* --backlight: the sysfs backlight directory (idle level); NULL: untouched */
static int LitPct;                      /* --lit-brightness: the backlight while lit, where no light service sets it
                                           (Nokia N9 2026-12-02: no hostbridge, the panel stayed at 0); 0: the service */
static volatile int PanelShown = SYGL_PANEL_LIT;
static volatile uint32_t BandMode, BandStart, BandEnd;  /* the band as last read (GLCHAN_W_PARTIAL*) */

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
/* one CPU (Nokia N9, 2026-12-02): a spin waiting for the board takes the only CPU from the thread it waits for, so
   every wait sleeps at once there (the spins below were tuned on the Pixel 3a's 8 cores) */
static int one_cpu(void)
{
    static int n = -1;
    if (n < 0) {
        n = sysconf(_SC_NPROCESSORS_ONLN) == 1;
    }
    return n;
}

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
            if (t - t0 < (one_cpu() ? 0 : 50000)) {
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
        int64_t tw = SYGL_DIAG && Stat ? now_ns() : 0;
        tr(TR_CB, op);
        int w = wait_eq(GLCHAN_W_CB_DONE, seq, 10ll * 1000000000);
        tr(TR_CB_END, op);
        if (SYGL_DIAG && Stat)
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

#define KMS_TRACE(ev) tr(ev, 0)
#include "kms_flipq.h"            /* the panel's page-flip queue (K) */
#include <pthread.h>
static pthread_mutex_t KLock = PTHREAD_MUTEX_INITIALIZER;     /* K: the main loop and the present thread */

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
    if (K.off) {                        /* the panel is off: the frame is not shown (its predecessor stays) */
        gbm_surface_release_buffer(K.surf, bo);
        K.panel_drops++;
        return;
    }
    kms_queue_frame(bo);
}

static void kms_overlay(int pw, int ph, const SyglPlace *pl, int sw, int sh);


/* the panel's power (GLCHAN_W_PANEL from the board's light model, docs/hosted-eka2/phone-services.md #1): the
   connector's DPMS property (atomic drivers turn it into the CRTC's ACTIVE). Off: the pending flip finishes, then
   frames are released unshown; on: the last shown frame comes back, the next swap flips as before */
static void kms_panel_locked(int on);
static void kms_panel(int on)
{
    pthread_mutex_lock(&KLock);
    kms_panel_locked(on);
    pthread_mutex_unlock(&KLock);
}

static void kms_panel_locked(int on)
{
    if (K.fd < 0 || on == !K.off) {
        return;
    }
    if (!on) {
        kms_events(1);                  /* the flip in flight first: no flips on an inactive CRTC */
        if (K.queued) {
            gbm_surface_release_buffer(K.surf, K.queued);
            K.queued = NULL;
        }
        K.panel_offs++;
    }
    K.off = !on;
    if (K.dpms_prop && drmModeConnectorSetProperty(K.fd, K.conn, K.dpms_prop, on ? DRM_MODE_DPMS_ON : DRM_MODE_DPMS_OFF)) {
        perror("glserver: kms: DPMS");
    }
    if (!Quiet) {
        fprintf(stderr, "glserver: kms: panel %s%s\n", on ? "on" : "off", K.dpms_prop ? "" : " (no DPMS property)");
    }
}

static uint32_t kms_find_prop(uint32_t obj, uint32_t type, const char *name)
{
    drmModeObjectProperties *pr = drmModeObjectGetProperties(K.fd, obj, type);
    uint32_t id = 0;
    for (uint32_t i = 0; pr && i < pr->count_props && !id; i++) {
        drmModePropertyRes *p = drmModeGetProperty(K.fd, pr->props[i]);
        if (p && !strcmp(p->name, name)) {
            id = p->prop_id;
        }
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(pr);
    return id;
}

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
    K.dpms_prop = kms_find_prop(K.conn, DRM_MODE_OBJECT_CONNECTOR, "DPMS");
    K.gbm = gbm_create_device(K.fd);
    /* experiment (N9 2026-12-03, measurement build): SYBORG_GL_X_WIN565=1 a 16-bit window (half the bytes the GPU
       stores per frame: is the composition's render bound by memory traffic?) */
    uint32_t winfmt = SYGL_DIAG && getenv("SYBORG_GL_X_WIN565") ? GBM_FORMAT_RGB565 : GBM_FORMAT_XRGB8888;
    K.surf = K.gbm ? gbm_surface_create(K.gbm, K.mode.hdisplay, K.mode.vdisplay, winfmt,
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
                             EGL_RED_SIZE, winfmt == GBM_FORMAT_RGB565 ? 5 : 8,
                             EGL_GREEN_SIZE, winfmt == GBM_FORMAT_RGB565 ? 6 : 8,
                             EGL_BLUE_SIZE, winfmt == GBM_FORMAT_RGB565 ? 5 : 8, EGL_NONE };
        EGLConfig cs[64];
        EGLint n = 0;
        eglChooseConfig(dpy, a, cs, 64, &n);
        for (int i = 0; i < n && !cfg; i++) {
            EGLint vis = 0;
            eglGetConfigAttrib(dpy, cs[i], EGL_NATIVE_VISUAL_ID, &vis);
            if ((uint32_t)vis == winfmt) {
                cfg = cs[i];
            }
        }
    }
    if (!cfg) {
        fprintf(stderr, "glserver: kms: no EGL config for XRGB8888 windows\n");
        return -1;
    }
    if (!Quiet) {
        EGLint d = 0, st = 0, sa = 0, id = 0;
        eglGetConfigAttrib(dpy, cfg, EGL_DEPTH_SIZE, &d);
        eglGetConfigAttrib(dpy, cfg, EGL_STENCIL_SIZE, &st);
        eglGetConfigAttrib(dpy, cfg, EGL_SAMPLES, &sa);
        eglGetConfigAttrib(dpy, cfg, EGL_CONFIG_ID, &id);
        fprintf(stderr, "glserver: kms: window config %d: depth %d stencil %d samples %d\n", id, d, st, sa);
    }
    drmModeFreeConnector(c);
    drmModeFreeResources(r);
    syborg_gl_ext_dpy = dpy;
    syborg_gl_ext_cfg = cfg;
    if (DummySurface) {     /* --dummy-surface: contexts that draw only into FBOs get a 16x16 window surface */
        struct gbm_surface *ds = gbm_surface_create(K.gbm, 16, 16, winfmt, GBM_BO_USE_RENDERING);
        EGLSurface es = ds ? eglCreateWindowSurface(dpy, cfg, (EGLNativeWindowType)ds, NULL) : EGL_NO_SURFACE;
        if (es == EGL_NO_SURFACE) {
            fprintf(stderr, "glserver: kms: --dummy-surface: no 16x16 window surface (0x%x)\n", eglGetError());
            return -1;
        }
        syborg_gl_nosurf = es;
    }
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
   strip shows call, menu, end). Buttons (--buttons FILE: the host profile's evdev device names and codes; buttons.h):
   Volume +/- -> volup/voldown; Power: a short press -> lock (screen and keys, like a phone's power button), held
   0.7 s -> a press of power (the device's power menu). */
#include <linux/input.h>
#include <dirent.h>
#include <pthread.h>

#include "buttons.h"

static volatile int PanelW, PanelH, GuestW, GuestH;   /* written by the present hook, read by the input thread */
static SyglTouchXf TouchXf;              /* --touch-transform swap,invx,invy: the touchscreen's axes against the panel's */
static volatile int StripPressed = -1;   /* the strip key held (drawn lighter) */
static volatile int KmsRedraw;           /* the input thread asks for a re-present (strip highlight) */
static uint64_t InTouches, InKeys, InDropped;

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

static char FdName[16][128];             /* the button devices' names, by poll slot */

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
        int is_button = BIT(ev, EV_KEY) && btn_device_wanted(name, BIT(keys, KEY_POWER), BIT(keys, KEY_VOLUMEUP),
                                                             BIT(keys, KEY_VOLUMEDOWN));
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
        if (is_button && !is_touch) {
            snprintf(FdName[nfd], sizeof(FdName[0]), "%s", name);
        }
        fds[nfd++] = (struct pollfd){ fd, POLLIN, 0 };
    }
    if (d) {
        closedir(d);
    }
    for (int i = 0; i < NBtn; i++) {        /* a profile name no device has: say so (a renamed driver) */
        int found = 0;
        for (int j = 0; j < nfd; j++) {
            found |= !strcmp(FdName[j], Btn[i].dev);
        }
        if (!found) {
            fprintf(stderr, "glserver: input: no evdev device named \"%s\" (host profile [[buttons]])\n", Btn[i].dev);
        }
    }
    int rx = 0, ry = 0, fdown = 0, was = 0;     /* the finger: raw position, down now, down at the last report */
    int dropped = 0;                            /* SYN_DROPPED: skip to the next report, then read the state */
    int mode = 0, key = -1;                     /* this contact: 0 none, 1 the picture, 2 the strip (key) */
    for (;;) {
        int r = poll(fds, nfd, btn_timeout_ms(now_ns()));
        btn_tick(now_ns());                     /* Power held 0.7 s: the device's power menu */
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
                        SyglPlace p = sygl_place(pw, ph, sw, sh, syborg_gl_kms_fit ? 2 : 1);
                        int px, py;
                        sygl_touch_panel(TouchXf, rx, ax.minimum, ax.maximum, ry, ay.minimum, ay.maximum, pw, ph, &px, &py);
                        int gx, gy, in = sygl_touch(p, sw, sh, px, py, &gx, &gy);
                        int hit = StripOn && PanelShown != SYGL_PANEL_IDLE ? sygl_strip_hit(pw, ph, p, px, py) : -1;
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
                } else if (e->type == EV_KEY) {  /* buttons (buttons.h); autorepeat (2) ignored */
                    btn_event(btn_lookup(FdName[i], e->code), e->value, now_ns());
                }
            }
        }
    }
    return NULL;
}

static void input_start(const char *shm, const char *keys, const char *buttons)
{
    int fd = open(shm, O_RDWR);
    void *m = fd >= 0 ? mmap(NULL, 4 << 20, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    if (m == MAP_FAILED) {
        fprintf(stderr, "glserver: input: cannot map %s: no touch or keys\n", shm);
        return;
    }
    PhoneShm = m;
    load_keys(keys);
    if (buttons && load_buttons(buttons) < 0) {
        fprintf(stderr, "glserver: input: cannot read %s: buttons by capability (power, volume)\n", buttons);
    }
    if (!Quiet && NBtn >= 0) {
        fprintf(stderr, "glserver: input: %d buttons from %s\n", NBtn, buttons);
    }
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
    if (PanelShown == SYGL_PANEL_IDLE) {
        /* OLED idle (the 808's big clock): only the partial band lit, everything else black, the key strip too */
        int b[4], m[4][4];
        int n = sygl_band_mask(pw, ph, sygl_band_rect(*pl, sw, sh, BandMode, BandStart, BandEnd, b), b, m);
        glEnable(GL_SCISSOR_TEST);
        glClearColor(0, 0, 0, 1);
        for (int i = 0; i < n; i++) {
            glScissor(m[i][0], ph - m[i][1] - m[i][3], m[i][2], m[i][3]);  /* GL rows bottom-up */
            epoxy_glClear(GL_COLOR_BUFFER_BIT);
        }
        glDisable(GL_SCISSOR_TEST);
        return;
    }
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
        epoxy_glClear(GL_COLOR_BUFFER_BIT);
        if (i == 1) {                                           /* the menu key: a 3x3 grid of dots */
            int dot = r[3] / 10, gap = dot, gw = 3 * dot + 2 * gap;
            for (int a = 0; a < 3; a++) {
                for (int b = 0; b < 3; b++) {
                    int x = r[0] + (r[2] - gw) / 2 + a * (dot + gap), y = r[1] + (r[3] - gw) / 2 + b * (dot + gap);
                    glScissor(x, ph - y - dot, dot, dot);
                    glClearColor(0.85f, 0.85f, 0.85f, 1);
                    epoxy_glClear(GL_COLOR_BUFFER_BIT);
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
void syborg_gl_compose_screen_texture(SyborgGlState *s);
static void kms_screenshot(SyborgGlState *s)
{
    syborg_gl_compose_screen_texture(s);   /* --compose-direct keeps no screen texture: the last composition once */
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

/* ---- --present-thread (Nokia N9, 2026-12-03; syborg_gl.c syborg_gl_present_frame): the window's context, swap and
   page flip on a thread of their own, so the server's thread answers the phone while the GPU finishes a frame (TI's
   eglSwapBuffers waits for that: ~21 ms of each frame of a menu scroll, during which the one CPU had nothing to do).
   One frame is handed over at a time; the server's thread composes the next one into the other frame texture
   meanwhile and waits only for a texture still being presented. The present thread draws with plain epoxy calls
   (none of syborg_gl.c's per-thread caches). K (the flip queue) is shared with the main loop: KLock. */
static pthread_mutex_t PfLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t PfCond = PTHREAD_COND_INITIALIZER;
static struct { GLuint tex; int slot, ww, wh, sw, sh; SyglPlace pl; } PfJob;
static int PfHave;                      /* a frame handed over, not taken yet */
static int PfBusy[2];                   /* the frame texture is handed over and not swapped yet */
static EGLContext PfCtx;
static SyborgGlState *PfState;

static void kms_events_locked(int wait)
{
    pthread_mutex_lock(&KLock);
    kms_events(wait);
    pthread_mutex_unlock(&KLock);
}

static void present_slot_wait(int slot)
{
    pthread_mutex_lock(&PfLock);
    if (PfBusy[slot]) {
        tr(TR_SLOT_WAIT, slot);
        while (PfBusy[slot]) {
            pthread_cond_wait(&PfCond, &PfLock);
        }
        tr(TR_SLOT_WAIT_END, slot);
    }
    pthread_mutex_unlock(&PfLock);
}

static void present_frame(GLuint tex, int slot, int ww, int wh, const SyglPlace *pl, int sw, int sh)
{
    pthread_mutex_lock(&PfLock);
    while (PfHave) {                    /* the one before is not taken yet */
        pthread_cond_wait(&PfCond, &PfLock);
    }
    PfJob.tex = tex;
    PfJob.slot = slot;
    PfJob.ww = ww;
    PfJob.wh = wh;
    PfJob.pl = *pl;
    PfJob.sw = sw;
    PfJob.sh = sh;
    PfHave = 1;
    PfBusy[slot] = 1;
    pthread_cond_broadcast(&PfCond);
    pthread_mutex_unlock(&PfLock);
}

static GLuint present_shader(GLenum type, const char *src)
{
    GLuint sh = epoxy_glCreateShader(type);
    epoxy_glShaderSource(sh, 1, &src, NULL);
    epoxy_glCompileShader(sh);
    GLint ok = 0;
    epoxy_glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512] = "";
        epoxy_glGetShaderInfoLog(sh, sizeof(log), NULL, log);
        fprintf(stderr, "glserver: present thread: shader: %s\n", log);
    }
    return sh;
}

static void *present_thread(void *arg)
{
    SyborgGlState *s = PfState;
    if (!eglMakeCurrent(s->dpy, s->wsurf, s->wsurf, PfCtx)) {
        fprintf(stderr, "glserver: present thread: eglMakeCurrent 0x%x\n", eglGetError());
        exit(1);
    }
    eglSwapInterval(s->dpy, 0);
    /* the frame texture is the window's size: texel (x, y) -> pixel (x, y), both rows bottom-up */
    GLuint prog = epoxy_glCreateProgram();
    epoxy_glAttachShader(prog, present_shader(GL_VERTEX_SHADER,
        "attribute vec2 p; varying highp vec2 t; void main() { t = p * 0.5 + 0.5; gl_Position = vec4(p, 0.0, 1.0); }"));
    epoxy_glAttachShader(prog, present_shader(GL_FRAGMENT_SHADER,
        "varying highp vec2 t; uniform sampler2D tx; void main() { gl_FragColor = texture2D(tx, t); }"));
    epoxy_glBindAttribLocation(prog, 0, "p");
    epoxy_glLinkProgram(prog);
    epoxy_glUseProgram(prog);
    epoxy_glUniform1i(epoxy_glGetUniformLocation(prog, "tx"), 0);
    static const float quad[8] = { -1, -1, 1, -1, -1, 1, 1, 1 };
    epoxy_glBindBuffer(GL_ARRAY_BUFFER, 0);
    epoxy_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
    epoxy_glEnableVertexAttribArray(0);
    epoxy_glDisable(GL_BLEND);
    epoxy_glDisable(GL_DEPTH_TEST);
    epoxy_glDisable(GL_STENCIL_TEST);
    epoxy_glActiveTexture(GL_TEXTURE0);
    for (;;) {
        pthread_mutex_lock(&PfLock);
        while (!PfHave) {
            pthread_cond_wait(&PfCond, &PfLock);
        }
        __typeof__(PfJob) j = PfJob;
        PfHave = 0;
        pthread_cond_broadcast(&PfCond);
        pthread_mutex_unlock(&PfLock);
        tr(TR_PT_JOB, j.slot);
        epoxy_glBindFramebuffer(GL_FRAMEBUFFER, 0);
        epoxy_glDisable(GL_SCISSOR_TEST);
        epoxy_glViewport(0, 0, j.ww, j.wh);
        epoxy_glBindTexture(GL_TEXTURE_2D, j.tex);  /* bound again: the other context's new content (GLES 2 sharing) */
        epoxy_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        kms_overlay(j.ww, j.wh, &j.pl, j.sw, j.sh);
        SYGL_TRACE(SYGL_TR_SWAP, 1);
        eglSwapBuffers(s->dpy, s->wsurf);
        SYGL_TRACE(SYGL_TR_SWAP_END, 1);
        pthread_mutex_lock(&KLock);
        kms_after_swap();
        pthread_mutex_unlock(&KLock);
        pthread_mutex_lock(&PfLock);
        PfBusy[j.slot] = 0;
        pthread_cond_broadcast(&PfCond);
        pthread_mutex_unlock(&PfLock);
        tr(TR_PT_DONE, j.slot);
        if (K.next) {
            kms_events_locked(0);       /* a finished flip frees its predecessor's buffer */
        }
    }
    return NULL;
}

/* the present thread's context (shared with the server's) and the thread; the server's thread keeps its own surface
   (--dummy-surface) and never binds the window again */
static int present_start(SyborgGlState *s)
{
    if (syborg_gl_nosurf == s->wsurf || syborg_gl_nosurf == EGL_NO_SURFACE) {
        fprintf(stderr, "glserver: --present-thread needs --dummy-surface and no --window-bound\n");
        return -1;
    }
    const EGLint attr[] = { EGL_CONTEXT_CLIENT_VERSION, s->es3 ? 3 : 2, EGL_NONE };
    PfCtx = eglCreateContext(s->dpy, syborg_gl_ext_cfg, s->ctx, attr);
    if (PfCtx == EGL_NO_CONTEXT) {
        fprintf(stderr, "glserver: present thread: no shared context (0x%x)\n", eglGetError());
        return -1;
    }
    PfState = s;
    syborg_gl_present_slot_wait = present_slot_wait;
    syborg_gl_present_frame = present_frame;
    pthread_t t;
    pthread_create(&t, NULL, present_thread, NULL);
    if (!Quiet) {
        fprintf(stderr, "glserver: present thread: swap and page flip off the server's thread\n");
    }
    return 0;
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
    if (WindowBound && s->wsurf) {
        /* --window-bound (Nokia N9 2026-12-02): every context draws with the panel's window bound, so a present needs
           no surface switch. PowerVR waited ~250 ms in eglMakeCurrent onto the window each frame (composition
           ~250 ms -> 5 ms) */
        syborg_gl_nosurf = s->wsurf;
    }
    eglMakeCurrent(s->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (PresentThread && s->wsurf && present_start(s)) {
        return -1;
    }
    return s->wsurf ? 0 : -1;
}

/* --selftest N: a 360x640 screen with a moving bar and a 1-pixel checker (sharp at an integer scale) */
static int kms_selftest(SyborgGlState *s, int frames)
{
    const uint32_t W = 360, H = 640;
    eglMakeCurrent(s->dpy, syborg_gl_nosurf, syborg_gl_nosurf, s->ctx);   /* as the device's work (--window-bound) */
    glGenFramebuffers(1, &s->scrFbo);
    glGenTextures(1, &s->scrTex);
    glBindTexture(GL_TEXTURE_2D, s->scrTex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    tex_clamp();             /* non-power-of-two: SGX samples it black otherwise */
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
        eglMakeCurrent(s->dpy, syborg_gl_nosurf, syborg_gl_nosurf, s->ctx);   /* as the device's work (--window-bound) */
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
        if (!getenv("SELFTEST_NOSUB")) {        /* N9 SGX bring-up: an upload into the render target each frame */
            glBindTexture(GL_TEXTURE_2D, s->scrTex);
            glTexSubImage2D(GL_TEXTURE_2D, 0, W - 84, H - 84, 64, 64, GL_RGBA, GL_UNSIGNED_BYTE, chk);
        }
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
                    kms_events_locked(0);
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
                    if (SYGL_DIAG && getenv("SYBORG_GL_STATS")) {
                        syborg_gl_print_ops();
                    }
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
    if (getenv("REPLAY_HOLD")) {        /* the last frame stays on the panel for N seconds (tools/hosted/n9 scangrab) */
        sleep(atoi(getenv("REPLAY_HOLD")));
    }
    if (SYGL_DIAG && getenv("SYBORG_GL_STATS")) {
        syborg_gl_print_ops();
    }
    if (SYGL_DIAG) {
        gls_kn_print();                 /* SYBORG_GL_X_KICKLOG: bridge calls by GL call */
    }
    if (SYGL_DIAG && (getenv("SYBORG_GL_STATS") || getenv("SYBORG_GL_COUNTS"))) {
        syborg_gl_print_counts();
    }
    g_free(in);
    g_free(rec);
    munmap((void *)m, st.st_size);
    close(fd);
    return 0;
}

/* --rt-priority N (host profile [glserver] rt_priority; Nokia N9, 2026-12-03): the server runs SCHED_FIFO at N, its
   threads made later (the input thread, the GPU driver's) inherit it. On a one-CPU host a request's bell then hands
   the CPU to the server at once, instead of the server queueing behind whatever Symbian thread ran next while the
   requester blocked (N9 menu scroll: requests that had to block 65-75/s -> 13/s, 10.5 -> 12.4 fps; runq of the
   server 20% -> 0). Safe only because the server never spins on one CPU (one_cpu(): every wait sleeps) and only
   with the kernel's RT throttling on (start.sh: sched_rt_runtime_us 950000), which is checked here: without it a
   fault in a wait loop would freeze the host, so the server stays in the normal class and says so. */
static void set_rt_priority(int prio)
{
    long rt = -1, per = -1;
    FILE *f = fopen("/proc/sys/kernel/sched_rt_runtime_us", "r");
    if (f) {
        if (fscanf(f, "%ld", &rt) != 1) {
            rt = -1;
        }
        fclose(f);
    }
    f = fopen("/proc/sys/kernel/sched_rt_period_us", "r");
    if (f) {
        if (fscanf(f, "%ld", &per) != 1) {
            per = -1;
        }
        fclose(f);
    }
    if (rt < 0 || per <= 0 || rt >= per) {
        fprintf(stderr, "glserver: --rt-priority %d refused: the kernel's RT throttling is off (sched_rt_runtime_us "
                "%ld of %ld); staying in the normal class\n", prio, rt, per);
        return;
    }
    struct sched_param sp = { .sched_priority = prio };
    if (sched_setscheduler(0, SCHED_FIFO, &sp)) {
        fprintf(stderr, "glserver: --rt-priority %d: %s; staying in the normal class\n", prio, strerror(errno));
        return;
    }
    if (!Quiet) {
        fprintf(stderr, "glserver: SCHED_FIFO priority %d (RT throttling %ld of %ld us)\n", prio, rt, per);
    }
}

/* ---- main */
static char *slurp_arg(const char *v) { return v ? g_strdup(v) : NULL; }

/* the sysfs backlight at pct percent of its max_brightness (the light service's rule: tools/hostbridge/services/
   _hostdev.py Backlight) */
static void backlight_pct(int pct)
{
    char p[512];
    long max = 0;
    if (!BacklightDir) {
        return;
    }
    snprintf(p, sizeof(p), "%s/max_brightness", BacklightDir);
    FILE *f = fopen(p, "r");
    if (!f || fscanf(f, "%ld", &max) != 1 || max <= 0) {
        fprintf(stderr, "glserver: backlight %s unreadable\n", p);
        if (f) {
            fclose(f);
        }
        return;
    }
    fclose(f);
    long v = ((long)pct * max + 50) / 100;
    v = pct > 0 && v < 1 ? 1 : v;
    snprintf(p, sizeof(p), "%s/brightness", BacklightDir);
    f = fopen(p, "w");
    if (!f || fprintf(f, "%ld\n", v) < 0) {
        fprintf(stderr, "glserver: cannot write %s\n", p);
    }
    if (f) {
        fclose(f);
    }
}

#define PANEL_DIM_DELAY_NS 500000000ll  /* a darker state applies after this (a quick off/on is no blink) */

/* the panel's state from the display light (GLCHAN_W_PANEL) and the frame buffer's partial mode (GLCHAN_W_PARTIAL):
   sygl_panel_state. A darker state waits PANEL_DIM_DELAY_NS (the 808 turns its display light off and on again within
   15 ms during start-up, QEMU session 2026-11-29: a DPMS cycle for that would flash the panel black); a lighter one
   applies at once. With a panel (kms): dark = DPMS off (frames released unshown); idle = DPMS on, the backlight at
   --idle-brightness, only the band drawn and the strip black (kms_overlay); lit = the whole screen, the light
   service sets the backlight. Without one only the words change (tests, the test VM). */
static void panel_tick(int kms)
{
    static int64_t dim_since;           /* when a darker state was first wanted (0: none pending) */
    uint32_t pw = ld(GLCHAN_W_PANEL), pm = ld(GLCHAN_W_PARTIAL);
    uint32_t ps = ld(GLCHAN_W_PARTIAL_START), pe = ld(GLCHAN_W_PARTIAL_END);
    if (pm != BandMode || ps != BandStart || pe != BandEnd) {
        BandStart = ps;
        BandEnd = pe;
        BandMode = pm;
#ifdef GLSERVER_KMS
        if (PanelShown == SYGL_PANEL_IDLE) {
            KmsRedraw = 1;              /* the band moved (every minute, burn-in): mask the shown frame again */
        }
#endif
    }
    int want = sygl_panel_state(pw == GLCHAN_PANEL_OFF, pm, PanelOled);
    if (want == PanelShown) {
        dim_since = 0;                  /* nothing to do, or a darker state taken back within the delay */
        if (pw != ld(GLCHAN_W_PANEL_DONE)) {
            st(GLCHAN_W_PANEL_DONE, pw);
        }
        if (!ld(GLCHAN_W_PANEL_SHOWN) && pw) {
            st(GLCHAN_W_PANEL_SHOWN, 1 + want);
        }
        return;
    }
    if (want > PanelShown) {
        if (!dim_since) {
            dim_since = now_ns();
        }
        if (now_ns() - dim_since < PANEL_DIM_DELAY_NS) {
            return;
        }
    }
    dim_since = 0;
    int was = PanelShown;
    PanelShown = want;
#ifdef GLSERVER_KMS
    if (kms) {
        if (want == SYGL_PANEL_DARK) {
            kms_panel(0);
        } else {
            if (was == SYGL_PANEL_DARK) {
                kms_panel(1);
            }
            KmsRedraw = 1;              /* the shown frame again: masked to the band, or whole with its strip */
        }
        if (want == SYGL_PANEL_IDLE) {
            backlight_pct(IdlePct);
        } else if (want == SYGL_PANEL_LIT && LitPct > 0) {
            backlight_pct(LitPct);
        }
    }
#endif
    (void)kms;
    (void)was;
    if (!Quiet) {
        static const char *nm[3] = { "lit", "idle (partial band only)", "dark" };
        fprintf(stderr, "glserver: panel %s (light %s, partial %s %u..%u)\n", nm[want],
                pw == GLCHAN_PANEL_OFF ? "off" : "on", pm & 1 ? "on" : "off", ps, pe);
    }
    st(GLCHAN_W_PANEL_DONE, pw);
    st(GLCHAN_W_PANEL_SHOWN, 1 + want);
}

#ifdef __ANDROID__
/* ---- android-hosted (docs/hosted-eka2/android/): this server is a thread of the app (android-hosted/app/src/main/cpp/
   hostedgl.c), not a process. It presents into the app's SurfaceView (present=window, present_window: the screen
   fitted to the window on the GPU, aspect kept, centred, black bars). One server serves many boots: the app asks for
   a device reset before it starts each new phone. The app's threads only post here; the server's loop (its GL
   thread) does the work and acknowledges. */
#include <android/native_window.h>
static pthread_mutex_t AndLock = PTHREAD_MUTEX_INITIALIZER;
static void *AndWin;                    /* the window posted by the app (a reference the server takes), */
static int AndWinPosted;                /* and whether one (or NULL: gone) waits */
static volatile uint32_t AndWinAsked, AndWinDone, AndResetAsked, AndResetDone, AndStop;

static int and_wait(volatile uint32_t *done, uint32_t want, int ms)
{
    for (int i = 0; i < ms && __atomic_load_n(done, __ATOMIC_ACQUIRE) != want; i++) {
        ring_server();
        usleep(1000);
    }
    return __atomic_load_n(done, __ATOMIC_ACQUIRE) == want;
}

/* the app's UI thread: a new window (w: a reference the server takes) or NULL (surfaceDestroyed). Waits until the
   server took it: after surfaceDestroyed returns, Android may free the old window. 1 when done, 0 on a timeout */
int glserver_android_window(void *w)
{
    pthread_mutex_lock(&AndLock);
    if (AndWinPosted && AndWin) {
        ANativeWindow_release(AndWin);  /* an older window the server never took */
    }
    AndWin = w;
    AndWinPosted = 1;
    uint32_t want = __atomic_add_fetch(&AndWinAsked, 1, __ATOMIC_ACQ_REL);
    pthread_mutex_unlock(&AndLock);
    return Chan ? and_wait(&AndWinDone, want, 1000) : 1;
}

/* before the app starts a new phone: the device as after a machine reset, the board's words of the channel cleared */
int glserver_android_reset(void)
{
    uint32_t want = __atomic_add_fetch(&AndResetAsked, 1, __ATOMIC_ACQ_REL);
    return Chan ? and_wait(&AndResetDone, want, 2000) : 1;
}

void glserver_android_stop(void)
{
    AndStop = 1;
    ring_server();
}

static void and_poll(SyborgGlState *s)
{
    uint32_t a = __atomic_load_n(&AndWinAsked, __ATOMIC_ACQUIRE);
    if (a != AndWinDone) {
        pthread_mutex_lock(&AndLock);
        void *w = AndWin;
        int posted = AndWinPosted;
        AndWin = NULL;
        AndWinPosted = 0;
        pthread_mutex_unlock(&AndLock);
        if (posted) {
            window_take(s, w);          /* drops the old surface first; clears the new one to black */
            if (w && s->scrFbo) {
                present_window(s);      /* the last frame again (a still screen composes nothing new) */
            }
            eglMakeCurrent(s->dpy, syborg_gl_nosurf, syborg_gl_nosurf, s->ctx);
        }
        __atomic_store_n(&AndWinDone, a, __ATOMIC_RELEASE);
    }
    a = __atomic_load_n(&AndResetAsked, __ATOMIC_ACQUIRE);
    if (a != AndResetDone) {
        syborg_gl_reset((DeviceState *)s);
        /* the next board attaches afresh: no bells, no direct reads until it says so (hgl.cpp HostedGlAttach) */
        static const int board_words[] = { GLCHAN_W_FEAT_BOARD, GLCHAN_W_BRD_WAITING, GLCHAN_W_AS_SEQ, GLCHAN_W_AS_PID,
                                           GLCHAN_W_BOARD_PID, GLCHAN_W_NONCE, GLCHAN_W_NONCE_VA, GLCHAN_W_PANEL,
                                           GLCHAN_W_PANEL_DONE };
        for (unsigned i = 0; i < sizeof board_words / sizeof board_words[0]; i++) {
            st(board_words[i], 0);
        }
        if (s->wsurf && s->wsurf != EGL_NO_SURFACE) {   /* the old phone's picture goes */
            eglMakeCurrent(s->dpy, s->wsurf, s->wsurf, s->ctx);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glClearColor(0, 0, 0, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            eglSwapBuffers(s->dpy, s->wsurf);
            eglMakeCurrent(s->dpy, syborg_gl_nosurf, syborg_gl_nosurf, s->ctx);
        }
        fprintf(stderr, "glserver: reset for a new phone\n");
        __atomic_store_n(&AndResetDone, a, __ATOMIC_RELEASE);
    }
}
#endif

int main(int argc, char **argv)
{
    const char *chan = NULL, *kms = NULL, *phone_shm = NULL, *keys_file = NULL, *buttons_file = NULL;
    int selftest = 0, rt_prio = 0, cpu_pin = -1, same_host = 0, replay_loops = 0, replay_fps = -1;
    const char *replay = NULL;
    int scr_w = 0, scr_h = 0, msaa_1x = -1;
    SyborgGlState *s = g_malloc0(sizeof(SyborgGlState));
    syborg_gl_instance_init(OBJECT(s));
    s->thread = false;                  /* GL on the request thread: the board waits for each request */
    s->gpu_mem_mb = 32;
    Stat = getenv("GLSTAT") != NULL;      /* busy and callback-wait time every 2 s on stderr */
    TraceFile = getenv("SYBORG_GL_TRACE");  /* the event ring, dumped on the phone's diagnosis word (see tr) */
    if (!SYGL_DIAG && (TraceFile || getenv("SYBORG_GL_STATS") || getenv("SYBORG_GL_COUNTS"))) {
        fprintf(stderr, "glserver: a release build (SYGL_DIAG=0): no trace, statistics or counts\n");
        TraceFile = NULL;
    }
    if (SYGL_DIAG && TraceFile && *TraceFile) {
        syborg_gl_trace = tr;
    } else {
        TraceFile = NULL;
    }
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
        else if (!strcmp(argv[i], "--rt-priority") && v) { rt_prio = atoi(v); i++; }
        else if (!strcmp(argv[i], "--replay") && v) { replay = v; i++; }
        else if (!strcmp(argv[i], "--replay-loop") && v) { replay_loops = atoi(v); i++; }
        else if (!strcmp(argv[i], "--replay-fps") && v) { replay_fps = atoi(v); i++; }
        else if (!strcmp(argv[i], "--vsync-hz") && v) { VsyncHz = atoi(v); i++; }
        else if (!strcmp(argv[i], "--kms")) { kms = v && v[0] == '/' ? (i++, v) : "/dev/dri/card0"; }
        else if (!strcmp(argv[i], "--selftest") && v) { selftest = atoi(v); i++; }
        else if (!strcmp(argv[i], "--phone-shm") && v) { phone_shm = v; i++; }
        else if (!strcmp(argv[i], "--keys") && v) { keys_file = v; i++; }
        else if (!strcmp(argv[i], "--buttons") && v) { buttons_file = v; i++; }
#ifdef GLSERVER_KMS                     /* the key strip and the touchscreen: panel only (an Android build has neither) */
        else if (!strcmp(argv[i], "--no-strip")) { StripOn = 0; }
        else if (!strcmp(argv[i], "--fit")) { syborg_gl_kms_fit = 1; }
        else if (!strcmp(argv[i], "--dummy-surface")) { DummySurface = 1; }
        else if (!strcmp(argv[i], "--window-bound")) { WindowBound = 1; }
        else if (!strcmp(argv[i], "--present-thread")) { PresentThread = 1; }
        else if (!strcmp(argv[i], "--compose-direct")) { syborg_gl_compose_direct = 1; }
        else if (!strcmp(argv[i], "--present-swap")) { syborg_gl_present_swap = 1; }
        else if (!strcmp(argv[i], "--deferred-swap")) { syborg_gl_deferred_swap = 1; }
        else if (!strcmp(argv[i], "--touch-transform") && v) {
            TouchXf.swap = !!strstr(v, "swap"); TouchXf.invx = !!strstr(v, "invx"); TouchXf.invy = !!strstr(v, "invy"); i++;
        }
#endif
        /* the host profile's panel (platform/hosts/<id>.toml, tools/hosted/host_panel.py): oled keeps the partial band
           lit at --idle-brightness percent (of --backlight's max_brightness) while the display light is off */
        else if (!strcmp(argv[i], "--panel") && v && (!strcmp(v, "oled") || !strcmp(v, "lcd"))) { PanelOled = !strcmp(v, "oled"); i++; }
        else if (!strcmp(argv[i], "--idle-brightness") && v && atoi(v) >= 1 && atoi(v) <= 100) { IdlePct = atoi(v); i++; }
        else if (!strcmp(argv[i], "--backlight") && v) { BacklightDir = v; i++; }
        else if (!strcmp(argv[i], "--lit-brightness") && v) { LitPct = atoi(v); i++; }
        else if (!strcmp(argv[i], "--same-host")) { same_host = 1; }  /* bells without --kms (tests) */
        else if (!strcmp(argv[i], "--swap-wait")) { QueuedSwap = 0; }
        else if (!strcmp(argv[i], "--flip-wait")) { QueueFlips = 0; }
        else if (!strcmp(argv[i], "--queued-swap")) { QueuedSwapForce = 1; }   /* without --kms (tests) */
        else if (!strcmp(argv[i], "--cpu") && v) { cpu_pin = atoi(v); i++; }    /* -1 auto (default), -2 none */
        else { fprintf(stderr, "usage: glserver --chan FILE [--identity F] [--egl-configs F] [--gpu-memory-mb N] [--msaa N] [--vsync-hz N] [--kms [DEV]] [--selftest N] [--phone-shm FILE] [--keys FILE] [--buttons FILE] [--no-strip] [--panel oled|lcd] [--idle-brightness PCT] [--lit-brightness PCT] [--backlight DIR] [--rt-priority N] [--replay JOURNAL [--replay-loop N]]\n"); return 2; }
    }
#ifdef GLSERVER_KMS
    if (rt_prio > 0) {
        set_rt_priority(rt_prio);
    }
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
    struct sigaction sa2 = { 0 };
    sa2.sa_handler = SYGL_DIAG ? on_usr2 : SIG_IGN; /* no SA_RESTART: a sleeping server wakes and applies it
                                                         (a release build ignores it: a stray signal must not kill it) */
    sigaction(SIGUSR2, &sa2, NULL);
    syborg_gl_keep_current = 1;         /* this thread does all GL: no release between kicks (syborg_gl.c) */
    syborg_gl_realize((DeviceState *)s, NULL);
#ifdef __ANDROID__
    g_free(s->present);
    s->present = g_strdup("window");    /* into the app's window; no read-back */
    if (!gl_init(s)) {
        fprintf(stderr, "glserver: no GLES context on this phone's EGL display\n");
        return 1;
    }
#endif
#ifdef GLSERVER_KMS
    if (kms && kms_start(s)) {
        return 1;
    }
    if (TraceFile && phone_shm) {
        int fd = open(phone_shm, O_RDONLY);
        void *m = fd >= 0 ? mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0) : MAP_FAILED;
        if (fd >= 0) {
            close(fd);
        }
        if (m != MAP_FAILED) {
            TraceShm = m;
            TraceSeen = TraceShm[0x80 / 4];     /* only a later bump dumps */
        } else {
            fprintf(stderr, "glserver: trace: cannot map %s: no dump trigger\n", phone_shm);
        }
    }
    if (kms && LitPct > 0) {
        backlight_pct(LitPct);          /* the panel starts lit: no state change sets it (--lit-brightness) */
    }
    if (kms && phone_shm) {
        input_start(phone_shm, keys_file, buttons_file);  /* its thread keeps every CPU: started before the pinning */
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
#ifdef __ANDROID__
        if (AndStop) {
            st(GLCHAN_W_SERVER_UP, 0);
            window_take(s, NULL);
            return 0;
        }
        and_poll(s);
#endif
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
        diag_skip_apply();
        uint32_t seq = ld(GLCHAN_W_REQ_SEQ);
        if (seq == seen) {
            if (ld(GLCHAN_W_MAGIC) != GLCHAN_MAGIC) {
                if (SYGL_DIAG && getenv("SYBORG_GL_STATS")) {
                    syborg_gl_print_ops();      /* as after a replay (tests: present_swap's restores) */
                }
                if (SYGL_DIAG && (getenv("SYBORG_GL_STATS") || getenv("SYBORG_GL_COUNTS"))) {
                    syborg_gl_print_counts();   /* the frames since the last 5 s line */
                }
                return 0;               /* the owner cleared the channel: the phone is gone */
            }
            if (SYGL_DIAG && TraceShm && __atomic_load_n(&TraceShm[0x80 / 4], __ATOMIC_ACQUIRE) != TraceSeen) {
                TraceSeen = TraceShm[0x80 / 4];
                trace_dump();           /* the phone's diagnosis word: dump with kn_efile's rings */
            }
            if (next_timer_ms() >= 0) {
                run_timers();
            }
#ifdef GLSERVER_KMS
            if (K.next) {
                kms_events_locked(0);   /* a finished flip frees its predecessor's buffer */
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
                syborg_gl_finish_swap();
            }
#endif
            panel_tick(kms != NULL);    /* the display light and the partial band -> lit / idle / dark */
            if (bells()) {
                /* spin ~100 us after the last request (they come in bursts), then sleep until rung: at most until
                   the next timer, 4 ms while a page flip is pending (its event frees a buffer), else 100 ms */
                static int64_t spin_from;
                if (idle == 1) {
                    spin_from = now_ns();
                }
                if (!one_cpu() && ((idle++ & 63) != 63 || now_ns() - spin_from < 100000)) {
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
        int64_t t_req = SYGL_DIAG && Stat ? now_ns() : 0;
        gs_cpu.env.ttbr0 = ld(GLCHAN_W_REQ_PID);
        MemTxAttrs at = { .user = ld(GLCHAN_W_REQ_USER) & 1 };
        uint32_t reg = ld(GLCHAN_W_REQ_REG);
        uint64_t v = 0;
        tr(TR_REQ, (reg >> 2) | (ld(GLCHAN_W_REQ_OP) == GLCHAN_REQ_READ ? 0x100 : 0) | ld(GLCHAN_W_REQ_PID) << 16);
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
        if (SYGL_DIAG && Stat) {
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
            tr(TR_PACE, next > t ? (uint32_t)((next - t) / 1000) : 0);
            while ((t = now_ns()) < next) {
                if (one_cpu() || next - t > 200000) {     /* one CPU: no busy tail (it would starve the board) */
                    struct timespec d = { 0, one_cpu() ? next - t : next - t - 150000 };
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
            tr(TR_PACE_END, 0);
            StPaced++;
        }
        st(GLCHAN_W_RESP_VALUE, (uint32_t)v);
        tr(TR_REQ_END, seq);
        st(GLCHAN_W_RESP_SEQ, seq);
        ring_board();                   /* a blocked requester's helper sleeps on its bell */
        /* --deferred-swap: the composed frame's swap (the GPU renders it, then the flip) after the answer, while the
           phone goes on; before the next request is read */
        syborg_gl_finish_swap();
    }
}
