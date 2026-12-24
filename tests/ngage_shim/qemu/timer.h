/* Host shim: QEMU's virtual clock, set by the test. */
#ifndef NGAGE_SHIM_TIMER_H
#define NGAGE_SHIM_TIMER_H
#include <stdint.h>
#define QEMU_CLOCK_VIRTUAL 1
#define NANOSECONDS_PER_SECOND 1000000000LL
__attribute__((weak)) int64_t shim_now_ns;
static inline int64_t qemu_clock_get_ns(int type) { (void)type; return shim_now_ns; }
#endif
