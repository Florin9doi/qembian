/* membw (N9 measurement, 2026-12-03): the CPU's memory bandwidth (memcpy, memset, read) on 8 MB buffers, to tell a
   slow memory system (DDR/SDRC/L3 set-up under mainline) from a slow GPU. Prints MB/s.
   Build: clang --target=arm-linux-gnueabihf ... (tools/hosted/n9/build-membw.sh) */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

int main(void)
{
    enum { N = 8 << 20, R = 20 };
    uint8_t *a = malloc(N), *b = malloc(N);
    memset(a, 1, N);
    memset(b, 2, N);
    double t = now();
    for (int i = 0; i < R; i++) {
        memcpy(b, a, N);
        a[i] = (uint8_t)i;
        __asm__ volatile("" : : "r"(b) : "memory");
    }
    double c = now() - t;
    t = now();
    for (int i = 0; i < R; i++) {
        memset(b, i, N);
        __asm__ volatile("" : : "r"(b) : "memory");
    }
    double s = now() - t;
    volatile uint32_t sum = 0;
    t = now();
    for (int i = 0; i < R; i++) {
        const uint32_t *p = (const uint32_t *)a;
        uint32_t x = 0;
        for (int k = 0; k < N / 4; k += 8) {
            x += p[k];                  /* one word per 32-byte line */
        }
        sum += x;
    }
    double r = now() - t;
    volatile uint8_t sink = b[N / 2] ^ b[N - 1];
    (void)sink;
    printf("memcpy %.0f MB/s (read+write %.0f), memset %.0f MB/s, read (one word per line) %.0f MB/s\n",
           R * (N / 1e6) / c, 2 * R * (N / 1e6) / c, R * (N / 1e6) / s, R * (N / 1e6) / r);
    return 0;
}
