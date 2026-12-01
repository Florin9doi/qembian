/* Host shim: the QEMU cutils helpers the board files use. */
#ifndef NGAGE_SHIM_CUTILS_H
#define NGAGE_SHIM_CUTILS_H
#include <time.h>
/* struct tm fields as UTC -> seconds since the epoch (tm_gmtoff ignored), as QEMU's mktimegm */
static inline time_t mktimegm(struct tm *tm)
{
    int y = tm->tm_year + 1900, m = tm->tm_mon + 1, d = tm->tm_mday;

    if (m < 3) {
        m += 12;
        y--;
    }
    return 86400LL * (d + (153 * m - 457) / 5 + 365 * y + y / 4 - y / 100 + y / 400 - 719469) +
           3600 * tm->tm_hour + 60 * tm->tm_min + tm->tm_sec;
}
#endif
