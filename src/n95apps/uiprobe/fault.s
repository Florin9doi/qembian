@ uiprobe fault recovery helpers (both builds; the DLL entry is edll.lib for GCC, startup.s for clang)
	.text
	.arm
	.align 2

@ Fault recovery for the probe (uiprobe.cpp FaultHandler): a setjmp that keeps r4-r11, sp, lr, and the
@ place the exception handler sends a faulting thread to (it puts the buffer in the saved r0 and this
@ address in the saved pc of the kernel's exception frame; EUSER's exception entry restores r0-r15).
	.global uiprobe_setjmp
	.type uiprobe_setjmp, %function
uiprobe_setjmp:
	stmia	r0, {r4-r11, sp, lr}
	mov	r0, #0
	bx	lr
	.global uiprobe_fault_land
	.type uiprobe_fault_land, %function
uiprobe_fault_land:
	ldmia	r0, {r4-r11, sp, lr}
	mov	r0, #1
	bx	lr
