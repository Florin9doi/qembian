@ EKA2 DLL entry point for the opt-in clang build (build-clang.sh; the GCC build links the SDK's edll.lib) (as kernel/eka/euser/epoc/arm/uc_dll.cia): the version marker, a jump to the
@ body, the word the loader fills with the code segment's unique ID (entry + 12). uiprobe has no
@ static constructors and no writable static data: the body returns KErrNone.
	.text
	.arm
	.align 2
	.global _E32Dll
	.type _E32Dll, %function
_E32Dll:
	tst	pc, #0			@ EKA2 entry point version identifier
	ldr	r12, 1f
	bx	r12
	.word	0			@ code seg unique ID (loader fills in)
1:	.word	uiprobe_dll_body
	.global uiprobe_dll_body
	.type uiprobe_dll_body, %function
uiprobe_dll_body:
	mov	r0, #0
	bx	lr
