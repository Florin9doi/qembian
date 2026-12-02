// t_checkcost (arm64 ILP32; hosted-arm64 P0.6, plan section 3.4): the price of the translator's guest access check on
// this CPU. A memory-heavy loop shaped like translated ARM code (guest address = host address, a 32-bit register
// zero-extended, base 0) runs in three forms:
//   plain     ldr / add / str / add / loop                       (access=trusted)
//   checked   cmp+b.hs before each of the two accesses           (access=checked, no elision)
//   elided    one cmp+b.hs per base register value (the store reuses the load's check)
// and the slow-downs are printed. Worst case: 2 of 5 instructions access memory; ARM code has fewer.
// The limit is a register compared unsigned (as the kernel boundary 0xC6000000 of plan 3.4 would be); the buffer is in
// the image at 0xD00..., so the limit here is 0xffff0000: never crossed, same instructions.
#include "hrt.h"

static uint32_t Buf[16384] __attribute__((aligned(64)));

static uint64_t RunPlain(uint32_t n) {
	uint64_t t0 = hcounter();
	for (uint32_t r = 0; r < n; r++) {
		uint32_t a = (uint32_t)Buf, e = a + sizeof Buf;
		__asm__ volatile(
			"1: ldr w3, [%x0]\n add w3, w3, #1\n str w3, [%x0]\n add %w0, %w0, #4\n cmp %w0, %w1\n b.lo 1b\n"
			: "+r"(a) : "r"(e) : "x3", "cc", "memory");
	}
	return hcounter() - t0;
}

static uint64_t RunChecked(uint32_t n, uint32_t limit) {
	uint64_t t0 = hcounter();
	for (uint32_t r = 0; r < n; r++) {
		uint32_t a = (uint32_t)Buf, e = a + sizeof Buf;
		__asm__ volatile(
			"1: cmp %w0, %w2\n b.hs 9f\n ldr w3, [%x0]\n add w3, w3, #1\n cmp %w0, %w2\n b.hs 9f\n str w3, [%x0]\n"
			" add %w0, %w0, #4\n cmp %w0, %w1\n b.lo 1b\n b 8f\n9: brk #1\n8:\n"
			: "+r"(a) : "r"(e), "r"(limit) : "x3", "cc", "memory");
	}
	return hcounter() - t0;
}

static uint64_t RunElided(uint32_t n, uint32_t limit) {
	uint64_t t0 = hcounter();
	for (uint32_t r = 0; r < n; r++) {
		uint32_t a = (uint32_t)Buf, e = a + sizeof Buf;
		__asm__ volatile(
			"1: cmp %w0, %w2\n b.hs 9f\n ldr w3, [%x0]\n add w3, w3, #1\n str w3, [%x0]\n"
			" add %w0, %w0, #4\n cmp %w0, %w1\n b.lo 1b\n b 8f\n9: brk #1\n8:\n"
			: "+r"(a) : "r"(e), "r"(limit) : "x3", "cc", "memory");
	}
	return hcounter() - t0;
}

int main(int argc, char **argv) {
	(void)argc; (void)argv;
	uint32_t limit = 0xffff0000u, n = 400;
	uint64_t best[3] = { ~0ull, ~0ull, ~0ull };
	for (int i = 0; i < 7; i++) {		// best of 7 each, interleaved
		uint64_t t;
		if ((t = RunPlain(n)) < best[0]) best[0] = t;
		if ((t = RunChecked(n, limit)) < best[1]) best[1] = t;
		if ((t = RunElided(n, limit)) < best[2]) best[2] = t;
	}
	uint32_t f = hcounter_freq();
	uint64_t accesses = 2ull * n * (sizeof Buf / 4);
	HCHECK(Buf[0] == 7u * 3 * n, "every form did the work (%u)", Buf[0]);
	htest_note("plain   %u ps/access", (uint32_t)(best[0] * 1000000000ull / f * 1000 / accesses));
	htest_note("checked %u ps/access, +%u%% over plain", (uint32_t)(best[1] * 1000000000ull / f * 1000 / accesses),
	           (uint32_t)((best[1] - best[0]) * 100 / best[0]));
	htest_note("elided  %u ps/access, +%u%% over plain", (uint32_t)(best[2] * 1000000000ull / f * 1000 / accesses),
	           (uint32_t)((best[2] - best[0]) * 100 / best[0]));
	return htest_done();
}
