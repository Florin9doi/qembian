/* primbench: what the primitives the hosted kernel is built on cost on this CPU and Linux (N9 2026-12-02: an EKA2
   thread switch measured 64 us, a fast exec 2.2 us; which part is Linux, which is ours).
   Each line: ns per operation (best of 5 runs, CLOCK_MONOTONIC over many operations).
     clock_gettime   CLOCK_MONOTONIC (vDSO or a syscall, depending on the clocksource)
     getppid         a bare system call
     atomic          ldrex/strex add with dmb before and after (__e32_atomic_add_ord32's shape)
     tls             mrc TPIDRURO
     futex-pingpong  two threads hand a token over by futex wake/wait (one Linux switch per hand-over)
     sigsuspend-rt   a signal to a thread waiting in sigsuspend and its reply (the hosted interrupt path's shape)
     yield-pingpong  two threads alternating by sched_yield
   With -q US it holds a PM QoS CPU latency request (/dev/cpu_dma_latency) of US microseconds while it runs.
   Build: the toolchain of tools/hosted/n9/build-scangrab.sh (clang --target=arm-linux-gnueabihf, build/n9/sysroot,
   -lpthread); run: primbench [-q US] [iterations] */
#define _GNU_SOURCE
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/prctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static uint64_t now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + t.tv_nsec;
}

static int N = 20000;
static volatile uint32_t A;
static volatile int Tok, Stop;

static long futex(volatile int *a, int op, int v) { return syscall(SYS_futex, a, op, v, NULL, NULL, 0); }

static void *ponger(void *x)
{
    int me = (int)(intptr_t)x;
    for (;;) {
        while (Tok != me) {
            if (Stop) {
                return NULL;
            }
            futex(&Tok, FUTEX_WAIT_PRIVATE, !me);
        }
        Tok = !me;
        futex(&Tok, FUTEX_WAKE_PRIVATE, 1);
    }
}

static void *yielder(void *x)
{
    int me = (int)(intptr_t)x;
    while (!Stop) {
        while (Tok != me && !Stop) {
            sched_yield();
        }
        Tok = !me;
    }
    return NULL;
}

static volatile int Seq;
static pthread_t Waiter;
static void on_sig(int s) {}
static void *sigwaiter(void *x)
{
    sigset_t none, usr1;
    sigemptyset(&none);
    sigemptyset(&usr1);
    sigaddset(&usr1, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &usr1, NULL);    /* delivered only inside sigsuspend: none lost */
    while (!Stop) {
        sigsuspend(&none);
        __atomic_add_fetch(&Seq, 1, __ATOMIC_SEQ_CST);
        futex(&Seq, FUTEX_WAKE_PRIVATE, 1);
    }
    return NULL;
}

static uint32_t atomic_add(volatile uint32_t *a, uint32_t v)
{
    uint32_t old, tmp, fail;
    __asm__ volatile("dmb ish\n1: ldrex %0, [%3]\n add %1, %0, %4\n strex %2, %1, [%3]\n cmp %2, #0\n bne 1b\n dmb ish"
                     : "=&r"(old), "=&r"(tmp), "=&r"(fail) : "r"(a), "r"(v) : "cc", "memory");
    return old;
}

static void report(const char *name, uint64_t ns, int n) { printf("%-16s %8.0f ns\n", name, (double)ns / n); }

static uint64_t best(uint64_t a, uint64_t b) { return a < b ? a : b; }

int main(int argc, char **argv)
{
    int a = 1;
    if (argc > 2 && argv[1][0] == '-' && argv[1][1] == 'q') {
        int32_t us = atoi(argv[2]);
        FILE *q = fopen("/dev/cpu_dma_latency", "wb");
        if (!q || fwrite(&us, 4, 1, q) != 1 || fflush(q)) {
            perror("/dev/cpu_dma_latency");
            return 1;
        }
        printf("PM QoS: CPU latency <= %d us while running\n", us);
        a = 3;                                  /* the file stays open: the request holds until exit */
    }
    if (argc > a && argv[a][0] == '-' && argv[a][1] == 's') {
        /* -s: the hosted kernel's seccomp filter first (src/hosted/rt/arm/hrt_cpu.c hseccomp_trap_range, here over an
           empty range): what every system call of the phone process pays for it */
        struct sock_filter f[] = {
            { 0x20, 0, 0, 4 }, { 0x15, 1, 0, 0x40000028 }, { 0x06, 0, 0, 0x7fff0000 }, { 0x20, 0, 0, 8 },
            { 0x35, 0, 2, 0x70000004 }, { 0x35, 1, 0, 0x70001004 }, { 0x06, 0, 0, 0x00030000 }, { 0x06, 0, 0, 0x7fff0000 },
        };
        struct sock_fprog prog = { sizeof f / sizeof f[0], f };
        if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) || syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, 0, &prog)) {
            perror("seccomp");
            return 1;
        }
        printf("seccomp filter installed\n");
        a++;
    }
    if (argc > a + 1 && argv[a][0] == '-' && argv[a][1] == 'r') {
        /* -r PHYS...: the cost of reading device registers (a clock that is not running faults: only registers of
           modules known to be clocked, e.g. the 32k counter 0x48320010, the clockevent GPT1 0x48318028) */
        int fd = open("/dev/mem", O_RDONLY | O_SYNC);
        for (int k = a + 1; k < argc && fd >= 0; k++) {
            unsigned long pa = strtoul(argv[k], NULL, 0);
            volatile uint32_t *m = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, pa & ~4095ul);
            if (m == MAP_FAILED) {
                perror("mmap");
                return 1;
            }
            volatile uint32_t *r = m + (pa & 4095) / 4;
            uint32_t v0 = *r, s = 0;
            uint64_t t0 = now();
            for (int i = 0; i < N; i++) {
                s += *r;
            }
            uint64_t t1 = now();
            printf("read %08lx %8.0f ns (%08x -> %08x)\n", pa, (double)(t1 - t0) / N, v0, *r);
            A = s;
        }
        return 0;
    }
    if (argc > a) {
        N = atoi(argv[a]);
    }
    uint64_t b = ~0ull;
    for (int r = 0; r < 5; r++) {
        uint64_t t0 = now();
        for (int i = 0; i < N; i++) {
            now();
        }
        b = best(b, now() - t0);
    }
    report("clock_gettime", b, N);
    b = ~0ull;
    for (int r = 0; r < 5; r++) {
        uint64_t t0 = now();
        for (int i = 0; i < N; i++) {
            syscall(SYS_getppid);
        }
        b = best(b, now() - t0);
    }
    report("getppid", b, N);
    b = ~0ull;
    for (int r = 0; r < 5; r++) {
        uint64_t t0 = now();
        for (int i = 0; i < N * 10; i++) {
            atomic_add(&A, 1);
        }
        b = best(b, now() - t0);
    }
    report("atomic", b, N * 10);
    b = ~0ull;
    for (int r = 0; r < 5; r++) {
        uint64_t t0 = now();
        uint32_t s = 0;
        for (int i = 0; i < N * 10; i++) {
            uint32_t v;
            __asm__ volatile("mrc p15, 0, %0, c13, c0, 3" : "=r"(v));
            s += v;
        }
        b = best(b, now() - t0);
        A = s;
    }
    report("tls", b, N * 10);

    pthread_t th;
    b = ~0ull;
    for (int r = 0; r < 5; r++) {
        Tok = 0;
        Stop = 0;
        pthread_create(&th, NULL, ponger, (void *)1);
        uint64_t t0 = now();
        for (int i = 0; i < N; i++) {
            while (Tok != 0) {
                futex(&Tok, FUTEX_WAIT_PRIVATE, 1);
            }
            Tok = 1;
            futex(&Tok, FUTEX_WAKE_PRIVATE, 1);
        }
        b = best(b, now() - t0);
        Stop = 1;
        Tok = 1;
        futex(&Tok, FUTEX_WAKE_PRIVATE, 1);
        pthread_join(th, NULL);
    }
    report("futex-pingpong", b, 2 * N);   /* per hand-over */

    signal(SIGUSR1, on_sig);
    b = ~0ull;
    for (int r = 0; r < 3; r++) {
        Stop = 0;
        pthread_create(&Waiter, NULL, sigwaiter, NULL);
        usleep(10000);
        uint64_t t0 = now();
        int n = N / 4;
        for (int i = 0; i < n; i++) {
            int s = Seq;
            pthread_kill(Waiter, SIGUSR1);
            while (Seq == s) {
                futex(&Seq, FUTEX_WAIT_PRIVATE, s);
            }
        }
        b = best(b, (now() - t0) * 4);
        Stop = 1;
        pthread_kill(Waiter, SIGUSR1);
        pthread_join(Waiter, NULL);
    }
    report("sigsuspend-rt", b, N);

    b = ~0ull;
    for (int r = 0; r < 5; r++) {
        Tok = 0;
        Stop = 0;
        pthread_create(&th, NULL, yielder, (void *)1);
        uint64_t t0 = now();
        for (int i = 0; i < N; i++) {
            while (Tok != 0) {
                sched_yield();
            }
            Tok = 1;
        }
        b = best(b, now() - t0);
        Stop = 1;
        pthread_join(th, NULL);
    }
    report("yield-pingpong", b, 2 * N);
    return 0;
}
