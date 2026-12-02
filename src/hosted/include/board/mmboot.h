// Hosted EKA2: what our board's headers (syborg.h) take from the multiple memory model's mmboot.h (whose
// real copy includes the ARM CPU headers): the fixed linear layout. Values of
// kernel/eka/include/memmodel/epoc/multiple/arm/mmboot.h (EPL, Nokia), the kernel side moved with
// HOSTED_KSIDE_BASE (hosted_layout.h: 0xC0000000 as the phone's, lower on a 32-bit ARM Linux host).
#ifndef __HOSTED_BOARD_MMBOOT_H__
#define __HOSTED_BOARD_MMBOOT_H__
#include <e32def.h>
#include "../hosted_layout.h"
const TLinAddr KPrimaryIOBase = HOSTED_IO_BASE;
const TLinAddr KRomLinearBase = 0x80000000u;
const TLinAddr KKernelDataBase = HOSTED_KDATA_BASE;
#endif
