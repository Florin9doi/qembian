@ The exception descriptor of an E32 image (as RVCT's eexe.lib/edll.lib uc_exe_/uc_dll_ objects give it): the
@ E32 header's iExceptionDescriptor points here (elf2e32 finds this symbol), and the phone's EH runtime
@ (drtaeabi.dll) reads the module's .ARM.exidx bounds and its code segment bounds from it. Without it a
@ throw (a Leave on 9.x) cannot unwind any frame of the module: drtaeabi aborts (USER-EXEC 3).
@ drtaeabi reads two table forms and picks one by bit 0 of the RO base word (its lookup at
@ DRTAEABI.dll+0x88a / +0x902 on the N95): 1 = standard prel31 offsets, which clang (and GCCE) emit.
@ The four symbols come from tools/clang/symbian.ld. sc_link forces this object into every image (-u).
	.section .rodata.symbian_exdesc, "a"
	.align 2
	.global "Symbian$$CPP$$Exception$$Descriptor"
	.hidden "Symbian$$CPP$$Exception$$Descriptor"
	.type "Symbian$$CPP$$Exception$$Descriptor", %object
"Symbian$$CPP$$Exception$$Descriptor":
	.word ".ARM.exidx$$Base"
	.word ".ARM.exidx$$Limit"
	.word "Image$$ER_RO$$Base" + 1	@ bit 0 set: the tables are prel31 (GNU/clang); clear = RVCT's RO-base-relative
	.word "Image$$ER_RO$$Limit"
	.size "Symbian$$CPP$$Exception$$Descriptor", 16
