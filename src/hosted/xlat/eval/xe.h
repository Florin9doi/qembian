/* xe.h: the IR evaluator (module `eval`, prefix xe_; hosted-arm64 plan 5.2, 8). TESTS ONLY: never linked into the
 * phone process. It executes one xi_block on an xg_context with guest memory given by the caller, so a test can tell
 * "the IR is wrong" from "the host code is wrong". Trusted for nothing about decoding (it shares the front end).
 * Includes: ir (xi.h), guest.h, helpers (xh.h: it calls them as a back end would). Original work for qembian. */
#ifndef XE_H
#define XE_H
#include <stdint.h>

#include "xi.h"
#include "guest.h"

typedef struct xe_env {
	void *user;
	/* read/write `size` (1, 2, 4) bytes at a guest address, little-endian; return 0 = ok, nonzero = data abort */
	int (*read)(void *user, uint32_t addr, uint32_t size, uint32_t *val);
	int (*write)(void *user, uint32_t addr, uint32_t size, uint32_t val);
	/* an exec call: ctx is the exact guest state (r15 = the address after the svc); may change ctx */
	void (*svc)(void *user, xg_context *ctx, uint32_t n);
} xe_env;

typedef enum xe_end {
	XE_EXIT = 0,	/* left the block: ctx->r[15] and cpsr T hold the next instruction */
	XE_FAULT = 1	/* a guest exception: ctx is the state before instruction `insn`, r15 = its address */
} xe_end;

typedef struct xe_result {
	uint32_t end;		/* xe_end */
	uint32_t exit_kind;	/* xi_exitkind (XE_EXIT) */
	uint32_t exc;		/* XG_EXC_* (XE_FAULT) */
	uint32_t addr;		/* the faulting data address (XG_EXC_DATA/ALIGN), else the instruction address */
	uint32_t insn;		/* index of the instruction that ended the block */
} xe_result;

typedef enum xe_status { XE_OK = 0, XE_BAD_BLOCK, XE_NO_SPACE } xe_status;

/* run block b on ctx; temps: caller's scratch of ntemps_max entries (>= b->ntemps + 1) */
xe_status xe_run(const xi_block *b, xg_context *ctx, const xe_env *env, uint64_t *temps, uint32_t ntemps_max,
                 xe_result *out);

#endif
