// hrt per-CPU part: 32-bit ARM (Linux EABI). The EABI helpers, mmap2, the generic timer through CP15, the ARM
// sigaction layout, seccomp on AUDIT_ARCH_ARM. Moved unchanged from hrt.c (hosted-arm64 P1 split).
#include "hrt.h"

#include "hrt_div.h"

void __aeabi_memcpy(void *d, const void *s, size_t n) { memcpy(d, s, n); }
void __aeabi_memcpy4(void *d, const void *s, size_t n) { memcpy(d, s, n); }
void __aeabi_memcpy8(void *d, const void *s, size_t n) { memcpy(d, s, n); }
void __aeabi_memmove(void *d, const void *s, size_t n) { memmove(d, s, n); }
void __aeabi_memset(void *d, size_t n, int c) { memset(d, c, n); }
void __aeabi_memset4(void *d, size_t n, int c) { memset(d, c, n); }
void __aeabi_memclr(void *d, size_t n) { memset(d, 0, n); }
void __aeabi_memclr4(void *d, size_t n) { memset(d, 0, n); }
void __aeabi_memclr8(void *d, size_t n) { memset(d, 0, n); }

// 32-bit division helpers: the compiler calls them on CPUs without sdiv/udiv (ARMv7-A Cortex-A8: the Nokia N9 host,
// htest.py --host-arm32). Shift and subtract from the divisor's top bit. uidivmod/idivmod return the quotient in r0
// and the remainder in r1: a 64-bit return value (AAPCS: low word r0). Division by zero gives 0 (Symbian code checks
// divisors itself; the EABI's __aeabi_idiv0 would only trap).
static inline uint32_t hrt_udiv32(uint32_t n, uint32_t d, uint32_t *rem) {
	uint32_t q = 0, r = 0;
	if (!d) { *rem = 0; return 0; }
	if (d > n) { *rem = n; return 0; }
	int top = 31 - __builtin_clz(n);
	for (int i = top; i >= 0; i--) {
		r = (r << 1) | ((n >> i) & 1);
		if (r >= d) { r -= d; q |= 1u << i; }
	}
	*rem = r;
	return q;
}
uint32_t __aeabi_uidiv(uint32_t n, uint32_t d) { uint32_t r; return hrt_udiv32(n, d, &r); }
uint64_t __aeabi_uidivmod(uint32_t n, uint32_t d) { uint32_t r, q = hrt_udiv32(n, d, &r); return q | (uint64_t)r << 32; }
int32_t __aeabi_idiv(int32_t n, int32_t d) {
	uint32_t r, q = hrt_udiv32(n < 0 ? -(uint32_t)n : (uint32_t)n, d < 0 ? -(uint32_t)d : (uint32_t)d, &r);
	return (n < 0) != (d < 0) ? -(int32_t)q : (int32_t)q;
}
uint64_t __aeabi_idivmod(int32_t n, int32_t d) {
	uint32_t r, q = hrt_udiv32(n < 0 ? -(uint32_t)n : (uint32_t)n, d < 0 ? -(uint32_t)d : (uint32_t)d, &r);
	int32_t sq = (n < 0) != (d < 0) ? -(int32_t)q : (int32_t)q, sr = n < 0 ? -(int32_t)r : (int32_t)r;
	return (uint32_t)sq | (uint64_t)(uint32_t)sr << 32;
}

// returns {quotient in r0:r1, remainder in r2:r3}
__attribute__((naked)) void __aeabi_uldivmod(void) {
	__asm__ volatile(
		"push {r4, lr}\n"
		"sub sp, sp, #16\n"
		"mov r4, sp\n"
		"push {r2, r3}\n"           // d on the stack as the 3rd/4th argument words
		"mov r3, r1\n"
		"mov r2, r0\n"
		"mov r0, r4\n"              // struct return pointer
		"bl hrt_udivmod64_s\n"
		"add sp, sp, #8\n"
		"ldm sp, {r0, r1, r2, r3}\n"
		"add sp, sp, #16\n"
		"pop {r4, pc}\n");
}
hu64qr hrt_udivmod64_s(uint64_t n, uint64_t d) { return udivmod64(n, d); }

// signed 64-bit division: quotient r0:r1, remainder r2:r3 (truncating, remainder has the dividend's sign)
typedef struct { int64_t q, r; } hs64qr;
hs64qr hrt_divmod64_s(int64_t n, int64_t d) {
	uint64_t un = n < 0 ? -(uint64_t)n : (uint64_t)n, ud = d < 0 ? -(uint64_t)d : (uint64_t)d;
	hu64qr x = udivmod64(un, ud);
	hs64qr y = { (int64_t)x.q, (int64_t)x.r };
	if ((n < 0) != (d < 0)) y.q = -y.q;
	if (n < 0) y.r = -y.r;
	return y;
}
__attribute__((naked)) void __aeabi_ldivmod(void) {
	__asm__ volatile(
		"push {r4, lr}\n"
		"sub sp, sp, #16\n"
		"mov r4, sp\n"
		"push {r2, r3}\n"
		"mov r3, r1\n"
		"mov r2, r0\n"
		"mov r0, r4\n"
		"bl hrt_divmod64_s\n"
		"add sp, sp, #8\n"
		"ldm sp, {r0, r1, r2, r3}\n"
		"add sp, sp, #16\n"
		"pop {r4, pc}\n");
}

// MAP_FIXED_NOREPLACE on kernels older than 4.17 (Android 10 phones: 4.9, 4.14): they ignore the flag and take the
// address as a hint, so a taken place gave a mapping elsewhere (leaked; mcodeseg.cpp expects EEXIST). Here that case
// becomes what 4.17+ does: nothing mapped, -EEXIST. Newer kernels never return another address for this flag.
void *hmmap(void *addr, size_t len, int prot, int flags, int fd, uint32_t off) {
	long r = hsys(SYS_mmap2, addr, len, prot, flags, fd, off >> 12);
	if ((flags & MAP_FIXED_NOREPLACE) && addr && (unsigned long)r < -4096ul && (void *)r != addr) {
		hsys(SYS_munmap, r, len);
		return (void *)-17L;            /* -EEXIST */
	}
	return (void *)r;
}

// HOSTED_NO_GENERIC_TIMER (htest.py --host-arm32): a CPU without the ARM generic timer (Cortex-A8, the Nokia N9):
// the c14 reads are undefined there (bug 2026-12-02: kn_efile died of SIGILL at its first clock read). Frequency 0
// makes hnow_ns (hrt.c) use clock_gettime.
uint64_t hcounter(void) {
#ifdef HOSTED_NO_GENERIC_TIMER
	return 0;
#endif
	uint32_t lo, hi;
	__asm__ volatile(".inst 0xf57ff06f\n mrrc p15, 1, %0, %1, c14" : "=r"(lo), "=r"(hi));	// isb (encoded: the runtime also builds for armv6k, tools/xlat/capture.py)
	return ((uint64_t)hi << 32) | lo;
}

uint32_t hcounter_freq(void) {
#ifdef HOSTED_NO_GENERIC_TIMER
	return 0;
#endif
	uint32_t f;
	__asm__ volatile("mrc p15, 0, %0, c14, c0, 0" : "=r"(f));
	return f;
}

void hrt_restorer(void);
enum { SA_SIGINFO = 4, SA_RESTORER = 0x04000000 };
int hsigaction(int sig, hsighandler h, uint32_t extra) {
	struct { void *handler; uint32_t flags; void *restorer; uint32_t mask[2]; } sa = {
		(void *)h, SA_SIGINFO | SA_RESTORER | extra, (void *)hrt_restorer, { 0, 0 } };
	return hsys(SYS_rt_sigaction, sig, &sa, 0, 8);
}

// ---- seccomp ----
struct hbpf { uint16_t code; uint8_t jt, jf; uint32_t k; };
int hseccomp_trap_range(uint32_t lo, uint32_t hi) {
	// seccomp_data: nr @0, arch @4, instruction_pointer @8 (the address after the svc)
	struct hbpf f[] = {
		{ 0x20, 0, 0, 4 },                    // ld arch
		{ 0x15, 1, 0, 0x40000028 },           // jeq AUDIT_ARCH_ARM ? +1 : allow
		{ 0x06, 0, 0, 0x7fff0000 },           // ret ALLOW
		{ 0x20, 0, 0, 8 },                    // ld ip (low word)
		{ 0x35, 0, 2, lo + 4 },               // jge lo+4 ? next : allow
		{ 0x35, 1, 0, hi + 4 },               // jge hi+4 ? allow : trap
		{ 0x06, 0, 0, 0x00030000 },           // ret TRAP
		{ 0x06, 0, 0, 0x7fff0000 },           // ret ALLOW
	};
	struct { uint16_t len; uint16_t pad; struct hbpf *f; } prog = { sizeof f / sizeof f[0], 0, f };
	int r = hsys(SYS_prctl, 38 /* PR_SET_NO_NEW_PRIVS */, 1, 0, 0, 0);
	if (r) return r;
	return hsys(SYS_seccomp, 1 /* SECCOMP_SET_MODE_FILTER */, 0, &prog);
}

