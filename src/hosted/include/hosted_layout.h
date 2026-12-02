/* Hosted EKA2: where the kernel side lives in the 32-bit Symbian process (C and C++).
 * Everything from HOSTED_KSIDE_BASE up is kernel-only: the I/O window (the board's device pages), the kernel data
 * (heap, KKernelDataBase) and the hosted kernel's own image. Default 0xC0000000, the multiple memory model's split
 * (a 32-bit process under arm64 Linux maps up to 0xFFFFF000). A 32-bit ARM Linux kernel keeps user space below
 * TASK_SIZE 0xBF000000 (Nokia N9, OMAP3630): there the build passes -DHOSTED_KSIDE_BASE=0x90000000u (htest.py
 * --host-arm32) and the ROM's stand-ins are built with the same I/O base (ROM variant n9).
 * Layout below the base is unchanged: user window, RAM code 0x70000000, ROM 0x80000000 (the 808's core ROM is 37 MB). */
#ifndef HOSTED_LAYOUT_H
#define HOSTED_LAYOUT_H
#ifndef HOSTED_KSIDE_BASE
#define HOSTED_KSIDE_BASE 0xC0000000u
#endif
#define HOSTED_IO_BASE    (HOSTED_KSIDE_BASE + 0x06000000u)	/* KPrimaryIOBase */
#define HOSTED_KDATA_BASE (HOSTED_KSIDE_BASE + 0x08000000u)	/* KKernelDataBase */
#define HOSTED_IMAGE_BASE (HOSTED_KSIDE_BASE + 0x10000000u)	/* the hosted kernel's own image (link address) */
#endif
