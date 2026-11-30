/* Host shim: QEMU's RTC clock as the test sets it (shim_rtc_tm, defined by the test). */
#ifndef NGAGE_SHIM_RTC_H
#define NGAGE_SHIM_RTC_H
#include <time.h>
/* weak: a test that sets the clock defines it; others link with this zero clock */
__attribute__((weak)) struct tm shim_rtc_tm;
static inline void qemu_get_timedate(struct tm *tm, time_t offset)
{
    (void)offset;
    *tm = shim_rtc_tm;
}
#endif
