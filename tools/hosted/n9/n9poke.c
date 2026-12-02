/* n9poke: drive the hosted phone without hands (owner 2026-12-02: "why do i need to manually interact with a phone").
   Writes the pointer and key rings of the board's shared file (layout as tools/hosted/phone.py push_pointer/push_key,
   src/hosted/variant/hdisplay.cpp) and reports the panel's presents (word 0xC0, glserver kms_count) per step.

     n9poke SHM STEP...     STEP: tap X Y | swipe X0 Y0 X1 Y1 MS | key CODE | wait MS | frames MS
   X/Y in guest screen pixels (W x H, default 360x640: --size WxH first). "frames MS" waits MS and prints the
   presents and frames per second in that time. Don't touch the panel meanwhile: both write the rings' heads. */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

enum { KEY_HEAD = 0x100, KEY_TAIL = 0x104, KEY_RING = 0x108, KEY_SLOTS = 64,
       PTR_HEAD = 0x400, PTR_TAIL = 0x404, PTR_RING = 0x408, PTR_SLOTS = 64, PRESENTS = 0xC0 };
static volatile uint8_t *M;
static int W = 360, H = 640;

static volatile uint32_t *w32(int off) { return (volatile uint32_t *)(M + off); }

static void msleep(int ms) { usleep(ms * 1000); }

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void ptr(int x, int y, int down)
{
    for (int tries = 0; ; tries++) {
        uint32_t head = *w32(PTR_HEAD), tail = *w32(PTR_TAIL);
        if (head - tail < PTR_SLOTS) {
            uint32_t ax = (uint32_t)x * 32767 / (W - 1), ay = (uint32_t)y * 32767 / (H - 1);
            volatile uint32_t *slot = w32(PTR_RING + 8 * (head % PTR_SLOTS));
            slot[0] = (ax & 0x7fff) | (ay & 0x7fff) << 16;
            slot[1] = down ? 1 : 0;
            __sync_synchronize();
            *w32(PTR_HEAD) = head + 1;
            return;
        }
        if (tries > 500) {
            fprintf(stderr, "n9poke: pointer ring full\n");
            return;
        }
        msleep(2);
    }
}

static void key(int code, int pressed)
{
    uint32_t head = *w32(KEY_HEAD), tail = *w32(KEY_TAIL);
    if (head - tail >= KEY_SLOTS) {
        fprintf(stderr, "n9poke: key ring full\n");
        return;
    }
    *w32(KEY_RING + 4 * (head % KEY_SLOTS)) = (code & 0xffff) | (pressed ? 0x80000000u : 0);
    __sync_synchronize();
    *w32(KEY_HEAD) = head + 1;
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: n9poke SHM [--size WxH] STEP...\n");
        return 2;
    }
    int fd = open(argv[1], O_RDWR);
    if (fd < 0) {
        perror(argv[1]);
        return 1;
    }
    M = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (M == MAP_FAILED) {
        perror("mmap");
        return 1;
    }
    for (int i = 2; i < argc; i++) {
        const char *op = argv[i];
        uint32_t p0 = *w32(PRESENTS);
        double t0 = now_s();
        if (!strcmp(op, "--size") && i + 1 < argc) {
            sscanf(argv[++i], "%dx%d", &W, &H);
            continue;
        } else if (!strcmp(op, "tap") && i + 2 < argc) {
            int x = atoi(argv[i + 1]), y = atoi(argv[i + 2]);
            i += 2;
            ptr(x, y, 1);
            msleep(60);
            ptr(x, y, 0);
        } else if (!strcmp(op, "swipe") && i + 5 < argc) {
            int x0 = atoi(argv[i + 1]), y0 = atoi(argv[i + 2]), x1 = atoi(argv[i + 3]), y1 = atoi(argv[i + 4]);
            int ms = atoi(argv[i + 5]), n = ms / 16 > 2 ? ms / 16 : 2;
            i += 5;
            for (int k = 0; k <= n; k++) {
                ptr(x0 + (x1 - x0) * k / n, y0 + (y1 - y0) * k / n, 1);
                msleep(ms / n);
            }
            ptr(x1, y1, 0);
        } else if (!strcmp(op, "key") && i + 1 < argc) {
            int c = (int)strtol(argv[++i], NULL, 0);
            key(c, 1);
            msleep(80);
            key(c, 0);
        } else if (!strcmp(op, "wait") && i + 1 < argc) {
            msleep(atoi(argv[++i]));
            continue;
        } else if (!strcmp(op, "frames") && i + 1 < argc) {
            msleep(atoi(argv[++i]));
        } else {
            fprintf(stderr, "n9poke: bad step %s\n", op);
            return 2;
        }
        double dt = now_s() - t0;
        uint32_t n = *w32(PRESENTS) - p0;
        printf("%-6s %3u presents in %5.2f s = %5.1f fps\n", op, n, dt, n / dt);
        fflush(stdout);
    }
    return 0;
}
