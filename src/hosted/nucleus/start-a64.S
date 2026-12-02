// The nucleus's process entry and the jump into the ILP32 kernel image (arm64). nucleus.c.
	.text
	.global _start
	.type _start, %function
_start:
	mov	x29, #0
	mov	x30, #0
	mov	x19, sp				// Linux's initial stack: argc, argv[], 0, envp[], 0, auxv
	adrp	x0, __ehdr_start		// the load base (the static PIE is linked at 0)
	add	x0, x0, :lo12:__ehdr_start
	adrp	x1, _DYNAMIC
	add	x1, x1, :lo12:_DYNAMIC
	bl	nu_relocate
	mov	x0, x19
	bl	nu_main
	brk	#0

// nu_enter(entry, arg, sp): switch to the low stack and jump; the image gets w0 = arg
	.global nu_enter
	.type nu_enter, %function
nu_enter:
	mov	sp, x2
	mov	x16, x0
	mov	x0, x1
	mov	x29, #0
	mov	x30, #0
	br	x16

// int64 nu_clone_raw(flags, stack, ptid, tls, ctid, fn, arg): a raw clone as the kernel's hclone_raw makes it (the M1
// probe, nu_probe.c). The child runs fn(arg) on stack and exits the thread with its result.
	.global nu_clone_raw
	.type nu_clone_raw, %function
nu_clone_raw:
	stp	x5, x6, [x1, #-16]!		// fn, arg on the child's stack (x1 = its sp)
	mov	x8, #220			// clone(flags, newsp, parent_tid, tls, child_tid)
	svc	#0
	cbnz	x0, 1f
	ldp	x5, x0, [sp], #16
	mov	x29, #0
	mov	x30, #0
	blr	x5
	mov	x8, #93				// exit (this thread only)
	svc	#0
	brk	#0
1:	ret

// the signal return trampoline (SA_RESTORER), as the kernel's hrt_restorer
	.global nu_sig_restorer
	.type nu_sig_restorer, %function
nu_sig_restorer:
	mov	x8, #139			// rt_sigreturn
	svc	#0
