/* nu_sys.h: raw Linux system calls for the nucleus (LP64, arm64). Private to src/hosted/nucleus. */
#ifndef NU_SYS_H
#define NU_SYS_H
#include <stdint.h>

enum {
	NU_SYS_openat = 56, NU_SYS_close = 57, NU_SYS_lseek = 62, NU_SYS_read = 63, NU_SYS_write = 64,
	NU_SYS_pread64 = 67, NU_SYS_exit = 93, NU_SYS_exit_group = 94, NU_SYS_futex = 98, NU_SYS_sched_yield = 124,
	NU_SYS_rt_sigprocmask = 135, NU_SYS_munmap = 215, NU_SYS_mmap = 222, NU_SYS_mprotect = 226,
	NU_SYS_prlimit64 = 261, NU_SYS_ftruncate = 46, NU_SYS_fallocate = 47, NU_SYS_madvise = 233, NU_SYS_memfd_create = 279, NU_SYS_pwrite64 = 68,
	NU_SYS_unlinkat = 35, NU_SYS_sched_setaffinity = 122, NU_SYS_sched_getaffinity = 123, NU_SYS_tgkill = 131,
	NU_SYS_sigaltstack = 132, NU_SYS_rt_sigaction = 134, NU_SYS_uname = 160, NU_SYS_getpid = 172, NU_SYS_getuid = 174,
	NU_SYS_gettid = 178, NU_SYS_clone = 220,
};
enum { NU_PROT_NONE = 0, NU_PROT_READ = 1, NU_PROT_WRITE = 2, NU_PROT_EXEC = 4 };
enum { NU_MAP_SHARED = 1, NU_MAP_PRIVATE = 2, NU_MAP_FIXED = 0x10, NU_MAP_ANONYMOUS = 0x20,
       NU_MAP_NORESERVE = 0x4000, NU_MAP_FIXED_NOREPLACE = 0x100000 };
#define NU_AT_FDCWD (-100)

static inline int64_t nu_sys6(int64_t n, int64_t a, int64_t b, int64_t c, int64_t d, int64_t e, int64_t f)
{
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
#ifdef NU_SYS_HOOK	/* tests (tests/nu_map_harness.c): every system call through a hook that can fail chosen ones */
static int64_t NU_SYS_HOOK(int64_t n, int64_t a, int64_t b, int64_t c, int64_t d, int64_t e, int64_t f);
#define nu_sys(n, a, b, c, d, e, f) NU_SYS_HOOK((n), (int64_t)(a), (int64_t)(b), (int64_t)(c), (int64_t)(d), (int64_t)(e), (int64_t)(f))
#else
#define nu_sys(n, a, b, c, d, e, f) nu_sys6((n), (int64_t)(a), (int64_t)(b), (int64_t)(c), (int64_t)(d), (int64_t)(e), (int64_t)(f))
#endif

#endif
