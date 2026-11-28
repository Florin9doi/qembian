/* EABI run-time helpers for clang-built guest code (tools/clang/symbian-clang.sh sc_rt), in place of GCC's
 * libgcc: integer division and the 64-bit helpers clang calls on ARMv5 (no hardware divide), Linked statically, as libgcc was: raw ROM blobs
 * (sygl, gcebe) have no DLL to import these from; E32 images get them here too, like the GNU-ld builds.
 * Plain C (the 4-register returns in asm), host-testable: tests/clang_aeabi_rt_test.py builds this file
 * natively with SYRT_HOST_TEST and checks it against the host's arithmetic. */
typedef unsigned int u32;
typedef int s32;
typedef unsigned long long u64;
typedef long long s64;

#ifdef SYRT_HOST_TEST
#define SYRT(name) syrt_##name
#else
#define SYRT(name) name
#endif

/* shift-subtract division: the quotient, the remainder through *rem; x / 0 = 0 rem x (EABI leaves it to
 * __aeabi_[l]div0, which the Symbian runtime makes return 0; nothing here traps) */
u64 SYRT(syrt_udivmod64)(u64 n, u64 d, u64 *rem)
{
	u64 q = 0, r = 0;
	int i;
	if (d == 0) { if (rem) *rem = n; return 0; }
	if ((d >> 32) == 0 && (n >> 32) == 0) {
		u32 n32 = (u32)n, d32 = (u32)d, q32 = 0, r32 = 0;
		for (i = 31; i >= 0; i--) {
			r32 = (r32 << 1) | ((n32 >> i) & 1);
			if (r32 >= d32) { r32 -= d32; q32 |= 1u << i; }
		}
		if (rem) *rem = r32;
		return q32;
	}
	for (i = 63; i >= 0; i--) {
		r = (r << 1) | ((n >> i) & 1);
		if (r >= d) { r -= d; q |= 1ull << i; }
	}
	if (rem) *rem = r;
	return q;
}

static u32 udivmod32(u32 n, u32 d, u32 *rem)
{
	u32 q = 0, r = 0;
	int i;
	if (d == 0) { *rem = n; return 0; }
	for (i = 31; i >= 0; i--) {
		r = (r << 1) | ((n >> i) & 1);
		if (r >= d) { r -= d; q |= 1u << i; }
	}
	*rem = r;
	return q;
}

u32 SYRT(__aeabi_uidiv)(u32 n, u32 d) { u32 r; return udivmod32(n, d, &r); }
s32 SYRT(__aeabi_idiv)(s32 n, s32 d)
{
	u32 r, un = n < 0 ? 0u - (u32)n : (u32)n, ud = d < 0 ? 0u - (u32)d : (u32)d;
	u32 q = udivmod32(un, ud, &r);
	return (s32)(((n < 0) != (d < 0)) ? 0u - q : q);
}
/* {quotient, remainder} in r0, r1: a 64-bit return value is r0:r1 under the AAPCS */
u64 SYRT(__aeabi_uidivmod)(u32 n, u32 d) { u32 r; u32 q = udivmod32(n, d, &r); return ((u64)r << 32) | q; }
u64 SYRT(__aeabi_idivmod)(s32 n, s32 d)
{
	u32 r, un = n < 0 ? 0u - (u32)n : (u32)n, ud = d < 0 ? 0u - (u32)d : (u32)d;
	u32 q = udivmod32(un, ud, &r);
	if ((n < 0) != (d < 0)) q = 0u - q;
	if (n < 0) r = 0u - r;		/* the remainder has the dividend's sign */
	return ((u64)r << 32) | q;
}
s64 SYRT(syrt_ldivmod)(s64 n, s64 d, s64 *rem)
{
	u64 r, un = n < 0 ? 0ull - (u64)n : (u64)n, ud = d < 0 ? 0ull - (u64)d : (u64)d;
	u64 q = SYRT(syrt_udivmod64)(un, ud, &r);
	*rem = (s64)(n < 0 ? 0ull - r : r);
	return (s64)(((n < 0) != (d < 0)) ? 0ull - q : q);
}

u64 SYRT(__aeabi_llsl)(u64 v, int s) { return s >= 64 ? 0 : v << s; }
u64 SYRT(__aeabi_llsr)(u64 v, int s) { return s >= 64 ? 0 : v >> s; }
s64 SYRT(__aeabi_lasr)(s64 v, int s) { return s >= 64 ? (v < 0 ? -1 : 0) : v >> s; }
u64 SYRT(__aeabi_lmul)(u64 a, u64 b)
{
	u32 al = (u32)a, ah = (u32)(a >> 32), bl = (u32)b, bh = (u32)(b >> 32);
	u64 lo = (u64)al * bl;				/* 32x32 -> 64: umull, no helper */
	return lo + ((u64)(al * bh + ah * bl) << 32);
}
int SYRT(__aeabi_lcmp)(s64 a, s64 b) { return a < b ? -1 : a > b ? 1 : 0; }
int SYRT(__aeabi_ulcmp)(u64 a, u64 b) { return a < b ? -1 : a > b ? 1 : 0; }

#ifndef SYRT_HOST_TEST
/* GCC-style names some objects still reference */
u32 __udivsi3(u32 n, u32 d) __attribute__((alias("__aeabi_uidiv")));
s32 __divsi3(s32 n, s32 d) __attribute__((alias("__aeabi_idiv")));
u32 __umodsi3(u32 n, u32 d) { u32 r; udivmod32(n, d, &r); return r; }
s32 __modsi3(s32 n, s32 d) { return (s32)(__aeabi_idivmod(n, d) >> 32); }
u64 __udivdi3(u64 n, u64 d) { return syrt_udivmod64(n, d, 0); }
u64 __umoddi3(u64 n, u64 d) { u64 r; syrt_udivmod64(n, d, &r); return r; }
s64 __divdi3(s64 n, s64 d) { s64 r; return syrt_ldivmod(n, d, &r); }
s64 __moddi3(s64 n, s64 d) { s64 r; syrt_ldivmod(n, d, &r); return r; }

/* {quotient r0:r1, remainder r2:r3}: the remainder goes through the stack */
__attribute__((naked)) void __aeabi_uldivmod(void)
{
	__asm__ volatile(
		"push {r4, lr}\n"
		"sub sp, sp, #16\n"
		"add r4, sp, #8\n"
		"str r4, [sp]\n"		/* third argument (u64 *rem) goes on the stack */
		"bl syrt_udivmod64\n"
		"ldr r2, [sp, #8]\n"
		"ldr r3, [sp, #12]\n"
		"add sp, sp, #16\n"
		"pop {r4, pc}\n");
}
__attribute__((naked)) void __aeabi_ldivmod(void)
{
	__asm__ volatile(
		"push {r4, lr}\n"
		"sub sp, sp, #16\n"
		"add r4, sp, #8\n"
		"str r4, [sp]\n"
		"bl syrt_ldivmod\n"
		"ldr r2, [sp, #8]\n"
		"ldr r3, [sp, #12]\n"
		"add sp, sp, #16\n"
		"pop {r4, pc}\n");
}

#endif
