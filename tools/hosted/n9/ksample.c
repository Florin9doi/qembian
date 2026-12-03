/* ksample (N9 measurement, 2026-12-03): where the CPU's time goes, kernel included, without perf (not on the phone)
   or syscall tracepoints (CONFIG_FTRACE_SYSCALLS off). A system-wide CPU-clock sampler through perf_event_open
   (CONFIG_PERF_EVENTS is on): each sample gives the thread, user or kernel, and for kernel samples the kernel call
   chain, resolved against /proc/kallsyms. Reports, for the run:
     - per thread (comm): samples, % of all, % of them in the kernel;
     - kernel leaf functions (where the kernel time is spent);
     - kernel "entry" frames: the outermost kernel function of each chain that names a syscall (sys_* / __arm_sys_* /
       ...), else the chain's outermost function (an exception or interrupt path: do_page_fault, ...);
     - kernel time by syscall: the user r7 at the sample (the EABI syscall number of a thread inside a syscall; a
       kernel sample outside a syscall, a fault or interrupt, shows whatever r7 held: read with the entry table),
       named from the kernel's syscall.tbl (build time). The ARM kernel's call chains stop at __sys_trace_return, so
       the syscall is not in them.
   Usage (root, on the phone): ksample SECONDS [HZ]      (default 5 s at 1000 Hz)
   Build: tools/hosted/n9/build-ksample.sh (static: runs outside the chroot) */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/perf_event.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include "ksample-sysnames.h"     /* static const char *SysName[]: generated from arch/arm/tools/syscall.tbl */

typedef struct { uint32_t a; char n[64]; } Sym;
static Sym *S;
static int NS;

static int symcmp(const void *x, const void *y)
{
    uint32_t a = ((const Sym *)x)->a, b = ((const Sym *)y)->a;
    return a < b ? -1 : a > b;
}

static void load_syms(void)
{
    FILE *f = fopen("/proc/kallsyms", "r");
    char line[256];
    int cap = 0;
    while (f && fgets(line, sizeof(line), f)) {
        unsigned long a;
        char t, n[128];
        if (sscanf(line, "%lx %c %127s", &a, &t, n) != 3 || !a || (t != 't' && t != 'T' && t != 'W' && t != 'w'))
            continue;
        if (NS == cap)
            S = realloc(S, (cap = cap ? cap * 2 : 65536) * sizeof(Sym));
        S[NS].a = (uint32_t)a;
        snprintf(S[NS].n, sizeof(S[NS].n), "%s", n);
        NS++;
    }
    if (f)
        fclose(f);
    qsort(S, NS, sizeof(Sym), symcmp);
}

static const char *sym(uint32_t ip)
{
    int lo = 0, hi = NS - 1, best = -1;
    while (lo <= hi) {
        int m = (lo + hi) / 2;
        if (S[m].a <= ip) {
            best = m;
            lo = m + 1;
        } else {
            hi = m - 1;
        }
    }
    return best >= 0 ? S[best].n : "?";
}

/* a small string -> count table */
typedef struct { char k[64]; uint64_t n, kern; } Ent;
typedef struct { Ent *e; int n, cap; } Tab;

static Ent *tab_get(Tab *t, const char *k)
{
    for (int i = 0; i < t->n; i++)
        if (!strcmp(t->e[i].k, k))
            return &t->e[i];
    if (t->n == t->cap)
        t->e = realloc(t->e, (t->cap = t->cap ? t->cap * 2 : 256) * sizeof(Ent));
    Ent *e = &t->e[t->n++];
    memset(e, 0, sizeof(*e));
    snprintf(e->k, sizeof(e->k), "%s", k);
    return e;
}

static int entcmp(const void *x, const void *y)
{
    uint64_t a = ((const Ent *)x)->n, b = ((const Ent *)y)->n;
    return a < b ? 1 : a > b ? -1 : 0;
}

static void comm_of_proc(uint32_t pid, uint32_t tid, char *out, size_t n);

/* thread names cached by tid (a /proc read per sample cost the sampler ~2.5% of the CPU) */
static void comm_of(uint32_t pid, uint32_t tid, char *out, size_t n)
{
    static struct { uint32_t tid; char c[32]; } cache[1024];
    unsigned h = tid % 1024;
    if (cache[h].tid != tid) {
        comm_of_proc(pid, tid, cache[h].c, sizeof(cache[h].c));
        cache[h].tid = tid;
    }
    snprintf(out, n, "%s", cache[h].c);
}

static void comm_of_proc(uint32_t pid, uint32_t tid, char *out, size_t n)
{
    char p[64];
    snprintf(p, sizeof(p), "/proc/%u/task/%u/comm", pid, tid);
    FILE *f = fopen(p, "r");
    if (!f || !fgets(out, n, f))
        snprintf(out, n, "tid%u", tid);
    else
        out[strcspn(out, "\n")] = 0;
    if (f)
        fclose(f);
}

static int is_syscall(const char *s)
{
    return !strncmp(s, "sys_", 4) || !strncmp(s, "__sys_", 6) || !strncmp(s, "__se_sys_", 9) ||
           !strncmp(s, "__do_sys_", 9) || !strncmp(s, "__arm_sys_", 10) || !strncmp(s, "ksys_", 5);
}

static void print_tab(const char *title, Tab *t, uint64_t total, int top)
{
    qsort(t->e, t->n, sizeof(Ent), entcmp);
    printf("%s\n", title);
    for (int i = 0; i < t->n && i < top; i++)
        printf("  %5.1f%%  %6llu  %s\n", 100.0 * t->e[i].n / total, (unsigned long long)t->e[i].n, t->e[i].k);
}

int main(int argc, char **argv)
{
    double secs = argc > 1 ? atof(argv[1]) : 5;
    int hz = argc > 2 ? atoi(argv[2]) : 1000;
    load_syms();
    struct perf_event_attr a;
    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.type = PERF_TYPE_SOFTWARE;
    a.config = PERF_COUNT_SW_CPU_CLOCK;
    a.freq = 1;
    a.sample_freq = hz;
    a.sample_type = PERF_SAMPLE_IP | PERF_SAMPLE_TID | PERF_SAMPLE_CALLCHAIN | PERF_SAMPLE_REGS_USER;
    a.sample_regs_user = 1ull << 7;          /* PERF_REG_ARM_R7: the syscall number */
    a.exclude_callchain_user = 1;
    a.disabled = 1;
    int fd = syscall(SYS_perf_event_open, &a, -1, 0, -1, 0);
    if (fd < 0) {
        fprintf(stderr, "ksample: perf_event_open: %s (perf_event_paranoid? root?)\n", strerror(errno));
        return 1;
    }
    size_t pg = sysconf(_SC_PAGESIZE), npg = 256;
    uint8_t *m = mmap(NULL, (npg + 1) * pg, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) {
        perror("ksample: mmap");
        return 1;
    }
    struct perf_event_mmap_page *h = (void *)m;
    uint8_t *data = m + pg;
    size_t dsz = npg * pg;
    Tab threads = { 0 }, leaf = { 0 }, entry = { 0 }, sysn = { 0 }, thsys = { 0 };
    uint64_t total = 0, kern = 0, lost = 0, idle = 0;
    struct timespec t0, t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    ioctl(fd, PERF_EVENT_IOC_ENABLE, 0);
    for (;;) {
        struct pollfd p = { fd, POLLIN, 0 };
        poll(&p, 1, 50);
        uint64_t head = __atomic_load_n(&h->data_head, __ATOMIC_ACQUIRE), tail = h->data_tail;
        while (tail < head) {
            struct perf_event_header eh;
            uint8_t rec[4096];
            for (size_t i = 0; i < sizeof(eh); i++)
                ((uint8_t *)&eh)[i] = data[(tail + i) % dsz];
            if (eh.size > sizeof(rec) || eh.size < sizeof(eh))
                break;
            for (size_t i = 0; i < eh.size; i++)
                rec[i] = data[(tail + i) % dsz];
            tail += eh.size;
            if (eh.type == PERF_RECORD_LOST) {
                lost += *(uint64_t *)(rec + sizeof(eh) + 8);
                continue;
            }
            if (eh.type != PERF_RECORD_SAMPLE)
                continue;
            const uint8_t *q = rec + sizeof(eh);
            uint64_t ip = *(const uint64_t *)q;
            uint32_t pid = *(const uint32_t *)(q + 8), tid = *(const uint32_t *)(q + 12);
            uint64_t nr = *(const uint64_t *)(q + 16);
            const uint64_t *cc = (const uint64_t *)(q + 24);
            int inkern = (eh.misc & PERF_RECORD_MISC_CPUMODE_MASK) == PERF_RECORD_MISC_KERNEL;
            total++;
            char c[64];
            if (tid == 0) {
                idle++;
                snprintf(c, sizeof(c), "[idle]");
            } else {
                comm_of(pid, tid, c, sizeof(c));
            }
            Ent *te = tab_get(&threads, c);
            te->n++;
            if (!inkern || tid == 0)
                continue;
            te->kern++;
            kern++;
            tab_get(&leaf, sym((uint32_t)ip))->n++;
            const char *outer = NULL, *sc = NULL;
            for (uint64_t i = 0; i < nr && i < 127; i++) {
                if (cc[i] >= PERF_CONTEXT_MAX)
                    continue;
                const char *s = sym((uint32_t)cc[i]);
                outer = s;
                if (is_syscall(s))
                    sc = s;
            }
            tab_get(&entry, sc ? sc : outer ? outer : "?")->n++;
            const uint64_t *ru = cc + nr;            /* REGS_USER: abi, then r7 */
            if (ru[0]) {
                uint32_t r7 = (uint32_t)ru[1];
                char b[64];
                if (r7 < sizeof(SysName) / sizeof(SysName[0]) && SysName[r7])
                    snprintf(b, sizeof(b), "%s (%u)", SysName[r7], r7);
                else
                    snprintf(b, sizeof(b), "r7=%u", r7);
                tab_get(&sysn, b)->n++;
                char tb[64];
                snprintf(tb, sizeof(tb), "%.20s %.40s", c, b);
                tab_get(&thsys, tb)->n++;
            }
        }
        __atomic_store_n(&h->data_tail, tail, __ATOMIC_RELEASE);
        clock_gettime(CLOCK_MONOTONIC, &t);
        if ((t.tv_sec - t0.tv_sec) + (t.tv_nsec - t0.tv_nsec) / 1e9 > secs)
            break;
    }
    ioctl(fd, PERF_EVENT_IOC_DISABLE, 0);
    if (!total)
        return 1;
    printf("ksample: %llu samples in %.1f s (lost %llu); idle %.1f%%, kernel %.1f%% of all\n",
           (unsigned long long)total, secs, (unsigned long long)lost, 100.0 * idle / total, 100.0 * kern / total);
    qsort(threads.e, threads.n, sizeof(Ent), entcmp);
    printf("threads (%% of all, %% of the thread in the kernel)\n");
    for (int i = 0; i < threads.n && i < 20; i++)
        printf("  %5.1f%%  kern %3.0f%%  %s\n", 100.0 * threads.e[i].n / total,
               threads.e[i].n ? 100.0 * threads.e[i].kern / threads.e[i].n : 0, threads.e[i].k);
    print_tab("kernel by entry (syscall, else the chain's outermost function), % of all samples", &entry, total, 30);
    print_tab("kernel leaf functions, % of all samples", &leaf, total, 30);
    print_tab("kernel time by syscall (user r7), % of all samples", &sysn, total, 25);
    print_tab("kernel time by thread and syscall, % of all samples", &thsys, total, 30);
    return 0;
}
