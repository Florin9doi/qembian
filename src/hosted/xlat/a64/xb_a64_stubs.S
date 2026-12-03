// The arm64 back end's fixed stubs (hosted-arm64 plan 5.3, P3a step 1): entering translated code, leaving it to the
// dispatcher, and calls out of it (helpers, the kernel's exec). The register map is xb_a64_abi.h; the rules are
// docs/hosted-eka2/arm64/jit-abi.md. The only assembly of the back end besides emitted code (plan 5.8 rule 3).
// Original work for qembian.
#include "xb_a64_abi.h"

	.text
	.balign 16

// store every guest register, NZCV and d0-d15 into the context (x27); clobbers x8, x17
.macro SPILL_GUEST
	stp	w9, w10, [x27, #XG_OFF_R + 0]
	stp	w11, w12, [x27, #XG_OFF_R + 8]
	stp	w19, w20, [x27, #XG_OFF_R + 16]
	stp	w21, w22, [x27, #XG_OFF_R + 24]
	stp	w23, w24, [x27, #XG_OFF_R + 32]
	stp	w25, w26, [x27, #XG_OFF_R + 40]
	stp	w13, w14, [x27, #XG_OFF_R + 48]
	str	w15, [x27, #XG_OFF_R + 56]
	mrs	x17, nzcv
	ldr	w8, [x27, #XG_OFF_CPSR]
	bic	w8, w8, #0xf0000000
	orr	w8, w8, w17
	str	w8, [x27, #XG_OFF_CPSR]
	stp	d16, d17, [x27, #XG_OFF_D + 0]
	stp	d18, d19, [x27, #XG_OFF_D + 16]
	stp	d20, d21, [x27, #XG_OFF_D + 32]
	stp	d22, d23, [x27, #XG_OFF_D + 48]
	stp	d8, d9, [x27, #XG_OFF_D + 64]
	stp	d10, d11, [x27, #XG_OFF_D + 80]
	stp	d12, d13, [x27, #XG_OFF_D + 96]
	stp	d14, d15, [x27, #XG_OFF_D + 112]
.endm

// load every guest register, NZCV and d0-d15 from the context; clobbers x17 (x8 is the guest view's base: GBASE)
.macro LOAD_GUEST
	ldp	w9, w10, [x27, #XG_OFF_R + 0]
	ldp	w11, w12, [x27, #XG_OFF_R + 8]
	ldp	w19, w20, [x27, #XG_OFF_R + 16]
	ldp	w21, w22, [x27, #XG_OFF_R + 24]
	ldp	w23, w24, [x27, #XG_OFF_R + 32]
	ldp	w25, w26, [x27, #XG_OFF_R + 40]
	ldp	w13, w14, [x27, #XG_OFF_R + 48]
	ldr	w15, [x27, #XG_OFF_R + 56]
	ldr	w17, [x27, #XG_OFF_CPSR]
	and	w17, w17, #0xf0000000
	msr	nzcv, x17
	ldp	d16, d17, [x27, #XG_OFF_D + 0]
	ldp	d18, d19, [x27, #XG_OFF_D + 16]
	ldp	d20, d21, [x27, #XG_OFF_D + 32]
	ldp	d22, d23, [x27, #XG_OFF_D + 48]
	ldp	d8, d9, [x27, #XG_OFF_D + 64]
	ldp	d10, d11, [x27, #XG_OFF_D + 80]
	ldp	d12, d13, [x27, #XG_OFF_D + 96]
	ldp	d14, d15, [x27, #XG_OFF_D + 112]
.endm

// uint32 xb_a64_run(xr_thread *t, const void *code, uint32 *target)
	.global xb_a64_run
	.type xb_a64_run, %function
xb_a64_run:
	stp	x29, x30, [sp, #-160]!
	mov	x29, sp
	stp	x19, x20, [sp, #16]
	stp	x21, x22, [sp, #32]
	stp	x23, x24, [sp, #48]
	stp	x25, x26, [sp, #64]
	stp	x27, x28, [sp, #80]
	stp	d8, d9, [sp, #96]
	stp	d10, d11, [sp, #112]
	stp	d12, d13, [sp, #128]
	stp	d14, d15, [sp, #144]
	mov	x28, x0
	str	x2, [x28, #XR_OFF_SCRATCH]		// where the exit stores the target
	mov	x3, sp
	str	x3, [x28, #XR_OFF_HOST_SP]
	ldr	x27, [x28, #XR_OFF_CTX]
	// the guest FPSCR's RMode (23:22), FZ (24), DN (25) are FPCR's at the same bits
	ldr	w8, [x27, #XG_OFF_FPSCR]
	and	w8, w8, #0x03c00000
	msr	fpcr, x8
	// XB_OPT_RSTACK: the shadow return stack below the frame: rs_base = ((sp - 2048) & ~2047) + 1008, the sentinel
	// entry (key ~0: never a zero-extended guest key) at rs_base, sp = rs_base (xb_a64_exit restores the frame's sp)
	sub	x3, sp, #2048
	and	x3, x3, #~2047
	add	x3, x3, #XR_RS_BYTES
	str	x3, [x28, #XR_OFF_RS_BASE]
	mov	x4, #-1
	stp	x4, xzr, [x3]
	mov	sp, x3
	mov	x16, x1
	LOAD_GUEST
	ldr	x8, [x28, #XR_OFF_GUEST_BASE]		// XB_OPT_GBASE: the guest view (else an unused scratch)
	br	x16

// translated code leaves to the dispatcher here (P3a: every exit): w0 = the reason (XB_EXIT_*), w1 = the guest address
// to continue at (bit 0 = Thumb). The guest state goes into the context, the host state of xb_a64_run comes back.
	.global xb_a64_exit
	.type xb_a64_exit, %function
xb_a64_exit:
	SPILL_GUEST
.Lexit_tail:					// the guest state is in the context; w0 reason, w1 target | Thumb
	and	w2, w1, #~1
	str	w2, [x27, #XG_OFF_R + 60]
	ldr	w2, [x27, #XG_OFF_CPSR]
	bic	w2, w2, #0x20
	and	w3, w1, #1
	orr	w2, w2, w3, lsl #5			// T from bit 0 of the target
	str	w2, [x27, #XG_OFF_CPSR]
	ldr	x2, [x28, #XR_OFF_SCRATCH]
	str	w1, [x2]
	ldr	x2, [x28, #XR_OFF_HOST_SP]
	mov	sp, x2
	ldp	x19, x20, [sp, #16]
	ldp	x21, x22, [sp, #32]
	ldp	x23, x24, [sp, #48]
	ldp	x25, x26, [sp, #64]
	ldp	x27, x28, [sp, #80]
	ldp	d8, d9, [sp, #96]
	ldp	d10, d11, [sp, #112]
	ldp	d12, d13, [sp, #128]
	ldp	d14, d15, [sp, #144]
	ldp	x29, x30, [sp], #160
	ret

// a call out of translated code: x16 = the function, x0-x5 its arguments, `blr` from translated code. The whole guest
// state is in the context during the call (a fault or signal inside it finds it there; the callee may change it), and
// is reloaded afterwards. x0 = the function's result; clobbers x1-x7, x16, x17, v0-v7, v24-v31, FPSR; x8 = the guest
// view's base (xr_thread.guest_base) afterwards.
	.global xb_a64_call
	.type xb_a64_call, %function
xb_a64_call:
	stp	x29, x30, [sp, #-16]!
	mov	x29, sp
	SPILL_GUEST
	blr	x16
	LOAD_GUEST
	ldr	w17, [x27, #XG_OFF_FPSCR]		// the callee may have changed the guest FPSCR (vmsr helper)
	and	w17, w17, #0x03c00000
	msr	fpcr, x17
	ldr	x8, [x28, #XR_OFF_GUEST_BASE]		// XB_OPT_GBASE: x8 is caller-saved
	ldp	x29, x30, [sp], #16
	ret

// P3b: an svc in the optimised configuration (XR_OPT_EPOCH): w1 = the exec number, w2 = the next guest pc | Thumb.
// The guest state goes into the context (r15 and cpsr.T from w2: chained and cached entries do not keep the context's T
// current), the thread goes offline (its epoch := XR_EPOCH_OFFLINE with a store-release: from here it holds no
// translated code, so a thread blocked in exec never holds a code region), exec(ctx, n) runs, and the thread leaves to
// the dispatcher at ctx->r[15] | cpsr.T: whatever exec did to the context (an exception handler entered, a SetContext)
// is honoured. Never returns into translated code.
	.global xb_a64_svc_exit
	.type xb_a64_svc_exit, %function
xb_a64_svc_exit:
	SPILL_GUEST
	and	w3, w2, #~1
	str	w3, [x27, #XG_OFF_R + 60]
	ldr	w3, [x27, #XG_OFF_CPSR]
	bic	w3, w3, #0x20
	and	w4, w2, #1
	orr	w3, w3, w4, lsl #5
	str	w3, [x27, #XG_OFF_CPSR]
	mov	x8, #-1
	add	x17, x28, #XR_OFF_EPOCH
	stlr	x8, [x17]
	mov	x0, x27
	ldr	x16, [x28, #XR_OFF_EXEC]
	blr	x16
	ldr	w1, [x27, #XG_OFF_R + 60]
	ldr	w2, [x27, #XG_OFF_CPSR]
	ubfx	w2, w2, #5, #1
	orr	w1, w1, w2
	mov	w0, #XB_EXIT_BRANCH
	b	.Lexit_tail

// speed round 3, XB_OPT_SVC_FAST: an svc reached with blr (x30 = the block's constant exit to the next instruction): w1 =
// the exec number, w2 = the next guest pc | Thumb. As xb_a64_svc_exit up to the exec call (state into the context, r15 /
// T from w2, offline with a store-release). Afterwards the thread goes on in translated code (ret to x30, the guest state
// reloaded as xb_a64_call does) only when
//   - ctx->r[15] | cpsr.T is still w2 (exec did not divert the thread: an exception handler, a SetContext),
//   - the context is not XG_CTX_DIRTY (the kernel asks for the dispatcher), no stop is requested,
//   - and, after it came back online at the epoch it had before the call (full fence, as ep_quiesce), the machine epoch
//     is still that epoch: no code region was retired while it was offline, so the block it returns into and every
//     link it follows are in the region that was active then and still is (rt/README.md "Lifetime"). A dropped block
//     is intact (memory is reused only per region) and its sites are reset: the exit leads to the dispatcher.
// Otherwise it goes offline again and leaves to the dispatcher at ctx->r[15] | cpsr.T, exactly as xb_a64_svc_exit. The
// saved x30, epoch and w2 sit on the host stack (the shadow return stack's entries above stay intact).
	.global xb_a64_svc_fast
	.type xb_a64_svc_fast, %function
xb_a64_svc_fast:
	SPILL_GUEST
	and	w3, w2, #~1
	str	w3, [x27, #XG_OFF_R + 60]
	ldr	w3, [x27, #XG_OFF_CPSR]
	bic	w3, w3, #0x20
	and	w4, w2, #1
	orr	w3, w3, w4, lsl #5
	str	w3, [x27, #XG_OFF_CPSR]
	ldr	x3, [x28, #XR_OFF_EPOCH]
	stp	x30, x3, [sp, #-32]!
	str	x2, [sp, #16]
	mov	x8, #-1
	add	x17, x28, #XR_OFF_EPOCH
	stlr	x8, [x17]
	mov	x0, x27
	ldr	x16, [x28, #XR_OFF_EXEC]
	blr	x16
	ldp	x30, x3, [sp]
	ldr	x2, [sp, #16]
	add	sp, sp, #32
	ldr	w1, [x27, #XG_OFF_R + 60]
	ldr	w4, [x27, #XG_OFF_CPSR]
	ubfx	w4, w4, #5, #1
	orr	w1, w1, w4
	cmp	w1, w2
	b.ne	1f
	ldr	w4, [x27, #XG_OFF_FLAGS]
	tbnz	w4, #XG_CTX_DIRTY_BIT, 1f
	ldr	w4, [x28, #XR_OFF_STOP]
	cbnz	w4, 1f
	str	x3, [x28, #XR_OFF_EPOCH]		// online again at the old epoch ...
	dmb	ish				// ... visible before the machine epoch is read (a retirer's region_held)
	ldr	x4, [x28, #XR_OFF_MEPOCH]
	ldr	x4, [x4]
	cmp	x4, x3
	b.ne	2f
	ldr	x4, [x28, #XR_OFF_SVC_FASTS]
	add	x4, x4, #1
	str	x4, [x28, #XR_OFF_SVC_FASTS]
	LOAD_GUEST
	ldr	w17, [x27, #XG_OFF_FPSCR]		// exec may have changed the guest FPSCR
	and	w17, w17, #0x03c00000
	msr	fpcr, x17
	ldr	x8, [x28, #XR_OFF_GUEST_BASE]
	ret
2:	mov	x8, #-1				// a region was retired meanwhile: offline again, then the dispatcher
	add	x17, x28, #XR_OFF_EPOCH
	stlr	x8, [x17]
1:	mov	w0, #XB_EXIT_BRANCH
	b	.Lexit_tail

// P3b: an inline-cache miss looks the target up in its region's jump table (xb_a64_abi.h XR_JTAB_*): w1 = target |
// Thumb, x2 = the table (at the start of the code region holding the block that missed); x0, x3-x8, x16, x17 are free; the host NZCV (the guest's) is not touched. Hit: the link-site word is cleared
// (the dispatcher must not fill a cache from a stale one) and the block is entered with the guest state still in the
// registers. Miss: leaves to the dispatcher as a branch exit (the link site stays: the dispatcher fills that cache).
	.global xb_a64_lookup
	.type xb_a64_lookup, %function
xb_a64_lookup:
	mov	x16, x2					// the region's own table: never another region's blocks
	mov	w17, #0x79b1
	movk	w17, #0x9e37, lsl #16
	mul	w17, w1, w17
	lsr	w17, w17, #(32 - XR_JTAB_BITS)
	ldr	x17, [x16, x17, lsl #3]
	eor	w0, w17, w1
	cbnz	w0, 1f
	str	xzr, [x28, #XR_OFF_LINK_SITE]
	add	x16, x16, x17, lsr #32
	br	x16
1:	mov	w0, #XB_EXIT_BRANCH
	ldr	x16, [x28, #XR_OFF_DISPATCH]
	br	x16

// XB_OPT_COMPACT: the shared out-of-line stubs (xb_a64_abi.h). Translated code reaches them with `ldr x16|x17, [x28, #..];
// blr x16|x17`; x30 = the stub's data words in the block. The host NZCV (the guest's) is never touched here.

// an access check failed: data [x30] = XG_EXC_* | insn << 8 | address register << 24, [x30 + 4] = guest pc | Thumb. The
// address register is any of x0-x26 except the one the caller loaded this stub's address into: every one goes to the
// spill slots first (the block is abandoned: its temporaries are dead), then the selected one to fault_addr
	.global xb_a64_fault_stub
	.type xb_a64_fault_stub, %function
xb_a64_fault_stub:
	stp	x0, x1, [x28, #XR_OFF_SPILL + 0]
	stp	x2, x3, [x28, #XR_OFF_SPILL + 16]
	stp	x4, x5, [x28, #XR_OFF_SPILL + 32]
	stp	x6, x7, [x28, #XR_OFF_SPILL + 48]
	stp	x8, x9, [x28, #XR_OFF_SPILL + 64]
	stp	x10, x11, [x28, #XR_OFF_SPILL + 80]
	stp	x12, x13, [x28, #XR_OFF_SPILL + 96]
	stp	x14, x15, [x28, #XR_OFF_SPILL + 112]
	stp	x16, x17, [x28, #XR_OFF_SPILL + 128]
	stp	x19, x20, [x28, #XR_OFF_SPILL + 152]
	stp	x21, x22, [x28, #XR_OFF_SPILL + 168]
	stp	x23, x24, [x28, #XR_OFF_SPILL + 184]
	stp	x25, x26, [x28, #XR_OFF_SPILL + 200]
	ldr	w16, [x30]
	ubfx	x17, x16, #24, #5
	add	x17, x28, x17, lsl #3
	ldr	w17, [x17, #XR_OFF_SPILL]
	tbz	w16, #29, 1f
	// bit 29 (EXC_DATA_EDGE): an access that may cross 0xC0000000 faults at max(address, 0xC0000000), its first
	// missing byte; flag-free (the host flags are the guest's NZCV), w0 is free (spilled, the exit sets it)
	and	w0, w17, w17, lsl #1
	sbfx	w0, w0, #31, #1
	eor	w17, w17, #0xc0000000
	and	w17, w17, w0
	eor	w17, w17, #0xc0000000
1:	str	w17, [x28, #XR_OFF_FAULT_ADDR]
	and	w16, w16, #0xffffff
	str	w16, [x28, #XR_OFF_FAULT]
	ldr	w1, [x30, #4]
	mov	w0, #XB_EXIT_FAULT
	ldr	x16, [x28, #XR_OFF_DISPATCH]
	br	x16

// an unlinked constant exit: data [x30] = target | Thumb; the stub (ldr, blr) starts 8 bytes before it and is what the
// exit's link branch points at while unlinked (link_site = the stub: the dispatcher finds the exit by its stub offset)
	.global xb_a64_link_stub
	.type xb_a64_link_stub, %function
xb_a64_link_stub:
	sub	x16, x30, #8
	str	x16, [x28, #XR_OFF_LINK_SITE]
	ldr	w1, [x30]
	ldr	w0, [x28, #XR_OFF_STOP]
	cbz	w0, 1f
	mov	w0, #XB_EXIT_STOP
1:	ldr	x16, [x28, #XR_OFF_DISPATCH]
	br	x16

// an inline cache missed (w1 = target | Thumb): the slot is the 8 bytes before the miss path (ldr, blr), x30 - 16. An
// empty slot goes to the dispatcher, which fills it (once); a filled one (another target: a polymorphic site) to the jump
// table. Bug 2026-12-02 (speed round 3): every miss went to the jump table, whose hits never reach the dispatcher, so a
// cache first reached after its target was translated (a second call site of a function, a duplicated trace) stayed
// empty for ever and paid the miss stub and the table on every execution. The host NZCV is not touched
	.global xb_a64_ic_miss
	.type xb_a64_ic_miss, %function
xb_a64_ic_miss:
	sub	x16, x30, #16
	str	x16, [x28, #XR_OFF_LINK_SITE]
	ldr	w0, [x28, #XR_OFF_STOP]		// the inline compare included the stop word: a stop request lands here
	cbz	w0, 1f
	mov	w0, #XB_EXIT_STOP
	ldr	x16, [x28, #XR_OFF_DISPATCH]
	br	x16
1:	mov	w0, #XB_EXIT_BRANCH
	ldr	w17, [x16]				// the slot's key: XR_JTAB_EMPTY_KEY (~0) = never filled
	add	w17, w17, #1
	cbz	w17, 2f
	ldr	x2, [x28, #XR_OFF_JTAB]
	ldr	x16, [x28, #XR_OFF_LOOKUP]
	br	x16
2:	ldr	x16, [x28, #XR_OFF_DISPATCH]
	br	x16

// XB_OPT_COMPACT: an unlinked inline exit, through its region's trampoline: x30 = the instruction after the site's bl
	.global xb_a64_link_inline
	.type xb_a64_link_inline, %function
xb_a64_link_inline:
	sub	x16, x30, #4
	str	x16, [x28, #XR_OFF_LINK_SITE]
	mov	w1, #0				// the dispatcher sets r15 and T from the site's key
	mov	w0, #XB_EXIT_LINK
	ldr	x16, [x28, #XR_OFF_DISPATCH]
	br	x16

// XB_OPT_RSTACK: a call's push overflowed the shadow return stack: empty it, push the entry {x15 key, x17 landing} again
	.global xb_a64_rs_ovf
	.type xb_a64_rs_ovf, %function
xb_a64_rs_ovf:
	ldr	x16, [x28, #XR_OFF_RS_BASE]
	mov	sp, x16
	stp	x15, x17, [sp, #-16]!
	ret

// XB_OPT_CHECKS: a shared access check failed (data [x30] = guest pc | Thumb of the group's first instruction): leave as
// XB_EXIT_RECHECK; the state is exact before that instruction
	.global xb_a64_recheck_stub
	.type xb_a64_recheck_stub, %function
xb_a64_recheck_stub:
	ldr	w1, [x30]
	mov	w0, #XB_EXIT_RECHECK
	ldr	x16, [x28, #XR_OFF_DISPATCH]
	br	x16

// void xb_a64_flush_icache(void *code, uint64 size): after the runtime wrote a block (P3a step 3). D-cache clean and
// I-cache invalidate by line to the point of unification over the range (line sizes from CTR_EL0), dsb ish, isb.
// Clobbers x2-x7 (a plain AAPCS64 leaf).
	.global xb_a64_flush_icache
	.type xb_a64_flush_icache, %function
xb_a64_flush_icache:
	cbz	x1, 3f
	add	x2, x0, x1				// end
	mrs	x3, ctr_el0
	mov	x5, #4
	ubfx	x4, x3, #16, #4			// DminLine: log2(words)
	lsl	x4, x5, x4				// bytes
	sub	x6, x4, #1
	bic	x7, x0, x6
1:	dc	cvau, x7
	add	x7, x7, x4
	cmp	x7, x2
	b.lo	1b
	dsb	ish
	and	x4, x3, #0xf			// IminLine
	lsl	x4, x5, x4
	sub	x6, x4, #1
	bic	x7, x0, x6
2:	ic	ivau, x7
	add	x7, x7, x4
	cmp	x7, x2
	b.lo	2b
	dsb	ish
	isb
3:	ret

	.section .note.GNU-stack, "", %progbits
