/* cpuclk (N9 measurement, 2026-12-03): the CPU's real clock, not cpufreq's word for it. A chain of dependent ADDs
   (one per cycle on the Cortex-A8, which cannot overlap dependent integer adds [inferred: A8 TRM, 1-cycle ALU
   latency]) timed against CLOCK_MONOTONIC: adds per microsecond = MHz. Also prints what cpufreq says.
   Usage: cpuclk [rounds]   Build: tools/hosted/n9/build-cpuclk.sh */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

#define A4 "add %0, %0, #1\n add %0, %0, #1\n add %0, %0, #1\n add %0, %0, #1\n"
#define A32 A4 A4 A4 A4 A4 A4 A4 A4

int main(int argc, char **argv)
{
    long n = argc > 1 ? atol(argv[1]) : 2000000;       /* x 256 adds */
    for (int pass = 0; pass < 3; pass++) {
        unsigned x = 0;
        double t = now();
        for (long i = 0; i < n; i++) {
            __asm__ volatile(A32 A32 A32 A32 A32 A32 A32 A32 : "+r"(x));
        }
        t = now() - t;
        printf("pass %d: %.0f MHz (%u adds in %.3f s)\n", pass, x / t / 1e6, x, t);
    }
    FILE *f = fopen("/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq", "r");
    unsigned k = 0;
    if (f && fscanf(f, "%u", &k) == 1) {
        printf("cpufreq says %u MHz\n", k / 1000);
    }
    return 0;
}
