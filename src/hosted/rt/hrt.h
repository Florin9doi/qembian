// hrt: the hosted-EKA2 freestanding runtime for 32-bit ARM (AArch32 EL0) Linux processes.
// No libc: raw Linux EABI syscalls (number in r7, svc #0), a tiny printf, a test-check helper.
// It is the base of the hosted kernel's test programs (src/hosted/tests) and later of the hosted
// nanokernel itself, which must own signals, TLS registers and the address space without a libc
// getting in the way. docs/hosted-eka2/.
#pragma once
#include <stdint.h>
#include <stdarg.h>

#ifdef __cplusplus
extern "C" {
#endif

// per CPU (rt/arm, rt/a64: -I picks one): size_t, system call numbers and stub, Linux structure layouts
#include "hrt_cpu.h"


// ---- memory ----
enum { PROT_NONE = 0, PROT_READ = 1, PROT_WRITE = 2, PROT_EXEC = 4,
       MAP_SHARED = 1, MAP_PRIVATE = 2, MAP_FIXED = 0x10, MAP_ANONYMOUS = 0x20,
       MAP_NORESERVE = 0x4000, MAP_POPULATE = 0x8000, MAP_FIXED_NOREPLACE = 0x100000 };
void *hmmap(void *addr, size_t len, int prot, int flags, int fd, uint32_t off);
static inline int hmemfd(const char *name) { return hsys(SYS_memfd_create, name, 0); }

void *memcpy(void *d, const void *s, size_t n);
void *memmove(void *d, const void *s, size_t n);
void *memset(void *d, int c, size_t n);
int memcmp(const void *a, const void *b, size_t n);
size_t strlen(const char *s);
int strcmp(const char *a, const char *b);

// ---- process / thread ----
__attribute__((noreturn)) void hexit(int code);
static inline int hgetpid(void) { return hsys(SYS_getpid); }
static inline int hgettid(void) { return hsys(SYS_gettid); }
int hwait(int pid);                                           // exit code, or 128+signal
// a raw thread sharing the address space; fn runs on its own stack, returns -> thread exits.
// *ctid is cleared and futex-woken when it exits (CLONE_CHILD_CLEARTID).
int hthread(int (*fn)(void *), void *arg, void *stack, size_t stacksize, volatile int *ctid);
// as hthread, the new thread's CPUs set to aCpus (0: inherited). hthread uses hthread_helper_cpus (lxhost HPIN: the
// host helper threads stay off the CPU the nanothreads are pinned to)
int hthread_on(int (*fn)(void *), void *arg, void *stack, size_t stacksize, volatile int *ctid, uint32_t cpus);
extern uint32_t hthread_helper_cpus;
void hthread_join(volatile int *ctid);

// ---- futex (shared, i.e. without FUTEX_PRIVATE: works across processes on shared memory) ----
enum { FUTEX_WAIT = 0, FUTEX_WAKE = 1, FUTEX_PRIVATE = 128 };
static inline int hfutex_wait(volatile int *a, int v) { return hsys(SYS_futex, a, FUTEX_WAIT, v, 0); }
static inline int hfutex_wake(volatile int *a, int n) { return hsys(SYS_futex, a, FUTEX_WAKE, n); }
// wait at most aUs microseconds (returns -110 ETIMEDOUT on timeout)
static inline int hfutex_wait_us(volatile int *a, int v, uint32_t aUs) {
	htimespec ts = { (int32_t)(aUs / 1000000), (int32_t)(aUs % 1000000) * 1000 };
	return hsys(SYS_futex, a, FUTEX_WAIT, v, &ts);
}

// private futexes (keyed by the process's address space: a cheaper lookup than the shared key by backing page):
// the hosted kernel's hand-overs, interrupt and device threads, all in one Linux process (docs/hosted-eka2/
// future.md 2.2; back to shared ones with one Linux process per Symbian process). Thread join stays shared:
// Linux wakes the clear-tid word with a shared wake.
static inline int hpfutex_wait(volatile int *a, int v) { return hsys(SYS_futex, a, FUTEX_WAIT | FUTEX_PRIVATE, v, 0); }
static inline int hpfutex_wake(volatile int *a, int n) { return hsys(SYS_futex, a, FUTEX_WAKE | FUTEX_PRIVATE, n); }
static inline int hpfutex_wait_us(volatile int *a, int v, uint32_t aUs) {
	htimespec ts = { (int32_t)(aUs / 1000000), (int32_t)(aUs % 1000000) * 1000 };
	return hsys(SYS_futex, a, FUTEX_WAIT | FUTEX_PRIVATE, v, &ts);
}

// ---- time ----
uint64_t hnow_ns(void);                                       // monotonic ns (generic timer, else syscall)
uint64_t hnow_ns_syscall(void);                               // CLOCK_MONOTONIC through the syscall
uint64_t hcounter(void);                                      // the generic timer count (CNTVCT)
uint32_t hcounter_freq(void);                                 // its frequency (CNTFRQ), 0 if unknown
void hsleep_us(uint32_t us);

enum { SIGILL = 4, SIGTRAP = 5, SIGABRT = 6, SIGBUS = 7, SIGKILL = 9, SIGUSR1 = 10, SIGSEGV = 11,
       SIGUSR2 = 12, SIGALRM = 14, SIGTERM = 15, SIGCHLD = 17, SIGSYS = 31 };
typedef void (*hsighandler)(int, hsiginfo *, hucontext *);
int hsigaction(int sig, hsighandler h, uint32_t extra_flags);  // SA_SIGINFO|SA_RESTORER always set
enum { SA_NODEFER = 0x40000000, SA_ONSTACK = 0x08000000, SA_RESTART = 0x10000000 };
int hsigunblock(int sig);


// ---- environment (htest --env NAME=VALUE / --trace MASK) ----
const char *hgetenv(const char *name);
uint32_t hgetenv_hex(const char *name, uint32_t dflt);

// ---- output ----
void hwrite(int fd, const void *p, size_t n);
int hvsnprintf(char *buf, size_t n, const char *fmt, va_list ap);
int hsnprintf(char *buf, size_t n, const char *fmt, ...);
void hprintf(const char *fmt, ...);                           // to fd 1, one write per call

// ---- test checks: "  ok <what>" / "  FAIL <what>" lines, the runner counts them ----
extern int htest_failures;
#define HCHECK(cond, ...) htest_check(!!(cond), __LINE__, __VA_ARGS__)
void htest_check(int ok, int line, const char *fmt, ...);
int htest_done(void);                                         // exit code: 0 all ok, 1 otherwise
void htest_note(const char *fmt, ...);                        // "  note ..." (measurements)

int main(int argc, char **argv);

#ifdef __cplusplus
}
#endif
