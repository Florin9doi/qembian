/* kickcount (N9 measurement, 2026-12-03): LD_PRELOAD into the GL server beside drmname-shim. Counts the PowerVR
   services bridge calls (DRM driver ioctls carrying a bridge package, or type 'g' ioctls: TA/3D kicks, transfers, syncs...) by number in
   qk_counts[], which glserver's measurement build reads (dlsym) to say which of its commands made the GPU submit
   (SYBORG_GL_X_KICKLOG=1: one line per command with the calls it caused). Measurement only: not in the bundle.
   KICKCOUNT_PROFILE=1 (2026-12-03): also a wait profile of the process's main thread (the GL server's request loop),
   printed to stderr every 5 s: wall, the thread's own CPU, time inside the PowerVR bridge calls by number (73
   EVENT_OBJECT_WAIT: the CPU waiting for the GPU), in poll() (the panel's page-flip events) and in futex waits (the
   channel's bell: waiting for the guest's next request; also TI's own locks). Time in calls is wall time, so a call
   that sleeps counts its sleep.
   Build: tools/hosted/n9/build-kickcount.sh */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdarg.h>
#include <stdint.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

volatile uint32_t qk_counts[256];
volatile uint64_t qk_wait_ns;           /* time in EVENT_OBJECT_WAIT (73), every thread: glserver's measurement build
                                           reads it (dlsym) to say which GL call waited for the GPU and how long */

static int prof = -1;
static pid_t main_tid;
static uint64_t ns_ioctl[256], ns_poll, ns_futex, n_futex, n_poll, t_last, cpu_last;

static uint64_t ns(clockid_t c)
{
    struct timespec t;
    clock_gettime(c, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + t.tv_nsec;
}

static int on_main(void)
{
    if (prof < 0) {
        prof = getenv("KICKCOUNT_PROFILE") != NULL;
        main_tid = getpid();
    }
    return prof && syscall(SYS_gettid) == main_tid;
}

static void report(uint64_t now)
{
    uint64_t cpu = ns(CLOCK_THREAD_CPUTIME_ID);
    if (!t_last) {
        t_last = now;
        cpu_last = cpu;
        return;
    }
    if (now - t_last < 5000000000ull)
        return;
    double w = (now - t_last) / 1e6, sum = 0;
    char top[256] = "";
    int k = 0;
    for (int round = 0; round < 4; round++) {               /* the four bridge calls with the most time */
        int best = -1;
        for (int i = 0; i < 256; i++)
            if (ns_ioctl[i] && (best < 0 || ns_ioctl[i] > ns_ioctl[best]))
                best = i;
        if (best < 0)
            break;
        k += snprintf(top + k, sizeof(top) - k, " %d:%.0f", best, ns_ioctl[best] / 1e6);
        sum += ns_ioctl[best];
        ns_ioctl[best] = 0;
    }
    for (int i = 0; i < 256; i++) {
        sum += ns_ioctl[i];
        ns_ioctl[i] = 0;
    }
    fprintf(stderr, "kickprof: per %.0f ms wall: cpu %.0f ms, bridge %.0f ms (top%s), poll %.0f ms (%llu), "
            "futex %.0f ms (%llu)\n", w, (cpu - cpu_last) / 1e6, sum / 1e6, top, ns_poll / 1e6,
            (unsigned long long)n_poll, ns_futex / 1e6, (unsigned long long)n_futex);
    ns_poll = ns_futex = n_poll = n_futex = 0;
    t_last = now;
    cpu_last = cpu;
}

int poll(struct pollfd *f, nfds_t n, int timeout)
{
    static int (*real)(struct pollfd *, nfds_t, int);
    if (!real)
        real = (int (*)(struct pollfd *, nfds_t, int))dlsym(RTLD_NEXT, "poll");
    if (!on_main())
        return real(f, n, timeout);
    uint64_t a = ns(CLOCK_MONOTONIC);
    int r = real(f, n, timeout);
    uint64_t b = ns(CLOCK_MONOTONIC);
    ns_poll += b - a;
    n_poll++;
    report(b);
    return r;
}

long syscall(long nr, ...)
{
    static long (*real)(long, ...);
    if (!real)
        real = (long (*)(long, ...))dlsym(RTLD_NEXT, "syscall");
    va_list ap;
    va_start(ap, nr);
    long a1 = va_arg(ap, long), a2 = va_arg(ap, long), a3 = va_arg(ap, long), a4 = va_arg(ap, long),
         a5 = va_arg(ap, long), a6 = va_arg(ap, long);
    va_end(ap);
    if (nr != SYS_futex || !on_main())
        return real(nr, a1, a2, a3, a4, a5, a6);
    uint64_t a = ns(CLOCK_MONOTONIC);
    long r = real(nr, a1, a2, a3, a4, a5, a6);
    uint64_t b = ns(CLOCK_MONOTONIC);
    ns_futex += b - a;
    n_futex++;
    report(b);
    return r;
}

int ioctl(int fd, unsigned long cmd, ...)
{
    static int (*real)(int, unsigned long, ...);
    if (!real)
        real = (int (*)(int, unsigned long, ...))dlsym(RTLD_NEXT, "ioctl");
    va_list ap;
    va_start(ap, cmd);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    /* openpvrsgx is a DRM driver: a bridge call is a driver ioctl (type 'd', number >= DRM_COMMAND_BASE 0x40) whose
       argument starts with the bridge package's ui32BridgeID (_IOWR('g', index, ...): the low byte is the index) */
    if (((cmd >> 8) & 0xff) == 'd' && (cmd & 0xff) >= 0x40 && arg) {
        const uint32_t *pkg = (const uint32_t *)arg;
        qk_counts[pkg[0] & 0xff]++;
        /* SGX_DOKICK (90): which kicks end a scene (a 3D pass). The package's hParamIn (word 2) points to
           PVRSRV_BRIDGE_IN_DOKICK: hDevCookie, then SGX_CCB_KICK; its bLastInScene at 0x1ec, bFirstKickOrResume at
           0x1e8, the whole input 0x29c bytes (arm32 offsets of the 1.17 headers with SUPPORT_SGX_NEW_STATUS_VALS,
           compiled with clang; the input size is checked (word 4), a mismatch counts in 202) [verified for the size
           only: that TI's user space was built with the same layout is inferred from it]. 200: scene ends,
           201: first kicks of a scene. */
        if ((pkg[0] & 0xff) == 90) {
            const uint8_t *in = (const uint8_t *)(uintptr_t)pkg[2];
            if (pkg[4] == 0x29c && in) {
                qk_counts[200] += *(const uint32_t *)(in + 4 + 0x1ec) != 0;
                qk_counts[201] += *(const uint32_t *)(in + 4 + 0x1e8) != 0;
            } else {
                qk_counts[202]++;
            }
        }
    }
    else if (((cmd >> 8) & 0xff) == 'g')
        qk_counts[cmd & 0xff]++;
    if (((cmd >> 8) & 0xff) == 'd' && (cmd & 0xff) >= 0x40 && arg && (*(const uint32_t *)arg & 0xff) == 73) {
        uint64_t a = ns(CLOCK_MONOTONIC);
        int r = real(fd, cmd, arg);
        uint64_t b = ns(CLOCK_MONOTONIC);
        __atomic_fetch_add(&qk_wait_ns, b - a, __ATOMIC_RELAXED);   /* the GL server's present thread waits too */
        if (on_main()) {
            ns_ioctl[73] += b - a;
            report(b);
        }
        return r;
    }
    if (!on_main())
        return real(fd, cmd, arg);
    uint64_t a = ns(CLOCK_MONOTONIC);
    int r = real(fd, cmd, arg);
    uint64_t b = ns(CLOCK_MONOTONIC);
    if (((cmd >> 8) & 0xff) == 'd' && (cmd & 0xff) >= 0x40 && arg)
        ns_ioctl[*(const uint32_t *)arg & 0xff] += b - a;
    else
        ns_ioctl[255] += b - a;                 /* other ioctls (DRM KMS, ...) */
    report(b);
    return r;
}
