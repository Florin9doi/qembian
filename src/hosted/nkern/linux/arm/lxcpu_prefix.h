// Hosted EKA2: the CPU's part of the compiler prefix (hosted_prefix.h), 32-bit ARM.
#ifndef __LXCPU_PREFIX_H__
#define __LXCPU_PREFIX_H__
// a deliberate crash: an undefined instruction (SIGILL with the faulting pc in the context)
#define __crash() __asm__ volatile(".inst 0xe7ffdeff" ::: "memory")
// exception trap context: ARM layout (r4-r11, sp, lr), kernel/linux/arm/kplat_cpu.cpp
#define EXC_TRAP_CTX_SZ 10
#endif
