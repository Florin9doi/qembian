/* xb_a64_ucontext.c: Linux arm64 signal frames <-> xb_hostctx (hosted-arm64 P3a step 3; a64/README.md). The phone's
 * kernel signal handler passes the frame's ucontext to the nucleus, which converts it, asks the runtime (xr_signal) and
 * writes the result back. CPU + OS layout, no system call: freestanding C, no libc, no v registers touched (the nucleus
 * builds with -mgeneral-regs-only; the 128-bit vregs are copied as two 64-bit words).
 *
 * Layout (Linux arch/arm64/include/uapi/asm/{ucontext,sigcontext}.h; the same offsets as glibc's ucontext_t, checked by
 * tests/xlat_rt_test.py against <ucontext.h> with offsetof):
 *   ucontext: uc_flags 0, uc_link 8, uc_stack 16 (24 bytes), uc_sigmask 40 (8 + 120 bytes unused), uc_mcontext 176
 *   sigcontext: fault_address 0, regs[31] 8, sp 256, pc 264, pstate 272, __reserved[4096] 288 (16-aligned)
 *   records in __reserved: { u32 magic, u32 size } headers, a zero header ends; fpsimd_context: head, fpsr 8, fpcr 12,
 *   vregs[32] (16 bytes each) at 16; esr_context: head, esr 8. An extra_context record (EXTRA_MAGIC) may move further
 *   records out of line: only SVE/SME frames use it, the fpsimd record is always the first record [verified: Linux
 *   setup_sigframe writes fpsimd first].
 * Original work for qembian. */
#include <stdint.h>

#include "xb_a64.h"

#define SC_FAULT 0u
#define SC_REGS 8u
#define SC_SP 256u
#define SC_PC 264u
#define SC_PSTATE 272u
#define SC_RESERVED 288u
#define SC_RESERVED_SIZE 4096u

static uint64_t rd64(const uint8_t *p)
{
	uint64_t v = 0;
	for (uint32_t i = 0; i < 8; i++)
		v |= (uint64_t)p[i] << (8 * i);
	return v;
}

static uint32_t rd32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void wr64(uint8_t *p, uint64_t v)
{
	for (uint32_t i = 0; i < 8; i++)
		p[i] = (uint8_t)(v >> (8 * i));
}

/* the record with `magic` in the frame's __reserved area, or 0 */
static const uint8_t *record(const uint8_t *mc, uint32_t magic)
{
	const uint8_t *r = mc + SC_RESERVED;
	for (uint32_t off = 0; off + 8u <= SC_RESERVED_SIZE;) {
		uint32_t m = rd32(r + off), size = rd32(r + off + 4);
		if (m == 0 || size < 8u || (size & 7u) || off + size > SC_RESERVED_SIZE)
			return 0;
		if (m == magic)
			return r + off;
		off += size;
	}
	return 0;
}

int32_t xb_a64_hostctx_from_ucontext(const void *uc, xb_hostctx *out)
{
	const uint8_t *mc = (const uint8_t *)uc + XB_A64_UC_MCONTEXT;
	for (uint32_t i = 0; i < 31; i++)
		out->x[i] = rd64(mc + SC_REGS + 8u * i);
	out->sp = rd64(mc + SC_SP);
	out->pc = rd64(mc + SC_PC);
	out->pstate = rd64(mc + SC_PSTATE);
	const uint8_t *f = record(mc, XB_A64_FPSIMD_MAGIC);
	for (uint32_t i = 0; i < 32; i++) {
		out->vlo[i] = f ? rd64(f + 16u + 16u * i) : 0;
		out->vhi[i] = f ? rd64(f + 24u + 16u * i) : 0;
	}
	return f ? 0 : -1;
}

void xb_a64_hostctx_to_ucontext(const xb_hostctx *hc, void *uc)
{
	uint8_t *mc = (uint8_t *)uc + XB_A64_UC_MCONTEXT;
	for (uint32_t i = 0; i < 31; i++)
		wr64(mc + SC_REGS + 8u * i, hc->x[i]);
	wr64(mc + SC_SP, hc->sp);
	wr64(mc + SC_PC, hc->pc);
	wr64(mc + SC_PSTATE, hc->pstate);
	uint8_t *f = (uint8_t *)(uintptr_t)record(mc, XB_A64_FPSIMD_MAGIC);
	if (f)
		for (uint32_t i = 0; i < 32; i++) {
			wr64(f + 16u + 16u * i, hc->vlo[i]);
			wr64(f + 24u + 16u * i, hc->vhi[i]);
		}
}

uint64_t xb_a64_ucontext_fault_address(const void *uc)
{
	return rd64((const uint8_t *)uc + XB_A64_UC_MCONTEXT + SC_FAULT);
}

uint64_t xb_a64_ucontext_esr(const void *uc)
{
	const uint8_t *e = record((const uint8_t *)uc + XB_A64_UC_MCONTEXT, XB_A64_ESR_MAGIC);
	return e ? rd64(e + 8) : 0;
}
