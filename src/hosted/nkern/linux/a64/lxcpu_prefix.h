// Hosted EKA2: the CPU's part of the compiler prefix (hosted_prefix.h), arm64 ILP32.
#ifndef __LXCPU_PREFIX_H__
#define __LXCPU_PREFIX_H__
// a deliberate crash: a permanently undefined instruction (SIGILL with the faulting pc in the context)
#define __crash() __asm__ volatile("udf #0" ::: "memory")
// exception trap context: x19-x28, x29, x30, sp as 64-bit words = 26 TInts (kernel/linux/a64/kplat_cpu.cpp)
#define EXC_TRAP_CTX_SZ 26
#endif
