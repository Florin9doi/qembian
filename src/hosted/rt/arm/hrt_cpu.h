// hrt per-CPU part: 32-bit ARM (AArch32 EL0, Linux EABI). Included by hrt.h (htest: -I rt/arm).
// The Linux structures here have the ARM (or arm64 compat) layout.
#pragma once
#include <stddef.h>
#include <stdint.h>

#define HRT_CPU_ARM 1

// ---- Linux ARM EABI syscall numbers (arch/arm/tools/syscall.tbl) ----
enum {
	SYS_exit = 1, SYS_fork = 2, SYS_read = 3, SYS_write = 4, SYS_open = 5, SYS_close = 6,
	SYS_getpid = 20, SYS_kill = 37, SYS_munmap = 91, SYS_clone = 120, SYS_mprotect = 125,
	SYS_sched_yield = 158, SYS_nanosleep = 162, SYS_prctl = 172, SYS_rt_sigreturn = 173,
	SYS_rt_sigaction = 174, SYS_rt_sigprocmask = 175, SYS_mmap2 = 192, SYS_gettid = 224,
	SYS_futex = 240, SYS_exit_group = 248, SYS_tgkill = 268, SYS_waitid = 280,
	SYS_openat = 322, SYS_wait4 = 114, SYS_clock_gettime = 263,
	SYS_seccomp = 383, SYS_memfd_create = 385, SYS_process_vm_readv = 376,
	SYS_ioctl = 54, SYS_madvise = 220, SYS_sched_getaffinity = 242, SYS_socketpair = 288, SYS_recvfrom = 292,
	SYS_mknodat = 324, SYS_mkdirat = 323, SYS_unlinkat = 328, SYS_renameat = 329, SYS_renameat2 = 382,
	SYS_execve = 11, SYS_socket = 281, SYS_bind = 282, SYS_connect = 283, SYS_listen = 284, SYS_sendto = 290,
	SYS_shutdown = 293, SYS_setsockopt = 294, SYS_accept4 = 366,
	SYS_ARM_cacheflush = 0x0f0002, SYS_ARM_set_tls = 0x0f0005, SYS_ARM_get_tls = 0x0f0006,
};

static inline long hsys6(long n, long a, long b, long c, long d, long e, long f) {
	register long r0 __asm__("r0") = a;
	register long r1 __asm__("r1") = b;
	register long r2 __asm__("r2") = c;
	register long r3 __asm__("r3") = d;
	register long r4 __asm__("r4") = e;
	register long r5 __asm__("r5") = f;
	register long r7 __asm__("r7") = n;
	__asm__ volatile("svc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3), "r"(r4), "r"(r5), "r"(r7) : "memory");
	return r0;
}
#define hsys(n, ...) hsys_n(n, ##__VA_ARGS__, 0, 0, 0, 0, 0, 0)
#define hsys_n(n, a, b, c, d, e, f, ...) hsys6((n), (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f))

static inline int hfork(void) { return hsys(SYS_fork); }
#define HMAP_FAILED(p) ((uint32_t)(p) > 0xfffff000u)
static inline int hmunmap(void *a, size_t n) { return hsys(SYS_munmap, a, n); }
// protection of user memory, and "discard": the pages read as zeros again (a decommit). arm64 routes both through the
// nucleus so its guest view changes too (rt/a64)
static inline int hprotect(uint32_t a, uint32_t n, int prot) { return hsys(SYS_mprotect, a, n, prot); }
static inline int hdiscard(uint32_t a, uint32_t n) { return hsys(SYS_madvise, a, n, 4 /* MADV_DONTNEED */); }
// 64-bit file offsets: the EABI passes them in an even/odd register pair (the *64 calls have a pad argument)
static inline int hftruncate(int fd, uint64_t n) { return hsys(194 /* ftruncate64 */, fd, 0, (uint32_t)n, (uint32_t)(n >> 32)); }
static inline int hpread(int fd, void *b, uint32_t n, uint64_t pos) {
	return hsys(180 /* pread64 */, fd, b, n, 0, (uint32_t)pos, (uint32_t)(pos >> 32));
}
static inline int hpwrite(int fd, const void *b, uint32_t n, uint64_t pos) {
	return hsys(181 /* pwrite64 */, fd, b, n, 0, (uint32_t)pos, (uint32_t)(pos >> 32));
}
static inline int64_t hlseek(int fd, int64_t off, int whence) {
	int64_t r = 0;
	long e = hsys(140 /* _llseek */, fd, (uint32_t)((uint64_t)off >> 32), (uint32_t)off, &r, whence);
	return e < 0 ? e : r;
}
static inline int hfallocate(int fd, int mode, uint64_t off, uint64_t len) {
	return hsys(352 /* fallocate */, fd, mode, (uint32_t)off, (uint32_t)(off >> 32), (uint32_t)len, (uint32_t)(len >> 32));
}

// struct timespec of the 32-bit ABI (futex, nanosleep, clock_gettime); struct timeval (SO_RCVTIMEO, SO_SNDTIMEO)
typedef struct { int32_t s, ns; } htimespec;
typedef struct { int32_t s, us; } htimeval;
static inline int hexecve(const char *path, const char *const *argv, const char *const *envp) {
	return hsys(SYS_execve, path, argv, envp);
}

// ---- signals (ARM compat ucontext layout, arch/arm/include/asm/ucontext.h) ----
typedef struct {
	uint32_t trap_no, error_code, oldmask;
	uint32_t r[11];         // r0..r10
	uint32_t fp, ip, sp, lr, pc, cpsr, fault_address;
} hsigcontext;
typedef struct {
	uint32_t uc_flags, uc_link;
	uint32_t ss_sp, ss_flags, ss_size;
	hsigcontext mc;
	uint32_t sigmask[32];   // sigset_t (128 bytes in the kernel's compat ucontext)
} hucontext;
typedef struct {
	int si_signo, si_errno, si_code;
	union {
		struct { uint32_t addr; } fault;              // SIGSEGV/SIGILL/SIGBUS: si_addr
		struct { uint32_t call_addr; int syscall; uint32_t arch; } sys;  // SIGSYS
		uint32_t pad[29];
	};
} hsiginfo;


// ---- seccomp: an svc instruction (ARM, 4 bytes) at an address in [lo, hi) raises SIGSYS instead of
// making a Linux syscall (si_call_addr = the address after it); every other svc goes through ----
int hseccomp_trap_range(uint32_t lo, uint32_t hi);

// sched_setaffinity with a 32-CPU mask (hthread_on, lxhost.cpp HPIN)
static inline int hrt_setaffinity(int tid, uint32_t cpus) { return hsys(241 /* sched_setaffinity */, tid, sizeof cpus, &cpus); }
static inline int hrt_getaffinity(int tid, uint32_t *cpus) { return hsys(242 /* sched_getaffinity */, tid, sizeof *cpus, cpus) < 0 ? -1 : 0; }
// stack_t of the 32-bit ABI
static inline int hsigaltstack(void *base, size_t size) {
	struct { void *sp; int flags; uint32_t size; } ss = { base, 0, size };
	return hsys(186 /* sigaltstack */, &ss, 0);
}
// the profiling timer (ITIMER_PROF), period = value = aUs microseconds; struct itimerval of the 32-bit ABI
static inline int hrt_setitimer_prof(uint32_t aUs) {
	struct { int32_t is, iu, vs, vu; } it = { 0, (int32_t)aUs, 0, (int32_t)aUs };
	return hsys(104 /* setitimer */, 2 /* ITIMER_PROF */, &it, 0);
}
// struct iovec of the 32-bit ABI (process_vm_readv/writev)
typedef struct { void *b; uint32_t n; } hiovec;
static inline hiovec hiov(void *p, size_t n) { hiovec v = { p, n }; return v; }
