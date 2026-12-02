// Hosted EKA2: compiler prefix for kernel code built for the Linux-hosted platform (__HOSTED__),
// force-included after gcce/gcce.h. Fills what cpudefs.h and the kernel headers expect from a CPU
// branch (__CPU_ARM / __CPU_X86 / Win32) that the hosted platform does not select.
#ifndef __HOSTED_PREFIX_H__
#define __HOSTED_PREFIX_H__
// per CPU (nkern/linux/<cpu>/lxcpu_prefix.h): __crash() (a deliberate undefined instruction) and EXC_TRAP_CTX_SZ
// (the exception trap's saved registers; cpudefs.h defines it per CPU branch)
#include <lxcpu_prefix.h>
// a spin-wait hint (nk_cpu.h defines it per CPU branch); `yield` on ARM and arm64 alike
#define __chill() __asm__ volatile("yield" ::: "memory")
#ifdef __cplusplus
extern "C" {
#endif
void* memclr(void* aPtr, unsigned int aLength);
void* memset(void*, int, unsigned int);
void* memcpy(void*, const void*, unsigned int);
void* memmove(void*, const void*, unsigned int);
int memcmp(const void*, const void*, unsigned int);
#ifdef __cplusplus
}
#endif
#endif
