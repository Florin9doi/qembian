// hrt for arm64 ILP32: process entry (from the nucleus), raw clone threads, signal restorer, host-call stub.
// The image is entered by src/hosted/nucleus/start-a64.S nu_enter with w0 = the nu_table address and sp on a
// stack below 4 GB. 32-bit arguments arrive in w registers with unspecified upper halves (AAPCS64): every value
// handed to Linux or to 64-bit code is zero-extended here first.
	.text
	.global _start
	.type _start, %function
_start:
	mov	x29, #0
	mov	x30, #0
	mov	w0, w0
	bl	hrt_a64_main			// (table) -> exit code
	b	hexit

// int hclone_raw(flags, stack, ptid, tls, ctid, fn, arg): the child starts on `stack`, calls fn(arg), exits the
// thread. arm64 Linux has CLONE_BACKWARDS: clone(flags, newsp, parent_tid, tls, child_tid).
	.global hclone_raw
	.type hclone_raw, %function
hclone_raw:
	stp	x29, x30, [sp, #-32]!
	stp	x19, x20, [sp, #16]
	mov	w19, w5				// fn
	mov	w20, w6				// arg
	mov	w0, w0
	mov	w1, w1
	and	x1, x1, #~15			// AAPCS64: sp 16-aligned
	mov	w2, w2
	mov	w3, w3
	mov	w4, w4
	mov	x8, #220			// clone
	svc	#0
	cbz	x0, 1f
	ldp	x19, x20, [sp, #16]
	ldp	x29, x30, [sp], #32
	ret
1:	mov	x29, #0
	mov	x30, #0
	mov	w0, w20
	blr	x19
	mov	x8, #93				// exit (this thread only)
	svc	#0
	b	.

	.global hrt_restorer
	.type hrt_restorer, %function
hrt_restorer:
	mov	x8, #139			// rt_sigreturn
	svc	#0

// int64 nu_call7(fn, a, b, c, d, e, f, g): call 64-bit (LP64) code at fn with seven 64-bit arguments (fn and the
// seven are x0-x7: no stack arguments). Both sides use AAPCS64 registers alike (x19-x28 and d8-d15 preserved by the
// callee); the callee runs on this (low) stack. The arguments are uint64_t parameters: full 64-bit registers.
	.global nu_call7
	.type nu_call7, %function
nu_call7:
	stp	x29, x30, [sp, #-16]!
	mov	x29, sp
	mov	x16, x0
	mov	x0, x1
	mov	x1, x2
	mov	x2, x3
	mov	x3, x4
	mov	x4, x5
	mov	x5, x6
	mov	x6, x7
	blr	x16
	ldp	x29, x30, [sp], #16
	ret

	.section .note.GNU-stack, "", %progbits
