// hrt per-CPU part: arm64 with the ILP32 data model (the hosted kernel as native arm64 code, hosted-arm64 project,
// docs/hosted-eka2/arm64/plan.md 3.2). Included by hrt.h (htest --arch a64: -I rt/a64).
//
// The process is an ordinary 64-bit Linux process: the generic (asm-generic/unistd.h) system call table, LP64
// structure layouts, 64-bit time. This code is ILP32 (pointers and long are 32 bits), so every Linux structure
// that holds a pointer, a long or a time value is written out here with explicit 64-bit fields. System call
// arguments are zero-extended into the 64-bit registers (pointers, unsigned values; signed int arguments are read by
// Linux from the low 32 bits, so that is right for them too); a signed 64-bit argument needs hsys64.
// Memory is not Linux's to place: the nucleus (src/hosted/nucleus) owns the low 4 GB, so hmmap/hmunmap are host
// calls into it (rt/a64/hrt_cpu.c).
#pragma once
#include <stdint.h>

#define HRT_CPU_A64 1

// as Symbian's own headers (dla.h, symcpp.h) and the ARM EABI: GCC's ILP32 size_t would be `unsigned long`
// (same size, another C++ type: operator new and mem* declarations would not match). hosted-arm64 hacks.md.
typedef unsigned int size_t;
typedef int ptrdiff_t;
#ifndef NULL
#define NULL 0
#endif

enum {
	SYS_ioctl = 29, SYS_ftruncate = 46, SYS_openat = 56, SYS_close = 57, SYS_lseek = 62, SYS_read = 63,
	SYS_write = 64, SYS_pread64 = 67, SYS_exit = 93, SYS_exit_group = 94, SYS_waitid = 95, SYS_futex = 98,
	SYS_nanosleep = 101, SYS_clock_gettime = 113, SYS_sched_setaffinity = 122, SYS_sched_getaffinity = 123,
	SYS_sched_yield = 124, SYS_kill = 129, SYS_tgkill = 131, SYS_sigaltstack = 132, SYS_rt_sigaction = 134,
	SYS_rt_sigprocmask = 135, SYS_rt_sigreturn = 139, SYS_prctl = 167, SYS_getpid = 172, SYS_gettid = 178,
	SYS_munmap = 215, SYS_clone = 220, SYS_mmap = 222, SYS_mprotect = 226, SYS_wait4 = 260,
	SYS_process_vm_readv = 270, SYS_process_vm_writev = 271, SYS_seccomp = 277, SYS_memfd_create = 279,
	SYS_mknodat = 33, SYS_mkdirat = 34, SYS_unlinkat = 35, SYS_renameat = 38, SYS_renameat2 = 276, SYS_fallocate = 47, SYS_pwrite64 = 68,
	SYS_socketpair = 199, SYS_recvfrom = 207, SYS_madvise = 233,
	SYS_execve = 221, SYS_socket = 198, SYS_bind = 200, SYS_listen = 201, SYS_connect = 203, SYS_sendto = 206,
	SYS_setsockopt = 208, SYS_shutdown = 210, SYS_accept4 = 242,
};

static inline long hsys6(long n, long a, long b, long c, long d, long e, long f) {
	register uint64_t x0 __asm__("x0") = (uint32_t)a;
	register uint64_t x1 __asm__("x1") = (uint32_t)b;
	register uint64_t x2 __asm__("x2") = (uint32_t)c;
	register uint64_t x3 __asm__("x3") = (uint32_t)d;
	register uint64_t x4 __asm__("x4") = (uint32_t)e;
	register uint64_t x5 __asm__("x5") = (uint32_t)f;
	register uint64_t x8 __asm__("x8") = (uint32_t)n;
	__asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8) : "memory");
	return (long)(int64_t)x0;		// -errno fits; no call returns a 64-bit address here (hmmap: the nucleus)
}
#define hsys(n, ...) hsys_n(n, ##__VA_ARGS__, 0, 0, 0, 0, 0, 0)
#define hsys_n(n, a, b, c, d, e, f, ...) hsys6((n), (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f))
// full 64-bit arguments (offsets, signed longs)
static inline int64_t hsys64(int64_t n, int64_t a, int64_t b, int64_t c, int64_t d, int64_t e, int64_t f) {
	register int64_t x0 __asm__("x0") = a;
	register int64_t x1 __asm__("x1") = b;
	register int64_t x2 __asm__("x2") = c;
	register int64_t x3 __asm__("x3") = d;
	register int64_t x4 __asm__("x4") = e;
	register int64_t x5 __asm__("x5") = f;
	register int64_t x8 __asm__("x8") = n;
	__asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8) : "memory");
	return x0;
}

static inline int hfork(void) { return hsys(SYS_clone, 17 /* SIGCHLD */, 0, 0, 0, 0); }
#define HMAP_FAILED(p) ((uint32_t)(p) > 0xfffff000u)
int hmunmap(void *a, size_t n);				// back to the nucleus's reservation
// protection of user memory and "discard" (the pages read as zeros again: a decommit): through the nucleus, which
// changes its guest view too (guest-base addressing)
int hprotect(uint32_t a, uint32_t n, int prot);
int hdiscard(uint32_t a, uint32_t n);
// 64-bit file offsets: one register each (hsys64; hsys would zero-extend 32 bits)
static inline int hftruncate(int fd, uint64_t n) { return (int)hsys64(SYS_ftruncate, fd, (int64_t)n, 0, 0, 0, 0); }
static inline int hpread(int fd, void *b, uint32_t n, uint64_t pos) {
	return (int)hsys64(SYS_pread64, fd, (uint32_t)b, n, (int64_t)pos, 0, 0);
}
static inline int hpwrite(int fd, const void *b, uint32_t n, uint64_t pos) {
	return (int)hsys64(SYS_pwrite64, fd, (uint32_t)b, n, (int64_t)pos, 0, 0);
}
static inline int64_t hlseek(int fd, int64_t off, int whence) { return hsys64(SYS_lseek, fd, off, whence, 0, 0, 0); }
static inline int hfallocate(int fd, int mode, uint64_t off, uint64_t len) {
	return (int)hsys64(SYS_fallocate, fd, mode, (int64_t)off, (int64_t)len, 0, 0);
}

// struct __kernel_timespec (64-bit time); struct timeval of a 64-bit process (SO_RCVTIMEO, SO_SNDTIMEO)
typedef struct { int64_t s, ns; } htimespec;
typedef struct { int64_t s, us; } htimeval;
// execve with this ILP32 code's 4-byte pointer arrays: Linux reads 8-byte ones (rt/a64/hrt_cpu.c)
int hexecve(const char *path, const char *const *argv, const char *const *envp);

// ---- signals: the arm64 LP64 layouts (arch/arm64/include/uapi/asm/{sigcontext,ucontext}.h), as Linux writes them
// on the (low) signal stack ----
typedef struct {
	uint64_t fault_address;
	uint64_t regs[31];		// x0..x30
	uint64_t sp, pc, pstate;
	uint8_t reserved[4096] __attribute__((aligned(16)));	// FP/SIMD state records (fpsimd_context first)
} hsigcontext;
typedef struct {
	uint64_t uc_flags, uc_link;
	uint64_t ss_sp; int32_t ss_flags; int32_t ss_pad; uint64_t ss_size;	// stack_t
	uint64_t sigmask;		// sigset_t: 8 bytes ...
	uint8_t sigmask_pad[120];	// ... padded to 1024 bits by the kernel's ucontext
	hsigcontext mc __attribute__((aligned(16)));
} hucontext;
typedef struct {
	int si_signo, si_errno, si_code, si_pad;
	union {
		struct { uint64_t addr; } fault;				// SIGSEGV/SIGILL/SIGBUS: si_addr
		struct { uint64_t call_addr; int syscall; uint32_t arch; } sys;	// SIGSYS
		uint32_t pad[28];
	};
} hsiginfo;

// sched_setaffinity with a 32-CPU mask: Linux wants a multiple of sizeof(long) = 8 bytes from a 64-bit process
static inline int hrt_setaffinity(int tid, uint32_t cpus) {
	uint64_t m = cpus;
	return hsys(SYS_sched_setaffinity, tid, sizeof m, &m);
}
int hrt_getaffinity(int tid, uint32_t *cpus);
int hsigaltstack(void *base, size_t size);

// ---- host calls into the nucleus (src/hosted/nucleus/nu.h): 64-bit code addresses, fixed-width arguments ----
struct nu_table;
extern const struct nu_table *hrt_nucleus;	// set by _start (rt/a64/start.S)
int64_t nu_call7(uint64_t fn, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f, uint64_t g);	// start.S
// the profiling timer (ITIMER_PROF), period = value = aUs microseconds; struct itimerval of a 64-bit process
static inline int hrt_setitimer_prof(uint32_t aUs) {
	struct { int64_t is, iu, vs, vu; } it = { 0, aUs, 0, aUs };
	return hsys(103 /* setitimer */, 2 /* ITIMER_PROF */, &it, 0);
}
// struct iovec of a 64-bit process (process_vm_readv/writev)
typedef struct { uint64_t b, n; } hiovec;
static inline hiovec hiov(void *p, size_t n) { hiovec v = { (uint32_t)p, n }; return v; }
