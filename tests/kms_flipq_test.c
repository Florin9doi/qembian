/* src/hosted/glserver/kms_flipq.h (the hosted glserver's page-flip queue) against a fake kernel and GBM
   (tests/kms_flipq_test.py builds and runs it).

   Regression of 2026-12-02 (Nokia N9, "boot dots step back / old frames replayed"): the N9's DSI command-mode panel
   sometimes took over 100 ms to finish a flip. The queue took it as done after 100 ms: it released the buffer still
   on the panel (the GPU drew the next frames into it), the following flips failed EBUSY (each frame dropped) and the
   late events completed the wrong buffers. Here the fake kernel holds one flip at a time (EBUSY while one is pending)
   and sends its event after a set latency; frames are drawn into free buffers of a 4-buffer pool. Checked: no
   buffer the panel shows or is flipping to is drawn into, the panel's frame number never goes back, and frames get
   through, and no buffer the panel shows or flips to is released, with fast flips, slow flips (150 ms; --flip-wait and queued), and an event that never comes. */
#include <assert.h>
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

struct gbm_bo { int id, content, locked; };
struct gbm_surface { int unused; };
typedef struct { int unused; } drmModeModeInfo;
typedef struct {
    int version;
    void (*page_flip_handler)(int fd, unsigned seq, unsigned sec, unsigned usec, void *data);
} drmEventContext;
#define DRM_MODE_PAGE_FLIP_EVENT 1

static int64_t Now;                     /* fake CLOCK_MONOTONIC, ns */
static int64_t now_ns(void) { return Now; }
static int QueueFlips = 1;

/* the fake kernel: the buffer scanned out; the last flip asked for, when it completes (the panel shows it, a new flip
   is accepted) and whether its event was delivered or is lost */
static struct gbm_bo *Shown, *Pending;
static int64_t DoneAt, Latency;
static int LoseNext, Lost, Delivered, Fails, Ebusy, LastShown;

static void fail(const char *what, int a, int b)
{
    if (Fails++ < 10) {
        printf("  FAIL %s (%d %d)\n", what, a, b);
    }
}

static void kernel_tick(void)
{
    if (Pending && Now >= DoneAt && Shown != Pending) {
        Shown = Pending;
        if (Shown->content < LastShown) {
            fail("the panel went back to an older frame", Shown->content, LastShown);
        }
        LastShown = Shown->content;
    }
}

static int event_ready(void) { return Pending && !Delivered && !Lost && Now >= DoneAt; }

int drmModePageFlip(int fd, uint32_t crtc, uint32_t fb, uint32_t flags, void *data)
{
    kernel_tick();
    if (Pending && Now < DoneAt) {
        Ebusy++;
        errno = EBUSY;
        return -1;
    }
    struct gbm_bo *bo = (struct gbm_bo *)(uintptr_t)fb;
    if (!bo->locked) {
        fail("a flip to a buffer the queue released", bo->id, 0);
    }
    Pending = bo;
    DoneAt = Now + Latency;
    Lost = LoseNext;
    LoseNext = 0;
    Delivered = 0;
    return 0;
}

int poll(struct pollfd *p, nfds_t n, int timeout)
{
    kernel_tick();
    if (event_ready()) {
        return 1;
    }
    if (Pending && !Delivered && !Lost && DoneAt <= Now + (int64_t)timeout * 1000000) {
        Now = DoneAt;
        kernel_tick();
        return 1;
    }
    Now += (int64_t)timeout * 1000000;
    kernel_tick();
    return 0;
}

int drmHandleEvent(int fd, drmEventContext *ev)
{
    kernel_tick();
    if (event_ready()) {
        Delivered = 1;
        ev->page_flip_handler(fd, 0, (unsigned)(Now / 1000000000), (unsigned)(Now / 1000 % 1000000), NULL);
    }
    return 0;
}

void gbm_surface_release_buffer(struct gbm_surface *s, struct gbm_bo *bo)
{
    if (!bo->locked) {
        fail("a buffer released twice", bo->id, 0);
    }
    kernel_tick();
    if (bo == Shown || (bo == Pending && Now < DoneAt)) {
        fail("released the buffer the panel shows or flips to (the GPU may draw into it)", bo->id, bo->content);
    }
    bo->locked = 0;
}

static uint32_t kms_fb(struct gbm_bo *bo) { return (uint32_t)(uintptr_t)bo; }
static void kms_count(int word, uint32_t v) {}

#include "../src/hosted/glserver/kms_flipq.h"

static struct gbm_bo Pool[4];
static struct gbm_surface Surf;

static struct gbm_bo *draw(int frame)   /* the GPU draws a frame into a free buffer (as GBM hands one out) */
{
    for (int i = 0; i < 4; i++) {
        struct gbm_bo *b = &Pool[i];
        if (b->locked) {
            continue;
        }
        kernel_tick();
        if (b == Shown || b == Pending) {
            fail("drawing into the buffer the panel shows or flips to", b->id, frame);
        }
        b->content = frame;
        b->locked = 1;
        return b;
    }
    return NULL;
}

static int run(const char *name, int queue, int64_t latency_ms, int slow_every, int lose_at, int frames,
               int64_t interval_ms)
{
    memset(&K, 0, sizeof K);
    memset(Pool, 0, sizeof Pool);
    for (int i = 0; i < 4; i++) {
        Pool[i].id = i;
    }
    K.surf = &Surf;
    K.set = 1;
    Now = 1000000000;
    Pool[0].locked = 1;
    Pool[0].content = 0;
    K.cur = Shown = &Pool[0];
    Pending = NULL;
    Delivered = Lost = 0;
    LastShown = 0;
    QueueFlips = queue;
    int fails0 = Fails, nobuf = 0;
    Ebusy = 0;
    for (int f = 1; f <= frames; f++) {
        Latency = (slow_every && f % slow_every == 0 ? 150 : latency_ms) * 1000000;
        LoseNext = f == lose_at;
        struct gbm_bo *bo = draw(f);
        if (!bo) {
            nobuf++;
            kms_events(1);              /* GBM has no free buffer: the swap blocks until a flip frees one */
        } else {
            kms_queue_frame(bo);
        }
        Now += interval_ms * 1000000;
        kms_events(0);
    }
    for (int k = 0; k < 40; k++) {      /* settle */
        int64_t t = Now;
        kms_events(1);
        if (Now == t) {
            Now += 10000000;
        }
    }
    kernel_tick();
    int ok = Fails == fails0 && LastShown >= frames - 1;
    printf("  %s %s: %d frames, last shown %d, %lu flips, %d EBUSY, %lu late, %lu stray, no free buffer %d\n",
           ok ? "ok" : "FAIL", name, frames, LastShown, (unsigned long)K.flips, Ebusy, (unsigned long)K.late,
           (unsigned long)K.stray, nobuf);
    if (LastShown < frames - 1 && Fails == fails0) {
        Fails++;
    }
    return ok;
}

int main(void)
{
    run("fast flips, queued", 1, 16, 0, 0, 200, 30);
    run("fast flips, --flip-wait", 0, 16, 0, 0, 200, 30);
    run("every 5th flip 150 ms, --flip-wait (the N9 boot)", 0, 16, 5, 0, 200, 30);
    run("every 5th flip 150 ms, queued", 1, 16, 5, 0, 200, 30);
    run("every flip 150 ms, frames every 10 ms, queued", 1, 150, 0, 0, 200, 10);
    run("an event that never comes (resync after 1 s), queued", 1, 16, 0, 50, 200, 30);
    run("an event that never comes, --flip-wait", 0, 16, 0, 50, 200, 30);
    printf("kms_flipq_test: %s\n", Fails ? "FAILED" : "PASS");
    return Fails ? 1 : 0;
}
