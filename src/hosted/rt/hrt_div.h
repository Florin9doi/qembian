// hrt private: 64-bit division by shift and subtract (no CPU divide for 64 bits on ARM32). Inlined where used
// (hrt.c printf and time, rt/arm/hrt_cpu.c EABI helpers), as before the per-CPU split.
#pragma once
#include <stdint.h>

// 64-bit unsigned division (EABI helper; the CPU has 32-bit sdiv/udiv only)
typedef struct { uint64_t q, r; } hu64qr;
static inline hu64qr udivmod64(uint64_t n, uint64_t d) {
	hu64qr x = { 0, 0 };
	if (!d) return x;
	for (int i = 63; i >= 0; i--) {
		x.r = (x.r << 1) | ((n >> i) & 1);
		if (x.r >= d) { x.r -= d; x.q |= 1ull << i; }
	}
	return x;
}
