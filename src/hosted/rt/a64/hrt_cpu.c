// hrt per-CPU part: arm64 ILP32 (hosted-arm64). Memory through the nucleus, the generic timer through the arm64
// system registers, the LP64 sigaction layout, the process entry from the nucleus's table.
#include "hrt.h"
#include "../../nucleus/nu.h"

const struct nu_table *hrt_nucleus;

void *hmmap(void *addr, size_t len, int prot, int flags, int fd, uint32_t off) {
	const struct nu_table *t = hrt_nucleus;
	int64_t r = nu_call7(t->map, t->ctx, (uint32_t)addr, len, (uint32_t)prot, (uint32_t)flags, (uint64_t)(int64_t)fd, off);
	if (r < 0)
		return (void *)(uint32_t)r;	// -errno: HMAP_FAILED, as from Linux
	if ((uint64_t)r >= NU_LOW_TOP)
		return (void *)(uint32_t)-14;	// cannot happen: the nucleus maps inside the reservation only (EFAULT)
	return (void *)(uint32_t)r;
}

int hmunmap(void *a, size_t n) {
	const struct nu_table *t = hrt_nucleus;
	return (int)nu_call7(t->unmap, t->ctx, (uint32_t)a, n, 0, 0, 0, 0);
}

// the generic timer's virtual count and frequency (EL0 access enabled by Linux for the vDSO)
uint64_t hcounter(void) {
	uint64_t v;
	__asm__ volatile("isb\n mrs %0, cntvct_el0" : "=r"(v));
	return v;
}

uint32_t hcounter_freq(void) {
	uint64_t f;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
	return (uint32_t)f;
}

// struct sigaction of a 64-bit process: handler, flags (unsigned long), restorer, mask (8 bytes)
void hrt_restorer(void);
enum { SA_SIGINFO = 4, SA_RESTORER = 0x04000000 };
int hsigaction(int sig, hsighandler h, uint32_t extra) {
	struct { uint64_t handler, flags, restorer, mask; } sa = {
		(uint32_t)h, SA_SIGINFO | SA_RESTORER | extra, (uint32_t)&hrt_restorer, 0 };
	return hsys(SYS_rt_sigaction, sig, &sa, 0, 8);
}

int hrt_getaffinity(int tid, uint32_t *cpus) {
	uint64_t m = 0;
	int r = hsys(SYS_sched_getaffinity, tid, sizeof m, &m);
	*cpus = (uint32_t)m;
	return r < 0 ? r : 0;
}

// stack_t of a 64-bit process
int hsigaltstack(void *base, size_t size) {
	struct { uint64_t sp; int32_t flags, pad; uint64_t size; } ss = { (uint32_t)base, 0, 0, size };
	return hsys(SYS_sigaltstack, &ss, 0);
}

int hrt_main(int argc, char **argv, char **envp);	// hrt.c
int hrt_a64_main(const struct nu_table *t) {
	if (t->magic != NU_TABLE_MAGIC || t->version != NU_TABLE_VERSION || t->size != sizeof(struct nu_table))
		return 125;
	hrt_nucleus = t;
	return hrt_main((int)t->argc, (char **)t->argv, (char **)t->envp);
}

// The one libgcc helper the kernel needs on arm64 (there is no ILP32 libgcc): with -mgeneral-regs-only GCC cannot count
// bits with NEON's cnt and calls these for __builtin_popcount{,ll} (atomics.cpp __e32_bit_count_*). [verified P1]
int __popcountsi2(uint32_t v) {
	v = v - ((v >> 1) & 0x55555555u);
	v = (v & 0x33333333u) + ((v >> 2) & 0x33333333u);
	return (int)((((v + (v >> 4)) & 0x0f0f0f0fu) * 0x01010101u) >> 24);
}
int __popcountdi2(uint64_t v) {
	return __popcountsi2((uint32_t)v) + __popcountsi2((uint32_t)(v >> 32));
}

// execve: Linux reads argv/envp as arrays of 8-byte pointers in a 64-bit process; this code's are 4 bytes
int hexecve(const char *path, const char *const *argv, const char *const *envp) {
	uint64_t a[33], e[65];
	int n = 0;
	for (; argv && argv[n] && n < 32; ++n)
		a[n] = (uint32_t)argv[n];
	a[n] = 0;
	n = 0;
	for (; envp && envp[n] && n < 64; ++n)
		e[n] = (uint32_t)envp[n];
	e[n] = 0;
	return hsys(SYS_execve, path, a, e);
}

int hprotect(uint32_t a, uint32_t n, int prot) {
	const struct nu_table *t = hrt_nucleus;
	return (int)nu_call7(t->protect, t->ctx, a, n, (uint32_t)prot, 0, 0, 0);
}

int hdiscard(uint32_t a, uint32_t n) {
	const struct nu_table *t = hrt_nucleus;
	return (int)nu_call7(t->discard, t->ctx, a, n, 0, 0, 0, 0);
}
