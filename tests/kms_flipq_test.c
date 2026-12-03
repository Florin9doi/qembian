/* src/hosted/glserver/kms_flipq.h (the hosted glserver's page-flip queue) against a fake kernel and GBM
   (tests/kms_flipq_test.py builds and runs it).

   Regression of 2026-12-02 (Nokia N9, "boot dots step back / old frames replayed"): the N9's DSI command-mode panel
   sometimes took over 100 ms to finish a flip. The queue took it as done after 100 ms: it released the buffer still
   on the panel (the GPU drew the next frames into it), the following flips failed EBUSY (each frame dropped) and the
   late events completed the wrong buffers. Here the fake kernel holds one flip at a time (EBUSY while one is pending)
   and sends its event after a set latency; frames are drawn into free buffers of a 4-buffer pool. Checked: no
   buffer the panel shows or is flipping to is drawn into, the panel's frame number never goes back, and frames get
   through, and no buffer the panel shows or flips to is released, with fast flips, slow flips (150 ms; --flip-wait and queued), and an event that never comes.

   Regression of 2026-12-02 (outside review): the 1 s timeout still took a flip as done on time alone; a flip pending
   1.5 s had its shown buffer released and drawn into. The queue now finishes such a flip with a blocking mode set (the
   fake kernel waits for the pending commit, as a real one does) and ignores the flip's late event by its user data. */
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
static void *PendingData;               /* the flip's user data, given back with its event */
static void *StaleData;                 /* a flip a mode set finished: its event still comes (delivered next) */
static int StaleReady;
static int64_t DoneAt, Latency;
static int SetCrtcs;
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

static int event_ready(void) { return StaleReady || (Pending && !Delivered && !Lost && Now >= DoneAt); }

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
    PendingData = data;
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
        if (StaleReady) {
            StaleReady = 0;
            ev->page_flip_handler(fd, 0, (unsigned)(Now / 1000000000), (unsigned)(Now / 1000 % 1000000), StaleData);
            return 0;
        }
        ev->page_flip_handler(fd, 0, (unsigned)(Now / 1000000000), (unsigned)(Now / 1000 % 1000000), PendingData);
    }
    return 0;
}

/* a blocking mode set: the kernel finishes the pending commit first (the caller waits), then shows bo. The pending
   flip's event is still delivered later, as a real kernel does (it must be recognised as stale) */
int drmModeSetCrtc(int fd, uint32_t crtc, uint32_t fb, uint32_t x, uint32_t y, uint32_t *conns, int n,
                   drmModeModeInfo *mode)
{
    kernel_tick();
    if (Pending && Now < DoneAt) {
        Now = DoneAt;
        kernel_tick();
    }
    if (Pending && !Delivered && !Lost) {   /* the finished flip's event is on its way */
        StaleData = PendingData;
        StaleReady = 1;
    }
    Pending = NULL;
    struct gbm_bo *bo = (struct gbm_bo *)(uintptr_t)fb;
    if (!bo->locked) {
        fail("a mode set to a buffer the queue released", bo->id, 0);
    }
    Shown = bo;
    if (bo->content < LastShown) {
        fail("the panel went back to an older frame (mode set)", bo->content, LastShown);
    }
    LastShown = bo->content;
    SetCrtcs++;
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

static int LongAt;                      /* this frame's flip takes 1.5 s (the panel still busy after the 1 s timeout) */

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
        Latency = (f == LongAt ? 1500 : slow_every && f % slow_every == 0 ? 150 : latency_ms) * 1000000;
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
    /* regression 2026-12-02 (outside review): a flip still pending after the 1 s timeout. The old queue took it as done
       and released the buffer the panel still showed (then drew into it); now a blocking mode set finishes it, and the
       flip's own late event is ignored */
    LongAt = 50;
    SetCrtcs = 0;
    int stray0 = 0;
    run("one flip pending 1.5 s (past the 1 s timeout), --flip-wait", 0, 16, 0, 0, 200, 30);
    if (!SetCrtcs || !K.resyncs || K.stray <= (unsigned long)stray0) {
        printf("  FAIL the 1.5 s flip: %d mode sets, %lu resyncs, %lu stray events (want a resync and its late event "
               "ignored)\n", SetCrtcs, (unsigned long)K.resyncs, (unsigned long)K.stray);
        Fails++;
    } else {
        printf("  ok the 1.5 s flip was finished by a blocking mode set, its late event ignored\n");
    }
    SetCrtcs = 0;
    run("one flip pending 1.5 s, frames with no free buffer wait, queued", 1, 16, 0, 0, 200, 10);
    LongAt = 0;
    printf("kms_flipq_test: %s\n", Fails ? "FAILED" : "PASS");
    return Fails ? 1 : 0;
}
